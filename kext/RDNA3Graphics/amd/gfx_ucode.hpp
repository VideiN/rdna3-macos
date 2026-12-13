// SPDX-License-Identifier: MIT
// RDNA3Graphics — strict parsers for the Navi 31 (GC 11.0.0 / SDMA 6.0.0) non-PSP firmware files and the
// upstream-exact PSP autoload list (freestanding C++17, no allocation; host-testable).
//
// Reference: torvalds/linux 368c8aaaef5e
//   amdgpu_ucode.h            common_firmware_header, gfx_firmware_header_v2_0, rlc_firmware_header_v2_0..v2_3,
//                             sdma_firmware_header_v2_0, imu_firmware_header_v1_0, mes_firmware_header_v1_0,
//                             enum AMDGPU_UCODE_ID (= PSP load order in psp_load_non_psp_fw())
//   amdgpu_ucode.c            amdgpu_ucode_init_single_fw(): per-ucode payload (size, offset) for AMDGPU_FW_LOAD_PSP
//   amdgpu_psp.c              psp_get_fw_type(): AMDGPU_UCODE_ID -> GFX_FW_TYPE (psp_gfx_if.h)
//   gfx_v11_0.c               gfx_v11_0_init_microcode(): pfp header v2.0 -> rs64_enable; RS64 PFP/ME (+P0/P1 stacks),
//                             RS64 MEC (+P0..P3 stacks), rlc (amdgpu_gfx_rlc_init_microcode v2.x), imu
//   amdgpu_rlc.c              v2_1: restore lists registered only when their size != 0; v2_2 IRAM/DRAM; v2_3 RLC_P/V
//   amdgpu_sdma.c             header v2: SDMA_UCODE_TH0 + SDMA_UCODE_TH1 (one copy for both instances)
//   imu_v11_0.c               IMU_I / IMU_D
//   amdgpu_mes.c, mes_v11_0.c pipe 0 (sched): gc_11_0_0_mes_2.bin -> CP_MES/CP_MES_DATA; pipe 1 (KIQ, enable_mes_kiq):
//                             gc_11_0_0_mes1.bin -> CP_MES1/CP_MES1_DATA; fw_version = ucode_ptr[24] & 0xfff with
//                             ucode_ptr = data + sizeof(union amdgpu_firmware_header) (0x100)
//   amdgpu_psp.c              fw_load_skip_check(): ucode_size == 0 -> skipped
#pragma once

#include <stdint.h>

namespace rdna3 {
namespace gfxucode {

// enum AMDGPU_UCODE_ID (amdgpu_ucode.h) -- numeric values, only the ones used on Navi 31
enum UcodeId : uint32_t {
	kIdSdmaTh0 = 10, kIdSdmaTh1 = 11,
	kIdRs64Pfp = 16, kIdRs64Me = 17, kIdRs64Mec = 18,
	kIdRs64PfpP0 = 19, kIdRs64PfpP1 = 20, kIdRs64MeP0 = 21, kIdRs64MeP1 = 22,
	kIdRs64MecP0 = 23, kIdRs64MecP1 = 24, kIdRs64MecP2 = 25, kIdRs64MecP3 = 26,
	kIdCpMes = 35, kIdCpMesData = 36, kIdCpMes1 = 37, kIdCpMes1Data = 38,
	kIdImuI = 39, kIdImuD = 40,
	kIdRlcRestoreListCntl = 46, kIdRlcRestoreListGpm = 47, kIdRlcRestoreListSrm = 48,
	kIdRlcIram = 49, kIdRlcDram = 50, kIdRlcP = 53, kIdRlcV = 54, kIdRlcG = 55,
};

// enum psp_gfx_fw_type (psp_gfx_if.h), as mapped by psp_get_fw_type()
enum FwType : uint32_t {
	kFwRlcV = 7, kFwRlcG = 8, kFwRlcRestoreListCntl = 19, kFwRlcRestoreListGpm = 20, kFwRlcRestoreListSrm = 21,
	kFwRlcP = 25, kFwRlcIram = 26, kFwCpMes = 33, kFwMesStack = 34, kFwRlcDramBoot = 48,
	kFwImuI = 68, kFwImuD = 69, kFwSdmaTh0 = 71, kFwSdmaTh1 = 72,
	kFwCpMesKiq = 81, kFwMesKiqStack = 82,
	kFwRs64Pfp = 87, kFwRs64Me = 88, kFwRs64Mec = 89, kFwRs64PfpP0 = 90, kFwRs64PfpP1 = 91,
	kFwRs64MeP0 = 92, kFwRs64MeP1 = 93, kFwRs64MecP0 = 94, kFwRs64MecP1 = 95, kFwRs64MecP2 = 96, kFwRs64MecP3 = 97,
};

// the firmware files (gfx_v11_0 / sdma_v6_0 / imu_v11_0 / mes_v11_0 requests for GC 11.0.0 rev 0xC8, non-kicker)
enum FileId : int {
	kFileSdma = 0,   // sdma_6_0_0.bin       sdma_firmware_header_v2_0
	kFilePfp,        // gc_11_0_0_pfp.bin    gfx_firmware_header_v2_0
	kFileMe,         // gc_11_0_0_me.bin     gfx_firmware_header_v2_0
	kFileMec,        // gc_11_0_0_mec.bin    gfx_firmware_header_v2_0
	kFileMes,        // gc_11_0_0_mes_2.bin  mes_firmware_header_v1_0 (sched pipe)
	kFileMes1,       // gc_11_0_0_mes1.bin   mes_firmware_header_v1_0 (KIQ pipe)
	kFileImu,        // gc_11_0_0_imu.bin    imu_firmware_header_v1_0
	kFileRlc,        // gc_11_0_0_rlc.bin    rlc_firmware_header_v2_3
	kFileCount
};

enum Status : int {
	kOk = 0,
	kErrArgs = 40,       // null / missing file
	kErrTruncated,       // file shorter than its header
	kErrSize,            // common header size_bytes != file length
	kErrHeaderVersion,   // header_version major.minor not the one this file must have
	kErrIpVersion,       // ip_version_major unexpected
	kErrHeaderSize,      // header_size_bytes smaller than the struct
	kErrPiece,           // a payload is out of the file, overlaps the header, unaligned, or too large
	kErrTooMany,         // autoload list overflow
};

struct FileBlob {
	const uint8_t *data;
	uint32_t len;
};

// common_firmware_header (32 bytes)
struct CommonHeader {
	uint32_t sizeBytes, headerSizeBytes;
	uint16_t hdrMajor, hdrMinor, ipMajor, ipMinor;
	uint32_t ucodeVersion, ucodeSizeBytes, ucodeArrayOffset, crc32;
};

// One LOAD_IP_FW payload: bytes [offset, offset + size) of file `file`.
struct Piece {
	uint32_t ucodeId;     // AMDGPU_UCODE_ID
	uint32_t fwType;      // GFX_FW_TYPE
	int file;             // FileId
	uint32_t offset;
	uint32_t size;
	const char *name;
};

constexpr uint32_t kMaxPieceSize = 0x00100000u;   // 1 MiB; the largest Navi 31 piece is RS64 MEC 0x41300
constexpr uint32_t kMaxPieces = 32;
constexpr uint32_t kUnionHeaderSize = 0x100;     // sizeof(union amdgpu_firmware_header)
constexpr uint32_t kMesVersionMask = 0x00000fff; // AMDGPU_MES_VERSION_MASK

struct Versions {
	uint32_t sdma, pfp, me, mec, mes, mesKiq, imu, rlc, rlcp, rlcv;   // as Linux reports them
	uint32_t sdmaFeature, pfpFeature, meFeature, mecFeature, rlcFeature;
};

struct AutoloadList {
	int status;
	int badFile;          // FileId of the first file that failed (or -1)
	uint32_t count;
	Piece pieces[kMaxPieces];   // in AMDGPU_UCODE_ID order; the last one is RLC_G (then GFX_CMD_ID_AUTOLOAD_RLC)
	uint32_t totalBytes;
	Versions ver;
	uint16_t rlcHdrMinor;
};

bool parseCommon(const uint8_t *d, uint32_t len, CommonHeader *h);

// Build the upstream-exact load list from the 8 files (indexed by FileId).
int buildAutoloadList(const FileBlob files[kFileCount], AutoloadList *out);

const char *statusName(int s);
const char *fileName(int f);

}  // namespace gfxucode
}  // namespace rdna3
