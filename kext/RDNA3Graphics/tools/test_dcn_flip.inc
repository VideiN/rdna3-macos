// SPDX-License-Identifier: MIT
// test_dcn: task 032 — amd/dcn32_flip (OTG0 VBL info, HUBP0 A/B flip inside the framebuffer slice) against a HUBP0 /
// OTG0 simulator whose flip latches at a VUPDATE the test triggers. Included by tools/test_dcn.cpp (CHECK).
#include "amd/dcn32_flip.hpp"

namespace fliptest {
namespace F = rdna3::dcnflip;
constexpr uint64_t kFb = 0x8000000000ull;   // FB_LOCATION_BASE 0x8000 << 24
constexpr uint64_t kA = kFb + 0x3D000000ull, kB = kFb + 0x3E000000ull;
constexpr uint64_t kQhd = 2560ull * 1440 * 4;

struct FSim {
	F::Regs r{};
	std::map<uint32_t, uint32_t> v;
	std::vector<std::pair<uint32_t, uint32_t>> wlog;
	uint64_t latched = kA;          // what EARLIEST_INUSE reports
	bool armed = false;             // a vsync flip waits for VUPDATE
	bool neverLatch = false;        // VUPDATE never comes (OTG stalled): only an immediate flip latches
	uint32_t latchAfterUs = 0;      // VUPDATE after this many microseconds of udelay (0 = only by vupdate())
	uint32_t us = 0;
	explicit FSim(const dcn32::Regs &t) { F::regsFrom(t, &r); reset(kA); }
	void reset(uint64_t scan)
	{
		v.clear();
		wlog.clear();
		v[r.flipCtl] = 0x04100000u;   // what Stage E leaves (FLIP_TYPE 0, lock 0, PENDING_DELAY)
		v[r.addrHi] = static_cast<uint32_t>(scan >> 32);
		v[r.addrLo] = static_cast<uint32_t>(scan);
		v[r.otgCtl] = 0x00000001u | 0x00010000u;
		v[r.vTotal] = 1524u;          // QHD120: 1525 lines
		v[r.hTotal] = 2719u;
		v[r.vBlank] = (41u << 16) | 1481u;
		v[r.pos] = (100u << 16) | 700u;
		v[r.frame] = 0x01234567u;
		latched = scan;
		armed = false;
		sync();
	}
	void sync()
	{
		v[r.inuseLo] = static_cast<uint32_t>(latched);
		v[r.inuseHi] = static_cast<uint32_t>(latched >> 32) | 0x10000000u;   // VMID bits above the address field
		v[r.flipCtl] = armed ? (v[r.flipCtl] | F::kFlipPending) : (v[r.flipCtl] & ~F::kFlipPending);
	}
	uint64_t req() const { return (static_cast<uint64_t>(v.at(r.addrHi) & 0xffffu) << 32) | v.at(r.addrLo); }
	void vupdate()
	{
		if (armed && !neverLatch) { latched = req(); armed = false; }
		sync();
	}
};
static uint32_t fR(void *c, uint32_t dw) { FSim *s = static_cast<FSim *>(c); auto it = s->v.find(dw); return it == s->v.end() ? 0 : it->second; }
static void fW(void *c, uint32_t dw, uint32_t x)
{
	FSim *s = static_cast<FSim *>(c);
	s->wlog.push_back({dw, x});
	if (dw == s->r.flipCtl) x = (x & ~F::kFlipPending) | (s->v[dw] & F::kFlipPending);   // PENDING is read-only
	s->v[dw] = x;
	if (dw == s->r.addrLo) {   // the low half arms the latch
		if (s->v[s->r.flipCtl] & F::kFlipType) { s->latched = s->req(); s->armed = false; }
		else s->armed = true;
		s->sync();
	}
}
static void fUs(void *c, uint32_t us)
{
	FSim *s = static_cast<FSim *>(c);
	s->us += us;
	if (s->latchAfterUs && s->us >= s->latchAfterUs) s->vupdate();
}
static void fMs(void *, uint32_t) {}
static uint64_t fNow(void *) { return 0x1122334455ull; }
static RegIo fIo(FSim &s) { return RegIo{&s, fR, fW, fUs, fMs, nullptr}; }
static rdna3_flip_req req(uint32_t action, uint32_t index)
{
	rdna3_flip_req q{};
	q.version = RDNA3_FB_ABI_VERSION;
	q.size = sizeof q;
	q.action = action;
	q.index = index;
	return q;
}
}  // namespace fliptest

static void testFlip()
{
	using namespace fliptest;
	const dcn32::Regs &t = gR;
	// the registers: resolved, all already Stage E (kE) or survey (kS) registers, none in the forbidden SEM block
	F::Regs fr{};
	CHECK(F::regsFrom(t, &fr), "flip regs resolve from the golden table");
	const dcn32::Reg written[3] = {dcn32::HUBPREQ0_DCSURF_FLIP_CONTROL, dcn32::HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS,
	                               dcn32::HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH};
	for (dcn32::Reg x : written)
		CHECK(dcn32::kRegs[x].flags & dcn32::kE, "%s is a Stage E register (no new allowlist entry)", dcn32::kRegs[x].name);
	{
		const uint32_t *p = &fr.flipCtl;
		for (unsigned i = 0; i < sizeof(F::Regs) / 4; i++)
			CHECK(p[i] && !(p[i] >= 0x1A751u && p[i] <= 0x1A762u), "flip reg %u = 0x%x", i, p[i]);
		CHECK(fr.addrLo == 0x03ACAu && fr.addrHi == 0x03ACBu && fr.flipCtl == 0x34c0u + 0x061bu &&
		          fr.pos == 0x34c0u + 0x1b4au && fr.frame == 0x34c0u + 0x1b4cu,
		      "dcn_3_2_0_offset.h + 0x34c0");
		dcn32::Regs bad = t;
		bad.dw[dcn32::OTG0_OTG_STATUS_POSITION] = 0;
		CHECK(!F::regsFrom(bad, nullptr), "an unresolved register refuses");
	}
	// buffers: A = 976 MiB, B = 992 MiB, 16 MiB each; QHD fits, > 16 MiB / index 2 / no FB base refuse
	{
		F::State s{};
		s.fbBase = kFb;
		s.surfBytes = kQhd;
		CHECK(F::bufferMc(s, 0) == kA && F::bufferMc(s, 1) == kB && F::bufferMc(s, 2) == 0, "A / B MC");
		s.surfBytes = F::kStride;
		CHECK(F::bufferMc(s, 1) == kB, "exactly 16 MiB fits");
		s.surfBytes = F::kStride + 4;
		CHECK(F::bufferMc(s, 0) == 0 && F::bufferMc(s, 1) == 0, "> 16 MiB refuses");
		s.surfBytes = 0;
		CHECK(F::bufferMc(s, 0) == 0, "empty surface refuses");
		s.surfBytes = kQhd;
		s.fbBase = 0;
		CHECK(F::bufferMc(s, 0) == 0, "no FB base refuses");
	}
	FSim sim(t);
	const RegIo io = fIo(sim);
	F::State st{};
	// init: HUBP0 on A
	CHECK(F::init(io, fr, kFb, kQhd, &st) == F::kOk && st.front == 0 && st.reqMc == kA && sim.wlog.empty(), "init on A");
	{
		FSim o(t);
		o.reset(kFb + 0x01000000ull);
		F::State s2{};
		CHECK(F::init(fIo(o), fr, kFb, kQhd, &s2) == F::kErrAddr && o.wlog.empty(), "init refuses HUBP0 elsewhere");
		CHECK(F::init(fIo(o), fr, kFb + 4, kQhd, &s2) == F::kErrArgs, "unaligned FB base refuses");
		CHECK(F::init(fIo(sim), fr, kFb, F::kStride + 1, &s2) == F::kErrSize, "oversized surface refuses");
	}
	// vbl-info decode
	{
		rdna3_vbl_info vi{};
		vi.version = RDNA3_FB_ABI_VERSION;
		vi.size = sizeof vi;
		CHECK(F::vblInfo(io, fr, st, fNow, nullptr, &vi) == F::kOk, "vbl-info ok");
		CHECK(vi.frame_count == 0x234567u && vi.v_pos == 700 && vi.h_pos == 100 && vi.v_total == 1525 &&
		          vi.h_total == 2720 && vi.v_blank_start == 1481 && vi.v_blank_end == 41 && vi.otg_control == 0x10001u &&
		          vi.abs_time == 0x1122334455ull && vi.front == 0 && vi.pending == 0 && vi.flips == 0,
		      "vbl-info fields: frame 0x%x v %u h %u vt %u ht %u vbs %u vbe %u", vi.frame_count, vi.v_pos, vi.h_pos,
		      vi.v_total, vi.h_total, vi.v_blank_start, vi.v_blank_end);
		CHECK(sim.wlog.empty(), "vbl-info writes nothing");
		rdna3_vbl_info bad = vi;
		bad.version = 2;
		CHECK(F::vblInfo(io, fr, st, fNow, nullptr, &bad) == F::kErrArgs, "version mismatch refuses");
		bad = vi;
		bad.size = 8;
		CHECK(F::vblInfo(io, fr, st, fNow, nullptr, &bad) == F::kErrArgs, "size mismatch refuses");
		sim.v[fr.otgCtl] = 0;
		CHECK(F::vblInfo(io, fr, st, fNow, nullptr, &vi) == F::kErrNotLive, "OTG0 off -> not live");
		sim.v[fr.otgCtl] = 0x10001u;
	}
	// refusals: 0 writes each
	{
		rdna3_flip_req q = req(RDNA3_FLIP_TO, 2);
		CHECK(F::request(io, fr, &st, &q) == F::kErrArgs && sim.wlog.empty(), "index 2 refused, 0 writes");
		q = req(RDNA3_FLIP_TO, 0xffffffffu);
		CHECK(F::request(io, fr, &st, &q) == F::kErrArgs && sim.wlog.empty(), "index -1 refused, 0 writes");
		q = req(7, 1);
		CHECK(F::request(io, fr, &st, &q) == F::kErrArgs && sim.wlog.empty(), "unknown action refused");
		q = req(RDNA3_FLIP_TO, 1);
		q.version = 0;
		CHECK(F::request(io, fr, &st, &q) == F::kErrArgs && sim.wlog.empty(), "version 0 refused");
		q = req(RDNA3_FLIP_TO, 1);
		q.size = sizeof q - 8;
		CHECK(F::request(io, fr, &st, &q) == F::kErrArgs && sim.wlog.empty(), "short struct refused");
		q = req(RDNA3_FLIP_TO, 1);
		sim.v[fr.otgCtl] = 0x10000u;
		CHECK(F::request(io, fr, &st, &q) == F::kErrNotLive && sim.wlog.empty(), "OTG0 off refused");
		sim.v[fr.otgCtl] = 0x10001u;
		F::State big = st;
		big.surfBytes = F::kStride * 2;
		CHECK(F::request(io, fr, &big, &q) == F::kErrSize && sim.wlog.empty(), "oversized refused");
		CHECK(st.refused == 6, "refused counted: %llu", (unsigned long long)st.refused);
		q = req(RDNA3_FLIP_QUERY, 0);
		CHECK(F::request(io, fr, &st, &q) == F::kOk && sim.wlog.empty() && q.pending == 0 && q.front == 0 &&
		          q.request_mc == kA && q.inuse_mc == kA && q.buf_mc[0] == kA && q.buf_mc[1] == kB &&
		          q.flip_control == 0x04100000u,
		      "query: 0 writes, A latched");
	}
	// A -> B: Stage E's FLIP_CONTROL already vsync / unlocked -> exactly HIGH then LOW (Linux order)
	{
		rdna3_flip_req q = req(RDNA3_FLIP_TO, 1);
		CHECK(F::request(io, fr, &st, &q) == F::kOk && q.writes == 2 && q.pending == 1 && q.front == 1, "flip to B");
		CHECK(sim.wlog.size() == 2 && sim.wlog[0].first == fr.addrHi && sim.wlog[0].second == 0x80u &&
		          sim.wlog[1].first == fr.addrLo && sim.wlog[1].second == 0x3E000000u,
		      "ADDRESS_HIGH then ADDRESS");
		CHECK(sim.armed && sim.latched == kA, "armed, not yet latched");
		const size_t w0 = sim.wlog.size();
		rdna3_flip_req q2 = req(RDNA3_FLIP_TO, 0);
		CHECK(F::request(io, fr, &st, &q2) == F::kErrBusy && sim.wlog.size() == w0 && st.busy == 1,
		      "a second flip before the latch is refused, 0 writes");
		rdna3_flip_req qq = req(RDNA3_FLIP_QUERY, 0);
		CHECK(F::request(io, fr, &st, &qq) == F::kOk && qq.pending == 1 && (qq.flip_control & F::kFlipPending),
		      "query sees the pending flip");
		sim.vupdate();
		CHECK(F::request(io, fr, &st, &qq) == F::kOk && qq.pending == 0 && qq.inuse_mc == kB, "latched at VUPDATE");
	}
	// B -> A
	{
		sim.wlog.clear();
		rdna3_flip_req q = req(RDNA3_FLIP_TO, 0);
		CHECK(F::request(io, fr, &st, &q) == F::kOk && q.writes == 2 && sim.wlog.size() == 2 &&
		          sim.wlog[1].second == 0x3D000000u,
		      "flip back to A");
		sim.vupdate();
		CHECK(!F::pending(io, fr, st, nullptr, nullptr) && st.flips == 2 && st.front == 0, "A latched, 2 flips");
	}
	// FLIP_TYPE immediate or UPDATE_LOCK left set by someone: cleared first (3 writes), VMID bits kept on HIGH
	{
		sim.wlog.clear();
		sim.v[fr.flipCtl] = 0x04100003u;
		sim.v[fr.addrHi] = 0x00000080u | 0x00ff0000u;
		rdna3_flip_req q = req(RDNA3_FLIP_TO, 1);
		CHECK(F::request(io, fr, &st, &q) == F::kOk && q.writes == 3 && sim.wlog[0].first == fr.flipCtl &&
		          sim.wlog[0].second == 0x04100000u && sim.wlog[1].second == 0x00ff0080u,
		      "FLIP_TYPE / lock cleared, HIGH rmw keeps the upper bits");
		sim.vupdate();
	}
	// someone else moved HUBP0: refused, 0 writes; home refuses too
	{
		FSim o(t);
		F::State s2{};
		CHECK(F::init(fIo(o), fr, kFb, kQhd, &s2) == F::kOk, "init");
		o.v[fr.addrLo] = 0x00100000u;
		rdna3_flip_req q = req(RDNA3_FLIP_TO, 1);
		CHECK(F::request(fIo(o), fr, &s2, &q) == F::kErrAddr && o.wlog.empty(), "foreign address refused");
		bool l = false;
		CHECK(F::home(fIo(o), fr, &s2, 1000, &l) == F::kErrAddr && o.wlog.empty(), "home leaves a foreign address alone");
	}
	// home: already on A -> 0 writes
	{
		sim.wlog.clear();
		rdna3_flip_req q = req(RDNA3_FLIP_TO, 0);
		CHECK(F::request(io, fr, &st, &q) == F::kOk, "to A");
		sim.vupdate();
		sim.wlog.clear();
		bool l = false;
		CHECK(F::home(io, fr, &st, 25000, &l) == F::kOk && l && sim.wlog.empty(), "home on A: 0 writes");
	}
	// home from B: vsync flip, latches within the wait
	{
		rdna3_flip_req q = req(RDNA3_FLIP_TO, 1);
		CHECK(F::request(io, fr, &st, &q) == F::kOk, "to B");
		sim.vupdate();
		sim.wlog.clear();
		sim.us = 0;
		sim.latchAfterUs = 8000;
		bool l = false;
		CHECK(F::home(io, fr, &st, 25000, &l) == F::kOk && l && st.front == 0 && sim.latched == kA &&
		          sim.wlog.size() == 2 && sim.wlog[1].second == 0x3D000000u,
		      "home from B latched at VUPDATE");
		sim.latchAfterUs = 0;
	}
	// home with B armed but VUPDATE never comes: immediate flip to A, FLIP_TYPE back to vsync
	{
		rdna3_flip_req q = req(RDNA3_FLIP_TO, 1);
		CHECK(F::request(io, fr, &st, &q) == F::kOk, "to B (never latches)");
		sim.neverLatch = true;
		sim.wlog.clear();
		bool l = true;
		CHECK(F::home(io, fr, &st, 25000, &l) == F::kOk && !l && sim.latched == kA && st.front == 0 &&
		          !(sim.v[fr.flipCtl] & F::kFlipType),
		      "home: immediate fallback, FLIP_TYPE vsync again");
		bool sawImmediate = false;
		for (auto &w : sim.wlog)
			if (w.first == fr.flipCtl && (w.second & F::kFlipType)) sawImmediate = true;
		CHECK(sawImmediate, "the immediate flip was used");
		for (auto &w : sim.wlog)
			CHECK(w.first == fr.flipCtl || w.first == fr.addrHi || w.first == fr.addrLo, "only flip registers written");
		sim.neverLatch = false;
	}
	CHECK(std::string(F::statusName(F::kErrAddr)) == "HUBP0 scans neither A nor B", "status names");
}
