// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 026 Stage R (answer 026-3): the SMU side of a lit display, and its telemetry.
//   runSmuPin()  R-a UCLK / FCLK hard minimum = top DPM level, R-b every LCLK level frozen to one (gen, lanes), on every
//                boot whose SMU setup succeeded (-rdna3-nosmupin skips it). Stage E runs only when R-a answered OK
//                (smuPinOk_; RDNA3Dcn32.cpp falls back to Stage D otherwise). Published as RDNA3SmuPin.
//   smuMetrics() selector 97 (R-f): one TransferTableSmu2Dram(TABLE_SMU_METRICS) into the driver table, the raw
//                SmuMetrics_t, PCI PMCSR / IOPM states, the pins and the scanout status; logged to serial per call.
// Main MP1 mailbox only (smu13::isPinAllowed; the DAL mailbox is refused by runPin). See amd/smu13_pin.hpp.
#include "RDNA3Graphics.hpp"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/n48n_abi.h"
#include "amd/navi31_regs.hpp"
#include "amd/smu13_pin.hpp"

#define LOG(fmt, ...) IOLog("[RDNA3] " fmt "\n", ##__VA_ARGS__)

using namespace rdna3;

namespace {
bool bootArg(const char *name)
{
	uint32_t v = 0;
	return PE_parse_boot_argn(name, &v, sizeof(v));
}
void pNum(OSDictionary *d, const char *k, uint64_t v, unsigned bits = 32)
{
	if (OSNumber *n = OSNumber::withNumber(v, bits)) {
		d->setObject(k, n);
		n->release();
	}
}
void pHex(OSDictionary *d, const char *k, uint32_t v) { pNum(d, k, v, 32); }
void pBool(OSDictionary *d, const char *k, bool v) { d->setObject(k, v ? kOSBooleanTrue : kOSBooleanFalse); }
void pStr(OSDictionary *d, const char *k, const char *v)
{
	if (OSString *s = OSString::withCString(v ? v : "")) {
		d->setObject(k, s);
		s->release();
	}
}
void pMsg(OSArray *a, const char *name, uint32_t msg, uint32_t param, const smu13::MsgResult &r)
{
	OSDictionary *e = OSDictionary::withCapacity(7);
	if (!e)
		return;
	pStr(e, "name", name);
	pHex(e, "msg", msg);
	pHex(e, "param", param);
	pStr(e, "status", smu13::statusName(r.status));
	pHex(e, "resp", r.resp);
	pHex(e, "out", r.out);
	pNum(e, "elapsed_us", r.pollUs);
	a->setObject(e);
	e->release();
}
uint64_t monoUsNow()
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}
}  // namespace

void RDNA3Graphics::runSmuPin()
{
	OSDictionary *d = OSDictionary::withCapacity(24);
	OSArray *msgs = OSArray::withCapacity(12);
	if (!d || !msgs) {
		if (d) d->release();
		if (msgs) msgs->release();
		smuPinWhy_ = "out of memory";
		return;
	}
	smu13::PinPlan plan{};
	smu13::PinResult *r = static_cast<smu13::PinResult *>(IOMalloc(sizeof(smu13::PinResult)));
	uint8_t *combo = static_cast<uint8_t *>(IOMalloc(smu13::kPpReadBytes));
	bool comboRead = false;
	smuPinOk_ = false;
	smuPinBits_ = 0;
	if (r)
		*r = smu13::PinResult{};
	if (!r || !combo) {
		smuPinWhy_ = "out of memory";
	} else if (bootArg("-rdna3-nosmupin")) {
		smuPinWhy_ = "skipped (boot-arg -rdna3-nosmupin): Stage E will not run";
		smuPinBits_ = RDNA3_SMU_PIN_SKIPPED;
	} else if (!smuSetupOk_ || !smuMbOk_ || !smuLock_) {
		smuPinWhy_ = "skipped: SMU setup not ok in this boot: Stage E will not run";
	} else {
		comboRead = readVramIndirect(regs::kSmuDriverTableVramOffset, reinterpret_cast<uint32_t *>(combo),
		                             smu13::kPpReadBytes);
		smu13::parsePcie(comboRead ? combo : nullptr, comboRead ? smu13::kPpReadBytes : 0, &plan.levels);
		plan.pcie = plan.levels.status == smu13::kPcieOk;
		plan.timeoutUs = smu13::kDefaultTimeoutUs;
		const RegIo io = makeIo();
		IOLockLock(smuLock_);
		smu13::runPin(io, smuMb_, plan, r);
		IOLockUnlock(smuLock_);
		smuPinOk_ = smu13::pinAllowsScanout(*r);
		smuPinWhy_ = smuPinOk_ ? (r->pcieSent ? "ok" : "ok (R-b not sent: PPTable PCIe levels did not parse)")
		                       : (r->why ? r->why : smu13::pinStatusName(r->status));
		if (r->uclk.ok) {
			smuPinBits_ |= RDNA3_SMU_PIN_UCLK;
			uclkPinMhz_ = r->uclk.maxMhz;
		}
		if (r->fclk.ok) {
			smuPinBits_ |= RDNA3_SMU_PIN_FCLK;
			fclkPinMhz_ = r->fclk.maxMhz;
		}
		if (r->pcieSent) {
			smuPinBits_ |= RDNA3_SMU_PIN_PCIE;
			pcieGen_ = plan.levels.freezeGen;
			pcieLanes_ = plan.levels.freezeLanes;
		}
		static const char *const kClk[2] = {"UCLK", "FCLK"};
		const smu13::ClkPin *cp[2] = {&r->uclk, &r->fclk};
		for (int i = 0; i < 2; i++) {
			const smu13::ClkPin &c = *cp[i];
			if (c.count.writes)
				pMsg(msgs, "GetDpmFreqByIndex(count)", smu13::kMsgGetDpmFreqByIndex, (c.clk << 16) | 0xff, c.count);
			if (c.top.writes)
				pMsg(msgs, "GetDpmFreqByIndex(top)", smu13::kMsgGetDpmFreqByIndex, (c.clk << 16) | (c.levels - 1),
				     c.top);
			if (c.set.writes)
				pMsg(msgs, "SetHardMinByFreq", smu13::kMsgSetHardMinByFreq, (c.clk << 16) | c.maxMhz, c.set);
			LOG("smupin: %s: %u DPM levels, top %u MHz, hard min %s (count %s, top %s, set %s resp 0x%x)", kClk[i],
			    c.levels, c.maxMhz, c.ok ? "= top" : "NOT SET", smu13::statusName(c.count.status),
			    smu13::statusName(c.top.status), smu13::statusName(c.set.status), c.set.resp);
		}
		for (unsigned l = 0; l < r->pcieN; l++) {
			pMsg(msgs, "OverridePcieParameters", smu13::kMsgOverridePcieParameters, r->pcieArg[l], r->pcieR[l]);
			LOG("smupin: OverridePcieParameters level %u arg 0x%08x -> %s resp 0x%x", l, r->pcieArg[l],
			    smu13::statusName(r->pcieR[l].status), r->pcieR[l].resp);
		}
		LOG("smupin: PPTable fmt %u rev %u size %u: %s, %u LCLK levels (gen/lanes/MHz %u/%u/%u %u/%u/%u %u/%u/%u) -> "
		    "freeze gen %u lanes %u (%s)",
		    plan.levels.formatRev, plan.levels.tableRev, plan.levels.tableSize,
		    smu13::pcieStatusName(plan.levels.status), plan.levels.n, plan.levels.gen[0], plan.levels.lanes[0],
		    plan.levels.lclk[0], plan.levels.gen[1], plan.levels.lanes[1], plan.levels.lclk[1], plan.levels.gen[2],
		    plan.levels.lanes[2], plan.levels.lclk[2], plan.levels.freezeGen, plan.levels.freezeLanes,
		    r->pcieSent ? "sent" : "not sent");
	}
	pBool(d, "ok", smuPinOk_);
	pStr(d, "why", smuPinWhy_);
	pBool(d, "stage_e_allowed", smuPinOk_);
	pHex(d, "pin_bits", smuPinBits_);
	pNum(d, "uclk_pin_mhz", uclkPinMhz_);
	pNum(d, "fclk_pin_mhz", fclkPinMhz_);
	if (r) {
		pStr(d, "status", smu13::pinStatusName(r->status));
		pNum(d, "uclk_levels", r->uclk.levels);
		pNum(d, "fclk_levels", r->fclk.levels);
		pBool(d, "pcie_sent", r->pcieSent);
		pNum(d, "messages", r->messages);
		pNum(d, "mailbox_writes", r->writes);
	}
	pBool(d, "pptable_read", comboRead);
	pStr(d, "pcie_parse", smu13::pcieStatusName(plan.levels.status));
	pNum(d, "pcie_levels", plan.levels.n);
	pNum(d, "pcie_freeze_gen", plan.levels.freezeGen);
	pNum(d, "pcie_freeze_lanes", plan.levels.freezeLanes);
	for (unsigned l = 0; l < smu13::kNumLinkLevels; l++) {
		char k[24];
		snprintf(k, sizeof(k), "pcie_level%u", l);
		pHex(d, k, (static_cast<uint32_t>(plan.levels.gen[l]) << 24) | (static_cast<uint32_t>(plan.levels.lanes[l]) << 16) |
		               plan.levels.lclk[l]);
	}
	d->setObject("messages_log", msgs);
	setProperty("RDNA3SmuPin", d);
	LOG("smupin done: %s (Stage E %s), UCLK %u MHz, FCLK %u MHz, PCIe gen %u lanes %u, bits 0x%x", smuPinWhy_,
	    smuPinOk_ ? "allowed" : "NOT allowed", uclkPinMhz_, fclkPinMhz_, pcieGen_, pcieLanes_, smuPinBits_);
	msgs->release();
	d->release();
	if (r)
		IOFree(r, sizeof(smu13::PinResult));
	if (combo)
		IOFree(combo, smu13::kPpReadBytes);
}

IOReturn RDNA3Graphics::smuMetrics(struct rdna3_smu_sample *out)
{
	if (!out)
		return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	out->version = RDNA3_SMU_SAMPLE_VERSION;
	out->uptime_us = monoUsNow();
	// task 030: a clock the low-power recipe unpinned on purpose is reported unpinned (bit clear, 0 MHz), so the guard's
	// pin check never takes its intended DPM drop for a failure; lp_ flips before the unpin message is sent
	const bool uFree = lp_.uclkUnpinned, fFree = lp_.fclkUnpinned;
	out->pin = smuPinBits_ & ~((uFree ? RDNA3_SMU_PIN_UCLK : 0u) | (fFree ? RDNA3_SMU_PIN_FCLK : 0u));
	out->uclk_pin_mhz = uFree ? 0 : uclkPinMhz_;
	out->fclk_pin_mhz = fFree ? 0 : fclkPinMhz_;
	out->pcie_gen = pcieGen_;
	out->pcie_lanes = pcieLanes_;
	out->drv_pm_state = static_cast<uint32_t>(getPowerState());
	out->pmcsr = 0xFFFFFFFFu;
	if (pci_) {
		out->pci_pm_state = static_cast<uint32_t>(pci_->getPowerState());
		uint8_t cap = 0;
		if (pci_->findPCICapability(kIOPCIPowerManagementCapability, &cap) && cap)
			out->pmcsr = pci_->configRead16(cap + 4);
	}
	scanoutStatus(out->scan);
	if (!smuMbOk_ || !smuSetupOk_ || !smuLock_ || !mmio_) {
		out->status = smu13::kErrArgs;
		return kIOReturnSuccess;   // the PM / scanout fields are still valid
	}
	smu13::MsgResult m{};
	const RegIo io = makeIo();
	IOLockLock(smuLock_);
	smu13::sendPinMsg(io, smuMb_, smu13::kMsgTransferTableSmu2Dram, smu13::kTableSmuMetrics, smu13::kDefaultTimeoutUs,
	                  &m);
	const bool rd = m.status == smu13::kOk &&
	                readVramIndirect(regs::kSmuDriverTableVramOffset, reinterpret_cast<uint32_t *>(out->smu),
	                                 RDNA3_SMU_METRICS_BYTES);
	IOLockUnlock(smuLock_);
	out->status = m.status == smu13::kOk && !rd ? smu13::kErrArgs : m.status;
	out->resp = m.resp;
	out->poll_us = m.pollUs;
	smuMetricsCalls_++;
	smu13::Metrics x{};
	if (out->status == smu13::kOk && smu13::decodeMetrics(out->smu, RDNA3_SMU_METRICS_BYTES, &x)) {
		LOG("tm %u: t %llu ms GFX %u SOC %u UCLK %u FCLK %u DCF %u MHz (memPostDs %u fclkPostDs %u) act %u/%u pcie %u/%u "
		    "busy %u T %u/%u/%u C P %u W d3 %u/%u pm %u/%u pmcsr 0x%x frames %llu otg 0x%llx hubp 0x%llx vmf 0x%llx",
		    smuMetricsCalls_, out->uptime_us / 1000, x.clk[0], x.clk[1], x.clk[2], x.clk[3], x.clk[11], x.memclkPostDs,
		    x.fclkPostDs, x.gfxActivity, x.uclkActivity, x.pcieRate, x.pcieWidth, x.pcieBusy, x.temp[0], x.temp[1],
		    x.temp[4], x.socketPower, x.d3Entry[0] + x.d3Entry[1] + x.d3Entry[2] + x.d3Entry[3],
		    x.d3Exit[0] + x.d3Exit[1] + x.d3Exit[2] + x.d3Exit[3], out->pci_pm_state, out->drv_pm_state, out->pmcsr,
		    out->scan[1], out->scan[2], out->scan[4], out->scan[8]);
	} else {
		LOG("tm %u: t %llu ms SMU metrics %s resp 0x%x; pm %u/%u pmcsr 0x%x frames %llu", smuMetricsCalls_,
		    out->uptime_us / 1000, smu13::statusName(out->status), out->resp, out->pci_pm_state, out->drv_pm_state,
		    out->pmcsr, out->scan[1]);
		if (mmio_ && smuMbOk_) {   // answer 027-2: wedged or delayed? raw MP1 RESP now, again 100 ms later, + the DCHUB state
			// read-only: RESP now and 100 ms later (no new message, no retry)
			const uint32_t r0 = rreg32(smuMb_.respDw);
			IOSleep(100);
			const uint32_t r1 = rreg32(smuMb_.respDw);
			uint32_t compbuf = 0, det0 = 0, dram = 0;
			if (dcnRegs_ && dcnRegs_->ok) {
				compbuf = rreg32(dcnRegs_->dw[dcn32::DCHUBBUB_COMPBUF_CTRL]);
				det0 = rreg32(dcnRegs_->dw[dcn32::DCHUBBUB_DET0_CTRL]);
				dram = rreg32(dcnRegs_->dw[dcn32::DCHUBBUB_ARB_DRAM_STATE_CNTL]);
			}
			LOG("tm %u: after the failure: MP1_C2PMSG_90 (RESP) 0x%08x, +100 ms 0x%08x; COMPBUF_CTRL 0x%08x DET0_CTRL "
			    "0x%08x ARB_DRAM_STATE_CNTL 0x%08x", smuMetricsCalls_, r0, r1, compbuf, det0, dram);
		}
	}
	return kIOReturnSuccess;
}
