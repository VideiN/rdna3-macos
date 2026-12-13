// SPDX-License-Identifier: MIT
// RDNA3Graphics — MES 11 scheduler API frames + submission (see mes11.hpp for the upstream references).
#include "mes11.hpp"

namespace rdna3 {
namespace mes11 {

void put32(Frame &f, uint32_t byteOff, uint32_t v)
{
	if (byteOff + 4 <= kFrameDw * 4 && !(byteOff & 3))
		f.dw[byteOff / 4] = v;
}

void put64(Frame &f, uint32_t byteOff, uint64_t v)
{
	put32(f, byteOff, (uint32_t)v);
	put32(f, byteOff + 4, (uint32_t)(v >> 32));
}

uint32_t get32(const Frame &f, uint32_t byteOff)
{
	return byteOff + 4 <= kFrameDw * 4 && !(byteOff & 3) ? f.dw[byteOff / 4] : 0;
}

uint64_t get64(const Frame &f, uint32_t byteOff) { return (uint64_t)get32(f, byteOff + 4) << 32 | get32(f, byteOff); }

namespace {
void init(Frame &f, uint32_t opcode, uint32_t apiStatusOff)
{
	for (uint32_t i = 0; i < kFrameDw; i++) f.dw[i] = 0;
	f.dw[0] = header(opcode);
	f.apiStatusOff = apiStatusOff;
}
}  // namespace

void buildSetHwResources(Frame &f, const HwResParams &p)
{
	using namespace hwres;
	init(f, kOpSetHwRsrc, kApiStatus);
	put32(f, kVmidMaskMmhub, p.vmidMaskMmhub);
	put32(f, kVmidMaskGfxhub, p.vmidMaskGfxhub);
	put32(f, kGdsSize, 0);
	put32(f, kPagingVmid, 0);
	for (uint32_t i = 0; i < 8; i++) put32(f, hwres::kComputeHqdMask + 4 * i, p.computeHqdMask[i]);
	for (uint32_t i = 0; i < 2; i++) put32(f, hwres::kGfxHqdMask + 4 * i, p.gfxHqdMask[i]);
	for (uint32_t i = 0; i < 2; i++) put32(f, hwres::kSdmaHqdMask + 4 * i, p.sdmaHqdMask[i]);
	// aggregated_doorbells[5] stay 0 (Director answer 017 decision 8)
	put64(f, kSchCtx, p.schCtxMc);
	put64(f, kQueryFence, p.queryFenceMc);
	for (uint32_t i = 0; i < 8; i++) {
		put32(f, kGcBase + 4 * i, p.gcBase[i]);
		put32(f, kMmhubBase + 4 * i, p.mmhubBase[i]);
		put32(f, kOsssysBase + 4 * i, p.osssysBase[i]);
	}
	put32(f, kFlags, kFlagsUpstream);
	put32(f, kOversubTimer, 0);   // bare metal
}

void buildSetHwResources1(Frame &f, uint64_t cleanerShaderFenceMc)
{
	using namespace hwres1;
	init(f, kOpSetHwRsrc1, kApiStatus);
	put32(f, kFlags, kEnableMesInfoCtx);
	put64(f, kCleanerFence, cleanerShaderFenceMc);
	// mes_info_ctx_mc_addr / size only under SR-IOV: 0
}

void buildQueryStatus(Frame &f)
{
	init(f, kOpQueryStatus, query::kApiStatus);
	put32(f, query::kSubopcode, 0);
}

void buildAddLegacyQueue(Frame &f, uint32_t pipe, uint32_t queue, uint32_t doorbellIndex, uint64_t mqdMc,
                         uint64_t wptrMc, uint32_t queueType)
{
	using namespace addq;
	init(f, kOpAddQueue, kApiStatus);
	put32(f, kPipeId, pipe);
	put32(f, kQueueId, queue);
	put32(f, kDoorbellOffset, doorbellIndex);
	put64(f, kMqdAddr, mqdMc);
	put64(f, kWptrAddr, wptrMc);
	put32(f, kQueueType, queueType);
	put32(f, kFlags, kMapLegacyKq);
}

void buildRemoveLegacyQueue(Frame &f, uint32_t pipe, uint32_t queue, uint32_t doorbellIndex, uint32_t queueType)
{
	using namespace remq;
	init(f, kOpRemoveQueue, kApiStatus);
	put32(f, kDoorbellOffset, doorbellIndex);
	put32(f, kGangCtx, 0);
	put32(f, kPipeId, pipe);
	put32(f, kQueueId, queue);
	put32(f, kFlags, kUnmapLegacyQueue);
	put32(f, kQueueType, queueType);
}

int submit(Sched &s, const gfx11cp::Mem &m, const RegIo &io, Frame &f, uint64_t statusOff, uint64_t fenceOff,
           uint32_t timeoutUs, SubmitResult *res)
{
	SubmitResult r{};
	r.status = gfx11cp::kErrArgs;
	if ((statusOff & 7) || (fenceOff & 7) || !m.write || !m.read) {
		if (res) *res = r;
		return r.status;
	}
	const uint64_t zero = 0;
	if (!m.write(m.ctx, statusOff, &zero, 8)) {
		r.status = gfx11cp::kErrMem;
		if (res) *res = r;
		s.failures++;
		return r.status;
	}
	r.seq = ++s.seq;
	put64(f, f.apiStatusOff, s.fbStart + statusOff);
	put64(f, f.apiStatusOff + 8, 1);
	Frame q;
	buildQueryStatus(q);
	put64(q, q.apiStatusOff, s.fbStart + fenceOff);
	put64(q, q.apiStatusOff + 8, r.seq);
	uint32_t both[2 * kFrameDw];
	for (uint32_t i = 0; i < kFrameDw; i++) {
		both[i] = f.dw[i];
		both[kFrameDw + i] = q.dw[i];
	}
	r.status = gfx11cp::commit(s.ring, m, both, 2 * kFrameDw);
	if (r.status == gfx11cp::kOk) {
		r.status = gfx11cp::pollVram32(io, m, fenceOff, (uint32_t)r.seq, timeoutUs, &r.fence, &r.waitedUs);
		if (!m.read(m.ctx, statusOff, &r.apiStatus, 8))
			r.status = gfx11cp::kErrMem;
		else if (r.status == gfx11cp::kOk && !r.apiStatus)
			r.status = gfx11cp::kErrTimeout;
	}
	s.submits++;
	if (r.status != gfx11cp::kOk) s.failures++;
	if (res) *res = r;
	return r.status;
}

}  // namespace mes11
}  // namespace rdna3
