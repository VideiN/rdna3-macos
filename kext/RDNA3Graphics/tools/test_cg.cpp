// SPDX-License-Identifier: MIT
// Host tests for task 026 answer 5 (Stage R-CG): the SDMA1 and GFX clock-gating register tables against
// gc_11_0_0_offset.h and the golden GC bases, the SDMA1 idle layout, sdma6::resume with ctxEmpty / noTrap, and
// gfx11cg::enable / disable (exact write order and values, RLC safe-mode timeout, refused write -> readback error).
//   test_cg [gc_11_0_0_offset.h]   default: $HOME/.cache/rdna3-ref/linux-ref/gc_11_0_0_offset.h (missing = FAIL)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "amd/cp_layout.hpp"
#include "amd/gfx11_cg.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/sdma6.hpp"

using namespace rdna3;

static int g_pass, g_fail;
#define CHECK(c)                                                                     \
	do {                                                                             \
		if (c) g_pass++;                                                             \
		else { g_fail++; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
	} while (0)

constexpr uint32_t kGcBase[2] = {0x1260, 0xA000};   // golden GC base[0], base[1] (IP discovery, test_discovery)
constexpr uint64_t kFb = 0x8000000000ull;

// ---------------- header ----------------
static std::map<std::string, std::pair<uint32_t, uint32_t>> g_hdr;   // name -> (offset, base idx)
static bool loadHeader(const char *path)
{
	FILE *f = std::fopen(path, "r");
	if (!f) return false;
	char line[512];
	std::map<std::string, uint32_t> off, idx;
	while (std::fgets(line, sizeof(line), f)) {
		char name[256];
		unsigned long v;
		if (std::sscanf(line, "#define reg%255s %li", name, (long *)&v) != 2) continue;
		std::string n(name);
		const size_t p = n.rfind("_BASE_IDX");
		if (p != std::string::npos && p + 9 == n.size()) idx[n.substr(0, p)] = (uint32_t)v;
		else off[n] = (uint32_t)v;
	}
	std::fclose(f);
	for (auto &e : off)
		if (idx.count(e.first)) g_hdr[e.first] = {e.second, idx[e.first]};
	return !g_hdr.empty();
}
static void checkTable(const regs::RegDef *d, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		auto it = g_hdr.find(d[i].name);
		const bool found = it != g_hdr.end();
		CHECK(found);
		if (!found) { std::printf("  missing in header: %s\n", d[i].name); continue; }
		CHECK(it->second.first == d[i].local && it->second.second == d[i].seg);
		CHECK(d[i].hwId == 11 && d[i].seg < 2 && kGcBase[d[i].seg] + d[i].local == d[i].expectDword);
	}
}

static void test_tables(const char *hdr)
{
	const bool ok = loadHeader(hdr);
	if (!ok) std::printf("header %s not readable\n", hdr);
	CHECK(ok);
	checkTable(regs::kSdma0RegDefs, regs::kSdma0RegCount);
	checkTable(regs::kSdma1RegDefs, regs::kSdma1RegCount);
	checkTable(regs::kGfxCgRegDefs, regs::kGfxCgRegCount);
	// SDMA1 mirrors SDMA0: + 0x600 in base[0], + 0x20 in base[1]; same names after the engine prefix
	for (unsigned i = 0; i < regs::kSdma1RegCount; i++) {
		const regs::RegDef &a = regs::kSdma0RegDefs[i], &b = regs::kSdma1RegDefs[i];
		CHECK(a.seg == b.seg && b.local == a.local + (a.seg ? 0x20u : 0x600u));
		CHECK(std::strcmp(a.name + 5, b.name + 5) == 0 && !std::strncmp(b.name, "SDMA1", 5));
	}
	// the absolute dwords Vermilion gfx_cg.sh / sdma_idle.sh write (cross-check of the derivation)
	const uint32_t vermilion[] = {0xa980, 0xec48, 0xec49, 0x21c2, 0x306a, 0x3049, 0x12bc, 0x18bc, 0xeef5};
	for (unsigned i = 0; i < regs::kGfxCgRegCount; i++) CHECK(regs::kGfxCgRegDefs[i].expectDword == vermilion[i]);
	CHECK(regs::kSdma1RegDefs[0].expectDword == 0x18e0 && regs::kSdma1RegDefs[19].expectDword == 0xf8ba);
	CHECK(!std::strcmp(regs::kGfxCgRegDefs[regs::kGfxCgReadOnlyIdx].name, "RLC_RLCS_SDMA_INT_STAT"));
	CHECK(!std::strcmp(regs::kSdma1RegDefs[regs::kSdma0ReadOnlyIdx].name, "SDMA1_STATUS_REG"));
	// no register shared between the tables and the SDMA0 table except none
	std::set<uint32_t> s;
	for (unsigned i = 0; i < regs::kSdma0RegCount; i++) s.insert(regs::kSdma0RegDefs[i].expectDword);
	for (unsigned i = 0; i < regs::kSdma1RegCount; i++) CHECK(s.insert(regs::kSdma1RegDefs[i].expectDword).second);
	for (unsigned i = 0; i < regs::kGfxCgRegCount; i++) CHECK(s.insert(regs::kGfxCgRegDefs[i].expectDword).second);
}

static sdma6::Layout sdma1Layout()
{
	sdma6::Layout l{};
	l.fbBase = kFb;
	l.ringOff = regs::kSdma1RingVramOffset;
	l.ringSize = regs::kSdma1RingSize;
	l.rptrWbOff = regs::kSdma1RptrWbVramOffset;
	l.wptrShadowOff = regs::kSdma1WptrShadowVramOffset;
	l.winLo = regs::kSdma1RegionVramOffset;
	l.winHi = regs::kSdma1RegionEnd;
	l.tmrLo = regs::kTmrVramOffset;
	l.tmrHi = regs::kTmrVramOffset + regs::kTmrMax;
	return l;
}

static void test_layout()
{
	const sdma6::Layout l = sdma1Layout();
	CHECK(sdma6::checkLayout(l) == sdma6::kOk);
	CHECK(cplayout::inArena(regs::kSdma1RegionVramOffset, regs::kSdma1RegionEnd - regs::kSdma1RegionVramOffset));
	CHECK(regs::kSdma1RegionVramOffset >= cplayout::kSysDefaultPage + cplayout::kPage);
	CHECK(regs::kSdma1RegionEnd <= cplayout::kDmubLo);
	CHECK(regs::kSdma1RegionVramOffset >= cplayout::kUsedHi);   // not zeroed by runCp11's arena clear
	CHECK(cplayout::checkCpuWrite(regs::kSdma1RegionVramOffset, regs::kSdma1RegionEnd - regs::kSdma1RegionVramOffset,
	                              0x40000000ull) == cplayout::kWinOk);
	CHECK(regs::kSdma1RingSize == 4096 && sdma6::rbSizeField(regs::kSdma1RingSize) == 10);
	// not in [0, 2 MiB) or the TMR [16, 64) MiB
	CHECK(regs::kSdma1RegionVramOffset >= regs::kTmrVramOffset + regs::kTmrMax);
	sdma6::Layout bad = l;
	bad.ringOff = regs::kTmrVramOffset;
	CHECK(sdma6::checkLayout(bad) != sdma6::kOk);
}

// ---------------- fake device (registers + sparse VRAM) ----------------
struct Dev {
	std::map<uint32_t, uint32_t> reg;
	std::map<uint64_t, uint8_t> vram;
	std::vector<std::pair<uint32_t, uint32_t>> wr;   // (dw, value) in order
	std::set<uint32_t> refuse;
	uint32_t safeModeDw = 0;
	bool safeStuck = false;
};
static uint32_t d_r(void *c, uint32_t dw) { return static_cast<Dev *>(c)->reg[dw]; }
static void d_w(void *c, uint32_t dw, uint32_t v)
{
	Dev *d = static_cast<Dev *>(c);
	d->wr.push_back({dw, v});
	if (d->refuse.count(dw)) return;
	// RLC acknowledges a safe-mode request by clearing CMD (bit 0) unless stuck
	if (dw == d->safeModeDw && !d->safeStuck) v &= ~gfx11cg::kSafeModeCmd;
	d->reg[dw] = v;
}
static void d_ud(void *, uint32_t) {}
static void d_md(void *, uint32_t) {}
static bool d_vw(void *c, uint64_t off, const void *src, uint32_t len)
{
	for (uint32_t i = 0; i < len; i++) static_cast<Dev *>(c)->vram[off + i] = static_cast<const uint8_t *>(src)[i];
	return true;
}
static bool d_vr(void *c, uint64_t off, void *dst, uint32_t len)
{
	for (uint32_t i = 0; i < len; i++) static_cast<uint8_t *>(dst)[i] = static_cast<Dev *>(c)->vram[off + i];
	return true;
}
static bool d_vz(void *c, uint64_t off, uint32_t len)
{
	for (uint32_t i = 0; i < len; i++) static_cast<Dev *>(c)->vram[off + i] = 0;
	return true;
}

static void test_sdma1_resume()
{
	Dev d;
	sdma6::Queue q{};
	q.io = RegIo{&d, d_r, d_w, d_ud, d_md};
	uint32_t *f = &q.r.rbCntl;
	for (unsigned i = 0; i < regs::kSdma1RegCount; i++) f[i] = regs::kSdma1RegDefs[i].expectDword;
	q.l = sdma1Layout();
	q.m = sdma6::Mem{&d, d_vw, d_vr, d_vz};
	d.reg[q.r.f32Cntl] = 0x08084001u;   // halted after RLC autoload (R1 postprobe)
	d.reg[q.r.rbCntl] = 0x00040800u;
	d.reg[q.r.cntl] = 0x00002440u;
	d.vram[regs::kSdma1RptrWbVramOffset] = 0x55;
	q.ctxEmpty = true;
	q.noTrap = true;
	sdma6::ResumeResult rr{};
	CHECK(sdma6::resume(q, &rr) == sdma6::kOk && q.running);
	CHECK(rr.cntlAfter == (0x00002440u | sdma6::kCntlCtxEmptyIntEnable));   // = Linux / sdma_idle.sh 0x10002440
	CHECK(!(rr.cntlAfter & sdma6::kCntlTrapEnable));
	CHECK(rr.f32After == 0x08084000u);
	CHECK((rr.rbCntlAfter & sdma6::kRbCntlRbEnable) && (rr.ibCntlAfter & sdma6::kIbCntlIbEnable));
	CHECK(rr.rbBaseAfter == (uint32_t)((kFb + regs::kSdma1RingVramOffset) >> 8));
	CHECK(rr.rptrAddrLoAfter == (uint32_t)(kFb + regs::kSdma1RptrWbVramOffset));
	CHECK(rr.pollLoAfter == (uint32_t)(kFb + regs::kSdma1WptrShadowVramOffset));
	CHECK(d.vram[regs::kSdma1RptrWbVramOffset] == 0);   // write-back zeroed
	// every write hit an SDMA1 register, never SDMA0
	bool only1 = true;
	for (auto &w : d.wr) {
		bool in1 = false;
		for (unsigned i = 0; i < regs::kSdma1RegCount; i++) in1 |= w.first == regs::kSdma1RegDefs[i].expectDword;
		only1 &= in1;
	}
	CHECK(only1);
	// CTXEMPTY is set right after HALT 0 (upstream order), before RB_CNTL
	size_t iHalt = 0, iCtx = 0;
	for (size_t i = 0; i < d.wr.size(); i++) {
		if (!iHalt && d.wr[i].first == q.r.f32Cntl) iHalt = i + 1;
		if (!iCtx && d.wr[i].first == q.r.cntl) iCtx = i + 1;
	}
	CHECK(iHalt && iCtx == iHalt + 1);
	// stop() halts it again
	CHECK(sdma6::stop(q) == 4 && (d.reg[q.r.f32Cntl] & sdma6::kF32Halt) && !(d.reg[q.r.cntl] & sdma6::kCntlCtxEmptyIntEnable));

	// SDMA0 style (trap on + ctxEmpty) still reports ok; refused CNTL write -> readback error
	Dev d2;
	sdma6::Queue q2 = q;
	q2.io = RegIo{&d2, d_r, d_w, d_ud, d_md};
	q2.m = sdma6::Mem{&d2, d_vw, d_vr, d_vz};
	q2.noTrap = false;
	d2.reg[q2.r.cntl] = 0x2440;
	CHECK(sdma6::resume(q2, &rr) == sdma6::kOk && rr.cntlAfter == 0x10002441u);
	Dev d3;
	q2.io = RegIo{&d3, d_r, d_w, d_ud, d_md};
	q2.m = sdma6::Mem{&d3, d_vw, d_vr, d_vz};
	d3.refuse.insert(q2.r.cntl);
	CHECK(sdma6::resume(q2, &rr) == sdma6::kErrReadback && !q2.running);
}

static gfx11cg::Regs cgRegs()
{
	gfx11cg::Regs r{};
	uint32_t *f = &r.safeMode;
	for (unsigned i = 0; i < regs::kGfxCgRegCount; i++) f[i] = regs::kGfxCgRegDefs[i].expectDword;
	return r;
}

static void test_cg()
{
	const gfx11cg::Regs r = cgRegs();
	CHECK(r.safeMode == 0xa980 && r.rlcSdmaIntStat == 0xeef5 && r.cpIntCntl == 0x3049 && r.cpIntCntlRing0 == 0x306a);
	// --- enable: exact sequence of gfx_cg.sh "on" inside safe mode
	Dev d;
	d.safeModeDw = r.safeMode;
	d.reg[r.mgcgOverride] = 0x000607ff;
	d.reg[r.cgcgCglsCtrl] = 0x0001003c;
	d.reg[r.cpRbWptrPollCntl] = 0x00400000;
	d.reg[r.cpIntCntl] = 0x00000001;
	d.reg[r.cpIntCntlRing0] = 0x04000000;
	d.reg[r.sdma0Cgcg] = 0x00400000;
	d.reg[r.sdma1Cgcg] = 0x00400000;
	d.reg[r.rlcSdmaIntStat] = 0x3;
	const RegIo io{&d, d_r, d_w, d_ud, d_md};
	gfx11cg::Result res{};
	CHECK(gfx11cg::enable(io, r, &res) == gfx11cg::kOk);
	const std::vector<std::pair<uint32_t, uint32_t>> want = {
	    {0xa980, 3},          {0xec48, 0x000607e7}, {0xec49, 0x0000363f}, {0x21c2, 0x00900100},
	    {0x3049, 0x003c0001}, {0x12bc, 0x00400002}, {0x18bc, 0x00400002}, {0xec48, 0x000600c1},
	    {0x306a, 0x043c0000}, {0xa980, 1}};
	CHECK(d.wr == want);
	CHECK(res.writes == 10 && res.safeModePolls == 0);
	CHECK(res.before.mgcgOverride == 0x000607ff && res.after.mgcgOverride == 0x000600c1);
	CHECK(res.after.cgcgCglsCtrl == 0x0000363f && res.after.rlcSdmaIntStat == 0x3);
	CHECK(res.after.cpIntCntl == 0x003c0001 && res.after.cpIntCntlRing0 == 0x043c0000);
	// RLC_RLCS_SDMA_INT_STAT is never written
	for (auto &w : d.wr) CHECK(w.first != r.rlcSdmaIntStat);

	// --- disable: back to the bring-up values
	d.wr.clear();
	CHECK(gfx11cg::disable(io, r, &res) == gfx11cg::kOk);
	CHECK(d.wr.front() == std::make_pair(0xa980u, 3u) && d.wr.back() == std::make_pair(0xa980u, 1u));
	CHECK(d.reg[r.mgcgOverride] == 0x000607ff && d.reg[r.cgcgCglsCtrl] == 0x0001003c);
	CHECK(d.reg[r.cpRbWptrPollCntl] == 0x00400000 && d.reg[r.cpIntCntl] == 0x00000001 &&
	      d.reg[r.cpIntCntlRing0] == 0x04000000);
	CHECK(d.reg[r.sdma0Cgcg] == 0x00400000 && d.reg[r.sdma1Cgcg] == 0x00400000);

	// --- RLC never acknowledges safe mode: no CG register written, safe mode exited
	Dev s;
	s.safeModeDw = r.safeMode;
	s.safeStuck = true;
	const RegIo ios{&s, d_r, d_w, d_ud, d_md};
	CHECK(gfx11cg::enable(ios, r, &res) == gfx11cg::kErrSafeMode);
	CHECK(s.wr.size() == 2 && s.wr[0] == std::make_pair(0xa980u, 3u) && s.wr[1] == std::make_pair(0xa980u, 1u));
	CHECK(res.safeModePolls == gfx11cg::kSafeModePollUs);

	// --- a refused write (allowlist) -> readback mismatch, safe mode still exited
	Dev f;
	f.safeModeDw = r.safeMode;
	f.refuse.insert(r.cgcgCglsCtrl);
	const RegIo iof{&f, d_r, d_w, d_ud, d_md};
	CHECK(gfx11cg::enable(iof, r, &res) == gfx11cg::kErrReadback);
	CHECK(f.wr.back() == std::make_pair(0xa980u, 1u));

	// --- bad arguments
	gfx11cg::Regs z = r;
	z.sdma1Cgcg = 0;
	CHECK(gfx11cg::enable(io, z, &res) == gfx11cg::kErrArgs);
	CHECK(gfx11cg::enable(io, r, nullptr) == gfx11cg::kErrArgs);
	CHECK(!std::strcmp(gfx11cg::statusName(gfx11cg::kErrSafeMode), "rlc-safe-mode-timeout"));
}

int main(int argc, char **argv)
{
	std::string hdr = argc > 1 ? argv[1] : std::string(std::getenv("HOME") ? std::getenv("HOME") : "") +
	                                           "/.cache/rdna3-ref/linux-ref/gc_11_0_0_offset.h";
	test_tables(hdr.c_str());
	test_layout();
	test_sdma1_resume();
	test_cg();
	std::printf("test_cg: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
