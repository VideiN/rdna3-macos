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

// =================================================================================================================
// Phase 2.1: KM (GPCOM) ring, GFX command submission, LOAD_TOC / LOAD_IP_FW(SMC) / SETUP_TMR
// Source: torvalds/linux 368c8aaaef5e psp_v13_0.c, amdgpu_psp.c, amdgpu_psp.h, psp_gfx_if.h.
//
// psp_v13_0_ring_create() (bare metal):
//   psp_wait_for(C2PMSG_64, MBOX_TOS_READY_FLAG 0x80000000, MBOX_TOS_READY_MASK 0x8000FFFF)
//   C2PMSG_69 <- lower_32_bits(ring_mem_mc_addr); C2PMSG_70 <- upper_32_bits; C2PMSG_71 <- ring_size (bytes, 0x1000)
//   C2PMSG_64 <- PSP_RING_TYPE__KM (2) << 16; mdelay(20)
//   psp_wait_for(C2PMSG_64, MBOX_TOS_RESP_FLAG 0x80000000, MBOX_TOS_RESP_MASK 0x8000FFFF)
//   (psp_wait_for: adev->usec_timeout (100000) iterations of udelay(1); status bits [15:0] must be 0)
// psp_v13_0_ring_stop() (bare metal; also psp_v13_0_ring_destroy()):
//   C2PMSG_64 <- GFX_CTRL_CMD_ID_DESTROY_RINGS (0x30000); mdelay(20); psp_wait_for(C2PMSG_64, 0x80000000, 0x8000FFFF)
// psp_ring_cmd_submit():
//   wptr = C2PMSG_67 (in DWORDs); frame = (wptr % ring_size_dw == 0) ? ring[0] : ring[wptr / 16]; bounds check
//   memset(frame, 0, 64); cmd_buf_addr_lo/hi, fence_addr_lo/hi, fence_value = index (cmd_buf_size left 0)
//   amdgpu_device_flush_hdp(); C2PMSG_67 <- (wptr + 16) % ring_size_dw
// psp_cmd_submit_buf():
//   memset(cmd_resp_buf, 0, PSP_CMD_BUFFER_SIZE 0x1000); memcpy(cmd_resp_buf, cmd, 1024); index = ++fence_value
//   poll *fence_buf == index (psp_timeout 20000 x usleep(150..300)); copy resp; resp.status != 0 -> failure
//   (Linux only warns on status != 0 outside SR-IOV; this module treats it as an error, per task 012).
//   amdgpu_device_invalidate_hdp() is a no-op on SOC21 (hdp_v6_0_funcs has no invalidate_hdp); the fence and the
//   response are read here through MM_INDEX/MM_DATA, which bypasses the HDP and the CPU caches.
// psp_hw_start() for MP0 13.0.0 (autoload_supported = true, boot_time_tmr = false,
//   pmfw_centralized_cstate_management = true):
//   ring_create -> psp_tmr_init() [psp_load_toc(): GFX_CMD_ID_LOAD_TOC on the TOC copied into fw_pri; resp.tmr_size]
//   -> psp_load_smu_fw() [GFX_CMD_ID_LOAD_IP_FW, GFX_FW_TYPE_SMU] -> psp_tmr_load() [GFX_CMD_ID_SETUP_TMR]
//   "TMR setup should be performed after PMFW loaded" (Director answer 012 Q1: upstream order).
// psp_prep_tmr_cmd_buf(): buf_phy_addr = tmr MC, buf_size = amdgpu_bo_size(tmr_bo), bitfield.virt_phy_addr = 1,
//   system_phy_addr = amdgpu_gmc_vram_pa() = mc - gmc.vram_start + vm_manager.vram_base_offset (MMMC_VM_FB_OFFSET<<24)
// psp_tmr_init(): bo of tmr_size, PSP_TMR_ALIGNMENT (1 MiB).

constexpr uint32_t kRingTypeKm = 2;                 // PSP_RING_TYPE__KM
constexpr uint32_t kCtrlDestroyRings = 0x00030000;  // GFX_CTRL_CMD_ID_DESTROY_RINGS
constexpr uint32_t kTosRespFlag = 0x80000000u;      // GFX_FLAG_RESPONSE (MBOX_TOS_READY_FLAG / MBOX_TOS_RESP_FLAG)
constexpr uint32_t kTosRespMask = 0x8000FFFFu;      // GFX_CMD_RESPONSE_MASK | GFX_CMD_STATUS_MASK
constexpr uint32_t kRingSize = 0x1000;              // psp_ring_init(): ring->ring_size
constexpr uint32_t kFrameSize = 64;                 // sizeof(struct psp_gfx_rb_frame)
constexpr uint32_t kCmdBufSize = 0x1000;            // PSP_CMD_BUFFER_SIZE
constexpr uint32_t kCmdRespSize = 1024;             // sizeof(struct psp_gfx_cmd_resp)
constexpr uint32_t kFenceBufSize = 0x1000;          // PSP_FENCE_BUFFER_SIZE
constexpr uint32_t kTmrAlignment = 0x100000;        // PSP_TMR_ALIGNMENT
constexpr uint32_t kRingWaitUs = 100000;            // psp_wait_for(): adev->usec_timeout
constexpr uint32_t kCmdTimeoutUs = 3000000;         // psp_timeout 20000 x >= 150 us
constexpr uint32_t kFencePollUs = 100;

// enum psp_gfx_cmd_id
constexpr uint32_t kGfxCmdSetupTmr = 0x05;
constexpr uint32_t kGfxCmdLoadIpFw = 0x06;
constexpr uint32_t kGfxCmdDestroyTmr = 0x07;
constexpr uint32_t kGfxCmdLoadToc = 0x20;
constexpr uint32_t kGfxCmdAutoloadRlc = 0x21;   // GFX_CMD_ID_AUTOLOAD_RLC (psp_rlc_autoload_start, no payload)
// enum psp_gfx_fw_type
constexpr uint32_t kGfxFwTypeSmu = 18;
constexpr uint32_t kTmrFlagVirtPhyAddr = 0x2;       // psp_gfx_cmd_setup_tmr.bitfield.virt_phy_addr (bit 1)

// struct psp_gfx_cmd_resp dword indices (psp_gfx_if.h)
constexpr uint32_t kCmdDwCmdId = 2;    // +8
constexpr uint32_t kCmdDwCmd = 7;      // +28 union psp_gfx_commands
constexpr uint32_t kCmdDwResp = 216;   // +864 struct psp_gfx_resp
constexpr uint32_t kRespDwStatus = 0, kRespDwFwAddrLo = 2, kRespDwFwAddrHi = 3, kRespDwTmrSize = 4;
// struct psp_gfx_rb_frame dword indices
constexpr uint32_t kFrDwCmdLo = 0, kFrDwCmdHi = 1, kFrDwCmdSize = 2, kFrDwFenceLo = 3, kFrDwFenceHi = 4,
                   kFrDwFenceValue = 5;

struct RingRegs {
	uint32_t c2p64, c2p67, c2p69, c2p70, c2p71, c2p81;
};

// VRAM access for the ring / command / fence buffers and payloads. Offsets are VRAM offsets (MC = fbBase + off).
struct VramIo {
	void *ctx;
	// write len bytes at off (CPU path through BAR0), then write barrier + HDP flush; false if off/len rejected
	bool (*write)(void *ctx, uint64_t off, const void *src, uint32_t len);
	// read len bytes (4-byte aligned) at off, bypassing HDP / CPU caches (MM_INDEX/MM_DATA)
	bool (*read)(void *ctx, uint64_t off, void *dst, uint32_t len);
	bool valid() const { return write && read; }
};

struct KmLayout {
	uint64_t fbBase;        // gmc.vram_start (MC of VRAM offset 0)
	uint64_t fbOffset;      // vm_manager.vram_base_offset (MMMC_VM_FB_OFFSET << 24)
	uint64_t ringOff;       // 4 KiB aligned
	uint64_t cmdOff;        // 4 KiB aligned
	uint64_t fenceOff;      // 4 KiB aligned
	uint64_t smcOff;        // 4 KiB aligned (ucode->mc_addr inside fw_buf)
	uint32_t smcMax;        // bytes available at smcOff
	uint64_t tmrOff;        // PSP_TMR_ALIGNMENT aligned
	uint32_t tmrMax;        // bytes available at tmrOff
};

struct KmRing {
	RegIo io;
	VramIo mem;
	RingRegs regs;
	KmLayout lay;
	uint32_t fenceValue;    // last fence index submitted (psp->fence_value)
	bool created;
	uint32_t writes;        // register writes issued
};

enum KmStatus : int {
	kKmOk = 0,
	kKmErrArgs = 20,        // bad io / layout (unaligned, overlapping)
	kKmErrNotReady,         // C2PMSG_64 never showed TOS ready (0x80000000, status 0) -> nothing written
	kKmErrRingResp,         // C2PMSG_64 response flag/status wrong after the create/stop command
	kKmErrMem,              // VRAM write/read rejected
	kKmErrWptr,             // C2PMSG_67 points outside the ring
	kKmErrFenceTimeout,     // fence never reached the index
	kKmErrRespStatus,       // resp.status != 0
	kKmErrTmrSize,          // LOAD_TOC returned a TMR size that is 0, not 4 KiB aligned, or larger than tmrMax
	kKmErrPayload,          // TOC / SMC payload empty or too large
	kKmErrSosNotAlive,      // C2PMSG_81 == 0: no sOS to talk to
};

struct RingOpResult {
	int status;
	uint32_t c2p64Before, c2p64After;
	uint32_t waitUs;
};

struct CmdRecord {
	bool sent;
	int status;
	uint32_t cmdId;
	uint32_t fenceExpected, fenceSeen;
	uint32_t wptrBefore, wptrAfter, frame;
	uint32_t respStatus, respFwAddrLo, respFwAddrHi, respTmrSize;
	uint32_t waitUs;
};

// Builders: fill a zeroed 1024-byte psp_gfx_cmd_resp (as uint32_t[256]) exactly like the Linux psp_prep_* helpers.
constexpr uint32_t kCmdDw = kCmdRespSize / 4;
void prepLoadToc(uint32_t cmd[kCmdDw], uint64_t tocMc, uint32_t size);
void prepLoadIpFw(uint32_t cmd[kCmdDw], uint64_t fwMc, uint32_t size, uint32_t fwType);
void prepSetupTmr(uint32_t cmd[kCmdDw], uint64_t tmrMc, uint32_t size, uint64_t tmrPa);

int ringCreate(KmRing &k, RingOpResult *r);
int ringStop(KmRing &k, RingOpResult *r);   // psp_v13_0_ring_stop() == ring_destroy() minus the buffer free
int submitCmd(KmRing &k, const uint32_t cmd[kCmdDw], uint32_t timeoutUs, CmdRecord *rec);

// The whole Phase 2.1 sequence. Order kOrderUpstream = Ring -> LOAD_TOC -> LOAD_IP_FW(SMC) -> SETUP_TMR (Linux,
// used by the kext); kOrderTaskText = Ring -> LOAD_TOC -> SETUP_TMR -> LOAD_IP_FW(SMC) (host tests only).
enum Order : int { kOrderUpstream = 0, kOrderTaskText = 1 };
enum Stage : int { kStageNone = -1, kStageRing = 0, kStageToc, kStageSmc, kStageTmr };

struct KmResult {
	int status;
	int failedStage;
	uint32_t c2p64Initial, c2p67Initial, c2p81;
	RingOpResult ring;
	bool ringOk, tocOk, smcOk, tmrOk;
	CmdRecord toc, smc, tmr;
	uint32_t tmrSize;
	uint64_t tmrMc, tmrPa, smcMc, tocMc;
	uint32_t smcSize, tocSize;
	uint32_t writes;
};

// toc/smc: payload bytes. tocSink stages the TOC into fw_pri (psp_copy_fw) at tocMc; the SMC payload is written to
// lay.smcOff through k.mem (amdgpu_ucode_init_single_fw memcpy into fw_buf).
int runKm(KmRing &k, const uint8_t *toc, uint32_t tocLen, const FwSink &tocSink, uint64_t tocMc, const uint8_t *smc,
          uint32_t smcLen, Order order, KmResult *res);

// ---- Phase 2.2: non-PSP IP firmware + GFX_CMD_ID_AUTOLOAD_RLC (psp_load_non_psp_fw / psp_rlc_autoload_start) -----
// Every ucode gets its own PAGE-aligned slot in fw_buf (amdgpu_ucode_init_bo: fw_offset += ALIGN(ucode_size,
// PAGE_SIZE)), so all of them are still in VRAM when AUTOLOAD_RLC runs. LOAD_IP_FW in list order; AUTOLOAD_RLC is sent
// right after the piece whose ucodeId == autoloadAfterId (AMDGPU_UCODE_ID_RLC_G).
struct NpPiece {
	const uint8_t *data;
	uint32_t size;
	uint32_t fwType;
	uint32_t ucodeId;
	const char *name;
};

constexpr uint32_t kMaxNpPieces = 32;

struct NpRecord {
	uint32_t fwType, ucodeId, size;
	uint64_t mc;
	CmdRecord cmd;
};

struct NpResult {
	int status;
	int failedIndex;        // index of the piece that failed (-1: none / autoload)
	uint32_t loaded;        // LOAD_IP_FW with resp.status == 0
	uint32_t count;
	NpRecord rec[kMaxNpPieces];
	bool autoloadSent, autoloadOk;
	CmdRecord autoload;
	uint64_t fwBufMc;
	uint32_t fwBufUsed;
	uint32_t writes;
};

void prepAutoloadRlc(uint32_t cmd[kCmdDw]);

// fwBufOff/fwBufMax: VRAM range for the ucodes (must not overlap the ring/cmd/fence/SMC/TMR of k.lay).
int loadNonPspFw(KmRing &k, const NpPiece *pieces, uint32_t n, uint32_t autoloadAfterId, uint64_t fwBufOff,
                 uint32_t fwBufMax, NpResult *res);
// One LOAD_IP_FW after the autoload list (task 023: GFX_FW_TYPE_DMUB, as upstream psp_load_non_psp_fw loads it after
// AUTOLOAD_RLC). The payload is staged at stageOff (4 KiB aligned, same disjointness rules as loadNonPspFw).
int loadIpFw(KmRing &k, const NpPiece &piece, uint64_t stageOff, uint32_t stageMax, NpRecord *rec);

const char *kmStatusName(int s);
const char *stageName(int s);
const char *gfxCmdName(uint32_t id);

}  // namespace psp13
}  // namespace rdna3
