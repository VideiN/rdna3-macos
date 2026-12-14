// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 024 Stage D: DP 8b/10b train-only link check. See amd/dcn32_dplink.hpp.
#include "amd/dcn32_dplink.hpp"

namespace rdna3 {
namespace dplink {

using namespace dcn32;

#define INST(n, x)                                                                                                     \
	{DIG##n##_DIG_BE_CNTL, DIG##n##_DIG_BE_EN_CNTL, DIG##n##_DIG_FE_CNTL, DP##n##_DP_VID_STREAM_CNTL,                  \
	 DP##n##_DP_CONFIG, DP##n##_DP_DPHY_SCRAM_CNTL, DP##n##_DP_DPHY_TRAINING_PATTERN_SEL, DP##n##_DP_LINK_CNTL,          \
	 DP##n##_DP_DPHY_CNTL, DP##n##_DP_DPHY_PRBS_CNTL, DP##n##_DP_DPHY_INTERNAL_CTRL, DP##n##_DP_LINK_FRAMING_CNTL,       \
	 SYMCLK##x##_CLOCK_ENABLE, PHY##x##SYMCLK_CLOCK_CNTL, DCIO_UNIPHY##n##_UNIPHY_MACRO_CNTL_RESERVED13}
static const InstRegs kInst[kNumDig] = {INST(0, A), INST(1, B), INST(2, C), INST(3, D), INST(4, E)};
#undef INST

bool connFrom(const vbios::Connector &k, Conn *out)
{
	if (!out || k.type != vbios::kDP || k.transmitter < 0 || k.transmitter >= static_cast<int>(kNumDig) || k.hpd >= 5 ||
	    k.line >= 5 || k.hpdId != k.hpd + 1u || (k.connectorId & 0xFF) == 0)
		return false;
	*out = Conn{k.path, static_cast<uint8_t>(k.transmitter), k.hpd, k.line, k.hpdId,
	            static_cast<uint8_t>(k.connectorId & 0xFF)};
	return true;
}

bool instRegs(unsigned dig, InstRegs *out)
{
	if (dig >= kNumDig || !out)
		return false;
	*out = kInst[dig];
	return true;
}

void trainRegs(const InstRegs &g, Reg out[kTrainRegs])
{
	const Reg t[kTrainRegs] = {g.tpsSel, g.linkCntl, g.internal, g.config, g.framing, g.scram, g.dphyCntl, g.prbs};
	for (unsigned i = 0; i < kTrainRegs; i++)
		out[i] = t[i];
}

bool rateOk(uint8_t rate) { return rate == kRbr || rate == kHbr || rate == kHbr2; }

bool parseSink(const uint8_t caps[16], const uint8_t ext[16], bool extOk, Sink *s)
{
	if (!caps || !s)
		return false;
	*s = Sink{};
	const bool useExt = extOk && ext && (caps[0x0e] & 0x80) && ext[0] >= caps[0];
	s->rev = useExt ? ext[0] : caps[0];
	uint8_t rate = useExt && ext[1] > caps[1] ? ext[1] : caps[1];
	if (rate > kHbr2)
		rate = kHbr2;   // HBR3 sinks are trained at HBR2 at most here
	s->maxRate = rateOk(rate) ? rate : 0;
	s->maxLanes = caps[2] & 0x1f;
	s->enhanced = (caps[2] & 0x80) != 0;
	s->tps3 = (caps[2] & 0x40) != 0;
	s->tps4 = ((useExt ? ext[3] : caps[3]) & 0x80) != 0;
	s->downspread = (caps[3] & 0x01) != 0;
	s->auxRdInterval = caps[0x0e];
	return caps[0] >= 0x10 && caps[0] <= 0x14 && s->maxRate &&
	       (s->maxLanes == 1 || s->maxLanes == 2 || s->maxLanes == 4);
}

bool pickLink(const Sink &s, uint32_t pclkKhz, Link *out)
{
	static const uint8_t kRates[] = {kRbr, kHbr, kHbr2};
	if (!out || !pclkKhz)
		return false;
	for (uint8_t rate : kRates) {
		if (rate > s.maxRate)
			break;
		for (uint8_t l = 1; l <= s.maxLanes; l = static_cast<uint8_t>(l * 2)) {
			const Link k{rate, l};
			if (linkKbps(k) >= static_cast<uint64_t>(pclkKhz) * 24u) {
				*out = k;
				return true;
			}
		}
	}
	return false;
}

Link maxLink(const Sink &s) { return Link{s.maxRate, s.maxLanes}; }

uint32_t crIntervalUs(const Sink &s)
{
	// get_cr_training_aux_rd_interval (no LTTPR): 100 us; a non-zero 0x00E: 400 us, or interval x 4 ms
	const uint32_t raw = s.auxRdInterval, v = raw & 0x7f;
	if (s.rev < 0x12 || !raw)
		return 100;
	return v ? v * 4000u : 400u;
}

uint32_t eqIntervalUs(const Sink &s)
{
	// get_eq_training_aux_rd_interval: 0 -> 400 us, 1..4 -> x 4 ms, 5 -> 32 ms, 6 -> 64 ms, other -> 400 us
	static const uint32_t kUs[7] = {400, 4000, 8000, 12000, 16000, 32000, 64000};
	const uint32_t v = s.rev >= 0x12 ? (s.auxRdInterval & 0x7f) : 0;
	return v < 7 ? kUs[v] : 400u;
}

void txCmd(uint32_t c[kCmdDw], const Conn &k, uint8_t action, Link l, uint8_t laneset)
{
	for (unsigned i = 0; i < kCmdDw; i++)
		c[i] = 0;
	c[0] = kTxHdr;
	const uint8_t b2 = action == kTxVsemph ? laneset : 0;   // digmode DP = 0, or dplaneset
	const uint8_t b10 = action == kTxEnable ? 0x00 : k.connobj;
	const uint8_t b11 = action == kTxVsemph ? 0xf6 : 0xf4;
	const bool off = action == kTxDisable;
	c[1] = k.dig | (static_cast<uint32_t>(action) << 8) | (static_cast<uint32_t>(b2) << 16) |
	       (static_cast<uint32_t>(off ? 0 : l.lanes) << 24);
	c[2] = off ? 0 : symclk10k(l.rate);
	c[3] = k.hpdsel | (static_cast<uint32_t>(b10) << 16) | (static_cast<uint32_t>(b11) << 24);
}

bool txAllowed(const uint32_t c[kCmdDw], const Conn &k, const char **why)
{
	const char *w = nullptr;
	const uint32_t phy = c[1] & 0xff, act = (c[1] >> 8) & 0xff, b2 = (c[1] >> 16) & 0xff, lanes = c[1] >> 24;
	const uint32_t hs = c[3] & 0xff, fe = (c[3] >> 8) & 0xff, b10 = (c[3] >> 16) & 0xff, b11 = c[3] >> 24;
	const bool symOk = c[2] == symclk10k(kRbr) || c[2] == symclk10k(kHbr) || c[2] == symclk10k(kHbr2);
	const bool lanesOk = lanes == 1 || lanes == 2 || lanes == 4;
	if (c[0] != kTxHdr)
		w = "not DIG1_TRANSMITTER_CONTROL (128/1, 60 bytes)";
	else if (phy != k.dig || phy >= kNumDig)
		w = "phy not this connector's";
	else if (hs != k.hpdsel || !hs)
		w = "hpdsel not this connector's";
	else if (fe != 0)
		w = "digfe_sel not 0";
	else if (act == kTxEnable) {
		if (b2 != 0)
			w = "ENABLE digmode not DP";
		else if (!lanesOk)
			w = "ENABLE lanes";
		else if (!symOk)
			w = "ENABLE symclk not RBR / HBR / HBR2";
		else if (b10 != 0x00 || b11 != 0xf4)
			w = "ENABLE bytes 10 / 11";
	} else if (act == kTxVsemph) {
		if ((b2 & ~0x1bu) || (b2 & 3) + ((b2 >> 3) & 3) > 3)
			w = "SET_VOLTAGE_AND_PREEMPASIS dplaneset (vs + pe <= 3)";
		else if (!lanesOk)
			w = "SET_VOLTAGE_AND_PREEMPASIS lanes";
		else if (!symOk)
			w = "SET_VOLTAGE_AND_PREEMPASIS symclk";
		else if (b10 != k.connobj || b11 != 0xf6)
			w = "SET_VOLTAGE_AND_PREEMPASIS bytes 10 / 11";
	} else if (act == kTxDisable) {
		if (b2 || lanes || c[2])
			w = "DISABLE with lanes / symclk";
		else if (b10 != k.connobj || b11 != 0xf4)
			w = "DISABLE bytes 10 / 11";
	} else
		w = "action not ENABLE / SET_VOLTAGE_AND_PREEMPASIS / DISABLE";
	for (unsigned i = 4; i < kCmdDw && !w; i++)
		if (c[i])
			w = "payload tail not zero";
	if (why)
		*why = w;
	return !w;
}

void waitCmd(uint32_t c[kCmdDw], uint32_t dw, uint32_t mask, uint32_t timeoutUs)
{
	for (unsigned i = 0; i < kCmdDw; i++)
		c[i] = 0;
	c[0] = kWaitHdr;
	c[1] = dw;
	c[2] = mask;
	c[3] = mask;
	c[4] = timeoutUs;
}

bool waitAllowed(const uint32_t c[kCmdDw], uint32_t res13Dw, const char **why)
{
	const char *w = nullptr;
	if (c[0] != kWaitHdr)
		w = "not REG_REG_WAIT (type 4, 16 bytes)";
	else if (!res13Dw || c[1] != res13Dw)
		w = "address not this connector's UNIPHY RESERVED13";
	else if (c[2] != kSramInitDone && c[2] != kSramExtLdDone)
		w = "mask not bit 28 / bit 29";
	else if (c[3] != c[2])
		w = "condition not the mask";
	else if (!c[4] || c[4] > kWaitMaxUs)
		w = "timeout not 1..20000 us";
	for (unsigned i = 5; i < kCmdDw && !w; i++)
		if (c[i])
			w = "payload tail not zero";
	if (why)
		*why = w;
	return !w;
}

bool dpcdWriteAllowed(uint32_t a, unsigned n)
{
	if (!n || n > 5)
		return false;
	if (a == 0x600)
		return n == 1;
	return a >= 0x100 && a + n <= 0x109;
}

bool mmioAllowed(const Regs &r, const InstRegs &g, uint32_t dw)
{
	if (!dw || (dw >= kMmvmSemLo && dw <= kMmvmSemHi))
		return false;
	Reg t[kTrainRegs];
	trainRegs(g, t);
	for (Reg x : t)
		if (r.dw[x] == dw && (kRegs[x].flags & kL))
			return true;
	return false;
}

const char *rcName(int rc)
{
	switch (rc) {
	case kOk: return "ok";
	case kErrAux: return "aux";
	case kErrDmub: return "dmub";
	case kErrDmubDead: return "dmub-dead";
	case kErrCr: return "clock-recovery";
	case kErrEq: return "equalisation";
	case kErrCrLost: return "clock-lost-in-eq";
	case kErrLinkLost: return "link-lost-after";
	case kErrArg: return "arg";
	case kErrRefused: return "refused";
	default: return "?";
	}
}

const char *skipReason(bool nodcn, bool nodplink, bool dmubUp, bool haveSink)
{
	if (nodcn)
		return "disabled:-rdna3-nodcn";
	if (nodplink)
		return "disabled:-rdna3-nodplink";
	if (!dmubUp)
		return "skipped:dmub-not-up";
	if (!haveSink)
		return "skipped:no-dp-sink";
	return nullptr;
}

namespace {
struct Ctx {
	const Io &io;
	const Regs &r;
	const Conn &k;
	const InstRegs &g;
	const Opts &o;
	State &st;
	Report &rep;
	bool refused = false;
	bool enableTried = false;

	uint32_t rd(Reg x) { return io.rd(io.ctx, r.dw[x]); }
	bool wr(Reg x, uint32_t v)
	{
		if (!mmioAllowed(r, g, r.dw[x])) {
			refuse("mmio write off the allow-list");
			return false;
		}
		io.wr(io.ctx, r.dw[x], v);
		st.mmioWr++;
		rep.mmioWr++;
		return true;
	}
	void delay(uint32_t us) { io.delayUs(io.ctx, us); }
	void refuse(const char *why)
	{
		refused = true;
		st.refused++;
		rep.refused++;
		if (!rep.why)
			rep.why = why;
	}
	// one DMUB command, after its allow-list check
	int dmub(const uint32_t c[kCmdDw], uint32_t *usOut = nullptr)
	{
		if (st.dmubDead)
			return kErrDmubDead;
		const char *why = nullptr;
		const bool ok = c[0] == kWaitHdr ? waitAllowed(c, r.dw[g.res13], &why) : txAllowed(c, k, &why);
		if (!ok) {
			refuse(why);
			return kErrRefused;
		}
		uint32_t us = 0;
		const int d = io.dmub(io.ctx, c, &us);
		st.dmubSent++;
		rep.dmubSent++;
		if (us > st.dmubMaxUs)
			st.dmubMaxUs = us;
		if (us > rep.dmubMaxUs)
			rep.dmubMaxUs = us;
		if (usOut)
			*usOut = us;
		if (d == kDmubDead) {
			st.dmubDead = true;
			return kErrDmubDead;
		}
		return d == kDmubOk ? kOk : kErrDmub;
	}
	int dpRd(uint32_t a, uint8_t *b, unsigned n)
	{
		st.dpcdRd++;
		rep.dpcdRd++;
		return io.auxRd(io.ctx, a, b, n) ? kErrAux : kOk;
	}
	int dpWr(uint32_t a, const uint8_t *b, unsigned n)
	{
		if (!dpcdWriteAllowed(a, n)) {
			refuse("dpcd write off the allow-list");
			return kErrRefused;
		}
		st.dpcdWr++;
		rep.dpcdWr++;
		return io.auxWr(io.ctx, a, b, n) ? kErrAux : kOk;
	}
	int dpWr1(uint32_t a, uint8_t v) { return dpWr(a, &v, 1); }
};

uint8_t laneSet(uint8_t vs, uint8_t pe)   // DPCD TRAINING_LANEx_SET: VS, MAX_SWING_REACHED, PE, MAX_PE_REACHED
{
	return static_cast<uint8_t>(vs | (vs == 3 ? 4 : 0) | (pe << 3) | (pe == 3 ? 0x20 : 0));
}
bool laneBits(const uint8_t *st, uint8_t lanes, uint8_t bits)   // st = 0x202 / 0x203 (two lanes per byte)
{
	for (uint8_t i = 0; i < lanes; i++)
		if (((st[i / 2] >> (4 * (i & 1))) & bits) != bits)
			return false;
	return true;
}
void adjust(const uint8_t st[6], uint8_t lanes, uint8_t *vs, uint8_t *pe)   // the highest any lane asks for (0x206/7)
{
	uint8_t v = 0, p = 0;
	for (uint8_t i = 0; i < lanes; i++) {
		const uint8_t a = static_cast<uint8_t>(st[4 + i / 2] >> (4 * (i & 1)));
		if ((a & 3) > v)
			v = a & 3;
		if (((a >> 2) & 3) > p)
			p = (a >> 2) & 3;
	}
	if (v + p > 3)
		p = static_cast<uint8_t>(3 - v);
	*vs = v;
	*pe = p;
}

// The DP block side of a training pattern (dcn10_link_encoder_set_dp_phy_pattern_training_pattern, trace order).
bool phyPattern(Ctx &x, uint32_t sel)
{
	return x.wr(x.g.tpsSel, sel) && x.wr(x.g.linkCntl, 0) && x.wr(x.g.dphyCntl, 0) && x.wr(x.g.prbs, kTrainPrbs);
}

// dcn10_link_encoder_dp_set_lane_settings: one SET_VOLTAGE_AND_PREEMPASIS per lane (the payload has no lane field).
int drive(Ctx &x, Link l, uint8_t vs, uint8_t pe)
{
	uint32_t c[kCmdDw];
	txCmd(c, x.k, kTxVsemph, l, static_cast<uint8_t>(vs | (pe << 3)));
	for (uint8_t i = 0; i < l.lanes; i++)
		if (int rc = x.dmub(c))
			return rc;
	return kOk;
}

void probe(Ctx &x, Probe *p)
{
	static const uint32_t kMask[2] = {kSramInitDone, kSramExtLdDone};
	for (unsigned i = 0; i < 2; i++) {
		uint32_t c[kCmdDw], us = 0;
		waitCmd(c, x.r.dw[x.g.res13], kMask[i], x.o.probeTimeoutUs);
		if (x.dmub(c, &us) != kOk)
			return;
		p->sent[i] = true;
		p->us[i] = us;
		p->set[i] = us < x.o.probeSetBelowUs;
	}
}

int trainOnce(Ctx &x, const Sink &s, Link l)
{
	Report &r = x.rep;
	int rc;
	uint8_t buf[5];
	if ((rc = x.dpWr1(0x600, 1)))   // dpcd_write_rx_power_ctrl(true)
		return rc;
	if ((rc = x.dpWr1(0x102, 0)) || (rc = x.dpWr1(0x108, 1)) ||   // pattern off, 8b/10b
	    (rc = x.dpWr1(0x107, s.downspread ? 0x10 : 0x00)) ||
	    (rc = x.dpWr1(0x101, static_cast<uint8_t>(l.lanes | (s.enhanced ? 0x80 : 0)))) || (rc = x.dpWr1(0x100, l.rate)))
		return rc;
	// clock recovery: TPS1, scrambling disabled
	uint8_t vs = 0, pe = 0, lastVs = 0xff;
	unsigned same = 0;
	if (!phyPattern(x, 0))
		return kErrRefused;
	for (unsigned loop = 0;; loop++) {
		r.crLoops = static_cast<uint8_t>(loop + 1 > 255 ? 255 : loop + 1);
		if ((rc = drive(x, l, vs, pe)))
			return rc;
		for (uint8_t i = 0; i < l.lanes; i++)
			buf[1 + i] = laneSet(vs, pe);
		if (loop == 0) {
			buf[0] = 0x21;
			rc = x.dpWr(0x102, buf, 1u + l.lanes);
		} else {
			rc = x.dpWr(0x103, buf + 1, l.lanes);
		}
		if (rc)
			return rc;
		x.delay(r.crUs);
		uint8_t st[6];
		if ((rc = x.dpRd(0x202, st, 6)))
			return rc;
		for (int i = 0; i < 6; i++)
			r.status[i] = st[i];
		if (laneBits(st, l.lanes, 0x1))
			break;
		if (loop + 1 >= x.o.crMaxLoops)
			return kErrCr;
		uint8_t nv, np;
		adjust(st, l.lanes, &nv, &np);
		same = nv == lastVs ? same + 1 : 0;
		lastVs = nv;
		if (same >= x.o.crSameVsMax)
			return kErrCr;
		vs = nv;
		pe = np;
	}
	// channel equalisation: TPS4 / TPS3 / TPS2 by the sink's caps
	const uint32_t sel = s.tps4 ? 3 : s.tps3 ? 2 : 1;
	r.pattern = s.tps4 ? 0x07 : s.tps3 ? 0x23 : 0x22;
	if (!phyPattern(x, sel))
		return kErrRefused;
	for (unsigned loop = 0;; loop++) {
		r.eqLoops = static_cast<uint8_t>(loop + 1);
		if ((rc = drive(x, l, vs, pe)))
			return rc;
		for (uint8_t i = 0; i < l.lanes; i++)
			buf[1 + i] = laneSet(vs, pe);
		if (loop == 0) {
			buf[0] = r.pattern;
			rc = x.dpWr(0x102, buf, 1u + l.lanes);
		} else {
			rc = x.dpWr(0x103, buf + 1, l.lanes);
		}
		if (rc)
			return rc;
		x.delay(r.eqUs);
		uint8_t st[6];
		if ((rc = x.dpRd(0x202, st, 6)))
			return rc;
		for (int i = 0; i < 6; i++)
			r.status[i] = st[i];
		if (!laneBits(st, l.lanes, 0x1))
			return kErrCrLost;
		if (laneBits(st, l.lanes, 0x7) && (st[2] & 1))
			break;
		if (loop + 1 >= x.o.eqMaxLoops)
			return kErrEq;
		adjust(st, l.lanes, &vs, &pe);
	}
	r.vs = vs;
	r.pe = pe;
	// pattern off, then the DP block to video idle (dp_set_hw_training_pattern(VIDEO_IDLE) + dcn10 passthrough)
	if ((rc = x.dpWr1(0x102, 0)))
		return rc;
	if (!x.wr(x.g.internal, 0) || !x.wr(x.g.framing, kFramingIdle | (s.enhanced ? kFramingEnhanced : 0)) ||
	    !x.wr(x.g.scram, kScram) || !x.wr(x.g.linkCntl, kLinkTrained) || !x.wr(x.g.dphyCntl, 0) ||
	    !x.wr(x.g.prbs, kTrainPrbs))
		return kErrRefused;
	x.delay(x.o.postDelayUs);
	uint8_t a[6];
	if ((rc = x.dpRd(0x200, a, 6)))
		return rc;
	for (int i = 0; i < 6; i++)
		r.after[i] = a[i];
	if (!laneBits(a + 2, l.lanes, 0x7) || !(a[4] & 1))
		return kErrLinkLost;
	return kOk;
}

// dp_disable_link_phy + link_encoder_disable, then the remaining training registers back to D0, then the checks.
int teardown(Ctx &x, const uint32_t d0[kTrainRegs])
{
	Report &r = x.rep;
	int rc = x.dpWr1(0x600, 2);
	// dcn10_link_encoder_disable_output skips a transmitter that was never enabled; here: one we never sent ENABLE to
	if (x.enableTried && !x.st.dmubDead) {
		uint32_t c[kCmdDw];
		txCmd(c, x.k, kTxDisable, Link{0, 0}, 0);
		const int d = x.dmub(c);
		r.disableSent = d == kOk;
		if (d && !rc)
			rc = d;
	}
	Reg t[kTrainRegs];
	trainRegs(x.g, t);
	for (unsigned i = 0; i < kTrainRegs; i++)
		if (!x.wr(t[i], d0[i]) && !rc)
			rc = kErrRefused;
	r.postBeEn = x.rd(x.g.beEn);
	r.postLink = x.rd(x.g.linkCntl);
	r.postSymclk = x.rd(x.g.symclkEn);
	r.postPhysymclk = x.rd(x.g.physymclk);
	for (unsigned i = 0; i < kTrainRegs; i++) {
		r.postTrain[i] = x.rd(t[i]);
		if (r.postTrain[i] != d0[i])
			r.postBad |= kBadRestore;
	}
	if (r.postBeEn & kDigEnable)
		r.postBad |= kBadBeEnable;
	if (r.postLink & kLinkTrained)
		r.postBad |= kBadTrainingComplete;
	if (r.postSymclk & kSymclkEnable)
		r.postBad |= kBadSymclk;
	if (r.postPhysymclk)
		r.postBad |= kBadPhysymclk;
	uint8_t p = 0xff;
	if (x.dpRd(0x600, &p, 1) != kOk)
		r.postBad |= kBadPowerRead;
	r.power = p;
	if ((p & 7) != 2)
		r.postBad |= kBadPower;
	return rc;
}
}  // namespace

int verifyLink(const Io &io, const Regs &r, const Conn &k, const Sink &s, Link l, const Opts &o,
               const uint32_t d0[kTrainRegs], State *st, Report *rep)
{
	Report dummy{};
	State stDummy{};
	Report &rp = rep ? *rep : dummy;
	State &sx = st ? *st : stDummy;
	rp = Report{};
	rp.link = l;
	InstRegs g{};
	if (!io.valid() || !r.ok || !d0 || !instRegs(k.dig, &g) || !rateOk(l.rate) || l.rate > s.maxRate ||
	    l.lanes > s.maxLanes || !(l.lanes == 1 || l.lanes == 2 || l.lanes == 4) || !k.hpdsel || !r.dw[g.res13]) {
		rp.why = "arguments";
		return rp.rc = kErrArg;
	}
	if (sx.dmubDead) {
		rp.why = "dmub dead before the run";
		return rp.rc = kErrDmubDead;
	}
	Ctx x{io, r, k, g, o, sx, rp};
	rp.crUs = crIntervalUs(s);
	rp.eqUs = eqIntervalUs(s);
	// dp_verify_link_cap starts from D3; enc1_configure_encoder (DP_UDI_LANES, scrambler) before the PHY
	int rc = x.dpWr1(0x600, 2);
	if (!rc && (!x.wr(g.config, l.lanes - 1u) || !x.wr(g.scram, kScram)))
		rc = kErrRefused;
	if (!rc && o.probe) {
		rp.probed = true;
		probe(x, &rp.pre);
	}
	if (!rc && !x.refused && !sx.dmubDead) {
		uint32_t c[kCmdDw];
		txCmd(c, k, kTxEnable, l, 0);
		x.enableTried = true;
		rc = x.dmub(c);
		rp.onBeCntl = x.rd(g.beCntl);
		rp.onBeEn = x.rd(g.beEn);
		rp.onSymclk = x.rd(g.symclkEn);
		rp.onPhysymclk = x.rd(g.physymclk);
		if (!rc && o.probe)
			probe(x, &rp.post);
		if (!rc && sx.dmubDead)
			rc = kErrDmubDead;
		if (!rc && x.refused)
			rc = kErrRefused;
		if (!rc)
			rc = trainOnce(x, s, l);
	} else if (!rc) {
		rc = x.refused ? kErrRefused : kErrDmubDead;
	}
	if (!rc && o.keepLive) {   // task 026 Stage E: the link stays up for the stream; linkOff() tears it down later
		rp.kept = true;
		return rp.rc = kOk;
	}
	const int off = teardown(x, d0);
	rp.rc = rc ? rc : off;
	if (!rp.why && rp.rc)
		rp.why = rcName(rp.rc);
	return rp.rc;
}

int linkOff(const Io &io, const Regs &r, const Conn &k, const uint32_t d0[kTrainRegs], State *st, Report *rep)
{
	Report dummy{};
	State stDummy{};
	Report &rp = rep ? *rep : dummy;
	State &sx = st ? *st : stDummy;
	rp = Report{};
	InstRegs g{};
	if (!io.valid() || !r.ok || !d0 || !instRegs(k.dig, &g)) {
		rp.why = "arguments";
		return rp.rc = kErrArg;
	}
	const Opts o{};
	Ctx x{io, r, k, g, o, sx, rp};
	x.enableTried = true;   // the link was enabled (verifyLink keepLive)
	rp.rc = teardown(x, d0);
	if (!rp.why && rp.rc)
		rp.why = rcName(rp.rc);
	return rp.rc;
}

}  // namespace dplink
}  // namespace rdna3
