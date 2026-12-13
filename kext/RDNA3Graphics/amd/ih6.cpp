// SPDX-License-Identifier: MIT
// RDNA3Graphics — OSSSYS IH 6.0 ring 0 (see ih6.hpp).
#include "ih6.hpp"

namespace rdna3 {
namespace ih6 {

namespace {
struct W {
	const RegIo &io;
	uint32_t n = 0;
	void operator()(uint32_t dw, uint32_t v)
	{
		io.wreg(io.ctx, dw, v);
		n++;
	}
};

uint32_t orderBase2(uint32_t v)  // order_base_2(): ceil(log2(v))
{
	uint32_t o = 0;
	while ((1u << o) < v && o < 31) o++;
	return o;
}
}  // namespace

void readAperture(const RegIo &io, const ApertureRegs &a, uint64_t mcLo, uint64_t mcHiExcl, Aperture *out)
{
	const uint32_t dws[12] = {a.fbLocationBase, a.fbLocationTop, a.agpBase, a.agpBot, a.agpTop, a.sysApertureLow,
	                          a.sysApertureHigh, a.sysDefaultLsb, a.sysDefaultMsb, a.mxL1TlbCntl, a.vmContext0Cntl,
	                          a.vmL2Cntl};
	*out = Aperture{};
	for (int i = 0; i < 12; i++)
		out->raw[i] = dws[i] ? io.rreg(io.ctx, dws[i]) : 0;
	out->fbStart = (uint64_t)(out->raw[0] & 0x00FFFFFFu) << 24;
	out->fbEnd = ((uint64_t)(out->raw[1] & 0x00FFFFFFu) << 24) | 0xFFFFFFull;
	out->sysLow = (uint64_t)(out->raw[5] & 0x3FFFFFFFu) << 18;
	out->sysHigh = ((uint64_t)(out->raw[6] & 0x3FFFFFFFu) << 18) | 0x3FFFFull;
	const uint64_t last = mcHiExcl - 1;
	out->covered = mcHiExcl > mcLo && out->fbStart <= out->fbEnd && out->sysLow <= out->sysHigh &&
	               mcLo >= out->fbStart && last <= out->fbEnd && mcLo >= out->sysLow && last <= out->sysHigh;
}

uint32_t rbCntlValue(uint32_t v, uint32_t ringSize, bool msi)
{
	v = (v & ~kRbCntlMcSpaceMask) | (kMcSpaceVmid0 << kRbCntlMcSpaceShift);
	v |= kRbCntlWptrOverflowClear;
	v |= kRbCntlWptrOverflowEnable;
	v = (v & ~kRbCntlRbSizeMask) | ((orderBase2(ringSize / 4) << kRbCntlRbSizeShift) & kRbCntlRbSizeMask);
	v |= kRbCntlWptrWritebackEnable;
	v |= kRbCntlMcSnoop;
	v &= ~kRbCntlMcRo;
	v &= ~kRbCntlMcVmidMask;
	v = msi ? (v | kRbCntlRptrRearm) : (v & ~kRbCntlRptrRearm);
	return v;
}

int init(const RegIo &io, const Regs &r, const Layout &l, const Aperture &ap, const MemZero &mz, bool msi,
         InitResult *res)
{
	InitResult tmp{};
	if (!res) res = &tmp;
	*res = InitResult{};
	res->ap = ap;
	if (!io.valid() || !l.fbBase || (l.ringOff & 0xFF) || l.ringSize < 4096 || (l.ringSize & (l.ringSize - 1)) ||
	    (l.wptrOff & 3) || (l.wptrOff + 4 > l.ringOff && l.wptrOff < l.ringOff + l.ringSize))
		return res->status = kErrArgs;
	res->ringMc = l.fbBase + l.ringOff;
	res->wptrMc = l.fbBase + l.wptrOff;
	res->rbCntlBefore = io.rreg(io.ctx, r.rbCntl);
	if (!ap.covered)
		return res->status = kErrAperture;
	// ring + wptr shadow start out zeroed (dma_alloc_coherent / amdgpu_wb_get semantics)
	if (mz.zero && (!mz.zero(mz.ctx, l.ringOff, l.ringSize) || !mz.zero(mz.ctx, l.wptrOff, 4)))
		return res->status = kErrMem;

	W w{io};
	// toggle_interrupts(false)
	uint32_t v = io.rreg(io.ctx, r.rbCntl);
	v &= ~(kRbCntlRbEnable | kRbCntlEnableIntr);
	w(r.rbCntl, v);
	w(r.rbRptr, 0);
	w(r.rbWptr, 0);
	// enable_ring(ih0)
	w(r.rbBase, (uint32_t)(res->ringMc >> 8));
	w(r.rbBaseHi, (uint32_t)((res->ringMc >> 40) & 0xff));
	v = rbCntlValue(io.rreg(io.ctx, r.rbCntl), l.ringSize, msi);
	res->rbCntlWritten = v;
	w(r.rbCntl, v);
	w(r.rbWptrAddrLo, (uint32_t)res->wptrMc);
	w(r.rbWptrAddrHi, (uint32_t)(res->wptrMc >> 32) & 0xFFFF);
	w(r.rbWptr, 0);
	w(r.rbRptr, 0);
	w(r.doorbellRptr, 0);   // ih_v6_0_doorbell_rptr(): use_doorbell = false -> ENABLE 0
	// storm / flood control
	w(r.stormClientListCntl, io.rreg(io.ctx, r.stormClientListCntl) | kStormClient18);
	w(r.intFloodCntl, io.rreg(io.ctx, r.intFloodCntl) | kFloodCntlEnable);
	w(r.msiStormCtrl, (io.rreg(io.ctx, r.msiStormCtrl) & ~kMsiStormDelayMask) | kMsiStormDelay);
	// toggle_interrupts(true), ring 0
	v = io.rreg(io.ctx, r.rbCntl);
	v |= kRbCntlRbEnable;
	v &= ~kRbCntlWptrOverflowClear;
	w(r.rbCntl, v);
	v |= kRbCntlWptrOverflowClear;
	w(r.rbCntl, v);
	v &= ~kRbCntlWptrOverflowClear;
	v |= kRbCntlEnableIntr;
	w(r.rbCntl, v);
	// force_update_wptr_for_self_int(adev, 0, 8, true)
	uint32_t c2 = io.rreg(io.ctx, r.ihCntl2), r1 = io.rreg(io.ctx, r.rbCntlRing1);
	c2 = (c2 & ~kCntl2SelfIvTimeoutMask) | (kSelfIvTimeout & kCntl2SelfIvTimeoutMask);
	c2 |= kCntl2SelfIvEnable;
	r1 = (r1 & ~kRing1UsedIntThresholdMask) | ((kSelfIvThreshold << 12) & kRing1UsedIntThresholdMask);
	w(r.rbCntlRing1, r1);
	w(r.ihCntl2, c2);
	res->writes = w.n;

	res->rbCntlAfter = io.rreg(io.ctx, r.rbCntl);
	res->rbBaseAfter = io.rreg(io.ctx, r.rbBase);
	res->rbBaseHiAfter = io.rreg(io.ctx, r.rbBaseHi);
	res->wptrAddrLoAfter = io.rreg(io.ctx, r.rbWptrAddrLo);
	res->wptrAddrHiAfter = io.rreg(io.ctx, r.rbWptrAddrHi);
	res->doorbellRptrAfter = io.rreg(io.ctx, r.doorbellRptr);
	res->rptrAfter = io.rreg(io.ctx, r.rbRptr);
	res->wptrAfter = io.rreg(io.ctx, r.rbWptr);
	res->ihCntlAfter = io.rreg(io.ctx, r.ihCntl);
	res->ihCntl2After = io.rreg(io.ctx, r.ihCntl2);
	res->stormAfter = io.rreg(io.ctx, r.stormClientListCntl);
	res->floodAfter = io.rreg(io.ctx, r.intFloodCntl);
	res->msiStormAfter = io.rreg(io.ctx, r.msiStormCtrl);
	if (!(res->rbCntlAfter & kRbCntlRbEnable) || !(res->rbCntlAfter & kRbCntlEnableIntr) ||
	    res->rbBaseAfter != (uint32_t)(res->ringMc >> 8))
		return res->status = kErrReadback;
	return res->status = kOk;
}

uint32_t disable(const RegIo &io, const Regs &r)
{
	W w{io};
	// force_update_wptr_for_self_int(adev, 0, 8, false)
	uint32_t c2 = io.rreg(io.ctx, r.ihCntl2), r1 = io.rreg(io.ctx, r.rbCntlRing1);
	c2 = (c2 & ~kCntl2SelfIvTimeoutMask) | (kSelfIvTimeout & kCntl2SelfIvTimeoutMask);
	c2 &= ~kCntl2SelfIvEnable;
	r1 = (r1 & ~kRing1UsedIntThresholdMask) | ((kSelfIvThreshold << 12) & kRing1UsedIntThresholdMask);
	w(r.rbCntlRing1, r1);
	w(r.ihCntl2, c2);
	// toggle_interrupts(false)
	uint32_t v = io.rreg(io.ctx, r.rbCntl);
	v &= ~(kRbCntlRbEnable | kRbCntlEnableIntr);
	w(r.rbCntl, v);
	w(r.rbRptr, 0);
	w(r.rbWptr, 0);
	io.mdelay(io.ctx, 1);
	return w.n;
}

uint32_t ackAll(const RegIo &io, const Regs &r, uint32_t ringSize, uint32_t *wptrOut)
{
	const uint32_t mask = ringSize - 1;
	const uint32_t wptr = io.rreg(io.ctx, r.rbWptr);
	uint32_t rptr = io.rreg(io.ctx, r.rbRptr) & kRbOffsetMask & mask;
	const uint32_t w = wptr & kRbOffsetMask & mask;   // IH_RB_WPTR.OFFSET (bytes); bit 0 = RB_OVERFLOW
	if (wptrOut) *wptrOut = wptr;
	if (wptr & kRbWptrOverflow) {
		// ih_v6_0_get_wptr(): restart after the last not overwritten vector, pulse WPTR_OVERFLOW_CLEAR
		rptr = (w + kIvEntrySize) & mask;
		uint32_t c = io.rreg(io.ctx, r.rbCntl) | kRbCntlWptrOverflowClear;
		io.wreg(io.ctx, r.rbCntl, c);
		io.wreg(io.ctx, r.rbCntl, c & ~kRbCntlWptrOverflowClear);
	}
	const uint32_t bytes = (w - rptr) & mask;
	io.wreg(io.ctx, r.rbRptr, w);   // ih_v6_0_set_rptr(): consume everything up to wptr
	return bytes / kIvEntrySize;
}

bool StormGuard::onIrq(uint64_t nowNs)
{
	if (tripped)
		return false;
	if (!windowStartNs || nowNs < windowStartNs || nowNs - windowStartNs >= 1000000000ull) {
		windowStartNs = nowNs ? nowNs : 1;
		inWindow = 0;
	}
	inWindow++;
	if (inWindow > maxPerWindow)
		maxPerWindow = inWindow;
	if (inWindow > limit) {
		tripped = true;
		return false;
	}
	return true;
}

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrArgs: return "bad-args";
	case kErrAperture: return "aperture_not_programmed";
	case kErrMem: return "vram-zero-failed";
	case kErrReadback: return "readback-mismatch";
	default: return "?";
	}
}

}  // namespace ih6
}  // namespace rdna3
