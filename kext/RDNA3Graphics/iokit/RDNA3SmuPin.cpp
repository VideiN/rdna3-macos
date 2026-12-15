// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 026 Stage R (answer 026-3): the SMU side of a lit display, and its telemetry.
//   runPcieFreeze()  R-b every LCLK level frozen to one (gen, lanes), right after the SMU setup (task 046), on every
//                boot whose SMU setup succeeded (-rdna3-nopciefreeze skips it). Published as RDNA3PcieFreeze.
//   runSmuPin()  R-a UCLK / FCLK hard minimum = top DPM level (-rdna3-nosmupin skips it). Stage E runs only when R-a
//                answered OK (smuPinOk_; RDNA3Dcn32.cpp falls back to Stage D otherwise). Published as RDNA3SmuPin.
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

// Task 046: called by runPspAutoload right after runSmuSetup (EnableAllSmuFeatures), while the driver table still holds
// the COMBO_PPTABLE and before any engine starts, so PMFW cannot retrain the link (a riser) during the bring-up.
void RDNA3Graphics::runPcieFreeze()
{
	smu13::PcieLevels lv{};
	smu13::PcieFreeze f{};
	uint8_t *combo = nullptr;
	bool read = false;
	const char *why;
	pcieFreezeFailed_ = false;
	if (bootArg("-rdna3-nopciefreeze")) {
		why = "skipped (boot-arg -rdna3-nopciefreeze)";
	} else if (!smuSetupOk_ || !smuMbOk_ || !smuLock_) {
		why = "skipped: SMU setup not ok in this boot";
	} else if (!(combo = static_cast<uint8_t *>(IOMalloc(smu13::kPpReadBytes)))) {
		why = "out of memory";
	} else {
		read = readVramIndirect(regs::kSmuDriverTableVramOffset, reinterpret_cast<uint32_t *>(combo), smu13::kPpReadBytes);
		smu13::parsePcie(read ? combo : nullptr, read ? smu13::kPpReadBytes : 0, &lv);
		if (lv.status != smu13::kPcieOk) {
			why = "not sent: PPTable PCIe levels did not parse";
		} else {
			const RegIo io = makeIo();
			IOLockLock(smuLock_);
			smu13::freezePcie(io, smuMb_, lv, smu13::kDefaultTimeoutUs, &f);
			IOLockUnlock(smuLock_);
			pcieFreezeFailed_ = !f.sent;
			why = f.sent ? "ok" : (f.why ? f.why : smu13::pinStatusName(f.status));
			if (f.sent) {
				smuPinBits_ |= RDNA3_SMU_PIN_PCIE;
				pcieGen_ = lv.freezeGen;
				pcieLanes_ = lv.freezeLanes;
			}
		}
	}
	LOG("pciefreeze: PPTable fmt %u rev %u size %u: %s, %u LCLK levels (gen/lanes/MHz %u/%u/%u %u/%u/%u %u/%u/%u)",
	    lv.formatRev, lv.tableRev, lv.tableSize, read ? smu13::pcieStatusName(lv.status) : "not read", lv.n, lv.gen[0],
	    lv.lanes[0], lv.lclk[0], lv.gen[1], lv.lanes[1], lv.lclk[1], lv.gen[2], lv.lanes[2], lv.lclk[2]);
	OSDictionary *d = OSDictionary::withCapacity(16);
	OSArray *msgs = OSArray::withCapacity(smu13::kMaxPcieMsgs);
	for (unsigned l = 0; l < f.n; l++) {
		if (msgs)
			pMsg(msgs, "OverridePcieParameters", smu13::kMsgOverridePcieParameters, f.arg[l], f.r[l]);
		LOG("pciefreeze: OverridePcieParameters level %u arg 0x%08x -> %s resp 0x%x", l, f.arg[l],
		    smu13::statusName(f.r[l].status), f.r[l].resp);
	}
	LOG("pciefreeze done: %s, every level -> gen %u lanes %u", why, pcieGen_, pcieLanes_);
	if (d) {
		pBool(d, "sent", f.sent);
		pStr(d, "why", why);
		pBool(d, "pptable_read", read);
		pStr(d, "parse", read ? smu13::pcieStatusName(lv.status) : "not-read");
		pNum(d, "pptable_format_rev", lv.formatRev);
		pNum(d, "pptable_table_rev", lv.tableRev);
		pNum(d, "pptable_table_size", lv.tableSize);
		pNum(d, "levels", lv.n);
		pNum(d, "freeze_gen", pcieGen_);
		pNum(d, "freeze_lanes", pcieLanes_);
		for (unsigned l = 0; l < smu13::kNumLinkLevels; l++) {   // gen << 24 | lanes << 16 | LCLK MHz
			char k[16];
			snprintf(k, sizeof(k), "level%u", l);
			pHex(d, k, (static_cast<uint32_t>(lv.gen[l]) << 24) | (static_cast<uint32_t>(lv.lanes[l]) << 16) | lv.lclk[l]);
		}
		if (msgs)
			d->setObject("messages_log", msgs);
		setProperty("RDNA3PcieFreeze", d);
		d->release();
	}
	if (msgs)
		msgs->release();
	if (combo)
		IOFree(combo, smu13::kPpReadBytes);
}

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
	smuPinOk_ = false;
	smuPinBits_ &= RDNA3_SMU_PIN_PCIE;   // set by runPcieFreeze
	if (r)
		*r = smu13::PinResult{};
	if (!r) {
		smuPinWhy_ = "out of memory";
	} else if (bootArg("-rdna3-nosmupin")) {
		smuPinWhy_ = "skipped (boot-arg -rdna3-nosmupin): Stage E will not run";
		smuPinBits_ |= RDNA3_SMU_PIN_SKIPPED;
	} else if (!smuSetupOk_ || !smuMbOk_ || !smuLock_) {
		smuPinWhy_ = "skipped: SMU setup not ok in this boot: Stage E will not run";
	} else {
		plan.timeoutUs = smu13::kDefaultTimeoutUs;
		const RegIo io = makeIo();
		IOLockLock(smuLock_);
		smu13::runPin(io, smuMb_, plan, r);
		IOLockUnlock(smuLock_);
		// a failed R-b message still blocks Stage E (SMU error = stop rule); "not sent" does not
		smuPinOk_ = smu13::pinAllowsScanout(*r) && !pcieFreezeFailed_;
		smuPinWhy_ = smuPinOk_ ? ((smuPinBits_ & RDNA3_SMU_PIN_PCIE) ? "ok" : "ok (PCIe freeze not sent, see RDNA3PcieFreeze)")
		             : r->why   ? r->why
		             : pcieFreezeFailed_ ? "OverridePcieParameters failed"
		                                 : smu13::pinStatusName(r->status);
		if (r->uclk.ok) {
			smuPinBits_ |= RDNA3_SMU_PIN_UCLK;
			uclkPinMhz_ = r->uclk.maxMhz;
		}
		if (r->fclk.ok) {
			smuPinBits_ |= RDNA3_SMU_PIN_FCLK;
			fclkPinMhz_ = r->fclk.maxMhz;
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
		pNum(d, "messages", r->messages);
		pNum(d, "mailbox_writes", r->writes);
	}
	pBool(d, "pcie_sent", (smuPinBits_ & RDNA3_SMU_PIN_PCIE) != 0);
	pNum(d, "pcie_freeze_gen", pcieGen_);
	pNum(d, "pcie_freeze_lanes", pcieLanes_);
	d->setObject("messages_log", msgs);
	setProperty("RDNA3SmuPin", d);
	LOG("smupin done: %s (Stage E %s), UCLK %u MHz, FCLK %u MHz, PCIe gen %u lanes %u, bits 0x%x", smuPinWhy_,
	    smuPinOk_ ? "allowed" : "NOT allowed", uclkPinMhz_, fclkPinMhz_, pcieGen_, pcieLanes_, smuPinBits_);
	msgs->release();
	d->release();
	if (r)
		IOFree(r, sizeof(smu13::PinResult));
}

IOReturn RDNA3Graphics::smuMetrics(struct rdna3_smu_sample *out)
{
	if (!out)
		return kIOReturnBadArgument;
	if (!pciLinkAlive())   // task 046: an error, not a sample, so the guard stops the VM
		return kIOReturnNotResponding;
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
