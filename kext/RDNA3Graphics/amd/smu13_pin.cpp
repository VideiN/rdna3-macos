// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 026 Stage R: SMU 13.0.0 clock pins / PCIe freeze / metrics decode. See smu13_pin.hpp.
#include "smu13_pin.hpp"

#include "n48n_abi.h"

namespace rdna3 {
namespace smu13 {

namespace {
inline uint16_t le16(const uint8_t *b) { return static_cast<uint16_t>(b[0] | (b[1] << 8)); }
inline uint32_t le32(const uint8_t *b)
{
	return static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) | (static_cast<uint32_t>(b[2]) << 16) |
	       (static_cast<uint32_t>(b[3]) << 24);
}
}  // namespace

bool isDalDword(uint32_t dw) { return dw == kDalMsgDw || dw == kDalArgDw || dw == kDalRespDw; }

int parsePcie(const uint8_t *combo, uint32_t len, PcieLevels *out)
{
	if (!out)
		return kPcieErrArgs;
	*out = PcieLevels{};
	if (!combo || len < kPpLclkOff + 2 * kNumLinkLevels)
		return out->status = kPcieErrArgs;
	out->formatRev = combo[kPpFormatRevOff];
	out->tableRev = combo[kPpTableRevOff];
	out->tableSize = le16(combo + kPpTableSizeOff);
	const bool known = (out->formatRev == kPpFormatRev && out->tableRev == kPpTableRev) ||
	                   (out->formatRev == kPpFormatRevB && out->tableRev == kPpTableRevB);
	if (!known || out->tableSize != kPpSmcPptableOff)
		return out->status = kPcieErrHeader;
	for (unsigned l = 0; l < kNumLinkLevels; l++) {
		const uint8_t g = combo[kPpPcieGenOff + l], w = combo[kPpPcieLaneOff + l];
		const uint16_t f = le16(combo + kPpLclkOff + 2 * l);
		if (!g && !w && !f)
			continue;   // Linux: an absent level
		if (g > 3 || w < 1 || w > 6 || !f || f > kLclkMaxMhz)
			return out->status = kPcieErrValue;
		out->gen[out->n] = g;
		out->lanes[out->n] = w;
		out->lclk[out->n] = f;
		out->n++;
	}
	if (!out->n)
		return out->status = kPcieErrNoLevels;
	const uint8_t tg = out->gen[out->n - 1], tw = out->lanes[out->n - 1];
	out->freezeGen = tg < kGenCap ? tg : kGenCap;
	out->freezeLanes = tw < kLaneCap ? tw : kLaneCap;
	return out->status = kPcieOk;
}

namespace {
bool mailboxOk(const RegIo &io, const Mailbox &mb)
{
	return io.valid() && mb.msgDw && mb.argDw && mb.respDw && !isDalDword(mb.msgDw) && !isDalDword(mb.argDw) &&
	       !isDalDword(mb.respDw);
}

bool send(const RegIo &io, const Mailbox &mb, uint32_t t, PinResult *res, uint32_t msg, uint32_t param, MsgResult *r)
{
	res->messages++;
	const int s = sendPinMsg(io, mb, msg, param, t, r);
	res->writes += r->writes;
	if (s != kOk) {
		res->status = kPinErrMsg;
		return false;
	}
	return true;
}

bool pinClock(const RegIo &io, const Mailbox &mb, uint32_t t, PinResult *res, uint32_t clk, ClkPin *c)
{
	c->clk = clk;
	if (!send(io, mb, t, res, kMsgGetDpmFreqByIndex, (clk << 16) | 0xffu, &c->count)) {
		res->why = "GetDpmFreqByIndex (level count) failed";
		return false;
	}
	c->levels = c->count.out;
	if (!c->levels || c->levels > 16) {
		res->status = kPinErrLevels;
		res->why = "DPM level count is 0 or above 16";
		return false;
	}
	if (!send(io, mb, t, res, kMsgGetDpmFreqByIndex, (clk << 16) | (c->levels - 1), &c->top)) {
		res->why = "GetDpmFreqByIndex (top level) failed";
		return false;
	}
	c->maxMhz = c->top.out & 0x7fffffffu;
	if (!c->maxMhz || c->maxMhz > 0xffffu) {
		res->status = kPinErrFreq;
		res->why = "top DPM level is 0 or above 0xffff MHz";
		return false;
	}
	if (!send(io, mb, t, res, kMsgSetHardMinByFreq, (clk << 16) | c->maxMhz, &c->set)) {
		res->why = "SetHardMinByFreq failed";
		return false;
	}
	c->ok = true;
	return true;
}
}  // namespace

int runPin(const RegIo &io, const Mailbox &mb, const PinPlan &plan, PinResult *res)
{
	if (!res)
		return kPinErrArgs;
	*res = PinResult{};
	if (!mailboxOk(io, mb)) {
		res->why = "arguments";
		return res->status = kPinErrArgs;
	}
	const uint32_t t = plan.timeoutUs ? plan.timeoutUs : kDefaultTimeoutUs;
	if (!pinClock(io, mb, t, res, kClkUclk, &res->uclk) || !pinClock(io, mb, t, res, kClkFclk, &res->fclk))
		return res->status;
	return res->status = kPinOk;
}

int freezePcie(const RegIo &io, const Mailbox &mb, const PcieLevels &levels, uint32_t timeoutUs, PcieFreeze *res)
{
	if (!res)
		return kPinErrArgs;
	*res = PcieFreeze{};
	if (!mailboxOk(io, mb) || levels.status != kPcieOk || !levels.n || levels.n > kNumLinkLevels) {
		res->why = "arguments";
		return res->status = kPinErrArgs;
	}
	for (unsigned l = 0; l < levels.n; l++) {
		res->arg[l] = pcieArg(l, levels.freezeGen, levels.freezeLanes);
		res->n = l + 1;
		const int s = sendPinMsg(io, mb, kMsgOverridePcieParameters, res->arg[l], timeoutUs ? timeoutUs : kDefaultTimeoutUs,
		                         &res->r[l]);
		res->writes += res->r[l].writes;
		if (s != kOk) {
			res->why = "OverridePcieParameters failed";
			return res->status = kPinErrMsg;
		}
	}
	res->sent = true;
	return res->status = kPinOk;
}

const char *pinStatusName(int s)
{
	switch (s) {
	case kPinOk: return "ok";
	case kPinErrArgs: return "bad-args";
	case kPinErrMsg: return "message-failed";
	case kPinErrLevels: return "bad-level-count";
	case kPinErrFreq: return "bad-frequency";
	default: return "?";
	}
}

const char *pcieStatusName(int s)
{
	switch (s) {
	case kPcieOk: return "ok";
	case kPcieErrArgs: return "bad-args";
	case kPcieErrHeader: return "not-the-smu13.0.0-pptable-layout";
	case kPcieErrNoLevels: return "no-levels";
	case kPcieErrValue: return "bad-level-value";
	default: return "?";
	}
}

bool decodeMetrics(const uint8_t *b, uint32_t len, Metrics *m)
{
	if (!b || !m || len < RDNA3_SMU_METRICS_BYTES)
		return false;
	*m = Metrics{};
	for (unsigned i = 0; i < 13; i++) {
		m->clk[i] = le32(b + RDNA3_SMU_M_CURR_CLOCK + 4 * i);
		m->temp[i] = le16(b + RDNA3_SMU_M_TEMPERATURE + 2 * i);
	}
	m->fclkPostDs = le16(b + RDNA3_SMU_M_FCLK_POSTDS);
	m->memclkPostDs = le16(b + RDNA3_SMU_M_MEMCLK_POSTDS);
	m->pcieBusy = le16(b + RDNA3_SMU_M_PCIE_BUSY);
	m->counter = le32(b + RDNA3_SMU_M_COUNTER);
	m->gfxActivity = le16(b + RDNA3_SMU_M_GFX_ACTIVITY);
	m->uclkActivity = le16(b + RDNA3_SMU_M_UCLK_ACTIVITY);
	m->socketPower = le16(b + RDNA3_SMU_M_SOCKET_POWER);
	m->pcieRate = b[RDNA3_SMU_M_PCIE_RATE];
	m->pcieWidth = b[RDNA3_SMU_M_PCIE_WIDTH];
	for (unsigned i = 0; i < 22; i++)
		m->throttling[i] = b[RDNA3_SMU_M_THROTTLING + i];
	for (unsigned i = 0; i < 4; i++) {
		m->d3Entry[i] = le32(b + RDNA3_SMU_M_D3HOT_ENTRY + 4 * i);
		m->d3Exit[i] = le32(b + RDNA3_SMU_M_D3HOT_EXIT + 4 * i);
	}
	return true;
}

uint32_t anomalies(const Metrics &m, const Metrics &base, uint32_t uclkPinMhz, uint32_t fclkPinMhz)
{
	uint32_t a = 0;
	if (uclkPinMhz && static_cast<uint64_t>(m.clk[kClkUclk]) * 100u < static_cast<uint64_t>(uclkPinMhz) * 95u)
		a |= kAnomUclk;
	if (fclkPinMhz && static_cast<uint64_t>(m.clk[kClkFclk]) * 100u < static_cast<uint64_t>(fclkPinMhz) * 95u)
		a |= kAnomFclk;
	if (m.pcieRate != base.pcieRate || m.pcieWidth != base.pcieWidth)
		a |= kAnomPcie;
	for (unsigned i = 0; i < 4; i++)
		if (m.d3Entry[i] > base.d3Entry[i])
			a |= kAnomD3;
	return a;
}

}  // namespace smu13
}  // namespace rdna3
