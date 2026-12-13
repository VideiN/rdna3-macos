// SPDX-License-Identifier: MIT
// RDNA3Graphics — Navi 31 non-PSP firmware parsers + upstream PSP autoload list (see gfx_ucode.hpp).
#include "gfx_ucode.hpp"

namespace rdna3 {
namespace gfxucode {

namespace {
inline uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
inline uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

constexpr uint32_t kCommonSize = 32;
// sizeof() of the upstream structs (amdgpu_ucode.h)
constexpr uint32_t kGfxV2Size = 60, kSdmaV2Size = 64, kMesV1Size = 72, kImuV1Size = 48, kRlcV23Size = 204;

struct Ctx {
	AutoloadList *out;
	int status;
};

// Checks the common header of one file: exact header version, ip major, size, header size.
int checkFile(const FileBlob &f, uint16_t major, uint16_t minor, uint16_t ipMajor, uint32_t structSize,
              CommonHeader *h)
{
	if (!f.data || !f.len)
		return kErrArgs;
	if (!parseCommon(f.data, f.len, h))
		return kErrTruncated;
	if (h->sizeBytes != f.len)
		return kErrSize;
	if (h->hdrMajor != major || h->hdrMinor != minor)
		return kErrHeaderVersion;
	if (h->ipMajor != ipMajor)
		return kErrIpVersion;
	if (h->headerSizeBytes < structSize || h->headerSizeBytes > f.len)
		return kErrHeaderSize;
	return kOk;
}

// A payload must be non-empty, dword sized, inside the file and after the header.
bool pieceOk(const FileBlob &f, const CommonHeader &h, uint32_t off, uint32_t size)
{
	if (!size || (size & 3) || size > kMaxPieceSize)
		return false;
	if (off < h.headerSizeBytes || off > f.len || size > f.len - off)
		return false;
	return true;
}

bool add(AutoloadList *o, uint32_t id, uint32_t type, int file, uint32_t off, uint32_t size, const char *name)
{
	if (o->count >= kMaxPieces)
		return false;
	o->pieces[o->count++] = Piece{id, type, file, off, size, name};
	o->totalBytes += size;
	return true;
}
}  // namespace

bool parseCommon(const uint8_t *d, uint32_t len, CommonHeader *h)
{
	if (!d || !h || len < kCommonSize)
		return false;
	h->sizeBytes = le32(d + 0);
	h->headerSizeBytes = le32(d + 4);
	h->hdrMajor = le16(d + 8);
	h->hdrMinor = le16(d + 10);
	h->ipMajor = le16(d + 12);
	h->ipMinor = le16(d + 14);
	h->ucodeVersion = le32(d + 16);
	h->ucodeSizeBytes = le32(d + 20);
	h->ucodeArrayOffset = le32(d + 24);
	h->crc32 = le32(d + 28);
	return true;
}

int buildAutoloadList(const FileBlob files[kFileCount], AutoloadList *out)
{
	if (!out)
		return kErrArgs;
	*out = AutoloadList{};
	out->badFile = -1;
	if (!files)
		return out->status = kErrArgs;
	auto fail = [&](int st, int file) {
		out->status = st;
		out->badFile = file;
		out->count = 0;
		out->totalBytes = 0;
		return st;
	};
	CommonHeader h[kFileCount] = {};

	// ---- validate every file first, collect the pieces in a table indexed by ucode id -------------------------
	struct Cand {
		bool present;
		uint32_t type;
		int file;
		uint32_t off, size;
		const char *name;
	};
	Cand c[64] = {};  // indexed by AMDGPU_UCODE_ID (< AMDGPU_UCODE_ID_MAXIMUM on Navi 31's subset)
	auto put = [&](uint32_t id, uint32_t type, int file, uint32_t off, uint32_t size, const char *name) -> bool {
		if (!pieceOk(files[file], h[file], off, size))
			return false;
		c[id] = Cand{true, type, file, off, size, name};
		return true;
	};
	int st;

	// sdma_6_0_0.bin: sdma_firmware_header_v2_0 (amdgpu_ucode_init_single_fw SDMA_UCODE_TH0/TH1)
	{
		const FileBlob &f = files[kFileSdma];
		if ((st = checkFile(f, 2, 0, 6, kSdmaV2Size, &h[kFileSdma])) != kOk)
			return fail(st, kFileSdma);
		const uint8_t *d = f.data;
		const uint32_t ctxSize = le32(d + 36), ctlOff = le32(d + 48), ctlSize = le32(d + 52);
		out->ver.sdma = h[kFileSdma].ucodeVersion;
		out->ver.sdmaFeature = le32(d + 32);
		if (!put(kIdSdmaTh0, kFwSdmaTh0, kFileSdma, h[kFileSdma].ucodeArrayOffset, ctxSize, "SDMA_UCODE_TH0") ||
		    !put(kIdSdmaTh1, kFwSdmaTh1, kFileSdma, ctlOff, ctlSize, "SDMA_UCODE_TH1"))
			return fail(kErrPiece, kFileSdma);
	}
	// gc_11_0_0_{pfp,me,mec}.bin: gfx_firmware_header_v2_0 (RS64): main ucode + data (stack) per pipe
	{
		struct G {
			int file;
			uint32_t mainId, mainType;
			const char *mainName;
			uint32_t nStacks;
			uint32_t stackId[4], stackType[4];
			const char *stackName[4];
			uint32_t *ver, *feat;
		} g[3] = {
			{kFilePfp, kIdRs64Pfp, kFwRs64Pfp, "CP_RS64_PFP", 2, {kIdRs64PfpP0, kIdRs64PfpP1}, {kFwRs64PfpP0, kFwRs64PfpP1},
			 {"CP_RS64_PFP_P0_STACK", "CP_RS64_PFP_P1_STACK"}, &out->ver.pfp, &out->ver.pfpFeature},
			{kFileMe, kIdRs64Me, kFwRs64Me, "CP_RS64_ME", 2, {kIdRs64MeP0, kIdRs64MeP1}, {kFwRs64MeP0, kFwRs64MeP1},
			 {"CP_RS64_ME_P0_STACK", "CP_RS64_ME_P1_STACK"}, &out->ver.me, &out->ver.meFeature},
			{kFileMec, kIdRs64Mec, kFwRs64Mec, "CP_RS64_MEC", 4,
			 {kIdRs64MecP0, kIdRs64MecP1, kIdRs64MecP2, kIdRs64MecP3},
			 {kFwRs64MecP0, kFwRs64MecP1, kFwRs64MecP2, kFwRs64MecP3},
			 {"CP_RS64_MEC_P0_STACK", "CP_RS64_MEC_P1_STACK", "CP_RS64_MEC_P2_STACK", "CP_RS64_MEC_P3_STACK"},
			 &out->ver.mec, &out->ver.mecFeature},
		};
		for (const G &x : g) {
			const FileBlob &f = files[x.file];
			if ((st = checkFile(f, 2, 0, 11, kGfxV2Size, &h[x.file])) != kOk)
				return fail(st, x.file);
			const uint8_t *d = f.data;
			const uint32_t ucSize = le32(d + 36), dataSize = le32(d + 44), dataOff = le32(d + 48);
			*x.ver = h[x.file].ucodeVersion;
			*x.feat = le32(d + 32);
			// CP_RS64_*: ucode_size_bytes (v2 field) at header.ucode_array_offset_bytes
			if (!put(x.mainId, x.mainType, x.file, h[x.file].ucodeArrayOffset, ucSize, x.mainName))
				return fail(kErrPiece, x.file);
			// *_STACK: data_size_bytes at data_offset_bytes (every stack is the same bytes)
			for (uint32_t i = 0; i < x.nStacks; i++)
				if (!put(x.stackId[i], x.stackType[i], x.file, dataOff, dataSize, x.stackName[i]))
					return fail(kErrPiece, x.file);
		}
	}
	// gc_11_0_0_mes_2.bin (pipe 0) / gc_11_0_0_mes1.bin (pipe 1): mes_firmware_header_v1_0
	{
		struct M {
			int file;
			uint32_t id, type, dataId, dataType;
			const char *name, *dataName;
			uint32_t *ver;
		} m[2] = {
			{kFileMes, kIdCpMes, kFwCpMes, kIdCpMesData, kFwMesStack, "CP_MES", "CP_MES_DATA", &out->ver.mes},
			{kFileMes1, kIdCpMes1, kFwCpMesKiq, kIdCpMes1Data, kFwMesKiqStack, "CP_MES1", "CP_MES1_DATA",
			 &out->ver.mesKiq},
		};
		for (const M &x : m) {
			const FileBlob &f = files[x.file];
			if ((st = checkFile(f, 1, 0, 11, kMesV1Size, &h[x.file])) != kOk)
				return fail(st, x.file);
			const uint8_t *d = f.data;
			if (f.len < kUnionHeaderSize + 25 * 4)
				return fail(kErrTruncated, x.file);
			*x.ver = le32(d + kUnionHeaderSize + 24 * 4) & kMesVersionMask;
			if (!put(x.id, x.type, x.file, le32(d + 40), le32(d + 36), x.name) ||
			    !put(x.dataId, x.dataType, x.file, le32(d + 52), le32(d + 48), x.dataName))
				return fail(kErrPiece, x.file);
		}
	}
	// gc_11_0_0_imu.bin: imu_firmware_header_v1_0. IMU_D starts right after IMU_I (Linux ignores
	// imu_dram_ucode_offset_bytes): ucode_array_offset + imu_iram_ucode_size_bytes.
	{
		const FileBlob &f = files[kFileImu];
		if ((st = checkFile(f, 1, 0, 11, kImuV1Size, &h[kFileImu])) != kOk)
			return fail(st, kFileImu);
		const uint8_t *d = f.data;
		const uint32_t iram = le32(d + 32), dram = le32(d + 40), base = h[kFileImu].ucodeArrayOffset;
		out->ver.imu = h[kFileImu].ucodeVersion;
		if (base > 0xFFFFFFFFu - iram || !put(kIdImuI, kFwImuI, kFileImu, base, iram, "IMU_I") ||
		    !put(kIdImuD, kFwImuD, kFileImu, base + iram, dram, "IMU_D"))
			return fail(kErrPiece, kFileImu);
	}
	// gc_11_0_0_rlc.bin: rlc_firmware_header_v2_3 (amdgpu_gfx_rlc_init_microcode v2_0 + v2_1 + v2_2 + v2_3)
	{
		const FileBlob &f = files[kFileRlc];
		if ((st = checkFile(f, 2, 3, 11, kRlcV23Size, &h[kFileRlc])) != kOk)
			return fail(st, kFileRlc);
		const uint8_t *d = f.data;
		out->rlcHdrMinor = h[kFileRlc].hdrMinor;
		out->ver.rlc = h[kFileRlc].ucodeVersion;
		out->ver.rlcFeature = le32(d + 32);
		out->ver.rlcp = le32(d + 172);
		out->ver.rlcv = le32(d + 188);
		struct R {
			uint32_t sizeAt, offAt, id, type;
			const char *name;
		} r[7] = {
			{116, 120, kIdRlcRestoreListCntl, kFwRlcRestoreListCntl, "RLC_RESTORE_LIST_CNTL"},
			{132, 136, kIdRlcRestoreListGpm, kFwRlcRestoreListGpm, "RLC_RESTORE_LIST_GPM_MEM"},
			{148, 152, kIdRlcRestoreListSrm, kFwRlcRestoreListSrm, "RLC_RESTORE_LIST_SRM_MEM"},
			{156, 160, kIdRlcIram, kFwRlcIram, "RLC_IRAM"},
			{164, 168, kIdRlcDram, kFwRlcDramBoot, "RLC_DRAM"},
			{180, 184, kIdRlcP, kFwRlcP, "RLC_P"},
			{196, 200, kIdRlcV, kFwRlcV, "RLC_V"},
		};
		for (const R &x : r) {
			const uint32_t size = le32(d + x.sizeAt);
			if (!size)
				continue;  // not registered (amdgpu_rlc.c: "if (..._size_bytes)") / fw_load_skip_check
			if (!put(x.id, x.type, kFileRlc, le32(d + x.offAt), size, x.name))
				return fail(kErrPiece, kFileRlc);
		}
		// RLC_G: default branch: header.ucode_size_bytes at header.ucode_array_offset_bytes
		if (!put(kIdRlcG, kFwRlcG, kFileRlc, h[kFileRlc].ucodeArrayOffset, h[kFileRlc].ucodeSizeBytes, "RLC_G"))
			return fail(kErrPiece, kFileRlc);
	}

	// ---- emit in AMDGPU_UCODE_ID order (psp_load_non_psp_fw walks adev->firmware.ucode[0..max)) ---------------
	for (uint32_t id = 0; id < 64; id++) {
		if (!c[id].present)
			continue;
		if (!add(out, id, c[id].type, c[id].file, c[id].off, c[id].size, c[id].name))
			return fail(kErrTooMany, c[id].file);
	}
	if (!out->count || out->pieces[out->count - 1].ucodeId != kIdRlcG)
		return fail(kErrPiece, kFileRlc);
	return out->status = kOk;
}

const char *statusName(int s)
{
	switch (s) {
	case kOk: return "ok";
	case kErrArgs: return "bad-args";
	case kErrTruncated: return "truncated";
	case kErrSize: return "size-mismatch";
	case kErrHeaderVersion: return "header-version";
	case kErrIpVersion: return "ip-version";
	case kErrHeaderSize: return "header-size";
	case kErrPiece: return "bad-piece";
	case kErrTooMany: return "too-many-pieces";
	default: return "?";
	}
}

const char *fileName(int f)
{
	switch (f) {
	case kFileSdma: return "sdma_6_0_0.bin";
	case kFilePfp: return "gc_11_0_0_pfp.bin";
	case kFileMe: return "gc_11_0_0_me.bin";
	case kFileMec: return "gc_11_0_0_mec.bin";
	case kFileMes: return "gc_11_0_0_mes_2.bin";
	case kFileMes1: return "gc_11_0_0_mes1.bin";
	case kFileImu: return "gc_11_0_0_imu.bin";
	case kFileRlc: return "gc_11_0_0_rlc.bin";
	default: return "?";
	}
}

}  // namespace gfxucode
}  // namespace rdna3
