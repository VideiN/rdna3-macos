// SPDX-License-Identifier: MIT
// RDNA3Graphics — GFX 11.0.0 coarse/medium-grain clock gating (task 026 answer 5, R-CG2) (freestanding C++17).
//
// Without it the PMFW counts GFX as always busy: 100 % GFX activity, ~290 W, hotspot climbing at idle (R1).
// Reference: torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/amdgpu/gfx_v11_0.c
//   gfx_v11_0_update_gfx_clock_gating(enable) inside amdgpu_gfx_rlc_enter/exit_safe_mode
//   (gfx_v11_0_set_safe_mode: RLC_SAFE_MODE = CMD | MESSAGE(1), wait CMD == 0; unset: RLC_SAFE_MODE = CMD)
// Register values: Vermilion tools/phxctl/gfx_cg.sh (MIT), taken from a register trace of Linux amdgpu on a Navi 31.
//   enable:  MGCG_OVERRIDE 0x000607e7 -> CGCG_CGLS_CTRL 0x0000363f -> CP_RB_WPTR_POLL_CNTL 0x00900100 ->
//            CP_INT_CNTL |= 0x003c0000 -> SDMA0/1_RLC_CGCG_CTRL 0x00400002 -> MGCG_OVERRIDE 0x000600c1 ->
//            CP_INT_CNTL_RING0 |= 0x003c0000
//   disable: the values the bring-up leaves (MGCG_OVERRIDE 0x000607ff, CGCG_CGLS_CTRL 0x0001003c, POLL 0x00400000,
//            both CP_INT masks cleared, SDMA*_RLC_CGCG_CTRL 0x00400000)
// GC must be idle (all queues idle, nothing submitted) when this runs.
#pragma once

#include <stdint.h>

#include "hwio.hpp"

namespace rdna3 {
namespace gfx11cg {

// order == regs::kGfxCgRegDefs (navi31_regs.hpp)
struct Regs {
	uint32_t safeMode, mgcgOverride, cgcgCglsCtrl, cpRbWptrPollCntl, cpIntCntlRing0, cpIntCntl, sdma0Cgcg, sdma1Cgcg,
	    rlcSdmaIntStat;
};
constexpr unsigned kRegCount = sizeof(Regs) / sizeof(uint32_t);

// gc_11_0_0_sh_mask.h: RLC_SAFE_MODE CMD bit 0, MESSAGE bits 1..4
constexpr uint32_t kSafeModeCmd = 0x00000001u, kSafeModeEnter = 0x00000003u, kSafeModeExit = 0x00000001u;
constexpr uint32_t kSafeModePollUs = 10000;   // gfx_v11_0_set_safe_mode: adev->usec_timeout (100000) / 10

// enable (Linux on Navi 31)
constexpr uint32_t kMgcgOverrideCgcg = 0x000607e7u;   // CGCG / CGLS overrides dropped
constexpr uint32_t kCgcgCglsOn = 0x0000363fu;         // CGCG_EN | CGLS_EN, Linux idle thresholds
constexpr uint32_t kCpRbWptrPollOn = 0x00900100u;
constexpr uint32_t kCpIntIdleMask = 0x003c0000u;      // CMP_BUSY | CNTX_BUSY | CNTX_EMPTY | GFX_IDLE interrupts
constexpr uint32_t kSdmaCgcgOn = 0x00400002u;
constexpr uint32_t kMgcgOverrideOn = 0x000600c1u;     // MGCG / MGLS on
// disable (bring-up / reset values)
constexpr uint32_t kMgcgOverrideOff = 0x000607ffu;
constexpr uint32_t kCgcgCglsOff = 0x0001003cu;
constexpr uint32_t kCpRbWptrPollOff = 0x00400000u;
constexpr uint32_t kSdmaCgcgOff = 0x00400000u;

enum Status : int {
	kOk = 0,
	kErrArgs = 120,
	kErrSafeMode,     // RLC did not clear RLC_SAFE_MODE.CMD within kSafeModePollUs (nothing written; exit sent)
	kErrReadback,     // a register did not read back as written
};

struct Snapshot {
	uint32_t mgcgOverride, cgcgCglsCtrl, cpRbWptrPollCntl, cpIntCntlRing0, cpIntCntl, sdma0Cgcg, sdma1Cgcg,
	    rlcSdmaIntStat, safeMode;
};

struct Result {
	int status;
	Snapshot before, after;
	uint32_t safeModePolls;   // 1 us polls until CMD == 0
	uint32_t writes;
};

// Enters RLC safe mode, writes the sequence, exits safe mode, reads everything back.
int enable(const RegIo &io, const Regs &r, Result *res);
// Same frame, writes the disable values.
int disable(const RegIo &io, const Regs &r, Result *res);
// Reads the CG registers (no writes).
void snapshot(const RegIo &io, const Regs &r, Snapshot *s);

const char *statusName(int s);

}  // namespace gfx11cg
}  // namespace rdna3
