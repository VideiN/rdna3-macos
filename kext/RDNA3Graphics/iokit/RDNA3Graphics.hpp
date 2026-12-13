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
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>

#include "amd/hwio.hpp"
#include "amd/psp13.hpp"
#include "amd/reg_base.hpp"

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

	static constexpr unsigned kMaxWriteAllow = 16;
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
	rdna3::psp13::KmRing km_ = {};
	rdna3::IpRegTable *regs_ = nullptr;   // IOMalloc'd; valid when regsOk_
	bool regsOk_ = false;
	uint32_t rsmuIndexDw_ = 0, rsmuDataDw_ = 0;
};
