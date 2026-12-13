// SPDX-License-Identifier: MIT
// RDNA3Graphics — PSP SOS firmware container parser (psp_13_0_0_sos.bin), freestanding C++17.
// Layout from torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/amdgpu/amdgpu_ucode.h:
//   struct common_firmware_header (32 bytes) { size_bytes, header_size_bytes, header_version_major/minor (u16),
//     ip_version_major/minor (u16), ucode_version, ucode_size_bytes, ucode_array_offset_bytes, crc32 }
//   struct psp_firmware_header_v2_0 { header; u32 psp_fw_bin_count; struct psp_fw_bin_desc psp_fw_bin[]; }
//   struct psp_firmware_header_v2_1 { header; u32 psp_fw_bin_count; u32 psp_aux_fw_bin_index; psp_fw_bin[]; }
//   struct psp_fw_bin_desc { u32 fw_type, fw_version, offset_bytes, size_bytes; }
// amdgpu_psp.c parse_psp_v2_bin_descriptor(): component start = file + ucode_array_offset_bytes + offset_bytes.
// amdgpu_psp.c psp_init_sos_microcode(): fw_bin_count >= UCODE_MAX_PSP_PACKAGING (26) is rejected; for v2.1 without
//   aux SOS (every MP0 except 13.0.6) the last psp_aux_fw_bin_index descriptors are skipped.
// amdgpu_ucode.c amdgpu_ucode_validate(): file size must equal header.size_bytes. Linux never checks header.crc32
//   (only prints it); integrity of the embedded copy is checked with a build-time CRC-32 instead (see bin2c.py).
// This parser is stricter than Linux: every descriptor and component must lie inside the file and inside the
// ucode array, sizes must be non-zero and <= PSP_1_MEG (psp_copy_fw() limit), types must be known, no duplicates.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace rdna3 {
namespace psp {

// enum psp_fw_type (amdgpu_ucode.h)
enum FwType : uint32_t {
	kTypeUnknown = 0,
	kTypeSos = 1,
	kTypeSysDrv = 2,
	kTypeKdb = 3,
	kTypeToc = 4,
	kTypeSpl = 5,
	kTypeRl = 6,
	kTypeSocDrv = 7,
	kTypeIntfDrv = 8,
	kTypeDbgDrv = 9,
	kTypeRasDrv = 10,
	kTypeIpKeyMgrDrv = 11,
	kTypeSpdmDrv = 12,
	kTypeMax = 13,
};

constexpr uint32_t kCommonHeaderSize = 32;
constexpr uint32_t kHeaderUnionSize = 0x100;      // union amdgpu_firmware_header raw[0x100]
constexpr uint32_t kMaxPackaging = ((kHeaderUnionSize - kCommonHeaderSize - 4) / 16) * 2;  // UCODE_MAX_PSP_PACKAGING = 26
constexpr uint32_t kPsp1Meg = 0x100000;           // PSP_1_MEG: fw_pri buffer size, psp_copy_fw() limit

enum Status : int {
	kOk = 0,
	kErrNull,
	kErrTooSmall,
	kErrSizeMismatch,     // file length != header.size_bytes (amdgpu_ucode_validate)
	kErrHeaderVersion,    // not v2.0 / v2.1
	kErrHeaderLayout,     // ucode array / descriptor table outside the file
	kErrBinCount,         // 0 or >= UCODE_MAX_PSP_PACKAGING, or aux index > count
	kErrComponentType,
	kErrComponentBounds,
	kErrComponentSize,    // 0 or > PSP_1_MEG
	kErrDuplicate,
};

struct Component {
	uint32_t type;
	uint32_t version;
	uint32_t offsetBytes;   // as stored (relative to the ucode array)
	uint32_t sizeBytes;
	uint32_t fileOffset;    // ucode_array_offset_bytes + offset_bytes
};

struct SosImage {
	int status;
	uint32_t sizeBytes, headerSizeBytes;
	uint16_t hdrMajor, hdrMinor, ipMajor, ipMinor;
	uint32_t ucodeVersion, ucodeSizeBytes, ucodeArrayOffset, crc32Field;
	uint32_t binCount;      // psp_fw_bin_count
	uint32_t auxIndex;      // v2.1 only
	uint32_t used;          // descriptors actually parsed (Linux semantics)
	Component comp[kMaxPackaging];

	const Component *find(uint32_t type) const;
};

int parseSos(const uint8_t *data, uint32_t len, SosImage *out);

// CRC-32 (IEEE 802.3, reflected, init/xorout 0xFFFFFFFF) == zlib.crc32 / Python binascii.crc32.
uint32_t crc32(const uint8_t *data, size_t len);

const char *typeName(uint32_t type);
const char *statusName(int status);

}  // namespace psp
}  // namespace rdna3
