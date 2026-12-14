// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 026 answer 5 (Stage R-CG): the idle-power fix found after R1 (GFX 100 % busy, ~290 W at idle).
//   runSdma1Idle()  R-CG1: SDMA1 queue 0 resumed with an empty 4 KiB ring and no work (SDMA0 is resumed by runSdma6
//                   with CTXEMPTY), so the RLC sees both engines idle: RLC_RLCS_SDMA_INT_STAT == 0x3
//                   (Vermilion tools/phxctl/sdma_idle.sh, MIT; Linux sdma_v6_0_gfx_resume). -rdna3-nosdma skips it.
//   runGfxCg()      R-CG2: GFX CGCG / CGLS / MGCG inside RLC safe mode, after CP / MES / user VM init with GC idle
//                   (Vermilion tools/phxctl/gfx_cg.sh, MIT; Linux gfx_v11_0_update_gfx_clock_gating). -rdna3-nocg skips it.
// Published as RDNA3GfxCg. Every register resolves through IpRegTable against the golden GC bases (navi31_regs.hpp
// kSdma1RegDefs / kGfxCgRegDefs, checked against gc_11_0_0_offset.h by test_sdma) and is allow-listed one by one.
#include "RDNA3Graphics.hpp"

#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>

#include "amd/cp_layout.hpp"
#include "amd/gfx11_cg.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/sdma6.hpp"

#define LOG(fmt, ...) IOLog("[RDNA3] " fmt "\n", ##__VA_ARGS__)

using namespace rdna3;

namespace {
bool bootArg(const char *name)
{
	uint32_t v = 0;
	return PE_parse_boot_argn(name, &v, sizeof(v));
}
void cNum(OSDictionary *d, const char *k, uint64_t v, unsigned bits = 32)
{
	if (OSNumber *n = OSNumber::withNumber(v, bits)) {
		d->setObject(k, n);
		n->release();
	}
}
void cBool(OSDictionary *d, const char *k, bool v) { d->setObject(k, v ? kOSBooleanTrue : kOSBooleanFalse); }
void cStr(OSDictionary *d, const char *k, const char *v)
{
	if (OSString *s = OSString::withCString(v ? v : "")) {
		d->setObject(k, s);
		s->release();
	}
}
void cSnap(OSDictionary *d, const char *pfx, const gfx11cg::Snapshot &s)
{
	char k[64];
	const struct {
		const char *n;
		uint32_t v;
	} f[] = {{"mgcg_override", s.mgcgOverride}, {"cgcg_cgls_ctrl", s.cgcgCglsCtrl},
	         {"cp_rb_wptr_poll_cntl", s.cpRbWptrPollCntl}, {"cp_int_cntl_ring0", s.cpIntCntlRing0},
	         {"cp_int_cntl", s.cpIntCntl}, {"sdma0_rlc_cgcg_ctrl", s.sdma0Cgcg}, {"sdma1_rlc_cgcg_ctrl", s.sdma1Cgcg},
	         {"rlc_sdma_int_stat", s.rlcSdmaIntStat}, {"rlc_safe_mode", s.safeMode}};
	for (const auto &e : f) {
		snprintf(k, sizeof(k), "%s_%s", pfx, e.n);
		cNum(d, k, e.v);
	}
}
}  // namespace

bool RDNA3Graphics::resolveGcTable(const regs::RegDef *defs, unsigned n, uint32_t *out)
{
	if (!regsOk_ || !regs_)
		return false;
	bool ok = true;
	for (unsigned i = 0; i < n; i++) {
		uint32_t dw = 0;
		if (!regs_->regOffset(defs[i].hwId, 0, defs[i].seg, defs[i].local, &dw) || dw != defs[i].expectDword) {
			LOG("offset check FAILED: %s hw_id %u seg %u local 0x%x -> 0x%x (expected 0x%x)", defs[i].name,
			    defs[i].hwId, defs[i].seg, defs[i].local, dw, defs[i].expectDword);
			ok = false;
			continue;
		}
		out[i] = dw;
	}
	return ok;
}

uint32_t RDNA3Graphics::rlcSdmaIntStat()
{
	return mmio_ && cgRegsOk_ ? rreg32(cgRegs_.rlcSdmaIntStat) : 0xFFFFFFFFu;
}

void RDNA3Graphics::runSdma1Idle()
{
	const char *err = "ok";
	sdma6::ResumeResult rr{};
	uint32_t intBefore = 0xFFFFFFFFu, intAfter = 0xFFFFFFFFu, waitedMs = 0;
	const uint32_t refusedBefore = refusedWrites_;

	static_assert(sizeof(gfx11cg::Regs) == regs::kGfxCgRegCount * sizeof(uint32_t), "gfx11cg::Regs layout");
	static_assert(sizeof(sdma6::Regs) == regs::kSdma1RegCount * sizeof(uint32_t), "sdma6::Regs layout (SDMA1)");
	static_assert(cplayout::inArena(regs::kSdma1RegionVramOffset, regs::kSdma1RegionEnd - regs::kSdma1RegionVramOffset),
	              "SDMA1 pages inside the CP arena");
	static_assert(regs::kSdma1RegionVramOffset >= cplayout::kSysDefaultPage + cplayout::kPage &&
	                  regs::kSdma1RegionEnd <= cplayout::kDmubLo,
	              "SDMA1 pages between the system default page and the DMUB windows");
	cgRegsOk_ = resolveGcTable(regs::kGfxCgRegDefs, regs::kGfxCgRegCount, &cgRegs_.safeMode);
	if (cgRegsOk_)
		intBefore = rlcSdmaIntStat();

	if (bootArg("-rdna3-nosdma")) {
		err = "skipped (boot-arg -rdna3-nosdma)";
		goto publish;
	}
	if (!cgRegsOk_ || !fbBase_ || !mmio_) {
		err = "skipped: GC CG registers / fb_base";
		goto publish;
	}
	if (!rlcBootloadDone_) {
		err = "skipped: RLC bootload not complete";
		goto publish;
	}
	if (!sdmaQ_.running) {
		err = "skipped: SDMA0 not running (runSdma6)";
		goto publish;
	}
	if (!resolveGcTable(regs::kSdma1RegDefs, regs::kSdma1RegCount, &sdma1Q_.r.rbCntl)) {
		err = "SDMA1 offset check failed";
		goto publish;
	}
	for (unsigned i = 0; i < regs::kSdma1RegCount; i++)
		if (i != regs::kSdma0ReadOnlyIdx)
			allowWrite(regs::kSdma1RegDefs[i].expectDword);
	sdma1Q_.io = makeIo();
	sdma1Q_.l.fbBase = fbBase_;
	sdma1Q_.l.ringOff = regs::kSdma1RingVramOffset;
	sdma1Q_.l.ringSize = regs::kSdma1RingSize;
	sdma1Q_.l.rptrWbOff = regs::kSdma1RptrWbVramOffset;
	sdma1Q_.l.wptrShadowOff = regs::kSdma1WptrShadowVramOffset;
	sdma1Q_.l.winLo = regs::kSdma1RegionVramOffset;
	sdma1Q_.l.winHi = regs::kSdma1RegionEnd;
	sdma1Q_.l.tmrLo = regs::kTmrVramOffset;
	sdma1Q_.l.tmrHi = regs::kTmrVramOffset + regs::kTmrMax;
	sdma1Q_.m = sdma6::Mem{this, ioCpVramWrite, ioVramRead, ioCpVramZero};   // arena: CP CPU-write window
	sdma1Q_.ctxEmpty = true;
	sdma1Q_.noTrap = true;
	sdma6::resume(sdma1Q_, &rr);
	LOG("sdma1: resume %s (%u writes) F32_CNTL 0x%08x -> 0x%08x RB_CNTL 0x%08x -> 0x%08x CNTL 0x%08x STATUS 0x%08x",
	    sdma6::statusName(rr.status), rr.writes, rr.f32Before, rr.f32After, rr.rbCntlBefore, rr.rbCntlAfter,
	    rr.cntlAfter, rr.statusAfter);
	if (rr.status != sdma6::kOk) {
		err = "SDMA1 queue resume failed";
		sdma6::stop(sdma1Q_);
		goto publish;
	}
	// sdma_idle.sh waits 1 s; poll up to 100 ms for both engines idle
	for (waitedMs = 0; waitedMs < 100; waitedMs++) {
		intAfter = rlcSdmaIntStat();
		if (intAfter == regs::kRlcSdmaIdleBoth)
			break;
		IOSleep(1);
	}
	sdmaIdleBoth_ = intAfter == regs::kRlcSdmaIdleBoth;
	if (!sdmaIdleBoth_)
		err = "RLC_RLCS_SDMA_INT_STAT != 0x3 after SDMA1 resume";

publish:
	LOG("sdma1 done: %s; RLC_RLCS_SDMA_INT_STAT 0x%08x -> 0x%08x (%u ms), SDMA0 CNTL 0x%08x SDMA1 CNTL 0x%08x", err,
	    intBefore, intAfter, waitedMs, sdmaQ_.running ? rreg32(sdmaQ_.r.cntl) : 0,
	    sdma1Q_.running ? rreg32(sdma1Q_.r.cntl) : 0);
	if (OSDictionary *d = OSDictionary::withCapacity(16)) {
		cStr(d, "sdma1_status", err);
		cBool(d, "sdma1_running", sdma1Q_.running);
		cBool(d, "sdma_idle_at_resume", sdmaIdleBoth_);   // task 027: the 100 ms early read; the verdict is runGfxCg's
		cNum(d, "rlc_sdma_int_stat_before", intBefore);
		cNum(d, "rlc_sdma_int_stat_after", intAfter);
		cNum(d, "rlc_sdma_int_stat_wait_ms", waitedMs);
		cNum(d, "sdma1_f32_before", rr.f32Before);
		cNum(d, "sdma1_f32_after", rr.f32After);
		cNum(d, "sdma1_rb_cntl_after", rr.rbCntlAfter);
		cNum(d, "sdma1_cntl_after", rr.cntlAfter);
		cNum(d, "sdma1_status_after", rr.statusAfter);
		cNum(d, "sdma1_writes", rr.writes);
		cNum(d, "sdma1_ring_vram", regs::kSdma1RingVramOffset, 64);
		cNum(d, "sdma0_cntl", sdmaQ_.running ? rreg32(sdmaQ_.r.cntl) : 0);
		cNum(d, "refused_writes", refusedWrites_ - refusedBefore);
		cgDict_ = d;   // runGfxCg adds to it and publishes
	}
}

void RDNA3Graphics::runGfxCg()
{
	const char *err = "ok";
	gfx11cg::Result r{};
	const uint32_t refusedBefore = refusedWrites_;
	if (bootArg("-rdna3-nocg")) {
		err = "skipped (boot-arg -rdna3-nocg)";
	} else if (!cgRegsOk_ || !mmio_) {
		err = "skipped: GC CG registers";
	} else if (!rlcBootloadDone_) {
		err = "skipped: RLC bootload not complete";
	} else {
		for (unsigned i = 0; i < regs::kGfxCgRegCount; i++)
			if (i != regs::kGfxCgReadOnlyIdx)
				allowWrite(regs::kGfxCgRegDefs[i].expectDword);
		const RegIo io = makeIo();
		gfx11cg::enable(io, cgRegs_, &r);
		cgOn_ = r.status == gfx11cg::kOk;
		if (!cgOn_)
			err = gfx11cg::statusName(r.status);
	}
	LOG("gfxcg: %s (%u writes, safe mode %u polls) MGCG_OVERRIDE 0x%08x -> 0x%08x CGCG_CGLS 0x%08x -> 0x%08x "
	    "CP_INT_CNTL 0x%08x -> 0x%08x RING0 0x%08x -> 0x%08x SDMA_CGCG 0x%08x/0x%08x RLC_SDMA_INT_STAT 0x%08x",
	    err, r.writes, r.safeModePolls, r.before.mgcgOverride, r.after.mgcgOverride, r.before.cgcgCglsCtrl,
	    r.after.cgcgCglsCtrl, r.before.cpIntCntl, r.after.cpIntCntl, r.before.cpIntCntlRing0, r.after.cpIntCntlRing0,
	    r.after.sdma0Cgcg, r.after.sdma1Cgcg, r.after.rlcSdmaIntStat);
	OSDictionary *d = cgDict_ ? cgDict_ : OSDictionary::withCapacity(24);
	cgDict_ = nullptr;
	if (!d)
		return;
	// task 027 (026_report note 1): the SDMA idle verdict taken here, after CP / MES / user VM init and CG, where every
	// 026 boot read 0x3 (the 100 ms read right after the SDMA1 resume is kept as sdma_idle_at_resume)
	const uint32_t intCg = rlcSdmaIntStat();
	sdmaIdleBoth_ = intCg == regs::kRlcSdmaIdleBoth;
	LOG("gfxcg: RLC_RLCS_SDMA_INT_STAT 0x%08x -> sdma_idle_both %d", intCg, sdmaIdleBoth_);
	cBool(d, "sdma_idle_both", sdmaIdleBoth_);
	cNum(d, "rlc_sdma_int_stat_at_cg", intCg);
	cStr(d, "cg_status", err);
	cBool(d, "cg_enabled", cgOn_);
	cNum(d, "cg_writes", r.writes);
	cNum(d, "cg_safe_mode_polls", r.safeModePolls);
	cSnap(d, "before", r.before);
	cSnap(d, "after", r.after);
	cNum(d, "cg_refused_writes", refusedWrites_ - refusedBefore);
	setProperty("RDNA3GfxCg", d);
	d->release();
}

void RDNA3Graphics::gfxCgStop()
{
	if (cgOn_ && mmio_ && cgRegsOk_) {
		gfx11cg::Result r{};
		gfx11cg::disable(makeIo(), cgRegs_, &r);
		LOG("stop: GFX clock gating off -> %s (%u writes)", gfx11cg::statusName(r.status), r.writes);
		cgOn_ = false;
	}
	if (sdma1Q_.running && mmio_) {
		const uint32_t w = sdma6::stop(sdma1Q_);
		LOG("stop: SDMA1 halted (%u writes) F32_CNTL 0x%08x", w, rreg32(sdma1Q_.r.f32Cntl));
	}
}
