// SPDX-License-Identifier: MIT
// RDNA3Graphics — NBIO 4.3 doorbell aperture + S2A routing, CP doorbell ranges and the BAR2 doorbell policy
// (Phase 2.5, Director answer 017 Q2). Freestanding C++17 (host-testable).
//
// Reference: torvalds/linux 368c8aaaef5e
//   nbio_v4_3.c   nbio_v4_3_enable_doorbell_aperture(): RCC_DEV0_EPF0_RCC_DOORBELL_APER_EN.BIF_DOORBELL_APER_EN
//                 nbio_v4_3_gc_doorbell_init(): S2A_DOORBELL_ENTRY_0_CTRL = 0x30000007, ENTRY_3_CTRL = 0x3000000d
//                 nbio_v4_3_get_pcie_index_offset(): BIF_BX_PF0_RSMU_INDEX/DATA (the RREG32/WREG32_PCIE pair)
//   nbio_4_3_0_offset.h  regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN 0x00c0 BASE_IDX 2 (NBIF base[2] 0xD20 -> 0xDE0);
//                 regS2A_DOORBELL_ENTRY_0_CTRL 0x4f7640 BASE_IDX 3 (NBIF base[3] 0x10400 -> 0x507A40, beyond BAR5 ->
//                 amdgpu_reg_pcie_wr32(reg * 4))
//   amdgpu_doorbell.h  AMDGPU_NAVI10_DOORBELL_* (soc21_doorbell_index_init)
//   gfx_v11_0.c   gfx_v11_0_cp_set_doorbell_range(): RB LOWER/UPPER = (gfx_ring0 * 2) << 2 / (gfx_userqueue_end * 2) << 2,
//                 MEC LOWER/UPPER = (kiq * 2) << 2 / (userqueue_end * 2) << 2
//                 ring->doorbell_index = assignment << 1 (64-bit doorbells), WDOORBELL64(doorbell_index, wptr) writes
//                 the BAR2 byte offset doorbell_index * 4
// Director answer 017: RSMU path (not PCIE_INDEX2), no selfring aperture, no aggregated doorbells, 4 ring doorbells.
#pragma once

#include <stdint.h>

namespace rdna3 {
namespace nbio43db {

// ---- NBIO ----
constexpr uint32_t kDoorbellAperEnLocal = 0x00c0, kDoorbellAperEnSeg = 2, kDoorbellAperEnExpected = 0x0DE0;
constexpr uint32_t kDoorbellAperEnBit = 0x00000001u;   // BIF_DOORBELL_APER_EN
constexpr uint32_t kS2aEntry0Local = 0x4f7640, kS2aEntry3Local = 0x4f7643, kS2aSeg = 3;
constexpr uint32_t kS2aEntry0Dword = 0x507A40, kS2aEntry3Dword = 0x507A43;
constexpr uint32_t kS2aEntry0Smn = kS2aEntry0Dword * 4u, kS2aEntry3Smn = kS2aEntry3Dword * 4u;
constexpr uint32_t kS2aEntry0Value = 0x30000007u, kS2aEntry3Value = 0x3000000du;
static_assert(kS2aEntry0Smn == 0x0141E900u && kS2aEntry3Smn == 0x0141E90Cu, "S2A SMN byte addresses");

// The only SMN (RSMU index/data) writes the kext may issue.
constexpr bool smnWriteAllowed(uint32_t smnByteAddr)
{
	return smnByteAddr == kS2aEntry0Smn || smnByteAddr == kS2aEntry3Smn;
}

// ---- SOC21 doorbell assignment (64-bit doorbells: index << 1 dwords) ----
constexpr uint32_t kAsgKiq = 0x000, kAsgMecRing0 = 0x003, kAsgMesRing0 = 0x00B, kAsgMesRing1 = 0x00C,
                   kAsgUserqueueEnd = 0x08A, kAsgGfxRing0 = 0x08B, kAsgGfxUserqueueEnd = 0x0FF;
constexpr uint32_t doorbellIndex(uint32_t asg) { return asg << 1; }       // ring->doorbell_index (dwords)
constexpr uint32_t doorbellByte(uint32_t index) { return index * 4u; }     // BAR2 byte offset

constexpr uint32_t kDbIdxMes = doorbellIndex(kAsgMesRing0);    // 0x16
constexpr uint32_t kDbIdxKiq = doorbellIndex(kAsgMesRing1);    // 0x18
constexpr uint32_t kDbIdxKcq0 = doorbellIndex(kAsgMecRing0);   // 0x06
constexpr uint32_t kDbIdxKgq0 = doorbellIndex(kAsgGfxRing0);   // 0x116
constexpr uint32_t kDbByteMes = doorbellByte(kDbIdxMes), kDbByteKiq = doorbellByte(kDbIdxKiq),
                   kDbByteKcq0 = doorbellByte(kDbIdxKcq0), kDbByteKgq0 = doorbellByte(kDbIdxKgq0);
static_assert(kDbByteMes == 0x58 && kDbByteKiq == 0x60 && kDbByteKcq0 == 0x18 && kDbByteKgq0 == 0x458, "doorbells");

constexpr uint32_t kRbRangeLower = (kAsgGfxRing0 * 2) << 2, kRbRangeUpper = (kAsgGfxUserqueueEnd * 2) << 2;
constexpr uint32_t kMecRangeLower = (kAsgKiq * 2) << 2, kMecRangeUpper = (kAsgUserqueueEnd * 2) << 2;
static_assert(kRbRangeLower == 0x458 && kRbRangeUpper == 0x7F8 && kMecRangeLower == 0 && kMecRangeUpper == 0x450,
              "CP doorbell ranges");
static_assert(kDbByteKgq0 >= kRbRangeLower && kDbByteKgq0 <= kRbRangeUpper, "KGQ0 doorbell inside the RB range");
static_assert(kDbByteMes <= kMecRangeUpper && kDbByteKiq <= kMecRangeUpper && kDbByteKcq0 <= kMecRangeUpper,
              "MEC/MES doorbells inside the MEC range");

// ---- BAR2 doorbell write policy ----
enum DbStatus : int {
	kDbOk = 0,
	kDbNotAllowed = 100,   // offset not in the allowlist
	kDbAlign,              // not 8-byte aligned
	kDbBounds,             // byteOff + 8 > BAR2 size
};
constexpr uint32_t kDbAllow[] = {kDbByteKcq0, kDbByteMes, kDbByteKiq, kDbByteKgq0};
constexpr int checkDoorbell(uint32_t byteOff, uint64_t bar2Size)
{
	bool listed = false;
	for (uint32_t a : kDbAllow) listed = listed || a == byteOff;
	if (!listed) return kDbNotAllowed;
	if (byteOff & 7) return kDbAlign;
	if ((uint64_t)byteOff + 8 > bar2Size) return kDbBounds;
	return kDbOk;
}
static_assert(checkDoorbell(0x58, 0x200000) == kDbOk && checkDoorbell(0x5c, 0x200000) == kDbNotAllowed &&
              checkDoorbell(0x458, 0x458) == kDbBounds, "doorbell policy");

const char *dbStatusName(int s);

}  // namespace nbio43db
}  // namespace rdna3
