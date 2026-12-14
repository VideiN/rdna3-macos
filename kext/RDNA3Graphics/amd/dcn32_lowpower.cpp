// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 030: the b15 low-power idle recipe and its underflow watchdog. See amd/dcn32_lowpower.hpp.
// After Vermilion tools/phxctl/b15_boot.sh / dalwm.sh / uclk.sh / dal.sh (MIT) and Linux amdgpu dcn32_clk_mgr.c /
// dcn32_hubbub.c / dcn_3_2_0_sh_mask.h (MIT, Copyright Advanced Micro Devices, Inc.). See THIRD_PARTY_NOTICES.md.
#include "amd/dcn32_lowpower.hpp"

namespace rdna3 {
namespace lowpower {

namespace {
bool streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

void wr(const Hooks &h, Status *st, uint32_t dw, uint32_t v)
{
	h.wr(h.c, dw, v);
	st->writes++;
}

// stutter forced off first (the display's own safety), then the FCLK switch permission, then the clock pins back
void safe(const Hooks &h, const Regs &r, Status *st)
{
	if (st->stutterAllowed) {
		const uint32_t v = h.rd(h.c, r.dramState);
		wr(h, st, r.dramState, (v & ~kDramLowMask) | (kDramForcedOff & kDramLowMask));
		st->dramAfter = h.rd(h.c, r.dramState);
		if ((st->dramAfter & kDramLowMask) != (kDramForcedOff & kDramLowMask))
			st->safeFails++;
		st->stutterAllowed = false;
	}
	if (st->fclkSwitchAllow) {
		if (!h.fclkSwitch(h.c, false))
			st->safeFails++;
		st->fclkSwitchAllow = false;
	}
	if (st->uclkUnpinned || st->fclkUnpinned) {
		if (!h.repin(h.c))
			st->safeFails++;
		st->uclkUnpinned = st->fclkUnpinned = false;
	}
}

bool underflow(uint32_t odm, uint32_t hubp) { return (odm & kOdmUnderflow) || (hubp & kHubpUnderflow); }

int refuse(Status *st, const char *why)
{
	st->state = kRefused;
	st->why = why;
	return kRefused;
}
}  // namespace

const char *levelName(int l)
{
	switch (l) {
	case kOff: return "off";
	case kStutter: return "stutter";
	case kUclk: return "uclk";
	case kFull: return "full";
	default: return "?";
	}
}

int parseLevel(bool present, const char *value)
{
	if (!present)
		return kOff;
	if (!value || !*value || streq(value, "full") || streq(value, "1"))
		return kFull;
	if (streq(value, "stutter"))
		return kStutter;
	if (streq(value, "uclk"))
		return kUclk;
	return kOff;   // an unknown value never turns anything on
}

int levelFromCmdline(const char *line)
{
	if (!line)
		return kOff;
	static const char kName[] = "rdna3-lowpower";
	const uint32_t n = sizeof(kName) - 1;
	int level = kOff;
	const char *p = line;
	while (*p) {
		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p)
			break;
		const char *tok = p;
		while (*p && *p != ' ' && *p != '\t')
			p++;
		const uint32_t len = static_cast<uint32_t>(p - tok);
		const bool dash = *tok == '-';
		const char *name = dash ? tok + 1 : tok;
		const uint32_t nlen = dash ? len - 1 : len;
		bool same = nlen >= n;
		for (uint32_t i = 0; same && i < n; i++)
			same = name[i] == kName[i];
		if (!same)
			continue;
		if (nlen == n) {   // the bare name: only the dash flag means something
			if (dash)
				level = kFull;
			continue;
		}
		if (name[n] != '=')
			continue;      // "-rdna3-lowpowerx": another argument
		char v[16];
		uint32_t k = 0;
		const char *q = name + n + 1;
		while (q < p && k < sizeof(v) - 1)
			v[k++] = *q++;
		v[k] = 0;
		level = q < p ? kOff : parseLevel(true, v);   // a value longer than any name: off
		if (!k)
			level = kOff;   // "rdna3-lowpower=": off
	}
	return level;
}

bool regsFrom(const dcn32::Regs &d, Regs *out)
{
	*out = Regs{};
	const dcn32::Reg want[5] = {dcn32::DCHUBBUB_ARB_DRAM_STATE_CNTL, dcn32::DCHUBBUB_GLOBAL_TIMER_CNTL,
	                            dcn32::ODM0_OPTC_INPUT_GLOBAL_CONTROL, dcn32::HUBP0_DCHUBP_CNTL, dcn32::DCHUBBUB_DET0_CTRL};
	uint32_t v[5];
	for (int i = 0; i < 5; i++) {
		v[i] = d.dw[want[i]];
		if (!v[i] || v[i] != dcn32::goldenDw(want[i]))
			return false;
	}
	*out = Regs{v[0], v[1], v[2], v[3], v[4]};
	return true;
}

int enable(const Hooks &h, const Regs &r, const Pre &p, int level, Status *st)
{
	*st = Status{};
	st->level = level;
	if (level <= kOff || level > kFull)
		return st->state;   // inactive: nothing read, nothing written
	if (!h.rd || !h.wr || !h.delayUs || !h.dalWm || !h.unpinUclk || !h.unpinFclk || !h.fclkSwitch || !h.repin ||
	    !r.dramState || !r.globalTimer || !r.odmGlobal || !r.hubpCntl || !r.det0)
		return refuse(st, "refused:arguments");
	// 0: prerequisites
	if (!p.live)
		return refuse(st, "refused:stage-e-not-live");
	if (!p.wmSet)
		return refuse(st, "refused:watermarks-not-written");
	if (!p.ttuOk)
		return refuse(st, "refused:min-ttu-vblank");
	if (h.rd(h.c, r.globalTimer) != kTimer50Mhz)
		return refuse(st, "refused:global-timer");
	st->dramBefore = h.rd(h.c, r.dramState);
	st->dramAfter = st->dramBefore;
	if (st->dramBefore != kDramForcedOff)
		return refuse(st, "refused:dram-state");
	st->det0 = h.rd(h.c, r.det0) & 0x1fu;
	if (st->det0 != kDetSegments)
		return refuse(st, "refused:det0");
	const uint32_t odm = h.rd(h.c, r.odmGlobal), hubp = h.rd(h.c, r.hubpCntl);
	wr(h, st, r.odmGlobal, odm | kOdmUnderflowClear);
	wr(h, st, r.hubpCntl, hubp | kHubpUnderflowClear);
	wr(h, st, r.odmGlobal, odm & ~kOdmUnderflowClear);
	wr(h, st, r.hubpCntl, hubp & ~kHubpUnderflowClear);
	for (uint32_t t = 0; t < kQuietUs; t += kQuietStepUs) {
		h.delayUs(h.c, kQuietStepUs);
		if (underflow(h.rd(h.c, r.odmGlobal), h.rd(h.c, r.hubpCntl)))
			return refuse(st, "refused:underflow-before");
	}
	// 1: the WATERMARKS table to the PMFW; any failure: nothing more is written
	if (!h.dalWm(h.c))
		return refuse(st, "refused:dalwm");
	st->dalwmOk = true;
	// 2: stutter allowed
	wr(h, st, r.dramState, (st->dramBefore & ~kDramLowMask) | (kDramAllow & kDramLowMask));
	st->stutterAllowed = true;
	st->dramAfter = h.rd(h.c, r.dramState);
	if (st->dramAfter != kDramAllow) {
		safe(h, r, st);
		return refuse(st, "refused:stutter-readback");
	}
	// 3 / 4: the clocks (one knob more per level)
	if (level >= kUclk) {
		st->uclkUnpinned = true;   // safe() re-pins even when the PMFW answered badly
		if (!h.unpinUclk(h.c)) {
			safe(h, r, st);
			return refuse(st, "refused:unpin-uclk");
		}
	}
	if (level >= kFull) {
		st->fclkUnpinned = true;
		if (!h.unpinFclk(h.c)) {
			safe(h, r, st);
			return refuse(st, "refused:unpin-fclk");
		}
		st->fclkSwitchAllow = true;
		if (!h.fclkSwitch(h.c, true)) {
			safe(h, r, st);
			return refuse(st, "refused:fclk-switch-allow");
		}
	}
	st->state = kActive;
	st->why = "active";
	return kActive;
}

bool tick(const Hooks &h, const Regs &r, Status *st, uint64_t nowMs)
{
	if (st->state != kActive)
		return false;
	st->watchSamples++;
	const uint32_t odm = h.rd(h.c, r.odmGlobal), hubp = h.rd(h.c, r.hubpCntl);
	if (!underflow(odm, hubp))
		return false;
	st->underflowHits++;
	st->underflowOdm = odm;
	st->underflowHubp = hubp;
	st->fallbackMs = nowMs;
	safe(h, r, st);
	st->fallbackCount++;
	st->state = kFallback;
	st->why = "fallback:underflow";
	return true;
}

void undo(const Hooks &h, const Regs &r, Status *st, const char *why)
{
	if (st->state == kActive || st->stutterAllowed || st->fclkSwitchAllow || st->uclkUnpinned || st->fclkUnpinned)
		safe(h, r, st);
	if (st->state == kActive) {
		st->state = kStopped;
		st->why = why ? why : "stopped";
	}
}

}  // namespace lowpower
}  // namespace rdna3
