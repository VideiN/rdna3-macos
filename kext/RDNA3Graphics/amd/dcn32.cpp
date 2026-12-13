// SPDX-License-Identifier: MIT
// RDNA3Graphics — DCN 3.2 Stage A survey / verdict and the VBIOS ROM read. See amd/dcn32.hpp.
#include "amd/dcn32.hpp"

namespace rdna3 {
namespace dcn32 {

namespace {
size_t append(char *buf, size_t len, size_t at, const char *s)
{
	while (*s && at + 1 < len)
		buf[at++] = *s++;
	if (len)
		buf[at < len ? at : len - 1] = 0;
	return at;
}

bool isDmcubReg(Reg r)
{
	const char *n = kRegs[r].name;
	return n[0] == 'D' && n[1] == 'M' && n[2] == 'C' && n[3] == 'U' && n[4] == 'B';
}

bool isPinReg(Reg r)
{
	switch (r) {
	case DC_GPIO_HPD_MASK: case DC_GPIO_HPD_A: case DC_GPIO_HPD_EN: case DC_GPIO_HPD_Y:
	case DC_I2C_CONTROL: case DC_I2C_ARBITRATION: case DC_I2C_SW_STATUS:
	case HPD0_DC_HPD_INT_STATUS: case HPD1_DC_HPD_INT_STATUS: case HPD2_DC_HPD_INT_STATUS:
	case HPD3_DC_HPD_INT_STATUS: case HPD4_DC_HPD_INT_STATUS:
	case HPD0_DC_HPD_CONTROL: case HPD1_DC_HPD_CONTROL: case HPD2_DC_HPD_CONTROL:
	case HPD3_DC_HPD_CONTROL: case HPD4_DC_HPD_CONTROL:
	case DP_AUX0_AUX_CONTROL: case DP_AUX1_AUX_CONTROL: case DP_AUX2_AUX_CONTROL: case DP_AUX3_AUX_CONTROL:
	case DP_AUX4_AUX_CONTROL:
	case DP_AUX0_AUX_ARB_CONTROL: case DP_AUX1_AUX_ARB_CONTROL: case DP_AUX2_AUX_ARB_CONTROL:
	case DP_AUX3_AUX_ARB_CONTROL: case DP_AUX4_AUX_ARB_CONTROL:
	case DP_AUX0_AUX_SW_STATUS: case DP_AUX1_AUX_SW_STATUS: case DP_AUX2_AUX_SW_STATUS:
	case DP_AUX3_AUX_SW_STATUS: case DP_AUX4_AUX_SW_STATUS:
		return true;
	default:
		return false;
	}
}
}  // namespace

void survey(const RegIo &io, const Regs &r, Survey *s)
{
	*s = Survey{};
	if (!io.valid() || !r.ok)
		return;
	for (unsigned i = 0; i < kNumRegs; i++) {
		if (!(kRegs[i].flags & kS) || !r.dw[i])
			continue;
		s->v[i] = io.rreg(io.ctx, r.dw[i]);
		s->read[i] = true;
		s->count++;
	}
	s->timer0 = s->v[DMCUB_TIMER_CURRENT];
	io.mdelay(io.ctx, 1);
	s->timer1 = io.rreg(io.ctx, r.dw[DMCUB_TIMER_CURRENT]);
}

Verdict judge(const Survey &s, bool resolved)
{
	Verdict v{};
	if (!resolved || !s.count)
		v.reasons |= kWhyUnresolved;
	if (!(s.v[CC_DC_PIPE_DIS] & kDcDmcubEnable))
		v.reasons |= kWhyDmcubDisabled;
	if (!(s.v[DCHUBBUB_GLOBAL_TIMER_CNTL] & kGlobalTimerEnable))
		v.reasons |= kWhyTimerDead;
	if (!(s.v[DENTIST_DISPCLK_CNTL] & kDispclkWdividerMask))
		v.reasons |= kWhyDispclkZero;
	if (!(s.v[MICROSECOND_TIME_BASE_DIV] & kUsTimeBaseDivMask))
		v.reasons |= kWhyUsDivZero;
	if (s.v[DMCUB_CNTL] & kDmcubEnable)
		v.reasons |= kWhyDmcubRunning;

	unsigned dmu = 0, dmuZero = 0, dmuOnes = 0, pins = 0, pinsZero = 0, pinsOnes = 0;
	for (unsigned i = 0; i < kNumRegs; i++) {
		if (!s.read[i])
			continue;
		const Reg r = static_cast<Reg>(i);
		if (isDmcubReg(r)) {
			dmu++;
			dmuZero += s.v[i] == 0;
			dmuOnes += s.v[i] == 0xffffffffu;
		}
		if (isPinReg(r)) {
			pins++;
			pinsZero += s.v[i] == 0;
			pinsOnes += s.v[i] == 0xffffffffu;
		}
	}
	if (dmu && (dmuZero == dmu || dmuOnes == dmu))
		v.reasons |= kWhyDmuAllSame;
	if (!pins || pinsZero == pins || pinsOnes == pins)
		v.reasons |= kWhyPinsDead;

	const uint32_t dmubBlock = kWhyUnresolved | kWhyDmcubDisabled | kWhyTimerDead | kWhyDispclkZero | kWhyUsDivZero |
	                           kWhyDmuAllSame;
	v.dmubOk = !(v.reasons & dmubBlock);
	v.pinsOk = !(v.reasons & (kWhyUnresolved | kWhyPinsDead));
	return v;
}

const char *reasonsText(uint32_t reasons, char *buf, size_t len)
{
	static const char *const kNames[] = {"dmcub-disabled", "timer-dead", "dispclk-zero", "us-div-zero",
	                                     "dmu-all-same", "pins-dead", "unresolved", "dmcub-running"};
	size_t at = 0;
	if (len)
		buf[0] = 0;
	bool any = false;
	for (unsigned b = 0; b < sizeof(kNames) / sizeof(kNames[0]); b++) {
		if (!(reasons & (1u << b)))
			continue;
		if (any)
			at = append(buf, len, at, ",");
		at = append(buf, len, at, kNames[b]);
		any = true;
	}
	if (!any)
		append(buf, len, at, "plausible");
	return buf;
}

bool readRom(const RegIo &io, const Regs &r, uint8_t *buf, uint32_t cap, RomResult *res)
{
	*res = RomResult{};
	if (!io.valid() || !r.romIndex || !r.romData || !buf || cap < sizeof(res->header))
		return false;
	uint32_t ctrl = 0;
	if (io.rsmn && r.romOffsetCtrlDw && io.rsmn(io.ctx, r.romOffsetCtrlDw * 4u, &ctrl)) {
		res->smnOk = true;
		res->romOffset = ctrl & kRomOffsetMask;
	}
	res->startIndex = res->romOffset << kRomOffsetShift;

	// header (amdgpu_read_bios_from_rom: AMD_VBIOS_SIGNATURE_END + 1 bytes, read as dwords)
	io.wreg(io.ctx, r.romIndex, res->startIndex);
	for (unsigned i = 0; i < sizeof(res->header) / 4; i++) {
		const uint32_t d = io.rreg(io.ctx, r.romData);
		for (unsigned b = 0; b < 4; b++)
			res->header[i * 4 + b] = static_cast<uint8_t>(d >> (8 * b));
	}
	static const char kSig[] = " 761295520";   // AMD_VBIOS_SIGNATURE at AMD_VBIOS_SIGNATURE_OFFSET 0x30
	res->sigOk = res->header[0] == 0x55 && res->header[1] == 0xAA;
	for (unsigned i = 0; res->sigOk && i < sizeof(kSig) - 1; i++)
		res->sigOk = res->header[0x30 + i] == static_cast<uint8_t>(kSig[i]);
	if (!res->sigOk)
		return false;
	uint32_t len = static_cast<uint32_t>(res->header[2]) << 9;   // AMD_VBIOS_LENGTH
	len = (len + 3) & ~3u;
	if (!len || len > cap || len > kRomMax)
		return false;
	io.wreg(io.ctx, r.romIndex, res->startIndex);
	for (uint32_t i = 0; i < len / 4; i++) {
		const uint32_t d = io.rreg(io.ctx, r.romData);
		for (unsigned b = 0; b < 4; b++)
			buf[i * 4 + b] = static_cast<uint8_t>(d >> (8 * b));
	}
	res->length = len;
	// check_atom_bios: the ROM header pointer at 0x48, "ATOM" at +4
	const uint32_t hdr = buf[0x48] | (static_cast<uint32_t>(buf[0x49]) << 8);
	res->atomOk = hdr + 8 <= len && buf[hdr + 4] == 'A' && buf[hdr + 5] == 'T' && buf[hdr + 6] == 'O' &&
	              buf[hdr + 7] == 'M';
	return true;
}

}  // namespace dcn32
}  // namespace rdna3
