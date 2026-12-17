// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 026 Stage E: DCN 3.2 pipe 0 live scanout. See amd/dcn32_scanout.hpp.
#include "amd/dcn32_scanout.hpp"

namespace rdna3 {
namespace scanout {

using namespace dcn32;

static_assert(kSurfBytes == 8294400u, "1920 x 1080 x 4");

// ---- mode ---------------------------------------------------------------------------------------------------------
const char *sourceName(uint8_t s)
{
	switch (s) {
	case kSrcVic: return "cta-vic";
	case kSrcDtd: return "edid-dtd";
	default: return "none";
	}
}

namespace {
struct VicDef {
	uint8_t vic;
	Mode m;
};
// CTA-861-G table 1 (progressive, 1:1 pixel repetition): the 1920x1080 VICs, preferred in this order.
const VicDef kVics[] = {
	{16, {148500, 2200, 1920, 88, 44, 1125, 1080, 4, 5, false, false, 16, kSrcVic}},
	{31, {148500, 2640, 1920, 528, 44, 1125, 1080, 4, 5, false, false, 31, kSrcVic}},
};
}  // namespace

bool vicMode(uint8_t vic, Mode *m)
{
	for (const VicDef &v : kVics)
		if (v.vic == vic) {
			if (m)
				*m = v.m;
			return true;
		}
	return false;
}

bool modeSane(const Mode &m)
{
	return m.pclkKhz >= 25000 && m.pclkKhz <= 600000 && m.hActive && m.vActive && m.hSync && m.vSync &&
	       static_cast<uint32_t>(m.hActive) + m.hFront + m.hSync < m.hTotal &&
	       static_cast<uint32_t>(m.vActive) + m.vFront + m.vSync < m.vTotal && m.hTotal <= 0x7fff && m.vTotal <= 0x7fff;
}

bool dtdMode(const uint8_t d[18], Mode *m)
{
	const uint32_t pclk = static_cast<uint32_t>(d[0] | (d[1] << 8)) * 10u;
	if (!pclk)
		return false;
	Mode x{};
	x.pclkKhz = pclk;
	const uint32_t ha = d[2] | ((d[4] & 0xf0u) << 4), hb = d[3] | ((d[4] & 0x0fu) << 8);
	const uint32_t va = d[5] | ((d[7] & 0xf0u) << 4), vb = d[6] | ((d[7] & 0x0fu) << 8);
	const uint32_t hf = d[8] | ((d[11] & 0xc0u) << 2), hs = d[9] | ((d[11] & 0x30u) << 4);
	const uint32_t vf = (d[10] >> 4) | ((d[11] & 0x0cu) << 2), vs = (d[10] & 0x0fu) | ((d[11] & 0x03u) << 4);
	if (d[17] & 0x80)
		return false;   // interlaced
	x.hActive = static_cast<uint16_t>(ha);
	x.hTotal = static_cast<uint16_t>(ha + hb);
	x.hFront = static_cast<uint16_t>(hf);
	x.hSync = static_cast<uint16_t>(hs);
	x.vActive = static_cast<uint16_t>(va);
	x.vTotal = static_cast<uint16_t>(va + vb);
	x.vFront = static_cast<uint16_t>(vf);
	x.vSync = static_cast<uint16_t>(vs);
	const bool digitalSep = (d[17] & 0x18) == 0x18;
	x.vNeg = digitalSep ? !(d[17] & 0x04) : false;
	x.hNeg = digitalSep ? !(d[17] & 0x02) : false;
	x.vic = 0;
	x.source = kSrcDtd;
	if (!modeSane(x))
		return false;
	if (m)
		*m = x;
	return true;
}

namespace {
bool edidBlockOk(const uint8_t *b)
{
	uint8_t s = 0;
	for (unsigned i = 0; i < 128; i++)
		s = static_cast<uint8_t>(s + b[i]);
	return s == 0;
}
bool fits(const Mode &m) { return m.hActive == kSurfW && m.vActive == kSurfH; }
}  // namespace

bool pickMode(const uint8_t *edid, unsigned len, Mode *m, const char **why)
{
	static const uint8_t kHdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
	const char *w = "no EDID";
	if (why)
		*why = nullptr;
	if (!edid || len < 128) {
		if (why)
			*why = w;
		return false;
	}
	for (unsigned i = 0; i < 8; i++)
		if (edid[i] != kHdr[i]) {
			if (why)
				*why = "EDID header";
			return false;
		}
	if (!edidBlockOk(edid)) {
		if (why)
			*why = "EDID base block checksum";
		return false;
	}
	const unsigned blocks = len / 128;
	const unsigned ext = edid[0x7e] < blocks ? edid[0x7e] : blocks - 1;
	// 1. a CTA short video descriptor of a 1920x1080 VIC, in kVics preference order
	bool seen[256] = {};
	for (unsigned e = 1; e <= ext; e++) {
		const uint8_t *b = edid + 128 * e;
		if (b[0] != 0x02 || !edidBlockOk(b))
			continue;
		const unsigned dtdOff = b[2] >= 4 && b[2] <= 127 ? b[2] : 4;
		for (unsigned p = 4; p < dtdOff;) {
			const unsigned tag = b[p] >> 5, n = b[p] & 31u;
			if (p + 1 + n > dtdOff)
				break;
			if (tag == 2)
				for (unsigned i = 0; i < n; i++) {
					uint8_t v = b[p + 1 + i];
					if (v >= 129 && v <= 192)
						v &= 0x7f;   // native flag
					seen[v] = true;
				}
			p += 1 + n;
		}
	}
	for (const VicDef &v : kVics)
		if (seen[v.vic] && fits(v.m)) {
			if (m)
				*m = v.m;
			return true;
		}
	// 2. a detailed timing of the slice's size: base block first, then the CTA blocks
	for (unsigned i = 0; i < 4; i++) {
		Mode x;
		if (dtdMode(edid + 0x36 + 18 * i, &x) && fits(x)) {
			if (m)
				*m = x;
			return true;
		}
	}
	for (unsigned e = 1; e <= ext; e++) {
		const uint8_t *b = edid + 128 * e;
		if (b[0] != 0x02 || !edidBlockOk(b) || b[2] < 4 || b[2] > 127)
			continue;
		for (unsigned p = b[2]; p + 18 <= 127; p += 18) {
			Mode x;
			if (dtdMode(b + p, &x) && fits(x)) {
				if (m)
					*m = x;
				return true;
			}
		}
	}
	if (why)
		*why = "the sink offers no 1920x1080 progressive mode (CTA VIC 16 / 31 or a detailed timing)";
	return false;
}

unsigned listDtds(const uint8_t *edid, unsigned len, Mode *out, unsigned max)
{
	if (!edid || len < 128 || !edidBlockOk(edid))
		return 0;
	unsigned n = 0;
	auto add = [&](const uint8_t *d) {
		Mode x;
		if (!dtdMode(d, &x))
			return;
		if (out && n < max)
			out[n] = x;
		n++;
	};
	for (unsigned i = 0; i < 4; i++)
		add(edid + 0x36 + 18 * i);
	const unsigned blocks = len / 128;
	const unsigned ext = edid[0x7e] < blocks ? edid[0x7e] : blocks - 1;
	for (unsigned e = 1; e <= ext; e++) {
		const uint8_t *b = edid + 128 * e;
		if (b[0] != 0x02 || !edidBlockOk(b) || b[2] < 4 || b[2] > 127)
			continue;
		for (unsigned p = b[2]; p + 18 <= 127; p += 18)
			add(b + p);
	}
	return n;
}

const char *wantName(uint8_t w)
{
	switch (w) {
	case kWantDefault: return "default";
	case kWantNative: return "native";
	case kWantQhd60: return "qhd60";
	default: return "?";
	}
}

namespace {
// the rules a two-pixels-per-clock mode must meet (pickWant native / qhd60)
const char *twoPpcReason(const Mode &m, const dplink::Sink &s)
{
	dplink::Link l;
	if (!evenH(m))
		return "odd horizontal timing (two pixels per clock needs even H)";
	if (surfBytes(m) > kSliceBytes || m.hActive > 0x3fff || m.vActive > 0x3fff)
		return "the surface does not fit the 48 MiB slice";
	if (!pickScanLink(s, m.pclkKhz, &l))
		return "the stream does not fit the sink's link";
	return nullptr;
}
}  // namespace

bool pickWant(uint8_t want, const uint8_t *edid, unsigned len, const dplink::Sink &s, Mode *m, const char **why)
{
	if (why)
		*why = nullptr;
	if (want == kWantDefault)
		return pickMode(edid, len, m, why);
	if (want != kWantNative && want != kWantQhd60) {
		if (why)
			*why = "unknown rdna3-mode";
		return false;
	}
	Mode all[16];
	const unsigned n = listDtds(edid, len, all, 16);
	const Mode *best = nullptr;
	const char *lastWhy = n ? nullptr : "the EDID has no detailed timing";
	for (unsigned i = 0; i < n && i < 16; i++) {
		const Mode &x = all[i];
		if (want == kWantQhd60) {
			const uint32_t r = refreshMhz(x);
			if (x.hActive != 2560 || x.vActive != 1440 || r < 59000 || r > 61000)
				continue;
		}
		if (const char *w = twoPpcReason(x, s)) {
			lastWhy = w;
			continue;
		}
		if (!best || refreshMhz(x) > refreshMhz(*best) ||
		    (refreshMhz(x) == refreshMhz(*best) && surfBytes(x) > surfBytes(*best)))
			best = &x;
	}
	if (!best) {
		if (why)
			*why = lastWhy ? lastWhy : (want == kWantQhd60 ? "the sink offers no 2560x1440 @ 60 Hz detailed timing"
			                                               : "no usable detailed timing");
		return false;
	}
	if (m) {
		*m = *best;
		m->ppc = 2;
	}
	return true;
}

// ---- DLG / TTU ------------------------------------------------------------------------------------------------------
uint32_t dchubRefKhz(uint32_t v)
{
	const uint32_t div = v & 0xfu;
	return (v & 0x1000u) && div ? 100000u / div : 0;
}

bool computeDlg(const Mode &m, uint32_t refKhz, Dlg *d)
{
	if (!d || !modeSane(m) || !refKhz)
		return false;
	const uint64_t pclk = m.pclkKhz, ref = refKhz;
	const uint32_t vblank = m.vTotal - m.vActive;
	const uint32_t vBlankStart = m.vTotal - m.vFront, vBlankEnd = vBlankStart - m.vActive;
	const uint32_t hBlankEnd = m.hTotal - m.hFront - m.hActive;
	Dlg x{};
	x.vstartup = vblank - 1u;
	x.vupdateOffset = m.hTotal / 4u;
	const uint32_t fp2 = x.vstartup > vBlankEnd + 1u ? x.vstartup - vBlankEnd - 1u : 0u;   // optc1_program_timing
	x.vtg = (vBlankStart << 16) | fp2;                                                     // VCOUNT_INIT = blank start
	const uint32_t hEnd = static_cast<uint32_t>(hBlankEnd * ref / pclk);                    // refcyc_h_blank_end
	x.blankOffset0 = (vBlankEnd << 16) | hEnd;
	x.blankOffset1 = (2u * m.vTotal - m.vFront - m.vActive - x.vstartup) * 4u;              // min_dst_y_next_start
	x.dstDimensions = static_cast<uint32_t>(256u * m.hTotal * ref / pclk);                 // refcyc_per_htotal
	x.refFreqToPix = static_cast<uint32_t>((ref << 19) / pclk);
	x.perLineDelivery = static_cast<uint32_t>(m.hActive * ref / pclk);                     // luma only
	x.ttuQosWm = static_cast<uint32_t>(4u * m.hTotal * ref / pclk) << 16;                  // QoS level high
	x.surf0Ttu0 = 0x08000000u | static_cast<uint32_t>((ref << 16) / pclk);                  // task 027 closed form
	if (hEnd > 0x1fff || vBlankEnd > 0x7fff || x.blankOffset1 > 0x3ffff || x.dstDimensions > 0x1fffff ||
	    x.refFreqToPix > 0x1fffff || x.perLineDelivery > 0x1fff || (x.ttuQosWm >> 16) > 0x3fff || x.vstartup > 0x3ff ||
	    fp2 > 0x7fff || (x.surf0Ttu0 & 0xffffffu) > 0x7fffffu)
		return false;
	*d = x;
	return true;
}

// [0] The DML policy of Linux amdgpu for CEA 1080p60 at a 50 MHz DCHUB refclk: pipe-0 DP fields from the capture
// phx_p0_plan_1080p60.inc; the fields that file does not carry (VBLANK_PARAMETERS_1..4, NOM_PARAMETERS_0..7,
// PREFETCH_SETTINGS_C) from phx_s2_plan_1080p60.inc (pipe 1, the same timing). Vermilion, MIT.
// [1], [2] task 027 (answer 027 Q3): the G93SC's 2560x1440 @ 119.998 / 59.951 Hz detailed timings. No Linux capture
// exists: the shape of Linux's one-display 1080p144 plan (Vermilion hubp_dlg.sh `full`: VRATIO_PRE 1.0,
// DST_Y_PREFETCH 10.25 lines, VBLANK_PARAMETERS_0 0x201, NOM_PARAMETERS_4 0x80, PTE / meta fields 0 with the system
// aperture, min_ttu_vblank 39.1 us = no DRAM clock change in vblank, UCLK pinned) and the DML32 formulas for
// VUPDATE_WIDTH / VREADY_OFFSET / DST_AFTER_SCALER at the clocks the mode runs with (dmlVupdateWidth & co.:
// DPPCLK = DISPCLK = 521.21 MHz after the DAL raise for 120 Hz, the DPM0 268.75 MHz for 60 Hz); the pre-delivery
// fields equal the nominal ones (VRATIO_PRE <= 1: get_refcyc_per_delivery's pixel-clock branch). tools/test_dcn
// recomputes every one of them.
const Policy kPolicies[kNumPolicies] = {
	{148500, 2200, 1125, 50000, 0x6a, 0x95, 0x33, 0x13f, 0x2f092492, 0x00080000, {0x201, 0x1a4, 0, 0x1a4, 0},
	 {0x200, 0xd249, 0, 0, 0x20, 0xd24, 0, 0}, 0xe0005c6c, 0x2a88, 3, 1, 0, "cea-1080p60@50MHz"},
	{497750, 2720, 1525, 50000, 207, 288, 0x14, 0x101, 0x29080000, 0x00080000, {0x201, 0, 0, 0, 0},
	 {0x200, 0, 0, 0, 0x80, 0, 0, 0}, 0xe0005400, 0x19b7, 9, 2, 521212, "dtd-1440p120@50MHz"},
	{241500, 2720, 1481, 50000, 206, 288, 0x28, 0x212, 0x29080000, 0x00080000, {0x201, 0, 0, 0, 0},
	 {0x200, 0, 0, 0, 0x80, 0, 0, 0}, 0xe0005400, 0x3500, 9, 2, 268750, "dtd-1440p60@50MHz"},
};

namespace {
uint64_t cdiv(uint64_t a, uint64_t b) { return b ? (a + b - 1) / b : 0; }
}  // namespace

uint32_t dmlDeepSleepKhz(uint32_t pclkKhz)
{
	uint32_t d = pclkKhz * 46u / 640u;   // 1.15 (__DML_MIN_DCFCLK_FACTOR__) x 4 B / 64 B
	if (pclkKhz / 16u > d)
		d = pclkKhz / 16u;
	return d > 8000u ? d : 8000u;
}
uint32_t dmlVupdateWidth(uint32_t p, uint32_t dpp, uint32_t ds)
{
	return static_cast<uint32_t>(cdiv(static_cast<uint64_t>(p) * (14ull * dpp + 12ull * ds),
	                                  static_cast<uint64_t>(ds) * dpp));
}
uint32_t dmlVready(uint32_t p, uint32_t dpp, uint32_t ds)
{
	const uint64_t a = cdiv(150ull * p, dpp);
	const uint64_t b = cdiv(static_cast<uint64_t>(p) * (20ull * dpp + 10ull * ds), static_cast<uint64_t>(ds) * dpp);
	return static_cast<uint32_t>(a > b ? a : b);
}
uint32_t dmlXAfterScalerPx(uint32_t p, uint32_t dpp, uint32_t disp)
{
	return static_cast<uint32_t>(cdiv(91ull * p * disp + 125ull * p * dpp, static_cast<uint64_t>(dpp) * disp));
}
uint32_t dmlRefcycAfterScaler(uint32_t p, uint32_t dpp, uint32_t disp, uint32_t ref)
{
	return p ? static_cast<uint32_t>(static_cast<uint64_t>(dmlXAfterScalerPx(p, dpp, disp)) * ref / p) : 0;
}

const Policy *findPolicy(const Mode &m, uint32_t refKhz)
{
	for (const Policy &p : kPolicies)
		if (p.pclkKhz == m.pclkKhz && p.hTotal == m.hTotal && p.vTotal == m.vTotal && p.refKhz == refKhz)
			return &p;
	return nullptr;
}

// ---- watermarks ----------------------------------------------------------------------------------------------------
const uint8_t kWmOrder[kWmSets] = {1, 2, 3, 0};   // B, C, D, then A (wm144.sh)
const WmSet kWmValues[kWmSets] = {
	{0x281, 0x349, 0x18f, 0xac8, 0x96b, 0x50a1, 0x763, 0x3b, 0},   // A
	{0x1c8, 0x290, 0x12c, 0xa73, 0x916, 0x4fe8, 0x6aa, 0x26, 0},   // B
	{0x281, 0x349, 0x18f, 0xac8, 0x96b, 0xc45, 0xc45, 0x3b, 0},    // C (dummy p-state set)
	{0x281, 0x349, 0x18f, 0xac8, 0x96b, 0x50a1, 0x763, 0x3b, 0},   // D
};

const char *ttuReason(uint32_t globalTtu, uint32_t vstartup, uint32_t htotal, uint32_t pclkKhz, uint32_t refKhz)
{
	const uint64_t minTtu = globalTtu & kMinTtuVblankMask;   // refclk cycles, as the watermarks
	for (unsigned s = 0; s < kWmSets; s++)
		if (minTtu <= kWmValues[s].uclkPstate)
			return "MIN_TTU_VBLANK not above every UCLK p-state watermark (the PMFW wedges, task 027 b2)";
	// minTtu / ref <= vstartup x htotal / pclk
	if (!pclkKhz || !refKhz || minTtu * pclkKhz > static_cast<uint64_t>(vstartup) * htotal * refKhz)
		return "MIN_TTU_VBLANK longer than the VSTARTUP window";
	return nullptr;
}

void wmRegs(unsigned set, Reg out[kWmRegsPerSet], uint32_t v[kWmRegsPerSet])
{
#define WMSET(S)                                                                                                       \
	{DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_##S, DCHUBBUB_ARB_REFCYC_PER_TRIP_TO_MEMORY_##S,                             \
	 DCHUBBUB_ARB_FRAC_URG_BW_NOM_##S, DCHUBBUB_ARB_FRAC_URG_BW_FLIP_##S, DCHUBBUB_ARB_ALLOW_SR_ENTER_WATERMARK_##S,     \
	 DCHUBBUB_ARB_ALLOW_SR_EXIT_WATERMARK_##S, DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_##S,                           \
	 DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK_##S, DCHUBBUB_ARB_USR_RETRAINING_WATERMARK_##S}
	static const Reg kR[kWmSets][kWmRegsPerSet] = {WMSET(A), WMSET(B), WMSET(C), WMSET(D)};
#undef WMSET
	const unsigned s = set < kWmSets ? set : 0;
	const WmSet &w = kWmValues[s];
	const uint32_t x[kWmRegsPerSet] = {w.urgency, w.refcycPerTrip, w.fracUrgBwNom, w.fracUrgBwFlip, w.srEnter,
	                                   w.srExit, w.uclkPstate, w.fclkPstate, w.usrRetraining};
	for (unsigned i = 0; i < kWmRegsPerSet; i++) {
		out[i] = kR[s][i];
		v[i] = x[i];
	}
}

const char *wmSkipReason(uint32_t globalTimer, uint32_t dramState)
{
	if (globalTimer != kWmTimer)
		return "DCHUBBUB_GLOBAL_TIMER_CNTL is not 0x1002 (50 MHz refclk): the values would need scaling";
	if ((dramState & 3u) != 2u)
		return "stutter is not forced off (ARB_DRAM_STATE_CNTL low bits != 2)";
	return nullptr;
}

// ---- link / stream -------------------------------------------------------------------------------------------------
bool pickScanLink(const dplink::Sink &s, uint32_t pclkKhz, dplink::Link *out)
{
	static const uint8_t kRates[] = {dplink::kHbr, dplink::kHbr2};   // never below HBR (answer 027 Q2)
	if (!out || !pclkKhz || !(s.maxLanes == 1 || s.maxLanes == 2 || s.maxLanes == 4))
		return false;
	for (uint8_t rate : kRates) {
		if (rate > s.maxRate)
			break;
		const dplink::Link l{rate, s.maxLanes};
		if (dplink::linkKbps(l) * 4u >= static_cast<uint64_t>(pclkKhz) * 24u * 5u) {   // >= 1.25x
			*out = l;
			return true;
		}
	}
	return false;
}

uint32_t vidM(uint32_t pclkKhz, uint8_t rate, uint8_t ppc)
{
	const uint64_t sym = static_cast<uint64_t>(dplink::symclk10k(rate)) * 10u;
	const uint32_t px = ppc == 2 ? pclkKhz / 2u : pclkKhz;
	return sym ? static_cast<uint32_t>(static_cast<uint64_t>(kVidN) * px / sym) : 0;
}

bool rateOk(const Mode &m, uint32_t hzX100)
{
	const uint64_t want = refreshMhz(m) / 10u;   // Hz x 100
	return want && static_cast<uint64_t>(hzX100) * 100u >= want * 92u && static_cast<uint64_t>(hzX100) * 100u <= want * 108u;
}

void msa(const Mode &m, uint32_t out[4])
{
	const uint32_t hStart = m.hTotal - m.hActive - m.hFront, vStart = m.vTotal - m.vActive - m.vFront;
	out[0] = (static_cast<uint32_t>(m.hTotal) << 16) | m.vTotal;
	out[1] = (hStart << 16) | vStart;
	out[2] = ((static_cast<uint32_t>(m.hSync) | (m.hNeg ? 0x8000u : 0u)) << 16) | m.vSync | (m.vNeg ? 0x8000u : 0u);
	out[3] = (static_cast<uint32_t>(m.hActive) << 16) | m.vActive;
}

// ---- allow-list ----------------------------------------------------------------------------------------------------
namespace {
bool digit(char c) { return c >= '0' && c <= '9'; }
// -1: not an instanced DIG / DP register; otherwise its instance
int linkInst(const char *n)
{
	if (n[0] == 'D' && n[1] == 'I' && n[2] == 'G' && digit(n[3]) && n[4] == '_')
		return n[3] - '0';
	if (n[0] == 'D' && n[1] == 'P' && digit(n[2]) && n[3] == '_')
		return n[2] - '0';
	return -1;
}
}  // namespace

bool regAllowed(Reg x, unsigned dig)
{
	if (static_cast<unsigned>(x) >= kNumRegs || !(kRegs[x].flags & kE) || dig >= dplink::kNumDig)
		return false;
	const int i = linkInst(kRegs[x].name);
	return i < 0 || static_cast<unsigned>(i) == dig;
}

bool writeAllowed(const Regs &r, unsigned dig, uint32_t dw)
{
	if (!dw || (dw >= dplink::kMmvmSemLo && dw <= dplink::kMmvmSemHi))
		return false;
	for (unsigned i = 0; i < kNumRegs; i++)
		if (r.dw[i] == dw && regAllowed(static_cast<Reg>(i), dig))
			return true;
	return false;
}

unsigned planRegs(unsigned dig, Reg *out, unsigned max)
{
	unsigned n = 0;
	for (unsigned i = 0; i < kNumRegs; i++)
		if (regAllowed(static_cast<Reg>(i), dig)) {
			if (out && n < max)
				out[n] = static_cast<Reg>(i);
			n++;
		}
	return n;
}

const char *rcName(int rc)
{
	switch (rc) {
	case kOk: return "ok";
	case kErrPre: return "precondition";
	case kErrMode: return "mode";
	case kErrPolicy: return "policy";
	case kErrLink: return "link-choice";
	case kErrClock: return "clock";
	case kErrOtg: return "otg";
	case kErrTrain: return "training";
	case kErrStream: return "stream";
	case kErrPlane: return "plane";
	case kErrVerify: return "verify";
	case kErrRefused: return "refused";
	case kErrDmubDead: return "dmub-dead";
	case kErrArg: return "arg";
	case kErrBudget: return "write-budget";
	case kSkipLocked: return "sink-still-locked";
	default: return "?";
	}
}

// ---- E-a -----------------------------------------------------------------------------------------------------------
namespace {
struct Pipe {   // the DIG / DP stream registers of one instance
	Reg fe, be, beEn, fifo, pixFmt, msaColor, msaMisc, msa[4], secCntl, secFraming4, vidTiming, vidN, vidM, steer,
	    vidStream;
};
#define PIPE(n)                                                                                                        \
	{DIG##n##_DIG_FE_CNTL, DIG##n##_DIG_BE_CNTL, DIG##n##_DIG_BE_EN_CNTL, DIG##n##_DIG_FIFO_CTRL0,                   \
	 DP##n##_DP_PIXEL_FORMAT, DP##n##_DP_MSA_COLORIMETRY, DP##n##_DP_MSA_MISC,                                         \
	 {DP##n##_DP_MSA_TIMING_PARAM1, DP##n##_DP_MSA_TIMING_PARAM2, DP##n##_DP_MSA_TIMING_PARAM3,                        \
	  DP##n##_DP_MSA_TIMING_PARAM4},                                                                                   \
	 DP##n##_DP_SEC_CNTL, DP##n##_DP_SEC_FRAMING4, DP##n##_DP_VID_TIMING, DP##n##_DP_VID_N, DP##n##_DP_VID_M,          \
	 DP##n##_DP_STEER_FIFO, DP##n##_DP_VID_STREAM_CNTL}
const Pipe kPipe[dplink::kNumDig] = {PIPE(0), PIPE(1), PIPE(2), PIPE(3), PIPE(4)};
#undef PIPE
}  // namespace

bool statusRegs(unsigned dig, Reg out[kStatusRegs])
{
	if (dig >= dplink::kNumDig)
		return false;
	const Reg r[kStatusRegs] = {OTG0_OTG_STATUS_FRAME_COUNT, OTG0_OTG_CONTROL, ODM0_OPTC_INPUT_GLOBAL_CONTROL,
	                            HUBP0_DCHUBP_CNTL, kPipe[dig].vidStream, kPipe[dig].fifo, OTG0_PIXEL_RATE_CNTL,
	                            DCN_VM_FAULT_STATUS, HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE,
	                            HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE_HIGH,
	                            HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS, HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH,
	                            DPG0_DPG_CONTROL};
	for (unsigned i = 0; i < kStatusRegs; i++)
		out[i] = r[i];
	return true;
}

void readPre(const dplink::Io &io, const Regs &r, unsigned dig, uint64_t surfOffset, Pre *p)
{
	auto rd = [&](Reg x) { return io.rd(io.ctx, r.dw[x]); };
	Pre x{};
	x.pg0 = rd(DOMAIN0_PG_STATUS);
	x.globalTimer = rd(DCHUBBUB_GLOBAL_TIMER_CNTL);
	x.det0 = rd(DCHUBBUB_DET0_CTRL);
	x.det1 = rd(DCHUBBUB_DET1_CTRL);
	x.det2 = rd(DCHUBBUB_DET2_CTRL);
	x.det3 = rd(DCHUBBUB_DET3_CTRL);
	x.compbuf = rd(DCHUBBUB_COMPBUF_CTRL);
	x.fbBase = rd(DCN_VM_FB_LOCATION_BASE);
	x.fbTop = rd(DCN_VM_FB_LOCATION_TOP);
	x.apLo = rd(HUBPREQ0_DCN_VM_SYSTEM_APERTURE_LOW_ADDR);
	x.apHi = rd(HUBPREQ0_DCN_VM_SYSTEM_APERTURE_HIGH_ADDR);
	x.vmFault = rd(DCN_VM_FAULT_STATUS);
	x.otgCtl[0] = rd(OTG0_OTG_CONTROL);
	x.otgCtl[1] = rd(OTG1_OTG_CONTROL);
	x.otgCtl[2] = rd(OTG2_OTG_CONTROL);
	x.otgCtl[3] = rd(OTG3_OTG_CONTROL);
	x.dramState = rd(DCHUBBUB_ARB_DRAM_STATE_CNTL);
	x.pixDiv = rd(OTG_PIXEL_RATE_DIV);
	if (dig < dplink::kNumDig) {
		const Pipe &g = kPipe[dig];
		x.beEn = rd(g.beEn);
		x.vidStream = rd(g.vidStream);
		x.feCntl = rd(g.fe);
		x.beCntl = rd(g.be);
		x.fifo = rd(g.fifo);
	}
	x.dig = dig;
	x.refKhz = dchubRefKhz(x.globalTimer);
	x.surfMc = (static_cast<uint64_t>(x.fbBase & 0xffffffu) << 24) + surfOffset;
	*p = x;
}

const char *detReason(const Pre &p, uint32_t seg)
{
	if (!seg || seg > kCrbSegments)
		return "DET0 size out of range";
	if (p.compbuf & 0x80000000u)
		return "DCHUBBUB COMPBUF CONFIG_ERROR already set";
	// SIZE_CURRENT is 0 while pipe 0 has never fetched (the cold state after the DMCUB init, task 027 q1a: 0x3);
	// otherwise it must equal SIZE (Vermilion det.sh ran on the GOP's live pipe: 0x303)
	const uint32_t cur = (p.det0 >> 8) & 0x1fu;
	if (cur && cur != (p.det0 & 0x1fu))
		return "DET0 size / current differ (a change is in flight)";
	const uint32_t used = seg + (p.det1 & 0x1fu) + (p.det2 & 0x1fu) + (p.det3 & 0x1fu) + (p.compbuf & 0x1fu);
	if (used > kCrbSegments)
		return "DET0 + DET1..3 + COMPBUF would exceed the 20 CRB segments";
	return nullptr;
}

const char *judgePre(const Pre &p, uint64_t surf)
{
	if (p.dig >= dplink::kNumDig)
		return "no DIG instance";
	if (p.pg0 & 0xc0000000u)
		return "DOMAIN0 (HUBP0 / DPP0) is power-gated";
	if (!p.refKhz)
		return "DCHUBBUB global timer (DCHUB refclk) not enabled";
	if ((p.det0 & 0x1fu) < 3)
		return "DCHUBBUB DET0 below 3 segments";
	if (p.compbuf & 0x80000000u)
		return "DCHUBBUB COMPBUF CONFIG_ERROR";
	if (p.surfMc & 0xffu)
		return "the slice's MC address is not 256-byte aligned";
	const uint64_t fbLo = static_cast<uint64_t>(p.fbBase & 0xffffffu) << 24;
	const uint64_t fbHi = (static_cast<uint64_t>(p.fbTop & 0xffffffu) + 1u) << 24;
	if (!surf || surf > kSliceBytes)
		return "the surface is larger than the slice";
	if (!(p.fbBase & 0xffffffu) || p.surfMc < fbLo || p.surfMc + surf > fbHi)
		return "the slice is outside DCN_VM_FB_LOCATION";
	const uint64_t apLo = static_cast<uint64_t>(p.apLo & 0x3fffffffu) << 18;
	const uint64_t apHi = (static_cast<uint64_t>(p.apHi & 0x3fffffffu) + 1u) << 18;
	if (p.surfMc < apLo || p.surfMc + surf > apHi)
		return "the slice is outside the HUBPREQ0 system aperture";
	if (p.vmFault)
		return "DCN_VM_FAULT_STATUS is not 0";
	for (uint32_t c : p.otgCtl)
		if (c & 0x10001u)
			return "an OTG is already running";
	if ((p.pixDiv & 7u) != 6u)
		return "OTG_PIXEL_RATE_DIV OTG0 is not K1 /1, K2 /4 (DP one pixel per clock)";
	if (p.beEn & 1u)
		return "the DIG BE is already enabled";
	if (p.vidStream & 0x10001u)
		return "the DP stream is already on";
	return nullptr;
}

// ---- the run -------------------------------------------------------------------------------------------------------
struct Ctx {
	const dplink::Io &io;
	const Regs &r;
	const dplink::Conn &k;
	dplink::State &st;
	Report &rep;
	const Pipe &g;
	bool failed = false;
	uint8_t ppc = 1;   // task 027: the DIG / DP pixels-per-clock convention of this run

	uint32_t rd(Reg x) { return io.rd(io.ctx, r.dw[x]); }
	bool wr(Reg x, uint32_t v)
	{
		if (failed)
			return false;
		if (!regAllowed(x, k.dig) || !writeAllowed(r, k.dig, r.dw[x])) {
			rep.refused++;
			failed = true;
			if (!rep.why)
				rep.why = "mmio write off the allow-list";
			return false;
		}
		if (rep.logN >= kMaxWrites) {
			failed = true;
			if (!rep.why)
				rep.why = "write budget (kMaxWrites) exhausted";
			return false;
		}
		io.wr(io.ctx, r.dw[x], v);
		rep.log[rep.logN].reg = static_cast<uint16_t>(x);
		rep.log[rep.logN].v = v;
		rep.logN++;
		rep.writes++;
		return true;
	}
	bool rmw(Reg x, uint32_t v, uint32_t mask) { return wr(x, (rd(x) & ~mask) | (v & mask)); }
	void delay(uint32_t us) { io.delayUs(io.ctx, us); }
	const Opts *opts = nullptr;
	uint64_t now() const { return opts && opts->nowUs ? opts->nowUs(opts->clockCtx) : 0; }
	// poll until (reg & mask) == want, in 10 us steps up to `us`
	bool poll(Reg x, uint32_t mask, uint32_t want, uint32_t us)
	{
		rep.polls++;
		const uint32_t step = us >= 10000 ? 1000 : 10;
		for (uint32_t t = 0;; t += step) {
			if ((rd(x) & mask) == want)
				return true;
			if (t >= us)
				break;
			delay(step);
		}
		rep.pollTimeouts++;
		return false;
	}
	bool budgetOrRefused() const { return failed; }
};

namespace {
constexpr uint32_t kFifoBase = 0x1cu, kFifoEnable = 0x1u, kFifoReset = 0x2u, kFifoResetDone = 0x100000u;
constexpr uint32_t kStreamKeepout = 0x100000u, kStreamEnable = 0x1u, kStreamDisDefer2 = 0x200u, kStreamStatus = 0x10000u;
constexpr uint32_t kSteerTu = 0x3f000000u, kSteerReset = 0x1u;
constexpr uint32_t kPixFmt8bpc1ppc = 0x01000000u, kMsaMisc0Rgb8 = 0x20000000u, kSecFraming4 = 0x20000000u;
constexpr uint32_t kVidTimingGen = 0x100u;
// task 027, Linux's two pixels per clock (Vermilion PhxDpLink.h, from the Linux DP traces): DP_PIXEL_FORMAT
// PER_CYCLE_PROCESSING_MODE 1, DIG_FIFO_CTRL0 OUTPUT_PIXEL_MODE 1, DP_VID_TIMING DP_VID_N_MUL 1,
// OTG_PIXEL_RATE_DIV OTG0 field 2 (K1 /1, K2 /2; the GOP's 6 = K2 /4), DP_DTO0 = pclk / 2
constexpr uint32_t kPixFmt8bpc2ppc = 0x41000000u, kFifoBase2ppc = 0x11cu, kVidTimingNMul = 0x400u;
constexpr uint32_t kPixDivMask = 0x7u, kPixDiv2ppc = 0x2u;
constexpr uint32_t kDetSizeMask = 0x1fu, kHubpSegAllocErr = 0x800u;
uint32_t fifoBase(const Ctx &x) { return x.ppc == 2 ? kFifoBase2ppc : kFifoBase; }
uint32_t pixFmt(const Ctx &x) { return x.ppc == 2 ? kPixFmt8bpc2ppc : kPixFmt8bpc1ppc; }
uint32_t nMul(const Ctx &x) { return x.ppc == 2 ? kVidTimingNMul : 0u; }
constexpr uint32_t kOtgCtlDp = 0x1200u, kOtgCtlMask = 0x00307301u, kOtgMasterEn = 0x1u, kOtgMasterState = 0x10000u;
constexpr uint32_t kOtgBusy = 0x10000u, kVtgEnable = 0x80000000u;
constexpr uint32_t kDpgCtlMask = 0x01ff3171u, kDpgBlack = 0x41u, kDpgBars = 0x01u;
constexpr uint32_t kHubpCntlMask = 0x0b00f7f5u, kHubpBlank = 0x1u, kHubpUnderflow = 0x70000000u,
                   kHubpUnderflowClear = 0x80000000u;
constexpr uint32_t kOdmUnderflow = 0x400u, kOdmUnderflowClear = 0x1000u;
constexpr uint32_t kFeMask = 0xd017f177u, kBeMask = 0x70077f07u;
constexpr uint32_t kDigFifoErr = 0x30000000u, kDioFifoErr = 0xc000u;

uint32_t beCntl(const dplink::Conn &k, bool feOn)   // DIG_MODE 0 (DP SST), DIG_HPD_SELECT, DIG_FE_SOURCE_SELECT
{
	return (static_cast<uint32_t>(k.hpd) << 28) | (feOn ? (0x100u << k.dig) : 0u);
}

bool fifoResetPulse(Ctx &x)   // Linux enc32_reset_fifo
{
	const Pipe &g = x.g;
	const uint32_t b = fifoBase(x);
	x.wr(g.fifo, b | kFifoEnable | kFifoReset);
	if (!x.poll(g.fifo, kFifoResetDone, kFifoResetDone, 1000))
		return false;
	x.wr(g.fifo, b | kFifoEnable | kFifoResetDone);
	if (!x.poll(g.fifo, kFifoResetDone, 0, 1000))
		return false;
	return x.wr(g.fifo, b | kFifoEnable);
}

int fail(Ctx &x, int rc, const char *why)
{
	if (!x.rep.why)
		x.rep.why = why;
	return x.rep.rc = rc;
}

// E-b: arbiter, OPTC / OTG clocks, DP_DTO0 -> OTG0
int stageClocks(Ctx &x, const Mode &m, const Pre &pre)
{
	x.rep.step = "e-b-clocks";
	if (!x.rmw(DCHUBBUB_ARB_DRAM_STATE_CNTL, 0x2u, 0x3u))   // ALLOW_SELF_REFRESH_FORCE_ENABLE 1, VALUE 0 (answer #1)
		return fail(x, kErrRefused, "arbiter write refused");
	x.rep.stage |= kStageArb;
	// R-c: watermark sets B, C, D, A while stutter is forced off (re-read: the write above must have landed)
	x.rep.wmSkip = wmSkipReason(pre.globalTimer, x.rd(DCHUBBUB_ARB_DRAM_STATE_CNTL));
	if (!x.rep.wmSkip) {
		for (unsigned i = 0; i < kWmSets; i++) {
			Reg r[kWmRegsPerSet];
			uint32_t v[kWmRegsPerSet];
			wmRegs(kWmOrder[i], r, v);
			for (unsigned j = 0; j < kWmRegsPerSet; j++)
				x.wr(r[j], v[j]);
		}
		if (x.failed)
			return fail(x, kErrRefused, "watermark write refused");
		x.rep.wmWritten = true;
	}
	x.rep.stage |= kStageClk;
	if (m.ppc == 2) {   // task 027: OTG0's K1 / K2 field only (mask 0x7); OTG1..3 bits are never written
		const uint32_t v = x.rd(OTG_PIXEL_RATE_DIV);
		x.rep.stage |= kStagePixDiv;
		if (!x.wr(OTG_PIXEL_RATE_DIV, (v & ~kPixDivMask) | kPixDiv2ppc))
			return fail(x, kErrRefused, "OTG_PIXEL_RATE_DIV write refused");
		const uint32_t v2 = x.rd(OTG_PIXEL_RATE_DIV);
		x.rep.pixDivAfter = v2;
		if ((v2 & kPixDivMask) != kPixDiv2ppc || ((v2 ^ v) & ~kPixDivMask))
			return fail(x, kErrClock, "OTG_PIXEL_RATE_DIV read-back (OTG0 K2 /2, other OTGs unchanged)");
	}
	x.rmw(ODM0_OPTC_INPUT_CLOCK_CONTROL, 0x3u, 0x3u);
	if (!x.failed && !x.poll(ODM0_OPTC_INPUT_CLOCK_CONTROL, 0x4u, 0x4u, 1000))
		return fail(x, kErrClock, "ODM0 OPTC input clock never on");
	x.rmw(OTG0_OTG_CLOCK_CONTROL, 0x3u, 0x13u);
	if (!x.failed && !x.poll(OTG0_OTG_CLOCK_CONTROL, 0x100u, 0x100u, 1000))
		return fail(x, kErrClock, "OTG0 clock never on");
	x.wr(DP_DTO0_PHASE, m.pclkKhz * (m.ppc == 2 ? 500u : 1000u));   // Hz; two pixels per clock: pclk / 2
	x.wr(DP_DTO0_MODULO, kDpRefClkHz);
	x.rmw(OTG0_PIXEL_RATE_CNTL, 0x1010u, 0x333bu);   // DP_DTO0_ENABLE, PIPE0_DTO_SRC_SEL 1 (DIO FIFO errors W1C)
	if (x.failed)
		return fail(x, kErrRefused, "clock write refused");
	if (!x.poll(OTG0_PIXEL_RATE_CNTL, 0x80u, 0x80u, 1000))
		return fail(x, kErrClock, "DP_DTO0 enable status never set");
	return kOk;
}

// E-b2 (task 027): DET0 to the policy's size while HUBP0 is still off (Linux dcn32_program_det_size). SIZE_CURRENT
// follows only once HUBP0 fetches (Linux waits for it after the unlock, dcn32_wait_for_det_apply), so on the cold pipe
// (current 0) the check is in E-g (kBadDetCurrent); on a pipe already fetching it is polled here. COMPBUF is never
// written (it stays 2 segments).
int stageDet(Ctx &x, const Policy &p, const Pre &pre)
{
	x.rep.step = "e-b2-det";
	const uint8_t ov = x.opts ? x.opts->det0Override : 0;
	if (ov && (ov < 3 || ov > 9))
		return fail(x, kErrArg, "DET0 override outside 3..9");
	const uint32_t want = ov ? ov : p.det0;
	x.rep.det0Want = static_cast<uint8_t>(want);
	if ((pre.det0 & kDetSizeMask) == want)
		return kOk;   // 1080p60: DET0 stays the boot's 3 segments, zero writes
	if (const char *w = detReason(pre, want))
		return fail(x, kErrPre, w);
	x.rep.stage |= kStageDet;
	if (!x.rmw(DCHUBBUB_DET0_CTRL, want, kDetSizeMask))
		return fail(x, kErrRefused, "DET0 write refused");
	if (((pre.det0 >> 8) & kDetSizeMask) &&
	    !x.poll(DCHUBBUB_DET0_CTRL, kDetSizeMask << 8, want << 8, 1000))
		return fail(x, kErrClock, "DET0_SIZE_CURRENT never reached the new size");
	if ((x.rd(DCHUBBUB_DET0_CTRL) & kDetSizeMask) != want)
		return fail(x, kErrClock, "DET0_SIZE did not read back");
	x.rep.detAfter = x.rd(DCHUBBUB_DET0_CTRL);
	if (x.rd(DCHUBBUB_COMPBUF_CTRL) & 0x80000000u)
		return fail(x, kErrClock, "DCHUBBUB COMPBUF CONFIG_ERROR after the DET0 resize");
	return kOk;
}

// E-c: OTG0 timing, VTG0, OPP0, DPG0 black (or bars), ODM0 source, master enable (optc1_program_timing order)
int stageOtg(Ctx &x, const Mode &m, const Dlg &d, const Policy &p, const Opts &o)
{
	x.rep.step = "e-c-otg";
	const uint32_t hBlankStart = m.hTotal - m.hFront, hBlankEnd = hBlankStart - m.hActive;
	const uint32_t vBlankStart = m.vTotal - m.vFront, vBlankEnd = vBlankStart - m.vActive;
	x.rep.stage |= kStageOtg;
	x.rmw(OTG0_OTG_H_TOTAL, m.hTotal - 1u, 0x7fffu);
	x.rmw(OTG0_OTG_H_SYNC_A, static_cast<uint32_t>(m.hSync) << 16, 0x7fff7fffu);
	x.rmw(OTG0_OTG_H_BLANK_START_END, (hBlankEnd << 16) | hBlankStart, 0x7fff7fffu);
	x.rmw(OTG0_OTG_H_SYNC_A_CNTL, m.hNeg ? 1u : 0u, 0x00030001u);
	x.rmw(OTG0_OTG_V_TOTAL, m.vTotal - 1u, 0x7fffu);
	x.rmw(OTG0_OTG_V_SYNC_A, static_cast<uint32_t>(m.vSync) << 16, 0x7fff7fffu);
	x.rmw(OTG0_OTG_V_BLANK_START_END, (vBlankEnd << 16) | vBlankStart, 0x7fff7fffu);
	x.rmw(OTG0_OTG_V_SYNC_A_CNTL, m.vNeg ? 1u : 0u, 0x101u);
	x.rmw(OTG0_OTG_CONTROL, kOtgCtlDp, kOtgCtlMask);
	x.rmw(OTG0_OTG_VSTARTUP_PARAM, d.vstartup, 0x3ffu);
	x.rmw(OTG0_OTG_VUPDATE_PARAM, (p.vupdateWidth << 16) | d.vupdateOffset, 0x03ffffffu);
	x.rmw(OTG0_OTG_VREADY_PARAM, p.vready, 0xffffu);
	x.rmw(VTG0_CONTROL, d.vtg, 0xffff7fffu);
	x.rmw(ODM0_OPTC_DATA_FORMAT_CONTROL, 0, 0x33u);
	x.rmw(OTG0_OTG_H_TIMING_CNTL, 0, 0x103u);
	x.rmw(OPP_PIPE0_OPP_PIPE_CONTROL, 0x1u, 0x11u);
	if (!x.failed && !x.poll(OPP_PIPE0_OPP_PIPE_CONTROL, 0x2u, 0x2u, 1000))
		return fail(x, kErrClock, "OPP0 pipe clock never on");
	const uint32_t dim = (static_cast<uint32_t>(m.hActive) << 16) | m.vActive;
	x.rmw(DPG0_DPG_DIMENSIONS, dim, 0x3fff3fffu);
	x.rmw(DPG0_DPG_OFFSET_SEGMENT, 0, 0x3fff3fffu);
	x.wr(DPG0_DPG_COLOUR_B_CB, 0);
	x.wr(DPG0_DPG_COLOUR_G_Y, 0);
	x.wr(DPG0_DPG_COLOUR_R_CR, 0);
	x.rmw(DPG0_DPG_CONTROL, o.bars ? kDpgBars : kDpgBlack, kDpgCtlMask);
	x.rmw(DPG0_DPG_DIMENSIONS, dim, 0x3fff3fffu);
	x.rmw(ODM0_OPTC_DATA_SOURCE_SELECT, 0xfff00000u, 0xffff0303u);   // one segment, seg0 = OPP0
	x.rmw(VTG0_CONTROL, d.vtg | kVtgEnable, 0xffff7fffu);
	x.rmw(OTG0_OTG_CONTROL, kOtgCtlDp | kOtgMasterEn, kOtgCtlMask);
	if (x.failed)
		return fail(x, kErrRefused, "OTG write refused");
	// DP: OTG_START_POINT_CNTL 1 may hold the OTG until the DP stream starts (optc1_program_timing), so neither the
	// master state nor the frame count is a pass / fail here: both are recorded, and E-g judges the running pipe
	x.rep.otgStartedBeforeLink = x.poll(OTG0_OTG_CONTROL, kOtgMasterState, kOtgMasterState, 20000);
	const uint64_t t0 = x.now();
	const uint32_t f0 = x.rd(OTG0_OTG_STATUS_FRAME_COUNT);
	x.delay(50000);
	x.rep.framesBeforeLink = (x.rd(OTG0_OTG_STATUS_FRAME_COUNT) - f0) & 0xffffffu;
	x.rep.framesBeforeLinkUs = o.nowUs ? static_cast<uint32_t>(x.now() - t0) : 50000u;
	return kOk;
}

// E-d (before the link): DIG FE from OTG0, BE DP SST, stream attributes, FIFO (setup_dio_stream_attribute order)
int stageDig(Ctx &x, const Mode &m)
{
	x.rep.step = "e-d-dig";
	const Pipe &g = x.g;
	uint32_t ms[4];
	msa(m, ms);
	x.rep.stage |= kStageDig;
	x.rmw(g.fe, 0x100u, kFeMask);   // DIG_STEREOSYNC_GATE_EN, SOURCE_SELECT = OTG0
	x.rmw(g.be, beCntl(x.k, false), kBeMask);
	x.rmw(g.fe, 0x100u, kFeMask);
	x.wr(g.pixFmt, pixFmt(x));
	x.wr(g.msaColor, kMsaMisc0Rgb8);
	x.wr(g.msaMisc, 0);
	for (int i = 0; i < 4; i++)
		x.wr(g.msa[i], ms[i]);
	x.wr(g.secFraming4, kSecFraming4);
	x.wr(g.secCntl, 0);
	x.rmw(g.be, beCntl(x.k, true), kBeMask);
	const uint32_t fb = fifoBase(x);
	x.wr(g.fifo, fb);
	x.wr(g.fifo, fb | kFifoReset);
	x.wr(g.fifo, fb);
	x.wr(g.fifo, fb | kFifoEnable);
	return x.failed ? fail(x, kErrRefused, "DIG write refused") : kOk;
}

// E-e: after training: BE re-setup, FIFO pulse, M/N, steer FIFO, stream on (enc32_stream_encoder_dp_unblank order)
int stageStream(Ctx &x, const Mode &m, dplink::Link l)
{
	x.rep.step = "e-e-stream";
	const Pipe &g = x.g;
	x.rep.stage |= kStageStream;
	x.rmw(g.be, beCntl(x.k, false), kBeMask);
	x.rmw(g.be, beCntl(x.k, true), kBeMask);
	const uint32_t fb = fifoBase(x);
	x.wr(g.fifo, fb | kFifoEnable);
	if (!x.failed && !fifoResetPulse(x))
		return fail(x, kErrStream, "DIG FIFO reset never completed");
	x.wr(g.secCntl, 0);
	x.wr(g.fifo, fb | kFifoEnable);
	x.wr(g.pixFmt, pixFmt(x));
	x.wr(g.vidTiming, nMul(x));   // DP_VID_N_MUL 0 (one pixel per clock) / 1 (two)
	x.wr(g.vidN, kVidN);
	x.rep.vidM = vidM(m.pclkKhz, l.rate, m.ppc);
	x.wr(g.vidM, x.rep.vidM);
	x.wr(g.vidTiming, kVidTimingGen | nMul(x));
	x.wr(g.pixFmt, pixFmt(x));
	x.wr(g.vidStream, kStreamKeepout);
	x.wr(g.steer, kSteerTu | kSteerReset);
	x.wr(g.steer, kSteerTu);
	x.wr(g.fifo, fb | kFifoEnable);
	if (!x.failed && !fifoResetPulse(x))
		return fail(x, kErrStream, "DIG FIFO reset never completed");
	x.wr(g.vidStream, kStreamKeepout | kStreamEnable);
	if (x.failed)
		return fail(x, kErrRefused, "stream write refused");
	if (!x.poll(g.vidStream, kStreamStatus, kStreamStatus, 100000))
		return fail(x, kErrStream, "DP_VID_STREAM_STATUS never rose (100 ms)");
	return kOk;
}

bool lock(Ctx &x, bool on)
{
	if (!x.rmw(OTG0_OTG_MASTER_UPDATE_LOCK, on ? 1u : 0u, 1u))
		return false;
	if (on)
		x.poll(OTG0_OTG_MASTER_UPDATE_LOCK, 0x100u, 0x100u, 2000);   // optc1_lock: UPDATE_LOCK_STATUS (recorded only)
	return true;
}

// E-f: HUBP0 / DPP0 / MPCC0 under the OTG0 master update lock (dcn20_program_pipe order), then DPG off.
int stagePlane(Ctx &x, const Mode &m, const Dlg &d, const Policy &p, uint64_t mc, const Opts &o)
{
	x.rep.step = "e-f-plane";
	const uint32_t hBlankStart = m.hTotal - m.hFront, hBlankEnd = hBlankStart - m.hActive;
	const uint32_t vBlankStart = m.vTotal - m.vFront, vBlankEnd = vBlankStart - m.vActive;
	const uint32_t surf = (static_cast<uint32_t>(m.vActive) << 16) | m.hActive;   // the mode's own surface (task 027)
	x.rep.stage |= kStagePlane;
	lock(x, true);
	x.rmw(HUBP0_HUBP_CLK_CNTL, 0x11111u, 0xf1011111u);
	x.rmw(DPP_TOP0_DPP_CONTROL, 0x70000010u, 0x71055510u);
	x.rmw(HUBP0_DCHUBP_CNTL, kHubpBlank, kHubpCntlMask);   // blank, VTG_SEL 0 (OTG0), TTU enabled
	x.rmw(HUBP0_DCHUBP_REQ_SIZE_CONFIG, 0x055d0300u, 0x077f1f77u);
	x.rmw(HUBP0_DCHUBP_REQ_SIZE_CONFIG_C, 0, 0x007f1f77u);
	x.rmw(HUBP0_DCSURF_ADDR_CONFIG, 0, 0x000730c7u);
	x.rmw(HUBP0_DCSURF_TILING_CONFIG, 0x80u, 0x00000b9fu);   // linear
	x.rmw(HUBP0_DCSURF_SURFACE_CONFIG, 8u, 0x00000f7fu);     // ARGB8888 (BGRA8 in memory)
	x.rmw(HUBPRET0_HUBPRET_CONTROL, 0x00e40000u, 0xfffffff0u);
	x.rmw(HUBPREQ0_DCN_EXPANSION_MODE, 0x55u, 0xffu);
	x.rmw(HUBPREQ0_DCSURF_FLIP_CONTROL, 0x04100000u, 0x3ff730f3u);
	x.rmw(HUBPREQ0_DCSURF_FLIP_CONTROL2, 0x40u, 0x17ffu);
	x.rmw(HUBPREQ0_VMID_SETTINGS_0, 0, 0xfu);
	x.rmw(HUBPREQ0_BLANK_OFFSET_0, d.blankOffset0, 0x7fff1fffu);
	x.rmw(HUBPREQ0_BLANK_OFFSET_1, d.blankOffset1, 0x0003ffffu);
	x.rmw(HUBPREQ0_DST_DIMENSIONS, d.dstDimensions, 0x001fffffu);
	x.rmw(HUBPREQ0_DST_AFTER_SCALER, p.dstAfterScaler, 0x00071fffu);
	x.rmw(HUBPREQ0_REF_FREQ_TO_PIX_FREQ, d.refFreqToPix, 0x001fffffu);
	static const Reg kVb[5] = {HUBPREQ0_VBLANK_PARAMETERS_0, HUBPREQ0_VBLANK_PARAMETERS_1, HUBPREQ0_VBLANK_PARAMETERS_2,
	                           HUBPREQ0_VBLANK_PARAMETERS_3, HUBPREQ0_VBLANK_PARAMETERS_4};
	for (int i = 0; i < 5; i++)
		x.rmw(kVb[i], p.vblank[i], i ? 0x007fffffu : 0x00003f7fu);
	static const Reg kNom[8] = {HUBPREQ0_NOM_PARAMETERS_0, HUBPREQ0_NOM_PARAMETERS_1, HUBPREQ0_NOM_PARAMETERS_2,
	                            HUBPREQ0_NOM_PARAMETERS_3, HUBPREQ0_NOM_PARAMETERS_4, HUBPREQ0_NOM_PARAMETERS_5,
	                            HUBPREQ0_NOM_PARAMETERS_6, HUBPREQ0_NOM_PARAMETERS_7};
	for (int i = 0; i < 8; i++)
		x.rmw(kNom[i], p.nom[i], (i & 1) ? 0x007fffffu : 0x0001ffffu);
	x.rmw(HUBPREQ0_PER_LINE_DELIVERY, d.perLineDelivery, 0x1fff1fffu);
	x.rmw(HUBPREQ0_PER_LINE_DELIVERY_PRE, p.perLineDeliveryPre, 0x1fff1fffu);
	x.rmw(HUBPREQ0_PREFETCH_SETTINGS, p.prefetch, 0xff3fffffu);
	x.rmw(HUBPREQ0_PREFETCH_SETTINGS_C, p.prefetchC, 0x003fffffu);
	x.rmw(HUBPREQ0_DCN_TTU_QOS_WM, d.ttuQosWm, 0x3fff3fffu);
	x.rmw(HUBPREQ0_DCN_GLOBAL_TTU_CNTL, p.globalTtu, 0xfbffffffu);
	x.rmw(HUBPREQ0_DCN_SURF0_TTU_CNTL0, d.surf0Ttu0, 0x1f7fffffu);
	x.rmw(HUBPREQ0_DCN_SURF0_TTU_CNTL1, p.surf0Ttu1, 0x007fffffu);
	x.rmw(HUBPREQ0_DCN_SURF1_TTU_CNTL0, 0, 0x1f7fffffu);
	x.rmw(HUBPREQ0_DCN_SURF1_TTU_CNTL1, 0, 0x007fffffu);
	x.rmw(HUBPREQ0_DCN_CUR0_TTU_CNTL0, 0, 0x1f7fffffu);
	x.rmw(HUBPREQ0_DCN_CUR0_TTU_CNTL1, 0, 0x007fffffu);
	x.rmw(HUBPREQ0_DCN_CUR1_TTU_CNTL1, 0, 0x007fffffu);
	x.rmw(HUBPREQ0_FLIP_PARAMETERS_0, 0, 0x00003f7fu);
	x.rmw(HUBPREQ0_FLIP_PARAMETERS_1, 0, 0x007fffffu);
	x.rmw(HUBPREQ0_FLIP_PARAMETERS_2, 0, 0x007fffffu);
	x.rmw(HUBPREQ0_DCSURF_SURFACE_PITCH, m.hActive - 1u, 0x3fff3fffu);   // pitch = width (1920 / 2560 px)
	x.rmw(HUBP0_DCSURF_PRI_VIEWPORT_START, 0, 0x3fff3fffu);
	x.rmw(HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION, surf, 0x3fff3fffu);
	x.rmw(HUBP0_DCSURF_SEC_VIEWPORT_START, 0, 0x3fff3fffu);
	x.rmw(HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION, surf, 0x3fff3fffu);
	x.rmw(CNVC_CFG0_CNVC_SURFACE_PIXEL_FORMAT, 8u, 0x7fu);   // ARGB8888
	x.rmw(CM0_CM_CONTROL, 1u, 1u);                           // colour management bypass
	x.rmw(DSCL0_SCL_MODE, 1u, 0x00110107u);
	x.rmw(DSCL0_SCL_TAP_CONTROL, 0, 0x7777u);
	x.rmw(DSCL0_DSCL_CONTROL, 1u, 1u);
	x.rmw(DSCL0_DSCL_2TAP_CONTROL, 0x01110111u, 0x07110711u);
	x.rmw(DSCL0_SCL_HORZ_FILTER_SCALE_RATIO, 0x01000000u, 0x07ffffffu);
	x.rmw(DSCL0_SCL_HORZ_FILTER_INIT, 0x01000000u, 0x0fffffffu);
	x.rmw(DSCL0_SCL_VERT_FILTER_SCALE_RATIO, 0x01000000u, 0x07ffffffu);
	x.rmw(DSCL0_SCL_VERT_FILTER_INIT, 0x01000000u, 0x0fffffffu);
	x.wr(DSCL0_SCL_BLACK_COLOR, 0);
	x.rmw(DSCL0_DSCL_AUTOCAL, 0x100u, 0x3303u);
	x.rmw(DSCL0_LB_MEMORY_CTRL, 0x3f00u, 0x3f03u);
	x.rmw(DSCL0_OBUF_MEM_PWR_CTRL, 0, 0x107u);
	x.rmw(DSCL0_OTG_H_BLANK, (hBlankEnd << 16) | hBlankStart, 0x3fff3fffu);
	x.rmw(DSCL0_OTG_V_BLANK, (vBlankEnd << 16) | vBlankStart, 0x3fff3fffu);
	x.rmw(DSCL0_RECOUT_START, 0, 0x1fff1fffu);
	x.rmw(DSCL0_RECOUT_SIZE, surf, 0x3fff3fffu);
	x.rmw(DSCL0_MPC_SIZE, (static_cast<uint32_t>(m.vActive) << 16) | m.hActive, 0x3fff3fffu);
	x.rmw(MPCC0_MPCC_BOT_SEL, 0xfu, 0xfu);
	x.rmw(MPCC0_MPCC_CONTROL, 0xffff0461u, 0xffff0ff3u);
	x.rmw(MPCC0_MPCC_TOP_SEL, 0, 0xfu);   // DPP0
	x.rmw(MPCC0_MPCC_OPP_ID, 0, 0xfu);    // OPP0
	x.rmw(MPC_OUT0_MUX, 0x100u, 0x70fu);   // MPCC0, rate control
	x.rmw(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH, static_cast<uint32_t>(mc >> 32), 0xffffu);
	x.rmw(HUBPREQ0_DCSURF_SECONDARY_SURFACE_ADDRESS_HIGH, static_cast<uint32_t>(mc >> 32), 0xffffu);
	x.wr(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS, static_cast<uint32_t>(mc));
	x.rmw(HUBP0_DCHUBP_CNTL, 0, kHubpCntlMask);   // unblank
	lock(x, false);
	if (x.failed)
		return fail(x, kErrRefused, "plane write refused");
	x.delay(o.latchUs);
	if (!x.poll(HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE, 0xffffffffu, static_cast<uint32_t>(mc), 100000) ||
	    (x.rd(HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE_HIGH) & 0xffffu) != static_cast<uint32_t>(mc >> 32))
		return fail(x, kErrPlane, "HUBP0 never fetched the slice (SURFACE_EARLIEST_INUSE)");
	if (!o.bars) {   // the plane is up: DPG off (the pattern generator was the source until now)
		lock(x, true);
		x.rmw(DPG0_DPG_CONTROL, 0, kDpgCtlMask);
		lock(x, false);
		if (x.failed)
			return fail(x, kErrRefused, "DPG write refused");
	}
	return kOk;
}

// E-g: the E1 metrics
int stageVerify(Ctx &x, const Mode &m, uint64_t mc, dplink::Link l, const Opts &o)
{
	x.rep.step = "e-g-verify";
	Metrics &t = x.rep.m;
	const Pipe &g = x.g;
	// underflow sticky bits from the bring-up (before the plane latched): recorded, then cleared
	t.odmGlobal = x.rd(ODM0_OPTC_INPUT_GLOBAL_CONTROL);
	t.hubpCntl = x.rd(HUBP0_DCHUBP_CNTL);
	x.wr(ODM0_OPTC_INPUT_GLOBAL_CONTROL, t.odmGlobal | kOdmUnderflowClear);
	x.wr(HUBP0_DCHUBP_CNTL, t.hubpCntl | kHubpUnderflowClear);
	x.wr(ODM0_OPTC_INPUT_GLOBAL_CONTROL, t.odmGlobal & ~kOdmUnderflowClear);
	x.wr(HUBP0_DCHUBP_CNTL, t.hubpCntl & ~kHubpUnderflowClear);
	if (x.failed)
		return fail(x, kErrRefused, "underflow clear refused");
	const uint64_t t0 = x.now();
	const uint32_t f0 = x.rd(OTG0_OTG_STATUS_FRAME_COUNT);
	const uint32_t step = o.sampleUs ? o.sampleUs : 10000;
	for (uint32_t us = 0; us < o.measureUs; us += step) {
		x.delay(step);
		t.samples++;
		if ((x.rd(ODM0_OPTC_INPUT_GLOBAL_CONTROL) & kOdmUnderflow) || (x.rd(HUBP0_DCHUBP_CNTL) & kHubpUnderflow))
			t.underflowSamples++;
	}
	t.frames = (x.rd(OTG0_OTG_STATUS_FRAME_COUNT) - f0) & 0xffffffu;
	t.elapsedUs = o.nowUs ? static_cast<uint32_t>(x.now() - t0) : o.measureUs;
	t.hzX100 = t.elapsedUs ? static_cast<uint32_t>(static_cast<uint64_t>(t.frames) * 100000000u / t.elapsedUs) : 0;
	t.otgCtl = x.rd(OTG0_OTG_CONTROL);
	t.vidStream = x.rd(g.vidStream);
	t.digFifo = x.rd(g.fifo);
	t.pixRate = x.rd(OTG0_PIXEL_RATE_CNTL);
	t.vmFault = x.rd(DCN_VM_FAULT_STATUS);
	t.inuseLo = x.rd(HUBPREQ0_DCSURF_SURFACE_INUSE);
	t.inuseHi = x.rd(HUBPREQ0_DCSURF_SURFACE_INUSE_HIGH);
	t.earliestLo = x.rd(HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE);
	t.earliestHi = x.rd(HUBPREQ0_DCSURF_SURFACE_EARLIEST_INUSE_HIGH);
	t.addrLo = x.rd(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS);
	t.addrHi = x.rd(HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH);
	t.dpgCtl = x.rd(DPG0_DPG_CONTROL);
	t.hubpEnd = x.rd(HUBP0_DCHUBP_CNTL);
	if (x.rep.stage & kStageDet) {   // only a resized DET is judged (the 1080p60 path reads nothing new)
		t.detEnd = x.rd(DCHUBBUB_DET0_CTRL);
		x.rep.detAfter = t.detEnd;
		if (!x.rep.policy || ((t.detEnd >> 8) & kDetSizeMask) != x.rep.det0Want)
			t.bad |= kBadDetCurrent;
	}
	uint8_t s[3] = {};
	t.dpcdOk = x.io.auxRd(x.io.ctx, 0x202, s, 3) == 0;
	for (int i = 0; i < 3; i++)
		t.dpcd[i] = s[i];
	x.st.dpcdRd++;
	if (!(t.otgCtl & kOtgMasterEn) || !(t.otgCtl & kOtgMasterState))
		t.bad |= kBadMaster;
	if (!rateOk(m, t.hzX100))
		t.bad |= kBadRate;
	if (t.hubpEnd & kHubpSegAllocErr)
		t.bad |= kBadSegAlloc;
	if (t.underflowSamples)
		t.bad |= kBadUnderflow;
	if (!(t.vidStream & kStreamStatus))
		t.bad |= kBadStream;
	if (t.digFifo & kDigFifoErr)
		t.bad |= kBadDigFifo;
	if (t.pixRate & kDioFifoErr)
		t.bad |= kBadDioFifo;
	if (t.vmFault)
		t.bad |= kBadVmFault;
	// the fetched surface: SURFACE_EARLIEST_INUSE (Linux hubp's flip-pending check; SURFACE_INUSE stays 0 here, s1a)
	const uint32_t lo = static_cast<uint32_t>(mc), hi = static_cast<uint32_t>(mc >> 32);
	if (t.earliestLo != lo || (t.earliestHi & 0xffffu) != hi || t.addrLo != lo || (t.addrHi & 0xffffu) != hi)
		t.bad |= kBadInuse;
	if (!t.dpcdOk) {
		t.bad |= kBadDpcdRead;
	} else {
		for (uint8_t i = 0; i < l.lanes; i++)
			if (((t.dpcd[i / 2] >> (4 * (i & 1))) & 0x7u) != 0x7u)
				t.bad |= kBadLock;
		if (!(t.dpcd[2] & 1u))
			t.bad |= kBadLock;
	}
	if (t.bad)
		return fail(x, kErrVerify, t.bad & kBadUnderflow ? "underflow while scanning out" : "an E1 metric failed");
	return kOk;
}
}  // namespace

int enable(const dplink::Io &io, const Regs &r, const dplink::Conn &k, const dplink::Sink &s, const Mode &m,
           const Pre &pre, const Opts &o, const uint32_t d0[dplink::kTrainRegs], dplink::State *st, Report *rep)
{
	if (!rep)
		return kErrArg;
	*rep = Report{};
	rep->mode = m;
	rep->step = "e-a-pre";
	dplink::State stDummy{};
	dplink::State &sx = st ? *st : stDummy;
	if (!io.valid() || !r.ok || !d0 || k.dig >= dplink::kNumDig || pre.dig != k.dig) {
		rep->why = "arguments";
		return rep->rc = kErrArg;
	}
	if (const char *w = judgePre(pre, surfBytes(m))) {
		rep->why = w;
		return rep->rc = kErrPre;
	}
	// ppc 1 = the 0.11.0 path: only the PhxAMDFB slice size; ppc 2 (task 027): any surface in the slice, even H timing
	if (!modeSane(m) || (m.ppc != 1 && m.ppc != 2) ||
	    (m.ppc == 1 && (m.hActive != kSurfW || m.vActive != kSurfH)) ||
	    (m.ppc == 2 && (!evenH(m) || surfBytes(m) > kSliceBytes))) {
		rep->why = "the mode does not match the slice / pixels-per-clock rules";
		return rep->rc = kErrMode;
	}
	if (!(rep->policy = findPolicy(m, pre.refKhz)) || rep->policy->ppc != m.ppc) {
		rep->policy = nullptr;
		rep->why = "no validated DLG / TTU policy for (pclk, htotal, vtotal, refclk)";
		return rep->rc = kErrPolicy;
	}
	if (!computeDlg(m, pre.refKhz, &rep->dlg)) {
		rep->why = "DLG out of range";
		return rep->rc = kErrPolicy;
	}
	if (const char *w = ttuReason(rep->policy->globalTtu, rep->dlg.vstartup, m.hTotal, m.pclkKhz, pre.refKhz)) {
		rep->why = w;   // task 027: a policy that would wedge the PMFW is never programmed
		return rep->rc = kErrPolicy;
	}
	if (!pickScanLink(s, m.pclkKhz, &rep->link)) {
		rep->why = "no link rate (>= HBR) with 1.25x headroom";
		return rep->rc = kErrLink;
	}
	if (sx.dmubDead) {
		rep->why = "dmub dead before Stage E";
		return rep->rc = kErrDmubDead;
	}
	Ctx x{io, r, k, sx, *rep, kPipe[k.dig]};
	x.opts = &o;
	x.ppc = m.ppc;
	int rc = stageClocks(x, m, pre);
	if (!rc)
		rc = stageDet(x, *rep->policy, pre);
	if (!rc)
		rc = stageOtg(x, m, rep->dlg, *rep->policy, o);
	if (!rc)
		rc = stageDig(x, m);
	if (!rc) {
		rep->step = "e-d-train";
		dplink::Opts lo = o.link;
		lo.keepLive = true;
		const int t = dplink::verifyLink(io, r, k, s, rep->link, lo, d0, &sx, &rep->train);
		if (rep->train.kept)
			rep->stage |= kStageLink;
		if (sx.dmubDead)
			rc = fail(x, kErrDmubDead, "a TRANSMITTER_CONTROL timed out (dmub_dead latched)");
		else if (t != dplink::kOk || !rep->train.kept)
			rc = fail(x, kErrTrain, dplink::rcName(t));
	}
	if (!rc)
		rc = stageStream(x, m, rep->link);
	if (!rc)
		rc = stagePlane(x, m, rep->dlg, *rep->policy, pre.surfMc, o);
	if (!rc)
		rc = stageVerify(x, m, pre.surfMc, rep->link, o);
	if (rc) {
		const char *step = rep->step, *why = rep->why;
		teardown(io, r, k, pre, d0, &sx, rep);
		rep->step = step;
		rep->why = why;
		return rep->rc = rc;
	}
	rep->step = "live";
	return rep->rc = kOk;
}

// ---- task 057: the link again on a live pipe ------------------------------------------------------------------------
namespace {
bool lockedLanes(const uint8_t st[3], uint8_t lanes)
{
	for (uint8_t i = 0; i < lanes; i++)
		if (((st[i / 2] >> (4 * (i & 1))) & 0x7) != 0x7)
			return false;
	return (st[2] & 1) != 0;
}
}  // namespace

int relink(const dplink::Io &io, const Regs &r, const dplink::Conn &k, const Mode &m, dplink::Link l, const Opts &o,
           const uint32_t d0[dplink::kTrainRegs], dplink::State *st, Report *rep)
{
	if (!rep)
		return kErrArg;
	*rep = Report{};
	rep->mode = m;
	rep->link = l;
	rep->step = "r-a-lock";
	dplink::State stDummy{};
	dplink::State &sx = st ? *st : stDummy;
	RelinkInfo &ri = rep->rl;
	if (!io.valid() || !r.ok || !d0 || k.dig >= dplink::kNumDig || (m.ppc != 1 && m.ppc != 2) ||
	    !(l.lanes == 1 || l.lanes == 2 || l.lanes == 4) || !l.rate) {
		rep->why = "arguments";
		return rep->rc = kErrArg;
	}
	if (sx.dmubDead) {
		rep->why = "dmub dead";
		return rep->rc = kErrDmubDead;
	}
	Ctx x{io, r, k, sx, *rep, kPipe[k.dig]};
	x.opts = &o;
	x.ppc = m.ppc;
	const Pipe &g = x.g;
	// r-a: still locked with the stream up? then this plug cost the sink nothing
	ri.vidBefore = x.rd(g.vidStream);
	ri.preOk = io.auxRd(io.ctx, 0x202, ri.pre, 3) == 0;
	if (ri.preOk && lockedLanes(ri.pre, l.lanes) && (ri.vidBefore & kStreamStatus)) {
		rep->step = "locked";
		ri.vidAfter = ri.vidBefore;
		return rep->rc = kSkipLocked;
	}
	// r-b: the sink's caps again; the live link must still fit them
	rep->step = "r-b-caps";
	uint8_t ext[16] = {};
	if (io.auxRd(io.ctx, 0x0000, ri.caps, 16))
		return fail(x, kErrTrain, "DPCD caps unreadable (the sink's AUX is not up yet)");
	const bool extOk = io.auxRd(io.ctx, 0x2200, ext, 16) == 0;
	if (!dplink::parseSink(ri.caps, ext, extOk, &ri.sink))
		return fail(x, kErrLink, "DPCD caps unusable");
	if (l.rate > ri.sink.maxRate || l.lanes > ri.sink.maxLanes)
		return fail(x, kErrLink, "the sink no longer carries the live link (another monitor?)");
	// r-c: the stream off (the teardown's steps 2 and 3)
	rep->step = "r-c-stream-off";
	rep->stage = kStageDig | kStageLink | kStageStream;
	x.wr(g.vidStream, kStreamKeepout | kStreamDisDefer2 | kStreamEnable);
	x.wr(g.vidStream, kStreamKeepout | kStreamDisDefer2);
	ri.offLate = !x.poll(g.vidStream, kStreamStatus, 0, 50000);   // DIS_DEFER 2: off at the next vblank
	x.wr(g.steer, kSteerTu | kSteerReset);
	if (x.failed)
		return fail(x, kErrRefused, "stream-off write refused");
	// r-d: the link off (0x600 = D3, TRANSMITTER DISABLE, training registers to D0)
	rep->step = "r-d-link-off";
	ri.offRc = dplink::linkOff(io, r, k, d0, &sx, &rep->off);
	if (sx.dmubDead)
		return fail(x, kErrDmubDead, "TRANSMITTER DISABLE timed out (dmub_dead latched)");
	if (ri.offRc == dplink::kErrRefused || ri.offRc == dplink::kErrArg)
		return fail(x, kErrRefused, "link-off refused");
	// r-e: E-d, the training, E-e: what Stage E does after its OTG step
	int rc = stageDig(x, m);
	if (!rc) {
		rep->step = "r-e-train";
		dplink::Opts lo = o.link;
		lo.keepLive = true;
		const int t = dplink::verifyLink(io, r, k, ri.sink, l, lo, d0, &sx, &rep->train);
		if (sx.dmubDead)
			rc = fail(x, kErrDmubDead, "a TRANSMITTER_CONTROL timed out (dmub_dead latched)");
		else if (t != dplink::kOk || !rep->train.kept)
			rc = fail(x, kErrTrain, dplink::rcName(t));
	}
	if (!rc)
		rc = stageStream(x, m, l);
	ri.vidAfter = x.rd(g.vidStream);
	if (rc)
		return rep->rc = rc;
	// r-f: the sink's word
	rep->step = "r-f-verify";
	ri.postOk = io.auxRd(io.ctx, 0x202, ri.post, 3) == 0;
	if (!ri.postOk || !lockedLanes(ri.post, l.lanes))
		return fail(x, kErrVerify, ri.postOk ? "the sink reports no lock after the re-train" : "DPCD 0x202 unreadable");
	rep->step = "live";
	return rep->rc = kOk;
}

int teardown(const dplink::Io &io, const Regs &r, const dplink::Conn &k, const Pre &pre,
             const uint32_t d0[dplink::kTrainRegs], dplink::State *st, Report *rep)
{
	if (!rep || !io.valid() || !r.ok || k.dig >= dplink::kNumDig)
		return kErrArg;
	dplink::State stDummy{};
	dplink::State &sx = st ? *st : stDummy;
	Ctx x{io, r, k, sx, *rep, kPipe[k.dig]};
	const uint32_t was = rep->stage;
	rep->downStage = was;
	rep->downWrites = 0;
	rep->downBad = 0;
	int rc = kOk;
	// teardown writes are never refused for the budget's sake: the log stops but the writes go on
	auto w = [&](Reg reg, uint32_t v) {
		if (!regAllowed(reg, k.dig) || !writeAllowed(r, k.dig, r.dw[reg])) {
			rep->refused++;
			rc = kErrRefused;
			return;
		}
		io.wr(io.ctx, r.dw[reg], v);
		rep->writes++;
		rep->downWrites++;
		if (rep->logN < kMaxWrites) {
			rep->log[rep->logN].reg = static_cast<uint16_t>(reg);
			rep->log[rep->logN].v = v;
			rep->logN++;
		}
	};
	auto rmw = [&](Reg reg, uint32_t v, uint32_t mask) { w(reg, (x.rd(reg) & ~mask) | (v & mask)); };
	auto pollClear = [&](Reg reg, uint32_t mask, uint32_t us) {
		for (uint32_t t = 0; t < us && (x.rd(reg) & mask); t += 100)
			x.delay(100);
		return !(x.rd(reg) & mask);
	};
	const Pipe &g = x.g;
	// 1. DPG black
	if (was & kStageOtg) {
		rmw(OTG0_OTG_MASTER_UPDATE_LOCK, 1u, 1u);
		w(DPG0_DPG_COLOUR_B_CB, 0);
		w(DPG0_DPG_COLOUR_G_Y, 0);
		w(DPG0_DPG_COLOUR_R_CR, 0);
		rmw(DPG0_DPG_CONTROL, kDpgBlack, kDpgCtlMask);
		rmw(OTG0_OTG_MASTER_UPDATE_LOCK, 0, 1u);
	}
	// 2. stream off (DIS_DEFER 2, disable, wait STATUS 0), 3. steer FIFO reset
	if (was & kStageStream) {
		w(g.vidStream, kStreamKeepout | kStreamDisDefer2 | kStreamEnable);
		w(g.vidStream, kStreamKeepout | kStreamDisDefer2);
		if (!pollClear(g.vidStream, kStreamStatus, 50000))   // DIS_DEFER 2: off at the next vblank (> 1 frame)
			rep->downBad |= 1u;
		w(g.steer, kSteerTu | kSteerReset);
	}
	// 4. HUBP blank, 5. MPCC disconnect (under the lock), then let it latch
	if (was & kStagePlane) {
		rmw(OTG0_OTG_MASTER_UPDATE_LOCK, 1u, 1u);
		rmw(HUBP0_DCHUBP_CNTL, kHubpBlank, kHubpCntlMask);
		rmw(MPC_OUT0_MUX, 0xfu, 0x70fu);
		rmw(MPCC0_MPCC_TOP_SEL, 0xfu, 0xfu);
		rmw(MPCC0_MPCC_BOT_SEL, 0xfu, 0xfu);
		rmw(MPCC0_MPCC_OPP_ID, 0xfu, 0xfu);
		rmw(OTG0_OTG_MASTER_UPDATE_LOCK, 0, 1u);
		x.delay(50000);
	}
	// 5b (task 027). DET0 back to its size before Stage E, on the blanked pipe
	if (was & kStageDet) {
		// SIZE is what the next owner reads; SIZE_CURRENT follows on its next fetch (the pipe is blanked here)
		rmw(DCHUBBUB_DET0_CTRL, pre.det0 & kDetSizeMask, kDetSizeMask);
		if ((x.rd(DCHUBBUB_DET0_CTRL) & kDetSizeMask) != (pre.det0 & kDetSizeMask))
			rep->downBad |= 8u;
	}
	// 6. OTG off: ODM source off, master off, VTG off, wait OTG_BUSY clear
	if (was & kStageOtg) {
		rmw(ODM0_OPTC_DATA_SOURCE_SELECT, 0xffff0000u, 0xffff0303u);
		rmw(OTG0_OTG_CONTROL, 0, kOtgMasterEn);
		rmw(VTG0_CONTROL, 0, kVtgEnable);
		if (!pollClear(OTG0_OTG_CLOCK_CONTROL, kOtgBusy, 100000))
			rep->downBad |= 2u;
	}
	// 7. DTO off
	if (was & kStageClk) {
		rmw(OTG0_PIXEL_RATE_CNTL, 0, 0x333bu);
		w(DP_DTO0_PHASE, 0);
	}
	// 7b (task 027). OTG_PIXEL_RATE_DIV: OTG0's field back to its value before Stage E (mask 0x7 only)
	if (was & kStagePixDiv)
		rmw(OTG_PIXEL_RATE_DIV, pre.pixDiv & kPixDivMask, kPixDivMask);
	// 8. DPCD 0x600 = 2, 9. TRANSMITTER DISABLE (+ the training registers back to D0)
	if (was & kStageLink) {
		const int l = dplink::linkOff(io, r, k, d0, &sx, &rep->off);
		if (l != dplink::kOk) {
			rep->downBad |= 4u;
			if (!rc)
				rc = kErrTrain;
		}
	}
	// the DIG FE / BE / FIFO back to their values before Stage E
	if (was & kStageDig) {
		rmw(g.be, beCntl(k, false), kBeMask);
		w(g.fifo, kFifoBase);
		rmw(g.fe, pre.feCntl, kFeMask);
	}
	if (was & kStageArb)
		rmw(DCHUBBUB_ARB_DRAM_STATE_CNTL, pre.dramState, 0x3u);
	rep->stage = 0;
	if (rep->downBad && !rc)
		rc = kErrStream;
	return rc;
}

}  // namespace scanout
}  // namespace rdna3
