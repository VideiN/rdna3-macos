// SPDX-License-Identifier: MIT
// RDNA3Graphics — GC 11.0.0 command processor (RS64) bring-up for Phase 2.5 (freestanding C++17, host-testable):
// firmware start addresses, RS64 program counters + unhalt, CP doorbell ranges, RLC clear-state buffer, PM4 packet
// builders, compute / gfx MQD builders, HQD register programming for the MES KIQ pipe, and a generic PM4 ring
// (64-bit wptr in dwords, wptr-poll shadow + BAR2 doorbell).
//
// Reference: torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/amdgpu/
//   gfx_v11_0.c  gfx_v11_0_config_gfx_rs64(), cp_set_doorbell_range(), cp_compute_enable(), cp_gfx_enable(),
//                enable_gui_idle_interrupt(), init_csb(), rlc_enable_srm(), get_csb_size()/get_csb_buffer(),
//                cp_gfx_start(), compute_mqd_init(), gfx_mqd_init(), gfx11_kiq_set_resources(), gfx11_kiq_map_queues(),
//                ring_emit_wreg(), ring_emit_fence(), gfx_v11_ring_insert_nop(), ring_test_ring(), constants_init()
//                (SH_MEM_CONFIG = DEFAULT_SH_MEM_CONFIG for VMID 0)
//   mes_v11_0.c  mes_v11_0_mqd_init(), mes_v11_0_queue_init_register(), kiq_setting(), kiq_clear(), enable()
//   amdgpu_gfx.c amdgpu_gfx_csb_preamble_start() / csb_data_parser() / csb_preamble_end()
//   amdgpu_ucode.h gfx_firmware_header_v2_0, mes_firmware_header_v1_0
//   nvd.h (PACKET3 opcodes / fields), gc_11_0_0_sh_mask.h + gc_11_0_0_default.h, v11_structs.h (MQD dword indices)
//   clearstate_gfx11.h -> csb_gfx11_data.hpp
#pragma once

#include <stdint.h>

#include "hwio.hpp"

namespace rdna3 {
namespace gfx11cp {

enum Status : int {
	kOk = 0,
	kErrArgs = 110,
	kErrFwHeader,      // firmware header too short / wrong version
	kErrForeignState,  // pre-check: CP / MES not in the post-autoload default state
	kErrTimeout,       // CP_STAT / poll timeout
	kErrReadback,      // register did not read back as written
	kErrMem,           // VRAM write / read callback failed
	kErrRange,         // GPU address outside the arena
	kErrDoorbell,      // doorbell write refused
	kErrRingFull,
	kErrTooLong,
};
const char *statusName(int s);

// ---- firmware headers ----------------------------------------------------------------------------------------
// gfx_firmware_header_v2_0 (RS64 PFP / ME / MEC): ucode_start_addr_lo at +52, _hi at +56
// config_gfx_rs64: PRGRM_CNTR_START = (hi << 30) | (lo >> 2) (u32), PRGRM_CNTR_START_HI = hi >> 2
struct Rs64Start {
	uint32_t lo, hi;      // raw header fields
	uint32_t pc, pcHi;    // register values
};
int parseRs64Start(const uint8_t *fw, uint32_t len, Rs64Start *out);
// mes_firmware_header_v1_0: mes_uc_start_addr_lo/hi at +56/+60, mes_data_start_addr_lo/hi at +64/+68
// mes_v11_0_enable(): ucode_addr = uc_start_addr >> 2; PRGRM_CNTR_START = lo32, _HI = hi32
struct MesStart {
	uint64_t ucStart, dataStart;
	uint32_t pc, pcHi;
};
int parseMesStart(const uint8_t *fw, uint32_t len, MesStart *out);

// ---- PM4 (nvd.h) ---------------------------------------------------------------------------------------------
constexpr uint32_t pkt3(uint32_t op, uint32_t n) { return 0xC0000000u | ((n & 0x3FFFu) << 16) | ((op & 0xFFu) << 8); }
constexpr uint32_t kOpNop = 0x10, kOpClearState = 0x12, kOpContextControl = 0x28, kOpWriteData = 0x37,
                   kOpReleaseMem = 0x49, kOpPreambleCntl = 0x4A, kOpSetContextReg = 0x69, kOpSetUconfigReg = 0x79,
                   kOpSetResources = 0xA0, kOpMapQueues = 0xA2;
// irqsrcs_gfx_11_0_0.h GFX_11_0_0__SRCID__CP_EOP_INTERRUPT (181)
constexpr uint8_t kIvSrcCpEop = 0xB5;
constexpr uint32_t kSetContextRegStart = 0xa000, kSetUconfigRegStart = 0xc000;
constexpr uint32_t kRingNop = pkt3(kOpNop, 0x3FFF);                    // gfx_v11_0 ring funcs .nop
constexpr uint32_t kPreambleBeginClearState = 2u << 28, kPreambleEndClearState = 3u << 28;
constexpr uint32_t kWdDstSelReg = 0u << 8, kWdDstSelMemAsync = 5u << 8, kWdOneAddr = 1u << 16, kWdWrConfirm = 1u << 20;
constexpr uint32_t kWdEngineSelPfp = 1u << 30;
constexpr uint32_t kCacheFlushAndInvTsEvent = 0x14;                    // soc21_enum.h CACHE_FLUSH_AND_INV_TS_EVENT
constexpr uint32_t kRelMemDw1 = (1u << 22) | (1u << 21) | (1u << 13) | (1u << 12) | (3u << 25) |
                                kCacheFlushAndInvTsEvent | (5u << 8);  // GCR_SEQ|GL2_WB|GLM_INV|GLM_WB|POLICY 3|EVENT
constexpr uint32_t kRelMemDataSel64 = 2u << 29, kRelMemIntSelIrq = 2u << 24;
static_assert(pkt3(kOpMapQueues, 5) == 0xC005A200u && pkt3(kOpSetUconfigReg, 1) == 0xC0017900u &&
              pkt3(kOpWriteData, 3) == 0xC0033700u && kRingNop == 0xFFFF1000u && kRelMemDw1 == 0x06603514u,
              "PM4 encodings");

// Builders write into `out` and return the dword count.
uint32_t buildSetUconfigReg(uint32_t *out, uint32_t regDword, uint32_t value);              // 3 dw
uint32_t buildWriteDataReg(uint32_t *out, uint32_t cmd, uint32_t regDword, uint32_t value);  // 5 dw (emit_wreg)
uint32_t buildWriteDataMem(uint32_t *out, uint64_t mc, uint32_t value);                     // 5 dw, DST 5 + WR_CONFIRM
uint32_t buildReleaseMem64(uint32_t *out, uint64_t mc, uint64_t seq, bool irq);            // 8 dw
uint32_t buildSetResources(uint32_t *out, uint64_t queueMask);                              // 8 dw
// gfx11_kiq_map_queues(): me / eng_sel by type (compute 1/0, gfx 0/4, MES 2/5)
uint32_t buildMapQueues(uint32_t *out, uint32_t me, uint32_t pipe, uint32_t queue, uint32_t engSel,
                        uint32_t doorbellIndex, uint64_t mqdMc, uint64_t wptrMc);           // 7 dw
constexpr uint32_t kMapQueuesDw = 7, kSetResourcesDw = 8, kReleaseMemDw = 8, kWriteDataDw = 5, kSetUconfigDw = 3;
constexpr uint32_t kKiqWreg = kWdOneAddr;   // ring_emit_wreg() cmd for the KIQ ring ("no inc addr")

// ---- RLC clear-state buffer (gfx_v11_0_get_csb_buffer) / cp_gfx_start ring preamble ---------------------------
uint32_t csbSize();   // dwords
// tileSteeringRel = SOC15_REG_OFFSET(GC, 0, regPA_SC_TILE_STEERING_OVERRIDE) - PACKET3_SET_CONTEXT_REG_START
// (0x00d7 BASE_IDX 1 -> 0xa0d7 with the golden GC base[1] 0xA000 -> 0xd7; the kext passes the resolved dword);
// value = gfx.config.pa_sc_tile_steering_override, 0 on GC 11 (gfx_v11_0_gpu_early_init). Returns 0 if maxDw is short.
constexpr uint32_t kPaScTileSteeringOverrideLocal = 0x00d7, kPaScTileSteeringOverrideExpected = 0xA0D7;
uint32_t buildCsb(uint32_t *out, uint32_t maxDw, uint32_t tileSteeringRel, uint32_t tileSteeringValue);

// ---- registers -----------------------------------------------------------------------------------------------
// order == kCpRegDefs (navi31_regs.hpp); the first kCpWritableCount entries are written, the rest read only.
struct Regs {
	// written
	uint32_t grbmGfxCntl, cpMeCntl, cpMecRs64Cntl, cpMesCntl, pfpPc, pfpPcHi, mePc, mePcHi, mecPc, mecPcHi, mesPc,
	    mesPcHi, intCntlRing0, rbDbLower, rbDbUpper, mecDbLower, mecDbUpper, shMemConfig, rlcCsibLo, rlcCsibHi,
	    rlcCsibLen, rlcSrmCntl, rlcCpSchedulers, scratch0, scratch1, maxContext, deviceId, hqdVmid,
	    hqdPqDoorbellControl, mqdBaseAddr, mqdBaseAddrHi, mqdControl, hqdPqBase, hqdPqBaseHi, hqdPqRptrReportAddr,
	    hqdPqRptrReportAddrHi, hqdPqControl, hqdPqWptrPollAddr, hqdPqWptrPollAddrHi, hqdPersistentState, hqdActive;
	// read only
	uint32_t cpStat, rlcStat, hqdPqRptr, hqdPqWptrLo, hqdPqWptrHi, gfxHqdActive, gfxHqdRptr, gfxHqdWptr, mesGp3Lo,
	    mesInstrPntr, mecInstrPntr, meInstrPntr, grbmStatus, cpcStatus, cpfStatus, vmFaultStatus;
};
constexpr unsigned kRegCount = sizeof(Regs) / sizeof(uint32_t);
constexpr unsigned kWritableCount = 41;

// field masks (gc_11_0_0_sh_mask.h) / defaults (gc_11_0_0_default.h)
constexpr uint32_t kMeCntlPfpPipeReset = 0x000C0000u, kMeCntlMePipeReset = 0x00300000u;
constexpr uint32_t kMeCntlPfpHalt = 0x04000000u, kMeCntlMeHalt = 0x10000000u, kMeCntlDefault = 0x15000000u;
constexpr uint32_t kMecInvalidateIcache = 0x00000010u, kMecPipeReset = 0x000F0000u, kMecPipeActive = 0x3C000000u,
                   kMecHalt = 0x40000000u, kMecCntlDefault = 0x40000000u;
constexpr uint32_t kMesInvalidateIcache = 0x00000010u, kMesPipe0Reset = 0x00010000u, kMesPipe1Reset = 0x00020000u,
                   kMesPipe0Active = 0x04000000u, kMesPipe1Active = 0x08000000u, kMesHalt = 0x40000000u,
                   kMesCntlDefault = 0x40000000u;
constexpr uint32_t kIntCntlGuiIdleMask = 0x00080000u | 0x00100000u | 0x00040000u | 0x00200000u;  // CNTX_BUSY/EMPTY, CMP_BUSY, GFX_IDLE
constexpr uint32_t kSrmEnable = 0x1u, kSrmAutoIncr = 0x2u;
constexpr uint32_t kShMemConfigVmid0 = (0u << 0) | (3u << 2) | (3u << 14);   // ADDRESS_MODE_64, UNALIGNED, PREFETCH 3
static_assert(kShMemConfigVmid0 == 0x0000C00Cu, "DEFAULT_SH_MEM_CONFIG");
constexpr uint32_t kMaxHwContexts = 8;   // gfx_v11_0 gpu_early_init: max_hw_contexts = 8 -> CP_MAX_CONTEXT = 7

constexpr uint32_t grbmSel(uint32_t me, uint32_t pipe, uint32_t queue, uint32_t vmid)
{
	return (pipe & 3u) | ((me & 3u) << 2) | ((vmid & 0xFu) << 4) | ((queue & 7u) << 8);
}

// Register access context: every write is counted (and must be allowlisted by the kext binding).
struct Ctx {
	RegIo io;
	Regs r;
	uint32_t writes;
	uint32_t budget;   // writes allowed for the current module (0 = unlimited); exceeded -> writes refused
	bool overBudget;
};
void wr(Ctx &c, uint32_t dw, uint32_t v);
uint32_t rd(const Ctx &c, uint32_t dw);
void grbmSelect(Ctx &c, uint32_t me, uint32_t pipe, uint32_t queue, uint32_t vmid);

struct PreState {
	uint32_t cpStat, meCntl, mecCntl, mesCntl, grbmGfxCntl;
};
// Read-only pre-check (Director answer 017 Q1): CP_STAT 0, CP_ME_CNTL 0x15000000, CP_MEC_RS64_CNTL 0x40000000,
// CP_MES_CNTL 0x40000000. kErrForeignState on any mismatch.
int precheck(const Ctx &c, PreState *s);

// gfx_v11_0_config_gfx_rs64(): PFP pipes 0-1, ME pipes 0-1, MEC pipes 0-3 (33 writes incl. GRBM selects).
int configRs64(Ctx &c, const Rs64Start &pfp, const Rs64Start &me, const Rs64Start &mec);
// gfx_v11_0_enable_gui_idle_interrupt(false) on CP_INT_CNTL_RING0 (me 0 pipe 0; RING1 is not used with 1 gfx pipe)
void disableGuiIdleInterrupt(Ctx &c);
// gfx_v11_0_cp_set_doorbell_range()
void setDoorbellRanges(Ctx &c);
// constants_init subset: SH_MEM_CONFIG for VMID 0 under grbm_select(0, 0, 0, 0)
void initShMemVmid0(Ctx &c);
// gfx_v11_0_init_csb(): RLC_CSIB_ADDR_HI / ADDR_LO / LENGTH
void initCsb(Ctx &c, uint64_t csbMc, uint32_t dwords);
// gfx_v11_0_rlc_enable_srm(), conditional (Director answer 017 decision 12)
struct SrmResult {
	uint32_t before, after;
	bool written;
};
void enableSrm(Ctx &c, SrmResult *res);
// gfx_v11_0_cp_compute_enable(enable)
void computeEnable(Ctx &c, bool enable);
// gfx_v11_0_cp_gfx_enable(enable): ME_HALT / PFP_HALT, then poll CP_STAT == 0 (timeoutUs)
int gfxEnable(Ctx &c, bool enable, uint32_t timeoutUs, uint32_t *waitedUs);
// cp_gfx_start register part: CP_MAX_CONTEXT, CP_DEVICE_ID
void gfxStartRegs(Ctx &c);

// ---- MES pipes (mes_v11_0_enable, enable_mes_kiq = true) ----
void mesEnable(Ctx &c, const MesStart &sched, const MesStart &kiq);
void mesDisable(Ctx &c);
// mes_v11_0_get_fw_version(): CP_MES_GP3_LO under grbm_select(3, pipe, 0, 0)
void mesVersions(Ctx &c, uint32_t *sched, uint32_t *kiq);
// mes_v11_0_kiq_setting(): RLC_CP_SCHEDULERS low byte = me << 5 | pipe << 3 | queue, then | 0x80
void kiqSetting(Ctx &c, uint32_t me, uint32_t pipe, uint32_t queue);
// mes_v11_0_kiq_clear()
void kiqClear(Ctx &c);

// ---- MQDs (2 KiB, 512 dwords) ----
constexpr uint32_t kMqdDwords = 512;
struct MqdParams {
	uint64_t mqdMc, ringMc, rptrMc, wptrMc, eopMc;
	uint32_t ringSizeBytes;
	uint32_t doorbellIndex;   // ring->doorbell_index (dwords); doorbell enabled
};
// v11_compute_mqd dword indices
namespace cmqd {
constexpr uint32_t kHeader = 0x00, kPipelinestat = 0x0B, kSe0 = 0x17, kSe1 = 0x18, kSe2 = 0x1A, kSe3 = 0x1B,
                   kMiscReserved = 0x20, kMqdBaseLo = 0x80, kMqdBaseHi = 0x81, kActive = 0x82, kVmid = 0x83,
                   kPersistent = 0x84, kPipePrio = 0x85, kQueuePrio = 0x86, kQuantum = 0x87, kPqBaseLo = 0x88,
                   kPqBaseHi = 0x89, kPqRptr = 0x8A, kRptrReportLo = 0x8B, kRptrReportHi = 0x8C, kWptrPollLo = 0x8D,
                   kWptrPollHi = 0x8E, kPqDoorbell = 0x8F, kPqControl = 0x91, kIbControl = 0x95, kIqTimer = 0x96,
                   kDequeueReq = 0x98, kMqdControl = 0xA2, kEopBaseLo = 0xA5, kEopBaseHi = 0xA6, kEopControl = 0xA7,
                   kPqWptrLo = 0xB6, kPqWptrHi = 0xB7;
}
// v11_gfx_mqd dword indices
namespace gmqd {
constexpr uint32_t kMqdBase = 0x80, kMqdBaseHi = 0x81, kActive = 0x82, kVmid = 0x83, kQueuePrio = 0x86,
                   kQuantum = 0x87, kBase = 0x88, kBaseHi = 0x89, kRptr = 0x8A, kRptrAddr = 0x8B, kRptrAddrHi = 0x8C,
                   kWptrPollLo = 0x8D, kWptrPollHi = 0x8E, kDoorbell = 0x8F, kCntl = 0x91, kWptr = 0x95,
                   kWptrHi = 0x96, kMqdControl = 0xA2;
}
// mes_v11_0_mqd_init() (MES scheduler / KIQ pipes): hqd_active 1, NO_UPDATE_RPTR 1, IB/IQ/QUANTUM defaults
void buildMesMqd(uint32_t *m, const MqdParams &p);
// gfx_v11_0_compute_mqd_init() for a kernel compute queue (hqd_active 0: MES maps it)
void buildComputeMqd(uint32_t *m, const MqdParams &p);
// gfx_v11_0_gfx_mqd_init() for a kernel gfx queue (hqd_active 1, priority 0)
void buildGfxMqd(uint32_t *m, const MqdParams &p);
constexpr uint32_t orderBase2(uint32_t v)
{
	uint32_t o = 0;
	while ((1u << o) < v) o++;
	return o;
}

// mes_v11_0_queue_init_register() for the KIQ pipe (grbm_select(3, pipe, 0, 0)); 17 writes incl. 2 GRBM selects
void queueInitRegister(Ctx &c, uint32_t me, uint32_t pipe, const uint32_t *mqd);

// ---- PM4 ring ------------------------------------------------------------------------------------------------
struct Mem {
	void *ctx;
	bool (*write)(void *ctx, uint64_t off, const void *src, uint32_t len);   // BAR0 + HDP flush
	bool (*read)(void *ctx, uint64_t off, void *dst, uint32_t len);          // MM_INDEX/MM_DATA (bypasses HDP)
	bool (*zero)(void *ctx, uint64_t off, uint32_t len);
	bool (*doorbell)(void *ctx, uint32_t byteOff, uint64_t value);           // checked BAR2 64-bit write
	// task 039: set when write() neither flushes nor verifies: commit() calls it between the ring contents and the
	// wptr shadow, so the CP cannot see the new wptr before the packets (the doorbell flushes again after the shadow)
	void (*flush)(void *ctx) = nullptr;
};

struct Ring {
	const char *name;
	uint64_t ringOff;      // VRAM offset
	uint32_t sizeBytes;    // power of two
	uint64_t wbOff;        // wb page (rptr report +0, wptr shadow +0x10, fence +0x20)
	uint32_t doorbellByte;
	uint32_t alignMask;    // gfx11 rings 0xff (pad with insert_nop), MES ring 1 (pad with 0)
	bool mesPad;           // MES: nop = 0
	uint64_t wptr;         // dwords, monotonic (support_64bit_ptrs)
	uint32_t commits, doorbells;
};
constexpr uint32_t kMaxSubmitDw = 1024;   // the 960-dword clear-state stream fits (ring half = 1024)
// Copy n dwords at wptr (wrapping), pad to alignMask + 1, write the u64 wptr shadow, ring the doorbell.
int commit(Ring &r, const Mem &m, const uint32_t *dw, uint32_t n);
// rptr report (u32) read through MM_INDEX/MM_DATA
bool readRptr(const Ring &r, const Mem &m, uint32_t *rptr);
// Upstream ring tests compare against the wptr; CP reports the consumed offset (dwords) modulo the ring size.
constexpr bool rptrCaughtUp(uint32_t rptr, uint64_t wptr, uint32_t ringBytes)
{
	return rptr == (uint32_t)(wptr % (ringBytes / 4)) || rptr == (uint32_t)wptr;
}
// Poll a VRAM dword: udelay(10) for the first 1 ms, then mdelay(1).
int pollVram32(const RegIo &io, const Mem &m, uint64_t off, uint32_t expect, uint32_t timeoutUs, uint32_t *val,
               uint32_t *waitedUs);
// Poll a register (direct read) for == expect.
int pollReg(const Ctx &c, uint32_t dw, uint32_t expect, uint32_t timeoutUs, uint32_t *val, uint32_t *waitedUs);

}  // namespace gfx11cp
}  // namespace rdna3
