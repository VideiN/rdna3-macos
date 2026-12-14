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
