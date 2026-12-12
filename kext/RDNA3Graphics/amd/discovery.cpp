// SPDX-License-Identifier: MIT
// RDNA3Graphics — IP Discovery binary parser. See discovery.hpp for provenance.
#include "discovery.hpp"

namespace rdna3 {
namespace discovery {

namespace {

inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
inline uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
inline bool fits(size_t off, size_t n, size_t len) { return off <= len && n <= len - off; }

void zero(Result *r)
{
	uint8_t *p = reinterpret_cast<uint8_t *>(r);
	for (size_t i = 0; i < sizeof(*r); i++) p[i] = 0;
}

// binary_header (v0/v1): sig u32 @0, version_major u16 @4, version_minor u16 @6, binary_checksum u16 @8,
// binary_size u16 @10, table_list[7] @12. binary_header_v2: num_tables u16 @12, padding @14, table_list[] @16.
// table_info: offset u16, checksum u16, size u16, padding u16 (8 bytes).
bool tableInfo(const uint8_t *bin, size_t len, uint16_t vmaj, uint16_t id, uint16_t *off, uint16_t *csum)
{
	size_t at;
	if (vmaj == 2) {
		if (!fits(12, 2, len) || id >= rd16(bin + 12)) return false;
		at = 16 + (size_t)id * 8;
	} else {
		at = 12 + (size_t)id * 8;
	}
	if (!fits(at, 8, len)) return false;
	*off = rd16(bin + at);
	*csum = rd16(bin + at + 2);
	return true;
}

}  // namespace

uint16_t checksum16(const uint8_t *data, size_t len)
{
	uint16_t sum = 0;
	for (size_t i = 0; i < len; i++) sum = (uint16_t)(sum + data[i]);
	return sum;
}

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrShort: return "short-buffer";
	case kErrSignature: return "bad-binary-signature";
	case kErrBinaryChecksum: return "bad-binary-checksum";
	case kErrHeaderVersion: return "bad-header-version";
	case kErrTableSignature: return "bad-table-signature";
	case kErrTableChecksum: return "bad-table-checksum";
	case kErrDie: return "bad-die";
	case kErrTooMany: return "too-many-ips";
	default: return "unknown";
	}
}

int parse(const uint8_t *bin, size_t len, Result *r)
{
	zero(r);
	if (!bin || len < 12) return r->status = kErrShort;

	// amdgpu_discovery_verify_binary_signature
	r->signature = rd32(bin);
	if (r->signature != kBinarySignature) return r->status = kErrSignature;
	r->versionMajor = rd16(bin + 4);
	r->versionMinor = rd16(bin + 6);
	r->binaryChecksum = rd16(bin + 8);
	r->binarySize = rd16(bin + 10);
	if (r->versionMajor > 2) return r->status = kErrHeaderVersion;  // get_table_info_from_bin: 0,1,2 only

	// amdgpu_discovery_init: checksum of the binary after binary_checksum (offset 10) up to binary_size
	const size_t csumOff = 10;
	if (r->binarySize < csumOff || r->binarySize > len) return r->status = kErrShort;
	r->binaryChecksumCalc = checksum16(bin + csumOff, r->binarySize - csumOff);
	if (r->binaryChecksumCalc != r->binaryChecksum) return r->status = kErrBinaryChecksum;
	// Linux addresses tables relative to the whole read buffer (DISCOVERY_TMR_SIZE), not binary_size;
	// we do the same, but bounds-check every access against the buffer we actually have.
	const size_t blen = len;

	// amdgpu_discovery_table_check for the tables Linux verifies (check_table && offset && table_size)
	for (uint16_t id = 0; id <= kTableVcn; id++) {
		uint16_t off = 0, csum = 0;
		if (!tableInfo(bin, blen, r->versionMajor, id, &off, &csum)) {
			if (id == kTableIpDiscovery) return r->status = kErrShort;
			continue;
		}
		uint32_t act = 0, exp = 0, size = 0;
		switch (id) {
		case kTableIpDiscovery:
			if (!fits(off, 8, blen)) return r->status = kErrShort;
			act = rd32(bin + off); exp = kDiscoveryTableSignature; size = rd16(bin + off + 6);
			r->ipTableOffset = off; r->ipTableSize = (uint16_t)size; r->ipTableChecksum = csum;
			break;
		case kTableGc:  // gpu_info_header.size is u32; Linux reads it through le16_to_cpu (low 16 bits)
			if (!off) continue;
			if (!fits(off, 12, blen)) return r->status = kErrShort;
			act = rd32(bin + off); exp = kGcTableId; size = rd32(bin + off + 8) & 0xFFFFu;
			break;
		case kTableHarvest:
			if (!off) continue;
			if (!fits(off, 4, blen)) return r->status = kErrShort;
			act = rd32(bin + off); exp = kHarvestTableSignature; size = (uint32_t)kHarvestTableSize;
			break;
		case kTableVcn:
			if (!off) continue;
			if (!fits(off, 12, blen)) return r->status = kErrShort;
			act = rd32(bin + off); exp = kVcnInfoTableId; size = rd32(bin + off + 8);
			break;
		}
		if (!off || !size) continue;
		if (act != exp) return r->status = kErrTableSignature;
		if (!fits(off, size, blen)) return r->status = kErrShort;
		uint16_t calc = checksum16(bin + off, size);
		if (id == kTableIpDiscovery) r->ipTableChecksumCalc = calc;
		if (calc != csum) return r->status = kErrTableChecksum;
		r->tablesChecked |= (uint16_t)(1u << id);
	}
	if (!(r->tablesChecked & 1u)) return r->status = kErrTableSignature;  // IP_DISCOVERY must be present

	// ip_discovery_header: signature u32 @0, version u16 @4, size u16 @6, id u32 @8, num_dies u16 @12,
	// die_info[16] {die_id u16, die_offset u16} @14, then (version 4) base_addr_64_bit:1 @78
	const size_t ih = r->ipTableOffset;
	if (!fits(ih, 80, blen)) return r->status = kErrShort;
	r->ipHeaderVersion = rd16(bin + ih + 4);
	r->ipHeaderId = rd32(bin + ih + 8);
	r->numDies = rd16(bin + ih + 12);
	r->base64 = (r->ipHeaderVersion == 4) && (bin[ih + 78] & 1u);  // amdgpu_discovery_reg_base_init
	if (r->numDies > kMaxDies) return r->status = kErrDie;

	for (uint16_t d = 0; d < r->numDies; d++) {
		const uint16_t dieOff = rd16(bin + ih + 14 + (size_t)d * 4 + 2);  // absolute from binary start
		if (!fits(dieOff, 4, blen)) return r->status = kErrDie;
		const uint16_t dieId = rd16(bin + dieOff);
		const uint16_t numIps = rd16(bin + dieOff + 2);
		if (dieId != d) return r->status = kErrDie;  // reg_base_init checks die_id == index
		size_t at = (size_t)dieOff + 4;
		for (uint16_t i = 0; i < numIps; i++) {
			if (!fits(at, 8, blen)) return r->status = kErrShort;
			const uint8_t nb = bin[at + 3];
			const size_t entry = 8 + (size_t)nb * (r->base64 ? 8 : 4);  // struct_size(ip, base_address[_64], n)
			if (!fits(at, entry, blen)) return r->status = kErrShort;
			if (r->ipCount >= kMaxIps) return r->status = kErrTooMany;
			IpEntry &e = r->ips[r->ipCount++];
			e.die = d;
			e.hwId = rd16(bin + at);
			e.instance = bin[at + 2];
			e.numBases = nb;
			e.major = bin[at + 4];
			e.minor = bin[at + 5];
			e.revision = bin[at + 6];
			e.byte7 = bin[at + 7];
			e.harvest = (r->ipHeaderVersion <= 2) ? (uint8_t)(e.byte7 & 0xF) : 0;
			e.basesStored = nb < kMaxBases ? nb : (uint8_t)kMaxBases;
			for (uint8_t k = 0; k < e.basesStored; k++) {
				e.base[k] = r->base64 ? (uint32_t)(rd64(bin + at + 8 + (size_t)k * 8) & 0x3FFFFFFFu)
				                      : rd32(bin + at + 8 + (size_t)k * 4);
			}
			at += entry;
		}
	}
	return r->status = kOk;
}

}  // namespace discovery
}  // namespace rdna3
