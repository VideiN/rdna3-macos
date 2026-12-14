// SPDX-License-Identifier: MIT
// RDNA3Graphics — Phase 2.5 VRAM arena (Director answer 017 Q4): CPU write windows and the fixed layout of the KIQ,
// MES scheduler, compute (KCQ0) and gfx (KGQ0) queues, the RLC clear-state buffer and the test buffers.
// Freestanding C++17, constexpr only (host-testable).
//
// CPU write policy (BAR0 + HDP flush), checked in this order:
//   1. [0, 2 MiB)            permanently refused (GOP / firmware-owned low VRAM)
//   2. [16 MiB, 64 MiB)      permanently refused (PSP TMR, kTmrVramOffset + kTmrMax)
//   3. allowed only if fully inside [2 MiB, 16 MiB) (window 1, Phase 2.0-2.4) or [64 MiB, 80 MiB) (window 2, arena),
//      or (Phase 2.6, only with pools = true) fully inside the page-table pool [80 MiB, 144 MiB) (window 3) or the
//      visible VRAM BO pool [144 MiB, 976 MiB) (window 4) (amd/gpuvm.hpp; Director answer 018 item 6), or the
//      48 MiB scan-out framebuffer slice [976 MiB, 1024 MiB) (window 5, task 022 answer D1)
//   4. and fully inside the mapped BAR0
// Every GPU (MC) address handed to CP / MES / KIQ firmware lies inside the arena (inArena()), so GPU-side writes
// (rptr report, fences, test buffers) stay there too. MC address = fb_start (read at runtime) + VRAM offset.
#pragma once

#include <stdint.h>

namespace rdna3 {
namespace cplayout {

constexpr uint64_t kMiB = 0x100000ull;
constexpr uint64_t kForbidLowLo = 0, kForbidLowHi = 2 * kMiB;
constexpr uint64_t kForbidTmrLo = 16 * kMiB, kForbidTmrHi = 64 * kMiB;
constexpr uint64_t kWin1Lo = 2 * kMiB, kWin1Hi = 16 * kMiB;
constexpr uint64_t kArenaLo = 0x04000000ull, kArenaHi = 0x05000000ull;   // [64 MiB, 80 MiB)
constexpr uint64_t kPtPoolLo = 0x05000000ull, kPtPoolHi = 0x09000000ull;  // [80 MiB, 144 MiB)  (gpuvm::kPtPool*)
constexpr uint64_t kBoPoolLo = 0x09000000ull, kBoPoolHi = 0x3D000000ull;  // [144 MiB, 976 MiB) (gpuvm::kBoPool*)
constexpr uint64_t kFbLo = 0x3D000000ull, kFbHi = 0x40000000ull;          // [976 MiB, 1 GiB)  (gpuvm::kFb*)

enum WinStatus : int {
	kWinOk = 0,
	kWinEmpty = 60,     // len == 0
	kWinAlign,          // off not dword aligned
	kWinOverflow,       // off + len wraps
	kWinForbiddenLow,   // overlaps [0, 2 MiB)
	kWinForbiddenTmr,   // overlaps [16 MiB, 64 MiB)
	kWinOutside,        // not fully inside window 1 or window 2
	kWinBar,            // beyond the mapped BAR0
};

constexpr bool overlaps(uint64_t a, uint64_t aEnd, uint64_t b, uint64_t bEnd) { return a < bEnd && b < aEnd; }
constexpr bool within(uint64_t a, uint64_t aEnd, uint64_t lo, uint64_t hi) { return a >= lo && aEnd <= hi; }

constexpr int checkCpuWrite(uint64_t off, uint64_t len, uint64_t bar0Size, bool pools = false)
{
	if (len == 0) return kWinEmpty;
	if (off & 3) return kWinAlign;
	if (off + len < off) return kWinOverflow;
	const uint64_t end = off + len;
	if (overlaps(off, end, kForbidLowLo, kForbidLowHi)) return kWinForbiddenLow;
	if (overlaps(off, end, kForbidTmrLo, kForbidTmrHi)) return kWinForbiddenTmr;
	if (!within(off, end, kWin1Lo, kWin1Hi) && !within(off, end, kArenaLo, kArenaHi) &&
	    !(pools && (within(off, end, kPtPoolLo, kPtPoolHi) || within(off, end, kBoPoolLo, kBoPoolHi) ||
	                within(off, end, kFbLo, kFbHi))))
		return kWinOutside;
	if (end > bar0Size) return kWinBar;
	return kWinOk;
}

constexpr bool inArena(uint64_t off, uint64_t len) { return len && off + len >= off && within(off, off + len, kArenaLo, kArenaHi); }
// MC variant: mc = fbStart + off
constexpr bool mcInArena(uint64_t fbStart, uint64_t mc, uint64_t len)
{
	return mc >= fbStart && inArena(mc - fbStart, len);
}

const char *winStatusName(int s);

// ---- queue blocks ----------------------------------------------------------------------------------------------
// Ring 8 KiB = upstream amdgpu_ring_init(max_dw 1024) * sched_hw_submission 2 (roundup_pow_of_two).
constexpr uint32_t kRingSize = 0x2000;
constexpr uint32_t kMqdSize = 0x800;            // sizeof(struct v11_compute_mqd) == sizeof(struct v11_gfx_mqd) == 2 KiB
constexpr uint32_t kEopSize = 0x800;            // MES_EOP_SIZE == GFX11_MEC_HPD_SIZE == 2048
// write-back page layout (byte offsets inside the 4 KiB wb page)
constexpr uint32_t kWbRptr = 0x00;              // rptr report (u32 dwords; written by CP)
constexpr uint32_t kWbWptr = 0x10;              // wptr poll shadow (u64 dwords; 8-aligned)
constexpr uint32_t kWbFence = 0x20;             // ring fence (u64; RELEASE_MEM / MES QUERY_STATUS fence)
constexpr uint32_t kWbApiStatus = 0x40;         // MES API completion status (u64)
constexpr uint32_t kWbSchCtx = 0x80;            // MES g_sch_ctx_gpu_mc_ptr (u64)
constexpr uint32_t kWbQueryFence = 0x88;        // MES query_status_fence_gpu_mc_ptr (u64)

struct Block {
	uint64_t ring, wb, mqd, eop;   // VRAM offsets; eop == 0 -> none
};
constexpr Block kKiq = {0x04000000ull, 0x04002000ull, 0x04003000ull, 0x04004000ull};
constexpr Block kMes = {0x04010000ull, 0x04012000ull, 0x04013000ull, 0x04014000ull};
constexpr Block kKcq = {0x04020000ull, 0x04022000ull, 0x04023000ull, 0x04024000ull};
constexpr Block kKgq = {0x04030000ull, 0x04032000ull, 0x04033000ull, 0};
constexpr uint64_t kCsbOff = 0x04040000ull;
constexpr uint64_t kHwRes1Off = 0x04041000ull;  // SET_HW_RESOURCES_1 cleaner_shader_fence page (1 page)
constexpr uint64_t kTestOff = 0x04050000ull;    // test buffers, 0x100 apart
constexpr uint64_t kTestKiq = kTestOff + 0x000, kTestKcq = kTestOff + 0x100, kTestKgq = kTestOff + 0x200;
constexpr uint64_t kUsedHi = 0x04060000ull;     // end of everything above (zeroed before use)
constexpr uint32_t kPage = 0x1000;
// Phase 2.6 (answer 018-2 item 1.4): GCMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR page, zeroed, never handed to anything else
constexpr uint64_t kSysDefaultPage = kUsedHi;

constexpr uint32_t kCsbDwords = 960;            // gfx_v11_0_get_csb_size() for gfx11_cs_data (host test recomputes)
constexpr uint32_t kCsbBytes = kCsbDwords * 4;

// ---- static checks (Director answer 017 Q4) ----
static_assert(kArenaLo >= kForbidTmrHi, "arena must start at or above the end of the TMR window");
static_assert(kArenaLo == 0x01000000ull + 0x03000000ull, "arena starts at kTmrVramOffset + kTmrMax");
static_assert(kArenaHi <= 0x40000000ull, "arena inside the 1 GiB BAR0");
static_assert(kCsbBytes <= kPage, "CSB must not reach the SET_HW_RESOURCES_1 page");
static_assert(kCsbOff + kPage <= kHwRes1Off, "CSB / HW_RES_1 overlap");
static_assert(kUsedHi <= kArenaHi, "layout inside the arena");
static_assert(kSysDefaultPage % kPage == 0 && kSysDefaultPage + kPage <= kArenaHi, "system-aperture default page");
// task 023 (answer 023 P2): DMUB windows (VBIOS / mailbox / trace / fw state), [72, 76) MiB of the arena
constexpr uint64_t kDmubLo = 0x04800000ull, kDmubHi = 0x04C00000ull;
static_assert(inArena(kDmubLo, kDmubHi - kDmubLo) && kDmubLo >= kSysDefaultPage + kPage, "DMUB inside the arena, after CP");
static_assert(kDmubHi - kDmubLo <= 4ull << 20 && kDmubLo % kPage == 0 && kDmubHi % kPage == 0, "DMUB 4 MiB, paged");
static_assert(checkCpuWrite(kDmubLo, kDmubHi - kDmubLo, 0x40000000ull) == kWinOk, "DMUB windows CPU-writable");

// task 031 (answer 031 Q4): VCN0 area (ring, fences, decode test IBs / messages, VCPU stack + context, fw_shared),
// [76, 80) MiB of the arena, MC = fb_start + offset (VMID 0)
constexpr uint64_t kVcnLo = 0x04C00000ull, kVcnSize = 0xB1000ull, kVcnHi = kVcnLo + kVcnSize;
static_assert(inArena(kVcnLo, kVcnSize) && kVcnLo >= kDmubHi && kVcnHi <= kArenaHi && kVcnLo % 0x10000 == 0,
              "VCN0 area inside the arena, after DMUB");
static_assert(!overlaps(kVcnLo, kVcnHi, kForbidLowLo, kForbidLowHi) && !overlaps(kVcnLo, kVcnHi, kForbidTmrLo, kForbidTmrHi) &&
              !overlaps(kVcnLo, kVcnHi, kWin1Lo, kWin1Hi) && !overlaps(kVcnLo, kVcnHi, kArenaLo, kUsedHi) &&
              !overlaps(kVcnLo, kVcnHi, kSysDefaultPage, kSysDefaultPage + kPage) &&
              !overlaps(kVcnLo, kVcnHi, kDmubLo, kDmubHi) && !overlaps(kVcnLo, kVcnHi, kPtPoolLo, kPtPoolHi) &&
              !overlaps(kVcnLo, kVcnHi, kBoPoolLo, kBoPoolHi) && !overlaps(kVcnLo, kVcnHi, kFbLo, kFbHi),
              "VCN0 area disjoint from every other region");
static_assert(checkCpuWrite(kVcnLo, kVcnSize, 0x40000000ull) == kWinOk, "VCN0 area CPU-writable");

constexpr bool blockOk(const Block &b)
{
	return inArena(b.ring, kRingSize) && (b.ring & 0xff) == 0 && b.ring + kRingSize <= b.wb &&
	       inArena(b.wb, kPage) && (b.wb & (kPage - 1)) == 0 && b.wb + kPage <= b.mqd &&
	       inArena(b.mqd, kPage) && (b.mqd & (kPage - 1)) == 0 &&
	       (b.eop == 0 || (b.mqd + kPage <= b.eop && inArena(b.eop, kPage) && (b.eop & 0xff) == 0));
}
constexpr uint64_t blockEnd(const Block &b) { return (b.eop ? b.eop : b.mqd) + kPage; }
static_assert(blockOk(kKiq) && blockOk(kMes) && blockOk(kKcq) && blockOk(kKgq), "queue block layout");
static_assert(blockEnd(kKiq) <= kMes.ring && blockEnd(kMes) <= kKcq.ring && blockEnd(kKcq) <= kKgq.ring &&
              blockEnd(kKgq) <= kCsbOff, "queue blocks overlap");
static_assert(kHwRes1Off + kPage <= kTestOff && kTestKgq + 0x100 <= kUsedHi, "test buffers");
static_assert(kWbWptr % 8 == 0 && kWbFence % 8 == 0 && kWbApiStatus % 8 == 0 && kWbSchCtx % 8 == 0 &&
              kWbQueryFence % 8 == 0, "wb slots 8-aligned");
static_assert(checkCpuWrite(kArenaLo, kArenaHi - kArenaLo, 0x40000000ull) == kWinOk, "arena writable");
static_assert(checkCpuWrite(kForbidTmrHi - 4, 8, 0x40000000ull) == kWinForbiddenTmr, "TMR edge refused");
static_assert(checkCpuWrite(kForbidTmrHi - 4, 8, 0x40000000ull, true) == kWinForbiddenTmr, "TMR edge refused (pools)");
static_assert(checkCpuWrite(kPtPoolLo, 4, 0x40000000ull) == kWinOutside &&
              checkCpuWrite(kPtPoolLo, 4, 0x40000000ull, true) == kWinOk &&
              checkCpuWrite(kPtPoolHi - 4, 8, 0x40000000ull, true) == kWinOutside &&
              checkCpuWrite(kBoPoolHi - 4, 4, 0x40000000ull, true) == kWinOk &&
              checkCpuWrite(kArenaHi - 4, 8, 0x40000000ull, true) == kWinOutside, "pool windows (018)");
static_assert(kPtPoolLo == kArenaHi && kPtPoolHi == kBoPoolLo, "pools follow the arena");
// task 022 (answer D1): the framebuffer slice ends the BO pool, closes the 1 GiB BAR0, and is never a BO
static_assert(kFbLo == kBoPoolHi && kFbHi == 0x40000000ull && kFbHi - kFbLo == 48 * kMiB, "fb slice [976M, 1G)");
static_assert(!overlaps(kFbLo, kFbHi, kForbidLowLo, kForbidLowHi) && !overlaps(kFbLo, kFbHi, kForbidTmrLo, kForbidTmrHi) &&
              !overlaps(kFbLo, kFbHi, kArenaLo, kArenaHi) && !overlaps(kFbLo, kFbHi, kPtPoolLo, kPtPoolHi) &&
              !overlaps(kFbLo, kFbHi, kBoPoolLo, kBoPoolHi), "fb slice disjoint from every other range");
static_assert(checkCpuWrite(kFbLo, kFbHi - kFbLo, 0x40000000ull, true) == kWinOk &&
              checkCpuWrite(kFbLo, 4, 0x40000000ull) == kWinOutside &&
              checkCpuWrite(kBoPoolHi - 4, 8, 0x40000000ull, true) == kWinOutside &&
              checkCpuWrite(kFbHi - 4, 8, 0x40000000ull, true) == kWinOutside &&
              checkCpuWrite(kFbLo, kFbHi - kFbLo, kFbHi - 4096, true) == kWinBar, "fb window (022)");

}  // namespace cplayout
}  // namespace rdna3
