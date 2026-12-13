// SPDX-License-Identifier: MIT
// RDNA3Graphics — GFXHUB 3.0 VMID0 aperture check / subset programming. See gfxhub3.hpp.
#include "gfxhub3.hpp"

namespace rdna3 {
namespace gfxhub3 {

void dump(const RegIo &io, const Regs &r, State *out)
{
	const uint32_t *dws = &r.fbLocationBase;
	*out = State{};
	for (unsigned i = 0; i < kRegCount; i++)
		out->raw[i] = dws[i] ? io.rreg(io.ctx, dws[i]) : 0;
	out->fbStart = (uint64_t)(out->raw[kIdxFbBase] & kFbMask) << 24;
	out->fbEnd = ((uint64_t)(out->raw[kIdxFbTop] & kFbMask) << 24) | 0xFFFFFFull;
	out->fbOffset = (uint64_t)(out->raw[kIdxFbOffset] & kFbMask) << 24;
	out->sysLow = (uint64_t)(out->raw[kIdxSysLow] & kSysApertureMask) << 18;
	out->sysHigh = ((uint64_t)(out->raw[kIdxSysHigh] & kSysApertureMask) << 18) | 0x3FFFFull;
	out->defaultPa = (((uint64_t)(out->raw[kIdxDefMsb] & kDefaultMsbMask) << 32) | out->raw[kIdxDefLsb]) << 12;
	out->l1TlbEnabled = (out->raw[kIdxTlb] & kTlbEnableL1) != 0;
	out->systemAccessMode = (out->raw[kIdxTlb] & kTlbSystemAccessModeMask) >> kTlbSystemAccessModeShift;
	out->ctx0Enabled = (out->raw[kIdxCtx0Cntl] & kCtx0Enable) != 0;
	out->fbValid = (out->raw[kIdxFbBase] & kFbMask) != 0 && out->fbStart <= out->fbEnd;
	out->covered = out->fbValid && out->sysLow <= out->fbStart && out->fbEnd <= out->sysHigh && out->l1TlbEnabled;
}

bool rangeCovered(const State &s, uint64_t mcLo, uint64_t mcHiExcl)
{
	if (mcHiExcl <= mcLo || !s.fbValid)
		return false;
	const uint64_t last = mcHiExcl - 1;
	return mcLo >= s.fbStart && last <= s.fbEnd && mcLo >= s.sysLow && last <= s.sysHigh;
}

SubsetValues subsetValues(const State &s, uint64_t scratchMc)
{
	SubsetValues v{};
	// amdgpu_gmc_set_agp_default(): agp_start = 0xffffffffffff, agp_end = 0
	const uint64_t agpStart = 0xFFFFFFFFFFFFull, agpEnd = 0;
	v.agpBase = 0;
	v.agpBot = (uint32_t)(agpStart >> 24);
	v.agpTop = (uint32_t)(agpEnd >> 24);
	const uint64_t lo = s.fbStart < agpStart ? s.fbStart : agpStart;
	const uint64_t hi = s.fbEnd > agpEnd ? s.fbEnd : agpEnd;
	v.sysLow = (uint32_t)(lo >> 18);
	v.sysHigh = (uint32_t)(hi >> 18);
	// amdgpu_gmc_vram_mc2pa(mem_scratch.gpu_addr)
	const uint64_t pa = scratchMc - s.fbStart + s.fbOffset;
	v.defLsb = (uint32_t)(pa >> 12);
	v.defMsb = (uint32_t)(pa >> 44);
	// gfxhub_v3_0_init_tlb_regs()
	uint32_t t = s.raw[kIdxTlb];
	t |= kTlbEnableL1;
	t = (t & ~kTlbSystemAccessModeMask) | (3u << kTlbSystemAccessModeShift);
	t |= kTlbAdvancedDriverModel;
	t &= ~kTlbUnmappedAccess;
	t &= ~kTlbEcoBitsMask;
	t = (t & ~kTlbMtypeMask) | (kMtypeUc << kTlbMtypeShift);
	v.tlb = t;
	// gfxhub_v3_0_init_cache_regs()
	uint32_t c = s.raw[kIdxL2Cntl];
	c |= kL2CntlEnableCache;
	c &= ~kL2CntlFragProc;
	c |= kL2CntlDefaultPageOut;
	c &= ~kL2CntlPde0TagGen;
	c &= ~kL2CntlPdeFaultClass;
	c = (c & ~kL2CntlCtx1IdentityMask) | (1u << kL2CntlCtx1IdentityShift);
	c &= ~kL2CntlIdentityFragMask;
	v.l2Cntl = c;
	v.l2Cntl2 = s.raw[kIdxL2Cntl2] | kL2Cntl2InvalidateL1 | kL2Cntl2InvalidateL2;
	// gmc.translate_further is never set by gmc_v11_0 -> BANK_SELECT 9, L2_CACHE_BIGK_FRAGMENT_SIZE 6
	v.l2Cntl3 = (kL2Cntl3Default & ~kL2Cntl3BankSelectMask & ~kL2Cntl3BigkMask) | 9u | (6u << kL2Cntl3BigkShift);
	v.l2Cntl4 = kL2Cntl4Default & ~kL2Cntl4PdePhys & ~kL2Cntl4PtePhys;
	v.l2Cntl5 = kL2Cntl5Default & ~kL2Cntl5SmallkMask;
	return v;
}

int ensureAperture(const RegIo &io, const Regs &r, uint64_t scratchMc, ProgramResult *res)
{
	if (!res)
		return kErrArgs;
	*res = ProgramResult{};
	if (!io.valid() || !r.fbLocationBase || !r.sysApertureLow || !r.mxL1TlbCntl) {
		res->status = kErrArgs;
		return res->status;
	}
	dump(io, r, &res->before);
	res->after = res->before;
	if (res->before.covered) {
		res->status = kOk;
		return res->status;
	}
	if (!res->before.fbValid) {
		res->status = kErrFb;
		return res->status;
	}
	if ((scratchMc & 0xFFF) || scratchMc < res->before.fbStart || scratchMc + 0x1000 - 1 > res->before.fbEnd) {
		res->status = kErrScratch;
		return res->status;
	}
	const SubsetValues v = subsetValues(res->before, scratchMc);
	struct W {
		unsigned idx;
		uint32_t val;
	};
	// upstream order: system aperture regs -> TLB -> L2 cache regs
	const W ws[] = {
	    {kIdxAgpBase, v.agpBase}, {kIdxAgpBot, v.agpBot},     {kIdxAgpTop, v.agpTop},     {kIdxSysLow, v.sysLow},
	    {kIdxSysHigh, v.sysHigh}, {kIdxDefLsb, v.defLsb},     {kIdxDefMsb, v.defMsb},     {kIdxTlb, v.tlb},
	    {kIdxL2Cntl, v.l2Cntl},   {kIdxL2Cntl2, v.l2Cntl2},   {kIdxL2Cntl3, v.l2Cntl3},   {kIdxL2Cntl4, v.l2Cntl4},
	    {kIdxL2Cntl5, v.l2Cntl5},
	};
	const uint32_t *dws = &r.fbLocationBase;
	for (const W &w : ws) {
		if (!dws[w.idx])
			continue;
		io.wreg(io.ctx, dws[w.idx], w.val);
		res->written[w.idx] = w.val;
		res->writtenMask |= 1u << w.idx;
		res->writes++;
	}
	dump(io, r, &res->after);
	res->status = res->after.covered ? kProgrammed : kErrReadback;
	return res->status;
}

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "already_covered";
	case kProgrammed: return "programmed";
	case kErrArgs: return "bad_args";
	case kErrFb: return "fb_location_not_programmed";
	case kErrScratch: return "scratch_outside_fb";
	case kErrReadback: return "not_covered_after_programming";
	default: return "unknown";
	}
}

}  // namespace gfxhub3
}  // namespace rdna3
