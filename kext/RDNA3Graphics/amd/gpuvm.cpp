// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors (VMID LRU, fence history: adapted from phx_vm.cpp / phx_queue.cpp, MIT;
// THIRD_PARTY_NOTICES.md)
// RDNA3Graphics — Phase 2.6 GPUVM helpers. See gpuvm.hpp.
#include "gpuvm.hpp"

namespace rdna3 {
namespace gpuvm {

namespace {
constexpr uint32_t lo32(uint64_t v) { return (uint32_t)v; }
constexpr uint32_t hi32(uint64_t v) { return (uint32_t)(v >> 32); }
}  // namespace

uint32_t buildAcquireMem(uint32_t *out)
{
	out[0] = pkt3(kOpAcquireMem, 6);
	out[1] = 0;             // CP_COHER_CNTL
	out[2] = 0xFFFFFFFFu;   // CP_COHER_SIZE
	out[3] = 0x00FFFFFFu;   // CP_COHER_SIZE_HI
	out[4] = 0;             // CP_COHER_BASE
	out[5] = 0;             // CP_COHER_BASE_HI
	out[6] = 0x0000000Au;   // POLL_INTERVAL
	out[7] = kGcrMemSync;   // GCR_CNTL
	return kAcquireMemDw;
}

uint32_t buildIndirectBuffer(uint32_t *out, uint64_t va, uint32_t dwords, uint32_t vmid, bool compute)
{
	const uint64_t cva = canonical(va & kVaMask);
	out[0] = pkt3(kOpIndirectBuffer, 2);
	out[1] = lo32(cva) & ~3u;
	out[2] = hi32(cva);
	out[3] = (dwords & kIbMaxDw) | (compute ? kIbValid : 0u) | ((vmid & 0xFu) << 24);
	return kIbDw;
}

uint32_t buildReleaseMemFence(uint32_t *out, uint64_t mc, uint64_t seq)
{
	out[0] = pkt3(kOpReleaseMem, 6);
	out[1] = kRelMemDw1;
	out[2] = kRelMemDataSel64;
	out[3] = lo32(mc);
	out[4] = hi32(mc);
	out[5] = lo32(seq);
	out[6] = hi32(seq);
	out[7] = 0;
	return kReleaseMemDw;
}

uint32_t buildSubmission(uint32_t *out, uint32_t maxDw, const Ib *ibs, uint32_t n, uint32_t vmid, bool compute,
                         uint64_t fenceMc, uint64_t seq)
{
	if (!out || !ibs || !n || n > 64 || submissionDw(n) > maxDw || vmid == 0 || vmid > 15 || (fenceMc & 7))
		return 0;
	for (uint32_t i = 0; i < n; i++)
		if (!ibs[i].dwords || ibs[i].dwords > kIbMaxDw || (ibs[i].va & 3))
			return 0;
	uint32_t k = buildAcquireMem(out);
	for (uint32_t i = 0; i < n; i++)
		k += buildIndirectBuffer(out + k, ibs[i].va, ibs[i].dwords, vmid, compute);
	k += buildReleaseMemFence(out + k, fenceMc, seq);
	return k;
}

void trackInit(Track &t, uint64_t wptr)
{
	for (uint32_t i = 0; i < kHist; i++) {
		t.fseq[i] = t.fend[i] = 0;
		t.fvmid[i] = 0;
	}
	t.head = t.tail = 0;
	t.doneEnd = wptr;
}

void trackRetire(Track &t, uint64_t fence)
{
	uint32_t h = t.head;
	while (h != t.tail && t.fseq[h % kHist] <= fence) {
		t.doneEnd = t.fend[h % kHist];
		h++;
	}
	__atomic_store_n(&t.head, h, __ATOMIC_RELAXED);
}

bool trackHasSpace(const Track &t, uint64_t wptr, uint32_t n, uint32_t align, uint32_t ringDw)
{
	if (!align || (align & (align - 1)) || !ringDw || align > ringDw || wptr < t.doneEnd)
		return false;
	if (t.tail - t.head >= kHist - 1)
		return false;
	const uint64_t end = wptr + n + padTo(wptr, n, align);
	return end - t.doneEnd <= (uint64_t)ringDw - align;
}

void trackPush(Track &t, uint64_t seq, uint64_t endWptr, uint32_t vmid)
{
	__atomic_store_n(&t.fseq[t.tail % kHist], seq, __ATOMIC_RELAXED);
	t.fend[t.tail % kHist] = endWptr;
	t.fvmid[t.tail % kHist] = vmid;
	__atomic_store_n(&t.tail, t.tail + 1, __ATOMIC_RELAXED);
}

void trackWriteBegin(uint32_t *ver)
{
	__atomic_store_n(ver, *ver + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
}

void trackWriteEnd(uint32_t *ver) { __atomic_store_n(ver, *ver + 1, __ATOMIC_RELEASE); }

bool trackBusy(const Track &t)
{
	return __atomic_load_n(&t.head, __ATOMIC_RELAXED) != __atomic_load_n(&t.tail, __ATOMIC_RELAXED);
}

RetireView trackRetiredView(const uint32_t *ver, const uint64_t *global, const Track *const *tr, const uint64_t *fence,
                            const bool *haveFence, uint32_t n, uint64_t *out)
{
	const uint32_t v0 = __atomic_load_n(ver, __ATOMIC_ACQUIRE);
	if (v0 & 1)
		return kViewAgain;
	const uint64_t g = __atomic_load_n(global, __ATOMIC_RELAXED);
	uint64_t r = g;
	RetireView st = kViewOk;
	for (uint32_t q = 0; q < n && st == kViewOk; q++) {
		const uint32_t head = __atomic_load_n(&tr[q]->head, __ATOMIC_RELAXED);
		const uint32_t tail = __atomic_load_n(&tr[q]->tail, __ATOMIC_RELAXED);
		if (head == tail)
			continue;
		if (!haveFence[q] || tail - head > kHist) {
			st = kViewAgain;
		} else if (!fencePlausible(fence[q], g)) {
			st = kViewBadFence;
		} else {
			for (uint32_t i = head; i != tail; i++) {
				const uint64_t s = __atomic_load_n(&tr[q]->fseq[i % kHist], __ATOMIC_RELAXED);
				if (s > fence[q]) {
					if (s - 1 < r) r = s - 1;
					break;
				}
			}
		}
	}
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	if (__atomic_load_n(ver, __ATOMIC_RELAXED) != v0)
		return kViewAgain;
	if (st == kViewOk)
		*out = r;
	return st;
}

bool trackOldest(const Track &t, uint64_t fence, uint64_t *seq, uint32_t *vmid)
{
	for (uint32_t i = t.head; i != t.tail; i++)
		if (t.fseq[i % kHist] > fence) {
			if (seq) *seq = t.fseq[i % kHist];
			if (vmid) *vmid = t.fvmid[i % kHist];
			return true;
		}
	return false;
}

uint64_t trackRetiredUpTo(const Track &t, uint64_t fence, uint64_t global)
{
	for (uint32_t i = t.head; i != t.tail; i++)
		if (t.fseq[i % kHist] > fence)
			return t.fseq[i % kHist] - 1 < global ? t.fseq[i % kHist] - 1 : global;
	return global;
}

int pickVmid(const HwVmid *hw, uint32_t count, uint64_t retired)
{
	int pick = -1;
	uint64_t oldest = ~0ull;
	for (uint32_t i = 0; i < count; i++) {
		if (!hw[i].ctx)
			return (int)i;
		if (hw[i].lastSeq <= retired && hw[i].lastUse < oldest) {
			oldest = hw[i].lastUse;
			pick = (int)i;
		}
	}
	return pick;
}

uint32_t vmidBind(HwVmid *hw, uint32_t count, uint32_t h, uint32_t *ctxHw, uint64_t retired, uint64_t tick,
                  uint32_t *victim, bool *fresh)
{
	*victim = 0;
	*fresh = false;
	if (*ctxHw >= kFirstVmid && *ctxHw - kFirstVmid < count && hw[*ctxHw - kFirstVmid].ctx == h) {
		hw[*ctxHw - kFirstVmid].lastUse = tick;
		return *ctxHw;
	}
	const int pick = pickVmid(hw, count, retired);
	if (pick < 0)
		return 0;
	HwVmid &v = hw[pick];
	if (v.ctx && v.ctx != h)
		*victim = v.ctx;
	v.ctx = h;
	v.lastSeq = 0;   // the victim's work retired (pickVmid), so nothing of it is in flight in this VMID
	v.lastUse = tick;
	*ctxHw = kFirstVmid + (uint32_t)pick;
	*fresh = true;
	return *ctxHw;
}

void granInit(Granules &g)
{
	for (auto &w : g.bits) w = 0;
	g.used = g.highWater = 0;
}

namespace {
bool bitTest(const uint64_t *bits, uint32_t i) { return (bits[i / 64] >> (i % 64)) & 1; }

// First fit of n clear bits among the first `total`; full and empty words are passed at once.
int32_t bitsAlloc(uint64_t *bits, uint32_t total, uint32_t n)
{
	uint32_t run = 0;
	for (uint32_t i = 0; i < total;) {
		if (!(i % 64) && total - i >= 64) {
			if (bits[i / 64] == ~0ull) {
				run = 0;
				i += 64;
				continue;
			}
			if (!bits[i / 64] && run + 64 < n) {
				run += 64;
				i += 64;
				continue;
			}
		}
		if (bitTest(bits, i)) {
			run = 0;
		} else if (++run == n) {
			const uint32_t first = i + 1 - n;
			for (uint32_t k = first; k <= i; k++) bits[k / 64] |= 1ull << (k % 64);
			return (int32_t)first;
		}
		i++;
	}
	return -1;
}

bool bitsFree(uint64_t *bits, uint32_t total, uint32_t first, uint32_t n)
{
	if (!n || first >= total || n > total - first)
		return false;
	for (uint32_t k = first; k < first + n; k++)
		if (!bitTest(bits, k))
			return false;
	for (uint32_t k = first; k < first + n; k++) bits[k / 64] &= ~(1ull << (k % 64));
	return true;
}

template <class G> int32_t gAlloc(G &g, uint32_t total, uint32_t n)
{
	if (!n || n > total || g.used + n > total)
		return -1;
	const int32_t first = bitsAlloc(g.bits, total, n);
	if (first >= 0) {
		g.used += n;
		if (g.used > g.highWater) g.highWater = g.used;
	}
	return first;
}

template <class G> bool gFree(G &g, uint32_t total, uint32_t first, uint32_t n)
{
	if (!bitsFree(g.bits, total, first, n))
		return false;
	g.used -= n;
	return true;
}
}  // namespace

int32_t granAlloc(Granules &g, uint32_t n) { return gAlloc(g, kBoGranules, n); }
bool granFree(Granules &g, uint32_t first, uint32_t n) { return gFree(g, kBoGranules, first, n); }

void hiInit(HiGranules &g, uint64_t hiEnd)
{
	for (auto &w : g.bits) w = 0;
	g.used = g.highWater = 0;
	g.total = hiEnd > kHiVramLo && hiEnd <= kHiVramMaxHi ? (uint32_t)((hiEnd - kHiVramLo) / kHiGranule) : 0;
}

int32_t hiAlloc(HiGranules &g, uint32_t n) { return gAlloc(g, g.total, n); }
bool hiFree(HiGranules &g, uint32_t first, uint32_t n) { return gFree(g, g.total, first, n); }

int32_t chunkTake(ChunkPool &p)
{
	if (p.freeN)
		return p.free[--p.freeN];
	return p.next < kPtChunks ? (int32_t)p.next++ : -1;
}

bool chunkGive(ChunkPool &p, uint32_t chunk)
{
	if (chunk >= p.next || p.freeN >= p.next)
		return false;
	p.free[p.freeN++] = (uint16_t)chunk;
	return true;
}

}  // namespace gpuvm
}  // namespace rdna3
