// SPDX-License-Identifier: MIT
// RDNA3Graphics — DCN 3.2 HPD / DP AUX / DC_I2C. See amd/dcn32_ddc.hpp for sources, attribution and changes.
#include "amd/dcn32_ddc.hpp"

namespace rdna3 {
namespace ddc {

using namespace dcn32;

namespace {
const Reg kHpdStatus[kEngines] = {HPD0_DC_HPD_INT_STATUS, HPD1_DC_HPD_INT_STATUS, HPD2_DC_HPD_INT_STATUS,
                                  HPD3_DC_HPD_INT_STATUS, HPD4_DC_HPD_INT_STATUS};
struct AuxRegs {
	Reg ctl, swc, arb, intc, stat, data, tx, rx0;
};
const AuxRegs kAux[kEngines] = {
	{DP_AUX0_AUX_CONTROL, DP_AUX0_AUX_SW_CONTROL, DP_AUX0_AUX_ARB_CONTROL, DP_AUX0_AUX_INTERRUPT_CONTROL,
	 DP_AUX0_AUX_SW_STATUS, DP_AUX0_AUX_SW_DATA, DP_AUX0_AUX_DPHY_TX_CONTROL, DP_AUX0_AUX_DPHY_RX_CONTROL0},
	{DP_AUX1_AUX_CONTROL, DP_AUX1_AUX_SW_CONTROL, DP_AUX1_AUX_ARB_CONTROL, DP_AUX1_AUX_INTERRUPT_CONTROL,
	 DP_AUX1_AUX_SW_STATUS, DP_AUX1_AUX_SW_DATA, DP_AUX1_AUX_DPHY_TX_CONTROL, DP_AUX1_AUX_DPHY_RX_CONTROL0},
	{DP_AUX2_AUX_CONTROL, DP_AUX2_AUX_SW_CONTROL, DP_AUX2_AUX_ARB_CONTROL, DP_AUX2_AUX_INTERRUPT_CONTROL,
	 DP_AUX2_AUX_SW_STATUS, DP_AUX2_AUX_SW_DATA, DP_AUX2_AUX_DPHY_TX_CONTROL, DP_AUX2_AUX_DPHY_RX_CONTROL0},
	{DP_AUX3_AUX_CONTROL, DP_AUX3_AUX_SW_CONTROL, DP_AUX3_AUX_ARB_CONTROL, DP_AUX3_AUX_INTERRUPT_CONTROL,
	 DP_AUX3_AUX_SW_STATUS, DP_AUX3_AUX_SW_DATA, DP_AUX3_AUX_DPHY_TX_CONTROL, DP_AUX3_AUX_DPHY_RX_CONTROL0},
	{DP_AUX4_AUX_CONTROL, DP_AUX4_AUX_SW_CONTROL, DP_AUX4_AUX_ARB_CONTROL, DP_AUX4_AUX_INTERRUPT_CONTROL,
	 DP_AUX4_AUX_SW_STATUS, DP_AUX4_AUX_SW_DATA, DP_AUX4_AUX_DPHY_TX_CONTROL, DP_AUX4_AUX_DPHY_RX_CONTROL0},
};
const Reg kDdcMask[kEngines] = {DC_GPIO_DDC1_MASK, DC_GPIO_DDC2_MASK, DC_GPIO_DDC3_MASK, DC_GPIO_DDC4_MASK,
                                DC_GPIO_DDC5_MASK};
const Reg kDdcSetup[kEngines] = {DC_I2C_DDC1_SETUP, DC_I2C_DDC2_SETUP, DC_I2C_DDC3_SETUP, DC_I2C_DDC4_SETUP,
                                 DC_I2C_DDC5_SETUP};

// AUX_CONTROL / ARB / STATUS fields (dcn_3_2_0_sh_mask.h)
constexpr uint32_t kAuxEn = 1u << 0, kAuxLsReadEn = 1u << 8, kAuxHpdSelShift = 20, kAuxHpdSelMask = 7u << 20;
constexpr uint32_t kArbReq = 1u << 16, kArbDone = 1u << 17;
constexpr uint32_t kSwDoneAck = 1u << 1;
constexpr uint32_t kStDone = 1u << 0, kStRxTimeoutState = 7u << 4, kStRxTimeout = 1u << 7, kStHpdDiscon = 1u << 9,
                   kStInvalidStop = 1u << 14, kStRecvNoDet = 1u << 20, kStRecvInvH = 1u << 22, kStRecvInvL = 1u << 23;
constexpr uint32_t kRxReceiveWindowMask = 7u << 8;
// enc32_hw_init
constexpr uint32_t kDphyRx0 = 0x103d1110, kDphyTx = 0x21c7a;
constexpr uint32_t kLinuxDdcSetup = 0x03000040;   // DDCn_SETUP after dce_i2c_hw setup_engine (Linux trace)
constexpr uint8_t kEdidAddr = 0x50;
constexpr uint32_t kAuxPadMode = 1u << 16;       // DC_GPIO_DDCk_MASK.AUX_PADk_MODE
constexpr uint32_t padI2cBit(unsigned eng) { return 1u << (12u + eng); }

uint32_t rd(Ctx &c, Reg x) { return c.io.rreg(c.io.ctx, c.r.dw[x]); }
void wr(Ctx &c, Reg x, uint32_t v)
{
	c.io.wreg(c.io.ctx, c.r.dw[x], v);
	c.writes++;
}
void delay(Ctx &c, uint32_t us) { c.io.udelay(c.io.ctx, us); }

int auxOnce(Ctx &c, unsigned eng, uint8_t action, uint32_t addr, const uint8_t *wdata, uint8_t len, uint8_t *rdata,
            uint8_t cap, uint8_t *got, Diag *d)
{
	if (got)
		*got = 0;
	if (eng >= kEngines || len > 16)
		return kErrArg;
	const AuxRegs &a = kAux[eng];
	const bool isWrite = (action & 0x10) == 0;
	uint32_t arb = rd(c, a.arb);
	if (arb == 0xFFFFFFFFu)
		return kErrArg;
	if (((arb >> 2) & 3u) == 2u) {   // AUX_REG_RW_CNTL_STATUS 2: DMCU / DMUB owns the engine
		if (d)
			d->arb = arb;
		return kErrNotGranted;
	}
	auxPadSetup(c, eng);
	if (!(rd(c, a.ctl) & kAuxEn))
		wr(c, a.ctl, rd(c, a.ctl) | kAuxEn);
	wr(c, a.arb, rd(c, a.arb) | kArbReq);
	arb = rd(c, a.arb);
	if (d)
		d->arb = arb;
	auto release = [&]() { wr(c, a.arb, (rd(c, a.arb) & ~kArbReq) | kArbDone); };
	if (((arb >> 2) & 3u) != 1u) {
		release();
		return kErrNotGranted;
	}
	wr(c, a.intc, rd(c, a.intc) | kSwDoneAck);
	for (int i = 0; i < 100 && (rd(c, a.stat) & kStDone); i++)
		delay(c, 10);
	const uint32_t bytes = (len ? 4u : 3u) + (isWrite ? len : 0u);
	wr(c, a.swc, (rd(c, a.swc) & ~((0xFu << 4) | (0x1Fu << 16))) | (bytes << 16));
	wr(c, a.data, 0x80000000u | (static_cast<uint32_t>(action | ((addr >> 16) & 0xF)) << 8));
	wr(c, a.data, ((addr >> 8) & 0xFFu) << 8);
	wr(c, a.data, (addr & 0xFFu) << 8);
	if (len)
		wr(c, a.data, static_cast<uint32_t>(len - 1) << 8);
	if (isWrite)
		for (uint8_t i = 0; i < len; i++)
			wr(c, a.data, static_cast<uint32_t>(wdata ? wdata[i] : 0) << 8);
	wr(c, a.swc, rd(c, a.swc) | 1u);   // AUX_SW_GO
	if (d)
		d->txns++;
	uint32_t st = 0;
	bool done = false;
	for (int i = 0; i < 2000 && !done; i++) {   // <= 20 ms
		st = rd(c, a.stat);
		done = (st & kStDone) != 0;
		if (!done)
			delay(c, 10);
	}
	if (d)
		d->status = st;
	int rc;
	if (!done || (st & (kStRxTimeout | kStRxTimeoutState)))
		rc = kErrTimeout;
	else if (st & kStHpdDiscon)
		rc = kErrHpd;
	else if ((st & (kStInvalidStop | kStRecvNoDet | kStRecvInvH | kStRecvInvL)) || !((st >> 24) & 0x1Fu))
		rc = kErrNack;
	else {
		const uint32_t count = (st >> 24) & 0x1Fu;
		wr(c, a.data, 0);
		wr(c, a.data, 0x80000000u);
		wr(c, a.data, 0x80000001u);   // index 0, autoincrement, DATA_RW = read
		rc = static_cast<int>((rd(c, a.data) >> 12) & 0xFu);   // reply nibble
		uint8_t n = 0;
		for (uint32_t i = 1; i < count; i++) {
			const uint8_t v = static_cast<uint8_t>(rd(c, a.data) >> 8);
			if (rdata && n < cap)
				rdata[n++] = v;
		}
		if (got)
			*got = n;
	}
	release();
	return rc;
}
}  // namespace

const char *errName(int rc)
{
	switch (rc) {
	case kOk: return "ok";
	case kErrArg: return "arg";
	case kErrBusy: return "busy";
	case kErrNotGranted: return "not-granted";
	case kErrTimeout: return "timeout";
	case kErrNack: return "nack";
	case kErrDefer: return "defer";
	case kErrHpd: return "hpd-discon";
	case kErrHeader: return "edid-header";
	case kErrChecksum: return "edid-checksum";
	case kErrShort: return "short-reply";
	default: return "?";
	}
}

bool hpdSensed(Ctx &c, unsigned hpd) { return hpd < kEngines && (rd(c, kHpdStatus[hpd]) & kHpdSense); }

uint32_t auxInit(Ctx &c, unsigned eng, unsigned hpd)
{
	if (eng >= kEngines || hpd >= kEngines)
		return 0;
	const uint32_t before = c.writes;
	const AuxRegs &a = kAux[eng];
	wr(c, a.rx0, kDphyRx0);
	wr(c, a.tx, kDphyTx);
	// dcn10_aux_initialize: AUX_HPD_SEL = hpd_source, AUX_LS_READ_EN = 0; AUX_RX_RECEIVE_WINDOW = 0
	wr(c, a.ctl, (rd(c, a.ctl) & ~(kAuxHpdSelMask | kAuxLsReadEn)) | (hpd << kAuxHpdSelShift));
	wr(c, a.rx0, rd(c, a.rx0) & ~kRxReceiveWindowMask);
	return c.writes - before;
}

bool auxPadOwned(const vbios::Connector *t, unsigned n, unsigned eng)
{
	if (eng == 0 || eng >= kEngines || !t)
		return false;
	bool dp = false;
	for (unsigned i = 0; i < n; i++) {
		if (t[i].line != eng)
			continue;
		if (t[i].type == vbios::kDP)
			dp = true;
		else
			return false;   // an HDMI connector uses this pad for I2C
	}
	return dp;
}

uint32_t auxPadSetup(Ctx &c, unsigned eng)
{
	if (!auxPadOwned(c.conn, c.n, eng))
		return kPadNone;
	const uint32_t m = rd(c, kDdcMask[eng]);
	if (m == 0xFFFFFFFFu)
		return kPadNone;
	if (m & kAuxPadMode)
		return kPadAux;
	wr(c, kDdcMask[eng], m | kAuxPadMode);
	uint32_t r = kPadAux | kPadSetMode;
	const uint32_t x = rd(c, DC_GPIO_AUX_CTRL_5);
	if (x != 0xFFFFFFFFu && (x & padI2cBit(eng))) {
		wr(c, DC_GPIO_AUX_CTRL_5, x & ~padI2cBit(eng));
		r |= kPadClearI2c;
	}
	return r;
}

int aux(Ctx &c, unsigned eng, uint8_t action, uint32_t addr, const uint8_t *wdata, uint8_t len, uint8_t *rdata,
        uint8_t cap, uint8_t *got, Diag *d)
{
	unsigned timeouts = 0;
	for (unsigned t = 0; t < 54; t++) {
		const int rc = auxOnce(c, eng, action, addr, wdata, len, rdata, cap, got, d);
		if (rc == 0)
			return kOk;
		if (rc == kErrTimeout && timeouts++ < 3) {
			if (d)
				d->timeouts++;
			delay(c, 500);
			continue;
		}
		if (rc == 2 || rc == 8) {   // AUX DEFER / I2C DEFER
			if (d)
				d->retries++;
			delay(c, t < 7 ? 500 : 1000);
			continue;
		}
		if (rc == 1 || rc == 4)   // AUX NACK / I2C NACK
			return kErrNack;
		return rc < 0 ? rc : kErrNack;
	}
	return kErrDefer;
}

int dpcdRead(Ctx &c, unsigned eng, uint32_t addr, uint8_t *buf, uint8_t n, Diag *d)
{
	uint8_t got = 0;
	const int rc = aux(c, eng, 0x90, addr, nullptr, n, buf, n, &got, d);
	return rc == kOk && got != n ? kErrShort : rc;
}

int ddcRead(Ctx &c, unsigned line, uint8_t offset, uint8_t *buf, unsigned n, Diag *d)
{
	if (line >= kEngines || !buf || !n || n > 128)
		return kErrArg;
	const Reg setupReg = kDdcSetup[line];
	const uint32_t a8 = static_cast<uint32_t>(kEdidAddr) << 1;
	const uint32_t sel = (1u << 20) | (line << 8);   // TRANSACTION_COUNT 1 (two transactions), DDC_SELECT
	if (rd(c, DC_I2C_SW_STATUS) & 3u)
		return kErrBusy;
	wr(c, DC_I2C_ARBITRATION, rd(c, DC_I2C_ARBITRATION) | (1u << 20));
	const uint32_t arb = rd(c, DC_I2C_ARBITRATION);
	if (d)
		d->arb = arb;
	auto release = [&]() {
		wr(c, DC_I2C_ARBITRATION, (rd(c, DC_I2C_ARBITRATION) & ~(1u << 20)) | (1u << 21));
	};
	if (((arb >> 2) & 3u) == 2u) {
		release();
		return kErrNotGranted;
	}
	const uint32_t setupSaved = rd(c, setupReg);
	wr(c, DC_I2C_CONTROL, 0x8);   // SW_STATUS_RESET
	wr(c, setupReg, kLinuxDdcSetup);
	wr(c, DC_I2C_TRANSACTION0, (1u << 16) | 0x1100u);   // write 1 byte, START, STOP_ON_NACK
	wr(c, DC_I2C_DATA, 0x80000000u | (a8 << 8));         // INDEX_WRITE, index 0: addr << 1 (write)
	wr(c, DC_I2C_DATA, static_cast<uint32_t>(offset) << 8);
	wr(c, DC_I2C_TRANSACTION1, (n << 16) | 0x3101);      // read n, START, STOP, STOP_ON_NACK
	wr(c, DC_I2C_DATA, (a8 | 1u) << 8);
	wr(c, DC_I2C_CONTROL, 0x8);
	wr(c, DC_I2C_CONTROL, sel);
	wr(c, DC_I2C_CONTROL, sel | 1u);   // GO
	if (d)
		d->txns++;
	uint32_t st = 0;
	bool done = false;
	for (unsigned i = 0; i < 2500 && !done; i++) {   // ~50 ms
		st = rd(c, DC_I2C_SW_STATUS);
		done = (st & 4u) != 0;
		if (!done)
			delay(c, 20);
	}
	if (d)
		d->status = st;
	int rc = !done ? kErrTimeout : (st & ((1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 8))) ? kErrNack : kOk;
	if (rc == kOk) {
		wr(c, DC_I2C_DATA, 0x80000000u | (3u << 16) | 1u);   // INDEX_WRITE, index 3 (after addr, offset, addr|1), read
		for (unsigned i = 0; i < n; i++)
			buf[i] = static_cast<uint8_t>(rd(c, DC_I2C_DATA) >> 8);
	}
	wr(c, DC_I2C_CONTROL, sel | 0x8);
	wr(c, setupReg, setupSaved);
	release();
	return rc;
}

namespace {
int auxEdidBlock(Ctx &c, unsigned eng, uint8_t offset, uint8_t *buf, Diag *d)
{
	uint8_t got = 0;
	int rc = aux(c, eng, 0x40, kEdidAddr, &offset, 1, nullptr, 0, &got, d);
	if (rc != kOk)
		return rc;
	for (unsigned pos = 0; pos < 128;) {
		if (d)
			d->step = pos;
		rc = aux(c, eng, 0x50, kEdidAddr, nullptr, 16, buf + pos, static_cast<uint8_t>(128 - pos), &got, d);
		if (rc != kOk)
			break;
		if (!got) {
			rc = kErrNack;
			break;
		}
		pos += got;
	}
	aux(c, eng, 0x10, kEdidAddr, nullptr, 0, nullptr, 0, &got, nullptr);   // address-only read: I2C stop
	return rc;
}
}  // namespace

bool edidBlockOk(const uint8_t *b)
{
	uint8_t s = 0;
	for (int i = 0; i < 128; i++)
		s = static_cast<uint8_t>(s + b[i]);
	return s == 0;
}

int readEdid(Ctx &c, bool viaAux, unsigned n, uint8_t out[256], unsigned *len, Diag *d)
{
	*len = 0;
	if (n >= kEngines)
		return kErrArg;
	static const uint8_t kHdr[8] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};
	for (unsigned blk = 0; blk < 2; blk++) {
		if (d)
			d->step = blk << 8;
		const int rc = viaAux ? auxEdidBlock(c, n, static_cast<uint8_t>(blk * 128), out + blk * 128, d)
		                      : ddcRead(c, n, static_cast<uint8_t>(blk * 128), out + blk * 128, 128, d);
		if (rc != kOk)
			return blk ? kOk : rc;   // block 1 failing keeps block 0
		if (!blk)
			for (int i = 0; i < 8; i++)
				if (out[i] != kHdr[i])
					return kErrHeader;
		if (!edidBlockOk(out + blk * 128))
			return blk ? kOk : kErrChecksum;
		*len = (blk + 1) * 128;
		if (!blk && out[126] == 0)
			break;
	}
	return kOk;
}

EdidInfo decodeEdid(const uint8_t *e, unsigned len)
{
	EdidInfo i{};
	static const uint8_t kHdr[8] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};
	if (!e || len < 128)
		return i;
	for (int k = 0; k < 8; k++)
		if (e[k] != kHdr[k])
			return i;
	if (!edidBlockOk(e))
		return i;
	const uint16_t m = static_cast<uint16_t>((e[8] << 8) | e[9]);
	i.vendor[0] = static_cast<char>('@' + ((m >> 10) & 0x1F));
	i.vendor[1] = static_cast<char>('@' + ((m >> 5) & 0x1F));
	i.vendor[2] = static_cast<char>('@' + (m & 0x1F));
	i.product = static_cast<uint16_t>(e[10] | (e[11] << 8));
	i.serial = static_cast<uint32_t>(e[12]) | (static_cast<uint32_t>(e[13]) << 8) | (static_cast<uint32_t>(e[14]) << 16) |
	           (static_cast<uint32_t>(e[15]) << 24);
	i.week = e[16];
	i.year = static_cast<uint16_t>(1990 + e[17]);
	i.version = e[18];
	i.revision = e[19];
	i.extensions = e[126];
	i.cta = len >= 256 && e[128] == 0x02;
	for (unsigned dsc = 0; dsc < 4; dsc++) {
		const uint8_t *p = e + 54 + 18 * dsc;
		const uint16_t clk = static_cast<uint16_t>(p[0] | (p[1] << 8));
		if (clk) {
			if (dsc == 0) {
				i.pixelClockKhz = clk * 10u;
				i.hActive = static_cast<uint16_t>(p[2] | ((p[4] & 0xF0) << 4));
				i.hBlank = static_cast<uint16_t>(p[3] | ((p[4] & 0x0F) << 8));
				i.vActive = static_cast<uint16_t>(p[5] | ((p[7] & 0xF0) << 4));
				i.vBlank = static_cast<uint16_t>(p[6] | ((p[7] & 0x0F) << 8));
				i.hSync = static_cast<uint16_t>(p[8] | ((p[11] & 0xC0) << 2));
				i.hSyncW = static_cast<uint16_t>(p[9] | ((p[11] & 0x30) << 4));
				i.vSync = static_cast<uint16_t>((p[10] >> 4) | ((p[11] & 0x0C) << 2));
				i.vSyncW = static_cast<uint16_t>((p[10] & 0x0F) | ((p[11] & 0x03) << 4));
				i.widthMm = static_cast<uint16_t>(p[12] | ((p[14] & 0xF0) << 4));
				i.heightMm = static_cast<uint16_t>(p[13] | ((p[14] & 0x0F) << 8));
				const uint64_t total = static_cast<uint64_t>(i.hActive + i.hBlank) * (i.vActive + i.vBlank);
				if (total)
					i.refreshMilliHz = static_cast<uint32_t>(static_cast<uint64_t>(i.pixelClockKhz) * 1000000ull / total);
			}
			continue;
		}
		if (p[3] == 0xFC) {   // display product name, 13 bytes, 0x0A-terminated
			unsigned k = 0;
			for (; k < 13 && p[5 + k] != 0x0A; k++)
				i.name[k] = static_cast<char>(p[5 + k] >= 0x20 && p[5 + k] < 0x7F ? p[5 + k] : '?');
			while (k && i.name[k - 1] == ' ')
				k--;
			i.name[k] = 0;
		}
	}
	i.ok = true;
	return i;
}

uint32_t DpcdInfo::maxLinkKbps() const { return maxLinkRate * 270000u; }

DpcdInfo decodeDpcd(const uint8_t caps[16], const uint8_t ext[16], bool extOk, uint8_t mstm, uint8_t dsc,
                    const uint8_t sink[2])
{
	DpcdInfo i{};
	i.extendedCaps = caps[0x0E] & 0x80;
	const uint8_t *c = (i.extendedCaps && extOk && ext[0] >= caps[0]) ? ext : caps;
	i.rev = c[0];
	i.maxLinkRate = c[1];
	i.maxLanes = c[2] & 0x1F;
	i.enhancedFraming = c[2] & 0x80;
	i.tps3 = c[2] & 0x40;
	i.tps4 = c[3] & 0x80;
	i.uhbr = 0;   // 0x2215 is read separately by the caller if wanted
	i.mst = mstm & 1;
	i.dsc = dsc & 1;
	i.sinkCount = static_cast<uint8_t>((sink[0] & 0x3F) | ((sink[0] & 0x80) >> 1));
	return i;
}

}  // namespace ddc
}  // namespace rdna3
