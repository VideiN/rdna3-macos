// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 027: the hardened DAL mailbox (SetHardMinByFreq DISPCLK / DPPCLK only). See amd/smu13_dal.hpp.
// Protocol and the DENTIST divider table after Linux amdgpu dcn32_clk_mgr_smu_msg.c / dce_clk_mgr.c / dalsmc.h
// (MIT, Copyright Advanced Micro Devices, Inc.); hardening after Vermilion b76 (MIT). See THIRD_PARTY_NOTICES.md.
#include "amd/smu13_dal.hpp"

namespace rdna3 {
namespace dal {

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrArgs: return "args";
	case kErrRefused: return "refused";
	case kErrDead: return "dal-dead";
	case kErrPreTimeout: return "pre-poll-timeout";
	case kErrTimeout: return "timeout";
	case kErrResp: return "resp-not-ok";
	default: return "?";
	}
}

bool allowed(uint32_t msg, uint32_t param, bool release, uint64_t wmMc)
{
	switch (msg) {
	case kMsgSetDalDramAddrHigh:
		return !release && wmAddrOk(wmMc) && param == static_cast<uint32_t>(wmMc >> 32);
	case kMsgSetDalDramAddrLow:
		return !release && wmAddrOk(wmMc) && param == static_cast<uint32_t>(wmMc);
	case kMsgTransferTableDram2Smu:
		return !release && param == kTableWatermarks;
	case kMsgSetFclkSwitchAllow:
		return !release && param <= 1;
	case kMsgSetHardMinByFreq:
		break;
	default:
		return false;   // 0x14 SetAlwaysWaitDmcubResp (hazard H3) and every other id
	}
	const uint32_t clk = param >> 16, mhz = param & 0xffffu;
	if (clk != kClkDispclk && clk != kClkDppclk)
		return false;
	return release ? mhz == 0 : (mhz > 0 && mhz <= kMaxMhz);
}

namespace {
// poll RESP != 0 in kPollStepUs steps up to kPollMaxUs; 0 = timed out
uint32_t waitResp(const RegIo &io, const Mailbox &mb, uint32_t *us)
{
	uint32_t t = 0;
	for (;;) {
		const uint32_t r = io.rreg(io.ctx, mb.respDw);
		if (r || t >= kPollMaxUs) {
			*us = t;
			return r;
		}
		io.udelay(io.ctx, kPollStepUs);
		t += kPollStepUs;
	}
}
}  // namespace

int send(const RegIo &io, const Mailbox &mb, uint32_t msg, uint32_t param, bool release, State *st, uint32_t *out)
{
	State dummy{};
	State &s = st ? *st : dummy;
	if (!io.valid() || mb.msgDw != kMsgDw || mb.argDw != kArgDw || mb.respDw != kRespDw)
		return kErrArgs;
	if (!allowed(msg, param, release, s.wmMc)) {
		s.refused++;
		return kErrRefused;
	}
	if (s.dead) {
		s.refused++;
		return kErrDead;
	}
	uint32_t us = 0;
	const uint32_t pre = waitResp(io, mb, &us);
	if (us > s.maxPollUs)
		s.maxPollUs = us;
	if (!pre) {   // the PMFW never finished the previous DAL message: write nothing, latch
		s.dead = true;
		s.lastResp = 0;
		return kErrPreTimeout;
	}
	io.wreg(io.ctx, mb.respDw, 0);
	io.wreg(io.ctx, mb.argDw, param);
	io.wreg(io.ctx, mb.msgDw, msg);
	s.writes += 3;
	s.sent++;
	const uint32_t r = waitResp(io, mb, &us);
	if (us > s.maxPollUs)
		s.maxPollUs = us;
	s.lastResp = r;
	if (!r) {
		s.dead = true;
		return kErrTimeout;
	}
	if (r != kResultOk)
		return kErrResp;
	s.lastOut = io.rreg(io.ctx, mb.argDw);
	if (out)
		*out = s.lastOut;
	return kOk;
}

// Linux dce_clk_mgr.h DENTIST_BASE_DID_n / DENTIST_DIVIDER_RANGE_n_START / _STEP (dividers in quarters)
uint32_t didQuarters(uint32_t did)
{
	if (did < 0x08)
		did = 0x08;
	if (did > 0x7f)
		did = 0x7f;
	if (did < 0x40)
		return 8 + (did - 0x08);
	if (did < 0x60)
		return 64 + 2 * (did - 0x40);
	if (did < 0x7e)
		return 128 + 4 * (did - 0x60);
	return 248 + 264 * (did - 0x7e);
}

uint32_t didFromQuarters(uint32_t q)
{
	if (q < 8)
		return 0;
	if (q < 64)
		return 0x08 + (q - 8);
	if (q < 128)
		return 0x40 + (q - 64) / 2;
	if (q < 248)
		return 0x60 + (q - 128) / 4;
	return 0x7e;
}

bool clockPlan(uint32_t pclkKhz, uint32_t curDispKhz, uint32_t curDppKhz, ClockPlan *out)
{
	if (!out || !pclkKhz)
		return false;
	ClockPlan p{};
	const uint64_t need = static_cast<uint64_t>(pclkKhz) * 101u / 100u;
	p.raise = need > curDispKhz || need > curDppKhz;
	const uint64_t want = static_cast<uint64_t>(pclkKhz) * 104u / 100u;   // headroom target
	const uint32_t q = static_cast<uint32_t>(4ull * kVcoKhz / want);       // divider rounded down = clock rounded up
	const uint32_t did = didFromQuarters(q);
	if (!did)
		return false;   // above VCO / 2
	// didFromQuarters snaps the divider down onto the grid (0.5 / 1.0 steps above 16): the clock only goes up
	const uint32_t khz = clkKhz(kVcoKhz, did);
	p.targetMhz = khz / 1000u;
	p.maxDid = did;
	p.minMhz = static_cast<uint32_t>(static_cast<uint64_t>(pclkKhz) * 1015u / 1000000u);
	if (p.targetMhz > kMaxMhz || p.targetMhz < p.minMhz)
		return false;
	*out = p;
	return true;
}

bool raiseVerified(const ClockPlan &p, uint32_t v, uint32_t dispMhz, uint32_t dppMhz)
{
	const uint32_t done = kDentistDispDoneBit | kDentistDppDoneBit;
	return dispDid(v) <= p.maxDid && dppDid(v) <= p.maxDid && dispDid(v) >= 0x08 && dppDid(v) >= 0x08 &&
	       (v & done) == done && dispMhz >= p.minMhz && dppMhz >= p.minMhz;
}

int staleDecide(bool noRel, bool live, uint32_t pclkKhz, uint32_t dispMhz, uint32_t dppMhz)
{
	if (noRel)
		return kStaleOff;
	const bool high = dispMhz > kStaleMhz || dppMhz > kStaleMhz;
	if (!high)
		return kStaleNone;
	return needsRaise(live, pclkKhz) ? kStaleAdopt : kStaleRelease;
}

const char *staleName(int a)
{
	switch (a) {
	case kStaleNone: return "none";
	case kStaleRelease: return "release";
	case kStaleAdopt: return "adopt";
	case kStaleOff: return "off:-rdna3-nodalrel";
	default: return "?";
	}
}

int releaseBoth(const RegIo &io, const Mailbox &mb, State *st, int *rcDisp, int *rcDpp)
{
	const int a = send(io, mb, kMsgSetHardMinByFreq, hardMinArg(kClkDispclk, 0), true, st);
	const int b = send(io, mb, kMsgSetHardMinByFreq, hardMinArg(kClkDppclk, 0), true, st);
	if (rcDisp) *rcDisp = a;
	if (rcDpp) *rcDpp = b;
	return a != kOk ? a : b;
}

void buildWmTable(uint32_t out[kWmTableDwords])
{
	for (uint32_t i = 0; i < kWmTableDwords; i++) out[i] = 0;
	static const uint8_t kFlags[4] = {0, 0, 1, 2};   // CLOCK_RANGE, CLOCK_RANGE, DUMMY_PSTATE, MALL
	for (uint32_t i = 0; i < 4; i++) out[i] = i | (static_cast<uint32_t>(kFlags[i]) << 8);
}

int sendWmTable(const RegIo &io, const Mailbox &mb, State *st, int rc[3])
{
	int dummy[3];
	int *r = rc ? rc : dummy;
	r[0] = r[1] = r[2] = kErrArgs;
	if (!st || !wmAddrOk(st->wmMc))
		return kErrArgs;
	r[0] = send(io, mb, kMsgSetDalDramAddrHigh, static_cast<uint32_t>(st->wmMc >> 32), false, st);
	if (r[0] != kOk)
		return r[0];
	r[1] = send(io, mb, kMsgSetDalDramAddrLow, static_cast<uint32_t>(st->wmMc), false, st);
	if (r[1] != kOk)
		return r[1];
	r[2] = send(io, mb, kMsgTransferTableDram2Smu, kTableWatermarks, false, st);
	return r[2];
}

}  // namespace dal
}  // namespace rdna3
