// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 029 (W4): per-VMID soft recovery of a user queue stalled by a shader VM fault.
//
// What it does (Linux v6.8 amdgpu_ring_soft_recovery + gfx_v11_0_ring_soft_recovery; Vermilion PhxRecover.h, proven on a
// Navi 31 box as KILL-DRAINED-PASS-1123): with the GFX hub's protection-fault default page on, a shader store to an
// unmapped VA drains out of the TCP against that page, but the faulting wave can stay resident and its queue never
// retires. One SQ_CMD write that kills every wave of the faulting VMID (CMD 3 KILL | MODE 1 BROADCAST | CHECK_VMID |
// VM_ID << 28) lets the queue go on: its RELEASE_MEM fence retires. Linux repeats the write for up to 10 ms until the
// fence signals; so does softRecover(). Then the latched STATUS / ADDR are cleared as gmc_v11_0_process_interrupt does
// (WREG32_P(CNTL, 1, ~1)), here as a pulse: CNTL | CLEAR_PROTECTION_FAULT_STATUS_ADDR, read back, CNTL & ~1.
//
// Our VMIDs differ from Vermilion's: user contexts get VMID 1..7 (amd/gpuvm.hpp kFirstVmid / kNumVmids, answer 018
// item 1 option A), VMID 0 is the kernel's, 8..15 belong to MES. killValue() returns 0 for anything outside 1..7, and
// no kill is ever written without CHECK_VMID (bit 7): a broadcast kill without it would hit every wave on the GPU.
//
// Gate (PhxFaultDef.h / TCP-KILL-1123: without the default page the kill does not unstick the TCP): CNTL must hold
// all eleven *_PROTECTION_FAULT_ENABLE_DEFAULT bits (0x1FFC). Our hub enable leaves CNTL at 0x3FFFFFFC (the default
// bits plus the interrupt enables, CRASH_ON_* clear) with DEFAULT_ADDR on a wired, zeroed system page: it passes as is.
//
// Target (answer 029-2, Linux amdgpu_job_timedout -> amdgpu_ring_soft_recovery(ring, job->vmid, fence)): the VMID of
// the stalled queue's oldest unretired submission (`jobVmid`, tracked per queue entry). A live s2 run showed a store to
// an unmapped VA can stall the wave with no fault latched at all (STATUS 0, no IV, GFX busy), so a latched fault is not
// required: with jobVmid known the kill goes there either way; a latched fault of that VMID adds the CNTL clear pulse
// (trigger "fault"), none (or one of another VMID, left alone: trigger "stall", mismatch noted) means SQ_CMD only.
// Without jobVmid (not tracked) the latched fault's VMID is the target, as before; neither means no recovery.
//
// Writes: SQ_CMD and GCVM_L2_PROTECTION_FAULT_CNTL only (nothing on MMHUB, no reset, no RLC / CP register).
// Freestanding (no IOKit): tools/test_recover.cpp drives it through RegIo.
#pragma once

#include <stdint.h>

#include "amd/hwio.hpp"

namespace rdna3 {
namespace recover {

// gc_11_0_0_offset.h locals (segment 0) and their absolute dwords with the golden GC base 0x1260 (the kext resolves
// them through the IP Discovery table and refuses to run when the result differs)
constexpr uint32_t kGcBase0 = 0x1260;
constexpr uint32_t kSqCmdLocal = 0x111b;    // regSQ_CMD (write-only)
constexpr uint32_t kCntlLocal = 0x15c4;     // regGCVM_L2_PROTECTION_FAULT_CNTL
constexpr uint32_t kStatusLocal = 0x15c8;   // regGCVM_L2_PROTECTION_FAULT_STATUS
constexpr uint32_t kAddrLoLocal = 0x15c9, kAddrHiLocal = 0x15ca;   // ..._ADDR_LO32 / HI32 (page >> 12)
constexpr uint32_t kSqCmdDw = kSqCmdLocal + kGcBase0, kCntlDw = kCntlLocal + kGcBase0, kStatusDw = kStatusLocal + kGcBase0,
                   kAddrLoDw = kAddrLoLocal + kGcBase0, kAddrHiDw = kAddrHiLocal + kGcBase0;
static_assert(kSqCmdDw == 0x237B && kCntlDw == 0x2824 && kStatusDw == 0x2828 && kAddrLoDw == 0x2829 && kAddrHiDw == 0x282A,
              "Vermilion PhxRecover.h / PhxFaultDef.h absolute dwords");
// never an MMHUB register, never the MMVM invalidation semaphores
static_assert(kSqCmdDw < 0x1A000 && kCntlDw < 0x1A000, "GC only");

// answer 029-2: the read-only stall dump (before and after a recovery; never written). GC segment 0 locals
// (gc_11_0_0_offset.h, cross-checked by tools/test_recover.cpp); the kext adds IH_RB_RPTR / WPTR from its IH registers.
struct DumpReg {
	const char *name;
	uint32_t local;
};
constexpr DumpReg kDump[] = {
	{"GRBM_STATUS", 0x0da4},
	{"GRBM_STATUS2", 0x0da2},
	{"CP_CPC_STATUS", 0x0e24},
	{"CP_CPC_BUSY_STAT", 0x0e25},
	{"GCVM_L2_STATUS", 0x15bf},
	{"GCUTCL2_GROUP_RET_FAULT_STATUS", 0x15bb},
	{"GCVM_L2_PROTECTION_FAULT_CNTL", kCntlLocal},
	{"GCVM_L2_PROTECTION_FAULT_CNTL2", 0x15c5},
	{"GCVM_L2_PROTECTION_FAULT_STATUS", kStatusLocal},
	{"GCVM_L2_PROTECTION_FAULT_ADDR_LO32", kAddrLoLocal},
	{"GCVM_L2_PROTECTION_FAULT_ADDR_HI32", kAddrHiLocal},
};
constexpr uint32_t kDumpCount = sizeof(kDump) / sizeof(kDump[0]);

constexpr uint32_t kFirstUserVmid = 1, kLastUserVmid = 7;
// SQ_CMD (gc_11_0_0_sh_mask.h): CMD [2:0] = 3 KILL, MODE [6:4] = 1 BROADCAST, CHECK_VMID [7] = 1, VM_ID [31:28]
constexpr uint32_t kSqCmdKill = 0x3u, kSqModeBroadcast = 0x1u << 4, kSqCheckVmid = 0x1u << 7;
constexpr uint32_t kKillBase = kSqCmdKill | kSqModeBroadcast | kSqCheckVmid;
static_assert(kKillBase == 0x00000093u, "Linux gfx_v11_0_ring_soft_recovery / Vermilion kKillBase");
constexpr uint32_t kKillTries = 10, kKillStepUs = 1000;   // amdgpu_ring_soft_recovery: 10 ms at most
// GCVM_L2_PROTECTION_FAULT_CNTL
constexpr uint32_t kCntlClear = 0x1u;                       // CLEAR_PROTECTION_FAULT_STATUS_ADDR
constexpr uint32_t kCntlEnableDefault = 0x00001FFCu;        // bits 2..12: the eleven *_ENABLE_DEFAULT fields
constexpr uint32_t kCntlCrash = 0xC0000000u;                // CRASH_ON_NO_RETRY_FAULT / CRASH_ON_RETRY_FAULT

// 0 for VMID 0 (kernel) and anything above 7 (MES / not ours); else the kill with CHECK_VMID
constexpr uint32_t killValue(uint32_t vmid)
{
	return (vmid >= kFirstUserVmid && vmid <= kLastUserVmid) ? (kKillBase | (vmid << 28)) : 0u;
}
static_assert(killValue(0) == 0 && killValue(8) == 0 && killValue(15) == 0 && killValue(16) == 0, "never VMID 0 / 8+");
static_assert(killValue(1) == 0x10000093u && killValue(7) == 0x70000093u, "VMID 1..7");

// GCVM_L2_PROTECTION_FAULT_STATUS (gc_11_0_0_sh_mask.h)
struct Fault {
	uint32_t raw;
	bool more;          // bit 0 MORE_FAULTS
	uint32_t walker;    // bits 1-3 WALKER_ERROR
	uint32_t perm;      // bits 4-7 PERMISSION_FAULTS
	bool mapping;       // bit 8 MAPPING_ERROR
	uint32_t cid;       // bits 9-17 CID (0x08 = TCP on GC 11)
	bool rw;            // bit 18 RW (1 = write)
	uint32_t vmid;      // bits 20-23 VMID
};
Fault decodeFault(uint32_t status);
inline bool latched(const Fault &f) { return f.mapping || f.perm; }
// the faulting page address from ADDR_LO32 / HI32 (both hold the page number; HI32 bits 3:0 = address bits 47:44)
inline uint64_t faultAddr(uint32_t lo, uint32_t hi) { return ((static_cast<uint64_t>(hi & 0xFu) << 32) | lo) << 12; }

struct Regs {
	uint32_t sqCmd, cntl, status;
};
constexpr Regs kRegs{kSqCmdDw, kCntlDw, kStatusDw};

// What the kext supplies: the registers (resolved), the VMIDs a live context holds (bit v = VMID v), the VMID of the
// stalled queue's oldest unretired submission (0 = not tracked), and the progress test: true once the stall retired.
struct Env {
	RegIo io;
	Regs r;
	uint32_t activeMask;
	uint32_t jobVmid;
	void *ctx;
	bool (*fenceMoved)(void *ctx);
};

enum Result : int {
	kRecovered = 0,      // the fence moved after `tries` kills
	kFailed,             // 10 kills, the fence never moved (status cleared all the same)
	kRefusedNoDefault,   // CNTL lacks an ENABLE_DEFAULT bit (or has CRASH_ON_*): nothing written
	kRefusedNoFault,     // no jobVmid and STATUS has neither MAPPING_ERROR nor PERMISSION_FAULTS: nothing written
	kRefusedVmid,        // the target is VMID 0 or 8..15: nothing written
	kRefusedInactive,    // the target is a user VMID no live context holds with work in flight: nothing written
	kRefusedArgs,        // incomplete Env: nothing written
};
const char *resultName(int r);

enum Trigger : int {
	kTrigNone = 0,   // refused before a target was chosen
	kTrigFault,      // a latched fault of the target VMID: kills, then the CNTL clear pulse
	kTrigStall,      // no latched fault of the target (job->vmid): kills only
};
const char *triggerName(int t);

struct Report {
	int result;
	int trigger;
	uint32_t vmid;         // the target
	bool mismatch;         // a fault was latched for a VMID other than jobVmid (left latched)
	Fault fault;
	uint32_t tries;        // SQ_CMD writes
	uint32_t kill;         // the value written
	uint32_t cntlBefore, cntlPulse, cntlAfter;   // CNTL as found, read back with CLEAR set, read back restored
	uint32_t statusAfter;
	uint32_t writes;       // every register write (SQ_CMD, + 2 CNTL on the fault trigger)
};

// Preconditions and the target, then up to kKillTries kills (kKillStepUs apart, stopping as soon as fenceMoved()), then
// on the fault trigger the CNTL clear pulse. Every refusal writes nothing.
int softRecover(const Env &e, Report *out);

}  // namespace recover
}  // namespace rdna3
