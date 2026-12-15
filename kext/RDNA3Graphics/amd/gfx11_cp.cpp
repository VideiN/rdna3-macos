// SPDX-License-Identifier: MIT
// RDNA3Graphics — GC 11.0.0 RS64 command processor bring-up (see gfx11_cp.hpp for the upstream references).
#include "gfx11_cp.hpp"

#include "cp_layout.hpp"
#include "csb_gfx11_data.hpp"
#include "nbio43_db.hpp"

namespace rdna3 {

namespace cplayout {
const char *winStatusName(int s)
{
	switch (s) {
	case kWinOk: return "ok";
	case kWinEmpty: return "empty";
	case kWinAlign: return "unaligned";
	case kWinOverflow: return "overflow";
	case kWinForbiddenLow: return "forbidden [0, 2 MiB)";
	case kWinForbiddenTmr: return "forbidden TMR [16 MiB, 64 MiB)";
	case kWinOutside: return "outside the CPU write windows";
	case kWinBar: return "beyond BAR0";
	default: return "?";
	}
}
}  // namespace cplayout

namespace nbio43db {
const char *dbStatusName(int s)
{
	switch (s) {
	case kDbOk: return "ok";
	case kDbNotAllowed: return "offset not allowlisted";
	case kDbAlign: return "unaligned";
	case kDbBounds: return "beyond BAR2";
	default: return "?";
	}
}
}  // namespace nbio43db

namespace gfx11cp {

namespace {
uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
constexpr uint32_t lo32(uint64_t v) { return (uint32_t)v; }
constexpr uint32_t hi32(uint64_t v) { return (uint32_t)(v >> 32); }
}  // namespace

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrArgs: return "bad arguments";
	case kErrFwHeader: return "firmware header";
	case kErrForeignState: return "foreign CP state";
	case kErrTimeout: return "timeout";
	case kErrReadback: return "readback mismatch";
	case kErrMem: return "VRAM access failed";
	case kErrRange: return "address outside arena";
	case kErrDoorbell: return "doorbell refused";
	case kErrRingFull: return "ring full";
	case kErrTooLong: return "packet stream too long";
	default: return "?";
	}
}

// ---- firmware headers ----
// common_firmware_header: size_bytes +0, header_size_bytes +4, header_version_major u16 +8, minor +10, ip major +12
int parseRs64Start(const uint8_t *fw, uint32_t len, Rs64Start *out)
{
	if (!fw || !out || len < 64)
		return kErrArgs;
	const uint32_t hdrSize = le32(fw + 4);
	const uint32_t ver = le32(fw + 8);   // major (low 16) | minor (high 16)
	if ((ver & 0xffff) != 2 || hdrSize < 60 || le32(fw) != len)
		return kErrFwHeader;
	out->lo = le32(fw + 52);
	out->hi = le32(fw + 56);
	out->pc = (out->hi << 30) | (out->lo >> 2);
	out->pcHi = out->hi >> 2;
	return kOk;
}

int parseMesStart(const uint8_t *fw, uint32_t len, MesStart *out)
{
	if (!fw || !out || len < 72)
		return kErrArgs;
	const uint32_t hdrSize = le32(fw + 4);
	const uint32_t ver = le32(fw + 8);
	if ((ver & 0xffff) != 1 || hdrSize < 72 || le32(fw) != len)
		return kErrFwHeader;
	out->ucStart = (uint64_t)le32(fw + 60) << 32 | le32(fw + 56);
	out->dataStart = (uint64_t)le32(fw + 68) << 32 | le32(fw + 64);
	const uint64_t a = out->ucStart >> 2;
	out->pc = lo32(a);
	out->pcHi = hi32(a);
	return kOk;
}

// ---- PM4 ----
uint32_t buildSetUconfigReg(uint32_t *out, uint32_t regDword, uint32_t value)
{
	out[0] = pkt3(kOpSetUconfigReg, 1);
	out[1] = regDword - kSetUconfigRegStart;
	out[2] = value;
	return kSetUconfigDw;
}

uint32_t buildWriteDataReg(uint32_t *out, uint32_t cmd, uint32_t regDword, uint32_t value)
{
	out[0] = pkt3(kOpWriteData, 3);
	out[1] = cmd | kWdDstSelReg;
	out[2] = regDword;
	out[3] = 0;
	out[4] = value;
	return kWriteDataDw;
}

uint32_t buildWriteDataMem(uint32_t *out, uint64_t mc, uint32_t value)
{
	out[0] = pkt3(kOpWriteData, 3);
	out[1] = kWdDstSelMemAsync | kWdWrConfirm;
	out[2] = lo32(mc) & ~3u;
	out[3] = hi32(mc);
	out[4] = value;
	return kWriteDataDw;
}

uint32_t buildReleaseMem64(uint32_t *out, uint64_t mc, uint64_t seq, bool irq)
{
	out[0] = pkt3(kOpReleaseMem, 6);
	out[1] = kRelMemDw1;
	out[2] = kRelMemDataSel64 | (irq ? kRelMemIntSelIrq : 0);
	out[3] = lo32(mc);
	out[4] = hi32(mc);
	out[5] = lo32(seq);
	out[6] = hi32(seq);
	out[7] = 0;
	return kReleaseMemDw;
}

uint32_t buildSetResources(uint32_t *out, uint64_t queueMask)
{
	out[0] = pkt3(kOpSetResources, 6);
	out[1] = (0u << 0) | (0xAu << 16) | (0u << 29);   // vmid_mask 0, unmap_latency 0xa, queue_type 0 (KIQ)
	out[2] = lo32(queueMask);
	out[3] = hi32(queueMask);
	out[4] = 0;   // cleaner shader addr lo
	out[5] = 0;   // cleaner shader addr hi
	out[6] = 0;   // oac mask
	out[7] = 0;   // gds heap base / size
	return kSetResourcesDw;
}

uint32_t buildMapQueues(uint32_t *out, uint32_t me, uint32_t pipe, uint32_t queue, uint32_t engSel,
                        uint32_t doorbellIndex, uint64_t mqdMc, uint64_t wptrMc)
{
	out[0] = pkt3(kOpMapQueues, 5);
	out[1] = (0u << 4) | (0u << 8) | ((queue & 7u) << 13) | ((pipe & 3u) << 16) | ((me & 3u) << 18) | (0u << 21) |
	         (0u << 24) | ((engSel & 7u) << 26) | (1u << 29);
	out[2] = doorbellIndex << 2;
	out[3] = lo32(mqdMc);
	out[4] = hi32(mqdMc);
	out[5] = lo32(wptrMc);
	out[6] = hi32(wptrMc);
	return kMapQueuesDw;
}

// ---- CSB ----
uint32_t csbSize()
{
	uint32_t n = 2 + 3;
	for (unsigned i = 0; i < csbdata::kContextExtentCount; i++)
		n += 2 + csbdata::kContextExtents[i].count;
	return n + 3 + 2 + 2;
}

uint32_t buildCsb(uint32_t *out, uint32_t maxDw, uint32_t tileSteeringRel, uint32_t tileSteeringValue)
{
	if (!out || maxDw < csbSize())
		return 0;
	uint32_t n = 0;
	out[n++] = pkt3(kOpPreambleCntl, 0);
	out[n++] = kPreambleBeginClearState;
	out[n++] = pkt3(kOpContextControl, 1);
	out[n++] = 0x80000000u;
	out[n++] = 0x80000000u;
	for (unsigned i = 0; i < csbdata::kContextExtentCount; i++) {
		const csbdata::Extent &e = csbdata::kContextExtents[i];
		out[n++] = pkt3(kOpSetContextReg, e.count);
		out[n++] = e.regIndex - kSetContextRegStart;
		for (uint32_t j = 0; j < e.count; j++)
			out[n++] = e.values[j];
	}
	out[n++] = pkt3(kOpSetContextReg, 1);
	out[n++] = tileSteeringRel;
	out[n++] = tileSteeringValue;
	out[n++] = pkt3(kOpPreambleCntl, 0);
	out[n++] = kPreambleEndClearState;
	out[n++] = pkt3(kOpClearState, 0);
	out[n++] = 0;
	return n;
}

// ---- registers ----
void wr(Ctx &c, uint32_t dw, uint32_t v)
{
	if (c.budget && c.writes >= c.budget) {
		c.overBudget = true;
		return;
	}
	c.io.wreg(c.io.ctx, dw, v);
	c.writes++;
}

uint32_t rd(const Ctx &c, uint32_t dw) { return c.io.rreg(c.io.ctx, dw); }

void grbmSelect(Ctx &c, uint32_t me, uint32_t pipe, uint32_t queue, uint32_t vmid)
{
	wr(c, c.r.grbmGfxCntl, grbmSel(me, pipe, queue, vmid));
}

int precheck(const Ctx &c, PreState *s)
{
	PreState t{};
	t.cpStat = rd(c, c.r.cpStat);
	t.meCntl = rd(c, c.r.cpMeCntl);
	t.mecCntl = rd(c, c.r.cpMecRs64Cntl);
	t.mesCntl = rd(c, c.r.cpMesCntl);
	t.grbmGfxCntl = rd(c, c.r.grbmGfxCntl);
	if (s) *s = t;
	// reset defaults, or the post-AUTOLOAD_RLC state: halted AND held in pipe reset (answer 017-2, option A)
	const bool meOk = t.meCntl == kMeCntlDefault || t.meCntl == (kMeCntlDefault | kMeCntlPfpPipeReset | kMeCntlMePipeReset);
	const bool mecOk = t.mecCntl == kMecCntlDefault || t.mecCntl == (kMecCntlDefault | kMecPipeReset);
	return t.cpStat == 0 && meOk && mecOk && t.mesCntl == kMesCntlDefault ? kOk : kErrForeignState;
}

int configRs64(Ctx &c, const Rs64Start &pfp, const Rs64Start &me, const Rs64Start &mec)
{
	for (uint32_t p = 0; p < 2; p++) {
		grbmSelect(c, 0, p, 0, 0);
		wr(c, c.r.pfpPc, pfp.pc);
		wr(c, c.r.pfpPcHi, pfp.pcHi);
	}
	grbmSelect(c, 0, 0, 0, 0);
	uint32_t t = rd(c, c.r.cpMeCntl) | kMeCntlPfpPipeReset;
	wr(c, c.r.cpMeCntl, t);
	t &= ~kMeCntlPfpPipeReset;
	wr(c, c.r.cpMeCntl, t);

	for (uint32_t p = 0; p < 2; p++) {
		grbmSelect(c, 0, p, 0, 0);
		wr(c, c.r.mePc, me.pc);
		wr(c, c.r.mePcHi, me.pcHi);
	}
	grbmSelect(c, 0, 0, 0, 0);
	t = rd(c, c.r.cpMeCntl) | kMeCntlMePipeReset;
	wr(c, c.r.cpMeCntl, t);
	t &= ~kMeCntlMePipeReset;
	wr(c, c.r.cpMeCntl, t);

	for (uint32_t p = 0; p < 4; p++) {
		grbmSelect(c, 1, p, 0, 0);
		wr(c, c.r.mecPc, mec.pc);
		wr(c, c.r.mecPcHi, mec.pcHi);
	}
	grbmSelect(c, 0, 0, 0, 0);
	t = rd(c, c.r.cpMecRs64Cntl) | kMecPipeReset;
	wr(c, c.r.cpMecRs64Cntl, t);
	t &= ~kMecPipeReset;
	wr(c, c.r.cpMecRs64Cntl, t);
	return c.overBudget ? kErrArgs : kOk;
}

void disableGuiIdleInterrupt(Ctx &c)
{
	wr(c, c.r.intCntlRing0, rd(c, c.r.intCntlRing0) & ~kIntCntlGuiIdleMask);
}

void setDoorbellRanges(Ctx &c)
{
	wr(c, c.r.rbDbLower, nbio43db::kRbRangeLower);
	wr(c, c.r.rbDbUpper, nbio43db::kRbRangeUpper);
	wr(c, c.r.mecDbLower, nbio43db::kMecRangeLower);
	wr(c, c.r.mecDbUpper, nbio43db::kMecRangeUpper);
}

void initShMemVmid0(Ctx &c)
{
	grbmSelect(c, 0, 0, 0, 0);
	wr(c, c.r.shMemConfig, kShMemConfigVmid0);
}

void initCsb(Ctx &c, uint64_t csbMc, uint32_t dwords)
{
	wr(c, c.r.rlcCsibHi, hi32(csbMc));
	wr(c, c.r.rlcCsibLo, lo32(csbMc) & 0xfffffffcu);
	wr(c, c.r.rlcCsibLen, dwords);
}

void enableSrm(Ctx &c, SrmResult *res)
{
	SrmResult s{};
	s.before = rd(c, c.r.rlcSrmCntl);
	if ((s.before & (kSrmEnable | kSrmAutoIncr)) != (kSrmEnable | kSrmAutoIncr)) {
		wr(c, c.r.rlcSrmCntl, s.before | kSrmEnable | kSrmAutoIncr);
		s.written = true;
	}
	s.after = rd(c, c.r.rlcSrmCntl);
	if (res) *res = s;
}

void computeEnable(Ctx &c, bool enable)
{
	uint32_t d = rd(c, c.r.cpMecRs64Cntl);
	d &= ~(kMecInvalidateIcache | kMecPipeReset | kMecPipeActive | kMecHalt);
	d |= enable ? kMecPipeActive : (kMecInvalidateIcache | kMecPipeReset | kMecHalt);
	wr(c, c.r.cpMecRs64Cntl, d);
	c.io.udelay(c.io.ctx, 50);
}

int pollReg(const Ctx &c, uint32_t dw, uint32_t expect, uint32_t timeoutUs, uint32_t *val, uint32_t *waitedUs)
{
	uint32_t waited = 0, v = rd(c, dw);
	while (v != expect && waited < timeoutUs) {
		if (waited < 1000) {
			c.io.udelay(c.io.ctx, 10);
			waited += 10;
		} else {
			c.io.mdelay(c.io.ctx, 1);
			waited += 1000;
		}
		v = rd(c, dw);
	}
	if (val) *val = v;
	if (waitedUs) *waitedUs = waited;
	return v == expect ? kOk : kErrTimeout;
}

int gfxEnable(Ctx &c, bool enable, uint32_t timeoutUs, uint32_t *waitedUs)
{
	uint32_t t = rd(c, c.r.cpMeCntl);
	if (enable)
		t &= ~(kMeCntlMeHalt | kMeCntlPfpHalt);
	else
		t |= kMeCntlMeHalt | kMeCntlPfpHalt;
	wr(c, c.r.cpMeCntl, t);
	return pollReg(c, c.r.cpStat, 0, timeoutUs, nullptr, waitedUs);
}

void gfxStartRegs(Ctx &c)
{
	wr(c, c.r.maxContext, kMaxHwContexts - 1);
	wr(c, c.r.deviceId, 1);
}

void mesEnable(Ctx &c, const MesStart &sched, const MesStart &kiq)
{
	wr(c, c.r.cpMesCntl, rd(c, c.r.cpMesCntl) | kMesPipe0Reset | kMesPipe1Reset);
	const MesStart *pipes[2] = {&sched, &kiq};
	for (uint32_t p = 0; p < 2; p++) {
		grbmSelect(c, 3, p, 0, 0);
		wr(c, c.r.mesPc, pipes[p]->pc);
		wr(c, c.r.mesPcHi, pipes[p]->pcHi);
	}
	grbmSelect(c, 0, 0, 0, 0);
	wr(c, c.r.cpMesCntl, kMesPipe0Active | kMesPipe1Active);
	c.io.udelay(c.io.ctx, 500);
}

void mesDisable(Ctx &c)
{
	uint32_t d = rd(c, c.r.cpMesCntl);
	d &= ~(kMesPipe0Active | kMesPipe1Active);
	d |= kMesInvalidateIcache | kMesPipe0Reset | kMesPipe1Reset | kMesHalt;
	wr(c, c.r.cpMesCntl, d);
}

void mesVersions(Ctx &c, uint32_t *sched, uint32_t *kiq)
{
	grbmSelect(c, 3, 0, 0, 0);
	const uint32_t s = rd(c, c.r.mesGp3Lo);
	grbmSelect(c, 3, 1, 0, 0);
	const uint32_t k = rd(c, c.r.mesGp3Lo);
	grbmSelect(c, 0, 0, 0, 0);
	if (sched) *sched = s;
	if (kiq) *kiq = k;
}

void kiqSetting(Ctx &c, uint32_t me, uint32_t pipe, uint32_t queue)
{
	uint32_t t = rd(c, c.r.rlcCpSchedulers) & 0xffffff00u;
	t |= (me << 5) | (pipe << 3) | queue;
	wr(c, c.r.rlcCpSchedulers, t | 0x80u);
}

void kiqClear(Ctx &c)
{
	wr(c, c.r.rlcCpSchedulers, rd(c, c.r.rlcCpSchedulers) & ~0xffu);
}

// ---- MQDs ----
namespace {
constexpr uint32_t kEopControlDefault = 0x00000006u, kEopSizeMask = 0x3Fu;
constexpr uint32_t kMqdControlDefault = 0x00000100u;            // VMID 0, PRIV_STATE 1
constexpr uint32_t kPqControlDefault = 0x00308509u;
constexpr uint32_t kPqQueueSizeMask = 0x3Fu, kPqRptrBlockMask = 0x3F00u, kPqNoUpdateRptr = 0x08000000u,
                   kPqUnord = 0x10000000u, kPqTunnel = 0x20000000u, kPqPriv = 0x40000000u, kPqKmd = 0x80000000u;
constexpr uint32_t kDbOffsetMask = 0x0FFFFFFCu, kDbEn = 0x40000000u;
constexpr uint32_t kPersistentDefault = 0x0be05501u, kPreloadMask = 0x0003FF00u;
constexpr uint32_t kIbControlDefault = 0x00300000u, kMinIbAvailMask = 0x00300000u;
constexpr uint32_t kGfxQuantumDefault = 0x00000a01u;
constexpr uint32_t kGfxHqdCntlDefault = 0x00a00000u, kGfxBufszMask = 0x3Fu, kGfxBlkszMask = 0x3F00u,
                   kGfxKmdQueue = 0x20000000u;
constexpr uint32_t kPageDw = 4096 / 4;

void commonComputeHeader(uint32_t *m, const MqdParams &p)
{
	using namespace cmqd;
	for (uint32_t i = 0; i < kMqdDwords; i++) m[i] = 0;
	m[kHeader] = 0xC0310800u;
	m[kPipelinestat] = 1;
	m[kSe0] = m[kSe1] = m[kSe2] = m[kSe3] = 0xffffffffu;
	m[kMiscReserved] = 7;
	const uint64_t eop = p.eopMc >> 8;
	m[kEopBaseLo] = lo32(eop);
	m[kEopBaseHi] = hi32(eop);
	m[kEopControl] = (kEopControlDefault & ~kEopSizeMask) | ((orderBase2(2048 / 4) - 1) & kEopSizeMask);
	m[kMqdBaseLo] = lo32(p.mqdMc) & 0xfffffffcu;
	m[kMqdBaseHi] = hi32(p.mqdMc);
	m[kMqdControl] = kMqdControlDefault;
	const uint64_t pq = p.ringMc >> 8;
	m[kPqBaseLo] = lo32(pq);
	m[kPqBaseHi] = hi32(pq);
	m[kRptrReportLo] = lo32(p.rptrMc) & 0xfffffffcu;
	m[kRptrReportHi] = hi32(p.rptrMc) & 0xffffu;
	m[kPqDoorbell] = ((p.doorbellIndex << 2) & kDbOffsetMask) | kDbEn;
	m[kVmid] = 0;
	m[kPersistent] = (kPersistentDefault & ~kPreloadMask) | (0x55u << 8);
}
}  // namespace

void buildMesMqd(uint32_t *m, const MqdParams &p)
{
	using namespace cmqd;
	commonComputeHeader(m, p);
	m[kWptrPollLo] = lo32(p.wptrMc) & 0xfffffff8u;
	m[kWptrPollHi] = hi32(p.wptrMc) & 0xffffu;
	uint32_t t = kPqControlDefault;
	t = (t & ~kPqQueueSizeMask) | ((orderBase2(p.ringSizeBytes / 4) - 1) & kPqQueueSizeMask);
	// mes_v11_0_mqd_init passes ((order_base_2(PAGE/4) - 1) << 8) to REG_SET_FIELD, which shifts it again by the
	// field shift (8): (9 << 16) & 0x3F00 == 0 -> RPTR_BLOCK_SIZE ends up 0. Reproduced as upstream does it.
	t = (t & ~kPqRptrBlockMask) | ((((orderBase2(kPageDw) - 1) << 8) << 8) & kPqRptrBlockMask);
	t |= kPqUnord | kPqPriv | kPqKmd | kPqNoUpdateRptr;
	t &= ~kPqTunnel;
	m[kPqControl] = t;
	m[kActive] = 1;
	m[kIbControl] = kIbControlDefault;
	m[kIqTimer] = 0;
	m[kQuantum] = 0;
}

void buildComputeMqd(uint32_t *m, const MqdParams &p)
{
	using namespace cmqd;
	commonComputeHeader(m, p);
	m[kWptrPollLo] = lo32(p.wptrMc) & 0xfffffffcu;
	m[kWptrPollHi] = hi32(p.wptrMc) & 0xffffu;
	uint32_t t = kPqControlDefault;
	t = (t & ~kPqQueueSizeMask) | ((orderBase2(p.ringSizeBytes / 4) - 1) & kPqQueueSizeMask);
	t = (t & ~kPqRptrBlockMask) | (((orderBase2(kPageDw) - 1) << 8) & kPqRptrBlockMask);
	t |= kPqUnord | kPqPriv | kPqKmd;
	t &= ~kPqTunnel;
	m[kPqControl] = t;
	m[kIbControl] = (kIbControlDefault & ~kMinIbAvailMask) | (3u << 20);
	m[kPipePrio] = 0;
	m[kQueuePrio] = 0;
	m[kQuantum] = 0x1u | 0x10u | (1u << 8);   // QUANTUM_EN, QUANTUM_SCALE 1, QUANTUM_DURATION 1
	m[kActive] = 0;
}

void buildGfxMqd(uint32_t *m, const MqdParams &p)
{
	using namespace gmqd;
	for (uint32_t i = 0; i < kMqdDwords; i++) m[i] = 0;
	m[kWptr] = 0;
	m[kWptrHi] = 0;
	m[kMqdBase] = lo32(p.mqdMc) & 0xfffffffcu;
	m[kMqdBaseHi] = hi32(p.mqdMc);
	m[kMqdControl] = kMqdControlDefault;   // VMID 0, PRIV_STATE 1, CACHE_POLICY 0
	m[kVmid] = 0;
	m[kQueuePrio] = 0;
	m[kQuantum] = kGfxQuantumDefault | 1u;
	const uint64_t b = p.ringMc >> 8;
	m[kBase] = lo32(b);
	m[kBaseHi] = hi32(b);
	m[kRptrAddr] = lo32(p.rptrMc) & 0xfffffffcu;
	m[kRptrAddrHi] = hi32(p.rptrMc) & 0xffffu;
	m[kWptrPollLo] = lo32(p.wptrMc) & 0xfffffffcu;
	m[kWptrPollHi] = hi32(p.wptrMc) & 0xffffu;
	const uint32_t bufsz = orderBase2(p.ringSizeBytes / 4) - 1;
	uint32_t t = kGfxHqdCntlDefault;
	t = (t & ~kGfxBufszMask) | (bufsz & kGfxBufszMask);
	t = (t & ~kGfxBlkszMask) | (((bufsz - 2) << 8) & kGfxBlkszMask);
	t |= kGfxKmdQueue;
	m[kCntl] = t;
	m[kDoorbell] = ((p.doorbellIndex << 2) & kDbOffsetMask) | kDbEn;
	m[kRptr] = 0;
	m[kActive] = 1;
}

void queueInitRegister(Ctx &c, uint32_t me, uint32_t pipe, const uint32_t *mqd)
{
	using namespace cmqd;
	grbmSelect(c, me, pipe, 0, 0);
	wr(c, c.r.hqdVmid, rd(c, c.r.hqdVmid) & ~0xFu);
	wr(c, c.r.hqdPqDoorbellControl, rd(c, c.r.hqdPqDoorbellControl) & ~kDbEn);
	wr(c, c.r.mqdBaseAddr, mqd[kMqdBaseLo]);
	wr(c, c.r.mqdBaseAddrHi, mqd[kMqdBaseHi]);
	wr(c, c.r.mqdControl, 0);   // upstream writes 0 (not the RMW value it computed)
	wr(c, c.r.hqdPqBase, mqd[kPqBaseLo]);
	wr(c, c.r.hqdPqBaseHi, mqd[kPqBaseHi]);
	wr(c, c.r.hqdPqRptrReportAddr, mqd[kRptrReportLo]);
	wr(c, c.r.hqdPqRptrReportAddrHi, mqd[kRptrReportHi]);
	wr(c, c.r.hqdPqControl, mqd[kPqControl]);
	wr(c, c.r.hqdPqWptrPollAddr, mqd[kWptrPollLo]);
	wr(c, c.r.hqdPqWptrPollAddrHi, mqd[kWptrPollHi]);
	wr(c, c.r.hqdPqDoorbellControl, mqd[kPqDoorbell]);
	wr(c, c.r.hqdPersistentState, mqd[kPersistent]);
	wr(c, c.r.hqdActive, mqd[kActive]);
	grbmSelect(c, 0, 0, 0, 0);
}

// ---- ring ----
namespace {
bool ringWrite(const Ring &r, const Mem &m, uint64_t atDw, const uint32_t *src, uint32_t n)
{
	const uint32_t ringDw = r.sizeBytes / 4;
	while (n) {
		const uint32_t pos = (uint32_t)(atDw % ringDw);
		const uint32_t chunk = n < ringDw - pos ? n : ringDw - pos;
		if (!m.write(m.ctx, r.ringOff + (uint64_t)pos * 4, src, chunk * 4))
			return false;
		src += chunk;
		atDw += chunk;
		n -= chunk;
	}
	return true;
}
}  // namespace

int commit(Ring &r, const Mem &m, const uint32_t *dw, uint32_t n)
{
	if (!dw || !n || n > kMaxSubmitDw || !m.write || !m.doorbell || !r.sizeBytes || (r.sizeBytes & (r.sizeBytes - 1)))
		return kErrTooLong;
	uint32_t pad = (r.alignMask + 1 - (uint32_t)((r.wptr + n) & r.alignMask)) & r.alignMask;
	if (n + pad > r.sizeBytes / 4 / 2)
		return kErrRingFull;
	if (!ringWrite(r, m, r.wptr, dw, n))
		return kErrMem;
	uint64_t w = r.wptr + n;
	// pad: gfx11 insert_nop = PACKET3(NOP, count - 2) + (count - 1) * ring nop; MES: zeros
	uint32_t buf[64];
	bool first = true;
	while (pad) {
		const uint32_t chunk = pad < 64 ? pad : 64;
		for (uint32_t i = 0; i < chunk; i++) buf[i] = r.mesPad ? 0u : kRingNop;
		if (first && !r.mesPad && pad > 1) {
			const uint32_t extra = pad - 2 < 0x3ffe ? pad - 2 : 0x3ffe;
			buf[0] = pkt3(kOpNop, extra);
		}
		first = false;
		if (!ringWrite(r, m, w, buf, chunk))
			return kErrMem;
		w += chunk;
		pad -= chunk;
	}
	r.wptr = w;
	const uint64_t shadow = r.wptr;
	if (m.flush)
		m.flush(m.ctx);
	if (!m.write(m.ctx, r.wbOff + cplayout::kWbWptr, &shadow, 8))
		return kErrMem;
	r.commits++;
	if (!m.doorbell(m.ctx, r.doorbellByte, r.wptr))
		return kErrDoorbell;
	r.doorbells++;
	return kOk;
}

bool readRptr(const Ring &r, const Mem &m, uint32_t *rptr)
{
	return m.read && rptr && m.read(m.ctx, r.wbOff + cplayout::kWbRptr, rptr, 4);
}

int pollVram32(const RegIo &io, const Mem &m, uint64_t off, uint32_t expect, uint32_t timeoutUs, uint32_t *val,
               uint32_t *waitedUs)
{
	uint32_t waited = 0, v = 0;
	bool ok = m.read(m.ctx, off, &v, 4);
	while (ok && v != expect && waited < timeoutUs) {
		if (waited < 1000) {
			io.udelay(io.ctx, 10);
			waited += 10;
		} else {
			io.mdelay(io.ctx, 1);
			waited += 1000;
		}
		ok = m.read(m.ctx, off, &v, 4);
	}
	if (val) *val = v;
	if (waitedUs) *waitedUs = waited;
	if (!ok) return kErrMem;
	return v == expect ? kOk : kErrTimeout;
}

}  // namespace gfx11cp
}  // namespace rdna3
