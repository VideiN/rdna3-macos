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

// =================================================================================================================
// Phase 2.1: KM ring
// =================================================================================================================
namespace {
static_assert(kRingSize == kFenceBufSize && kRingSize == kCmdBufSize, "one zero page serves all three buffers");
const uint8_t kZeroPage[kRingSize] = {};

// psp_wait_for(reg, val, mask): poll until (reg & mask) == val
bool waitMasked(const RegIo &io, uint32_t dw, uint32_t want, uint32_t mask, uint32_t timeoutUs, uint32_t *last,
                uint32_t *usedUs)
{
	uint32_t t = 0;
	uint32_t v = io.rreg(io.ctx, dw);
	while ((v & mask) != want && t < timeoutUs) {
		io.udelay(io.ctx, kPollStepUs);
		t += kPollStepUs;
		v = io.rreg(io.ctx, dw);
	}
	if (last) *last = v;
	if (usedUs) *usedUs = t;
	return (v & mask) == want;
}

inline uint32_t lo32(uint64_t v) { return (uint32_t)v; }
inline uint32_t hi32(uint64_t v) { return (uint32_t)(v >> 32); }
inline bool aligned(uint64_t v, uint64_t a) { return (v & (a - 1)) == 0; }
inline bool disjoint(uint64_t a, uint64_t al, uint64_t b, uint64_t bl) { return a + al <= b || b + bl <= a; }

void wr(KmRing &k, uint32_t dw, uint32_t v)
{
	k.io.wreg(k.io.ctx, dw, v);
	k.writes++;
}

bool layoutOk(const KmRing &k)
{
	const KmLayout &l = k.lay;
	if (!k.io.valid() || !k.mem.valid() || !l.fbBase || !aligned(l.fbBase, 1ull << 24))
		return false;
	if (!aligned(l.ringOff, 0x1000) || !aligned(l.cmdOff, 0x1000) || !aligned(l.fenceOff, 0x1000) ||
	    !aligned(l.smcOff, 0x1000) || !aligned(l.tmrOff, kTmrAlignment) || !l.smcMax || !l.tmrMax)
		return false;
	const uint64_t r[5][2] = {{l.ringOff, kRingSize}, {l.cmdOff, kCmdBufSize}, {l.fenceOff, kFenceBufSize},
	                          {l.smcOff, l.smcMax}, {l.tmrOff, l.tmrMax}};
	for (int i = 0; i < 5; i++)
		for (int j = i + 1; j < 5; j++)
			if (!disjoint(r[i][0], r[i][1], r[j][0], r[j][1]))
				return false;
	return true;
}
}  // namespace

void prepLoadToc(uint32_t cmd[kCmdDw], uint64_t tocMc, uint32_t size)
{
	for (uint32_t i = 0; i < kCmdDw; i++) cmd[i] = 0;
	cmd[kCmdDwCmdId] = kGfxCmdLoadToc;
	cmd[kCmdDwCmd + 0] = lo32(tocMc);
	cmd[kCmdDwCmd + 1] = hi32(tocMc);
	cmd[kCmdDwCmd + 2] = size;
}

void prepLoadIpFw(uint32_t cmd[kCmdDw], uint64_t fwMc, uint32_t size, uint32_t fwType)
{
	for (uint32_t i = 0; i < kCmdDw; i++) cmd[i] = 0;
	cmd[kCmdDwCmdId] = kGfxCmdLoadIpFw;
	cmd[kCmdDwCmd + 0] = lo32(fwMc);
	cmd[kCmdDwCmd + 1] = hi32(fwMc);
	cmd[kCmdDwCmd + 2] = size;
	cmd[kCmdDwCmd + 3] = fwType;
}

void prepSetupTmr(uint32_t cmd[kCmdDw], uint64_t tmrMc, uint32_t size, uint64_t tmrPa)
{
	for (uint32_t i = 0; i < kCmdDw; i++) cmd[i] = 0;
	cmd[kCmdDwCmdId] = kGfxCmdSetupTmr;
	cmd[kCmdDwCmd + 0] = lo32(tmrMc);
	cmd[kCmdDwCmd + 1] = hi32(tmrMc);
	cmd[kCmdDwCmd + 2] = size;
	cmd[kCmdDwCmd + 3] = kTmrFlagVirtPhyAddr;
	cmd[kCmdDwCmd + 4] = lo32(tmrPa);
	cmd[kCmdDwCmd + 5] = hi32(tmrPa);
}

int ringCreate(KmRing &k, RingOpResult *r)
{
	RingOpResult tmp{};
	if (!r) r = &tmp;
	*r = RingOpResult{};
	if (!layoutOk(k))
		return r->status = kKmErrArgs;
	if (k.io.rreg(k.io.ctx, k.regs.c2p81) == 0)
		return r->status = kKmErrSosNotAlive;

	// fresh ring / fence / command memory (amdgpu_bo_create_kernel + psp_load_fw memset(fence_buf, 0))
	if (!k.mem.write(k.mem.ctx, k.lay.ringOff, kZeroPage, kRingSize) ||
	    !k.mem.write(k.mem.ctx, k.lay.fenceOff, kZeroPage, kFenceBufSize) ||
	    !k.mem.write(k.mem.ctx, k.lay.cmdOff, kZeroPage, kCmdBufSize))
		return r->status = kKmErrMem;

	uint32_t used = 0;
	if (!waitMasked(k.io, k.regs.c2p64, kTosRespFlag, kTosRespMask, kRingWaitUs, &r->c2p64Before, &used))
		return r->status = kKmErrNotReady;

	const uint64_t mc = k.lay.fbBase + k.lay.ringOff;
	wr(k, k.regs.c2p69, lo32(mc));
	wr(k, k.regs.c2p70, hi32(mc));
	wr(k, k.regs.c2p71, kRingSize);
	wr(k, k.regs.c2p64, kRingTypeKm << 16);
	k.io.mdelay(k.io.ctx, kSosHandshakeDelayMs);
	if (!waitMasked(k.io, k.regs.c2p64, kTosRespFlag, kTosRespMask, kRingWaitUs, &r->c2p64After, &r->waitUs))
		return r->status = kKmErrRingResp;
	k.created = true;
	k.fenceValue = 0;
	return r->status = kKmOk;
}

int ringStop(KmRing &k, RingOpResult *r)
{
	RingOpResult tmp{};
	if (!r) r = &tmp;
	*r = RingOpResult{};
	if (!k.io.valid())
		return r->status = kKmErrArgs;
	r->c2p64Before = k.io.rreg(k.io.ctx, k.regs.c2p64);
	wr(k, k.regs.c2p64, kCtrlDestroyRings);
	k.io.mdelay(k.io.ctx, kSosHandshakeDelayMs);
	const bool ok = waitMasked(k.io, k.regs.c2p64, kTosRespFlag, kTosRespMask, kRingWaitUs, &r->c2p64After, &r->waitUs);
	k.created = false;
	return r->status = ok ? kKmOk : kKmErrRingResp;
}

int submitCmd(KmRing &k, const uint32_t cmd[kCmdDw], uint32_t timeoutUs, CmdRecord *rec)
{
	CmdRecord tmp{};
	if (!rec) rec = &tmp;
	*rec = CmdRecord{};
	if (!cmd || !k.created || !layoutOk(k))
		return rec->status = kKmErrArgs;
	if (!timeoutUs)
		timeoutUs = kCmdTimeoutUs;
	rec->cmdId = cmd[kCmdDwCmdId];

	// psp_cmd_submit_buf(): memset(cmd_resp_buf, 0, 4 KiB); memcpy(cmd_resp_buf, cmd, 1024)
	if (!k.mem.write(k.mem.ctx, k.lay.cmdOff, kZeroPage, kCmdBufSize) ||
	    !k.mem.write(k.mem.ctx, k.lay.cmdOff, cmd, kCmdRespSize))
		return rec->status = kKmErrMem;

	// psp_ring_cmd_submit()
	const uint32_t ringDw = kRingSize / 4, frameDw = kFrameSize / 4;
	const uint32_t wptr = k.io.rreg(k.io.ctx, k.regs.c2p67);
	rec->wptrBefore = wptr;
	const uint32_t frame = (wptr % ringDw == 0) ? 0 : wptr / frameDw;
	rec->frame = frame;
	if (frame >= kRingSize / kFrameSize)
		return rec->status = kKmErrWptr;
	const uint32_t index = k.fenceValue + 1;
	const uint64_t cmdMc = k.lay.fbBase + k.lay.cmdOff, fenceMc = k.lay.fbBase + k.lay.fenceOff;
	uint32_t fr[kFrameSize / 4] = {};
	fr[kFrDwCmdLo] = lo32(cmdMc);
	fr[kFrDwCmdHi] = hi32(cmdMc);
	fr[kFrDwCmdSize] = 0;  // Linux leaves cmd_buf_size 0
	fr[kFrDwFenceLo] = lo32(fenceMc);
	fr[kFrDwFenceHi] = hi32(fenceMc);
	fr[kFrDwFenceValue] = index;
	if (!k.mem.write(k.mem.ctx, k.lay.ringOff + (uint64_t)frame * kFrameSize, fr, kFrameSize))  // + HDP flush
		return rec->status = kKmErrMem;
	k.fenceValue = index;
	rec->fenceExpected = index;
	rec->wptrAfter = (wptr + frameDw) % ringDw;
	wr(k, k.regs.c2p67, rec->wptrAfter);
	rec->sent = true;

	// wait for the fence
	uint32_t t = 0, fence = 0;
	for (;;) {
		if (!k.mem.read(k.mem.ctx, k.lay.fenceOff, &fence, 4))
			return rec->status = kKmErrMem;
		if (fence == index || t >= timeoutUs)
			break;
		k.io.udelay(k.io.ctx, kFencePollUs);
		t += kFencePollUs;
	}
	rec->fenceSeen = fence;
	rec->waitUs = t;

	uint32_t resp[8] = {};
	if (!k.mem.read(k.mem.ctx, k.lay.cmdOff + kCmdDwResp * 4, resp, sizeof(resp)))
		return rec->status = kKmErrMem;
	rec->respStatus = resp[kRespDwStatus];
	rec->respFwAddrLo = resp[kRespDwFwAddrLo];
	rec->respFwAddrHi = resp[kRespDwFwAddrHi];
	rec->respTmrSize = resp[kRespDwTmrSize];
	if (fence != index)
		return rec->status = kKmErrFenceTimeout;
	if (rec->respStatus != 0)
		return rec->status = kKmErrRespStatus;
	return rec->status = kKmOk;
}

int runKm(KmRing &k, const uint8_t *toc, uint32_t tocLen, const FwSink &tocSink, uint64_t tocMc, const uint8_t *smc,
          uint32_t smcLen, Order order, KmResult *res)
{
	if (!res)
		return kKmErrArgs;
	*res = KmResult{};
	res->failedStage = kStageNone;
	auto fail = [&](int st, int stage) {
		res->status = st;
		res->failedStage = stage;
		res->writes = k.writes;
		return st;
	};
	if (!layoutOk(k) || !tocSink.stage || !tocMc || !aligned(tocMc, 0x1000))
		return fail(kKmErrArgs, kStageNone);
	if (!toc || !tocLen || tocLen > psp::kPsp1Meg || !smc || !smcLen || smcLen > k.lay.smcMax || (smcLen & 3))
		return fail(kKmErrPayload, kStageNone);

	res->c2p64Initial = k.io.rreg(k.io.ctx, k.regs.c2p64);
	res->c2p67Initial = k.io.rreg(k.io.ctx, k.regs.c2p67);
	res->c2p81 = k.io.rreg(k.io.ctx, k.regs.c2p81);
	res->tocMc = tocMc;
	res->tocSize = tocLen;
	res->smcMc = k.lay.fbBase + k.lay.smcOff;
	res->smcSize = smcLen;
	res->tmrMc = k.lay.fbBase + k.lay.tmrOff;
	res->tmrPa = res->tmrMc - k.lay.fbBase + k.lay.fbOffset;

	// 1. ring
	if (ringCreate(k, &res->ring) != kKmOk)
		return fail(res->ring.status, kStageRing);
	res->ringOk = true;

	// 2. LOAD_TOC (psp_load_toc: psp_copy_fw(toc) into fw_pri, then the command)
	uint32_t cmd[kCmdDw];
	if (!tocSink.stage(tocSink.ctx, toc, tocLen))
		return fail(kKmErrMem, kStageToc);
	prepLoadToc(cmd, tocMc, tocLen);
	if (submitCmd(k, cmd, 0, &res->toc) != kKmOk)
		return fail(res->toc.status, kStageToc);
	res->tmrSize = res->toc.respTmrSize;
	if (!res->tmrSize || (res->tmrSize & 0xFFF) || res->tmrSize > k.lay.tmrMax)
		return fail(kKmErrTmrSize, kStageToc);
	res->tocOk = true;

	auto loadSmc = [&]() -> int {
		if (!k.mem.write(k.mem.ctx, k.lay.smcOff, smc, smcLen))
			return fail(kKmErrMem, kStageSmc);
		prepLoadIpFw(cmd, res->smcMc, smcLen, kGfxFwTypeSmu);
		if (submitCmd(k, cmd, 0, &res->smc) != kKmOk)
			return fail(res->smc.status, kStageSmc);
		res->smcOk = true;
		return kKmOk;
	};
	auto setupTmr = [&]() -> int {
		prepSetupTmr(cmd, res->tmrMc, res->tmrSize, res->tmrPa);
		if (submitCmd(k, cmd, 0, &res->tmr) != kKmOk)
			return fail(res->tmr.status, kStageTmr);
		res->tmrOk = true;
		return kKmOk;
	};
	if (order == kOrderUpstream) {
		if (loadSmc() != kKmOk) return res->status;
		if (setupTmr() != kKmOk) return res->status;
	} else {
		if (setupTmr() != kKmOk) return res->status;
		if (loadSmc() != kKmOk) return res->status;
	}
	res->status = kKmOk;
	res->writes = k.writes;
	return kKmOk;
}

void prepAutoloadRlc(uint32_t cmd[kCmdDw])
{
	for (uint32_t i = 0; i < kCmdDw; i++) cmd[i] = 0;
	cmd[kCmdDwCmdId] = kGfxCmdAutoloadRlc;
}

int loadNonPspFw(KmRing &k, const NpPiece *pieces, uint32_t n, uint32_t autoloadAfterId, uint64_t fwBufOff,
                 uint32_t fwBufMax, NpResult *res)
{
	if (!res)
		return kKmErrArgs;
	*res = NpResult{};
	res->failedIndex = -1;
	auto fail = [&](int st, int idx) {
		res->status = st;
		res->failedIndex = idx;
		res->writes = k.writes;
		return st;
	};
	if (!k.created || !layoutOk(k) || !pieces || !n || n > kMaxNpPieces || !aligned(fwBufOff, 0x1000) || !fwBufMax)
		return fail(kKmErrArgs, -1);
	const KmLayout &l = k.lay;
	const uint64_t used[5][2] = {{l.ringOff, kRingSize}, {l.cmdOff, kCmdBufSize}, {l.fenceOff, kFenceBufSize},
	                             {l.smcOff, l.smcMax}, {l.tmrOff, l.tmrMax}};
	for (const auto &u : used)
		if (!disjoint(fwBufOff, fwBufMax, u[0], u[1]))
			return fail(kKmErrArgs, -1);
	// the autoload trigger must be in the list, and be its last element (nothing may follow it)
	if (pieces[n - 1].ucodeId != autoloadAfterId)
		return fail(kKmErrArgs, -1);
	// layout pass: every piece fits (PAGE aligned slots)
	uint64_t off = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (!pieces[i].data || !pieces[i].size || (pieces[i].size & 3))
			return fail(kKmErrPayload, (int)i);
		off += (pieces[i].size + 0xFFFull) & ~0xFFFull;
		if (off > fwBufMax)
			return fail(kKmErrPayload, (int)i);
	}
	res->fwBufMc = l.fbBase + fwBufOff;
	res->fwBufUsed = (uint32_t)off;

	uint32_t cmd[kCmdDw];
	off = 0;
	for (uint32_t i = 0; i < n; i++) {
		const NpPiece &p = pieces[i];
		NpRecord &r = res->rec[i];
		res->count = i + 1;
		r.fwType = p.fwType;
		r.ucodeId = p.ucodeId;
		r.size = p.size;
		r.mc = l.fbBase + fwBufOff + off;
		if (!k.mem.write(k.mem.ctx, fwBufOff + off, p.data, p.size))
			return fail(kKmErrMem, (int)i);
		prepLoadIpFw(cmd, r.mc, p.size, p.fwType);
		if (submitCmd(k, cmd, 0, &r.cmd) != kKmOk)
			return fail(r.cmd.status, (int)i);
		res->loaded++;
		off += (p.size + 0xFFFull) & ~0xFFFull;
		if (p.ucodeId == autoloadAfterId) {
			// "Start rlc autoload after psp received all the gfx firmware"
			prepAutoloadRlc(cmd);
			res->autoloadSent = true;
			if (submitCmd(k, cmd, 0, &res->autoload) != kKmOk)
				return fail(res->autoload.status, -1);
			res->autoloadOk = true;
		}
	}
	res->status = kKmOk;
	res->writes = k.writes;
	return kKmOk;
}

int loadIpFw(KmRing &k, const NpPiece &p, uint64_t stageOff, uint32_t stageMax, NpRecord *rec)
{
	if (!rec)
		return kKmErrArgs;
	*rec = NpRecord{};
	if (!k.created || !layoutOk(k) || !aligned(stageOff, 0x1000) || !p.data || !p.size || (p.size & 3) ||
	    p.size > stageMax)
		return rec->cmd.status = kKmErrArgs;
	const KmLayout &l = k.lay;
	const uint64_t used[5][2] = {{l.ringOff, kRingSize}, {l.cmdOff, kCmdBufSize}, {l.fenceOff, kFenceBufSize},
	                             {l.smcOff, l.smcMax}, {l.tmrOff, l.tmrMax}};
	for (const auto &u : used)
		if (!disjoint(stageOff, stageMax, u[0], u[1]))
			return rec->cmd.status = kKmErrArgs;
	rec->fwType = p.fwType;
	rec->ucodeId = p.ucodeId;
	rec->size = p.size;
	rec->mc = l.fbBase + stageOff;
	if (!k.mem.write(k.mem.ctx, stageOff, p.data, p.size))
		return rec->cmd.status = kKmErrMem;
	uint32_t cmd[kCmdDw];
	prepLoadIpFw(cmd, rec->mc, p.size, p.fwType);
	return submitCmd(k, cmd, 0, &rec->cmd);
}

const char *kmStatusName(int s)
{
	switch (s) {
	case kKmOk: return "ok";
	case kKmErrArgs: return "bad-args";
	case kKmErrNotReady: return "tos-not-ready";
	case kKmErrRingResp: return "ring-response";
	case kKmErrMem: return "vram-access";
	case kKmErrWptr: return "wptr-out-of-ring";
	case kKmErrFenceTimeout: return "fence-timeout";
	case kKmErrRespStatus: return "resp-status";
	case kKmErrTmrSize: return "bad-tmr-size";
	case kKmErrPayload: return "bad-payload";
	case kKmErrSosNotAlive: return "sos-not-alive";
	default: return "?";
	}
}

const char *stageName(int s)
{
	switch (s) {
	case kStageNone: return "none";
	case kStageRing: return "ring";
	case kStageToc: return "LOAD_TOC";
	case kStageSmc: return "LOAD_IP_FW(SMC)";
	case kStageTmr: return "SETUP_TMR";
	default: return "?";
	}
}

const char *gfxCmdName(uint32_t id)
{
	switch (id) {
	case kGfxCmdSetupTmr: return "SETUP_TMR";
	case kGfxCmdLoadIpFw: return "LOAD_IP_FW";
	case kGfxCmdDestroyTmr: return "DESTROY_TMR";
	case kGfxCmdLoadToc: return "LOAD_TOC";
	case kGfxCmdAutoloadRlc: return "AUTOLOAD_RLC";
	default: return "?";
	}
}

}  // namespace psp13
}  // namespace rdna3
