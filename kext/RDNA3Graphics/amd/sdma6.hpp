// SPDX-License-Identifier: MIT
// RDNA3Graphics — SDMA 6.0 (Navi 31, SDMA0 queue 0) ring bring-up, packets, submission, teardown (freestanding C++17).
//
// Reference: torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/amdgpu/sdma_v6_0.c, sdma_v6_0_0_pkt_open.h, sdma_common.h
//   sdma_v6_0_start() (bare metal, PSP load): sdma_v6_0_enable(true) (F32_CNTL.HALT = 0) ->
//     ctxempty_int_enable(true) -> gfx_resume_instance(i, false)
//   sdma_v6_0_gfx_resume_instance(): SEM_WAIT_FAIL_TIMER_CNTL = 0 -> RB_CNTL (RB_SIZE = order_base_2(dw), RB_PRIV 1)
//     -> RB_RPTR/_HI = 0, RB_WPTR/_HI = 0 -> RB_WPTR_POLL_ADDR_LO/HI -> RB_RPTR_ADDR_HI/LO -> RB_CNTL fields
//     (RPTR_WRITEBACK_ENABLE 1, WPTR_POLL_ENABLE 0, F32_WPTR_POLL_ENABLE 1) -> RB_BASE = addr >> 8, RB_BASE_HI = addr >> 40
//     -> MINOR_PTR_UPDATE 1 -> RB_WPTR/_HI = wptr << 2 -> DOORBELL / DOORBELL_OFFSET -> (nbio sdma_doorbell_range)
//     -> MINOR_PTR_UPDATE 0 -> WATCHDOG_CNTL.QUEUE_HANG_COUNT = max(usec_timeout / 100000, 1) -> UTCL1_CNTL RESP_MODE 3
//     REDO_DELAY 9 -> UTCL1_PAGE (&= 0xFF0FFF, |= READ_POLICY 2 << 12 | WRITE_POLICY 3 << 14 | LLC_NOALLOC)
//     -> F32_CNTL HALT 0 TH1_RESET 0 -> RB_CNTL.RB_ENABLE 1 -> IB_CNTL.IB_ENABLE 1
//   sdma_v6_0_ring_set_wptr(): RB_WPTR/_HI = wptr << 2 (BYTES; ring->wptr is a 64-bit dword count, support_64bit_ptrs)
//   sdma_v6_0_ring_get_rptr(): *(u64 *)rptr_cpu_addr >> 2 (the write-back holds BYTES)
//   amdgpu_ring_commit(): pad with NOPs to align_mask 0xf (16 dwords)
//   sdma_v6_0_set_trap_irq_state(): SDMA0_CNTL.TRAP_ENABLE; trap IV: SOC21_IH_CLIENTID_GFX (0x0a),
//     GFX_11_0_0__SRCID__SDMA_TRAP 49 (0x31), ring_id = instance << 4 | queue
//   sdma_v6_0_hw_fini(): ctxempty_int_enable(false) -> enable(false): gfx_stop (RB_ENABLE 0, IB_ENABLE 0), HALT 1
// Director answer 016: Q3(a) MMIO RB_WPTR/_HI + VRAM wptr-poll shadow (written + HDP flushed before the MMIO write),
//   DOORBELL.ENABLE 0, no NBIO writes; SDMA1 untouched; CTXEMPTY_INT_ENABLE left 0; Q4(a) trap int_ctx 28-bit;
//   Q5(a) queue stays enabled + idle after the self-test, stop() halts.
// Task 026 answer 5 R-CG1 (Vermilion sdma_idle.sh, MIT): the RLC grants GFX CGCG only when BOTH engines report idle
//   (RLC_RLCS_SDMA_INT_STAT == 0x3); a halted engine reads busy forever. SDMA1 queue 0 is now resumed too (empty ring,
//   no work), and both engines get CNTL.CTXEMPTY_INT_ENABLE as upstream sdma_v6_0_ctxempty_int_enable(true).
#pragma once

#include <stdint.h>

#include "hwio.hpp"

namespace rdna3 {
namespace sdma6 {

// ---- packets (sdma_v6_0_0_pkt_open.h) ----
constexpr uint32_t kOpNop = 0, kOpCopy = 1, kOpWrite = 2, kOpFence = 5, kOpTrap = 6, kOpConstFill = 11;
constexpr uint32_t kSubOpCopyLinear = 0, kSubOpWriteLinear = 0;
constexpr uint32_t kHdrOpMask = 0xFFu, kHdrSubOpShift = 8, kHdrTmzShift = 18;
constexpr uint32_t kNopCountMask = 0x3FFFu, kNopCountShift = 16;
constexpr uint32_t kFenceMtypeShift = 16, kMtypeUc = 3;
constexpr uint32_t kCopyCountMask = 0x3FFFFFFFu;       // COPY_LINEAR dw1 = byte_count - 1
constexpr uint32_t kCopyMaxBytes = kCopyCountMask + 1u;
constexpr uint32_t kTrapCtxMask = 0x0FFFFFFFu;
constexpr uint32_t kCopyLinearDw = 7, kFenceDw = 4, kTrapDw = 2;
// CONST_FILL (task 044): sdma_v6_0_emit_fill_buffer(), 5 dw, count = bytes - 1; FILLSIZE 2 = dwords (header 31:30);
// at most fill_max_bytes 0x400000 per packet, as sdma_v6_0_buffer_funcs
constexpr uint32_t kFillDw = 5, kFillSizeDword = 2u << 30, kFillMaxBytes = 0x400000u;
constexpr uint32_t kAlignMask = 0xF;                     // sdma_v6_0_ring_funcs.align_mask
constexpr uint32_t kNop = kOpNop;                        // ring->funcs->nop

constexpr uint32_t copyHeader() { return kOpCopy | (kSubOpCopyLinear << kHdrSubOpShift); }   // TMZ 0
constexpr uint32_t fenceHeader() { return kOpFence | (kMtypeUc << kFenceMtypeShift); }
constexpr uint32_t fillHeader() { return kOpConstFill | kFillSizeDword; }
constexpr uint32_t trapHeader() { return kOpTrap; }
constexpr uint32_t nopHeader(uint32_t extra) { return kOpNop | ((extra & kNopCountMask) << kNopCountShift); }
static_assert(copyHeader() == 0x00000001u && fenceHeader() == 0x00030005u && trapHeader() == 0x00000006u, "pkt");

// ---- IV (ih_v6_0 decode) ----
constexpr uint8_t kIvClientGfx = 0x0a;       // SOC21_IH_CLIENTID_GFX
constexpr uint8_t kIvSrcSdmaTrap = 0x31;     // GFX_11_0_0__SRCID__SDMA_TRAP (49)

// ---- registers (gc_11_0_0_sh_mask.h) ----
constexpr uint32_t kRbCntlRbEnable = 0x00000001u;
constexpr uint32_t kRbCntlRbSizeMask = 0x0000003Eu, kRbCntlRbSizeShift = 1;
constexpr uint32_t kRbCntlWptrPollEnable = 0x00000100u;
constexpr uint32_t kRbCntlRbSwapEnable = 0x00000200u;
constexpr uint32_t kRbCntlF32WptrPollEnable = 0x00000800u;
constexpr uint32_t kRbCntlRptrWbEnable = 0x00001000u;
constexpr uint32_t kRbCntlRbPriv = 0x00800000u;
constexpr uint32_t kIbCntlIbEnable = 0x00000001u;
constexpr uint32_t kDoorbellEnable = 0x10000000u;
constexpr uint32_t kF32Halt = 0x00000001u, kF32Th1Reset = 0x00002000u;
constexpr uint32_t kCntlTrapEnable = 0x00000001u, kCntlCtxEmptyIntEnable = 0x10000000u;
constexpr uint32_t kWatchdogHangCountMask = 0x000000FFu;
constexpr uint32_t kUtcl1RedoDelayMask = 0x0000001Fu, kUtcl1RespModeMask = 0x00000600u, kUtcl1RespModeShift = 9;
constexpr uint32_t kUtcl1PageKeepMask = 0x00FF0FFFu;    // temp &= 0xFF0FFF
constexpr uint32_t kUtcl1PageLlcNoalloc = 0x01000000u;
constexpr uint32_t kCacheReadPolicyDefault = 2;         // CACHE_READ_POLICY_L2__NOA
constexpr uint32_t kCacheWritePolicyDefault = 3;        // CACHE_WRITE_POLICY_L2__BYPASS
constexpr uint32_t kStatusIdle = 0x00000001u, kStatusRbEmpty = 0x00000004u, kStatusRbCmdIdle = 0x00000010u;

// order == kSdma0RegDefs (navi31_regs.hpp)
struct Regs {
	uint32_t rbCntl, rbBase, rbBaseHi, rbRptr, rbRptrHi, rbWptr, rbWptrHi, rbRptrAddrHi, rbRptrAddrLo,
	    wptrPollAddrHi, wptrPollAddrLo, ibCntl, doorbell, doorbellOffset, minorPtrUpdate, semWaitFailTimerCntl,
	    watchdogCntl, utcl1Cntl, utcl1Page, f32Cntl, cntl, statusReg;
};
constexpr unsigned kRegCount = sizeof(Regs) / sizeof(uint32_t);

// VRAM layout (offsets from VRAM 0; MC = fbBase + offset)
struct Layout {
	uint64_t fbBase;
	uint64_t ringOff;          // 256-byte aligned (RB_BASE is addr >> 8)
	uint32_t ringSize;         // bytes, power of two, 4 KiB .. 1 MiB
	uint64_t rptrWbOff;        // 8 bytes, 8-aligned (u64 byte rptr)
	uint64_t wptrShadowOff;    // 8 bytes, 8-aligned (u64 byte wptr, F32 poll source)
	uint64_t winLo, winHi;     // VRAM window SDMA may be pointed at (fence / copy src / copy dst / ring / wb)
	uint64_t tmrLo, tmrHi;     // forbidden (PSP TMR)
};

// VRAM access: write = CPU path (BAR0) followed by write barrier + HDP flush; read bypasses HDP (MM_INDEX/MM_DATA)
struct Mem {
	void *ctx;
	bool (*write)(void *ctx, uint64_t off, const void *src, uint32_t len);
	bool (*read)(void *ctx, uint64_t off, void *dst, uint32_t len);
	bool (*zero)(void *ctx, uint64_t off, uint32_t len);
};

enum Status : int {
	kOk = 0,
	kErrArgs = 80,
	kErrLayout,       // ring size / alignment / window / TMR overlap of the queue layout
	kErrAlign,        // fence address not dword aligned
	kErrRange,        // address range outside the SDMA window
	kErrTmr,          // address range overlaps the TMR
	kErrSize,         // 0-byte or oversized copy / packet stream
	kErrMem,          // VRAM write/read callback failed
	kErrRingFull,
	kErrTimeout,
	kErrNotRunning,
	kErrReadback,     // a register did not read back as written (e.g. write refused by the allowlist)
};

// Packet builders: return the dword count written to `out` (0 on error; `*st` gets the reason).
uint32_t buildCopyLinear(const Layout &l, uint32_t *out, uint64_t srcMc, uint64_t dstMc, uint32_t bytes, int *st);
uint32_t buildFence(const Layout &l, uint32_t *out, uint64_t addrMc, uint32_t seq, int *st);
uint32_t buildTrap(uint32_t *out, uint32_t intCtx);
// The VRAM a fill may touch (offsets): [lo, hi), apart from Layout's window, which holds only the engine's own memory.
struct FillWindow { uint64_t lo, hi; };
uint32_t buildConstFill(const Layout &l, const FillWindow &w, uint32_t *out, uint64_t dstMc, uint32_t bytes,
                        uint32_t value, int *st);
// [mc, mc + len) inside the window and outside the TMR
int checkRange(const Layout &l, uint64_t mc, uint64_t len);

uint32_t rbSizeField(uint32_t ringSizeBytes);   // order_base_2(ring_size / 4)
int checkLayout(const Layout &l);

struct Queue {
	RegIo io;
	Regs r;
	Layout l;
	Mem m;
	uint32_t rbCntl;      // last value written to RB_CNTL
	uint64_t wptr;        // dwords, monotonic (support_64bit_ptrs)
	uint32_t writes;      // register writes issued
	bool running;
	bool ctxEmpty;        // resume(): set CNTL.CTXEMPTY_INT_ENABLE (sdma_v6_0_ctxempty_int_enable(true))
	bool noTrap;          // resume(): leave CNTL.TRAP_ENABLE alone (SDMA1: no work, no trap IV)
};

struct ResumeResult {
	int status;
	uint32_t f32Before, rbCntlBefore, cntlBefore, statusBefore;
	uint32_t rbCntlAfter, rbBaseAfter, rbBaseHiAfter, rptrAddrLoAfter, rptrAddrHiAfter, pollLoAfter, pollHiAfter;
	uint32_t ibCntlAfter, doorbellAfter, f32After, cntlAfter, utcl1CntlAfter, utcl1PageAfter, watchdogAfter;
	uint32_t statusAfter;
	uint32_t writes;
};
// Zero-fills ring / rptr wb / wptr shadow, then the start + gfx_resume sequence above, then TRAP_ENABLE 1
// (unless q.noTrap). q.ctxEmpty also sets CTXEMPTY_INT_ENABLE right after HALT 0, as upstream.
int resume(Queue &q, ResumeResult *res);

struct SubmitInfo {
	uint64_t wptrBefore, wptrAfter;   // dwords
	uint32_t padNops;
	bool wrapped;
};
// Copies `n` dwords into the ring at wptr (wrapping), pads with NOPs to 16 dwords, writes the u64 byte wptr to
// the poll shadow (HDP flushed), then RB_WPTR / RB_WPTR_HI (bytes).
int submit(Queue &q, const uint32_t *dw, uint32_t n, SubmitInfo *info);

// rptr write-back (u64 bytes) -> dwords
bool readRptrWb(const Queue &q, uint64_t *rptrDw);
// RB_RPTR/_HI (bytes) and RB_WPTR/_HI (bytes) via MMIO
uint64_t readRptrReg(const Queue &q);
uint64_t readWptrReg(const Queue &q);

// Task 032: the fence dword can land before the u64 RPTR write-back moves (live: fence 0xcafe0001 seen, write-back
// 0x28 dw while WPTR was 0x40). Poll the write-back until it reaches `want` (dwords): udelay(kRptrWbPollUs) between
// reads, at most kRptrWbPolls extra reads (2 ms). kOk / kErrTimeout / kErrMem; *rptr = last value, *polls = extra reads.
constexpr uint32_t kRptrWbPolls = 200, kRptrWbPollUs = 10;
int waitRptrWb(const Queue &q, uint64_t want, uint64_t *rptr, uint32_t *polls);
// Poll a VRAM dword until == expect: udelay(10) for the first 1 ms, then mdelay(1). waitedUs = time spent.
int pollDword(const Queue &q, uint64_t off, uint32_t expect, uint32_t timeoutUs, uint32_t *val, uint32_t *waitedUs);

// Task 044: fill [off, off + len) (VRAM offsets inside w, dword aligned, len <= kFillBatchBytes) with `value`: CONST_FILL
// packets + one FENCE (fenceVal into fenceOff) in a single submission, then wait for the fence. kErrTimeout: the engine
// may still write the range later; the caller must never hand it out again.
constexpr uint32_t kFillBatchPackets = 24;
constexpr uint32_t kFillBatchBytes = kFillBatchPackets * kFillMaxBytes;   // 96 MiB
int fillBatch(Queue &q, const FillWindow &w, uint64_t off, uint32_t len, uint32_t value, uint64_t fenceOff,
              uint32_t fenceVal, uint32_t timeoutUs, uint32_t *waitedUs);

// sdma_v6_0_hw_fini for instance 0: CNTL (TRAP_ENABLE 0, CTXEMPTY 0) -> RB_ENABLE 0 -> IB_ENABLE 0 -> HALT 1.
// Returns the number of register writes.
uint32_t stop(Queue &q);

// Self-test pattern (task 016 step B)
constexpr uint32_t testPattern(uint32_t i) { return 0xA5000000u ^ (i * 0x9E3779B1u); }

const char *statusName(int s);

}  // namespace sdma6
}  // namespace rdna3
