// SPDX-License-Identifier: MIT
// RDNA3Graphics — SMU firmware container parser. See smu_ucode.hpp.
#include "smu_ucode.hpp"

namespace rdna3 {
namespace smuucode {

namespace {
uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

int fail(SmcImage *o, int st)
{
	o->status = st;
	return st;
}

// [off, off + size) inside [lo, len)
bool inside(uint64_t off, uint64_t size, uint64_t lo, uint64_t len) { return off >= lo && off + size <= len; }
}  // namespace

int parseSmc(const uint8_t *data, uint32_t len, SmcImage *o)
{
	if (!o)
		return kErrNull;
	*o = SmcImage{};
	if (!data)
		return fail(o, kErrNull);
	if (len < kV2HeaderSize)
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
	o->ucodeStartAddr = le32(data + 32);

	if (o->sizeBytes != len)
		return fail(o, kErrSizeMismatch);
	if (o->hdrMajor != 2 || o->hdrMinor > 1)
		return fail(o, kErrHeaderVersion);
	if (o->ipMajor != 13)
		return fail(o, kErrIpVersion);
	if (o->headerSizeBytes < kV2HeaderSize || o->headerSizeBytes > len || o->ucodeArrayOffset < kV2HeaderSize ||
	    !inside(o->ucodeArrayOffset, o->ucodeSizeBytes, kV2HeaderSize, len))
		return fail(o, kErrHeaderLayout);
	if (o->ucodeSizeBytes == 0 || (o->ucodeSizeBytes & 3) || o->ucodeSizeBytes > kMaxUcode)
		return fail(o, kErrUcodeSize);

	const uint64_t ucodeEnd = (uint64_t)o->ucodeArrayOffset + o->ucodeSizeBytes;
	if (o->hdrMinor == 0) {
		o->pptOffset = le32(data + 36);
		o->pptSize = le32(data + 40);
		// an empty soft pptable is legal; a non-empty one must lie in the file after the ucode array
		if (o->pptSize && !inside(o->pptOffset, o->pptSize, ucodeEnd, len))
			return fail(o, kErrPptable);
	} else {
		o->pptableCount = le32(data + 36);
		o->pptableEntryOffset = le32(data + 40);
		if (o->pptableCount > kMaxPptables)
			return fail(o, kErrPptable);
		if (o->pptableCount &&
		    !inside(o->pptableEntryOffset, (uint64_t)o->pptableCount * kPptEntrySize, ucodeEnd, len))
			return fail(o, kErrPptable);
		for (uint32_t i = 0; i < o->pptableCount; i++) {
			const uint8_t *e = data + o->pptableEntryOffset + i * kPptEntrySize;
			Pptable &p = o->pptables[i];
			p.id = le32(e + 0);
			p.offsetBytes = le32(e + 4);
			p.sizeBytes = le32(e + 8);
			if (!p.sizeBytes || !inside(p.offsetBytes, p.sizeBytes, ucodeEnd, len))
				return fail(o, kErrPptable);
		}
	}
	o->status = kOk;
	return kOk;
}

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrNull: return "null";
	case kErrTooSmall: return "too-small";
	case kErrSizeMismatch: return "size-mismatch";
	case kErrHeaderVersion: return "header-version";
	case kErrIpVersion: return "ip-version";
	case kErrHeaderLayout: return "header-layout";
	case kErrUcodeSize: return "ucode-size";
	case kErrPptable: return "pptable";
	default: return "?";
	}
}

}  // namespace smuucode
}  // namespace rdna3
