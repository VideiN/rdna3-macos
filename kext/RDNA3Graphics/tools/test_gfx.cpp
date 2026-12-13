// SPDX-License-Identifier: MIT
// Host unit tests for amd/gfx_ucode, amd/ih6 and the psp13 non-PSP firmware load + AUTOLOAD_RLC (ASan/UBSan).
//   test_gfx <firmware dir>   (sdma_6_0_0.bin, gc_11_0_0_{pfp,me,mec,mes_2,mes1,imu,rlc}.bin)
// The real firmware is parsed and checked against golden-dump/amdgpu_firmware_info.txt; IH 6.0 and the PSP ring run
// against simulated devices.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "amd/gfx_ucode.hpp"
#include "amd/ih6.hpp"
#include "amd/psp13.hpp"

using namespace rdna3;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond)                                                                    \
	do {                                                                               \
		if (cond) {                                                                    \
			g_pass++;                                                                  \
		} else {                                                                       \
			g_fail++;                                                                  \
			std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
		}                                                                              \
	} while (0)

static std::vector<uint8_t> readFile(const std::string &p)
{
	std::vector<uint8_t> v;
	FILE *f = std::fopen(p.c_str(), "rb");
	if (!f) return v;
	uint8_t buf[65536];
	size_t n;
	while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) v.insert(v.end(), buf, buf + n);
	std::fclose(f);
	return v;
}
static void put32(std::vector<uint8_t> &v, size_t off, uint32_t x)
{
	for (int i = 0; i < 4; i++) v[off + i] = (uint8_t)(x >> (8 * i));
}
static void put16(std::vector<uint8_t> &v, size_t off, uint16_t x)
{
	v[off] = (uint8_t)x;
	v[off + 1] = (uint8_t)(x >> 8);
}

static std::vector<uint8_t> g_files[gfxucode::kFileCount];

static void blobs(std::vector<uint8_t> (&f)[gfxucode::kFileCount], gfxucode::FileBlob (&b)[gfxucode::kFileCount])
{
	for (int i = 0; i < gfxucode::kFileCount; i++) b[i] = gfxucode::FileBlob{f[i].data(), (uint32_t)f[i].size()};
}

// ---------------------------------------------------------------------------------------------------------------
// gfx_ucode
// ---------------------------------------------------------------------------------------------------------------
struct Expect {
	uint32_t id, type;
	int file;
	uint32_t off, size;
};
// From the headers of the files in third_party/firmware/navi31 and amdgpu_ucode_init_single_fw() (PSP branch).
static const Expect kExpect[] = {
	{10, 71, gfxucode::kFileSdma, 0x100, 0x4400},     // SDMA_UCODE_TH0: ctx_ucode_size @ ucode_array_offset
	{11, 72, gfxucode::kFileSdma, 0x4500, 0x4200},    // SDMA_UCODE_TH1: ctl_ucode_size @ ctl_ucode_offset
	{16, 87, gfxucode::kFilePfp, 0x100, 0x169a0},     // CP_RS64_PFP
	{17, 88, gfxucode::kFileMe, 0x100, 0x2adf0},      // CP_RS64_ME
	{18, 89, gfxucode::kFileMec, 0x100, 0x41300},     // CP_RS64_MEC
	{19, 90, gfxucode::kFilePfp, 0x16aa0, 0x22000},   // PFP P0 stack
	{20, 91, gfxucode::kFilePfp, 0x16aa0, 0x22000},   // PFP P1 stack
	{21, 92, gfxucode::kFileMe, 0x2aef0, 0x22000},    // ME P0 stack
	{22, 93, gfxucode::kFileMe, 0x2aef0, 0x22000},    // ME P1 stack
	{23, 94, gfxucode::kFileMec, 0x41400, 0x22000},   // MEC P0..P3 stacks
	{24, 95, gfxucode::kFileMec, 0x41400, 0x22000},
	{25, 96, gfxucode::kFileMec, 0x41400, 0x22000},
	{26, 97, gfxucode::kFileMec, 0x41400, 0x22000},
	{35, 33, gfxucode::kFileMes, 0x100, 0x1f4f0},     // CP_MES (mes_2)
	{36, 34, gfxucode::kFileMes, 0x1f5f0, 0x20000},   // CP_MES_DATA
	{37, 81, gfxucode::kFileMes1, 0x100, 0x15380},    // CP_MES1 (KIQ)
	{38, 82, gfxucode::kFileMes1, 0x15480, 0x20000},  // CP_MES1_DATA
	{39, 68, gfxucode::kFileImu, 0x100, 0x10200},     // IMU_I
	{40, 69, gfxucode::kFileImu, 0x10300, 0x10200},   // IMU_D = array offset + iram size
	{47, 20, gfxucode::kFileRlc, 0x6300, 0xa00},      // RLC_RESTORE_LIST_GPM_MEM (CNTL size 0 -> absent)
	{48, 21, gfxucode::kFileRlc, 0x6d00, 0x8f20},     // RLC_RESTORE_LIST_SRM_MEM
	{49, 26, gfxucode::kFileRlc, 0xfc20, 0x10200},    // RLC_IRAM
	{50, 48, gfxucode::kFileRlc, 0x1fe20, 0x8200},    // RLC_DRAM (GFX_FW_TYPE_RLC_DRAM_BOOT)
	{53, 25, gfxucode::kFileRlc, 0x28020, 0x2200},    // RLC_P
	{54, 7, gfxucode::kFileRlc, 0x2a220, 0x3200},     // RLC_V
	{55, 8, gfxucode::kFileRlc, 0x100, 0x6200},       // RLC_G (then AUTOLOAD_RLC)
};

static int buildMut(std::vector<uint8_t> (&f)[gfxucode::kFileCount], gfxucode::AutoloadList *o)
{
	gfxucode::FileBlob b[gfxucode::kFileCount];
	blobs(f, b);
	return gfxucode::buildAutoloadList(b, o);
}

static void testGfxUcode()
{
	static gfxucode::AutoloadList L;
	CHECK(buildMut(g_files, &L) == gfxucode::kOk);
	const uint32_t n = sizeof(kExpect) / sizeof(kExpect[0]);
	CHECK(L.count == n);
	uint32_t total = 0;
	for (uint32_t i = 0; i < n && i < L.count; i++) {
		const gfxucode::Piece &p = L.pieces[i];
		const bool ok = p.ucodeId == kExpect[i].id && p.fwType == kExpect[i].type && p.file == kExpect[i].file &&
		                p.offset == kExpect[i].off && p.size == kExpect[i].size;
		if (!ok)
			std::fprintf(stderr, "  piece %u: id %u type %u file %d off 0x%x size 0x%x\n", i, p.ucodeId, p.fwType,
			             p.file, p.offset, p.size);
		CHECK(ok);
		total += p.size;
	}
	CHECK(L.totalBytes == total);
	CHECK(L.count && L.pieces[L.count - 1].ucodeId == gfxucode::kIdRlcG);
	// golden-dump/amdgpu_firmware_info.txt
	CHECK(L.ver.sdma == 0x1b && L.ver.sdmaFeature == 60);
	CHECK(L.ver.pfp == 0xa50 && L.ver.pfpFeature == 29);
	CHECK(L.ver.me == 0x9a6 && L.ver.meFeature == 29);
	CHECK(L.ver.mec == 0xa78 && L.ver.mecFeature == 29);
	CHECK(L.ver.mes == 0x86 && L.ver.mesKiq == 0x104);
	CHECK(L.ver.imu == 0x0b1f4b00);
	CHECK(L.ver.rlc == 0x80 && L.ver.rlcFeature == 1 && L.ver.rlcp == 0x19 && L.ver.rlcv == 0x22);
	CHECK(L.rlcHdrMinor == 3);
	std::printf("gfx_ucode: %u pieces, %u bytes; SDMA 0x%x/%u PFP 0x%x ME 0x%x MEC 0x%x MES 0x%x KIQ 0x%x IMU 0x%08x "
	            "RLC 0x%x P 0x%x V 0x%x\n",
	            L.count, L.totalBytes, L.ver.sdma, L.ver.sdmaFeature, L.ver.pfp, L.ver.me, L.ver.mec, L.ver.mes,
	            L.ver.mesKiq, L.ver.imu, L.ver.rlc, L.ver.rlcp, L.ver.rlcv);
	for (uint32_t i = 0; i < L.count; i++)
		std::printf("  %2u %-26s id %2u type %2u %-20s off 0x%05x size 0x%05x\n", i, L.pieces[i].name,
		            L.pieces[i].ucodeId, L.pieces[i].fwType, gfxucode::fileName(L.pieces[i].file), L.pieces[i].offset,
		            L.pieces[i].size);

	// ---- negative cases (each must fail with the right status and the right file) ----
	struct Neg {
		const char *what;
		int file;
		void (*mut)(std::vector<uint8_t> &);
		int want;
	};
	const Neg negs[] = {
		{"sdma truncated to 16 B", gfxucode::kFileSdma, [](std::vector<uint8_t> &v) { v.resize(16); }, gfxucode::kErrTruncated},
		{"pfp size_bytes != len", gfxucode::kFilePfp, [](std::vector<uint8_t> &v) { v.pop_back(); }, gfxucode::kErrSize},
		{"rlc header v2.4", gfxucode::kFileRlc, [](std::vector<uint8_t> &v) { put16(v, 10, 4); }, gfxucode::kErrHeaderVersion},
		{"mec header v1.0", gfxucode::kFileMec, [](std::vector<uint8_t> &v) { put16(v, 8, 1); }, gfxucode::kErrHeaderVersion},
		{"sdma ip major 5", gfxucode::kFileSdma, [](std::vector<uint8_t> &v) { put16(v, 12, 5); }, gfxucode::kErrIpVersion},
		{"imu ip major 12", gfxucode::kFileImu, [](std::vector<uint8_t> &v) { put16(v, 12, 12); }, gfxucode::kErrIpVersion},
		{"mes header_size 40", gfxucode::kFileMes, [](std::vector<uint8_t> &v) { put32(v, 4, 40); }, gfxucode::kErrHeaderSize},
		{"sdma TH1 past EOF", gfxucode::kFileSdma, [](std::vector<uint8_t> &v) { put32(v, 52, 0x8000); }, gfxucode::kErrPiece},
		{"me stack size 0", gfxucode::kFileMe, [](std::vector<uint8_t> &v) { put32(v, 44, 0); }, gfxucode::kErrPiece},
		{"mec ucode unaligned", gfxucode::kFileMec, [](std::vector<uint8_t> &v) { put32(v, 36, 0x41302); }, gfxucode::kErrPiece},
		{"mes data inside header", gfxucode::kFileMes, [](std::vector<uint8_t> &v) { put32(v, 52, 0x10); }, gfxucode::kErrPiece},
		{"mes1 data offset ~0", gfxucode::kFileMes1, [](std::vector<uint8_t> &v) { put32(v, 52, 0xFFFFFFF0u); }, gfxucode::kErrPiece},
		{"imu dram past EOF", gfxucode::kFileImu, [](std::vector<uint8_t> &v) { put32(v, 40, 0x10204); }, gfxucode::kErrPiece},
		{"imu iram 2 MiB", gfxucode::kFileImu, [](std::vector<uint8_t> &v) { put32(v, 32, 0x200000); }, gfxucode::kErrPiece},
		{"rlc iram offset past EOF", gfxucode::kFileRlc, [](std::vector<uint8_t> &v) { put32(v, 160, (uint32_t)v.size()); }, gfxucode::kErrPiece},
		{"rlc_g size 0", gfxucode::kFileRlc, [](std::vector<uint8_t> &v) { put32(v, 20, 0); }, gfxucode::kErrPiece},
		{"pfp empty", gfxucode::kFilePfp, [](std::vector<uint8_t> &v) { v.clear(); }, gfxucode::kErrArgs},
		{"mes2 shorter than union+100", gfxucode::kFileMes, [](std::vector<uint8_t> &v) { v.resize(0x120); put32(v, 0, 0x120); }, gfxucode::kErrTruncated},
	};
	for (const Neg &ng : negs) {
		std::vector<uint8_t> f[gfxucode::kFileCount];
		for (int i = 0; i < gfxucode::kFileCount; i++) f[i] = g_files[i];
		ng.mut(f[ng.file]);
		static gfxucode::AutoloadList o;
		const int st = buildMut(f, &o);
		CHECK(st == ng.want && o.badFile == ng.file && o.count == 0);
		std::printf("  negative ok: %-30s -> %s (%s)\n", ng.what, gfxucode::statusName(st), gfxucode::fileName(o.badFile));
	}
	{  // rlc restore-list CNTL with a size becomes a piece (amdgpu_rlc.c registers it when size != 0)
		std::vector<uint8_t> f[gfxucode::kFileCount];
		for (int i = 0; i < gfxucode::kFileCount; i++) f[i] = g_files[i];
		put32(f[gfxucode::kFileRlc], 116, 0x100);
		static gfxucode::AutoloadList o;
		CHECK(buildMut(f, &o) == gfxucode::kOk && o.count == n + 1 && o.pieces[19].ucodeId == 46 &&
		      o.pieces[19].fwType == 19 && o.pieces[19].offset == 0x6300 && o.pieces[19].size == 0x100);
	}
	CHECK(gfxucode::buildAutoloadList(nullptr, nullptr) == gfxucode::kErrArgs);
}

// ---------------------------------------------------------------------------------------------------------------
// IH 6.0
// ---------------------------------------------------------------------------------------------------------------
struct IhDev {
	std::map<uint32_t, uint32_t> reg;
	std::vector<std::pair<uint32_t, uint32_t>> writes;
	std::vector<std::pair<uint64_t, uint32_t>> zeroed;
	uint64_t us = 0;
	bool zeroFail = false;
	uint32_t rd(uint32_t dw) { return reg.count(dw) ? reg[dw] : 0; }
	static uint32_t r(void *c, uint32_t dw) { return static_cast<IhDev *>(c)->rd(dw); }
	static void w(void *c, uint32_t dw, uint32_t v)
	{
		IhDev *d = static_cast<IhDev *>(c);
		d->writes.push_back({dw, v});
		d->reg[dw] = v;
	}
	static void ud(void *c, uint32_t x) { static_cast<IhDev *>(c)->us += x; }
	static void md(void *c, uint32_t x) { static_cast<IhDev *>(c)->us += 1000ull * x; }
	static bool z(void *c, uint64_t off, uint32_t len)
	{
		IhDev *d = static_cast<IhDev *>(c);
		d->zeroed.push_back({off, len});
		return !d->zeroFail;
	}
	RegIo io() { return RegIo{this, r, w, ud, md}; }
};

// golden OSSSYS base[0] 0x10A0, MMHUB base[0] 0x1A000
static const ih6::Regs kIhRegs = {0x1120, 0x1121, 0x1122, 0x1123, 0x1124, 0x1125, 0x1126, 0x1127,
                                  0x1160, 0x1161, 0x112C, 0x117A, 0x1175, 0x1191};
static const ih6::ApertureRegs kApRegs = {0x1A8EC, 0x1A8ED, 0x1A8F0, 0x1A8EF, 0x1A8EE, 0x1A8F1,
                                          0x1A8F2, 0x1A8D8, 0x1A8D9, 0x1A8F3, 0x1A740, 0x1A700};

static void testIh()
{
	const uint64_t fb = 0x8000000000ull;
	const ih6::Layout lay{fb, 0x500000, ih6::kRingSize, 0x540000};
	// ih_v6_0_rb_cntl() for a 256 KiB ring with MSI: RB_SIZE 16, MC_SPACE 4, OVERFLOW_CLEAR/ENABLE, WB, SNOOP, REARM
	CHECK(ih6::rbCntlValue(0, ih6::kRingSize, true) == 0xC0310120u);
	CHECK(ih6::rbCntlValue(0xFFFFFFFFu, ih6::kRingSize, false) ==
	      ((0xFFFFFFFFu & ~0x7F60003Eu) | 0x40000020u | 0x80000000u));

	auto programAperture = [&](IhDev &d, uint32_t fbBase, uint32_t fbTop, uint32_t sysLo, uint32_t sysHi) {
		d.reg[kApRegs.fbLocationBase] = fbBase;
		d.reg[kApRegs.fbLocationTop] = fbTop;
		d.reg[kApRegs.sysApertureLow] = sysLo;
		d.reg[kApRegs.sysApertureHigh] = sysHi;
	};
	const uint64_t lo = fb + lay.ringOff, hi = fb + lay.wptrOff + 4;
	{  // Linux values for this board: FB 0x8000..0x85FE (24 GiB), system aperture = FB range (>> 18)
		IhDev d;
		programAperture(d, 0x8000, 0x85FE, 0x200000, 0x217FBF);
		ih6::Aperture ap;
		ih6::readAperture(d.io(), kApRegs, lo, hi, &ap);
		CHECK(ap.covered && ap.fbStart == fb && ap.fbEnd == 0x85FEFFFFFFull && ap.sysLow == fb &&
		      ap.sysHigh == 0x85FEFFFFFFull);
		CHECK(d.writes.empty());
		d.reg[kIhRegs.rbCntl] = 0x00000000;
		d.reg[kIhRegs.ihCntl2] = 0x00000010;
		d.reg[kIhRegs.rbCntlRing1] = 0x0000F000;
		ih6::InitResult res;
		ih6::MemZero mz{&d, IhDev::z};
		CHECK(ih6::init(d.io(), kIhRegs, lay, ap, mz, true, &res) == ih6::kOk);
		CHECK(d.zeroed.size() == 2 && d.zeroed[0] == std::make_pair((uint64_t)0x500000, ih6::kRingSize) &&
		      d.zeroed[1] == std::make_pair((uint64_t)0x540000, 4u));
		const std::vector<std::pair<uint32_t, uint32_t>> want = {
			{0x1120, 0x00000000}, {0x1123, 0}, {0x1124, 0},          // toggle_interrupts(false)
			{0x1121, 0x80005000}, {0x1122, 0x00},                    // RB_BASE = mc >> 8, RB_BASE_HI = (mc >> 40) & 0xff
			{0x1120, 0xC0310120},                                    // rb_cntl | RPTR_REARM
			{0x1126, 0x00540000}, {0x1125, 0x80},                    // WPTR_ADDR_LO/HI
			{0x1124, 0}, {0x1123, 0}, {0x1127, 0},                   // WPTR, RPTR, DOORBELL_RPTR (ENABLE 0)
			{0x117A, 0x00040000}, {0x1175, 0x00000008}, {0x1191, 3}, // storm client 18, flood, MSI storm delay 3
			{0x1120, 0x40310121}, {0x1120, 0xC0310121}, {0x1120, 0x40330121},  // RB_ENABLE, clear pulse, ENABLE_INTR
			{0x112C, 0x00000000}, {0x1161, 0x00000108},              // self-int threshold 0, timeout 8 + enable
		};
		CHECK(d.writes == want);
		if (d.writes != want)
			for (auto &w : d.writes) std::fprintf(stderr, "    wr 0x%x <- 0x%08x\n", w.first, w.second);
		CHECK(res.writes == want.size() && res.rbCntlAfter == 0x40330121 && res.rbBaseAfter == 0x80005000);
		std::printf("ih6 sim: init ok, %u writes, IH_RB_CNTL 0x%08x, RB_BASE 0x%08x/0x%x, WPTR_ADDR 0x%x:%08x\n",
		            res.writes, res.rbCntlAfter, res.rbBaseAfter, res.rbBaseHiAfter, res.wptrAddrHiAfter,
		            res.wptrAddrLoAfter);

		// ack: wptr 0x60 (3 IVs) -> rptr 0x60
		d.writes.clear();
		d.reg[kIhRegs.rbWptr] = 0x60;
		uint32_t wp = 0;
		CHECK(ih6::ackAll(d.io(), kIhRegs, ih6::kRingSize, &wp) == 3 && wp == 0x60);
		CHECK(d.writes.size() == 1 && d.writes[0] == std::make_pair(0x1123u, 0x60u));
		// overflow: restart at wptr + 32, pulse WPTR_OVERFLOW_CLEAR
		d.writes.clear();
		d.reg[kIhRegs.rbWptr] = 0x81;
		CHECK(ih6::ackAll(d.io(), kIhRegs, ih6::kRingSize, &wp) == (ih6::kRingSize - 32) / 32);
		CHECK(d.writes.size() == 3 && d.writes[0].second == 0xC0330121 && d.writes[1].second == 0x40330121 &&
		      d.writes[2] == std::make_pair(0x1123u, 0x80u));

		// teardown: self-int off, RB_ENABLE/ENABLE_INTR off, rptr/wptr 0, mdelay(1)
		d.writes.clear();
		const uint64_t t0 = d.us;
		CHECK(ih6::disable(d.io(), kIhRegs) == 5);
		CHECK(d.writes[0] == std::make_pair(0x112Cu, 0u) && d.writes[1] == std::make_pair(0x1161u, 0x8u) &&
		      d.writes[2] == std::make_pair(0x1120u, 0x40310120u) && d.writes[3] == std::make_pair(0x1123u, 0u) &&
		      d.writes[4] == std::make_pair(0x1124u, 0u) && d.us - t0 == 1000);
	}
	struct ApNeg {
		const char *what;
		uint32_t fbB, fbT, sL, sH;
	} apn[] = {
		{"aperture all zero (not programmed)", 0, 0, 0, 0},
		{"FB starts above the ring", 0x8001, 0x85FE, 0x200000, 0x217FBF},
		{"system aperture ends below the ring", 0x8000, 0x85FE, 0x200000, 0x200013},
		{"FB inverted", 0x85FE, 0x8000, 0x200000, 0x217FBF},
	};
	for (const ApNeg &a : apn) {
		IhDev d;
		programAperture(d, a.fbB, a.fbT, a.sL, a.sH);
		ih6::Aperture ap;
		ih6::readAperture(d.io(), kApRegs, lo, hi, &ap);
		ih6::InitResult res;
		ih6::MemZero mz{&d, IhDev::z};
		const int st = ih6::init(d.io(), kIhRegs, lay, ap, mz, true, &res);
		CHECK(!ap.covered && st == ih6::kErrAperture && d.writes.empty() && d.zeroed.empty());
		std::printf("  negative ok: %-38s -> %s, 0 writes\n", a.what, ih6::statusName(st));
	}
	{  // zero-fill failure -> no IH register write
		IhDev d;
		programAperture(d, 0x8000, 0x85FE, 0x200000, 0x217FBF);
		d.zeroFail = true;
		ih6::Aperture ap;
		ih6::readAperture(d.io(), kApRegs, lo, hi, &ap);
		ih6::MemZero mz{&d, IhDev::z};
		ih6::InitResult res;
		CHECK(ih6::init(d.io(), kIhRegs, lay, ap, mz, true, &res) == ih6::kErrMem && d.writes.empty());
		// bad layouts
		const ih6::Layout bad[] = {{fb, 0x500080, ih6::kRingSize, 0x540000},   // RB_BASE needs 256 B alignment
		                           {fb, 0x500000, 3000, 0x540000},             // not a power of two
		                           {fb, 0x500000, ih6::kRingSize, 0x500100},   // wptr inside the ring
		                           {0, 0x500000, ih6::kRingSize, 0x540000}};
		for (const auto &b : bad) {
			IhDev e;
			CHECK(ih6::init(e.io(), kIhRegs, b, ap, mz, true, &res) == ih6::kErrArgs && e.writes.empty());
		}
	}
	{  // readback mismatch (register ignores writes)
		IhDev d;
		programAperture(d, 0x8000, 0x85FE, 0x200000, 0x217FBF);
		ih6::Aperture ap;
		ih6::readAperture(d.io(), kApRegs, lo, hi, &ap);
		RegIo io = d.io();
		io.wreg = [](void *c, uint32_t dw, uint32_t v) { static_cast<IhDev *>(c)->writes.push_back({dw, v}); };
		ih6::InitResult res;
		CHECK(ih6::init(io, kIhRegs, lay, ap, ih6::MemZero{nullptr, nullptr}, true, &res) == ih6::kErrReadback);
	}
	{  // storm guard: 1000/s passes, the 1001st within the same second trips it, and it stays tripped
		ih6::StormGuard g{0, 0, 1000, 0, false};
		bool allOk = true;
		for (int i = 0; i < 1000; i++) allOk &= g.onIrq(5000000000ull + (uint64_t)i * 900000ull);
		CHECK(allOk && !g.tripped);
		CHECK(!g.onIrq(5000000000ull + 999000000ull) && g.tripped && g.maxPerWindow == 1001);
		CHECK(!g.onIrq(9000000000ull) && g.tripped);
		ih6::StormGuard h{0, 0, 1000, 0, false};
		bool ok2 = true;
		for (int s = 0; s < 5; s++)
			for (int i = 0; i < 900; i++) ok2 &= h.onIrq(1000000000ull * (uint64_t)(s + 1) + (uint64_t)i * 1000ull);
		CHECK(ok2 && !h.tripped && h.maxPerWindow == 900);
		std::printf("ih6 storm guard: 1000/s ok, 1001st trips (max %u), 900/s for 5 s ok\n", g.maxPerWindow);
	}
}

// ---------------------------------------------------------------------------------------------------------------
// PSP non-PSP FW load + AUTOLOAD_RLC
// ---------------------------------------------------------------------------------------------------------------
struct PspSim {
	static constexpr uint32_t k64 = 0x16080, k67 = 0x16083, k69 = 0x16085, k70 = 0x16086, k71 = 0x16087, k81 = 0x16091;
	static constexpr uint64_t kFb = 0x8000000000ull;
	std::map<uint32_t, uint32_t> reg;
	std::vector<uint8_t> vram = std::vector<uint8_t>(16u << 20, 0xCC);
	uint64_t us = 0;
	uint64_t ringMc = 0;
	bool ringLive = false;
	uint32_t failFwType = 0, failStatus = 0, failCmdId = 0;
	std::vector<uint32_t> cmdIds, fwTypes, sizes;
	std::vector<uint64_t> mcs;
	std::vector<std::vector<uint8_t>> payloads;   // what the PSP saw at fw_phy_addr when LOAD_IP_FW ran
	uint32_t rd32(uint64_t off) const { uint32_t v; std::memcpy(&v, &vram[off], 4); return v; }
	void wr32(uint64_t off, uint32_t v) { std::memcpy(&vram[off], &v, 4); }
	uint32_t rd(uint32_t dw) { return reg.count(dw) ? reg[dw] : 0; }
	void wr(uint32_t dw, uint32_t v)
	{
		const uint32_t old = rd(dw);
		reg[dw] = v;
		if (dw == k64 && v == (2u << 16)) {
			ringMc = ((uint64_t)rd(k70) << 32) | rd(k69);
			ringLive = true;
			reg[k64] = 0x80000000u;
		}
		if (dw == k67 && ringLive) {
			const uint32_t frame = (old % 1024 == 0) ? 0 : old / 16;
			const uint64_t f = ringMc - kFb + frame * 64ull;
			const uint64_t cmdOff = (((uint64_t)rd32(f + 4) << 32) | rd32(f)) - kFb;
			const uint64_t fenceOff = (((uint64_t)rd32(f + 16) << 32) | rd32(f + 12)) - kFb;
			uint32_t c[256];
			std::memcpy(c, &vram[cmdOff], 1024);
			cmdIds.push_back(c[2]);
			uint32_t st = 0;
			if (c[2] == psp13::kGfxCmdLoadIpFw) {
				const uint64_t mc = ((uint64_t)c[8] << 32) | c[7];
				fwTypes.push_back(c[10]);
				sizes.push_back(c[9]);
				mcs.push_back(mc);
				payloads.emplace_back(vram.begin() + (mc - kFb), vram.begin() + (mc - kFb) + c[9]);
				if (c[10] == failFwType) st = failStatus;
			}
			if (c[2] == failCmdId) st = failStatus;
			wr32(cmdOff + 864, st);
			wr32(fenceOff, rd32(f + 20));
		}
	}
	static uint32_t r(void *c, uint32_t dw) { return static_cast<PspSim *>(c)->rd(dw); }
	static void w(void *c, uint32_t dw, uint32_t v) { static_cast<PspSim *>(c)->wr(dw, v); }
	static void ud(void *c, uint32_t x) { static_cast<PspSim *>(c)->us += x; }
	static void md(void *c, uint32_t x) { static_cast<PspSim *>(c)->us += 1000ull * x; }
	static bool mw(void *c, uint64_t off, const void *src, uint32_t len)
	{
		PspSim *d = static_cast<PspSim *>(c);
		if (off + len > d->vram.size()) return false;
		std::memcpy(&d->vram[off], src, len);
		return true;
	}
	static bool mr(void *c, uint64_t off, void *dst, uint32_t len)
	{
		PspSim *d = static_cast<PspSim *>(c);
		if ((off & 3) || (len & 3) || off + len > d->vram.size()) return false;
		std::memcpy(dst, &d->vram[off], len);
		return true;
	}
	psp13::KmRing ring()
	{
		reg[k64] = 0x80000000u;
		reg[k81] = 0x39451619u;
		psp13::KmRing k{};
		k.io = RegIo{this, r, w, ud, md};
		k.mem = psp13::VramIo{this, mw, mr};
		k.regs = psp13::RingRegs{k64, k67, k69, k70, k71, k81};
		k.lay = psp13::KmLayout{kFb, 0, 0x300000, 0x301000, 0x302000, 0x400000, 0x100000, 0x1000000, 0x3000000};
		return k;
	}
};

static void toNp(const gfxucode::AutoloadList &L, psp13::NpPiece (&np)[psp13::kMaxNpPieces])
{
	for (uint32_t i = 0; i < L.count; i++) {
		const gfxucode::Piece &p = L.pieces[i];
		np[i] = psp13::NpPiece{g_files[p.file].data() + p.offset, p.size, p.fwType, p.ucodeId, p.name};
	}
}

static void testAutoload()
{
	static gfxucode::AutoloadList L;
	if (buildMut(g_files, &L) != gfxucode::kOk) {
		CHECK(false);
		return;
	}
	psp13::NpPiece np[psp13::kMaxNpPieces];
	toNp(L, np);
	const uint64_t fwOff = 0x800000;
	const uint32_t fwMax = 0x800000;
	{
		uint32_t c[psp13::kCmdDw];
		psp13::prepAutoloadRlc(c);
		bool rest = true;
		for (uint32_t i = 0; i < psp13::kCmdDw; i++) rest &= (i == 2) ? c[i] == 0x21 : c[i] == 0;
		CHECK(rest);
	}
	{  // happy path
		PspSim d;
		psp13::KmRing k = d.ring();
		CHECK(psp13::ringCreate(k, nullptr) == psp13::kKmOk);
		static psp13::NpResult r;
		const int st = psp13::loadNonPspFw(k, np, L.count, gfxucode::kIdRlcG, fwOff, fwMax, &r);
		CHECK(st == psp13::kKmOk && r.loaded == L.count && r.autoloadSent && r.autoloadOk && r.failedIndex == -1);
		CHECK(d.cmdIds.size() == L.count + 1 && d.cmdIds.back() == 0x21);
		bool allLoad = true, typesOk = true, mcOk = true, bytesOk = true;
		uint64_t expectMc = PspSim::kFb + fwOff;
		for (uint32_t i = 0; i < L.count; i++) {
			allLoad &= d.cmdIds[i] == 6;
			typesOk &= d.fwTypes[i] == L.pieces[i].fwType && d.sizes[i] == L.pieces[i].size;
			mcOk &= d.mcs[i] == expectMc && (d.mcs[i] & 0xFFF) == 0 && r.rec[i].mc == expectMc;
			bytesOk &= d.payloads[i].size() == np[i].size && std::memcmp(d.payloads[i].data(), np[i].data, np[i].size) == 0;
			expectMc += (L.pieces[i].size + 0xFFFu) & ~0xFFFu;
		}
		CHECK(allLoad && typesOk && mcOk && bytesOk);
		// every ucode is still intact in fw_buf when AUTOLOAD_RLC runs (distinct PAGE-aligned slots)
		bool intact = true;
		for (uint32_t i = 0; i < L.count; i++)
			intact &= std::memcmp(&d.vram[r.rec[i].mc - PspSim::kFb], np[i].data, np[i].size) == 0;
		CHECK(intact);
		CHECK(r.fwBufUsed == expectMc - PspSim::kFb - fwOff && r.fwBufUsed <= fwMax);
		CHECK(r.autoload.fenceSeen == L.count + 1 && k.fenceValue == L.count + 1);
		// only C2PMSG_67 is written per command (ring registers were written by ringCreate)
		CHECK(r.writes == 4 + L.count + 1);
		std::printf("psp13 autoload sim: %u x LOAD_IP_FW (fw_buf 0x%llx, %u B used) + AUTOLOAD_RLC fence %u, wptr %u\n",
		            r.loaded, (unsigned long long)r.fwBufMc, r.fwBufUsed, r.autoload.fenceSeen, d.rd(PspSim::k67));
	}
	auto neg = [&](const char *what, auto setup, int wantSt, int wantIdx, bool wantAutoloadSent) {
		PspSim d;
		psp13::KmRing k = d.ring();
		psp13::ringCreate(k, nullptr);
		psp13::NpPiece p[psp13::kMaxNpPieces];
		std::memcpy(p, np, sizeof(p));
		uint32_t n = L.count;
		uint64_t off = fwOff;
		uint32_t max = fwMax;
		uint32_t trig = gfxucode::kIdRlcG;
		setup(d, k, p, n, off, max, trig);
		static psp13::NpResult r;
		const int st = psp13::loadNonPspFw(k, p, n, trig, off, max, &r);
		CHECK(st == wantSt && r.failedIndex == wantIdx && r.autoloadSent == wantAutoloadSent && !r.autoloadOk);
		std::printf("  negative ok: %-40s -> %s (index %d, LOAD_IP_FW ok %u, autoload sent %d)\n", what,
		            psp13::kmStatusName(st), r.failedIndex, r.loaded, r.autoloadSent);
	};
	using P = psp13::NpPiece[psp13::kMaxNpPieces];
	neg("LOAD_IP_FW(IMU_I) resp.status 0xFFFF000A",
	    [](PspSim &d, psp13::KmRing &, P &, uint32_t &, uint64_t &, uint32_t &, uint32_t &) { d.failFwType = 68; d.failStatus = 0xFFFF000A; },
	    psp13::kKmErrRespStatus, 17, false);
	neg("AUTOLOAD_RLC resp.status 1",
	    [](PspSim &d, psp13::KmRing &, P &, uint32_t &, uint64_t &, uint32_t &, uint32_t &) { d.failCmdId = 0x21; d.failStatus = 1; },
	    psp13::kKmErrRespStatus, -1, true);
	neg("fw_buf overlaps TMR",
	    [](PspSim &, psp13::KmRing &, P &, uint32_t &, uint64_t &o, uint32_t &m, uint32_t &) { o = 0xC00000; m = 0x800000; },
	    psp13::kKmErrArgs, -1, false);
	neg("fw_buf overlaps SMC slot",
	    [](PspSim &, psp13::KmRing &, P &, uint32_t &, uint64_t &o, uint32_t &, uint32_t &) { o = 0x480000; },
	    psp13::kKmErrArgs, -1, false);
	neg("fw_buf too small (1 MiB)",
	    [](PspSim &, psp13::KmRing &, P &, uint32_t &, uint64_t &, uint32_t &m, uint32_t &) { m = 0x100000; },
	    psp13::kKmErrPayload, 8, false);
	neg("RLC_G not last",
	    [](PspSim &, psp13::KmRing &, P &, uint32_t &n, uint64_t &, uint32_t &, uint32_t &) { n -= 1; },
	    psp13::kKmErrArgs, -1, false);
	neg("unaligned piece size",
	    [](PspSim &, psp13::KmRing &, P &p, uint32_t &, uint64_t &, uint32_t &, uint32_t &) { p[3].size = 0x2adf2; },
	    psp13::kKmErrPayload, 3, false);
	neg("ring not created",
	    [](PspSim &, psp13::KmRing &k, P &, uint32_t &, uint64_t &, uint32_t &, uint32_t &) { k.created = false; },
	    psp13::kKmErrArgs, -1, false);
	neg("fw_buf unaligned",
	    [](PspSim &, psp13::KmRing &, P &, uint32_t &, uint64_t &o, uint32_t &, uint32_t &) { o = 0x800800; },
	    psp13::kKmErrArgs, -1, false);
	{  // the very first command count: nothing sent on argument errors
		PspSim d;
		psp13::KmRing k = d.ring();
		psp13::ringCreate(k, nullptr);
		static psp13::NpResult r;
		psp13::loadNonPspFw(k, np, L.count, gfxucode::kIdRlcG, 0xC00000, fwMax, &r);
		CHECK(d.cmdIds.empty());
	}
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		std::fprintf(stderr, "usage: %s <firmware dir>\n", argv[0]);
		return 2;
	}
	const std::string dir = argv[1];
	for (int i = 0; i < gfxucode::kFileCount; i++) {
		g_files[i] = readFile(dir + "/" + gfxucode::fileName(i));
		if (g_files[i].empty()) {
			std::fprintf(stderr, "cannot read %s/%s\n", dir.c_str(), gfxucode::fileName(i));
			return 2;
		}
	}
	testGfxUcode();
	testIh();
	testAutoload();
	std::printf("test_gfx: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
