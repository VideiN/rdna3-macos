// SPDX-License-Identifier: MIT
// test_dcn part 4 (included by tools/test_dcn.cpp after part 3): task 026 Stage E — amd/dcn32_scanout: the kE table
// rules, mode choice from the G93SC EDID, the closed-form DLG / TTU against Vermilion's Linux captures
// (phx_p0_plan_1080p60.inc / phx_p0_plan_1080p144.inc, MIT), the link choice, the preconditions, and the whole
// enable / teardown on a simulated pipe 0 + DIG4 + DP sink (the Stage D simulator underneath).

#include <memory>

#include "amd/dcn32_scanout.hpp"

// The Samsung Odyssey G93SC EDID as Stage C read it (026_e0_ioreg.plist, connector path 1).
static const uint8_t kG93Edid[256] = {
	0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x4c, 0x2d, 0x56, 0x74, 0x31, 0x4e, 0x52, 0x30,
	0x1f, 0x21, 0x01, 0x04, 0xb5, 0x77, 0x22, 0x78, 0x3a, 0xe0, 0x95, 0xae, 0x4e, 0x3a, 0xbb, 0x25,
	0x0c, 0x50, 0x54, 0xbf, 0xef, 0x80, 0x71, 0x4f, 0x81, 0x00, 0x81, 0xc0, 0x81, 0x80, 0xa9, 0xc0,
	0xb3, 0x00, 0x95, 0x00, 0xd1, 0xc0, 0x56, 0x5e, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20,
	0x35, 0x00, 0xa9, 0x50, 0x41, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x32, 0x78, 0x1e,
	0xb7, 0x32, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x4f,
	0x64, 0x79, 0x73, 0x73, 0x65, 0x79, 0x20, 0x47, 0x39, 0x33, 0x53, 0x43, 0x00, 0x00, 0x00, 0xff,
	0x00, 0x48, 0x4e, 0x54, 0x57, 0x37, 0x30, 0x30, 0x32, 0x38, 0x30, 0x0a, 0x20, 0x20, 0x01, 0xe0,
	0x02, 0x03, 0x11, 0xf1, 0x44, 0x90, 0x1f, 0x04, 0x13, 0x23, 0x09, 0x07, 0x07, 0x83, 0x01, 0x00,
	0x00, 0x6f, 0xc2, 0x00, 0xa0, 0xa0, 0xa0, 0x55, 0x50, 0x30, 0x20, 0x35, 0x00, 0xa9, 0x50, 0x41,
	0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xa2,
};

static void fixSum(uint8_t *b)
{
	uint8_t s = 0;
	for (int i = 0; i < 127; i++)
		s = static_cast<uint8_t>(s + b[i]);
	b[127] = static_cast<uint8_t>(-s);
}

// ---- simulator: pipe 0 + the Stage D DIG / DP / sink model ---------------------------------------------------------
struct So {
	Lk lk;
	bool noInuse = false;
	bool underflow = false, fifoStuck = false, streamStuck = false, noFetch = false, otgStuck = false, dtoStuck = false;
	uint64_t masterOnUs = 0;
	bool masterOn = false;
	int failWriteAt = -1;   // drop a write (as a refused write would): count of So writes
	unsigned oversleepPct = 0;   // every delay lasts this much longer (IOSleep), on the clock only
	unsigned nWrites = 0;
};
static uint32_t soDw(dcn32::Reg r) { return dw(r); }
static uint32_t soR(void *c, uint32_t d)
{
	So &s = *static_cast<So *>(c);
	using namespace dcn32;
	uint32_t v = lkR(&s.lk, d);
	if (d == soDw(OTG0_OTG_STATUS_FRAME_COUNT)) {
		if (!s.masterOn)
			return 0;
		// the frame rate the DTO really gives: phase / modulo x DPREFCLK / (htotal x vtotal)
		const uint64_t phase = lkR(&s.lk, soDw(DP_DTO0_PHASE)), mod = lkR(&s.lk, soDw(DP_DTO0_MODULO));
		const uint64_t ht = (lkR(&s.lk, soDw(OTG0_OTG_H_TOTAL)) & 0x7fff) + 1, vt = (lkR(&s.lk, soDw(OTG0_OTG_V_TOTAL)) & 0x7fff) + 1;
		if (!mod || !(lkR(&s.lk, soDw(OTG0_PIXEL_RATE_CNTL)) & 0x10))
			return 0;
		const double pclk = static_cast<double>(phase) / static_cast<double>(mod) * scanout::kDpRefClkHz;
		const double fps = pclk / static_cast<double>(ht * vt);
		return static_cast<uint32_t>(static_cast<double>(s.lk.us - s.masterOnUs) * fps / 1e6) & 0xffffff;
	}
	if (d == soDw(ODM0_OPTC_INPUT_GLOBAL_CONTROL) && s.underflow && s.masterOn)
		v |= 0x400;
	return v;
}
static void soW(void *c, uint32_t d, uint32_t v)
{
	So &s = *static_cast<So *>(c);
	using namespace dcn32;
	if (static_cast<int>(s.nWrites++) == s.failWriteAt)
		return;
	auto set = [&](dcn32::Reg r, uint32_t x) { s.lk.reg[soDw(r)] = x; };
	const uint32_t old = lkR(&s.lk, d);
	lkW(&s.lk, d, v);
	if (d == soDw(ODM0_OPTC_INPUT_CLOCK_CONTROL))
		set(ODM0_OPTC_INPUT_CLOCK_CONTROL, (v & 1) ? (v | 4) : (v & ~4u));
	else if (d == soDw(OTG0_OTG_CLOCK_CONTROL))
		set(OTG0_OTG_CLOCK_CONTROL, ((v & 1) ? (v | 0x100) : (v & ~0x100u)) & ~0x10000u);
	else if (d == soDw(OPP_PIPE0_OPP_PIPE_CONTROL))
		set(OPP_PIPE0_OPP_PIPE_CONTROL, (v & 1) ? (v | 2) : (v & ~2u));
	else if (d == soDw(OTG0_PIXEL_RATE_CNTL))
		set(OTG0_PIXEL_RATE_CNTL, ((v & 0x10) && !s.dtoStuck ? (v | 0x80) : (v & ~0x80u)) & ~(v & 0xc000u) & ~0u);
	else if (d == soDw(OTG0_OTG_CONTROL)) {
		const bool on = (v & 1) && !s.otgStuck;
		if (on && !s.masterOn) {
			s.masterOn = true;
			s.masterOnUs = s.lk.us;
		}
		if (!(v & 1))
			s.masterOn = false;
		set(OTG0_OTG_CONTROL, on ? (v | 0x10000) : (v & ~0x10000u));
	} else if (d == soDw(OTG0_OTG_MASTER_UPDATE_LOCK)) {
		set(OTG0_OTG_MASTER_UPDATE_LOCK, (v & 1) ? 0x101 : 0);
		if (!(v & 1) && (old & 1) && !(lkR(&s.lk, soDw(HUBP0_DCHUBP_CNTL)) & 1) && !s.noFetch) {   // latch at unlock
			set(HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE, lkR(&s.lk, soDw(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS)));
			set(HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE_HIGH, lkR(&s.lk, soDw(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH)));
			if (!s.noInuse) {
				set(HUBPREQ0_DCSURF_SURFACE_INUSE, lkR(&s.lk, soDw(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS)));
				set(HUBPREQ0_DCSURF_SURFACE_INUSE_HIGH, lkR(&s.lk, soDw(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH)));
			}
		}
	} else if (d == soDw(DIG4_DIG_FIFO_CTRL0)) {
		uint32_t x = v & 0x1ffu;
		if ((v & 2) && !s.fifoStuck)
			x |= 0x100000;
		set(DIG4_DIG_FIFO_CTRL0, x);
	} else if (d == soDw(DP4_DP_VID_STREAM_CNTL)) {
		const bool on = (v & 1) && s.lk.phyOn && !s.streamStuck;
		set(DP4_DP_VID_STREAM_CNTL, on ? (v | 0x10000) : (v & ~0x10000u));
	} else if (d == soDw(ODM0_OPTC_INPUT_GLOBAL_CONTROL)) {
		set(ODM0_OPTC_INPUT_GLOBAL_CONTROL, v & ~0x1400u);
		// an injected underflow is an ongoing condition: the clear does not stop it
	} else if (d == soDw(HUBP0_DCHUBP_CNTL)) {
		set(HUBP0_DCHUBP_CNTL, v & ~0xf0000000u);
	}
}
static void soUs(void *c, uint32_t us)
{
	So &s = *static_cast<So *>(c);
	s.lk.us += us + us * s.oversleepPct / 100u;
}
static uint64_t soNow(void *c) { return static_cast<So *>(c)->lk.us; }
static int soDmub(void *c, const uint32_t cmd[16], uint32_t *us) { return lkDmub(&static_cast<So *>(c)->lk, cmd, us); }
static int soAuxRd(void *c, uint32_t a, uint8_t *b, unsigned n) { return lkAuxRd(&static_cast<So *>(c)->lk, a, b, n); }
static int soAuxWr(void *c, uint32_t a, const uint8_t *b, unsigned n)
{
	return lkAuxWr(&static_cast<So *>(c)->lk, a, b, n);
}
static dplink::Io soIo(So &s) { return dplink::Io{&s, soR, soW, soDmub, soAuxRd, soAuxWr, soUs}; }
// the E0 cold state (026_e0_summary.txt, survey_after_d of a rombar=0 boot)
static void soInit(So &s)
{
	using namespace dcn32;
	lkInit(s.lk, 4);
	auto set = [&](dcn32::Reg r, uint32_t x) { s.lk.reg[soDw(r)] = x; };
	set(DOMAIN0_PG_STATUS, 0x10000000);
	set(DCHUBBUB_GLOBAL_TIMER_CNTL, 0x1002);
	set(DCHUBBUB_DET0_CTRL, 3);
	set(DCHUBBUB_COMPBUF_CTRL, 0x00040202);
	set(DCHUBBUB_ARB_DRAM_STATE_CNTL, 0x1000);
	set(DCN_VM_FB_LOCATION_BASE, 0x8000);
	set(DCN_VM_FB_LOCATION_TOP, 0x85ff);
	set(HUBPREQ0_DCN_VM_SYSTEM_APERTURE_LOW_ADDR, 0x200000);
	set(HUBPREQ0_DCN_VM_SYSTEM_APERTURE_HIGH_ADDR, 0x217fff);
	for (dcn32::Reg r : {OTG0_OTG_CONTROL, OTG1_OTG_CONTROL, OTG2_OTG_CONTROL, OTG3_OTG_CONTROL})
		set(r, 0x300);
	set(OTG_PIXEL_RATE_DIV, 0xdb6);
	set(OTG0_PIXEL_RATE_CNTL, 0xc000);
	set(HUBP0_DCHUBP_CNTL, 0x000f100b);
	set(HUBP0_HUBP_CLK_CNTL, 0x00500000);
	set(HUBP0_DCSURF_SURFACE_CONFIG, 8);
	set(HUBP0_DCSURF_TILING_CONFIG, 0x80);
	set(HUBPRET0_HUBPRET_CONTROL, 0x00e40000);
	set(HUBPREQ0_DCSURF_FLIP_CONTROL, 0x04100000);
	set(DPP_TOP0_DPP_CONTROL, 0x70000000);
	set(MPCC0_MPCC_TOP_SEL, 0xf);
	set(MPCC0_MPCC_BOT_SEL, 0xf);
	set(MPCC0_MPCC_OPP_ID, 0xf);
	set(MPCC0_MPCC_CONTROL, 0xffff0461);
	set(MPC_OUT0_MUX, 0x400f);
	set(DIG4_DIG_FIFO_CTRL0, 0x1c);
	set(DIG4_DIG_BE_CNTL, 0x40000000);
	set(DP4_DP_VID_STREAM_CNTL, 0x00100200);
	set(DP4_DP_STEER_FIFO, 0x3f000000);
	set(DSCL0_LB_MEMORY_CTRL, 0x3f00);
}
static uint32_t soReg(So &s, dcn32::Reg r) { return lkR(&s.lk, soDw(r)); }

static void testScanout()
{
	using namespace scanout;
	using namespace dcn32;
	std::printf("scanout\n");
	// ---- the kE table rules ----
	unsigned stat = 0, perDig[5] = {};
	for (unsigned i = 0; i < kNumRegs; i++) {
		const RegDef &d = kRegs[i];
		if (!(d.flags & kE))
			continue;
		const std::string n = d.name;
		CHECK(d.flags == (kS | kE), "%s: kE is kS | kE only (read before written, never kW / kL / kF)", d.name);
		const bool dig = n.compare(0, 3, "DIG") == 0 && n.size() > 4 && n[3] >= '0' && n[3] <= '4' && n[4] == '_';
		const bool dp = n.compare(0, 2, "DP") == 0 && n.size() > 3 && n[2] >= '0' && n[2] <= '4' && n[3] == '_';
		if (dig || dp) {
			perDig[dig ? n[3] - '0' : n[2] - '0']++;
			continue;
		}
		stat++;
		// pipe 0 only: an instanced block name carries instance 0
		static const char *const kInst[] = {"OTG", "ODM", "VTG", "OPP_PIPE", "DPG", "HUBPREQ", "HUBPRET", "HUBP",
		                                    "DPP_TOP", "CNVC_CFG", "CM", "DSCL", "MPCC", "MPC_OUT", "DP_DTO"};
		bool known = n == "DCHUBBUB_ARB_DRAM_STATE_CNTL";
		bool wm = false;   // R-c: exactly the 36 registers of the four watermark sets
		for (unsigned st = 0; st < kWmSets && !wm; st++) {
			Reg wr_[kWmRegsPerSet];
			uint32_t wv_[kWmRegsPerSet];
			wmRegs(st, wr_, wv_);
			for (Reg x : wr_)
				wm |= n == kRegs[x].name;
		}
		known |= wm;
		for (const char *p : kInst) {
			const size_t l = std::strlen(p);
			if (!known && n.compare(0, l, p) == 0 && n.size() > l + 1 && n[l] == '0' && n[l + 1] == '_')
				known = true;
		}
		CHECK(known, "%s: a kE register outside pipe 0 / the arbiter", d.name);
		static const char *const kNever[] = {"DET", "COMPBUF", "SDPIF", "DCN_VM_", "DOMAIN", "DC_IP_REQUEST", "DENTIST",
		                                     "DPPCLK", "GLOBAL_TIMER", "WATERMARK_CHANGE", "APERTURE", "PIXEL_RATE_DIV",
		                                     "OTG1", "OTG2", "OTG3", "HUBP1", "MMVM"};
		for (const char *f : kNever)
			CHECK(wm || n.find(f) == std::string::npos, "%s: kE but matches never-written %s", d.name, f);
	}
	for (unsigned i = 0; i < 5; i++)
		CHECK(perDig[i] == 17, "DIG%u / DP%u: %u kE stream registers (17)", i, i, perDig[i]);
	Reg plan[256];
	const unsigned np = planRegs(4, plan, 256);
	CHECK(np == stat + 17 && np <= 256, "Stage E allow-lists %u registers (%u pipe 0 + 17 DIG4)", np, stat);
	bool others = false;
	for (unsigned i = 0; i < np; i++)
		others |= std::strstr(kRegs[plan[i]].name, "DIG3_") || std::strstr(kRegs[plan[i]].name, "DP3_");
	CHECK(!others, "planRegs(4) holds no other DIG instance");
	CHECK(regAllowed(DP4_DP_VID_M, 4) && !regAllowed(DP3_DP_VID_M, 4) && !regAllowed(DP4_DP_VID_M, 3),
	      "a DP stream register only for its instance");
	CHECK(!regAllowed(DP4_DP_LINK_CNTL, 4) && !regAllowed(OTG1_OTG_CONTROL, 4) && !regAllowed(DCHUBBUB_DET0_CTRL, 4),
	      "kL / other OTG / DET are not Stage E's");
	CHECK(!regAllowed(OTG0_OTG_CONTROL, 5), "DIG 5 refused");
	CHECK(writeAllowed(gR, 4, dw(OTG0_OTG_H_TOTAL)) && !writeAllowed(gR, 4, dw(OTG1_OTG_CONTROL)) &&
	          !writeAllowed(gR, 4, 0x1A751) && !writeAllowed(gR, 4, 0),
	      "writeAllowed by dword");
	unsigned w = 0;
	for (unsigned i = 0; i < kNumRegs; i++)
		w += (kRegs[i].flags & kW) != 0;
	CHECK(w + 1 + dplink::kTrainRegs + np <= 288, "DCN sub-budget 288: %u kW + ROM + 8 kL + %u kE", w, np);
	std::printf("scanout: %u kE registers allow-listed for one DIG (%u pipe 0)\n", np, stat);

	{
		Reg sr[kStatusRegs];
		bool ro = statusRegs(4, sr);
		for (Reg x : sr)
			ro &= (kRegs[x].flags & kS) != 0;
		CHECK(ro && sr[4] == DP4_DP_VID_STREAM_CNTL && sr[5] == DIG4_DIG_FIFO_CTRL0 && !statusRegs(5, sr),
		      "status registers: surveyed (read-safe), DIG4's stream / FIFO");
	}
	// ---- modes ----
	Mode m{};
	const char *why = nullptr;
	CHECK(pickMode(kG93Edid, 256, &m, &why) && m.source == kSrcVic && m.vic == 16 && m.pclkKhz == 148500 &&
	          m.hTotal == 2200 && m.vTotal == 1125 && m.hFront == 88 && m.hSync == 44 && m.vFront == 4 && m.vSync == 5 &&
	          !m.hNeg && !m.vNeg,
	      "G93SC: CTA VIC 16 (%s)", why ? why : "");
	{
		Mode d{};
		CHECK(dtdMode(kG93Edid + 0x36, &d) && d.hActive == 2560 && d.vActive == 1440 && d.pclkKhz == 241500 &&
		          d.hTotal == 2720 && d.vTotal == 1481 && d.hFront == 48 && d.hSync == 32 && d.vFront == 3 &&
		          d.vSync == 5 && !d.hNeg && d.vNeg,
		      "G93SC base DTD 2560x1440 (flags 0x1a: digital separate, +H -V)");
	}
	{   // no VIC 16 / 31: a 1920x1080 DTD in the base block
		uint8_t e[256];
		std::memcpy(e, kG93Edid, 256);
		e[128 + 5] = 0x04;   // SVDs: 4 (720p) only
		e[128 + 6] = 0x04;
		e[128 + 7] = 0x04;
		e[128 + 8] = 0x04;
		fixSum(e + 128);
		Mode d{};
		CHECK(!pickMode(e, 256, &d, &why) && why, "no 1080p VIC, no 1080p DTD -> refused (%s)", why ? why : "");
		// base DTD 0 -> CEA 1080p60 as a DTD (02 3a 80 18 71 38 2d 40 58 2c 45 00 ...)
		static const uint8_t k1080[18] = {0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58,
		                                  0x2c, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e};
		std::memcpy(e + 0x36, k1080, 18);
		fixSum(e);
		CHECK(pickMode(e, 256, &d, &why) && d.source == kSrcDtd && d.pclkKhz == 148500 && d.hTotal == 2200 &&
		          d.vTotal == 1125 && d.hFront == 88 && d.hSync == 44 && d.vFront == 4 && d.vSync == 5 && !d.hNeg && !d.vNeg,
		      "a 1080p DTD is taken when no VIC matches");
		CHECK(findPolicy(d, 50000) != nullptr, "the DTD 1080p60 has the VIC 16 policy");
		e[0x40] ^= 1;   // base checksum broken
		CHECK(!pickMode(e, 256, &d, &why), "bad base checksum refused");
		uint8_t s[256];
		std::memcpy(s, kG93Edid, 256);
		s[128 + 5] = 0x9f;   // 31 native first
		s[128 + 6] = 0x10;
		fixSum(s + 128);
		CHECK(pickMode(s, 256, &d, &why) && d.vic == 16, "VIC 16 preferred over 31 whatever the SVD order");
		s[128 + 6] = 0x04;
		fixSum(s + 128);
		CHECK(pickMode(s, 256, &d, &why) && d.vic == 31 && d.hTotal == 2640 && !findPolicy(d, 50000),
		      "VIC 31 (1080p50) picked but has no validated policy");
	}
	CHECK(!pickMode(kG93Edid, 100, &m, &why) && !pickMode(nullptr, 256, &m, &why), "short / null EDID");
	CHECK(pickMode(kG93Edid, 128, &m, &why) == false, "base block only: no 1080p");
	CHECK(pickMode(kG93Edid, 256, &m, &why), "back to VIC 16");

	// ---- DLG vs the Linux captures (Vermilion phx_p0_plan_1080p60.inc / phx_p0_plan_1080p144.inc) ----
	CHECK(dchubRefKhz(0x1002) == 50000 && dchubRefKhz(0x0002) == 0 && dchubRefKhz(0x1000) == 0, "refclk 50 MHz");
	Dlg d{};
	CHECK(computeDlg(m, 50000, &d), "dlg 1080p60");
	CHECK(d.vstartup == 0x2c && d.vupdateOffset == 0x226 && d.vtg == 0x04610002, "60: VSTARTUP 0x%x VUPDATE 0x%x VTG 0x%x",
	      d.vstartup, d.vupdateOffset, d.vtg);
	CHECK(d.blankOffset0 == 0x00290040 && d.blankOffset1 == 0x1188 && d.dstDimensions == 0x2e4bd &&
	          d.perLineDelivery == 0x286 && d.ttuQosWm == 0x0b920000,
	      "60: BO0 0x%x BO1 0x%x DST 0x%x PLD 0x%x QOS 0x%x", d.blankOffset0, d.blankOffset1, d.dstDimensions,
	      d.perLineDelivery, d.ttuQosWm);
	CHECK(d.refFreqToPix >= 0x2b18f - 2 && d.refFreqToPix <= 0x2b18f + 2, "60: REF_FREQ_TO_PIX 0x%x vs 0x2b18f +-2",
	      d.refFreqToPix);
	{
		const Mode m144{325670, 2056, 1920, 24, 32, 1100, 1080, 3, 5, false, false, 0, kSrcDtd};
		Dlg e{};
		CHECK(computeDlg(m144, 50000, &e), "dlg 1080p144");
		CHECK(e.vstartup == 0x13 && e.vupdateOffset == 0x202 && e.vtg == 0x04490001 && e.blankOffset0 == 0x00110011 &&
		          e.blankOffset1 == 0x1128 && e.dstDimensions == 0x13ba8 && e.perLineDelivery == 0x126 &&
		          e.ttuQosWm == 0x04ee0000 && e.refFreqToPix >= 0x13a6d - 2 && e.refFreqToPix <= 0x13a6d + 2,
		      "144: VSTARTUP 0x%x VUPD 0x%x VTG 0x%x BO0 0x%x BO1 0x%x DST 0x%x PLD 0x%x QOS 0x%x REF 0x%x", e.vstartup,
		      e.vupdateOffset, e.vtg, e.blankOffset0, e.blankOffset1, e.dstDimensions, e.perLineDelivery, e.ttuQosWm,
		      e.refFreqToPix);
		CHECK(!findPolicy(m144, 50000), "1080p144 has no validated policy (refused)");
	}
	CHECK(!computeDlg(m, 0, &d), "refclk 0 refused");
	const Policy *pol = findPolicy(m, 50000);
	CHECK(pol && pol->vupdateWidth == 0x6a && pol->vready == 0x95 && pol->dstAfterScaler == 0x33 &&
	          pol->perLineDeliveryPre == 0x13f && pol->prefetch == 0x2f092492 && pol->vblank[0] == 0x201 &&
	          pol->globalTtu == 0xe0005c6c && pol->surf0Ttu0 == 0x08005631 && pol->surf0Ttu1 == 0x2a88,
	      "VIC 16 policy = phx_p0_plan_1080p60.inc");
	CHECK(!findPolicy(m, 100000), "another refclk refused");
	CHECK(computeDlg(m, 50000, &d), "dlg again");

	// ---- link / stream ----
	dplink::Sink sink{};
	CHECK(dplink::parseSink(kG93Caps, kG93Ext, true, &sink), "G93 sink");
	dplink::Link l{};
	CHECK(pickScanLink(sink, 148500, &l) && l.rate == dplink::kHbr && l.lanes == 4, "1.5x rule: HBR x4");
	{
		dplink::Sink r = sink;
		r.maxRate = dplink::kRbr;
		CHECK(!pickScanLink(r, 148500, &l), "RBR x4 (1.45x) refused");
		r = sink;
		r.maxLanes = 2;
		CHECK(pickScanLink(r, 148500, &l) && l.rate == dplink::kHbr2 && l.lanes == 2, "x2 sink: HBR2 x2");
	}
	CHECK(pickScanLink(sink, 148500, &l), "again HBR x4");
	CHECK(vidM(148500, dplink::kHbr) == 0x4666 && vidM(148500, dplink::kRbr) == 0x7555, "DP_VID_M");
	uint32_t ms[4];
	msa(m, ms);
	CHECK(ms[0] == 0x08980465 && ms[1] == 0x00c00029 && ms[2] == 0x002c0005 && ms[3] == 0x07800438, "MSA = the capture");

	// ---- preconditions ----
	dplink::Conn k{};
	{
		const vbios::Connector c{1, vbios::kDP, 4, 4, 4, 0x94, 5, 0x3213, 0x2121};
		CHECK(dplink::connFrom(c, &k) && k.dig == 4, "DP E");
	}
	constexpr uint64_t kOff = 0x3D000000ull;
	{
		So s;
		soInit(s);
		Pre p{};
		readPre(soIo(s), gR, 4, kOff, &p);
		CHECK(p.surfMc == 0x803D000000ull && p.refKhz == 50000 && !judgePre(p), "E0 state passes: MC 0x%llx (%s)",
		      (unsigned long long)p.surfMc, judgePre(p) ? judgePre(p) : "ok");
		struct F {
			dcn32::Reg r;
			uint32_t v;
			const char *what;
		} const faults[] = {
			{DOMAIN0_PG_STATUS, 0x40000000, "power-gated"},
			{DCHUBBUB_GLOBAL_TIMER_CNTL, 0x0002, "global timer"},
			{DCHUBBUB_DET0_CTRL, 2, "DET0"},
			{DCHUBBUB_COMPBUF_CTRL, 0x80040202, "COMPBUF"},
			{DCN_VM_FB_LOCATION_TOP, 0x8000, "FB_LOCATION"},
			{HUBPREQ0_DCN_VM_SYSTEM_APERTURE_HIGH_ADDR, 0x200100, "aperture"},
			{DCN_VM_FAULT_STATUS, 0x80000001, "VM_FAULT"},
			{OTG2_OTG_CONTROL, 0x10301, "already running"},
			{OTG_PIXEL_RATE_DIV, 0xdb2, "PIXEL_RATE_DIV"},
			{DIG4_DIG_BE_EN_CNTL, 0x101, "BE"},
			{DP4_DP_VID_STREAM_CNTL, 0x00110201, "stream"},
		};
		for (const F &f : faults) {
			So t;
			soInit(t);
			t.lk.reg[dw(f.r)] = f.v;
			Pre q{};
			readPre(soIo(t), gR, 4, kOff, &q);
			const char *w2 = judgePre(q);
			CHECK(w2 && std::strstr(w2, f.what), "precondition %s -> %s", f.what, w2 ? w2 : "(passed)");
		}
		Pre q = p;
		q.surfMc += 4;
		CHECK(judgePre(q) && std::strstr(judgePre(q), "aligned"), "unaligned MC");
		q = p;
		q.dig = 7;
		CHECK(judgePre(q) != nullptr, "no DIG");
	}

	// ---- the full run on the simulator ----
	const Opts o{};
	auto run = [&](So &s, const Opts &op, Report &rep, dplink::State &st) {
		Pre p{};
		readPre(soIo(s), gR, 4, kOff, &p);
		Opts oc = op;
		oc.nowUs = soNow;
		oc.clockCtx = &s;
		return enable(soIo(s), gR, k, sink, m, p, oc, kD0, &st, &rep);
	};
	{
		So s;
		soInit(s);
		auto rep = std::make_unique<Report>();
		dplink::State st{};
		const int rc = run(s, o, *rep, st);
		CHECK(rc == kOk && !std::strcmp(rep->step, "live"), "enable: %s at %s (%s)", rcName(rc), rep->step,
		      rep->why ? rep->why : "");
		CHECK(rep->m.bad == 0 && rep->m.frames >= 59 && rep->m.frames <= 61 && rep->m.hzX100 >= 5900 &&
		          rep->m.hzX100 <= 6100,
		      "E1: bad 0x%x, %u frames / s (%u.%02u Hz)", rep->m.bad, rep->m.frames, rep->m.hzX100 / 100,
		      rep->m.hzX100 % 100);
		CHECK(rep->link.rate == dplink::kHbr && rep->link.lanes == 4 && rep->vidM == 0x4666 && rep->train.kept,
		      "trained HBR x4, kept live, VID_M 0x%x", rep->vidM);
		CHECK(rep->m.underflowSamples == 0 && rep->m.samples == 100, "100 underflow samples, 0 set");
		CHECK(rep->stage == (kStageArb | kStageClk | kStageOtg | kStageDig | kStageLink | kStageStream | kStagePlane),
		      "every stage applied (0x%x)", rep->stage);
		CHECK(rep->refused == 0 && rep->writes == rep->logN && rep->writes < 300, "%u writes logged, 0 refused",
		      rep->writes);
		CHECK(st.dmubSent >= 2 && !st.dmubDead && s.lk.cmds.size() == st.dmubSent, "DMUB: ENABLE + VS commands only");
		bool txOnly = true;
		for (auto &c : s.lk.cmds)
			txOnly &= c[0] == dplink::kTxHdr;
		CHECK(txOnly, "no DMUB command but DIG1_TRANSMITTER_CONTROL");
		// the values that reached the hardware
		CHECK(soReg(s, DP_DTO0_PHASE) == 148500000u && soReg(s, DP_DTO0_MODULO) == kDpRefClkHz &&
		          (soReg(s, OTG0_PIXEL_RATE_CNTL) & 0x333b) == 0x1010 && !(soReg(s, OTG0_PIXEL_RATE_CNTL) & 0xc000),
		      "DTO 148.5 MHz / DPREFCLK, PIXEL_RATE_CNTL DTO + SRC_SEL 1, DIO errors cleared");
		CHECK(soReg(s, OTG_PIXEL_RATE_DIV) == 0xdb6, "OTG_PIXEL_RATE_DIV untouched");
		CHECK(soReg(s, OTG0_OTG_H_TOTAL) == 0x897 && soReg(s, OTG0_OTG_H_BLANK_START_END) == 0x00c00840 &&
		          soReg(s, OTG0_OTG_H_SYNC_A) == 0x002c0000 && soReg(s, OTG0_OTG_V_TOTAL) == 0x464 &&
		          soReg(s, OTG0_OTG_V_BLANK_START_END) == 0x00290461 && soReg(s, OTG0_OTG_V_SYNC_A) == 0x00050000,
		      "OTG0 timing = the capture");
		CHECK(soReg(s, OTG0_OTG_VSTARTUP_PARAM) == 0x2c && soReg(s, OTG0_OTG_VUPDATE_PARAM) == 0x006a0226 &&
		          soReg(s, OTG0_OTG_VREADY_PARAM) == 0x95 && soReg(s, VTG0_CONTROL) == 0x84610002,
		      "VSTARTUP / VUPDATE / VREADY / VTG0 = the capture (+ VTG enable)");
		CHECK((soReg(s, OTG0_OTG_CONTROL) & 0x00307301) == 0x1201, "OTG0_CONTROL DP + MASTER_EN");
		CHECK(soReg(s, ODM0_OPTC_DATA_SOURCE_SELECT) == 0xfff00000 && (soReg(s, DPG0_DPG_CONTROL) & 1) == 0,
		      "ODM0 <- OPP0, DPG off");
		CHECK(soReg(s, HUBPREQ0_BLANK_OFFSET_0) == 0x00290040 && soReg(s, HUBPREQ0_DST_DIMENSIONS) == 0x2e4bd &&
		          soReg(s, HUBPREQ0_DCN_TTU_QOS_WM) == 0x0b920000 && soReg(s, HUBPREQ0_PREFETCH_SETTINGS) == 0x2f092492 &&
		          soReg(s, HUBPREQ0_DCN_GLOBAL_TTU_CNTL) == 0xe0005c6c,
		      "HUBPREQ0 DLG / TTU");
		CHECK(soReg(s, HUBPREQ0_DCSURF_SURFACE_PITCH) == 0x77f &&
		          soReg(s, HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION) == 0x04380780 &&
		          soReg(s, DSCL0_RECOUT_SIZE) == 0x04380780 && soReg(s, DSCL0_MPC_SIZE) == 0x04380780,
		      "pitch 1919, viewport / recout / MPC 1920x1080");
		CHECK(soReg(s, HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS) == 0x3D000000 &&
		          soReg(s, HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH) == 0x80 &&
		          soReg(s, HUBPREQ0_DCSURF_SURFACE_INUSE) == 0x3D000000,
		      "surface 0x80_3D00_0000, in use");
		CHECK((soReg(s, HUBP0_DCHUBP_CNTL) & 0x0b00f7f5) == 0 && soReg(s, HUBP0_HUBP_CLK_CNTL) == 0x00511111 &&
		          soReg(s, DPP_TOP0_DPP_CONTROL) == 0x70000010,
		      "HUBP0 unblanked, TTU on, VTG 0; HUBP / DPP clocks");
		CHECK(soReg(s, MPCC0_MPCC_TOP_SEL) == 0 && soReg(s, MPCC0_MPCC_BOT_SEL) == 0xf &&
		          soReg(s, MPCC0_MPCC_OPP_ID) == 0 && soReg(s, MPC_OUT0_MUX) == 0x4100,
		      "MPCC0: DPP0 -> OPP0, MPC_OUT0 = MPCC0 (0x%x)", soReg(s, MPC_OUT0_MUX));
		CHECK(soReg(s, DIG4_DIG_FE_CNTL) == 0x100 && soReg(s, DIG4_DIG_BE_CNTL) == 0x40001000 &&
		          soReg(s, DIG4_DIG_FIFO_CTRL0) == 0x1d,
		      "DIG4 FE <- OTG0, BE DP SST <- FE4, FIFO enabled");
		CHECK(soReg(s, DP4_DP_VID_M) == 0x4666 && soReg(s, DP4_DP_VID_N) == 0x8000 &&
		          soReg(s, DP4_DP_VID_TIMING) == 0x100 && soReg(s, DP4_DP_PIXEL_FORMAT) == 0x01000000 &&
		          soReg(s, DP4_DP_MSA_TIMING_PARAM1) == 0x08980465 && soReg(s, DP4_DP_VID_STREAM_CNTL) == 0x00110001,
		      "DP4 stream: M/N, 1 ppc, MSA, enabled + status");
		CHECK(soReg(s, DCHUBBUB_ARB_DRAM_STATE_CNTL) == 0x1002, "arbiter: self-refresh forced off (0x1002)");
		// R-c: the watermark sets B, C, D, then A right after the arbiter write, wm144.sh's values and order
		CHECK(rep->wmWritten && !rep->wmSkip, "watermarks written (%s)", rep->wmSkip ? rep->wmSkip : "");
		CHECK(rep->logN > kWmWrites && rep->log[0].reg == DCHUBBUB_ARB_DRAM_STATE_CNTL, "arbiter first");
		{
			unsigned at = 1;
			bool order = true;
			for (unsigned i = 0; i < kWmSets; i++) {
				Reg wr_[kWmRegsPerSet];
				uint32_t wv_[kWmRegsPerSet];
				wmRegs(kWmOrder[i], wr_, wv_);
				for (unsigned j = 0; j < kWmRegsPerSet; j++, at++)
					order &= rep->log[at].reg == wr_[j] && rep->log[at].v == wv_[j] && soReg(s, wr_[j]) == wv_[j];
			}
			CHECK(order, "36 watermark writes in B, C, D, A order with the Linux DTN values");
		}
		CHECK(soReg(s, DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_A) == 0x50a1 &&
		          soReg(s, DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_A) == 0x281 &&
		          soReg(s, DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK_A) == 0x763 &&
		          soReg(s, DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_B) == 0x4fe8 &&
		          soReg(s, DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_C) == 0xc45 &&
		          soReg(s, DCHUBBUB_ARB_FRAC_URG_BW_NOM_D) == 0x3b && soReg(s, DCHUBBUB_ARB_ALLOW_SR_EXIT_WATERMARK_D) == 0x96b,
		      "set A UCLK 0x50a1 / URG 0x281 / FCLK 0x763, B UCLK 0x4fe8, C 0xc45, D NOM 0x3b");
		CHECK(s.lk.dpcd[0x600] == 1 && s.lk.phyOn, "sink in D0, PHY on");
		// nothing outside the plan was written
		std::set<uint32_t> okDw;
		for (unsigned i = 0; i < np; i++)
			okDw.insert(dw(plan[i]));
		dcn32::Reg t[dplink::kTrainRegs];
		dplink::trainRegs(s.lk.g, t);
		for (dcn32::Reg x : t)
			okDw.insert(dw(x));
		unsigned stray = 0;
		for (auto &wv : s.lk.writes)
			stray += !okDw.count(wv.first);
		CHECK(stray == 0, "every MMIO write on the plan's allow-list (%u stray)", stray);
		// teardown
		Pre p{};
		readPre(soIo(s), gR, 4, kOff, &p);
		p.feCntl = 0;
		p.dramState = 0x1000;
		const unsigned cmds = static_cast<unsigned>(s.lk.cmds.size());
		const int td = teardown(soIo(s), gR, k, p, kD0, &st, rep.get());
		CHECK(td == kOk && rep->stage == 0 && rep->downBad == 0, "teardown ok (%s, bad 0x%x)", rcName(td), rep->downBad);
		CHECK(s.lk.cmds.size() == cmds + 1 && ((s.lk.cmds.back()[1] >> 8) & 0xff) == dplink::kTxDisable && !s.lk.phyOn,
		      "TRANSMITTER DISABLE sent last");
		CHECK(s.lk.dpcd[0x600] == 2, "sink to D3");
		CHECK(!(soReg(s, OTG0_OTG_CONTROL) & 1) && !(soReg(s, VTG0_CONTROL) & 0x80000000) &&
		          soReg(s, ODM0_OPTC_DATA_SOURCE_SELECT) == 0xffff0000 && (soReg(s, DPG0_DPG_CONTROL) & 0x71) == 0x41,
		      "OTG / VTG off, ODM source none, DPG black");
		CHECK((soReg(s, HUBP0_DCHUBP_CNTL) & 1) && soReg(s, MPCC0_MPCC_TOP_SEL) == 0xf && (soReg(s, MPC_OUT0_MUX) & 0xf) == 0xf,
		      "HUBP blanked, MPCC disconnected");
		CHECK(!(soReg(s, OTG0_PIXEL_RATE_CNTL) & 0x10) && soReg(s, DP_DTO0_PHASE) == 0, "DTO off");
		CHECK(!(soReg(s, DP4_DP_VID_STREAM_CNTL) & 0x10001) && soReg(s, DIG4_DIG_BE_CNTL) == 0x40000000 &&
		          soReg(s, DIG4_DIG_FIFO_CTRL0) == 0x1c && soReg(s, DIG4_DIG_FE_CNTL) == 0,
		      "stream off, BE source off, FIFO off, FE restored");
		CHECK(soReg(s, DCHUBBUB_ARB_DRAM_STATE_CNTL) == 0x1000, "arbiter restored");
		CHECK(rep->off.rc == dplink::kOk && rep->off.disableSent, "linkOff clean");
		const int td2 = teardown(soIo(s), gR, k, p, kD0, &st, rep.get());
		CHECK(td2 == kOk && rep->downWrites == 0, "a second teardown is a no-op");
	}
	{   // delays that oversleep by 7 % (IOSleep, s1a: "64 Hz"): the rate is frames over the measured time
		So s;
		soInit(s);
		s.oversleepPct = 7;
		auto rep = std::make_unique<Report>();
		dplink::State st{};
		CHECK(run(s, o, *rep, st) == kOk && rep->m.hzX100 >= 5900 && rep->m.hzX100 <= 6100 &&
		          rep->m.elapsedUs >= 1070000,
		      "oversleep: %u frames in %u us = %u.%02u Hz", rep->m.frames, rep->m.elapsedUs, rep->m.hzX100 / 100,
		      rep->m.hzX100 % 100);
		So s2;
		soInit(s2);
		s2.oversleepPct = 7;
		Pre p{};
		readPre(soIo(s2), gR, 4, kOff, &p);
		auto rep2 = std::make_unique<Report>();
		dplink::State st2{};
		enable(soIo(s2), gR, k, sink, m, p, o, kD0, &st2, rep2.get());   // no clock: the window is taken as elapsed
		CHECK(rep2->m.hzX100 >= 6300, "without the clock the oversleep reads high (%u.%02u Hz)", rep2->m.hzX100 / 100,
		      rep2->m.hzX100 % 100);
	}
	{   // SURFACE_INUSE stays 0 (s1a): not a failure, EARLIEST_INUSE is the fetched address
		So s;
		soInit(s);
		auto rep = std::make_unique<Report>();
		dplink::State st{};
		CHECK(run(s, o, *rep, st) == kOk, "baseline");
		So s3;
		soInit(s3);
		s3.noInuse = true;
		auto rep3 = std::make_unique<Report>();
		dplink::State st3{};
		CHECK(run(s3, o, *rep3, st3) == kOk && rep3->m.inuseLo == 0 && rep3->m.earliestLo == 0x3D000000,
		      "INUSE 0, EARLIEST_INUSE = the slice: live");
	}
	{   // -rdna3-scanbars: DPG colour squares stay on
		So s;
		soInit(s);
		auto rep = std::make_unique<Report>();
		dplink::State st{};
		Opts ob = o;
		ob.bars = true;
		CHECK(run(s, ob, *rep, st) == kOk && (soReg(s, DPG0_DPG_CONTROL) & 0x71) == 0x01, "scanbars: DPG squares on");
	}
	// ---- negative runs: each fails at its step and leaves the pipe dark ----
	struct N {
		const char *name;
		void (*setup)(So &);
		int rc;
		const char *step;
	} const neg[] = {
		{"OTG never starts", [](So &s) { s.otgStuck = true; }, kErrVerify, "e-g-verify"},
		{"DTO status never set", [](So &s) { s.dtoStuck = true; }, kErrClock, "e-b-clocks"},
		{"FIFO reset never done", [](So &s) { s.fifoStuck = true; }, kErrStream, "e-e-stream"},
		{"stream status never rises", [](So &s) { s.streamStuck = true; }, kErrStream, "e-e-stream"},
		{"no fetch", [](So &s) { s.noFetch = true; }, kErrPlane, "e-f-plane"},
		{"underflow", [](So &s) { s.underflow = true; }, kErrVerify, "e-g-verify"},
		{"CR never", [](So &s) { s.lk.crNever = true; }, kErrTrain, "e-d-train"},
		{"dmub dead at ENABLE", [](So &s) { s.lk.dmubDeadAt = 0; }, kErrDmubDead, "e-d-train"},
		{"link lost after training", [](So &s) { s.lk.linkLostAfter = true; }, kErrTrain, "e-d-train"},
	};
	for (const N &n : neg) {
		So s;
		soInit(s);
		n.setup(s);
		auto rep = std::make_unique<Report>();
		dplink::State st{};
		const int rc = run(s, o, *rep, st);
		CHECK(rc == n.rc && !std::strcmp(rep->step, n.step), "%s: %s at %s (want %s at %s; %s)", n.name, rcName(rc),
		      rep->step, rcName(n.rc), n.step, rep->why ? rep->why : "");
		CHECK(rep->stage == 0 && !(soReg(s, OTG0_OTG_CONTROL) & 1) && !(soReg(s, DP4_DP_VID_STREAM_CNTL) & 1) &&
		          !(soReg(s, OTG0_PIXEL_RATE_CNTL) & 0x10) && soReg(s, DCHUBBUB_ARB_DRAM_STATE_CNTL) == 0x1000,
		      "%s: torn down to dark", n.name);
		CHECK(!s.lk.phyOn || n.rc == kErrDmubDead, "%s: PHY off", n.name);
		if (n.rc == kErrDmubDead) {
			bool disable = false;
			for (size_t i = 1; i < s.lk.cmds.size(); i++)
				disable |= ((s.lk.cmds[i][1] >> 8) & 0xff) == dplink::kTxDisable;
			CHECK(st.dmubDead && !disable && s.lk.cmds.size() == 1, "%s: nothing sent after the dead ring", n.name);
		}
	}
	{   // refused before any write
		So s;
		soInit(s);
		auto rep = std::make_unique<Report>();
		dplink::State st{};
		Pre p{};
		readPre(soIo(s), gR, 4, kOff, &p);
		Mode bad = m;
		bad.hActive = 1680;
		CHECK(enable(soIo(s), gR, k, sink, bad, p, o, kD0, &st, rep.get()) == kErrMode && s.lk.writes.empty(),
		      "mode != slice: refused, 0 writes");
		Mode m50 = m;
		vicMode(31, &m50);
		CHECK(enable(soIo(s), gR, k, sink, m50, p, o, kD0, &st, rep.get()) == kErrPolicy && s.lk.writes.empty(),
		      "1080p50: no policy, 0 writes");
		dplink::Sink rbr = sink;
		rbr.maxRate = dplink::kRbr;
		CHECK(enable(soIo(s), gR, k, rbr, m, p, o, kD0, &st, rep.get()) == kErrLink && s.lk.writes.empty(),
		      "RBR-only sink: refused, 0 writes");
		Pre q = p;
		q.vmFault = 1;
		CHECK(enable(soIo(s), gR, k, sink, m, q, o, kD0, &st, rep.get()) == kErrPre && s.lk.writes.empty(),
		      "precondition: refused, 0 writes");
		q = p;
		q.dig = 3;
		CHECK(enable(soIo(s), gR, k, sink, m, q, o, kD0, &st, rep.get()) == kErrArg, "pre of another DIG");
		dplink::State dead{};
		dead.dmubDead = true;
		CHECK(enable(soIo(s), gR, k, sink, m, p, o, kD0, &dead, rep.get()) == kErrDmubDead && s.lk.writes.empty(),
		      "dmub dead: refused, 0 writes");
	}
	{   // R-c refusals: a DCHUB refclk other than 0x1002, or stutter not forced off -> no watermark write, still live
		CHECK(!wmSkipReason(0x1002, 0x1002) && wmSkipReason(0x1001, 0x1002) && wmSkipReason(0x1003, 0x1002) &&
		          wmSkipReason(0x1002, 0x1000) && wmSkipReason(0x1002, 0x1003) && wmSkipReason(0, 0x1002),
		      "wmSkipReason: only timer 0x1002 + stutter forced off");
		for (int c = 0; c < 2; c++) {
			So s;
			soInit(s);
			auto rep = std::make_unique<Report>();
			dplink::State st{};
			Pre p{};
			readPre(soIo(s), gR, 4, kOff, &p);
			if (c == 0)
				p.globalTimer = 0x1001;   // a refclk the values were not computed for (refKhz kept: policy still found)
			else
				s.failWriteAt = 0;        // the arbiter write never lands: stutter not forced off
			Opts oc = o;
			oc.nowUs = soNow;
			oc.clockCtx = &s;
			const int rc = enable(soIo(s), gR, k, sink, m, p, oc, kD0, &st, rep.get());
			bool wmw = false;
			for (auto &wv : s.lk.writes)
				for (unsigned st_ = 0; st_ < kWmSets; st_++) {
					Reg wr_[kWmRegsPerSet];
					uint32_t wv_[kWmRegsPerSet];
					wmRegs(st_, wr_, wv_);
					for (Reg x : wr_)
						wmw |= wv.first == dw(x);
				}
			CHECK(rc == kOk && !rep->wmWritten && rep->wmSkip && !wmw, "%s: no watermark write (%s), %s",
			      c ? "stutter not forced" : "wrong refclk", rep->wmSkip ? rep->wmSkip : "?", rcName(rc));
		}
	}
	{   // a dropped (refused-in-the-kext) write shows up as a failure, never as a silent pass
		So s;
		soInit(s);
		s.failWriteAt = 1 + kWmWrites;   // the ODM0 clock enable (after the arbiter + the 36 watermarks) never lands
		auto rep = std::make_unique<Report>();
		dplink::State st{};
		CHECK(run(s, o, *rep, st) == kErrClock, "dropped clock write -> clock failure");
	}
}
