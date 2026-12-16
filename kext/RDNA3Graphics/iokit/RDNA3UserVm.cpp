// SPDX-License-Identifier: MIT
// RDNA3Graphics — Phase 2.6 (task 018, Director answer 018): GFXHUB user VM on VMIDs 1..7, VRAM page-table / BO
// pools, queue hand-off of KCQ0 / KGQ0 and the submission path used by IOAccelRDNA3NativeClient.
//
// Adapted from Vermilion src/vermilion-boot/phx_vm.cpp and phx_queue.cpp (MIT, Copyright (c) 2026 Vermilion
// contributors; THIRD_PARTY_NOTICES.md): context allocation with 64 KiB page-table chunks, LRU lending of hardware
// VMIDs (vmBind), the engine-17 MMIO TLB flush with ACK poll after an HDP flush, the bounded wait before a context's
// tables are cleared (vmidFree), the per-queue 64-entry fence history for ring space and retirement (gpuSubmit,
// gpuRetiredMask). Changes: every register through IpRegTable (resolveExact, golden dword checked), VMIDs 1..7 instead
// of 8..15, GCVM_CONTEXTn_CNTL RMW 0x007FFE07 instead of 0x01fffe07, no VMID 0 bit in the invalidation request, no
// MMHUB mirror, PTE MTYPE_NC, ACQUIRE_MEM before the IBs, the 017 ring commit (WC write + HDP flush +
// checked doorbell; read-back only with -rdna3-ringverify, task 039), the VRAM pools of amd/gpuvm.hpp and a visible-VRAM BO allocator.
// Upstream (torvalds/linux 368c8aaaef5e): gfxhub_v3_0.c, gmc_v11_0.c, gfx_v11_0.c (see amd/gpuvm.hpp).
#include "RDNA3Graphics.hpp"

#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "RDNA3UserClient.hpp"
#include "amd/cp_layout.hpp"
#include "amd/gfx11_recover.hpp"
#include "amd/n48n_abi.h"
#include "amd/navi31_regs.hpp"

#define LOG(fmt, ...) IOLog("[RDNA3] " fmt "\n", ##__VA_ARGS__)

using namespace rdna3;

static_assert(cplayout::kPtPoolLo == gpuvm::kPtPoolLo && cplayout::kPtPoolHi == gpuvm::kPtPoolHi &&
              cplayout::kBoPoolLo == gpuvm::kBoPoolLo && cplayout::kBoPoolHi == gpuvm::kBoPoolHi,
              "cp_layout / gpuvm pool windows agree");
static_assert(gpuvm::kPtChunkBytes == vmt::kChunkBytes, "page-table chunk size");
static_assert(regs::kVmWritableCount == 2, "ENG17_REQ + SH_MEM_BASES");

namespace {
constexpr uint32_t kClientFenceOff = 0x30;   // wb page: client fence (u64), after the 017 slots (+0x20 boot tests)
static_assert(kClientFenceOff % 8 == 0 && kClientFenceOff + 8 <= cplayout::kWbApiStatus, "client fence slot");
constexpr uint32_t kTlbAckUs = 100000;       // answer 018 item 2: 100 ms ACK poll
constexpr uint32_t kRingAlign = 256;         // gfx11 rings: align_mask 0xff
constexpr int kReclaimMode = 1, kReclaimKeep = 4;

uint64_t nowNs()
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}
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
void dHex(OSDictionary *d, const char *k, uint32_t v) { dNum(d, k, v, 32); }
void dBool(OSDictionary *d, const char *k, bool v) { d->setObject(k, v ? kOSBooleanTrue : kOSBooleanFalse); }
void dStr(OSDictionary *d, const char *k, const char *v)
{
	if (OSString *s = OSString::withCString(v)) {
		d->setObject(k, s);
		s->release();
	}
}
void dArr(OSDictionary *d, const char *k, const uint32_t *v, unsigned n)
{
	OSArray *a = OSArray::withCapacity(n);
	if (!a) return;
	for (unsigned i = 0; i < n; i++)
		if (OSNumber *x = OSNumber::withNumber(v[i], 32)) {
			a->setObject(x);
			x->release();
		}
	d->setObject(k, a);
	a->release();
}
bool resolve(const IpRegTable &t, uint16_t hw, uint8_t seg, uint32_t local, uint32_t expect, uint32_t *out)
{
	uint32_t dw = 0;
	if (!t.regOffset(hw, 0, seg, local, &dw) || dw != expect) {
		LOG("uvm: offset check FAILED: hw_id %u seg %u local 0x%x -> 0x%x (expected 0x%x)", hw, seg, local, dw, expect);
		return false;
	}
	*out = dw;
	return true;
}
inline void storeFence() { __asm__ volatile("sfence" ::: "memory"); }

// What amd/vm_tables.hpp needs from the kext (built per call, gpuLock_ held).
struct VmEnv {
	RDNA3Graphics *k;
	vmt::Shadow *sh;
	uint64_t poolPhys;
	uint8_t *poolCpu;
	uint32_t *ev;
	uint64_t seq, ret;
	uint64_t (*tp)(RDNA3Graphics *, vmt::Ctx &, uint32_t);
	uint64_t tablePhys(vmt::Ctx &c, uint32_t i) { return tp(k, c, i); }
	void flush(const volatile void *) const { storeFence(); }   // tables go through the BAR0 WC aperture
	void event(vmt::Ev e) const { ev[e]++; }
	int mode() const { return kReclaimMode; }
	uint32_t keep() const { return kReclaimKeep; }
	uint64_t emitted() const { return seq; }
	uint64_t retired() const { return ret; }
};
}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// boot: registers, allowlist, invalidation ranges, SH_MEM per VMID, pools, queue hand-off
// ---------------------------------------------------------------------------------------------------------------

const char *RDNA3Graphics::uvmInit(OSDictionary *d)
{
	using namespace gpuvm;
	gfx11cp::Ctx &c = cp_;
	// ---- registers (IpRegTable, expected dword = local + golden GC base) ----
	bool ok = true;
	static_assert(regs::kVmRegCount <= sizeof(uvmDw_) / sizeof(uvmDw_[0]), "uvmDw_");
	for (unsigned i = 0; i < regs::kVmRegCount; i++) {
		const regs::RegDef &r = regs::kVmRegDefs[i];
		ok &= resolve(*regs_, r.hwId, r.seg, r.local, r.expectDword, &uvmDw_[i]);
	}
	for (uint32_t v = kFirstVmid; v < kFirstVmid + kNumVmids; v++) {
		const VmidRegs l = vmidLocals(v);
		const uint32_t *li = &l.cntl;
		uint32_t *o = &vmidRegs_[v].cntl;
		for (unsigned j = 0; j < kVmidRegCount; j++)
			ok &= resolve(*regs_, hwid::kGc, 0, li[j], li[j] + kGoldenGcBase0, &o[j]);
	}
	uint32_t engDw[kInvEngines][2] = {};
	for (uint32_t e = 0; e < kInvEngines; e++)
		for (uint32_t h = 0; h < 2; h++)
			ok &= resolve(*regs_, hwid::kGc, 0, engRangeLocal(e, h), engRangeLocal(e, h) + kGoldenGcBase0, &engDw[e][h]);
	gfxhub3::Regs hr{};
	{
		uint32_t *f = &hr.fbLocationBase;
		for (unsigned i = 0; i < regs::kGfxhubRegCount; i++) {
			const regs::RegDef &r = regs::kGfxhubRegDefs[i];
			ok &= resolve(*regs_, r.hwId, r.seg, r.local, r.expectDword, &f[i]);
		}
	}
	static_assert(regs::kDiagRegCount <= sizeof(diagDw_) / sizeof(diagDw_[0]), "diagDw_");
	for (unsigned i = 0; i < regs::kDiagRegCount; i++) {
		const regs::RegDef &r = regs::kDiagRegDefs[i];
		ok &= resolve(*regs_, r.hwId, r.seg, r.local, r.expectDword, &diagDw_[i]);
	}
	if (!ok)
		return "GC VM offset check failed";
	// Task 019: harvest / RB / TCC (read only) and SMUIO GOLDEN_TSC. A failed check costs only these, never the VM.
	static_assert(regs::kHarvestRegCount <= sizeof(harvestDw_) / sizeof(harvestDw_[0]), "harvestDw_");
	bool hok = true;
	for (unsigned i = 0; i < regs::kHarvestRegCount; i++) {
		const regs::RegDef &r = regs::kHarvestRegDefs[i];
		hok &= resolve(*regs_, r.hwId, r.seg, r.local, r.expectDword, &harvestDw_[i]);
	}
	if (hok)
		for (unsigned i = 0; i < regs::kHarvestRegCount; i++) {
			const uint32_t v = rreg32(harvestDw_[i]);
			dHex(d, regs::kHarvestRegDefs[i].name, v);
			LOG("uvm: harvest %-28s 0x%08x", regs::kHarvestRegDefs[i].name, v);
		}
	dBool(d, "harvest_regs_ok", hok);
	uint32_t tsc[regs::kTscRegCount] = {};
	bool tok = true;
	for (unsigned i = 0; i < regs::kTscRegCount; i++) {
		const regs::RegDef &r = regs::kTscRegDefs[i];
		tok &= resolve(*regs_, r.hwId, r.seg, r.local, r.expectDword, &tsc[i]);
	}
	tok &= tsc[1] == tsc[0] + 1;
	tscUpperDw_ = tok ? tsc[0] : 0;
	dBool(d, "golden_tsc_ok", tok);
	if (tok) {
		const uint32_t hi = rreg32(tsc[0]), lo = rreg32(tsc[1]);
		dNum(d, "golden_tsc_upper_dw", tsc[0]);
		dNum(d, "golden_tsc_boot", (uint64_t)hi << 32 | lo, 64);
	}
	uvmFaultDw_ = hr.faultStatus;
	uvmFaultCntlDw_ = hr.faultCntl;
	uvmGrbmStatusDw_ = c.r.grbmStatus;
	uvmCpStatDw_ = c.r.cpStat;
	uvmRlcStatDw_ = c.r.rlcStat;
	const uint32_t dwInvReq = uvmDw_[0], dwShMemBases = uvmDw_[1], dwCpDebug = uvmDw_[8], dwGbAddr = uvmDw_[9],
	               dwMe1Pipe0IntCntl = uvmDw_[10];

	// ---- read-only state (answer 018 item 2: GCVM_L2_*, MX_L1_TLB, FAULT_CNTL / DEFAULT_ADDR, CP_DEBUG) ----
	gfxhub3::State st{};
	gfxhub3::dump(c.io, hr, &st);
	uvmVramPhysBase_ = st.fbOffset;
	uvmFbSize_ = st.fbEnd > st.fbStart ? st.fbEnd - st.fbStart + 1 : 0;   // task 044
	dNum(d, "fb_offset", st.fbOffset, 64);
	dNum(d, "fb_start", st.fbStart, 64);
	dHex(d, "GCMC_VM_MX_L1_TLB_CNTL", st.raw[gfxhub3::kIdxTlb]);
	dHex(d, "GCVM_L2_CNTL", st.raw[gfxhub3::kIdxL2Cntl]);
	dHex(d, "GCVM_L2_CNTL2", st.raw[gfxhub3::kIdxL2Cntl2]);
	dHex(d, "GCVM_L2_CNTL3", st.raw[gfxhub3::kIdxL2Cntl3]);
	dHex(d, "GCVM_L2_CNTL4", st.raw[gfxhub3::kIdxL2Cntl4]);
	dHex(d, "GCVM_L2_CNTL5", st.raw[gfxhub3::kIdxL2Cntl5]);
	dHex(d, "GCVM_CONTEXT0_CNTL", st.raw[gfxhub3::kIdxCtx0Cntl]);
	dHex(d, "GCVM_L2_PROTECTION_FAULT_CNTL", rreg32(hr.faultCntl));
	dHex(d, "GCVM_L2_PROTECTION_FAULT_CNTL2", rreg32(hr.faultCntl2));
	dHex(d, "GCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32", rreg32(uvmDw_[6]));
	dHex(d, "GCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32", rreg32(uvmDw_[7]));
	dHex(d, "GCVM_L2_STATUS", rreg32(uvmDw_[3]));
	dHex(d, "CP_DEBUG", rreg32(dwCpDebug));
	dHex(d, "CP_ME1_PIPE0_INT_CNTL", rreg32(dwMe1Pipe0IntCntl));   // EOP MSI deferred (answer 018 item 4): read only
	uvmGbAddrConfig_ = rreg32(dwGbAddr);
	dHex(d, "gb_addr_config", uvmGbAddrConfig_);
	for (uint32_t v = kFirstVmid; v < kFirstVmid + kNumVmids; v++)
		uvmCtxCntlBefore_[v] = rreg32(vmidRegs_[v].cntl);
	dArr(d, "ctx_cntl_before", uvmCtxCntlBefore_ + kFirstVmid, kNumVmids);
	const uint32_t fault0 = rreg32(uvmFaultDw_);
	dHex(d, "vm_fault_pre", fault0);
	LOG("uvm: L2_CNTL 0x%08x CNTL3 0x%08x CNTL4 0x%08x MX_L1_TLB 0x%08x FAULT_CNTL 0x%08x CP_DEBUG 0x%08x GB_ADDR_CONFIG 0x%08x fb_offset 0x%llx fault 0x%08x",
	    st.raw[gfxhub3::kIdxL2Cntl], st.raw[gfxhub3::kIdxL2Cntl3], st.raw[gfxhub3::kIdxL2Cntl4], st.raw[gfxhub3::kIdxTlb],
	    rreg32(hr.faultCntl), rreg32(dwCpDebug), uvmGbAddrConfig_, st.fbOffset, fault0);
	if (fault0)
		return "GCVM_L2_PROTECTION_FAULT_STATUS != 0 before any user-VM write";
	if (uvmGbAddrConfig_ == 0 || uvmGbAddrConfig_ == 0xFFFFFFFFu)
		return "GB_ADDR_CONFIG unreadable";
	if (bar0_.size < gpuvm::kBoPoolLo + gpuvm::kBoGranule)
		return "BAR0 too small for the BO pool";
	uvmBoPoolHi_ = bar0_.size < kBoPoolHi ? bar0_.size : kBoPoolHi;

	// ---- allowlist (49 per-VMID + ENG17_REQ + SH_MEM_BASES + the invalidation ranges that need a write) ----
	const unsigned allow0 = wrAllowN_;
	for (uint32_t v = kFirstVmid; v < kFirstVmid + kNumVmids; v++) {
		const uint32_t *o = &vmidRegs_[v].cntl;
		for (unsigned j = 0; j < kVmidRegCount; j++)
			if (!allowWrite(o[j]))
				return "write allowlist full (VMID registers)";
	}
	if (!allowWrite(dwInvReq) || !allowWrite(dwShMemBases))
		return "write allowlist full";
	uint32_t rangeBefore[kInvEngines * 2] = {}, rangeWritten = 0;
	for (uint32_t e = 0; e < kInvEngines; e++) {
		rangeBefore[2 * e] = rreg32(engDw[e][0]);
		rangeBefore[2 * e + 1] = rreg32(engDw[e][1]);
		if (rangeBefore[2 * e] != kInvRangeLo && !allowWrite(engDw[e][0])) return "write allowlist full (ranges)";
		if (rangeBefore[2 * e + 1] != kInvRangeHi && !allowWrite(engDw[e][1])) return "write allowlist full (ranges)";
	}
	dArr(d, "inv_range_before", rangeBefore, kInvEngines * 2);
	if (const char *e = uvmHubEnable(d, hr))
		return e;
	dNum(d, "allowlist_added", wrAllowN_ - allow0);
	dNum(d, "allowlist_used", wrAllowN_);
	uvmTouched_ = true;

	// ---- 1. gfxhub_v3_0_program_invalidation(): only the engines not already at 0xffffffff / 0x1f ----
	const uint32_t w0 = c.writes - uvmHubWrites_;
	c.budget = c.writes + kInvEngines * 2;
	c.overBudget = false;
	for (uint32_t e = 0; e < kInvEngines; e++) {
		if (rangeBefore[2 * e] != kInvRangeLo) { gfx11cp::wr(c, engDw[e][0], kInvRangeLo); rangeWritten++; }
		if (rangeBefore[2 * e + 1] != kInvRangeHi) { gfx11cp::wr(c, engDw[e][1], kInvRangeHi); rangeWritten++; }
	}
	dNum(d, "inv_range_writes", rangeWritten);
	for (uint32_t e = 0; e < kInvEngines; e++)
		if (rreg32(engDw[e][0]) != kInvRangeLo || (rreg32(engDw[e][1]) & 0x1Fu) != kInvRangeHi)
			return "invalidation range readback mismatch";

	// ---- 2. SH_MEM_CONFIG / SH_MEM_BASES per VMID 1..7 under GRBM_GFX_CNTL(vmid) (constants_init) ----
	c.budget = c.writes + kNumVmids * 3 + 1;
	uint32_t smc[8] = {}, smb[8] = {};
	for (uint32_t v = kFirstVmid; v < kFirstVmid + kNumVmids; v++) {
		gfx11cp::grbmSelect(c, 0, 0, 0, v);
		gfx11cp::wr(c, c.r.shMemConfig, kShMemConfig);
		gfx11cp::wr(c, dwShMemBases, kShMemBases);
		smc[v] = rreg32(c.r.shMemConfig);
		smb[v] = rreg32(dwShMemBases);
	}
	gfx11cp::grbmSelect(c, 0, 0, 0, 0);
	const uint32_t smc0 = rreg32(c.r.shMemConfig), smb0 = rreg32(dwShMemBases);
	dArr(d, "sh_mem_config", smc + kFirstVmid, kNumVmids);
	dArr(d, "sh_mem_bases", smb + kFirstVmid, kNumVmids);
	dHex(d, "sh_mem_config_vmid0", smc0);
	dHex(d, "sh_mem_bases_vmid0", smb0);
	LOG("uvm: SH_MEM_CONFIG vmid1..7 0x%x 0x%x 0x%x 0x%x 0x%x 0x%x 0x%x, SH_MEM_BASES vmid1 0x%08x vmid7 0x%08x (vmid0 0x%x / 0x%x)",
	    smc[1], smc[2], smc[3], smc[4], smc[5], smc[6], smc[7], smb[1], smb[7], smc0, smb0);
	uvmBootWrites_ = c.writes - w0;
	dNum(d, "boot_writes", uvmBootWrites_);
	if (c.overBudget)
		return "user-VM boot writes over budget";
	for (uint32_t v = kFirstVmid; v < kFirstVmid + kNumVmids; v++)
		if (smb[v] != kShMemBases)
			return "SH_MEM_BASES readback mismatch";
	if (rreg32(uvmFaultDw_))
		return "VM fault after the user-VM boot writes";

	// ---- 3. pools + shadow + contexts ----
	gpuLock_ = IOLockAlloc();
	ptShadowMem_ = IOMalloc(vmt::Shadow::bytes(kPtTables));
	vmCtx_ = static_cast<vmt::Ctx *>(IOMalloc(sizeof(vmt::Ctx) * kMaxVmCtx));
	gran_ = static_cast<gpuvm::Granules *>(IOMalloc(sizeof(gpuvm::Granules)));
	ptPool_ = static_cast<gpuvm::ChunkPool *>(IOMalloc(sizeof(gpuvm::ChunkPool)));
	if (!gpuLock_ || !ptShadowMem_ || !vmCtx_ || !gran_ || !ptPool_)
		return "out of memory (shadow / contexts / granules)";
	bzero(ptShadowMem_, vmt::Shadow::bytes(kPtTables));
	ptShadow_.carve(ptShadowMem_, kPtTables);
	bzero(vmCtx_, sizeof(vmt::Ctx) * kMaxVmCtx);
	granInit(*gran_);
	// granules beyond the BAR0 end are never handed out
	for (uint32_t g = 0; g < kBoGranules; g++)
		if (granOff(g) + kBoGranule > uvmBoPoolHi_) {
			gran_->bits[g / 64] |= 1ull << (g % 64);
		}
	bzero(ptPool_, sizeof(*ptPool_));
	dNum(d, "pt_pool_lo", kPtPoolLo, 64);
	dNum(d, "pt_pool_hi", kPtPoolHi, 64);
	dNum(d, "bo_pool_lo", kBoPoolLo, 64);
	dNum(d, "bo_pool_hi", uvmBoPoolHi_, 64);

	// ---- 4. queue hand-off: KCQ0 / KGQ0 keep their live wptr / ring / wb; client fence at wb + 0x30 ----
	const gfx11cp::Mem m = cpMem();
	const uint64_t zero = 0;
	UvmQueue *qs[2] = {&uq_[0], &uq_[1]};
	gfx11cp::Ring *rings[2] = {&kcqRing_, &kgqRing_};
	const bool ready[2] = {cpKcqOk_, cpKgqOk_};
	if (const char *e = uvmGuardFence(d))
		return e;
	for (int i = 0; i < 2; i++) {
		UvmQueue &q = *qs[i];
		q = UvmQueue{};
		q.ring = rings[i];
		q.gfx = i == 1;
		q.fenceOff = rings[i]->wbOff + kClientFenceOff;
		if (!ready[i])
			continue;
		if (!m.write(m.ctx, q.fenceOff, &zero, 8))
			return "client fence slot write failed";
		trackInit(q.tr, rings[i]->wptr);
		q.ready = true;
	}
	dBool(d, "kcq_ready", uq_[0].ready);
	dBool(d, "kgq_ready", uq_[1].ready);
	dNum(d, "kcq_wptr_handoff", kcqRing_.wptr, 64);
	dNum(d, "kgq_wptr_handoff", kgqRing_.wptr, 64);
	// the zeroed client fences (handed to the user queues) must read 0 both ways too
	for (int i = 0; i < 2 && fenceBar0Test_; i++)
		if (uq_[i].ready && (readFenceBar0(uq_[i].fenceOff) != 0 || readQueueFence((uint32_t)i) != 0))
			fenceBar0Test_ = false;
	const bool barOff = bootArg("-rdna3-nofencebar0");
	ringVerify_ = bootArg("-rdna3-ringverify");
	dBool(d, "ring_verify", ringVerify_);
	dBool(d, "fence_bar0_test", fenceBar0Test_);
	dBool(d, "fence_bar0_ok", fenceBar0Test_ && !barOff);
	LOG("uvm: submissions %s; fence reads %s", ringVerify_ ? "verified (-rdna3-ringverify)" : "without read-back",
	    !fenceBar0Test_ ? "indirect, locked (BAR0 self-test FAILED)"
	    : barOff ? "indirect, locked (-rdna3-nofencebar0)" : "through BAR0, lock-free");
	if (!uq_[0].ready)
		return "KCQ0 not ready (017 compute ring tests did not pass)";
	uvmGttFlush_ = bootArg("-rdna3-gttflush");
	dBool(d, "gtt_clflush", uvmGttFlush_);
	fenceBar0Ok_ = fenceBar0Test_ && !barOff;
	return nullptr;
}

void RDNA3Graphics::runUserVm()
{
	OSDictionary *d = OSDictionary::withCapacity(64);
	if (!d)
		return;
	dBool(d, "ok", false);
	const uint64_t t0 = nowNs();
	const uint32_t refused0 = refusedWrites_;
	const char *err = nullptr;
	bool skipped = false;
	if (bootArg("-rdna3-novm")) {
		err = "skipped (boot-arg -rdna3-novm)";
		skipped = true;
	} else if (!cpKcqOk_ || !cpRegsOk_ || !regsOk_ || !regs_ || !bar0_.map || !fbBase_) {
		err = "skipped: CP / KCQ0 not up (017)";
		skipped = true;
	} else {
		err = uvmInit(d);
	}
	if (!err && pciLinkDead())
		err = "PCIe link lost";
	if (!err)
		uvmOk_ = true;
	dBool(d, "ok", uvmOk_);
	dBool(d, "skipped", skipped);
	dStr(d, "error", err ? err : "none");
	dNum(d, "refused_writes", refusedWrites_ - refused0);
	dNum(d, "elapsed_us", (nowNs() - t0) / 1000, 64);
	dBool(d, "user_client_enabled", uvmOk_ && !bootArg("-rdna3-nouc"));
	setProperty("RDNA3UserVmInit", d);
	d->release();
	LOG("uvm done: %s (VMIDs %u..%u, %u boot writes, allowlist %u/%u)", err ? err : "ok", gpuvm::kFirstVmid,
	    gpuvm::kFirstVmid + gpuvm::kNumVmids - 1, uvmBootWrites_, wrAllowN_, kMaxWriteAllow);
	if (uvmOk_) {
		uvmPublish("boot");
		recoverInit();
	}
}

// ---------------------------------------------------------------------------------------------------------------
// task 029 (W4): per-VMID SQ_CMD soft recovery of a user queue stalled by a shader VM fault (amd/gfx11_recover)
// ---------------------------------------------------------------------------------------------------------------
void RDNA3Graphics::recoverInit()
{
	recEnabled_ = false;
	const char *why = nullptr;
	uint32_t sq = 0;
	if (bootArg("-rdna3-norecover"))
		why = "disabled:-rdna3-norecover";
	else if (!resolve(*regs_, hwid::kGc, 0, recover::kSqCmdLocal, recover::kSqCmdDw, &sq))
		why = "SQ_CMD offset check failed";
	else if (uvmFaultCntlDw_ != recover::kCntlDw || uvmFaultDw_ != recover::kStatusDw)
		why = "fault CNTL / STATUS offsets differ";
	else if (!allowWrite(sq) || !allowWrite(uvmFaultCntlDw_))
		why = "write allow-list full";
	const uint32_t cntl = rreg32(recover::kCntlDw);
	if (!why && ((cntl & recover::kCntlEnableDefault) != recover::kCntlEnableDefault || (cntl & recover::kCntlCrash)))
		why = "fault default page not enabled";
	static_assert(recover::kDumpCount <= sizeof(recDumpDw_) / sizeof(recDumpDw_[0]) &&
	              recover::kDumpCount + 2 <= sizeof(recDump_[0]) / sizeof(recDump_[0][0]), "recDump");
	bool dumpOk = true;
	for (uint32_t i = 0; i < recover::kDumpCount; i++)
		dumpOk &= resolve(*regs_, hwid::kGc, 0, recover::kDump[i].local, recover::kDump[i].local + recover::kGcBase0,
		                  &recDumpDw_[i]);
	if (!dumpOk) {
		for (uint32_t i = 0; i < recover::kDumpCount; i++) recDumpDw_[i] = 0;
		LOG("uvm: soft recovery stall dump off (a register did not resolve to its golden dword)");
	}
	recSqCmdDw_ = why ? 0 : sq;
	recEnabled_ = !why;
	recLastCntl_ = cntl;
	LOG("uvm: soft recovery %s (SQ_CMD dword 0x%x, FAULT_CNTL 0x%08x, default page %s)", why ? why : "enabled", sq, cntl,
	    (cntl & recover::kCntlEnableDefault) == recover::kCntlEnableDefault ? "on" : "OFF");
	recoverPublish();
}

void RDNA3Graphics::recoverPublish()
{
	OSDictionary *d = OSDictionary::withCapacity(16);
	if (!d)
		return;
	dBool(d, "enabled", recEnabled_ && uvmOk_);
	dNum(d, "attempts", recAttempts_);
	dNum(d, "ok", recOk_);
	dNum(d, "failed", recFailed_);
	dNum(d, "refused", recRefused_);
	dNum(d, "last_vmid", recLastVmid_);
	dNum(d, "last_addr", recLastAddr_, 64);
	dNum(d, "last_cid", recLastCid_);
	dNum(d, "last_tries", recLastTries_);
	dHex(d, "last_status", recLastStatus_);
	dStr(d, "last_result", recLastResult_ < 0 ? "none" : recover::resultName(recLastResult_));
	dNum(d, "last_retired_before", recLastRetired_[0], 64);
	dNum(d, "last_retired_after", recLastRetired_[1], 64);
	dHex(d, "fault_cntl", recLastCntl_);
	dNum(d, "stall_threshold_ms", kRecoverStallNs / 1000000u);
	dStr(d, "last_trigger", recover::triggerName(recLastTrigger_));
	dNum(d, "last_job_vmid", recLastJobVmid_);
	dNum(d, "last_job_queue", (uint32_t)(recLastJobQ_ + 1));   // 0 none, 1 kcq, 2 kgq
	dNum(d, "last_job_seq", recLastJobSeq_, 64);
	dBool(d, "last_mismatch", recLastMismatch_);
	dNum(d, "last_writes", recLastWrites_);
	if (recDumpDw_[0]) {
		for (int w = 0; w < 2; w++) {
			OSDictionary *x = OSDictionary::withCapacity(recover::kDumpCount + 2);
			if (!x) continue;
			for (uint32_t i = 0; i < recover::kDumpCount; i++) dHex(x, recover::kDump[i].name, recDump_[w][i]);
			dHex(x, "IH_RB_RPTR", recDump_[w][recover::kDumpCount]);
			dHex(x, "IH_RB_WPTR", recDump_[w][recover::kDumpCount + 1]);
			d->setObject(w ? "stall_dump_after" : "stall_dump_before", x);
			x->release();
		}
	}
	setProperty("RDNA3Recover", d);
	d->release();
}

namespace {
struct RecCtx {
	RDNA3Graphics *g;
	uint64_t base;
};
}  // namespace

// read only (answer 029-2): recover::kDump, then IH_RB_RPTR / WPTR
void RDNA3Graphics::recoverDump(uint32_t *out)
{
	if (!recDumpDw_[0])
		return;
	for (uint32_t i = 0; i < recover::kDumpCount; i++) out[i] = rreg32(recDumpDw_[i]);
	out[recover::kDumpCount] = ihRegs_.rbRptr ? rreg32(ihRegs_.rbRptr) : 0;
	out[recover::kDumpCount + 1] = ihRegs_.rbWptr ? rreg32(ihRegs_.rbWptr) : 0;
}

bool RDNA3Graphics::recFenceMoved(void *ctx)
{
	RecCtx *c = static_cast<RecCtx *>(ctx);
	return c->g->uvmRetiredLocked() > c->base;
}

int RDNA3Graphics::uvmRecoverStall(uint64_t retiredSeen, uint64_t stalledNs)
{
	if (!recEnabled_ || !uvmOk_ || !gpuLock_ || !recSqCmdDw_)
		return -1;
	const uint64_t now = nowNs();
	IOLockLock(gpuLock_);
	const uint64_t retired = uvmRetiredLocked();
	if (retired != retiredSeen || retired >= gSeq_) {   // it moved, or nothing is pending: not a stall
		IOLockUnlock(gpuLock_);
		return -1;
	}
	// the stall clock: the longest time any waiter has seen this retired value (waiters may use short timeouts)
	const uint64_t since = stalledNs < now ? now - stalledNs : 0;
	if (recStallRetired_ != retired || since < recStallSinceNs_) {
		recStallRetired_ = retired;
		recStallSinceNs_ = since;
	}
	if (now - recStallSinceNs_ < kRecoverStallNs || recActedRetired_ == retired) {
		IOLockUnlock(gpuLock_);
		return -1;
	}
	recActedRetired_ = retired;   // one recovery per stall
	// the VMIDs a live context holds with work not yet retired
	uint32_t active = 0;
	for (uint32_t i = 0; i < gpuvm::kNumVmids; i++) {
		const gpuvm::HwVmid &h = hwv_[i];
		if (h.ctx && h.ctx <= kMaxVmCtx && vmCtx_[h.ctx - 1].busy && h.lastSeq > retired)
			active |= 1u << (gpuvm::kFirstVmid + i);
	}
	// Linux job->vmid: the stalled queue's oldest submission in flight is retired + 1 (uvmRetiredLocked is the minimum
	// over the queues of oldest in flight - 1)
	uint32_t jobVmid = 0;
	int jobQ = -1;
	uint64_t jobSeq = 0;
	for (uint32_t qi = 0; qi < 2 && jobQ < 0; qi++) {
		if (!uq_[qi].ready || uq_[qi].tr.head == uq_[qi].tr.tail)
			continue;
		uint64_t sq = 0;
		uint32_t vm = 0;
		if (gpuvm::trackOldest(uq_[qi].tr, readQueueFence(qi), &sq, &vm) && sq == retired + 1) {
			jobQ = (int)qi;
			jobSeq = sq;
			jobVmid = vm;
		}
	}
	uint32_t lo = 0, hi = 0;
	(void)uvmFaultStatus(&lo, &hi);
	recoverDump(recDump_[0]);
	RecCtx rc{this, retired};
	recover::Env e{};
	e.io = makeIo();
	e.r = recover::Regs{recSqCmdDw_, uvmFaultCntlDw_, uvmFaultDw_};
	e.activeMask = active;
	e.jobVmid = jobVmid;
	e.ctx = &rc;
	e.fenceMoved = recFenceMoved;
	recover::Report r{};
	const int res = recover::softRecover(e, &r);
	const uint64_t after = uvmRetiredLocked();
	recoverDump(recDump_[1]);
	if (res == recover::kRecovered || res == recover::kFailed) {
		recAttempts_++;
		if (res == recover::kRecovered)
			recOk_++;
		else
			recFailed_++;
	} else {
		recRefused_++;
	}
	recLastResult_ = res;
	recLastTrigger_ = r.trigger;
	recLastJobVmid_ = jobVmid;
	recLastJobQ_ = jobQ;
	recLastJobSeq_ = jobSeq;
	recLastMismatch_ = r.mismatch;
	recLastWrites_ = r.writes;
	recLastVmid_ = r.vmid ? r.vmid : r.fault.vmid;
	recLastCid_ = r.fault.cid;
	recLastStatus_ = r.fault.raw;
	recLastTries_ = r.tries;
	recLastAddr_ = recover::faultAddr(lo, hi);
	recLastRetired_[0] = retired;
	recLastRetired_[1] = after;
	recLastCntl_ = r.cntlAfter ? r.cntlAfter : r.cntlBefore;
	const uint64_t emitted = gSeq_;
	IOLockUnlock(gpuLock_);
	LOG("uvm: soft recovery: %s (trigger %s) - target VMID %u (job: %s seq %llu VMID %u%s), fault VMID %u CID 0x%x %s "
	    "VA 0x%llx status 0x%08x (active VMIDs 0x%02x), %u SQ_CMD kill(s) 0x%08x, %u write(s), retired %llu -> %llu of "
	    "%llu, stalled %llu ms, FAULT_CNTL 0x%08x -> pulse 0x%08x -> 0x%08x, status after 0x%08x",
	    recover::resultName(res), recover::triggerName(r.trigger), r.vmid, jobQ < 0 ? "none" : (jobQ ? "kgq" : "kcq"),
	    jobSeq, jobVmid, r.mismatch ? ", fault of another VMID left latched" : "", r.fault.vmid, r.fault.cid,
	    r.fault.rw ? "write" : "read", recLastAddr_, r.fault.raw, active, r.tries, r.kill, r.writes, retired, after,
	    emitted, (now - recStallSinceNs_) / 1000000u, r.cntlBefore, r.cntlPulse, r.cntlAfter, r.statusAfter);
	if (recDumpDw_[0])
		for (int w = 0; w < 2; w++)
			LOG("uvm: stall dump %s: GRBM 0x%08x / 0x%08x CPC 0x%08x busy 0x%08x L2 0x%08x UTCL2_RET 0x%08x PF_CNTL "
			    "0x%08x CNTL2 0x%08x STATUS 0x%08x ADDR 0x%x_%08x IH rptr 0x%x wptr 0x%x",
			    w ? "after" : "before", recDump_[w][0], recDump_[w][1], recDump_[w][2], recDump_[w][3], recDump_[w][4],
			    recDump_[w][5], recDump_[w][6], recDump_[w][7], recDump_[w][8], recDump_[w][10], recDump_[w][9],
			    recDump_[w][11], recDump_[w][12]);
	recoverPublish();
	return res;
}

// N48N user client (answer 018): only when the user VM is up and -rdna3-nouc is absent.
IOReturn RDNA3Graphics::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
	if (type != PHXN_UC_TYPE)
		return kIOReturnBadArgument;
	if (!uvmOk_ || bootArg("-rdna3-nouc") || bootArg("-rdna3-novm")) {
		uvmClientEvent(3);
		return kIOReturnUnsupported;
	}
	IOAccelRDNA3NativeClient *c = OSTypeAlloc(IOAccelRDNA3NativeClient);
	if (!c)
		return kIOReturnNoMemory;
	if (!c->initWithTask(owningTask, securityID, type)) {
		c->release();
		return kIOReturnNoMemory;
	}
	if (!c->attach(this)) {
		c->release();
		return kIOReturnNoMemory;
	}
	if (!c->start(this)) {
		c->detach(this);
		c->release();
		uvmClientEvent(3);
		return kIOReturnNotReady;
	}
	*handler = c;
	return kIOReturnSuccess;
}

// ---------------------------------------------------------------------------------------------------------------
// page tables
// ---------------------------------------------------------------------------------------------------------------

bool RDNA3Graphics::poolZero(uint64_t off, uint32_t len)
{
	const int ws = cplayout::checkCpuWrite(off, len, bar0_.map ? bar0_.size : 0, true);
	if (ws != cplayout::kWinOk || !(gpuvm::inPtPool(off, len) || gpuvm::inBoPool(off, len)) || (off & 7) || (len & 7) ||
	    !gpuvm::poolRangeSafe(off, len)) {
		uvmPoolRefused_++;
		vramWriteRefused_++;
		LOG("POOL WRITE REFUSED: off 0x%llx len 0x%x (%s)", off, len, cplayout::winStatusName(ws));
		return false;
	}
	if (!pciLinkCheck())   // task 046: len is at most one 64 KiB granule
		return false;
	volatile uint64_t *p = reinterpret_cast<volatile uint64_t *>(bar0_.map->getVirtualAddress() + off);
	for (uint32_t i = 0; i < len / 8; i++)
		p[i] = 0;
	storeFence();
	return true;
}

uint64_t RDNA3Graphics::ptTablePhys(vmt::Ctx &c, uint32_t i)
{
	const uint32_t k = i / vmt::kChunkPages;
	if (k >= vmt::kChunks)
		return 0;
	if (!c.chunk[k]) {
		const int32_t n = gpuvm::chunkTake(*ptPool_);
		if (n < 0)
			return 0;
		const uint64_t off = gpuvm::kPtPoolLo + (uint64_t)n * gpuvm::kPtChunkBytes;
		if (!gpuvm::inPtPool(off, gpuvm::kPtChunkBytes) || !poolZero(off, gpuvm::kPtChunkBytes)) {
			gpuvm::chunkGive(*ptPool_, (uint32_t)n);
			return 0;
		}
		c.chunk[k] = reinterpret_cast<uint8_t *>(bar0_.map->getVirtualAddress() + off);
		c.chunkPhys[k] = uvmVramPhysBase_ + off;   // amdgpu_gmc_vram_mc2pa: vram_base_offset + offset
	}
	return c.chunkPhys[k] + (uint64_t)(i % vmt::kChunkPages) * 4096;
}

// gmc_v11_0_flush_gpu_tlb MMIO path on GFXHUB, engine 17 (no semaphore on GFXHUB): page tables were written through
// BAR0 (WC) and sit in the HDP until flushed.
bool RDNA3Graphics::vmFlushTlb(uint32_t vmid)
{
	__asm__ volatile("mfence" ::: "memory");
	hdpFlush();
	const uint32_t req = uvmDw_[0], ack = uvmDw_[2];
	wreg32Checked(req, gpuvm::invReq(vmid));
	uvmRegWrites_++;
	uvmTlbFlushes_++;
	uint32_t us = 0;
	bool acked = true;
	while (!(rreg32(ack) & (1u << vmid))) {
		if (us >= kTlbAckUs) {
			acked = false;
			uvmTlbTimeouts_++;
			LOG("uvm: TLB invalidate VMID %u: no ACK after %u us (ACK 0x%08x)", vmid, us, rreg32(ack));
			break;
		}
		IODelay(us < 1000 ? 1 : 10);
		us += us < 1000 ? 1 : 10;
	}
	if (us > uvmTlbMaxUs_)
		uvmTlbMaxUs_ = us;
	// task 031 (answer Q6): MMHUB engine 17 on every bind / map / unmap / PT update while the MMHUB VM is enabled
	if (mmhubOn_ && !mmhubFlush(vmid))
		acked = false;
	return acked;
}

// One 8-byte aligned load = one PCIe read, and RELEASE_MEM writes the 64-bit fence at once: never torn. The lfences
// keep an earlier speculative load of the write-combined mapping from standing in for it, and later loads after it.
uint64_t RDNA3Graphics::readFenceBar0(uint64_t off) const
{
	const volatile uint64_t *p = reinterpret_cast<const volatile uint64_t *>(bar0Va_ + off);
	__asm__ volatile("lfence" ::: "memory");
	const uint64_t v = *p;
	__asm__ volatile("lfence" ::: "memory");
	return v;
}

uint64_t RDNA3Graphics::readQueueFence(uint32_t qi)   // gpuLock_ held
{
	if (pciLinkDead())   // task 046: nothing more ever retires
		return 0;
	if (fenceBar0Ok_) {
		const uint64_t f = readFenceBar0(uq_[qi].fenceOff);
		if (gpuvm::fencePlausible(f, gSeq_))
			return f;
		OSIncrementAtomic64(&fenceBar0Bad_);
	}
	uint32_t v[2] = {0, 0}, hi2 = 0;
	readVramIndirect(uq_[qi].fenceOff + 4, &v[1], 4);
	readVramIndirect(uq_[qi].fenceOff, &v[0], 4);
	readVramIndirect(uq_[qi].fenceOff + 4, &hi2, 4);
	if (hi2 != v[1])   // the low half wrapped between the reads: read it again under the new high half
		readVramIndirect(uq_[qi].fenceOff, &v[0], 4);
	return pciLinkDead() ? 0 : ((uint64_t)hi2 << 32 | v[0]);
}

uint64_t RDNA3Graphics::uvmRetiredLocked()
{
	uint64_t r = gSeq_;
	for (uint32_t qi = 0; qi < 2; qi++) {
		if (!uq_[qi].ready || uq_[qi].tr.head == uq_[qi].tr.tail)
			continue;
		const uint64_t x = gpuvm::trackRetiredUpTo(uq_[qi].tr, readQueueFence(qi), gSeq_);
		if (x < r)
			r = x;
	}
	if (vcnWanted_ && vcnTr_.head != vcnTr_.tail) {   // task 031: the VCN0 unified ring
		const uint64_t f = readVcnFence();
		const uint64_t x = gpuvm::trackRetiredUpTo(vcnTr_, f, gSeq_);
		if (x < r)
			r = x;
		// task 039: drop finished entries here, not only at the next VCN submission: uvmRetiredFast stays off while
		// the VCN track holds any
		gpuvm::trackWriteBegin(&trackVer_);
		gpuvm::trackRetire(vcnTr_, f);
		gpuvm::trackWriteEnd(&trackVer_);
	}
	return r;
}

// Task 039: the same minimum without gpuLock_. Every WAITSEQ of every process polls here; under the lock they queued
// behind each other and behind the submissions. VCN work in flight (its fence is 32 bits, widened with gSeq_) takes
// the locked path, as does anything unexpected.
bool RDNA3Graphics::uvmRetiredFast(uint64_t *out)
{
	const gpuvm::Track *const tr[3] = {&uq_[0].tr, &uq_[1].tr, &vcnTr_};
	const uint32_t n = vcnWanted_ ? 3 : 2;
	for (int tries = 0; tries < 8; tries++) {
		if (n == 3 && gpuvm::trackBusy(vcnTr_))
			return false;
		uint64_t fence[3] = {0, 0, 0};
		bool have[3] = {false, false, false};
		for (uint32_t qi = 0; qi < 2; qi++)
			if (uq_[qi].ready && gpuvm::trackBusy(uq_[qi].tr)) {
				fence[qi] = readFenceBar0(uq_[qi].fenceOff);
				have[qi] = true;
				OSIncrementAtomic64(&fenceBar0Reads_);
			}
		const gpuvm::RetireView v = gpuvm::trackRetiredView(&trackVer_, &gSeq_, tr, fence, have, n, out);
		if (v == gpuvm::kViewOk)
			return true;
		if (v == gpuvm::kViewBadFence) {
			OSIncrementAtomic64(&fenceBar0Bad_);
			return false;
		}
		__asm__ volatile("pause");
	}
	return false;
}

uint64_t RDNA3Graphics::uvmRetired()
{
	if (!gpuLock_)
		return 0;
	if (fenceBar0Ok_) {
		uint64_t fast = 0;
		OSIncrementAtomic(&fenceReaders_);   // a full barrier: stop() clears fenceBar0Ok_, then waits for this count
		const bool ok = fenceBar0Ok_ && uvmRetiredFast(&fast);
		OSDecrementAtomic(&fenceReaders_);
		if (ok)
			return fast;
	}
	OSIncrementAtomic64(&fenceLockedReads_);
	IOLockLock(gpuLock_);
	const uint64_t r = uvmRetiredLocked();
	IOLockUnlock(gpuLock_);
	return r;
}

uint64_t RDNA3Graphics::uvmEmitted()
{
	if (!gpuLock_)
		return 0;
	IOLockLock(gpuLock_);
	const uint64_t s = gSeq_;
	IOLockUnlock(gpuLock_);
	return s;
}

uint32_t RDNA3Graphics::uvmCtxAlloc()
{
	if (!uvmOk_ || !gpuLock_)
		return 0;
	IOLockLock(gpuLock_);
	uint32_t h = 0;
	for (uint32_t i = 0; i < kMaxVmCtx && uvmOk_; i++) {
		vmt::Ctx &c = vmCtx_[i];
		if (c.busy)
			continue;
		if (!c.chunk[0]) {
			c.phys = ptTablePhys(c, 0);
			if (!c.phys)
				break;
			c.pages = vmt::kTables;
		}
		c.used = 1;
		c.busy = true;
		c.hw = 0;
		VmEnv e{this, &ptShadow_, uvmVramPhysBase_ + gpuvm::kPtPoolLo,
		        reinterpret_cast<uint8_t *>(bar0_.map->getVirtualAddress() + gpuvm::kPtPoolLo), uvmPtEv_, gSeq_,
		        uvmRetiredLocked(), ptTableThunk};
		vmt::reset(e, c);
		h = i + 1;
		break;
	}
	if (h) {
		uint32_t live = 0;
		for (uint32_t i = 0; i < kMaxVmCtx; i++)
			live += vmCtx_[i].busy ? 1 : 0;
		if (live > uvmCtxHigh_)
			uvmCtxHigh_ = live;
	} else {
		uvmCtxFull_++;
	}
	IOLockUnlock(gpuLock_);
	if (!h)
		LOG("uvm: no VM context free (%u slots, high water %u, PT pool chunk %u of %u)", kMaxVmCtx, uvmCtxHigh_,
		    ptPool_->next - ptPool_->freeN, gpuvm::kPtChunks);
	return h;
}

uint32_t RDNA3Graphics::uvmVmidOf(uint32_t h)
{
	if (!h || h > kMaxVmCtx || !vmCtx_ || !gpuLock_)
		return 0;
	IOLockLock(gpuLock_);
	const uint32_t v = vmCtx_[h - 1].hw;
	IOLockUnlock(gpuLock_);
	return v;
}

// Point a hardware VMID at the context's root (gpuLock_ held): the one it has, a free one, or the least recently used
// one whose submissions all retired (bounded wait ~2 s). gfxhub_v3_0_setup_vmid_config values (answer 018 item 2).
uint32_t RDNA3Graphics::vmBind(uint32_t h)
{
	using namespace gpuvm;
	vmt::Ctx &c = vmCtx_[h - 1];
	const uint64_t now = ++hwTick_;
	// its own VMID (LRU touched), else a free or retired one (stolen from its owner); while every VMID holds unretired
	// work, wait (bounded ~2 s) for the oldest to retire
	uint32_t vmid = 0, victim = 0;
	bool fresh = false;
	for (int spin = 0;; spin++) {
		vmid = vmidBind(hwv_, kNumVmids, h, &c.hw, uvmRetiredLocked(), now, &victim, &fresh);
		if (vmid)
			break;
		if (spin > 40000) {
			uvmBindTimeouts_++;
			return 0;
		}
		IODelay(50);
	}
	if (victim && victim <= kMaxVmCtx) {   // its tables stay; it binds again (and is flushed) on its next use
		vmCtx_[victim - 1].hw = 0;
		uvmSteals_++;
	}
	if (!fresh)
		return vmid;
	const VmidRegs &r = vmidRegs_[vmid];
	const uint64_t root = c.phys;
	wreg32Checked(r.baseLo, (uint32_t)pdeLocal(root));   // root in VRAM (local): phys | VALID
	wreg32Checked(r.baseHi, (uint32_t)(root >> 32));
	wreg32Checked(r.startLo, kPtStartLo);
	wreg32Checked(r.startHi, kPtStartHi);
	wreg32Checked(r.endLo, kPtEndLo);
	wreg32Checked(r.endHi, kPtEndHi);
	const uint32_t before = rreg32(r.cntl);
	wreg32Checked(r.cntl, ctxCntl(before));
	uvmCtxCntlAfter_[vmid] = rreg32(r.cntl);
	uvmRegWrites_ += 7;
	uvmBinds_++;
	mmhubBind(vmid, pdeLocal(root));   // task 031: the MMHUB mirror (no access unless -rdna3-vcn enabled the MMHUB)
	vmFlushTlb(vmid);
	return vmid;
}

IOReturn RDNA3Graphics::uvmMapCommon(uint32_t h, uint64_t va, uint64_t size, bool vram, IOMemoryDescriptor *md,
                                     uint64_t off, uint32_t vmFlags)
{
	if (!uvmOk_ || !gpuLock_ || !h || h > kMaxVmCtx || (va & 4095) || (size & 4095) || !size ||
	    va + size > (1ull << 48) || va + size < va)
		return kIOReturnBadArgument;
	IOLockLock(gpuLock_);
	vmt::Ctx &c = vmCtx_[h - 1];
	if (!c.busy || !uvmOk_) {
		IOLockUnlock(gpuLock_);
		return kIOReturnNotReady;
	}
	if (!pciLinkCheck()) {   // task 046: page tables are BAR0 writes
		IOLockUnlock(gpuLock_);
		return kIOReturnNotResponding;
	}
	VmEnv e{this, &ptShadow_, uvmVramPhysBase_ + gpuvm::kPtPoolLo,
	        reinterpret_cast<uint8_t *>(bar0_.map->getVirtualAddress() + gpuvm::kPtPoolLo), uvmPtEv_, gSeq_,
	        uvmRetiredLocked(), ptTableThunk};
	bool noPage = false;
	uint64_t done;
	const uint64_t vbase = uvmVramPhysBase_;
	if (vram) {
		done = vmt::map(e, c, va, size, [&](uint64_t p) -> uint64_t { return gpuvm::pteVram(vbase + off + p, vmFlags); },
		                &noPage);
	} else {
		done = vmt::map(e, c, va, size, [&](uint64_t p) -> uint64_t {
			IOByteCount segLen = 0;
			const addr64_t pa = md->getPhysicalSegment(off + p, &segLen, kIOMemoryMapperNone);
			return gpuvm::pteGtt(pa, vmFlags);
		}, &noPage);
	}
	IOReturn r = kIOReturnSuccess;
	if (done < size) {
		r = noPage ? kIOReturnVMError : kIOReturnNoMemory;
		uvmMapFails_++;
		LOG("uvm: map ctx %u va 0x%llx+0x%llx failed at +0x%llx (%s; tables %u/%u, pool chunks %u/%u)", h, va, size,
		    done, noPage ? "no physical page" : "page-table cap / pool", c.used, c.pages,
		    ptPool_->next - ptPool_->freeN, gpuvm::kPtChunks);
	} else {
		uvmMaps_++;
	}
	if (c.hw)   // an unbound context is flushed when it is next bound
		vmFlushTlb(c.hw);
	IOLockUnlock(gpuLock_);
	return r;
}

// Task 044: gpuLock_ is taken per 64 MiB. Writing PTEs costs ~45 ms per GiB, and a Hi-VRAM BO may have 4 GiB: in one
// go every submission, WindowServer's too, would wait ~180 ms. The client's own lock keeps the range to itself meanwhile.
IOReturn RDNA3Graphics::uvmMapPieces(uint32_t h, uint64_t va, uint64_t size, bool vram, IOMemoryDescriptor *md,
                                     uint64_t off, uint32_t vmFlags)
{
	if (!size || (size & 4095) || va + size > (1ull << 48) || va + size < va)
		return kIOReturnBadArgument;
	for (uint64_t o = 0; o < size; o += gpuvm::kMapPiece) {
		const uint64_t n = size - o < gpuvm::kMapPiece ? size - o : gpuvm::kMapPiece;
		const IOReturn r = uvmMapCommon(h, va + o, n, vram, md, off + o, vmFlags);
		if (r != kIOReturnSuccess) {   // the failed piece undid itself
			if (o)
				uvmUnmap(h, va, o);
			return r;
		}
	}
	return kIOReturnSuccess;
}

IOReturn RDNA3Graphics::uvmMapGtt(uint32_t h, uint64_t va, IOMemoryDescriptor *md, uint64_t off, uint64_t size,
                                  uint32_t vmFlags)
{
	if (!md || off + size > md->getLength())
		return kIOReturnBadArgument;
	return uvmMapPieces(h, va, size, false, md, off, vmFlags);
}

IOReturn RDNA3Graphics::uvmMapVram(uint32_t h, uint64_t va, uint64_t vramOff, uint64_t size, uint32_t vmFlags)
{
	// the PTE holds the physical address, FB_OFFSET + off (not the MC address), below and above BAR0 alike
	const bool vis = gpuvm::inBoPool(vramOff, size) && vramOff + size <= uvmBoPoolHi_;
	if (!vis && !gpuvm::inHiPool(vramOff, size, uvmHiPoolHi_))
		return kIOReturnBadArgument;
	return uvmMapPieces(h, va, size, true, nullptr, vramOff, vmFlags);
}

IOReturn RDNA3Graphics::uvmUnmap(uint32_t h, uint64_t va, uint64_t size)
{
	IOReturn r = size ? kIOReturnSuccess : kIOReturnBadArgument;
	for (uint64_t o = 0; o < size; o += gpuvm::kMapPiece) {   // every piece is unmapped whatever the one before returned
		const IOReturn x = uvmUnmapPiece(h, va + o, size - o < gpuvm::kMapPiece ? size - o : gpuvm::kMapPiece);
		if (r == kIOReturnSuccess)
			r = x;
	}
	return r;
}

IOReturn RDNA3Graphics::uvmUnmapPiece(uint32_t h, uint64_t va, uint64_t size)
{
	if (!uvmOk_ || !gpuLock_ || !h || h > kMaxVmCtx || (va & 4095) || (size & 4095) || !size)
		return kIOReturnBadArgument;
	IOLockLock(gpuLock_);
	vmt::Ctx &c = vmCtx_[h - 1];
	if (!c.busy) {
		IOLockUnlock(gpuLock_);
		return kIOReturnNotReady;
	}
	if (!pciLinkCheck()) {
		IOLockUnlock(gpuLock_);
		return kIOReturnNotResponding;
	}
	VmEnv e{this, &ptShadow_, uvmVramPhysBase_ + gpuvm::kPtPoolLo,
	        reinterpret_cast<uint8_t *>(bar0_.map->getVirtualAddress() + gpuvm::kPtPoolLo), uvmPtEv_, gSeq_,
	        uvmRetiredLocked(), ptTableThunk};
	const vmt::Park mk = vmt::unmap(e, c, va, size);
	bool flushed = true;
	if (c.hw && !vmFlushTlb(c.hw)) {
		vmt::cancel(e, c, mk);
		flushed = false;
	}
	uvmUnmaps_++;
	IOLockUnlock(gpuLock_);
	// PTEs are cleared either way; without a TLB acknowledgement the caller must not hand the pages back (task 021)
	return flushed ? kIOReturnSuccess : kIOReturnTimeout;
}

bool RDNA3Graphics::uvmCtxFree(uint32_t h, uint64_t lastSeq)
{
	if (!h || h > kMaxVmCtx || !vmCtx_ || !gpuLock_)
		return true;
	if (!pciLinkCheck()) {   // task 046: never idle again; the context and its memory stay, as after a timeout
		uvmCtxRetired_++;
		return false;
	}
	int waited = 0;
	for (; waited < 2000 && uvmRetired() < lastSeq && !pciLinkDead(); waited++)
		IOSleep(1);
	const uint64_t done = uvmRetired();
	IOLockLock(gpuLock_);
	vmt::Ctx &c = vmCtx_[h - 1];
	LOG("uvm: context %u closed: hw VMID %u, last submission %llu, GPU at %llu after %d ms%s", h, c.hw, lastSeq, done,
	    waited, done < lastSeq ? " - NOT IDLE: tables kept, context retired for this boot" : "");
	if (done < lastSeq || pciLinkDead()) {
		uvmCtxRetired_++;
		IOLockUnlock(gpuLock_);
		return false;
	}
	// zero every table the context used (root included), then the VMID's TLB
	for (uint32_t k = 0; k < vmt::kChunks && c.chunk[k] && k * vmt::kChunkPages < c.used; k++) {
		const uint32_t n = c.used - k * vmt::kChunkPages < vmt::kChunkPages ? c.used - k * vmt::kChunkPages : vmt::kChunkPages;
		volatile uint64_t *p = reinterpret_cast<volatile uint64_t *>(c.chunk[k]);
		for (uint32_t o = 0; o < n * 512u; o++)
			p[o] = 0;
	}
	storeFence();
	bool flushed = true;
	if (c.hw) {
		flushed = vmFlushTlb(c.hw);
		hwv_[c.hw - gpuvm::kFirstVmid].ctx = 0;
		c.hw = 0;
	}
	VmEnv e{this, &ptShadow_, uvmVramPhysBase_ + gpuvm::kPtPoolLo,
	        reinterpret_cast<uint8_t *>(bar0_.map->getVirtualAddress() + gpuvm::kPtPoolLo), uvmPtEv_, gSeq_,
	        uvmRetiredLocked(), ptTableThunk};
	vmt::reset(e, c);
	// task 044: chunks past the first few go back to the pool, unless the GPU may still hold walks through them
	for (uint32_t k = gpuvm::kCtxKeepChunks; flushed && k < vmt::kChunks && c.chunk[k]; k++) {
		gpuvm::chunkGive(*ptPool_, (uint32_t)((c.chunkPhys[k] - uvmVramPhysBase_ - gpuvm::kPtPoolLo) / gpuvm::kPtChunkBytes));
		c.chunk[k] = nullptr;
		c.chunkPhys[k] = 0;
	}
	c.used = 1;
	c.busy = false;
	IOLockUnlock(gpuLock_);
	return true;
}

uint64_t RDNA3Graphics::ptTableThunk(RDNA3Graphics *k, vmt::Ctx &c, uint32_t i) { return k->ptTablePhys(c, i); }

// ---------------------------------------------------------------------------------------------------------------
// submission (Vermilion gpuSubmit; ACQUIRE_MEM + IBs + RELEASE_MEM through the 017 ring commit)
// ---------------------------------------------------------------------------------------------------------------

IOReturn RDNA3Graphics::uvmSubmit(uint32_t h, bool gfx, const gpuvm::Ib *ibs, uint32_t n, uint64_t *seqOut,
                                  uint32_t *vmidOut)
{
	if (!uvmOk_ || !gpuLock_ || !h || h > kMaxVmCtx || !ibs || !n || n > 64)
		return kIOReturnBadArgument;
	const uint32_t qi = gfx ? 1 : 0;
	const uint64_t t0 = nowNs();
	IOLockLock(gpuLock_);
	const uint64_t t1 = nowNs();
	UvmQueue &q = uq_[qi];
	if (!uvmOk_ || !q.ready || !vmCtx_[h - 1].busy) {
		IOLockUnlock(gpuLock_);
		return kIOReturnNotReady;
	}
	const uint32_t need = gpuvm::submissionDw(n);
	const uint64_t startW = q.ring->wptr;
	for (int spin = 0;; spin++) {
		const uint64_t f = readQueueFence(qi);
		gpuvm::trackWriteBegin(&trackVer_);
		gpuvm::trackRetire(q.tr, f);
		gpuvm::trackWriteEnd(&trackVer_);
		if (gpuvm::trackHasSpace(q.tr, q.ring->wptr, need, kRingAlign, q.ring->sizeBytes / 4))
			break;
		if (spin == 0)
			uvmSpaceWaits_++;
		if (spin > 40000) {
			IOLockUnlock(gpuLock_);
			return kIOReturnBusy;
		}
		IODelay(50);
	}
	const uint32_t vmid = vmBind(h);
	if (!vmid) {
		IOLockUnlock(gpuLock_);
		return kIOReturnBusy;
	}
	static uint32_t buf[gpuvm::submissionDw(64)];
	const uint64_t seq = gSeq_ + 1;
	const uint32_t k = gpuvm::buildSubmission(buf, gpuvm::submissionDw(64), ibs, n, vmid, !gfx, fbBase_ + q.fenceOff, seq);
	if (!k) {
		IOLockUnlock(gpuLock_);
		return kIOReturnBadArgument;
	}
	// task 046: the flush's register read below also catches a lost link; commit() then writes nothing
	// answer 018 item 5: client writes to VRAM BOs (BAR0, WC) out of the CPU and through the HDP before the CP reads
	// the IB; GTT BOs are snooped (mfence orders them)
	__asm__ volatile("mfence" ::: "memory");
	hdpFlush();
	const int st = gfx11cp::commit(*q.ring, uvmMem(), buf, k);
	if (st != gfx11cp::kOk) {
		uvmSubmitFails_++;
		LOG("uvm: %s submit seq %llu failed: %s", q.ring->name, seq, gfx11cp::statusName(st));
		IOLockUnlock(gpuLock_);
		return kIOReturnIOError;
	}
	gpuvm::trackWriteBegin(&trackVer_);
	__atomic_store_n(&gSeq_, seq, __ATOMIC_RELAXED);
	gpuvm::trackPush(q.tr, seq, q.ring->wptr, vmid);
	gpuvm::trackWriteEnd(&trackVer_);
	hwv_[vmid - gpuvm::kFirstVmid].lastSeq = seq;
	q.lastStart = startW;
	q.lastIbVa = ibs[0].va;
	q.lastCtx = h;
	q.submits++;
	const uint64_t t2 = nowNs();
	submitNsSum_ += t2 - t0;
	submitLockNsSum_ += t1 - t0;
	if (t2 - t0 > submitNsMax_) submitNsMax_ = t2 - t0;
	if (t1 - t0 > submitLockNsMax_) submitLockNsMax_ = t1 - t0;
	IOLockUnlock(gpuLock_);
	*seqOut = seq;
	if (vmidOut) *vmidOut = vmid;
	return kIOReturnSuccess;
}

// ---------------------------------------------------------------------------------------------------------------
// visible VRAM BOs
// ---------------------------------------------------------------------------------------------------------------

bool RDNA3Graphics::uvmVramAlloc(uint64_t size, uint64_t *off)
{
	if (!uvmOk_ || !gpuLock_ || !size || size > uvmBoPoolHi_ - gpuvm::kBoPoolLo)
		return false;
	const uint32_t n = gpuvm::granCount(size);
	IOLockLock(gpuLock_);
	const int32_t g = gpuvm::granAlloc(*gran_, n);
	IOLockUnlock(gpuLock_);
	if (g < 0)
		return false;
	const uint64_t o = gpuvm::granOff((uint32_t)g);
	bool ok = true;
	for (uint64_t z = 0; z < (uint64_t)n * gpuvm::kBoGranule && ok; z += gpuvm::kBoGranule)
		ok = poolZero(o + z, gpuvm::kBoGranule);
	if (!ok || !gpuvm::inBoPool(o, (uint64_t)n * gpuvm::kBoGranule)) {
		IOLockLock(gpuLock_);
		gpuvm::granFree(*gran_, (uint32_t)g, n);
		IOLockUnlock(gpuLock_);
		return false;
	}
	hdpFlush();
	*off = o;
	return true;
}

void RDNA3Graphics::uvmVramFree(uint64_t off, uint64_t size)
{
	if (!gran_ || !gpuLock_ || off < gpuvm::kBoPoolLo || ((off - gpuvm::kBoPoolLo) % gpuvm::kBoGranule))
		return;
	IOLockLock(gpuLock_);
	if (!gpuvm::granFree(*gran_, (uint32_t)((off - gpuvm::kBoPoolLo) / gpuvm::kBoGranule), gpuvm::granCount(size)))
		LOG("uvm: VRAM free of an unallocated range 0x%llx+0x%llx", off, size);
	IOLockUnlock(gpuLock_);
}

// ---------------------------------------------------------------------------------------------------------------
// Hi-VRAM (task 044): [1 GiB, fbSize - 1 GiB), GPU only, zeroed by SDMA0 CONST_FILL in VMID 0
// ---------------------------------------------------------------------------------------------------------------
//
// SDMA0 belongs to this code alone after boot: user clients have no SDMA queue, and the ring stayed enabled and idle.
// Its own lock serializes it, taken per 96 MiB so a large BO does not hold up a small one, and never with gpuLock_.
// GFXOFF is disallowed, and -rdna3-lowpower changes display clocks only; CGCG ends by itself while SDMA0 is busy.
// Coherency: a range is freed only once its last job retired (RELEASE_MEM wrote GL2 back), SDMA writes past GL2, and
// every submission starts with ACQUIRE_MEM 0xC3B1 (GL2 invalidate), so no stale line can hide the zeroes.

int RDNA3Graphics::hiFill(uint64_t off, uint64_t len, uint32_t value)
{
	constexpr uint32_t kBatchTimeoutUs = 2000000;   // 96 MiB takes ~1-3 ms
	const sdma6::FillWindow w{gpuvm::kHiVramLo, uvmHiPoolHi_};
	if (!gpuvm::inHiPool(off, len, uvmHiPoolHi_) || !sdmaLock_)
		return sdma6::kErrRange;
	int st = sdma6::kOk;
	for (uint64_t o = 0; o < len && st == sdma6::kOk; o += sdma6::kFillBatchBytes) {
		const uint32_t n = (uint32_t)(len - o < sdma6::kFillBatchBytes ? len - o : sdma6::kFillBatchBytes);
		IOLockLock(sdmaLock_);
		// a timed-out batch leaves the engine in an unknown state: nothing is queued behind it
		st = hiOk_ ? sdma6::fillBatch(sdmaQ_, w, off + o, n, value, regs::kSdmaFenceVramOffset,
		                              0x5F000000u | (++hiFillSeq_ & 0xFFFFFFu), kBatchTimeoutUs, nullptr)
		           : (int)sdma6::kErrNotRunning;
		if (st != sdma6::kOk && hiOk_) {
			hiOk_ = false;
			LOG("hivram: SDMA0 fill at VRAM 0x%llx+0x%x failed (%s), STATUS 0x%08x: Hi-VRAM allocations stop for this boot",
			    off + o, n, sdma6::statusName(st), rreg32(sdmaQ_.r.statusReg));
		}
		IOLockUnlock(sdmaLock_);
	}
	return st;
}

bool RDNA3Graphics::uvmHiAlloc(uint64_t size, uint64_t *off)
{
	if (!uvmOk_ || !gpuLock_ || !hiOk_ || !size || size > gpuvm::kHiVramMaxHi)
		return false;
	const uint32_t n = (uint32_t)(gpuvm::hiRound(size) / gpuvm::kHiGranule);
	IOLockLock(gpuLock_);
	const int32_t g = gpuvm::hiAlloc(*hiGran_, n);
	IOLockUnlock(gpuLock_);
	if (g < 0) {
		OSIncrementAtomic64(&hiFails_);
		return false;
	}
	const uint64_t o = gpuvm::hiOff((uint32_t)g), len = (uint64_t)n * gpuvm::kHiGranule, t0 = nowNs();
	if (hiFill(o, len, 0) != sdma6::kOk) {
		// the engine may still write here: the range stays allocated for this boot, owned by nobody
		OSAddAtomic64((SInt64)len, &hiQuarantined_);
		OSIncrementAtomic64(&hiFails_);
		return false;
	}
	OSAddAtomic64((SInt64)(nowNs() - t0), &hiZeroNs_);
	OSAddAtomic64((SInt64)len, &hiZeroBytes_);
	OSIncrementAtomic64(&hiAllocs_);
	*off = o;
	return true;
}

void RDNA3Graphics::uvmHiFree(uint64_t off, uint64_t size)
{
	if (!hiGran_ || !gpuLock_ || !gpuvm::inHiPool(off, size, uvmHiPoolHi_) || ((off - gpuvm::kHiVramLo) % gpuvm::kHiGranule))
		return;
	IOLockLock(gpuLock_);
	if (!gpuvm::hiFree(*hiGran_, (uint32_t)((off - gpuvm::kHiVramLo) / gpuvm::kHiGranule),
	                   (uint32_t)(gpuvm::hiRound(size) / gpuvm::kHiGranule)))
		LOG("uvm: Hi-VRAM free of an unallocated range 0x%llx+0x%llx", off, size);
	IOLockUnlock(gpuLock_);
}

// Before any client: a different pattern at 1, 2, 4, 8 and 16 GiB (and the last whole GiB) + 512 MiB, every one read
// back through MM_INDEX only after all were written, so a dropped address bit shows as a wrong value. Each spot is
// 512 MiB into its GiB: even an aliased write would land in the BO pool, still empty. Then zero, and read again.
const char *RDNA3Graphics::hiSelfTest(OSDictionary *d)
{
	constexpr uint64_t kAt = 512 * gpuvm::kMiB;
	constexpr uint32_t kLen = 2 * sdma6::kFillMaxBytes + 4096;   // three packets, the last one short
	uint64_t spots[6];
	uint32_t n = 0;
	for (uint64_t g = 1; g <= 16; g *= 2)
		if (gpuvm::inHiPool(g * gpuvm::kGiB + kAt, kLen, uvmHiPoolHi_)) spots[n++] = g * gpuvm::kGiB + kAt;
	const uint64_t last = (uvmHiPoolHi_ - 1) / gpuvm::kGiB * gpuvm::kGiB + kAt;
	if (gpuvm::inHiPool(last, kLen, uvmHiPoolHi_) && (!n || last != spots[n - 1])) spots[n++] = last;
	dNum(d, "test_spots", n);
	if (!n)
		return "no test spot in the pool";
	const uint32_t at[6] = {0, 4, sdma6::kFillMaxBytes - 4, sdma6::kFillMaxBytes, 2 * sdma6::kFillMaxBytes, kLen - 4};
	uint32_t bad = 0, firstGot = 0;
	uint64_t firstBad = 0;
	const uint64_t t0 = nowNs();
	for (int pass = 0; pass < 2; pass++) {
		for (uint32_t i = 0; i < n; i++)
			if (hiFill(spots[i], kLen, pass ? 0 : 0xA5C30000u + i) != sdma6::kOk)
				return "SDMA0 fill failed";
		for (uint32_t i = 0; i < n; i++)
			for (uint32_t o : at) {
				uint32_t v = 0xDEADDEADu;
				if (!readVramIndirect(spots[i] + o, &v, 4) || v != (pass ? 0 : 0xA5C30000u + i)) {
					if (!bad++) { firstBad = spots[i] + o; firstGot = v; }
				}
			}
	}
	dNum(d, "test_us", (nowNs() - t0) / 1000, 64);
	dNum(d, "test_bad", bad);
	if (bad) {
		dHex(d, "test_first_got", firstGot);
		dNum(d, "test_first_bad_off", firstBad, 64);
		return "fill read-back mismatch";
	}
	// one whole batch, timed: the zeroing rate at this boot's clocks
	const uint64_t t1 = nowNs();
	if (hiFill(gpuvm::kHiVramLo, sdma6::kFillBatchBytes, 0) != sdma6::kOk)
		return "SDMA0 fill failed (96 MiB)";
	dNum(d, "zero_96mib_us", (nowNs() - t1) / 1000, 64);
	if (uvmFaultDw_ && rreg32(uvmFaultDw_))
		return "VM fault during the fill test";
	return nullptr;
}

void RDNA3Graphics::runHiVram()
{
	OSDictionary *d = OSDictionary::withCapacity(16);
	if (!d)
		return;
	const char *err = nullptr;
	const bool off = bootArg("-rdna3-nohivram");
	const uint64_t hi = gpuvm::hiPoolHi(uvmFbSize_, off);
	dNum(d, "fb_size", uvmFbSize_, 64);
	dNum(d, "pool_lo", gpuvm::kHiVramLo, 64);
	dNum(d, "pool_hi", hi, 64);
	if (!uvmOk_ || !gpuLock_)
		err = "skipped: no user VM";
	else if (off)
		err = "skipped (boot-arg -rdna3-nohivram)";
	else if (hi <= gpuvm::kHiVramLo)
		err = "skipped: less than 3 GiB of VRAM";
	else if (hi > (uint64_t)rreg32(regs::kRccConfigMemsize) << 20)
		err = "FB aperture larger than RCC_CONFIG_MEMSIZE";
	else if (!sdmaQ_.running)
		err = "skipped: SDMA0 not running";
	if (!err) {
		sdmaLock_ = IOLockAlloc();
		hiGran_ = static_cast<gpuvm::HiGranules *>(IOMalloc(sizeof(gpuvm::HiGranules)));
		if (!sdmaLock_ || !hiGran_)
			err = "out of memory";
	}
	if (hiGran_)
		gpuvm::hiInit(*hiGran_, gpuvm::kHiVramLo);   // empty until the test passed
	if (!err) {
		// runtime ring writes: stores + HDP flush, without the bring-up read-back (~150 PCIe reads a submission)
		sdmaQ_.m.write = [](void *ctx, uint64_t o, const void *src, uint32_t len) -> bool {
			RDNA3Graphics *g = static_cast<RDNA3Graphics *>(ctx);
			const bool ok = g->vramWrite(o, src, len, false);
			storeFence();
			g->hdpFlush();
			return ok;
		};
		uvmHiPoolHi_ = hi;
		hiOk_ = true;
		err = hiSelfTest(d);
		if (!err && pciLinkDead())
			err = "PCIe link lost";
		if (err) {
			hiOk_ = false;
			uvmHiPoolHi_ = gpuvm::kHiVramLo;
		} else {
			gpuvm::hiInit(*hiGran_, hi);
		}
	}
	dBool(d, "ok", hiOk_);
	dStr(d, "error", err ? err : "none");
	setProperty("RDNA3HiVram", d);
	d->release();
	LOG("hivram: %s, [0x%llx, 0x%llx) %llu MiB", err ? err : "ok", gpuvm::kHiVramLo, uvmHiPoolHi_,
	    (uvmHiPoolHi_ - gpuvm::kHiVramLo) >> 20);
	if (uvmOk_)
		uvmPublish("boot");
}

void RDNA3Graphics::uvmGttAccount(int64_t delta) { OSAddAtomic64(delta, &uvmGttUsed_); }
void RDNA3Graphics::uvmHostAccount(int64_t delta) { OSAddAtomic64(delta, &uvmHostUsed_); }
bool RDNA3Graphics::uvmGttReserve(uint64_t size)
{
	for (;;) {
		const SInt64 cur = uvmGttUsed_;
		if (!gpuvm::gttFits((uint64_t)cur, size)) {
			OSIncrementAtomic64(&uvmGttRefused_);
			return false;
		}
		if (OSCompareAndSwap64((UInt64)cur, (UInt64)cur + size, (volatile UInt64 *)&uvmGttUsed_))
			return true;
	}
}
bool RDNA3Graphics::uvmHostReserve(uint64_t size)
{
	for (;;) {
		const SInt64 cur = uvmHostUsed_;
		if ((uint64_t)cur + size > gpuvm::kHostPinCap || (uint64_t)cur + size < (uint64_t)cur)
			return false;
		if (OSCompareAndSwap64((UInt64)cur, (UInt64)cur + size, (volatile UInt64 *)&uvmHostUsed_))
			return true;
	}
}

// Task 022 (answer 022 D1): the 48 MiB scan-out framebuffer slice [976 MiB, 1 GiB) of BAR0. Not part of any pool, so
// no BO can land there; zeroed here through the write-combined BAR0 mapping (cplayout window 5), then published on the
// IOPCIDevice for PhxAMDFB (VermilionAccel NMX_FB) before the NMXAccel claim. -rdna3-nofb: nothing is published, so
// PhxAMDFB refuses to start and the accelerator stays headless.
void RDNA3Graphics::runFbSlice()
{
	const bool nofb = bootArg("-rdna3-nofb");
	const uint64_t barSize = bar0_.map ? bar0_.size : 0;
	const char *st = "disabled:-rdna3-nofb";
	if (!nofb && !gpuvm::fbSliceAllowed(uvmOk_, barSize, false)) {
		st = uvmOk_ ? "disabled:bar0-too-small" : "not-ready";
	} else if (!nofb) {
		const int ws = cplayout::checkCpuWrite(gpuvm::kFbLo, (uint32_t)gpuvm::kFbSize, barSize, true);
		if (ws != cplayout::kWinOk || !gpuvm::inFb(gpuvm::kFbLo, gpuvm::kFbSize) ||
		    !gpuvm::poolRangeSafe(gpuvm::kFbLo, gpuvm::kFbSize)) {
			vramWriteRefused_++;
			LOG("FB SLICE WRITE REFUSED (%s)", cplayout::winStatusName(ws));
			st = "refused";
		} else {
			volatile uint64_t *p = reinterpret_cast<volatile uint64_t *>(bar0_.map->getVirtualAddress() + gpuvm::kFbLo);
			bool alive = true;
			for (uint64_t i = 0; i < gpuvm::kFbSize / 8 && alive; i++) {
				if (i % 8192 == 0 && !(alive = pciLinkCheck()))   // task 046: every 64 KiB
					break;
				p[i] = 0;
			}
			storeFence();
			if (alive) {
				pci_->setProperty("rdna3-fb-phys", bar0_.phys + gpuvm::kFbLo, 64);
				pci_->setProperty("rdna3-fb-offset", gpuvm::kFbLo, 64);
				pci_->setProperty("rdna3-fb-size", gpuvm::kFbSize, 64);
				fbOk_ = true;
			}
			st = alive ? "published" : "pcie-link-lost";
		}
	}
	if (OSDictionary *d = OSDictionary::withCapacity(4)) {
		dStr(d, "state", st);
		dNum(d, "offset", gpuvm::kFbLo, 64);
		dNum(d, "size", gpuvm::kFbSize, 64);
		dNum(d, "phys", fbOk_ ? bar0_.phys + gpuvm::kFbLo : 0, 64);
		setProperty("RDNA3Fb", d);
		d->release();
	}
	LOG("fb slice: %s (BAR0 +0x%llx, %llu MiB)", st, gpuvm::kFbLo, gpuvm::kFbSize >> 20);
}

IOReturn RDNA3Graphics::uvmFbRead(uint64_t off, uint64_t len, IOMemoryDescriptor *dst)
{
	if (pciLinkDead())
		return kIOReturnNotResponding;
	if (!fbOk_ || !bar0_.map || !dst || !gpuvm::fbReadCheck(off, len, gpuvm::kFbSize) || dst->getLength() < len)
		return kIOReturnBadArgument;
	const void *src = reinterpret_cast<const void *>(bar0_.map->getVirtualAddress() + gpuvm::kFbLo + off);
	if (dst->writeBytes(0, src, len) != len)
		return kIOReturnIOError;
	OSIncrementAtomic64(&fbReads_);
	return kIOReturnSuccess;
}

// Task 021 (answer 021 D3): hand the IOPCIDevice to VermilionAccel's NMXAccel (IOPropertyMatch nmxgpu-claimed = true)
// only once the user VM is up, unless -rdna3-noaccel / -rdna3-novm / -rdna3-nouc (-rdna3-nocp leaves uvmOk_ false).
void RDNA3Graphics::runAccelClaim()
{
	const bool novm = bootArg("-rdna3-novm"), nouc = bootArg("-rdna3-nouc"), noaccel = bootArg("-rdna3-noaccel");
	const char *st;
	if (!pci_) {
		st = "not-ready";
	} else if (gpuvm::accelClaimAllowed(uvmOk_, novm, nouc, noaccel)) {
		pci_->setProperty("nmxgpu-claimed", kOSBooleanTrue);
		accelClaimed_ = true;
		pci_->registerService();
		st = "claimed";
	} else {
		st = noaccel ? "disabled:-rdna3-noaccel" : novm ? "disabled:-rdna3-novm" : nouc ? "disabled:-rdna3-nouc"
		                                                                                : "not-ready";
	}
	setProperty("RDNA3AccelClaim", st);
	LOG("accel claim: %s", st);
}

// ---------------------------------------------------------------------------------------------------------------
// QUERYINFO / READREGS / stats
// ---------------------------------------------------------------------------------------------------------------

void RDNA3Graphics::uvmFillInfo(phxn_info *inf)
{
	inf->gb_addr_config = uvmGbAddrConfig_;
	inf->gc_version = (11u << 16) | (0u << 8) | 0u;   // IP discovery GC 11.0.0
	inf->ring_size_dw = cplayout::kRingSize / 4;
	inf->max_ibs = PHXN_MAX_IBS;
	const uint64_t visTotal = uvmBoPoolHi_ - gpuvm::kBoPoolLo;
	uint64_t ptUsed = 0;
	if (gpuLock_) IOLockLock(gpuLock_);
	const uint64_t visUsed = gran_ ? (uint64_t)gran_->used * gpuvm::kBoGranule : 0;
	if (vmCtx_)
		for (uint32_t i = 0; i < kMaxVmCtx; i++)
			if (vmCtx_[i].busy) ptUsed += (uint64_t)vmCtx_[i].used * 4096;
	// task 044: after a fill timeout the pool stays advertised (budgets keep their size) with nothing free
	const uint64_t hiTotal = hiGran_ ? (uint64_t)hiGran_->total * gpuvm::kHiGranule : 0;
	const uint64_t hiFree = hiGran_ && hiOk_ ? hiTotal - (uint64_t)hiGran_->used * gpuvm::kHiGranule : 0;
	if (gpuLock_) IOLockUnlock(gpuLock_);
	// granules beyond the BAR0 end are marked used at boot: subtract them
	uint64_t beyond = 0;
	for (uint32_t g = 0; g < gpuvm::kBoGranules; g++)
		if (gpuvm::granOff(g) + gpuvm::kBoGranule > uvmBoPoolHi_) beyond += gpuvm::kBoGranule;
	inf->vram_vis_total = visTotal;
	inf->vram_vis_free = visTotal + beyond - visUsed;
	inf->vram_hi_total = hiTotal;
	inf->vram_hi_free = hiFree;
	inf->gtt_cap = gpuvm::kGttCap;
	inf->gtt_used = uvmGttUsed();
	inf->gtt_max_bo = gpuvm::kGttMaxBo;
	inf->pt_cap = (uint64_t)gpuvm::kPtTables * 4096;
	inf->pt_used = ptUsed;
	inf->va_low_first = gpuvm::kVaLowFirst;
	inf->va_low_last = gpuvm::kVaLowLast;
	inf->va_high_first = gpuvm::kVaHighFirst;
	inf->va_high_last = gpuvm::kVaHighLast;
	inf->max_bos = PHXN_MAX_BOS;
	inf->fence_slots = PHXN_FENCE_SLOTS;
	inf->flags = PHXN_INFO_NATIVE_BOOT | (uvmFaultDw_ && rreg32(uvmFaultDw_) ? PHXN_INFO_HUNG : 0u) |
	             (vcnReady() ? PHXN_INFO_VCN : 0u);
}

// READREGS: admin only (IOAccelRDNA3NativeClient) and only these read-only dwords.
IOReturn RDNA3Graphics::uvmReadRegs(uint32_t first, uint32_t count, uint32_t *out)
{
	if (!uvmOk_)
		return kIOReturnNotReady;
	const uint32_t allowed[] = {uvmGrbmStatusDw_, uvmCpStatDw_, uvmRlcStatDw_, uvmFaultCntlDw_, uvmFaultDw_,
	                            uvmDw_[4] /* FAULT_ADDR_LO32 */, uvmDw_[5] /* FAULT_ADDR_HI32 */, uvmDw_[9] /* GB_ADDR_CONFIG */,
	                            uvmDw_[3] /* GCVM_L2_STATUS */,
	                            // task 031: MMVM_L2_PROTECTION_FAULT_STATUS / ADDR_LO32 / ADDR_HI32 (0 unless -rdna3-vcn)
	                            mmRegs_.faultStatus, mmRegs_.faultAddrLo, mmRegs_.faultAddrHi};
	for (uint32_t i = 0; i < count; i++) {
		bool ok = gpuvm::tscWindow(tscUpperDw_, first + i, 1);
		for (uint32_t a : allowed) ok |= a && a == first + i;
		if (!ok)
			return kIOReturnNotPermitted;
	}
	for (uint32_t i = 0; i < count; i++)
		out[i] = rreg32(first + i);
	return kIOReturnSuccess;
}

bool RDNA3Graphics::uvmTscWindow(uint64_t first, uint64_t count) const
{
	return uvmOk_ && gpuvm::tscWindow(tscUpperDw_, first, count);
}

uint32_t RDNA3Graphics::uvmFaultStatus(uint32_t *addrLo, uint32_t *addrHi)
{
	if (!uvmFaultDw_)
		return 0xFFFFFFFFu;
	if (addrLo) *addrLo = rreg32(uvmDw_[4]);
	if (addrHi) *addrHi = rreg32(uvmDw_[5]);
	return rreg32(uvmFaultDw_);
}

void RDNA3Graphics::uvmClientEvent(int what)
{
	switch (what) {
	case 0: OSIncrementAtomic(&uvmClientsOpened_); OSIncrementAtomic(&uvmClients_); break;
	case 1: OSIncrementAtomic(&uvmClientsClosed_); OSDecrementAtomic(&uvmClients_); break;
	case 2: OSIncrementAtomic(&uvmLeaks_); break;
	default: OSIncrementAtomic(&uvmRefused_); break;
	}
}

void RDNA3Graphics::uvmTableFull(bool maps, uint32_t live)
{
	const uint32_t n = (uint32_t)OSIncrementAtomic(maps ? &uvmMapsFull_ : &uvmBosFull_) + 1;
	if (n & (n - 1))
		return;
	LOG("uc: a client's %s table is full (%u live): allocation refused, %u time(s) so far", maps ? "GPU mapping" : "BO",
	    live, n);
	uvmPublish(maps ? "map table full" : "BO table full");
}

void RDNA3Graphics::uvmTableHigh(bool maps, uint32_t live)
{
	volatile UInt32 *hw = maps ? &uvmMapsHigh_ : &uvmBosHigh_;
	for (UInt32 was = *hw; live > was; was = *hw)
		if (OSCompareAndSwap(was, live, hw)) {
			if (live >= 1024 && !(live & (live - 1)))   // 1024, 2048, 4096: the ioreg copy is otherwise as old as the last close
				uvmPublish(maps ? "maps high water" : "BOs high water");
			break;
		}
}

void RDNA3Graphics::uvmPublish(const char *when)
{
	if (!uvmOk_ || !gpuLock_)
		return;
	OSDictionary *d = OSDictionary::withCapacity(48);
	if (!d)
		return;
	uint32_t fa[2] = {0, 0};
	const uint32_t fault = uvmFaultStatus(&fa[0], &fa[1]);
	IOLockLock(gpuLock_);
	const uint64_t emitted = gSeq_, retired = uvmRetiredLocked();
	uint32_t live = 0, tables = 0;
	uint32_t hw[gpuvm::kNumVmids];
	for (uint32_t i = 0; i < kMaxVmCtx; i++)
		if (vmCtx_[i].busy) { live++; tables += vmCtx_[i].used; }
	for (uint32_t i = 0; i < gpuvm::kNumVmids; i++) hw[i] = hwv_[i].ctx;
	const uint32_t granUsed = gran_->used, granHigh = gran_->highWater, chunks = ptPool_->next - ptPool_->freeN, ctxHigh = uvmCtxHigh_;
	const uint32_t chunksHigh = ptPool_->next;
	const uint64_t hiTotal = hiGran_ ? (uint64_t)hiGran_->total * gpuvm::kHiGranule : 0;
	const uint64_t hiUsed = hiGran_ ? (uint64_t)hiGran_->used * gpuvm::kHiGranule : 0;
	const uint64_t hiHigh = hiGran_ ? (uint64_t)hiGran_->highWater * gpuvm::kHiGranule : 0;
	const uint32_t kcqSubmits = uq_[0].submits, kgqSubmits = uq_[1].submits;
	const uint64_t kcqW = kcqRing_.wptr, kgqW = kgqRing_.wptr;
	const uint64_t subNs = submitNsSum_, subMax = submitNsMax_, subLock = submitLockNsSum_, subLockMax = submitLockNsMax_;
	uint32_t cntlAfter[8];
	for (int i = 0; i < 8; i++) cntlAfter[i] = uvmCtxCntlAfter_[i];
	IOLockUnlock(gpuLock_);
	dStr(d, "when", when);
	dNum(d, "seq_emitted", emitted, 64);
	dNum(d, "seq_retired", retired, 64);
	dNum(d, "kcq_submits", kcqSubmits);
	dNum(d, "kgq_submits", kgqSubmits);
	dNum(d, "submit_us_sum", subNs / 1000, 64);   // task 039: user-queue submissions, entry to exit (lock wait included)
	dNum(d, "submit_us_max", subMax / 1000, 64);
	dNum(d, "submit_wait_lock_us_sum", subLock / 1000, 64);
	dNum(d, "submit_wait_lock_us_max", subLockMax / 1000, 64);
	dBool(d, "ring_verify", ringVerify_);
	dBool(d, "fence_bar0_ok", fenceBar0Ok_);
	dNum(d, "fence_bar0_reads", (uint64_t)fenceBar0Reads_, 64);
	dNum(d, "fence_bar0_bad", (uint64_t)fenceBar0Bad_, 64);
	dNum(d, "fence_locked_reads", (uint64_t)fenceLockedReads_, 64);
	dNum(d, "kcq_wptr", kcqW, 64);
	dNum(d, "kgq_wptr", kgqW, 64);
	dNum(d, "contexts_live", live);
	dNum(d, "contexts_high_water", ctxHigh);
	dNum(d, "max_contexts", kMaxVmCtx);
	dNum(d, "pt_tables_live", tables);
	dNum(d, "pt_chunks_allocated", chunks);
	dNum(d, "pt_chunks_high_water", chunksHigh);
	dNum(d, "pt_chunks_total", gpuvm::kPtChunks);
	dBool(d, "vram_hi_ok", hiOk_);
	dNum(d, "vram_hi_total", hiTotal, 64);
	dNum(d, "vram_hi_used", hiUsed, 64);
	dNum(d, "vram_hi_high_water", hiHigh, 64);
	dNum(d, "vram_hi_allocs", (uint64_t)hiAllocs_, 64);
	dNum(d, "vram_hi_fails", (uint64_t)hiFails_, 64);
	dNum(d, "vram_hi_zero_us_sum", (uint64_t)hiZeroNs_ / 1000, 64);
	dNum(d, "vram_hi_zero_bytes", (uint64_t)hiZeroBytes_, 64);
	dNum(d, "vram_hi_quarantined", (uint64_t)hiQuarantined_, 64);
	dNum(d, "vram_granules_used", granUsed);
	dNum(d, "vram_granules_high_water", granHigh);
	dNum(d, "gtt_used", uvmGttUsed(), 64);
	dNum(d, "gtt_cap", gpuvm::kGttCap, 64);
	dNum(d, "gtt_refused", (uint64_t)uvmGttRefused_, 64);
	dNum(d, "vis_to_gtt_fallbacks", (uint64_t)uvmVisSpills_, 64);
	dNum(d, "surf_gpu_marks", (uint64_t)uvmSurfMarks_, 64);
	dNum(d, "surf_gpu_mark_fails", (uint64_t)uvmSurfMarkFails_, 64);
	dNum(d, "host_pinned_bytes", uvmHostUsed(), 64);
	dNum(d, "host_pinned_max", gpuvm::kHostPinCap, 64);
	dNum(d, "fb_reads", (uint64_t)fbReads_, 64);
	dArr(d, "vmid_owner", hw, gpuvm::kNumVmids);
	dArr(d, "ctx_cntl_after_bind", cntlAfter + gpuvm::kFirstVmid, gpuvm::kNumVmids);
	dNum(d, "clients_live", (uint32_t)uvmClients_);
	dNum(d, "clients_opened", (uint32_t)uvmClientsOpened_);
	dNum(d, "clients_closed", (uint32_t)uvmClientsClosed_);
	dNum(d, "client_leaks", (uint32_t)uvmLeaks_);
	dNum(d, "client_refused", (uint32_t)uvmRefused_);
	dNum(d, "ctx_retired_not_idle", uvmCtxRetired_);
	dNum(d, "ctx_alloc_failures", uvmCtxFull_);
	dNum(d, "vm_reg_writes", uvmRegWrites_);
	dNum(d, "tlb_flushes", uvmTlbFlushes_);
	dNum(d, "tlb_timeouts", uvmTlbTimeouts_);
	dNum(d, "tlb_max_us", uvmTlbMaxUs_);
	dNum(d, "binds", uvmBinds_);
	dNum(d, "vmid_steals", uvmSteals_);
	dNum(d, "bind_timeouts", uvmBindTimeouts_);
	dNum(d, "maps", uvmMaps_);
	dNum(d, "unmaps", uvmUnmaps_);
	dNum(d, "map_fails", uvmMapFails_);
	dNum(d, "map_table_full", (uint32_t)uvmMapsFull_);   // task 048: refusals, all clients
	dNum(d, "bo_table_full", (uint32_t)uvmBosFull_);
	dNum(d, "maps_high_water", uvmMapsHigh_);            // the most live entries one client ever had
	dNum(d, "maps_max", gpuvm::kMaxMaps);
	dNum(d, "bos_high_water", uvmBosHigh_);
	dNum(d, "bos_max", PHXN_MAX_BOS - 1);
	dNum(d, "ring_space_waits", uvmSpaceWaits_);
	dNum(d, "submit_fails", uvmSubmitFails_);
	dNum(d, "pool_write_refused", uvmPoolRefused_);
	dArr(d, "pt_events", uvmPtEv_, vmt::EvCount);
	dHex(d, "GCVM_L2_PROTECTION_FAULT_STATUS", fault);
	dHex(d, "GCVM_L2_PROTECTION_FAULT_ADDR_LO32", fa[0]);
	dHex(d, "GCVM_L2_PROTECTION_FAULT_ADDR_HI32", fa[1]);
	dHex(d, "GRBM_STATUS", rreg32(uvmGrbmStatusDw_));
	dHex(d, "CP_STAT", rreg32(uvmCpStatDw_));
	dNum(d, "allowlist_used", wrAllowN_);
	dNum(d, "refused_writes", refusedWrites_);
	setProperty("RDNA3UserVm", d);
	d->release();
	if (vcnWanted_)   // task 031: the VCN / MMHUB counters (vcn_submits, mmhub_flushes, ...) refresh with the user VM
		vcnPublish(when);
}

// ---------------------------------------------------------------------------------------------------------------
// stall diagnostics: register reads and VRAM reads through MM_INDEX only (no register or memory write)
// ---------------------------------------------------------------------------------------------------------------

void RDNA3Graphics::uvmDiag(const char *why)
{
	if (!uvmOk_ || !gpuLock_ || !OSCompareAndSwap(0, 1, &diagDone_))
		return;
	OSDictionary *d = OSDictionary::withCapacity(48);
	if (!d)
		return;
	dStr(d, "why", why);
	IOLockLock(gpuLock_);
	const unsigned nplain = regs::kDiagRegCount - regs::kDiagHeaderDumps;
	for (unsigned i = 0; i < nplain; i++) {
		const uint32_t v = rreg32(diagDw_[i]);
		dHex(d, regs::kDiagRegDefs[i].name, v);
		LOG("diag: %-24s 0x%08x", regs::kDiagRegDefs[i].name, v);
	}
	for (unsigned i = nplain; i < regs::kDiagRegCount; i++) {
		uint32_t h[regs::kDiagHeaderReads];
		for (unsigned j = 0; j < regs::kDiagHeaderReads; j++) h[j] = rreg32(diagDw_[i]);
		dArr(d, regs::kDiagRegDefs[i].name, h, regs::kDiagHeaderReads);
		LOG("diag: %s %08x %08x %08x %08x %08x %08x %08x %08x", regs::kDiagRegDefs[i].name, h[0], h[1], h[2], h[3], h[4],
		    h[5], h[6], h[7]);
	}
	dHex(d, "GRBM_STATUS", rreg32(uvmGrbmStatusDw_));
	dHex(d, "GCVM_L2_STATUS", rreg32(uvmDw_[3]));
	dHex(d, "FAULT_STATUS", rreg32(uvmFaultDw_));
	for (uint32_t qi = 0; qi < 2; qi++) {
		UvmQueue &q = uq_[qi];
		if (!q.ready) continue;
		const char *qn = qi ? "kgq" : "kcq";
		uint32_t wb[16] = {};
		readVramIndirect(q.ring->wbOff, wb, sizeof(wb));
		const uint32_t ringDw = q.ring->sizeBytes / 4;
		uint32_t rd[24] = {};
		for (uint32_t i = 0; i < 24; i++)
			readVramIndirect(q.ring->ringOff + ((q.lastStart + i) % ringDw) * 4, &rd[i], 4);
		char key[40];
		snprintf(key, sizeof(key), "%s_wb", qn);
		dArr(d, key, wb, 16);
		snprintf(key, sizeof(key), "%s_ring_at_last", qn);
		dArr(d, key, rd, 24);
		LOG("diag: %s wptr %llu last start %llu submits %u; wb rptr %u wptr-shadow 0x%x_%08x fence 0x%x_%08x client 0x%x_%08x",
		    qn, q.ring->wptr, q.lastStart, q.submits, wb[0], wb[5], wb[4], wb[9], wb[8], wb[13], wb[12]);
		LOG("diag: %s ring@%llu: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x",
		    qn, q.lastStart % ringDw, rd[0], rd[1], rd[2], rd[3], rd[4], rd[5], rd[6], rd[7], rd[8], rd[9], rd[10], rd[11],
		    rd[12], rd[13], rd[14], rd[15], rd[16], rd[17], rd[18], rd[19]);
		// the GPU's view of the last IB's first page: walk the context's tables as stored in VRAM
		if (q.lastCtx && q.lastCtx <= kMaxVmCtx) {
			vmt::Ctx &c = vmCtx_[q.lastCtx - 1];
			uint64_t tbl = c.phys, ent = 0, walk[4] = {};
			const uint64_t va = q.lastIbVa & gpuvm::kVaMask;
			int lvl = 0;
			for (int shift = 39; shift >= 12; shift -= 9, lvl++) {
				const uint64_t off = (tbl & gpuvm::kPteAddrMask) - uvmVramPhysBase_ + ((va >> shift) & 511) * 8;
				uint32_t e2[2] = {};
				readVramIndirect(off, e2, 8);
				ent = (uint64_t)e2[1] << 32 | e2[0];
				walk[lvl] = ent;
				if (!(ent & 1)) break;
				tbl = ent;
			}
			snprintf(key, sizeof(key), "%s_walk", qn);
			OSArray *a = OSArray::withCapacity(4);
			if (a) {
				for (int i = 0; i < 4; i++)
					if (OSNumber *x = OSNumber::withNumber(walk[i], 64)) { a->setObject(x); x->release(); }
				d->setObject(key, a);
				a->release();
			}
			LOG("diag: %s ctx %u VMID %u root 0x%llx IB va 0x%llx: PDB2 0x%llx PDB1 0x%llx PDB0 0x%llx PTE 0x%llx", qn,
			    q.lastCtx, c.hw, c.phys, va, walk[0], walk[1], walk[2], walk[3]);
		}
	}
	for (uint32_t v = gpuvm::kFirstVmid; v < gpuvm::kFirstVmid + 2; v++) {
		const uint32_t *o = &vmidRegs_[v].cntl;
		uint32_t rv[gpuvm::kVmidRegCount];
		for (unsigned j = 0; j < gpuvm::kVmidRegCount; j++) rv[j] = rreg32(o[j]);
		char key[24];
		snprintf(key, sizeof(key), "vmid%u_regs", v);
		dArr(d, key, rv, gpuvm::kVmidRegCount);
		LOG("diag: VMID %u CNTL 0x%08x BASE 0x%08x_%08x START 0x%x_%08x END 0x%x_%08x", v, rv[0], rv[2], rv[1], rv[4], rv[3],
		    rv[6], rv[5]);
	}
	IOLockUnlock(gpuLock_);
	setProperty("RDNA3UserVmDiag", d);
	d->release();
}

// ---------------------------------------------------------------------------------------------------------------
// GC hub enable (answer 018-2, Option A): the gfxhub_v3_0_gart_enable subset that turns on translation for VMIDs > 0.
// Context 0 stays disabled: all VMID 0 traffic is inside the system aperture (= FB), physical under mode 3.
// ---------------------------------------------------------------------------------------------------------------

const char *RDNA3Graphics::uvmHubEnable(OSDictionary *d, const gfxhub3::Regs &hr)
{
	using namespace gpuvm;
	gfx11cp::Ctx &c = cp_;
	uint32_t idDw[kIdentityRegs];
	bool ok = true;
	for (uint32_t i = 0; i < kIdentityRegs; i++)
		ok &= resolve(*regs_, hwid::kGc, 0, kIdentityLocal0 + i, kIdentityLocal0 + i + kGoldenGcBase0, &idDw[i]);
	if (!ok)
		return "identity aperture offset check failed";
	// 1. fault default page (upstream dummy_page_addr): wired, zeroed, physically contiguous 4 KiB system page
	faultPage_ = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryPhysicallyContiguous, 4096, 4096);
	if (!faultPage_ || faultPage_->prepare() != kIOReturnSuccess) {
		if (faultPage_) faultPage_->release();
		faultPage_ = nullptr;
		return "fault default page allocation failed";
	}
	bzero(faultPage_->getBytesNoCopy(), 4096);
	IOByteCount segLen = 0;
	faultPagePa_ = faultPage_->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	if (!faultPagePa_ || (faultPagePa_ & 4095) || segLen < 4096)
		return "fault default page has no usable physical address";
	// system-aperture default page in the arena (zeroed)
	const gfx11cp::Mem m = cpMem();
	if (!m.zero(m.ctx, cplayout::kSysDefaultPage, cplayout::kPage))
		return "system-aperture default page zero failed";
	const uint64_t sysDefPa = uvmVramPhysBase_ + cplayout::kSysDefaultPage;

	struct W { const char *name; uint32_t dw; uint32_t value; bool rmwCheck; };
	const uint32_t tlb0 = rreg32(hr.mxL1TlbCntl), l20 = rreg32(hr.l2Cntl);
	W w[] = {
		{"GCMC_VM_MX_L1_TLB_CNTL", hr.mxL1TlbCntl, hubTlbCntl(tlb0), true},
		{"GCVM_L2_CNTL", hr.l2Cntl, hubL2Cntl(l20, true), true},
		{"GCVM_L2_CNTL2", hr.l2Cntl2, kL2Cntl2Invalidate, false},   // trigger bits
		{"GCVM_L2_CNTL3", hr.l2Cntl3, kL2Cntl3, true},
		{"GCVM_L2_CNTL4", hr.l2Cntl4, kL2Cntl4, true},
		{"GCVM_L2_CNTL5", hr.l2Cntl5, kL2Cntl5, true},
		{"IDENTITY_APERTURE_LOW_LO32", idDw[0], kIdentityValue[0], true},
		{"IDENTITY_APERTURE_LOW_HI32", idDw[1], kIdentityValue[1], true},
		{"IDENTITY_APERTURE_HIGH_LO32", idDw[2], kIdentityValue[2], true},
		{"IDENTITY_APERTURE_HIGH_HI32", idDw[3], kIdentityValue[3], true},
		{"IDENTITY_PHYSICAL_OFFSET_LO32", idDw[4], kIdentityValue[4], true},
		{"IDENTITY_PHYSICAL_OFFSET_HI32", idDw[5], kIdentityValue[5], true},
		{"PROTECTION_FAULT_DEFAULT_ADDR_LO32", uvmDw_[6], (uint32_t)(faultPagePa_ >> 12), true},
		{"PROTECTION_FAULT_DEFAULT_ADDR_HI32", uvmDw_[7], (uint32_t)(faultPagePa_ >> 44), true},
		{"SYSTEM_APERTURE_DEFAULT_ADDR_LSB", hr.sysDefaultLsb, (uint32_t)(sysDefPa >> 12), true},
		{"SYSTEM_APERTURE_DEFAULT_ADDR_MSB", hr.sysDefaultMsb, (uint32_t)(sysDefPa >> 44), true},
	};
	constexpr unsigned kN = sizeof(w) / sizeof(w[0]);
	static_assert(kN <= sizeof(hubBefore_) / sizeof(hubBefore_[0]), "hubBefore_");
	// ordering as gfxhub_v3_0_gart_enable: tlb, cache, (system domain: skipped), identity; the default pages first so
	// no fault is ever redirected to offset 0
	const unsigned order[kN] = {12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
	const uint32_t writes0 = c.writes;
	c.budget = c.writes + kN;
	c.overBudget = false;
	uint32_t written = 0;
	for (unsigned k = 0; k < kN; k++) {
		const W &x = w[order[k]];
		hubBefore_[order[k]] = rreg32(x.dw);
		if (x.rmwCheck && hubBefore_[order[k]] == x.value) {   // already right: no write
			hubAfter_[order[k]] = hubBefore_[order[k]];
			continue;
		}
		if (!allowWrite(x.dw))
			return "write allowlist full (hub enable)";
		gfx11cp::wr(c, x.dw, x.value);
		written++;
		hubAfter_[order[k]] = rreg32(x.dw);
		LOG("uvm: hub %-36s 0x%08x -> 0x%08x (read 0x%08x)", x.name, hubBefore_[order[k]], x.value, hubAfter_[order[k]]);
		if (x.rmwCheck && hubAfter_[order[k]] != x.value)
			return "hub enable readback mismatch";
	}
	uvmHubWrites_ = c.writes - writes0;
	if (c.overBudget)
		return "hub enable writes over budget";
	OSDictionary *h = OSDictionary::withCapacity(kN);
	if (h) {
		for (unsigned i = 0; i < kN; i++) {
			const uint32_t ba[2] = {hubBefore_[i], hubAfter_[i]};
			dArr(h, w[i].name, ba, 2);
		}
		dNum(h, "writes", written);
		dNum(h, "fault_page_pa", faultPagePa_, 64);
		dNum(h, "sys_default_page_vram", cplayout::kSysDefaultPage, 64);
		d->setObject("hub_enable", h);
		h->release();
	}
	LOG("uvm: GC hub enabled (%u writes): MX_L1_TLB 0x%08x L2_CNTL 0x%08x CNTL3 0x%08x CNTL4 0x%08x, fault page PA 0x%llx, "
	    "system default page VRAM 0x%llx",
	    written, rreg32(hr.mxL1TlbCntl), rreg32(hr.l2Cntl), rreg32(hr.l2Cntl3), rreg32(hr.l2Cntl4), faultPagePa_,
	    (unsigned long long)cplayout::kSysDefaultPage);
	if (rreg32(uvmFaultDw_))
		return "VM fault right after the hub enable";
	return nullptr;
}

// VMID 0 RELEASE_MEM-only fence on KCQ0 / KGQ0 after the hub enable (answer 018-2 item 1.5): VMID 0 must still work.
const char *RDNA3Graphics::uvmGuardFence(OSDictionary *d)
{
	const gfx11cp::Mem m = cpMem();
	gfx11cp::Ring *rings[2] = {&kcqRing_, &kgqRing_};
	const bool ready[2] = {cpKcqOk_, cpKgqOk_};
	uint32_t us[2] = {0, 0};
	// task 039: the BAR0 read of the client fence must follow the GPU's writes: 0 before the RELEASE_MEM (read once so
	// that anything that could cache it has), then the value the indirect read returned, on every ready queue
	bar0Va_ = bar0_.map ? bar0_.map->getVirtualAddress() : 0;
	bool barOk = bar0Va_ && (ready[0] || ready[1]);
	uint32_t barSeen[4] = {0, 0, 0, 0};
	for (int i = 0; i < 2; i++) {
		if (!ready[i])
			continue;
		const uint64_t off = rings[i]->wbOff + kClientFenceOff, zero = 0;
		if ((off & 7) || off + 8 > bar0_.size)
			barOk = false;
		const uint64_t want = 0x6A7D0000ull | (uint64_t)(i + 1);
		if (!m.write(m.ctx, off, &zero, 8))
			return "guard fence slot write failed";
		const uint64_t before = barOk ? readFenceBar0(off) : 0;
		uint32_t pk[gpuvm::kReleaseMemDw];
		const uint32_t n = gpuvm::buildReleaseMemFence(pk, fbBase_ + off, want);
		__asm__ volatile("mfence" ::: "memory");
		hdpFlush();
		const int st = gfx11cp::commit(*rings[i], m, pk, n);
		if (st != gfx11cp::kOk)
			return "guard fence commit failed";
		uint64_t got = 0;
		for (;;) {
			uint32_t v[2] = {0, 0};
			readVramIndirect(off, v, 8);
			got = (uint64_t)v[1] << 32 | v[0];
			if (got == want || us[i] >= 100000)
				break;
			IODelay(10);
			us[i] += 10;
		}
		LOG("uvm: VMID 0 guard fence %s: 0x%llx (want 0x%llx) after %u us, wptr %llu", i ? "KGQ0" : "KCQ0", got, want, us[i],
		    rings[i]->wptr);
		if (got != want)
			return i ? "VMID 0 guard fence on KGQ0 did not retire (hub enable)" : "VMID 0 guard fence on KCQ0 did not retire (hub enable)";
		const uint64_t after = barOk ? readFenceBar0(off) : 0;
		if (before != 0 || after != got)
			barOk = false;
		barSeen[2 * i] = (uint32_t)before;
		barSeen[2 * i + 1] = (uint32_t)after;
		LOG("uvm: %s client fence through BAR0: 0x%llx before, 0x%llx after (indirect 0x%llx)", i ? "KGQ0" : "KCQ0", before,
		    after, got);
	}
	dArr(d, "guard_fence_us", us, 2);
	dArr(d, "fence_bar0_seen", barSeen, 4);
	fenceBar0Test_ = barOk;
	return nullptr;
}
