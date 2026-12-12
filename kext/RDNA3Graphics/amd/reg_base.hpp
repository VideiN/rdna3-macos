// SPDX-License-Identifier: MIT
// RDNA3Graphics — IP register base table built from the IP Discovery result (freestanding C++17).
// Equivalent of Linux amdgpu_discovery_reg_base_init() (torvalds/linux 368c8aaaef5e,
// drivers/gpu/drm/amd/amdgpu/amdgpu_discovery.c): reg_offset[hw_ip][ip->instance_number] = ip->base_address,
// later entries with the same (hw_id, instance) replace earlier ones (Linux overwrites; dies are not part of the key).
// Final register address = base[segment] + local offset, in DWORDs (SOC15_REG_OFFSET).
// Unlike Linux, every lookup is checked: a missing (hw_id, instance), a segment >= num_base_address or a u32
// overflow returns false instead of reading a random/zero base.
#pragma once

#include "discovery.hpp"

namespace rdna3 {

// drivers/gpu/drm/amd/include/soc15_hw_ip.h (368c8aaaef5e), cross-checked with golden-dump/ip_discovery_summary.txt
namespace hwid {
constexpr uint16_t kMp1      = 1;    // MP1_HWID   (SMU)        golden: 13.0.0
constexpr uint16_t kSmuio    = 4;    // SMUIO_HWID              golden: 13.0.6
constexpr uint16_t kGc       = 11;   // GC_HWID                 golden: 11.0.0
constexpr uint16_t kVcn      = 12;   // VCN_HWID (= UVD_HWID)   golden: 4.0.0 x2
constexpr uint16_t kMmhub    = 34;   // MMHUB_HWID              golden: 3.0.0
constexpr uint16_t kAthub    = 35;   // ATHUB_HWID              golden: 3.0.0
constexpr uint16_t kOsssys   = 40;   // OSSSYS_HWID (IH)        golden: 6.0.0
constexpr uint16_t kHdp      = 41;   // HDP_HWID                golden: 6.0.0
constexpr uint16_t kSdma0    = 42;   // SDMA0_HWID              golden: 6.0.0 (bases == GC's)
constexpr uint16_t kSdma1    = 43;   // SDMA1_HWID              golden: 6.0.0 (bases == GC's)
constexpr uint16_t kLsdma    = 91;   // LSDMA_HWID              golden: 6.0.0
constexpr uint16_t kNbif     = 108;  // NBIF_HWID               golden: 4.3.0
constexpr uint16_t kSystemhub = 128; // SYSTEMHUB_HWID          golden: present
constexpr uint16_t kMp0      = 255;  // MP0_HWID   (PSP)        golden: 13.0.0
constexpr uint16_t kDmu      = 271;  // DMU_HWID   (DCN; Linux DCE_HWIP) golden: 3.2.0
}  // namespace hwid

class IpRegTable {
public:
	struct Entry {
		uint16_t hwId;
		uint8_t instance;
		uint8_t numBases;      // stored bases (<= discovery::kMaxBases)
		uint32_t base[discovery::kMaxBases];
	};

	// Rebuild from a successfully parsed discovery result. Returns the number of distinct (hw_id, instance) keys.
	uint32_t build(const discovery::Result &r);

	bool base(uint16_t hwId, uint8_t instance, uint8_t segment, uint32_t *outDword) const;
	bool regOffset(uint16_t hwId, uint8_t instance, uint8_t segment, uint32_t localOffset, uint32_t *outDword) const;

	uint32_t count() const { return count_; }
	uint32_t replaced() const { return replaced_; }  // duplicate (hw_id, instance) keys overwritten (Linux semantics)
	const Entry *find(uint16_t hwId, uint8_t instance) const;

private:
	Entry entries_[discovery::kMaxIps];
	uint32_t count_ = 0;
	uint32_t replaced_ = 0;
};

}  // namespace rdna3
