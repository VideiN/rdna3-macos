// SPDX-License-Identifier: MIT
// test_dcn: task 029 (D2) — amd/dcn32_dpwatch (DP stream / HPD watchdog + gated recovery) against a DIG / DP / HPD
// simulator, on synthetic 500 ms timelines. Included by tools/test_dcn.cpp (CHECK).
#include "amd/dcn32_dpwatch.hpp"

namespace dpwtest {
namespace W = rdna3::dpwatch;
struct WSim {
	W::Regs r{};
	std::map<uint32_t, uint32_t> v;
	bool heals = true;          // STATUS follows ENABLE 1 (false: the stream stays dark after the re-enable)
	bool statusOff = true;      // STATUS follows ENABLE 0
	unsigned reads = 0, writes = 0, forbiddenTouches = 0, strayWrites = 0;
	uint64_t delayUs = 0;
	std::vector<std::pair<uint32_t, uint32_t>> wlog;   // (dword, value) of every write
	explicit WSim(unsigned dig = 4, unsigned hpd = 4) : r(W::goldenRegs(dig, hpd))
	{
		live();
	}
	void live()   // a trained, lit DP stream (what Stage E leaves): HPD sense, BE on, trained, ENABLE 1 + STATUS 1
	{
		v[r.hpd] = W::kHpdSense | 0x10u;   // + SENSE_DELAYED
		v[r.fe] = W::kSymclkFeOn | 0x1u;
		v[r.fifo] = 0x00000001u;            // DIG_FIFO_ENABLE
		v[r.beCntl] = 0x00010000u;
		v[r.beEn] = W::kBeEnable;
		v[r.link] = W::kLinkTrained;
		v[r.vid] = W::kVidEnable | W::kVidStatus | 0x200u;
		v[r.steer] = 0x00000000u;
	}
	void hpd(bool on) { v[r.hpd] = on ? (W::kHpdSense | 0x10u) : 0u; }
	void status(bool on) { v[r.vid] = on ? (v[r.vid] | W::kVidStatus) : (v[r.vid] & ~W::kVidStatus); }
};
uint32_t rd(void *c, uint32_t dw)
{
	WSim *s = static_cast<WSim *>(c);
	s->reads++;
	if (W::forbidden(dw)) s->forbiddenTouches++;
	auto it = s->v.find(dw);
	return it == s->v.end() ? 0xdeadbeefu : it->second;
}
void wr(void *c, uint32_t dw, uint32_t val)
{
	WSim *s = static_cast<WSim *>(c);
	s->writes++;
	s->wlog.push_back({dw, val});
	if (W::forbidden(dw)) s->forbiddenTouches++;
	if (dw == s->r.vid) {
		const bool en = val & W::kVidEnable;
		uint32_t nv = val & ~W::kVidStatus;
		if (en && s->heals) nv |= W::kVidStatus;
		if (!en && !s->statusOff) nv |= (s->v[dw] & W::kVidStatus);
		s->v[dw] = nv;
	} else if (dw == s->r.fifo) {
		s->v[dw] = (val & W::kFifoReset) ? (val | W::kFifoResetDone) : (val & ~W::kFifoResetDone);
	} else if (dw == s->r.steer) {
		s->v[dw] = val;
	} else {
		s->strayWrites++;
	}
}
void dl(void *c, uint32_t us) { static_cast<WSim *>(c)->delayUs += us; }
W::Io io(WSim &s) { return W::Io{&s, rd, wr, dl}; }
// one 500 ms poll as the kext runs it: sample, step, and the recovery when step asks for it
int poll(WSim &s, W::Watch &w, uint64_t now, W::FixReport *f = nullptr)
{
	W::Raw x{};
	W::sample(io(s), w, &x);
	if (!W::step(w, x, now))
		return -1;
	W::FixReport tmp{};
	return W::recoverStream(io(s), w, now, f ? f : &tmp);
}
}  // namespace dpwtest

static void testDcnWatch()
{
	using namespace dpwtest;
	// ---- registers: our dcn32_regs.inc entries, the golden dwords, the semaphores ----
	{
		for (unsigned d = 0; d < W::kNumDig; d++)
			for (unsigned h = 0; h < W::kNumHpd; h++) {
				dcn32::Reg e[W::kRegCount];
				CHECK(W::instEnums(d, h, e), "enums %u/%u", d, h);
				const W::Regs g = W::goldenRegs(d, h);
				const uint32_t *gw = &g.hpd;
				for (unsigned i = 0; i < W::kRegCount; i++) {
					CHECK(dcn32::goldenDw(e[i]) == gw[i], "dig %u hpd %u field %u: %s 0x%x vs 0x%x", d, h, i,
					      dcn32::kRegs[e[i]].name, dcn32::goldenDw(e[i]), gw[i]);
					CHECK(dcn32::kRegs[e[i]].seg == 2 && !W::forbidden(gw[i]), "seg / forbidden");
				}
				// regsFrom: from a resolved table equal to the golden one; any differing dword -> refused
				static dcn32::Regs R;
				std::memset(&R, 0, sizeof(R));
				for (unsigned k = 0; k < dcn32::kNumRegs; k++) R.dw[k] = dcn32::goldenDw(static_cast<dcn32::Reg>(k));
				R.ok = true;
				W::Regs out{};
				CHECK(W::regsFrom(R, d, h, &out) && std::memcmp(&out, &g, sizeof(g)) == 0, "regsFrom %u/%u", d, h);
				R.dw[e[d % W::kRegCount]] += 1;
				CHECK(!W::regsFrom(R, d, h, &out), "regsFrom tampered");
				R.dw[e[d % W::kRegCount]] = W::kForbiddenLo;
				CHECK(!W::regsFrom(R, d, h, &out), "regsFrom forbidden");
				R.ok = false;
				CHECK(!W::regsFrom(R, d, h, &out), "regsFrom !ok");
			}
		dcn32::Reg e[W::kRegCount];
		CHECK(!W::instEnums(5, 4, e) && !W::instEnums(4, 5, e), "out of range");
		// the G93SC path: DIG4 / HPD4
		const W::Regs g = W::goldenRegs(4, 4);
		CHECK(g.hpd == 0x53F4 && g.fe == 0x594B && g.fifo == 0x5951 && g.beCntl == 0x5971 && g.beEn == 0x5972 &&
		          g.link == 0x59C8 && g.vid == 0x59CC && g.steer == 0x59CD,
		      "DIG4 / HPD4 dwords");
		// the allow-lists: the eight dwords only; never the semaphores; writes: three registers, one bit each
		for (uint32_t dw = 0; dw < 0x20000; dw++) {
			const bool mine = dw == g.hpd || dw == g.fe || dw == g.fifo || dw == g.beCntl || dw == g.beEn ||
			                  dw == g.link || dw == g.vid || dw == g.steer;
			if (W::readAllowed(g, dw) != mine) CHECK(false, "readAllowed 0x%x", dw);
			const uint32_t b = W::writeBits(g, dw);
			const uint32_t want = dw == g.vid ? W::kVidEnable : dw == g.steer ? W::kSteerReset : dw == g.fifo ? W::kFifoReset : 0;
			if (b != want) CHECK(false, "writeBits 0x%x", dw);
		}
		for (uint32_t dw = W::kForbiddenLo; dw <= W::kForbiddenHi; dw++) {
			W::Regs bad{dw, dw, dw, dw, dw, dw, dw, dw};   // even a corrupt Regs pointing at a semaphore
			CHECK(!W::readAllowed(bad, dw) && W::writeBits(bad, dw) == 0, "semaphore 0x%x", dw);
		}
		CHECK(!W::readAllowed(g, 0) && W::writeBits(g, 0) == 0, "dword 0");
	}
	// ---- steady state: 2 minutes of a lit stream: 7 reads per poll, 0 writes, 0 events ----
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true);
		int rec = 0;
		for (uint64_t t = 0; t <= 120000; t += W::kPeriodMs) rec += poll(s, w, 1000 + t) >= 0;
		CHECK(rec == 0 && s.writes == 0 && w.c.writes == 0, "steady writes %u", s.writes);
		CHECK(w.c.samples == 241 && s.reads == 241 * W::kWatchReads, "steady reads %u", s.reads);
		CHECK(!w.c.plugs && !w.c.unplugs && !w.c.stuckEvents && !w.c.fifoErrEvents && !w.c.recoverAttempts, "events");
		CHECK(!w.c.refusedReads && !s.forbiddenTouches, "refused / forbidden");
		// the steady watch never reads DP_STEER_FIFO
		CHECK(s.v.count(s.r.steer) && W::kWatchReads == 7, "steer");
	}
	// ---- a brief HPD glitch (< 1 s): ignored ----
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true);
		uint64_t t = 1000;
		for (int i = 0; i < 10; i++, t += 500) poll(s, w, t);
		s.hpd(false);
		poll(s, w, t); t += 500;
		poll(s, w, t); t += 500;   // low for two polls = 500 ms < 1 s
		s.hpd(true);
		for (int i = 0; i < 20; i++, t += 500) poll(s, w, t);
		CHECK(!w.c.plugs && !w.c.unplugs && !w.c.stuckEvents && !s.writes, "glitch: %u/%u/%u", w.c.plugs, w.c.unplugs,
		      w.c.stuckEvents);
		// a glitch with STATUS dropping for the same 500 ms: no STUCK either (not >= 500 ms with HPD up)
		s.hpd(false); s.status(false);
		poll(s, w, t); t += 500;
		s.hpd(true); s.status(true);
		for (int i = 0; i < 10; i++, t += 500) poll(s, w, t);
		CHECK(!w.c.stuckEvents && !s.writes && !w.c.unplugs, "glitch + status");
	}
	// ---- a genuine unplug / replug, the stream comes back healthy: 1 unplug, 1 plug, 0 STUCK, 0 writes ----
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true);
		uint64_t t = 1000;
		for (int i = 0; i < 10; i++, t += 500) poll(s, w, t);
		s.hpd(false); s.status(false);   // the sink goes; the stream loses STATUS while unplugged
		for (int i = 0; i < 8; i++, t += 500) poll(s, w, t);   // 4 s away
		s.hpd(true); s.status(true);
		for (int i = 0; i < 20; i++, t += 500) poll(s, w, t);
		CHECK(w.c.unplugs == 1 && w.c.plugs == 1 && !w.c.stuckEvents && !s.writes && !w.c.recoverAttempts,
		      "replug: %u/%u/%u/%u", w.c.unplugs, w.c.plugs, w.c.stuckEvents, s.writes);
	}
	// ---- STUCK: HPD up >= 1 s, ENABLE 1 + STATUS 0 >= 500 ms -> the exact sequence, STATUS back, recover_ok 1 ----
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true);
		uint64_t t = 1000;
		for (int i = 0; i < 10; i++, t += 500) poll(s, w, t);
		s.status(false);   // ENABLE stays 1
		const uint32_t vid0 = s.v[s.r.vid], fifo0 = s.v[s.r.fifo], steer0 = s.v[s.r.steer];
		W::FixReport f{};
		CHECK(poll(s, w, t, &f) == -1, "first STATUS-0 poll: not yet");   // low since now
		t += 500;
		CHECK(poll(s, w, t, &f) == W::kFixOk, "STUCK -> recovered (%s)", f.why ? f.why : "-");
		CHECK(w.c.stuckEvents == 1 && w.c.recoverAttempts == 1 && w.c.recoverOk == 1 && !w.c.recoverFailed, "counters");
		CHECK(s.wlog.size() == 6 && f.writes == 6 && w.c.writes == 6, "six writes (%zu)", s.wlog.size());
		if (s.wlog.size() == 6) {
			CHECK(s.wlog[0] == std::make_pair(s.r.vid, vid0 & ~W::kVidEnable), "1: ENABLE 0 (0x%x)", s.wlog[0].second);
			CHECK(s.wlog[1] == std::make_pair(s.r.steer, steer0 | W::kSteerReset), "2: STEER_FIFO_RESET 1");
			CHECK(s.wlog[2] == std::make_pair(s.r.steer, steer0), "3: STEER_FIFO_RESET 0");
			CHECK(s.wlog[3].first == s.r.fifo && s.wlog[3].second == (fifo0 | W::kFifoReset), "4: DIG_FIFO_RESET 1 (0x%x)",
			      s.wlog[3].second);
			CHECK(s.wlog[4].first == s.r.fifo && (s.wlog[4].second & W::kFifoReset) == 0 &&
			          (s.wlog[4].second & 1u),
			      "5: DIG_FIFO_RESET 0, FIFO_ENABLE kept (0x%x)", s.wlog[4].second);
			CHECK(s.wlog[5].first == s.r.vid && (s.wlog[5].second & W::kVidEnable) && (s.wlog[5].second & 0x200u),
			      "6: ENABLE 1, other bits kept (0x%x)", s.wlog[5].second);
		}
		CHECK(s.v[s.r.vid] & W::kVidStatus, "STATUS 1 after");
		CHECK(!s.strayWrites && !s.forbiddenTouches && !w.c.refusedWrites && !w.c.refusedReads, "no stray");
		CHECK(!f.warnFeOff && !f.warnDone, "no warnings");
		// afterwards: steady again, no further writes
		const size_t n = s.wlog.size();
		for (int i = 0; i < 40; i++) { t += 500; poll(s, w, t); }
		CHECK(s.wlog.size() == n && w.c.stuckEvents == 1, "quiet after the fix");
	}
	// ---- STUCK right after a replug (the Vermilion dark-AOC case): armed only once HPD held 1 s ----
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true);
		uint64_t t = 1000;
		for (int i = 0; i < 4; i++, t += 500) poll(s, w, t);
		s.hpd(false); s.status(false);
		for (int i = 0; i < 6; i++, t += 500) poll(s, w, t);
		s.hpd(true);   // STATUS stays 0
		int first = -1;
		uint64_t tPlug = t, tFix = 0;
		for (int i = 0; i < 10; i++, t += 500)
			if (poll(s, w, t) == W::kFixOk && first < 0) { first = i; tFix = t; }
		CHECK(first >= 0 && tFix - tPlug >= W::kArmMs && w.c.plugs == 1 && w.c.recoverOk == 1, "replug STUCK fixed at +%llu ms",
		      (unsigned long long)(tFix - tPlug));
	}
	// ---- rate limit: a stream that never comes back: >= 10 s apart, at most 3 per 60 s ----
	{
		WSim s;
		s.heals = false;
		W::Watch w;
		W::init(&w, s.r, true);
		uint64_t t = 1000;
		for (int i = 0; i < 4; i++, t += 500) poll(s, w, t);
		s.status(false);
		std::vector<uint64_t> at;
		const uint64_t t0 = t;
		for (; t <= t0 + 181000; t += 500) {
			W::FixReport f{};
			const int r = poll(s, w, t, &f);
			if (r == W::kFixFailed) at.push_back(t - t0);
			CHECK(r != W::kFixOk, "never ok");
		}
		CHECK(!at.empty(), "attempts");
		for (size_t i = 1; i < at.size(); i++) CHECK(at[i] - at[i - 1] >= W::kCooldownMs, "cooldown %zu", i);
		for (size_t i = 3; i < at.size(); i++) CHECK(at[i] - at[i - 3] >= W::kWindowMs, "window %zu", i);
		// the schedule: +0.5 s, +10.5, +20.5, then the window: +60.5, +70.5, +80.5, +120.5, +130.5, +140.5, +180.5
		const uint64_t want[] = {500, 10500, 20500, 60500, 70500, 80500, 120500, 130500, 140500, 180500};
		CHECK(at.size() == 10, "attempts %zu", at.size());
		for (size_t i = 0; i < at.size() && i < 10; i++) CHECK(at[i] == want[i], "attempt %zu at %llu", i, (unsigned long long)at[i]);
		CHECK(w.c.recoverAttempts == 10 && w.c.recoverFailed == 10 && !w.c.recoverOk && w.c.recoverDeferred > 0, "fail counters");
		CHECK(w.c.stuckEvents == 1, "one STUCK episode (%u)", w.c.stuckEvents);
		CHECK(s.writes == 60 && !s.forbiddenTouches, "6 writes per attempt (%u)", s.writes);
		// rateOk directly
		W::Watch r;
		W::init(&r, s.r, true);
		CHECK(W::rateOk(r, 0), "fresh");
		r.recN = 1; r.lastRecoverMs = 1000; r.recAt[0] = 1000;
		CHECK(!W::rateOk(r, 10999) && W::rateOk(r, 11000), "cooldown edge");
		r.recN = 3; r.recAt[0] = 1000; r.recAt[1] = 11000; r.recAt[2] = 21000; r.lastRecoverMs = 21000;
		CHECK(!W::rateOk(r, 60999) && W::rateOk(r, 61000), "window edge");
	}
	// ---- observe only (-rdna3-nodpwatch keeps the watch off entirely; recoverOn false = counters, never a write) ----
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, false);
		uint64_t t = 1000;
		for (int i = 0; i < 4; i++, t += 500) poll(s, w, t);
		s.status(false);
		for (int i = 0; i < 40; i++, t += 500) CHECK(poll(s, w, t) == -1, "no recovery");
		CHECK(w.c.stuckEvents == 1 && !s.writes && !w.c.recoverAttempts && !w.c.recoverDeferred, "observe only");
		W::FixReport f{};
		CHECK(W::recoverStream(io(s), w, t, &f) == W::kFixRefused && !s.writes, "refused when off");
	}
	// ---- recoverStream re-checks first: not STUCK any more -> refused, zero writes, no attempt counted ----
	{
		struct Case { const char *name; void (*mut)(WSim &); };
		const Case cases[] = {
		    {"status 1", [](WSim &s) { s.status(true); }},
		    {"hpd low", [](WSim &s) { s.hpd(false); }},
		    {"be off", [](WSim &s) { s.v[s.r.beEn] = 0; }},
		    {"untrained", [](WSim &s) { s.v[s.r.link] = 0; }},
		    {"enable 0", [](WSim &s) { s.v[s.r.vid] &= ~W::kVidEnable; }},
		    {"fifo in reset", [](WSim &s) { s.v[s.r.fifo] |= W::kFifoReset; }},
		};
		for (const Case &c : cases) {
			WSim s;
			s.status(false);
			c.mut(s);
			W::Watch w;
			W::init(&w, s.r, true);
			W::FixReport f{};
			CHECK(W::recoverStream(io(s), w, 50000, &f) == W::kFixRefused && !s.writes && !w.c.recoverAttempts && w.recN == 0,
			      "refused: %s", c.name);
		}
	}
	// ---- fifo-err: stream up with DIG_FIFO_ERROR >= 500 ms: one event, observation only ----
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true);
		uint64_t t = 1000;
		for (int i = 0; i < 4; i++, t += 500) poll(s, w, t);
		s.v[s.r.fifo] |= 0x10000000u;
		for (int i = 0; i < 10; i++, t += 500) poll(s, w, t);
		s.v[s.r.fifo] &= ~W::kFifoError;
		for (int i = 0; i < 4; i++, t += 500) poll(s, w, t);
		s.v[s.r.fifo] |= 0x20000000u;
		poll(s, w, t); t += 500;   // one poll only: < 500 ms
		s.v[s.r.fifo] &= ~W::kFifoError;
		for (int i = 0; i < 4; i++, t += 500) poll(s, w, t);
		CHECK(w.c.fifoErrEvents == 1 && !s.writes && !w.c.stuckEvents, "fifo-err %u", w.c.fifoErrEvents);
	}
	// ---- forbidden-register negative: a watch built on semaphore dwords reads and writes nothing ----
	{
		WSim s;
		W::Watch w;
		W::Regs bad{};
		uint32_t *b = &bad.hpd;
		for (unsigned i = 0; i < W::kRegCount; i++) b[i] = W::kForbiddenLo + i;
		W::init(&w, bad, true);
		W::Raw x{};
		W::sample(io(s), w, &x);
		CHECK(s.reads == 0 && w.c.refusedReads == W::kWatchReads, "no semaphore read (%u)", s.reads);
		W::FixReport f{};
		W::recoverStream(io(s), w, 50000, &f);
		CHECK(s.reads == 0 && s.writes == 0 && !s.forbiddenTouches, "no semaphore access");
		// and a semaphore can never become an allowed read or write through any golden instance
		for (unsigned d = 0; d < W::kNumDig; d++)
			for (unsigned h = 0; h < W::kNumHpd; h++)
				for (uint32_t dw = W::kForbiddenLo; dw <= W::kForbiddenHi; dw++)
					CHECK(!W::readAllowed(W::goldenRegs(d, h), dw) && !W::writeBits(W::goldenRegs(d, h), dw), "golden %u/%u", d, h);
	}
}

// ---- task 057: the re-train decision (re-plug, the sink's IRQ, the periodic lock check, rate limit, give-up) ----------
namespace dpwtest {
// one 500 ms tick as the kext runs it with the re-train on: sample, step, pick
W::Act tick(WSim &s, W::Watch &w, uint64_t now)
{
	W::Raw x{};
	W::sample(io(s), w, &x);
	W::step(w, x, now);
	return W::pick(w, now);
}
const uint8_t kLocked4[3] = {0x77, 0x77, 0x81}, kLost4[3] = {0x00, 0x00, 0x80};
}  // namespace dpwtest

static void testDcnRelinkWatch()
{
	using namespace dpwtest;
	std::printf("dp re-train decision (task 057)\n");
	// sinkLocked
	{
		const uint8_t one[3] = {0x77, 0x73, 0x81}, noAlign[3] = {0x77, 0x77, 0x80}, two[3] = {0x77, 0x00, 0x01};
		CHECK(W::sinkLocked(kLocked4, 4) && !W::sinkLocked(one, 4) && !W::sinkLocked(noAlign, 4) &&
		          W::sinkLocked(two, 2) && !W::sinkLocked(two, 4) && !W::sinkLocked(kLocked4, 3) &&
		          !W::sinkLocked(kLost4, 4),
		      "sinkLocked: every lane CR / EQ / symbol lock + interlane align");
	}
	// a monitor power cycle: unplug, plug, the re-train 1 s after the debounced plug, then the periodic check
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true, true);
		uint64_t t = 1000;
		bool early = false;
		for (int i = 0; i < 10; i++, t += 500)
			early |= tick(s, w, t) != W::kActNone;
		CHECK(!early, "nothing in the first 5 s of a lit stream");
		s.hpd(false);
		bool any = false;
		for (int i = 0; i < 20; i++, t += 500)
			any |= tick(s, w, t) != W::kActNone;
		CHECK(w.c.unplugs == 1 && !any && !w.relinkWant, "unplugged: counted, nothing asked while HPD is low");
		s.hpd(true);
		const uint64_t up = t;
		uint64_t edge = 0, at = 0;
		for (int i = 0; i < 10 && !at; i++, t += 500) {
			const W::Act a = tick(s, w, t);
			if (!edge && w.c.plugs == 1)
				edge = t;
			if (a == W::kActRelink)
				at = t;
		}
		CHECK(w.c.plugs == 1 && edge == up + W::kHpdDebounceMs && at == edge + W::kRelinkSettleMs &&
		          w.relinkCause == W::kCausePlug,
		      "plug at +%llu ms after HPD rose, re-train at +%llu ms (want 1000 / 2000)",
		      (unsigned long long)(edge - up), (unsigned long long)(at - up));
		CHECK(tick(s, w, t) == W::kActRelink, "asked again until it is done");
		W::relinkDone(w, t, W::kRelinkOk);
		CHECK(w.c.relinkAttempts == 1 && w.c.relinkOk == 1 && !w.relinkWant, "done: ok");
		const uint64_t done = t;
		t += 500;
		uint64_t chk = 0;
		for (int i = 0; i < 30 && !chk; i++, t += 500)
			if (tick(s, w, t) == W::kActCheck)
				chk = t;
		CHECK(chk >= done + W::kLockCheckMs && chk < done + W::kLockCheckMs + 1000, "the lock check 10 s later (+%llu)",
		      (unsigned long long)(chk - done));
		W::checkDone(w, chk, true, kLocked4, 4);
		CHECK(!w.checkWant && !w.relinkWant && w.c.lockChecks == 1 && w.c.lockLost == 0, "locked: nothing");
		CHECK(!s.writes, "the decision itself writes nothing (%u)", s.writes);
	}
	// a 500 ms HPD glitch is no plug: nothing asked
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true, true);
		uint64_t t = 1000;
		for (int i = 0; i < 4; i++, t += 500) tick(s, w, t);
		s.hpd(false);
		tick(s, w, t); t += 500;
		s.hpd(true);
		bool any = false;
		for (int i = 0; i < 8; i++, t += 500)
			any |= tick(s, w, t) == W::kActRelink;
		CHECK(!any && !w.c.plugs && !w.c.unplugs, "glitch ignored");
	}
	// the sink's IRQ (short pulse): a lock check now; a lost lock read twice 1 s apart -> a re-train (cause: lock)
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true, true);
		uint64_t t = 1000;
		for (int i = 0; i < 4; i++, t += 500) tick(s, w, t);
		s.v[s.r.hpd] |= W::kHpdRxInt;
		CHECK(tick(s, w, t) == W::kActCheck && w.c.rxInts == 1, "RX_INT edge -> lock check");
		W::checkDone(w, t, true, kLost4, 4);
		CHECK(w.c.lockLost == 1 && !w.relinkWant && w.checkWant, "first lost read: confirm first");
		t += 500;
		CHECK(tick(s, w, t) == W::kActNone, "not before 1 s");
		t += 500;
		CHECK(tick(s, w, t) == W::kActCheck, "the confirming read at +1 s");
		W::checkDone(w, t, true, kLost4, 4);
		CHECK(w.relinkWant && w.relinkCause == W::kCauseLock, "lost twice -> re-train");
		t += 500;
		CHECK(tick(s, w, t) == W::kActRelink, "re-train asked");
		W::relinkDone(w, t, W::kRelinkOk);
		for (int i = 0; i < 4; i++, t += 500) tick(s, w, t);
		CHECK(w.c.rxInts == 1, "the sticky bit counts once (%u)", w.c.rxInts);
		// a lost read followed by a locked one: nothing
		WSim s2;
		W::Watch w2;
		W::init(&w2, s2.r, true, true);
		t = 1000;
		for (int i = 0; i < 4; i++, t += 500) tick(s2, w2, t);
		s2.v[s2.r.hpd] |= W::kHpdRxInt;
		tick(s2, w2, t);
		W::checkDone(w2, t, true, kLost4, 4);
		t += 1000;
		CHECK(tick(s2, w2, t) == W::kActCheck, "confirm");
		W::checkDone(w2, t, true, kLocked4, 4);
		CHECK(!w2.relinkWant && !w2.checkWant && w2.lostSeen == 0, "a transient loss: nothing");
		// an RX_INT already set when the watch starts is not an edge
		WSim s3;
		s3.v[s3.r.hpd] |= W::kHpdRxInt;
		W::Watch w3;
		W::init(&w3, s3.r, true, true);
		t = 1000;
		bool chk = false;
		for (int i = 0; i < 8; i++, t += 500) chk |= tick(s3, w3, t) == W::kActCheck;
		CHECK(!chk && !w3.c.rxInts, "a sticky RX_INT from before is not counted");
	}
	// AUX errors on the check: counted, nothing asked
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true, true);
		uint64_t t = 1000;
		W::Act a = W::kActNone;
		for (int i = 0; i < 30 && a != W::kActCheck; i++, t += 500) a = tick(s, w, t);
		CHECK(a == W::kActCheck, "periodic check");
		W::checkDone(w, t, false, kLost4, 4);
		CHECK(w.c.auxErrors == 1 && !w.relinkWant && !w.checkWant, "AUX error: nothing asked");
	}
	// failures: retried 10 s apart; three in a row stop the re-trains (and lock-lost ones) until the next plug
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true, true);
		uint64_t t = 1000;
		for (int i = 0; i < 4; i++, t += 500) tick(s, w, t);
		s.hpd(false);
		for (int i = 0; i < 4; i++, t += 500) tick(s, w, t);
		s.hpd(true);
		std::vector<uint64_t> at;
		for (int i = 0; i < 200 && at.size() < 5; i++, t += 500)
			if (tick(s, w, t) == W::kActRelink) {
				at.push_back(t);
				W::relinkDone(w, t, W::kRelinkFailed);
			}
		CHECK(at.size() == 3 && at[1] - at[0] == W::kCooldownMs && at[2] - at[1] == W::kCooldownMs && w.gaveUp &&
		          w.c.relinkGaveUp == 1 && w.c.relinkFailed == 3,
		      "3 tries 10 s apart, then none (%zu)", at.size());
		// lost-lock checks still run but ask nothing
		W::checkDone(w, t, true, kLost4, 4);
		W::checkDone(w, t + 1000, true, kLost4, 4);
		CHECK(!w.relinkWant && w.c.lockLost == 2, "gave up: a lost lock asks nothing");
		// the next plug starts again
		s.hpd(false);
		for (int i = 0; i < 4; i++, t += 500) tick(s, w, t);
		s.hpd(true);
		bool again = false;
		for (int i = 0; i < 8 && !again; i++, t += 500) again = tick(s, w, t) == W::kActRelink;
		CHECK(again && !w.gaveUp, "a new plug: re-train again");
	}
	// the window: at most 3 attempts per 60 s, a fourth is held back (deferred) until the oldest is 60 s old
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true, true);
		uint64_t t = 1000;
		for (int i = 0; i < 4; i++, t += 500) tick(s, w, t);
		std::vector<uint64_t> at;
		for (int n = 0; n < 4; n++) {
			s.hpd(false);
			for (int i = 0; i < 3; i++, t += 500) tick(s, w, t);
			s.hpd(true);
			bool got = false;
			for (int i = 0; i < 200 && !got; i++, t += 500)
				if (tick(s, w, t) == W::kActRelink) {
					got = true;
					at.push_back(t);
					W::relinkDone(w, t, W::kRelinkOk);
				}
		}
		CHECK(at.size() == 4 && at[3] - at[0] >= W::kWindowMs && w.c.relinkDeferred > 0 && at[1] - at[0] >= W::kCooldownMs,
		      "4th held back to %llu ms after the 1st (deferred %u)", (unsigned long long)(at[3] - at[0]),
		      w.c.relinkDeferred);
	}
	// still locked: not an attempt; unplug cancels a pending one; relinkOn false: never anything
	{
		WSim s;
		W::Watch w;
		W::init(&w, s.r, true, true);
		uint64_t t = 1000;
		for (int i = 0; i < 4; i++, t += 500) tick(s, w, t);
		s.hpd(false);
		for (int i = 0; i < 4; i++, t += 500) tick(s, w, t);
		s.hpd(true);
		W::Act a = W::kActNone;
		for (int i = 0; i < 8 && a != W::kActRelink; i++, t += 500) a = tick(s, w, t);
		W::relinkDone(w, t, W::kRelinkLocked);
		CHECK(w.c.relinkSkipped == 1 && w.c.relinkAttempts == 0 && !w.relinkWant && W::relinkRateOk(w, t),
		      "still locked: skipped, no attempt");
		s.hpd(false);
		for (int i = 0; i < 4; i++, t += 500) tick(s, w, t);
		s.hpd(true);
		for (int i = 0; i < 3; i++, t += 500) tick(s, w, t);   // plug edge, settle not over
		CHECK(w.relinkWant, "pending");
		s.hpd(false);
		bool any = false;
		for (int i = 0; i < 6; i++, t += 500) any |= tick(s, w, t) != W::kActNone;
		CHECK(!any && !w.relinkWant, "unplug before it ran: cancelled");

		WSim s2;
		W::Watch w2;
		W::init(&w2, s2.r, true, false);
		t = 1000;
		for (int i = 0; i < 4; i++, t += 500) tick(s2, w2, t);
		s2.hpd(false);
		for (int i = 0; i < 4; i++, t += 500) tick(s2, w2, t);
		s2.hpd(true);
		s2.v[s2.r.hpd] |= W::kHpdRxInt;
		bool any2 = false;
		for (int i = 0; i < 60; i++, t += 500) any2 |= tick(s2, w2, t) != W::kActNone;
		CHECK(!any2 && w2.c.plugs == 1, "re-train off: plugs counted, nothing asked");
	}
}
