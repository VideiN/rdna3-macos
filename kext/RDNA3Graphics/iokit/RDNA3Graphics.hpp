// SPDX-License-Identifier: MIT
// RDNA3Graphics — attach to Navi 31 (1002:744c) beside the existing drivers (own IOMatchCategory).
// Phase 1.0/1.1: map BAR0/2/5, VRAM size, IP Discovery, IpRegTable, read-only probe (index registers only).
// Phase 2.0: first GPU writes, each through a dword allowlist filled only after the dynamic offset equals the
// hand-computed golden value: SMU 13.0.0 mailbox (query messages only), PSP 13.0.0 bootloader mailbox
// (C2PMSG_35/36), HDP flush, and the 1 MiB PSP firmware buffer in VRAM (BAR0). Kill switches (boot-args):
// -rdna3-nosmu, -rdna3-nopsp.
// Phase 2.1: PSP KM ring (C2PMSG_64/67/69/70/71) -> LOAD_TOC -> LOAD_IP_FW(SMC) -> SETUP_TMR (upstream order), then
// SMU check_fw_status -> GetDriverIfVersion -> GetSmuVersion. If the sOS was already alive at start (boot #2 without
// a GPU reset) the PSP path is read-only and only the SMU queries run (Director answer 012 Q2).
// Phase 2.2: 64-bit MSI (IOFilterInterruptEventSource on a dedicated IOWorkLoop, storm guard) + IH 6.0 ring 0 in VRAM;
// non-PSP IP firmware (SDMA TH0/TH1, RS64 PFP/ME/MEC + stacks, MES/MES1, IMU, RLC) via LOAD_IP_FW in AMDGPU_UCODE_ID
// order, GFX_CMD_ID_AUTOLOAD_RLC after RLC_G, read-only wait for RLC autoload completion and a post-bringup probe.
// Kill switches: -rdna3-noih, -rdna3-noautoload.
// Phase 2.3: right after AUTOLOAD_RLC, the SCPM-gated SMU 13.0.0 subset of smu_smc_hw_setup (driver/tool table
// addresses, COMBO_PPTABLE read, RunDcBtc, EnableAllSmuFeatures, feature-mask queries, DisallowGfxOff), then the RLC
// bootload wait; RDNA3SmuSetup, RDNA3PostProbeLate (+10 s). Kill switch: -rdna3-nosmuinit. No SMU message on stop().
// Phase 2.5 (answer 017): RS64 CP (PFP/ME/MEC) start addresses + unhalt, NBIO doorbell aperture + S2A entries, CP
// doorbell ranges, VMID0 SH_MEM_CONFIG, clear-state buffer, MES 11 (KIQ pipe + scheduler pipe), SET_HW_RESOURCES(_1),
// legacy KCQ / KGQ through MES ADD_QUEUE and ring tests. All CP memory in the arena [64 MiB, 80 MiB) of VRAM,
// MC-direct through VMID0. Kill switches: -rdna3-nocp, -rdna3-nomes, -rdna3-nogfx. stop() unmaps and halts.
// Phase 2.6 (answer 018): 4-level GPUVM on GFXHUB VMIDs 1..7 (LRU-lent to VM contexts), page tables in the VRAM pool
// [80 MiB, 144 MiB), visible VRAM BOs in [144 MiB, 1 GiB), GTT BOs in system RAM (scatter-gather, snooped), the
// RADV-compatible N48N IOUserClient (IOAccelRDNA3NativeClient, selectors 0..8) submitting IBs on KCQ0 / KGQ0 with a 64-bit
// RELEASE_MEM fence. Kill switches: -rdna3-novm (no user VM, no user client), -rdna3-nouc (no user client).
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>

#include "amd/dcn32.hpp"
#include "amd/dcn32_dpwatch.hpp"
#include "amd/dcn32_lowpower.hpp"
#include "amd/dcn32_scanout.hpp"
#include "amd/mmhub3.hpp"
#include "amd/vcn4.hpp"
#include "amd/vbios_obj.hpp"
#include "amd/gfx11_cg.hpp"
#include "amd/gfx11_cp.hpp"
#include "amd/gfxhub3.hpp"
#include "amd/gpuvm.hpp"
#include "amd/hwio.hpp"
#include "amd/link_guard.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/ih6.hpp"
#include "amd/mes11.hpp"
#include "amd/psp13.hpp"
#include "amd/reg_base.hpp"
#include "amd/sdma6.hpp"
#include "amd/dcn32_flip.hpp"
#include "amd/smu13_dal.hpp"
#include "amd/smu13_pin.hpp"
#include "amd/smu13_setup.hpp"
#include "amd/vm_tables.hpp"

struct phxn_info;
struct rdna3_smu_sample;

class RDNA3Graphics : public IOService {
	OSDeclareDefaultStructors(RDNA3Graphics)

public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
	void systemWillShutdown(IOOptionBits specifier) override;   // task 026: the live scanout torn down first
	IOReturn setPowerState(unsigned long state, IOService *device) override;   // ack only (power plane membership)
	// task 032: "rdna3-dcn-vbl-info" / "rdna3-dcn-flip" for PhxAMDFB (amd/rdna3_fb_abi.h); everything else to IOService
	using IOService::callPlatformFunction;
	IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override;
	// task 032: the same two calls for root-only N48N selector 100 (kIOReturnNotReady unless Stage E is live)
	IOReturn dcnVblInfo(struct rdna3_vbl_info *out);
	IOReturn dcnFlip(struct rdna3_flip_req *q);
	IOReturn dcnFlipPrimeB(struct rdna3_flip_req *q);   // selector 100 action 3 only: A -> B in the slice, A latched

	// ---- Phase 2.6 services for IOAccelRDNA3NativeClient (thread-safe: gpuLock_ inside; lock order client -> gpuLock_) ----
	bool uvmReady() const { return uvmOk_; }
	uint32_t uvmCtxAlloc();                                   // VM context handle 1..kMaxVmCtx, 0 = none free
	// Wait (bounded 2 s, no lock) for lastSeq, then zero the context's tables, flush its VMID and free it.
	// false: the GPU was not past lastSeq; the context stays busy (retired for this boot), tables kept.
	bool uvmCtxFree(uint32_t h, uint64_t lastSeq);
	IOReturn uvmMapGtt(uint32_t h, uint64_t va, IOMemoryDescriptor *md, uint64_t off, uint64_t size, uint32_t vmFlags);
	IOReturn uvmMapVram(uint32_t h, uint64_t va, uint64_t vramOff, uint64_t size, uint32_t vmFlags);
	IOReturn uvmUnmap(uint32_t h, uint64_t va, uint64_t size);
	IOReturn uvmSubmit(uint32_t h, bool gfx, const rdna3::gpuvm::Ib *ibs, uint32_t n, uint64_t *seq, uint32_t *vmid);
	// task 031: N48N SUBMIT ip_type AMDGPU_HW_IP_VCN_ENC (7) -> VCN0 unified ring; kIOReturnNotReady when VCN is off / stuck
	IOReturn uvmSubmitVcn(uint32_t h, const rdna3::gpuvm::Ib *ibs, uint32_t n, uint64_t *seq, uint32_t *vmid);
	bool vcnReady() const { return vcnRunning_ && !vcnStuck_; }
	uint64_t uvmRetired();                                    // every seqno <= this has finished
	uint64_t uvmEmitted();
	uint32_t uvmVmidOf(uint32_t h);                           // hardware VMID bound to the context, 0 = none
	bool uvmVramAlloc(uint64_t size, uint64_t *off);          // zeroed visible-VRAM range (64 KiB granules)
	void uvmVramFree(uint64_t off, uint64_t size);
	// task 044: Hi-VRAM, above BAR0 (amd/gpuvm.hpp). No CPU address exists for it: zeroed by SDMA0 (256 KiB granules)
	bool uvmHiOn() const { return hiOk_; }
	bool uvmHiAlloc(uint64_t size, uint64_t *off);
	void uvmHiFree(uint64_t off, uint64_t size);
	uint64_t uvmBar0Phys() const { return bar0_.phys; }
	void uvmFillInfo(phxn_info *inf);                         // device part of QUERYINFO
	IOReturn uvmReadRegs(uint32_t first, uint32_t count, uint32_t *out);   // read-only allowlist
	bool uvmTscWindow(uint64_t first, uint64_t count) const;               // non-privileged GOLDEN_TSC window
	uint32_t uvmFaultStatus(uint32_t *addrLo, uint32_t *addrHi);
	void uvmGttAccount(int64_t delta);
	uint64_t uvmGttUsed() const { return (uint64_t)uvmGttUsed_; }
	bool uvmHostReserve(uint64_t size);                       // selector 21 global pin cap (atomic)
	bool uvmGttReserve(uint64_t size);                        // task 033: the GTT budget, reserved atomically
	void uvmVisSpill() { OSIncrementAtomic64(&uvmVisSpills_); }   // a VRAM BO placed in GTT (pool full)
	// task 038: selector 30, WindowServer's completion marks forwarded to NMXAccel (taken / not taken)
	void uvmSurfMark(bool taken) { OSIncrementAtomic64(taken ? &uvmSurfMarks_ : &uvmSurfMarkFails_); }
	void uvmHostAccount(int64_t delta);
	uint64_t uvmHostUsed() const { return (uint64_t)uvmHostUsed_; }
	// task 022: the 48 MiB framebuffer slice (gpuvm::kFb*), read back by selector 99 only
	bool uvmFbReady() const { return fbOk_; }
	uint64_t uvmFbSize() const { return fbOk_ ? rdna3::gpuvm::kFbSize : 0; }
	IOReturn uvmFbRead(uint64_t off, uint64_t len, IOMemoryDescriptor *dst);
	// task 026: selector 98, the live pipe-0 scanout status (reads only): [0] state (0 none, 1 live, 2 failed, 3 off)
	// [1..13] the scanout::statusRegs values
	IOReturn scanoutStatus(uint64_t out[1 + rdna3::scanout::kStatusRegs]);
	// task 026 R-f: selector 97, one SMU metrics sample (TransferTableSmu2Dram(SMU_METRICS) on the main mailbox under
	// smuLock_) + PCI PM / IOPM states + the Stage R pins + the scanout status; also logged (serial) once per call
	IOReturn smuMetrics(struct rdna3_smu_sample *out);
	void uvmClientEvent(int what);                            // 0 open, 1 close, 2 leak, 3 refused (stats)
	// task 048: one client's tables (maps: GPU VA mappings, else BOs). Full: counted, logged and published at 1, 2, 4, ...
	void uvmTableFull(bool maps, uint32_t live);
	void uvmTableHigh(bool maps, uint32_t live);              // the most entries any client ever had
	void uvmPublish(const char *when);
	void uvmDiag(const char *why);   // read-only stall dump, once per boot
	// task 029 (W4): the WAITSEQ timeout path. retiredSeen = the retired value the waiter saw last, stalledNs = how long
	// it stayed there. Returns recover::Result (kRecovered = 0) or -1 when nothing was attempted (disabled, the queue
	// moved, idle, the stall shorter than kRecoverStallNs, or this stall already had its recovery).
	int uvmRecoverStall(uint64_t retiredSeen, uint64_t stalledNs);
	bool uvmGttFlush() const { return uvmGttFlush_; }

private:
	struct Bar {
		IOMemoryMap *map;
		uint64_t phys;
		uint64_t size;
	};

	IOPCIDevice *pci_ = nullptr;
	bool opened_ = false;
	IOLock *mmioIdxLock_ = nullptr;   // serialises MM_INDEX/MM_INDEX_HI/MM_DATA (Linux: adev->mmio_idx_lock)
	Bar bar0_ = {}, bar2_ = {}, bar5_ = {};
	volatile uint32_t *mmio_ = nullptr;  // BAR5
	uint64_t mmioSize_ = 0;

	bool mapBar(uint8_t cfgReg, IOOptionBits cache, Bar *out, const char *name);
	void unmapBars();

	// Bounds-checked register access (dword offsets into BAR5). Out-of-range reads return 0xFFFFFFFF.
	bool regInRange(uint32_t dw) const { return mmio_ && ((uint64_t)dw + 1) * 4 <= mmioSize_; }
	// Task 046: both go through the dead-link latch (amd/link_guard.hpp); once latched nothing reaches the device.
	uint32_t rreg32(uint32_t dw) const;
	void wreg32(uint32_t dw, uint32_t v);

	// task 046: PCIe dead-link guard
	mutable rdna3::LinkGuard link_{};
	bool pciLinkDead() const { return link_.isDead(); }        // the sticky flag, no access
	bool pciLinkCheck()                                        // one register read
	{
		if (!regInRange(rdna3::regs::kRccConfigMemsize))
			return false;
		(void)rreg32(rdna3::regs::kRccConfigMemsize);
		return !link_.isDead();
	}
	bool pciLinkAlive();                                       // vendor ID + RCC_CONFIG_MEMSIZE; thread context
	bool linkGate(const char *stage);                          // pciLinkAlive(), and says which stage is skipped
	void linkLost(uint32_t dw);                                // once: log, RDNA3LinkDead, user VM / Hi-VRAM off

	// amdgpu_device_mm_access(read) equivalent. pos/bytes must be 4-byte aligned.
	bool readVramIndirect(uint64_t pos, uint32_t *buf, uint32_t bytes);

	// Phase 1.1 (read-only). Access path of the last rreg32Any(): direct BAR5 or indirect (RSMU index/data).
	enum class Path { Direct, Indirect, Failed };
	// amdgpu_device_indirect_rreg(): RSMU_INDEX <- addr, read back RSMU_INDEX, value <- RSMU_DATA (under the lock).
	bool rreg32Smn(uint32_t smnByteAddr, uint32_t *out);
	// amdgpu_device_rreg(): direct if (dw * 4) < BAR5 size, else pcie_rd32(dw * 4) via rreg32Smn.
	uint32_t rreg32Any(uint32_t dw, Path *path);

	void runDiscovery();
	void runHwProbe();

	// Phase 2.0 / 2.1
	void runSmu13();
	void runPsp13();
	void runPspKm();
	// Phase 2.2
	void runIh6();
	void runPspAutoload();
	bool runSmuSetup();
	void runPcieFreeze();   // task 046 (Stage R-b): every LCLK level to one gen / lanes, right after runSmuSetup
	void runSmuPin();   // task 026 Stage R (answer 026-3 R-a): UCLK / FCLK hard min = max
	void runSdma6();                                     // Phase 2.4 (answer 016): GFXHUB check + SDMA0 self-test
	void runSdma1Idle();   // task 026 answer 5 R-CG1: SDMA1 queue 0 resumed empty -> RLC sees both SDMA engines idle
	void runGfxCg();       // task 026 answer 5 R-CG2: GFX CGCG / CGLS / MGCG in RLC safe mode (-rdna3-nocg skips)
	void gfxCgStop();      // stop(): CG off, SDMA1 halted
	bool resolveGcTable(const rdna3::regs::RegDef *defs, unsigned n, uint32_t *out);
	uint32_t rlcSdmaIntStat();
	void runCp11();                                      // Phase 2.5 (answer 017): CP + doorbells + MES + KCQ/KGQ
	const char *cpBringup(OSDictionary *cp, OSDictionary *db, OSDictionary *mes, OSDictionary *kcq, OSDictionary *kgq);
	void cpTeardown(const char *why);
	void runUserVm();                                    // Phase 2.6 (answer 018): GFXHUB VMIDs 1..7 + pools
	void runDcn32();        // task 023: DCN 3.2 Stage A survey, C' VBIOS (B DMUB / C HPD-AUX-DDC: RDNA3Dcn32.cpp)
	bool dcnResolve();
	void dcnPublishSurvey(OSDictionary *top, const rdna3::dcn32::Survey &s, const rdna3::dcn32::Verdict &v);
	uint32_t dcnVbios(OSDictionary *top, uint8_t *img, rdna3::vbios::Connector *conn, unsigned *nconn);
	bool allowWriteDcn(uint32_t dw);
	void dcnStop();                   // stop(): dmub_dcn32_reset if Stage B released the DMCUB   // allowWrite() counted against kDcnWriteBudget
	void runFbSlice();      // task 022: clear [976M, 1G) and publish rdna3-fb-{phys,offset,size} on the IOPCIDevice
	void runAccelClaim();   // task 021: nmxgpu-claimed + registerService on the IOPCIDevice for NMXAccel
	const char *uvmInit(OSDictionary *d);
	uint64_t ptTablePhys(rdna3::vmt::Ctx &c, uint32_t i);
	static uint64_t ptTableThunk(RDNA3Graphics *k, rdna3::vmt::Ctx &c, uint32_t i);
	bool vmFlushTlb(uint32_t vmid);                      // gpuLock_ held
	uint32_t vmBind(uint32_t h);                         // gpuLock_ held; hardware VMID or 0 (timeout)
	uint64_t uvmRetiredLocked();
	bool uvmRetiredFast(uint64_t *out);                       // task 039: without gpuLock_; false = use the locked path
	uint64_t readFenceBar0(uint64_t off) const;               // one 64-bit BAR0 load (fenceBar0Ok_ or the boot self-test)
	// task 029 (W4): per-VMID SQ_CMD soft recovery (amd/gfx11_recover)
	void recoverInit();
	void recoverPublish();
	static bool recFenceMoved(void *ctx);
	static constexpr uint64_t kRecoverStallNs = 1000000000ull;   // the queue must sit still this long first
	bool recEnabled_ = false;
	uint32_t recSqCmdDw_ = 0;
	uint32_t recAttempts_ = 0, recOk_ = 0, recFailed_ = 0, recRefused_ = 0, recLastVmid_ = 0, recLastCid_ = 0,
	         recLastTries_ = 0, recLastStatus_ = 0, recLastCntl_ = 0;
	int recLastResult_ = -1, recLastTrigger_ = 0, recLastJobQ_ = -1;
	uint32_t recLastJobVmid_ = 0, recLastWrites_ = 0;
	bool recLastMismatch_ = false;
	uint64_t recLastJobSeq_ = 0;
	uint32_t recDumpDw_[16] = {};                   // recover::kDump order, resolved (0 = dump off)
	uint32_t recDump_[2][18] = {};                  // before / after the recovery: kDump, then IH_RB_RPTR, IH_RB_WPTR
	void recoverDump(uint32_t *out);
	uint64_t recLastAddr_ = 0, recStallRetired_ = ~0ull, recStallSinceNs_ = 0, recActedRetired_ = ~0ull,
	         recLastRetired_[2] = {0, 0};
	uint64_t readQueueFence(uint32_t qi);
	// ---- task 031: VCN 4.0 instance 0 + MMHUB 3.0 user VM (iokit/RDNA3Vcn4.cpp), opt-in -rdna3-vcn ----
	void runVcn();                          // after runSmuPin, before runDcn32
	void vcnStop(const char *why);          // shutdown order step 1: drain, stop_dpg, PowerDownVcn(0) (idempotent)
	void mmhubRestore(const char *why);     // shutdown order: LAST (after the Stage E teardown / DAL release)
	// task 032 (iokit/RDNA3DcnFlip.cpp): HUBP0 A/B flip state; flipStop is step 1 of dcnScanoutOff (back to A)
	void flipStart();
	void flipStop(const char *why);
	void flipPublish(const char *st);
	IOLock *flipLock_ = nullptr;
	rdna3::dcnflip::State flip_{};
	rdna3::dcnflip::Regs flipRegs_{};
	bool flipLive_ = false;
	const char *flipState_ = nullptr;
	int flipLastRc_ = 0;
	uint64_t flipCalls_ = 0, flipVblCalls_ = 0;
	volatile uint64_t flipPlatformCalls_ = 0;
	void mmhubBind(uint32_t vmid, uint64_t rootPde);   // gpuLock_ held; only while mmhubOn_
	bool mmhubFlush(uint32_t vmid);                    // gpuLock_ held; false (and VCN stuck) on an ACK timeout
	uint64_t readVcnFence();                            // gpuLock_ held; 64-bit view of the 32-bit VCN fence
	void vcnPublish(const char *when);
	void vcnMarkStuck(const char *why);
	rdna3::RegIo vcnIo();
	bool vcnAllow(uint32_t dw);
	static uint32_t vcnIoRead(void *ctx, uint32_t dw);
	static void vcnIoWrite(void *ctx, uint32_t dw, uint32_t v);
	static int vcnHookPsp(void *ctx, uint32_t fwType, const uint8_t *data, uint32_t len);
	static int vcnHookSmu(void *ctx, bool up);
	static constexpr unsigned kVcnMaxAllow = 160;
	uint32_t vcnAllow_[kVcnMaxAllow] = {};
	unsigned vcnAllowN_ = 0;
	uint32_t vcnRefused_ = 0, vcnRegWrites_ = 0;
	rdna3::vcn4::Engine vcn_{};
	rdna3::mmhub3::Regs mmRegs_{};
	rdna3::mmhub3::Saved mmSaved_{};
	rdna3::mmhub3::Report mmRep_{};
	rdna3::gpuvm::Track vcnTr_{};
	bool vcnWanted_ = false, vcnRunning_ = false, vcnStuck_ = false, vcnProps_ = false, mmhubOn_ = false;
	const char *vcnState_ = "disabled";
	const char *vcnWhy_ = "";
	uint64_t vcnStageOff_ = 0;
	uint32_t vcnSubmits_ = 0, vcnRingTestsOk_ = 0, vcnIbTestsOk_ = 0, vcnSpaceWaits_ = 0, vcnStopRc_ = 0;
	uint32_t mmhubFaultStatus_ = 0, mmhubFaultAddrLo_ = 0, mmhubFaultAddrHi_ = 0;
	int vcnPspRc_[2] = {1, 1}, vcnSmuRc_[2] = {1, 1};
	uint32_t vcnPspResp_[2] = {0, 0}, vcnPspWaitUs_[2] = {0, 0}, vcnSmuUs_[2] = {0, 0};
	bool poolZero(uint64_t off, uint32_t len);           // PT / BO pools only (checkCpuWrite pools + inPtPool/inBoPool)
	IOReturn uvmUnmapPiece(uint32_t h, uint64_t va, uint64_t size);
	IOReturn uvmMapPieces(uint32_t h, uint64_t va, uint64_t size, bool vram, IOMemoryDescriptor *md, uint64_t off,
	                      uint32_t vmFlags);
	IOReturn uvmMapCommon(uint32_t h, uint64_t va, uint64_t size, bool vram, IOMemoryDescriptor *md, uint64_t off,
	                      uint32_t vmFlags);
	bool wreg32Smn(uint32_t smnByteAddr, uint32_t v);    // RSMU index/data write, nbio43db::smnWriteAllowed() only
	bool doorbellWrite(uint32_t byteOff, uint64_t v);    // BAR2 64-bit, nbio43db::checkDoorbell() only
	static bool ioDoorbell(void *ctx, uint32_t byteOff, uint64_t v);
	static bool ioCpVramWrite(void *ctx, uint64_t off, const void *src, uint32_t len);   // arena only
	static bool ioCpVramZero(void *ctx, uint64_t off, uint32_t len);                     // arena only
	static bool ioCpVramWriteFast(void *ctx, uint64_t off, const void *src, uint32_t len);   // arena only, no read-back
	static void ioHdpFlush(void *ctx);
	rdna3::gfx11cp::Mem cpMem();
	rdna3::gfx11cp::Mem uvmMem();   // task 039: user-queue commits (no read-back unless -rdna3-ringverify)
	uint32_t cpRlcSample(OSDictionary *d, const char *checkpoint);
	void lateProbe(IOTimerEventSource *);                // work loop, +10 s: GC still alive? (GFXOFF disallowed)
	void cancelLateProbe();
	bool attachMsi();
	void detachMsi();
	void ihTeardown(const char *why);
	bool vramZero(uint64_t off, uint32_t len);
	static bool ioVramZero(void *ctx, uint64_t off, uint32_t len);
	bool irqFilter(IOFilterInterruptEventSource *src);
	void irqAction(IOInterruptEventSource *src, int count);
	void snapshotPostProbe(uint32_t *out);
	void serviceRing();
	void decodeIvs();          // work loop: classify the IVs between rptr and wptr (amdgpu_ih_decode_iv_helper)
	void publishIhStats(const char *when);
	IOReturn ihStatsAction(void *, void *, void *, void *);   // IOWorkLoop::runAction target (serialised with IRQs)
	bool allowWrite(uint32_t dw);                 // add to the allowlist
	bool writeAllowed(uint32_t dw) const;
	void wreg32Checked(uint32_t dw, uint32_t v);  // BAR5-direct, allowlisted dwords only; anything else is refused
	void hdpFlush();
	bool bar0VramCoherent(uint64_t vramOff, uint32_t *firstBad);
	bool stageFw(const uint8_t *data, uint32_t len);
	// BAR0, [kVramWriteLo, kVramWriteHi) only. verify: HDP flush + read-back (amd/vram_write.hpp)
	bool vramWrite(uint64_t off, const void *src, uint32_t len, bool verify = true);
	static bool ioVramWrite(void *ctx, uint64_t off, const void *src, uint32_t len);
	static bool ioVramRead(void *ctx, uint64_t off, void *dst, uint32_t len);
	static bool ioSmn(void *ctx, uint32_t smnAddr, uint32_t *out);
	rdna3::RegIo makeIo();
	static uint32_t ioRead(void *ctx, uint32_t dw);
	static void ioWrite(void *ctx, uint32_t dw, uint32_t v);
	static void ioUdelay(void *ctx, uint32_t us);
	static void ioMdelay(void *ctx, uint32_t ms);
	static bool ioStage(void *ctx, const uint8_t *data, uint32_t len);

	static constexpr unsigned kMaxWriteAllow = 512;   // answer 026 #8: 224 (018) + the 288 DCN sub-budget
	static constexpr unsigned kDcnWriteBudget = 288;  // answer 023: DCN dwords (kW + SMUIO ROM_INDEX); 026: + Stage E
	unsigned dcnAllowN_ = 0;
	rdna3::dcn32::Regs *dcnRegs_ = nullptr;          // IOMalloc'd by runDcn32
	rdna3::dcn32::Verdict dcnVerdict_{};
	uint32_t vbiosLen_ = 0, vbiosConnectors_ = 0;
	uint32_t npFwBufUsed_ = 0;                       // runPspAutoload: bytes of the NP fw_buf in use (DMUB stages after)
	bool dmubBooted_ = false;                         // Stage B ran reset_release (stop() resets the DMCUB)
	void dcnStageB(OSDictionary *top, const uint8_t *vbios, uint32_t vbiosLen);
	void dcnStageC(OSDictionary *top, const rdna3::vbios::Connector *conn, unsigned n);
	void dcnSurveyAgain(OSDictionary *top, const char *key);
	// task 024 Stage D: the DP sinks Stage C read (DPCD caps + EDID DTD0), indexed by AUX engine
	struct DpSink {
		bool ok;
		uint8_t conn;            // index into the VBIOS connector table
		uint8_t caps[16], ext[16];
		bool extOk;
		uint32_t pclkKhz;        // EDID DTD0
		uint8_t edid[256];       // task 026 Stage E: the mode choice
		uint16_t edidLen;
	};
	DpSink dpSink_[5] = {};
	void dcnStageD(OSDictionary *top, const rdna3::vbios::Connector *conn, unsigned n, bool nodplink);
	// task 026 Stage E: pipe 0 live scanout of the framebuffer slice on the first DP sink Stage C read
	void dcnStageE(OSDictionary *top, const rdna3::vbios::Connector *conn, unsigned n, bool bars);
	void dcnScanoutOff(const char *why);   // the teardown (stop / systemWillShutdown), once
	// task 029 (D2): the DP stream / HPD watch on the live Stage E connector (amd/dcn32_dpwatch), a 500 ms work-loop
	// timer; dpwStop() cancels and drains it before any teardown (dcnScanoutOff calls it first)
	void dpwStart(OSDictionary *top);
	void dpwStop(const char *why);
	void dpwTick(IOTimerEventSource *);
	void dpwPublish(const char *state);
	IOTimerEventSource *dpwTimer_ = nullptr;
	IOLock *dpwLock_ = nullptr;
	volatile bool dpwStopping_ = false;
	bool dpwProps_ = false;
	rdna3::dpwatch::Watch *dpw_ = nullptr;
	rdna3::dpwatch::Counters dpwPub_{};
	uint64_t dpwT0Ms_ = 0;
	char dpwState_[48] = "not-run";
	// task 057: the sink's lock check and the link re-train (amd/dcn32_dpwatch decides, scanout::relink runs) on a
	// work loop of their own, under dpwLock_: AUX and DMUB waits stay off workLoop_; the watch timer is re-armed after
	void dpwWork(IOTimerEventSource *);
	IOWorkLoop *dpwWorkLoop_ = nullptr;
	IOTimerEventSource *dpwWorkTimer_ = nullptr;
	volatile int dpwAct_ = 0;
	rdna3::scanout::Report *relinkRep_ = nullptr;   // relink's own report (not Stage E's)
	char dpwLastRelink_[96] = "-";
	// task 030: the b15 low-power recipe (amd/dcn32_lowpower), opt-in (-rdna3-lowpower[=stutter|uclk|full]), and its
	// 200 ms underflow watchdog; lpStop() restores the pinned state before anything is torn down (dcnScanoutOff)
	int lpLevel_ = 0;                       // lowpower::Level asked by the boot-args (read once in runDcn32)
	void lpReadLevel();
	void lpStart(OSDictionary *top);
	void lpStop(const char *why);
	void lpTick(IOTimerEventSource *);
	void lpPublish();
	static bool lpHookDalWm(void *c);
	static bool lpHookUnpinUclk(void *c);
	static bool lpHookUnpinFclk(void *c);
	static bool lpHookFclkSwitch(void *c, bool allow);
	static bool lpHookRepin(void *c);
	rdna3::lowpower::Hooks lpHooks();
	IOTimerEventSource *lpTimer_ = nullptr;
	IOLock *lpLock_ = nullptr;
	volatile bool lpStopping_ = false;
	bool lpProps_ = false;
	rdna3::lowpower::Regs lpRegs_{};
	rdna3::lowpower::Status lp_{};
	uint64_t lpT0Ms_ = 0;
	int lpDalRc_[3] = {0, 0, 0};
	uint32_t lpSmuFails_ = 0;
	char lpLastSmu_[64] = "";
	rdna3::scanout::Report *scanRep_ = nullptr;   // IOMalloc'd by Stage E, freed in stop()
	rdna3::scanout::Pre scanPre_{};
	rdna3::dplink::Conn scanConn_{};
	rdna3::dplink::State scanState_{};
	uint32_t scanD0_[rdna3::dplink::kTrainRegs] = {};
	unsigned scanAux_ = 0;
	rdna3::vbios::Connector scanTable_[rdna3::vbios::kMaxConnectors] = {};
	unsigned scanTableN_ = 0;
	volatile bool scanLive_ = false;
	// task 027: the scanout mode wanted (rdna3-mode= / -rdna3-native) and the DAL mailbox that raises DISPCLK / DPPCLK
	uint8_t scanWant_ = 0;                 // scanout::Want
	rdna3::dal::State dal_{};
	rdna3::dal::Mailbox dalMb_{};
	bool dalMbOk_ = false, dalRaised_ = false;
	uint32_t dalTargetMhz_ = 0;
	bool dalResolve();
	bool smuClocks(uint32_t *dispMhz, uint32_t *dppMhz);
	bool dalRaise(uint32_t pclkKhz, OSDictionary *sd, const char **why);
	void dalRelease(const char *why);
	// task 029 (H7): the stale hard minimum, once per boot (live = Stage E selected a mode with pclkKhz)
	void dalStaleBoot(OSDictionary *top, bool live, uint32_t pclkKhz);
	bool dalStaleDone_ = false;
	void publishFbNative(OSDictionary *top);   // rdna3-fb-edid / rdna3-fb-native-* on pci_ and this (after Stage C)
	bool fbNativeProps_ = false;
	void publishFbActive();   // task 028: rdna3-fb-active-* on pci_ and this (after runDcn32, before the slice / claim)
	bool fbActiveProps_ = false;
	bool modelSet_ = false;
	OSObject *modelPrev_ = nullptr;
	bool pmJoined_ = false;
	uint32_t wrAllow_[kMaxWriteAllow] = {};
	unsigned wrAllowN_ = 0;
	uint32_t refusedWrites_ = 0;
	uint32_t hdpFlushDw_ = 0;
	uint32_t stageFailures_ = 0;
	uint32_t vramWriteRefused_ = 0;

	// Phase 2.1 state
	uint64_t fbBase_ = 0;
	bool pspSosOk_ = false;           // sOS running (loaded now or already alive)
	bool pspAlreadyAlive_ = false;    // C2PMSG_81 != 0 before this driver wrote anything
	bool smcLoadedNow_ = false;       // LOAD_IP_FW(SMC) succeeded in this boot -> first SMU message skips pre-poll
	bool kmTmrOk_ = false;             // ring + TOC + SMC + TMR all succeeded in this boot
	rdna3::psp13::KmRing km_ = {};

	// Phase 2.2 state
	IOWorkLoop *workLoop_ = nullptr;
	IOFilterInterruptEventSource *irqSrc_ = nullptr;
	IOTimerEventSource *lateTimer_ = nullptr;
	rdna3::smu13::Mailbox smuMb_{};
	bool smuMbOk_ = false;                // RDNA3Smu13 version queries succeeded on this mailbox
	bool smuSetupOk_ = false;
	// task 026 Stage R
	IOLock *smuLock_ = nullptr;           // the MP1 main mailbox after start (Stage R pins, selector 97)
	bool smuPinOk_ = false;               // R-a pins both OK: Stage E may run (fail closed)
	const char *smuPinWhy_ = "not run";
	uint32_t smuPinBits_ = 0, uclkPinMhz_ = 0, fclkPinMhz_ = 0, pcieGen_ = 0, pcieLanes_ = 0;
	bool pcieFreezeFailed_ = false;       // an OverridePcieParameters message failed: Stage E not allowed
	uint32_t smuMetricsCalls_ = 0;
	bool rlcBootloadDone_ = false;

	// Phase 2.4 state
	rdna3::sdma6::Queue sdmaQ_{};
	// task 026 answer 5 (RDNA3GfxCg.cpp)
	rdna3::sdma6::Queue sdma1Q_{};
	rdna3::gfx11cg::Regs cgRegs_{};
	bool cgRegsOk_ = false, cgOn_ = false, sdmaIdleBoth_ = false;
	OSDictionary *cgDict_ = nullptr;
	volatile SInt32 sdmaTrapCount_ = 0;   // IVs client 0x0a src 0x31 (work loop, decodeIvs)
	uint32_t sdmaTrapIv_[8] = {};         // first SDMA trap IV
	// Phase 2.5 state
	rdna3::gfx11cp::Ctx cp_{};
	bool cpRegsOk_ = false;
	bool cpTouched_ = false;            // at least one CP register written
	bool cpDbAperOn_ = false;           // BIF_DOORBELL_APER_EN set by this driver
	uint32_t cpDbAperDw_ = 0;
	bool cpComputeOn_ = false, cpGfxOn_ = false, cpMesOn_ = false, cpKiqSet_ = false;
	bool cpMesHwResOk_ = false, cpKcqMapped_ = false, cpKgqMapped_ = false;
	rdna3::mes11::Sched mesSched_{};
	uint32_t cpRlcSamples_ = 0;
	uint32_t smnWrites_ = 0, smnRefused_ = 0, dbWrites_ = 0, dbRefused_ = 0, cpVramRefused_ = 0;
	volatile SInt32 cpEopCount_ = 0;    // IVs with src_id 0xB5 (GFX_11_0_0__SRCID__CP_EOP_INTERRUPT), any client
	uint32_t cpEopIv_[8] = {};
	rdna3::gfx11cp::Ring kcqRing_{}, kgqRing_{};   // handed to the user VM (answer 018: live wptr / ring / wb kept)
	bool cpKcqOk_ = false, cpKgqOk_ = false;       // ring + WRITE_DATA + fence tests passed
	// Phase 2.6 state
	struct UvmQueue {
		rdna3::gfx11cp::Ring *ring;
		rdna3::gpuvm::Track tr;
		uint64_t fenceOff;         // VRAM offset of the 64-bit client fence (wb + 0x30)
		bool ready, gfx;
		uint32_t submits;
		uint64_t lastStart, lastIbVa;   // ring dword index of the last submission, its first IB VA (diagnostics)
		uint32_t lastCtx;
	};
	// Task 033: 96 VM contexts (was 16; Vermilion phx_classes.cpp kMaxCtx 96). A desktop with Safari open had 16
	// Metal processes and the 17th (com.apple.WebKit.GPU) got none. Hardware VMIDs stay 1..7 (vmBind's LRU steals);
	// every context's root takes one 64 KiB chunk of the PT pool, so 96 roots use 96 of its 1024 chunks.
	static constexpr uint32_t kMaxVmCtx = 96;
	static_assert(kMaxVmCtx * 4 <= rdna3::gpuvm::kPtChunks, "96 contexts leave the PT pool >= 3/4 for their tables");
	IOLock *gpuLock_ = nullptr;
	bool uvmOk_ = false, uvmTouched_ = false, uvmGttFlush_ = false;
	rdna3::gpuvm::VmidRegs vmidRegs_[8] = {};      // index = hardware VMID (1..7 used)
	uint32_t uvmDw_[16] = {};                       // kVmRegDefs order
	uint32_t diagDw_[24] = {};                      // kDiagRegDefs order
	uint32_t harvestDw_[8] = {};                    // kHarvestRegDefs order (read only, task 019)
	uint32_t tscUpperDw_ = 0;                       // SMUIO GOLDEN_TSC_COUNT_UPPER, 0 = unresolved (no TSC reads)
	IOBufferMemoryDescriptor *faultPage_ = nullptr; // fault default page (system memory, Option A)
	uint64_t faultPagePa_ = 0;
	uint32_t uvmHubWrites_ = 0;
	uint32_t hubBefore_[16] = {}, hubAfter_[16] = {};
	const char *uvmHubEnable(OSDictionary *d, const rdna3::gfxhub3::Regs &hr);
	const char *uvmGuardFence(OSDictionary *d);
	volatile SInt32 diagDone_ = 0;
	uint32_t uvmFaultDw_ = 0, uvmGrbmStatusDw_ = 0, uvmCpStatDw_ = 0, uvmRlcStatDw_ = 0, uvmFaultCntlDw_ = 0;
	uint32_t uvmGbAddrConfig_ = 0;
	uint64_t uvmVramPhysBase_ = 0;                  // vram_base_offset (GCMC_VM_FB_OFFSET << 24)
	uint64_t uvmBoPoolHi_ = 0;                      // min(kBoPoolHi, BAR0 size)
	rdna3::vmt::Ctx *vmCtx_ = nullptr;              // kMaxVmCtx, IOMalloc'd
	rdna3::vmt::Shadow ptShadow_{};
	void *ptShadowMem_ = nullptr;
	rdna3::gpuvm::ChunkPool *ptPool_ = nullptr;     // 64 KiB chunks of the PT pool, IOMalloc'd
	rdna3::gpuvm::HwVmid hwv_[rdna3::gpuvm::kNumVmids] = {};
	uint64_t hwTick_ = 0, gSeq_ = 0;
	UvmQueue uq_[2] = {};                           // 0 compute (KCQ0), 1 gfx (KGQ0)
	rdna3::gpuvm::Granules *gran_ = nullptr;        // IOMalloc'd
	// task 044: Hi-VRAM. hiGran_ under gpuLock_; SDMA0 (fills) under sdmaLock_, never both held at once
	rdna3::gpuvm::HiGranules *hiGran_ = nullptr;    // IOMalloc'd
	IOLock *sdmaLock_ = nullptr;
	volatile bool hiOk_ = false;                    // pool usable: boot fill test passed, no fill ever timed out
	uint64_t uvmFbSize_ = 0, uvmHiPoolHi_ = rdna3::gpuvm::kHiVramLo;
	uint32_t hiFillSeq_ = 0;
	volatile SInt64 hiAllocs_ = 0, hiFails_ = 0, hiZeroNs_ = 0, hiZeroBytes_ = 0, hiQuarantined_ = 0;
	void runHiVram();
	const char *hiSelfTest(OSDictionary *d);
	int hiFill(uint64_t off, uint64_t len, uint32_t value);
	volatile SInt64 uvmGttUsed_ = 0, uvmHostUsed_ = 0, uvmVisSpills_ = 0, uvmGttRefused_ = 0;
	volatile SInt64 uvmSurfMarks_ = 0, uvmSurfMarkFails_ = 0;
	// task 039: user-queue submissions without the read-back, retirement without gpuLock_
	bool ringVerify_ = false;                       // -rdna3-ringverify
	bool fenceBar0Test_ = false;
	uint64_t bar0Va_ = 0;                           // BAR0 mapping; a late reader never touches bar0_.map
	volatile bool fenceBar0Ok_ = false;             // boot self-test passed; cleared by stop() under gpuLock_
	volatile SInt32 fenceReaders_ = 0;              // uvmRetiredFast callers; stop() drains them before the BARs go
	uint32_t trackVer_ = 0;                         // odd while the tracks / gSeq_ change (gpuLock_ held)
	volatile SInt64 fenceBar0Reads_ = 0, fenceLockedReads_ = 0, fenceBar0Bad_ = 0;
	uint64_t submitNsSum_ = 0, submitNsMax_ = 0, submitLockNsSum_ = 0, submitLockNsMax_ = 0;   // gpuLock_
	bool accelClaimed_ = false;
	bool fbOk_ = false;
	volatile SInt64 fbReads_ = 0;
	volatile SInt32 uvmClients_ = 0, uvmClientsOpened_ = 0, uvmClientsClosed_ = 0, uvmLeaks_ = 0, uvmRefused_ = 0;
	volatile SInt32 uvmMapsFull_ = 0, uvmBosFull_ = 0;   // task 048
	volatile UInt32 uvmMapsHigh_ = 0, uvmBosHigh_ = 0;
	uint32_t uvmRegWrites_ = 0, uvmBootWrites_ = 0, uvmTlbFlushes_ = 0, uvmTlbTimeouts_ = 0, uvmTlbMaxUs_ = 0;
	uint32_t uvmCtxHigh_ = 0, uvmCtxFull_ = 0;           // task 033: contexts in use at most / alloc refused
	uint32_t uvmBinds_ = 0, uvmSteals_ = 0, uvmBindTimeouts_ = 0, uvmMaps_ = 0, uvmUnmaps_ = 0, uvmMapFails_ = 0;
	uint32_t uvmCtxRetired_ = 0, uvmSpaceWaits_ = 0, uvmSubmitFails_ = 0, uvmPoolRefused_ = 0;
	uint32_t uvmPtEv_[rdna3::vmt::EvCount] = {};
	uint32_t uvmCtxCntlBefore_[8] = {}, uvmCtxCntlAfter_[8] = {};
	int msiIndex_ = -1;
	int msiType_ = 0;
	volatile SInt32 irqCount_ = 0;     // primary-interrupt (filter) count
	volatile SInt32 irqActions_ = 0;   // work-loop action count
	volatile SInt32 ivConsumed_ = 0;   // IH entries acknowledged
	rdna3::ih6::StormGuard storm_ = {0, 0, 1000, 0, false};
	volatile bool stormHandled_ = false;
	rdna3::ih6::Regs ihRegs_ = {};
	bool ihRegsOk_ = false;
	bool ihEnabled_ = false;
	uint32_t ihTeardownWrites_ = 0;
	// IV telemetry (work loop only): distinct (client_id, src_id) with counts and the first raw entry of each
	struct IvClass {
		uint8_t client, src;
		uint32_t count;
		uint32_t first[8];
	};
	static constexpr unsigned kMaxIvClasses = 16;
	IvClass ivClass_[kMaxIvClasses] = {};
	unsigned ivClassN_ = 0;
	uint32_t ivOther_ = 0, ivDecoded_ = 0, ivReadFail_ = 0;
	uint64_t ihEnableNs_ = 0;
	uint32_t postBefore_[32] = {};
	uint32_t postDw_[32] = {};
	bool postDwOk_ = false;
	rdna3::IpRegTable *regs_ = nullptr;   // IOMalloc'd; valid when regsOk_
	bool regsOk_ = false;
	uint32_t rsmuIndexDw_ = 0, rsmuDataDw_ = 0;
};
