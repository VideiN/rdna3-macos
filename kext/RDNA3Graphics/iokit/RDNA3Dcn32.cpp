// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 023 / Phase 5.1: DCN 3.2 (DMU hw_id 271) on a rombar=0 cold boot.
//   Stage A  read-only survey of DMCUB / clocks / timer / HPD / AUX / I2C / OTG state, published as RDNA3Dcn32.survey,
//            with the plausibility verdict that gates Stage B (DMUB) and Stage C (HPD / AUX / DDC) (answer 023 P1).
//   Stage C' the VBIOS through SMUIO ROM_INDEX / ROM_DATA and its display object table (answer 023 item 4).
//   Stage B  DMUB: PSP LOAD_IP_FW(51), dmub_srv_hw_init, auto-load, GPINT version, INBOX1 QUERY_FEATURE_CAPS
//            (answer 023-2 option B0: no clock / timer / DAL-SMU write; any failure resets the DMCUB back).
//   Stage C  per VBIOS connector: HPD sense (read-only, DC_HPD_EN is already 1), DP: upstream AUX init + DPCD +
//            I2C-over-AUX EDID; HDMI: DC_I2C EDID when a sink is sensed; no sink: read-only engine probe.
//   Stage D  (task 024 / Phase 5.2a) per DP sink Stage C read: a train-only 8b/10b link check (amd/dcn32_dplink): run 1
//            at the link EDID DTD0 needs (+ the REG_WAIT PHY SRAM probe), run 2 at the sink's maximum when run 1
//            passed; DMUB DIG1_TRANSMITTER_CONTROL ENABLE / SET_VOLTAGE_AND_PREEMPASIS / DISABLE only, the 8 DPn_DP_*
//            training registers of that instance, DPCD 0x100..0x108 / 0x600; the link is off again at the end.
//            -rdna3-nodplink skips it (state "disabled:-rdna3-nodplink").
//   Stage E  (task 026 / Phase 5.2b) pipe 0 live scanout of the framebuffer slice on the first DP sink (amd/dcn32_scanout):
//            DP_DTO0 -> OTG0 -> OPP0 / DPG0 -> DIGn -> DPn stream -> PHY (trained once by dplink keep-live), HUBP0 ->
//            DPP0 -> MPCC0 at the slice's MC address. Normal boots run E and skip D; -rdna3-noscanout runs D, not E;
//            -rdna3-scanbars leaves the DPG colour squares on. stop() / systemWillShutdown tear it down (dcnScanoutOff).
// Every register resolves through IpRegTable against the golden DMU / SMUIO / NBIF bases (resolveExact); every write
// goes through the allow-list, counted against the DCN sub-budget. Nothing here touches OTG / HUBP / DPP / OPP / DCCG
// pixel clocks before Stage E; DIG / PHY only through the DMUB transmitter commands of Stage D / E.
#include "RDNA3Graphics.hpp"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/cp_layout.hpp"
#include "amd/n48n_abi.h"
#include "amd/dcn32.hpp"
#include "amd/dcn32_ddc.hpp"
#include "amd/dcn32_dplink.hpp"
#include "amd/dcn32_scanout.hpp"
#include "amd/dmub32.hpp"
#include "amd/psp13.hpp"
#include "amd/psp_ucode.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/reg_base.hpp"
#include "amd/smu13.hpp"
#include "amd/smu13_dal.hpp"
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
static_assert(scanout::kSliceBytes == gpuvm::kFbSize, "task 027: the scanout slice is the whole framebuffer carve-out");

namespace {
bool bootArg(const char *name)
{
	uint32_t v = 0;
	return PE_parse_boot_argn(name, &v, sizeof(v));
}
// task 027: rdna3-mode=native|qhd60|default (a string), or -rdna3-native; anything else is the default (1080p60)
uint8_t scanWantArg(const char **arg)
{
	static char buf[16];
	memset(buf, 0, sizeof(buf));
	*arg = "";
	if (PE_parse_boot_argn("rdna3-mode", buf, sizeof(buf) - 1)) {
		*arg = buf;
		if (!strcmp(buf, "native"))
			return scanout::kWantNative;
		if (!strcmp(buf, "qhd60"))
			return scanout::kWantQhd60;
		return scanout::kWantDefault;
	}
	if (bootArg("-rdna3-native")) {
		*arg = "-rdna3-native";
		return scanout::kWantNative;
	}
	return scanout::kWantDefault;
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
	// Task 024 Stage D0 (read only): the firmware trace ring (OUTBOX0 = CW5 + TRACE_BUFFER_ENTRY_OFFSET), entries of
	// {trace_code, tick_count, param0, param1}. Shows which PHY / init programs the firmware ran by itself.
	if (res.released && dcnRegs_->dw[dcn32::DMCUB_OUTBOX0_WPTR]) {
		const RegIo io = makeIo();
		const uint32_t wptr = io.rreg(io.ctx, dcnRegs_->dw[dcn32::DMCUB_OUTBOX0_WPTR]);
		const uint32_t len = wptr > 64u * 16u ? 64u * 16u : wptr & ~15u;
		uint32_t tr[64 * 4] = {};
		dNum(bd, "trace_wptr", wptr);
		if (len && ioVramRead(this, dmub32::kCw5Off + dmub32::kTraceEntryOffset, tr, len)) {
			dData(bd, "trace", tr, len);
			for (uint32_t i = 0; i < len / 16; i++)
				LOG("dcn: Stage B: fw trace %2u: code 0x%08x tick 0x%08x p0 0x%08x p1 0x%08x", i, tr[4 * i],
				    tr[4 * i + 1], tr[4 * i + 2], tr[4 * i + 3]);
		}
	}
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
				if (rce == ddc::kOk && rc0 == ddc::kOk && ei.ok && ei.pixelClockKhz) {   // task 024 Stage D input
					DpSink &d = dpSink_[k.line];
					d.ok = true;
					d.conn = static_cast<uint8_t>(i);
					memcpy(d.caps, caps, 16);
					memcpy(d.ext, ext, 16);
					d.extOk = rcx == ddc::kOk;
					d.pclkKhz = ei.pixelClockKhz;
					d.edidLen = static_cast<uint16_t>(len > sizeof(d.edid) ? sizeof(d.edid) : len);
					memcpy(d.edid, edid, d.edidLen);
				}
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

namespace {
// Stage D Io for dplink::verifyLink: registers through the kext's checked BAR5 path, DMUB through dmub32::submit,
// DPCD through the Stage C AUX engine.
struct DlCtx {
	RegIo io;
	const dcn32::Regs *r;
	ddc::Ctx *c;
	unsigned aux;
	dmub32::MemIo mem;
	ddc::Diag dg;
	int lastDmub;
};
uint32_t dlRd(void *p, uint32_t dw)
{
	DlCtx *x = static_cast<DlCtx *>(p);
	return x->io.rreg(x->io.ctx, dw);
}
void dlWr(void *p, uint32_t dw, uint32_t v)
{
	DlCtx *x = static_cast<DlCtx *>(p);
	x->io.wreg(x->io.ctx, dw, v);
}
int dlDmub(void *p, const uint32_t c[dplink::kCmdDw], uint32_t *us)
{
	DlCtx *x = static_cast<DlCtx *>(p);
	dmub32::Submit s{};
	const int rc = dmub32::submit(x->io, *x->r, x->mem, c, dmub32::kSubmitTimeoutUs, 10, &s);
	*us = s.us;
	x->lastDmub = rc;
	if (rc == dmub32::kOk)
		return dplink::kDmubOk;
	return rc == dmub32::kErrRingTimeout || rc == dmub32::kErrRingDead || rc == dmub32::kErrFault ? dplink::kDmubDead
	                                                                                             : dplink::kDmubErr;
}
int dlAuxRd(void *p, uint32_t a, uint8_t *b, unsigned n)
{
	DlCtx *x = static_cast<DlCtx *>(p);
	return n && n <= 16 && ddc::dpcdRead(*x->c, x->aux, a, b, static_cast<uint8_t>(n), &x->dg) == ddc::kOk ? 0 : 1;
}
int dlAuxWr(void *p, uint32_t a, const uint8_t *b, unsigned n)
{
	DlCtx *x = static_cast<DlCtx *>(p);
	uint8_t got = 0;
	return n && n <= 16 &&
	               ddc::aux(*x->c, x->aux, 0x80, a, b, static_cast<uint8_t>(n), nullptr, 0, &got, &x->dg) == ddc::kOk
	           ? 0
	           : 1;
}
uint64_t monoUs(void *)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000u;
}
void dlDelay(void *, uint32_t us)
{
	if (us >= 2000)
		IOSleep((us + 999) / 1000);
	else if (us)
		IODelay(us);
}
// The DIG / DP / PHY-side families of the survey, for the "other instances unchanged" check.
bool linkFamily(const char *n, char *inst)
{
	if (!strncmp(n, "DIG", 3) && n[3] >= '0' && n[3] <= '4' && n[4] == '_') {
		*inst = n[3];
		return true;
	}
	if (n[0] == 'D' && n[1] == 'P' && n[2] >= '0' && n[2] <= '4' && n[3] == '_') {
		*inst = n[2];
		return true;
	}
	static const char *const kLetter[] = {"SYMCLK", "DIO_LINK", "UNIPHY", "PHY"};
	for (const char *f : kLetter) {
		const size_t l = strlen(f);
		if (!strncmp(n, f, l) && n[l] >= 'A' && n[l] <= 'E') {
			*inst = static_cast<char>('0' + (n[l] - 'A'));
			return true;
		}
	}
	return false;
}
}  // namespace

void RDNA3Graphics::dcnStageD(OSDictionary *top, const vbios::Connector *conn, unsigned n, bool nodplink)
{
	OSDictionary *dd = OSDictionary::withCapacity(24);
	if (!dd)
		return;
	bool haveSink = false;
	for (const DpSink &d : dpSink_)
		haveSink |= d.ok;
	const char *skip = dplink::skipReason(false, nodplink, dmubBooted_, haveSink);
	const char *st = skip ? skip : "not-run";
	dplink::State state{};
	OSArray *runs = OSArray::withCapacity(4);
	unsigned passed = 0, ran = 0, othersChanged = 0;
	bool latchedFailed = false;
	const RegIo io = makeIo();
	const dcn32::Regs &R = *dcnRegs_;
	uint32_t traceW0 = 0, traceW1 = 0;
	if (!skip && runs) {
		traceW0 = io.rreg(io.ctx, R.dw[dcn32::DMCUB_OUTBOX0_WPTR]);
		dcn32::Survey *before = static_cast<dcn32::Survey *>(IOMalloc(sizeof(dcn32::Survey)));
		dcn32::Survey *after = static_cast<dcn32::Survey *>(IOMalloc(sizeof(dcn32::Survey)));
		if (before)
			dcn32::survey(io, R, before);
		ddc::Ctx c{io, R, conn, n, 0};
		char targets[dplink::kNumDig] = {};
		for (unsigned e = 0; e < 5 && !latchedFailed; e++) {
			const DpSink &d = dpSink_[e];
			if (!d.ok || d.conn >= n)
				continue;
			dplink::Conn k{};
			dplink::InstRegs g{};
			dplink::Sink sink{};
			dplink::Link l1{};
			OSDictionary *cd = OSDictionary::withCapacity(16);
			if (!cd)
				continue;
			const char *cst = "ok";
			if (!dplink::connFrom(conn[d.conn], &k) || k.aux != e || !dplink::instRegs(k.dig, &g)) {
				cst = "connector-not-usable";
			} else if (!dplink::parseSink(d.caps, d.ext, d.extOk, &sink)) {
				cst = "sink-caps-not-usable";
			} else if (!dplink::pickLink(sink, d.pclkKhz, &l1)) {
				cst = "no-link-for-dtd0";
			} else {
				dcn32::Reg t[dplink::kTrainRegs];
				dplink::trainRegs(g, t);
				unsigned ok = 0;
				for (dcn32::Reg x : t)
					ok += allowWriteDcn(R.dw[x]);
				if (ok != dplink::kTrainRegs)
					cst = "allow-list-full";
			}
			dNum(cd, "path", k.path, 8);
			dNum(cd, "dig", k.dig, 8);
			dNum(cd, "hpdsel", k.hpdsel, 8);
			dNum(cd, "connobj_id", k.connobj, 8);
			dNum(cd, "aux", e, 8);
			dNum(cd, "dtd0_pclk_khz", d.pclkKhz);
			dNum(cd, "sink_rev", sink.rev, 8);
			dNum(cd, "sink_max_rate", sink.maxRate, 8);
			dNum(cd, "sink_max_lanes", sink.maxLanes, 8);
			dBool(cd, "sink_tps3", sink.tps3);
			dBool(cd, "sink_tps4", sink.tps4);
			dNum(cd, "cr_interval_us", dplink::crIntervalUs(sink));
			dNum(cd, "eq_interval_us", dplink::eqIntervalUs(sink));
			dStr(cd, "state", cst);
			if (!strcmp(cst, "ok")) {
				targets[k.dig] = 1;
				uint32_t d0[dplink::kTrainRegs];
				dcn32::Reg t[dplink::kTrainRegs];
				dplink::trainRegs(g, t);
				for (unsigned i = 0; i < dplink::kTrainRegs; i++)
					d0[i] = io.rreg(io.ctx, R.dw[t[i]]);
				dData(cd, "d0_train_regs", d0, sizeof(d0));
				const dplink::Link l2 = dplink::maxLink(sink);
				const dplink::Link plan[2] = {l1, l2};
				const unsigned nplan = (l2.rate != l1.rate || l2.lanes != l1.lanes) ? 2 : 1;
				for (unsigned ri = 0; ri < nplan; ri++) {
					DlCtx x{io, &R, &c, e, dmub32::MemIo{this, ioVramWrite, ioVramRead}, {}, 0};
					const dplink::Io dio{&x, dlRd, dlWr, dlDmub, dlAuxRd, dlAuxWr, dlDelay};
					dplink::Opts o{};
					o.probe = ri == 0;   // answer 024 #2: 4 REG_WAITs, around run 1's ENABLE
					dplink::Report rp{};
					const int rc = dplink::verifyLink(dio, R, k, sink, plan[ri], o, d0, &state, &rp);
					ran++;
					const bool pass = rc == dplink::kOk && rp.postBad == 0;
					passed += pass;
					OSDictionary *rd = OSDictionary::withCapacity(40);
					if (rd) {
						dNum(rd, "run", ri + 1, 8);
						dNum(rd, "link_rate", rp.link.rate, 8);
						dNum(rd, "lanes", rp.link.lanes, 8);
						dNum(rd, "symclk_10khz", dplink::symclk10k(rp.link.rate));
						dStr(rd, "result", dplink::rcName(rc));
						dStr(rd, "why", rp.why ? rp.why : "");
						dBool(rd, "pass", pass);
						dNum(rd, "eq_pattern", rp.pattern, 8);
						dNum(rd, "cr_loops", rp.crLoops, 8);
						dNum(rd, "eq_loops", rp.eqLoops, 8);
						dNum(rd, "vs", rp.vs, 8);
						dNum(rd, "pe", rp.pe, 8);
						dData(rd, "dpcd_202_207", rp.status, 6);
						dData(rd, "dpcd_200_205_after", rp.after, 6);
						dBool(rd, "probed", rp.probed);
						if (rp.probed) {
							dNum(rd, "probe_pre_bit28_us", rp.pre.us[0]);
							dNum(rd, "probe_pre_bit29_us", rp.pre.us[1]);
							dNum(rd, "probe_post_bit28_us", rp.post.us[0]);
							dNum(rd, "probe_post_bit29_us", rp.post.us[1]);
							dBool(rd, "sram_init_done_pre", rp.pre.set[0]);
							dBool(rd, "sram_ext_ld_done_pre", rp.pre.set[1]);
							dBool(rd, "sram_init_done_post", rp.post.set[0]);
							dBool(rd, "sram_ext_ld_done_post", rp.post.set[1]);
						}
						dNum(rd, "on_dig_be_cntl", rp.onBeCntl);
						dNum(rd, "on_dig_be_en_cntl", rp.onBeEn);
						dNum(rd, "on_symclk_clock_enable", rp.onSymclk);
						dNum(rd, "on_physymclk_clock_cntl", rp.onPhysymclk);
						dBool(rd, "disable_sent", rp.disableSent);
						dNum(rd, "dpcd_600_after", rp.power, 8);
						dNum(rd, "post_dig_be_en_cntl", rp.postBeEn);
						dNum(rd, "post_dp_link_cntl", rp.postLink);
						dNum(rd, "post_symclk_clock_enable", rp.postSymclk);
						dNum(rd, "post_physymclk_clock_cntl", rp.postPhysymclk);
						dData(rd, "post_train_regs", rp.postTrain, sizeof(rp.postTrain));
						dNum(rd, "post_bad", rp.postBad);
						dNum(rd, "dmub_cmds", rp.dmubSent);
						dNum(rd, "dmub_max_us", rp.dmubMaxUs);
						dNum(rd, "mmio_writes", rp.mmioWr);
						dNum(rd, "dpcd_writes", rp.dpcdWr);
						dNum(rd, "dpcd_reads", rp.dpcdRd);
						dNum(rd, "refused", rp.refused);
						dNum(rd, "aux_defers", x.dg.retries);
						dNum(rd, "aux_timeouts", x.dg.timeouts);
						dStr(rd, "last_dmub", dmub32::statusName(x.lastDmub));
						runs->setObject(rd);
						rd->release();
					}
					LOG("dcn: Stage D path %u DIG%u run %u: rate 0x%02x x%u (symclk %u x 10 kHz) %s%s%s: CR %u EQ %u "
					    "(pattern 0x%02x) vs %u pe %u, 0x202.. %02x %02x %02x %02x %02x %02x, after 0x200.. %02x %02x "
					    "%02x %02x %02x %02x",
					    k.path, k.dig, ri + 1, rp.link.rate, rp.link.lanes, dplink::symclk10k(rp.link.rate),
					    dplink::rcName(rc), rp.why ? " / " : "", rp.why ? rp.why : "", rp.crLoops, rp.eqLoops,
					    rp.pattern, rp.vs, rp.pe, rp.status[0], rp.status[1], rp.status[2], rp.status[3], rp.status[4],
					    rp.status[5], rp.after[0], rp.after[1], rp.after[2], rp.after[3], rp.after[4], rp.after[5]);
					if (rp.probed)
						LOG("dcn: Stage D probe UNIPHY%u RESERVED13: before ENABLE bit28 %s (%u us) bit29 %s (%u us); "
						    "after ENABLE bit28 %s (%u us) bit29 %s (%u us)",
						    k.dig, rp.pre.set[0] ? "set" : "clear", rp.pre.us[0], rp.pre.set[1] ? "set" : "clear",
						    rp.pre.us[1], rp.post.set[0] ? "set" : "clear", rp.post.us[0],
						    rp.post.set[1] ? "set" : "clear", rp.post.us[1]);
					LOG("dcn: Stage D run %u: on BE_CNTL 0x%08x BE_EN 0x%08x SYMCLK 0x%08x PHYSYMCLK 0x%08x; teardown "
					    "DISABLE %d 0x600=0x%02x BE_EN 0x%08x LINK 0x%08x SYMCLK 0x%08x PHYSYMCLK 0x%08x post_bad 0x%x; "
					    "DMUB %u cmds max %u us, %u MMIO, %u/%u DPCD w/r, %u refused, AUX %u defers %u timeouts",
					    ri + 1, rp.onBeCntl, rp.onBeEn, rp.onSymclk, rp.onPhysymclk, rp.disableSent, rp.power,
					    rp.postBeEn, rp.postLink, rp.postSymclk, rp.postPhysymclk, rp.postBad, rp.dmubSent, rp.dmubMaxUs,
					    rp.mmioWr, rp.dpcdWr, rp.dpcdRd, rp.refused, x.dg.retries, x.dg.timeouts);
					if (!pass) {   // answer 024 #1: stop, latch, no fallback
						latchedFailed = true;
						break;
					}
				}
			}
			if (OSArray *a = OSDynamicCast(OSArray, dd->getObject("connectors")))
				a->setObject(cd);
			else if (OSArray *na = OSArray::withCapacity(2)) {
				na->setObject(cd);
				dd->setObject("connectors", na);
				na->release();
			}
			cd->release();
		}
		if (before && after) {
			dcn32::survey(io, R, after);
			for (unsigned i = 0; i < dcn32::kNumRegs; i++) {
				char inst = 0;
				if (!before->read[i] || !linkFamily(dcn32::kRegs[i].name, &inst) || targets[inst - '0'])
					continue;
				if (before->v[i] != after->v[i]) {
					othersChanged++;
					LOG("dcn: Stage D: %s changed 0x%08x -> 0x%08x (not a Stage D instance)", dcn32::kRegs[i].name,
					    before->v[i], after->v[i]);
				}
			}
		}
		if (before)
			IOFree(before, sizeof(dcn32::Survey));
		if (after)
			IOFree(after, sizeof(dcn32::Survey));
		// the firmware trace entries Stage D caused (PHY / PLL programs, SRAM load)
		traceW1 = io.rreg(io.ctx, R.dw[dcn32::DMCUB_OUTBOX0_WPTR]);
		if (traceW1 > traceW0 && traceW1 - traceW0 <= 0x10000) {
			constexpr uint32_t kMaxEntries = 256;
			const uint32_t from = traceW0 & ~15u;
			uint32_t len = (traceW1 - from) & ~15u;
			if (len > kMaxEntries * 16u)
				len = kMaxEntries * 16u;
			uint32_t *tr = static_cast<uint32_t *>(IOMalloc(kMaxEntries * 16u));
			if (tr && len && ioVramRead(this, dmub32::kCw5Off + dmub32::kTraceEntryOffset + from, tr, len)) {
				dData(dd, "trace", tr, len);
				for (uint32_t i = 0; i < len / 16; i++)
					LOG("dcn: Stage D: fw trace %3u: code 0x%08x tick 0x%08x p0 0x%08x p1 0x%08x", i, tr[4 * i],
					    tr[4 * i + 1], tr[4 * i + 2], tr[4 * i + 3]);
			}
			if (tr)
				IOFree(tr, kMaxEntries * 16u);
		}
		st = ran && passed == ran ? "pass" : ran ? "failed" : "not-run:no-usable-sink";
		dcnSurveyAgain(top, "survey_after_d");
	}
	dStr(dd, "state", st);
	dNum(dd, "runs_total", ran);
	dNum(dd, "runs_passed", passed);
	dBool(dd, "latched_failed", latchedFailed);
	dBool(dd, "dmub_dead", state.dmubDead);
	dNum(dd, "dmub_cmds", state.dmubSent);
	dNum(dd, "dmub_max_us", state.dmubMaxUs);
	dNum(dd, "mmio_writes", state.mmioWr);
	dNum(dd, "dpcd_writes", state.dpcdWr);
	dNum(dd, "dpcd_reads", state.dpcdRd);
	dNum(dd, "refused", state.refused);
	dNum(dd, "others_changed", othersChanged);
	dNum(dd, "trace_wptr_before", traceW0);
	dNum(dd, "trace_wptr_after", traceW1);
	if (runs) {
		dd->setObject("runs", runs);
		runs->release();
	}
	top->setObject("dplink", dd);
	dd->release();
	LOG("dcn: Stage D: %s (%u/%u runs passed, dmub_dead %d, %u DMUB cmds max %u us, %u refused, %u other-instance "
	    "changes, trace 0x%x -> 0x%x)",
	    st, passed, ran, state.dmubDead, state.dmubSent, state.dmubMaxUs, state.refused, othersChanged, traceW0,
	    traceW1);
}

namespace {
const char *scanRefused(int rc)
{
	switch (rc) {
	case scanout::kErrPre: return "refused:precondition";
	case scanout::kErrMode: return "refused:mode";
	case scanout::kErrPolicy: return "refused:policy";
	case scanout::kErrLink: return "refused:link";
	case scanout::kErrArg: return "refused:arguments";
	case scanout::kErrDmubDead: return "refused:dmub-dead";
	default: return nullptr;
	}
}
}  // namespace

void RDNA3Graphics::dcnStageE(OSDictionary *top, const vbios::Connector *conn, unsigned n, bool bars)
{
	OSDictionary *sd = OSDictionary::withCapacity(96);
	if (!sd)
		return;
	const char *st = nullptr, *why = nullptr;
	char stBuf[48];
	int e = -1;
	for (unsigned i = 0; i < 5 && e < 0; i++)
		if (dpSink_[i].ok && dpSink_[i].conn < n)
			e = static_cast<int>(i);
	if (!scanRep_)
		scanRep_ = static_cast<scanout::Report *>(IOMalloc(sizeof(scanout::Report)));
	if (scanRep_)
		memset(scanRep_, 0, sizeof(scanout::Report));
	const dcn32::Regs &R = *dcnRegs_;
	const RegIo io = makeIo();
	if (!dmubBooted_) {
		st = "skipped:dmub-not-up";
	} else if (e < 0) {
		st = "skipped:no-dp-sink";
	} else if (!scanRep_) {
		st = "no-memory";
	} else {
		const DpSink &d = dpSink_[e];
		dplink::Conn k{};
		dplink::InstRegs g{};
		dplink::Sink sink{};
		scanout::Mode m{};
		if (!dplink::connFrom(conn[d.conn], &k) || k.aux != static_cast<unsigned>(e) || !dplink::instRegs(k.dig, &g)) {
			st = "refused:connector";
		} else if (!dplink::parseSink(d.caps, d.ext, d.extOk, &sink)) {
			st = "refused:sink-caps";
		} else if (!scanout::pickWant(scanWant_, d.edid, d.edidLen, sink, &m, &why)) {
			st = "refused:no-mode";
		} else if (dalStaleBoot(top, true, m.pclkKhz), !dalRaise(m.pclkKhz, sd, &why)) {   // task 027: DISPCLK / DPPCLK first
			st = "refused:clock";
			dalRelease("clock raise failed");
		} else {
			scanTableN_ = n > vbios::kMaxConnectors ? vbios::kMaxConnectors : n;
			memcpy(scanTable_, conn, scanTableN_ * sizeof(vbios::Connector));
			ddc::Ctx c{io, R, scanTable_, scanTableN_, 0};
			DlCtx x{io, &R, &c, static_cast<unsigned>(e), dmub32::MemIo{this, ioVramWrite, ioVramRead}, {}, 0};
			const dplink::Io dio{&x, dlRd, dlWr, dlDmub, dlAuxRd, dlAuxWr, dlDelay};
			scanout::readPre(dio, R, k.dig, gpuvm::kFbLo, &scanPre_);
			dcn32::Reg plan[256];
			const unsigned np = scanout::planRegs(k.dig, plan, 256);
			dcn32::Reg t[dplink::kTrainRegs];
			dplink::trainRegs(g, t);
			unsigned ok = 0;
			for (unsigned i = 0; i < np && i < 256; i++)
				ok += allowWriteDcn(R.dw[plan[i]]);
			for (dcn32::Reg r : t)
				ok += allowWriteDcn(R.dw[r]);
			dNum(sd, "allow_listed", ok);
			if (np > 256 || ok != np + dplink::kTrainRegs) {
				st = "refused:allow-list-full";
			} else {
				for (unsigned i = 0; i < dplink::kTrainRegs; i++)
					scanD0_[i] = io.rreg(io.ctx, R.dw[t[i]]);
				scanout::Opts o{};
				o.bars = bars;
				o.nowUs = monoUs;
				lpReadLevel();
				if (lpLevel_ != lowpower::kOff)
					o.det0Override = lowpower::kDetSegments;   // task 030: b15 DET0 9 (1080p60 too); default: the policy's
				const int rc = scanout::enable(dio, R, k, sink, m, scanPre_, o, scanD0_, &scanState_, scanRep_);
				if (rc == scanout::kOk) {
					scanConn_ = k;
					scanAux_ = static_cast<unsigned>(e);
					scanLive_ = true;
					st = "live";
					flipStart();   // task 032: HUBP0 on A, B inside the aperture -> PhxAMDFB / selector 100 may flip
				} else if (const char *r = scanRefused(rc)) {
					st = r;
				} else {
					snprintf(stBuf, sizeof(stBuf), "failed:%s", scanRep_->step ? scanRep_->step : "?");
					st = stBuf;
				}
				if (rc != scanout::kOk)
					dalRelease("scanout not live");
				why = scanRep_->why;
				dNum(sd, "aux_defers", x.dg.retries);
				dNum(sd, "aux_timeouts", x.dg.timeouts);
				dStr(sd, "last_dmub", dmub32::statusName(x.lastDmub));
			}
			dNum(sd, "path", k.path, 8);
			dNum(sd, "dig", k.dig, 8);
			dNum(sd, "aux", static_cast<unsigned>(e), 8);
		}
		dStr(sd, "mode_source", scanout::sourceName(m.source));
		dNum(sd, "mode_ppc", m.ppc, 8);
		dNum(sd, "mode_refresh_mhz", scanout::refreshMhz(m));
		dNum(sd, "mode_vic", m.vic, 8);
		dNum(sd, "pclk_khz", m.pclkKhz);
		dNum(sd, "h_active", m.hActive, 16);
		dNum(sd, "h_total", m.hTotal, 16);
		dNum(sd, "h_front", m.hFront, 16);
		dNum(sd, "h_sync", m.hSync, 16);
		dNum(sd, "v_active", m.vActive, 16);
		dNum(sd, "v_total", m.vTotal, 16);
		dNum(sd, "v_front", m.vFront, 16);
		dNum(sd, "v_sync", m.vSync, 16);
		dBool(sd, "h_neg", m.hNeg);
		dBool(sd, "v_neg", m.vNeg);
	}
	if (!dalStaleDone_)
		dalStaleBoot(top, false, 0);   // task 029 (H7): Stage E ended before a mode was chosen (no sink / no mode)
	dStr(sd, "state", st);
	dStr(sd, "why", why ? why : "");
	dBool(sd, "scanbars", bars);
	dStr(sd, "want", scanout::wantName(scanWant_));
	dBool(sd, "dal_raised", dalRaised_);
	dNum(sd, "dal_target_mhz", dalTargetMhz_);
	dBool(sd, "dal_dead", dal_.dead);
	dNum(sd, "dal_sent", dal_.sent);
	dNum(sd, "dal_refused", dal_.refused);
	dNum(sd, "dal_writes", dal_.writes);
	dNum(sd, "dal_last_resp", dal_.lastResp);
	dNum(sd, "dal_last_out", dal_.lastOut);
	dNum(sd, "dal_max_poll_us", dal_.maxPollUs);
	if (scanRep_ && e >= 0) {
		const scanout::Report &r = *scanRep_;
		const scanout::Pre &p = scanPre_;
		dStr(sd, "result", scanout::rcName(r.rc));
		dStr(sd, "step", r.step ? r.step : "");
		dNum(sd, "surf_mc", p.surfMc, 64);
		dNum(sd, "surf_offset", gpuvm::kFbLo, 64);
		dNum(sd, "refclk_khz", p.refKhz);
		dNum(sd, "pre_pg0_status", p.pg0);
		dNum(sd, "pre_global_timer", p.globalTimer);
		dNum(sd, "pre_det0", p.det0);
		dNum(sd, "pre_compbuf", p.compbuf);
		dNum(sd, "pre_fb_base", p.fbBase);
		dNum(sd, "pre_fb_top", p.fbTop);
		dNum(sd, "pre_aperture_lo", p.apLo);
		dNum(sd, "pre_aperture_hi", p.apHi);
		dNum(sd, "pre_vm_fault", p.vmFault);
		dNum(sd, "pre_pixel_rate_div", p.pixDiv);
		dNum(sd, "pre_det1", p.det1);
		dNum(sd, "pre_det2", p.det2);
		dNum(sd, "pre_det3", p.det3);
		dNum(sd, "pixel_rate_div_after", r.pixDivAfter);
		dNum(sd, "det0_after", r.detAfter);
		dNum(sd, "policy_det0", r.policy ? r.policy->det0 : 0, 8);
		dNum(sd, "policy_ppc", r.policy ? r.policy->ppc : 0, 8);
		dNum(sd, "policy_dpp_khz", r.policy ? r.policy->dppKhz : 0);
		dNum(sd, "policy_vupdate_width", r.policy ? r.policy->vupdateWidth : 0);
		dNum(sd, "policy_vready", r.policy ? r.policy->vready : 0);
		dNum(sd, "policy_dst_after_scaler", r.policy ? r.policy->dstAfterScaler : 0);
		dNum(sd, "dlg_surf0_ttu0", r.dlg.surf0Ttu0);
		dNum(sd, "pre_dram_state", p.dramState);
		dNum(sd, "pre_dig_fe_cntl", p.feCntl);
		dNum(sd, "pre_dig_be_cntl", p.beCntl);
		dNum(sd, "pre_dig_fifo", p.fifo);
		dStr(sd, "policy", r.policy ? r.policy->name : "");
		dNum(sd, "dlg_vstartup", r.dlg.vstartup);
		dNum(sd, "dlg_vupdate_offset", r.dlg.vupdateOffset);
		dNum(sd, "dlg_vtg", r.dlg.vtg);
		dNum(sd, "dlg_blank_offset_0", r.dlg.blankOffset0);
		dNum(sd, "dlg_blank_offset_1", r.dlg.blankOffset1);
		dNum(sd, "dlg_dst_dimensions", r.dlg.dstDimensions);
		dNum(sd, "dlg_ref_freq_to_pix", r.dlg.refFreqToPix);
		dNum(sd, "dlg_per_line_delivery", r.dlg.perLineDelivery);
		dNum(sd, "dlg_ttu_qos_wm", r.dlg.ttuQosWm);
		dNum(sd, "link_rate", r.link.rate, 8);
		dNum(sd, "lanes", r.link.lanes, 8);
		dNum(sd, "vid_m", r.vidM);
		dStr(sd, "train_result", dplink::rcName(r.train.rc));
		dBool(sd, "train_kept", r.train.kept);
		dNum(sd, "train_cr_loops", r.train.crLoops, 8);
		dNum(sd, "train_eq_loops", r.train.eqLoops, 8);
		dNum(sd, "train_vs", r.train.vs, 8);
		dNum(sd, "train_pe", r.train.pe, 8);
		dNum(sd, "train_pattern", r.train.pattern, 8);
		dData(sd, "train_dpcd_200_205_after", r.train.after, 6);
		dNum(sd, "frames_before_link_50ms", r.framesBeforeLink);
		dNum(sd, "frames_before_link_us", r.framesBeforeLinkUs);
		dNum(sd, "m_elapsed_us", r.m.elapsedUs);
		dBool(sd, "otg_started_before_link", r.otgStartedBeforeLink);
		dNum(sd, "m_otg_control", r.m.otgCtl);
		dNum(sd, "m_frames", r.m.frames);
		dNum(sd, "m_hz_x100", r.m.hzX100);
		dNum(sd, "m_underflow_samples", r.m.underflowSamples);
		dNum(sd, "m_samples", r.m.samples);
		dNum(sd, "m_odm_global_before_clear", r.m.odmGlobal);
		dNum(sd, "m_hubp_cntl_before_clear", r.m.hubpCntl);
		dNum(sd, "m_vid_stream_cntl", r.m.vidStream);
		dNum(sd, "m_dig_fifo", r.m.digFifo);
		dNum(sd, "m_pixel_rate_cntl", r.m.pixRate);
		dNum(sd, "m_vm_fault", r.m.vmFault);
		dNum(sd, "m_inuse", (static_cast<uint64_t>(r.m.inuseHi & 0xffff) << 32) | r.m.inuseLo, 64);
		dNum(sd, "m_earliest_inuse", (static_cast<uint64_t>(r.m.earliestHi & 0xffff) << 32) | r.m.earliestLo, 64);
		dNum(sd, "m_address", (static_cast<uint64_t>(r.m.addrHi & 0xffff) << 32) | r.m.addrLo, 64);
		dNum(sd, "m_dpg_control", r.m.dpgCtl);
		dData(sd, "m_dpcd_202_204", r.m.dpcd, 3);
		dBool(sd, "m_dpcd_ok", r.m.dpcdOk);
		dNum(sd, "m_bad", r.m.bad);
		dNum(sd, "writes", r.writes);
		dNum(sd, "refused", r.refused);
		dNum(sd, "polls", r.polls);
		dNum(sd, "poll_timeouts", r.pollTimeouts);
		dNum(sd, "stage", r.stage);
		dNum(sd, "down_stage", r.downStage);
		dNum(sd, "down_writes", r.downWrites);
		dNum(sd, "down_bad", r.downBad);
		dNum(sd, "dmub_cmds", scanState_.dmubSent);
		dNum(sd, "dmub_max_us", scanState_.dmubMaxUs);
		dBool(sd, "dmub_dead", scanState_.dmubDead);
		if (r.logN) {   // every MMIO write: (BAR5 dword, value) pairs
			uint32_t *lg = static_cast<uint32_t *>(IOMalloc(r.logN * 8u));
			if (lg) {
				for (uint32_t i = 0; i < r.logN; i++) {
					lg[2 * i] = R.dw[r.log[i].reg];
					lg[2 * i + 1] = r.log[i].v;
				}
				dData(sd, "write_log", lg, r.logN * 8u);
				IOFree(lg, r.logN * 8u);
			}
		}
		LOG("dcn: Stage E: %s%s%s: %s %ux%u pclk %u kHz (VIC %u), MC 0x%llx, refclk %u kHz, link 0x%02x x%u VID_M 0x%x, "
		    "train %s CR %u EQ %u vs %u pe %u, frames before link %u / 50 ms",
		    st, why ? " / " : "", why ? why : "", scanout::sourceName(r.mode.source), r.mode.hActive,
		    r.mode.vActive, r.mode.pclkKhz, r.mode.vic, static_cast<unsigned long long>(p.surfMc), p.refKhz,
		    r.link.rate, r.link.lanes, r.vidM, dplink::rcName(r.train.rc), r.train.crLoops, r.train.eqLoops,
		    r.train.vs, r.train.pe, r.framesBeforeLink);
		LOG("dcn: Stage E E1: OTG0_CONTROL 0x%08x, %u frames in %u us (%u.%02u Hz), underflow %u / %u samples (ODM 0x%08x "
		    "HUBP 0x%08x before clear), VID_STREAM 0x%08x, DIG_FIFO 0x%08x, PIXEL_RATE 0x%08x, VM_FAULT 0x%08x, "
		    "EARLIEST_INUSE 0x%x_%08x (INUSE 0x%x_%08x), DPCD 0x202.. %02x %02x %02x, bad 0x%x; %u writes, %u refused, %u DMUB cmds",
		    r.m.otgCtl, r.m.frames, r.m.elapsedUs, r.m.hzX100 / 100, r.m.hzX100 % 100, r.m.underflowSamples, r.m.samples,
		    r.m.odmGlobal, r.m.hubpCntl, r.m.vidStream, r.m.digFifo, r.m.pixRate, r.m.vmFault,
		    r.m.earliestHi & 0xffff, r.m.earliestLo, r.m.inuseHi & 0xffff, r.m.inuseLo, r.m.dpcd[0], r.m.dpcd[1], r.m.dpcd[2], r.m.bad, r.writes, r.refused, scanState_.dmubSent);
	} else {
		LOG("dcn: Stage E: %s", st);
	}
	top->setObject("scanout", sd);
	sd->release();
	dcnSurveyAgain(top, "survey_after_e");
}

void RDNA3Graphics::dcnScanoutOff(const char *why)
{
	flipStop(why);  // task 032 (answer Q3): HUBP0 back on A before anything else, and no flip after this
	vcnStop(why);   // task 031 (answer Q2): VCN drained, stop_dpg, PowerDownVcn(0) next
	lpStop(why);    // task 030: low-power watchdog drained, stutter forced off, FCLK switch off, UCLK / FCLK re-pinned
	dpwStop(why);   // task 029 (D2): the watch timer cancelled and drained before anything is torn down
	if (!scanLive_ || !scanRep_ || !dcnRegs_) {
		mmhubRestore(why);   // task 031: last
		return;
	}
	scanLive_ = false;
	const dcn32::Regs &R = *dcnRegs_;
	const RegIo io = makeIo();
	ddc::Ctx c{io, R, scanTable_, scanTableN_, 0};
	DlCtx x{io, &R, &c, scanAux_, dmub32::MemIo{this, ioVramWrite, ioVramRead}, {}, 0};
	const dplink::Io dio{&x, dlRd, dlWr, dlDmub, dlAuxRd, dlAuxWr, dlDelay};
	const int rc = scanout::teardown(dio, R, scanConn_, scanPre_, scanD0_, &scanState_, scanRep_);
	LOG("dcn: Stage E teardown (%s): %s, stages 0x%x undone, %u writes, bad 0x%x, link off %s (DISABLE %d, 0x600 = "
	    "0x%02x)",
	    why, scanout::rcName(rc), scanRep_->downStage, scanRep_->downWrites, scanRep_->downBad,
	    dplink::rcName(scanRep_->off.rc), scanRep_->off.disableSent, scanRep_->off.power);
	dalRelease(why);   // task 027: the hard minimums go only after the pipe is dark
	mmhubRestore(why);   // task 031 (answer Q2): MMHUB restored last
}

// ---- task 027: DISPCLK / DPPCLK through the DAL mailbox (amd/smu13_dal) ----------------------------------------
bool RDNA3Graphics::dalResolve()
{
	if (dalMbOk_)
		return true;
	dal::Mailbox mb{};
	if (!regs_ || !resolve(*regs_, hwid::kMp1, 0, dal::kMsgLocal, dal::kMsgDw, &mb.msgDw) ||
	    !resolve(*regs_, hwid::kMp1, 0, dal::kArgLocal, dal::kArgDw, &mb.argDw) ||
	    !resolve(*regs_, hwid::kMp1, 0, dal::kRespLocal, dal::kRespDw, &mb.respDw))
		return false;
	const uint32_t dws[3] = {mb.msgDw, mb.argDw, mb.respDw};
	for (uint32_t dw : dws)
		if (!writeAllowed(dw) && !allowWrite(dw))
			return false;
	dalMb_ = mb;
	dalMbOk_ = true;
	return true;
}

bool RDNA3Graphics::smuClocks(uint32_t *dispMhz, uint32_t *dppMhz)
{
	auto *s = static_cast<rdna3_smu_sample *>(IOMalloc(sizeof(rdna3_smu_sample)));
	if (!s)
		return false;
	smu13::Metrics x{};
	const bool ok = smuMetrics(s) == kIOReturnSuccess && s->status == smu13::kOk &&
	                smu13::decodeMetrics(s->smu, RDNA3_SMU_METRICS_BYTES, &x);
	IOFree(s, sizeof(rdna3_smu_sample));
	if (!ok)
		return false;
	*dispMhz = x.clk[dal::kClkDispclk];
	*dppMhz = x.clk[dal::kClkDppclk];
	return true;
}

bool RDNA3Graphics::dalRaise(uint32_t pclkKhz, OSDictionary *sd, const char **why)
{
	uint32_t disp = 0, dpp = 0;
	if (!smuClocks(&disp, &dpp)) {
		*why = "SMU metrics unavailable (DISPCLK / DPPCLK unknown)";
		return false;
	}
	const RegIo io = makeIo();
	const uint32_t dentDw = dcnRegs_->dw[dcn32::DENTIST_DISPCLK_CNTL];
	const uint32_t dent0 = io.rreg(io.ctx, dentDw);
	dNum(sd, "clk_disp_before_mhz", disp);
	dNum(sd, "clk_dpp_before_mhz", dpp);
	dNum(sd, "dentist_before", dent0);
	dal::ClockPlan p{};
	if (!dal::clockPlan(pclkKhz, disp * 1000u, dpp * 1000u, &p)) {
		*why = "no DENTIST step for this pixel clock";
		return false;
	}
	dBool(sd, "clk_raise_needed", p.raise);
	dNum(sd, "clk_target_mhz", p.targetMhz);
	dNum(sd, "clk_max_did", p.maxDid);
	dNum(sd, "clk_min_mhz", p.minMhz);
	if (!p.raise) {
		LOG("dcn: DAL: pclk %u kHz fits DISPCLK %u / DPPCLK %u MHz: no message", pclkKhz, disp, dpp);
		return true;
	}
	if (!dalResolve()) {
		*why = "DAL mailbox unresolved / not allow-listed";
		return false;
	}
	uint32_t out0 = 0, out1 = 0;
	if (smuLock_)
		IOLockLock(smuLock_);
	int rc = dal::send(io, dalMb_, dal::kMsgSetHardMinByFreq, dal::hardMinArg(dal::kClkDispclk, p.targetMhz), false,
	                   &dal_, &out0);
	if (rc == dal::kOk || rc == dal::kErrResp)
		dalRaised_ = true;   // the PMFW may hold a minimum: release it whatever happens next
	if (rc == dal::kOk) {
		rc = dal::send(io, dalMb_, dal::kMsgSetHardMinByFreq, dal::hardMinArg(dal::kClkDppclk, p.targetMhz), false, &dal_,
		               &out1);
	}
	if (smuLock_)
		IOLockUnlock(smuLock_);
	dalTargetMhz_ = p.targetMhz;
	dNum(sd, "dal_disp_out", out0);
	dNum(sd, "dal_dpp_out", out1);
	dStr(sd, "dal_status", dal::statusName(rc));
	LOG("dcn: DAL SetHardMinByFreq DISPCLK / DPPCLK %u MHz (pclk %u kHz, was %u / %u MHz, DENTIST 0x%08x): %s, out "
	    "%u / %u, resp 0x%x, max poll %u us%s",
	    p.targetMhz, pclkKhz, disp, dpp, dent0, dal::statusName(rc), out0, out1, dal_.lastResp, dal_.maxPollUs,
	    dal_.dead ? ", DEAD" : "");
	if (rc != dal::kOk) {
		*why = "DAL SetHardMinByFreq failed";
		return false;
	}
	// the DENTIST switch is synchronous in the PMFW; the metrics table follows within its update period
	uint32_t dent = 0;
	bool ok = false;
	for (unsigned i = 0; i < 20 && !ok; i++) {
		dent = io.rreg(io.ctx, dentDw);
		ok = smuClocks(&disp, &dpp) && dal::raiseVerified(p, dent, disp, dpp);
		if (!ok)
			IOSleep(25);
	}
	dNum(sd, "dentist_after", dent);
	dNum(sd, "clk_disp_after_mhz", disp);
	dNum(sd, "clk_dpp_after_mhz", dpp);
	LOG("dcn: DAL verify: DENTIST 0x%08x (DISP DID 0x%x DPP DID 0x%x <= 0x%x), DISPCLK %u / DPPCLK %u MHz (>= %u): %s",
	    dent, dal::dispDid(dent), dal::dppDid(dent), p.maxDid, disp, dpp, p.minMhz, ok ? "ok" : "FAILED");
	if (!ok) {
		*why = "DISPCLK / DPPCLK raise not verified (DENTIST / metrics)";
		return false;
	}
	return true;
}

void RDNA3Graphics::dalRelease(const char *why)
{
	if (!dalRaised_ || !dalMbOk_ || !mmio_) {
		if (dalRaised_)
			LOG("dcn: DAL release (%s) skipped: mailbox %s, MMIO %s", why, dalMbOk_ ? "ok" : "UNRESOLVED",
			    mmio_ ? "ok" : "gone");
		return;
	}
	dalRaised_ = false;
	const RegIo io = makeIo();
	if (smuLock_)
		IOLockLock(smuLock_);
	const int a = dal::send(io, dalMb_, dal::kMsgSetHardMinByFreq, dal::hardMinArg(dal::kClkDispclk, 0), true, &dal_);
	const int b = dal::send(io, dalMb_, dal::kMsgSetHardMinByFreq, dal::hardMinArg(dal::kClkDppclk, 0), true, &dal_);
	if (smuLock_)
		IOLockUnlock(smuLock_);
	LOG("dcn: DAL release (%s): DISPCLK %s, DPPCLK %s%s", why, dal::statusName(a), dal::statusName(b),
	    dal_.dead ? " (DEAD)" : "");
}

// ---- task 029 (D2): DP stream / HPD watch + gated stream recovery (amd/dcn32_dpwatch) ------------------------------
void RDNA3Graphics::dpwPublish(const char *state)
{
	if (state)
		strlcpy(dpwState_, state, sizeof(dpwState_));
	OSDictionary *d = OSDictionary::withCapacity(24);
	if (!d)
		return;
	const bool active = dpwTimer_ && !dpwStopping_;
	dBool(d, "active", active);
	dStr(d, "state", dpwState_);
	if (dpw_) {
		const dpwatch::Watch &w = *dpw_;
		dBool(d, "recover_enabled", w.recoverOn);
		dNum(d, "dig", scanConn_.dig, 8);
		dNum(d, "hpd", scanConn_.hpd, 8);
		dNum(d, "reg_hpd_status", w.r.hpd);
		dNum(d, "reg_dp_vid_stream_cntl", w.r.vid);
		dNum(d, "period_ms", dpwatch::kPeriodMs);
		dNum(d, "samples", w.c.samples);
		dNum(d, "plugs", w.c.plugs);
		dNum(d, "unplugs", w.c.unplugs);
		dNum(d, "stuck_events", w.c.stuckEvents);
		dNum(d, "fifo_err_events", w.c.fifoErrEvents);
		dNum(d, "recover_attempts", w.c.recoverAttempts);
		dNum(d, "recover_ok", w.c.recoverOk);
		dNum(d, "recover_failed", w.c.recoverFailed);
		dNum(d, "recover_deferred", w.c.recoverDeferred);
		dNum(d, "writes", w.c.writes);
		dNum(d, "refused_reads", w.c.refusedReads);
		dNum(d, "refused_writes", w.c.refusedWrites);
		dNum(d, "last_hpd_status", w.last.hpd);
		dNum(d, "last_dp_vid_stream_cntl", w.last.vid);
		dNum(d, "last_dig_fifo_ctrl0", w.last.fifo);
		dNum(d, "last_dp_link_cntl", w.last.link);
		// task 057
		dBool(d, "relink_enabled", w.relinkOn);
		dNum(d, "rx_ints", w.c.rxInts);
		dNum(d, "lock_checks", w.c.lockChecks);
		dNum(d, "lock_lost", w.c.lockLost);
		dNum(d, "aux_errors", w.c.auxErrors);
		dNum(d, "relink_attempts", w.c.relinkAttempts);
		dNum(d, "relink_ok", w.c.relinkOk);
		dNum(d, "relink_failed", w.c.relinkFailed);
		dNum(d, "relink_skipped_locked", w.c.relinkSkipped);
		dNum(d, "relink_deferred", w.c.relinkDeferred);
		dNum(d, "relink_gave_up", w.c.relinkGaveUp);
		dStr(d, "last_relink", dpwLastRelink_);
		dpwPub_ = w.c;
	}
	setProperty("RDNA3DcnWatch", d);
	d->release();
	dpwProps_ = true;
}

void RDNA3Graphics::dpwStart(OSDictionary *top)
{
	const char *why = nullptr;
	dpwatch::Regs r{};
	if (bootArg("-rdna3-nodpwatch"))
		why = "disabled:-rdna3-nodpwatch";
	else if (!scanLive_)
		why = "inactive:stage-e-not-live";
	else if (!workLoop_)
		why = "inactive:no-work-loop";
	else if (!dcnRegs_ || !dpwatch::regsFrom(*dcnRegs_, scanConn_.dig, scanConn_.hpd, &r))
		why = "refused:registers";
	else if (!allowWriteDcn(r.vid) || !allowWriteDcn(r.steer) || !allowWriteDcn(r.fifo))
		why = "refused:allow-list";
	if (!why) {
		dpw_ = static_cast<dpwatch::Watch *>(IOMalloc(sizeof(dpwatch::Watch)));
		dpwLock_ = IOLockAlloc();
		dpwTimer_ = IOTimerEventSource::timerEventSource(
		    this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &RDNA3Graphics::dpwTick));
		if (!dpw_ || !dpwLock_ || !dpwTimer_ || workLoop_->addEventSource(dpwTimer_) != kIOReturnSuccess) {
			why = "failed:allocation";
			if (dpwTimer_) dpwTimer_->release();
			if (dpwLock_) IOLockFree(dpwLock_);
			if (dpw_) IOFree(dpw_, sizeof(dpwatch::Watch));
			dpwTimer_ = nullptr;
			dpwLock_ = nullptr;
			dpw_ = nullptr;
		}
	}
	if (why) {
		LOG("dcn: DP watch not started: %s", why);
		dStr(top, "dpwatch", why);
		dpwPublish(why);
		return;
	}
	// task 057: the re-train on a re-plug / a lost lock (-rdna3-norelink: observe only, as 0.16.2)
	const char *rl = "on";
	if (bootArg("-rdna3-norelink")) {
		rl = "off:-rdna3-norelink";
	} else if (!scanRep_) {
		rl = "off:no-stage-e-report";
	} else {
		if (!relinkRep_)
			relinkRep_ = static_cast<scanout::Report *>(IOMalloc(sizeof(scanout::Report)));
		if (!dpwWorkLoop_)
			dpwWorkLoop_ = IOWorkLoop::workLoop();
		if (dpwWorkLoop_ && !dpwWorkTimer_) {
			dpwWorkTimer_ = IOTimerEventSource::timerEventSource(
			    this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &RDNA3Graphics::dpwWork));
			if (dpwWorkTimer_ && dpwWorkLoop_->addEventSource(dpwWorkTimer_) != kIOReturnSuccess) {
				dpwWorkTimer_->release();
				dpwWorkTimer_ = nullptr;
			}
		}
		if (!relinkRep_ || !dpwWorkLoop_ || !dpwWorkTimer_)
			rl = "off:allocation";
	}
	const bool relinkOn = !strcmp(rl, "on");
	dpwStopping_ = false;
	dpwatch::init(dpw_, r, true, relinkOn);
	dpwT0Ms_ = monoUs(nullptr) / 1000u;
	dStr(top, "dpwatch", "active");
	dpwPublish("active");
	LOG("dcn: DP watch active on DIG%u / HPD%u (HPD_STATUS 0x%x, DP_VID_STREAM_CNTL 0x%x, every %u ms, recovery on: "
	    "max %u / %u s, %u s cooldown)",
	    scanConn_.dig, scanConn_.hpd, r.hpd, r.vid, dpwatch::kPeriodMs, dpwatch::kMaxPerWindow,
	    dpwatch::kWindowMs / 1000u, dpwatch::kCooldownMs / 1000u);
	LOG("dcn: DP re-train on re-plug: %s (link 0x%02x x%u, %u s after the plug; lock check every %u s and on the sink's "
	    "IRQ; max %u / %u s, %u s apart; %u failures stop it until the next plug)",
	    rl, scanRep_ ? scanRep_->link.rate : 0, scanRep_ ? scanRep_->link.lanes : 0, dpwatch::kRelinkSettleMs / 1000u,
	    dpwatch::kLockCheckMs / 1000u, dpwatch::kMaxPerWindow, dpwatch::kWindowMs / 1000u, dpwatch::kCooldownMs / 1000u,
	    dpwatch::kRelinkMaxTries);
	dpwTimer_->setTimeoutMS(dpwatch::kPeriodMs);
}

void RDNA3Graphics::dpwTick(IOTimerEventSource *)
{
	if (!dpwLock_)
		return;
	IOLockLock(dpwLock_);
	if (dpwStopping_ || !scanLive_ || !dpw_ || !dpwTimer_) {
		IOLockUnlock(dpwLock_);
		return;
	}
	if (!pciLinkCheck()) {   // task 046: all ones is no DP state; not re-armed
		IOLockUnlock(dpwLock_);
		return;
	}
	dpwatch::Watch &w = *dpw_;
	const dpwatch::Io io{this, ioRead, ioWrite, ioUdelay};
	const uint64_t now = monoUs(nullptr) / 1000u;
	const dpwatch::Counters c0 = w.c;
	dpwatch::Raw x{};
	dpwatch::sample(io, w, &x);
	if (dpwatch::step(w, x, now)) {
		dpwatch::FixReport f{};
		const int rc = dpwatch::recoverStream(io, w, now, &f);
		LOG("dcn: DP watch: STUCK stream on DIG%u (DP_VID_STREAM_CNTL 0x%08x, HPD 0x%08x) -> recovery %s: %s, %u writes, "
		    "STATUS wait %u ms, after 0x%08x / FIFO 0x%08x%s%s (attempt %u, ok %u, failed %u)",
		    scanConn_.dig, f.pre, x.hpd, rc == dpwatch::kFixOk ? "OK" : rc == dpwatch::kFixFailed ? "FAILED" : "refused",
		    f.why ? f.why : "-", f.writes, f.waitMs, f.post, f.fifoPost, f.warnFeOff ? ", FE symclk off" : "",
		    f.warnDone ? ", reset-done timeout" : "", w.c.recoverAttempts, w.c.recoverOk, w.c.recoverFailed);
	}
	if (w.c.rxInts != c0.rxInts)
		LOG("dcn: DP watch: the sink's IRQ (HPD short pulse, HPD 0x%08x) -> lock check", x.hpd);
	if (w.c.plugs != c0.plugs || w.c.unplugs != c0.unplugs || w.c.stuckEvents != c0.stuckEvents ||
	    w.c.fifoErrEvents != c0.fifoErrEvents)
		LOG("dcn: DP watch: plugs %u unplugs %u stuck %u fifo-err %u (HPD 0x%08x VID 0x%08x FIFO 0x%08x LINK 0x%08x, "
		    "t+%llu ms)",
		    w.c.plugs, w.c.unplugs, w.c.stuckEvents, w.c.fifoErrEvents, x.hpd, x.vid, x.fifo, x.link, now - dpwT0Ms_);
	// the IORegistry follows any counter change, and every 10 s for the sample count
	const bool changed = memcmp(&w.c.plugs, &dpwPub_.plugs, sizeof(dpwatch::Counters) - sizeof(uint32_t)) != 0;
	if (changed || w.c.samples % 20 == 0)
		dpwPublish(nullptr);
	// task 057: a lock check or a re-train: dpwWork runs it on its own work loop under this lock and re-arms after it
	const dpwatch::Act act = dpwWorkTimer_ ? dpwatch::pick(w, now) : dpwatch::kActNone;
	if (act != dpwatch::kActNone) {
		dpwAct_ = act;
		dpwWorkTimer_->setTimeoutUS(1);
	} else {
		dpwTimer_->setTimeoutMS(dpwatch::kPeriodMs);   // re-armed under the lock: dpwStop's second cancel catches it
	}
	IOLockUnlock(dpwLock_);
}

// task 057: one lock check (DPCD 0x202..0x204) or one re-train (scanout::relink), then the watch timer again
void RDNA3Graphics::dpwWork(IOTimerEventSource *)
{
	if (!dpwLock_)
		return;
	IOLockLock(dpwLock_);
	if (dpwStopping_ || !scanLive_ || !dpw_ || !dpwTimer_ || !scanRep_ || !relinkRep_ || !dcnRegs_ ||
	    !pciLinkCheck()) {   // stopping, or the device is gone (task 046): not re-armed
		IOLockUnlock(dpwLock_);
		return;
	}
	dpwatch::Watch &w = *dpw_;
	const dcn32::Regs &R = *dcnRegs_;
	const RegIo io = makeIo();
	ddc::Ctx c{io, R, scanTable_, scanTableN_, 0};
	DlCtx x{io, &R, &c, scanAux_, dmub32::MemIo{this, ioVramWrite, ioVramRead}, {}, 0};
	const dplink::Io dio{&x, dlRd, dlWr, dlDmub, dlAuxRd, dlAuxWr, dlDelay};
	const dplink::Link l = scanRep_->link;
	const uint64_t t0 = monoUs(nullptr);
	if (dpwAct_ == dpwatch::kActCheck) {
		uint8_t st[3] = {};
		const bool ok = dlAuxRd(&x, 0x202, st, 3) == 0;
		const uint32_t lost0 = w.c.lockLost;
		dpwatch::checkDone(w, monoUs(nullptr) / 1000u, ok, st, l.lanes);
		if (!ok && (w.c.auxErrors <= 3 || w.c.auxErrors % 100 == 0))
			LOG("dcn: DP lock check: AUX read failed (%u so far)", w.c.auxErrors);
		if (w.c.lockLost != lost0)
			LOG("dcn: DP lock check: the sink lost its lock (DPCD 0x202..0x204 %02x %02x %02x) -> %s", st[0], st[1],
			    st[2], w.relinkWant ? "re-train" : w.checkWant ? "read again in 1 s" : "no re-train (gave up until a re-plug)");
	} else if (dpwAct_ == dpwatch::kActRelink) {
		const uint8_t cause = w.relinkCause;
		scanout::Opts o{};
		o.nowUs = monoUs;
		const int rc = scanout::relink(dio, R, scanConn_, scanRep_->mode, l, o, scanD0_, &scanState_, relinkRep_);
		const int res = rc == scanout::kOk          ? dpwatch::kRelinkOk
		                : rc == scanout::kSkipLocked ? dpwatch::kRelinkLocked
		                                             : dpwatch::kRelinkFailed;
		const uint64_t t1 = monoUs(nullptr);
		dpwatch::relinkDone(w, t1 / 1000u, res);
		const scanout::Report &q = *relinkRep_;
		const scanout::RelinkInfo &ri = q.rl;
		snprintf(dpwLastRelink_, sizeof(dpwLastRelink_), "%s: %s at %s (%s), %llu ms", dpwatch::causeName(cause),
		         scanout::rcName(rc), q.step ? q.step : "?", q.why ? q.why : "-", (t1 - t0) / 1000u);
		LOG("dcn: DP re-train (%s): %s at %s (%s) in %llu ms; link 0x%02x x%u, CR %u EQ %u loops, VS %u PE %u; DPCD "
		    "0x202..0x204 %02x %02x %02x -> %02x %02x %02x; stream 0x%08x -> 0x%08x; %u writes, %u DMUB, AUX defers %u "
		    "timeouts %u (attempts %u ok %u failed %u, skipped %u%s)",
		    dpwatch::causeName(cause), scanout::rcName(rc), q.step ? q.step : "?", q.why ? q.why : "-",
		    (t1 - t0) / 1000u, l.rate, l.lanes, q.train.crLoops, q.train.eqLoops, q.train.vs, q.train.pe, ri.pre[0],
		    ri.pre[1], ri.pre[2], ri.post[0], ri.post[1], ri.post[2], ri.vidBefore, ri.vidAfter,
		    q.writes + q.train.mmioWr + q.off.mmioWr, q.train.dmubSent + q.off.dmubSent, x.dg.retries, x.dg.timeouts,
		    w.c.relinkAttempts, w.c.relinkOk, w.c.relinkFailed, w.c.relinkSkipped,
		    w.gaveUp ? "; gave up until the next re-plug" : "");
	}
	dpwPublish(nullptr);
	if (!dpwStopping_)
		dpwTimer_->setTimeoutMS(dpwatch::kPeriodMs);
	IOLockUnlock(dpwLock_);
}

void RDNA3Graphics::dpwStop(const char *why)
{
	if (!dpwTimer_)
		return;
	dpwStopping_ = true;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	dpwTimer_->cancelTimeout();
	if (dpwWorkTimer_)
		dpwWorkTimer_->cancelTimeout();   // task 057: a check / re-train not started yet
	IOLockLock(dpwLock_);   // waits for a tick (and a recovery, a check or a re-train) in progress
	dpwTimer_->cancelTimeout();
	if (dpwWorkTimer_)
		dpwWorkTimer_->cancelTimeout();   // one a tick asked for in between: it would see dpwStopping_ anyway
	IOLockUnlock(dpwLock_);
	if (dpwWorkTimer_) {   // takes its work loop's gate: no check / re-train can still be running
		dpwWorkLoop_->removeEventSource(dpwWorkTimer_);
		dpwWorkTimer_->release();
		dpwWorkTimer_ = nullptr;
	}
	if (dpwWorkLoop_) {
		dpwWorkLoop_->release();
		dpwWorkLoop_ = nullptr;
	}
	if (workLoop_)
		workLoop_->removeEventSource(dpwTimer_);   // takes the work-loop gate: no tick can still be running
	IOTimerEventSource *t = dpwTimer_;
	char st[48];
	snprintf(st, sizeof(st), "stopped:%s", why ? why : "?");
	dpwTimer_ = nullptr;
	dpwPublish(st);
	t->release();
	if (dpw_)
		LOG("dcn: DP watch stopped (%s) before the teardown: %u samples, plugs %u unplugs %u stuck %u fifo-err %u, "
		    "recoveries %u (ok %u failed %u), %u writes; re-trains %u (ok %u failed %u, skipped %u), lock checks %u "
		    "(lost %u, AUX errors %u), sink IRQs %u",
		    why ? why : "?", dpw_->c.samples, dpw_->c.plugs, dpw_->c.unplugs, dpw_->c.stuckEvents, dpw_->c.fifoErrEvents,
		    dpw_->c.recoverAttempts, dpw_->c.recoverOk, dpw_->c.recoverFailed, dpw_->c.writes, dpw_->c.relinkAttempts,
		    dpw_->c.relinkOk, dpw_->c.relinkFailed, dpw_->c.relinkSkipped, dpw_->c.lockChecks, dpw_->c.lockLost,
		    dpw_->c.auxErrors, dpw_->c.rxInts);
	IOLockFree(dpwLock_);
	dpwLock_ = nullptr;
	if (dpw_)
		IOFree(dpw_, sizeof(dpwatch::Watch));
	dpw_ = nullptr;
	if (relinkRep_)
		IOFree(relinkRep_, sizeof(scanout::Report));
	relinkRep_ = nullptr;
}

// ---- task 029 (H7): a hard minimum left by an earlier boot (QMP quit + VFIO bus reset keep it in the PMFW) ----------
void RDNA3Graphics::dalStaleBoot(OSDictionary *top, bool live, uint32_t pclkKhz)
{
	if (dalStaleDone_)
		return;
	dalStaleDone_ = true;
	OSDictionary *d = OSDictionary::withCapacity(12);
	if (!d)
		return;
	const bool noRel = bootArg("-rdna3-nodalrel");
	uint32_t disp = 0, dpp = 0;
	const bool clk = !noRel && smuClocks(&disp, &dpp);
	const RegIo io = makeIo();
	const uint32_t dentDw = dcnRegs_ ? dcnRegs_->dw[dcn32::DENTIST_DISPCLK_CNTL] : 0;
	const uint32_t dent0 = dentDw ? io.rreg(io.ctx, dentDw) : 0;
	int a = noRel ? dal::kStaleOff : clk ? dal::staleDecide(false, live, pclkKhz, disp, dpp) : dal::kStaleNone;
	dBool(d, "live", live);
	dNum(d, "pclk_khz", pclkKhz);
	dBool(d, "clocks_read", clk);
	dNum(d, "disp_before_mhz", disp);
	dNum(d, "dpp_before_mhz", dpp);
	dNum(d, "dentist_before", dent0);
	if (a == dal::kStaleRelease) {
		if (!dalResolve()) {
			dStr(d, "status", "DAL mailbox unresolved");
			LOG("dcn: DAL stale release: mailbox unresolved, DISPCLK %u / DPPCLK %u MHz kept", disp, dpp);
		} else {
			int rd0 = 0, rd1 = 0;
			if (smuLock_)
				IOLockLock(smuLock_);
			const int rc = dal::releaseBoth(io, dalMb_, &dal_, &rd0, &rd1);
			if (smuLock_)
				IOLockUnlock(smuLock_);
			uint32_t d1 = disp, p1 = dpp, dent1 = dent0;
			bool ok = false;
			for (unsigned i = 0; rc == dal::kOk && i < 20 && !ok; i++) {   // the metrics follow within their period
				dent1 = dentDw ? io.rreg(io.ctx, dentDw) : 0;
				ok = smuClocks(&d1, &p1) && dal::releaseVerified(d1, p1);
				if (!ok)
					IOSleep(25);
			}
			dStr(d, "status", dal::statusName(rc));
			dStr(d, "disp_status", dal::statusName(rd0));
			dStr(d, "dpp_status", dal::statusName(rd1));
			dNum(d, "disp_after_mhz", d1);
			dNum(d, "dpp_after_mhz", p1);
			dNum(d, "dentist_after", dent1);
			dBool(d, "verified", ok);
			LOG("dcn: DAL stale release (%s, pclk %u kHz): DISPCLK %u -> %u / DPPCLK %u -> %u MHz, DENTIST 0x%08x -> "
			    "0x%08x: %s / %s, %s%s",
			    live ? "live mode needs no raise" : "no live mode", pclkKhz, disp, d1, dpp, p1, dent0, dent1,
			    dal::statusName(rd0), dal::statusName(rd1), ok ? "verified" : "NOT verified", dal_.dead ? " (DEAD)" : "");
		}
	} else if (a == dal::kStaleAdopt) {
		// the PMFW holds a minimum this mode needs: no message now, the teardown releases it (dalRelease needs the
		// mailbox resolved: the raise path resolves it only when it sends)
		if (dalResolve()) {
			dalRaised_ = true;
			LOG("dcn: DAL stale minimum adopted (pclk %u kHz needs a raise; DISPCLK %u / DPPCLK %u MHz, DENTIST 0x%08x): "
			    "no message now, released at teardown",
			    pclkKhz, disp, dpp, dent0);
		} else {
			dStr(d, "status", "DAL mailbox unresolved");
			LOG("dcn: DAL stale minimum NOT adopted: mailbox unresolved (DISPCLK %u / DPPCLK %u MHz)", disp, dpp);
		}
	} else {
		LOG("dcn: DAL stale check: %s (DISPCLK %u / DPPCLK %u MHz%s): no message", dal::staleName(a), disp, dpp,
		    clk || noRel ? "" : ", SMU metrics unavailable");
	}
	dStr(d, "action", dal::staleName(a));
	dBool(d, "teardown_release", dalRaised_);
	top->setObject("dal_stale", d);
	d->release();
}

// ---- task 028: the mode the framebuffer client presents (the live Stage E mode, else the 1080p60 virtual panel) --------
void RDNA3Graphics::publishFbActive()
{
	if (!pci_)
		return;
	const bool live = scanLive_ && scanRep_;
	const scanout::FbActive a = scanout::fbActive(live, live ? scanRep_->mode : scanout::Mode{});
	const struct {
		const char *k;
		uint32_t v;
	} kv[] = {
		{"rdna3-fb-active-width", a.width},
		{"rdna3-fb-active-height", a.height},
		{"rdna3-fb-active-refresh-mhz", a.refreshMhz},
		{"rdna3-fb-active-pitch", a.pitch},
	};
	for (const auto &x : kv) {
		pci_->setProperty(x.k, x.v, 32);
		setProperty(x.k, x.v, 32);
	}
	fbActiveProps_ = true;
	LOG("dcn: active mode for the framebuffer: %ux%u @ %u mHz, pitch %u (%s)", a.width, a.height, a.refreshMhz, a.pitch,
	    live ? "Stage E live" : "not live: the 1080p60 virtual panel");
}

// ---- task 027: the EDID-best mode for the framebuffer clients (PhxAMDFB / the accelerator) --------------------
void RDNA3Graphics::publishFbNative(OSDictionary *top)
{
	OSDictionary *nd = OSDictionary::withCapacity(12);
	if (!nd)
		return;
	const char *st = "no-dp-sink", *why = nullptr;
	int e = -1;
	for (unsigned i = 0; i < 5 && e < 0; i++)
		if (dpSink_[i].ok && dpSink_[i].edidLen >= 128)
			e = static_cast<int>(i);
	scanout::Mode m{};
	dplink::Sink sink{};
	if (e >= 0) {
		const DpSink &d = dpSink_[e];
		if (!dplink::parseSink(d.caps, d.ext, d.extOk, &sink))
			st = "sink-caps";
		else if (!scanout::pickWant(scanout::kWantNative, d.edid, d.edidLen, sink, &m, &why))
			st = "no-mode";
		else
			st = "ok";
	}
	dStr(nd, "state", st);
	dStr(nd, "why", why ? why : "");
	if (e >= 0 && pci_) {
		const DpSink &d = dpSink_[e];
		OSData *ed = OSData::withBytes(d.edid, d.edidLen);
		if (ed) {
			pci_->setProperty("rdna3-fb-edid", ed);
			setProperty("rdna3-fb-edid", ed);
			ed->release();
			fbNativeProps_ = true;
		}
		dNum(nd, "aux", static_cast<unsigned>(e), 8);
		dNum(nd, "edid_len", d.edidLen, 16);
	}
	if (!strcmp(st, "ok") && pci_) {
		const struct {
			const char *k;
			uint32_t v;
		} kv[] = {
			{"rdna3-fb-native-width", m.hActive},
			{"rdna3-fb-native-height", m.vActive},
			{"rdna3-fb-native-refresh-mhz", scanout::refreshMhz(m)},
			{"rdna3-fb-native-pitch", static_cast<uint32_t>(m.hActive) * 4u},
			{"rdna3-fb-native-htotal", m.hTotal},
			{"rdna3-fb-native-vtotal", m.vTotal},
			{"rdna3-fb-native-pclk-khz", m.pclkKhz},
		};
		for (const auto &x : kv) {
			pci_->setProperty(x.k, x.v, 32);
			setProperty(x.k, x.v, 32);
			dNum(nd, x.k, x.v);
		}
		fbNativeProps_ = true;
	}
	LOG("dcn: native mode for the framebuffer: %s%s%s %ux%u pclk %u kHz (%u mHz)", st, why ? " / " : "", why ? why : "",
	    m.hActive, m.vActive, m.pclkKhz, scanout::refreshMhz(m));
	top->setObject("fb_native", nd);
	nd->release();
}

IOReturn RDNA3Graphics::scanoutStatus(uint64_t out[1 + scanout::kStatusRegs])
{
	for (unsigned i = 0; i <= scanout::kStatusRegs; i++)
		out[i] = 0;
	if (!scanRep_ || !dcnRegs_ || !mmio_)
		return kIOReturnNotReady;
	out[0] = scanLive_ ? 1 : scanRep_->rc ? 2 : 3;
	if (!scanLive_)
		return kIOReturnSuccess;
	dcn32::Reg r[scanout::kStatusRegs];
	if (!scanout::statusRegs(scanConn_.dig, r))
		return kIOReturnNotReady;
	const RegIo io = makeIo();
	for (unsigned i = 0; i < scanout::kStatusRegs; i++)
		out[1 + i] = io.rreg(io.ctx, dcnRegs_->dw[r[i]]);
	return kIOReturnSuccess;
}

void RDNA3Graphics::dcnStop()
{
	dcnScanoutOff("stop");   // before the DMCUB reset: the teardown sends TRANSMITTER DISABLE
	if (scanRep_) {
		IOFree(scanRep_, sizeof(scanout::Report));
		scanRep_ = nullptr;
	}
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
	const bool nodplink = bootArg("-rdna3-nodplink");
	const bool noscanout = bootArg("-rdna3-noscanout");
	const bool scanbars = bootArg("-rdna3-scanbars");
	const char *wantArg = "";
	scanWant_ = scanWantArg(&wantArg);
	dStr(top, "mode_arg", wantArg);
	dStr(top, "mode_want", scanout::wantName(scanWant_));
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
				if (OSDictionary *dd = OSDictionary::withCapacity(1)) {
					dStr(dd, "state", dplink::skipReason(true, nodplink, false, false));
					top->setObject("dplink", dd);
					dd->release();
				}
				if (OSDictionary *sd = OSDictionary::withCapacity(1)) {
					dStr(sd, "state", "disabled:-rdna3-nodcn");
					top->setObject("scanout", sd);
					sd->release();
				}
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
				publishFbNative(top);   // task 027: EDID + the EDID-best mode, whatever Stage E then does
				// answer 026 #6: a normal boot runs Stage E (one live training) and skips the Stage D train-only runs;
				// -rdna3-noscanout runs Stage D as in task 024 and no Stage E
				// answer 026-3 #1: Stage E only when the Stage R pins (runSmuPin) answered OK; otherwise Stage D as
				// with -rdna3-noscanout (fail closed)
				if (noscanout || !smuPinOk_) {
					dalStaleBoot(top, false, 0);   // task 029 (H7): no Stage E: a stale hard minimum goes now
					dcnStageD(top, conn, nconn, nodplink);
					if (OSDictionary *sd = OSDictionary::withCapacity(2)) {
						dStr(sd, "state", noscanout ? "disabled:-rdna3-noscanout" : "disabled:smu-pin");
						if (!noscanout)
							dStr(sd, "why", smuPinWhy_);
						top->setObject("scanout", sd);
						sd->release();
					}
				} else {
					if (OSDictionary *dd = OSDictionary::withCapacity(1)) {
						dStr(dd, "state", "skipped:stage-e");
						top->setObject("dplink", dd);
						dd->release();
					}
					dcnStageE(top, conn, nconn, scanbars);
				}
				st = "done";
			}
		}
	}
	if (img)
		IOFree(img, dcn32::kRomMax);
	dpwStart(top);   // task 029 (D2): only with Stage E live
	lpStart(top);    // task 030: -rdna3-lowpower* only (default: nothing read, written or sent)
	dStr(top, "state", st);
	dNum(top, "dcn_writes_allowed", dcnAllowN_);
	dNum(top, "dcn_write_budget", kDcnWriteBudget);
	dNum(top, "refused_writes_total", refusedWrites_);
	setProperty("RDNA3Dcn32", top);
	top->release();
	LOG("dcn: %s (%u DCN dwords allow-listed of %u, %u refused writes in total)", st, dcnAllowN_, kDcnWriteBudget,
	    refusedWrites_);
}
