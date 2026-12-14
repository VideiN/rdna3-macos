// SPDX-License-Identifier: MIT
// test_smu: task 027 (answer 027 Q1) — amd/smu13_dal (the hardened DAL mailbox) against a DAL simulator.
// Included by tools/test_smu.cpp (CHECK).

namespace daltest {
namespace D = rdna3::dal;
struct DalSim {
	uint32_t msg = 0, arg = 0, resp = 1;   // PMFW idle: RESP holds the last result (non-zero)
	unsigned writes = 0, stray = 0, msgs = 0;
	bool hang = false;      // never answer
	bool busyPre = false;   // RESP stays 0 from the start (previous message unfinished)
	uint32_t answer = D::kResultOk;
	uint32_t lastMsg = 0, lastArg = 0;
};
uint32_t r(void *c, uint32_t dw)
{
	DalSim *s = static_cast<DalSim *>(c);
	if (dw == D::kRespDw) return s->busyPre ? 0 : s->resp;
	if (dw == D::kArgDw) return s->arg;
	if (dw == D::kMsgDw) return s->msg;
	return 0xdeadbeef;
}
void w(void *c, uint32_t dw, uint32_t v)
{
	DalSim *s = static_cast<DalSim *>(c);
	s->writes++;
	if (dw == D::kRespDw) s->resp = v;
	else if (dw == D::kArgDw) s->arg = v;
	else if (dw == D::kMsgDw) {
		s->msg = v;
		s->msgs++;
		s->lastMsg = v;
		s->lastArg = s->arg;
		if (!s->hang) {
			s->resp = s->answer;
			s->arg = (s->arg & 0xffffu) * 1000u;   // the PMFW answers the frequency set (kHz)
		}
	} else s->stray++;
}
void ud(void *, uint32_t) {}
void md(void *, uint32_t) {}
RegIo io(DalSim &s)
{
	RegIo x{};
	x.ctx = &s;
	x.rreg = r;
	x.wreg = w;
	x.udelay = ud;
	x.mdelay = md;
	return x;
}
}  // namespace daltest

static void test_dal()
{
	using namespace daltest;
	// constants: Linux dalsmc.h / dcn32_clk_mgr_smu_msg.c / smu13_pin.hpp's DAL dwords
	CHECK(D::kMsgSetHardMinByFreq == 0x09 && D::kMsgSetAlwaysWaitDmcubResp == 0x14);
	CHECK(D::kMsgDw == smu13::kDalMsgDw && D::kArgDw == smu13::kDalArgDw && D::kRespDw == smu13::kDalRespDw);
	CHECK(D::kMsgDw == 0x16000u + D::kMsgLocal && D::kArgDw == 0x16000u + D::kArgLocal && D::kRespDw == 0x16000u + D::kRespLocal);
	CHECK(smu13::isDalDword(D::kMsgDw) && smu13::isDalDword(D::kArgDw) && smu13::isDalDword(D::kRespDw));
	// allow-list
	CHECK(D::allowed(0x09, D::hardMinArg(8, 521), false));
	CHECK(D::allowed(0x09, D::hardMinArg(9, 521), false));
	CHECK(D::allowed(0x09, D::hardMinArg(8, 600), false));
	CHECK(D::allowed(0x09, D::hardMinArg(8, 0), true));
	CHECK(D::allowed(0x09, D::hardMinArg(9, 0), true));
	CHECK(!D::allowed(0x09, D::hardMinArg(8, 0), false));     // 0 only on release
	CHECK(!D::allowed(0x09, D::hardMinArg(8, 521), true));    // release carries 0 only
	CHECK(!D::allowed(0x09, D::hardMinArg(8, 601), false));
	CHECK(!D::allowed(0x09, D::hardMinArg(11, 500), false));  // DCFCLK
	CHECK(!D::allowed(0x09, D::hardMinArg(2, 1249), false));  // UCLK
	CHECK(!D::allowed(0x09, D::hardMinArg(10, 716), false));  // DPREFCLK
	unsigned refusedMsgs = 0;
	for (uint32_t m = 0; m < 0x10000; m++)
		for (uint32_t c : {8u, 9u})
			for (bool rel : {false, true})
				if (m != 0x09 && D::allowed(m, D::hardMinArg(c, rel ? 0 : 521), rel))
					refusedMsgs++;
	CHECK(refusedMsgs == 0);   // no other message id passes, whatever the argument
	CHECK(!D::allowed(0x14, 1, false) && !D::allowed(0x14, 0, false) && !D::allowed(0x14, 0, true));
	CHECK(!D::allowed(0x10000 | 0x09, D::hardMinArg(8, 521), false));   // Vermilion's selector form is not a DAL id
	// 0x14 is refused with ZERO writes (and does not latch dead)
	{
		DalSim s;
		D::State st;
		const RegIo x = io(s);
		CHECK(D::send(x, D::kMailbox, D::kMsgSetAlwaysWaitDmcubResp, 1, false, &st) == D::kErrRefused);
		CHECK(D::send(x, D::kMailbox, D::kMsgSetAlwaysWaitDmcubResp, 0, true, &st) == D::kErrRefused);
		CHECK(s.writes == 0 && s.msgs == 0 && st.refused == 2 && !st.dead && st.sent == 0);
	}
	// another mailbox (e.g. the main one) is refused with zero writes
	{
		DalSim s;
		D::State st;
		CHECK(D::send(io(s), D::Mailbox{0x16282, 0x16292, 0x1629A}, 0x09, D::hardMinArg(8, 521), false, &st) == D::kErrArgs);
		CHECK(s.writes == 0);
	}
	// happy path: Linux order RESP = 0, ARG, MSG; answer read from ARG
	{
		DalSim s;
		D::State st;
		uint32_t out = 0;
		CHECK(D::send(io(s), D::kMailbox, 0x09, D::hardMinArg(8, 521), false, &st, &out) == D::kOk);
		CHECK(s.lastMsg == 0x09 && s.lastArg == 0x00080209 && out == 521000 && s.writes == 3 && s.stray == 0);
		CHECK(st.sent == 1 && st.lastResp == D::kResultOk && !st.dead);
		CHECK(D::send(io(s), D::kMailbox, 0x09, D::hardMinArg(9, 0), true, &st) == D::kOk && s.lastArg == 0x00090000);
	}
	// pre-poll: RESP 0 before the message -> nothing written, dead latched, later messages refused
	{
		DalSim s;
		s.busyPre = true;
		D::State st;
		CHECK(D::send(io(s), D::kMailbox, 0x09, D::hardMinArg(8, 521), false, &st) == D::kErrPreTimeout);
		CHECK(s.writes == 0 && st.dead);
		s.busyPre = false;
		CHECK(D::send(io(s), D::kMailbox, 0x09, D::hardMinArg(9, 0), true, &st) == D::kErrDead && s.writes == 0);
	}
	// timeout after the message -> dead latched, the next message refused
	{
		DalSim s;
		s.hang = true;
		D::State st;
		CHECK(D::send(io(s), D::kMailbox, 0x09, D::hardMinArg(8, 521), false, &st) == D::kErrTimeout);
		CHECK(st.dead && s.msgs == 1 && st.maxPollUs >= D::kPollMaxUs);
		s.hang = false;
		s.resp = 1;
		CHECK(D::send(io(s), D::kMailbox, 0x09, D::hardMinArg(9, 521), false, &st) == D::kErrDead && s.msgs == 1);
	}
	// a non-OK result: reported, not dead
	{
		DalSim s;
		s.answer = 0xFD;   // DALSMC_Result_CmdRejectedPrereq
		D::State st;
		CHECK(D::send(io(s), D::kMailbox, 0x09, D::hardMinArg(8, 521), false, &st) == D::kErrResp && !st.dead && st.lastResp == 0xFD);
	}
	// DENTIST grid (Linux dcn10_dentist_get_divider_from_did)
	CHECK(D::didQuarters(0x1e) == 30 && D::didQuarters(0x40) == 64 && D::didQuarters(0x21) == 33 && D::didQuarters(0x22) == 34);
	CHECK(D::didQuarters(0x60) == 128 && D::didQuarters(0x5f) == 126 && D::didQuarters(0x7e) == 248 && D::didQuarters(0x7f) == 512);
	for (uint32_t d = 0x08; d < 0x7e; d++)
		CHECK(D::didFromQuarters(D::didQuarters(d)) == d);
	CHECK(D::clkKhz(D::kVcoKhz, 0x40) == 268750 && D::clkKhz(D::kVcoKhz, 0x1e) == 573333 && D::clkKhz(D::kVcoKhz, 0x21) == 521212);
	CHECK(D::clkKhz(D::kVcoKhz, 0x33) == 337254 && D::clkKhz(D::kVcoKhz, 0x2b) == 400000);   // Vermilion b90 / b108 bounds
	// the q0 DENTIST value: 0x40194040 = DISP / DPP DID 0x40, both CHG_DONE
	CHECK(D::dispDid(0x40194040) == 0x40 && D::dppDid(0x40194040) == 0x40);
	// plans
	D::ClockPlan p{};
	CHECK(D::clockPlan(497750, 268750, 268750, &p) && p.raise && p.targetMhz == 521 && p.maxDid == 0x21 && p.minMhz == 505);
	CHECK(D::clockPlan(241500, 268750, 268750, &p) && !p.raise);    // 1440p60: no DAL message
	CHECK(D::clockPlan(148500, 268750, 268750, &p) && !p.raise);    // 1080p60: no DAL message
	CHECK(D::clockPlan(497750, 573333, 573333, &p) && !p.raise);    // the GOP's 573 MHz would already do
	CHECK(D::clockPlan(497750, 573333, 268750, &p) && p.raise);     // either clock short -> raise
	CHECK(!D::clockPlan(0, 1, 1, &p));
	CHECK(D::clockPlan(497750, 268750, 268750, &p));
	CHECK(D::raiseVerified(p, 0x21192121u, 521, 521));
	CHECK(D::raiseVerified(p, 0x1e191e1eu, 573, 573));               // faster than asked: fine
	CHECK(!D::raiseVerified(p, 0x22192122u, 505, 505));              // DID 0x22 > 0x21
	CHECK(!D::raiseVerified(p, 0x21012121u, 521, 521));              // CHG_DONE bits clear
	CHECK(!D::raiseVerified(p, 0x21192121u, 268, 521));              // metrics did not follow
	CHECK(!D::raiseVerified(p, 0x40194040u, 268, 268));              // nothing moved
	CHECK(D::statusName(D::kErrDead)[0] == 'd' && D::statusName(12345)[0] == '?');
}

// task 029 (H7): the stale hard minimum at boot, and its release at teardown
static void test_dal_stale()
{
	using namespace daltest;
	// the boot-time model the kext runs (dalStaleBoot + dalRaise + dalRelease), against the simulator: returns the
	// number of DAL messages the boot sent; *teardown = the teardown would release
	struct Boot {
		unsigned msgs;
		bool teardown;
		int action;
	};
	auto boot = [](DalSim &s, D::State &st, bool noRel, bool live, uint32_t pclk, uint32_t disp, uint32_t dpp) {
		Boot b{0, false, D::staleDecide(noRel, live, pclk, disp, dpp)};
		const unsigned m0 = s.msgs;
		if (b.action == D::kStaleRelease)
			D::releaseBoth(io(s), D::kMailbox, &st, nullptr, nullptr);
		if (b.action == D::kStaleAdopt)
			b.teardown = true;
		D::ClockPlan p{};
		if (live && D::clockPlan(pclk, disp * 1000u, dpp * 1000u, &p) && p.raise) {
			if (D::send(io(s), D::kMailbox, 0x09, D::hardMinArg(8, p.targetMhz), false, &st) == D::kOk)
				b.teardown = true;
		}
		b.msgs = s.msgs - m0;
		return b;
	};
	CHECK(D::kDpm0Khz == 268000 && D::kStaleMhz == 300);
	CHECK(!D::needsRaise(false, 497750) && !D::needsRaise(true, 0));
	CHECK(!D::needsRaise(true, 148500) && !D::needsRaise(true, 241500));   // 1080p60, 1440p60 (pclk x 1.01 <= 268)
	CHECK(!D::needsRaise(true, 265347) && D::needsRaise(true, 265348));    // the 268 MHz edge: 265347 x 1.01 = 268000.47
	CHECK(D::needsRaise(true, 497750));                                     // 1440p120
	// stale 521 on a 1080p60 boot -> DISPCLK 0 and DPPCLK 0, exactly two messages
	{
		DalSim s;
		D::State st;
		const Boot b = boot(s, st, false, true, 148500, 521, 521);
		CHECK(b.action == D::kStaleRelease && b.msgs == 2 && !b.teardown);
		CHECK(s.lastMsg == 0x09 && s.lastArg == 0x00090000 && st.sent == 2 && s.stray == 0);
	}
	// releaseBoth: the order (DISPCLK first) and its argument
	{
		DalSim s;
		D::State st;
		int a = -1, b = -1;
		CHECK(D::releaseBoth(io(s), D::kMailbox, &st, &a, &b) == D::kOk && a == D::kOk && b == D::kOk);
		CHECK(s.msgs == 2 && s.writes == 6 && s.lastArg == 0x00090000);
		DalSim s2;
		D::State st2;
		D::send(io(s2), D::kMailbox, 0x09, D::hardMinArg(8, 0), true, &st2);
		CHECK(s2.lastArg == 0x00080000);
	}
	// one stale clock is enough (DPPCLK only), and a not-live boot (-rdna3-noscanout / no monitor) releases too
	{
		DalSim s;
		D::State st;
		CHECK(boot(s, st, false, true, 148500, 268, 521).msgs == 2);
		DalSim s2;
		D::State st2;
		const Boot b = boot(s2, st2, false, false, 0, 521, 521);
		CHECK(b.action == D::kStaleRelease && b.msgs == 2);
		DalSim s3;
		D::State st3;
		CHECK(boot(s3, st3, false, true, 241500, 521, 268).msgs == 2);   // 1440p60
	}
	// already 268 MHz (the cold boot) -> zero messages, for every mode
	{
		DalSim s;
		D::State st;
		CHECK(boot(s, st, false, true, 148500, 268, 268).msgs == 0 && s.writes == 0);
		CHECK(boot(s, st, false, false, 0, 268, 268).msgs == 0 && s.writes == 0);
		CHECK(boot(s, st, false, true, 148500, 300, 300).msgs == 0);   // 300 is not stale
		CHECK(D::staleDecide(false, true, 148500, 268, 268) == D::kStaleNone);
	}
	// 1440p120 found at 521 -> no message at boot, but the teardown releases
	{
		DalSim s;
		D::State st;
		const Boot b = boot(s, st, false, true, 497750, 521, 521);
		CHECK(b.action == D::kStaleAdopt && b.msgs == 0 && b.teardown && s.writes == 0);
		CHECK(D::releaseBoth(io(s), D::kMailbox, &st, nullptr, nullptr) == D::kOk && s.msgs == 2 && s.lastArg == 0x00090000);
		// 1440p120 found at 573 (the GOP's clock): adopted too
		DalSim s2;
		D::State st2;
		const Boot b2 = boot(s2, st2, false, true, 497750, 573, 573);
		CHECK(b2.action == D::kStaleAdopt && b2.msgs == 0 && b2.teardown);
		// 1440p120 cold (268): the 027 raise, one message, then the teardown releases
		DalSim s3;
		D::State st3;
		const Boot b3 = boot(s3, st3, false, true, 497750, 268, 268);
		CHECK(b3.action == D::kStaleNone && b3.msgs == 1 && b3.teardown && s3.lastArg == 0x00080209);
		// 1440p120 with one clock stale and one at DPM0: adopted and raised (the raise needs both)
		DalSim s4;
		D::State st4;
		const Boot b4 = boot(s4, st4, false, true, 497750, 521, 268);
		CHECK(b4.action == D::kStaleAdopt && b4.msgs == 1 && b4.teardown);
	}
	// -rdna3-nodalrel -> zero messages from the stale path
	{
		DalSim s;
		D::State st;
		const Boot b = boot(s, st, true, true, 148500, 521, 521);
		CHECK(b.action == D::kStaleOff && b.msgs == 0 && s.writes == 0 && !b.teardown);
		CHECK(boot(s, st, true, false, 0, 521, 521).msgs == 0);
		CHECK(D::staleDecide(true, true, 497750, 521, 521) == D::kStaleOff);
	}
	// dead latch: a hung first release latches dead, the second is refused with zero writes; a dead mailbox at boot
	// sends nothing at all
	{
		DalSim s;
		s.hang = true;
		D::State st;
		int a = 0, b = 0;
		CHECK(D::releaseBoth(io(s), D::kMailbox, &st, &a, &b) == D::kErrTimeout);
		CHECK(a == D::kErrTimeout && b == D::kErrDead && st.dead && s.msgs == 1);
		const unsigned w0 = s.writes;
		CHECK(D::releaseBoth(io(s), D::kMailbox, &st, &a, &b) == D::kErrDead && s.writes == w0 && s.msgs == 1);
		DalSim s2;
		s2.busyPre = true;
		D::State st2;
		CHECK(D::releaseBoth(io(s2), D::kMailbox, &st2, &a, &b) == D::kErrPreTimeout && s2.writes == 0 && b == D::kErrDead);
	}
	// release only ever as message 0x09 with MHz 0 (0x14 and other clocks refused in the release form too)
	CHECK(D::allowed(0x09, D::hardMinArg(8, 0), true) && D::allowed(0x09, D::hardMinArg(9, 0), true));
	CHECK(!D::allowed(0x14, D::hardMinArg(8, 0), true) && !D::allowed(0x09, D::hardMinArg(7, 0), true));
	CHECK(!D::allowed(0x09, D::hardMinArg(8, 268), true));
	// the verify after a release
	CHECK(D::releaseVerified(268, 268) && D::releaseVerified(300, 268) && !D::releaseVerified(521, 268) &&
	      !D::releaseVerified(268, 521));
	CHECK(D::staleName(D::kStaleRelease)[0] == 'r' && D::staleName(D::kStaleAdopt)[0] == 'a' && D::staleName(99)[0] == '?');
}

// task 030 (b15): the extended allow-list, exhaustively, and the WATERMARKS table hand-off
static void test_dal_lowpower()
{
	using namespace daltest;
	const uint64_t wm = 0x0000008000610000ull;   // fbBase 0x80_0000_0000 + 6 MiB + 64 KiB (the kext's slot)
	CHECK(D::kMsgSetDalDramAddrHigh == 0x05 && D::kMsgSetDalDramAddrLow == 0x06 && D::kMsgTransferTableDram2Smu == 0x08 &&
	      D::kMsgSetFclkSwitchAllow == 0x11 && D::kTableWatermarks == 2);
	// every id x a parameter set covering each rule's edges, with and without a WM address, release or not
	const uint32_t params[] = {0u, 1u, 2u, 3u, 0xffffffffu, static_cast<uint32_t>(wm >> 32), static_cast<uint32_t>(wm),
	                           static_cast<uint32_t>(wm) + 4, D::hardMinArg(8, 521), D::hardMinArg(9, 0),
	                           D::hardMinArg(2, 0), D::hardMinArg(3, 1249), 0x10000u, 0x80u};
	unsigned accepted = 0;
	for (uint32_t id = 0; id < 256; id++)
		for (uint32_t p : params)
			for (int hasWm = 0; hasWm < 2; hasWm++)
				for (int rel = 0; rel < 2; rel++) {
					const uint64_t m = hasWm ? wm : 0;
					bool want = false;
					const uint32_t clk = p >> 16, mhz = p & 0xffffu;
					switch (id) {
					case 0x05: want = !rel && m && p == static_cast<uint32_t>(m >> 32); break;
					case 0x06: want = !rel && m && p == static_cast<uint32_t>(m); break;
					case 0x08: want = !rel && p == 2; break;
					case 0x09: want = (clk == 8 || clk == 9) && (rel ? mhz == 0 : (mhz > 0 && mhz <= 600)); break;
					case 0x11: want = !rel && p <= 1; break;
					default: want = false;
					}
					CHECK(D::allowed(id, p, rel, m) == want);
					// send(): refused = zero mailbox writes; accepted = exactly 3
					DalSim s;
					D::State st;
					st.wmMc = m;
					const int rc = D::send(io(s), D::kMailbox, id, p, rel, &st);
					if (want) {
						CHECK(rc == D::kOk && s.writes == 3 && s.lastMsg == id && s.lastArg == p);
						accepted++;
					} else {
						CHECK(rc == D::kErrRefused && s.writes == 0 && st.refused == 1);
					}
				}
	CHECK(accepted > 0);
	// 0x14 never, whatever the parameter / address / release
	for (uint32_t p = 0; p < 0x20000u; p += 0x101u) {
		DalSim s;
		D::State st;
		st.wmMc = wm;
		CHECK(!D::allowed(0x14, p, false, wm) && !D::allowed(0x14, p, true, wm));
		CHECK(D::send(io(s), D::kMailbox, 0x14, p, false, &st) == D::kErrRefused && s.writes == 0);
	}
	// a misaligned / zero address makes 0x05 / 0x06 unsendable
	CHECK(!D::allowed(0x05, 0x80, false, 0x0000008000610004ull) && !D::allowed(0x06, 0x00610004u, false, 0x0000008000610004ull));
	CHECK(!D::allowed(0x05, 0, false, 0) && !D::allowed(0x06, 0, false, 0));
	CHECK(!D::wmAddrOk(0) && !D::wmAddrOk(0x1000ull + 8) && D::wmAddrOk(wm));

	// the table: 28 dwords, rows A..D = 0x000, 0x001, 0x102, 0x203, the rest 0
	uint32_t t[D::kWmTableDwords];
	for (uint32_t &x : t) x = 0xa5a5a5a5u;
	D::buildWmTable(t);
	CHECK(t[0] == 0x00000000u && t[1] == 0x00000001u && t[2] == 0x00000102u && t[3] == 0x00000203u);
	for (uint32_t i = 4; i < D::kWmTableDwords; i++) CHECK(t[i] == 0);
	CHECK(D::kWmTableBytes == 112);

	// sendWmTable: Linux order 0x05 hi, 0x06 lo, 0x08 2; 9 mailbox writes
	{
		DalSim s;
		D::State st;
		st.wmMc = wm;
		int rc[3];
		CHECK(D::sendWmTable(io(s), D::kMailbox, &st, rc) == D::kOk && rc[0] == D::kOk && rc[1] == D::kOk && rc[2] == D::kOk);
		CHECK(s.msgs == 3 && s.writes == 9 && s.lastMsg == 0x08 && s.lastArg == 2 && st.sent == 3);
	}
	// order observed message by message
	{
		struct Rec {
			DalSim s;
			uint32_t m[4], a[4];
			unsigned n = 0;
		} rec;
		RegIo x = io(rec.s);
		x.ctx = &rec;
		x.rreg = [](void *c, uint32_t dw) { return r(&static_cast<Rec *>(c)->s, dw); };
		x.wreg = [](void *c, uint32_t dw, uint32_t v) {
			Rec *q = static_cast<Rec *>(c);
			w(&q->s, dw, v);
			if (dw == D::kMsgDw && q->n < 4) {
				q->m[q->n] = v;
				q->a[q->n] = q->s.lastArg;
				q->n++;
			}
		};
		D::State st;
		st.wmMc = wm;
		CHECK(D::sendWmTable(x, D::kMailbox, &st, nullptr) == D::kOk && rec.n == 3);
		CHECK(rec.m[0] == 0x05 && rec.a[0] == 0x80u && rec.m[1] == 0x06 && rec.a[1] == 0x00610000u && rec.m[2] == 0x08 &&
		      rec.a[2] == 2u);
	}
	// no address: nothing sent; a rejected first message stops the rest; a dead latch refuses all with 0 writes
	{
		DalSim s;
		D::State st;
		int rc[3];
		CHECK(D::sendWmTable(io(s), D::kMailbox, &st, rc) == D::kErrArgs && s.writes == 0);
	}
	{
		DalSim s;
		s.answer = 0xFE;
		D::State st;
		st.wmMc = wm;
		int rc[3];
		CHECK(D::sendWmTable(io(s), D::kMailbox, &st, rc) == D::kErrResp && s.msgs == 1 && rc[1] == D::kErrArgs);
	}
	{
		DalSim s;
		s.hang = true;
		D::State st;
		st.wmMc = wm;
		CHECK(D::sendWmTable(io(s), D::kMailbox, &st, nullptr) == D::kErrTimeout && st.dead && s.msgs == 1);
		DalSim s2;
		CHECK(D::sendWmTable(io(s2), D::kMailbox, &st, nullptr) == D::kErrDead && s2.writes == 0);
		CHECK(D::send(io(s2), D::kMailbox, 0x11, 0, false, &st) == D::kErrDead && s2.writes == 0);
	}
}
