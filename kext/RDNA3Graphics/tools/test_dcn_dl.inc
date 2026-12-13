// SPDX-License-Identifier: MIT
// test_dcn part 3 (included by tools/test_dcn.cpp after part 2): task 024 Stage D — dmub32::submit on the simulated
// DMCUB, and amd/dcn32_dplink against a simulated DIG / DP block + DMUB transmitter + DP sink (CR / EQ state machine).

#include <array>

#include "amd/dcn32_dplink.hpp"

// ---- dmub32::submit -------------------------------------------------------------------------------------------------
static void testSubmit()
{
	std::printf("dmub submit\n");
	using namespace dmub32;
	const MemIo m{nullptr, memW, memR};
	auto boot = [&](Dev &v) {
		v.running = true;
		v.reg[dw(dcn32::DMCUB_CNTL)] = dcn32::kDmcubEnable;
		v.reg[dw(dcn32::DMCUB_INBOX1_WPTR)] = 0x40;
		v.reg[dw(dcn32::DMCUB_INBOX1_RPTR)] = 0x40;
	};
	uint32_t c[kCmdDw] = {0x3c000180u, 0x04000104u, 27000u, 0xf4000005u};
	{
		Dev v;
		boot(v);
		MemIo mm{&v, memW, memR};
		Submit s;
		CHECK(submit(devIo(v), gR, mm, c, kSubmitTimeoutUs, 10, &s) == kOk, "submit ok");
		CHECK(s.wptr == 0x80 && s.rptr == 0x80 && s.writes == 1, "wptr/rptr 0x%x/0x%x writes %u", s.wptr, s.rptr,
		      s.writes);
		CHECK(v.writes.size() == 1 && v.writes[0].first == dw(dcn32::DMCUB_INBOX1_WPTR), "only WPTR written");
		uint32_t got[kCmdDw] = {};
		memR(&v, kCw4Off + 0x40, got, sizeof got);
		CHECK(!std::memcmp(got, c, sizeof got), "the slot holds the command");
	}
	{   // ring timeout: > 200 ms, nothing more
		Dev v;
		boot(v);
		v.ringDead = true;
		MemIo mm{&v, memW, memR};
		Submit s;
		CHECK(submit(devIo(v), gR, mm, c, kSubmitTimeoutUs, 10, &s) == kErrRingTimeout, "ring timeout");
		CHECK(s.us >= kSubmitTimeoutUs && v.us >= kSubmitTimeoutUs && v.us < kSubmitTimeoutUs + 100, "waited %u us",
		      s.us);
	}
	{   // ring not idle at entry: never queued
		Dev v;
		boot(v);
		v.reg[dw(dcn32::DMCUB_INBOX1_RPTR)] = 0;
		MemIo mm{&v, memW, memR};
		CHECK(submit(devIo(v), gR, mm, c, kSubmitTimeoutUs, 10, nullptr) == kErrRingDead && v.writes.empty(),
		      "busy ring refused");
	}
	{   // a fault after the command
		Dev v;
		boot(v);
		v.faultOnBoot = true;
		MemIo mm{&v, memW, memR};
		CHECK(submit(devIo(v), gR, mm, c, kSubmitTimeoutUs, 10, nullptr) == kErrFault, "fault");
	}
	(void)m;
}

// ---- Stage D simulator ----------------------------------------------------------------------------------------------
struct Lk {
	std::map<uint32_t, uint32_t> reg;
	std::vector<std::pair<uint32_t, uint32_t>> writes;
	std::vector<std::array<uint32_t, 16>> cmds;
	std::vector<std::pair<uint32_t, std::vector<uint8_t>>> dpcdW;
	std::map<uint32_t, uint8_t> dpcd;
	unsigned dig = 4;
	// PHY (as the firmware's transmitter program would leave it)
	bool phyOn = false, sram = false, sramOnEnable = true, symclkStaysOn = false;
	uint8_t phyRate = 0, phyLanes = 0, vs = 0, pe = 0;
	// sink
	uint8_t needVs = 0, needPe = 0;
	bool crNever = false, eqNever = false, crLostInEq = false, linkLostAfter = false, noAlign = false;
	// faults
	int dmubDeadAt = -1, dmubErrAt = -1, auxFailAt = -1, auxOps = 0;
	uint64_t us = 0;
	dplink::InstRegs g{};
};
static uint32_t lkR(void *c, uint32_t d)
{
	Lk &k = *static_cast<Lk *>(c);
	auto it = k.reg.find(d);
	return it == k.reg.end() ? 0 : it->second;
}
static void lkW(void *c, uint32_t d, uint32_t v)
{
	Lk &k = *static_cast<Lk *>(c);
	k.writes.push_back({d, v});
	k.reg[d] = v;
}
static int lkDmub(void *c, const uint32_t cmd[16], uint32_t *us)
{
	Lk &k = *static_cast<Lk *>(c);
	std::array<uint32_t, 16> a{};
	for (int i = 0; i < 16; i++)
		a[i] = cmd[i];
	const int idx = static_cast<int>(k.cmds.size());
	k.cmds.push_back(a);
	if (idx == k.dmubDeadAt) {
		*us = 200001;
		k.us += 200001;
		return dplink::kDmubDead;
	}
	if (idx == k.dmubErrAt) {
		*us = 10;
		return dplink::kDmubErr;
	}
	if (cmd[0] == dplink::kWaitHdr) {
		*us = k.sram ? 3 : cmd[4];
		k.us += *us;
		return dplink::kDmubOk;
	}
	*us = 50;
	k.us += 50;
	const uint32_t act = (cmd[1] >> 8) & 0xff;
	const uint32_t beEn = dw(k.g.beEn), sym = dw(k.g.symclkEn);
	if (act == dplink::kTxEnable) {
		k.phyOn = true;
		k.phyRate = static_cast<uint8_t>(cmd[2] / 2700);
		k.phyLanes = static_cast<uint8_t>(cmd[1] >> 24);
		k.reg[beEn] |= 1u;
		k.reg[sym] |= 1u;
		if (k.sramOnEnable)
			k.sram = true;
	} else if (act == dplink::kTxVsemph) {
		k.vs = (cmd[1] >> 16) & 3;
		k.pe = (cmd[1] >> 19) & 3;
	} else if (act == dplink::kTxDisable) {
		k.phyOn = false;
		k.reg[beEn] &= ~1u;
		if (!k.symclkStaysOn)
			k.reg[sym] &= ~1u;
	}
	return dplink::kDmubOk;
}
static uint8_t lkDpcd(Lk &k, uint32_t a)
{
	auto it = k.dpcd.find(a);
	return it == k.dpcd.end() ? 0 : it->second;
}
// the sink's view of the link: per lane nibble CR 0x1 / EQ 0x2 / SYMBOL_LOCKED 0x4, interlane align
static void lkStatus(Lk &k, uint8_t lane[4], bool *align)
{
	const uint8_t tp = lkDpcd(k, 0x102) & 0xF, lanes = lkDpcd(k, 0x101) & 0x1F;
	const uint32_t sel = lkR(&k, dw(k.g.tpsSel));
	const bool trained = lkR(&k, dw(k.g.linkCntl)) & dplink::kLinkTrained;
	const bool linkOk = k.phyOn && lkDpcd(k, 0x100) == k.phyRate && lanes == k.phyLanes && lkDpcd(k, 0x600) == 1;
	bool cr = linkOk && !k.crNever && k.vs >= k.needVs;
	if (tp == 1)
		cr = cr && sel == 0;
	else if (tp != 0 && k.crLostInEq)
		cr = false;
	const uint32_t wantSel = tp == 7 ? 3 : tp == 3 ? 2 : tp == 2 ? 1 : 0xFF;
	bool eq = cr && !k.eqNever && (tp == 2 || tp == 3 || tp == 7) && sel == wantSel && k.pe >= k.needPe;
	if (tp == 0 && trained && cr && !k.linkLostAfter)
		eq = true;   // stays locked in video idle
	if (tp == 0 && k.linkLostAfter)
		cr = eq = false;
	for (int i = 0; i < 4; i++)
		lane[i] = i < lanes ? static_cast<uint8_t>((cr ? 1 : 0) | (eq ? 6 : 0)) : 0;
	*align = eq && !k.noAlign;
}
static int lkAuxRd(void *c, uint32_t a, uint8_t *b, unsigned n)
{
	Lk &k = *static_cast<Lk *>(c);
	if (k.auxOps++ == k.auxFailAt)
		return 1;
	uint8_t lane[4];
	bool align;
	lkStatus(k, lane, &align);
	for (unsigned i = 0; i < n; i++) {
		const uint32_t x = a + i;
		uint8_t v = lkDpcd(k, x);
		if (x == 0x200)
			v = 1;
		else if (x == 0x202 || x == 0x203)
			v = static_cast<uint8_t>(lane[(x - 0x202) * 2] | (lane[(x - 0x202) * 2 + 1] << 4));
		else if (x == 0x204)
			v = align ? 0x81 : 0x80;
		else if (x == 0x206 || x == 0x207) {
			const uint8_t tp = lkDpcd(k, 0x102) & 0xF, pe = tp == 1 ? 0 : k.needPe;   // pre-emphasis asked in EQ only
			const uint8_t want = static_cast<uint8_t>((k.vs < k.needVs ? k.needVs : k.vs) | (pe << 2));
			v = static_cast<uint8_t>(want | (want << 4));
		}
		b[i] = v;
	}
	return 0;
}
static int lkAuxWr(void *c, uint32_t a, const uint8_t *b, unsigned n)
{
	Lk &k = *static_cast<Lk *>(c);
	if (k.auxOps++ == k.auxFailAt)
		return 1;
	k.dpcdW.push_back({a, std::vector<uint8_t>(b, b + n)});
	for (unsigned i = 0; i < n; i++)
		k.dpcd[a + i] = b[i];
	return 0;
}
static void lkUs(void *c, uint32_t us) { static_cast<Lk *>(c)->us += us; }
static dplink::Io lkIo(Lk &k) { return dplink::Io{&k, lkR, lkW, lkDmub, lkAuxRd, lkAuxWr, lkUs}; }

// The G93SC as Stage C read it (024_d0_ioreg.plist, connector path 1).
static const uint8_t kG93Caps[16] = {0x12, 0x14, 0xc4, 0x81, 0x01, 0x00, 0x01, 0x00,
                                     0x02, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t kG93Ext[16] = {0x14, 0x14, 0xc4, 0x00, 0x01, 0x00, 0x01, 0x00,
                                    0x02, 0x00, 0x06, 0x00, 0x00, 0x00, 0x80, 0x00};
// D0 survey values of the 8 training registers (trainRegs order): TPS_SEL, LINK_CNTL, INTERNAL, CONFIG, FRAMING, SCRAM,
// DPHY_CNTL, PRBS
static const uint32_t kD0[dplink::kTrainRegs] = {0, 0, 0, 0, 0x10102000u, 0x0101ff10u, 0, 0x7fffff00u};

static void lkInit(Lk &k, unsigned dig = 4)
{
	k.dig = dig;
	dplink::instRegs(dig, &k.g);
	dcn32::Reg t[dplink::kTrainRegs];
	dplink::trainRegs(k.g, t);
	for (unsigned i = 0; i < dplink::kTrainRegs; i++)
		k.reg[dw(t[i])] = kD0[i];
	k.reg[dw(k.g.beCntl)] = 0x10000;
	k.reg[dw(k.g.beEn)] = 0x100;
	k.reg[dw(k.g.symclkEn)] = static_cast<uint32_t>(dig) << 8;
	k.reg[dw(k.g.physymclk)] = 0;
	k.dpcd[0x600] = 1;
}

static void testDplink()
{
	using namespace dplink;
	std::printf("dplink\n");
	// ---- connectors from the VBIOS table ----
	const vbios::Connector board[4] = {
		{0, vbios::kDP, 3, 3, 0, 0x93, 4, 0x3113, 0x211e},
		{1, vbios::kDP, 4, 4, 4, 0x94, 5, 0x3213, 0x2121},
		{2, vbios::kHDMI, 2, 2, 1, 0x92, 3, 0x330c, 0x221e},
		{3, vbios::kHDMI, 0, 0, 3, 0x90, 1, 0x340c, 0x2220},
	};
	Conn k{};
	CHECK(connFrom(board[1], &k) && k.path == 1 && k.dig == 4 && k.hpd == 4 && k.aux == 4 && k.hpdsel == 5 &&
	          k.connobj == 0x13,
	      "DP E: dig %u hpd %u aux %u hpdsel %u connobj 0x%x", k.dig, k.hpd, k.aux, k.hpdsel, k.connobj);
	Conn ka{};
	CHECK(connFrom(board[0], &ka) && ka.dig == 0 && ka.hpdsel == 4 && ka.connobj == 0x13, "DP A");
	CHECK(!connFrom(board[2], &ka) && !connFrom(board[3], &ka), "HDMI is not a DP link");
	for (int t = 0; t < 8; t++) {   // DIG0..4 accepted, others refused
		vbios::Connector c = board[1];
		c.transmitter = static_cast<int8_t>(t == 7 ? -1 : t);
		Conn o{};
		CHECK(connFrom(c, &o) == (t < 5) && (t >= 5 || o.dig == t), "transmitter %d", t);
	}
	{
		vbios::Connector c = board[1];
		c.hpdId = 4;
		CHECK(!connFrom(c, &ka), "hpd pin id must be hpd + 1");
		c = board[1];
		c.hpd = 5;
		c.hpdId = 6;
		CHECK(!connFrom(c, &ka), "hpd 5 refused");
	}
	// ---- instance registers ----
	InstRegs g4{}, g0{}, g3{};
	CHECK(instRegs(4, &g4) && instRegs(0, &g0) && instRegs(3, &g3) && !instRegs(5, &g0) && instRegs(0, &g0), "inst");
	CHECK(dw(g4.beCntl) == 0x5971 && dw(g4.config) == 0x59cb && dw(g0.beCntl) == 0x5571 && dw(g0.linkCntl) == 0x55c8,
	      "Vermilion PhxDpLink.h DIG4 / DP4 / DIG0 / DP0 addresses");
	CHECK(dw(g4.res13) == 0x6155 && dw(g3.res13) == 0x607d && dw(g0.res13) == 0x5df5,
	      "UNIPHY RESERVED13: 4 0x%x 3 0x%x 0 0x%x", dw(g4.res13), dw(g3.res13), dw(g0.res13));
	for (unsigned n = 0; n < kNumDig; n++) {
		InstRegs g{};
		instRegs(n, &g);
		CHECK(dw(g.config) == dw(g0.config) + 0x100 * n && dw(g.beEn) == dw(g0.beEn) + 0x100 * n &&
		          dw(g.res13) == dw(g0.res13) + 0xd8 * n,
		      "instance %u strides", n);
		dcn32::Reg t[kTrainRegs];
		trainRegs(g, t);
		for (dcn32::Reg x : t)
			CHECK((dcn32::kRegs[x].flags & dcn32::kL) && (dcn32::kRegs[x].flags & dcn32::kS) &&
			          !(dcn32::kRegs[x].flags & dcn32::kW),
			      "%s: kS | kL only", dcn32::kRegs[x].name);
		CHECK(dcn32::kRegs[g.res13].flags == dcn32::kF, "%s firmware-only", dcn32::kRegs[g.res13].name);
		CHECK(!(dcn32::kRegs[g.beEn].flags & (dcn32::kW | dcn32::kL)) &&
		          !(dcn32::kRegs[g.symclkEn].flags & (dcn32::kW | dcn32::kL)) &&
		          !(dcn32::kRegs[g.vidStream].flags & (dcn32::kW | dcn32::kL)),
		      "DIG_BE_EN / SYMCLK / VID_STREAM never writable");
	}
	// ---- sink caps, link choice, intervals ----
	Sink s{};
	CHECK(parseSink(kG93Caps, kG93Ext, true, &s), "G93SC caps");
	CHECK(s.rev == 0x12 && s.maxRate == kHbr2 && s.maxLanes == 4 && s.enhanced && s.tps3 && s.tps4 && s.downspread,
	      "G93SC: rev 0x%x rate 0x%x lanes %u ef %d tps3 %d tps4 %d ds %d (0x00E bit 7 clear: base caps)", s.rev,
	      s.maxRate, s.maxLanes, s.enhanced, s.tps3, s.tps4, s.downspread);
	CHECK(crIntervalUs(s) == 100 && eqIntervalUs(s) == 400, "intervals %u / %u", crIntervalUs(s), eqIntervalUs(s));
	{
		uint8_t c2[16];
		std::memcpy(c2, kG93Caps, 16);
		c2[0x0e] = 0x80;
		Sink e{};
		CHECK(parseSink(c2, kG93Ext, true, &e) && e.rev == 0x14 && !e.tps4, "extended caps used when 0x00E bit 7");
		CHECK(crIntervalUs(e) == 400 && eqIntervalUs(e) == 400, "0x00E = 0x80: CR 400 / EQ 400");
		c2[0x0e] = 0x02;
		CHECK(parseSink(c2, kG93Ext, true, &e) && crIntervalUs(e) == 8000 && eqIntervalUs(e) == 8000, "0x00E = 2");
		c2[0x0e] = 0x05;
		CHECK(parseSink(c2, kG93Ext, true, &e) && eqIntervalUs(e) == 32000 && crIntervalUs(e) == 20000, "0x00E = 5");
		c2[1] = 0x1e;
		CHECK(parseSink(c2, kG93Ext, false, &e) && e.maxRate == kHbr2, "HBR3 sink capped at HBR2");
		{   // the live G93SC bytes of 024 c1 / c2 (0x00E = 0x84: extended caps, 16 ms; 0x2201 = 0x1E)
			static const uint8_t kLive[16] = {0x12, 0x14, 0xc4, 0x81, 0x01, 0x00, 0x01, 0x00,
			                                  0x02, 0x00, 0x06, 0x00, 0x00, 0x00, 0x84, 0x00};
			static const uint8_t kLiveExt[16] = {0x14, 0x1e, 0xc4, 0x81, 0x01, 0x00, 0x01, 0x00,
			                                     0x02, 0x00, 0x06, 0x00, 0x00, 0x00, 0x84, 0x00};
			Sink v{};
			Link lv{};
			CHECK(parseSink(kLive, kLiveExt, true, &v) && v.rev == 0x14 && v.maxRate == kHbr2 && v.maxLanes == 4 &&
			          v.tps3 && v.tps4 && v.downspread && crIntervalUs(v) == 16000 && eqIntervalUs(v) == 16000,
			      "live G93SC caps: rev 0x14, HBR2 x4, TPS4, 16 ms / 16 ms");
			CHECK(pickLink(v, 241500, &lv) && lv.rate == kHbr && lv.lanes == 4 && maxLink(v).rate == kHbr2,
			      "live G93SC: run 1 HBR x4, run 2 HBR2 x4");
		}
		c2[2] = 0xc3;
		CHECK(!parseSink(c2, kG93Ext, false, &e), "3 lanes refused");
		c2[2] = 0xc4;
		c2[0] = 0x15;
		CHECK(!parseSink(c2, kG93Ext, false, &e), "rev 0x15 refused");
	}
	Link l{};
	CHECK(pickLink(s, 241500, &l) && l.rate == kHbr && l.lanes == 4, "2560x1440@60 -> HBR x4 (0x%x x%u)", l.rate,
	      l.lanes);
	CHECK(pickLink(s, 497750, &l) && l.rate == kHbr2 && l.lanes == 4, "2560x1440@120 -> HBR2 x4");
	CHECK(pickLink(s, 148500, &l) && l.rate == kRbr && l.lanes == 4, "1080p60 -> RBR x4");
	CHECK(!pickLink(s, 800000, &l), "too much for HBR2 x4");
	CHECK(maxLink(s).rate == kHbr2 && maxLink(s).lanes == 4, "max link");
	{
		Sink r = s;
		r.maxRate = kRbr;
		CHECK(!pickLink(r, 241500, &l), "RBR-only sink cannot carry DTD0");
	}
	// ---- DMUB command shapes ----
	uint32_t c[kCmdDw];
	const char *why = nullptr;
	txCmd(c, k, kTxEnable, Link{kHbr, 4}, 0);
	CHECK(c[0] == 0x3c000180u && c[1] == 0x04000104u && c[2] == 27000 && c[3] == 0xf4000005u && txAllowed(c, k, &why),
	      "ENABLE %08x %08x %08x %08x (%s)", c[0], c[1], c[2], c[3], why ? why : "");
	txCmd(c, k, kTxEnable, Link{kHbr2, 4}, 0);
	CHECK(c[2] == 54000 && txAllowed(c, k, nullptr), "ENABLE HBR2");
	txCmd(c, k, kTxVsemph, Link{kHbr, 4}, 0x0a);
	CHECK(c[1] == 0x040a0b04u && c[3] == 0xf6130005u && txAllowed(c, k, &why), "VSEMPH %08x %08x", c[1], c[3]);
	txCmd(c, k, kTxDisable, Link{kHbr, 4}, 0);
	CHECK(c[1] == 0x00000004u && c[2] == 0 && c[3] == 0xf4130005u && txAllowed(c, k, &why), "DISABLE %08x %08x", c[1],
	      c[3]);
	{
		struct Mut {
			const char *name;
			unsigned i;
			uint32_t v;
		};
		uint32_t base[kCmdDw];
		txCmd(base, k, kTxEnable, Link{kHbr, 4}, 0);
		const Mut muts[] = {
			{"phy 3", 1, 0x04000103u}, {"INIT (7)", 1, 0x04000704u}, {"3 lanes", 1, 0x03000104u},
			{"digmode HDMI", 1, 0x04030104u}, {"symclk 30000", 2, 30000}, {"hpdsel 4", 3, 0xf4000004u},
			{"digfe 1", 3, 0xf4000105u}, {"byte 10", 3, 0xf4130005u}, {"tail", 9, 1},
			{"ENABLE_DISP_POWER_GATING header", 0, 0x04000380u}, {"SET_PIXEL_CLOCK", 0, 0x3c000280u},
		};
		for (const Mut &m : muts) {
			uint32_t x[kCmdDw];
			std::memcpy(x, base, sizeof x);
			x[m.i] = m.v;
			CHECK(!txAllowed(x, k, &why) && why, "%s refused", m.name);
		}
		txCmd(base, k, kTxVsemph, Link{kHbr, 4}, 0x1b);   // vs 3 + pe 3
		CHECK(!txAllowed(base, k, nullptr), "vs + pe > 3 refused");
		txCmd(base, k, kTxVsemph, Link{kHbr, 4}, 0x13);   // vs 3 pe 2
		CHECK(!txAllowed(base, k, nullptr), "vs 3 pe 2 refused");
		txCmd(base, k, kTxVsemph, Link{kHbr, 4}, 0x03);
		CHECK(txAllowed(base, k, nullptr), "vs 3 pe 0 ok");
		txCmd(base, k, kTxDisable, Link{kHbr, 4}, 0);
		base[2] = 27000;
		CHECK(!txAllowed(base, k, nullptr), "DISABLE with symclk refused");
		Conn other = k;
		other.dig = 0;
		other.hpdsel = 4;
		txCmd(base, k, kTxEnable, Link{kHbr, 4}, 0);
		CHECK(!txAllowed(base, other, nullptr), "another connector's command refused");
	}
	const uint32_t res13 = dw(g4.res13);
	waitCmd(c, res13, kSramExtLdDone, 1000);
	CHECK(c[0] == 0x10000004u && c[1] == 0x6155 && c[2] == c[3] && c[4] == 1000 && waitAllowed(c, res13, &why),
	      "REG_WAIT bit 29");
	waitCmd(c, res13, kSramInitDone, 1000);
	CHECK(waitAllowed(c, res13, nullptr), "REG_WAIT bit 28");
	{
		uint32_t x[kCmdDw];
		waitCmd(x, dw(g3.res13), kSramInitDone, 1000);
		CHECK(!waitAllowed(x, res13, nullptr), "UNIPHY3 refused");
		waitCmd(x, res13, 0x1u, 1000);
		CHECK(!waitAllowed(x, res13, nullptr), "mask bit 0 refused");
		waitCmd(x, res13, kSramInitDone, 0);
		CHECK(!waitAllowed(x, res13, nullptr), "timeout 0 refused");
		waitCmd(x, res13, kSramInitDone, 20001);
		CHECK(!waitAllowed(x, res13, nullptr), "timeout 20001 refused");
		waitCmd(x, res13, kSramInitDone, 1000);
		x[3] = 0;
		CHECK(!waitAllowed(x, res13, nullptr), "condition 0 refused");
		waitCmd(x, 0x1A751, kSramInitDone, 1000);
		CHECK(!waitAllowed(x, res13, nullptr), "MMVM semaphore address refused");
		waitCmd(x, res13, kSramInitDone, 1000);
		x[0] = 0x10000001u;   // REG_SEQ_READ_MODIFY_WRITE
		CHECK(!waitAllowed(x, res13, nullptr), "RMW refused");
	}
	// ---- DPCD / MMIO allow-lists ----
	CHECK(dpcdWriteAllowed(0x100, 1) && dpcdWriteAllowed(0x102, 5) && dpcdWriteAllowed(0x104, 5) &&
	          dpcdWriteAllowed(0x108, 1) && dpcdWriteAllowed(0x600, 1),
	      "dpcd allowed");
	CHECK(!dpcdWriteAllowed(0x105, 5) && !dpcdWriteAllowed(0x109, 1) && !dpcdWriteAllowed(0x0ff, 1) &&
	          !dpcdWriteAllowed(0x600, 2) && !dpcdWriteAllowed(0x300, 1) && !dpcdWriteAllowed(0x2003, 1) &&
	          !dpcdWriteAllowed(0x100, 6) && !dpcdWriteAllowed(0x100, 0) && !dpcdWriteAllowed(0x107, 0),
	      "dpcd refused");
	{
		dcn32::Reg t[kTrainRegs];
		trainRegs(g4, t);
		for (dcn32::Reg x : t)
			CHECK(mmioAllowed(gR, g4, dw(x)), "%s allowed", dcn32::kRegs[x].name);
		CHECK(!mmioAllowed(gR, g4, dw(g3.config)) && !mmioAllowed(gR, g4, dw(g4.beEn)) &&
		          !mmioAllowed(gR, g4, dw(g4.beCntl)) && !mmioAllowed(gR, g4, dw(g4.vidStream)) &&
		          !mmioAllowed(gR, g4, dw(g4.symclkEn)) && !mmioAllowed(gR, g4, dw(g4.res13)) &&
		          !mmioAllowed(gR, g4, 0x1A751) && !mmioAllowed(gR, g4, 0x1A762) && !mmioAllowed(gR, g4, 0),
		      "mmio refused");
		dcn32::Regs bad = gR;
		bad.dw[g4.config] = 0x1A755;
		CHECK(!mmioAllowed(bad, g4, 0x1A755), "an MMVM semaphore dword is refused even when a table maps to it");
	}
	// ---- gate ----
	CHECK(!std::strcmp(skipReason(true, true, true, true), "disabled:-rdna3-nodcn") &&
	          !std::strcmp(skipReason(false, true, true, true), "disabled:-rdna3-nodplink") &&
	          !std::strcmp(skipReason(false, false, false, true), "skipped:dmub-not-up") &&
	          !std::strcmp(skipReason(false, false, true, false), "skipped:no-dp-sink") &&
	          skipReason(false, false, true, true) == nullptr,
	      "skip reasons");

	// ---- full train-only runs on the simulator ----
	auto isAllowedWrite = [&](const Lk &x) {
		for (auto &w : x.writes)
			if (!mmioAllowed(gR, g4, w.first))
				return false;
		return true;
	};
	auto dpcdOk = [&](const Lk &x) {
		for (auto &w : x.dpcdW)
			if (!dpcdWriteAllowed(w.first, static_cast<unsigned>(w.second.size())))
				return false;
		return true;
	};
	auto restored = [&](Lk &x) {
		dcn32::Reg t[kTrainRegs];
		trainRegs(x.g, t);
		for (unsigned i = 0; i < kTrainRegs; i++)
			if (lkR(&x, dw(t[i])) != kD0[i])
				return false;
		return true;
	};
	auto act = [](const std::array<uint32_t, 16> &a) { return a[0] == kWaitHdr ? 0xFFu : (a[1] >> 8) & 0xff; };
	const Opts o{};
	{   // HBR x4, first try, with the probe (answer 024 #2)
		Lk x;
		lkInit(x);
		Opts op = o;
		op.probe = true;
		State st{};
		Report rp{};
		const int rc = verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, op, kD0, &st, &rp);
		CHECK(rc == kOk && rp.postBad == 0 && rp.refused == 0, "HBR x4: %s (%s) postBad 0x%x", rcName(rc),
		      rp.why ? rp.why : "", rp.postBad);
		CHECK(rp.crLoops == 1 && rp.eqLoops == 1 && rp.pattern == 0x07 && rp.vs == 0 && rp.pe == 0, "loops %u/%u",
		      rp.crLoops, rp.eqLoops);
		CHECK(rp.status[0] == 0x77 && rp.status[1] == 0x77 && (rp.status[2] & 1) && rp.after[2] == 0x77 &&
		          rp.after[3] == 0x77 && (rp.after[4] & 1),
		      "0x202.. %02x %02x %02x after %02x %02x %02x", rp.status[0], rp.status[1], rp.status[2], rp.after[2],
		      rp.after[3], rp.after[4]);
		// WAIT WAIT ENABLE WAIT WAIT, VSEMPH x4 (CR), VSEMPH x4 (EQ), DISABLE
		CHECK(x.cmds.size() == 5 + 8 + 1, "%zu DMUB commands", x.cmds.size());
		if (x.cmds.size() == 14) {
			CHECK(act(x.cmds[0]) == 0xFF && act(x.cmds[1]) == 0xFF && act(x.cmds[2]) == kTxEnable &&
			          act(x.cmds[3]) == 0xFF && act(x.cmds[4]) == 0xFF && act(x.cmds[13]) == kTxDisable,
			      "command order");
			CHECK(x.cmds[0][2] == kSramInitDone && x.cmds[1][2] == kSramExtLdDone, "probe masks");
			for (int i = 5; i < 13; i++)
				CHECK(act(x.cmds[i]) == kTxVsemph, "cmd %d VSEMPH", i);
		}
		CHECK(rp.probed && rp.pre.sent[0] && rp.pre.sent[1] && !rp.pre.set[0] && !rp.pre.set[1] && rp.post.set[0] &&
		          rp.post.set[1] && rp.pre.us[0] == 1000,
		      "probe pre %d/%d post %d/%d", rp.pre.set[0], rp.pre.set[1], rp.post.set[0], rp.post.set[1]);
		CHECK(rp.onBeEn & 1 && rp.onSymclk & 1, "ENABLE turned DIG / SYMCLK on (sim)");
		CHECK(rp.disableSent && rp.power == 2 && !(rp.postBeEn & 1) && !(rp.postSymclk & 1) && restored(x),
		      "teardown");
		CHECK(isAllowedWrite(x) && dpcdOk(x), "only allow-listed writes");
		CHECK(!x.dpcdW.empty() && x.dpcdW.front().first == 0x600 && x.dpcdW.front().second[0] == 2 &&
		          x.dpcdW.back().first == 0x600 && x.dpcdW.back().second[0] == 2,
		      "starts and ends in D3");
		bool saw100 = false, saw101 = false, saw107 = false, saw108 = false;
		for (auto &w : x.dpcdW) {
			saw100 |= w.first == 0x100 && w.second[0] == kHbr;
			saw101 |= w.first == 0x101 && w.second[0] == 0x84;
			saw107 |= w.first == 0x107 && w.second[0] == 0x10;
			saw108 |= w.first == 0x108 && w.second[0] == 1;
		}
		CHECK(saw100 && saw101 && saw107 && saw108, "link config DPCD writes");
		CHECK(lkR(&x, dw(g4.config)) == 0 && x.writes.front().first == dw(g4.config) &&
		          x.writes.front().second == 3,
		      "DP_UDI_LANES = 3 first, then restored to D0");
		CHECK(st.dmubSent == 14 && !st.dmubDead && st.refused == 0, "state");
		// HBR2 x4 next on the same State (run 2)
		Lk y;
		lkInit(y);
		Report r2{};
		CHECK(verifyLink(lkIo(y), gR, k, s, Link{kHbr2, 4}, o, kD0, &st, &r2) == kOk && r2.postBad == 0 &&
		          y.cmds[0][2] == 54000 && y.cmds.size() == 10,
		      "HBR2 x4 run 2: %s, %zu cmds", rcName(r2.rc), y.cmds.size());
	}
	{   // CR progression (swing 0 -> 2) and EQ progression (pre-emphasis 0 -> 1)
		Lk x;
		lkInit(x);
		x.needVs = 2;
		x.needPe = 1;
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kOk && rp.crLoops == 2 &&
		          rp.eqLoops == 2 && rp.vs == 2 && rp.pe == 1,
		      "progression: %s cr %u eq %u vs %u pe %u", rcName(rp.rc), rp.crLoops, rp.eqLoops, rp.vs, rp.pe);
		bool saw = false;
		for (auto &w : x.dpcdW)
			saw |= w.first == 0x103 && w.second.size() == 4 && w.second[0] == (2 | (1 << 3));
		CHECK(saw, "TRAINING_LANEx_SET vs 2 pe 1 written");
	}
	{   // max swing: vs 3 sets MAX_SWING_REACHED
		Lk x;
		lkInit(x);
		x.needVs = 3;
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kOk && rp.vs == 3, "vs 3");
		bool saw = false;
		for (auto &w : x.dpcdW)
			saw |= w.first == 0x103 && w.second[0] == (3 | 4);
		CHECK(saw, "MAX_SWING_REACHED");
	}
	for (int tp = 0; tp < 3; tp++) {   // TPS4 / TPS3 / TPS2 by caps
		Lk x;
		lkInit(x);
		Sink t = s;
		t.tps4 = tp == 0;
		t.tps3 = tp <= 1;
		Report rp{};
		const uint8_t want = tp == 0 ? 0x07 : tp == 1 ? 0x23 : 0x22;
		uint32_t selSeen = 0xFF;
		CHECK(verifyLink(lkIo(x), gR, k, t, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kOk && rp.pattern == want,
		      "EQ pattern 0x%x", rp.pattern);
		for (auto &w : x.writes)
			if (w.first == dw(g4.tpsSel) && w.second)
				selSeen = w.second;
		CHECK(selSeen == static_cast<uint32_t>(3 - tp), "TRAINING_PATTERN_SEL %u", selSeen);
	}
	{   // 2 lanes, 1 lane
		for (uint8_t ln : {1, 2}) {
			Lk x;
			lkInit(x);
			Report rp{};
			CHECK(verifyLink(lkIo(x), gR, k, s, Link{kRbr, ln}, o, kD0, nullptr, &rp) == kOk &&
			          x.cmds.size() == 1u + 2u * ln + 1u && lkR(&x, dw(g4.config)) == 0,
			      "x%u: %s %zu cmds", ln, rcName(rp.rc), x.cmds.size());
		}
	}
	// ---- negative ----
	auto tornDown = [&](Lk &x, const Report &rp, bool disable) {
		return restored(x) && rp.disableSent == disable && x.dpcdW.back().first == 0x600 &&
		       x.dpcdW.back().second[0] == 2 && isAllowedWrite(x) && dpcdOk(x);
	};
	{
		Lk x;
		lkInit(x);
		x.crNever = true;
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kErrCr && tornDown(x, rp, true),
		      "CR failure: %s cr loops %u", rcName(rp.rc), rp.crLoops);
		CHECK(rp.crLoops == 6, "same swing 5x after the first: %u loops", rp.crLoops);
	}
	{
		Lk x;
		lkInit(x);
		x.crNever = true;
		Opts op = o;
		op.crMaxLoops = 3;
		op.crSameVsMax = 100;
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, op, kD0, nullptr, &rp) == kErrCr && rp.crLoops == 3,
		      "CR max loops");
	}
	{
		Lk x;
		lkInit(x);
		x.eqNever = true;
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kErrEq && rp.eqLoops == 6 &&
		          tornDown(x, rp, true),
		      "EQ failure: %s eq %u", rcName(rp.rc), rp.eqLoops);
	}
	{
		Lk x;
		lkInit(x);
		x.crLostInEq = true;
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kErrCrLost && tornDown(x, rp, true),
		      "CR lost in EQ");
	}
	{
		Lk x;
		lkInit(x);
		x.noAlign = true;
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kErrEq, "no interlane align");
	}
	{
		Lk x;
		lkInit(x);
		x.linkLostAfter = true;
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kErrLinkLost &&
		          tornDown(x, rp, true),
		      "link lost after training");
	}
	for (int at : {0, 1, 5, 9}) {   // an AUX failure at the D3 write, D0, link config, a status read
		Lk x;
		lkInit(x);
		x.auxFailAt = at;
		Report rp{};
		const int rc = verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, nullptr, &rp);
		CHECK(rc == kErrAux && restored(x) && isAllowedWrite(x), "AUX failure at op %d: %s", at, rcName(rc));
		CHECK(at == 0 ? x.cmds.empty() && !rp.disableSent : act(x.cmds.back()) == kTxDisable && rp.disableSent,
		      "AUX failure at %d: DISABLE only after an ENABLE", at);
	}
	{   // DMUB ring dead at ENABLE: latched, no DISABLE, registers restored, the next run sends nothing
		Lk x;
		lkInit(x);
		x.dmubDeadAt = 0;
		State st{};
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, &st, &rp) == kErrDmubDead && st.dmubDead &&
		          x.cmds.size() == 1 && !rp.disableSent && restored(x) && rp.power == 2,
		      "dead at ENABLE: %s, %zu cmds", rcName(rp.rc), x.cmds.size());
		Lk y;
		lkInit(y);
		Report r2{};
		CHECK(verifyLink(lkIo(y), gR, k, s, Link{kHbr2, 4}, o, kD0, &st, &r2) == kErrDmubDead && y.cmds.empty() &&
		          y.writes.empty() && y.dpcdW.empty(),
		      "dead latch: zero writes on the next run");
	}
	{   // dead in the middle of SET_VOLTAGE_AND_PREEMPASIS
		Lk x;
		lkInit(x);
		x.dmubDeadAt = 3;
		State st{};
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, &st, &rp) == kErrDmubDead && x.cmds.size() == 4 &&
		          st.dmubDead && restored(x),
		      "dead mid-VSEMPH");
	}
	{   // dead in the probe: no ENABLE at all
		Lk x;
		lkInit(x);
		x.dmubDeadAt = 1;
		Opts op = o;
		op.probe = true;
		State st{};
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, op, kD0, &st, &rp) == kErrDmubDead && x.cmds.size() == 2 &&
		          !x.phyOn,
		      "dead in the probe: ENABLE never sent");
	}
	{   // a non-fatal DMUB error at ENABLE: stop, DISABLE still sent
		Lk x;
		lkInit(x);
		x.dmubErrAt = 0;
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kErrDmub && rp.disableSent &&
		          x.cmds.size() == 2,
		      "dmub error");
	}
	{   // no SRAM after ENABLE: the probe shows it (CR then fails in a real PHY; here the sim still trains)
		Lk x;
		lkInit(x);
		x.sramOnEnable = false;
		Opts op = o;
		op.probe = true;
		Report rp{};
		verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, op, kD0, nullptr, &rp);
		CHECK(!rp.post.set[0] && !rp.post.set[1] && rp.post.us[1] == 1000, "SRAM bits stay clear");
	}
	{   // post-check: SYMCLK left on after DISABLE is reported, not hidden
		Lk x;
		lkInit(x);
		x.symclkStaysOn = true;
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kOk && (rp.postBad & kBadSymclk),
		      "symclk left on -> postBad 0x%x", rp.postBad);
	}
	{   // stray MMIO: a register table that maps a training register onto an MMVM semaphore dword
		Lk x;
		lkInit(x);
		dcn32::Regs bad = gR;
		bad.dw[g4.scram] = 0x1A751;
		Report rp{};
		State st{};
		CHECK(verifyLink(lkIo(x), bad, k, s, Link{kHbr, 4}, o, kD0, &st, &rp) == kErrRefused && x.cmds.empty() &&
		          rp.refused >= 1 && st.refused >= 1,
		      "stray MMIO refused before ENABLE: %s, %zu cmds", rcName(rp.rc), x.cmds.size());
		for (auto &w : x.writes)
			CHECK(w.first != 0x1A751, "the semaphore was never written");
	}
	{   // arguments: nothing happens
		struct A {
			Link l;
			const char *name;
		} args[] = {{{kHbr, 3}, "3 lanes"}, {{0x1e, 4}, "HBR3"}, {{kHbr2, 8}, "8 lanes"}, {{0x07, 4}, "rate 7"}};
		for (const A &a : args) {
			Lk x;
			lkInit(x);
			Report rp{};
			CHECK(verifyLink(lkIo(x), gR, k, s, a.l, o, kD0, nullptr, &rp) == kErrArg && x.writes.empty() &&
			          x.cmds.empty() && x.dpcdW.empty(),
			      "%s refused with zero writes", a.name);
		}
		Lk x;
		lkInit(x);
		Sink low = s;
		low.maxRate = kHbr;
		Report rp{};
		CHECK(verifyLink(lkIo(x), gR, k, low, Link{kHbr2, 4}, o, kD0, nullptr, &rp) == kErrArg && x.cmds.empty(),
		      "above the sink's rate");
		Conn nk = k;
		nk.hpdsel = 0;
		CHECK(verifyLink(lkIo(x), gR, nk, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kErrArg && x.cmds.empty(),
		      "hpdsel 0");
		nk = k;
		nk.dig = 5;
		CHECK(verifyLink(lkIo(x), gR, nk, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kErrArg && x.cmds.empty(),
		      "DIG5");
	}
	{   // DP A (DIG0): its own registers only
		Lk x;
		lkInit(x, 0);
		Report rp{};
		InstRegs g{};
		instRegs(0, &g);
		CHECK(verifyLink(lkIo(x), gR, ka, s, Link{kHbr, 4}, o, kD0, nullptr, &rp) == kOk && (x.cmds[0][1] & 0xff) == 0 &&
		          (x.cmds[0][3] & 0xff) == 4,
		      "DP A trains on PHY A / hpdsel 4");
		for (auto &w : x.writes)
			CHECK(mmioAllowed(gR, g, w.first) && !mmioAllowed(gR, g4, w.first), "DP A write 0x%x on DP0 only", w.first);
	}
}
