// SPDX-License-Identifier: MIT
// RDNA3Graphics — Phase 1.0: attach to Navi 31 (1002:744c) beside the existing drivers (own IOMatchCategory),
// map BAR0/2/5, read VRAM size and the IP Discovery table. Read-only towards the GPU apart from the
// MM_INDEX/MM_INDEX_HI window registers used for indirect VRAM reads.
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>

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

	rdna3::IpRegTable *regs_ = nullptr;   // IOMalloc'd; valid when regsOk_
	bool regsOk_ = false;
	uint32_t rsmuIndexDw_ = 0, rsmuDataDw_ = 0;
};
