// SPDX-License-Identifier: MIT
// RDNA3Graphics — MMHUB 3.0.0 user VM for VCN (task 031, freestanding C++17, no allocation).
//
// The MMHUB is the memory hub VCN (and DCN) use. Until task 031 nothing in RDNA3Graphics wrote it: VCN0's kernel ring
// uses VMID 0 (MC addresses in the FB aperture, no page table), user VCN IBs use the client's user VMID 1..7 with the
// same page-table root as GFXHUB. This module is the MMHUB half of that:
//   enable()     mmhub_v3_0_gart_enable() minus the GART (CONTEXT0 stays as the firmware left it, like our GFXHUB):
//                default pages, MX_L1_TLB_CNTL, L2_CNTL..5, identity aperture off, invalidation ranges; every value the
//                same as our proven GFXHUB enable (gpuvm.hpp hubTlbCntl / hubL2Cntl / kL2Cntl3..5 — the MMHUB field
//                masks are identical, host-tested against mmhub_3_0_0_sh_mask.h). Original values are saved.
//   programVmid() mmhub_v3_0_setup_vmid_config for one user VMID 1..7: root PDE, start / end, CONTEXT1_CNTL RMW =
//                gpuvm::ctxCntl() (fields end at bit 22, identical layout to GCVM_CONTEXT1_CNTL).
//   flush()      gmc_v11_0_flush_gpu_tlb MMIO path on MMHUB engine 17 WITHOUT the invalidation semaphore (Director
//                answer 031 Q1(a)): REQ, bounded ACK wait, one retry; then Linux's private invalidation
//                (MMVM_L2_BANK_SELECT_RESERVED_CID2 bit 25 RSERVED_CACHE_PRIVATE_INVALIDATION, write + read back).
//   restore()    contexts 1..7 back to their saved values first, then the hub registers in reverse order and an L2/TLB
//                invalidate trigger (task 031 Q2: called last, after the DCN Stage E teardown).
//
// MMVM_INVALIDATE_ENG0..17_SEM (MMHUB dwords 0x1A751..0x1A762): never read (a read acquires the semaphore) and never
// written. Every access of this module goes through rd() / wr(), which refuse that range (counted in Report::semRefused,
// nothing reaches the device); no register constant below lies in it (static_asserts).
//
// Reference: torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/amdgpu/mmhub_v3_0.c (init_system_aperture_regs,
// init_tlb_regs, init_cache_regs, disable_identity_aperture, setup_vmid_config, program_invalidation, vmhub init),
// gmc_v11_0.c (gmc_v11_0_flush_gpu_tlb), include/asic_reg/mmhub/mmhub_3_0_0_{offset,sh_mask}.h (all BASE_IDX 0;
// MMHUB base[0] = 0x1A000 on Navi31, IP discovery hw_id 34).
#pragma once

#include <stdint.h>

#include "hwio.hpp"

namespace rdna3 {
namespace mmhub3 {

// mmhub_3_0_0_offset.h locals, BASE_IDX 0
constexpr uint32_t kLocL2Cntl = 0x0700, kLocL2Cntl2 = 0x0701, kLocL2Cntl3 = 0x0702, kLocL2Status = 0x0703;
constexpr uint32_t kLocFaultCntl2 = 0x0709, kLocFaultStatus = 0x070c, kLocFaultAddrLo = 0x070d, kLocFaultAddrHi = 0x070e;
constexpr uint32_t kLocFaultDefLo = 0x070f, kLocFaultDefHi = 0x0710;
constexpr uint32_t kLocIdentity0 = 0x0712;   // LOW_LO32, LOW_HI32, HIGH_LO32, HIGH_HI32, PHYS_OFFSET_LO32, _HI32
constexpr uint32_t kIdentityRegs = 6;
constexpr uint32_t kLocL2Cntl4 = 0x0718, kLocCid2 = 0x071b, kLocL2Cntl5 = 0x071e;
constexpr uint32_t kLocCtx0Cntl = 0x0740;                 // CONTEXT0..15_CNTL, +1 per context
constexpr uint32_t kLocEng0Sem = 0x0751, kLocEng17Sem = 0x0762;   // NEVER accessed
constexpr uint32_t kLocEng0Req = 0x0763, kLocEng0Ack = 0x0775;
constexpr uint32_t kLocEng0RangeLo = 0x0787;              // ENGn_ADDR_RANGE_LO32 / _HI32, +2 per engine
constexpr uint32_t kLocCtx0BaseLo = 0x07ab, kLocCtx0StartLo = 0x07cb, kLocCtx0EndLo = 0x07eb;   // +2 per context
constexpr uint32_t kLocSysDefLsb = 0x08d8, kLocSysDefMsb = 0x08d9, kLocTlbCntl = 0x08f3;
constexpr uint32_t kGoldenBase0 = 0x1A000;                // golden dump die/0/34/0 base[0]
constexpr uint32_t kEngines = 18, kFlushEngine = 17;      // gmc_v11_0: "Use register 17 for GART" (CPU MMIO flushes)

constexpr uint32_t kSemLo = kGoldenBase0 + kLocEng0Sem, kSemHi = kGoldenBase0 + kLocEng17Sem;   // inclusive
static_assert(kSemLo == 0x1A751 && kSemHi == 0x1A762, "MMVM_INVALIDATE_ENG*_SEM range");
static_assert(kLocEng17Sem - kLocEng0Sem == kEngines - 1 && kLocEng0Req == kLocEng17Sem + 1 &&
              kLocEng0Ack == kLocEng0Req + kEngines && kLocEng0RangeLo == kLocEng0Ack + kEngines,
              "ENG0..17 SEM / REQ / ACK / ADDR_RANGE blocks are contiguous");
// no constant this module accesses lies in the SEM block (the per-VMID / per-engine ones are checked in vmidOk()/rd/wr)
constexpr bool outsideSem(uint32_t loc) { return loc < kLocEng0Sem || loc > kLocEng17Sem; }
static_assert(outsideSem(kLocL2Cntl) && outsideSem(kLocL2Cntl2) && outsideSem(kLocL2Cntl3) && outsideSem(kLocL2Status) &&
              outsideSem(kLocFaultCntl2) && outsideSem(kLocFaultStatus) && outsideSem(kLocFaultAddrLo) &&
              outsideSem(kLocFaultAddrHi) && outsideSem(kLocFaultDefLo) && outsideSem(kLocFaultDefHi) &&
              outsideSem(kLocIdentity0) && outsideSem(kLocIdentity0 + kIdentityRegs - 1) && outsideSem(kLocL2Cntl4) &&
              outsideSem(kLocCid2) && outsideSem(kLocL2Cntl5) && outsideSem(kLocCtx0Cntl + 15) &&
              outsideSem(kLocEng0Req) && outsideSem(kLocEng0Ack + kEngines - 1) && outsideSem(kLocEng0RangeLo) &&
              outsideSem(kLocCtx0BaseLo) && outsideSem(kLocSysDefLsb) && outsideSem(kLocTlbCntl),
              "no MMHUB register used by mmhub3 is an ENG*_SEM");
static_assert(kLocCtx0Cntl + 15 < kLocEng0Sem, "CONTEXT0..15_CNTL end before ENG0_SEM");

// user VMIDs (gpuvm::kFirstVmid..+kNumVmids): 1..7 only, never 8..15 (MES)
constexpr uint32_t kFirstVmid = 1, kLastVmid = 7;
constexpr bool vmidOk(uint32_t vmid) { return vmid >= kFirstVmid && vmid <= kLastVmid; }
static_assert(!vmidOk(0) && vmidOk(1) && vmidOk(7) && !vmidOk(8) && !vmidOk(15), "user VMIDs 1..7");

// mmhub_3_0_0_sh_mask.h
constexpr uint32_t kCid2PrivateInvalidation = 1u << 25;   // RESERVED_CACHE_PRIVATE_INVALIDATION
constexpr uint32_t kAckMask = 0x0000FFFFu;                // ENG17_ACK.PER_VMID_INVALIDATE_ACK

struct Regs {
	uint32_t base0;
	uint32_t l2Cntl, l2Cntl2, l2Cntl3, l2Status, l2Cntl4, l2Cntl5;
	uint32_t faultCntl2, faultStatus, faultAddrLo, faultAddrHi, faultDefLo, faultDefHi;
	uint32_t identity[kIdentityRegs];
	uint32_t cid2, tlbCntl, sysDefLsb, sysDefMsb;
	uint32_t eng17Req, eng17Ack;
	uint32_t semLo, semHi;   // absolute, for the guard
};
// From MMHUB base[0] (IP discovery). false: base 0 or past the u32 range.
bool regsFrom(uint32_t base0, Regs *out);
// absolute per-context / per-engine registers
constexpr uint32_t ctxCntl(const Regs &r, uint32_t ctx) { return r.base0 + kLocCtx0Cntl + ctx; }
constexpr uint32_t ctxBaseLo(const Regs &r, uint32_t ctx) { return r.base0 + kLocCtx0BaseLo + 2 * ctx; }
constexpr uint32_t ctxStartLo(const Regs &r, uint32_t ctx) { return r.base0 + kLocCtx0StartLo + 2 * ctx; }
constexpr uint32_t ctxEndLo(const Regs &r, uint32_t ctx) { return r.base0 + kLocCtx0EndLo + 2 * ctx; }
constexpr uint32_t engRangeLo(const Regs &r, uint32_t eng) { return r.base0 + kLocEng0RangeLo + 2 * eng; }
constexpr bool isSem(const Regs &r, uint32_t dw) { return dw >= r.semLo && dw <= r.semHi; }

struct Report {
	uint32_t reads, writes, semRefused;   // semRefused != 0 is a bug (the host tests require 0)
	uint32_t enableWrites, restoreWrites, vmidWrites;
	uint32_t flushes, flushRetries, flushTimeouts, flushMaxUs;
	const char *why;                      // enable / restore failure reason (nullptr: ok)
};

// guarded access: refuses ENG*_SEM (counted, returns 0 / writes nothing)
uint32_t rd(const RegIo &io, const Regs &r, uint32_t dw, Report *rep);
void wr(const RegIo &io, const Regs &r, uint32_t dw, uint32_t v, Report *rep);

// The hub registers enable() writes, in the order it writes them (default pages first, as our GFXHUB enable: no
// fault is ever redirected to offset 0), then the 18 invalidation ranges.
enum HubReg : uint32_t {
	kHFaultDefLo, kHFaultDefHi, kHSysDefLsb, kHSysDefMsb, kHTlbCntl, kHL2Cntl, kHL2Cntl3, kHL2Cntl4, kHL2Cntl5,
	kHId0, kHId1, kHId2, kHId3, kHId4, kHId5, kHubRegs
};
struct Saved {
	bool valid;
	uint32_t hub[kHubRegs];
	uint32_t range[kEngines * 2];
	uint32_t ctxCntl[kLastVmid + 1], ctxBase[kLastVmid + 1][2], ctxStart[kLastVmid + 1][2], ctxEnd[kLastVmid + 1][2];
	bool ctxTouched[kLastVmid + 1];
};
struct EnableCfg {
	uint64_t faultPagePa;     // GFXHUB's fault default page (system memory, Linux dummy_page_addr): >> 12 / >> 44
	uint64_t sysDefaultPa;    // GFXHUB's system-aperture default page (VRAM PA, amdgpu_gmc_vram_mc2pa): >> 12 / >> 44
};
// MMVM_L2_CNTL as mmhub_v3_0_init_cache_regs sets it (REG_SET_FIELD on the full fields of mmhub_3_0_0_sh_mask.h:
// ENABLE_L2_CACHE 1, ENABLE_L2_FRAGMENT_PROCESSING 0, ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY 1,
// L2_PDE0_CACHE_TAG_GENERATION_MODE 0, PDE_FAULT_CLASSIFICATION 0, CONTEXT1_IDENTITY_ACCESS_MODE (2 bits) 1,
// IDENTITY_MODE_FRAGMENT_SIZE 0). Unlike gpuvm::hubL2Cntl it also clears bit 20 (the field's upper bit).
constexpr uint32_t kL2CntlClear = 0x00000002u | 0x00000100u | 0x00000800u | 0x00040000u | 0x00180000u | 0x03E00000u;
constexpr uint32_t kL2CntlSet = 0x00000001u | 0x00000800u | 0x00080000u;
constexpr uint32_t mmL2Cntl(uint32_t cur) { return (cur & ~kL2CntlClear) | kL2CntlSet; }
static_assert(mmL2Cntl(0x00080602u) == 0x00080E01u && mmL2Cntl(0x00180602u) == 0x00080E01u, "MMVM_L2_CNTL");

// The value enable() wants for each hub register, from its current value (pure; host-tested).
uint32_t hubWant(uint32_t which, uint32_t cur, const EnableCfg &cfg);

constexpr int kOk = 0, kErrArgs = -1, kErrReadback = -2, kErrNotSaved = -3, kErrVmid = -4, kErrAckTimeout = -5;
// enable: save every register it may touch (hub + ranges + contexts 1..7), then write only what differs, read back.
int enable(const RegIo &io, const Regs &r, const EnableCfg &cfg, Saved *sv, Report *rep);
// One user VMID's context from the root PDE (gpuvm::pdeLocal(root), as GFXHUB): base, start 0, end max_pfn - 1, CNTL
// RMW. vmid 1..7 only; the context's original values must have been saved by enable().
int programVmid(const RegIo &io, const Regs &r, uint32_t vmid, uint64_t rootPde, Saved *sv, Report *rep);
// Engine 17 REQ / ACK for one user VMID (no SEM), 1 retry, then the CID2 private invalidation. kErrAckTimeout: both
// attempts timed out (the caller marks VCN stuck).
int flush(const RegIo &io, const Regs &r, uint32_t vmid, uint32_t ackTimeoutUs, Report *rep);
// Contexts 1..7 back first (CNTL first: disabled before their base moves), then the hub in reverse, then the L2 / TLB
// invalidate trigger. Only registers enable() / programVmid() changed are written.
int restore(const RegIo &io, const Regs &r, Saved *sv, Report *rep);

struct Fault {
	uint32_t status, addrLo, addrHi;
	bool any, more, mapping, rw, atomic;
	uint32_t walker, permission, cid, vmid;
	uint64_t addr;   // page address (ADDR_LO32 / HI32 hold bits 12..43 / 44..47 of the faulting address)
};
// MMVM_L2_PROTECTION_FAULT_STATUS / ADDR_LO32 / ADDR_HI32 (read only)
Fault readFault(const RegIo &io, const Regs &r, Report *rep);
Fault decodeFault(uint32_t status, uint32_t addrLo, uint32_t addrHi);

const char *rcName(int rc);

}  // namespace mmhub3
}  // namespace rdna3
