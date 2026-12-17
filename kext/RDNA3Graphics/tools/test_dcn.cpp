// SPDX-License-Identifier: MIT
// Host unit test for tasks 023 / 024 (DCN 3.2): amd/dcn32_regs.inc against Linux dcn_3_2_0_offset.h, the golden DMU dwords,
// the read / write flags (no auto-increment DATA register surveyed; nothing outside the task 023 blocks writable),
// the Stage A survey + verdict on a simulated register file, the SMUIO ROM read and the VBIOS display object table.
//
// usage: test_dcn <dcn_3_2_0_offset.h> [smuio_13_0_6_offset.h] [nbio_4_3_0_offset.h]
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "amd/dcn32.hpp"
#include "amd/vbios_obj.hpp"

using namespace rdna3;

static int gPass = 0, gFail = 0;
#define CHECK(c, ...)                                                                    \
	do {                                                                                 \
		if (c) {                                                                         \
			gPass++;                                                                     \
		} else {                                                                         \
			gFail++;                                                                     \
			std::printf("  FAIL %s:%d: %s: ", __FILE__, __LINE__, #c);                   \
			std::printf(__VA_ARGS__);                                                    \
			std::printf("\n");                                                           \
		}                                                                                \
	} while (0)

static std::map<std::string, long> readHeader(const char *path)
{
	std::map<std::string, long> def;
	FILE *f = path ? std::fopen(path, "r") : nullptr;
	if (!f)
		return def;
	char line[512], name[256];
	long v = 0;
	while (std::fgets(line, sizeof line, f))
		if (std::sscanf(line, "#define reg%255s %li", name, &v) == 2)
			def[name] = v;
	std::fclose(f);
	return def;
}

// ---- simulated register file -------------------------------------------------------------------------------------
struct Sim {
	std::map<uint32_t, uint32_t> reg;
	std::vector<std::pair<uint32_t, uint32_t>> writes;
	std::vector<uint8_t> rom;        // ROM image behind ROM_INDEX / ROM_DATA
	uint32_t romIndexDw = 0, romDataDw = 0, romPtr = 0;
	uint32_t romBase = 0;            // ROM_INDEX value that addresses image byte 0 (ROM_OFFSET << 17)
	uint32_t smnCtrl = 0;
	bool smnOk = true;
	uint32_t timerStep = 0;          // DMCUB_TIMER_CURRENT advances per read
	uint32_t timerDw = 0;
};
static uint32_t simR(void *c, uint32_t dw)
{
	Sim *s = static_cast<Sim *>(c);
	if (dw && dw == s->romDataDw) {
		uint32_t v = 0;
		for (unsigned b = 0; b < 4; b++) {
			const uint32_t i = s->romPtr + b;
			v |= static_cast<uint32_t>(i < s->rom.size() ? s->rom[i] : 0xff) << (8 * b);
		}
		s->romPtr += 4;
		return v;
	}
	if (dw && dw == s->timerDw) {
		s->reg[dw] += s->timerStep;
		return s->reg[dw];
	}
	auto it = s->reg.find(dw);
	return it == s->reg.end() ? 0 : it->second;
}
static void simW(void *c, uint32_t dw, uint32_t v)
{
	Sim *s = static_cast<Sim *>(c);
	s->writes.push_back({dw, v});
	if (dw && dw == s->romIndexDw)
		s->romPtr = v >= s->romBase ? v - s->romBase : 0x7fffffffu;   // byte index, auto-increments by 4
	s->reg[dw] = v;
}
static void simUs(void *, uint32_t) {}
static void simMs(void *, uint32_t) {}
static bool simSmn(void *c, uint32_t a, uint32_t *out)
{
	Sim *s = static_cast<Sim *>(c);
	if (!s->smnOk || a != dcn32::kNbioRomOffsetCtrlGolden * 4u)
		return false;
	*out = s->smnCtrl;
	return true;
}
static RegIo simIo(Sim &s) { return RegIo{&s, simR, simW, simUs, simMs, simSmn}; }

static dcn32::Regs goldenRegs()
{
	dcn32::Regs r{};
	for (unsigned i = 0; i < dcn32::kNumRegs; i++)
		r.dw[i] = dcn32::goldenDw(static_cast<dcn32::Reg>(i));
	r.romIndex = dcn32::kSmuioRomIndexGolden;
	r.romData = dcn32::kSmuioRomDataGolden;
	r.romOffsetCtrlDw = dcn32::kNbioRomOffsetCtrlGolden;
	r.ok = true;
	return r;
}

// ---- 1. table vs dcn_3_2_0_offset.h --------------------------------------------------------------------------------
static void testTable(const char *hdr, const char *smuioHdr, const char *nbioHdr)
{
	std::printf("table: %u registers vs %s\n", (unsigned)dcn32::kNumRegs, hdr ? hdr : "(none)");
	const auto def = readHeader(hdr);
	CHECK(!def.empty(), "dcn_3_2_0_offset.h not readable (%s)", hdr ? hdr : "(none)");
	unsigned writable = 0;
	for (unsigned i = 0; i < dcn32::kNumRegs; i++) {
		const dcn32::RegDef &d = dcn32::kRegs[i];
		const std::string n = d.name;
		auto o = def.find(n), b = def.find(n + "_BASE_IDX");
		CHECK(o != def.end() && o->second == d.local, "%s local 0x%x vs header", d.name, d.local);
		CHECK(b != def.end() && b->second == d.seg, "%s BASE_IDX %u vs header", d.name, d.seg);
		// task 026 Stage E0: the MPC block (MPCC*, MPC_OUT*) is DMU seg3 (0x9000); seg0 / seg4 stay unused
		CHECK(d.seg >= 1 && d.seg <= 3, "%s: only DMU seg1..seg3 are used", d.name);
		// task 026 Stage E: MPCC0 / MPC_OUT0 become kE (pipe 0 scanout); seg3 is never kW / kL
		if (d.seg == 3)
			CHECK(n.compare(0, 3, "MPC") == 0 && (d.flags & dcn32::kS) && !(d.flags & (dcn32::kW | dcn32::kL)), "%s: seg3 is MPC, survey / Stage E only", d.name);
		CHECK(dcn32::goldenDw(static_cast<dcn32::Reg>(i)) == dcn32::kGoldenSeg[d.seg] + d.local, "%s golden", d.name);
		CHECK(d.flags & (dcn32::kS | dcn32::kW | dcn32::kL | dcn32::kF | dcn32::kE), "%s has no flag", d.name);
		// task 024: kL only on the DPn_DP_* training registers (never W too), kF alone and only on UNIPHY RESERVED13
		if (d.flags & dcn32::kL)
			CHECK(n.compare(0, 2, "DP") == 0 && n.find("_DP_") == 3 && !(d.flags & dcn32::kW), "%s: kL", d.name);
		if (d.flags & dcn32::kF)
			CHECK(d.flags == dcn32::kF && n.find("UNIPHY_MACRO_CNTL_RESERVED13") != std::string::npos, "%s: kF",
			      d.name);
		// auto-increment data ports are never read by the survey
		if (n.size() > 5 && n.compare(n.size() - 5, 5, "_DATA") == 0)
			CHECK(!(d.flags & dcn32::kS), "%s is a data port and must not be surveyed", d.name);
		if (d.flags & dcn32::kW) {
			writable++;
			// answer 023 item 5: never OTG / HUBP / DPP / OPP / DCCG / DIG / PHY / DC_IP_REQUEST / PG / DCN_VM_FB /
			// SEC_CNTL / CW0 / CW1 in task 023
			static const char *const kForbidden[] = {"OTG", "HUBP", "DPP", "OPP", "DCCG", "DIG", "PHY", "UNIPHY",
			                                         "DC_IP_REQUEST", "PG_CONFIG", "DCN_VM_FB", "SEC_CNTL",
			                                         "CW0_", "CW1_", "DENTIST", "TIME_BASE", "GLOBAL_TIMER"};
			for (const char *f : kForbidden)
				CHECK(n.find(f) == std::string::npos || n.find("DPHY") != std::string::npos,
				      "%s is writable but matches forbidden block %s", d.name, f);
		}
	}
	// DPHY_* are AUX analog front-end controls (dcn32_dio_link_encoder.c aux init), not the PHY link
	// task 024 Stage D allow-lists the 8 kL registers of one DP instance at run time
	CHECK(writable + 1 + 8 <= 288, "writable DCN dwords %u + ROM_INDEX + 8 Stage D within the 288 sub-budget (Stage E: test_dcn_so)", writable);
	std::printf("table: %u writable DCN dwords (+1 SMUIO ROM_INDEX)\n", writable);
	// strides used by the families
	using namespace dcn32;
	CHECK(goldenDw(HPD4_DC_HPD_INT_STATUS) - goldenDw(HPD0_DC_HPD_INT_STATUS) == 4 * 8, "HPD stride 8");
	CHECK(goldenDw(DP_AUX4_AUX_CONTROL) - goldenDw(DP_AUX0_AUX_CONTROL) == 4 * 0x1c, "AUX stride 0x1c");
	CHECK(goldenDw(DP_AUX0_AUX_SW_DATA) - goldenDw(DP_AUX0_AUX_CONTROL) == 6, "AUX SW_DATA +6");
	CHECK(goldenDw(DC_GPIO_DDC5_MASK) - goldenDw(DC_GPIO_DDC1_MASK) == 16, "DDC MASK stride 4");
	CHECK(goldenDw(DC_I2C_DDC5_SETUP) - goldenDw(DC_I2C_DDC1_SETUP) == 8, "DDC SETUP stride 2");
	CHECK(goldenDw(DC_GPIO_HPD_Y) == 0x5db7, "PhxHpd.h DC_GPIO_HPD_Y 0x5DB7");
	CHECK(goldenDw(DC_GPIO_DDC1_MASK) == 0x5d90, "PhxDdc.h DDC1 MASK 0x5D90");
	CHECK(goldenDw(DC_GPIO_AUX_CTRL_5) == 0x5ddd, "PhxDdc.h AUX_CTRL_5 0x5DDD");
	CHECK(goldenDw(DMCUB_SCRATCH1) == 0x36a4 && goldenDw(DMCUB_INBOX1_WPTR) == 0x3696 && goldenDw(DMCUB_CNTL) == 0x36b6,
	      "PhxDmub.h absolute DMCUB dwords");

	const auto smuio = readHeader(smuioHdr);
	CHECK(smuio.count("ROM_INDEX") && smuio.at("ROM_INDEX") == (long)kSmuioRomIndexLocal &&
	          smuio.count("ROM_INDEX_BASE_IDX") && smuio.at("ROM_INDEX_BASE_IDX") == 0,
	      "smuio_13_0_6_offset.h ROM_INDEX");
	CHECK(smuio.count("ROM_DATA") && smuio.at("ROM_DATA") == (long)kSmuioRomDataLocal, "smuio ROM_DATA");
	CHECK(kSmuioRomIndexGolden == 0x16800 + kSmuioRomIndexLocal, "SMUIO seg0 0x16800");
	const auto nbio = readHeader(nbioHdr);
	CHECK(nbio.count("REGS_ROM_OFFSET_CTRL") && nbio.at("REGS_ROM_OFFSET_CTRL") == (long)kNbioRomOffsetCtrlLocal &&
	          nbio.count("REGS_ROM_OFFSET_CTRL_BASE_IDX") && nbio.at("REGS_ROM_OFFSET_CTRL_BASE_IDX") == 5,
	      "nbio_4_3_0_offset.h REGS_ROM_OFFSET_CTRL");
}

// ---- 2. Stage A survey + verdict ---------------------------------------------------------------------------------
static void setPlausible(Sim &s)
{
	using namespace dcn32;
	s.reg[goldenDw(CC_DC_PIPE_DIS)] = kDcDmcubEnable;
	s.reg[goldenDw(DCHUBBUB_GLOBAL_TIMER_CNTL)] = kGlobalTimerEnable | 2;
	s.reg[goldenDw(DENTIST_DISPCLK_CNTL)] = 0x7f007f;
	s.reg[goldenDw(MICROSECOND_TIME_BASE_DIV)] = 0x120264;
	s.reg[goldenDw(DMCUB_CNTL)] = 0x100;
	s.reg[goldenDw(DMCUB_SCRATCH14)] = 0x1234;
	s.reg[goldenDw(DP_AUX0_AUX_CONTROL)] = 0x1000;
	s.reg[goldenDw(HPD2_DC_HPD_INT_STATUS)] = kHpdSense | kHpdSenseDelayed;
}

static void testSurvey()
{
	using namespace dcn32;
	std::printf("survey / verdict\n");
	const Regs r = goldenRegs();
	{
		Sim s;
		setPlausible(s);
		s.timerDw = goldenDw(DMCUB_TIMER_CURRENT);
		s.timerStep = 100;
		Survey sv;
		survey(simIo(s), r, &sv);
		CHECK(s.writes.empty(), "the survey wrote %zu registers", s.writes.size());
		unsigned nS = 0;
		for (unsigned i = 0; i < kNumRegs; i++)
			nS += (kRegs[i].flags & kS) != 0;
		CHECK(sv.count == nS, "read %u of %u kS registers", sv.count, nS);
		for (unsigned i = 0; i < kNumRegs; i++)
			CHECK(sv.read[i] == ((kRegs[i].flags & kS) != 0), "%s read flag", kRegs[i].name);
		CHECK(sv.timer1 == sv.timer0 + 100, "DMCUB timer read twice (%u -> %u)", sv.timer0, sv.timer1);
		const Verdict v = judge(sv, true);
		CHECK(v.dmubOk && v.pinsOk && v.reasons == 0, "plausible: reasons 0x%x", v.reasons);
		char b[160];
		CHECK(!std::strcmp(reasonsText(v.reasons, b, sizeof b), "plausible"), "text %s", b);
	}
	struct Case {
		const char *name;
		Reg reg;
		uint32_t val;
		uint32_t why;
		bool dmub, pins;
	} cases[] = {
		{"dmcub disabled", CC_DC_PIPE_DIS, 0, kWhyDmcubDisabled, false, true},
		{"timer dead", DCHUBBUB_GLOBAL_TIMER_CNTL, 2, kWhyTimerDead, false, true},
		{"dispclk zero", DENTIST_DISPCLK_CNTL, 0x7f0000, kWhyDispclkZero, false, true},
		{"us div zero", MICROSECOND_TIME_BASE_DIV, 0x120200, kWhyUsDivZero, false, true},
		{"dmcub running (info)", DMCUB_CNTL, kDmcubEnable, kWhyDmcubRunning, true, true},
	};
	for (const Case &c : cases) {
		Sim s;
		setPlausible(s);
		s.reg[goldenDw(c.reg)] = c.val;
		Survey sv;
		survey(simIo(s), r, &sv);
		const Verdict v = judge(sv, true);
		CHECK((v.reasons & c.why) && v.dmubOk == c.dmub && v.pinsOk == c.pins, "%s: reasons 0x%x dmub %d pins %d",
		      c.name, v.reasons, v.dmubOk, v.pinsOk);
	}
	{   // every register 0xffffffff: an unclocked / absent block
		Sim s;
		for (unsigned i = 0; i < kNumRegs; i++)
			s.reg[goldenDw(static_cast<Reg>(i))] = 0xffffffffu;
		Survey sv;
		survey(simIo(s), r, &sv);
		const Verdict v = judge(sv, true);
		CHECK(!v.dmubOk && !v.pinsOk && (v.reasons & kWhyDmuAllSame) && (v.reasons & kWhyPinsDead),
		      "all ones: reasons 0x%x", v.reasons);
		char b[160];
		reasonsText(v.reasons, b, sizeof b);
		CHECK(std::strstr(b, "dmu-all-same") && std::strstr(b, "pins-dead"), "text %s", b);
	}
	{   // everything zero
		Sim s;
		Survey sv;
		survey(simIo(s), r, &sv);
		const Verdict v = judge(sv, true);
		CHECK(!v.dmubOk && !v.pinsOk && (v.reasons & kWhyDmcubDisabled) && (v.reasons & kWhyPinsDead),
		      "all zero: reasons 0x%x", v.reasons);
	}
	{   // unresolved table: nothing read, nothing allowed
		Sim s;
		setPlausible(s);
		Regs bad = r;
		bad.ok = false;
		Survey sv;
		survey(simIo(s), bad, &sv);
		const Verdict v = judge(sv, false);
		CHECK(sv.count == 0 && !v.dmubOk && !v.pinsOk && (v.reasons & kWhyUnresolved), "unresolved 0x%x", v.reasons);
	}
	{   // reasonsText truncation never overruns
		char b[8];
		reasonsText(0xff, b, sizeof b);
		CHECK(std::strlen(b) < sizeof b, "truncated text '%s'", b);
	}
}

// ---- 3. VBIOS: ROM read + display object table ---------------------------------------------------------------------
// A minimal AtomBIOS image: 0x55AA, length byte, " 761295520" at 0x30, ROM header pointer at 0x48 -> "ATOM",
// master data table at rom+32 -> table 22 = display object info v1.4 with `paths` 16-byte paths and records.
struct Path {
	uint16_t oid, enc;
	uint8_t i2c, hpdPin;   // 0 = no record
};
static std::vector<uint8_t> makeRom(const std::vector<Path> &paths, unsigned len512 = 4, uint8_t crev = 4)
{
	std::vector<uint8_t> b(len512 * 512, 0);
	auto w16 = [&](size_t o, uint16_t v) { b[o] = v & 0xff; b[o + 1] = v >> 8; };
	b[0] = 0x55; b[1] = 0xAA; b[2] = static_cast<uint8_t>(len512);
	std::memcpy(&b[0x30], " 761295520", 10);
	std::memcpy(&b[0x80], "113-4E4710U-S4Z ", 16);
	const uint16_t rom = 0x100, master = 0x200, dobj = 0x300;
	w16(0x48, rom);
	std::memcpy(&b[rom + 4], "ATOM", 4);
	w16(rom + 32, master);
	w16(master + 4 + 2 * 22, dobj);
	b[dobj + 2] = 1; b[dobj + 3] = crev; b[dobj + 6] = static_cast<uint8_t>(paths.size());
	size_t rec = 8 + 16 * paths.size() + 16;   // records after the path array, relative to dobj
	for (size_t i = 0; i < paths.size(); i++) {
		const size_t p = dobj + 8 + 16 * i;
		w16(p, paths[i].oid);
		w16(p + 4, paths[i].enc);
		if (!paths[i].i2c && !paths[i].hpdPin)
			continue;
		w16(p + 2, static_cast<uint16_t>(rec));
		size_t r = dobj + rec;
		if (paths[i].i2c) { b[r] = 1; b[r + 1] = 4; b[r + 2] = paths[i].i2c; r += 4; }
		if (paths[i].hpdPin) { b[r] = 2; b[r + 1] = 4; b[r + 2] = paths[i].hpdPin; r += 4; }
		b[r] = 0xFF;
		rec = r + 1 - dobj;
	}
	return b;
}

static void testVbios()
{
	using namespace dcn32;
	std::printf("vbios\n");
	// the Vermilion board's table (PhxDdc.h:213-218): DP HPD3/AUX3 (UNIPHY A), DP HPD4/AUX4, DP HPD2/AUX2, HDMI HPD0/DDC1
	const std::vector<Path> paths = {{0x3113, 0x011E, 0x93, 4}, {0x3213, 0x0220, 0x94, 5}, {0x3313, 0x0121, 0x92, 3},
	                                 {0x310C, 0x0122, 0x90, 1}};
	const std::vector<uint8_t> img = makeRom(paths);
	vbios::Connector c[vbios::kMaxConnectors];
	const unsigned n = vbios::parse(img.data(), img.size(), c, vbios::kMaxConnectors);
	CHECK(n == 4, "4 connectors, got %u", n);
	if (n == 4) {
		CHECK(c[0].type == vbios::kDP && c[0].hpd == 3 && c[0].line == 3 && c[0].transmitter == 0, "path 0");
		CHECK(c[1].type == vbios::kDP && c[1].hpd == 4 && c[1].line == 4 && c[1].transmitter == 3, "path 1 DIG %d",
		      c[1].transmitter);
		CHECK(c[2].type == vbios::kDP && c[2].hpd == 2 && c[2].line == 2 && c[2].transmitter == 4, "path 2");
		CHECK(c[3].type == vbios::kHDMI && c[3].hpd == 0 && c[3].line == 0 && c[3].transmitter == 6, "path 3");
		CHECK(c[3].i2cId == 0x90 && c[3].hpdId == 1, "raw ids");
	}
	char pn[48];
	CHECK(!std::strcmp(vbios::partNumber(img.data(), img.size(), pn, sizeof pn), "113-4E4710U-S4Z"), "pn %s", pn);
	CHECK(vbios::parse(img.data(), img.size(), c, 2) == 2, "max respected");
	// negatives: bad ATOM, bad table revision, truncated, null
	{
		std::vector<uint8_t> bad = img;
		bad[0x100 + 4] = 'X';
		CHECK(vbios::parse(bad.data(), bad.size(), c, 8) == 0, "no ATOM");
		CHECK(vbios::parse(makeRom(paths, 4, 3).data(), 2048, c, 8) == 0, "crev 3 refused");
		for (size_t cut : {size_t(0), size_t(0x40), size_t(0x104), size_t(0x300), size_t(0x30A)})
			CHECK(vbios::parse(img.data(), cut, c, 8) <= 4, "truncated at %zu does not fault", cut);
		CHECK(vbios::parse(nullptr, 100, c, 8) == 0, "null image");
		std::vector<uint8_t> loop = img;   // a record of size 0 ends the record walk
		loop[0x300 + 8 + 16 * 4 + 16 + 1] = 0;
		CHECK(vbios::parse(loop.data(), loop.size(), c, 8) == 4, "zero-size record handled");
	}
	CHECK(vbios::transmitterOf(0x011E) == 0 && vbios::transmitterOf(0x0222) == 7 && vbios::transmitterOf(0x0321) == -1 &&
	          vbios::transmitterOf(0x0119) == -1,
	      "transmitterOf");

	// readRom over the simulated SMUIO ROM port
	const Regs r = goldenRegs();
	{
		Sim s;
		s.rom = img;
		s.romIndexDw = r.romIndex;
		s.romDataDw = r.romData;
		s.smnCtrl = 0x80 | 0x03;   // ROM_OFFSET = 3 (mask 0x7f)
		s.romBase = 3u << 17;
		std::vector<uint8_t> buf(kRomMax);
		RomResult rr;
		const bool ok = readRom(simIo(s), r, buf.data(), kRomMax, &rr);
		CHECK(ok && rr.sigOk && rr.atomOk && rr.smnOk, "readRom ok %d sig %d atom %d smn %d", ok, rr.sigOk, rr.atomOk,
		      rr.smnOk);
		CHECK(rr.romOffset == 3 && rr.startIndex == (3u << 17), "rom offset %u start 0x%x", rr.romOffset, rr.startIndex);
		CHECK(rr.length == img.size() && !std::memcmp(buf.data(), img.data(), img.size()), "image copied (%u)", rr.length);
		unsigned idxWrites = 0, other = 0;
		for (auto &w : s.writes) {
			if (w.first == r.romIndex) {
				idxWrites++;
				CHECK(w.second == (3u << 17), "ROM_INDEX <- 0x%x", w.second);
			} else {
				other++;
			}
		}
		CHECK(idxWrites == 2 && other == 0, "ROM_INDEX written %u times, other writes %u", idxWrites, other);
	}
	{   // no signature: stops after the header, one write
		Sim s;
		s.rom = img;
		s.rom[1] = 0x00;
		s.romIndexDw = r.romIndex;
		s.romDataDw = r.romData;
		std::vector<uint8_t> buf(kRomMax);
		RomResult rr;
		CHECK(!readRom(simIo(s), r, buf.data(), kRomMax, &rr) && !rr.sigOk && s.writes.size() == 1, "no 55AA");
	}
	{   // SMN read fails: index 0, still reads
		Sim s;
		s.rom = img;
		s.smnOk = false;
		s.romIndexDw = r.romIndex;
		s.romDataDw = r.romData;
		std::vector<uint8_t> buf(kRomMax);
		RomResult rr;
		CHECK(readRom(simIo(s), r, buf.data(), kRomMax, &rr) && !rr.smnOk && rr.startIndex == 0, "smn failure");
	}
	{   // buffer smaller than the image: refused, nothing copied past cap
		Sim s;
		s.rom = img;
		s.romIndexDw = r.romIndex;
		s.romDataDw = r.romData;
		std::vector<uint8_t> buf(1024);
		RomResult rr;
		CHECK(!readRom(simIo(s), r, buf.data(), 1024, &rr) && rr.sigOk && rr.length == 0, "too small");
	}
	{   // unresolved ROM registers: no access
		Sim s;
		Regs nr = r;
		nr.romIndex = 0;
		std::vector<uint8_t> buf(kRomMax);
		RomResult rr;
		CHECK(!readRom(simIo(s), nr, buf.data(), kRomMax, &rr) && s.writes.empty(), "unresolved");
	}
}

#include "tools/test_dcn_bc.inc"
#include "tools/test_dcn_dl.inc"
#include "tools/test_dcn_so.inc"
#include "tools/test_dcn_watch.inc"
#include "tools/test_dcn_lowpower.inc"
#include "tools/test_dcn_flip.inc"

int main(int argc, char **argv)
{
	gR = goldenRegs();
	testTable(argc > 1 ? argv[1] : nullptr, argc > 2 ? argv[2] : nullptr, argc > 3 ? argv[3] : nullptr);
	testSurvey();
	testVbios();
	testDmub(argc > 4 ? argv[4] : nullptr);
	testDdc();
	testSubmit();
	testDplink();
	testScanout();
	testScanoutQhd();
	testModelMap();
	testFbActive();
	testDcnWatch();
	testDcnRelinkWatch();
	testRelink();
	testLowPower();
	testFlip();
	std::printf("test_dcn: %d passed, %d failed\n", gPass, gFail);
	return gFail ? 1 : 0;
}
