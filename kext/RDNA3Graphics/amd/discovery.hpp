// SPDX-License-Identifier: MIT
// RDNA3Graphics — IP Discovery binary parser (freestanding C++17: no libc, no heap, no exceptions).
// Shared by the kext (macOS kernel) and the host unit test (Linux g++/clang++).
//
// Layout and rules follow Linux upstream (torvalds/linux 368c8aaaef5e, see
// third_party/amdgpu-headers/README.md):
//   include/discovery.h            binary_header(_v2), table_info, ip_discovery_header, die_header, ip / ip_v4
//   amdgpu/amdgpu_discovery.c      amdgpu_discovery_init / _table_check / _calculate_checksum /
//                                  _sysfs_recurse / _sysfs_ips (field semantics of the golden dump)
// Every read is bounds-checked against the buffer length; nothing is trusted from the blob.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace rdna3 {
namespace discovery {

// include/discovery.h
constexpr uint32_t kBinarySignature        = 0x28211407u;  // BINARY_SIGNATURE (bytes 07 14 21 28)
constexpr uint32_t kDiscoveryTableSignature = 0x53445049u; // DISCOVERY_TABLE_SIGNATURE "IPDS"
constexpr uint32_t kGcTableId              = 0x4347u;      // GC_TABLE_ID
constexpr uint32_t kHarvestTableSignature  = 0x56524148u;  // HARVEST_TABLE_SIGNATURE "HARV"
constexpr uint32_t kVcnInfoTableId         = 0x004E4356u;  // VCN_INFO_TABLE_ID
constexpr uint16_t kTableIpDiscovery = 0, kTableGc = 1, kTableHarvest = 2, kTableVcn = 3;
constexpr uint16_t kTotalTables = 7;                       // TOTAL_TABLES
constexpr size_t   kHarvestTableSize = 4 + 4 + 32 * 4;     // sizeof(struct harvest_table): hdr(4+4) + 32 x {u16,u16}

// amdgpu/amdgpu_discovery.h
constexpr uint64_t kTmrOffset = 64u << 10;                 // DISCOVERY_TMR_OFFSET: binary sits at vram_size - 64 KiB
constexpr uint32_t kTmrSize   = 10u << 10;                 // DISCOVERY_TMR_SIZE: bytes Linux reads (bare metal)
constexpr uint32_t kMaxRead   = 64u << 10;                 // our hard cap (binary_size is u16)

constexpr uint32_t kMaxIps   = 160;
constexpr uint32_t kMaxBases = 16;
constexpr uint32_t kMaxDies  = 16;

struct IpEntry {
	uint16_t die;
	uint16_t hwId;
	uint8_t  instance;      // ip->instance_number (sysfs "num_instance" and the instance directory name)
	uint8_t  major, minor, revision;
	uint8_t  harvest;       // low nibble of byte 7 for table version <= 2; 0 otherwise (v3/v4: sub_revision/variant)
	uint8_t  byte7;         // raw byte 7 (harvest:4|reserved:4 or sub_revision:4|variant:4)
	uint8_t  numBases;      // ip->num_base_address
	uint8_t  basesStored;   // min(numBases, kMaxBases)
	uint32_t base[kMaxBases];  // 32-bit; 64-bit tables collapsed to lower_32 & 0x3FFFFFFF like Linux
};

enum Status : int {
	kOk = 0,
	kErrShort = -1,          // buffer too small for a header / table / entry
	kErrSignature = -2,      // binary_signature != BINARY_SIGNATURE
	kErrBinaryChecksum = -3,
	kErrHeaderVersion = -4,  // binary_header.version_major not 0/1/2
	kErrTableSignature = -5, // a checked table's signature / id mismatch
	kErrTableChecksum = -6,
	kErrDie = -7,            // num_dies > 16, die_offset out of range, or die_id != index
	kErrTooMany = -8,        // more than kMaxIps instances
};

struct Result {
	int      status;
	uint32_t signature;
	uint16_t versionMajor, versionMinor;
	uint16_t binaryChecksum, binaryChecksumCalc;
	uint16_t binarySize;
	uint16_t ipTableOffset, ipTableSize, ipTableChecksum, ipTableChecksumCalc;
	uint16_t ipHeaderVersion;
	uint32_t ipHeaderId;
	uint16_t numDies;
	bool     base64;
	uint16_t tablesChecked;     // bitmask of tables whose signature+checksum passed
	uint32_t ipCount;           // entries stored in ips[]
	IpEntry  ips[kMaxIps];
};

// 16-bit byte sum, amdgpu_discovery_calculate_checksum
uint16_t checksum16(const uint8_t *data, size_t len);

// Parse a discovery binary. Returns r->status. r is fully (re)initialised.
int parse(const uint8_t *bin, size_t len, Result *r);

const char *statusName(int status);

}  // namespace discovery
}  // namespace rdna3
