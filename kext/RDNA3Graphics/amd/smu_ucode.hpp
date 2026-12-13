// SPDX-License-Identifier: MIT
// RDNA3Graphics — SMU (PMFW) firmware container parser (smu_13_0_0.bin), freestanding C++17.
// Layout from torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/amdgpu/amdgpu_ucode.h:
//   struct common_firmware_header (32 bytes, see psp_ucode.hpp)
//   struct smc_firmware_header_v1_0 { header; u32 ucode_start_addr; }                                   (36 bytes)
//   struct smc_firmware_header_v2_0 { v1_0; u32 ppt_offset_bytes; u32 ppt_size_bytes; }                  (44 bytes)
//   struct smc_firmware_header_v2_1 { v1_0; u32 pptable_count; u32 pptable_entry_offset; }               (44 bytes)
//   struct smc_soft_pptable_entry  { u32 id; u32 ppt_offset_bytes; u32 ppt_size_bytes; }                 (12 bytes)
// What PSP receives (GFX_CMD_ID_LOAD_IP_FW, GFX_FW_TYPE_SMU):
//   smu_v13_0.c smu_v13_0_init_microcode(): ucode[AMDGPU_UCODE_ID_SMC].fw = smu_13_0_0.bin (load_type PSP)
//   amdgpu_ucode.c amdgpu_ucode_init_single_fw() default branch:
//     ucode_size = header.ucode_size_bytes; bytes = file + header.ucode_array_offset_bytes  (memcpy to fw_buf)
//   The soft pptables (v2.x) are NOT part of that payload (smu_v13_0 reads them separately for the driver).
// amdgpu_ucode_validate(): file size must equal header.size_bytes. header.crc32 is never checked by Linux; the
// embedded copy is checked with a build-time zlib CRC-32 instead (tools/bin2c.py).
// This parser is stricter than Linux: header v2.0/v2.1 only, ip major 13, ucode/pptable regions inside the file
// and after the header, ucode size non-zero, 4-byte aligned and <= kMaxUcode.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace rdna3 {
namespace smuucode {

constexpr uint32_t kCommonHeaderSize = 32;
constexpr uint32_t kV1HeaderSize = 36;
constexpr uint32_t kV2HeaderSize = 44;
constexpr uint32_t kPptEntrySize = 12;
constexpr uint32_t kMaxPptables = 32;
constexpr uint32_t kMaxUcode = 0x400000;  // 4 MiB: size of the VRAM window reserved for the SMC payload

enum Status : int {
	kOk = 0,
	kErrNull,
	kErrTooSmall,
	kErrSizeMismatch,    // file length != header.size_bytes
	kErrHeaderVersion,   // not v2.0 / v2.1
	kErrIpVersion,       // ip major != 13
	kErrHeaderLayout,    // header_size_bytes / ucode array outside the file or overlapping the header
	kErrUcodeSize,       // 0, unaligned, or > kMaxUcode
	kErrPptable,         // v2.x pptable region / entry table outside the file, or too many entries
};

struct Pptable {
	uint32_t id, offsetBytes, sizeBytes;
};

struct SmcImage {
	int status;
	uint32_t sizeBytes, headerSizeBytes;
	uint16_t hdrMajor, hdrMinor, ipMajor, ipMinor;
	uint32_t ucodeVersion, ucodeSizeBytes, ucodeArrayOffset, crc32Field;
	uint32_t ucodeStartAddr;
	// v2.0
	uint32_t pptOffset, pptSize;
	// v2.1
	uint32_t pptableCount, pptableEntryOffset;
	Pptable pptables[kMaxPptables];

	// PSP LOAD_IP_FW payload (amdgpu_ucode_init_single_fw default branch)
	uint32_t payloadOffset() const { return ucodeArrayOffset; }
	uint32_t payloadSize() const { return ucodeSizeBytes; }
};

int parseSmc(const uint8_t *data, uint32_t len, SmcImage *out);
const char *statusName(int status);

}  // namespace smuucode
}  // namespace rdna3
