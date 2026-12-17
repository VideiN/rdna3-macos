// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 029 (D2): DP stream / HPD watchdog + gated stream recovery. See amd/dcn32_dpwatch.hpp.
// After Vermilion PhxDpWatch.h / PhxDpbFix.h (MIT) and Linux v6.8 dcn10_stream_encoder.c enc1_stream_encoder_dp_blank /
// dcn32_dio_stream_encoder.c enc32_stream_encoder_dp_unblank / enc32_reset_fifo (MIT, Copyright Advanced Micro
// Devices, Inc.). See THIRD_PARTY_NOTICES.md.
#include "amd/dcn32_dpwatch.hpp"

namespace rdna3 {
namespace dpwatch {

bool instEnums(unsigned dig, unsigned hpd, dcn32::Reg out[kRegCount])
{
	using namespace dcn32;
	static const Reg kHpd[kNumHpd] = {HPD0_DC_HPD_INT_STATUS, HPD1_DC_HPD_INT_STATUS, HPD2_DC_HPD_INT_STATUS,
	                                  HPD3_DC_HPD_INT_STATUS, HPD4_DC_HPD_INT_STATUS};
	static const Reg kDig[kNumDig][kRegCount - 1] = {
	    {DIG0_DIG_FE_CNTL, DIG0_DIG_FIFO_CTRL0, DIG0_DIG_BE_CNTL, DIG0_DIG_BE_EN_CNTL, DP0_DP_LINK_CNTL,
	     DP0_DP_VID_STREAM_CNTL, DP0_DP_STEER_FIFO},
	    {DIG1_DIG_FE_CNTL, DIG1_DIG_FIFO_CTRL0, DIG1_DIG_BE_CNTL, DIG1_DIG_BE_EN_CNTL, DP1_DP_LINK_CNTL,
	     DP1_DP_VID_STREAM_CNTL, DP1_DP_STEER_FIFO},
	    {DIG2_DIG_FE_CNTL, DIG2_DIG_FIFO_CTRL0, DIG2_DIG_BE_CNTL, DIG2_DIG_BE_EN_CNTL, DP2_DP_LINK_CNTL,
	     DP2_DP_VID_STREAM_CNTL, DP2_DP_STEER_FIFO},
	    {DIG3_DIG_FE_CNTL, DIG3_DIG_FIFO_CTRL0, DIG3_DIG_BE_CNTL, DIG3_DIG_BE_EN_CNTL, DP3_DP_LINK_CNTL,
	     DP3_DP_VID_STREAM_CNTL, DP3_DP_STEER_FIFO},
	    {DIG4_DIG_FE_CNTL, DIG4_DIG_FIFO_CTRL0, DIG4_DIG_BE_CNTL, DIG4_DIG_BE_EN_CNTL, DP4_DP_LINK_CNTL,
	     DP4_DP_VID_STREAM_CNTL, DP4_DP_STEER_FIFO},
	};
	if (dig >= kNumDig || hpd >= kNumHpd)
		return false;
	out[0] = kHpd[hpd];
	for (unsigned i = 0; i < kRegCount - 1; i++)
		out[i + 1] = kDig[dig][i];
	return true;
}

bool regsFrom(const dcn32::Regs &R, unsigned dig, unsigned hpd, Regs *out)
{
	dcn32::Reg e[kRegCount];
	if (!out || !R.ok || !instEnums(dig, hpd, e))
		return false;
	const Regs g = goldenRegs(dig, hpd);
	const uint32_t *gw = &g.hpd;
	Regs r{};
	uint32_t *rw = &r.hpd;
	for (unsigned i = 0; i < kRegCount; i++) {
		rw[i] = R.dw[e[i]];
		if (rw[i] != gw[i] || forbidden(rw[i]))
			return false;
	}
	*out = r;
	return true;
}

bool readAllowed(const Regs &r, uint32_t dw)
{
	if (forbidden(dw) || !dw)
		return false;
	return dw == r.hpd || dw == r.fe || dw == r.fifo || dw == r.beCntl || dw == r.beEn || dw == r.link || dw == r.vid ||
	       dw == r.steer;
}

uint32_t writeBits(const Regs &r, uint32_t dw)
{
	if (forbidden(dw) || !dw)
		return 0;
	if (dw == r.vid) return kVidEnable;
	if (dw == r.steer) return kSteerReset;
	if (dw == r.fifo) return kFifoReset;
	return 0;
}

void init(Watch *w, const Regs &r, bool recoverOn, bool relinkOn)
{
	*w = Watch{};
	w->r = r;
	w->recoverOn = recoverOn;
	w->relinkOn = relinkOn;
}

namespace {
uint32_t rd(const Io &io, Watch &w, uint32_t dw)
{
	if (!readAllowed(w.r, dw)) {
		w.c.refusedReads++;
		return 0;
	}
	return io.rd(io.c, dw);
}
// read-modify-write of the allowed bits only
bool rmw(const Io &io, Watch &w, uint32_t dw, uint32_t bits, uint32_t val)
{
	const uint32_t ok = writeBits(w.r, dw);
	if (!ok || (bits & ~ok)) {
		w.c.refusedWrites++;
		return false;
	}
	const uint32_t v = (rd(io, w, dw) & ~bits) | (val & bits);
	io.wr(io.c, dw, v);
	w.c.writes++;
	return true;
}
bool poll(const Io &io, Watch &w, uint32_t dw, uint32_t mask, uint32_t want, uint32_t budgetMs, uint32_t *waitedMs)
{
	uint32_t ms = 0;
	while ((rd(io, w, dw) & mask) != want) {
		if (ms >= budgetMs) {
			if (waitedMs) *waitedMs = ms;
			return false;
		}
		io.delayUs(io.c, 1000);
		ms++;
	}
	if (waitedMs) *waitedMs = ms;
	return true;
}
bool streamOn(const Raw &s)
{
	return (s.hpd & kHpdSense) && (s.beEn & kBeEnable) && (s.link & kLinkTrained) && (s.vid & kVidEnable);
}
}  // namespace

void sample(const Io &io, Watch &w, Raw *out)
{
	out->hpd = rd(io, w, w.r.hpd);
	out->fe = rd(io, w, w.r.fe);
	out->fifo = rd(io, w, w.r.fifo);
	out->beCntl = rd(io, w, w.r.beCntl);
	out->beEn = rd(io, w, w.r.beEn);
	out->link = rd(io, w, w.r.link);
	out->vid = rd(io, w, w.r.vid);
}

bool rateOk(const Watch &w, uint64_t now)
{
	if (w.recN && now - w.lastRecoverMs < kCooldownMs)
		return false;
	if (w.recN >= kMaxPerWindow && now - w.recAt[w.recN % kMaxPerWindow] < kWindowMs)
		return false;   // the oldest of the last three is less than 60 s old
	return true;
}

bool step(Watch &w, const Raw &s, uint64_t now)
{
	w.c.samples++;
	const bool raw = (s.hpd & kHpdSense) != 0, st = (s.vid & kVidStatus) != 0;
	if (!w.init) {   // the state as found: a lit link counts as armed (Stage E just trained it)
		w.init = true;
		w.hpd = w.hpdRaw = raw;
		w.hpdRawSinceMs = now;
		const bool on = raw && streamOn(s);
		w.on = on;
		w.status = st;
		w.hpdSinceMs = now >= kArmMs ? now - kArmMs : 0;
		w.lowSinceMs = now;
		w.ferrSinceMs = now;
		w.ferrCond = on && st && (s.fifo & kFifoError);
		w.last = s;
		w.rx = (s.hpd & kHpdRxInt) != 0;   // a sticky bit already set counts as seen
		w.lastCheckMs = now;
		return false;
	}
	if (raw != w.hpdRaw) {
		w.hpdRaw = raw;
		w.hpdRawSinceMs = now;
	}
	if (w.hpdRaw != w.hpd && now - w.hpdRawSinceMs >= kHpdDebounceMs) {   // a level change that held: an edge
		w.hpd = w.hpdRaw;
		w.hpdSinceMs = w.hpdRawSinceMs;
		if (w.hpd) {
			w.c.plugs++;
			// task 057: the sink came back: train the link again once it settled (a fresh start for the tries)
			w.relinkWant = true;
			w.relinkCause = kCausePlug;
			w.relinkAtMs = now + kRelinkSettleMs;
			w.relinkFails = 0;
			w.gaveUp = false;
			w.checkWant = false;
			w.lostSeen = 0;
		} else {
			w.c.unplugs++;
			w.relinkWant = w.checkWant = false;
			w.lostSeen = 0;
		}
	}
	// task 057: the sink's IRQ (short pulse) -> a lock check now; the periodic check while the stream is on
	const bool rx = (s.hpd & kHpdRxInt) != 0;
	if (rx && !w.rx && w.hpd) {
		w.c.rxInts++;
		if (!w.relinkWant) {
			w.checkWant = true;
			w.checkAtMs = now;
		}
	}
	w.rx = rx;
	// on: the debounced HPD high and the raw sample high, the back end on, trained, the stream enabled
	const bool on = w.hpd && streamOn(s);
	if (on && !w.on) {   // a stream (re)starts: STATUS gets its own 500 ms from here
		w.lowSinceMs = now;
		w.status = false;
	}
	bool want = false;
	if (on) {
		if (!st && w.status)
			w.lowSinceMs = now;   // STATUS fell while the stream stays enabled
		if (st)
			w.stuck = false;
		w.status = st;
		if (!st && now - w.hpdSinceMs >= kArmMs && now - w.lowSinceMs >= kStuckMs) {
			if (!w.stuck) {
				w.stuck = true;
				w.c.stuckEvents++;
			}
			if (w.recoverOn) {
				want = rateOk(w, now);
				if (!want)
					w.c.recoverDeferred++;
			}
		}
	} else {
		w.stuck = false;
		w.status = st;
	}
	// fifo-err episodes (observation only): stream up with DIG_FIFO_ERROR set, continuously, after the arm time
	const bool fc = on && st && (s.fifo & kFifoError);
	if (fc && !w.ferrCond)
		w.ferrSinceMs = now;
	w.ferrCond = fc;
	if (fc && !w.ferr && now - w.hpdSinceMs >= kArmMs && now - w.ferrSinceMs >= kFifoErrMs) {
		w.ferr = true;
		w.c.fifoErrEvents++;
	} else if (!fc) {
		w.ferr = false;
	}
	w.on = on;
	w.last = s;
	if (w.relinkOn && on && w.hpd && !w.relinkWant && !w.checkWant && now - w.lastCheckMs >= kLockCheckMs) {
		w.checkWant = true;
		w.checkAtMs = now;
	}
	return want;
}

// ---- task 057 ----
const char *causeName(uint8_t c)
{
	return c == kCausePlug ? "re-plug" : c == kCauseLock ? "lock lost" : "-";
}

bool relinkRateOk(const Watch &w, uint64_t now)
{
	if (w.relN && now - w.lastRelinkMs < kCooldownMs)
		return false;
	if (w.relN >= kMaxPerWindow && now - w.relAt[w.relN % kMaxPerWindow] < kWindowMs)
		return false;
	return true;
}

Act pick(Watch &w, uint64_t now)
{
	if (!w.relinkOn || !w.hpd || !w.hpdRaw)
		return kActNone;
	if (w.relinkWant && now >= w.relinkAtMs) {
		if (relinkRateOk(w, now))
			return kActRelink;
		w.c.relinkDeferred++;
		return kActNone;
	}
	if (w.checkWant && now >= w.checkAtMs)
		return kActCheck;
	return kActNone;
}

bool sinkLocked(const uint8_t st[3], uint8_t lanes)
{
	if (!(lanes == 1 || lanes == 2 || lanes == 4))
		return false;
	for (uint8_t i = 0; i < lanes; i++)
		if (((st[i / 2] >> (4 * (i & 1))) & 0x7) != 0x7)
			return false;
	return (st[2] & 1) != 0;
}

void checkDone(Watch &w, uint64_t now, bool auxOk, const uint8_t st[3], uint8_t lanes)
{
	w.checkWant = false;
	w.lastCheckMs = now;
	w.c.lockChecks++;
	if (!auxOk) {
		w.c.auxErrors++;
		return;
	}
	if (sinkLocked(st, lanes)) {
		w.lostSeen = 0;
		return;
	}
	w.c.lockLost++;
	if (++w.lostSeen < 2) {   // read again before acting on it
		w.checkWant = true;
		w.checkAtMs = now + kLockConfirmMs;
		return;
	}
	w.lostSeen = 0;
	if (w.gaveUp)   // three failed re-trains: only a plug starts them again
		return;
	w.relinkWant = true;
	w.relinkCause = kCauseLock;
	w.relinkAtMs = now;
}

void relinkDone(Watch &w, uint64_t now, int result)
{
	w.lastCheckMs = now;
	w.checkWant = false;
	w.lostSeen = 0;
	if (result == kRelinkLocked) {
		w.c.relinkSkipped++;
		w.relinkWant = false;
		w.relinkFails = 0;
		return;
	}
	w.relAt[w.relN % kMaxPerWindow] = now;
	w.relN++;
	w.lastRelinkMs = now;
	w.c.relinkAttempts++;
	if (result == kRelinkOk) {
		w.c.relinkOk++;
		w.relinkWant = false;
		w.relinkFails = 0;
		w.lowSinceMs = now;   // the stream restarted: STATUS gets its own 500 ms
		w.status = false;
		return;
	}
	w.c.relinkFailed++;
	if (++w.relinkFails >= kRelinkMaxTries) {
		w.relinkWant = false;
		w.gaveUp = true;
		w.c.relinkGaveUp++;
	} else {
		w.relinkAtMs = now + kCooldownMs;
	}
}

int recoverStream(const Io &io, Watch &w, uint64_t now, FixReport *out)
{
	FixReport f{};
	auto done = [&](int res, const char *why) {
		f.result = res;
		f.why = why;
		if (out)
			*out = f;
		return res;
	};
	if (!w.recoverOn)
		return done(kFixRefused, "recovery off");
	if (!rateOk(w, now))
		return done(kFixRefused, "rate limit");
	// fresh reads: still STUCK?
	Raw s{};
	sample(io, w, &s);
	f.pre = s.vid;
	if (!(s.hpd & kHpdSense))
		return done(kFixRefused, "HPD low");
	if (!(s.beEn & kBeEnable))
		return done(kFixRefused, "DIG back end off");
	if (!(s.link & kLinkTrained))
		return done(kFixRefused, "link not trained");
	if ((s.vid & (kVidEnable | kVidStatus)) != kVidEnable)
		return done(kFixRefused, "stream no longer ENABLE 1 / STATUS 0");
	if (s.fifo & kFifoReset)
		return done(kFixRefused, "DIG FIFO already in reset");
	// the attempt counts from here (rate limiter + counters)
	w.recAt[w.recN % kMaxPerWindow] = now;
	w.recN++;
	w.lastRecoverMs = now;
	w.c.recoverAttempts++;
	const uint32_t w0 = w.c.writes;
	auto fail = [&](const char *why) {
		f.writes = w.c.writes - w0;
		w.c.recoverFailed++;
		return done(kFixFailed, why);
	};
	// enc1_stream_encoder_dp_blank: the stream off, STATUS 0
	if (!rmw(io, w, w.r.vid, kVidEnable, 0))
		return fail("stream disable refused");
	poll(io, w, w.r.vid, kVidStatus, 0, kStatusOffMs, nullptr);
	// enc32_stream_encoder_dp_unblank: the steer FIFO pulse, the DIG FIFO reset, the stream on
	if (!rmw(io, w, w.r.steer, kSteerReset, kSteerReset))
		return fail("steer reset refused");
	io.delayUs(io.c, 10);
	if (!rmw(io, w, w.r.steer, kSteerReset, 0))
		return fail("steer release refused");
	f.warnFeOff = !poll(io, w, w.r.fe, kSymclkFeOn, kSymclkFeOn, kFeOnMs, nullptr);
	if (!rmw(io, w, w.r.fifo, kFifoReset, kFifoReset))
		return fail("DIG FIFO reset refused");
	if (!f.warnFeOff && !poll(io, w, w.r.fifo, kFifoResetDone, kFifoResetDone, kDoneMs, nullptr))
		f.warnDone = true;
	if (f.warnFeOff)
		io.delayUs(io.c, 10);
	if (!rmw(io, w, w.r.fifo, kFifoReset, 0))
		return fail("DIG FIFO release refused");
	if (!f.warnFeOff && !poll(io, w, w.r.fifo, kFifoResetDone, 0, kDoneMs, nullptr))
		f.warnDone = true;
	io.delayUs(io.c, 100);
	if (!rmw(io, w, w.r.vid, kVidEnable, kVidEnable))
		return fail("stream enable refused");
	const bool up = poll(io, w, w.r.vid, kVidStatus, kVidStatus, kStatusOnMs, &f.waitMs);
	f.post = rd(io, w, w.r.vid);
	f.fifoPost = rd(io, w, w.r.fifo);
	f.writes = w.c.writes - w0;
	w.c.lastRecoverWaitMs = f.waitMs;
	if (!up)
		return fail("STATUS did not come back");
	w.c.recoverOk++;
	w.stuck = false;
	w.status = true;
	w.lowSinceMs = now;
	return done(kFixOk, "stream back (STATUS 1)");
}

}  // namespace dpwatch
}  // namespace rdna3
