// SPDX-License-Identifier: MIT
// RDNA3Graphics — PSP 13.0.0 bootloader component loading. See psp13.hpp.
#include "psp13.hpp"

namespace rdna3 {
namespace psp13 {

namespace {
// psp_wait_for(reg, val, mask) with mask 0xffffffff: poll until reg == val.
bool waitEq(const RegIo &io, uint32_t dw, uint32_t want, uint32_t timeoutUs, uint32_t *last, uint32_t *usedUs)
{
	uint32_t t = 0;
	uint32_t v = io.rreg(io.ctx, dw);
	while (v != want && t < timeoutUs) {
		io.udelay(io.ctx, kPollStepUs);
		t += kPollStepUs;
		v = io.rreg(io.ctx, dw);
	}
	if (last) *last = v;
	if (usedUs) *usedUs = t;
	return v == want;
}

bool waitNonZero(const RegIo &io, uint32_t dw, uint32_t timeoutUs, uint32_t *last, uint32_t *usedUs)
{
	uint32_t t = 0;
	uint32_t v = io.rreg(io.ctx, dw);
	while (v == 0 && t < timeoutUs) {
		io.udelay(io.ctx, kPollStepUs);
		t += kPollStepUs;
		v = io.rreg(io.ctx, dw);
	}
	if (last) *last = v;
	if (usedUs) *usedUs = t;
	return v != 0;
}

int finish(const RegIo &io, const Regs &r, LoadResult *res, int st, int step)
{
	res->status = st;
	res->errorStep = step;
	res->sosAlive = io.rreg(io.ctx, r.c2p81);
	res->sosFwVersion = io.rreg(io.ctx, r.c2p58);
	res->c2p35Last = io.rreg(io.ctx, r.c2p35);
	return st;
}
}  // namespace

uint32_t buildPlan(const psp::SosImage &img, Step *out, uint32_t max)
{
	if (img.status != psp::kOk || !out)
		return 0;
	// psp_hw_start() order; psp_v13_0 has no ipkeymgr loader.
	static const Step kOrder[] = {
		{psp::kTypeKdb, psp::kTypeKdb, kBlLoadKeyDatabase, "KDB"},
		{psp::kTypeKdb, psp::kTypeSpl, kBlLoadTosSplTable, "SPL(kdb blob)"},
		{psp::kTypeSysDrv, psp::kTypeSysDrv, kBlLoadSysdrv, "SYS_DRV"},
		{psp::kTypeSocDrv, psp::kTypeSocDrv, kBlLoadSocdrv, "SOC_DRV"},
		{psp::kTypeIntfDrv, psp::kTypeIntfDrv, kBlLoadIntfdrv, "INTF_DRV"},
		{psp::kTypeDbgDrv, psp::kTypeDbgDrv, kBlLoadDbgdrv, "DBG_DRV"},
		{psp::kTypeRasDrv, psp::kTypeRasDrv, kBlLoadRasdrv, "RAS_DRV"},
		{psp::kTypeSpdmDrv, psp::kTypeSpdmDrv, kBlLoadSpdmdrv, "SPDM_DRV"},
		{psp::kTypeSos, psp::kTypeSos, kBlLoadSosdrv, "SOS"},
	};
	if (!img.find(psp::kTypeSos) || !img.find(psp::kTypeSysDrv))
		return 0;
	uint32_t n = 0;
	for (const Step &s : kOrder) {
		if (!img.find(s.gateType) || !img.find(s.blobType))
			continue;
		if (n >= max)
			return 0;
		out[n++] = s;
	}
	return n;
}

int load(const RegIo &io, const Regs &r, const psp::SosImage &img, const uint8_t *fw, uint32_t fwLen,
         const FwSink &sink, uint64_t fwMcAddr, uint32_t timeoutUs, LoadResult *res)
{
	if (!res)
		return kErrArgs;
	*res = LoadResult{};
	res->errorStep = -1;
	if (!io.valid() || !sink.stage || !fw || fwLen != img.sizeBytes || img.status != psp::kOk ||
	    (fwMcAddr & (psp::kPsp1Meg - 1)) || (fwMcAddr >> 20) > 0xFFFFFFFFull || !fwMcAddr) {
		res->status = kErrArgs;
		return res->status;
	}
	if (!timeoutUs)
		timeoutUs = kDefaultTimeoutUs;

	Step plan[kMaxSteps];
	res->planSteps = buildPlan(img, plan, kMaxSteps);
	if (!res->planSteps) {
		res->status = kErrNoPlan;
		return res->status;
	}

	res->c2p33 = io.rreg(io.ctx, r.c2p33);
	res->c2p35Initial = io.rreg(io.ctx, r.c2p35);
	res->c2p81Initial = io.rreg(io.ctx, r.c2p81);

	// psp_v13_0_bootloader_load_*(): sOS alive -> skip everything (no reset / reload; Linux does the same).
	if (res->c2p81Initial != 0) {
		res->alreadyAlive = true;
		return finish(io, r, res, kOk, -1);
	}
	if (!(res->c2p33 & kIfwiReadyBit))
		return finish(io, r, res, kErrIfwiNotReady, -1);

	const uint32_t c2p36 = (uint32_t)(fwMcAddr >> 20);
	for (uint32_t i = 0; i < res->planSteps; i++) {
		const Step &s = plan[i];
		StepRecord &rec = res->steps[i];
		rec.cmd = s.cmd;
		rec.blobType = s.blobType;

		if (io.rreg(io.ctx, r.c2p81) != 0)  // tOS alive -> remaining components are skipped (Linux returns 0)
			break;
		uint32_t usedUs = 0;
		if (!waitEq(io, r.c2p35, kBootloaderReady, timeoutUs, &rec.c2p35Before, &usedUs))
			return finish(io, r, res, kErrBlNotReady, (int)i);

		const psp::Component *c = img.find(s.blobType);
		if (!c || (uint64_t)c->fileOffset + c->sizeBytes > fwLen || !sink.stage(sink.ctx, fw + c->fileOffset, c->sizeBytes))
			return finish(io, r, res, kErrStage, (int)i);

		io.wreg(io.ctx, r.c2p36, c2p36);
		io.wreg(io.ctx, r.c2p35, s.cmd);
		res->writes += 2;
		res->c2p36Written = c2p36;

		if (s.cmd == kBlLoadSosdrv) {
			io.mdelay(io.ctx, kSosHandshakeDelayMs);  // "there might be handshake issue with hardware which needs delay"
			uint32_t alive = 0;
			const bool ok = waitNonZero(io, r.c2p81, timeoutUs, &alive, &rec.waitUs);
			rec.c2p35After = io.rreg(io.ctx, r.c2p35);
			if (!ok)
				return finish(io, r, res, kErrSosTimeout, (int)i);
		} else {
			const bool ok = waitEq(io, r.c2p35, kBootloaderReady, timeoutUs, &rec.c2p35After, &rec.waitUs);
			if (!ok)
				return finish(io, r, res, kErrBlCmdTimeout, (int)i);
		}
		res->stepsDone++;
	}
	return finish(io, r, res, kOk, -1);
}

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrArgs: return "bad-args";
	case kErrNoPlan: return "no-plan";
	case kErrIfwiNotReady: return "ifwi-not-ready";
	case kErrBlNotReady: return "bootloader-not-ready";
	case kErrStage: return "stage-failed";
	case kErrBlCmdTimeout: return "bootloader-cmd-timeout";
	case kErrSosTimeout: return "sos-alive-timeout";
	default: return "?";
	}
}

const char *cmdName(uint32_t cmd)
{
	switch (cmd) {
	case kBlLoadSysdrv: return "PSP_BL__LOAD_SYSDRV";
	case kBlLoadSosdrv: return "PSP_BL__LOAD_SOSDRV";
	case kBlLoadKeyDatabase: return "PSP_BL__LOAD_KEY_DATABASE";
	case kBlLoadSocdrv: return "PSP_BL__LOAD_SOCDRV";
	case kBlLoadDbgdrv: return "PSP_BL__LOAD_DBGDRV";
	case kBlLoadIntfdrv: return "PSP_BL__LOAD_INTFDRV";
	case kBlLoadRasdrv: return "PSP_BL__LOAD_RASDRV";
	case kBlLoadTosSplTable: return "PSP_BL__LOAD_TOS_SPL_TABLE";
	case kBlLoadSpdmdrv: return "PSP_BL__LOAD_SPDMDRV";
	default: return "?";
	}
}

}  // namespace psp13
}  // namespace rdna3
