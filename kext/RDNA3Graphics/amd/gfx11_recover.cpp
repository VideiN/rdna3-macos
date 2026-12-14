// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 029 (W4): per-VMID SQ_CMD soft recovery. See amd/gfx11_recover.hpp.
// After Linux amdgpu amdgpu_ring.c amdgpu_ring_soft_recovery / gfx_v11_0.c gfx_v11_0_ring_soft_recovery /
// gmc_v11_0.c gmc_v11_0_process_interrupt (MIT, Copyright Advanced Micro Devices, Inc.) and Vermilion PhxRecover.h
// (MIT). See THIRD_PARTY_NOTICES.md.
#include "amd/gfx11_recover.hpp"

namespace rdna3 {
namespace recover {

Fault decodeFault(uint32_t st)
{
	Fault f{};
	f.raw = st;
	f.more = (st & 1u) != 0;
	f.walker = (st >> 1) & 7u;
	f.perm = (st >> 4) & 0xFu;
	f.mapping = ((st >> 8) & 1u) != 0;
	f.cid = (st >> 9) & 0x1FFu;
	f.rw = ((st >> 18) & 1u) != 0;
	f.vmid = (st >> 20) & 0xFu;
	return f;
}

const char *resultName(int r)
{
	switch (r) {
	case kRecovered: return "recovered";
	case kFailed: return "failed:fence-did-not-move";
	case kRefusedNoDefault: return "refused:fault-default-page-off";
	case kRefusedNoFault: return "refused:no-fault-latched";
	case kRefusedVmid: return "refused:not-a-user-vmid";
	case kRefusedInactive: return "refused:vmid-not-active";
	case kRefusedArgs: return "refused:arguments";
	default: return "?";
	}
}

const char *triggerName(int t)
{
	switch (t) {
	case kTrigNone: return "none";
	case kTrigFault: return "fault";
	case kTrigStall: return "stall";
	default: return "?";
	}
}

int softRecover(const Env &e, Report *out)
{
	Report r{};
	auto done = [&](int res) {
		r.result = res;
		if (out)
			*out = r;
		return res;
	};
	if (!e.io.valid() || !e.fenceMoved || !e.r.sqCmd || !e.r.cntl || !e.r.status)
		return done(kRefusedArgs);
	r.cntlBefore = e.io.rreg(e.io.ctx, e.r.cntl);
	if ((r.cntlBefore & kCntlEnableDefault) != kCntlEnableDefault || (r.cntlBefore & kCntlCrash))
		return done(kRefusedNoDefault);
	r.fault = decodeFault(e.io.rreg(e.io.ctx, e.r.status));
	const bool fl = latched(r.fault);
	if (e.jobVmid) {
		r.vmid = e.jobVmid;
		r.mismatch = fl && r.fault.vmid != e.jobVmid;
		r.trigger = fl && !r.mismatch ? kTrigFault : kTrigStall;
	} else if (fl) {
		r.vmid = r.fault.vmid;
		r.trigger = kTrigFault;
	} else {
		return done(kRefusedNoFault);
	}
	r.kill = killValue(r.vmid);
	if (!r.kill)
		return done(kRefusedVmid);
	if (!(e.activeMask & (1u << r.vmid)))
		return done(kRefusedInactive);
	bool moved = false;
	for (uint32_t i = 0; i < kKillTries && !moved; i++) {
		e.io.wreg(e.io.ctx, e.r.sqCmd, r.kill);
		r.tries++;
		r.writes++;
		e.io.udelay(e.io.ctx, kKillStepUs);
		moved = e.fenceMoved(e.ctx);
	}
	if (r.trigger != kTrigFault) {   // nothing of the target latched: SQ_CMD only
		r.statusAfter = e.io.rreg(e.io.ctx, e.r.status);
		return done(moved ? kRecovered : kFailed);
	}
	// the clear pulse (gmc_v11_0_process_interrupt): a dummy STATUS read first (Linux does it for the GRBM interface)
	(void)e.io.rreg(e.io.ctx, e.r.status);
	const uint32_t c = r.cntlBefore & ~kCntlClear;
	e.io.wreg(e.io.ctx, e.r.cntl, c | kCntlClear);
	r.writes++;
	r.cntlPulse = e.io.rreg(e.io.ctx, e.r.cntl);
	e.io.wreg(e.io.ctx, e.r.cntl, c);
	r.writes++;
	r.cntlAfter = e.io.rreg(e.io.ctx, e.r.cntl);
	r.statusAfter = e.io.rreg(e.io.ctx, e.r.status);
	return done(moved ? kRecovered : kFailed);
}

}  // namespace recover
}  // namespace rdna3
