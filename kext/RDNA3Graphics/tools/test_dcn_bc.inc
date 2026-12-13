// SPDX-License-Identifier: MIT
// test_dcn part 2 (included by tools/test_dcn.cpp): Stage B (DMUB firmware parse, window layout, a simulated DMCUB)
// and Stage C (a simulated DP AUX engine + sink, the DC_I2C engine, EDID / DPCD decoders).

#include "amd/dcn32_ddc.hpp"
#include "amd/dmub32.hpp"

// ---- a device: DMCUB + AUX engines + DC_I2C on one register file, and a VRAM ---------------------------------------
struct Dev {
	std::map<uint32_t, uint32_t> reg;
	std::vector<std::pair<uint32_t, uint32_t>> writes;
	std::map<uint64_t, uint8_t> vram;
	uint64_t us = 0;
	// DMCUB behaviour
	bool dmcubFused = true;
	int bootAfterReads = 3;     // SCRATCH0 reads after release before dal_fw|mailbox_rdy (-1 = never)
	uint32_t fwVersion = 0x07002F00;
	bool gpintDead = false, ringDead = false, faultOnBoot = false, retFail = false;
	int scratch0Reads = 0;
	bool running = false;
	unsigned caps = 0;          // commands processed
	// AUX sink on engine sinkEng (-1 none)
	int sinkEng = 4;
	std::vector<uint8_t> edid, dpcd;   // dpcd: 0x0000.. sparse via map below
	std::map<uint32_t, uint8_t> dpcdMap;
	int auxDefers = 0;          // defers to answer before each ACK
	int auxDeferLeft = 0;
	bool auxTimeout = false, auxHpdDiscon = false, auxOwnedByFw = false;
	uint8_t edidOff = 0;
	std::vector<uint8_t> auxReq;   // bytes written to SW_DATA since GO
	std::vector<uint8_t> auxReply; // reply header + data
	unsigned auxReadIdx = 0;
	// DC_I2C sink on line i2cLine
	int i2cLine = 0;
	std::vector<uint8_t> i2cEdid;
	std::vector<uint8_t> i2cBuf;
	unsigned i2cIdx = 0;
	bool i2cNack = false;
};

static dcn32::Regs gR;   // golden dwords

static uint32_t dw(dcn32::Reg r) { return dcn32::goldenDw(r); }
static int auxEngOf(uint32_t d, unsigned off)
{
	for (unsigned e = 0; e < 5; e++)
		if (d == dw(dcn32::DP_AUX0_AUX_CONTROL) + 0x1c * e + off)
			return static_cast<int>(e);
	return -1;
}

static void auxGo(Dev &v, unsigned eng)
{
	v.auxReply.clear();
	const uint32_t stat = dw(dcn32::DP_AUX0_AUX_SW_STATUS) + 0x1c * eng;
	if (static_cast<int>(eng) != v.sinkEng || v.auxTimeout) {
		v.reg[stat] = 1u | (1u << 7);   // DONE + RX_TIMEOUT
		return;
	}
	if (v.auxHpdDiscon) {
		v.reg[stat] = 1u | (1u << 9);
		return;
	}
	const std::vector<uint8_t> &q = v.auxReq;
	if (q.size() < 3) {
		v.reg[stat] = 1u | (1u << 7);
		return;
	}
	const uint8_t action = q[0] & 0xF0;
	const uint32_t addr = ((q[0] & 0xF) << 16) | (q[1] << 8) | q[2];
	const unsigned len = q.size() > 3 ? q[3] + 1u : 0u;
	if (v.auxDeferLeft > 0) {
		v.auxDeferLeft--;
		v.auxReply = {static_cast<uint8_t>((action == 0x90 ? 2 : 8) << 4)};   // AUX DEFER / I2C DEFER
	} else {
		v.auxDeferLeft = v.auxDefers;
		if (action == 0x90) {
			v.auxReply = {0};
			for (unsigned i = 0; i < len; i++) {
				auto it = v.dpcdMap.find(addr + i);
				v.auxReply.push_back(it == v.dpcdMap.end() ? 0 : it->second);
			}
		} else if (action == 0x40 && addr == 0x50) {   // I2C write + MOT: offset
			v.edidOff = q.size() > 4 ? q[4] : 0;
			v.auxReply = {0};
		} else if ((action == 0x50 || action == 0x10) && addr == 0x50) {
			v.auxReply = {0};
			for (unsigned i = 0; i < len; i++)
				v.auxReply.push_back(v.edidOff + i < v.edid.size() ? v.edid[v.edidOff + i] : 0xFF);
			v.edidOff = static_cast<uint8_t>(v.edidOff + len);
		} else {
			v.auxReply = {0x10};   // NACK
		}
	}
	v.reg[stat] = 1u | (static_cast<uint32_t>(v.auxReply.size()) << 24);
}

static void i2cGo(Dev &v, uint32_t ctl)
{
	const unsigned line = (ctl >> 8) & 7;
	const uint32_t st = dw(dcn32::DC_I2C_SW_STATUS);
	if (static_cast<int>(line) != v.i2cLine || v.i2cEdid.empty() || v.i2cNack) {
		v.reg[st] = 4u | (1u << 8);   // DONE + STOPPED_ON_NACK
		return;
	}
	// buffer: [addr w, offset, addr r] then read data
	const uint8_t off = v.i2cBuf.size() > 1 ? v.i2cBuf[1] : 0;
	const unsigned n = (v.reg[dw(dcn32::DC_I2C_TRANSACTION1)] >> 16) & 0xFF;
	v.i2cBuf.resize(3);
	for (unsigned i = 0; i < n; i++)
		v.i2cBuf.push_back(off + i < v.i2cEdid.size() ? v.i2cEdid[off + i] : 0xFF);
	v.reg[st] = 4u;
}

static uint32_t devR(void *c, uint32_t d)
{
	Dev &v = *static_cast<Dev *>(c);
	if (d == dw(dcn32::CC_DC_PIPE_DIS))
		return v.dmcubFused ? dcn32::kDcDmcubEnable : 0;
	if (d == dw(dcn32::DMCUB_SCRATCH0) && v.running) {
		if (v.bootAfterReads >= 0 && ++v.scratch0Reads > v.bootAfterReads)
			return 3;
		return 0;
	}
	if (d == dw(dcn32::DMCUB_INTERRUPT_STATUS))
		return v.faultOnBoot && v.running ? (1u << 19) : 0;
	const int e = auxEngOf(d, 6);   // SW_DATA read
	if (e >= 0) {
		const uint8_t b = v.auxReadIdx < v.auxReply.size() ? v.auxReply[v.auxReadIdx] : 0;
		v.auxReadIdx++;
		return static_cast<uint32_t>(b) << 8;
	}
	const int ea = auxEngOf(d, 2);   // ARB
	if (ea >= 0) {
		const uint32_t a = v.reg[d];
		if (v.auxOwnedByFw)
			return a | (2u << 2);
		return (a & (1u << 16)) ? (a | (1u << 2)) : a;
	}
	if (d == dw(dcn32::DC_I2C_DATA)) {
		const uint8_t b = v.i2cIdx < v.i2cBuf.size() ? v.i2cBuf[v.i2cIdx] : 0;
		v.i2cIdx++;
		return static_cast<uint32_t>(b) << 8;
	}
	auto it = v.reg.find(d);
	return it == v.reg.end() ? 0 : it->second;
}

static void devW(void *c, uint32_t d, uint32_t val)
{
	Dev &v = *static_cast<Dev *>(c);
	v.writes.push_back({d, val});
	v.reg[d] = auxEngOf(d, 2) >= 0 ? val & ~(3u << 2) : val;   // AUX_REG_RW_CNTL_STATUS is read-only
	if (d == dw(dcn32::DMCUB_CNTL2) && !(val & 1u) && (v.reg[dw(dcn32::DMCUB_CNTL)] & dcn32::kDmcubEnable)) {
		v.running = true;
		v.scratch0Reads = 0;
	}
	if (d == dw(dcn32::DMCUB_CNTL) && !(val & dcn32::kDmcubEnable))
		v.running = false;
	if (d == dw(dcn32::DMCUB_GPINT_DATAIN1) && v.running && !v.gpintDead && (val >> 28) == 1) {
		const uint32_t code = (val >> 16) & 0xFFF;
		if (code == 1)
			v.reg[dw(dcn32::DMCUB_SCRATCH7)] = v.fwVersion;
		if (code == 2) {
			v.reg[dw(dcn32::DMCUB_SCRATCH7)] = 0xDEADDEAD;
			v.reg[dw(dcn32::DMCUB_CNTL)] |= dcn32::kDmcubPwaitStatus;
		}
		v.reg[d] = val & 0x0FFFFFFFu;   // ack: status cleared
	}
	if (d == dw(dcn32::DMCUB_INBOX1_WPTR) && v.running && !v.ringDead) {
		// process every slot between RPTR and WPTR: QUERY_FEATURE_CAPS -> reply in place
		uint32_t rp = v.reg[dw(dcn32::DMCUB_INBOX1_RPTR)];
		while (rp != val) {
			const uint64_t slot = dmub32::kCw4Off + rp;
			const uint32_t h = v.vram[slot] | (v.vram[slot + 1] << 8) | (v.vram[slot + 2] << 16) |
			                   (static_cast<uint32_t>(v.vram[slot + 3]) << 24);
			if ((h & 0xFF) == 6) {
				v.caps++;
				if (!v.retFail)
					v.vram[slot + 2] &= static_cast<uint8_t>(~1u);   // ret_status 0
				v.vram[slot + 4] = 1;     // psr
				v.vram[slot + 5] = 2;     // fw_assisted_mclk_switch_ver
				v.vram[slot + 11] = 1;    // gecc
			}
			rp = (rp + 64) % 0x2000;
		}
		v.reg[dw(dcn32::DMCUB_INBOX1_RPTR)] = rp;
	}
	const int e = auxEngOf(d, 6);
	if (e >= 0) {   // SW_DATA write
		if (val & 1u) {   // DATA_RW read with index
			v.auxReadIdx = (val >> 16) & 0x1F;
		} else if (val & 0x80000000u) {
			v.auxReq.assign(1, static_cast<uint8_t>(val >> 8));
		} else {
			v.auxReq.push_back(static_cast<uint8_t>(val >> 8));
		}
	}
	const int ei = auxEngOf(d, 3);
	if (ei >= 0 && (val & 2u))   // SW_DONE_ACK
		v.reg[dw(dcn32::DP_AUX0_AUX_SW_STATUS) + 0x1c * ei] &= ~1u;
	const int eg = auxEngOf(d, 1);
	if (eg >= 0 && (val & 1u)) {
		auxGo(v, static_cast<unsigned>(eg));
		v.reg[d] = val & ~1u;
	}
	if (d == dw(dcn32::DC_I2C_DATA)) {
		if ((val & 0x80000000u) && (val & 1u))
			v.i2cIdx = (val >> 16) & 0x3FF;
		else if (val & 0x80000000u)
			v.i2cBuf.assign(1, static_cast<uint8_t>(val >> 8));
		else
			v.i2cBuf.push_back(static_cast<uint8_t>(val >> 8));
	}
	if (d == dw(dcn32::DC_I2C_CONTROL) && (val & 1u))
		i2cGo(v, val);
	if (d == dw(dcn32::DC_I2C_ARBITRATION))
		v.reg[d] = (val & (1u << 20)) ? (val | (1u << 2)) : (val & ~(3u << 2));
}
static void devUs(void *c, uint32_t us) { static_cast<Dev *>(c)->us += us; }
static void devMs(void *c, uint32_t ms) { static_cast<Dev *>(c)->us += 1000ull * ms; }
static RegIo devIo(Dev &v) { return RegIo{&v, devR, devW, devUs, devMs, nullptr}; }
static bool memW(void *c, uint64_t off, const void *src, uint32_t len)
{
	Dev &v = *static_cast<Dev *>(c);
	if (off < dmub32::kDmubLo || off + len > dmub32::kDmubHi)
		return false;
	for (uint32_t i = 0; i < len; i++)
		v.vram[off + i] = static_cast<const uint8_t *>(src)[i];
	return true;
}
static bool memR(void *c, uint64_t off, void *dst, uint32_t len)
{
	Dev &v = *static_cast<Dev *>(c);
	for (uint32_t i = 0; i < len; i++)
		static_cast<uint8_t *>(dst)[i] = v.vram[off + i];
	return true;
}

// ---- Stage B ------------------------------------------------------------------------------------------------------
static std::vector<uint8_t> readFile(const char *p)
{
	std::vector<uint8_t> b;
	FILE *f = p ? std::fopen(p, "rb") : nullptr;
	if (!f)
		return b;
	uint8_t buf[65536];
	size_t n;
	while ((n = std::fread(buf, 1, sizeof buf, f)) > 0)
		b.insert(b.end(), buf, buf + n);
	std::fclose(f);
	return b;
}

static std::vector<uint8_t> synthFw()
{
	// header v1.0 + inst_const (PSP header 0x100 + body + meta + PSP footer 0x100)
	const uint32_t inst = 0x100 + 0x400 + 0x100;
	std::vector<uint8_t> f(0x100 + inst, 0);
	auto w32 = [&](size_t o, uint32_t v) { for (int i = 0; i < 4; i++) f[o + i] = static_cast<uint8_t>(v >> (8 * i)); };
	w32(0, static_cast<uint32_t>(f.size()));
	w32(4, 0x28);
	f[8] = 1;
	w32(16, 0x07002F00);
	w32(20, inst);
	w32(24, 0x100);
	w32(32, inst);
	w32(36, 0);
	const size_t meta = 0x100 + 0x100 + 0x400 - 64 - 8;   // slot 8, as the real file
	w32(meta, dmub32::kMetaMagic);
	w32(meta + 4, 0xB8C0);
	w32(meta + 8, 0x10010);
	w32(meta + 12, 0x07002F00);
	f[meta + 16] = 1;
	return f;
}

static void testDmub(const char *fwPath)
{
	using namespace dmub32;
	std::printf("dmub\n");
	FwInfo fi;
	const std::vector<uint8_t> real = readFile(fwPath);
	CHECK(!real.empty(), "dcn_3_2_0_dmcub.bin not readable (%s)", fwPath ? fwPath : "(none)");
	if (!real.empty()) {
		const int st = parseFw(real.data(), static_cast<uint32_t>(real.size()), &fi);
		CHECK(st == kOk, "real fw parse %s", statusName(st));
		CHECK(real.size() == 284432 && fi.ucodeVersion == 0x07002F00 && fi.metaVersion == 0x07002F00, "real version");
		CHECK(fi.instConst == 0x45610 && fi.bss == 0 && fi.pspSize == 0x45610 && fi.psp == real.data() + 0x100,
		      "PSP payload = file[0x100, +0x45610)");
		CHECK(fi.fwRegion == 0xB8C0 && fi.trace == 0x10010 && fi.dalFw == 1 && fi.metaSlot == 8, "meta %x %x %u %u",
		      fi.fwRegion, fi.trace, fi.dalFw, fi.metaSlot);
	}
	std::vector<uint8_t> f = synthFw();
	CHECK(parseFw(f.data(), static_cast<uint32_t>(f.size()), &fi) == kOk && fi.metaSlot == 8, "synthetic fw");
	CHECK(parseFw(f.data(), 39, &fi) == kErrShort, "short");
	CHECK(parseFw(f.data(), static_cast<uint32_t>(f.size() - 4), &fi) == kErrHeader, "size mismatch");
	{
		std::vector<uint8_t> g = f;
		g[32] = 0xFF;
		g[33] = 0xFF;   // inst_const too large
		CHECK(parseFw(g.data(), static_cast<uint32_t>(g.size()), &fi) == kErrInst, "inst too large");
		g = f;
		g[0x100 + 0x100 + 0x400 - 64 - 8] ^= 1;   // magic
		CHECK(parseFw(g.data(), static_cast<uint32_t>(g.size()), &fi) == kErrMeta, "bad magic");
		g = f;
		g[8] = 2;
		CHECK(parseFw(g.data(), static_cast<uint32_t>(g.size()), &fi) == kErrHeader, "header v2");
	}
	CHECK(parseFw(nullptr, 100, &fi) == kErrShort && parseFw(f.data(), 100, nullptr) == kErrArgs, "null");

	// layout
	parseFw(f.data(), static_cast<uint32_t>(f.size()), &fi);
	const uint64_t fb = 0x8000000000ull;
	Layout l = makeLayout(fb, 57856, fi);
	CHECK(l.ok, "layout ok");
	CHECK(l.cw3.mc == fb + 0x04800000 && l.cw3.size == 57856 && l.cw3.base == 0x63000000, "cw3");
	CHECK(l.cw4.mc == fb + 0x04840000 && l.cw4.size == 0x4000 && l.cw4.base == 0x64000000, "cw4");
	CHECK(l.cw5.mc == fb + 0x04850000 && l.cw5.size == 0x10040 && l.cw5.base == 0x65000000, "cw5 %x", l.cw5.size);
	CHECK(l.cw6.mc == fb + 0x04870000 && l.cw6.size == 0xB8C0 && l.cw6.base == 0x66000000, "cw6");
	for (const Window *w : {&l.cw3, &l.cw4, &l.cw5, &l.cw6})
		CHECK(w->off % 256 == 0 && w->size % 64 == 0 && w->off >= kDmubLo && w->off + w->size <= kDmubHi, "window");
	CHECK(!makeLayout(fb, 0x50000, fi).ok, "VBIOS larger than CW3 refused");
	CHECK(makeLayout(fb, 0, fi).ok && makeLayout(fb, 0, fi).cw3.size == 0, "no VBIOS");

	// write set: DMCUB / MMHUBBUB only, never CW0 / CW1 / SEC_CNTL, every member kW
	for (unsigned i = 0; i < kWriteSetCount; i++) {
		const dcn32::RegDef &d = dcn32::kRegs[kWriteSet[i]];
		const std::string n = d.name;
		CHECK(d.flags & dcn32::kW, "%s in the write set but not kW", d.name);
		CHECK(n.find("CW0_") == std::string::npos && n.find("CW1_") == std::string::npos &&
		          n.find("SEC_CNTL") == std::string::npos,
		      "%s forbidden", d.name);
		CHECK(n.rfind("DMCUB_", 0) == 0 || n == "MMHUBBUB_SOFT_RESET", "%s outside DMCUB", d.name);
	}

	const uint8_t vb[64] = {0x55, 0xAA, 1, 2, 3};
	auto run = [&](Dev &v, Result *r) {
		const MemIo m{&v, memW, memR};
		return bringUp(devIo(v), gR, m, makeLayout(fb, sizeof vb, fi), vb, sizeof vb, 0x07002F00, r);
	};
	{   // success
		Dev v;
		Result r;
		const int st = run(v, &r);
		CHECK(st == kOk && r.booted && r.versionOk && r.capsOk && !r.resetAfter && r.released, "bringUp %s at %s",
		      statusName(st), r.step);
		CHECK(r.version == 0x07002F00 && r.caps.psr == 1 && r.caps.fwAssistedMclkSwitchVer == 2 && r.caps.geccEnable == 1,
		      "caps");
		CHECK(r.wptr == 64 && r.rptr == 64 && v.caps == 1, "ring wptr %u rptr %u", r.wptr, r.rptr);
		CHECK(v.vram[dmub32::kCw3Off] == 0x55 && v.vram[dmub32::kCw3Off + 4] == 3, "VBIOS copied into CW3");
		// order: windows before release; CNTL enable after CNTL2? (release: CNTL then CNTL2 soft reset 0)
		auto firstIdx = [&](dcn32::Reg x, uint32_t val, uint32_t mask) {
			for (size_t i = 0; i < v.writes.size(); i++)
				if (v.writes[i].first == dw(x) && (v.writes[i].second & mask) == val)
					return static_cast<long>(i);
			return -1L;
		};
		const long enable = firstIdx(dcn32::DMCUB_CNTL, dcn32::kDmcubEnable, dcn32::kDmcubEnable);
		const long cw6 = firstIdx(dcn32::DMCUB_REGION3_CW6_TOP_ADDRESS, 0x80000000u, 0x80000000u);
		const long inbox = firstIdx(dcn32::DMCUB_INBOX1_BASE_ADDRESS, 0x64000000u, 0xFFFFFFFFu);
		CHECK(cw6 >= 0 && inbox > cw6 && enable > inbox, "order cw6 %ld inbox %ld enable %ld", cw6, inbox, enable);
		CHECK(firstIdx(dcn32::DMCUB_OUTBOX0_BASE_ADDRESS, 0xA0000010u, 0xFFFFFFFFu) >= 0, "outbox0 base 0xA0000010");
		CHECK(firstIdx(dcn32::DMCUB_OUTBOX0_SIZE, 0x10030u, 0xFFFFFFFFu) >= 0, "outbox0 size = trace - 16");
		CHECK(firstIdx(dcn32::DMCUB_OUTBOX1_BASE_ADDRESS, 0x64002000u, 0xFFFFFFFFu) >= 0, "outbox1 base");
		CHECK(firstIdx(dcn32::DMCUB_REGION3_CW3_OFFSET_HIGH, 0x80u, 0xFFFFFFFFu) >= 0, "CW3 OFFSET_HIGH = MC hi");
		CHECK(firstIdx(dcn32::DMCUB_REGION3_CW3_OFFSET, 0x04800000u, 0xFFFFFFFFu) >= 0, "CW3 OFFSET = MC lo");
		CHECK(firstIdx(dcn32::DMCUB_REGION3_CW5_TOP_ADDRESS, 0x85010040u, 0xFFFFFFFFu) >= 0, "CW5 TOP");
		CHECK(firstIdx(dcn32::DMCUB_REGION5_TOP_ADDRESS, 0x8001003Fu, 0xFFFFFFFFu) >= 0, "REGION5 TOP = size - 1");
		CHECK(firstIdx(dcn32::DMCUB_SCRATCH15, 0, 0xFFFFFFFFu) >= 0, "SCRATCH15 = 0");
		// every write is in the write set
		unsigned stray = 0;
		for (auto &w : v.writes) {
			bool in = false;
			for (unsigned i = 0; i < kWriteSetCount; i++)
				in |= w.first == dw(kWriteSet[i]);
			stray += !in;
		}
		CHECK(stray == 0, "%u writes outside the write set", stray);
		CHECK(r.writes == v.writes.size(), "write count %u vs %zu", r.writes, v.writes.size());
	}
	struct Fail {
		const char *name;
		int expect;
		void (*set)(Dev &);
	} fails[] = {
		{"boot timeout", kErrBootTimeout, [](Dev &v) { v.bootAfterReads = -1; }},
		{"version", kErrVersion, [](Dev &v) { v.fwVersion = 0x07002E00; }},
		{"gpint dead", kErrGpintTimeout, [](Dev &v) { v.gpintDead = true; }},
		{"ring dead", kErrRingTimeout, [](Dev &v) { v.ringDead = true; }},
		{"ret_status", kErrRetStatus, [](Dev &v) { v.retFail = true; }},
		{"fault", kErrFault, [](Dev &v) { v.faultOnBoot = true; }},
	};
	for (const Fail &x : fails) {
		Dev v;
		x.set(v);
		Result r;
		const int st = run(v, &r);
		CHECK(st == x.expect && r.resetAfter && !v.running, "%s: %s at %s, resetAfter %d running %d", x.name,
		      statusName(st), r.step, r.resetAfter, v.running);
		CHECK((v.reg[dw(dcn32::DMCUB_CNTL)] & dcn32::kDmcubEnable) == 0 && (v.reg[dw(dcn32::DMCUB_CNTL2)] & 1u),
		      "%s: DMCUB left disabled and in reset", x.name);
		CHECK(!(v.reg[dw(dcn32::DMCUB_REGION3_CW4_TOP_ADDRESS)] & 0x80000000u), "%s: windows disabled", x.name);
	}
	{   // fused off: nothing written
		Dev v;
		v.dmcubFused = false;
		Result r;
		CHECK(run(v, &r) == kErrUnsupported && v.writes.empty(), "fused off");
	}
	{   // DMCUB already running at entry: STOP_FW first
		Dev v;
		v.reg[dw(dcn32::DMCUB_CNTL)] = dcn32::kDmcubEnable;
		v.running = true;
		Result r;
		CHECK(run(v, &r) == kOk && r.resetBefore, "running at entry: halted then booted");
		CHECK(v.writes.size() > 0 && v.writes[0].first == dw(dcn32::DMCUB_GPINT_DATAIN1) && v.writes[0].second == 0x10020000u,
		      "STOP_FW first");
	}
	{   // reset() alone, used by stop()
		Dev v;
		v.reg[dw(dcn32::DMCUB_CNTL)] = dcn32::kDmcubEnable;
		v.running = true;
		uint32_t n = 0;
		bool halted = false;
		reset(devIo(v), gR, &n, &halted);
		CHECK(halted && n > 0 && !v.running && (v.reg[dw(dcn32::DMCUB_CNTL2)] & 1u), "reset halted %d", halted);
	}
}

// ---- Stage C ------------------------------------------------------------------------------------------------------
static std::vector<uint8_t> makeEdid(bool cta, uint16_t h, uint16_t vv, uint32_t pclk10k, uint16_t hb, uint16_t vb,
                                     const char *name)
{
	std::vector<uint8_t> e(cta ? 256 : 128, 0);
	const uint8_t hdr[8] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};
	std::memcpy(e.data(), hdr, 8);
	e[8] = 0x10;   // "DEL": D=4 E=5 L=12 -> 00100 00101 01100
	e[9] = 0xAC;
	e[10] = 0x34;
	e[11] = 0x12;
	e[16] = 10;
	e[17] = 33;    // 2023
	e[18] = 1;
	e[19] = 4;
	uint8_t *p = &e[54];
	p[0] = static_cast<uint8_t>(pclk10k);
	p[1] = static_cast<uint8_t>(pclk10k >> 8);
	p[2] = static_cast<uint8_t>(h);
	p[3] = static_cast<uint8_t>(hb);
	p[4] = static_cast<uint8_t>(((h >> 8) << 4) | (hb >> 8));
	p[5] = static_cast<uint8_t>(vv);
	p[6] = static_cast<uint8_t>(vb);
	p[7] = static_cast<uint8_t>(((vv >> 8) << 4) | (vb >> 8));
	p[8] = 88;
	p[9] = 44;
	p[10] = (4 << 4) | 5;
	p[12] = 0x50;
	p[13] = 0x2D;
	p[14] = 0x21;   // 0x250 x 0x12D mm
	uint8_t *q = &e[72];
	q[3] = 0xFC;
	unsigned k = 0;
	for (; name[k] && k < 13; k++)
		q[5 + k] = static_cast<uint8_t>(name[k]);
	if (k < 13)
		q[5 + k++] = 0x0A;
	for (; k < 13; k++)
		q[5 + k] = 0x20;
	e[126] = cta ? 1 : 0;
	auto sum = [&](unsigned b) {
		uint8_t s = 0;
		for (unsigned i = 0; i < 127; i++)
			s = static_cast<uint8_t>(s + e[b + i]);
		e[b + 127] = static_cast<uint8_t>(-s);
	};
	sum(0);
	if (cta) {
		e[128] = 0x02;
		e[129] = 0x03;
		sum(128);
	}
	return e;
}

static void testDdc()
{
	using namespace ddc;
	std::printf("ddc\n");
	const vbios::Connector board[4] = {{0, vbios::kDP, 3, 3, 0, 0x93, 4, 0x3113, 0x211E},
	                                   {1, vbios::kDP, 4, 4, 4, 0x94, 5, 0x3213, 0x2121},
	                                   {2, vbios::kHDMI, 2, 2, 1, 0x92, 3, 0x330C, 0x221E},
	                                   {3, vbios::kHDMI, 0, 0, 3, 0x90, 1, 0x340C, 0x2220}};
	CHECK(auxPadOwned(board, 4, 3) && auxPadOwned(board, 4, 4) && !auxPadOwned(board, 4, 2) &&
	          !auxPadOwned(board, 4, 0) && !auxPadOwned(board, 4, 1),
	      "pad ownership from the VBIOS table (HDMI DDC2 is not an AUX pad)");
	// EDID / DPCD decode
	const std::vector<uint8_t> e1 = makeEdid(true, 1920, 1080, 14850, 280, 45, "DELL U2723QE");
	EdidInfo ei = decodeEdid(e1.data(), 256);
	CHECK(ei.ok && !std::strcmp(ei.vendor, "DEL") && ei.product == 0x1234 && ei.year == 2023 && ei.cta &&
	          ei.extensions == 1,
	      "edid ids %s %x %u", ei.vendor, ei.product, ei.year);
	CHECK(ei.hActive == 1920 && ei.vActive == 1080 && ei.pixelClockKhz == 148500 && ei.refreshMilliHz == 60000,
	      "1080p60 %ux%u %u mHz", ei.hActive, ei.vActive, ei.refreshMilliHz);
	CHECK(!std::strcmp(ei.name, "DELL U2723QE") && ei.widthMm == 0x250 && ei.heightMm == 0x12D, "name '%s'", ei.name);
	const std::vector<uint8_t> e2 = makeEdid(false, 2560, 1440, 60437, 160, 1543 - 1440, "QHD144");
	ei = decodeEdid(e2.data(), 128);
	CHECK(ei.ok && ei.hActive == 2560 && ei.vActive == 1440 && ei.refreshMilliHz / 1000 == 144, "1440p144 %u",
	      ei.refreshMilliHz);
	{
		std::vector<uint8_t> bad = e2;
		bad[20] ^= 1;
		CHECK(!decodeEdid(bad.data(), 128).ok && !decodeEdid(e2.data(), 64).ok, "edid checksum / short");
	}
	uint8_t caps[16] = {0x12, 0x14, 0xC4, 0x81, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x80, 0};
	uint8_t ext[16] = {0x14, 0x1E, 0xC4, 0x81};
	const uint8_t sink[2] = {0x01, 0};
	DpcdInfo di = decodeDpcd(caps, ext, true, 1, 1, sink);
	CHECK(di.rev == 0x14 && di.maxLinkRate == 0x1E && di.maxLanes == 4 && di.enhancedFraming && di.tps3 && di.tps4 &&
	          di.mst && di.dsc && di.sinkCount == 1 && di.extendedCaps,
	      "dpcd ext 1.4 HBR3");
	caps[14] = 0;
	di = decodeDpcd(caps, ext, true, 0, 0, sink);
	CHECK(di.rev == 0x12 && di.maxLinkRate == 0x14 && !di.mst && di.maxLinkKbps() == 0x14 * 270000u, "dpcd 1.2 HBR2");

	auto ctxFor = [&](Dev &v) { return Ctx{devIo(v), gR, board, 4, 0}; };
	// AUX init: the upstream values on the selected engine, HPD_SEL = hpd
	{
		Dev v;
		v.reg[dw(dcn32::DP_AUX4_AUX_CONTROL)] = 0x01040100;
		Ctx c = ctxFor(v);
		CHECK(auxInit(c, 4, 4) == 4, "auxInit writes");
		CHECK(v.reg[dw(dcn32::DP_AUX4_AUX_DPHY_RX_CONTROL0)] == 0x103d1010 &&
		          v.reg[dw(dcn32::DP_AUX4_AUX_DPHY_TX_CONTROL)] == 0x21c7a,
		      "DPHY RX0 0x%08x TX 0x%08x", v.reg[dw(dcn32::DP_AUX4_AUX_DPHY_RX_CONTROL0)],
		      v.reg[dw(dcn32::DP_AUX4_AUX_DPHY_TX_CONTROL)]);
		CHECK(v.reg[dw(dcn32::DP_AUX4_AUX_CONTROL)] == (0x01040000u | (4u << 20)), "AUX_CONTROL 0x%08x",
		      v.reg[dw(dcn32::DP_AUX4_AUX_CONTROL)]);
	}
	// DPCD + EDID over AUX4 with defers
	{
		Dev v;
		v.edid = makeEdid(true, 3840, 2160, 53325, 160, 62, "U2723QE");
		for (unsigned i = 0; i < 16; i++)
			v.dpcdMap[i] = caps[i];
		v.dpcdMap[0x0E] = 0x80;
		for (unsigned i = 0; i < 16; i++)
			v.dpcdMap[0x2200 + i] = ext[i];
		v.reg[dw(dcn32::DC_GPIO_DDC5_MASK)] = 0xCF400000;
		v.reg[dw(dcn32::DC_GPIO_AUX_CTRL_5)] = 0x3F555;
		v.auxDefers = 2;
		v.auxDeferLeft = 2;
		Ctx c = ctxFor(v);
		uint8_t buf[16] = {};
		Diag d{};
		CHECK(dpcdRead(c, 4, 0, buf, 16, &d) == kOk && buf[1] == 0x14 && buf[14] == 0x80 && d.retries == 2,
		      "DPCD read with 2 defers (retries %u)", d.retries);
		CHECK(v.reg[dw(dcn32::DC_GPIO_DDC5_MASK)] == 0xCF410000 && v.reg[dw(dcn32::DC_GPIO_AUX_CTRL_5)] == 0x2F555,
		      "pad: MASK 0x%08x AUX_CTRL_5 0x%05x", v.reg[dw(dcn32::DC_GPIO_DDC5_MASK)],
		      v.reg[dw(dcn32::DC_GPIO_AUX_CTRL_5)]);
		CHECK(!(v.reg[dw(dcn32::DP_AUX4_AUX_ARB_CONTROL)] & (1u << 16)) &&
		          (v.reg[dw(dcn32::DP_AUX4_AUX_ARB_CONTROL)] & (1u << 17)),
		      "arbitration released");
		uint8_t e[256];
		unsigned len = 0;
		d = Diag{};
		CHECK(readEdid(c, true, 4, e, &len, &d) == kOk && len == 256 && !std::memcmp(e, v.edid.data(), 256),
		      "EDID over AUX4 (%u B)", len);
		const EdidInfo i4 = decodeEdid(e, len);
		CHECK(i4.hActive == 3840 && i4.vActive == 2160 && i4.refreshMilliHz / 1000 == 59, "4k60 decode %u",
		      i4.refreshMilliHz);
	}
	// failure modes
	{
		Dev v;
		v.sinkEng = -1;
		Ctx c = ctxFor(v);
		uint8_t b[16];
		Diag d{};
		CHECK(dpcdRead(c, 3, 0, b, 16, &d) == kErrTimeout && d.timeouts == 3, "no sink: timeout after 3 retries (%u)",
		      d.timeouts);
		v.sinkEng = 4;
		v.auxHpdDiscon = true;
		CHECK(dpcdRead(c, 4, 0, b, 16, &d) == kErrHpd, "HPD discon");
		v.auxHpdDiscon = false;
		v.auxOwnedByFw = true;
		const size_t wBefore = v.writes.size();
		CHECK(dpcdRead(c, 4, 0, b, 16, &d) == kErrNotGranted && v.writes.size() == wBefore, "DMCU owns the engine");
		v.auxOwnedByFw = false;
		v.auxDefers = 100;
		v.auxDeferLeft = 100;
		CHECK(dpcdRead(c, 4, 0, b, 16, &d) == kErrDefer, "endless defers");
		v.auxDefers = 0;
		v.auxDeferLeft = 0;
		uint8_t e[256];
		unsigned len = 0;
		v.edid = makeEdid(false, 1920, 1080, 14850, 280, 45, "X");
		v.edid[5] = 0;   // header
		CHECK(readEdid(c, true, 4, e, &len, &d) == kErrHeader && len == 0, "EDID header");
		v.edid = makeEdid(false, 1920, 1080, 14850, 280, 45, "X");
		v.edid[100] ^= 0xFF;
		CHECK(readEdid(c, true, 4, e, &len, &d) == kErrChecksum, "EDID checksum");
	}
	// DC_I2C EDID on DDC1 (HDMI path 3: line 0)
	{
		Dev v;
		v.i2cLine = 0;
		v.i2cEdid = makeEdid(true, 1920, 1080, 14850, 280, 45, "HDMI TV");
		v.reg[dw(dcn32::DC_I2C_DDC1_SETUP)] = 0x11;
		Ctx c = ctxFor(v);
		uint8_t e[256];
		unsigned len = 0;
		Diag d{};
		CHECK(readEdid(c, false, 0, e, &len, &d) == kOk && len == 256 && !std::memcmp(e, v.i2cEdid.data(), 256),
		      "EDID over DC_I2C DDC1 (%u)", len);
		CHECK(v.reg[dw(dcn32::DC_I2C_DDC1_SETUP)] == 0x11, "DDC1_SETUP restored");
		CHECK(v.reg[dw(dcn32::DC_I2C_ARBITRATION)] & (1u << 21), "I2C released");
		v.i2cNack = true;
		CHECK(readEdid(c, false, 0, e, &len, &d) == kErrNack, "I2C NACK");
		v.i2cNack = false;
		v.i2cLine = 2;
		CHECK(readEdid(c, false, 0, e, &len, &d) == kErrNack, "no sink on DDC1");
		v.reg[dw(dcn32::DC_I2C_SW_STATUS)] = 1;
		CHECK(ddcRead(c, 0, 0, e, 128, &d) == kErrBusy, "busy engine refused");
	}
	// writes only to AUX / pad / I2C registers, all kW
	{
		Dev v;
		v.edid = makeEdid(true, 1920, 1080, 14850, 280, 45, "A");
		v.i2cEdid = v.edid;
		Ctx c = ctxFor(v);
		auxInit(c, 4, 4);
		uint8_t e[256];
		unsigned len = 0;
		readEdid(c, true, 4, e, &len, nullptr);
		readEdid(c, false, 0, e, &len, nullptr);
		unsigned stray = 0;
		for (auto &w : v.writes) {
			bool ok = false;
			for (unsigned i = 0; i < dcn32::kNumRegs; i++)
				if (w.first == dw(static_cast<dcn32::Reg>(i)) && (dcn32::kRegs[i].flags & dcn32::kW)) {
					const std::string n = dcn32::kRegs[i].name;
					ok = n.rfind("DP_AUX", 0) == 0 || n.rfind("DC_I2C", 0) == 0 || n.rfind("DC_GPIO_DDC", 0) == 0 ||
					     n == "DC_GPIO_AUX_CTRL_5";
				}
			stray += !ok;
		}
		CHECK(stray == 0, "%u Stage C writes outside AUX / I2C / pad kW registers", stray);
		CHECK(c.writes == v.writes.size(), "Stage C write count");
	}
	CHECK(!std::strcmp(errName(kErrHpd), "hpd-discon") && !std::strcmp(errName(1234), "?"), "errName");
}
