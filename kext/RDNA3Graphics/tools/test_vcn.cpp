// SPDX-License-Identifier: MIT
// test_vcn: task 031 — amd/vcn4 (firmware header, DPG SRAM list, packets, decode IB, start / ring / IB / stop
// engine against a VCN simulator), amd/mmhub3 (enable / VMID mirror / engine-17 flush / restore against an MMHUB
// simulator that records every access: MMVM_INVALIDATE_ENG*_SEM must never be read or written), the SMU VCN
// allowlist, the VRAM placement, and every register offset / field mask against the vendored Linux headers.
//   test_vcn <amdgpu-headers dir> <vcn_4_0_0.bin> [<firmware dir for the PSP staging bound>]
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "amd/cp_layout.hpp"
#include "amd/gpuvm.hpp"
#include "amd/mmhub3.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/smu13.hpp"
#include "amd/vcn4.hpp"

static int g_pass, g_fail;
#define CHECK(c)                                                                     \
	do {                                                                             \
		if (c) g_pass++;                                                             \
		else { g_fail++; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
	} while (0)

using namespace rdna3;
namespace V = rdna3::vcn4;
namespace M = rdna3::mmhub3;

namespace {

std::map<std::string, uint64_t> loadDefines(const std::string &path)
{
	std::map<std::string, uint64_t> m;
	FILE *f = std::fopen(path.c_str(), "r");
	if (!f) {
		std::printf("FAIL cannot open %s\n", path.c_str());
		g_fail++;
		return m;
	}
	char line[512], name[256], val[64];
	while (std::fgets(line, sizeof line, f)) {
		if (std::sscanf(line, "#define %255s %63s", name, val) != 2) continue;
		char *end = nullptr;
		const unsigned long long v = std::strtoull(val, &end, 0);
		if (end == val) continue;
		m[name] = v;
	}
	std::fclose(f);
	return m;
}
std::vector<uint8_t> loadFile(const char *path)
{
	std::vector<uint8_t> d;
	FILE *f = std::fopen(path, "rb");
	if (!f) return d;
	uint8_t b[65536];
	size_t n;
	while ((n = std::fread(b, 1, sizeof b, f)) > 0) d.insert(d.end(), b, b + n);
	std::fclose(f);
	return d;
}
uint64_t need(const std::map<std::string, uint64_t> &m, const char *k)
{
	auto it = m.find(k);
	if (it == m.end()) {
		std::printf("FAIL missing define %s\n", k);
		g_fail++;
		return ~0ull;
	}
	return it->second;
}

// ================= headers =================
void testOffsets(const std::string &dir)
{
	auto vo = loadDefines(dir + "/vcn_4_0_0_offset.h"), vs = loadDefines(dir + "/vcn_4_0_0_sh_mask.h");
	auto mo = loadDefines(dir + "/mmhub_3_0_0_offset.h"), ms = loadDefines(dir + "/mmhub_3_0_0_sh_mask.h");
	auto pp = loadDefines(dir + "/smu_v13_0_0_ppsmc.h");
	struct R { const char *n; uint32_t v; };
	const R vcn[] = {
		{"UVD_PGFSM_STATUS", V::kLocPgfsmStatus}, {"UVD_POWER_STATUS", V::kLocPowerStatus},
		{"UVD_GFX10_ADDR_CONFIG", V::kLocGfx10AddrConfig}, {"UVD_VERSION", V::kLocVersion},
		{"VCN_RB1_DB_CTRL", V::kLocRb1DbCtrl}, {"VCN_RB_ENABLE", V::kLocRbEnable}, {"UVD_RB_RPTR", V::kLocRbRptr},
		{"UVD_RB_WPTR", V::kLocRbWptr}, {"UVD_MASTINT_EN", V::kLocMastintEn}, {"UVD_RB_BASE_LO", V::kLocRbBaseLo},
		{"UVD_RB_BASE_HI", V::kLocRbBaseHi}, {"UVD_RB_SIZE", V::kLocRbSize}, {"UVD_STATUS", V::kLocStatus},
		{"UVD_VCPU_CACHE_OFFSET0", V::kLocCacheOffset0}, {"UVD_VCPU_CACHE_SIZE0", V::kLocCacheSize0},
		{"UVD_VCPU_CACHE_OFFSET1", V::kLocCacheOffset1}, {"UVD_VCPU_CACHE_SIZE1", V::kLocCacheSize1},
		{"UVD_VCPU_CACHE_OFFSET2", V::kLocCacheOffset2}, {"UVD_VCPU_CACHE_SIZE2", V::kLocCacheSize2},
		{"UVD_VCPU_NONCACHE_OFFSET0", V::kLocNonCacheOffset0}, {"UVD_VCPU_NONCACHE_SIZE0", V::kLocNonCacheSize0},
		{"UVD_VCPU_CNTL", V::kLocVcpuCntl}, {"UVD_MPC_CNTL", V::kLocMpcCntl}, {"UVD_MPC_SET_MUXA0", V::kLocMpcMuxA0},
		{"UVD_MPC_SET_MUXB0", V::kLocMpcMuxB0}, {"UVD_MPC_SET_MUX", V::kLocMpcMux},
		{"UVD_LMI_VCPU_NC0_64BIT_BAR_LOW", V::kLocNc0BarLo}, {"UVD_LMI_VCPU_NC0_64BIT_BAR_HIGH", V::kLocNc0BarHi},
		{"UVD_LMI_VCPU_CACHE_64BIT_BAR_LOW", V::kLocCacheBarLo}, {"UVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH", V::kLocCacheBarHi},
		{"UVD_LMI_VCPU_CACHE1_64BIT_BAR_LOW", V::kLocCache1BarLo},
		{"UVD_LMI_VCPU_CACHE1_64BIT_BAR_HIGH", V::kLocCache1BarHi},
		{"UVD_LMI_VCPU_CACHE2_64BIT_BAR_LOW", V::kLocCache2BarLo},
		{"UVD_LMI_VCPU_CACHE2_64BIT_BAR_HIGH", V::kLocCache2BarHi},
		{"UVD_LMI_CTRL2", V::kLocLmiCtrl2}, {"UVD_LMI_CTRL", V::kLocLmiCtrl},
	};
	for (const R &r : vcn) {
		const uint64_t off = need(vo, (std::string("reg") + r.n).c_str());
		const uint64_t bi = need(vo, (std::string("reg") + r.n + "_BASE_IDX").c_str());
		if (off != r.v || bi != 1) std::printf("FAIL vcn %s: header 0x%llx idx %llu, ours 0x%x\n", r.n,
		                                       (unsigned long long)off, (unsigned long long)bi, r.v);
		CHECK(off == r.v && bi == 1);
	}
	const R mm[] = {
		{"MMVM_L2_CNTL", M::kLocL2Cntl}, {"MMVM_L2_CNTL2", M::kLocL2Cntl2}, {"MMVM_L2_CNTL3", M::kLocL2Cntl3},
		{"MMVM_L2_STATUS", M::kLocL2Status}, {"MMVM_L2_PROTECTION_FAULT_CNTL2", M::kLocFaultCntl2},
		{"MMVM_L2_PROTECTION_FAULT_STATUS", M::kLocFaultStatus},
		{"MMVM_L2_PROTECTION_FAULT_ADDR_LO32", M::kLocFaultAddrLo},
		{"MMVM_L2_PROTECTION_FAULT_ADDR_HI32", M::kLocFaultAddrHi},
		{"MMVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32", M::kLocFaultDefLo},
		{"MMVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32", M::kLocFaultDefHi},
		{"MMVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32", M::kLocIdentity0},
		{"MMVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_HI32", M::kLocIdentity0 + 1},
		{"MMVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_LO32", M::kLocIdentity0 + 2},
		{"MMVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_HI32", M::kLocIdentity0 + 3},
		{"MMVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_LO32", M::kLocIdentity0 + 4},
		{"MMVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_HI32", M::kLocIdentity0 + 5},
		{"MMVM_L2_CNTL4", M::kLocL2Cntl4}, {"MMVM_L2_BANK_SELECT_RESERVED_CID2", M::kLocCid2},
		{"MMVM_L2_CNTL5", M::kLocL2Cntl5}, {"MMVM_CONTEXT0_CNTL", M::kLocCtx0Cntl},
		{"MMVM_CONTEXT1_CNTL", M::kLocCtx0Cntl + 1}, {"MMVM_CONTEXT7_CNTL", M::kLocCtx0Cntl + 7},
		{"MMVM_INVALIDATE_ENG0_SEM", M::kLocEng0Sem}, {"MMVM_INVALIDATE_ENG17_SEM", M::kLocEng17Sem},
		{"MMVM_INVALIDATE_ENG0_REQ", M::kLocEng0Req}, {"MMVM_INVALIDATE_ENG17_REQ", M::kLocEng0Req + 17},
		{"MMVM_INVALIDATE_ENG0_ACK", M::kLocEng0Ack}, {"MMVM_INVALIDATE_ENG17_ACK", M::kLocEng0Ack + 17},
		{"MMVM_INVALIDATE_ENG0_ADDR_RANGE_LO32", M::kLocEng0RangeLo},
		{"MMVM_INVALIDATE_ENG17_ADDR_RANGE_HI32", M::kLocEng0RangeLo + 35},
		{"MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32", M::kLocCtx0BaseLo},
		{"MMVM_CONTEXT7_PAGE_TABLE_BASE_ADDR_HI32", M::kLocCtx0BaseLo + 15},
		{"MMVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32", M::kLocCtx0StartLo},
		{"MMVM_CONTEXT7_PAGE_TABLE_START_ADDR_HI32", M::kLocCtx0StartLo + 15},
		{"MMVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32", M::kLocCtx0EndLo},
		{"MMVM_CONTEXT7_PAGE_TABLE_END_ADDR_HI32", M::kLocCtx0EndLo + 15},
		{"MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB", M::kLocSysDefLsb},
		{"MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB", M::kLocSysDefMsb},
		{"MMMC_VM_MX_L1_TLB_CNTL", M::kLocTlbCntl},
	};
	for (const R &r : mm) {
		const uint64_t off = need(mo, (std::string("reg") + r.n).c_str());
		const uint64_t bi = need(mo, (std::string("reg") + r.n + "_BASE_IDX").c_str());
		if (off != r.v || bi != 0) std::printf("FAIL mmhub %s: header 0x%llx, ours 0x%x\n", r.n, (unsigned long long)off, r.v);
		CHECK(off == r.v && bi == 0);
	}
	// VCN masks / values (vcn_v4_0_start_dpg_mode expressions recomputed from the sh_mask)
	CHECK(need(vs, "UVD_POWER_STATUS__UVD_POWER_STATUS_MASK") == V::kPowerStatusMask);
	CHECK(need(vs, "UVD_POWER_STATUS__UVD_PG_MODE_MASK") == V::kPgModeMask);
	CHECK(need(vs, "UVD_POWER_STATUS__UVD_PG_EN_MASK") == V::kPgEnMask);
	CHECK(need(vs, "VCN_RB_ENABLE__RB1_EN_MASK") == V::kRb1EnMask);
	const uint64_t vcpu = (0xFFull << need(vs, "UVD_VCPU_CNTL__PRB_TIMEOUT_VAL__SHIFT")) | need(vs, "UVD_VCPU_CNTL__CLK_EN_MASK");
	CHECK((vcpu | need(vs, "UVD_VCPU_CNTL__BLK_RST_MASK")) == V::kVcpuCntlRst && vcpu == V::kVcpuCntlRun);
	const uint64_t lmi = need(vs, "UVD_LMI_CTRL__WRITE_CLEAN_TIMER_EN_MASK") | need(vs, "UVD_LMI_CTRL__REQ_MODE_MASK") |
	                     need(vs, "UVD_LMI_CTRL__CRC_RESET_MASK") | need(vs, "UVD_LMI_CTRL__MASK_MC_URGENT_MASK") |
	                     need(vs, "UVD_LMI_CTRL__DATA_COHERENCY_EN_MASK") |
	                     need(vs, "UVD_LMI_CTRL__VCPU_DATA_COHERENCY_EN_MASK") |
	                     (8ull << need(vs, "UVD_LMI_CTRL__WRITE_CLEAN_TIMER__SHIFT")) | 0x00100000ull;
	CHECK(lmi == V::kLmiCtrl);
	CHECK((2ull << need(vs, "UVD_MPC_CNTL__REPLACEMENT_MODE__SHIFT")) == V::kMpcCntl);
	CHECK(((1ull << need(vs, "UVD_MPC_SET_MUXA0__VARA_1__SHIFT")) | (2ull << need(vs, "UVD_MPC_SET_MUXA0__VARA_2__SHIFT")) |
	       (3ull << need(vs, "UVD_MPC_SET_MUXA0__VARA_3__SHIFT")) | (4ull << need(vs, "UVD_MPC_SET_MUXA0__VARA_4__SHIFT"))) ==
	      V::kMpcMuxAB);
	CHECK(((1ull << need(vs, "UVD_MPC_SET_MUXB0__VARB_1__SHIFT")) | (2ull << need(vs, "UVD_MPC_SET_MUXB0__VARB_2__SHIFT")) |
	       (3ull << need(vs, "UVD_MPC_SET_MUXB0__VARB_3__SHIFT")) | (4ull << need(vs, "UVD_MPC_SET_MUXB0__VARB_4__SHIFT"))) ==
	      V::kMpcMuxAB);
	CHECK(((0ull << need(vs, "UVD_MPC_SET_MUX__SET_0__SHIFT")) | (1ull << need(vs, "UVD_MPC_SET_MUX__SET_1__SHIFT")) |
	       (2ull << need(vs, "UVD_MPC_SET_MUX__SET_2__SHIFT"))) == V::kMpcMux);
	CHECK((0x1Full << need(vs, "UVD_LMI_CTRL2__RE_OFLD_MIF_WR_REQ_NUM__SHIFT")) == V::kLmiCtrl2);
	CHECK(need(vs, "UVD_MASTINT_EN__VCPU_EN_MASK") == V::kMastintVcpuEn);
	// MMHUB: CONTEXT1_CNTL (answer 031 Q6: 0x01fffe07 bit for bit)
	const uint32_t c1 = gpuvm::ctxCntl(0x01fffe00u);
	CHECK(c1 == 0x01fffe07u);
	const char *dflt[] = {"RANGE", "DUMMY_PAGE", "PDE0", "VALID", "READ", "WRITE", "EXECUTE"};
	uint64_t fields = 0;
	for (const char *d : dflt) {
		const uint64_t md = need(ms, (std::string("MMVM_CONTEXT1_CNTL__") + d + "_PROTECTION_FAULT_ENABLE_DEFAULT_MASK").c_str());
		const uint64_t mi = need(ms, (std::string("MMVM_CONTEXT1_CNTL__") + d + "_PROTECTION_FAULT_ENABLE_INTERRUPT_MASK").c_str());
		CHECK((c1 & md) == md && (c1 & mi) == mi);
		fields |= md | mi;
	}
	const uint64_t en = need(ms, "MMVM_CONTEXT1_CNTL__ENABLE_CONTEXT_MASK"), dep = need(ms, "MMVM_CONTEXT1_CNTL__PAGE_TABLE_DEPTH_MASK"),
	               bs = need(ms, "MMVM_CONTEXT1_CNTL__PAGE_TABLE_BLOCK_SIZE_MASK"),
	               rp = need(ms, "MMVM_CONTEXT1_CNTL__RETRY_PERMISSION_OR_INVALID_PAGE_FAULT_MASK"),
	               ro = need(ms, "MMVM_CONTEXT1_CNTL__RETRY_OTHER_FAULT_MASK");
	fields |= en | dep | bs | rp | ro;
	CHECK((c1 & en) == en);
	CHECK((c1 & dep) >> 1 == 3);              // PAGE_TABLE_DEPTH = 3 (4-level, gpuvm), as GFXHUB
	CHECK((c1 & bs) == 0 && (c1 & rp) == 0);  // BLOCK_SIZE 9 - 9, noretry
	CHECK(fields == 0x007FFFFFu);             // every defined field is below bit 23; ctxCntl owns all but RETRY_OTHER
	CHECK((gpuvm::kCtxCntlMask | ro) == fields);
	// MMHUB hub values = Linux mmhub_v3_0 values
	CHECK(need(ms, "MMVM_L2_CNTL__CONTEXT1_IDENTITY_ACCESS_MODE_MASK") == 0x00180000u);
	{
		uint32_t want = 0x00080602u;   // Vermilion / golden reset value of L2_CNTL
		auto setf = [&](const char *f, uint32_t v) {
			const uint32_t mask = (uint32_t)need(ms, (std::string("MMVM_L2_CNTL__") + f + "_MASK").c_str());
			uint32_t sh = 0;
			while (!((mask >> sh) & 1)) sh++;
			want = (want & ~mask) | ((v << sh) & mask);
		};
		setf("ENABLE_L2_CACHE", 1);
		setf("ENABLE_L2_FRAGMENT_PROCESSING", 0);
		setf("ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY", 1);
		setf("L2_PDE0_CACHE_TAG_GENERATION_MODE", 0);
		setf("PDE_FAULT_CLASSIFICATION", 0);
		setf("CONTEXT1_IDENTITY_ACCESS_MODE", 1);
		setf("IDENTITY_MODE_FRAGMENT_SIZE", 0);
		CHECK(M::mmL2Cntl(0x00080602u) == want);
		CHECK(M::mmL2Cntl(0x001FFFFFu | 0x03E00000u) == ((0x001FFFFFu & ~M::kL2CntlClear) | M::kL2CntlSet));
	}
	{
		const uint32_t tlbClear = (uint32_t)(need(ms, "MMMC_VM_MX_L1_TLB_CNTL__SYSTEM_ACCESS_MODE_MASK") |
		                                     need(ms, "MMMC_VM_MX_L1_TLB_CNTL__SYSTEM_APERTURE_UNMAPPED_ACCESS_MASK") |
		                                     need(ms, "MMMC_VM_MX_L1_TLB_CNTL__ECO_BITS_MASK") |
		                                     need(ms, "MMMC_VM_MX_L1_TLB_CNTL__MTYPE_MASK"));
		const uint32_t tlbSet = (uint32_t)(need(ms, "MMMC_VM_MX_L1_TLB_CNTL__ENABLE_L1_TLB_MASK") |
		                                   need(ms, "MMMC_VM_MX_L1_TLB_CNTL__SYSTEM_ACCESS_MODE_MASK") |
		                                   need(ms, "MMMC_VM_MX_L1_TLB_CNTL__ENABLE_ADVANCED_DRIVER_MODEL_MASK") |
		                                   (3u << 11));   // MTYPE_UC = 3
		CHECK(gpuvm::hubTlbCntl(0x00000501u) == ((0x00000501u & ~tlbClear) | tlbSet));
		// L2_CNTL3/4/5 from mmhub_v3_0.c *_DEFAULT (0x80100007 / 0xc1 / 0x3fe0)
		const uint32_t c3 = (0x80100007u & ~(uint32_t)need(ms, "MMVM_L2_CNTL3__BANK_SELECT_MASK") &
		                     ~(uint32_t)need(ms, "MMVM_L2_CNTL3__L2_CACHE_BIGK_FRAGMENT_SIZE_MASK")) | 9u | (6u << 15);
		CHECK(c3 == gpuvm::kL2Cntl3);
		CHECK((0xc1u & ~(uint32_t)(need(ms, "MMVM_L2_CNTL4__VMC_TAP_PDE_REQUEST_PHYSICAL_MASK") |
		                           need(ms, "MMVM_L2_CNTL4__VMC_TAP_PTE_REQUEST_PHYSICAL_MASK"))) == gpuvm::kL2Cntl4);
		CHECK((0x3fe0u & ~(uint32_t)need(ms, "MMVM_L2_CNTL5__L2_CACHE_SMALLK_FRAGMENT_SIZE_MASK")) == gpuvm::kL2Cntl5);
	}
	CHECK(need(ms, "MMVM_L2_BANK_SELECT_RESERVED_CID2__RESERVED_CACHE_PRIVATE_INVALIDATION_MASK") == M::kCid2PrivateInvalidation);
	CHECK(need(ms, "MMVM_INVALIDATE_ENG17_ACK__PER_VMID_INVALIDATE_ACK_MASK") == M::kAckMask);
	CHECK(need(ms, "MMVM_L2_PROTECTION_FAULT_STATUS__VMID_MASK") == 0x00F00000u &&
	      need(ms, "MMVM_L2_PROTECTION_FAULT_STATUS__CID_MASK") == 0x0003FE00u &&
	      need(ms, "MMVM_L2_PROTECTION_FAULT_ADDR_HI32__LOGICAL_PAGE_ADDR_HI4_MASK") == 0xFu);
	// SMU
	CHECK(need(pp, "PPSMC_MSG_PowerUpVcn") == smu13::kMsgPowerUpVcn && need(pp, "PPSMC_MSG_PowerDownVcn") == smu13::kMsgPowerDownVcn);
	std::printf("offsets: %zu VCN + %zu MMHUB registers and the field masks match the Linux headers\n",
	            sizeof vcn / sizeof vcn[0], sizeof mm / sizeof mm[0]);
}

// ================= firmware =================
void testFw(const std::vector<uint8_t> &bin)
{
	V::FwInfo fi{};
	CHECK(!bin.empty());
	if (bin.empty()) return;
	const int rc = V::parseFw(bin.data(), (uint32_t)bin.size(), &fi);
	std::printf("vcn_4_0_0.bin: %zu B, rc %s, hdr %u.%u ip %u.%u ucode_version 0x%08x size %u off 0x%x crc 0x%08x (computed "
	            "0x%08x)\n",
	            bin.size(), V::fwErrName(rc), fi.hdrMajor, fi.hdrMinor, fi.ipMajor, fi.ipMinor, fi.ucodeVersion,
	            fi.ucodeSize, fi.ucodeOffset, fi.crc32, fi.crcComputed);
	CHECK(rc == V::kFwOk);
	CHECK(fi.ucodeVersion == 0x09118010u && fi.ucodeSize == 395408u && fi.ucodeOffset == 0x100u && fi.crc32 == 0x9575ca75u);
	CHECK(fi.ucodeOffset + fi.ucodeSize == bin.size());
	CHECK(V::crc32(0, (const uint8_t *)"123456789", 9) == 0xCBF43926u);   // zlib check value
	auto neg = [&](void (*mut)(std::vector<uint8_t> &), int want) {
		std::vector<uint8_t> b = bin;
		mut(b);
		V::FwInfo f{};
		const int r = V::parseFw(b.data(), (uint32_t)b.size(), &f);
		if (r != want) std::printf("FAIL negative fw: got %s want %s\n", V::fwErrName(r), V::fwErrName(want));
		CHECK(r == want);
	};
	auto put32 = [](std::vector<uint8_t> &b, size_t o, uint32_t v) {
		b[o] = (uint8_t)v; b[o + 1] = (uint8_t)(v >> 8); b[o + 2] = (uint8_t)(v >> 16); b[o + 3] = (uint8_t)(v >> 24);
	};
	(void)put32;
	neg([](std::vector<uint8_t> &b) { b.resize(b.size() - 4); }, V::kFwSize);
	neg([](std::vector<uint8_t> &b) { b[b.size() - 1] ^= 0x01; }, V::kFwCrc);
	neg([](std::vector<uint8_t> &b) { b[0x100] ^= 0x80; }, V::kFwCrc);
	neg([](std::vector<uint8_t> &b) { b[14] = 1; }, V::kFwIp);              // ip 4.1
	neg([](std::vector<uint8_t> &b) { b[12] = 5; }, V::kFwIp);              // ip 5.0
	neg([](std::vector<uint8_t> &b) { b[8] = 2; }, V::kFwHeader);           // header v2
	neg([](std::vector<uint8_t> &b) { b[24] = 0x04; b[25] = 0x01; b[20] -= 4; }, V::kFwAlign);   // ucode offset 0x104 (in bounds)
	neg([](std::vector<uint8_t> &b) { b[20] += 8; }, V::kFwBounds);         // ucode past EOF
	neg([](std::vector<uint8_t> &b) { b[20] = b[21] = b[22] = b[23] = 0; }, V::kFwEmpty);
	neg([](std::vector<uint8_t> &b) { b[27] = 0x80; }, V::kFwBounds);       // offset 0x80000100
	neg([](std::vector<uint8_t> &b) { b.resize(16); }, V::kFwShort);
	V::FwInfo f{};
	CHECK(V::parseFw(nullptr, 0, &f) == V::kFwShort);
}

// ================= SRAM / packets / IB =================
void testSram()
{
	uint32_t s[V::kSramDwords];
	const uint64_t mc = 0x8000000000ull + rdna3::cplayout::kVcnLo;
	CHECK(mc == 0x8004C00000ull);
	CHECK(V::buildSram(s, V::kGoldenSeg1, mc, 0x545) == V::kSramPairs);
	// Vermilion vcn0_layout.txt internal offsets, in order
	const uint32_t verm[V::kSramPairs] = {0xd6, 0x21, 0x1f0, 0x114, 0x116, 0x118, 0x11a, 0x184, 0x185, 0xc0, 0xc1, 0x1b0, 0x1b1,
	                                      0xc2, 0xc3, 0x1b4, 0x1b5, 0xc4, 0xc5, 0x180, 0x181, 0xd2, 0xd3, 0xc042, 0xd6, 0x1ee, 0x21};
	const uint32_t val[V::kSramPairs] = {0x1ff00200, 0, 0x00307308, 0x10, 0x040c2040, 0x040c2040, 0x88, 0, 0, 0, 0, 0, 0, 0, 0x20000,
	                                     0x04C30000, 0x80, 0, 0x80000, 0x04CB0000, 0x80, 0, 0x1000, 0x545, 0x0ff00200, 0x003e0000, 0x2};
	bool ok = true;
	for (uint32_t i = 0; i < V::kSramPairs; i++) {
		if (s[2 * i] != verm[i] || s[2 * i + 1] != val[i]) {
			std::printf("FAIL sram[%u] = (0x%x, 0x%08x), want (0x%x, 0x%08x)\n", i, s[2 * i], s[2 * i + 1], verm[i], val[i]);
			ok = false;
		}
	}
	CHECK(ok);
	CHECK(V::buildSram(s, V::kGoldenSeg1, mc, 0) == 0);          // GB_ADDR_CONFIG must be live (non-zero)
	CHECK(V::buildSram(s, V::kGoldenSeg1, mc + 4, 0x545) == 0);  // area page aligned
	CHECK(V::buildSram(nullptr, V::kGoldenSeg1, mc, 0x545) == 0);
	// a different live GB_ADDR_CONFIG lands in pair 24
	CHECK(V::buildSram(s, V::kGoldenSeg1, mc, 0x26444) == V::kSramPairs && s[2 * 23] == 0xc042 && s[2 * 23 + 1] == 0x26444);
	// dpg offsets of a few other registers (video range / AON range / outside)
	CHECK(V::dpgOffset(V::kGoldenSeg1, V::kLocPowerStatus) == (((0x7E02u << 2) - 0x1f800 + 0x30000) >> 2));
	std::printf("sram: 27 pairs / 216 B, offsets == Vermilion list, CACHE2 0x%08x NC0 0x%08x\n", s[2 * 15 + 1], s[2 * 19 + 1]);
}

void testPackets()
{
	uint32_t p[V::kMaxFrameDw];
	const V::FrameIb ib = {0x0000800000001000ull, 43};
	uint32_t n = V::buildFrame(p, V::kMaxFrameDw, 0, 3, &ib, 1, 0x8004C01100ull, 7);
	CHECK(n == 64);
	CHECK(p[0] == 2 && p[1] == 3 && p[2] == 0x1000 && p[3] == 0x8000 && p[4] == 43);
	CHECK(p[5] == 3 && p[6] == 0x04C01100 && p[7] == 0x80 && p[8] == 7 && p[9] == 4 && p[10] == 1);
	bool nops = true;
	for (uint32_t i = 11; i < 64; i++) nops &= p[i] == 0;
	CHECK(nops);
	n = V::buildFrame(p, V::kMaxFrameDw, 60, 0, &ib, 1, 0x1000, 1);   // 11 dwords at 60 -> pad to 128
	CHECK(n == 68 && (60 + n) % 64 == 0);
	V::FrameIb four[4] = {ib, ib, ib, ib};
	n = V::buildFrame(p, V::kMaxFrameDw, 63, 1, four, 4, 0x1000, 1);  // 26 at 63 -> 128
	CHECK(n == 65 && (63 + n) % 64 == 0);
	CHECK(V::buildFrame(p, V::kMaxFrameDw, 0, 1, four, 5, 0x1000, 1) == 0);    // > kMaxFrameIbs
	const V::FrameIb bad = {0x1002, 4};
	CHECK(V::buildFrame(p, V::kMaxFrameDw, 0, 1, &bad, 1, 0x1000, 1) == 0);    // unaligned IB
	const V::FrameIb empty = {0x1000, 0};
	CHECK(V::buildFrame(p, V::kMaxFrameDw, 0, 1, &empty, 1, 0x1000, 1) == 0);
	CHECK(V::buildFrame(p, V::kMaxFrameDw, 0, 16, &ib, 1, 0x1000, 1) == 0);    // vmid > 15
	CHECK(V::buildFrame(p, 10, 0, 1, &ib, 1, 0x1000, 1) == 0);                 // does not fit

	uint32_t dib[V::kDecodeIbDw];
	V::buildDecodeIb(dib, 0x8004C04000ull);
	uint32_t sum = 0;
	for (uint32_t i = 4; i < 43; i++) sum += dib[i];
	CHECK(dib[0] == 0x10 && dib[1] == 0x30000002 && dib[2] == sum && dib[3] == 39 && dib[4] == 0x10 &&
	      dib[5] == 0x30000001 && dib[6] == 3 && dib[7] == 156 && dib[8] == 140 && dib[9] == 1 && dib[10] == 1 &&
	      dib[11] == 0x80 && dib[12] == 0x04C04000);
	static uint32_t msg[V::kMsgDwords];
	V::buildCreateMsg(msg, 1);
	CHECK(msg[0] == 0x28 && msg[1] == 0x38 && msg[2] == 1 && msg[4] == 1 && msg[12] == 0x780 && msg[13] == 0x440 && msg[14] == 0 &&
	      msg[1023] == 0);
	V::buildDestroyMsg(msg, 9);
	CHECK(msg[0] == 0x28 && msg[1] == 0x18 && msg[3] == 2 && msg[4] == 9 && msg[13] == 0);
}

// ================= VCN engine simulator =================
struct VSim {
	std::map<uint32_t, uint32_t> reg;
	std::vector<std::string> log;        // hook order
	std::vector<uint8_t> vram;           // the area only
	uint64_t areaVram = rdna3::cplayout::kVcnLo, areaMc = 0x8000000000ull + rdna3::cplayout::kVcnLo;
	bool smuUp = false, alreadyPowered = false, consume = true, signal = true, pspFail49 = false;
	uint32_t writes = 0, dbWrites = 0, sramLen = 0, ucodeLen = 0, sq[8] = {}, sqN = 0;
	uint32_t sram[V::kSramDwords] = {};
	V::Regs r{};
};
uint32_t vrd(void *c, uint32_t dw)
{
	VSim *s = static_cast<VSim *>(c);
	if (dw == s->r.powerStatus && !s->smuUp && !s->alreadyPowered) return 0xFFFFFFFFu;
	auto it = s->reg.find(dw);
	return it == s->reg.end() ? 0 : it->second;
}
void vwr(void *c, uint32_t dw, uint32_t v)
{
	VSim *s = static_cast<VSim *>(c);
	s->writes++;
	if (dw == s->r.rb1DbCtrl) s->dbWrites++;
	s->reg[dw] = v;
	if (dw == s->r.rbWptr && s->consume && (s->reg[s->r.rbEnable] & V::kRb1EnMask)) {
		// the VCPU consumes everything up to the new wptr; FENCE packets write their seq
		uint32_t rp = s->reg[s->r.rbRptr];
		while (rp != v) {
			const uint32_t *ring = (const uint32_t *)&s->vram[V::kOffRing];
			const uint32_t cmd = ring[rp];
			if (cmd == V::kCmdFence && s->signal) {
				const uint64_t a = ring[(rp + 1) % V::kRingDw] | ((uint64_t)ring[(rp + 2) % V::kRingDw] << 32);
				const uint64_t off = a - s->areaMc;
				if (off + 4 <= s->vram.size()) std::memcpy(&s->vram[off], &ring[(rp + 3) % V::kRingDw], 4);
			}
			const uint32_t len = cmd == V::kCmdIb ? 5 : cmd == V::kCmdFence ? 4 : 1;
			rp = (rp + len) % V::kRingDw;
		}
		s->reg[s->r.rbRptr] = rp;
	}
}
void vdelay(void *, uint32_t) {}
bool mwrite(void *c, uint64_t off, const void *src, uint32_t len)
{
	VSim *s = static_cast<VSim *>(c);
	if (off < s->areaVram || off + len > s->areaVram + V::kAreaSize) return false;
	std::memcpy(&s->vram[off - s->areaVram], src, len);
	if (off - s->areaVram == V::kOffFwShared + V::kFwSharedSqOff && s->sqN < 8) s->sq[s->sqN++] = *(const uint32_t *)src;
	return true;
}
bool mread(void *c, uint64_t off, void *dst, uint32_t len)
{
	VSim *s = static_cast<VSim *>(c);
	if (off < s->areaVram || off + len > s->areaVram + V::kAreaSize) return false;
	std::memcpy(dst, &s->vram[off - s->areaVram], len);
	return true;
}
bool mzero(void *c, uint64_t off, uint32_t len)
{
	VSim *s = static_cast<VSim *>(c);
	if (off < s->areaVram || off + len > s->areaVram + V::kAreaSize) return false;
	std::memset(&s->vram[off - s->areaVram], 0, len);
	return true;
}
int psp(void *c, uint32_t type, const uint8_t *d, uint32_t len)
{
	VSim *s = static_cast<VSim *>(c);
	s->log.push_back(type == V::kFwTypeVcn ? "psp13" : type == V::kFwTypeVcn0Ram ? "psp49" : "psp?");
	if (type == V::kFwTypeVcn) s->ucodeLen = len;
	if (type == V::kFwTypeVcn0Ram) {
		s->sramLen = len;
		if (len == V::kSramBytes) std::memcpy(s->sram, d, len);
		if (s->pspFail49) return -1;
	}
	return 0;
}
int smu(void *c, bool up)
{
	VSim *s = static_cast<VSim *>(c);
	s->log.push_back(up ? "smuUp" : "smuDown");
	s->smuUp = up;
	if (up) s->reg[s->r.powerStatus] = 1;
	else s->reg.erase(s->r.powerStatus);
	return 0;
}
void initEngine(V::Engine &e, VSim &s, const std::vector<uint8_t> &fw)
{
	s.vram.assign(V::kAreaSize, 0xA5);
	V::regsFrom(V::kGoldenSeg1, &s.r);
	e = V::Engine{};
	e.io = rdna3::RegIo{&s, vrd, vwr, vdelay, vdelay};
	e.mem = rdna3::gfx11cp::Mem{&s, mwrite, mread, mzero, nullptr};
	e.hooks = V::Hooks{&s, psp, smu};
	e.r = s.r;
	e.areaVram = s.areaVram;
	e.areaMc = s.areaMc;
	e.gbAddrConfig = 0x545;
	e.fw = fw.data();
	e.fwLen = (uint32_t)fw.size();
	e.state = V::State::kOff;
}

void testEngine(const std::vector<uint8_t> &fw)
{
	if (fw.empty()) return;
	{
		VSim s;
		V::Engine e;
		initEngine(e, s, fw);
		CHECK(V::readPowerStatus(e) == V::kPowerStatusOff);
		CHECK(V::start(e) == V::kOk && e.state == V::State::kRunning);
		CHECK(s.log.size() == 3 && s.log[0] == "psp13" && s.log[1] == "smuUp" && s.log[2] == "psp49");
		CHECK(s.ucodeLen == 395408 && s.sramLen == 216 && s.sram[0] == 0xd6 && s.sram[47] == 0x545);
		CHECK(s.reg[s.r.rbBaseLo] == 0x04C00000u && s.reg[s.r.rbBaseHi] == 0x80 && s.reg[s.r.rbSize] == 0x400);
		CHECK((s.reg[s.r.rbEnable] & V::kRb1EnMask) && (s.reg[s.r.powerStatus] & 0x107) == 0x105);
		CHECK(s.sqN >= 3 && s.sq[0] == 1 && s.sq[1] == 0x101 && s.sq[s.sqN - 1] == 1);   // is_enabled, RING_RESET, clear
		CHECK(*(uint32_t *)&s.vram[V::kOffFwShared] == 0x804u);
		CHECK(s.vram[V::kOffVcpu] == 0 && s.vram[V::kOffVcpu + V::kStackSize + V::kContextSize - 1] == 0);   // zeroed
		CHECK(V::ringTest(e, 1000) == V::kOk && e.wptr == 64);
		CHECK(V::ibTest(e, 1000) == V::kOk && e.wptr == 192);
		CHECK(*(uint32_t *)&s.vram[V::kOffFence] == 2);
		// user submit: frame lands, fence written in the user slot
		const V::FrameIb uib = {0x0000400000000000ull, 43};
		CHECK(V::submit(e, 3, &uib, 1, e.areaMc + V::kOffUserFence, 77) == V::kOk);
		CHECK(*(uint32_t *)&s.vram[V::kOffUserFence] == 77 && V::idle(e));
		// wrap: 20 more frames through the 1024-dword ring
		bool ok = true;
		for (uint32_t i = 0; i < 20; i++) ok &= V::submit(e, 1, &uib, 1, e.areaMc + V::kOffUserFence, 100 + i) == V::kOk;
		CHECK(ok && *(uint32_t *)&s.vram[V::kOffUserFence] == 119);
		// ring full when the VCPU stops consuming
		s.consume = false;
		int rc = V::kOk;
		uint32_t accepted = 0;
		for (uint32_t i = 0; i < 40 && rc == V::kOk; i++)
			if ((rc = V::submit(e, 1, &uib, 1, e.areaMc + V::kOffUserFence, 200 + i)) == V::kOk) accepted++;
		CHECK(rc == V::kErrNoSpace && accepted == 15);   // 16 frames of 64 dw minus the one that stays free
		s.consume = true;
		vwr(&s, s.r.rbWptr, (uint32_t)(e.wptr % V::kRingDw));   // VCPU catches up
		s.log.clear();
		CHECK(V::stop(e, 1000) == V::kOk && e.state == V::State::kStopped);
		CHECK(s.log.size() == 1 && s.log[0] == "smuDown");
		CHECK(s.sq[s.sqN - 1] == 0x201 || s.sqN == 8);
		CHECK(s.dbWrites == 0);   // VCN_RB1_DB_CTRL never written (answer 031 Q5)
		CHECK(V::stop(e, 1000) == V::kOk && s.log.size() == 1);   // idempotent
	}
	{   // already powered: refused before any write, no PSP / SMU
		VSim s;
		V::Engine e;
		initEngine(e, s, fw);
		s.alreadyPowered = true;
		s.reg[s.r.powerStatus] = 0x1;
		CHECK(V::start(e) == V::kErrAlreadyPowered && s.writes == 0 && s.log.empty() && e.state == V::State::kOff);
	}
	{   // ring test timeout -> stuck; stop still powers down
		VSim s;
		V::Engine e;
		initEngine(e, s, fw);
		CHECK(V::start(e) == V::kOk);
		s.consume = false;
		CHECK(V::ringTest(e, 100) == V::kErrRingTimeout && e.state == V::State::kStuck);
		CHECK(V::submit(e, 1, nullptr, 0, 0x1000, 1) == V::kErrState);
		s.log.clear();
		CHECK(V::stop(e, 100) == V::kErrStopTimeout && s.log.size() == 1 && s.log[0] == "smuDown");
	}
	{   // IB test fence never signalled
		VSim s;
		V::Engine e;
		initEngine(e, s, fw);
		CHECK(V::start(e) == V::kOk && V::ringTest(e, 100) == V::kOk);
		s.signal = false;
		CHECK(V::ibTest(e, 100) == V::kErrIbTimeout && e.state == V::State::kStuck);
		CHECK(V::stop(e, 100) == V::kOk);
	}
	{   // PSP VCN0_RAM failure after PowerUpVcn: stuck, stop powers down
		VSim s;
		V::Engine e;
		initEngine(e, s, fw);
		s.pspFail49 = true;
		CHECK(V::start(e) == V::kErrPsp && e.state == V::State::kStuck);
		s.log.clear();
		V::stop(e, 100);
		CHECK(s.log.size() == 1 && s.log[0] == "smuDown");
	}
	{   // corrupt firmware: refused before any access
		VSim s;
		V::Engine e;
		std::vector<uint8_t> bad = fw;
		bad[0x200] ^= 1;
		initEngine(e, s, bad);
		CHECK(V::start(e) == V::kErrFw && s.writes == 0 && s.log.empty());
	}
	std::printf("vcn engine: start / ring test / IB test / submit / wrap / ring-full / stop / refusals pass\n");
}

// ================= MMHUB simulator =================
struct MSim {
	std::map<uint32_t, uint32_t> reg;
	uint32_t semReads = 0, semWrites = 0, reqWrites = 0, lastReq = 0;
	bool ack = true;
	std::vector<std::pair<uint32_t, uint32_t>> wlog;
};
uint32_t mrd(void *c, uint32_t dw)
{
	MSim *s = static_cast<MSim *>(c);
	if (dw >= M::kSemLo && dw <= M::kSemHi) s->semReads++;
	if (dw == M::kGoldenBase0 + M::kLocEng0Ack + 17) return s->ack ? (s->lastReq & 0xFFFF) : 0;
	auto it = s->reg.find(dw);
	return it == s->reg.end() ? 0 : it->second;
}
void mwr(void *c, uint32_t dw, uint32_t v)
{
	MSim *s = static_cast<MSim *>(c);
	if (dw >= M::kSemLo && dw <= M::kSemHi) s->semWrites++;
	s->wlog.push_back({dw, v});
	if (dw == M::kGoldenBase0 + M::kLocEng0Req + 17) {
		s->reqWrites++;
		s->lastReq = v;
		return;
	}
	if (dw == M::kGoldenBase0 + M::kLocL2Cntl2) return;   // trigger bits read back 0
	s->reg[dw] = v;
}

void testMmhub()
{
	MSim s;
	// reset-ish values
	s.reg[M::kGoldenBase0 + M::kLocTlbCntl] = 0x00000501u;
	s.reg[M::kGoldenBase0 + M::kLocL2Cntl] = 0x00080602u;
	s.reg[M::kGoldenBase0 + M::kLocL2Cntl3] = 0x80100007u;
	s.reg[M::kGoldenBase0 + M::kLocL2Cntl4] = 0xc1u;
	s.reg[M::kGoldenBase0 + M::kLocL2Cntl5] = 0x3fe0u;
	for (uint32_t v = 0; v < 16; v++) s.reg[M::kGoldenBase0 + M::kLocCtx0Cntl + v] = 0x01fffe00u;
	s.reg[M::kGoldenBase0 + M::kLocCid2] = 0x00000003u;
	const auto snapshot = s.reg;
	rdna3::RegIo io{&s, mrd, mwr, vdelay, vdelay};
	M::Regs r{};
	CHECK(M::regsFrom(M::kGoldenBase0, &r));
	CHECK(r.semLo == 0x1A751 && r.semHi == 0x1A762 && r.eng17Req == 0x1A774 && r.eng17Ack == 0x1A786 && r.cid2 == 0x1A71B);
	CHECK(M::ctxCntl(r, 1) == 0x1A741 && M::ctxBaseLo(r, 1) == 0x1A7AD && M::ctxStartLo(r, 7) == 0x1A7D9 &&
	      M::ctxEndLo(r, 7) == 0x1A7F9 && M::engRangeLo(r, 17) == 0x1A7A9);
	// no address the module ever forms lies in the SEM block
	bool clean = true;
	for (uint32_t v = 0; v < 16; v++)
		clean &= !M::isSem(r, M::ctxCntl(r, v)) && !M::isSem(r, M::ctxBaseLo(r, v)) && !M::isSem(r, M::ctxEndLo(r, v) + 1);
	for (uint32_t e = 0; e < 18; e++)
		clean &= !M::isSem(r, M::engRangeLo(r, e)) && !M::isSem(r, M::engRangeLo(r, e) + 1) &&
		         !M::isSem(r, M::kGoldenBase0 + M::kLocEng0Req + e) && !M::isSem(r, M::kGoldenBase0 + M::kLocEng0Ack + e);
	CHECK(clean);
	M::Report rep{};
	// the guard itself: a SEM access is refused and never reaches the device
	for (uint32_t dw = r.semLo; dw <= r.semHi; dw++) {
		(void)M::rd(io, r, dw, &rep);
		M::wr(io, r, dw, 1, &rep);
	}
	CHECK(rep.semRefused == 36 && s.semReads == 0 && s.semWrites == 0 && rep.reads == 0 && rep.writes == 0);
	rep = M::Report{};
	const uint64_t faultPa = 0x1234567000ull, sysPa = 0x0000008004060000ull - 0x8000000000ull + 0x0;
	M::EnableCfg cfg{faultPa, sysPa};
	M::Saved sv{};
	CHECK(M::programVmid(io, r, 1, 0x1001, &sv, &rep) == M::kErrNotSaved);
	CHECK(M::enable(io, r, cfg, &sv, &rep) == M::kOk && sv.valid);
	CHECK(s.reg[r.faultDefLo] == (uint32_t)(faultPa >> 12) && s.reg[r.faultDefHi] == (uint32_t)(faultPa >> 44));
	CHECK(s.reg[r.sysDefLsb] == (uint32_t)(sysPa >> 12) && s.reg[r.sysDefMsb] == 0);
	CHECK(s.reg[r.tlbCntl] == 0x1859u && s.reg[r.l2Cntl] == 0x00080E01u && s.reg[r.l2Cntl3] == 0x80130009u &&
	      s.reg[r.l2Cntl4] == 1u && s.reg[r.l2Cntl5] == 0x3fe0u && s.reg[r.identity[0]] == 0xFFFFFFFFu && s.reg[r.identity[1]] == 0xF);
	CHECK(s.reg[M::engRangeLo(r, 0)] == 0xFFFFFFFFu && s.reg[M::engRangeLo(r, 17) + 1] == 0x1Fu);
	CHECK(s.reg[M::ctxCntl(r, 1)] == 0x01fffe00u);   // enable() leaves the contexts alone
	const uint32_t enW = rep.enableWrites;
	// VMID mirror
	const uint64_t root = gpuvm::pdeLocal(0x0000000005010000ull);
	for (uint32_t v = 1; v <= 7; v++) CHECK(M::programVmid(io, r, v, root, &sv, &rep) == M::kOk);
	CHECK(s.reg[M::ctxCntl(r, 3)] == 0x01fffe07u && s.reg[M::ctxBaseLo(r, 3)] == (uint32_t)root &&
	      s.reg[M::ctxEndLo(r, 3)] == 0xFFFFFFFFu && s.reg[M::ctxEndLo(r, 3) + 1] == 0xF && s.reg[M::ctxStartLo(r, 3)] == 0);
	CHECK(s.reg[M::ctxCntl(r, 0)] == 0x01fffe00u && s.reg[M::ctxCntl(r, 8)] == 0x01fffe00u);   // 0 and 8..15 untouched
	CHECK(M::programVmid(io, r, 0, root, &sv, &rep) == M::kErrVmid && M::programVmid(io, r, 8, root, &sv, &rep) == M::kErrVmid);
	// flush: REQ / ACK, CID2 bit 25
	CHECK(M::flush(io, r, 3, 2000, &rep) == M::kOk);
	CHECK(s.lastReq == gpuvm::invReq(3) && s.reqWrites == 1 && (s.reg[r.cid2] & M::kCid2PrivateInvalidation) &&
	      (s.reg[r.cid2] & 3) == 3);
	s.ack = false;
	CHECK(M::flush(io, r, 3, 2000, &rep) == M::kErrAckTimeout && rep.flushRetries == 1 && rep.flushTimeouts == 1 &&
	      s.reqWrites == 3);
	s.ack = true;
	CHECK(M::flush(io, r, 0, 2000, &rep) == M::kErrVmid && M::flush(io, r, 8, 2000, &rep) == M::kErrVmid);
	// fault decode
	const M::Fault f = M::decodeFault(0x00340E31u, 0x00012345u, 0x3u);
	CHECK(f.any && f.more && f.vmid == 3 && f.rw && f.cid == 0x07 && f.permission == 3 && f.addr == 0x300012345000ull);
	s.reg[r.faultStatus] = 0;
	CHECK(!M::readFault(io, r, &rep).any);
	// restore: everything back to the snapshot (except CID2, which keeps Linux's private-invalidation bit)
	CHECK(M::restore(io, r, &sv, &rep) == M::kOk && !sv.valid);
	bool same = true;
	for (auto &kv : s.reg) {
		if (kv.first == r.cid2) continue;
		auto it = snapshot.find(kv.first);
		const uint32_t want = it == snapshot.end() ? 0 : it->second;
		if (kv.second != want) {
			std::printf("FAIL restore 0x%x = 0x%08x, want 0x%08x\n", kv.first, kv.second, want);
			same = false;
		}
	}
	CHECK(same);
	CHECK(M::restore(io, r, &sv, &rep) == M::kErrNotSaved);
	CHECK(s.semReads == 0 && s.semWrites == 0 && rep.semRefused == 0);
	std::printf("mmhub: enable %u writes, 7 VMIDs mirrored, flush %u (retries %u), restore %u writes, SEM reads %u writes %u\n",
	            enW, rep.flushes, rep.flushRetries, rep.restoreWrites, s.semReads, s.semWrites);
}

void testSmu()
{
	CHECK(smu13::isVcnAllowed(0x2A, 0) && smu13::isVcnAllowed(0x2B, 0));
	CHECK(!smu13::isVcnAllowed(0x2A, 1u << 16) && !smu13::isVcnAllowed(0x2B, 1) && !smu13::isVcnAllowed(0x2C, 0) &&
	      !smu13::isVcnAllowed(0x2D, 0) && !smu13::isVcnAllowed(0x29, 0));
	CHECK(!smu13::isAllowed(0x2A) && !smu13::isSetupAllowed(0x2A, 0) && !smu13::isPinAllowed(0x2A, 0) &&
	      !smu13::isUnpinAllowed(0x2B, 0));
}

void testStaging(const char *fwDir, const std::vector<uint8_t> &vcn)
{
	// the non-PSP firmware buffer [8, 16) MiB: everything staged before VCN (GFX_FW set incl. DMUB, page aligned)
	// plus the VCN ucode and the SRAM list must fit (the kext checks the same at run time)
	if (!fwDir) {
		std::printf("NOTE staging bound skipped (no firmware dir)\n");
		return;
	}
	const char *names[] = {"sdma_6_0_0", "gc_11_0_0_pfp", "gc_11_0_0_me", "gc_11_0_0_mec", "gc_11_0_0_mes_2",
	                       "gc_11_0_0_mes1", "gc_11_0_0_imu", "gc_11_0_0_rlc", "dcn_3_2_0_dmcub"};
	uint64_t used = 0;
	for (const char *n : names) {
		const auto d = loadFile((std::string(fwDir) + "/" + n + ".bin").c_str());
		CHECK(!d.empty());
		used = (used + 0xFFF) & ~0xFFFull;
		used += d.size();   // upper bound: whole files (the kext stages pieces of them)
	}
	used = (used + 0xFFF) & ~0xFFFull;
	const uint64_t vcnEnd = ((used + vcn.size() + 0xFFF) & ~0xFFFull) + V::kSramBytes;
	std::printf("staging: GFX+DMUB <= 0x%llx, + VCN ucode + SRAM <= 0x%llx of 0x%x\n", (unsigned long long)used,
	            (unsigned long long)vcnEnd, rdna3::regs::kNpFwBufMax);
	CHECK(vcnEnd <= rdna3::regs::kNpFwBufMax);
}

}  // namespace

int main(int argc, char **argv)
{
	if (argc < 3) {
		std::printf("usage: test_vcn <amdgpu-headers dir> <vcn_4_0_0.bin> [firmware dir]\n");
		return 2;
	}
	const auto fw = loadFile(argv[2]);
	testOffsets(argv[1]);
	testFw(fw);
	testSram();
	testPackets();
	testEngine(fw);
	testMmhub();
	testSmu();
	testStaging(argc > 3 ? argv[3] : nullptr, fw);
	std::printf("test_vcn: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
