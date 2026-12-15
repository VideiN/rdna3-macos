// SPDX-License-Identifier: MIT
// RDNA3Graphics — SDMA 6.0 SDMA0 queue 0. See sdma6.hpp.
#include "sdma6.hpp"

namespace rdna3 {
namespace sdma6 {

namespace {

uint32_t orderBase2(uint32_t v)
{
	uint32_t o = 0;
	while ((1u << o) < v && o < 31)
		o++;
	return o;
}

void wr(Queue &q, uint32_t dw, uint32_t v)
{
	q.io.wreg(q.io.ctx, dw, v);
	q.writes++;
}

uint32_t rd(const Queue &q, uint32_t dw) { return q.io.rreg(q.io.ctx, dw); }

bool overlaps(uint64_t a, uint64_t aLen, uint64_t b, uint64_t bEnd) { return a < bEnd && b < a + aLen; }

}  // namespace

int checkRange(const Layout &l, uint64_t mc, uint64_t len)
{
	if (len == 0)
		return kErrSize;
	if (mc < l.fbBase)
		return kErrRange;
	const uint64_t off = mc - l.fbBase;
	if (off + len < off)
		return kErrRange;
	if (l.tmrHi > l.tmrLo && overlaps(off, len, l.tmrLo, l.tmrHi))
		return kErrTmr;
	if (off < l.winLo || off + len > l.winHi)
		return kErrRange;
	return kOk;
}

uint32_t buildCopyLinear(const Layout &l, uint32_t *out, uint64_t srcMc, uint64_t dstMc, uint32_t bytes, int *st)
{
	int s = kOk;
	if (!out)
		s = kErrArgs;
	else if (bytes == 0 || bytes > kCopyMaxBytes)
		s = kErrSize;
	else if ((s = checkRange(l, srcMc, bytes)) == kOk)
		s = checkRange(l, dstMc, bytes);
	if (st) *st = s;
	if (s != kOk)
		return 0;
	// sdma_v6_0_emit_copy_buffer()
	out[0] = copyHeader();
	out[1] = (bytes - 1) & kCopyCountMask;
	out[2] = 0;   // src/dst endian swap
	out[3] = (uint32_t)srcMc;
	out[4] = (uint32_t)(srcMc >> 32);
	out[5] = (uint32_t)dstMc;
	out[6] = (uint32_t)(dstMc >> 32);
	return kCopyLinearDw;
}

uint32_t buildFence(const Layout &l, uint32_t *out, uint64_t addrMc, uint32_t seq, int *st)
{
	int s = kOk;
	if (!out)
		s = kErrArgs;
	else if (addrMc & 3)
		s = kErrAlign;
	else
		s = checkRange(l, addrMc, 4);
	if (st) *st = s;
	if (s != kOk)
		return 0;
	// sdma_v6_0_ring_emit_fence() (32-bit seq)
	out[0] = fenceHeader();
	out[1] = (uint32_t)addrMc;
	out[2] = (uint32_t)(addrMc >> 32);
	out[3] = seq;
	return kFenceDw;
}

uint32_t buildTrap(uint32_t *out, uint32_t intCtx)
{
	if (!out)
		return 0;
	out[0] = trapHeader();
	out[1] = intCtx & kTrapCtxMask;
	return kTrapDw;
}

uint32_t buildConstFill(const Layout &l, const FillWindow &w, uint32_t *out, uint64_t dstMc, uint32_t bytes,
                        uint32_t value, int *st)
{
	const uint64_t off = dstMc - l.fbBase;
	int s = kOk;
	if (!out)
		s = kErrArgs;
	else if (bytes == 0 || bytes > kFillMaxBytes)
		s = kErrSize;
	else if ((dstMc | bytes) & 3)
		s = kErrAlign;
	else if (dstMc < l.fbBase || off + bytes < off)
		s = kErrRange;
	else if (l.tmrHi > l.tmrLo && overlaps(off, bytes, l.tmrLo, l.tmrHi))
		s = kErrTmr;
	else if (off < w.lo || off + bytes > w.hi)
		s = kErrRange;
	if (st) *st = s;
	if (s != kOk)
		return 0;
	// sdma_v6_0_emit_fill_buffer()
	out[0] = fillHeader();
	out[1] = (uint32_t)dstMc;
	out[2] = (uint32_t)(dstMc >> 32);
	out[3] = value;
	out[4] = bytes - 1;
	return kFillDw;
}

uint32_t rbSizeField(uint32_t ringSizeBytes) { return orderBase2(ringSizeBytes / 4); }

int checkLayout(const Layout &l)
{
	const uint32_t rs = l.ringSize;
	if (rs < 4096 || rs > (1u << 20) || (rs & (rs - 1)))
		return kErrLayout;
	if ((l.ringOff & 0xFF) || (l.rptrWbOff & 7) || (l.wptrShadowOff & 7) || (l.fbBase & 0xFFFFFF))
		return kErrLayout;
	if (l.winHi <= l.winLo)
		return kErrLayout;
	const uint64_t mcs[3] = {l.ringOff, l.rptrWbOff, l.wptrShadowOff};
	const uint64_t lens[3] = {rs, 8, 8};
	for (int i = 0; i < 3; i++)
		if (checkRange(l, l.fbBase + mcs[i], lens[i]) != kOk)
			return kErrLayout;
	if (overlaps(l.rptrWbOff, 8, l.ringOff, l.ringOff + rs) || overlaps(l.wptrShadowOff, 8, l.ringOff, l.ringOff + rs) ||
	    overlaps(l.rptrWbOff, 8, l.wptrShadowOff, l.wptrShadowOff + 8))
		return kErrLayout;
	return kOk;
}

int resume(Queue &q, ResumeResult *res)
{
	if (!res)
		return kErrArgs;
	*res = ResumeResult{};
	q.running = false;
	q.writes = 0;
	if (!q.io.valid() || !q.m.write || !q.m.read || !q.m.zero || !q.r.rbCntl || !q.r.f32Cntl || !q.r.cntl) {
		res->status = kErrArgs;
		return res->status;
	}
	if ((res->status = checkLayout(q.l)) != kOk)
		return res->status;
	const Regs &r = q.r;
	const Layout &l = q.l;
	res->f32Before = rd(q, r.f32Cntl);
	res->rbCntlBefore = rd(q, r.rbCntl);
	res->cntlBefore = rd(q, r.cntl);
	res->statusBefore = rd(q, r.statusReg);

	// Write-back / shadow / ring memory starts at 0 (amdgpu_wb slots and ring BOs are zeroed / cleared on alloc)
	if (!q.m.zero(q.m.ctx, l.ringOff, l.ringSize) || !q.m.zero(q.m.ctx, l.rptrWbOff, 8) ||
	    !q.m.zero(q.m.ctx, l.wptrShadowOff, 8)) {
		res->status = kErrMem;
		return res->status;
	}
	const uint64_t ringMc = l.fbBase + l.ringOff, rptrMc = l.fbBase + l.rptrWbOff, pollMc = l.fbBase + l.wptrShadowOff;

	// sdma_v6_0_start(): sdma_v6_0_enable(adev, true) -> HALT 0 (instance 0 only, Director 016)
	wr(q, r.f32Cntl, rd(q, r.f32Cntl) & ~kF32Halt);
	// ctxempty_int_enable(true): task 026 answer 5 R-CG1 (was skipped per Director 016)
	if (q.ctxEmpty)
		wr(q, r.cntl, rd(q, r.cntl) | kCntlCtxEmptyIntEnable);

	// sdma_v6_0_gfx_resume_instance(adev, 0, false)
	wr(q, r.semWaitFailTimerCntl, 0);
	uint32_t rb = rd(q, r.rbCntl);
	rb = (rb & ~kRbCntlRbSizeMask) | ((rbSizeField(l.ringSize) << kRbCntlRbSizeShift) & kRbCntlRbSizeMask);
	rb |= kRbCntlRbPriv;
	wr(q, r.rbCntl, rb);
	wr(q, r.rbRptr, 0);
	wr(q, r.rbRptrHi, 0);
	wr(q, r.rbWptr, 0);
	wr(q, r.rbWptrHi, 0);
	wr(q, r.wptrPollAddrLo, (uint32_t)pollMc);
	wr(q, r.wptrPollAddrHi, (uint32_t)(pollMc >> 32));
	wr(q, r.rbRptrAddrHi, (uint32_t)(rptrMc >> 32));
	wr(q, r.rbRptrAddrLo, (uint32_t)rptrMc & 0xFFFFFFFCu);
	rb |= kRbCntlRptrWbEnable;
	rb &= ~kRbCntlWptrPollEnable;
	rb |= kRbCntlF32WptrPollEnable;
	wr(q, r.rbBase, (uint32_t)(ringMc >> 8));
	wr(q, r.rbBaseHi, (uint32_t)(ringMc >> 40));
	q.wptr = 0;
	wr(q, r.minorPtrUpdate, 1);
	wr(q, r.rbWptr, 0);   // lower_32_bits(ring->wptr) << 2
	wr(q, r.rbWptrHi, 0);
	wr(q, r.doorbell, rd(q, r.doorbell) & ~kDoorbellEnable);           // !use_doorbell (Q3(a))
	wr(q, r.doorbellOffset, rd(q, r.doorbellOffset));                 // written back unchanged (as upstream)
	// nbio sdma_doorbell_range: not called (Director 013 Q4 / 016 Q3(a))
	wr(q, r.minorPtrUpdate, 0);
	uint32_t t = rd(q, r.watchdogCntl);
	wr(q, r.watchdogCntl, (t & ~kWatchdogHangCountMask) | 1u);         // max(100000 / 100000, 1)
	t = rd(q, r.utcl1Cntl);
	t = (t & ~kUtcl1RespModeMask) | (3u << kUtcl1RespModeShift);
	t = (t & ~kUtcl1RedoDelayMask) | 9u;
	wr(q, r.utcl1Cntl, t);
	t = rd(q, r.utcl1Page);
	t &= kUtcl1PageKeepMask;
	t |= (kCacheReadPolicyDefault << 12) | (kCacheWritePolicyDefault << 14) | kUtcl1PageLlcNoalloc;
	wr(q, r.utcl1Page, t);
	wr(q, r.f32Cntl, rd(q, r.f32Cntl) & ~kF32Halt & ~kF32Th1Reset);
	rb |= kRbCntlRbEnable;
	wr(q, r.rbCntl, rb);
	q.rbCntl = rb;
	wr(q, r.ibCntl, rd(q, r.ibCntl) | kIbCntlIbEnable);
	// amdgpu_irq_get(trap_irq) -> sdma_v6_0_set_trap_irq_state(ENABLE)
	if (!q.noTrap)
		wr(q, r.cntl, rd(q, r.cntl) | kCntlTrapEnable);

	res->rbCntlAfter = rd(q, r.rbCntl);
	res->rbBaseAfter = rd(q, r.rbBase);
	res->rbBaseHiAfter = rd(q, r.rbBaseHi);
	res->rptrAddrLoAfter = rd(q, r.rbRptrAddrLo);
	res->rptrAddrHiAfter = rd(q, r.rbRptrAddrHi);
	res->pollLoAfter = rd(q, r.wptrPollAddrLo);
	res->pollHiAfter = rd(q, r.wptrPollAddrHi);
	res->ibCntlAfter = rd(q, r.ibCntl);
	res->doorbellAfter = rd(q, r.doorbell);
	res->f32After = rd(q, r.f32Cntl);
	res->cntlAfter = rd(q, r.cntl);
	res->utcl1CntlAfter = rd(q, r.utcl1Cntl);
	res->utcl1PageAfter = rd(q, r.utcl1Page);
	res->watchdogAfter = rd(q, r.watchdogCntl);
	res->statusAfter = rd(q, r.statusReg);
	res->writes = q.writes;
	const bool ok = res->rbCntlAfter == rb && res->rbBaseAfter == (uint32_t)(ringMc >> 8) &&
	                res->rbBaseHiAfter == (uint32_t)(ringMc >> 40) &&
	                res->rptrAddrLoAfter == ((uint32_t)rptrMc & 0xFFFFFFFCu) &&
	                res->rptrAddrHiAfter == (uint32_t)(rptrMc >> 32) && res->pollLoAfter == (uint32_t)pollMc &&
	                res->pollHiAfter == (uint32_t)(pollMc >> 32) && (res->ibCntlAfter & kIbCntlIbEnable) &&
	                !(res->doorbellAfter & kDoorbellEnable) && !(res->f32After & kF32Halt) &&
	                (q.noTrap || (res->cntlAfter & kCntlTrapEnable)) &&
	                (!q.ctxEmpty || (res->cntlAfter & kCntlCtxEmptyIntEnable));
	res->status = ok ? kOk : kErrReadback;
	q.running = ok;
	return res->status;
}

bool readRptrWb(const Queue &q, uint64_t *rptrDw)
{
	uint32_t v[2] = {0, 0};
	if (!q.m.read(q.m.ctx, q.l.rptrWbOff, v, 8))
		return false;
	*rptrDw = ((uint64_t)v[1] << 32 | v[0]) >> 2;
	return true;
}

uint64_t readRptrReg(const Queue &q) { return (uint64_t)rd(q, q.r.rbRptrHi) << 32 | rd(q, q.r.rbRptr); }
uint64_t readWptrReg(const Queue &q) { return (uint64_t)rd(q, q.r.rbWptrHi) << 32 | rd(q, q.r.rbWptr); }

int submit(Queue &q, const uint32_t *dw, uint32_t n, SubmitInfo *info)
{
	if (info) *info = SubmitInfo{};
	if (!dw)
		return kErrArgs;
	if (!q.running)
		return kErrNotRunning;
	const uint32_t ringDw = q.l.ringSize / 4, mask = ringDw - 1;
	constexpr uint32_t kMaxDw = 128;
	const uint32_t pad = (kAlignMask + 1 - ((q.wptr + n) & kAlignMask)) & kAlignMask;
	const uint32_t total = n + pad;
	if (n == 0 || total > kMaxDw)
		return kErrSize;
	uint64_t rptr = 0;
	if (!readRptrWb(q, &rptr))
		return kErrMem;
	if (q.wptr < rptr || q.wptr - rptr + total > ringDw - 1)
		return kErrRingFull;
	uint32_t buf[kMaxDw];
	for (uint32_t i = 0; i < n; i++) buf[i] = dw[i];
	for (uint32_t i = 0; i < pad; i++) buf[n + i] = kNop;   // amdgpu_ring_fill(nop) (no burst NOP)
	const uint32_t pos = (uint32_t)(q.wptr & mask);
	const uint32_t first = total <= ringDw - pos ? total : ringDw - pos;
	if (!q.m.write(q.m.ctx, q.l.ringOff + (uint64_t)pos * 4, buf, first * 4))
		return kErrMem;
	if (first < total && !q.m.write(q.m.ctx, q.l.ringOff, buf + first, (total - first) * 4))
		return kErrMem;
	const uint64_t before = q.wptr;
	q.wptr += total;
	const uint64_t bytes = q.wptr << 2;
	const uint32_t shadow[2] = {(uint32_t)bytes, (uint32_t)(bytes >> 32)};
	if (!q.m.write(q.m.ctx, q.l.wptrShadowOff, shadow, 8))   // poll shadow first (HDP flushed), then MMIO
		return kErrMem;
	wr(q, q.r.rbWptr, (uint32_t)bytes);
	wr(q, q.r.rbWptrHi, (uint32_t)(bytes >> 32));
	if (info) {
		info->wptrBefore = before;
		info->wptrAfter = q.wptr;
		info->padNops = pad;
		info->wrapped = first < total;
	}
	return kOk;
}

int waitRptrWb(const Queue &q, uint64_t want, uint64_t *rptr, uint32_t *polls)
{
	uint64_t v = 0;
	uint32_t n = 0;
	int st = kErrTimeout;
	for (;;) {
		if (!readRptrWb(q, &v)) {
			st = kErrMem;
			break;
		}
		if (v == want) {
			st = kOk;
			break;
		}
		if (n >= kRptrWbPolls)
			break;
		q.io.udelay(q.io.ctx, kRptrWbPollUs);
		n++;
	}
	if (rptr) *rptr = v;
	if (polls) *polls = n;
	return st;
}

int pollDword(const Queue &q, uint64_t off, uint32_t expect, uint32_t timeoutUs, uint32_t *val, uint32_t *waitedUs)
{
	uint32_t waited = 0, v = 0;
	int st = kErrTimeout;
	for (;;) {
		if (!q.m.read(q.m.ctx, off, &v, 4)) {
			st = kErrMem;
			break;
		}
		if (v == expect) {
			st = kOk;
			break;
		}
		if (waited >= timeoutUs)
			break;
		if (waited < 1000) {
			q.io.udelay(q.io.ctx, 10);
			waited += 10;
		} else {
			q.io.mdelay(q.io.ctx, 1);
			waited += 1000;
		}
	}
	if (val) *val = v;
	if (waitedUs) *waitedUs = waited;
	return st;
}

int fillBatch(Queue &q, const FillWindow &w, uint64_t off, uint32_t len, uint32_t value, uint64_t fenceOff,
              uint32_t fenceVal, uint32_t timeoutUs, uint32_t *waitedUs)
{
	if (waitedUs) *waitedUs = 0;
	if (!len || len > kFillBatchBytes)
		return kErrSize;
	uint32_t pk[kFillBatchPackets * kFillDw + kFenceDw], n = 0;
	int st = kOk;
	for (uint32_t o = 0; o < len; o += kFillMaxBytes) {
		n += buildConstFill(q.l, w, pk + n, q.l.fbBase + off + o, len - o < kFillMaxBytes ? len - o : kFillMaxBytes, value,
		                    &st);
		if (st != kOk)
			return st;
	}
	n += buildFence(q.l, pk + n, q.l.fbBase + fenceOff, fenceVal, &st);
	if (st != kOk)
		return st;
	if ((st = submit(q, pk, n, nullptr)) != kOk)
		return st;
	return pollDword(q, fenceOff, fenceVal, timeoutUs, nullptr, waitedUs);
}

uint32_t stop(Queue &q)
{
	if (!q.io.valid() || !q.r.rbCntl || !q.r.f32Cntl || !q.r.cntl)
		return 0;
	const uint32_t before = q.writes;
	// set_trap_irq_state(DISABLE) + ctxempty_int_enable(false)
	wr(q, q.r.cntl, rd(q, q.r.cntl) & ~kCntlTrapEnable & ~kCntlCtxEmptyIntEnable);
	// sdma_v6_0_gfx_stop()
	wr(q, q.r.rbCntl, rd(q, q.r.rbCntl) & ~kRbCntlRbEnable);
	wr(q, q.r.ibCntl, rd(q, q.r.ibCntl) & ~kIbCntlIbEnable);
	// sdma_v6_0_enable(false): HALT 1
	wr(q, q.r.f32Cntl, rd(q, q.r.f32Cntl) | kF32Halt);
	q.running = false;
	return q.writes - before;
}

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrArgs: return "bad_args";
	case kErrLayout: return "bad_layout";
	case kErrAlign: return "unaligned";
	case kErrRange: return "outside_window";
	case kErrTmr: return "tmr_overlap";
	case kErrSize: return "bad_size";
	case kErrMem: return "vram_access_failed";
	case kErrRingFull: return "ring_full";
	case kErrTimeout: return "timeout";
	case kErrNotRunning: return "not_running";
	case kErrReadback: return "readback_mismatch";
	default: return "unknown";
	}
}

}  // namespace sdma6
}  // namespace rdna3
