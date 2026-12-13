// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 023 / Phase 5.1: DCN 3.2 (DMU hw_id 271) on a rombar=0 cold boot.
//   Stage A  read-only survey of DMCUB / clocks / timer / HPD / AUX / I2C / OTG state, published as RDNA3Dcn32.survey,
//            with the plausibility verdict that gates Stage B (DMUB) and Stage C (HPD / AUX / DDC) (answer 023 P1).
//   Stage C' the VBIOS through SMUIO ROM_INDEX / ROM_DATA and its display object table (answer 023 item 4).
//   Stage B  DMUB: PSP LOAD_IP_FW(51), dmub_srv_hw_init, auto-load, GPINT version, INBOX1 QUERY_FEATURE_CAPS
//            (answer 023-2 option B0: no clock / timer / DAL-SMU write; any failure resets the DMCUB back).
//   Stage C  per VBIOS connector: HPD sense (read-only, DC_HPD_EN is already 1), DP: upstream AUX init + DPCD +
//            I2C-over-AUX EDID; HDMI: DC_I2C EDID when a sink is sensed; no sink: read-only engine probe.
// Every register resolves through IpRegTable against the golden DMU / SMUIO / NBIF bases (resolveExact); every write
// goes through the allow-list, counted against the DCN sub-budget. Nothing here touches OTG / HUBP / DPP / OPP / DCCG
// pixel clocks / DIG / PHY.
#include "RDNA3Graphics.hpp"

#include <IOKit/IOLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/cp_layout.hpp"
#include "amd/dcn32.hpp"
#include "amd/dcn32_ddc.hpp"
#include "amd/dmub32.hpp"
#include "amd/psp13.hpp"
#include "amd/psp_ucode.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/reg_base.hpp"
#include "amd/vbios_obj.hpp"

#define LOG(fmt, ...) IOLog("[RDNA3] " fmt "\n", ##__VA_ARGS__)

using namespace rdna3;

extern "C" {
extern const unsigned char rdna3_fw_dcn_3_2_0_dmcub[];
extern const unsigned int rdna3_fw_dcn_3_2_0_dmcub_len;
extern const unsigned int rdna3_fw_dcn_3_2_0_dmcub_crc32;
extern const char rdna3_fw_dcn_3_2_0_dmcub_sha256[];
}

static_assert(cplayout::kDmubLo == dmub32::kDmubLo && cplayout::kDmubHi == dmub32::kDmubHi, "DMUB reservation");
static_assert(dmub32::kGfxFwTypeDmub == 51, "GFX_FW_TYPE_DMUB");

namespace {
bool bootArg(const char *name)
{
	uint32_t v = 0;
	return PE_parse_boot_argn(name, &v, sizeof(v));
}
void dNum(OSDictionary *d, const char *k, uint64_t v, unsigned bits = 32)
{
	if (OSNumber *n = OSNumber::withNumber(v, bits)) {
		d->setObject(k, n);
		n->release();
	}
}
void dBool(OSDictionary *d, const char *k, bool v) { d->setObject(k, v ? kOSBooleanTrue : kOSBooleanFalse); }
void dStr(OSDictionary *d, const char *k, const char *v)
{
	if (OSString *s = OSString::withCString(v)) {
		d->setObject(k, s);
		s->release();
	}
}
void dData(OSDictionary *d, const char *k, const void *p, uint32_t len)
{
	if (OSData *o = OSData::withBytes(p, len)) {
		d->setObject(k, o);
		o->release();
	}
}

bool resolve(const IpRegTable &t, uint16_t hw, uint8_t seg, uint32_t local, uint32_t expect, uint32_t *out)
{
	uint32_t dw = 0;
	if (!t.regOffset(hw, 0, seg, local, &dw) || dw != expect) {
		LOG("dcn: offset check FAILED: hw_id %u seg %u local 0x%x -> 0x%x (expected 0x%x)", hw, seg, local, dw, expect);
		return false;
	}
	*out = dw;
	return true;
}
}  // namespace

bool RDNA3Graphics::allowWriteDcn(uint32_t dw)
{
	if (writeAllowed(dw))
		return true;
	if (dcnAllowN_ >= kDcnWriteBudget || !allowWrite(dw))
		return false;
	dcnAllowN_++;
	return true;
}

bool RDNA3Graphics::dcnResolve()
{
	dcn32::Regs &r = *dcnRegs_;
	memset(&r, 0, sizeof(r));
	unsigned bad = 0;
	for (unsigned i = 0; i < dcn32::kNumRegs; i++) {
		const dcn32::RegDef &d = dcn32::kRegs[i];
		if (!resolve(*regs_, hwid::kDmu, d.seg, d.local, dcn32::goldenDw(static_cast<dcn32::Reg>(i)), &r.dw[i]))
			bad++;
	}
	if (!resolve(*regs_, hwid::kSmuio, 0, dcn32::kSmuioRomIndexLocal, dcn32::kSmuioRomIndexGolden, &r.romIndex) ||
	    !resolve(*regs_, hwid::kSmuio, 0, dcn32::kSmuioRomDataLocal, dcn32::kSmuioRomDataGolden, &r.romData))
		r.romIndex = r.romData = 0;
	if (!resolve(*regs_, hwid::kNbif, 5, dcn32::kNbioRomOffsetCtrlLocal, dcn32::kNbioRomOffsetCtrlGolden,
	             &r.romOffsetCtrlDw))
		r.romOffsetCtrlDw = 0;
	for (unsigned i = 0; i < dcn32::kNumRegs && !bad; i++)
		if (!regInRange(r.dw[i]))
			bad++;
	r.ok = bad == 0;
	return r.ok;
}

void RDNA3Graphics::dcnPublishSurvey(OSDictionary *top, const dcn32::Survey &s, const dcn32::Verdict &v)
{
	if (OSDictionary *sd = OSDictionary::withCapacity(dcn32::kNumRegs)) {
		for (unsigned i = 0; i < dcn32::kNumRegs; i++)
			if (s.read[i])
				dNum(sd, dcn32::kRegs[i].name, s.v[i]);
		dNum(sd, "DMCUB_TIMER_CURRENT+1ms", s.timer1);
		top->setObject("survey", sd);
		sd->release();
	}
	char why[160];
	dStr(top, "verdict", dcn32::reasonsText(v.reasons, why, sizeof(why)));
	dNum(top, "verdict_bits", v.reasons);
	dBool(top, "dmub_allowed", v.dmubOk);
	dBool(top, "pins_allowed", v.pinsOk);
	dNum(top, "survey_count", s.count);
	LOG("dcn: Stage A survey %u registers: CC_DC_PIPE_DIS 0x%08x DMCUB_CNTL 0x%08x CNTL2 0x%08x SCRATCH0 0x%08x "
	    "GLOBAL_TIMER 0x%08x DENTIST_DISPCLK 0x%08x US_DIV 0x%08x DC_IP_REQUEST 0x%08x DMCUB timer 0x%x -> 0x%x",
	    s.count, s.v[dcn32::CC_DC_PIPE_DIS], s.v[dcn32::DMCUB_CNTL], s.v[dcn32::DMCUB_CNTL2],
	    s.v[dcn32::DMCUB_SCRATCH0], s.v[dcn32::DCHUBBUB_GLOBAL_TIMER_CNTL], s.v[dcn32::DENTIST_DISPCLK_CNTL],
	    s.v[dcn32::MICROSECOND_TIME_BASE_DIV], s.v[dcn32::DC_IP_REQUEST_CNTL], s.timer0, s.timer1);
	LOG("dcn: Stage A HPD0..4 INT_STATUS %08x %08x %08x %08x %08x CONTROL %08x %08x %08x %08x %08x GPIO_HPD_Y %08x",
	    s.v[dcn32::HPD0_DC_HPD_INT_STATUS], s.v[dcn32::HPD1_DC_HPD_INT_STATUS], s.v[dcn32::HPD2_DC_HPD_INT_STATUS],
	    s.v[dcn32::HPD3_DC_HPD_INT_STATUS], s.v[dcn32::HPD4_DC_HPD_INT_STATUS], s.v[dcn32::HPD0_DC_HPD_CONTROL],
	    s.v[dcn32::HPD1_DC_HPD_CONTROL], s.v[dcn32::HPD2_DC_HPD_CONTROL], s.v[dcn32::HPD3_DC_HPD_CONTROL],
	    s.v[dcn32::HPD4_DC_HPD_CONTROL], s.v[dcn32::DC_GPIO_HPD_Y]);
	LOG("dcn: Stage A verdict: %s (DMUB %s, HPD/AUX/DDC %s)", why, v.dmubOk ? "allowed" : "BLOCKED",
	    v.pinsOk ? "allowed" : "BLOCKED");
}

uint32_t RDNA3Graphics::dcnVbios(OSDictionary *top, uint8_t *img, vbios::Connector *c, unsigned *nconn)
{
	*nconn = 0;
	OSDictionary *vd = OSDictionary::withCapacity(12);
	if (!vd)
		return 0;
	const char *st = "not-run";
	const dcn32::Regs &r = *dcnRegs_;
	dcn32::RomResult rr{};
	if (!img) {
		st = "no-memory";
	} else if (!r.romIndex || !r.romData) {
		st = "unresolved";
	} else if (!allowWriteDcn(r.romIndex)) {
		st = "allow-list-full";
	} else if (!dcn32::readRom(makeIo(), r, img, dcn32::kRomMax, &rr)) {
		st = rr.sigOk ? "bad-length" : "no-signature";
	} else {
		st = rr.atomOk ? "ok" : "no-atom-header";
		vbiosLen_ = rr.length;
		char pn[48];
		dStr(vd, "part_number", vbios::partNumber(img, rr.length, pn, sizeof(pn)));
		const unsigned n = rr.atomOk ? vbios::parse(img, rr.length, c, vbios::kMaxConnectors) : 0;
		vbiosConnectors_ = n;
		*nconn = n;
		if (OSArray *a = OSArray::withCapacity(n ? n : 1)) {
			for (unsigned i = 0; i < n; i++) {
				OSDictionary *cd = OSDictionary::withCapacity(9);
				if (!cd)
					continue;
				dNum(cd, "path", c[i].path, 8);
				dStr(cd, "type", vbios::typeName(c[i].type));
				dNum(cd, "hpd", c[i].hpd, 8);
				dNum(cd, "line", c[i].line, 8);
				dNum(cd, "transmitter", static_cast<uint8_t>(c[i].transmitter), 8);
				dNum(cd, "i2c_id", c[i].i2cId, 8);
				dNum(cd, "hpd_id", c[i].hpdId, 8);
				dNum(cd, "connector_id", c[i].connectorId, 16);
				dNum(cd, "encoder_id", c[i].encoderId, 16);
				a->setObject(cd);
				cd->release();
				LOG("dcn: VBIOS path %u %s HPD%d %s%d DIG%c (connector 0x%04x encoder 0x%04x i2c 0x%02x hpd_id %u)",
				    c[i].path, vbios::typeName(c[i].type), c[i].hpd == 0xFF ? -1 : c[i].hpd,
				    c[i].type == vbios::kHDMI ? "DDC" : "AUX", c[i].line == 0xFF ? -1 : c[i].line,
				    c[i].transmitter < 0 ? '?' : 'A' + c[i].transmitter, c[i].connectorId, c[i].encoderId,
				    c[i].i2cId, c[i].hpdId);
			}
			vd->setObject("connectors", a);
			a->release();
		}
		dData(vd, "image", img, rr.length);   // read from the card at boot; never committed
		LOG("dcn: VBIOS %u bytes from ROM offset 0x%x (index 0x%x), part %s, %u connectors", rr.length, rr.romOffset,
		    rr.startIndex, pn, n);
	}
	dStr(vd, "state", st);
	dNum(vd, "rom_offset", rr.romOffset);
	dNum(vd, "start_index", rr.startIndex);
	dNum(vd, "length", rr.length);
	dBool(vd, "smn_ok", rr.smnOk);
	dBool(vd, "signature_ok", rr.sigOk);
	dBool(vd, "atom_ok", rr.atomOk);
	dData(vd, "header", rr.header, sizeof(rr.header));
	top->setObject("vbios", vd);
	vd->release();
	LOG("dcn: Stage C' VBIOS: %s", st);
	return rr.atomOk ? rr.length : 0;
}

void RDNA3Graphics::dcnSurveyAgain(OSDictionary *top, const char *key)
{
	dcn32::Survey *s = static_cast<dcn32::Survey *>(IOMalloc(sizeof(dcn32::Survey)));
	if (!s)
		return;
	dcn32::survey(makeIo(), *dcnRegs_, s);
	if (OSDictionary *sd = OSDictionary::withCapacity(dcn32::kNumRegs)) {
		for (unsigned i = 0; i < dcn32::kNumRegs; i++)
			if (s->read[i])
				dNum(sd, dcn32::kRegs[i].name, s->v[i]);
		dNum(sd, "DMCUB_TIMER_CURRENT+1ms", s->timer1);
		top->setObject(key, sd);
		sd->release();
	}
	LOG("dcn: %s: DMCUB_CNTL 0x%08x CNTL2 0x%08x SCRATCH0 0x%08x GLOBAL_TIMER 0x%08x DMCUB timer 0x%x -> 0x%x "
	    "INT_STATUS 0x%08x",
	    key, s->v[dcn32::DMCUB_CNTL], s->v[dcn32::DMCUB_CNTL2], s->v[dcn32::DMCUB_SCRATCH0],
	    s->v[dcn32::DCHUBBUB_GLOBAL_TIMER_CNTL], s->timer0, s->timer1, s->v[dcn32::DMCUB_INTERRUPT_STATUS]);
	IOFree(s, sizeof(dcn32::Survey));
}

void RDNA3Graphics::dcnStageB(OSDictionary *top, const uint8_t *vbios, uint32_t vbiosLen)
{
	OSDictionary *bd = OSDictionary::withCapacity(24);
	if (!bd)
		return;
	const char *st = "not-run";
	dmub32::FwInfo fw{};
	dmub32::Result res{};
	psp13::NpRecord rec{};
	const uint32_t crc = psp::crc32(rdna3_fw_dcn_3_2_0_dmcub, rdna3_fw_dcn_3_2_0_dmcub_len);
	const int pst = dmub32::parseFw(rdna3_fw_dcn_3_2_0_dmcub, rdna3_fw_dcn_3_2_0_dmcub_len, &fw);
	const uint64_t stageOff = regs::kNpFwBufVramOffset + ((npFwBufUsed_ + 0xFFFu) & ~0xFFFu);
	const uint32_t stageMax = static_cast<uint32_t>(regs::kNpFwBufVramOffset + regs::kNpFwBufMax - stageOff);
	const dmub32::Layout lay = dmub32::makeLayout(km_.lay.fbBase, vbiosLen, fw);
	LOG("dcn: Stage B: dmcub.bin %u B crc32 0x%08x (build 0x%08x) sha256 %.16s... ucode 0x%08x inst 0x%x meta v0x%08x "
	    "fw_region 0x%x trace 0x%x (slot %u) parse %s",
	    rdna3_fw_dcn_3_2_0_dmcub_len, crc, rdna3_fw_dcn_3_2_0_dmcub_crc32, rdna3_fw_dcn_3_2_0_dmcub_sha256,
	    fw.ucodeVersion, fw.instConst, fw.metaVersion, fw.fwRegion, fw.trace, fw.metaSlot, dmub32::statusName(pst));
	unsigned allowed = 0;
	for (unsigned i = 0; i < dmub32::kWriteSetCount; i++)
		allowed += allowWriteDcn(dcnRegs_->dw[dmub32::kWriteSet[i]]);
	if (crc != rdna3_fw_dcn_3_2_0_dmcub_crc32) {
		st = "fw-crc-mismatch";
	} else if (pst != dmub32::kOk) {
		st = "fw-parse-failed";
	} else if (fw.ucodeVersion != dmub32::kExpectedVersion || fw.metaVersion != dmub32::kExpectedVersion) {
		st = "fw-version-unexpected";
	} else if (!lay.ok) {
		st = "layout";
	} else if (!kmTmrOk_ || !km_.created || !npFwBufUsed_) {
		st = "skipped:psp-km-not-ready";
	} else if (allowed != dmub32::kWriteSetCount) {
		st = "allow-list-full";
	} else {
		const psp13::NpPiece piece{fw.psp, fw.pspSize, dmub32::kGfxFwTypeDmub, 0, "DMUB"};
		const int lst = psp13::loadIpFw(km_, piece, stageOff, stageMax, &rec);
		LOG("dcn: Stage B: LOAD_IP_FW DMUB type %u %u B @0x%llx %s resp.status 0x%08x fence %u/%u wait %u us",
		    rec.fwType, rec.size, rec.mc, psp13::kmStatusName(lst), rec.cmd.respStatus, rec.cmd.fenceSeen,
		    rec.cmd.fenceExpected, rec.cmd.waitUs);
		if (lst != psp13::kKmOk || rec.cmd.respStatus != 0) {
			st = "psp-load-failed";
		} else {
			const dmub32::MemIo mem{this, ioVramWrite, ioVramRead};
			const int bst = dmub32::bringUp(makeIo(), *dcnRegs_, mem, lay, vbios, vbiosLen, dmub32::kExpectedVersion,
			                                &res);
			dmubBooted_ = res.released && !res.resetAfter;
			st = bst == dmub32::kOk ? "ok" : "failed";
			LOG("dcn: Stage B: DMUB %s (%s at %s): reset_before %d booted %d SCRATCH0 0x%08x in %u us, version 0x%08x "
			    "(%s), caps %s hdr 0x%08x psr %u mclk_sw %u subvp_psr %u gecc %u replay %u, rptr/wptr 0x%x/0x%x in %u "
			    "us, INT_STATUS 0x%08x faults 0x%x/0x%x/0x%x, %u writes%s",
			    st, dmub32::statusName(bst), res.step ? res.step : "?", res.resetBefore, res.booted, res.bootStatus,
			    res.bootUs, res.version, res.versionOk ? "ok" : "MISMATCH", res.capsOk ? "ok" : "FAIL",
			    res.capsHeader, res.caps.psr, res.caps.fwAssistedMclkSwitchVer, res.caps.subvpPsrSupport,
			    res.caps.geccEnable, res.caps.replaySupported, res.rptr, res.wptr, res.ringUs, res.intStatus,
			    res.faultUndef, res.faultIfetch, res.faultDwrite, res.writes,
			    res.resetAfter ? ", DMCUB reset back" : "");
			dStr(bd, "result", dmub32::statusName(bst));
			dStr(bd, "step", res.step ? res.step : "?");
		}
	}
	dStr(bd, "state", st);
	dNum(bd, "fw_crc32", crc);
	dNum(bd, "fw_ucode_version", fw.ucodeVersion);
	dNum(bd, "fw_meta_version", fw.metaVersion);
	dNum(bd, "fw_region", fw.fwRegion);
	dNum(bd, "fw_trace", fw.trace);
	dNum(bd, "psp_payload", fw.pspSize);
	dNum(bd, "stage_mc", rec.mc, 64);
	dNum(bd, "psp_resp_status", rec.cmd.respStatus);
	dNum(bd, "cw3_mc", lay.cw3.mc, 64);
	dNum(bd, "cw3_size", lay.cw3.size);
	dNum(bd, "cw4_mc", lay.cw4.mc, 64);
	dNum(bd, "cw5_mc", lay.cw5.mc, 64);
	dNum(bd, "cw5_size", lay.cw5.size);
	dNum(bd, "cw6_mc", lay.cw6.mc, 64);
	dNum(bd, "cw6_size", lay.cw6.size);
	dBool(bd, "reset_before", res.resetBefore);
	dBool(bd, "booted", res.booted);
	dNum(bd, "boot_status", res.bootStatus);
	dNum(bd, "boot_us", res.bootUs);
	dNum(bd, "version", res.version);
	dBool(bd, "version_ok", res.versionOk);
	dBool(bd, "caps_ok", res.capsOk);
	dNum(bd, "caps_header", res.capsHeader);
	dData(bd, "caps", &res.caps, sizeof(res.caps));
	dNum(bd, "inbox1_rptr", res.rptr);
	dNum(bd, "inbox1_wptr", res.wptr);
	dNum(bd, "ring_us", res.ringUs);
	dNum(bd, "int_status", res.intStatus);
	dNum(bd, "fault_undef_addr", res.faultUndef);
	dNum(bd, "fault_ifetch_addr", res.faultIfetch);
	dNum(bd, "fault_dwrite_addr", res.faultDwrite);
	dBool(bd, "reset_after", res.resetAfter);
	dNum(bd, "writes", res.writes);
	top->setObject("dmub", bd);
	bd->release();
}

void RDNA3Graphics::dcnStageC(OSDictionary *top, const vbios::Connector *conn, unsigned n)
{
	OSArray *arr = OSArray::withCapacity(n ? n : 1);
	if (!arr)
		return;
	ddc::Ctx c{makeIo(), *dcnRegs_, conn, n, 0};
	// allow-list: per DP connector its AUX block + pad, per HDMI connector the DC_I2C engine + its DDC line
	static const dcn32::Reg kAuxRegs[5][7] = {
		{dcn32::DP_AUX0_AUX_CONTROL, dcn32::DP_AUX0_AUX_SW_CONTROL, dcn32::DP_AUX0_AUX_ARB_CONTROL,
		 dcn32::DP_AUX0_AUX_INTERRUPT_CONTROL, dcn32::DP_AUX0_AUX_SW_DATA, dcn32::DP_AUX0_AUX_DPHY_TX_CONTROL,
		 dcn32::DP_AUX0_AUX_DPHY_RX_CONTROL0},
		{dcn32::DP_AUX1_AUX_CONTROL, dcn32::DP_AUX1_AUX_SW_CONTROL, dcn32::DP_AUX1_AUX_ARB_CONTROL,
		 dcn32::DP_AUX1_AUX_INTERRUPT_CONTROL, dcn32::DP_AUX1_AUX_SW_DATA, dcn32::DP_AUX1_AUX_DPHY_TX_CONTROL,
		 dcn32::DP_AUX1_AUX_DPHY_RX_CONTROL0},
		{dcn32::DP_AUX2_AUX_CONTROL, dcn32::DP_AUX2_AUX_SW_CONTROL, dcn32::DP_AUX2_AUX_ARB_CONTROL,
		 dcn32::DP_AUX2_AUX_INTERRUPT_CONTROL, dcn32::DP_AUX2_AUX_SW_DATA, dcn32::DP_AUX2_AUX_DPHY_TX_CONTROL,
		 dcn32::DP_AUX2_AUX_DPHY_RX_CONTROL0},
		{dcn32::DP_AUX3_AUX_CONTROL, dcn32::DP_AUX3_AUX_SW_CONTROL, dcn32::DP_AUX3_AUX_ARB_CONTROL,
		 dcn32::DP_AUX3_AUX_INTERRUPT_CONTROL, dcn32::DP_AUX3_AUX_SW_DATA, dcn32::DP_AUX3_AUX_DPHY_TX_CONTROL,
		 dcn32::DP_AUX3_AUX_DPHY_RX_CONTROL0},
		{dcn32::DP_AUX4_AUX_CONTROL, dcn32::DP_AUX4_AUX_SW_CONTROL, dcn32::DP_AUX4_AUX_ARB_CONTROL,
		 dcn32::DP_AUX4_AUX_INTERRUPT_CONTROL, dcn32::DP_AUX4_AUX_SW_DATA, dcn32::DP_AUX4_AUX_DPHY_TX_CONTROL,
		 dcn32::DP_AUX4_AUX_DPHY_RX_CONTROL0},
	};
	static const dcn32::Reg kDdcMask[5] = {dcn32::DC_GPIO_DDC1_MASK, dcn32::DC_GPIO_DDC2_MASK, dcn32::DC_GPIO_DDC3_MASK,
	                                       dcn32::DC_GPIO_DDC4_MASK, dcn32::DC_GPIO_DDC5_MASK};
	static const dcn32::Reg kDdcSetup[5] = {dcn32::DC_I2C_DDC1_SETUP, dcn32::DC_I2C_DDC2_SETUP,
	                                        dcn32::DC_I2C_DDC3_SETUP, dcn32::DC_I2C_DDC4_SETUP,
	                                        dcn32::DC_I2C_DDC5_SETUP};
	static const dcn32::Reg kAuxStatus[5] = {dcn32::DP_AUX0_AUX_SW_STATUS, dcn32::DP_AUX1_AUX_SW_STATUS,
	                                         dcn32::DP_AUX2_AUX_SW_STATUS, dcn32::DP_AUX3_AUX_SW_STATUS,
	                                         dcn32::DP_AUX4_AUX_SW_STATUS};
	static const dcn32::Reg kAuxArb[5] = {dcn32::DP_AUX0_AUX_ARB_CONTROL, dcn32::DP_AUX1_AUX_ARB_CONTROL,
	                                      dcn32::DP_AUX2_AUX_ARB_CONTROL, dcn32::DP_AUX3_AUX_ARB_CONTROL,
	                                      dcn32::DP_AUX4_AUX_ARB_CONTROL};
	bool auxDone[5] = {};
	uint8_t *edid = static_cast<uint8_t *>(IOMalloc(256));
	for (unsigned i = 0; i < n && edid; i++) {
		const vbios::Connector &k = conn[i];
		OSDictionary *cd = OSDictionary::withCapacity(24);
		if (!cd)
			continue;
		dNum(cd, "path", k.path, 8);
		dStr(cd, "type", vbios::typeName(k.type));
		dNum(cd, "hpd", k.hpd, 8);
		dNum(cd, "line", k.line, 8);
		const char *st = "not-run";
		const bool valid = k.hpd < 5 && k.line < 5 && (k.type == vbios::kDP || k.type == vbios::kHDMI);
		const bool sensed = valid && ddc::hpdSensed(c, k.hpd);
		dBool(cd, "hpd_sense", sensed);
		ddc::Diag dg{};
		if (!valid) {
			st = "unsupported-connector";
		} else if (!sensed) {
			// no AUX / I2C traffic on an empty connector (as Linux): read-only engine probe
			if (k.type == vbios::kDP) {
				dNum(cd, "probe_aux_sw_status", c.io.rreg(c.io.ctx, dcnRegs_->dw[kAuxStatus[k.line]]));
				dNum(cd, "probe_aux_arb", c.io.rreg(c.io.ctx, dcnRegs_->dw[kAuxArb[k.line]]));
			} else {
				dNum(cd, "probe_i2c_sw_status", c.io.rreg(c.io.ctx, dcnRegs_->dw[dcn32::DC_I2C_SW_STATUS]));
				dNum(cd, "probe_i2c_arb", c.io.rreg(c.io.ctx, dcnRegs_->dw[dcn32::DC_I2C_ARBITRATION]));
			}
			st = "no-sink:engine-probe-only";
		} else if (k.type == vbios::kDP) {
			unsigned ok = 0;
			for (dcn32::Reg x : kAuxRegs[k.line])
				ok += allowWriteDcn(dcnRegs_->dw[x]);
			ok += allowWriteDcn(dcnRegs_->dw[kDdcMask[k.line]]);
			ok += allowWriteDcn(dcnRegs_->dw[dcn32::DC_GPIO_AUX_CTRL_5]);
			if (ok != 9) {
				st = "allow-list-full";
			} else {
				if (!auxDone[k.line]) {
					dNum(cd, "aux_init_writes", ddc::auxInit(c, k.line, k.hpd));
					auxDone[k.line] = true;
				}
				uint8_t caps[16] = {}, ext[16] = {}, mstm = 0, dsc = 0, sink[2] = {};
				const int rc0 = ddc::dpcdRead(c, k.line, 0x0000, caps, 16, &dg);
				const int rcx = rc0 == ddc::kOk ? ddc::dpcdRead(c, k.line, 0x2200, ext, 16, &dg) : rc0;
				const int rcm = rc0 == ddc::kOk ? ddc::dpcdRead(c, k.line, 0x0021, &mstm, 1, &dg) : rc0;
				const int rcd = rc0 == ddc::kOk ? ddc::dpcdRead(c, k.line, 0x0060, &dsc, 1, &dg) : rc0;
				const int rcs = rc0 == ddc::kOk ? ddc::dpcdRead(c, k.line, 0x0200, sink, 2, &dg) : rc0;
				dStr(cd, "dpcd_rc", ddc::errName(rc0));
				if (rc0 == ddc::kOk) {
					dData(cd, "dpcd_0000", caps, 16);
					if (rcx == ddc::kOk)
						dData(cd, "dpcd_2200", ext, 16);
					const ddc::DpcdInfo di = ddc::decodeDpcd(caps, ext, rcx == ddc::kOk, rcm == ddc::kOk ? mstm : 0,
					                                         rcd == ddc::kOk ? dsc : 0, sink);
					dNum(cd, "dpcd_rev", di.rev, 8);
					dNum(cd, "max_link_rate", di.maxLinkRate, 8);
					dNum(cd, "max_lanes", di.maxLanes, 8);
					dBool(cd, "enhanced_framing", di.enhancedFraming);
					dBool(cd, "tps3", di.tps3);
					dBool(cd, "tps4", di.tps4);
					dBool(cd, "mst", di.mst);
					dBool(cd, "dsc", di.dsc);
					dNum(cd, "sink_count", rcs == ddc::kOk ? di.sinkCount : 0xFF, 8);
					LOG("dcn: Stage C path %u DP AUX%u: DPCD rev 0x%02x max rate 0x%02x x%u lanes ef %d tps3 %d tps4 %d "
					    "mst %d dsc %d sink_count %u (ext %s)",
					    k.path, k.line, di.rev, di.maxLinkRate, di.maxLanes, di.enhancedFraming, di.tps3, di.tps4, di.mst,
					    di.dsc, di.sinkCount, ddc::errName(rcx));
				}
				unsigned len = 0;
				const int rce = ddc::readEdid(c, true, k.line, edid, &len, &dg);
				dStr(cd, "edid_rc", ddc::errName(rce));
				if (len)
					dData(cd, "edid", edid, len);
				const ddc::EdidInfo ei = ddc::decodeEdid(edid, len);
				if (ei.ok) {
					dStr(cd, "monitor_vendor", ei.vendor);
					dStr(cd, "monitor_name", ei.name);
					dNum(cd, "monitor_product", ei.product, 16);
					dNum(cd, "preferred_h", ei.hActive, 16);
					dNum(cd, "preferred_v", ei.vActive, 16);
					dNum(cd, "preferred_mhz", ei.refreshMilliHz);
					dNum(cd, "preferred_pclk_khz", ei.pixelClockKhz);
				}
				LOG("dcn: Stage C path %u DP AUX%u: EDID %s %u B %s \"%s\" 0x%04x %ux%u@%u.%03u Hz (pclk %u kHz), %u "
				    "txns, %u defers, %u timeouts, last SW_STATUS 0x%08x",
				    k.path, k.line, ddc::errName(rce), len, ei.vendor, ei.name, ei.product, ei.hActive, ei.vActive,
				    ei.refreshMilliHz / 1000, ei.refreshMilliHz % 1000, ei.pixelClockKhz, dg.txns, dg.retries,
				    dg.timeouts, dg.status);
				st = rce == ddc::kOk && rc0 == ddc::kOk ? "dpcd+edid" : rce == ddc::kOk ? "edid" : "failed";
			}
		} else {
			unsigned ok = 0;
			static const dcn32::Reg kI2c[] = {dcn32::DC_I2C_CONTROL, dcn32::DC_I2C_ARBITRATION,
			                                  dcn32::DC_I2C_TRANSACTION0, dcn32::DC_I2C_TRANSACTION1, dcn32::DC_I2C_DATA};
			for (dcn32::Reg x : kI2c)
				ok += allowWriteDcn(dcnRegs_->dw[x]);
			ok += allowWriteDcn(dcnRegs_->dw[kDdcSetup[k.line]]);
			if (ok != 6) {
				st = "allow-list-full";
			} else {
				unsigned len = 0;
				const int rce = ddc::readEdid(c, false, k.line, edid, &len, &dg);
				dStr(cd, "edid_rc", ddc::errName(rce));
				if (len)
					dData(cd, "edid", edid, len);
				const ddc::EdidInfo ei = ddc::decodeEdid(edid, len);
				if (ei.ok) {
					dStr(cd, "monitor_vendor", ei.vendor);
					dStr(cd, "monitor_name", ei.name);
				}
				LOG("dcn: Stage C path %u HDMI DDC%u: EDID %s %u B %s \"%s\" %ux%u", k.path, k.line + 1,
				    ddc::errName(rce), len, ei.vendor, ei.name, ei.hActive, ei.vActive);
				st = rce == ddc::kOk ? "edid" : "failed";
			}
		}
		dStr(cd, "state", st);
		dNum(cd, "txns", dg.txns);
		dNum(cd, "defers", dg.retries);
		dNum(cd, "timeouts", dg.timeouts);
		dNum(cd, "last_status", dg.status);
		dNum(cd, "last_arb", dg.arb);
		arr->setObject(cd);
		cd->release();
		LOG("dcn: Stage C path %u %s HPD%u %s", k.path, vbios::typeName(k.type), k.hpd, st);
	}
	if (edid)
		IOFree(edid, 256);
	top->setObject("connectors", arr);
	arr->release();
	dNum(top, "stage_c_writes", c.writes);
}

void RDNA3Graphics::dcnStop()
{
	if (!dmubBooted_ || !dcnRegs_)
		return;
	bool halted = false;
	uint32_t w = 0;
	dmub32::reset(makeIo(), *dcnRegs_, &w, &halted);
	dmubBooted_ = false;
	LOG("dcn: stop: DMCUB reset (STOP_FW %s, %u writes)", halted ? "acked" : "not acked", w);
}

void RDNA3Graphics::runDcn32()
{
	OSDictionary *top = OSDictionary::withCapacity(16);
	if (!top)
		return;
	const char *st = "not-run";
	const bool nodcn = bootArg("-rdna3-nodcn") || bootArg("-rdna3-nocp");
	uint8_t *img = nullptr;
	if (!regsOk_ || !regs_) {
		st = "no-discovery";
	} else if (!(dcnRegs_ = static_cast<dcn32::Regs *>(IOMalloc(sizeof(dcn32::Regs))))) {
		st = "no-memory";
	} else if (!dcnResolve()) {
		st = "unresolved";
	} else {
		// Stage A: reads only, every boot (also with -rdna3-nodcn)
		dcn32::Survey *s = static_cast<dcn32::Survey *>(IOMalloc(sizeof(dcn32::Survey)));
		if (!s) {
			st = "no-memory";
		} else {
			dcn32::survey(makeIo(), *dcnRegs_, s);
			const dcn32::Verdict v = dcn32::judge(*s, dcnRegs_->ok);
			dcnVerdict_ = v;
			dcnPublishSurvey(top, *s, v);
			IOFree(s, sizeof(dcn32::Survey));
			if (nodcn) {
				st = "disabled:-rdna3-nodcn";
			} else {
				// Stage C': the VBIOS (kept for CW3 and the connector table)
				img = static_cast<uint8_t *>(IOMalloc(dcn32::kRomMax));
				vbios::Connector conn[vbios::kMaxConnectors];
				unsigned nconn = 0;
				const uint32_t vlen = dcnVbios(top, img, conn, &nconn);
				// Stage B (answer 023-2 B0): timer-dead / dmcub-running are not blockers; every other reason is
				const uint32_t bBlock = v.reasons & ~(dcn32::kWhyTimerDead | dcn32::kWhyDmcubRunning | dcn32::kWhyPinsDead);
				if (bBlock) {
					char why[160];
					dStr(top, "dmub_skipped", dcn32::reasonsText(bBlock, why, sizeof(why)));
					LOG("dcn: Stage B skipped: %s", why);
				} else {
					dcnStageB(top, vlen ? img : nullptr, vlen);
					dcnSurveyAgain(top, "survey_after_b");
				}
				// Stage C (answer 023-2): connectors from the VBIOS table, pins alive
				if (v.pinsOk && nconn)
					dcnStageC(top, conn, nconn);
				else
					LOG("dcn: Stage C skipped (%s)", nconn ? "pins dead" : "no VBIOS connector table");
				st = "done";
			}
		}
	}
	if (img)
		IOFree(img, dcn32::kRomMax);
	dStr(top, "state", st);
	dNum(top, "dcn_writes_allowed", dcnAllowN_);
	dNum(top, "dcn_write_budget", kDcnWriteBudget);
	dNum(top, "refused_writes_total", refusedWrites_);
	setProperty("RDNA3Dcn32", top);
	top->release();
	LOG("dcn: %s (%u DCN dwords allow-listed of %u, %u refused writes in total)", st, dcnAllowN_, kDcnWriteBudget,
	    refusedWrites_);
}
