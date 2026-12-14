// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 027 (answer 027 Q1): the hardened DAL -> PMFW mailbox, for exactly one message:
// DALSMC_MSG_SetHardMinByFreq (0x09) on PPCLK_DISPCLK (8) / PPCLK_DPPCLK (9); task 030 adds the WATERMARKS table hand-off
// (0x05 / 0x06 to one validated address, 0x08 TABLE_WATERMARKS) and SetFclkSwitchAllow (0x11, 0 / 1). Nothing else.
//
// Why: Stage R + R-CG let PMFW drop DISPCLK / DPPCLK to DPM0 (DENTIST DID 0x40 = 4300 / 16 = 268.75 MHz, task 027 q0);
// a 497.75 MHz pixel clock (2560x1440 @ 119.998 Hz) needs both >= ~505 MHz. Upstream Linux raises them through this
// mailbox (dcn32_clk_mgr_smu_msg.c dcn32_smu_set_hard_min_by_freq, DISPCLK / DPPCLK in dcn32_update_clocks), and
// Vermilion did the same on a Navi 31 box (b90 / b91 / b108: 0x00080187 / 0x00090187).
//
// Hazard (bridge/VERMILION_HAZARDS.md H3): DALSMC_MSG_SetAlwaysWaitDmcubResp (0x14) hung the PMFW on the VBIOS DMCUB.
// It is not an allowed message (allowed() accepts 0x09 only; the host test proves 0x14 is refused with zero writes).
//
// Protocol (Linux dcn32_smu_send_msg_with_param): wait RESP != 0, RESP = 0, ARG = param, MSG = id, wait RESP != 0;
// RESP 1 = OK and ARG then holds the PMFW's answer. Hardening (Vermilion b76): the pre-poll must see RESP != 0 before
// anything is written, and the first timeout latches State.dead, which refuses every later message until reboot.
//
// Freestanding (no IOKit): the kext and tools/test_smu drive it through RegIo.
#pragma once

#include <stdint.h>

#include "amd/hwio.hpp"

namespace rdna3 {
namespace dal {

// MP1 C2PMSG dwords of the DAL mailbox (Linux mmDAL_MSG_REG / mmDAL_ARG_REG / mmDAL_RESP_REG)
constexpr uint32_t kMsgDw = 0x1628A, kArgDw = 0x16273, kRespDw = 0x16274;
// MP1 segment-0 local offsets (MP1 seg0 base 0x16000 on Navi 31)
constexpr uint32_t kMsgLocal = 0x028A, kArgLocal = 0x0273, kRespLocal = 0x0274;

constexpr uint32_t kMsgSetHardMinByFreq = 0x09;      // DALSMC_MSG_SetHardMinByFreq (DISPCLK / DPPCLK)
// task 030 (b15 low power): the WATERMARKS table hand-off and the FCLK switch permission (dalsmc.h), nothing else
constexpr uint32_t kMsgSetDalDramAddrHigh = 0x05;    // only (State.wmMc >> 32)
constexpr uint32_t kMsgSetDalDramAddrLow = 0x06;     // only (uint32_t)State.wmMc, 4 KiB aligned
constexpr uint32_t kMsgTransferTableDram2Smu = 0x08; // only TABLE_WATERMARKS
constexpr uint32_t kMsgSetFclkSwitchAllow = 0x11;    // only FCLK_SWITCH_DISALLOW (0) / FCLK_SWITCH_ALLOW (1)
constexpr uint32_t kTableWatermarks = 2;             // dcn32_smu13_driver_if.h TABLE_WATERMARKS
constexpr uint32_t kMsgSetAlwaysWaitDmcubResp = 0x14;   // NEVER sent (hazard H3); named only for the refusal test
static_assert(kMsgSetHardMinByFreq != kMsgSetAlwaysWaitDmcubResp, "0x14 must never be the allowed message");
constexpr uint32_t kClkDispclk = 8, kClkDppclk = 9;  // PPCLK_DISPCLK / PPCLK_DPPCLK (smu13_driver_if_v13_0_0.h)
constexpr uint32_t kMaxMhz = 600;
constexpr uint32_t kResultOk = 1;                    // DALSMC_Result_OK
constexpr uint32_t kPollStepUs = 10, kPollMaxUs = 1000000;   // Linux: 10 us x 200000; we stop at 1 s

struct Mailbox {
	uint32_t msgDw, argDw, respDw;
};
constexpr Mailbox kMailbox{kMsgDw, kArgDw, kRespDw};

struct State {
	bool dead = false;       // latched by the first timeout: every later message is refused
	uint64_t wmMc = 0;       // task 030: the one WatermarksExternal_t MC address 0x05 / 0x06 may carry (0 = none)
	uint32_t sent = 0, refused = 0, writes = 0;
	uint32_t lastResp = 0, lastOut = 0, maxPollUs = 0;
};
enum Status : int { kOk = 0, kErrArgs = 400, kErrRefused, kErrDead, kErrPreTimeout, kErrTimeout, kErrResp };
const char *statusName(int s);

// (clk << 16) | MHz, Linux's argument
inline uint32_t hardMinArg(uint32_t clk, uint32_t mhz) { return (clk << 16) | (mhz & 0xffffu); }
// The allow-list: 0x09 with clk 8 or 9, 0 < MHz <= 600 (0 only when release = true: the teardown); 0x05 / 0x06 only the
// halves of wmMc (non-zero, 4 KiB aligned); 0x08 only TABLE_WATERMARKS; 0x11 only 0 / 1. 0x14 and every other id: never.
bool allowed(uint32_t msg, uint32_t param, bool release, uint64_t wmMc = 0);
// One message. Refused (zero writes) unless allowed() (with st->wmMc), the mailbox is kMailbox and !st->dead.
int send(const RegIo &io, const Mailbox &mb, uint32_t msg, uint32_t param, bool release, State *st,
         uint32_t *out = nullptr);

// ---- task 030: WatermarksExternal_t (dcn32_smu13_driver_if.h) as Linux dcn32_notify_wm_ranges() fills it ----------
// 4 rows {WmSetting u8, Flags u8, pad[2]} + Spare[16] + MmHubPadding[8] = 28 dwords; row i = set i, Flags = wm_type
// (dcn32_build_wm_range_table_fpu): A, B WATERMARKS_CLOCK_RANGE (0), C WATERMARKS_DUMMY_PSTATE (1), D WATERMARKS_MALL (2).
constexpr uint32_t kWmTableDwords = 28, kWmTableBytes = kWmTableDwords * 4;
static_assert(kWmTableBytes == 112, "sizeof(WatermarksExternal_t)");
void buildWmTable(uint32_t out[kWmTableDwords]);
// The address the kext may hand over: non-zero, 4 KiB aligned
inline bool wmAddrOk(uint64_t mc) { return mc && !(mc & 0xfffu); }
// SetDalDramAddrHigh(hi) -> SetDalDramAddrLow(lo) -> TransferTableDram2Smu(TABLE_WATERMARKS), Linux's order; stops at
// the first failure (later messages not sent). st->wmMc must already hold the table's address.
int sendWmTable(const RegIo &io, const Mailbox &mb, State *st, int rc[3]);

// ---- DENTIST (DCCG DENTIST_DISPCLK_CNTL) ----
constexpr uint32_t kDentistDispDoneBit = 1u << 19, kDentistDppDoneBit = 1u << 20;
inline uint32_t dispDid(uint32_t v) { return v & 0x7fu; }
inline uint32_t dppDid(uint32_t v) { return (v >> 24) & 0x7fu; }
// Linux dcn10_dentist_get_divider_from_did: the divider in quarters (x4), 0 for an invalid DID
uint32_t didQuarters(uint32_t did);
uint32_t didFromQuarters(uint32_t q);   // inverse on the DENTIST grid (rounds the divider down); 0 = out of range
inline uint32_t clkKhz(uint32_t vcoKhz, uint32_t did)
{
	const uint32_t q = didQuarters(did);
	return q ? static_cast<uint32_t>(4ull * vcoKhz / q) : 0;
}
constexpr uint32_t kVcoKhz = 4300000;   // task 027 q0: DPREFCLK 716 = VCO / 6, DID 0x40 -> 268.75 = metrics 268

// The clock plan for a pixel clock: raise only when pclk x 1.01 > the current clock (answer 027 Q1); the target is the
// fastest DENTIST step at or below pclk x 1.04 headroom rounded to the grid (Linux dcn32_update_dppclk_dispclk_freq:
// divider = floor(4 x VCO / clk)), sent as floor(MHz). 497.75 MHz -> DID 0x21 = 521.21 MHz -> 521.
struct ClockPlan {
	bool raise;
	uint32_t targetMhz;    // what SetHardMinByFreq asks
	uint32_t maxDid;       // the post-check: DISP and DPP WDIVIDER <= this
	uint32_t minMhz;       // the post-check: metrics CurrClock[8] / [9] >= this (pclk x 1.015, rounded up)
};
bool clockPlan(uint32_t pclkKhz, uint32_t curDispKhz, uint32_t curDppKhz, ClockPlan *out);
// After the raise: DENTIST must show both dividers <= maxDid with both CHG_DONE bits, and the metrics >= minMhz.
bool raiseVerified(const ClockPlan &p, uint32_t dentist, uint32_t dispMhz, uint32_t dppMhz);

// ---- task 029 (H7): the stale hard minimum ----------------------------------------------------------------------
// A VFIO bus reset after a QMP quit does not clear the PMFW's DAL hard minimums: a 1440p120 boot's 521 MHz stays on
// the next 1080p60 / -rdna3-noscanout boot (tasks 027 / 028). At boot, before the Stage E clock selection (or on a path
// that never selects a mode), staleDecide() says what to do with the clocks found:
//   kStaleRelease: the mode needs no raise (not live, or pclk x 1.01 <= DPM0 268 MHz) and DISPCLK or DPPCLK > 300 MHz
//                  -> SetHardMinByFreq(DISPCLK, 0) and (DPPCLK, 0) once (releaseBoth)
//   kStaleAdopt:   the mode needs a raise and a clock is already > 300 MHz -> no message now, but the hard minimum is
//                  treated as ours (dalRaised_): the teardown releases it
//   kStaleNone:    everything <= 300 MHz (the cold boot): zero DAL messages
//   kStaleOff:     -rdna3-nodalrel: zero DAL messages from this path
constexpr uint32_t kDpm0Khz = 268000;   // metrics CurrClock DPM0 (DENTIST DID 0x40 = 268.75 MHz, task 027 q0)
constexpr uint32_t kStaleMhz = 300;
inline bool needsRaise(bool live, uint32_t pclkKhz)
{
	return live && pclkKhz && static_cast<uint64_t>(pclkKhz) * 101u / 100u > kDpm0Khz;
}
enum Stale : int { kStaleNone = 0, kStaleRelease, kStaleAdopt, kStaleOff };
int staleDecide(bool noRel, bool live, uint32_t pclkKhz, uint32_t dispMhz, uint32_t dppMhz);
const char *staleName(int a);
// DISPCLK 0 then DPPCLK 0, each once (release = true; a dead latch refuses both with zero writes). Returns kOk only
// when both answered OK; *rcDisp / *rcDpp get each status.
int releaseBoth(const RegIo &io, const Mailbox &mb, State *st, int *rcDisp, int *rcDpp);
// After a release: both clocks back at or below 300 MHz
inline bool releaseVerified(uint32_t dispMhz, uint32_t dppMhz) { return dispMhz <= kStaleMhz && dppMhz <= kStaleMhz; }

}  // namespace dal
}  // namespace rdna3
