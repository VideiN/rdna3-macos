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
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>

#include "amd/gfx11_cp.hpp"
#include "amd/gfxhub3.hpp"
#include "amd/hwio.hpp"
#include "amd/ih6.hpp"
#include "amd/mes11.hpp"
#include "amd/psp13.hpp"
#include "amd/reg_base.hpp"
#include "amd/sdma6.hpp"
#include "amd/smu13_setup.hpp"

class RDNA3Graphics : public IOService {
	OSDeclareDefaultStructors(RDNA3Graphics)

public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;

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
	uint32_t rreg32(uint32_t dw) const;
	void wreg32(uint32_t dw, uint32_t v);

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
	void runSdma6();                                     // Phase 2.4 (answer 016): GFXHUB check + SDMA0 self-test
	void runCp11();                                      // Phase 2.5 (answer 017): CP + doorbells + MES + KCQ/KGQ
	const char *cpBringup(OSDictionary *cp, OSDictionary *db, OSDictionary *mes, OSDictionary *kcq, OSDictionary *kgq);
	void cpTeardown(const char *why);
	bool wreg32Smn(uint32_t smnByteAddr, uint32_t v);    // RSMU index/data write, nbio43db::smnWriteAllowed() only
	bool doorbellWrite(uint32_t byteOff, uint64_t v);    // BAR2 64-bit, nbio43db::checkDoorbell() only
	static bool ioDoorbell(void *ctx, uint32_t byteOff, uint64_t v);
	static bool ioCpVramWrite(void *ctx, uint64_t off, const void *src, uint32_t len);   // arena only
	static bool ioCpVramZero(void *ctx, uint64_t off, uint32_t len);                     // arena only
	rdna3::gfx11cp::Mem cpMem();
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
	bool vramWrite(uint64_t off, const void *src, uint32_t len);   // BAR0, [kVramWriteLo, kVramWriteHi) only
	static bool ioVramWrite(void *ctx, uint64_t off, const void *src, uint32_t len);
	static bool ioVramRead(void *ctx, uint64_t off, void *dst, uint32_t len);
	static bool ioSmn(void *ctx, uint32_t smnAddr, uint32_t *out);
	rdna3::RegIo makeIo();
	static uint32_t ioRead(void *ctx, uint32_t dw);
	static void ioWrite(void *ctx, uint32_t dw, uint32_t v);
	static void ioUdelay(void *ctx, uint32_t us);
	static void ioMdelay(void *ctx, uint32_t ms);
	static bool ioStage(void *ctx, const uint8_t *data, uint32_t len);

	static constexpr unsigned kMaxWriteAllow = 160;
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
	bool rlcBootloadDone_ = false;

	// Phase 2.4 state
	rdna3::sdma6::Queue sdmaQ_{};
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
