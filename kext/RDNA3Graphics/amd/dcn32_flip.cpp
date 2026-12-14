// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 032: OTG0 VBL info + HUBP0 A/B flip (see dcn32_flip.hpp).
#include "amd/dcn32_flip.hpp"

namespace rdna3 {
namespace dcnflip {

bool regsFrom(const dcn32::Regs &t, Regs *out)
{
	using namespace dcn32;
	const Regs r{t.dw[HUBPREQ0_DCSURF_FLIP_CONTROL],
	             t.dw[HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS],
	             t.dw[HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH],
	             t.dw[HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE],
	             t.dw[HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE_HIGH],
	             t.dw[OTG0_OTG_STATUS_POSITION],
	             t.dw[OTG0_OTG_STATUS_FRAME_COUNT],
	             t.dw[OTG0_OTG_V_TOTAL],
	             t.dw[OTG0_OTG_H_TOTAL],
	             t.dw[OTG0_OTG_V_BLANK_START_END],
	             t.dw[OTG0_OTG_CONTROL]};
	const uint32_t *p = &r.flipCtl;
	for (unsigned i = 0; i < sizeof(Regs) / sizeof(uint32_t); i++)
		if (!p[i])
			return false;
	if (out)
		*out = r;
	return true;
}

uint64_t bufferMc(const State &s, unsigned i)
{
	if (i >= kBufs || !s.fbBase || !s.surfBytes || s.surfBytes > kStride)
		return 0;
	return s.fbBase + bufVramOff(i);
}

static uint64_t addrNow(const RegIo &io, const Regs &r)
{
	return (static_cast<uint64_t>(io.rreg(io.ctx, r.addrHi) & kAddrHighMask) << 32) | io.rreg(io.ctx, r.addrLo);
}

int init(const RegIo &io, const Regs &r, uint64_t fbBase, uint64_t surfBytes, State *s)
{
	if (!s || !fbBase || (fbBase & 0xffffffull))
		return kErrArgs;
	*s = State{};
	s->fbBase = fbBase;
	s->surfBytes = surfBytes;
	const uint64_t a = bufferMc(*s, 0);
	if (!a)
		return kErrSize;
	const uint64_t cur = addrNow(io, r);
	if (cur != a)
		return kErrAddr;
	s->front = 0;
	s->reqMc = a;
	return kOk;
}

bool pending(const RegIo &io, const Regs &r, const State &s, uint32_t *flipCtl, uint64_t *inuse)
{
	const uint32_t fc = io.rreg(io.ctx, r.flipCtl);
	const uint64_t in = (static_cast<uint64_t>(io.rreg(io.ctx, r.inuseHi) & kInuseHighMask) << 32) |
	                    io.rreg(io.ctx, r.inuseLo);
	if (flipCtl)
		*flipCtl = fc;
	if (inuse)
		*inuse = in;
	return (fc & kFlipPending) || in != s.reqMc;
}

int vblInfo(const RegIo &io, const Regs &r, const State &s, uint64_t (*now)(void *), void *nowCtx, rdna3_vbl_info *out)
{
	if (!out || out->version != RDNA3_FB_ABI_VERSION || out->size != sizeof(rdna3_vbl_info))
		return kErrArgs;
	const uint32_t ctl = io.rreg(io.ctx, r.otgCtl);
	const uint32_t pos = io.rreg(io.ctx, r.pos);
	const uint64_t t = now ? now(nowCtx) : 0;
	const uint32_t fc = io.rreg(io.ctx, r.frame);
	const uint32_t vt = io.rreg(io.ctx, r.vTotal), ht = io.rreg(io.ctx, r.hTotal), vb = io.rreg(io.ctx, r.vBlank);
	out->frame_count = fc & kFrameMask;
	out->v_pos = pos & kPosVert;
	out->h_pos = (pos >> kPosHorzShift) & kPosVert;
	out->v_total = (vt & kTotalMask) + 1;
	out->h_total = (ht & kTotalMask) + 1;
	out->v_blank_start = vb & kTotalMask;
	out->v_blank_end = (vb >> 16) & kTotalMask;
	out->otg_control = ctl;
	out->abs_time = t;
	out->front = s.front;
	out->pending = pending(io, r, s, nullptr, nullptr) ? 1 : 0;
	out->flips = s.flips;
	return (ctl & kOtgMasterEn) ? kOk : kErrNotLive;
}

// hubp2_program_surface_flip_and_addr for a plain graphics surface: FLIP_TYPE, ADDRESS_HIGH, ADDRESS (arms)
static uint32_t program(const RegIo &io, const Regs &r, uint64_t mc, bool immediate)
{
	uint32_t w = 0;
	const uint32_t fc = io.rreg(io.ctx, r.flipCtl);
	const uint32_t want = (fc & ~(kFlipType | kFlipUpdateLock)) | (immediate ? kFlipType : 0u);
	if (want != fc) {
		io.wreg(io.ctx, r.flipCtl, want);
		w++;
	}
	const uint32_t hi = io.rreg(io.ctx, r.addrHi);
	io.wreg(io.ctx, r.addrHi, (hi & ~kAddrHighMask) | (static_cast<uint32_t>(mc >> 32) & kAddrHighMask));
	io.wreg(io.ctx, r.addrLo, static_cast<uint32_t>(mc));
	return w + 2;
}

int request(const RegIo &io, const Regs &r, State *s, rdna3_flip_req *q)
{
	if (!s || !q || q->version != RDNA3_FB_ABI_VERSION || q->size != sizeof(rdna3_flip_req) ||
	    (q->action != RDNA3_FLIP_QUERY && q->action != RDNA3_FLIP_TO)) {
		if (s) s->refused++;
		return kErrArgs;
	}
	q->writes = 0;
	q->buf_mc[0] = bufferMc(*s, 0);
	q->buf_mc[1] = bufferMc(*s, 1);
	uint32_t fc = 0;
	uint64_t in = 0;
	const bool pend = pending(io, r, *s, &fc, &in);
	q->pending = pend ? 1 : 0;
	q->front = s->front;
	q->request_mc = s->reqMc;
	q->inuse_mc = in;
	q->flip_control = fc;
	if (q->action == RDNA3_FLIP_QUERY)
		return kOk;
	if (q->index >= kBufs) {
		s->refused++;
		return kErrArgs;
	}
	const uint64_t to = bufferMc(*s, q->index);
	if (!to || !q->buf_mc[0] || !q->buf_mc[1]) {
		s->refused++;
		return kErrSize;
	}
	if (!(io.rreg(io.ctx, r.otgCtl) & kOtgMasterEn)) {
		s->refused++;
		return kErrNotLive;
	}
	const uint64_t cur = addrNow(io, r);
	if (cur != q->buf_mc[0] && cur != q->buf_mc[1]) {   // not ours any more: never fight whoever moved it
		s->refused++;
		return kErrAddr;
	}
	if (pend) {
		s->busy++;
		return kErrBusy;
	}
	const uint32_t w = program(io, r, to, false);
	s->writes += w;
	s->front = q->index;
	s->reqMc = to;
	s->flips++;
	q->writes = w;
	q->front = s->front;
	q->request_mc = to;
	q->pending = 1;
	return kOk;
}

int home(const RegIo &io, const Regs &r, State *s, uint32_t waitUs, bool *latched)
{
	if (latched)
		*latched = true;
	if (!s)
		return kErrArgs;
	const uint64_t a = bufferMc(*s, 0);
	if (!a)
		return kErrSize;
	const uint64_t cur = addrNow(io, r);
	if (cur != a && cur != bufferMc(*s, 1))
		return kErrAddr;   // not ours: leave it alone
	if (cur == a && s->front == 0 && !pending(io, r, *s, nullptr, nullptr))
		return kOk;
	s->homes++;
	s->writes += program(io, r, a, false);
	s->front = 0;
	s->reqMc = a;
	uint32_t waited = 0;
	while (pending(io, r, *s, nullptr, nullptr) && waited < waitUs) {
		io.udelay(io.ctx, 20);
		waited += 20;
	}
	if (!pending(io, r, *s, nullptr, nullptr))
		return kOk;
	if (latched)
		*latched = false;
	s->writes += program(io, r, a, true);   // immediate, then vsync again for whoever programs next
	for (uint32_t i = 0; i < 50 && pending(io, r, *s, nullptr, nullptr); i++)
		io.udelay(io.ctx, 20);
	const uint32_t fc = io.rreg(io.ctx, r.flipCtl);
	io.wreg(io.ctx, r.flipCtl, fc & ~kFlipType);
	s->writes++;
	return pending(io, r, *s, nullptr, nullptr) ? kErrBusy : kOk;
}

const char *statusName(int st)
{
	switch (st) {
	case kOk: return "ok";
	case kErrArgs: return "bad request";
	case kErrRegs: return "registers unresolved";
	case kErrSize: return "surface does not fit a 16 MiB slot";
	case kErrBusy: return "previous flip pending";
	case kErrNotLive: return "OTG0 not running";
	case kErrAddr: return "HUBP0 scans neither A nor B";
	default: return "?";
	}
}

}  // namespace dcnflip
}  // namespace rdna3
