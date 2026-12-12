// SPDX-License-Identifier: MIT
// RDNA3Graphics — IP register base table. See reg_base.hpp.
#include "reg_base.hpp"

namespace rdna3 {

const IpRegTable::Entry *IpRegTable::find(uint16_t hwId, uint8_t instance) const
{
	for (uint32_t i = 0; i < count_; i++)
		if (entries_[i].hwId == hwId && entries_[i].instance == instance) return &entries_[i];
	return nullptr;
}

uint32_t IpRegTable::build(const discovery::Result &r)
{
	count_ = 0;
	replaced_ = 0;
	if (r.status != discovery::kOk) return 0;
	for (uint32_t i = 0; i < r.ipCount && i < discovery::kMaxIps; i++) {
		const discovery::IpEntry &e = r.ips[i];
		Entry *slot = const_cast<Entry *>(find(e.hwId, e.instance));
		if (slot) {
			replaced_++;
		} else {
			if (count_ >= discovery::kMaxIps) break;
			slot = &entries_[count_++];
		}
		slot->hwId = e.hwId;
		slot->instance = e.instance;
		slot->numBases = e.basesStored;
		for (uint32_t k = 0; k < discovery::kMaxBases; k++) slot->base[k] = k < e.basesStored ? e.base[k] : 0;
	}
	return count_;
}

bool IpRegTable::base(uint16_t hwId, uint8_t instance, uint8_t segment, uint32_t *outDword) const
{
	const Entry *e = find(hwId, instance);
	if (!e || segment >= e->numBases || !outDword) return false;
	*outDword = e->base[segment];
	return true;
}

bool IpRegTable::regOffset(uint16_t hwId, uint8_t instance, uint8_t segment, uint32_t localOffset,
                           uint32_t *outDword) const
{
	uint32_t b;
	if (!outDword || !base(hwId, instance, segment, &b)) return false;
	if (localOffset > 0xFFFFFFFFu - b) return false;  // u32 overflow
	*outDword = b + localOffset;
	return true;
}

}  // namespace rdna3
