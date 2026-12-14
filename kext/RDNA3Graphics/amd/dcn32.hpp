// SPDX-License-Identifier: MIT
// RDNA3Graphics — DCN 3.2 (DMU, hw_id 271) for task 023 / Phase 5.1: the register table, the Stage A read-only survey and
// its plausibility verdict, and the VBIOS ROM read (Stage C'). Freestanding C++17 over rdna3::RegIo, so the host unit
// test (tools/test_dcn.cpp) runs it against a simulated register file.
//
// Upstream reference: Linux 368c8aaaef5e (dcn_3_2_0_offset.h / dcn_3_2_0_sh_mask.h; dmub_dcn32.c; amdgpu_bios.c
// amdgpu_read_bios_from_rom + amdgpu_soc15_read_bios_from_rom; nbio_v4_3.c get_rom_offset; smuio_v13_0_6.c).
//
// Registers are never written here: the survey reads only kS registers (no side effects). The ROM read writes one
// register (SMUIO ROM_INDEX) through io.wreg, which the kext binds to its allow-listed BAR5 write.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "amd/hwio.hpp"

namespace rdna3 {
namespace dcn32 {

// kS surveyed (read-only, no side effect); kW written by task 023 code; kL DP link-training register (task 024 Stage D,
// allow-listed at run time for the one DIG instance it drives); kF firmware-side only (DMUB REG_WAIT), never host I/O;
// kE written by the task 026 pipe-0 scanout (amd/dcn32_scanout; DIGn / DPn: the one instance it drives, at run time).
enum : uint8_t { kS = 1, kW = 2, kL = 4, kF = 8, kE = 16 };

enum Reg : uint16_t {
#define X(name, seg, local, flags) name,
#include "amd/dcn32_regs.inc"
#undef X
	kNumRegs
};

struct RegDef {
	const char *name;
	uint8_t seg;
	uint16_t local;
	uint8_t flags;
};
inline constexpr RegDef kRegs[kNumRegs] = {
#define X(name, seg, local, flags) {#name, seg, local, flags},
#include "amd/dcn32_regs.inc"
#undef X
};

// DMU segment bases of the golden discovery dump (die/0/271/0/base_addr); resolveExact checks every dword against
// kGoldenSeg[seg] + local.
constexpr uint32_t kGoldenSeg[5] = {0x00000012u, 0x000000C0u, 0x000034C0u, 0x00009000u, 0x02403C00u};
constexpr uint32_t goldenDw(Reg r) { return kGoldenSeg[kRegs[r].seg] + kRegs[r].local; }
static_assert(goldenDw(DMCUB_GPINT_DATAIN1) == 0x34c0u + 0x01f8u, "amdgpu_dm_dmub.c:398 hard-codes 0x34c0 + 0x01f8");
static_assert(goldenDw(HPD0_DC_HPD_INT_STATUS) == 0x53d4u, "PhxHpd.h: HPD0 INT_STATUS at BAR5 dword 0x53D4");
static_assert(goldenDw(DP_AUX0_AUX_CONTROL) == 0x34c0u + 0x1f50u, "PhxDdc.h AUX0 base");

// SMUIO 13.0.6 ROM_INDEX / ROM_DATA (smuio_13_0_6_offset.h 0xe4 / 0xe5, BASE_IDX 0; SMUIO seg0 0x16800) and NBIO 4.3.0
// REGS_ROM_OFFSET_CTRL (nbio_4_3_0_offset.h 0xcc23, BASE_IDX 5; NBIF seg5 0x04040000: beyond BAR5, read through SMN).
constexpr uint32_t kSmuioRomIndexLocal = 0xe4, kSmuioRomDataLocal = 0xe5;
constexpr uint32_t kSmuioRomIndexGolden = 0x168e4, kSmuioRomDataGolden = 0x168e5;
constexpr uint32_t kNbioRomOffsetCtrlLocal = 0xcc23;
constexpr uint32_t kNbioRomOffsetCtrlGolden = 0x04040000u + 0xcc23u;
constexpr uint32_t kRomOffsetMask = 0x7f;      // REGS_ROM_OFFSET_CTRL__ROM_OFFSET_MASK
constexpr uint32_t kRomOffsetShift = 17;       // amdgpu_soc15_read_bios_from_rom: rom_offset << 17

// Field bits (dcn_3_2_0_sh_mask.h)
constexpr uint32_t kDcDmcubEnable = 1u << 16;          // CC_DC_PIPE_DIS__DC_DMCUB_ENABLE
constexpr uint32_t kDmcubEnable = 1u << 16;            // DMCUB_CNTL__DMCUB_ENABLE
constexpr uint32_t kDmcubTraceportEn = 1u << 19;       // DMCUB_CNTL__DMCUB_TRACEPORT_EN
constexpr uint32_t kDmcubPwaitStatus = 1u << 20;       // DMCUB_CNTL__DMCUB_PWAIT_MODE_STATUS
constexpr uint32_t kDmcubSoftReset = 1u << 0;          // DMCUB_CNTL2__DMCUB_SOFT_RESET
constexpr uint32_t kGlobalTimerEnable = 1u << 12;      // DCHUBBUB_GLOBAL_TIMER_CNTL__DCHUBBUB_GLOBAL_TIMER_ENABLE
constexpr uint32_t kGlobalTimerRefdivMask = 0xfu;      // DCHUBBUB_GLOBAL_TIMER_REFDIV
constexpr uint32_t kDispclkWdividerMask = 0x7fu;       // DENTIST_DISPCLK_CNTL__DENTIST_DISPCLK_WDIVIDER
constexpr uint32_t kUsTimeBaseDivMask = 0x7fu;         // MICROSECOND_TIME_BASE_DIV__MICROSECOND_TIME_BASE_DIV
constexpr uint32_t kHpdSense = 1u << 1;                // DC_HPD_INT_STATUS__DC_HPD_SENSE
constexpr uint32_t kHpdSenseDelayed = 1u << 4;         // DC_HPD_INT_STATUS__DC_HPD_SENSE_DELAYED
constexpr uint32_t kHpdEn = 1u << 28;                  // DC_HPD_CONTROL__DC_HPD_EN
constexpr uint32_t kOtgMasterEn = 1u << 0;             // OTG_CONTROL__OTG_MASTER_EN
constexpr uint32_t kFaultBits = (1u << 18) | (1u << 19) | (1u << 20);   // DMCUB_INTERRUPT_STATUS faults

constexpr unsigned kNumHpd = 5, kNumAux = 5, kNumDdc = 5;

// Resolved dwords (0 = unresolved). The kext fills dw[] through IpRegTable::resolveExact.
struct Regs {
	uint32_t dw[kNumRegs];
	uint32_t romIndex, romData;     // SMUIO
	uint32_t romOffsetCtrlDw;       // NBIO (SMN byte address = dw * 4)
	bool ok;                        // every DMU register resolved
};

// ---- Stage A: read-only survey -------------------------------------------------------------------------------------
struct Survey {
	uint32_t v[kNumRegs];          // kS registers only (others 0)
	bool read[kNumRegs];
	uint32_t timer0, timer1;       // DMCUB_TIMER_CURRENT, 1 ms apart
	uint32_t count;                // registers read
};
void survey(const RegIo &io, const Regs &r, Survey *s);

enum : uint32_t {   // Verdict.reasons bits
	kWhyDmcubDisabled = 1u << 0,   // CC_DC_PIPE_DIS.DC_DMCUB_ENABLE == 0
	kWhyTimerDead = 1u << 1,       // DCHUBBUB_GLOBAL_TIMER_CNTL.ENABLE == 0
	kWhyDispclkZero = 1u << 2,     // DENTIST_DISPCLK_CNTL.WDIVIDER == 0
	kWhyUsDivZero = 1u << 3,       // MICROSECOND_TIME_BASE_DIV == 0
	kWhyDmuAllSame = 1u << 4,      // every surveyed DMCUB register reads 0 or every one reads 0xffffffff
	kWhyPinsDead = 1u << 5,        // HPD / AUX / I2C registers all 0xffffffff (or all 0)
	kWhyUnresolved = 1u << 6,      // a register did not resolve
	kWhyDmcubRunning = 1u << 7,    // informational: DMCUB_CNTL.ENABLE already set (a GOP / earlier driver started it)
};
struct Verdict {
	uint32_t reasons;
	bool dmubOk;    // Stage B may run
	bool pinsOk;    // Stage C may run
};
Verdict judge(const Survey &s, bool resolved);
// "dmcub-disabled,timer-dead" (or "plausible"), into buf
const char *reasonsText(uint32_t reasons, char *buf, size_t len);

// ---- Stage C': VBIOS ROM through SMUIO ROM_INDEX / ROM_DATA --------------------------------------------------------
constexpr uint32_t kRomMax = 256 * 1024;       // AMD_VBIOS_LENGTH(header) <= 255 * 512
struct RomResult {
	uint32_t romOffset;     // REGS_ROM_OFFSET_CTRL.ROM_OFFSET
	uint32_t startIndex;    // romOffset << 17
	uint32_t length;        // AMD_VBIOS_LENGTH rounded to 4 (0 = no valid header)
	bool smnOk, sigOk, atomOk;
	uint8_t header[0x40];
};
// Reads the header, then the whole image into buf (cap bytes). Writes ROM_INDEX twice (header, image).
bool readRom(const RegIo &io, const Regs &r, uint8_t *buf, uint32_t cap, RomResult *res);

}  // namespace dcn32
}  // namespace rdna3

