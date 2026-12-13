// SPDX-License-Identifier: MIT
// RDNA3Graphics — GFXHUB 3.0 (GC 11.0.0) VMID0 system-aperture check / minimal programming (freestanding C++17).
//
// Reference: torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/amdgpu/gfxhub_v3_0.c
//   gfxhub_v3_0_gart_enable(): init_gart_aperture_regs (CONTEXT0 PT base/start/end = GART) -> init_system_aperture_regs
//   (AGP_BASE 0, AGP_BOT/TOP, SYSTEM_APERTURE_LOW/HIGH = min/max(fb, agp) >> 18, DEFAULT_ADDR = mc2pa(mem_scratch) >> 12,
//   PROTECTION_FAULT_DEFAULT_ADDR = dummy page, FAULT_CNTL2 retry bits) -> init_tlb_regs (MX_L1_TLB_CNTL) ->
//   init_cache_regs (GCVM_L2_CNTL..5) -> enable_system_domain (CONTEXT0_CNTL) -> identity aperture -> CONTEXT1..15 ->
//   invalidation ranges.
//   amdgpu_gmc_set_agp_default(): agp_start 0xffffffffffff, agp_end 0 (AGP disabled when no AGP aperture is used).
//   amdgpu_gmc_vram_mc2pa(): mc - vram_start + vram_base_offset (gfxhub_v3_0_get_mc_fb_offset: FB_OFFSET << 24).
// Director answer 016 Q1(a)/Q2(a): always dump; if SYSTEM_APERTURE covers [FB_start, FB_end] and
//   MX_L1_TLB_CNTL.ENABLE_L1_TLB == 1 write nothing; otherwise program only the system-aperture subset (AGP disabled,
//   SYSTEM_APERTURE_LOW/HIGH, DEFAULT_ADDR = scratch page, MX_L1_TLB_CNTL, GCVM_L2_CNTL..5); CONTEXT0 stays disabled and
//   no page table exists (every SDMA address used is a VRAM FB MC address inside the aperture). Not written: GART
//   aperture, protection-fault default (no dummy page in system memory), FAULT_CNTL2, identity aperture, CONTEXT1..15,
//   invalidation engines.
#pragma once

#include <stdint.h>

#include "hwio.hpp"

namespace rdna3 {
namespace gfxhub3 {

// gc_11_0_0_sh_mask.h
constexpr uint32_t kFbMask = 0x00FFFFFFu;            // GCMC_VM_FB_LOCATION_BASE/TOP, FB_OFFSET, AGP_*
constexpr uint32_t kSysApertureMask = 0x3FFFFFFFu;   // GCMC_VM_SYSTEM_APERTURE_LOW/HIGH_ADDR.LOGICAL_ADDR
constexpr uint32_t kDefaultMsbMask = 0x0000000Fu;    // ..._DEFAULT_ADDR_MSB.PHYSICAL_PAGE_NUMBER_MSB
constexpr uint32_t kTlbEnableL1 = 0x00000001u;
constexpr uint32_t kTlbSystemAccessModeMask = 0x00000018u, kTlbSystemAccessModeShift = 3;
constexpr uint32_t kTlbUnmappedAccess = 0x00000020u;
constexpr uint32_t kTlbAdvancedDriverModel = 0x00000040u;
constexpr uint32_t kTlbEcoBitsMask = 0x00000780u;
constexpr uint32_t kTlbMtypeMask = 0x00003800u, kTlbMtypeShift = 11;
constexpr uint32_t kMtypeUc = 3;                      // MTYPE_UC (soc21_enum.h)
constexpr uint32_t kCtx0Enable = 0x00000001u;
constexpr uint32_t kL2CntlEnableCache = 0x00000001u, kL2CntlFragProc = 0x00000002u;
constexpr uint32_t kL2CntlPde0TagGen = 0x00000100u, kL2CntlDefaultPageOut = 0x00000800u;
constexpr uint32_t kL2CntlPdeFaultClass = 0x00040000u;
constexpr uint32_t kL2CntlCtx1IdentityMask = 0x00180000u, kL2CntlCtx1IdentityShift = 19;
constexpr uint32_t kL2CntlIdentityFragMask = 0x03E00000u;
constexpr uint32_t kL2Cntl2InvalidateL1 = 0x00000001u, kL2Cntl2InvalidateL2 = 0x00000002u;
constexpr uint32_t kL2Cntl3Default = 0x80120007u;     // gc_11_0_0_default.h
constexpr uint32_t kL2Cntl3BankSelectMask = 0x0000003Fu, kL2Cntl3BigkMask = 0x000F8000u, kL2Cntl3BigkShift = 15;
constexpr uint32_t kL2Cntl4Default = 0x000000c1u;
constexpr uint32_t kL2Cntl4PdePhys = 0x00000040u, kL2Cntl4PtePhys = 0x00000080u;
constexpr uint32_t kL2Cntl5Default = 0x00003fe0u;
constexpr uint32_t kL2Cntl5SmallkMask = 0x0000001Fu;

// order == kGfxhubRegDefs (navi31_regs.hpp)
struct Regs {
	uint32_t fbLocationBase, fbLocationTop, fbOffset, agpBase, agpBot, agpTop, sysApertureLow, sysApertureHigh,
	    sysDefaultLsb, sysDefaultMsb, mxL1TlbCntl, l2Cntl, l2Cntl2, l2Cntl3, l2Cntl4, l2Cntl5, ctx0Cntl, ctx0PtBaseLo,
	    ctx0PtBaseHi, ctx0PtStartLo, ctx0PtStartHi, ctx0PtEndLo, ctx0PtEndHi, faultCntl, faultCntl2, faultStatus,
	    faultAddrLo, faultAddrHi;
};
constexpr unsigned kRegCount = sizeof(Regs) / sizeof(uint32_t);
enum RegIndex : unsigned {
	kIdxFbBase = 0, kIdxFbTop, kIdxFbOffset, kIdxAgpBase, kIdxAgpBot, kIdxAgpTop, kIdxSysLow, kIdxSysHigh,
	kIdxDefLsb, kIdxDefMsb, kIdxTlb, kIdxL2Cntl, kIdxL2Cntl2, kIdxL2Cntl3, kIdxL2Cntl4, kIdxL2Cntl5, kIdxCtx0Cntl,
	kIdxFaultStatus = 25,
};

struct State {
	uint32_t raw[kRegCount];
	uint64_t fbStart, fbEnd;      // (BASE & 0xFFFFFF) << 24, (TOP & 0xFFFFFF) << 24 | 0xFFFFFF
	uint64_t fbOffset;            // vram_base_offset = FB_OFFSET << 24
	uint64_t sysLow, sysHigh;     // LOW << 18, HIGH << 18 | 0x3FFFF
	uint64_t defaultPa;           // DEFAULT_ADDR (MSB:LSB) << 12
	bool l1TlbEnabled;
	uint32_t systemAccessMode;
	bool ctx0Enabled;
	bool fbValid;                 // fbStart <= fbEnd and non-zero
	bool covered;                 // fbValid && sysLow <= fbStart && fbEnd <= sysHigh && l1TlbEnabled
};

void dump(const RegIo &io, const Regs &r, State *out);
// Does [mcLo, mcHiExcl) lie inside both the FB location and the system aperture of `s`?
bool rangeCovered(const State &s, uint64_t mcLo, uint64_t mcHiExcl);

enum Status : int {
	kOk = 0,                // aperture already covered, nothing written
	kProgrammed,            // subset programmed and now covered
	kErrArgs = 70,
	kErrFb,                 // FB location not programmed -> nothing written
	kErrScratch,            // scratch page outside the FB -> nothing written
	kErrReadback,           // still not covered after programming
};

struct ProgramResult {
	int status;
	State before, after;
	uint32_t written[kRegCount];   // values written (0 where not written)
	uint32_t writtenMask;          // bit i = raw[i] written
	uint32_t writes;
};

// Values the subset would write (pure; unit-tested bit-exactly). `scratchMc` is the default page MC address.
struct SubsetValues {
	uint32_t agpBase, agpBot, agpTop, sysLow, sysHigh, defLsb, defMsb, tlb, l2Cntl, l2Cntl2, l2Cntl3, l2Cntl4, l2Cntl5;
};
SubsetValues subsetValues(const State &s, uint64_t scratchMc);

// Q1(a) rule. Nothing is written when `before.covered`.
int ensureAperture(const RegIo &io, const Regs &r, uint64_t scratchMc, ProgramResult *res);

const char *statusName(int s);

}  // namespace gfxhub3
}  // namespace rdna3
