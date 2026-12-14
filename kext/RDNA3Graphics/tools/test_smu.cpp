// SPDX-License-Identifier: MIT
// Host tests for amd/smu13_setup (Phase 2.3): runtime-DB probe + SMU 13.0.0 setup sequence against a mailbox simulator.
#include <cstdio>
#include <cstring>
#include <vector>

#include "amd/n48n_abi.h"
#include "amd/smu13_dal.hpp"
#include "amd/smu13_pin.hpp"
#include "amd/smu13_setup.hpp"

using namespace rdna3;
using namespace rdna3::smu13;

static int g_pass, g_fail;
#define CHECK(c)                                                                     \
	do {                                                                             \
		if (c) g_pass++;                                                             \
		else { g_fail++; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
	} while (0)

// ---------------- mailbox simulator ----------------
constexpr uint32_t kMsg = 0x16282, kArg = 0x16292, kResp = 0x1629A;   // arbitrary distinct dwords
struct Sent { uint32_t msg, param; };
struct MbSim {
	uint32_t regs[4] = {};   // 0 msg, 1 arg, 2 resp
	std::vector<Sent> sent;
	uint32_t failMsg = 0;        // respond with failResp to this message
	uint32_t failResp = kRespCmdFail;
	uint32_t hangMsg = 0;        // never respond to this message
	uint32_t featLo = 0, featHi = 0;   // GetRunning* output; changes after EnableAll
	uint32_t afterLo = 0x71ffffff, afterHi = 0x0003ebb8;
	unsigned writes = 0, strayWrites = 0;   // strayWrites: a dword other than the main mailbox
	// Stage R: GetDpmFreqByIndex answers (clk -> levels); 0xff -> the count
	uint32_t dpm[4][16] = {{}, {}, {96, 456, 772, 1249}, {800, 1000, 1200, 1400}};
	uint32_t dpmN[4] = {0, 0, 4, 4};
	uint32_t dpmFlag = 0x80000000u;   // PMFW's bit 31 on the frequency answer (Linux masks it)
	static int idx(uint32_t dw) { return dw == kMsg ? 0 : dw == kArg ? 1 : dw == kResp ? 2 : 3; }
};
static uint32_t sim_r(void *c, uint32_t dw) { return static_cast<MbSim *>(c)->regs[MbSim::idx(dw)]; }
static void sim_w(void *c, uint32_t dw, uint32_t v)
{
	MbSim *s = static_cast<MbSim *>(c);
	s->writes++;
	if (MbSim::idx(dw) == 3)
		s->strayWrites++;
	s->regs[MbSim::idx(dw)] = v;
	if (dw != kMsg)
		return;
	const uint32_t param = s->regs[1];
	s->sent.push_back({v, param});
	if (v == s->hangMsg)
		return;   // RESP stays 0
	if (v == s->failMsg) {
		s->regs[2] = s->failResp;
		return;
	}
	uint32_t out = param;
	if (v == kMsgGetRunningSmuFeaturesLow) out = s->featLo;
	if (v == kMsgGetRunningSmuFeaturesHigh) out = s->featHi;
	if (v == kMsgEnableAllSmuFeatures) { s->featLo = s->afterLo; s->featHi = s->afterHi; }
	if (v == kMsgGetDpmFreqByIndex) {
		const uint32_t clk = (param >> 16) & 3, l = param & 0xffff;
		out = l == 0xff ? s->dpmN[clk] : (l < 16 ? (s->dpm[clk][l] | s->dpmFlag) : 0);
	}
	if (v == kMsgSetHardMinByFreq || v == kMsgOverridePcieParameters || v == kMsgTransferTableSmu2Dram)
		out = 0;
	s->regs[1] = out;
	s->regs[2] = kRespOk;
}
static void sim_ud(void *, uint32_t) {}
static void sim_md(void *, uint32_t) {}

static RegIo io_of(MbSim &s)
{
	RegIo io{};
	io.ctx = &s;
	io.rreg = sim_r;
	io.wreg = sim_w;
	io.udelay = sim_ud;
	io.mdelay = sim_md;
	return io;
}
static const Mailbox kMb{kMsg, kArg, kResp};
static const SetupPlan kPlan{0x8000600000ull, 0x8000620000ull, 2000};

static void test_allowlist()
{
	// approved set
	CHECK(isSetupAllowed(kMsgGetRunningSmuFeaturesLow, 0));
	CHECK(isSetupAllowed(kMsgGetRunningSmuFeaturesHigh, 0));
	CHECK(isSetupAllowed(kMsgSetDriverDramAddrHigh, 0x80));
	CHECK(isSetupAllowed(kMsgSetDriverDramAddrLow, 0x600000));
	CHECK(isSetupAllowed(kMsgSetToolsDramAddrHigh, 0x80));
	CHECK(isSetupAllowed(kMsgSetToolsDramAddrLow, 0x620000));
	CHECK(isSetupAllowed(kMsgTransferTableSmu2Dram, kTableComboPptable));
	CHECK(isSetupAllowed(kMsgRunDcBtc, 0));
	CHECK(isSetupAllowed(kMsgEnableAllSmuFeatures, 0));
	CHECK(isSetupAllowed(kMsgDisallowGfxOff, 0));
	// parameter rules
	CHECK(!isSetupAllowed(kMsgTransferTableSmu2Dram, 0));          // PPTABLE
	CHECK(!isSetupAllowed(kMsgTransferTableSmu2Dram, 5));          // SMU_METRICS
	CHECK(!isSetupAllowed(kMsgTransferTableSmu2Dram, 0x10001));    // argument != 0
	CHECK(!isSetupAllowed(kMsgEnableAllSmuFeatures, 1));
	CHECK(!isSetupAllowed(kMsgDisallowGfxOff, 1));
	CHECK(!isSetupAllowed(kMsgRunDcBtc, 1));
	// never: masks, Dram2Smu, PCIe override, DPM freq, PPT, AllowGfxOff, disable/reset/unload/BACO, Test, version (query set)
	const uint32_t never[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x13, 0x14, 0x15, 0x16,
	                          0x17, 0x19, 0x1A, 0x1B, 0x1C, 0x20, 0x21, 0x22, 0x23, 0x24, 0x28, 0x2E, 0x2F, 0x32,
	                          0x3C, 0x4F, 0x00, 0xFFFFFFFF};
	for (uint32_t m : never)
		CHECK(!isSetupAllowed(m, 0));
	// the query-only runtime set is unchanged
	CHECK(isAllowed(kMsgGetSmuVersion) && isAllowed(kMsgGetDriverIfVersion));
	CHECK(!isAllowed(kMsgEnableAllSmuFeatures) && !isAllowed(kMsgRunDcBtc));
	// a refused message writes nothing
	MbSim s;
	RegIo io = io_of(s);
	MsgResult r{};
	CHECK(sendSetupMsg(io, kMb, 0x20, 0x00010406, 0, &r) == kErrNotAllowed && s.writes == 0 && s.sent.empty());
	CHECK(sendSetupMsg(io, kMb, kMsgTransferTableSmu2Dram, 0, 0, &r) == kErrNotAllowed && s.writes == 0);
	CHECK(sendMsg(io, kMb, kMsgEnableAllSmuFeatures, 0, 0, &r) == kErrNotAllowed && s.writes == 0);
}

// task 030: UCLK / FCLK unpin (hard min 0) and re-pin on the main mailbox
static void test_unpin()
{
	// exhaustive over message ids x parameters: only SetHardMinByFreq (UCLK|FCLK << 16) | 0
	unsigned ok = 0;
	for (uint32_t m = 0; m < 0x60; m++)
		for (uint32_t clk = 0; clk < 16; clk++)
			for (uint32_t mhz : {0u, 1u, 96u, 1249u, 0xffffu}) {
				const uint32_t p = (clk << 16) | mhz;
				const bool want = m == kMsgSetHardMinByFreq && (clk == kClkUclk || clk == kClkFclk) && mhz == 0;
				CHECK(isUnpinAllowed(m, p) == want);
				ok += want;
				// a pin never carries 0, an unpin never a frequency: the two rules never overlap
				CHECK(!(isUnpinAllowed(m, p) && isPinAllowed(m, p)));
			}
	CHECK(ok == 2);
	CHECK(!isUnpinAllowed(kMsgSetHardMinByFreq, 0x00080000u));   // DISPCLK is the DAL mailbox's, never here
	MbSim s;
	s.regs[2] = kRespOk;   // previous message finished
	RegIo io = io_of(s);
	MsgResult r{};
	CHECK(sendUnpin(io, kMb, kClkUclk, 1000, &r) == kOk && s.sent.size() == 1);
	if (s.sent.size() != 1)
		return;
	CHECK(s.sent[0].msg == kMsgSetHardMinByFreq && s.sent[0].param == 0x00020000u);
	CHECK(sendUnpin(io, kMb, kClkFclk, 1000, &r) == kOk && s.sent.size() == 2 && s.sent[1].param == 0x00030000u);
	CHECK(sendRepin(io, kMb, kClkUclk, 1249, 1000, &r) == kOk && s.sent[2].param == 0x000204E1u);
	CHECK(sendRepin(io, kMb, kClkFclk, 2301, 1000, &r) == kOk && s.sent[3].param == 0x000308FDu);
	const unsigned w = s.writes;
	CHECK(sendUnpin(io, kMb, 8, 1000, &r) == kErrNotAllowed && s.writes == w);         // DISPCLK
	CHECK(sendUnpin(io, kMb, 11, 1000, &r) == kErrNotAllowed && s.writes == w);        // DCFCLK
	CHECK(sendRepin(io, kMb, kClkUclk, 0, 1000, &r) == kErrNotAllowed && s.writes == w);   // a re-pin is never 0
	CHECK(sendRepin(io, kMb, 8, 521, 1000, &r) == kErrNotAllowed && s.writes == w);
}

static void test_happy()
{
	MbSim s;
	s.regs[2] = kRespOk;   // previous message finished
	RegIo io = io_of(s);
	SetupResult res{};
	CHECK(runSetup(io, kMb, kPlan, &res) == kSetupOk);
	CHECK(res.status == kSetupOk && res.failedStep == -1 && res.count == 12);
	const Sent exp[12] = {{0x0C, 0}, {0x0D, 0}, {0x0E, 0x80}, {0x0F, 0x00600000}, {0x10, 0x80}, {0x11, 0x00620000},
	                      {0x12, 1}, {0x36, 0}, {0x06, 0}, {0x0C, 0}, {0x0D, 0}, {0x29, 0}};
	CHECK(s.sent.size() == 12);
	for (unsigned i = 0; i < 12 && i < s.sent.size(); i++) {
		CHECK(s.sent[i].msg == exp[i].msg);
		CHECK(s.sent[i].param == exp[i].param);
		CHECK(res.steps[i].msg == exp[i].msg && res.steps[i].param == exp[i].param);
		CHECK(res.steps[i].r.status == kOk && res.steps[i].r.resp == kRespOk && res.steps[i].r.writes == 3);
	}
	CHECK(res.before && res.featuresBefore == 0);
	CHECK(res.after && res.featuresAfter == 0x0003ebb871ffffffull);
	CHECK(res.comboTransferred && res.featuresEnabled && res.gfxOffDisallowed);
	CHECK(s.writes == 36);
	CHECK(std::strcmp(res.steps[8].name, "EnableAllSmuFeatures") == 0);
	CHECK(std::strcmp(setupStatusName(res.status), "ok") == 0);
}

static void test_failures()
{
	// fail-fast at each step: nothing after the failing message is sent
	const uint32_t order[12] = {0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x36, 0x06, 0x0C, 0x0D, 0x29};
	const unsigned firstIdx[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 0, 1, 11};   // GetRunning* fail first at 0/1
	for (unsigned k = 0; k < 12; k++) {
		if (k == 9 || k == 10)
			continue;   // same message ids as 0/1
		MbSim s;
		s.regs[2] = kRespOk;
		s.failMsg = order[k];
		RegIo io = io_of(s);
		SetupResult res{};
		CHECK(runSetup(io, kMb, kPlan, &res) == kSetupErrMsg);
		CHECK(res.failedStep == (int)firstIdx[k]);
		CHECK(res.count == firstIdx[k] + 1 && s.sent.size() == firstIdx[k] + 1);
		CHECK(res.steps[res.failedStep].r.status == kErrResponse && res.steps[res.failedStep].r.resp == kRespCmdFail);
		CHECK(res.featuresEnabled == (firstIdx[k] > 8));
		CHECK(!res.gfxOffDisallowed);
	}
	// RunDcBtc rejected (prereq) -> EnableAll never sent
	{
		MbSim s;
		s.regs[2] = kRespOk;
		s.failMsg = kMsgRunDcBtc;
		s.failResp = kRespCmdBadPrereq;
		RegIo io = io_of(s);
		SetupResult res{};
		runSetup(io, kMb, kPlan, &res);
		bool enableSent = false;
		for (auto &x : s.sent) enableSent |= x.msg == kMsgEnableAllSmuFeatures;
		CHECK(!enableSent && res.steps[res.failedStep].r.resp == kRespCmdBadPrereq);
	}
	// EnableAll hangs -> timeout, stop
	{
		MbSim s;
		s.regs[2] = kRespOk;
		s.hangMsg = kMsgEnableAllSmuFeatures;
		RegIo io = io_of(s);
		SetupResult res{};
		CHECK(runSetup(io, kMb, kPlan, &res) == kSetupErrMsg);
		CHECK(res.failedStep == 8 && res.steps[8].r.status == kErrTimeout && s.sent.size() == 9);
		CHECK(!res.featuresEnabled && !res.after);
	}
	// SMU busy before the first message (RESP 0) -> nothing written
	{
		MbSim s;
		RegIo io = io_of(s);
		SetupResult res{};
		CHECK(runSetup(io, kMb, kPlan, &res) == kSetupErrMsg);
		CHECK(res.failedStep == 0 && res.steps[0].r.status == kErrPreBusy && s.writes == 0);
	}
	// bad plans: nothing sent
	const SetupPlan bad[] = {{0, 0x8000620000ull, 0}, {0x8000600000ull, 0, 0}, {0x8000600800ull, 0x8000620000ull, 0},
	                         {0x8000600000ull, 0x8000620004ull, 0}, {0x8000600000ull, 0x8000600000ull, 0}};
	for (const SetupPlan &p : bad) {
		MbSim s;
		s.regs[2] = kRespOk;
		RegIo io = io_of(s);
		SetupResult res{};
		CHECK(runSetup(io, kMb, p, &res) == kSetupErrArgs && s.writes == 0 && res.count == 0);
	}
	{
		MbSim s;
		RegIo io = io_of(s);
		SetupResult res{};
		const Mailbox noMb{0, kArg, kResp};
		CHECK(runSetup(io, noMb, kPlan, &res) == kSetupErrArgs && s.writes == 0);
		CHECK(runSetup(io, kMb, kPlan, nullptr) == kSetupErrArgs);
		RegIo none{};
		CHECK(runSetup(none, kMb, kPlan, &res) == kSetupErrArgs);
	}
}

// ---------------- runtime DB ----------------
struct Vram {
	std::vector<uint8_t> mem;
	uint64_t base;
	bool failAll = false;
	uint64_t failAt = ~0ull;
};
static bool vread(void *c, uint64_t off, void *dst, uint32_t len)
{
	Vram *v = static_cast<Vram *>(c);
	if (v->failAll || (off <= v->failAt && v->failAt < off + len))
		return false;
	if (off < v->base || off + len > v->base + v->mem.size())
		return false;
	std::memcpy(dst, &v->mem[off - v->base], len);
	return true;
}
static void put16(Vram &v, uint64_t off, uint16_t x) { std::memcpy(&v.mem[off - v.base], &x, 2); }
static void put32(Vram &v, uint64_t off, uint32_t x) { std::memcpy(&v.mem[off - v.base], &x, 4); }

constexpr uint64_t kPos = 0x5FF000000ull - kRuntimeDbOffsetFromTop;   // 24560 MiB board
static Vram makeDb(uint32_t scpm, uint16_t count = 3, uint32_t scpmIdx = 2, uint16_t entSize = 4)
{
	Vram v;
	v.base = kPos;
	v.mem.assign(0x1000, 0);
	put16(v, kPos, kRuntimeDbCookie);
	put16(v, kPos + 2, 0x0100);
	put16(v, kPos + 4, count);
	for (uint16_t i = 0; i < count; i++) {
		const uint64_t e = kPos + 8 + i * 8ull;
		const uint32_t type = i == scpmIdx ? kRuntimeEntryPptableErrStatus : (i == 0 ? 5u : 2u);
		put32(v, e, type);
		put16(v, e + 4, (uint16_t)(0x400 + i * 0x40));
		put16(v, e + 6, i == scpmIdx ? entSize : 0x20);
	}
	if (scpmIdx < count)
		put32(v, kPos + 0x400 + scpmIdx * 0x40, scpm);
	return v;
}

static void test_runtime_db()
{
	CHECK(kPos == 0x5FEF00000ull);   // mc_vram_size (RCC_CONFIG_MEMSIZE 24560 MiB) - 1 MiB
	for (uint32_t st : {kScpmDisable, kScpmEnable, kScpmEnableWithErr}) {
		Vram v = makeDb(st);
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, &db) == kDbOk);
		CHECK(db.scpmStatus == st && db.cookie == 0x0ED5 && db.version == 0x0100 && db.entryCount == 3);
		CHECK(db.entryOff == 0x480 && db.entrySize == 4 && db.types[0] == 5 && db.types[2] == 6 && db.rawOk);
		CHECK(db.entryRawOk && db.entryRaw[0] == st && linuxScpmEnabled(db) == (st != kScpmDisable));
	}
	CHECK(std::strcmp(scpmName(1), "SCPM_ENABLE") == 0 && std::strcmp(scpmName(7), "SCPM_?") == 0);
	{   // hardware value seen on boot 0 of task 014: Linux semantics say enabled, the approved gate (== 1) says no
		Vram v = makeDb(0x40000000u);
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, &db) == kDbOk && db.scpmStatus == 0x40000000u);
		CHECK(linuxScpmEnabled(db) && db.scpmStatus != kScpmEnable && std::strcmp(scpmName(db.scpmStatus), "SCPM_?") == 0);
		RuntimeDb none{};
		CHECK(!linuxScpmEnabled(none));
	}
	{   // first entry matches
		Vram v = makeDb(kScpmEnable, 1, 0);
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, &db) == kDbOk && db.scpmStatus == 1);
	}
	{   // no cookie (e.g. the other candidate address)
		Vram v = makeDb(kScpmEnable);
		put16(v, kPos, 0x0ED4);
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, &db) == kDbErrCookie && db.rawOk && db.raw[0] == 0x01000ED4u);
	}
	{   // entry_count >= 0x40
		Vram v = makeDb(kScpmEnable);
		put16(v, kPos + 4, 0x40);
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, &db) == kDbErrEntryCount);
	}
	{   // no PPTABLE_ERR_STATUS entry
		Vram v = makeDb(kScpmEnable, 3, 7);
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, &db) == kDbErrNoEntry);
	}
	{   // zero entries
		Vram v = makeDb(kScpmEnable, 0, 9);
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, &db) == kDbErrNoEntry);
	}
	{   // entry too small
		Vram v = makeDb(kScpmEnable, 3, 1, 2);
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, &db) == kDbErrEntrySize);
	}
	{   // read failures: header, directory entry, scpm value
		Vram v = makeDb(kScpmEnable);
		v.failAll = true;
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, &db) == kDbErrRead && !db.rawOk);
		Vram w = makeDb(kScpmEnable);
		w.failAt = kPos + 8 + 8;
		CHECK(probeRuntimeDb(VramRead{&w, vread}, kPos, &db) == kDbErrRead);
		Vram x = makeDb(kScpmEnable);
		x.failAt = kPos + 0x480;
		CHECK(probeRuntimeDb(VramRead{&x, vread}, kPos, &db) == kDbErrRead);
	}
	{   // misaligned entry offset
		Vram v = makeDb(kScpmEnable);
		put16(v, kPos + 8 + 2 * 8 + 4, 0x482);
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, &db) == kDbErrRead);
	}
	{   // bad args
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{nullptr, nullptr}, kPos, &db) == kDbErrArgs);
		Vram v = makeDb(1);
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos + 2, &db) == kDbErrArgs);
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, nullptr) == kDbErrArgs);
	}
}

static void test_gate()
{
	struct Case { uint32_t st; bool pass; } cases[] = {
	    {1, true}, {0x40000000u, true}, {0, false}, {2, false}, {0x12345678u, false}, {0x40000001u, false}, {0xFFFFFFFFu, false}};
	for (const Case &c : cases) {
		Vram v = makeDb(c.st);
		RuntimeDb db{};
		CHECK(probeRuntimeDb(VramRead{&v, vread}, kPos, &db) == kDbOk);
		CHECK(scpmGateOk(db) == c.pass);
		MbSim s;
		s.regs[2] = kRespOk;
		RegIo io = io_of(s);
		SetupResult res{};
		const int r = runGatedSetup(io, kMb, kPlan, db, &res);
		if (c.pass) {
			CHECK(r == kSetupOk && res.count == 12 && s.sent.size() == 12 && s.writes == 36);
		} else {
			CHECK(r == kSetupErrGate && res.status == kSetupErrGate && res.count == 0 && s.writes == 0 && s.sent.empty());
			CHECK(std::strcmp(setupStatusName(r), "scpm-gate-refused") == 0);
		}
	}
	// DB not ok (no cookie / no entry) -> refused even if the stale status field were 1
	{
		Vram v = makeDb(kScpmEnable);
		put16(v, kPos, 0x1234);
		RuntimeDb db{};
		probeRuntimeDb(VramRead{&v, vread}, kPos, &db);
		db.scpmStatus = 1;
		MbSim s;
		s.regs[2] = kRespOk;
		RegIo io = io_of(s);
		SetupResult res{};
		CHECK(!scpmGateOk(db) && runGatedSetup(io, kMb, kPlan, db, &res) == kSetupErrGate && s.writes == 0);
		RuntimeDb none{};
		none.scpmStatus = 1;
		CHECK(!scpmGateOk(none));
		CHECK(runGatedSetup(io, kMb, kPlan, none, nullptr) == kSetupErrArgs && s.writes == 0);
	}
}

#include "test_smu_pin.inc"

#include "test_smu_dal.inc"

int main()
{
	test_allowlist();
	test_happy();
	test_failures();
	test_runtime_db();
	test_gate();
	test_pin();
	test_dal();
	test_dal_stale();
	test_unpin();
	test_dal_lowpower();
	std::printf("test_smu: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
