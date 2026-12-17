// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 029 (D2): a DP stream / HPD watchdog for the live Stage E connector, with a gated recovery.
//
// Watch (after Vermilion PhxDpWatch.h, MIT): every 500 ms, seven reads of the active connector (HPD_STATUS,
// DIG_FE_CNTL, DIG_FIFO_CTRL0, DIG_BE_CNTL, DIG_BE_EN_CNTL, DP_LINK_CNTL, DP_VID_STREAM_CNTL). It counts plugs, unplugs
// (HPD level changes that held >= 1 s; a shorter glitch is ignored)
// and "fifo-err" episodes (stream up with DIG_FIFO_ERROR set >= 500 ms, observation only), and calls a stream STUCK
// when HPD_SENSE has been 1 for >= 1000 ms, the DIG back end is on, DP_LINK_TRAINING_COMPLETE = 1,
// DP_VID_STREAM_ENABLE = 1 and DP_VID_STREAM_STATUS has been 0 for >= 500 ms (the dark-monitor signature Vermilion
// recorded after a DP replug: ENABLE 1 / STATUS 0 for > 40 s).
//
// Recovery (after Vermilion PhxDpbFix.h and Linux v6.8 enc1_stream_encoder_dp_blank / enc32_stream_encoder_dp_unblank /
// enc32_reset_fifo, MIT): on STUCK, rate-limited (at most 3 per 60 s, >= 10 s between attempts), as read-modify-writes
// of exactly three bits:
//   DP_VID_STREAM_ENABLE 0 -> poll STATUS 0 (<= 102 ms) -> DP_STEER_FIFO_RESET 1, 10 us, 0 -> (DIG_SYMCLK_FE_ON, <= 50 ms,
//   warn only) -> DIG_FIFO_RESET 1, poll RESET_DONE 1 -> RESET 0, poll RESET_DONE 0 (<= 50 ms each) -> 100 us ->
//   DP_VID_STREAM_ENABLE 1 -> poll STATUS 1 (<= 200 ms)
// DP_STEER_FIFO is read only by this recovery (its read-modify-write), never by the steady-state watch.
// No AUX, DPCD, DMUB, SMU, DAL, OTG, HUBP or clock write. The kext runs it on its work loop under the watch lock that the
// Stage E teardown takes first, so a recovery can never overlap the teardown.
//
// Every register is checked against an allow-list built from the connector's eight dwords; the MMVM invalidation
// semaphores (0x1A751..0x1A762) can never be read or written (static_assert over every DIG / HPD instance + the host
// test). Freestanding (no IOKit): tools/test_dcn_watch.inc drives it.
//
// Task 057: the re-train decision. Stage E trains the link once, at boot; a sink that lost power (monitor off or deep
// standby: HPD low, then high again) has lost its clock recovery and equalisation and shows nothing until the source
// trains the link again, while every source-side register still reads "trained, stream on". This file only decides;
// the kext runs the AUX reads and the re-train (scanout::relink) on a thread call under the watch lock:
//   - a debounced plug (HPD high again for >= 1 s after a debounced unplug): a re-train 1 s later (kRelinkSettleMs);
//   - the sink's IRQ (HPD short pulse: DC_HPD_RX_INT_STATUS 0 -> 1; sticky and never acked here, so only its first
//     edge is seen) and, while the stream is on, every 10 s: a lock check (DPCD 0x202..0x204, reads only); a lost lock
//     read twice, 1 s apart, asks for a re-train;
//   - re-trains are rate-limited like the recovery (>= 10 s apart, at most 3 per 60 s); three failures in a row stop
//     them until the next plug (the lock checks still count).
#pragma once

#include <stdint.h>

#include "amd/dcn32.hpp"

namespace rdna3 {
namespace dpwatch {

// ---- registers: dcn_3_2_0_offset.h locals (segment 2, DCN base 0x34c0 on Navi 31), DIG / DP stride 0x100, HPD 8 ----
constexpr uint32_t kDcnBase2 = 0x34c0;
constexpr unsigned kNumDig = 5, kNumHpd = 5;
constexpr uint32_t hpdLocal(unsigned n) { return 0x1f14u + 8u * n; }          // HPDn_DC_HPD_INT_STATUS
constexpr uint32_t feLocal(unsigned d) { return 0x208bu + 0x100u * d; }       // DIGn_DIG_FE_CNTL
constexpr uint32_t fifoLocal(unsigned d) { return 0x2091u + 0x100u * d; }     // DIGn_DIG_FIFO_CTRL0
constexpr uint32_t beCntlLocal(unsigned d) { return 0x20b1u + 0x100u * d; }   // DIGn_DIG_BE_CNTL
constexpr uint32_t beEnLocal(unsigned d) { return 0x20b2u + 0x100u * d; }     // DIGn_DIG_BE_EN_CNTL
constexpr uint32_t linkLocal(unsigned d) { return 0x2108u + 0x100u * d; }     // DPn_DP_LINK_CNTL
constexpr uint32_t vidLocal(unsigned d) { return 0x210cu + 0x100u * d; }      // DPn_DP_VID_STREAM_CNTL
constexpr uint32_t steerLocal(unsigned d) { return 0x210du + 0x100u * d; }    // DPn_DP_STEER_FIFO (recovery only)

struct Regs {
	uint32_t hpd, fe, fifo, beCntl, beEn, link, vid, steer;   // absolute dwords
};
constexpr unsigned kRegCount = 8, kWatchReads = 7;
constexpr Regs goldenRegs(unsigned dig, unsigned hpd)
{
	return Regs{hpdLocal(hpd) + kDcnBase2,    feLocal(dig) + kDcnBase2,   fifoLocal(dig) + kDcnBase2,
	            beCntlLocal(dig) + kDcnBase2, beEnLocal(dig) + kDcnBase2, linkLocal(dig) + kDcnBase2,
	            vidLocal(dig) + kDcnBase2,    steerLocal(dig) + kDcnBase2};
}
// Vermilion PhxDpWatch.h / PhxDpbFix.h absolute dwords (DP E = DIG4, HPD4 on its board; DIG4 / HPD4 = our G93SC)
static_assert(goldenRegs(4, 4).fe == 0x0594B && goldenRegs(4, 4).fifo == 0x05951 && goldenRegs(4, 4).beCntl == 0x05971 &&
                  goldenRegs(4, 4).vid == 0x059CC && goldenRegs(1, 2).hpd == 0x053E4 && goldenRegs(1, 2).beEn == 0x05672 &&
                  goldenRegs(1, 2).link == 0x056C8 && goldenRegs(1, 2).steer == 0x056CD,
              "dcn_3_2_0_offset.h + DCN base 0x34c0 = Vermilion's addresses");

// MMVM_INVALIDATE_ENG*_SEM: never read, never written (hazard: a read takes the semaphore)
constexpr uint32_t kForbiddenLo = 0x1A751, kForbiddenHi = 0x1A762;
constexpr bool forbidden(uint32_t dw) { return dw >= kForbiddenLo && dw <= kForbiddenHi; }
constexpr bool regsClean(const Regs &r)
{
	return !forbidden(r.hpd) && !forbidden(r.fe) && !forbidden(r.fifo) && !forbidden(r.beCntl) && !forbidden(r.beEn) &&
	       !forbidden(r.link) && !forbidden(r.vid) && !forbidden(r.steer);
}
constexpr bool allGoldenClean()
{
	for (unsigned d = 0; d < kNumDig; d++)
		for (unsigned h = 0; h < kNumHpd; h++)
			if (!regsClean(goldenRegs(d, h)))
				return false;
	return true;
}
static_assert(allGoldenClean(), "no DIG / HPD instance's register may fall in MMVM_INVALIDATE_ENG*_SEM 0x1A751..0x1A762");

// The connector's dwords from the kext's resolved DCN table (dcn32::Regs.dw); false (fail closed) for an instance out
// of range or any dword that differs from goldenRegs().
bool regsFrom(const dcn32::Regs &R, unsigned dig, unsigned hpd, Regs *out);
// the dcn32_regs.inc entry behind each field of one instance (for the cross-check)
bool instEnums(unsigned dig, unsigned hpd, dcn32::Reg out[kRegCount]);

// the read allow-list: the connector's eight dwords and nothing else (never the semaphores, even if r were corrupt)
bool readAllowed(const Regs &r, uint32_t dw);
// the write allow-list: the bits that may change in each of the three writable registers (0 = not writable)
uint32_t writeBits(const Regs &r, uint32_t dw);

// ---- fields (dcn_3_2_0_sh_mask.h) ----
constexpr uint32_t kHpdSense = 0x00000002u;        // DC_HPD_SENSE
constexpr uint32_t kHpdRxInt = 0x00000100u;        // DC_HPD_RX_INT_STATUS (sticky, never acked here: its edge only)
constexpr uint32_t kBeEnable = 0x00000001u;        // DIG_BE_EN_CNTL.DIG_ENABLE
constexpr uint32_t kLinkTrained = 0x00000010u;     // DP_LINK_CNTL.DP_LINK_TRAINING_COMPLETE
constexpr uint32_t kVidEnable = 0x00000001u;       // DP_VID_STREAM_CNTL.DP_VID_STREAM_ENABLE
constexpr uint32_t kVidStatus = 0x00010000u;       // DP_VID_STREAM_CNTL.DP_VID_STREAM_STATUS
constexpr uint32_t kSteerReset = 0x00000001u;      // DP_STEER_FIFO.DP_STEER_FIFO_RESET
constexpr uint32_t kFifoReset = 0x00000002u;       // DIG_FIFO_CTRL0.DIG_FIFO_RESET
constexpr uint32_t kFifoResetDone = 0x00100000u;   // DIG_FIFO_CTRL0.DIG_FIFO_RESET_DONE
constexpr uint32_t kFifoError = 0x30000000u;       // DIG_FIFO_CTRL0.DIG_FIFO_ERROR
constexpr uint32_t kSymclkFeOn = 0x01000000u;      // DIG_FE_CNTL.DIG_SYMCLK_FE_ON

// ---- timing ----
constexpr uint32_t kPeriodMs = 500;
constexpr uint32_t kArmMs = 1000, kStuckMs = 500, kFifoErrMs = 500;
constexpr uint32_t kHpdDebounceMs = 1000;   // an HPD level change counts once it held this long (a < 1 s glitch: ignored)
constexpr uint32_t kCooldownMs = 10000, kWindowMs = 60000, kMaxPerWindow = 3;
constexpr uint32_t kStatusOffMs = 102, kFeOnMs = 50, kDoneMs = 50, kStatusOnMs = 200;   // poll budgets (1 ms steps)
// task 057
constexpr uint32_t kRelinkSettleMs = 1000;   // after the debounced plug, before the re-train (the sink's AUX wakes up)
constexpr uint32_t kLockCheckMs = 10000;     // the lock check period while the stream is on
constexpr uint32_t kLockConfirmMs = 1000;    // a lost lock is read again this much later
constexpr uint32_t kRelinkMaxTries = 3;      // failed re-trains in a row, then none until the next plug

struct Io {
	void *c;
	uint32_t (*rd)(void *c, uint32_t dw);
	void (*wr)(void *c, uint32_t dw, uint32_t v);
	void (*delayUs)(void *c, uint32_t us);
};

struct Raw {
	uint32_t hpd, fe, fifo, beCntl, beEn, link, vid;
};

struct Counters {
	uint32_t samples, plugs, unplugs, stuckEvents, fifoErrEvents;
	uint32_t recoverAttempts, recoverOk, recoverFailed, recoverDeferred;   // deferred: STUCK polls the rate limit held back
	uint32_t writes, refusedReads, refusedWrites;
	uint32_t lastRecoverWaitMs;
	// task 057 (appended: the kext compares everything after `samples`)
	uint32_t rxInts, lockChecks, lockLost, auxErrors;
	uint32_t relinkAttempts, relinkOk, relinkFailed, relinkSkipped, relinkDeferred, relinkGaveUp;
};

struct Watch {
	Regs r;
	bool recoverOn;   // false = observe only
	bool init, hpd, hpdRaw, on, status, stuck, ferr, ferrCond;   // hpd: debounced; hpdRaw: the last sample
	uint64_t hpdRawSinceMs, hpdSinceMs, lowSinceMs, ferrSinceMs, lastRecoverMs;
	uint64_t recAt[kMaxPerWindow];   // the newest attempts (ring)
	uint32_t recN;                   // attempts ever (recAt[recN % 3] is the oldest of the last three)
	Raw last;
	Counters c;
	// task 057
	bool relinkOn;                              // false: the lock checks and re-trains never run
	bool rx;                                    // the last RX_INT sample
	bool relinkWant, checkWant, gaveUp;
	uint8_t relinkCause;                        // kCause*
	uint8_t lostSeen, relinkFails;
	uint64_t relinkAtMs, checkAtMs, lastCheckMs, lastRelinkMs;
	uint64_t relAt[kMaxPerWindow];
	uint32_t relN;
};

void init(Watch *w, const Regs &r, bool recoverOn, bool relinkOn = false);
// The seven watch reads (allow-listed; a refused read counts and reads 0).
void sample(const Io &io, Watch &w, Raw *out);
// One sample at `nowMs`; true = the stream is STUCK and the rate limit allows a recovery now.
bool step(Watch &w, const Raw &s, uint64_t nowMs);
// Whether a recovery may start now (cooldown and the 3-per-60-s window).
bool rateOk(const Watch &w, uint64_t nowMs);

enum Fix : int { kFixOk = 0, kFixFailed, kFixRefused };
struct FixReport {
	int result;
	const char *why;
	uint32_t pre, post, fifoPost, writes, waitMs;
	bool warnFeOff, warnDone;
};
// The recovery: re-checks the STUCK state with fresh reads first (refused = nothing written), then the sequence.
// Counts the attempt and its outcome in w.c and the rate limiter.
int recoverStream(const Io &io, Watch &w, uint64_t nowMs, FixReport *out);

// ---- task 057: re-train after a re-plug / a lost lock ----
enum Act : int { kActNone = 0, kActCheck, kActRelink };
enum Cause : uint8_t { kCauseNone = 0, kCausePlug, kCauseLock };
enum RelinkResult : int { kRelinkOk = 0, kRelinkLocked, kRelinkFailed };
const char *causeName(uint8_t c);
// After step(): what the kext should run now (kActRelink only when the rate limit allows; a held-back one counts in
// relinkDeferred). Nothing while HPD is low or relinkOn is false.
Act pick(Watch &w, uint64_t nowMs);
// Whether a re-train may start now (>= 10 s after the last, at most 3 per 60 s).
bool relinkRateOk(const Watch &w, uint64_t nowMs);
// DPCD 0x202 / 0x203 / 0x204: every lane CR + EQ + symbol lock, and interlane align.
bool sinkLocked(const uint8_t st[3], uint8_t lanes);
// The lock check's result: auxOk false = the read failed (counted, nothing asked).
void checkDone(Watch &w, uint64_t nowMs, bool auxOk, const uint8_t st[3], uint8_t lanes);
// The re-train's result (kRelinkLocked: the sink was still locked, nothing written; not an attempt).
void relinkDone(Watch &w, uint64_t nowMs, int result);

}  // namespace dpwatch
}  // namespace rdna3
