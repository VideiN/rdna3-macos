// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors (VMID LRU, fence history: adapted from phx_vm.cpp / phx_queue.cpp, MIT;
// THIRD_PARTY_NOTICES.md)
// RDNA3Graphics — Phase 2.6 (task 018, Director answer 018): GFXHUB 3.0 user VM (VMIDs 1..7), VRAM page-table and
// BO pools, PTE / PDE encodings, per-VMID register map, VMID LRU, PM4 submission stream, queue retirement and the
// visible-VRAM granule allocator. Freestanding C++17 (host-testable, no allocation).
//
// Reference: torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/amdgpu/
//   gfxhub_v3_0.c   setup_vmid_config() (GCVM_CONTEXT1..15_CNTL fields, START 0 / END max_pfn - 1),
//                   program_invalidation() (ENG0..17_ADDR_RANGE 0xffffffff / 0x1f), get_invalidate_req()
//   gmc_v11_0.c     PTE / PDE format comment, get_vm_pte() (MTYPE_NC default), get_vm_pde() (mc2pa; translate_further
//                   off on GC 11 -> no BFS / TF bits), mc_init (shared/private aperture -> SH_MEM_BASES),
//                   amdgpu_vm_adjust_size(256K, 9, 3, 48) (4 levels, 48-bit VA)
//   gfx_v11_0.c     constants_init() (SH_MEM_CONFIG = DEFAULT_SH_MEM_CONFIG, SH_MEM_BASES for VMID != 0),
//                   emit_mem_sync() (ACQUIRE_MEM, GCR 0xC3B1), ring_emit_ib_gfx/compute() (INDIRECT_BUFFER,
//                   INDIRECT_BUFFER_VALID on compute only), ring_emit_fence() (RELEASE_MEM 64-bit)
//   soc21_enum.h    MTYPE_NC 0 / WC 1 / CC 2 / UC 3;  gc_11_0_0_offset.h / gc_11_0_0_sh_mask.h
// Vermilion (MIT, THIRD_PARTY_NOTICES.md) phx_vm.cpp / phx_queue.cpp: VMID LRU lending (vmBind), the canonical
// bit-47 IB address, the 64-entry fence history for ring space (gpuSubmit), the engine-17 MMIO TLB flush with ACK poll.
#pragma once

#include <stdint.h>

namespace rdna3 {
namespace gpuvm {

constexpr uint64_t kMiB = 0x100000ull;

// ---- VRAM pools (Director answer 018 item 6) -------------------------------------------------------------------
// [0, 2 MiB) and [16 MiB, 64 MiB) (TMR) stay refused first and independently (cplayout::checkCpuWrite); [64, 80) is the
// CP arena (017). Page tables and visible VRAM BOs live above it, inside the 1 GiB BAR0.
constexpr uint64_t kPtPoolLo = 80 * kMiB, kPtPoolHi = 144 * kMiB;      // 64 MiB = 16384 tables of 4 KiB
constexpr uint64_t kBoPoolLo = 144 * kMiB, kBoPoolHi = 976 * kMiB;     // 832 MiB visible VRAM BO pool
// Task 022 (answer D1): 48 MiB scan-out framebuffer slice at the top of BAR0 (1080p 8.3 MB .. 4K 33.2 MB), never a BO.
// Published on the IOPCIDevice as rdna3-fb-{phys,offset,size} for PhxAMDFB; read back only through selector 99.
constexpr uint64_t kFbLo = 976 * kMiB, kFbHi = 1024 * kMiB, kFbSize = kFbHi - kFbLo;
constexpr uint64_t kFbReadMax = 16 * kMiB;                              // one RDNA3_SEL_FB_READ call
// RDNA3_SEL_FB_READ bounds: a non-empty range inside [0, fbSize), at most kFbReadMax, 4-byte granular.
constexpr bool fbReadCheck(uint64_t off, uint64_t len, uint64_t fbSize)
{
	return len && len <= kFbReadMax && !((off | len) & 3) && off + len > off && off + len <= fbSize && fbSize <= kFbSize;
}
// The slice is published only with a working user VM, a BAR0 that reaches its end, and no -rdna3-nofb.
constexpr bool fbSliceAllowed(bool uvmOk, uint64_t bar0Size, bool nofb) { return uvmOk && !nofb && bar0Size >= kFbHi; }
constexpr uint32_t kPtChunkBytes = 64u << 10;                           // vmt::kChunkBytes
constexpr uint32_t kPtTables = (uint32_t)((kPtPoolHi - kPtPoolLo) / 4096);
constexpr uint32_t kPtChunks = (uint32_t)((kPtPoolHi - kPtPoolLo) / kPtChunkBytes);
constexpr uint32_t kBoGranule = 64u << 10;
// GTT BO budget (all clients) / largest BO. Task 033: 2 GiB (was 1 GiB; the guest has 12 GiB), the largest BO stays
// 256 MiB, and the host-import pin cap below stays 1 GiB.
constexpr uint64_t kGttCap = 2048ull << 20, kGttMaxBo = 256ull << 20;
// Does a GTT BO of `size` fit the budget with `used` already taken (per BO and in all, no wrap)?
constexpr bool gttFits(uint64_t used, uint64_t size)
{
	return size && size <= kGttMaxBo && used + size >= used && used + size <= kGttCap;
}
// BO_CREATE placement (task 033, Vermilion b70 pattern): VRAM is tried first when asked for; when the visible pool is
// full the BO spills to GTT whatever the flags (NO_CPU_ACCESS included: GTT is GPU-mapped the same way), as long as it
// fits the GTT budget. kPlaceSpill = asked for VRAM, placed in GTT (counted, reported CPU_MAPPABLE | ZEROED).
// clientMemoryForType: no CPU mapping of a Hi-VRAM BO (PHXN_PLACED_HI_POOL: no CPU address exists) or of a host import
// (PHXN_PLACED_HOST_IMPORT: the caller has the pages already).
constexpr bool boMmapAllowed(uint32_t placedBits) { return !(placedBits & ((1u << 2) | (1u << 3))); }
// Task 044: a BO that Hi-VRAM took (wantHiVram) is kPlaceHi; if Hi-VRAM had no room the rules above apply.
enum Place : uint32_t { kPlaceVram = 0, kPlaceGtt = 1, kPlaceSpill = 2, kPlaceRefuse = 3, kPlaceHi = 4 };
constexpr Place placeBo(bool wantVram, bool vramOk, uint64_t size, uint64_t gttUsed)
{
	return wantVram && vramOk ? kPlaceVram : !gttFits(gttUsed, size) ? kPlaceRefuse : wantVram ? kPlaceSpill : kPlaceGtt;
}
constexpr Place placeBo(bool wantVram, bool hiOk, bool vramOk, uint64_t size, uint64_t gttUsed)
{
	return wantVram && hiOk ? kPlaceHi : placeBo(wantVram, vramOk, size, gttUsed);
}
// Selector 21 host imports (answer 021 D2): pinned caller pages, counted apart from the GTT budget.
constexpr uint64_t kHostPinCap = 1024ull << 20;              // per client and for all clients together
constexpr uint64_t kUserVaTop = 0x00007FFFFFFFF000ull;       // highest user VA (x86_64, 4 KiB pages)
enum HostImportResult : uint32_t { kHostOk = 0, kHostBadArgument = 1, kHostNoResources = 2 };
// Pure checks of a BO_IMPORT_HOST request (shape is checked by the caller): alignment, zero, overflow, the user-VA top,
// map-at-import refused, the per-BO / per-client / global caps.
constexpr HostImportResult hostImportCheck(uint64_t va, uint64_t size, uint64_t flags, uint64_t gpuVa,
                                           uint64_t clientUsed, uint64_t globalUsed)
{
	if (flags || gpuVa || !va || !size || ((va | size) & 4095))
		return kHostBadArgument;
	if (va + size < va || va + size > kUserVaTop)
		return kHostBadArgument;
	if (size > kGttMaxBo)
		return kHostNoResources;
	if (clientUsed + size > kHostPinCap || clientUsed + size < clientUsed)
		return kHostNoResources;
	if (globalUsed + size > kHostPinCap || globalUsed + size < globalUsed)
		return kHostNoResources;
	return kHostOk;
}
// Deferred BOFREE (all BOs; host imports stay pinned until then): defer while the client's last submission has not
// retired, release once the recorded seqno retired.
constexpr bool freeMustDefer(bool hasCtx, uint64_t retired, uint64_t lastSeq) { return hasCtx && retired < lastSeq; }
constexpr bool deferredReady(uint64_t freeSeq, uint64_t retired) { return freeSeq && freeSeq <= retired; }
// The NMXAccel hand-off (nmxgpu-claimed) needs a working user VM and none of the kill switches. -rdna3-nocp leaves
// uvmOk false.
constexpr bool accelClaimAllowed(bool uvmOk, bool novm, bool nouc, bool noaccel)
{
	return uvmOk && !novm && !nouc && !noaccel;
}
constexpr uint32_t kBoGranules = (uint32_t)((kBoPoolHi - kBoPoolLo) / kBoGranule);
// ---- Hi-VRAM (task 044): VRAM above the 1 GiB BAR0, reached by the GPU only -------------------------------------
// [1 GiB, fbSize - 1 GiB): the bottom is the end of BAR0 (scan-out slice included), the top 1 GiB is never touched
// (IP discovery, PSP / VBIOS tails). 24 GiB card: [1, 23) GiB = 22528 MiB. 256 KiB granules: 90112 bits, 11 KiB; a
// private texture wastes 128 KiB on average, and 4095 handles of one client at most ~1 GiB.
constexpr uint64_t kGiB = 1024 * kMiB;
constexpr uint64_t kHiVramLo = 1 * kGiB, kHiVramTopGuard = 1 * kGiB, kHiVramMaxHi = 23 * kGiB;
constexpr uint32_t kHiGranule = 256u << 10;
constexpr uint32_t kHiGranules = (uint32_t)((kHiVramMaxHi - kHiVramLo) / kHiGranule);
static_assert(kHiGranules == 90112 && kHiVramLo == kFbHi && kHiVramLo % kHiGranule == 0, "22 GiB / 256 KiB, above BAR0");
// End of the pool for an FB aperture of fbSize bytes; kHiVramLo = no pool (small card, or -rdna3-nohivram).
constexpr uint64_t hiPoolHi(uint64_t fbSize, bool off)
{
	return off || fbSize < 3 * kGiB ? kHiVramLo
	       : (fbSize - kHiVramTopGuard < kHiVramMaxHi ? fbSize - kHiVramTopGuard : kHiVramMaxHi) & ~(uint64_t)(kHiGranule - 1);
}
static_assert(hiPoolHi(24 * kGiB, false) == 23 * kGiB && hiPoolHi(24 * kGiB, true) == kHiVramLo &&
              hiPoolHi(16 * kGiB, false) == 15 * kGiB && hiPoolHi(3 * kGiB, false) == 2 * kGiB &&
              hiPoolHi(3 * kGiB - 1, false) == kHiVramLo && hiPoolHi(48 * kGiB, false) == 23 * kGiB, "Hi-VRAM pool end");
constexpr uint64_t kMapPiece = 64 * kMiB;   // PTE writes per gpuLock_ hold
constexpr bool inHiPool(uint64_t off, uint64_t len, uint64_t hiEnd)
{
	return len && off + len > off && off >= kHiVramLo && off + len <= hiEnd && hiEnd <= kHiVramMaxHi;
}
static_assert(inHiPool(kHiVramLo, kHiGranule, 23 * kGiB) && !inHiPool(kHiVramLo - 4096, 8192, 23 * kGiB) &&
              !inHiPool(23 * kGiB - 4096, 8192, 23 * kGiB) && !inHiPool(kHiVramLo, 4096, kHiVramLo), "Hi-VRAM edges");
// GEM_CREATE flags (amdgpu_drm.h bits 0 and 1): only a BO the caller will never map goes to Hi-VRAM.
constexpr bool wantHiVram(bool wantVram, uint64_t flags, bool hiOn)
{
	return hiOn && wantVram && (flags & 2u) && !(flags & 1u);
}
static_assert(kPtTables == 16384 && kPtTables < 0xFFFF, "pool table numbers fit vmt::kNil links");
static_assert(kBoGranules == 13312, "832 MiB / 64 KiB");
static_assert(kPtPoolLo >= 80 * kMiB && kPtPoolHi <= kBoPoolLo, "PT pool above the CP arena, below the BO pool");

constexpr bool overlaps(uint64_t a, uint64_t aEnd, uint64_t b, uint64_t bEnd) { return a < bEnd && b < aEnd; }
// Neither pool may ever reach the refused ranges (checked again at every allocation).
constexpr bool poolRangeSafe(uint64_t off, uint64_t len)
{
	return len && off + len > off && !overlaps(off, off + len, 0, 2 * kMiB) &&
	       !overlaps(off, off + len, 16 * kMiB, 64 * kMiB) && !overlaps(off, off + len, 64 * kMiB, 80 * kMiB);
}
static_assert(poolRangeSafe(kPtPoolLo, kPtPoolHi - kPtPoolLo) && poolRangeSafe(kBoPoolLo, kBoPoolHi - kBoPoolLo),
              "pools never overlap [0,2M), the TMR [16M,64M) or the CP arena");
static_assert(!poolRangeSafe(64 * kMiB - 4096, 8192) && !poolRangeSafe(2 * kMiB - 4, 8) && !poolRangeSafe(0, 4),
              "refusal edges");
constexpr bool inPtPool(uint64_t off, uint64_t len) { return len && off >= kPtPoolLo && off + len <= kPtPoolHi && off + len > off; }
constexpr bool inBoPool(uint64_t off, uint64_t len) { return len && off >= kBoPoolLo && off + len <= kBoPoolHi && off + len > off; }
constexpr bool inFb(uint64_t off, uint64_t len) { return len && off >= kFbLo && off + len <= kFbHi && off + len > off; }
static_assert(kFbLo == kBoPoolHi && kFbSize == 48 * kMiB && poolRangeSafe(kFbLo, kFbSize) && !inBoPool(kFbLo, 4) &&
              !inBoPool(kBoPoolHi - 4, 8) && inBoPool(kBoPoolHi - 4, 4) && inFb(kFbLo, kFbSize) && !inFb(kFbLo - 4, 8),
              "fb slice follows the BO pool, refused ranges untouched");
static_assert(fbReadCheck(0, 4, kFbSize) && fbReadCheck(kFbSize - kFbReadMax, kFbReadMax, kFbSize) &&
              !fbReadCheck(kFbSize - 4, 8, kFbSize) && !fbReadCheck(0, 0, kFbSize) && !fbReadCheck(2, 4, kFbSize) &&
              !fbReadCheck(0, kFbReadMax + 4, kFbSize) && !fbReadCheck(~0ull - 3, 4, kFbSize), "FB_READ bounds");

// ---- PTE / PDE (gmc_v11_0.c format comment) --------------------------------------------------------------------
constexpr uint64_t kPteValid = 1ull << 0, kPteSystem = 1ull << 1, kPteSnooped = 1ull << 2, kPteExec = 1ull << 4,
                   kPteRead = 1ull << 5, kPteWrite = 1ull << 6;
constexpr uint64_t kPteAddrMask = 0x0000FFFFFFFFF000ull;   // 47:12
constexpr uint32_t kMtypeNc = 0, kMtypeWc = 1, kMtypeCc = 2, kMtypeUc = 3;   // soc21_enum.h
constexpr uint64_t mtype(uint32_t m) { return (uint64_t)(m & 7u) << 48; }   // 50:48 (AMDGPU_PTE_MTYPE_NV10)
// amdgpu_drm.h AMDGPU_VM_PAGE_*
constexpr uint32_t kVmPageReadable = 1u << 1, kVmPageWriteable = 1u << 2, kVmPageExecutable = 1u << 3,
                   kVmPagePrt = 1u << 4;
constexpr uint64_t permBits(uint32_t vmFlags)
{
	return ((vmFlags & kVmPageReadable) ? kPteRead : 0) | ((vmFlags & kVmPageWriteable) ? kPteWrite : 0) |
	       ((vmFlags & kVmPageExecutable) ? kPteExec : 0);
}
// VRAM page: address = vram_base_offset (FB_OFFSET << 24) + VRAM offset (amdgpu_gmc_vram_mc2pa), MTYPE_NC.
constexpr uint64_t pteVram(uint64_t vramPa, uint32_t vmFlags)
{
	return (vramPa & kPteAddrMask) | kPteValid | permBits(vmFlags) | mtype(kMtypeNc);
}
// GTT (cached system page, TTM cached -> SNOOPED), MTYPE_NC; 0 for a missing page (the map fails).
constexpr uint64_t pteGtt(uint64_t sysPa, uint32_t vmFlags)
{
	return sysPa ? (sysPa & kPteAddrMask) | kPteValid | kPteSystem | kPteSnooped | permBits(vmFlags) | mtype(kMtypeNc) : 0;
}
static_assert(pteGtt(0x1000, kVmPageReadable | kVmPageWriteable | kVmPageExecutable) == (0x1000 | 0x77),
              "GTT RWX == Vermilion 0x77 with MTYPE_NC");
static_assert(pteVram(0x9000000, 0xe) == (0x9000000 | 0x71), "VRAM RWX");
// PDE to a VRAM table: physical address | VALID (no SYSTEM, no C, no BFS: translate_further is off on GC 11)
constexpr uint64_t pdeLocal(uint64_t tablePa) { return (tablePa & kPteAddrMask) | 1u; }

// ---- user VMIDs and GCVM registers (Director answer 018 item 1: option A, VMIDs 1..7) ---------------------------
constexpr uint32_t kFirstVmid = 1, kNumVmids = 7;
static_assert(kFirstVmid + kNumVmids <= 8, "VMIDs 8..15 stay with MES (SET_HW_RESOURCES vmid_mask_gfxhub 0xFF00)");
// GCVM_CONTEXT1_CNTL fields set by gfxhub_v3_0_setup_vmid_config + the 7 fault interrupt enables
// (gmc_v11_0_vm_fault_interrupt_state): ENABLE_CONTEXT 1, PAGE_TABLE_DEPTH 3 (num_level), PAGE_TABLE_BLOCK_SIZE 0,
// RETRY_PERMISSION_OR_INVALID_PAGE_FAULT 0 (noretry), *_PROTECTION_FAULT_ENABLE_INTERRUPT / _DEFAULT 1 (bits 9..22).
// RMW: RETRY_OTHER_FAULT (bit 8) and bits 23..31 keep their value.
constexpr uint32_t kCtxCntlMask = 0x007FFEFFu, kCtxCntlValue = 0x007FFE07u;
constexpr uint32_t ctxCntl(uint32_t old) { return (old & ~kCtxCntlMask) | kCtxCntlValue; }
static_assert(ctxCntl(0) == 0x007FFE07u && ctxCntl(0xFFFFFFFFu) == 0xFFFFFF07u, "CONTEXT_CNTL RMW");
constexpr uint32_t kPtStartLo = 0, kPtStartHi = 0, kPtEndLo = 0xFFFFFFFFu, kPtEndHi = 0xFu;   // max_pfn - 1, 48-bit
// gfxhub_v3_0_get_invalidate_req(vmid, 0): PER_VMID 1 << vmid, FLUSH_TYPE 0, L2 PTES/PDE0/PDE1/PDE2 + L1 PTES
constexpr uint32_t invReq(uint32_t vmid) { return (1u << (vmid & 15u)) | 0x00F80000u; }
static_assert(invReq(1) == 0x00F80002u && invReq(7) == 0x00F80080u, "invalidate request");
constexpr uint32_t kInvRangeLo = 0xFFFFFFFFu, kInvRangeHi = 0x1Fu;   // program_invalidation
constexpr uint32_t kInvEngines = 18;
// SH_MEM (gfx_v11_0_constants_init): DEFAULT_SH_MEM_CONFIG; SH_MEM_BASES PRIVATE_BASE = private_aperture_start >> 48
// (0x1000), SHARED_BASE = shared_aperture_start >> 48 (0x2000) for every VMID != 0
constexpr uint32_t kShMemConfig = 0x0000C00Cu, kShMemBases = 0x20001000u;

// GC hub enable (018 question 2, Option A): gfxhub_v3_0_init_tlb_regs / init_cache_regs / disable_identity_aperture.
// Field positions from gc_11_0_0_sh_mask.h; L2_CNTL3/4/5 start from the *_DEFAULT values as upstream does.
constexpr uint32_t kTlbEnable = 1u << 0, kTlbSysModeMask = 3u << 3, kTlbSysMode3 = 3u << 3, kTlbUnmapped = 1u << 5,
                   kTlbAdm = 1u << 6, kTlbEcoMask = 0xFu << 7, kTlbMtypeMask = 7u << 11;
constexpr uint32_t hubTlbCntl(uint32_t old)
{
	return (old & ~(kTlbSysModeMask | kTlbUnmapped | kTlbEcoMask | kTlbMtypeMask)) | kTlbEnable | kTlbSysMode3 | kTlbAdm |
	       (kMtypeUc << 11);
}
static_assert(hubTlbCntl(0x00000501u) == 0x00001859u, "MX_L1_TLB_CNTL from its reset default");
constexpr uint32_t kL2Enable = 1u << 0, kL2Frag = 1u << 1, kL2Pde0TagMode = 1u << 8, kL2PageOutSys = 1u << 11,
                   kL2PdeFaultClass = 1u << 18, kL2Ctx1Identity = 1u << 19, kL2IdFragMask = 0x1Fu << 21;
constexpr uint32_t hubL2Cntl(uint32_t old, bool pageOutToSystem)
{
	return (old & ~(kL2Frag | kL2Pde0TagMode | kL2PageOutSys | kL2PdeFaultClass | kL2IdFragMask)) | kL2Enable |
	       kL2Ctx1Identity | (pageOutToSystem ? kL2PageOutSys : 0u);
}
static_assert(hubL2Cntl(0x00080602u, true) == 0x00080E01u && hubL2Cntl(0x00080602u, false) == 0x00080601u, "L2_CNTL");
constexpr uint32_t kL2Cntl2Invalidate = 0x3u;   // INVALIDATE_ALL_L1_TLBS | INVALIDATE_L2_CACHE
constexpr uint32_t kL2Cntl3Default = 0x80120007u, kL2Cntl4Default = 0x000000c1u, kL2Cntl5Default = 0x00003fe0u;
constexpr uint32_t kL2Cntl3 = (kL2Cntl3Default & ~0x3Fu & ~(0x1Fu << 15)) | 9u | (6u << 15);   // BANK 9, BIGK 6
constexpr uint32_t kL2Cntl4 = kL2Cntl4Default & ~0xC0u;                                         // TAP_*_PHYSICAL 0
constexpr uint32_t kL2Cntl5 = kL2Cntl5Default & ~0x1Fu;                                         // SMALLK_FRAG 0
static_assert(kL2Cntl3 == 0x80130009u && kL2Cntl4 == 0x01u && kL2Cntl5 == 0x3fe0u, "L2_CNTL3/4/5");
// CONTEXT1_IDENTITY_APERTURE LOW_LO, LOW_HI, HIGH_LO, HIGH_HI, PHYSICAL_OFFSET_LO, _HI (locals 0x15ce..0x15d3)
constexpr uint32_t kIdentityLocal0 = 0x15ce, kIdentityRegs = 6;
constexpr uint32_t kIdentityValue[kIdentityRegs] = {0xFFFFFFFFu, 0xFu, 0, 0, 0, 0};
// fault default page: in system memory (upstream dummy_page_addr) or, variant A', at the start of the PT pool
constexpr uint64_t kFaultPageVram = kPtPoolLo;
// GC 11.0.0 local offsets (gc_11_0_0_offset.h, BASE_IDX 0): context n = context 0 + n (CNTL) / + 2n (address pairs);
// engine i = engine 0 + 2i (ADDR_RANGE pairs). Resolved by the kext through IpRegTable with the golden GC base[0].
constexpr uint32_t kGoldenGcBase0 = 0x1260, kGoldenGcBase1 = 0xA000;
constexpr uint32_t kLocalCtx0Cntl = 0x1688, kLocalCtx0BaseLo = 0x16f3, kLocalCtx0StartLo = 0x1713,
                   kLocalCtx0EndLo = 0x1733, kLocalEng0RangeLo = 0x16cf;
struct VmidRegs {
	uint32_t cntl, baseLo, baseHi, startLo, startHi, endLo, endHi;
};
constexpr unsigned kVmidRegCount = sizeof(VmidRegs) / sizeof(uint32_t);
// local offsets of VMID n, in VmidRegs order
constexpr VmidRegs vmidLocals(uint32_t n)
{
	return VmidRegs{kLocalCtx0Cntl + n,         kLocalCtx0BaseLo + 2 * n,  kLocalCtx0BaseLo + 2 * n + 1,
	                kLocalCtx0StartLo + 2 * n,  kLocalCtx0StartLo + 2 * n + 1, kLocalCtx0EndLo + 2 * n,
	                kLocalCtx0EndLo + 2 * n + 1};
}
constexpr uint32_t engRangeLocal(uint32_t eng, bool hi) { return kLocalEng0RangeLo + 2 * eng + (hi ? 1u : 0u); }
// anchors: gc_11_0_0_offset.h values (GCVM_CONTEXT7_CNTL 0x168f, CONTEXT1 BASE_LO 0x16f5, CONTEXT7 BASE/START/END HI
// 0x1702 / 0x1722 / 0x1742, ENG1 RANGE_LO 0x16d1, ENG17 RANGE_HI 0x16f2) and the Vermilion absolute dwords
// (CONTEXT0_CNTL 0x28E8, BASE_LO 0x2953, START_LO 0x2973, END_LO 0x2993) with the golden GC base[0]
static_assert(vmidLocals(7).cntl == 0x168f && vmidLocals(1).baseLo == 0x16f5 && vmidLocals(7).baseHi == 0x1702 &&
              vmidLocals(7).startHi == 0x1722 && vmidLocals(7).endHi == 0x1742, "GCVM_CONTEXTn locals");
static_assert(engRangeLocal(1, false) == 0x16d1 && engRangeLocal(17, true) == 0x16f2, "ENGn ADDR_RANGE locals");
static_assert(kLocalCtx0Cntl + kGoldenGcBase0 == 0x28E8 && kLocalCtx0BaseLo + kGoldenGcBase0 == 0x2953 &&
              kLocalCtx0StartLo + kGoldenGcBase0 == 0x2973 && kLocalCtx0EndLo + kGoldenGcBase0 == 0x2993,
              "golden absolute dwords");

// ---- canonical VA (Vermilion phx_globals vaCanonical / phx_queue cva) -------------------------------------------
constexpr uint64_t kVaMask = (1ull << 48) - 1;
constexpr bool vaCanonical(uint64_t va) { return (va >> 47) == 0 || (va >> 47) == 0x1FFFF; }
// Phase 3.1 (answer 019): a non-privileged ReadRegs may read only SMUIO GOLDEN_TSC, i.e. 1..2 dwords strictly inside
// [upper, upper + 2). upper == 0 (unresolved) allows nothing.
constexpr bool tscWindow(uint32_t upper, uint64_t first, uint64_t count)
{
	return upper != 0 && count >= 1 && count <= 2 && first >= upper && first + count <= uint64_t(upper) + 2;
}
constexpr uint64_t canonical(uint64_t va48)
{
	return (va48 & (1ull << 47)) ? (va48 | 0xFFFF000000000000ull) : (va48 & kVaMask);
}
static_assert(canonical(0x800100000000ull) == 0xFFFF800100000000ull && canonical(0x100000000ull) == 0x100000000ull,
              "bit-47 sign extension");
static_assert(vaCanonical(0xFFFF800100000000ull) && !vaCanonical(0x800100000000ull) && vaCanonical(0x7FFFFFFFF000ull),
              "canonical check");
// N48N QUERYINFO ranges (Vermilion doQueryInfo)
constexpr uint64_t kVaLowFirst = 0x10000, kVaLowLast = 0x7FFFFFFFFFFFull, kVaHighFirst = 0xFFFF800000000000ull,
                   kVaHighLast = 0xFFFFFFFFFFFFFFFFull;

// ---- PM4 submission stream (gfx_v11_0.c) -----------------------------------------------------------------------
constexpr uint32_t pkt3(uint32_t op, uint32_t n) { return 0xC0000000u | ((n & 0x3FFFu) << 16) | ((op & 0xFFu) << 8); }
constexpr uint32_t kOpAcquireMem = 0x58, kOpIndirectBuffer = 0x3F, kOpReleaseMem = 0x49;
// PACKET3_ACQUIRE_MEM_GCR_CNTL_*: GLI_INV(0) | GLM_WB(4) | GLM_INV(5) | GLK_INV(7) | GLV_INV(8) | GL1_INV(9) |
// GL2_INV(14) | GL2_WB(15)
constexpr uint32_t kGcrMemSync = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 14) |
                                 (1u << 15);
static_assert(kGcrMemSync == 0xC3B1u, "gfx_v11_0_emit_mem_sync gcr_cntl");
constexpr uint32_t kAcquireMemDw = 8, kIbDw = 4, kReleaseMemDw = 8;
constexpr uint32_t kIbValid = 1u << 23;   // INDIRECT_BUFFER_VALID (nvd.h), compute only
constexpr uint32_t kIbMaxDw = 0xFFFFFu;   // ib size field 19:0
constexpr uint32_t kRelMemDw1 = 0x06603514u, kRelMemDataSel64 = 2u << 29;   // as gfx11cp::buildReleaseMem64 (017)
uint32_t buildAcquireMem(uint32_t *out);
// va: any canonical or 48-bit form; the packet gets the canonical address (dword aligned)
uint32_t buildIndirectBuffer(uint32_t *out, uint64_t va, uint32_t dwords, uint32_t vmid, bool compute);
uint32_t buildReleaseMemFence(uint32_t *out, uint64_t mc, uint64_t seq);   // DATA_SEL 2, INT_SEL 0
struct Ib {
	uint64_t va;
	uint32_t dwords;
};
// ACQUIRE_MEM + n IBs + RELEASE_MEM; 0 when it does not fit maxDw or an argument is out of range
uint32_t buildSubmission(uint32_t *out, uint32_t maxDw, const Ib *ibs, uint32_t n, uint32_t vmid, bool compute,
                         uint64_t fenceMc, uint64_t seq);
constexpr uint32_t submissionDw(uint32_t n) { return kAcquireMemDw + n * kIbDw + kReleaseMemDw; }

// ---- queue retirement (Vermilion gpuSubmit / gpuRetiredMask) ------------------------------------------------------
constexpr uint32_t kHist = 64;
struct Track {
	uint64_t fseq[kHist];   // global seqno of entry i
	uint64_t fend[kHist];   // ring wptr (dwords) right after entry i
	uint32_t fvmid[kHist];  // VMID entry i ran in (task 029: Linux job->vmid for the soft recovery; 0 = not recorded)
	uint32_t head, tail;    // [head, tail) in flight
	uint64_t doneEnd;       // ring wptr after the newest retired entry
};
void trackInit(Track &t, uint64_t wptr);
// Drop every entry whose seqno <= fence (the queue's last written RELEASE_MEM value).
void trackRetire(Track &t, uint64_t fence);
// Does a submission of n dwords, padded to align (power of two) at wptr, fit without passing doneEnd?
// (the ring is never filled completely: at least `align` dwords stay free)
bool trackHasSpace(const Track &t, uint64_t wptr, uint32_t n, uint32_t align, uint32_t ringDw);
void trackPush(Track &t, uint64_t seq, uint64_t endWptr, uint32_t vmid = 0);
// task 029: the oldest entry still in flight given the queue's fence (its seqno and VMID); false when none is
bool trackOldest(const Track &t, uint64_t fence, uint64_t *seq, uint32_t *vmid);
// Newest seqno retired on this queue given `global` (the newest emitted overall): oldest in flight - 1, else global.
uint64_t trackRetiredUpTo(const Track &t, uint64_t fence, uint64_t global);

// ---- task 039: retirement without the GPU lock -----------------------------------------------------------------
// Writers (gpuLock_ held) bracket every change of the tracks and of `global` with trackWriteBegin / End; `ver` is odd
// meanwhile. A reader reads the fences first, then takes the view: it is used only if `ver` was even and unchanged.
// An older fence value is always safe: it can only report less as retired.
void trackWriteBegin(uint32_t *ver);
void trackWriteEnd(uint32_t *ver);
bool trackBusy(const Track &t);   // a hint: entries in flight right now (may change at once)
enum RetireView {
	kViewOk = 0,
	kViewAgain,      // a writer was active, or a queue got busy whose fence was not read: read again
	kViewBadFence,   // a fence past the newest submission (a failed PCIe read returns ~0): do not use it
};
// The same minimum as trackRetiredUpTo over the queues with entries in flight; idle queues never hold it back.
RetireView trackRetiredView(const uint32_t *ver, const uint64_t *global, const Track *const *tr, const uint64_t *fence,
                            const bool *haveFence, uint32_t n, uint64_t *out);
// A fence value is at most one ahead of `global` (the submission being committed, not yet published)
constexpr bool fencePlausible(uint64_t fence, uint64_t global) { return fence <= global + 1; }
constexpr uint32_t padTo(uint64_t wptr, uint32_t n, uint32_t align)
{
	return (align - (uint32_t)((wptr + n) & (align - 1))) & (align - 1);
}

// ---- VMID LRU (Vermilion vmBind) -------------------------------------------------------------------------------
struct HwVmid {
	uint32_t ctx;        // context handle using it (0 = free)
	uint64_t lastSeq;    // newest submission that ran in it
	uint64_t lastUse;    // LRU tick
};
// Index into hw[0..count) to (re)use: a free one, else the least recently used whose last submission retired;
// -1 when every one is busy.
int pickVmid(const HwVmid *hw, uint32_t count, uint64_t retired);
// The bookkeeping of a bind (kext vmBind, gpuLock_ held): context `h` whose current VMID is *ctxHw (0 = none). Keeps
// its VMID (LRU touched); else takes pickVmid's (a free one, or the least recently used whose work retired), stealing
// it from its owner (*victim = that context, whose VMID the caller must clear). Returns the hardware VMID
// (kFirstVmid..) and sets *fresh when the caller must program it (root, TLB flush); 0 = every VMID busy (retry).
uint32_t vmidBind(HwVmid *hw, uint32_t count, uint32_t h, uint32_t *ctxHw, uint64_t retired, uint64_t tick,
                  uint32_t *victim, bool *fresh);

// ---- visible-VRAM granule allocator (first fit) ----------------------------------------------------------------
struct Granules {
	uint64_t bits[(kBoGranules + 63) / 64];
	uint32_t used;
	uint32_t highWater;
};
void granInit(Granules &g);
// n granules, first fit; returns the first granule index or -1
int32_t granAlloc(Granules &g, uint32_t n);
bool granFree(Granules &g, uint32_t first, uint32_t n);   // false if any granule was not allocated
constexpr uint64_t granOff(uint32_t i) { return kBoPoolLo + (uint64_t)i * kBoGranule; }
constexpr uint32_t granCount(uint64_t bytes) { return (uint32_t)((bytes + kBoGranule - 1) / kBoGranule); }

// ---- Hi-VRAM granules (task 044): the same first fit over the first `total` (<= kHiGranules) granules -----------
struct HiGranules {
	uint64_t bits[(kHiGranules + 63) / 64];
	uint32_t total, used, highWater;
};
void hiInit(HiGranules &g, uint64_t hiEnd);               // hiEnd = hiPoolHi(...); kHiVramLo: an empty pool
int32_t hiAlloc(HiGranules &g, uint32_t n);
bool hiFree(HiGranules &g, uint32_t first, uint32_t n);   // false (and no change) if any granule was not allocated
constexpr uint64_t hiOff(uint32_t i) { return kHiVramLo + (uint64_t)i * kHiGranule; }
constexpr uint64_t hiRound(uint64_t bytes) { return (bytes + kHiGranule - 1) & ~(uint64_t)(kHiGranule - 1); }
static_assert(hiOff(kHiGranules) == kHiVramMaxHi, "the bitmap covers the pool exactly");

// ---- page-table chunk pool (task 044) --------------------------------------------------------------------------
// Chunks a closed context gives back go out again before fresh ones. Before, a context slot kept its chunks for the
// whole boot; with several GiB mapped per process (512 tables per GiB) that would use the 64 MiB pool up.
struct ChunkPool {
	uint32_t next;       // chunks ever handed out (the high water)
	uint32_t freeN;
	uint16_t free[kPtChunks];
};
static_assert(kPtChunks <= 0xFFFF, "chunk numbers fit 16 bits");
int32_t chunkTake(ChunkPool &p);                // a chunk number, -1 when the pool is used up
bool chunkGive(ChunkPool &p, uint32_t chunk);   // false for a chunk never handed out
constexpr uint32_t kCtxKeepChunks = 4;          // a context slot keeps its first chunks (256 KiB) for its next owner

}  // namespace gpuvm
}  // namespace rdna3
