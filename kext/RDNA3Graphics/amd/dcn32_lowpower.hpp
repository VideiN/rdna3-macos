// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 030 (phase 6.2b): the b15 low-power idle recipe on the live pipe-0 scanout, opt-in, with a
// kernel underflow watchdog. Freestanding (no IOKit): tools/test_dcn drives it through Hooks.
//
// Recipe (Vermilion tools/phxctl/b15_boot.sh, MIT; Linux dcn32_clk_mgr.c / dcn32_hubbub.c, MIT):
//   0  prerequisites, all read back, fail closed: Stage E live, DCHUBBUB_GLOBAL_TIMER_CNTL 0x1002 (50 MHz refclk),
//      ARB_DRAM_STATE_CNTL 0x1002 (stutter forced off, as Stage E leaves it), the Linux watermark sets written,
//      MIN_TTU_VBLANK above the UCLK p-state watermark, DET0 = 9 segments; the OPTC0 / HUBP0 underflow stickies
//      cleared and then 0 underflows over 100 ms
//   1  DAL TABLE_WATERMARKS to the PMFW (SetDalDramAddrHigh / Low + TransferTableDram2Smu, Linux dcn32_notify_wm_ranges)
//   2  ARB_DRAM_STATE_CNTL 0x1002 -> 0x1000 (stutter / DRAM self-refresh allowed), read back
//   3  level uclk / full: UCLK hard minimum 0 (main MP1 mailbox)
//   4  level full: FCLK hard minimum 0, then DAL SetFclkSwitchAllow(1)
// A failure in 1 stops before 2 (nothing written). A failure in 3 / 4 puts every knob back (safe()) and refuses.
//
// Watchdog (tick(), every kPeriodMs while active): ODM0_OPTC_INPUT_GLOBAL_CONTROL bit 10 and HUBP0_DCHUBP_CNTL bits
// 30:28. The first hit: safe() at once (stutter forced off first, then SetFclkSwitchAllow(0), then UCLK / FCLK re-pinned
// to the boot pins) and the state stays "fallback:underflow" for the rest of the boot (no retry).
// Teardown (undo(), before the Stage E teardown): the same safe() order.
//
// Writes: ARB_DRAM_STATE_CNTL (low bits 1:0 only) and the two underflow CLEAR bits; every SMU message through the
// hooks (the kext's allow-listed mailboxes). Nothing else.
#pragma once

#include <stdint.h>

#include "amd/dcn32.hpp"

namespace rdna3 {
namespace lowpower {

enum Level : int { kOff = 0, kStutter, kUclk, kFull };
const char *levelName(int l);
// -rdna3-lowpower (present, no value or "full") / -rdna3-lowpower=stutter|uclk|full; anything else = off
int parseLevel(bool present, const char *value);
// From the raw boot-args line (kern.bootargs): XNU parses a dash argument as a flag and drops "=value", so
// "-rdna3-lowpower=stutter" read through PE_parse_boot_argn would look like the bare flag (= full). This reads the token
// itself: "-rdna3-lowpower" -> full, "-rdna3-lowpower=<v>" or "rdna3-lowpower=<v>" -> parseLevel(v); an unknown value,
// a longer name ("-rdna3-lowpowerx") or no line -> off. The last matching token wins (as PE_parse_boot_argn).
int levelFromCmdline(const char *line);

constexpr uint32_t kDramForcedOff = 0x1002u, kDramAllow = 0x1000u, kDramLowMask = 0x3u;
constexpr uint32_t kTimer50Mhz = 0x1002u;
constexpr uint32_t kOdmUnderflow = 0x400u, kOdmUnderflowClear = 0x1000u;            // OPTC_UNDERFLOW_OCCURRED_STATUS / _CLEAR
constexpr uint32_t kHubpUnderflow = 0x70000000u, kHubpUnderflowClear = 0x80000000u; // HUBP_UNDERFLOW_STATUS / _CLEAR
constexpr uint32_t kDetSegments = 9;
constexpr uint32_t kPeriodMs = 200;
constexpr uint32_t kQuietUs = 100000, kQuietStepUs = 10000;   // the 100 ms clean window before enabling

struct Regs {
	uint32_t dramState, globalTimer, odmGlobal, hubpCntl, det0;
};
// golden dwords (dcn_3_2_0_offset.h, DCN seg bases of the golden discovery dump)
static_assert(dcn32::goldenDw(dcn32::DCHUBBUB_ARB_DRAM_STATE_CNTL) == 0x39BCu, "b15_boot.sh 0x39BC");
static_assert(dcn32::goldenDw(dcn32::ODM0_OPTC_INPUT_GLOBAL_CONTROL) == 0x4F8Au, "b15_boot.sh 0x4F8A");
static_assert(dcn32::goldenDw(dcn32::HUBP0_DCHUBP_CNTL) == 0x3AB3u, "b15_boot.sh 0x3AB3");
// from the kext's resolved table; false (and *out zeroed) unless every one equals its golden dword
bool regsFrom(const dcn32::Regs &r, Regs *out);

struct Hooks {
	void *c;
	uint32_t (*rd)(void *c, uint32_t dw);
	void (*wr)(void *c, uint32_t dw, uint32_t v);
	void (*delayUs)(void *c, uint32_t us);
	bool (*dalWm)(void *c);                    // writes the WATERMARKS table, then 0x05 / 0x06 / 0x08
	bool (*unpinUclk)(void *c);
	bool (*unpinFclk)(void *c);
	bool (*fclkSwitch)(void *c, bool allow);   // DAL SetFclkSwitchAllow
	bool (*repin)(void *c);                    // UCLK and FCLK hard minimums back to the boot pins
};

// what the kext knows of the live pipe
struct Pre {
	bool live;      // Stage E live and verified
	bool wmSet;     // the four Linux watermark sets were written (scanout::Report.wmWritten)
	bool ttuOk;     // MIN_TTU_VBLANK above every set's UCLK p-state watermark (scanout::ttuReason == nullptr)
};

enum State : int { kInactive = 0, kActive, kRefused, kFallback, kStopped };
struct Status {
	int level = kOff;
	int state = kInactive;
	const char *why = "inactive";   // "active", "refused:<step>", "fallback:underflow", "stopped:<why>"
	uint32_t det0 = 0;
	bool dalwmOk = false, stutterAllowed = false, uclkUnpinned = false, fclkUnpinned = false, fclkSwitchAllow = false;
	uint32_t dramBefore = 0, dramAfter = 0;
	uint32_t watchSamples = 0, underflowHits = 0, fallbackCount = 0;
	uint32_t underflowOdm = 0, underflowHubp = 0;   // the registers at the first hit
	uint64_t fallbackMs = 0;                         // the caller's clock at the first hit
	uint32_t writes = 0;                             // register writes (not SMU messages)
	uint32_t safeFails = 0;                          // a safe() hook that answered false (logged, never retried)
};

// Steps 0..4. Level off: nothing read or written, state inactive.
int enable(const Hooks &h, const Regs &r, const Pre &p, int level, Status *st);
// One watchdog sample (active only); true when this sample fell back.
bool tick(const Hooks &h, const Regs &r, Status *st, uint64_t nowMs);
// The teardown: safe() when anything is still on, then state stopped.
void undo(const Hooks &h, const Regs &r, Status *st, const char *why);

}  // namespace lowpower
}  // namespace rdna3
