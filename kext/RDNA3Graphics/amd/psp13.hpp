// SPDX-License-Identifier: MIT
// RDNA3Graphics — PSP 13.0.0 (MP0) bootloader: load KDB / SPL / SYS_DRV / SOS, freestanding C++17.
// Source: torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/amdgpu/psp_v13_0.c, amdgpu_psp.c, amdgpu_psp.h.
//
// psp_hw_start() (bare metal) calls, in this order, each only if the component is present (size != 0):
//   kdb, spl, sys, soc_drv, intf_drv, dbg_drv, ras_drv, ipkeymgr_drv(*), spdm_drv, sos
//   (*) psp_v13_0_funcs has no bootloader_load_ipkeymgr_drv -> never loaded on MP0 13.x.
// psp_v13_0_bootloader_load_spl() hands &psp->kdb (the KDB blob) with PSP_BL__LOAD_TOS_SPL_TABLE; it is gated on
//   the SPL descriptor being present. Reproduced as-is.
// psp_v13_0_bootloader_load_component(bin, cmd):
//   if (C2PMSG_81 != 0) return 0                         // sOS already alive -> skip
//   wait_for_bootloader                                  // (C2PMSG_35 & 0xffffffff) == 0x80000000
//   psp_copy_fw(bin)                                     // memset(fw_pri_buf, 0, 1 MiB); memcpy(bin)
//   C2PMSG_36 <- (u32)(fw_pri_mc_addr >> 20)             // 1 MiB units (fw_pri_bo is PSP_1_MEG aligned)
//   C2PMSG_35 <- cmd
//   wait_for_bootloader
// psp_v13_0_bootloader_load_sos(): same prologue, cmd PSP_BL__LOAD_SOSDRV, then mdelay(20) and wait for C2PMSG_81
//   to change; sos.fw_version <- C2PMSG_58.  (Here: wait for C2PMSG_81 != 0, i.e. psp_v13_0_is_sos_alive(); Linux
//   compares against a value sampled *after* the 20 ms delay, which could miss a fast transition.)
// psp_v13_0_wait_for_bootloader(): MP0 13.0.0 -> retry_cnt 10 x psp_wait_for(usec_timeout = 100 ms) ~= 1 s.
//   This module uses a per-wait timeout (default 2 s, task 011).
// wait_for_bootloader_steady_state / vmbx (C2PMSG_33) are only used for 13.0.6/12/14/15; C2PMSG_33 bit 31 (IFWI
//   init done, amdgpu_discovery.c) is checked here once as an extra precondition.
#pragma once

#include "hwio.hpp"
#include "psp_ucode.hpp"

namespace rdna3 {
namespace psp13 {

// enum psp_bootloader_cmd (amdgpu_psp.h)
constexpr uint32_t kBlLoadSysdrv = 0x10000;
constexpr uint32_t kBlLoadSosdrv = 0x20000;
constexpr uint32_t kBlLoadKeyDatabase = 0x80000;
constexpr uint32_t kBlLoadSocdrv = 0xB0000;
constexpr uint32_t kBlLoadDbgdrv = 0xC0000;
constexpr uint32_t kBlLoadIntfdrv = 0xD0000;
constexpr uint32_t kBlLoadRasdrv = 0xE0000;
constexpr uint32_t kBlLoadTosSplTable = 0x10000000;
constexpr uint32_t kBlLoadSpdmdrv = 0x20000000;

constexpr uint32_t kBootloaderReady = 0x80000000u;  // C2PMSG_35 value when the bootloader is idle and ready
constexpr uint32_t kIfwiReadyBit = 0x80000000u;     // C2PMSG_33 bit 31
constexpr uint32_t kDefaultTimeoutUs = 2000000;
constexpr uint32_t kSosHandshakeDelayMs = 20;
constexpr uint32_t kPollStepUs = 10;
constexpr uint32_t kMaxSteps = 12;

struct Regs {
	uint32_t c2p33, c2p35, c2p36, c2p58, c2p81;
};

struct Step {
	uint32_t blobType;  // psp::FwType whose bytes are staged
	uint32_t gateType;  // psp::FwType that must be present for the step to run (differs only for SPL)
	uint32_t cmd;
	const char *name;
};

// Linux psp_hw_start() order for MP0 13.0.0. Returns the number of steps (0 when the image lacks KDB-less essentials).
uint32_t buildPlan(const psp::SosImage &img, Step *out, uint32_t max);

// Copies one component into the 1 MiB firmware buffer the PSP will read at fwMcAddr (zero-fill + copy + write
// barrier + HDP flush + read-back check). Returns false to abort the sequence.
struct FwSink {
	void *ctx;
	bool (*stage)(void *ctx, const uint8_t *data, uint32_t len);
};

enum Status : int {
	kOk = 0,
	kErrArgs,               // bad RegIo / sink / image / unaligned or too high MC address
	kErrNoPlan,             // image has no SOS / SYS_DRV
	kErrIfwiNotReady,       // C2PMSG_33 bit 31 clear
	kErrBlNotReady,         // C2PMSG_35 never became 0x80000000 before a command (nothing written for that step)
	kErrStage,              // sink refused / read-back mismatch
	kErrBlCmdTimeout,       // C2PMSG_35 did not return to 0x80000000 after a command (error bits in c2p35Last)
	kErrSosTimeout,         // C2PMSG_81 stayed 0 after LOAD_SOSDRV
};

struct StepRecord {
	uint32_t cmd;
	uint32_t blobType;
	uint32_t c2p35Before, c2p35After;
	uint32_t waitUs;
};

struct LoadResult {
	int status;
	int errorStep;          // index into the plan, -1 = none
	uint32_t planSteps;
	uint32_t stepsDone;     // commands completed successfully
	bool alreadyAlive;      // C2PMSG_81 != 0 before anything was written -> nothing loaded (Linux skips too)
	uint32_t c2p33, c2p35Initial, c2p81Initial;
	uint32_t c2p35Last;
	uint32_t c2p36Written;
	uint32_t sosAlive;      // C2PMSG_81 at the end
	uint32_t sosFwVersion;  // C2PMSG_58 at the end
	uint32_t writes;
	StepRecord steps[kMaxSteps];
};

int load(const RegIo &io, const Regs &r, const psp::SosImage &img, const uint8_t *fw, uint32_t fwLen,
         const FwSink &sink, uint64_t fwMcAddr, uint32_t timeoutUs, LoadResult *res);

const char *statusName(int s);
const char *cmdName(uint32_t cmd);

}  // namespace psp13
}  // namespace rdna3
