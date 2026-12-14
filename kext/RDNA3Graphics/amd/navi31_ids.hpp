// SPDX-License-Identifier: MIT
// Navi31 (1002:744C) marketing names by PCI revision, as libdrm's amdgpu.ids lists them (the same map as Vermilion's
// phx_core.cpp, MIT). Freestanding: shared by the kext (the PCI device's "model") and tools/test_dcn.
#pragma once

#include <stdint.h>

namespace rdna3 {
namespace ids {

constexpr uint16_t kVendorAmd = 0x1002, kDeviceNavi31 = 0x744c;

// nullptr for any device / revision not in the table: the caller then publishes no "model" at all
constexpr const char *navi31Model(uint16_t vendor, uint16_t device, uint8_t rev)
{
	if (vendor != kVendorAmd || device != kDeviceNavi31)
		return nullptr;
	switch (rev) {
	case 0xc8:
		return "AMD Radeon RX 7900 XTX";
	case 0xcc:
		return "AMD Radeon RX 7900 XT";
	case 0xce:
		return "AMD Radeon RX 7900 GRE";
	case 0xcf:
		return "AMD Radeon RX 7900M";
	default:
		return nullptr;
	}
}

}  // namespace ids
}  // namespace rdna3
