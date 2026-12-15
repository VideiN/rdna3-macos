// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 030 (phase 6.2b): the b15 low-power idle recipe on the live Stage E pipe, opt-in, and its 200 ms
// underflow watchdog (amd/dcn32_lowpower). Default boot (no -rdna3-lowpower*): nothing here reads, writes or sends.
//
//   -rdna3-lowpower[=full]   L3: watermarks table + stutter allowed + UCLK and FCLK unpinned + DAL SetFclkSwitchAllow(1)
//   -rdna3-lowpower=uclk     L2: watermarks table + stutter allowed + UCLK unpinned
//   -rdna3-lowpower=stutter  L1: watermarks table + stutter allowed
// (also without the dash: rdna3-lowpower=<level>). Any underflow sticky while active: stutter forced off, FCLK switch
// disallowed, UCLK / FCLK re-pinned, for the rest of the boot. The teardown (dcnScanoutOff) puts the same pinned state
// back before Stage E is torn down. IORegistry: RDNA3LowPower.
// After Vermilion tools/phxctl/b15_boot.sh / dalwm.sh / uclk.sh (MIT) and Linux amdgpu dcn32_clk_mgr.c (MIT).
#include "RDNA3Graphics.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/sysctl.h>

#include "amd/dcn32_lowpower.hpp"
#include "amd/dcn32_scanout.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/smu13.hpp"
#include "amd/smu13_dal.hpp"

#define LOG(fmt, ...) IOLog("[RDNA3] " fmt "\n", ##__VA_ARGS__)

using namespace rdna3;

namespace {
void lNum(OSDictionary *d, const char *k, uint64_t v, unsigned bits = 32)
{
	if (OSNumber *n = OSNumber::withNumber(v, bits)) {
		d->setObject(k, n);
		n->release();
	}
}
void lBool(OSDictionary *d, const char *k, bool v) { d->setObject(k, v ? kOSBooleanTrue : kOSBooleanFalse); }
void lStr(OSDictionary *d, const char *k, const char *v)
{
	if (OSString *s = OSString::withCString(v ? v : "")) {
		d->setObject(k, s);
		s->release();
	}
}
uint64_t nowMs()
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000u;
}
}  // namespace

// The raw boot-args line: XNU's PE_parse_boot_argn treats a dash argument as a flag and drops "=value", which would
// read "-rdna3-lowpower=stutter" as the bare flag (= full). Unreadable line: off.
void RDNA3Graphics::lpReadLevel()
{
	char line[1024];
	size_t len = sizeof(line) - 1;
	memset(line, 0, sizeof(line));
	if (sysctlbyname("kern.bootargs", line, &len, nullptr, 0) != 0) {
		lpLevel_ = lowpower::kOff;
		return;
	}
	line[sizeof(line) - 1] = 0;
	lpLevel_ = lowpower::levelFromCmdline(line);
}

// ---- hooks (called by lowpower::enable / tick / undo under lpLock_; every SMU message under smuLock_) ------------
bool RDNA3Graphics::lpHookDalWm(void *c)
{
	RDNA3Graphics *g = static_cast<RDNA3Graphics *>(c);
	uint32_t t[dal::kWmTableDwords], back[dal::kWmTableDwords];
	dal::buildWmTable(t);
	const uint64_t mc = g->fbBase_ + regs::kDalWmVramOffset;
	if (!g->fbBase_ || !dal::wmAddrOk(mc) || !g->vramWrite(regs::kDalWmVramOffset, t, sizeof(t))) {
		strlcpy(g->lpLastSmu_, "dalwm: table write refused", sizeof(g->lpLastSmu_));
		return false;
	}
	g->hdpFlush();
	if (!g->readVramIndirect(regs::kDalWmVramOffset, back, sizeof(back)) || memcmp(t, back, sizeof(t)) != 0) {
		strlcpy(g->lpLastSmu_, "dalwm: table read-back differs", sizeof(g->lpLastSmu_));
		return false;
	}
	if (!g->smuLock_ || !g->dalResolve()) {
		strlcpy(g->lpLastSmu_, "dalwm: DAL mailbox not resolved", sizeof(g->lpLastSmu_));
		return false;
	}
	const RegIo io = g->makeIo();
	IOLockLock(g->smuLock_);
	g->dal_.wmMc = mc;
	const int rc = dal::sendWmTable(io, g->dalMb_, &g->dal_, g->lpDalRc_);
	IOLockUnlock(g->smuLock_);
	LOG("lowpower: DAL WATERMARKS table (28 dwords 0x%x 0x%x 0x%x 0x%x 0..) at MC 0x%llx: SetDalDramAddrHigh 0x%x %s, "
	    "SetDalDramAddrLow 0x%x %s, TransferTableDram2Smu(2) %s",
	    t[0], t[1], t[2], t[3], mc, static_cast<uint32_t>(mc >> 32), dal::statusName(g->lpDalRc_[0]),
	    static_cast<uint32_t>(mc), dal::statusName(g->lpDalRc_[1]),
	    dal::statusName(g->lpDalRc_[2]));
	if (rc != dal::kOk) {
		snprintf(g->lpLastSmu_, sizeof(g->lpLastSmu_), "dalwm: %s", dal::statusName(rc));
		g->lpSmuFails_++;
	}
	return rc == dal::kOk;
}

namespace {
bool mainMsg(RDNA3Graphics *g, const char *what, int rc, const smu13::MsgResult &r, char *last, size_t n,
             uint32_t *fails)
{
	LOG("lowpower: %s -> %s (resp 0x%x, %u us)", what, smu13::statusName(rc), r.resp, r.pollUs);
	if (rc != smu13::kOk) {
		snprintf(last, n, "%s: %s", what, smu13::statusName(rc));
		(*fails)++;
	}
	(void)g;
	return rc == smu13::kOk;
}
}  // namespace

bool RDNA3Graphics::lpHookUnpinUclk(void *c)
{
	RDNA3Graphics *g = static_cast<RDNA3Graphics *>(c);
	if (!g->smuLock_ || !g->smuPinOk_)
		return false;
	smu13::MsgResult r{};
	const RegIo io = g->makeIo();
	IOLockLock(g->smuLock_);
	const int rc = smu13::sendUnpin(io, g->smuMb_, smu13::kClkUclk, smu13::kDefaultTimeoutUs, &r);
	IOLockUnlock(g->smuLock_);
	return mainMsg(g, "SetHardMinByFreq(UCLK, 0)", rc, r, g->lpLastSmu_, sizeof(g->lpLastSmu_), &g->lpSmuFails_);
}

bool RDNA3Graphics::lpHookUnpinFclk(void *c)
{
	RDNA3Graphics *g = static_cast<RDNA3Graphics *>(c);
	if (!g->smuLock_ || !g->smuPinOk_)
		return false;
	smu13::MsgResult r{};
	const RegIo io = g->makeIo();
	IOLockLock(g->smuLock_);
	const int rc = smu13::sendUnpin(io, g->smuMb_, smu13::kClkFclk, smu13::kDefaultTimeoutUs, &r);
	IOLockUnlock(g->smuLock_);
	return mainMsg(g, "SetHardMinByFreq(FCLK, 0)", rc, r, g->lpLastSmu_, sizeof(g->lpLastSmu_), &g->lpSmuFails_);
}

bool RDNA3Graphics::lpHookFclkSwitch(void *c, bool allow)
{
	RDNA3Graphics *g = static_cast<RDNA3Graphics *>(c);
	if (!g->smuLock_ || !g->dalResolve())
		return false;
	const RegIo io = g->makeIo();
	IOLockLock(g->smuLock_);
	const int rc = dal::send(io, g->dalMb_, dal::kMsgSetFclkSwitchAllow, allow ? 1u : 0u, false, &g->dal_);
	const uint32_t resp = g->dal_.lastResp;
	IOLockUnlock(g->smuLock_);
	LOG("lowpower: DAL SetFclkSwitchAllow(%u) -> %s (resp 0x%x)", allow ? 1u : 0u, dal::statusName(rc), resp);
	if (rc != dal::kOk) {
		snprintf(g->lpLastSmu_, sizeof(g->lpLastSmu_), "SetFclkSwitchAllow(%u): %s", allow ? 1u : 0u, dal::statusName(rc));
		g->lpSmuFails_++;
	}
	return rc == dal::kOk;
}

bool RDNA3Graphics::lpHookRepin(void *c)
{
	RDNA3Graphics *g = static_cast<RDNA3Graphics *>(c);
	if (!g->smuLock_ || !g->uclkPinMhz_ || !g->fclkPinMhz_)
		return false;
	smu13::MsgResult ru{}, rf{};
	const RegIo io = g->makeIo();
	IOLockLock(g->smuLock_);
	const int a = smu13::sendRepin(io, g->smuMb_, smu13::kClkUclk, g->uclkPinMhz_, smu13::kDefaultTimeoutUs, &ru);
	const int b = smu13::sendRepin(io, g->smuMb_, smu13::kClkFclk, g->fclkPinMhz_, smu13::kDefaultTimeoutUs, &rf);
	IOLockUnlock(g->smuLock_);
	char w[48];
	snprintf(w, sizeof(w), "SetHardMinByFreq(UCLK, %u)", g->uclkPinMhz_);
	const bool okU = mainMsg(g, w, a, ru, g->lpLastSmu_, sizeof(g->lpLastSmu_), &g->lpSmuFails_);
	snprintf(w, sizeof(w), "SetHardMinByFreq(FCLK, %u)", g->fclkPinMhz_);
	const bool okF = mainMsg(g, w, b, rf, g->lpLastSmu_, sizeof(g->lpLastSmu_), &g->lpSmuFails_);
	return okU && okF;
}

lowpower::Hooks RDNA3Graphics::lpHooks()
{
	return lowpower::Hooks{this,          ioRead,          ioWrite,          ioUdelay,    lpHookDalWm,
	                       lpHookUnpinUclk, lpHookUnpinFclk, lpHookFclkSwitch, lpHookRepin};
}

// ---- lifecycle ------------------------------------------------------------------------------------------------
void RDNA3Graphics::lpStart(OSDictionary *top)
{
	lpReadLevel();
	lp_ = lowpower::Status{};
	lp_.level = lpLevel_;
	if (lpLevel_ == lowpower::kOff) {   // the default boot: nothing read, written or sent
		lpPublish();
		return;
	}
	const char *why = nullptr;
	lowpower::Pre pre{};
	if (!scanLive_ || !scanRep_)
		why = "refused:stage-e-not-live";
	else if (!workLoop_)
		why = "refused:no-work-loop";
	else if (!smuPinOk_ || !uclkPinMhz_ || !fclkPinMhz_)
		why = "refused:no-boot-pins";
	else if (!dcnRegs_ || !lowpower::regsFrom(*dcnRegs_, &lpRegs_))
		why = "refused:registers";
	else if (!allowWriteDcn(lpRegs_.dramState) || !allowWriteDcn(lpRegs_.odmGlobal) || !allowWriteDcn(lpRegs_.hubpCntl))
		why = "refused:allow-list";
	if (!why) {
		const scanout::Report &r = *scanRep_;
		const uint32_t ttu = ioRead(this, dcnRegs_->dw[dcn32::HUBPREQ0_DCN_GLOBAL_TTU_CNTL]);
		pre.live = true;
		pre.wmSet = r.wmWritten;
		pre.ttuOk = ttu == (r.policy ? r.policy->globalTtu : ~0u) &&
		            !scanout::ttuReason(ttu, r.dlg.vstartup, r.mode.hTotal, r.mode.pclkKhz, scanPre_.refKhz);
		lpLock_ = IOLockAlloc();
		lpTimer_ = IOTimerEventSource::timerEventSource(
		    this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &RDNA3Graphics::lpTick));
		if (!lpLock_ || !lpTimer_ || workLoop_->addEventSource(lpTimer_) != kIOReturnSuccess) {
			why = "refused:allocation";
			if (lpTimer_) lpTimer_->release();
			if (lpLock_) IOLockFree(lpLock_);
			lpTimer_ = nullptr;
			lpLock_ = nullptr;
		}
		LOG("lowpower: requested %s: Stage E live, watermarks %s, MIN_TTU 0x%08x %s, DET0 0x%08x, ARB_DRAM_STATE 0x%08x, "
		    "GLOBAL_TIMER 0x%08x, pins UCLK %u FCLK %u MHz",
		    lowpower::levelName(lpLevel_), pre.wmSet ? "written" : "NOT written", ttu, pre.ttuOk ? "ok" : "NOT ok",
		    ioRead(this, lpRegs_.det0), ioRead(this, lpRegs_.dramState), ioRead(this, lpRegs_.globalTimer), uclkPinMhz_,
		    fclkPinMhz_);
	}
	if (why) {
		lp_.state = lowpower::kRefused;
		lp_.why = why;
		LOG("lowpower: %s %s (nothing written or sent)", lowpower::levelName(lpLevel_), why);
		lStr(top, "lowpower", why);
		lpPublish();
		return;
	}
	lpStopping_ = false;
	IOLockLock(lpLock_);
	const int st = lowpower::enable(lpHooks(), lpRegs_, pre, lpLevel_, &lp_);
	IOLockUnlock(lpLock_);
	lpT0Ms_ = nowMs();
	LOG("lowpower: %s -> %s: DET0 %u, dalwm %s, ARB_DRAM_STATE 0x%04x -> 0x%04x, UCLK %s, FCLK %s, FCLK switch %s, "
	    "%u register writes%s%s",
	    lowpower::levelName(lpLevel_), lp_.why, lp_.det0, lp_.dalwmOk ? "ok" : "no", lp_.dramBefore, lp_.dramAfter,
	    lp_.uclkUnpinned ? "unpinned" : "pinned", lp_.fclkUnpinned ? "unpinned" : "pinned",
	    lp_.fclkSwitchAllow ? "allowed" : "disallowed", lp_.writes, lpLastSmu_[0] ? ", last SMU error: " : "", lpLastSmu_);
	lStr(top, "lowpower", lp_.why);
	lpPublish();
	if (st == lowpower::kActive) {
		lpTimer_->setTimeoutMS(lowpower::kPeriodMs);
	} else {   // refused: everything already back in the safe state (enable() did it); the timer is not needed
		lpStop("refused");
	}
}

void RDNA3Graphics::lpTick(IOTimerEventSource *)
{
	if (!lpLock_)
		return;
	IOLockLock(lpLock_);
	if (lpStopping_ || !lpTimer_ || lp_.state != lowpower::kActive) {
		IOLockUnlock(lpLock_);
		return;
	}
	if (!pciLinkCheck()) {   // task 046: all ones is no underflow; not re-armed
		IOLockUnlock(lpLock_);
		return;
	}
	const uint64_t t = nowMs();
	if (lowpower::tick(lpHooks(), lpRegs_, &lp_, t - lpT0Ms_)) {
		LOG("lowpower: UNDERFLOW at t+%llu ms (ODM0_OPTC_INPUT_GLOBAL_CONTROL 0x%08x, HUBP0_DCHUBP_CNTL 0x%08x) -> "
		    "FALLBACK: stutter forced off (ARB_DRAM_STATE 0x%04x)%s%s (%u safe-step failures%s%s); no retry this boot",
		    lp_.fallbackMs, lp_.underflowOdm, lp_.underflowHubp, lp_.dramAfter,
		    lpLevel_ == lowpower::kFull ? ", FCLK switch disallowed" : "",
		    lpLevel_ >= lowpower::kUclk ? ", UCLK / FCLK re-pinned to the boot pins" : "", lp_.safeFails,
		    lpLastSmu_[0] ? ", last SMU error: " : "", lpLastSmu_);
		lpPublish();
		IOLockUnlock(lpLock_);
		return;   // not re-armed
	}
	if (lp_.watchSamples % 50 == 0)   // every 10 s
		lpPublish();
	lpTimer_->setTimeoutMS(lowpower::kPeriodMs);   // re-armed under the lock: lpStop's second cancel catches it
	IOLockUnlock(lpLock_);
}

void RDNA3Graphics::lpStop(const char *why)
{
	if (lpTimer_) {
		lpStopping_ = true;
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		lpTimer_->cancelTimeout();
		IOLockLock(lpLock_);   // waits for a tick (and a fallback) in progress
		lpTimer_->cancelTimeout();
		IOLockUnlock(lpLock_);
		if (workLoop_)
			workLoop_->removeEventSource(lpTimer_);
		lpTimer_->release();
		lpTimer_ = nullptr;
	}
	if (!lpLock_)
		return;
	char w[48];
	snprintf(w, sizeof(w), "stopped:%s", why ? why : "?");
	IOLockLock(lpLock_);
	const bool wasActive = lp_.state == lowpower::kActive;
	const bool hadUnpin = lp_.uclkUnpinned || lp_.fclkUnpinned, hadSwitch = lp_.fclkSwitchAllow;
	lowpower::undo(lpHooks(), lpRegs_, &lp_, wasActive ? w : nullptr);
	IOLockUnlock(lpLock_);
	if (wasActive) {
		static char stoppedWhy[48];   // lp_.why points here (one Stage E per boot)
		strlcpy(stoppedWhy, w, sizeof(stoppedWhy));
		lp_.why = stoppedWhy;
		char pins[64] = "";
		if (hadUnpin)
			snprintf(pins, sizeof(pins), ", UCLK %u / FCLK %u MHz re-pinned", uclkPinMhz_, fclkPinMhz_);
		LOG("lowpower: stopped (%s) before the teardown: %u watchdog samples, 0 underflows; stutter forced off "
		    "(ARB_DRAM_STATE 0x%04x)%s%s (%u safe-step failures)",
		    why ? why : "?", lp_.watchSamples, lp_.dramAfter, hadSwitch ? ", FCLK switch disallowed" : "", pins,
		    lp_.safeFails);
	} else {
		LOG("lowpower: watchdog stopped (%s), state %s, %u samples", why ? why : "?", lp_.why, lp_.watchSamples);
	}
	lpPublish();
	IOLockFree(lpLock_);
	lpLock_ = nullptr;
}

void RDNA3Graphics::lpPublish()
{
	OSDictionary *d = OSDictionary::withCapacity(24);
	if (!d)
		return;
	lStr(d, "requested", lowpower::levelName(lp_.level));
	lStr(d, "state", lp_.why);
	lNum(d, "det0_segments", lp_.det0);
	lBool(d, "dalwm_ok", lp_.dalwmOk);
	lBool(d, "stutter_allowed", lp_.stutterAllowed);
	lBool(d, "uclk_unpinned", lp_.uclkUnpinned);
	lBool(d, "fclk_unpinned", lp_.fclkUnpinned);
	lBool(d, "fclk_switch_allow", lp_.fclkSwitchAllow);
	lNum(d, "watch_samples", lp_.watchSamples);
	lNum(d, "watch_period_ms", lowpower::kPeriodMs);
	lNum(d, "underflow_hits", lp_.underflowHits);
	lNum(d, "fallback_count", lp_.fallbackCount);
	lNum(d, "fallback_uptime_ms", lp_.fallbackMs, 64);
	lNum(d, "underflow_odm", lp_.underflowOdm);
	lNum(d, "underflow_hubp", lp_.underflowHubp);
	lNum(d, "dram_state_before", lp_.dramBefore);
	lNum(d, "dram_state_after", lp_.dramAfter);
	lNum(d, "register_writes", lp_.writes);
	lNum(d, "safe_failures", lp_.safeFails);
	lNum(d, "smu_failures", lpSmuFails_);
	lStr(d, "last_smu_error", lpLastSmu_);
	lNum(d, "uclk_pin_mhz", uclkPinMhz_);
	lNum(d, "fclk_pin_mhz", fclkPinMhz_);
	lNum(d, "dalwm_mc", lp_.dalwmOk ? fbBase_ + regs::kDalWmVramOffset : 0, 64);
	setProperty("RDNA3LowPower", d);
	d->release();
	lpProps_ = true;
}
