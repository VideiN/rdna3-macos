// SPDX-License-Identifier: MIT
// Host unit test for amd/discovery.cpp (Linux g++/clang++).
//
//   test_discovery <golden ip_discovery_summary.txt> [--emit]
//
// Builds synthetic IP Discovery binaries from the golden dump (binary_header v1 and v2, 32-bit and
// 64-bit base-address tables, with a harvest table), parses them with the kext's parser, and checks:
//   - every golden instance round-trips (hw_id, instance, version, harvest, bases)
//   - checksums, signatures, truncation and die/offset corruption are rejected without out-of-bounds reads
// --emit prints the parsed v1 result as kext-style "[RDNA3] IP ..." lines (input for verify_discovery.py).
#include "../amd/discovery.hpp"
#include "../amd/navi31_regs.hpp"
#include "../amd/reg_base.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

using namespace rdna3::discovery;

namespace {

struct Golden {
	int die, hw, inst, major = 0, minor = 0, rev = 0, harvest = 0;
	std::vector<uint32_t> bases;
};

int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

// Line-based parser: "=== die/D/H/I/field ===" followed by zero or more value lines.
std::vector<Golden> loadGolden(const char *path)
{
	std::ifstream in(path);
	std::map<std::tuple<int, int, int>, Golden> m;
	std::string line, field;
	Golden *cur = nullptr;
	while (std::getline(in, line)) {
		int d, h, i; char f[64];
		if (std::sscanf(line.c_str(), "=== die/%d/%d/%d/%63[^ ] ===", &d, &h, &i, f) == 4) {
			auto &g = m[{d, h, i}];
			g.die = d; g.hw = h; g.inst = i;
			cur = &g; field = f;
			continue;
		}
		if (line.rfind("===", 0) == 0) { cur = nullptr; continue; }  // other headers (e.g. die/0/num_ips)
		if (!cur || line.empty()) continue;
		unsigned long v = std::stoul(line, nullptr, 0);
		if (field == "base_addr") cur->bases.push_back((uint32_t)v);
		else if (field == "major") cur->major = (int)v;
		else if (field == "minor") cur->minor = (int)v;
		else if (field == "revision") cur->rev = (int)v;
		else if (field == "harvest") cur->harvest = (int)v;
	}
	std::vector<Golden> out;
	for (auto &kv : m) out.push_back(kv.second);
	return out;
}

void put16(std::vector<uint8_t> &b, size_t at, uint16_t v) { b[at] = v & 0xFF; b[at + 1] = v >> 8; }
void put32(std::vector<uint8_t> &b, size_t at, uint32_t v) { for (int i = 0; i < 4; i++) b[at + i] = (v >> (8 * i)) & 0xFF; }

// Build a discovery binary: header (v1 or v2) | ip_discovery_header | die 0 | entries | harvest table.
std::vector<uint8_t> build(const std::vector<Golden> &g, int hdrMajor, bool base64)
{
	std::vector<uint8_t> b(kTmrSize, 0);
	const size_t tl = hdrMajor == 2 ? 16 : 12;               // table_list offset
	const size_t ih = 0x80;                                   // ip_discovery_header
	put32(b, 0, kBinarySignature);
	put16(b, 4, (uint16_t)hdrMajor); put16(b, 6, 0);
	if (hdrMajor == 2) put16(b, 12, kTotalTables);
	// ip_discovery_header
	put32(b, ih, kDiscoveryTableSignature);
	put16(b, ih + 4, base64 ? 4 : 2);
	put32(b, ih + 8, 0);
	put16(b, ih + 12, 1);                                     // num_dies
	const size_t die = ih + 80;
	put16(b, ih + 14, 0); put16(b, ih + 16, (uint16_t)die);   // die_info[0]
	if (base64) b[ih + 78] = 1;
	put16(b, die, 0); put16(b, die + 2, (uint16_t)g.size());
	size_t at = die + 4;
	for (const auto &e : g) {
		put16(b, at, (uint16_t)e.hw); b[at + 2] = (uint8_t)e.inst; b[at + 3] = (uint8_t)e.bases.size();
		b[at + 4] = (uint8_t)e.major; b[at + 5] = (uint8_t)e.minor; b[at + 6] = (uint8_t)e.rev;
		b[at + 7] = base64 ? 0 : (uint8_t)(e.harvest & 0xF);
		at += 8;
		for (uint32_t v : e.bases) {
			if (base64) { put32(b, at, v | 0x40000000u /* high bits must be masked off */); put32(b, at + 4, 0xABCD0000u); at += 8; }
			else { put32(b, at, v); at += 4; }
		}
	}
	const uint16_t ipSize = (uint16_t)(at - ih);
	put16(b, ih + 6, ipSize);
	// harvest table
	const size_t hv = (at + 15) & ~size_t(15);
	put32(b, hv, kHarvestTableSignature); put32(b, hv + 4, 1);
	const size_t end = hv + kHarvestTableSize;
	// table_list
	put16(b, tl + 0 * 8, (uint16_t)ih); put16(b, tl + 0 * 8 + 2, checksum16(&b[ih], ipSize)); put16(b, tl + 0 * 8 + 4, ipSize);
	put16(b, tl + 2 * 8, (uint16_t)hv); put16(b, tl + 2 * 8 + 2, checksum16(&b[hv], kHarvestTableSize));
	// binary checksum over [10, binary_size)
	put16(b, 10, (uint16_t)end);
	put16(b, 8, checksum16(&b[10], end - 10));
	return b;
}

bool same(const Golden &g, const IpEntry &e)
{
	if (e.hwId != g.hw || e.instance != g.inst || e.major != g.major || e.minor != g.minor || e.revision != g.rev) return false;
	if (e.numBases != g.bases.size()) return false;
	for (size_t k = 0; k < g.bases.size() && k < kMaxBases; k++) if (e.base[k] != g.bases[k]) return false;
	return true;
}

void roundTrip(const std::vector<Golden> &g, int hdr, bool b64)
{
	auto bin = build(g, hdr, b64);
	static Result r;
	int s = parse(bin.data(), bin.size(), &r);
	CHECK(s == kOk, "hdr v%d base64=%d: status %s", hdr, b64, statusName(s));
	CHECK(r.ipCount == g.size(), "hdr v%d base64=%d: ipCount %u != %zu", hdr, b64, r.ipCount, g.size());
	CHECK(r.base64 == b64, "base64 flag");
	CHECK((r.tablesChecked & 0x5) == 0x5, "IP_DISCOVERY + HARVEST tables checked (mask 0x%x)", r.tablesChecked);
	for (size_t i = 0; i < g.size() && i < r.ipCount; i++)
		CHECK(same(g[i], r.ips[i]), "hdr v%d base64=%d: entry %zu (hw %d inst %d) mismatch", hdr, b64, i, g[i].hw, g[i].inst);
}

void negative(const std::vector<Golden> &g)
{
	static Result r;
	auto good = build(g, 1, false);
	{ auto b = good; b[0] ^= 1; CHECK(parse(b.data(), b.size(), &r) == kErrSignature, "signature"); }
	{ auto b = good; b[200] ^= 0x5A; CHECK(parse(b.data(), b.size(), &r) == kErrBinaryChecksum, "binary checksum"); }
	{ auto b = good; put16(b, 4, 3); CHECK(parse(b.data(), b.size(), &r) == kErrHeaderVersion, "version_major 3 rejected (not covered by checksum)"); }
	{   // IP table checksum: corrupt the table and repair the binary checksum so only the table check fails
		auto b = good; b[0x80 + 100] ^= 0x11; put16(b, 8, checksum16(&b[10], (uint16_t)(b[10] | (b[11] << 8)) - 10));
		CHECK(parse(b.data(), b.size(), &r) == kErrTableChecksum, "ip table checksum (got %s)", statusName(r.status)); }
	{   // die offset pointing past the buffer (binary checksum repaired)
		auto b = good; put16(b, 0x80 + 16, 0xFFF0); put16(b, 8, checksum16(&b[10], (uint16_t)(b[10] | (b[11] << 8)) - 10));
		int s = parse(b.data(), b.size(), &r);
		CHECK(s == kErrDie || s == kErrTableChecksum, "die offset (got %s)", statusName(s)); }
	// truncations: every prefix length must fail cleanly (never read past len)
	const size_t bsize = good[10] | (good[11] << 8);
	int okCount = 0;
	for (size_t n = 0; n < bsize; n += 7) if (parse(good.data(), n, &r) == kOk) okCount++;
	CHECK(okCount == 0, "truncated buffers parsed ok %d times", okCount);
	CHECK(parse(nullptr, 100, &r) == kErrShort, "null");
	CHECK(checksum16((const uint8_t *)"\xff\xff\x02", 3) == 0x0200, "checksum wraps at 16 bits");
}

void regTable(const std::vector<Golden> &g)
{
	using namespace rdna3;
	static Result r;
	auto bin = build(g, 1, false);
	CHECK(parse(bin.data(), bin.size(), &r) == kOk, "parse for reg table");
	static IpRegTable t;
	const uint32_t n = t.build(r);
	CHECK(n == g.size(), "distinct keys %u != %zu", n, g.size());
	CHECK(t.replaced() == 0, "no duplicate keys in golden");

	uint32_t dw = 0;
	// cross-check: dynamic NBIF base[2] + regRCC_DEV0_EPF0_RCC_CONFIG_MEMSIZE == hardcoded mmRCC_CONFIG_MEMSIZE
	CHECK(t.regOffset(hwid::kNbif, 0, 2, 0x00c3, &dw) && dw == regs::kRccConfigMemsize, "NBIF memsize 0x%x", dw);
	CHECK(t.regOffset(hwid::kMp0, 0, 0, 0x0061, &dw) && dw == regs::kMp0SmnC2pmsg33, "MP0 C2PMSG_33 0x%x", dw);
	CHECK(t.regOffset(hwid::kNbif, 0, regs::kNbifRsmuSeg, regs::kRsmuIndexLocal, &dw) && dw == regs::kRsmuIndexExpected, "RSMU_INDEX 0x%x", dw);
	CHECK(t.regOffset(hwid::kNbif, 0, regs::kNbifRsmuSeg, regs::kRsmuDataLocal, &dw) && dw == regs::kRsmuDataExpected, "RSMU_DATA 0x%x", dw);
	// MP1 FIRMWARE_FLAGS: beyond BAR5, byte address == smnMP1_FIRMWARE_FLAGS
	CHECK(t.regOffset(hwid::kMp1, 0, 0, regs::kMp1FirmwareFlagsLocal, &dw) && dw * 4u == 0x3010024u, "MP1 fw flags 0x%x", dw);
	// every probe register resolves to its hand-computed dword
	for (const auto &p : regs::kProbeRegs) {
		uint32_t d = 0;
		CHECK(t.regOffset(p.hwId, p.instance, p.seg, p.local, &d) && d == p.expectDword, "probe %s.%s -> 0x%x (exp 0x%x)", p.ip, p.name, d, p.expectDword);
	}
	// Phase 2.2 tables: IH 6.0 (written), MMHUB aperture / NBIO interrupt / post-probe (read only)
	{
		auto chk = [&](const regs::RegDef &p, const char *tbl) {
			uint32_t d = 0;
			CHECK(t.regOffset(p.hwId, 0, p.seg, p.local, &d) && d == p.expectDword, "%s %s -> 0x%x (exp 0x%x)", tbl, p.name, d, p.expectDword);
		};
		for (const auto &p : regs::kIhRegDefs) chk(p, "ih6");
		for (const auto &p : regs::kMmhubApertureDefs) chk(p, "mmhub");
		for (const auto &p : regs::kPostProbeDefs) chk(p, "postprobe");
		chk(regs::kIhChicken, "ih6");
		chk(regs::kNbioInterruptCntl, "nbio");
		chk(regs::kNbioInterruptCntl2, "nbio");
		CHECK(regs::kIhRegCount == 14 && regs::kMmhubApertureCount == 12 && regs::kPostProbeCount == 19, "phase 2.2 table sizes");
		CHECK(std::strcmp(regs::kPostProbeDefs[regs::kPpCpStat].name, "CP_STAT") == 0 &&
		      std::strcmp(regs::kPostProbeDefs[regs::kPpBootloadStatus].name, "RLC_RLCS_BOOTLOAD_STATUS") == 0, "post-probe indices");
	}
	// SDMA0/SDMA1 discovery entries carry the GC bases (sdma_v6_0 addresses through GC_HWIP)
	for (uint8_t sgm = 0; sgm < 4; sgm++) {
		uint32_t gc = 0, s0 = 1, s1 = 2;
		CHECK(t.base(hwid::kGc, 0, sgm, &gc) && t.base(hwid::kSdma0, 0, sgm, &s0) && t.base(hwid::kSdma1, 0, sgm, &s1) && gc == s0 && gc == s1, "SDMA bases == GC seg %u", sgm);
	}
	// failures never fall back to 0
	dw = 0xA5A5A5A5u;
	CHECK(!t.regOffset(999, 0, 0, 0, &dw) && dw == 0xA5A5A5A5u, "unknown hw_id rejected");
	CHECK(!t.regOffset(hwid::kGc, 7, 0, 0, &dw), "unknown instance rejected");
	CHECK(!t.regOffset(hwid::kGc, 0, 4, 0, &dw), "segment >= num_base_address rejected");
	CHECK(!t.regOffset(hwid::kNbif, 0, 5, 0xFFFFFFFFu, &dw), "u32 overflow rejected");
	CHECK(!t.regOffset(hwid::kGc, 0, 0, 0, nullptr), "null out rejected");
	CHECK(t.regOffset(hwid::kHdp, 0, 0, 0, &dw), "HDP present");
	CHECK(t.regOffset(hwid::kDmu, 0, 2, 0, &dw) && dw == 0x34C0, "DMU base[2] 0x%x", dw);
	CHECK(!t.regOffset(hwid::kVcn, 2, 0, 0, &dw) && t.regOffset(hwid::kVcn, 1, 0, 0, &dw), "VCN has instances 0,1 only");
	// Linux semantics: a later duplicate (hw_id, instance) replaces the earlier one
	{
		static Result r2;
		r2 = r;
		if (r2.ipCount < kMaxIps) {
			IpEntry dup = r2.ips[0];
			dup.base[0] ^= 0x100;
			r2.ips[r2.ipCount++] = dup;
			static IpRegTable t2;
			t2.build(r2);
			uint32_t b = 0;
			CHECK(t2.replaced() == 1 && t2.count() == n && t2.base(dup.hwId, dup.instance, 0, &b) && b == dup.base[0], "duplicate key: last wins");
		}
	}
	// a failed parse builds an empty table
	{
		static Result bad;
		auto b2 = bin; b2[0] ^= 1;
		parse(b2.data(), b2.size(), &bad);
		static IpRegTable t3;
		CHECK(t3.build(bad) == 0 && !t3.regOffset(hwid::kGc, 0, 0, 0, &dw), "empty table on parse failure");
	}
}

}  // namespace

int main(int argc, char **argv)
{
	if (argc < 2) { std::fprintf(stderr, "usage: %s <ip_discovery_summary.txt> [--emit]\n", argv[0]); return 2; }
	auto g = loadGolden(argv[1]);
	if (g.empty()) { std::fprintf(stderr, "no golden entries in %s\n", argv[1]); return 2; }
	const bool emit = argc > 2 && !std::strcmp(argv[2], "--emit");

	roundTrip(g, 1, false);
	roundTrip(g, 2, false);
	roundTrip(g, 1, true);
	negative(g);
	regTable(g);

	if (emit) {
		static Result r;
		auto bin = build(g, 1, false);
		parse(bin.data(), bin.size(), &r);
		for (uint32_t i = 0; i < r.ipCount; i++) {
			const IpEntry &e = r.ips[i];
			std::printf("[RDNA3] IP die=%u hw_id=%u inst=%u ver=%u.%u.%u harvest=0x%X nbase=%u base=",
			            e.die, e.hwId, e.instance, e.major, e.minor, e.revision, e.harvest, e.numBases);
			for (uint8_t k = 0; k < e.basesStored; k++) std::printf("%s0x%08X", k ? "," : "", e.base[k]);
			std::printf("\n");
		}
		std::printf("[RDNA3] IP discovery done: count=%u\n", r.ipCount);
	} else {
		std::printf("golden instances: %zu\n", g.size());
		std::printf("%s (%d failure%s)\n", failures ? "FAILED" : "ALL TESTS PASSED", failures, failures == 1 ? "" : "s");
	}
	return failures ? 1 : 0;
}
