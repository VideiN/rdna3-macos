// SPDX-License-Identifier: MIT
// RDNA3Graphics — minimal register I/O callback table shared by the portable protocol modules (smu13, psp13).
// The kext binds it to BAR5 (with its write allowlist); the host unit tests bind it to a simulated device.
// Freestanding C++17: no virtual functions, no allocation.
#pragma once

#include <stdint.h>

namespace rdna3 {

struct RegIo {
	void *ctx;
	uint32_t (*rreg)(void *ctx, uint32_t dw);           // dword offset (SOC15_REG_OFFSET)
	void (*wreg)(void *ctx, uint32_t dw, uint32_t v);
	void (*udelay)(void *ctx, uint32_t us);             // busy wait
	void (*mdelay)(void *ctx, uint32_t ms);             // may sleep
	// Optional: RREG32_PCIE(smn byte address) through the NBIF RSMU index/data pair (read only). nullptr = absent.
	bool (*rsmn)(void *ctx, uint32_t smnAddr, uint32_t *out) = nullptr;

	bool valid() const { return rreg && wreg && udelay && mdelay; }
};

}  // namespace rdna3
