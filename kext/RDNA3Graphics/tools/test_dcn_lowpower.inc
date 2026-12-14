// SPDX-License-Identifier: MIT
// test_dcn: task 030 — amd/dcn32_lowpower (b15 low-power recipe + underflow watchdog) against a simulator that records
// every register write and hook call in order. Included by tools/test_dcn.cpp (CHECK via LCHECK).
#include "amd/dcn32_lowpower.hpp"

#define LCHECK(c) CHECK(c, "%s", "lowpower")

namespace lptest {
namespace L = rdna3::lowpower;
constexpr L::Regs kR{0x39BC, 0x3A9D, 0x4F8A, 0x3AB3, 0x397B};
struct LSim {
	uint32_t dram = 0x1002, timer = 0x1002, odm = 0x00000100, hubp = 0x000f0002, det0 = 0x0909;
	bool dramStuck = false;        // the ARB write does not stick
	bool odmSticky = false;        // an underflow the clear cannot remove (before-enable test)
	int underflowAt = -1;          // tick index at which the OPTC0 underflow appears
	bool hubpHit = false;
	bool okWm = true, okUclk = true, okFclk = true, okSwitch = true, okRepin = true;
	std::vector<std::string> ev;   // "w <dw> <v>", "dalwm", "unpin-uclk", "unpin-fclk", "fclk 1", "fclk 0", "repin"
	unsigned writes = 0, stray = 0, delays = 0, ticks = 0;
};
uint32_t rd(void *c, uint32_t dw)
{
	LSim *s = static_cast<LSim *>(c);
	if (dw == kR.dramState) return s->dram;
	if (dw == kR.globalTimer) return s->timer;
	if (dw == kR.odmGlobal) return s->odm;
	if (dw == kR.hubpCntl) return s->hubp;
	if (dw == kR.det0) return s->det0;
	s->stray++;
	return 0;
}
void wr(void *c, uint32_t dw, uint32_t v)
{
	LSim *s = static_cast<LSim *>(c);
	s->writes++;
	char b[48];
	std::snprintf(b, sizeof(b), "w %x %x", dw, v);
	s->ev.push_back(b);
	if (dw == kR.dramState) {
		if (!s->dramStuck) s->dram = v;
	} else if (dw == kR.odmGlobal) {
		if ((v & L::kOdmUnderflowClear) && !s->odmSticky) s->odm &= ~L::kOdmUnderflow;
		s->odm = (s->odm & L::kOdmUnderflow) | (v & ~(L::kOdmUnderflow | L::kOdmUnderflowClear));
	} else if (dw == kR.hubpCntl) {
		if (v & L::kHubpUnderflowClear) s->hubp &= ~L::kHubpUnderflow;
		s->hubp = (s->hubp & L::kHubpUnderflow) | (v & ~(L::kHubpUnderflow | L::kHubpUnderflowClear));
	} else {
		s->stray++;
	}
}
void dl(void *c, uint32_t) { static_cast<LSim *>(c)->delays++; }
bool hWm(void *c) { static_cast<LSim *>(c)->ev.push_back("dalwm"); return static_cast<LSim *>(c)->okWm; }
bool hUu(void *c) { static_cast<LSim *>(c)->ev.push_back("unpin-uclk"); return static_cast<LSim *>(c)->okUclk; }
bool hUf(void *c) { static_cast<LSim *>(c)->ev.push_back("unpin-fclk"); return static_cast<LSim *>(c)->okFclk; }
bool hSw(void *c, bool a)
{
	static_cast<LSim *>(c)->ev.push_back(a ? "fclk 1" : "fclk 0");
	return static_cast<LSim *>(c)->okSwitch;
}
bool hRp(void *c) { static_cast<LSim *>(c)->ev.push_back("repin"); return static_cast<LSim *>(c)->okRepin; }
L::Hooks hooks(LSim &s) { return L::Hooks{&s, rd, wr, dl, hWm, hUu, hUf, hSw, hRp}; }
const L::Pre kPre{true, true, true};
// the events after the clears (4 underflow-clear writes come first)
std::vector<std::string> after(const LSim &s, size_t from) { return std::vector<std::string>(s.ev.begin() + from, s.ev.end()); }
bool has(const std::vector<std::string> &v, const std::string &x)
{
	for (const auto &e : v)
		if (e == x) return true;
	return false;
}
size_t pos(const std::vector<std::string> &v, const std::string &x)
{
	for (size_t i = 0; i < v.size(); i++)
		if (v[i] == x) return i;
	return ~size_t(0);
}
}  // namespace lptest

static void testLowPower()
{
	using namespace lptest;
	// boot-arg parsing: absent = off, bare = full, the three names, junk = off
	LCHECK(L::parseLevel(false, "full") == L::kOff);
	LCHECK(L::parseLevel(true, nullptr) == L::kFull && L::parseLevel(true, "") == L::kFull);
	LCHECK(L::parseLevel(true, "stutter") == L::kStutter && L::parseLevel(true, "uclk") == L::kUclk);
	LCHECK(L::parseLevel(true, "full") == L::kFull && L::parseLevel(true, "bogus") == L::kOff);
	LCHECK(L::parseLevel(true, "stutterx") == L::kOff && L::parseLevel(true, "uclkfull") == L::kOff);
	// the raw boot-args line (XNU drops "=value" of a dash flag: the kext reads the token itself)
	struct C {
		const char *line;
		int want;
	};
	const C cl[] = {
	    {nullptr, L::kOff},
	    {"", L::kOff},
	    {"-v keepsyms=1 serial=3", L::kOff},
	    {"-v -rdna3-lowpower", L::kFull},
	    {"-rdna3-lowpower -v", L::kFull},
	    {"-v -rdna3-lowpower=stutter -rdna3-noautoboot", L::kStutter},
	    {"-rdna3-lowpower=uclk", L::kUclk},
	    {"-rdna3-lowpower=full", L::kFull},
	    {"rdna3-lowpower=stutter", L::kStutter},
	    {"rdna3-lowpower", L::kOff},              // a bare non-dash name is not a flag
	    {"-rdna3-lowpower=", L::kOff},
	    {"-rdna3-lowpower=bogus", L::kOff},
	    {"-rdna3-lowpower=stutterstutterstutter", L::kOff},
	    {"-rdna3-lowpowerx", L::kOff},
	    {"-rdna3-lowpowerx=full", L::kOff},
	    {"-xrdna3-lowpower", L::kOff},
	    {"--rdna3-lowpower", L::kOff},
	    {"-rdna3-low", L::kOff},
	    {"-rdna3-lowpower=uclk -rdna3-lowpower=stutter", L::kStutter},   // the last one wins
	    {"-rdna3-lowpower=stutter\t-v", L::kStutter},
	    {"rdna3-mode=native -rdna3-noautoboot -rdna3-lowpower", L::kFull},
	};
	for (const C &c : cl) LCHECK(L::levelFromCmdline(c.line) == c.want);
	// regsFrom: golden dwords only
	{
		rdna3::dcn32::Regs d{};
		for (unsigned i = 0; i < rdna3::dcn32::kNumRegs; i++) d.dw[i] = rdna3::dcn32::goldenDw(static_cast<rdna3::dcn32::Reg>(i));
		L::Regs r{};
		LCHECK(L::regsFrom(d, &r) && r.dramState == 0x39BC && r.odmGlobal == 0x4F8A && r.hubpCntl == 0x3AB3);
		d.dw[rdna3::dcn32::HUBP0_DCHUBP_CNTL]++;
		LCHECK(!L::regsFrom(d, &r) && r.dramState == 0);
	}

	// off: nothing read or written
	{
		LSim s;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, L::kOff, &st) == L::kInactive && s.ev.empty() && s.stray == 0);
		LCHECK(std::strcmp(st.why, "inactive") == 0);
		L::undo(hooks(s), kR, &st, "shutdown");
		LCHECK(s.ev.empty() && st.state == L::kInactive);
	}
	// L1 stutter: clears, 100 ms quiet, dalwm, 0x39BC 0x1000; no clock message
	{
		LSim s;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, L::kStutter, &st) == L::kActive);
		LCHECK(st.dalwmOk && st.stutterAllowed && !st.uclkUnpinned && !st.fclkUnpinned && !st.fclkSwitchAllow);
		LCHECK(st.det0 == 9 && st.dramBefore == 0x1002 && st.dramAfter == 0x1000 && s.dram == 0x1000);
		LCHECK(s.ev.size() == 6 && s.ev[4] == "dalwm" && s.ev[5] == "w 39bc 1000" && s.delays == 10 && s.stray == 0);
		LCHECK(s.ev[0] == "w 4f8a 1100" && s.ev[2] == "w 4f8a 100");   // the OPTC clear pulse, other bits kept
		// shutdown: stutter forced off, nothing else
		const size_t n = s.ev.size();
		L::undo(hooks(s), kR, &st, "stopped:shutdown");
		LCHECK(after(s, n) == std::vector<std::string>({"w 39bc 1002"}) && s.dram == 0x1002 && st.state == L::kStopped);
		LCHECK(std::strcmp(st.why, "stopped:shutdown") == 0 && !st.stutterAllowed);
	}
	// L2 uclk: + unpin-uclk; undo = stutter off, repin
	{
		LSim s;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, L::kUclk, &st) == L::kActive && st.uclkUnpinned && !st.fclkUnpinned);
		LCHECK(s.ev.back() == "unpin-uclk" && !has(s.ev, "unpin-fclk") && !has(s.ev, "fclk 1"));
		const size_t n = s.ev.size();
		L::undo(hooks(s), kR, &st, "stopped:shutdown");
		LCHECK(after(s, n) == std::vector<std::string>({"w 39bc 1002", "repin"}));
	}
	// L3 full: dalwm -> stutter -> unpin uclk -> unpin fclk -> fclk 1; undo = stutter off, fclk 0, repin
	{
		LSim s;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, L::kFull, &st) == L::kActive);
		const auto v = after(s, 4);
		LCHECK(v == std::vector<std::string>({"dalwm", "w 39bc 1000", "unpin-uclk", "unpin-fclk", "fclk 1"}));
		LCHECK(st.uclkUnpinned && st.fclkUnpinned && st.fclkSwitchAllow);
		const size_t n = s.ev.size();
		L::undo(hooks(s), kR, &st, "stopped:shutdown");
		LCHECK(after(s, n) == std::vector<std::string>({"w 39bc 1002", "fclk 0", "repin"}));
		LCHECK(st.writes == 6 && st.safeFails == 0);
		// a second undo does nothing
		const size_t m = s.ev.size();
		L::undo(hooks(s), kR, &st, "again");
		LCHECK(s.ev.size() == m);
	}
	// refusals before anything is written: not live / no watermarks / TTU / timer / dram state / DET0
	struct Bad {
		L::Pre p;
		uint32_t timer, dram, det;
		const char *why;
	};
	const Bad bad[] = {
	    {{false, true, true}, 0x1002, 0x1002, 0x909, "refused:stage-e-not-live"},
	    {{true, false, true}, 0x1002, 0x1002, 0x909, "refused:watermarks-not-written"},
	    {{true, true, false}, 0x1002, 0x1002, 0x909, "refused:min-ttu-vblank"},
	    {kPre, 0x1001, 0x1002, 0x909, "refused:global-timer"},
	    {kPre, 0x0002, 0x1002, 0x909, "refused:global-timer"},
	    {kPre, 0x1002, 0x1000, 0x909, "refused:dram-state"},
	    {kPre, 0x1002, 0x1003, 0x909, "refused:dram-state"},
	    {kPre, 0x1002, 0x1002, 0x303, "refused:det0"},
	    {kPre, 0x1002, 0x1002, 0x003, "refused:det0"},
	};
	for (const Bad &b : bad)
		for (int lv = L::kStutter; lv <= L::kFull; lv++) {
			LSim s;
			s.timer = b.timer;
			s.dram = b.dram;
			s.det0 = b.det;
			L::Status st;
			LCHECK(L::enable(hooks(s), kR, b.p, lv, &st) == L::kRefused && std::strcmp(st.why, b.why) == 0);
			LCHECK(s.writes == 0 && !has(s.ev, "dalwm") && st.writes == 0);
		}
	// an underflow the clear cannot remove: refused after the clears, before the DAL table
	{
		LSim s;
		s.odm |= L::kOdmUnderflow;
		s.odmSticky = true;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, L::kFull, &st) == L::kRefused && std::strcmp(st.why, "refused:underflow-before") == 0);
		LCHECK(s.writes == 4 && !has(s.ev, "dalwm") && s.dram == 0x1002);
	}
	// a boot-time sticky that clears: accepted
	{
		LSim s;
		s.odm |= L::kOdmUnderflow;
		s.hubp |= 0x10000000u;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, L::kStutter, &st) == L::kActive);
	}
	// dalwm fails: no stutter, no unpin, nothing after it
	for (int lv = L::kStutter; lv <= L::kFull; lv++) {
		LSim s;
		s.okWm = false;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, lv, &st) == L::kRefused && std::strcmp(st.why, "refused:dalwm") == 0);
		LCHECK(s.ev.back() == "dalwm" && s.dram == 0x1002 && !st.stutterAllowed && !st.dalwmOk);
		LCHECK(!has(s.ev, "unpin-uclk") && !has(s.ev, "repin") && !has(s.ev, "fclk 0"));
	}
	// stutter readback wrong: forced back off, refused, no clock message
	{
		LSim s;
		s.dramStuck = true;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, L::kFull, &st) == L::kRefused && std::strcmp(st.why, "refused:stutter-readback") == 0);
		LCHECK(!has(s.ev, "unpin-uclk") && after(s, 5) == std::vector<std::string>({"w 39bc 1000", "w 39bc 1002"}));
	}
	// unpin UCLK fails: stutter off + repin; unpin FCLK fails: the same; switch-allow fails: stutter off, fclk 0, repin
	{
		LSim s;
		s.okUclk = false;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, L::kFull, &st) == L::kRefused && std::strcmp(st.why, "refused:unpin-uclk") == 0);
		LCHECK(after(s, 6) == std::vector<std::string>({"unpin-uclk", "w 39bc 1002", "repin"}) && s.dram == 0x1002);
	}
	{
		LSim s;
		s.okFclk = false;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, L::kFull, &st) == L::kRefused && std::strcmp(st.why, "refused:unpin-fclk") == 0);
		LCHECK(after(s, 7) == std::vector<std::string>({"unpin-fclk", "w 39bc 1002", "repin"}));
	}
	{
		LSim s;
		s.okSwitch = false;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, L::kFull, &st) == L::kRefused && std::strcmp(st.why, "refused:fclk-switch-allow") == 0);
		LCHECK(after(s, 8) == std::vector<std::string>({"fclk 1", "w 39bc 1002", "fclk 0", "repin"}));
	}

	// the watchdog: quiet ticks count samples and write nothing; the first OPTC0 hit falls back at once, in order
	for (int lv = L::kStutter; lv <= L::kFull; lv++)
		for (int which = 0; which < 2; which++) {
			LSim s;
			L::Status st;
			LCHECK(L::enable(hooks(s), kR, kPre, lv, &st) == L::kActive);
			const size_t n = s.ev.size();
			for (int i = 0; i < 25; i++) LCHECK(!L::tick(hooks(s), kR, &st, 1000 + i * 200));
			LCHECK(st.watchSamples == 25 && s.ev.size() == n);
			if (which) s.hubp |= 0x20000000u;
			else s.odm |= L::kOdmUnderflow;
			LCHECK(L::tick(hooks(s), kR, &st, 6000));
			std::vector<std::string> want = {"w 39bc 1002"};
			if (lv == L::kFull) want.push_back("fclk 0");
			if (lv >= L::kUclk) want.push_back("repin");
			LCHECK(after(s, n) == want);
			LCHECK(st.state == L::kFallback && std::strcmp(st.why, "fallback:underflow") == 0 && st.fallbackMs == 6000);
			LCHECK(st.underflowHits == 1 && st.fallbackCount == 1 && s.dram == 0x1002);
			LCHECK(which ? (st.underflowHubp & L::kHubpUnderflow) != 0 : (st.underflowOdm & L::kOdmUnderflow) != 0);
			// no retry: later ticks do nothing, undo does nothing, the state stays
			const size_t m = s.ev.size();
			for (int i = 0; i < 10; i++) LCHECK(!L::tick(hooks(s), kR, &st, 7000 + i));
			L::undo(hooks(s), kR, &st, "stopped:shutdown");
			LCHECK(s.ev.size() == m && st.state == L::kFallback && st.watchSamples == 26);
		}
	// a re-pin answering badly is counted, never retried
	{
		LSim s;
		s.okRepin = false;
		L::Status st;
		LCHECK(L::enable(hooks(s), kR, kPre, L::kUclk, &st) == L::kActive);
		s.odm |= L::kOdmUnderflow;
		LCHECK(L::tick(hooks(s), kR, &st, 1));
		LCHECK(st.safeFails == 1 && st.state == L::kFallback && s.dram == 0x1002);
	}
	// writes are only ever the three registers
	{
		LSim s;
		L::Status st;
		L::enable(hooks(s), kR, kPre, L::kFull, &st);
		s.odm |= L::kOdmUnderflow;
		L::tick(hooks(s), kR, &st, 1);
		for (const auto &e : s.ev)
			if (e[0] == 'w')
				LCHECK(e.rfind("w 39bc ", 0) == 0 || e.rfind("w 4f8a ", 0) == 0 || e.rfind("w 3ab3 ", 0) == 0);
		LCHECK(s.stray == 0);
	}
}
