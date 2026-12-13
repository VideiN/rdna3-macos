// SPDX-License-Identifier: MIT
// Host unit test for Phase 2.5: cp_layout (CPU write windows / arena), nbio43_db (doorbell policy), gfx11_cp
// (firmware start addresses from the real firmware files, PM4 encodings, CSB size/content, MQD builders, RS64 /
// MES register sequences against a simulated register file, PM4 ring commit with wrap + NOP padding + doorbell).
// usage: test_cp <firmware dir>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "amd/cp_layout.hpp"
#include "amd/csb_gfx11_data.hpp"
#include "amd/gfx11_cp.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/nbio43_db.hpp"

using namespace rdna3;
using namespace rdna3::gfx11cp;

static int g_fail = 0, g_pass = 0;
#define CHECK(c)                                                                     \
	do {                                                                             \
		if (c) {                                                                     \
			g_pass++;                                                                \
		} else {                                                                     \
			g_fail++;                                                                \
			std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                 \
		}                                                                            \
	} while (0)
#define CHECK_EQ(a, b)                                                                                     \
	do {                                                                                                   \
		const unsigned long long va_ = (unsigned long long)(a), vb_ = (unsigned long long)(b);             \
		if (va_ == vb_) {                                                                                  \
			g_pass++;                                                                                      \
		} else {                                                                                           \
			g_fail++;                                                                                      \
			std::printf("FAIL %s:%d: %s == %s (0x%llx != 0x%llx)\n", __FILE__, __LINE__, #a, #b, va_, vb_); \
		}                                                                                                  \
	} while (0)

// ---- simulated device -----------------------------------------------------------------------------------------
struct Sim {
	std::vector<uint32_t> reg = std::vector<uint32_t>(0x10000, 0);
	struct W { uint32_t dw, v; };
	std::vector<W> log;
	std::vector<uint8_t> vram = std::vector<uint8_t>(cplayout::kArenaHi - cplayout::kArenaLo, 0xEE);
	uint64_t usWaited = 0;
	uint32_t memWrites = 0, memRefused = 0;
	struct Db { uint32_t off; uint64_t v; };
	std::vector<Db> db;
	uint32_t hdpBeforeDb = 0;   // VRAM writes seen since the last doorbell
	bool lastWriteBeforeDbWasShadow = false;
	uint64_t lastWriteOff = 0;
	uint32_t cpStatOverride = 0;
	bool cpStatBusy = false;
};

static uint32_t sRd(void *c, uint32_t dw)
{
	Sim *s = static_cast<Sim *>(c);
	if (dw >= s->reg.size()) return 0xFFFFFFFFu;
	if (dw == regs::kCpRegDefs[41].expectDword && s->cpStatBusy) return 0x80000000u;   // CP_STAT
	return s->reg[dw];
}
static void sWr(void *c, uint32_t dw, uint32_t v)
{
	Sim *s = static_cast<Sim *>(c);
	s->log.push_back({dw, v});
	if (dw < s->reg.size()) s->reg[dw] = v;
}
static void sUd(void *c, uint32_t us) { static_cast<Sim *>(c)->usWaited += us; }
static void sMd(void *c, uint32_t ms) { static_cast<Sim *>(c)->usWaited += 1000ull * ms; }
static bool mWrite(void *c, uint64_t off, const void *src, uint32_t len)
{
	Sim *s = static_cast<Sim *>(c);
	if (cplayout::checkCpuWrite(off, len, 0x40000000ull) != cplayout::kWinOk || !cplayout::inArena(off, len)) {
		s->memRefused++;
		return false;
	}
	std::memcpy(&s->vram[off - cplayout::kArenaLo], src, len);
	s->memWrites++;
	s->lastWriteOff = off;
	return true;
}
static bool mRead(void *c, uint64_t off, void *dst, uint32_t len)
{
	Sim *s = static_cast<Sim *>(c);
	if (!cplayout::inArena(off, len)) return false;
	std::memcpy(dst, &s->vram[off - cplayout::kArenaLo], len);
	return true;
}
static bool mZero(void *c, uint64_t off, uint32_t len)
{
	std::vector<uint8_t> z(len, 0);
	return mWrite(c, off, z.data(), len);
}
static bool mDb(void *c, uint32_t off, uint64_t v)
{
	Sim *s = static_cast<Sim *>(c);
	if (nbio43db::checkDoorbell(off, 0x200000) != nbio43db::kDbOk) return false;
	s->lastWriteBeforeDbWasShadow = (s->lastWriteOff & 0xFFF) == cplayout::kWbWptr;
	s->db.push_back({off, v});
	return true;
}

static Regs makeRegs()
{
	Regs r{};
	uint32_t *f = &r.grbmGfxCntl;
	for (unsigned i = 0; i < kRegCount; i++) f[i] = regs::kCpRegDefs[i].expectDword;
	return r;
}
static Ctx makeCtx(Sim &s)
{
	Ctx c{};
	c.io = RegIo{&s, sRd, sWr, sUd, sMd};
	c.r = makeRegs();
	return c;
}
static gfx11cp::Mem makeMem(Sim &s) { return gfx11cp::Mem{&s, mWrite, mRead, mZero, mDb}; }

static std::vector<uint8_t> readFile(const char *dir, const char *name)
{
	char p[1024];
	std::snprintf(p, sizeof(p), "%s/%s", dir, name);
	FILE *f = std::fopen(p, "rb");
	std::vector<uint8_t> v;
	if (!f) return v;
	std::fseek(f, 0, SEEK_END);
	v.resize((size_t)std::ftell(f));
	std::fseek(f, 0, SEEK_SET);
	if (std::fread(v.data(), 1, v.size(), f) != v.size()) v.clear();
	std::fclose(f);
	return v;
}

// ---- tests -------------------------------------------------------------------------------------------------------
static void testLayout()
{
	using namespace cplayout;
	const uint64_t bar = 0x40000000ull;
	CHECK_EQ(checkCpuWrite(0, 4, bar), kWinForbiddenLow);
	CHECK_EQ(checkCpuWrite(kForbidLowHi - 4, 4, bar), kWinForbiddenLow);
	CHECK_EQ(checkCpuWrite(kForbidLowHi - 4, 8, bar), kWinForbiddenLow);
	CHECK_EQ(checkCpuWrite(kForbidLowHi, 4, bar), kWinOk);
	CHECK_EQ(checkCpuWrite(kWin1Hi - 4, 4, bar), kWinOk);
	CHECK_EQ(checkCpuWrite(kWin1Hi - 4, 8, bar), kWinForbiddenTmr);   // straddles into the TMR
	CHECK_EQ(checkCpuWrite(kForbidTmrLo, 4, bar), kWinForbiddenTmr);
	CHECK_EQ(checkCpuWrite(kForbidTmrHi - 4, 4, bar), kWinForbiddenTmr);
	CHECK_EQ(checkCpuWrite(kForbidTmrHi - 4, 8, bar), kWinForbiddenTmr);
	CHECK_EQ(checkCpuWrite(kArenaLo, 4, bar), kWinOk);
	CHECK_EQ(checkCpuWrite(kArenaHi - 4, 4, bar), kWinOk);
	CHECK_EQ(checkCpuWrite(kArenaHi - 4, 8, bar), kWinOutside);
	CHECK_EQ(checkCpuWrite(kArenaHi, 4, bar), kWinOutside);
	CHECK_EQ(checkCpuWrite(kArenaLo + 2, 4, bar), kWinAlign);
	CHECK_EQ(checkCpuWrite(kArenaLo, 0, bar), kWinEmpty);
	CHECK_EQ(checkCpuWrite(0xFFFFFFFFFFFFFFF0ull, 0x20, bar), kWinOverflow);
	CHECK_EQ(checkCpuWrite(kArenaLo, 4, kArenaLo + 2), kWinBar);
	CHECK_EQ(checkCpuWrite(kArenaLo, 0x1000, kArenaLo + 0x1000), kWinOk);
	CHECK_EQ(checkCpuWrite(kArenaLo, 0x1000, kArenaLo + 0xFFC), kWinBar);
	// a range touching both windows across the TMR is refused as TMR
	CHECK_EQ(checkCpuWrite(kWin1Lo, kArenaHi - kWin1Lo, bar), kWinForbiddenTmr);
	CHECK(inArena(kArenaLo, 1) && !inArena(kArenaLo - 4, 8) && !inArena(kArenaHi, 4) && !inArena(kArenaLo, 0));
	CHECK(mcInArena(0x8000000000ull, 0x8000000000ull + kKiq.ring, 0x2000));
	CHECK(!mcInArena(0x8000000000ull, 0x7FFFFFFFFFull, 4));
	CHECK(!mcInArena(0x8000000000ull, 0x8000000000ull + 0x00700000ull, 4));
	CHECK_EQ(csbSize(), kCsbDwords);
	std::printf("layout: windows + arena ok\n");
}

static void testDoorbell()
{
	using namespace nbio43db;
	CHECK_EQ(checkDoorbell(0x18, 0x200000), kDbOk);
	CHECK_EQ(checkDoorbell(0x58, 0x200000), kDbOk);
	CHECK_EQ(checkDoorbell(0x60, 0x200000), kDbOk);
	CHECK_EQ(checkDoorbell(0x458, 0x200000), kDbOk);
	CHECK_EQ(checkDoorbell(0x0, 0x200000), kDbNotAllowed);
	CHECK_EQ(checkDoorbell(0x5c, 0x200000), kDbNotAllowed);
	CHECK_EQ(checkDoorbell(0x460, 0x200000), kDbNotAllowed);
	CHECK_EQ(checkDoorbell(0x458, 0x45F), kDbBounds);
	CHECK_EQ(checkDoorbell(0x458, 0x460), kDbOk);
	CHECK(smnWriteAllowed(0x0141E900u) && smnWriteAllowed(0x0141E90Cu));
	CHECK(!smnWriteAllowed(0x0141E904u) && !smnWriteAllowed(0x0141E908u) && !smnWriteAllowed(0x03B10024u));
	CHECK_EQ(regs::kNbioDoorbellAperEn.expectDword, kDoorbellAperEnExpected);
}

static void testFirmware(const char *dir)
{
	const auto pfp = readFile(dir, "gc_11_0_0_pfp.bin"), me = readFile(dir, "gc_11_0_0_me.bin"),
	           mec = readFile(dir, "gc_11_0_0_mec.bin"), mes = readFile(dir, "gc_11_0_0_mes_2.bin"),
	           mes1 = readFile(dir, "gc_11_0_0_mes1.bin");
	CHECK(!pfp.empty() && !me.empty() && !mec.empty() && !mes.empty() && !mes1.empty());
	if (pfp.empty() || me.empty() || mec.empty() || mes.empty() || mes1.empty()) return;
	Rs64Start a{}, b{}, c{};
	CHECK_EQ(parseRs64Start(pfp.data(), (uint32_t)pfp.size(), &a), kOk);
	CHECK_EQ(parseRs64Start(me.data(), (uint32_t)me.size(), &b), kOk);
	CHECK_EQ(parseRs64Start(mec.data(), (uint32_t)mec.size(), &c), kOk);
	for (const Rs64Start *s : {&a, &b, &c}) {
		CHECK_EQ(s->lo, 0x3000);
		CHECK_EQ(s->hi, 0x70000);
		CHECK_EQ(s->pc, 0x00000c00);
		CHECK_EQ(s->pcHi, 0x0001c000);
	}
	MesStart m0{}, m1{};
	CHECK_EQ(parseMesStart(mes.data(), (uint32_t)mes.size(), &m0), kOk);
	CHECK_EQ(parseMesStart(mes1.data(), (uint32_t)mes1.size(), &m1), kOk);
	for (const MesStart *s : {&m0, &m1}) {
		CHECK_EQ(s->ucStart, 0xFFFFFFFFF0005000ull);
		CHECK_EQ(s->dataStart, 0xFFFFFFFFF0100000ull);
		CHECK_EQ(s->pc, 0xFC001400u);
		CHECK_EQ(s->pcHi, 0x3FFFFFFFu);
	}
	// negatives: wrong header version, truncated, size mismatch
	CHECK_EQ(parseRs64Start(mes.data(), (uint32_t)mes.size(), &a), kErrFwHeader);
	CHECK_EQ(parseMesStart(pfp.data(), (uint32_t)pfp.size(), &m0), kErrFwHeader);
	CHECK_EQ(parseRs64Start(pfp.data(), 40, &a), kErrArgs);
	CHECK_EQ(parseRs64Start(pfp.data(), (uint32_t)pfp.size() - 4, &a), kErrFwHeader);
	CHECK_EQ(parseMesStart(nullptr, 100, &m0), kErrArgs);
	std::printf("firmware: RS64 PC 0x%08x/0x%08x, MES PC 0x%08x/0x%08x\n", c.pc, c.pcHi, m0.pc, m0.pcHi);
}

static void testPm4()
{
	uint32_t o[16];
	CHECK_EQ(buildSetUconfigReg(o, 0xC040, 0xDEADBEEF), 3u);
	CHECK(o[0] == 0xC0017900u && o[1] == 0x40 && o[2] == 0xDEADBEEF);
	CHECK_EQ(buildWriteDataReg(o, kKiqWreg, 0xC040, 0xDEADBEEF), 5u);
	CHECK(o[0] == 0xC0033700u && o[1] == 0x00010000u && o[2] == 0xC040 && o[3] == 0 && o[4] == 0xDEADBEEF);
	CHECK_EQ(buildWriteDataMem(o, 0x8004050100ull, 0x4B1D0002), 5u);
	CHECK(o[0] == 0xC0033700u && o[1] == 0x00100500u && o[2] == 0x04050100u && o[3] == 0x80 && o[4] == 0x4B1D0002);
	CHECK_EQ(buildReleaseMem64(o, 0x8004022020ull, 0x11000001ull, false), 8u);
	CHECK(o[0] == 0xC0064900u && o[1] == 0x06603514u && o[2] == 0x40000000u && o[3] == 0x04022020u && o[4] == 0x80 &&
	      o[5] == 0x11000001u && o[6] == 0 && o[7] == 0);
	buildReleaseMem64(o, 0, 1, true);
	CHECK_EQ(o[2], 0x42000000u);
	CHECK_EQ(buildSetResources(o, ~0ull), 8u);
	CHECK(o[0] == 0xC006A000u && o[1] == 0x000A0000u && o[2] == 0xFFFFFFFFu && o[3] == 0xFFFFFFFFu && o[4] == 0 &&
	      o[5] == 0 && o[6] == 0 && o[7] == 0);
	CHECK_EQ(buildMapQueues(o, 2, 0, 0, 5, 0x16, 0x8004013000ull, 0x8004012010ull), 7u);
	CHECK(o[0] == 0xC005A200u && o[1] == 0x34080000u && o[2] == 0x58 && o[3] == 0x04013000u && o[4] == 0x80 &&
	      o[5] == 0x04012010u && o[6] == 0x80);
}

static void testCsb()
{
	std::vector<uint32_t> b(2048, 0xAAAAAAAAu);
	CHECK_EQ(buildCsb(b.data(), 959, 0xd7, 0), 0u);
	const uint32_t n = buildCsb(b.data(), (uint32_t)b.size(), 0xd7, 0);
	CHECK_EQ(n, 960u);
	CHECK_EQ(csbdata::kContextRegTotal, 934u);
	CHECK_EQ(csbdata::kContextExtentCount, 7u);
	CHECK(b[0] == 0xC0004A00u && b[1] == 0x20000000u && b[2] == 0xC0012800u && b[3] == 0x80000000u &&
	      b[4] == 0x80000000u);
	CHECK(b[5] == pkt3(kOpSetContextReg, 215) && b[6] == 0);   // first extent 0xa000, 215 regs
	CHECK(b[953] == 0xC0016900u && b[954] == 0xd7 && b[955] == 0);   // PA_SC_TILE_STEERING_OVERRIDE
	CHECK(b[956] == 0xC0004A00u && b[957] == 0x30000000u && b[958] == 0xC0001200u && b[959] == 0);
	CHECK(b[960] == 0xAAAAAAAAu);   // nothing written beyond n
	uint32_t sum = 5 + 3 + 4;
	for (unsigned i = 0; i < csbdata::kContextExtentCount; i++) sum += 2 + csbdata::kContextExtents[i].count;
	CHECK_EQ(sum, 960u);
	CHECK_EQ(regs::kCpTileSteering.expectDword - kSetContextRegStart, 0xd7u);
}

static void testMqd()
{
	uint32_t m[kMqdDwords];
	MqdParams p{};
	const uint64_t fb = 0x8000000000ull;
	p.mqdMc = fb + cplayout::kMes.mqd;
	p.ringMc = fb + cplayout::kMes.ring;
	p.rptrMc = fb + cplayout::kMes.wb + cplayout::kWbRptr;
	p.wptrMc = fb + cplayout::kMes.wb + cplayout::kWbWptr;
	p.eopMc = fb + cplayout::kMes.eop;
	p.ringSizeBytes = cplayout::kRingSize;
	p.doorbellIndex = nbio43db::kDbIdxMes;
	buildMesMqd(m, p);
	using namespace cmqd;
	CHECK_EQ(m[kHeader], 0xC0310800u);
	CHECK_EQ(m[kPipelinestat], 1u);
	CHECK(m[kSe0] == 0xffffffffu && m[kSe1] == 0xffffffffu && m[kSe2] == 0xffffffffu && m[kSe3] == 0xffffffffu);
	CHECK_EQ(m[kMiscReserved], 7u);
	CHECK_EQ(m[kEopBaseLo], 0x80040140u);   // (0x80_0401_4000 >> 8)
	CHECK_EQ(m[kEopBaseHi], 0u);
	CHECK_EQ(m[kEopControl], 0x00000008u);
	CHECK(m[kMqdBaseLo] == 0x04013000u && m[kMqdBaseHi] == 0x80);
	CHECK_EQ(m[kMqdControl], 0x100u);
	CHECK(m[kPqBaseLo] == 0x80040100u && m[kPqBaseHi] == 0);
	CHECK(m[kRptrReportLo] == 0x04012000u && m[kRptrReportHi] == 0x80);
	CHECK(m[kWptrPollLo] == 0x04012010u && m[kWptrPollHi] == 0x80);
	// default 0x00308509: QUEUE_SIZE 10, RPTR_BLOCK_SIZE 0 (upstream double shift), NO_UPDATE|UNORD|PRIV|KMD
	CHECK_EQ(m[kPqControl], 0xD830800Au);   // PQ_EMPTY (bit 15) kept from the default
	CHECK_EQ(m[kPqDoorbell], 0x40000058u);
	CHECK(m[kActive] == 1 && m[kVmid] == 0);
	CHECK_EQ(m[kPersistent], 0x0be05501u);
	CHECK_EQ(m[kIbControl], 0x00300000u);
	CHECK(m[kIqTimer] == 0 && m[kQuantum] == 0);

	p.mqdMc = fb + cplayout::kKcq.mqd;
	p.ringMc = fb + cplayout::kKcq.ring;
	p.rptrMc = fb + cplayout::kKcq.wb;
	p.wptrMc = fb + cplayout::kKcq.wb + cplayout::kWbWptr;
	p.eopMc = fb + cplayout::kKcq.eop;
	p.doorbellIndex = nbio43db::kDbIdxKcq0;
	buildComputeMqd(m, p);
	CHECK_EQ(m[kPqControl], 0xD030890Au);   // QUEUE_SIZE 10, RPTR_BLOCK_SIZE 9, UNORD|PRIV|KMD
	CHECK_EQ(m[kPqDoorbell], 0x40000018u);
	CHECK_EQ(m[kActive], 0u);
	CHECK_EQ(m[kQuantum], 0x111u);
	CHECK_EQ(m[kIbControl], 0x00300000u);
	CHECK_EQ(m[kEopControl], 8u);

	p.mqdMc = fb + cplayout::kKgq.mqd;
	p.ringMc = fb + cplayout::kKgq.ring;
	p.rptrMc = fb + cplayout::kKgq.wb;
	p.wptrMc = fb + cplayout::kKgq.wb + cplayout::kWbWptr;
	p.eopMc = 0;
	p.doorbellIndex = nbio43db::kDbIdxKgq0;
	buildGfxMqd(m, p);
	using namespace gmqd;
	CHECK(m[gmqd::kMqdBase] == 0x04033000u && m[gmqd::kMqdBaseHi] == 0x80);
	CHECK_EQ(m[gmqd::kMqdControl], 0x100u);
	CHECK_EQ(m[gmqd::kQuantum], 0xa01u);
	CHECK(m[gmqd::kBase] == 0x80040300u && m[gmqd::kBaseHi] == 0);
	CHECK_EQ(m[gmqd::kCntl], 0x20a0080au);
	CHECK_EQ(m[gmqd::kDoorbell], 0x40000458u);
	CHECK_EQ(m[gmqd::kActive], 1u);
	CHECK(m[gmqd::kRptrAddr] == 0x04032000u && m[gmqd::kWptrPollLo] == 0x04032010u);
}

static void testRs64()
{
	Sim s;
	Ctx c = makeCtx(s);
	s.reg[c.r.cpMeCntl] = kMeCntlDefault;
	s.reg[c.r.cpMecRs64Cntl] = kMecCntlDefault;
	s.reg[c.r.cpMesCntl] = kMesCntlDefault;
	PreState ps{};
	CHECK_EQ(precheck(c, &ps), kOk);
	CHECK(s.log.empty());
	s.reg[c.r.cpMesCntl] = 0x0C000000u;
	CHECK_EQ(precheck(c, &ps), kErrForeignState);
	s.reg[c.r.cpMesCntl] = kMesCntlDefault;
	// answer 017-2: post-autoload pipe-reset variants accepted, neighbours rejected
	const uint32_t meOk[] = {0x15000000u, 0x153c0000u}, mecOk[] = {0x40000000u, 0x400f0000u};
	for (uint32_t mv : meOk)
		for (uint32_t cv : mecOk) {
			s.reg[c.r.cpMeCntl] = mv;
			s.reg[c.r.cpMecRs64Cntl] = cv;
			CHECK_EQ(precheck(c, &ps), kOk);
		}
	s.reg[c.r.cpMecRs64Cntl] = 0x400f0000u;
	for (uint32_t bad : {0x153c0001u, 0x113c0000u}) {
		s.reg[c.r.cpMeCntl] = bad;
		CHECK_EQ(precheck(c, &ps), kErrForeignState);
	}
	s.reg[c.r.cpMeCntl] = 0x153c0000u;
	for (uint32_t bad : {0x400f0010u, 0x7c0f0000u}) {
		s.reg[c.r.cpMecRs64Cntl] = bad;
		CHECK_EQ(precheck(c, &ps), kErrForeignState);
	}
	CHECK(s.log.empty());
	// RS64 sequence from the post-autoload state ends in the same state as from the defaults
	{
		Sim s3;
		Ctx c3 = makeCtx(s3);
		s3.reg[c3.r.cpMeCntl] = 0x153c0000u;
		s3.reg[c3.r.cpMecRs64Cntl] = 0x400f0000u;
		const Rs64Start st3{0x3000, 0x70000, 0xc00, 0x1c000};
		CHECK_EQ(configRs64(c3, st3, st3, st3), kOk);
		CHECK_EQ(s3.reg[c3.r.cpMeCntl], 0x15000000u);
		CHECK_EQ(s3.reg[c3.r.cpMecRs64Cntl], 0x40000000u);
	}
	s.reg[c.r.cpMeCntl] = kMeCntlDefault;
	s.reg[c.r.cpMecRs64Cntl] = kMecCntlDefault;
	s.reg[c.r.cpMesCntl] = kMesCntlDefault;
	s.cpStatBusy = true;
	CHECK_EQ(precheck(c, &ps), kErrForeignState);
	s.cpStatBusy = false;

	const Rs64Start st{0x3000, 0x70000, 0xc00, 0x1c000};
	CHECK_EQ(configRs64(c, st, st, st), kOk);
	CHECK_EQ(c.writes, 33u);
	CHECK_EQ(s.log.size(), 33u);
	std::printf("rs64: %zu writes logged\n", s.log.size());
}

static void testRs64Exact()
{
	Sim s;
	Ctx c = makeCtx(s);
	s.reg[c.r.cpMeCntl] = kMeCntlDefault;
	s.reg[c.r.cpMecRs64Cntl] = kMecCntlDefault;
	const Rs64Start st{0x3000, 0x70000, 0xc00, 0x1c000};
	configRs64(c, st, st, st);
	const Regs &r = c.r;
	const Sim::W want[] = {
	    {r.grbmGfxCntl, 0}, {r.pfpPc, 0xc00}, {r.pfpPcHi, 0x1c000}, {r.grbmGfxCntl, 1}, {r.pfpPc, 0xc00},
	    {r.pfpPcHi, 0x1c000}, {r.grbmGfxCntl, 0}, {r.cpMeCntl, 0x150C0000}, {r.cpMeCntl, 0x15000000},
	    {r.grbmGfxCntl, 0}, {r.mePc, 0xc00}, {r.mePcHi, 0x1c000}, {r.grbmGfxCntl, 1}, {r.mePc, 0xc00},
	    {r.mePcHi, 0x1c000}, {r.grbmGfxCntl, 0}, {r.cpMeCntl, 0x15300000}, {r.cpMeCntl, 0x15000000},
	    {r.grbmGfxCntl, 4}, {r.mecPc, 0xc00}, {r.mecPcHi, 0x1c000}, {r.grbmGfxCntl, 5}, {r.mecPc, 0xc00},
	    {r.mecPcHi, 0x1c000}, {r.grbmGfxCntl, 6}, {r.mecPc, 0xc00}, {r.mecPcHi, 0x1c000}, {r.grbmGfxCntl, 7},
	    {r.mecPc, 0xc00}, {r.mecPcHi, 0x1c000}, {r.grbmGfxCntl, 0}, {r.cpMecRs64Cntl, 0x400F0000},
	    {r.cpMecRs64Cntl, 0x40000000}};
	CHECK_EQ(s.log.size(), sizeof(want) / sizeof(want[0]));
	for (size_t i = 0; i < s.log.size() && i < sizeof(want) / sizeof(want[0]); i++) {
		if (s.log[i].dw != want[i].dw || s.log[i].v != want[i].v) {
			std::printf("rs64 write %zu: 0x%x <- 0x%08x, want 0x%x <- 0x%08x\n", i, s.log[i].dw, s.log[i].v,
			            want[i].dw, want[i].v);
			g_fail++;
		} else {
			g_pass++;
		}
	}
	CHECK_EQ(s.reg[r.grbmGfxCntl], 0u);
	// budget: a 10-write budget stops the sequence and reports it
	Sim s2;
	Ctx c2 = makeCtx(s2);
	c2.budget = 10;
	CHECK(configRs64(c2, st, st, st) != kOk);
	CHECK_EQ(s2.log.size(), 10u);
	CHECK(c2.overBudget);
}

static void testUnhaltAndMes()
{
	Sim s;
	Ctx c = makeCtx(s);
	const Regs &r = c.r;
	s.reg[r.cpMeCntl] = kMeCntlDefault;
	s.reg[r.cpMecRs64Cntl] = kMecCntlDefault;
	s.reg[r.cpMesCntl] = kMesCntlDefault;
	s.reg[r.intCntlRing0] = 0xFFFFFFFFu;
	s.reg[r.rlcCpSchedulers] = 0x00003038u;
	s.reg[r.rlcSrmCntl] = 0;
	disableGuiIdleInterrupt(c);
	CHECK_EQ(s.reg[r.intCntlRing0], 0xFFC3FFFFu);
	setDoorbellRanges(c);
	CHECK(s.reg[r.rbDbLower] == 0x458 && s.reg[r.rbDbUpper] == 0x7F8 && s.reg[r.mecDbLower] == 0 &&
	      s.reg[r.mecDbUpper] == 0x450);
	initShMemVmid0(c);
	CHECK_EQ(s.reg[r.shMemConfig], 0xC00Cu);
	initCsb(c, 0x8004040000ull, 960);
	CHECK(s.reg[r.rlcCsibHi] == 0x80 && s.reg[r.rlcCsibLo] == 0x04040000u && s.reg[r.rlcCsibLen] == 960);
	SrmResult srm{};
	enableSrm(c, &srm);
	CHECK(srm.written && srm.before == 0 && srm.after == 3);
	const uint32_t w0 = c.writes;
	enableSrm(c, &srm);
	CHECK(!srm.written && c.writes == w0 && srm.after == 3);
	computeEnable(c, true);
	CHECK_EQ(s.reg[r.cpMecRs64Cntl], 0x3C000000u);
	uint32_t waited = 0;
	CHECK_EQ(gfxEnable(c, true, 100000, &waited), kOk);
	CHECK_EQ(s.reg[r.cpMeCntl], 0x01000000u);
	s.cpStatBusy = true;
	CHECK_EQ(gfxEnable(c, true, 5000, &waited), kErrTimeout);
	CHECK(waited >= 5000);
	s.cpStatBusy = false;
	gfxStartRegs(c);
	CHECK(s.reg[r.maxContext] == 7 && s.reg[r.deviceId] == 1);

	const MesStart ms{0xFFFFFFFFF0005000ull, 0xFFFFFFFFF0100000ull, 0xFC001400u, 0x3FFFFFFFu};
	s.log.clear();
	mesEnable(c, ms, ms);
	CHECK_EQ(s.log.size(), 9u);
	CHECK(s.log[0].dw == r.cpMesCntl && s.log[0].v == 0x40030000u);
	CHECK(s.log[1].dw == r.grbmGfxCntl && s.log[1].v == 0xC);
	CHECK(s.log[2].dw == r.mesPc && s.log[2].v == 0xFC001400u && s.log[3].dw == r.mesPcHi && s.log[3].v == 0x3FFFFFFFu);
	CHECK(s.log[4].dw == r.grbmGfxCntl && s.log[4].v == 0xD);
	CHECK(s.log[7].dw == r.grbmGfxCntl && s.log[7].v == 0);
	CHECK(s.log[8].dw == r.cpMesCntl && s.log[8].v == 0x0C000000u);
	kiqSetting(c, 3, 1, 0);
	CHECK_EQ(s.reg[r.rlcCpSchedulers], 0x000030E8u);
	kiqClear(c);
	CHECK_EQ(s.reg[r.rlcCpSchedulers], 0x00003000u);
	mesDisable(c);
	CHECK_EQ(s.reg[r.cpMesCntl], 0x40030010u);
	computeEnable(c, false);
	CHECK_EQ(s.reg[r.cpMecRs64Cntl], 0x400F0010u);
	gfxEnable(c, false, 1000, &waited);
	CHECK_EQ(s.reg[r.cpMeCntl], 0x15000000u);

	// KIQ queue_init_register: 17 writes, GRBM (3,1) first, ACTIVE last before deselect
	uint32_t m[kMqdDwords];
	MqdParams p{};
	p.mqdMc = 0x8004003000ull;
	p.ringMc = 0x8004000000ull;
	p.rptrMc = 0x8004002000ull;
	p.wptrMc = 0x8004002010ull;
	p.eopMc = 0x8004004000ull;
	p.ringSizeBytes = 0x2000;
	p.doorbellIndex = 0x18;
	buildMesMqd(m, p);
	s.log.clear();
	s.reg[r.hqdPqDoorbellControl] = 0x40000000u;
	queueInitRegister(c, 3, 1, m);
	CHECK_EQ(s.log.size(), 17u);
	CHECK(s.log.front().dw == r.grbmGfxCntl && s.log.front().v == 0xD);
	CHECK(s.log[2].dw == r.hqdPqDoorbellControl && s.log[2].v == 0);
	CHECK(s.log[5].dw == r.mqdControl && s.log[5].v == 0);
	CHECK(s.log[15].dw == r.hqdActive && s.log[15].v == 1);
	CHECK(s.log[14].dw == r.hqdPersistentState && s.log[14].v == 0x0be05501u);
	CHECK(s.log[13].dw == r.hqdPqDoorbellControl && s.log[13].v == 0x40000060u);
	CHECK(s.log[10].dw == r.hqdPqControl && s.log[10].v == 0xD830800Au);
	CHECK(s.log.back().dw == r.grbmGfxCntl && s.log.back().v == 0);
	uint32_t sv = 0, kv = 0;
	s.reg[r.mesGp3Lo] = 0x86;
	mesVersions(c, &sv, &kv);
	CHECK(sv == 0x86 && kv == 0x86 && s.reg[r.grbmGfxCntl] == 0);
}

static void testRing()
{
	Sim s;
	gfx11cp::Mem m = makeMem(s);
	Ring r{};
	r.name = "kcq";
	r.ringOff = cplayout::kKcq.ring;
	r.sizeBytes = cplayout::kRingSize;
	r.wbOff = cplayout::kKcq.wb;
	r.doorbellByte = nbio43db::kDbByteKcq0;
	r.alignMask = 0xff;
	uint32_t pk[8];
	const uint32_t n = buildSetUconfigReg(pk, 0xC040, 0xDEADBEEF);
	CHECK_EQ(commit(r, m, pk, n), kOk);
	CHECK_EQ(r.wptr, 256u);
	uint32_t ring[256];
	mRead(&s, r.ringOff, ring, sizeof(ring));
	CHECK(ring[0] == 0xC0017900u && ring[1] == 0x40 && ring[2] == 0xDEADBEEF);
	CHECK_EQ(ring[3], pkt3(kOpNop, 253 - 2 + 0) );   // pad 253 -> header count 251
	CHECK(ring[4] == kRingNop && ring[255] == kRingNop);
	uint64_t shadow = 0;
	mRead(&s, r.wbOff + cplayout::kWbWptr, &shadow, 8);
	CHECK_EQ(shadow, 256u);
	CHECK(s.db.size() == 1 && s.db[0].off == 0x18 && s.db[0].v == 256);
	CHECK(s.lastWriteBeforeDbWasShadow);
	// fill to the end: 2048-dword ring, 8 commits of 256 -> wraps exactly
	for (int i = 0; i < 7; i++) CHECK_EQ(commit(r, m, pk, n), kOk);
	CHECK_EQ(r.wptr, 2048u);
	// straddling write: put wptr at 2046 by hand, then 5 dwords wrap to the start
	r.wptr = 2046 + 2048;
	uint32_t wd[5];
	buildWriteDataMem(wd, 0x8004050100ull, 0x12345678);
	CHECK_EQ(commit(r, m, wd, 5), kOk);
	uint32_t tail[2], head[3];
	mRead(&s, r.ringOff + 2046 * 4, tail, 8);
	mRead(&s, r.ringOff, head, 12);
	CHECK(tail[0] == wd[0] && tail[1] == wd[1] && head[0] == wd[2] && head[1] == wd[3] && head[2] == wd[4]);
	CHECK_EQ(r.wptr % 256, 0u);
	// one-dword pad uses a single ring NOP
	r.wptr = 4096;
	uint32_t big[255];
	for (uint32_t i = 0; i < 255; i++) big[i] = kRingNop;
	CHECK_EQ(commit(r, m, big, 255), kOk);
	uint32_t last = 0;
	mRead(&s, r.ringOff + 255 * 4, &last, 4);
	CHECK_EQ(last, kRingNop);
	// refusals: too long, doorbell not allowlisted, memory outside the arena
	uint32_t huge[kMaxSubmitDw + 1] = {};
	CHECK_EQ(commit(r, m, huge, kMaxSubmitDw + 1), kErrTooLong);
	Ring bad = r;
	bad.doorbellByte = 0x5c;
	CHECK_EQ(commit(bad, m, pk, n), kErrDoorbell);
	Ring out = r;
	out.ringOff = 0x00700000;
	CHECK_EQ(commit(out, m, pk, n), kErrMem);
	CHECK(s.memRefused >= 1);
	// MES ring: align 1, zero pad
	Ring mr{};
	mr.ringOff = cplayout::kMes.ring;
	mr.sizeBytes = cplayout::kRingSize;
	mr.wbOff = cplayout::kMes.wb;
	mr.doorbellByte = nbio43db::kDbByteMes;
	mr.alignMask = 1;
	mr.mesPad = true;
	uint32_t three[3] = {1, 2, 3};
	CHECK_EQ(commit(mr, m, three, 3), kOk);
	CHECK_EQ(mr.wptr, 4u);
	uint32_t pad = 0xFF;
	mRead(&s, mr.ringOff + 12, &pad, 4);
	CHECK_EQ(pad, 0u);
	// the 960-dword clear-state stream fits in one KGQ commit (pad 64 -> exactly half the ring)
	{
		Ring g{};
		g.ringOff = cplayout::kKgq.ring;
		g.sizeBytes = cplayout::kRingSize;
		g.wbOff = cplayout::kKgq.wb;
		g.doorbellByte = nbio43db::kDbByteKgq0;
		g.alignMask = 0xff;
		std::vector<uint32_t> csb(cplayout::kCsbDwords);
		CHECK_EQ(buildCsb(csb.data(), (uint32_t)csb.size(), 0xd7, 0), 960u);
		CHECK_EQ(commit(g, m, csb.data(), 960), kOk);
		CHECK_EQ(g.wptr, 1024u);
		CHECK(s.db.back().off == 0x458 && s.db.back().v == 1024);
		g.wptr = 97;   // pad 223 -> 1183 dwords > half the ring
		CHECK_EQ(commit(g, m, csb.data(), 960), kErrRingFull);
	}
	CHECK(rptrCaughtUp(4, 4, 0x2000) && rptrCaughtUp(0, 2048, 0x2000) && !rptrCaughtUp(3, 4, 0x2000));
	// poll
	const RegIo io{&s, sRd, sWr, sUd, sMd};
	uint32_t v = 0, w = 0;
	const uint32_t one = 7;
	mWrite(&s, cplayout::kTestKcq, &one, 4);
	CHECK_EQ(pollVram32(io, m, cplayout::kTestKcq, 7, 1000, &v, &w), kOk);
	CHECK_EQ(w, 0u);
	CHECK_EQ(pollVram32(io, m, cplayout::kTestKcq, 8, 3000, &v, &w), kErrTimeout);
	CHECK(w >= 3000 && v == 7);
}

int main(int argc, char **argv)
{
	const char *fw = argc > 1 ? argv[1] : "../../third_party/firmware/navi31";
	static_assert(sizeof(Regs) == regs::kCpRegCount * sizeof(uint32_t), "Regs / kCpRegDefs");
	CHECK_EQ(kRegCount, regs::kCpRegCount);
	CHECK_EQ(regs::kCpRegDefs[41].expectDword, 0x021A0u);   // first read-only entry is CP_STAT
	CHECK_EQ(kWritableCount, 41u);
	testLayout();
	testDoorbell();
	testFirmware(fw);
	testPm4();
	testCsb();
	testMqd();
	testRs64();
	testRs64Exact();
	testUnhaltAndMes();
	testRing();
	std::printf("test_cp: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
