// SPDX-License-Identifier: MIT
// RDNA3Graphics — GFX 11.0.0 clock gating (task 026 answer 5, R-CG2). See gfx11_cg.hpp for the references.
#include "gfx11_cg.hpp"

namespace rdna3 {
namespace gfx11cg {

namespace {

struct Ctx {
	const RegIo &io;
	uint32_t writes = 0;
	uint32_t rd(uint32_t dw) const { return io.rreg(io.ctx, dw); }
	void wr(uint32_t dw, uint32_t v)
	{
		io.wreg(io.ctx, dw, v);
		writes++;
	}
};

bool argsOk(const RegIo &io, const Regs &r)
{
	return io.valid() && r.safeMode && r.mgcgOverride && r.cgcgCglsCtrl && r.cpRbWptrPollCntl && r.cpIntCntlRing0 &&
	       r.cpIntCntl && r.sdma0Cgcg && r.sdma1Cgcg && r.rlcSdmaIntStat;
}

// gfx_v11_0_set_safe_mode(): RLC_SAFE_MODE = CMD | MESSAGE(1); wait until the RLC clears CMD
bool enterSafeMode(Ctx &x, const Regs &r, uint32_t *polls)
{
	x.wr(r.safeMode, kSafeModeEnter);
	for (uint32_t i = 0; i < kSafeModePollUs; i++) {
		if (!(x.rd(r.safeMode) & kSafeModeCmd)) {
			*polls = i;
			return true;
		}
		x.io.udelay(x.io.ctx, 1);
	}
	*polls = kSafeModePollUs;
	return false;
}

// gfx_v11_0_unset_safe_mode(): RLC_SAFE_MODE = CMD (MESSAGE 0); upstream does not wait
void exitSafeMode(Ctx &x, const Regs &r) { x.wr(r.safeMode, kSafeModeExit); }

int run(const RegIo &io, const Regs &r, Result *res, bool on)
{
	if (!res)
		return kErrArgs;
	*res = Result{};
	if (!argsOk(io, r))
		return res->status = kErrArgs;
	snapshot(io, r, &res->before);
	Ctx x{io};
	if (!enterSafeMode(x, r, &res->safeModePolls)) {
		exitSafeMode(x, r);
		res->writes = x.writes;
		snapshot(io, r, &res->after);
		return res->status = kErrSafeMode;
	}
	if (on) {
		x.wr(r.mgcgOverride, kMgcgOverrideCgcg);
		x.wr(r.cgcgCglsCtrl, kCgcgCglsOn);
		x.wr(r.cpRbWptrPollCntl, kCpRbWptrPollOn);
		x.wr(r.cpIntCntl, x.rd(r.cpIntCntl) | kCpIntIdleMask);
		x.wr(r.sdma0Cgcg, kSdmaCgcgOn);
		x.wr(r.sdma1Cgcg, kSdmaCgcgOn);
		x.wr(r.mgcgOverride, kMgcgOverrideOn);
		x.wr(r.cpIntCntlRing0, x.rd(r.cpIntCntlRing0) | kCpIntIdleMask);
	} else {
		x.wr(r.mgcgOverride, kMgcgOverrideOff);
		x.wr(r.cgcgCglsCtrl, kCgcgCglsOff);
		x.wr(r.cpRbWptrPollCntl, kCpRbWptrPollOff);
		x.wr(r.cpIntCntl, x.rd(r.cpIntCntl) & ~kCpIntIdleMask);
		x.wr(r.cpIntCntlRing0, x.rd(r.cpIntCntlRing0) & ~kCpIntIdleMask);
		x.wr(r.sdma0Cgcg, kSdmaCgcgOff);
		x.wr(r.sdma1Cgcg, kSdmaCgcgOff);
	}
	exitSafeMode(x, r);
	res->writes = x.writes;
	snapshot(io, r, &res->after);
	const Snapshot &a = res->after;
	bool ok;
	if (on)
		ok = a.mgcgOverride == kMgcgOverrideOn && a.cgcgCglsCtrl == kCgcgCglsOn && a.cpRbWptrPollCntl == kCpRbWptrPollOn &&
		     (a.cpIntCntl & kCpIntIdleMask) == kCpIntIdleMask && (a.cpIntCntlRing0 & kCpIntIdleMask) == kCpIntIdleMask &&
		     a.sdma0Cgcg == kSdmaCgcgOn && a.sdma1Cgcg == kSdmaCgcgOn;
	else
		ok = a.mgcgOverride == kMgcgOverrideOff && a.cgcgCglsCtrl == kCgcgCglsOff &&
		     a.cpRbWptrPollCntl == kCpRbWptrPollOff && !(a.cpIntCntl & kCpIntIdleMask) &&
		     !(a.cpIntCntlRing0 & kCpIntIdleMask) && a.sdma0Cgcg == kSdmaCgcgOff && a.sdma1Cgcg == kSdmaCgcgOff;
	return res->status = ok ? kOk : kErrReadback;
}

}  // namespace

void snapshot(const RegIo &io, const Regs &r, Snapshot *s)
{
	*s = Snapshot{};
	if (!argsOk(io, r))
		return;
	s->mgcgOverride = io.rreg(io.ctx, r.mgcgOverride);
	s->cgcgCglsCtrl = io.rreg(io.ctx, r.cgcgCglsCtrl);
	s->cpRbWptrPollCntl = io.rreg(io.ctx, r.cpRbWptrPollCntl);
	s->cpIntCntlRing0 = io.rreg(io.ctx, r.cpIntCntlRing0);
	s->cpIntCntl = io.rreg(io.ctx, r.cpIntCntl);
	s->sdma0Cgcg = io.rreg(io.ctx, r.sdma0Cgcg);
	s->sdma1Cgcg = io.rreg(io.ctx, r.sdma1Cgcg);
	s->rlcSdmaIntStat = io.rreg(io.ctx, r.rlcSdmaIntStat);
	s->safeMode = io.rreg(io.ctx, r.safeMode);
}

int enable(const RegIo &io, const Regs &r, Result *res) { return run(io, r, res, true); }
int disable(const RegIo &io, const Regs &r, Result *res) { return run(io, r, res, false); }

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrArgs: return "args";
	case kErrSafeMode: return "rlc-safe-mode-timeout";
	case kErrReadback: return "readback-mismatch";
	default: return "unknown";
	}
}

}  // namespace gfx11cg
}  // namespace rdna3
