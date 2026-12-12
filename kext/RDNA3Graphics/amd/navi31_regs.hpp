// SPDX-License-Identifier: MIT
// RDNA3Graphics — the minimum Navi 31 register set for Phase 1.0, all verified against Linux upstream
// (torvalds/linux 368c8aaaef5e; see third_party/amdgpu-headers/README.md). All offsets are DWORD offsets
// into BAR5 (the MMIO register BAR); byte offset = dword * 4.
#pragma once

#include <stdint.h>

namespace rdna3 {
namespace regs {

// amdgpu_discovery.c: "These registers are consistent across all the SOCs"
//   #define mmRCC_CONFIG_MEMSIZE 0xde3   -> VRAM size in MiB (RREG32, before IP discovery is known)
//   #define mmMM_INDEX    0x0
//   #define mmMM_INDEX_HI 0x6
//   #define mmMM_DATA     0x1
//   #define mmMP0_SMN_C2PMSG_33 0x16061  -> bit 31 set once IFWI init has completed (polled up to 2 s)
//   #define mmDRIVER_SCRATCH_0/1/2 0x94/0x95/0x96 -> TMR offset lo/hi and size (fallback discovery location)
// Cross-check with nbio_4_3_0_offset.h (NBIF 4.3.0, hw_id 108):
//   regRCC_DEV0_EPF0_RCC_CONFIG_MEMSIZE = 0x00c3, BASE_IDX 2; golden-dump NBIF base_addr[2] = 0x00000D20
//     -> 0x0D20 + 0x00C3 = 0x0DE3  (== mmRCC_CONFIG_MEMSIZE)
//   regBIF_BX_PF0_MM_INDEX = 0x0000, regBIF_BX_PF0_MM_DATA = 0x0001, regBIF_BX_PF0_MM_INDEX_HI = 0x0006, BASE_IDX 0;
//     NBIF base_addr[0] = 0x00000000 -> 0x0 / 0x1 / 0x6
constexpr uint32_t kRccConfigMemsize = 0x0DE3;
constexpr uint32_t kMmIndex          = 0x0000;
constexpr uint32_t kMmData           = 0x0001;
constexpr uint32_t kMmIndexHi        = 0x0006;
constexpr uint32_t kMp0SmnC2pmsg33   = 0x16061;
constexpr uint32_t kDriverScratch0   = 0x0094;
constexpr uint32_t kDriverScratch1   = 0x0095;
constexpr uint32_t kDriverScratch2   = 0x0096;

// amdgpu_device_mm_access(): per dword
//   WREG32(mmMM_INDEX, (uint32_t)pos | 0x80000000);   // bit 31 selects the VRAM (framebuffer) aperture
//   if ((pos >> 31) != last_hi) WREG32(mmMM_INDEX_HI, pos >> 31);
//   value = RREG32(mmMM_DATA);
// pos and size must be 4-byte aligned. Linux serialises with adev->mmio_idx_lock.
constexpr uint32_t kMmIndexVramFlag = 0x80000000u;
constexpr unsigned kMmIndexHiShift  = 31;

constexpr uint16_t kPciVendorAmd   = 0x1002;
constexpr uint16_t kPciDeviceNavi31 = 0x744C;

}  // namespace regs
}  // namespace rdna3
