// SPDX-License-Identifier: MIT
// RDNA3Graphics — PSP SOS firmware container parser. See psp_ucode.hpp.
#include "psp_ucode.hpp"

namespace rdna3 {
namespace psp {

namespace {
uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

int fail(SosImage *o, int st)
{
	o->status = st;
	return st;
}
}  // namespace

const Component *SosImage::find(uint32_t type) const
{
	if (status != kOk)
		return nullptr;
	for (uint32_t i = 0; i < used && i < kMaxPackaging; i++)
		if (comp[i].type == type)
			return &comp[i];
	return nullptr;
}

int parseSos(const uint8_t *data, uint32_t len, SosImage *o)
{
	if (!o)
		return kErrNull;
	*o = SosImage{};
	if (!data)
		return fail(o, kErrNull);
	if (len < kCommonHeaderSize + 4)
		return fail(o, kErrTooSmall);

	o->sizeBytes = le32(data + 0);
	o->headerSizeBytes = le32(data + 4);
	o->hdrMajor = le16(data + 8);
	o->hdrMinor = le16(data + 10);
	o->ipMajor = le16(data + 12);
	o->ipMinor = le16(data + 14);
	o->ucodeVersion = le32(data + 16);
	o->ucodeSizeBytes = le32(data + 20);
	o->ucodeArrayOffset = le32(data + 24);
	o->crc32Field = le32(data + 28);

	if (o->sizeBytes != len)
		return fail(o, kErrSizeMismatch);
	if (o->hdrMajor != 2 || o->hdrMinor > 1)
		return fail(o, kErrHeaderVersion);

	const uint32_t descStart = o->hdrMinor == 1 ? 40u : 36u;
	if (len < descStart)
		return fail(o, kErrTooSmall);
	if (o->ucodeArrayOffset < descStart || o->ucodeArrayOffset > len ||
	    (uint64_t)o->ucodeArrayOffset + o->ucodeSizeBytes > len || o->ucodeSizeBytes == 0)
		return fail(o, kErrHeaderLayout);

	o->binCount = le32(data + 32);
	if (o->binCount == 0 || o->binCount >= kMaxPackaging)
		return fail(o, kErrBinCount);
	o->used = o->binCount;
	if (o->hdrMinor == 1) {
		o->auxIndex = le32(data + 36);
		if (o->auxIndex > o->binCount)
			return fail(o, kErrBinCount);
		o->used = o->binCount - o->auxIndex;  // psp_init_sos_microcode(), !psp_is_aux_sos_load_required()
		if (o->used == 0)
			return fail(o, kErrBinCount);
	}
	if ((uint64_t)descStart + (uint64_t)o->binCount * 16u > o->ucodeArrayOffset)
		return fail(o, kErrHeaderLayout);

	const uint64_t arrEnd = (uint64_t)o->ucodeArrayOffset + o->ucodeSizeBytes;
	for (uint32_t i = 0; i < o->used; i++) {
		const uint8_t *d = data + descStart + 16u * i;
		Component &c = o->comp[i];
		c.type = le32(d + 0);
		c.version = le32(d + 4);
		c.offsetBytes = le32(d + 8);
		c.sizeBytes = le32(d + 12);
		if (c.type == kTypeUnknown || c.type >= kTypeMax)
			return fail(o, kErrComponentType);
		const uint64_t start = (uint64_t)o->ucodeArrayOffset + c.offsetBytes;
		if (c.sizeBytes == 0 || c.sizeBytes > kPsp1Meg)
			return fail(o, kErrComponentSize);
		if (start + c.sizeBytes > arrEnd)
			return fail(o, kErrComponentBounds);
		c.fileOffset = (uint32_t)start;
		for (uint32_t k = 0; k < i; k++)
			if (o->comp[k].type == c.type)
				return fail(o, kErrDuplicate);
	}
	o->status = kOk;
	return kOk;
}

uint32_t crc32(const uint8_t *data, size_t len)
{
	uint32_t c = 0xFFFFFFFFu;
	if (!data)
		return 0;
	for (size_t i = 0; i < len; i++) {
		c ^= data[i];
		for (int k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
	}
	return c ^ 0xFFFFFFFFu;
}

const char *typeName(uint32_t t)
{
	static const char *const n[] = {"UNKNOWN", "SOS",     "SYS_DRV", "KDB",     "TOC",          "SPL",     "RL",
	                                "SOC_DRV", "INTF_DRV", "DBG_DRV", "RAS_DRV", "IPKEYMGR_DRV", "SPDM_DRV"};
	return t < kTypeMax ? n[t] : "INVALID";
}

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrNull: return "null";
	case kErrTooSmall: return "too-small";
	case kErrSizeMismatch: return "size-mismatch";
	case kErrHeaderVersion: return "header-version";
	case kErrHeaderLayout: return "header-layout";
	case kErrBinCount: return "bin-count";
	case kErrComponentType: return "component-type";
	case kErrComponentBounds: return "component-bounds";
	case kErrComponentSize: return "component-size";
	case kErrDuplicate: return "duplicate-component";
	default: return "?";
	}
}

}  // namespace psp
}  // namespace rdna3
