// SPDX-License-Identifier: MIT
// RDNA3Graphics — MMHUB 3.0.0 user VM for VCN (task 031). See mmhub3.hpp.
#include "mmhub3.hpp"

#include "gpuvm.hpp"

namespace rdna3 {
namespace mmhub3 {

static_assert(kFirstVmid == gpuvm::kFirstVmid && kLastVmid == gpuvm::kFirstVmid + gpuvm::kNumVmids - 1,
              "MMHUB mirrors exactly the GFXHUB user VMIDs");

bool regsFrom(uint32_t base0, Regs *out)
{
	if (!out || !base0 || base0 > 0xFFFFFFFFu - 0x1000u)
		return false;
	Regs &r = *out;
	r = Regs{};
	r.base0 = base0;
	r.l2Cntl = base0 + kLocL2Cntl;
	r.l2Cntl2 = base0 + kLocL2Cntl2;
	r.l2Cntl3 = base0 + kLocL2Cntl3;
	r.l2Status = base0 + kLocL2Status;
	r.l2Cntl4 = base0 + kLocL2Cntl4;
	r.l2Cntl5 = base0 + kLocL2Cntl5;
	r.faultCntl2 = base0 + kLocFaultCntl2;
	r.faultStatus = base0 + kLocFaultStatus;
	r.faultAddrLo = base0 + kLocFaultAddrLo;
	r.faultAddrHi = base0 + kLocFaultAddrHi;
	r.faultDefLo = base0 + kLocFaultDefLo;
	r.faultDefHi = base0 + kLocFaultDefHi;
	for (uint32_t i = 0; i < kIdentityRegs; i++)
		r.identity[i] = base0 + kLocIdentity0 + i;
	r.cid2 = base0 + kLocCid2;
	r.tlbCntl = base0 + kLocTlbCntl;
	r.sysDefLsb = base0 + kLocSysDefLsb;
	r.sysDefMsb = base0 + kLocSysDefMsb;
	r.eng17Req = base0 + kLocEng0Req + kFlushEngine;
	r.eng17Ack = base0 + kLocEng0Ack + kFlushEngine;
	r.semLo = base0 + kLocEng0Sem;
	r.semHi = base0 + kLocEng17Sem;
	return true;
}

uint32_t rd(const RegIo &io, const Regs &r, uint32_t dw, Report *rep)
{
	if (isSem(r, dw)) {
		if (rep) rep->semRefused++;
		return 0;
	}
	if (rep) rep->reads++;
	return io.rreg(io.ctx, dw);
}

void wr(const RegIo &io, const Regs &r, uint32_t dw, uint32_t v, Report *rep)
{
	if (isSem(r, dw)) {
		if (rep) rep->semRefused++;
		return;
	}
	if (rep) rep->writes++;
	io.wreg(io.ctx, dw, v);
}

static uint32_t hubDw(const Regs &r, uint32_t which)
{
	switch (which) {
	case kHFaultDefLo: return r.faultDefLo;
	case kHFaultDefHi: return r.faultDefHi;
	case kHSysDefLsb: return r.sysDefLsb;
	case kHSysDefMsb: return r.sysDefMsb;
	case kHTlbCntl: return r.tlbCntl;
	case kHL2Cntl: return r.l2Cntl;
	case kHL2Cntl3: return r.l2Cntl3;
	case kHL2Cntl4: return r.l2Cntl4;
	case kHL2Cntl5: return r.l2Cntl5;
	default: return which >= kHId0 && which <= kHId5 ? r.identity[which - kHId0] : 0;
	}
}

uint32_t hubWant(uint32_t which, uint32_t cur, const EnableCfg &cfg)
{
	switch (which) {
	case kHFaultDefLo: return (uint32_t)(cfg.faultPagePa >> 12);
	case kHFaultDefHi: return (uint32_t)(cfg.faultPagePa >> 44);
	case kHSysDefLsb: return (uint32_t)(cfg.sysDefaultPa >> 12);
	case kHSysDefMsb: return (uint32_t)(cfg.sysDefaultPa >> 44);
	case kHTlbCntl: return gpuvm::hubTlbCntl(cur);
	case kHL2Cntl: return mmL2Cntl(cur);
	case kHL2Cntl3: return gpuvm::kL2Cntl3;
	case kHL2Cntl4: return gpuvm::kL2Cntl4;
	case kHL2Cntl5: return gpuvm::kL2Cntl5;
	default: return which >= kHId0 && which <= kHId5 ? gpuvm::kIdentityValue[which - kHId0] : cur;
	}
}

int enable(const RegIo &io, const Regs &r, const EnableCfg &cfg, Saved *sv, Report *rep)
{
	if (!io.valid() || !sv || !rep || !r.base0 || !cfg.faultPagePa || (cfg.faultPagePa & 4095) || !cfg.sysDefaultPa ||
	    (cfg.sysDefaultPa & 4095)) {
		if (rep) rep->why = "arguments";
		return kErrArgs;
	}
	*sv = Saved{};
	const uint32_t w0 = rep->writes;
	// save everything first (no write before the whole picture is known)
	for (uint32_t i = 0; i < kHubRegs; i++)
		sv->hub[i] = rd(io, r, hubDw(r, i), rep);
	for (uint32_t e = 0; e < kEngines; e++) {
		sv->range[2 * e] = rd(io, r, engRangeLo(r, e), rep);
		sv->range[2 * e + 1] = rd(io, r, engRangeLo(r, e) + 1, rep);
	}
	for (uint32_t v = kFirstVmid; v <= kLastVmid; v++) {
		sv->ctxCntl[v] = rd(io, r, ctxCntl(r, v), rep);
		for (uint32_t k = 0; k < 2; k++) {
			sv->ctxBase[v][k] = rd(io, r, ctxBaseLo(r, v) + k, rep);
			sv->ctxStart[v][k] = rd(io, r, ctxStartLo(r, v) + k, rep);
			sv->ctxEnd[v][k] = rd(io, r, ctxEndLo(r, v) + k, rep);
		}
	}
	sv->valid = true;
	// write only what differs, in kHubRegs order, read back
	for (uint32_t i = 0; i < kHubRegs; i++) {
		const uint32_t want = hubWant(i, sv->hub[i], cfg);
		if (want == sv->hub[i])
			continue;
		wr(io, r, hubDw(r, i), want, rep);
		if (rd(io, r, hubDw(r, i), rep) != want) {
			rep->enableWrites += rep->writes - w0;
			rep->why = "hub readback";
			return kErrReadback;
		}
	}
	wr(io, r, r.l2Cntl2, gpuvm::kL2Cntl2Invalidate, rep);   // INVALIDATE_ALL_L1_TLBS | INVALIDATE_L2_CACHE (trigger)
	for (uint32_t e = 0; e < kEngines; e++) {               // mmhub_v3_0_program_invalidation
		if (sv->range[2 * e] != gpuvm::kInvRangeLo)
			wr(io, r, engRangeLo(r, e), gpuvm::kInvRangeLo, rep);
		if (sv->range[2 * e + 1] != gpuvm::kInvRangeHi)
			wr(io, r, engRangeLo(r, e) + 1, gpuvm::kInvRangeHi, rep);
	}
	rep->enableWrites += rep->writes - w0;
	rep->why = nullptr;
	return kOk;
}

int programVmid(const RegIo &io, const Regs &r, uint32_t vmid, uint64_t rootPde, Saved *sv, Report *rep)
{
	if (!vmidOk(vmid))
		return kErrVmid;
	if (!io.valid() || !sv || !sv->valid || !rep || !(rootPde & 1))
		return !sv || !sv->valid ? kErrNotSaved : kErrArgs;
	const uint32_t w0 = rep->writes;
	sv->ctxTouched[vmid] = true;
	wr(io, r, ctxBaseLo(r, vmid), (uint32_t)rootPde, rep);
	wr(io, r, ctxBaseLo(r, vmid) + 1, (uint32_t)(rootPde >> 32), rep);
	wr(io, r, ctxStartLo(r, vmid), gpuvm::kPtStartLo, rep);
	wr(io, r, ctxStartLo(r, vmid) + 1, gpuvm::kPtStartHi, rep);
	wr(io, r, ctxEndLo(r, vmid), gpuvm::kPtEndLo, rep);
	wr(io, r, ctxEndLo(r, vmid) + 1, gpuvm::kPtEndHi, rep);
	const uint32_t before = rd(io, r, ctxCntl(r, vmid), rep);
	const uint32_t want = gpuvm::ctxCntl(before);
	wr(io, r, ctxCntl(r, vmid), want, rep);
	rep->vmidWrites += rep->writes - w0;
	return rd(io, r, ctxCntl(r, vmid), rep) == want && rd(io, r, ctxBaseLo(r, vmid), rep) == (uint32_t)rootPde
	           ? kOk
	           : kErrReadback;
}

int flush(const RegIo &io, const Regs &r, uint32_t vmid, uint32_t ackTimeoutUs, Report *rep)
{
	if (!vmidOk(vmid))
		return kErrVmid;
	if (!io.valid() || !rep || !ackTimeoutUs)
		return kErrArgs;
	rep->flushes++;
	bool acked = false;
	for (int attempt = 0; attempt < 2 && !acked; attempt++) {
		if (attempt)
			rep->flushRetries++;
		wr(io, r, r.eng17Req, gpuvm::invReq(vmid), rep);
		uint32_t us = 0;
		while (!(acked = (rd(io, r, r.eng17Ack, rep) & kAckMask & (1u << vmid)) != 0) && us < ackTimeoutUs) {
			io.udelay(io.ctx, us < 1000 ? 1 : 10);
			us += us < 1000 ? 1 : 10;
		}
		if (us > rep->flushMaxUs)
			rep->flushMaxUs = us;
	}
	// Linux (gmc_v11_0_flush_gpu_tlb, MMHUB): additional private invalidation, then a read-back
	const uint32_t c = rd(io, r, r.cid2, rep);
	wr(io, r, r.cid2, c | kCid2PrivateInvalidation, rep);
	(void)rd(io, r, r.cid2, rep);
	if (!acked) {
		rep->flushTimeouts++;
		return kErrAckTimeout;
	}
	return kOk;
}

int restore(const RegIo &io, const Regs &r, Saved *sv, Report *rep)
{
	if (!io.valid() || !rep)
		return kErrArgs;
	if (!sv || !sv->valid)
		return kErrNotSaved;
	const uint32_t w0 = rep->writes;
	for (uint32_t v = kFirstVmid; v <= kLastVmid; v++) {
		if (!sv->ctxTouched[v])
			continue;
		wr(io, r, ctxCntl(r, v), sv->ctxCntl[v], rep);   // disabled (or as it was) before its tables move
		for (uint32_t k = 0; k < 2; k++) {
			wr(io, r, ctxBaseLo(r, v) + k, sv->ctxBase[v][k], rep);
			wr(io, r, ctxStartLo(r, v) + k, sv->ctxStart[v][k], rep);
			wr(io, r, ctxEndLo(r, v) + k, sv->ctxEnd[v][k], rep);
		}
		sv->ctxTouched[v] = false;
	}
	for (uint32_t e = kEngines; e-- > 0;) {
		if (rd(io, r, engRangeLo(r, e) + 1, rep) != sv->range[2 * e + 1])
			wr(io, r, engRangeLo(r, e) + 1, sv->range[2 * e + 1], rep);
		if (rd(io, r, engRangeLo(r, e), rep) != sv->range[2 * e])
			wr(io, r, engRangeLo(r, e), sv->range[2 * e], rep);
	}
	bool ok = true;
	for (uint32_t i = kHubRegs; i-- > 0;) {
		const uint32_t dw = hubDw(r, i);
		if (rd(io, r, dw, rep) == sv->hub[i])
			continue;
		wr(io, r, dw, sv->hub[i], rep);
		ok &= rd(io, r, dw, rep) == sv->hub[i];
	}
	wr(io, r, r.l2Cntl2, gpuvm::kL2Cntl2Invalidate, rep);
	rep->restoreWrites += rep->writes - w0;
	sv->valid = false;
	rep->why = ok ? nullptr : "restore readback";
	return ok ? kOk : kErrReadback;
}

Fault decodeFault(uint32_t status, uint32_t addrLo, uint32_t addrHi)
{
	Fault f{};
	f.status = status;
	f.addrLo = addrLo;
	f.addrHi = addrHi;
	f.any = status != 0;
	f.more = status & 0x1u;
	f.walker = (status >> 1) & 0x7u;
	f.permission = (status >> 4) & 0xFu;
	f.mapping = (status >> 8) & 0x1u;
	f.cid = (status >> 9) & 0x1FFu;
	f.rw = (status >> 18) & 0x1u;
	f.atomic = (status >> 19) & 0x1u;
	f.vmid = (status >> 20) & 0xFu;
	f.addr = ((uint64_t)(addrHi & 0xFu) << 44) | ((uint64_t)addrLo << 12);
	return f;
}

Fault readFault(const RegIo &io, const Regs &r, Report *rep)
{
	const uint32_t s = rd(io, r, r.faultStatus, rep);
	const uint32_t lo = rd(io, r, r.faultAddrLo, rep);
	const uint32_t hi = rd(io, r, r.faultAddrHi, rep);
	return decodeFault(s, lo, hi);
}

const char *rcName(int rc)
{
	switch (rc) {
	case kOk: return "ok";
	case kErrArgs: return "arguments";
	case kErrReadback: return "readback";
	case kErrNotSaved: return "not-saved";
	case kErrVmid: return "vmid-out-of-range";
	case kErrAckTimeout: return "ack-timeout";
	default: return "?";
	}
}

}  // namespace mmhub3
}  // namespace rdna3
