// SPDX-License-Identifier: MIT
// test_smu: task 026 Stage R (answer 026-3 R-a / R-b / R-f) — amd/smu13_pin against the mailbox simulator.
// Included by tools/test_smu.cpp (MbSim, io_of, kMb, CHECK).

static std::vector<uint8_t> makeCombo(const uint8_t gen[3], const uint8_t lanes[3], const uint16_t lclk[3])
{
	std::vector<uint8_t> c(kPpReadBytes, 0);
	c[kPpFormatRevOff] = kPpFormatRev;
	c[kPpTableRevOff] = kPpTableRev;
	c[kPpTableSizeOff] = kPpSmcPptableOff & 0xff;
	c[kPpTableSizeOff + 1] = kPpSmcPptableOff >> 8;
	for (int i = 0; i < 3; i++) {
		c[kPpPcieGenOff + i] = gen[i];
		c[kPpPcieLaneOff + i] = lanes[i];
		c[kPpLclkOff + 2 * i] = lclk[i] & 0xff;
		c[kPpLclkOff + 2 * i + 1] = lclk[i] >> 8;
	}
	return c;
}

static void test_pin_allowlist()
{
	CHECK(isPinAllowed(kMsgGetDpmFreqByIndex, (kClkUclk << 16) | 0xff));
	CHECK(isPinAllowed(kMsgGetDpmFreqByIndex, (kClkFclk << 16) | 3));
	CHECK(isPinAllowed(kMsgSetHardMinByFreq, (kClkUclk << 16) | 1249));
	CHECK(isPinAllowed(kMsgSetHardMinByFreq, (kClkFclk << 16) | 1400));
	CHECK(isPinAllowed(kMsgOverridePcieParameters, pcieArg(2, 3, 6)));
	CHECK(isPinAllowed(kMsgTransferTableSmu2Dram, kTableSmuMetrics));
	// other clocks, zero frequency, bad levels / gen / lanes, other tables, every other message
	CHECK(!isPinAllowed(kMsgGetDpmFreqByIndex, (0u << 16) | 0xff));   // GFXCLK
	CHECK(!isPinAllowed(kMsgGetDpmFreqByIndex, (1u << 16) | 0xff));   // SOCCLK
	CHECK(!isPinAllowed(kMsgGetDpmFreqByIndex, (kClkUclk << 16) | 16));
	CHECK(!isPinAllowed(kMsgSetHardMinByFreq, (kClkUclk << 16) | 0));
	CHECK(!isPinAllowed(kMsgSetHardMinByFreq, (0u << 16) | 2500));
	CHECK(!isPinAllowed(kMsgSetHardMinByFreq, (11u << 16) | 1000));   // DCFCLK: not Stage R's
	CHECK(!isPinAllowed(kMsgOverridePcieParameters, pcieArg(3, 3, 6)));
	CHECK(!isPinAllowed(kMsgOverridePcieParameters, pcieArg(0, 4, 6)));
	CHECK(!isPinAllowed(kMsgOverridePcieParameters, pcieArg(0, 3, 0)));
	CHECK(!isPinAllowed(kMsgOverridePcieParameters, pcieArg(0, 3, 7)));
	CHECK(!isPinAllowed(kMsgTransferTableSmu2Dram, kTableComboPptable));
	CHECK(!isPinAllowed(kMsgTransferTableSmu2Dram, (1u << 16) | kTableSmuMetrics));
	for (uint32_t m = 0; m < 0x60; m++) {
		if (m == kMsgGetDpmFreqByIndex || m == kMsgSetHardMinByFreq || m == kMsgOverridePcieParameters ||
		    m == kMsgTransferTableSmu2Dram)
			continue;
		CHECK(!isPinAllowed(m, 0) && !isPinAllowed(m, (kClkUclk << 16) | 1249));
	}
	// the setup set never gained a Stage R message, and the runtime query set neither
	CHECK(!isSetupAllowed(kMsgSetHardMinByFreq, (kClkUclk << 16) | 1249));
	CHECK(!isSetupAllowed(kMsgGetDpmFreqByIndex, (kClkUclk << 16) | 0xff));
	CHECK(!isSetupAllowed(kMsgOverridePcieParameters, pcieArg(0, 3, 6)));
	CHECK(!isSetupAllowed(kMsgTransferTableSmu2Dram, kTableSmuMetrics));
	CHECK(!isAllowed(kMsgSetHardMinByFreq) && !isAllowed(kMsgOverridePcieParameters));
	// the DAL mailbox dwords
	CHECK(isDalDword(0x1628A) && isDalDword(0x16273) && isDalDword(0x16274));
	CHECK(!isDalDword(0x16282) && !isDalDword(0x16292) && !isDalDword(0x1629A));
}

static void test_pcie_parse()
{
	const uint8_t g[3] = {0, 2, 3}, w[3] = {6, 6, 6};
	const uint16_t f[3] = {300, 400, 619};
	std::vector<uint8_t> c = makeCombo(g, w, f);
	PcieLevels l{};
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieOk && l.n == 3);
	CHECK(l.gen[0] == 0 && l.gen[2] == 3 && l.lanes[1] == 6 && l.lclk[2] == 619);
	CHECK(l.freezeGen == 3 && l.freezeLanes == 6);
	// a missing level (all three 0) is skipped as Linux does; the top present level sets the freeze
	const uint8_t g2[3] = {1, 2, 0}, w2[3] = {4, 5, 0};
	const uint16_t f2[3] = {300, 400, 0};
	c = makeCombo(g2, w2, f2);
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieOk && l.n == 2 && l.freezeGen == 2 && l.freezeLanes == 5);
	// caps: Gen4 x16 at most (lane code 6)
	const uint8_t g3[3] = {3, 3, 3}, w3[3] = {6, 6, 6};
	c = makeCombo(g3, w3, f);
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieOk && l.freezeGen == kGenCap && l.freezeLanes == kLaneCap);
	// refusals: header, no levels, bad values, short buffer, null
	c = makeCombo(g, w, f);
	c[kPpFormatRevOff] = 14;
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieErrHeader);
	c = makeCombo(g, w, f);
	c[kPpTableRevOff] = 1;
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieErrHeader);
	c = makeCombo(g, w, f);
	c[kPpTableSizeOff] = 0x44;
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieErrHeader);
	const uint8_t z[3] = {0, 0, 0};
	const uint16_t zf[3] = {0, 0, 0};
	c = makeCombo(z, z, zf);
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieErrNoLevels && l.n == 0);
	const uint8_t gb[3] = {0, 4, 3};
	c = makeCombo(gb, w, f);
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieErrValue);
	const uint8_t wb[3] = {6, 7, 6};
	c = makeCombo(g, wb, f);
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieErrValue);
	const uint8_t w0[3] = {6, 0, 6};
	c = makeCombo(g, w0, f);
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieErrValue);
	c = makeCombo(g, w, f);
	CHECK(parsePcie(c.data(), kPpLclkOff, &l) == kPcieErrArgs);
	CHECK(parsePcie(nullptr, kPpReadBytes, &l) == kPcieErrArgs);
	CHECK(parsePcie(c.data(), kPpReadBytes, nullptr) == kPcieErrArgs);
	// LCLK outside 1..kLclkMaxMhz on a present level: the offsets would be wrong
	const uint16_t f0[3] = {300, 0, 619}, fh[3] = {300, 400, 2001};
	c = makeCombo(g, w, f0);
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieErrValue);
	c = makeCombo(g, w, fh);
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieErrValue);
	CHECK(std::strcmp(pcieStatusName(kPcieErrHeader), "not-the-smu13.0.0-pptable-layout") == 0);
}

// Task 046: the bytes the RX 7900 XTX answered. Header: serial log of every boot ("COMBO_PPTABLE head read"); [2048, 2080):
// the driver table read over BAR0 on 2026-12-16 (bridge/artifacts/046_combo_pptable_live.bin).
static std::vector<uint8_t> liveCombo()
{
	static const uint8_t head[16] = {0x30, 0x15, 0x14, 0x00, 0x03, 0x00, 0x40, 0x03, 0x47, 0x0f, 0x00, 0x00, 0x55, 0x52, 0x00, 0x00};
	static const uint8_t at2048[32] = {0xc0, 0x12, 0x00, 0x19, 0x40, 0x1f, 0x60, 0x22, 0x28, 0x23, 0xf0, 0x23, 0x00, 0x00, 0x00, 0x00,
	                                   0x00, 0x01, 0x03, 0x01, 0x03, 0x06, 0x4e, 0x00, 0x9c, 0x00, 0x6f, 0x02, 0x00, 0x00, 0x37, 0x00};
	std::vector<uint8_t> c(kPpReadBytes, 0);
	std::memcpy(c.data(), head, sizeof(head));
	std::memcpy(c.data() + 2048, at2048, sizeof(at2048));
	return c;
}

static void test_pcie_live()
{
	std::vector<uint8_t> c = liveCombo();
	PcieLevels l{};
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieOk);
	CHECK(l.formatRev == 20 && l.tableRev == 3 && l.tableSize == 832 && l.n == 3);
	CHECK(l.gen[0] == 0 && l.gen[1] == 1 && l.gen[2] == 3);
	CHECK(l.lanes[0] == 1 && l.lanes[1] == 3 && l.lanes[2] == 6);
	CHECK(l.lclk[0] == 78 && l.lclk[1] == 156 && l.lclk[2] == 623);
	CHECK(l.freezeGen == 3 && l.freezeLanes == 6);
	// only the two known pairs
	c[kPpTableRevOff] = 2;
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieErrHeader);
	c[kPpFormatRevOff] = 15;
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieOk);
	c[kPpTableRevOff] = 3;
	CHECK(parsePcie(c.data(), (uint32_t)c.size(), &l) == kPcieErrHeader);
}

static void test_pcie_freeze()
{
	const std::vector<uint8_t> c = liveCombo();
	PcieLevels l{};
	parsePcie(c.data(), (uint32_t)c.size(), &l);
	{	// every level to Gen4 x16, on the main mailbox, nothing else
		MbSim s;
		s.regs[2] = kRespOk;
		PcieFreeze f{};
		CHECK(freezePcie(io_of(s), kMb, l, 2000, &f) == kPinOk && f.sent && f.n == 3);
		CHECK(s.sent.size() == 3 && s.writes == 9 && f.writes == 9 && s.strayWrites == 0);
		for (unsigned i = 0; i < 3; i++)
			CHECK(s.sent[i].msg == kMsgOverridePcieParameters && s.sent[i].param == ((i << 16) | 0x306) &&
			      isPinAllowed(s.sent[i].msg, s.sent[i].param));
	}
	{	// refused or unanswered: stops at once, not reported as sent
		MbSim s, h;
		s.regs[2] = h.regs[2] = kRespOk;
		s.failMsg = h.hangMsg = kMsgOverridePcieParameters;
		PcieFreeze f{};
		CHECK(freezePcie(io_of(s), kMb, l, 2000, &f) == kPinErrMsg && !f.sent && f.n == 1 && s.sent.size() == 1);
		CHECK(freezePcie(io_of(h), kMb, l, 2000, &f) == kPinErrMsg && !f.sent && h.sent.size() == 1);
	}
	{	// zero writes: an unparsed table, the DAL mailbox, bad arguments
		MbSim s;
		s.regs[2] = kRespOk;
		PcieFreeze f{};
		PcieLevels bad = l;
		bad.status = kPcieErrHeader;
		CHECK(freezePcie(io_of(s), kMb, bad, 2000, &f) == kPinErrArgs && !f.sent);
		CHECK(freezePcie(io_of(s), Mailbox{kDalMsgDw, kDalArgDw, kDalRespDw}, l, 2000, &f) == kPinErrArgs);
		CHECK(freezePcie(RegIo{}, kMb, l, 2000, &f) == kPinErrArgs);
		CHECK(freezePcie(io_of(s), kMb, l, 2000, nullptr) == kPinErrArgs && s.writes == 0);
	}
}

static PinPlan pinPlan()
{
	PinPlan p{};
	p.timeoutUs = 2000;
	return p;
}

static void test_pin_run()
{
	// happy path: UCLK (count, top, pin), FCLK (count, top, pin), all on the main mailbox
	{
		MbSim s;
		s.regs[2] = kRespOk;
		RegIo io = io_of(s);
		PinResult r{};
		CHECK(runPin(io, kMb, pinPlan(), &r) == kPinOk && pinAllowsScanout(r));
		CHECK(s.sent.size() == 6 && r.messages == 6 && s.writes == 18 && r.writes == 18 && s.strayWrites == 0);
		CHECK(r.uclk.ok && r.uclk.levels == 4 && r.uclk.maxMhz == 1249);
		CHECK(r.fclk.ok && r.fclk.levels == 4 && r.fclk.maxMhz == 1400);
		CHECK(s.sent[0].msg == kMsgGetDpmFreqByIndex && s.sent[0].param == ((kClkUclk << 16) | 0xff));
		CHECK(s.sent[1].msg == kMsgGetDpmFreqByIndex && s.sent[1].param == ((kClkUclk << 16) | 3));
		CHECK(s.sent[2].msg == kMsgSetHardMinByFreq && s.sent[2].param == ((kClkUclk << 16) | 1249));
		CHECK(s.sent[3].param == ((kClkFclk << 16) | 0xff) && s.sent[4].param == ((kClkFclk << 16) | 3));
		CHECK(s.sent[5].msg == kMsgSetHardMinByFreq && s.sent[5].param == ((kClkFclk << 16) | 1400));
		for (const Sent &x : s.sent)
			CHECK(isPinAllowed(x.msg, x.param));
	}
	// a refused pin (CMD_FAIL on FCLK's SetHardMinByFreq): fail fast, Stage E not allowed
	{
		MbSim s;
		s.regs[2] = kRespOk;
		s.failMsg = kMsgSetHardMinByFreq;
		RegIo io = io_of(s);
		PinResult r{};
		CHECK(runPin(io, kMb, pinPlan(), &r) == kPinErrMsg && !pinAllowsScanout(r));
		CHECK(s.sent.size() == 3 && !r.uclk.ok && !r.fclk.ok);   // the UCLK pin itself failed
	}
	{
		// the FCLK pin times out after UCLK succeeded
		MbSim s;
		s.regs[2] = kRespOk;
		RegIo io = io_of(s);
		PinResult r{};
		s.dpmN[kClkFclk] = 0;   // FCLK level count 0
		CHECK(runPin(io, kMb, pinPlan(), &r) == kPinErrLevels && r.uclk.ok && !r.fclk.ok && !pinAllowsScanout(r));
		CHECK(s.sent.size() == 4);
	}
	{
		MbSim s;
		s.regs[2] = kRespOk;
		s.dpm[kClkUclk][3] = 0;   // top level answers 0 MHz
		s.dpmFlag = 0;
		RegIo io = io_of(s);
		PinResult r{};
		CHECK(runPin(io, kMb, pinPlan(), &r) == kPinErrFreq && !pinAllowsScanout(r) && s.sent.size() == 2);
	}
	{
		MbSim s;
		s.regs[2] = kRespOk;
		s.hangMsg = kMsgGetDpmFreqByIndex;
		RegIo io = io_of(s);
		PinResult r{};
		CHECK(runPin(io, kMb, pinPlan(), &r) == kPinErrMsg && r.uclk.count.status == kErrTimeout);
		CHECK(!pinAllowsScanout(r) && s.sent.size() == 1);
	}
	// refusals with zero writes: DAL mailbox, bad plan, null result, bad io
	{
		MbSim s;
		s.regs[2] = kRespOk;
		RegIo io = io_of(s);
		PinResult r{};
		const Mailbox dal{kDalMsgDw, kDalArgDw, kDalRespDw};
		CHECK(runPin(io, dal, pinPlan(), &r) == kPinErrArgs && s.writes == 0);
		const Mailbox mixed{kMsg, kDalArgDw, kResp};
		CHECK(runPin(io, mixed, pinPlan(), &r) == kPinErrArgs && s.writes == 0);
		CHECK(runPin(io, kMb, pinPlan(), nullptr) == kPinErrArgs && s.writes == 0);
		CHECK(runPin(RegIo{}, kMb, pinPlan(), &r) == kPinErrArgs && s.writes == 0 && !pinAllowsScanout(r));
		CHECK(std::strcmp(pinStatusName(kPinErrMsg), "message-failed") == 0);
	}
	// metrics read: one message, main mailbox only
	{
		MbSim s;
		s.regs[2] = kRespOk;
		RegIo io = io_of(s);
		MsgResult m{};
		CHECK(sendPinMsg(io, kMb, kMsgTransferTableSmu2Dram, kTableSmuMetrics, 2000, &m) == kOk && s.sent.size() == 1);
		CHECK(sendPinMsg(io, kMb, kMsgTransferTableSmu2Dram, kTableComboPptable, 2000, &m) == kErrNotAllowed);
		CHECK(s.sent.size() == 1 && s.strayWrites == 0);
	}
}

static void put32le(uint8_t *b, uint32_t v) { b[0] = v; b[1] = v >> 8; b[2] = v >> 16; b[3] = v >> 24; }
static void test_metrics()
{
	uint8_t b[RDNA3_SMU_METRICS_BYTES] = {};
	put32le(b + RDNA3_SMU_M_CURR_CLOCK + 4 * kClkUclk, 1249);
	put32le(b + RDNA3_SMU_M_CURR_CLOCK + 4 * kClkFclk, 1400);
	put32le(b + RDNA3_SMU_M_COUNTER, 77);
	b[RDNA3_SMU_M_TEMPERATURE] = 41;
	b[RDNA3_SMU_M_TEMPERATURE + 2 * 4] = 60;   // TEMP_MEM
	b[RDNA3_SMU_M_SOCKET_POWER] = 55;
	b[RDNA3_SMU_M_PCIE_RATE] = 3;
	b[RDNA3_SMU_M_PCIE_WIDTH] = 6;
	Metrics base{}, m{};
	CHECK(decodeMetrics(b, sizeof(b), &base) && base.clk[kClkUclk] == 1249 && base.clk[kClkFclk] == 1400);
	CHECK(base.counter == 77 && base.temp[0] == 41 && base.temp[4] == 60 && base.socketPower == 55);
	CHECK(base.pcieRate == 3 && base.pcieWidth == 6);
	CHECK(!decodeMetrics(b, sizeof(b) - 4, &m) && !decodeMetrics(nullptr, sizeof(b), &m));
	CHECK(anomalies(base, base, 1249, 1400) == 0);
	m = base;
	m.clk[kClkUclk] = 96;   // UCLK dropped despite the pin
	CHECK(anomalies(m, base, 1249, 1400) == kAnomUclk);
	m = base;
	m.clk[kClkFclk] = 1300;   // within 95 %? 1300 < 1330 -> flagged
	CHECK(anomalies(m, base, 1249, 1400) == kAnomFclk);
	m = base;
	m.clk[kClkFclk] = 1340;
	CHECK(anomalies(m, base, 1249, 1400) == 0);
	m = base;
	m.pcieRate = 0;
	CHECK(anomalies(m, base, 1249, 1400) == kAnomPcie);
	m = base;
	m.d3Entry[0] = 1;
	CHECK(anomalies(m, base, 1249, 1400) == kAnomD3);
	CHECK(anomalies(m, base, 0, 0) == kAnomD3);   // no pin -> clocks not judged
	// the ABI block layout the tool and the kext share
	CHECK(RDNA3_SMU_M_PCIE_WIDTH == RDNA3_SMU_M_PCIE_RATE + 1 && RDNA3_SMU_M_D3HOT_EXIT == RDNA3_SMU_M_D3HOT_ENTRY + 16);
	CHECK(sizeof(rdna3_smu_sample) == RDNA3_SMU_SAMPLE_SIZE && RDNA3_SMU_METRICS_BYTES % 4 == 0);
}

static void test_pin()
{
	test_pin_allowlist();
	test_pcie_parse();
	test_pcie_live();
	test_pcie_freeze();
	test_pin_run();
	test_metrics();
}
