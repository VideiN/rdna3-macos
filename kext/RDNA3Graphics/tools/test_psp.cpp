// SPDX-License-Identifier: MIT
// Host unit tests for amd/psp_ucode, amd/smu13 and amd/psp13 (ASan/UBSan, no kernel headers).
//   test_psp <psp_13_0_0_sos.bin>
// The real firmware is parsed and checked against the values Linux reports for this board
// (golden-dump/amdgpu_firmware_info.txt: SOS 0x00310035); SMU and PSP protocols run against simulated devices.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "amd/psp13.hpp"
#include "amd/psp_ucode.hpp"
#include "amd/smu13.hpp"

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

static std::vector<uint8_t> readFile(const char *p)
{
	std::vector<uint8_t> v;
	FILE *f = std::fopen(p, "rb");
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

// ---------------------------------------------------------------------------------------------------------------
// psp_ucode
// ---------------------------------------------------------------------------------------------------------------
static void testUcode(const std::vector<uint8_t> &fw)
{
	psp::SosImage img;
	CHECK(psp::parseSos(fw.data(), (uint32_t)fw.size(), &img) == psp::kOk);
	std::printf("psp_13_0_0_sos.bin: %zu bytes, header v%u.%u ip %u.%u ucode_version 0x%08x ucode %u bytes @%u, "
	            "crc32 field 0x%08x, file crc32 0x%08x, bins %u\n",
	            fw.size(), img.hdrMajor, img.hdrMinor, img.ipMajor, img.ipMinor, img.ucodeVersion,
	            img.ucodeSizeBytes, img.ucodeArrayOffset, img.crc32Field, psp::crc32(fw.data(), fw.size()), img.used);
	for (uint32_t i = 0; i < img.used; i++)
		std::printf("  [%u] %-8s fw_version 0x%08x offset %6u size %6u file@%6u\n", i, psp::typeName(img.comp[i].type),
		            img.comp[i].version, img.comp[i].offsetBytes, img.comp[i].sizeBytes, img.comp[i].fileOffset);
	CHECK(img.hdrMajor == 2 && img.hdrMinor == 0);
	CHECK(img.ipMajor == 13 && img.ipMinor == 0);
	CHECK(img.ucodeVersion == 0x00310035u);  // golden: SOS firmware version 0x00310035
	CHECK(img.used == 6);
	const psp::Component *sos = img.find(psp::kTypeSos);
	CHECK(sos && sos->version == 0x00310035u && sos->sizeBytes == 99200 && sos->fileOffset == 256 + 157584);
	CHECK(img.find(psp::kTypeSysDrv) && img.find(psp::kTypeKdb) && img.find(psp::kTypeSpl) &&
	      img.find(psp::kTypeToc) && img.find(psp::kTypeRl));
	CHECK(!img.find(psp::kTypeSocDrv) && !img.find(psp::kTypeRasDrv));
	CHECK(img.find(psp::kTypeToc)->version == 0xc);  // golden: TOC firmware version 0x0000000c
	CHECK(psp::crc32(reinterpret_cast<const uint8_t *>("123456789"), 9) == 0xCBF43926u);  // CRC-32 check value

	// plan (psp_hw_start order for MP0 13.0.0): KDB, SPL(kdb blob), SYS_DRV, SOS
	psp13::Step plan[psp13::kMaxSteps];
	const uint32_t n = psp13::buildPlan(img, plan, psp13::kMaxSteps);
	CHECK(n == 4);
	if (n == 4) {
		CHECK(plan[0].cmd == 0x80000 && plan[0].blobType == psp::kTypeKdb);
		CHECK(plan[1].cmd == 0x10000000 && plan[1].blobType == psp::kTypeKdb && plan[1].gateType == psp::kTypeSpl);
		CHECK(plan[2].cmd == 0x10000 && plan[2].blobType == psp::kTypeSysDrv);
		CHECK(plan[3].cmd == 0x20000 && plan[3].blobType == psp::kTypeSos);
	}
	for (uint32_t i = 0; i < n; i++)
		std::printf("  plan[%u] %-14s %-28s (0x%08x)\n", i, plan[i].name, psp13::cmdName(plan[i].cmd), plan[i].cmd);

	// negative: each must fail with the given status
	struct Neg {
		const char *what;
		int expect;
		std::vector<uint8_t> data;
	};
	std::vector<Neg> negs;
	{ auto d = fw; d.resize(d.size() - 1); negs.push_back({"truncated by 1 byte", psp::kErrSizeMismatch, d}); }
	{ auto d = fw; d.resize(20); negs.push_back({"truncated to 20 bytes", psp::kErrTooSmall, d}); }
	{ auto d = fw; put32(d, 0, (uint32_t)d.size() + 4); negs.push_back({"size_bytes too large", psp::kErrSizeMismatch, d}); }
	{ auto d = fw; d[8] = 1; negs.push_back({"header major 1", psp::kErrHeaderVersion, d}); }
	{ auto d = fw; put32(d, 32, 26); negs.push_back({"bin count 26", psp::kErrBinCount, d}); }
	{ auto d = fw; put32(d, 32, 0); negs.push_back({"bin count 0", psp::kErrBinCount, d}); }
	{ auto d = fw; put32(d, 36 + 16 * 1 + 8, 0xFFFFFF00u); negs.push_back({"SOS offset huge", psp::kErrComponentBounds, d}); }
	{ auto d = fw; put32(d, 36 + 16 * 5 + 12, 2401); negs.push_back({"RL size +1 past end", psp::kErrComponentBounds, d}); }
	{ auto d = fw; put32(d, 36 + 16 * 1 + 12, 0); negs.push_back({"SOS size 0", psp::kErrComponentSize, d}); }
	{ auto d = fw; put32(d, 36 + 16 * 2 + 0, 99); negs.push_back({"bad type 99", psp::kErrComponentType, d}); }
	{ auto d = fw; put32(d, 36 + 16 * 2 + 0, 1); negs.push_back({"duplicate SOS", psp::kErrDuplicate, d}); }
	{ auto d = fw; put32(d, 24, 0xFFFFFFF0u); negs.push_back({"ucode array offset huge", psp::kErrHeaderLayout, d}); }
	{ auto d = fw; put32(d, 24, 40); negs.push_back({"descriptors overlap ucode", psp::kErrHeaderLayout, d}); }
	for (const Neg &ng : negs) {
		psp::SosImage bad;
		const int st = psp::parseSos(ng.data.data(), (uint32_t)ng.data.size(), &bad);
		CHECK(st == ng.expect);
		CHECK(bad.find(psp::kTypeSos) == nullptr);
		std::printf("  negative ok: %-28s -> %s\n", ng.what, psp::statusName(st));
	}
	{
		auto d = fw;
		d[100000] ^= 0x01;  // payload bit flip: header still parses, CRC differs (kext compares with bin2c CRC)
		psp::SosImage x;
		CHECK(psp::parseSos(d.data(), (uint32_t)d.size(), &x) == psp::kOk);
		CHECK(psp::crc32(d.data(), d.size()) != psp::crc32(fw.data(), fw.size()));
		std::printf("  negative ok: %-28s -> crc32 0x%08x != 0x%08x\n", "payload bit flip",
		            psp::crc32(d.data(), d.size()), psp::crc32(fw.data(), fw.size()));
	}
	CHECK(psp::parseSos(nullptr, 100, &img) == psp::kErrNull);
	CHECK(psp::parseSos(fw.data(), (uint32_t)fw.size(), nullptr) == psp::kErrNull);
}

// ---------------------------------------------------------------------------------------------------------------
// simulated device
// ---------------------------------------------------------------------------------------------------------------
struct Dev {
	std::map<uint32_t, uint32_t> reg;
	std::vector<std::pair<uint32_t, uint32_t>> writes;
	uint64_t usElapsed = 0;
	// SMU model
	bool smuOn = true, smuRespond = true;
	uint32_t smuResp = 0x1;
	// PSP model
	bool pspOn = true;
	uint32_t pspCmdErr = 0;          // if != 0, C2PMSG_35 becomes 0x80000000 | err after the command at pspErrStep
	int pspErrStep = -1;
	bool pspSosNeverAlive = false;
	int pspCmdCount = 0;
	std::vector<uint32_t> pspCmds, pspArg36;
	std::vector<uint32_t> stagedLen;
	uint32_t expected36 = 0;

	static constexpr uint32_t kMsg = 0x16282, kArg = 0x16292, kResp = 0x1629A;
	static constexpr uint32_t k33 = 0x16061, k35 = 0x16063, k36 = 0x16064, k58 = 0x1607A, k81 = 0x16091;

	uint32_t rd(uint32_t dw) { return reg.count(dw) ? reg[dw] : 0; }
	void wr(uint32_t dw, uint32_t v)
	{
		writes.push_back({dw, v});
		reg[dw] = v;
		if (dw == kMsg && smuOn && smuRespond) {
			uint32_t arg = rd(kArg);
			if (v == smu13::kMsgTestMessage) arg = arg + 1;
			else if (v == smu13::kMsgGetSmuVersion) arg = 0x004e8300;
			else if (v == smu13::kMsgGetDriverIfVersion) arg = 0x40;
			reg[kArg] = arg;
			reg[kResp] = smuResp;
		}
		if (dw == k35 && pspOn) {
			pspCmds.push_back(v);
			pspArg36.push_back(rd(k36));
			const int idx = pspCmdCount++;
			if (v == psp13::kBlLoadSosdrv) {
				reg[k35] = 0;  // bootloader hands over
				if (!pspSosNeverAlive) {
					reg[k81] = 0x1;
					reg[k58] = 0x00310035;
				}
			} else {
				reg[k35] = (idx == pspErrStep) ? (0x80000000u | pspCmdErr) : 0x80000000u;
			}
		}
	}
	static uint32_t r(void *c, uint32_t dw) { return static_cast<Dev *>(c)->rd(dw); }
	static void w(void *c, uint32_t dw, uint32_t v) { static_cast<Dev *>(c)->wr(dw, v); }
	static void ud(void *c, uint32_t us) { static_cast<Dev *>(c)->usElapsed += us; }
	static void md(void *c, uint32_t ms) { static_cast<Dev *>(c)->usElapsed += 1000ull * ms; }
	static bool stage(void *c, const uint8_t *, uint32_t len)
	{
		static_cast<Dev *>(c)->stagedLen.push_back(len);
		return true;
	}
	RegIo io() { return RegIo{this, r, w, ud, md}; }
};

static void testSmu()
{
	const smu13::Mailbox mb{Dev::kMsg, Dev::kArg, Dev::kResp};
	{
		Dev d;
		d.reg[Dev::kResp] = 1;
		RegIo io = d.io();
		smu13::MsgResult r;
		CHECK(smu13::sendMsg(io, mb, smu13::kMsgTestMessage, 0x12345678, 0, &r) == smu13::kOk && r.out == 0x12345679);
		CHECK(smu13::sendMsg(io, mb, smu13::kMsgGetSmuVersion, 0, 0, &r) == smu13::kOk && r.out == 0x004e8300);
		CHECK(smu13::sendMsg(io, mb, smu13::kMsgGetDriverIfVersion, 0, 0, &r) == smu13::kOk && r.out == 0x40);
		// write order per message: RESP <- 0, ARG <- param, MSG <- index
		CHECK(d.writes.size() == 9 && d.writes[0] == std::make_pair(Dev::kResp, 0u) &&
		      d.writes[1] == std::make_pair(Dev::kArg, 0x12345678u) && d.writes[2] == std::make_pair(Dev::kMsg, 1u));
		std::printf("smu13 sim: TestMessage/GetSmuVersion/GetDriverIfVersion ok, write order RESP,ARG,MSG\n");
	}
	{  // allowlist: a DPM-style message is refused without touching the device
		Dev d;
		d.reg[Dev::kResp] = 1;
		smu13::MsgResult r;
		CHECK(smu13::sendMsg(d.io(), mb, 0x5 /* e.g. EnableAllSmuFeatures region */, 0, 0, &r) == smu13::kErrNotAllowed);
		CHECK(d.writes.empty() && r.writes == 0);
		std::printf("  negative ok: message 0x5 refused (allowlist), 0 writes\n");
	}
	{  // pre-poll busy: RESP == 0 -> nothing written, bounded wait
		Dev d;
		d.reg[Dev::kResp] = 0;
		smu13::MsgResult r;
		CHECK(smu13::sendMsg(d.io(), mb, smu13::kMsgGetSmuVersion, 0, 5000, &r) == smu13::kErrPreBusy);
		CHECK(d.writes.empty() && d.usElapsed >= 5000 && d.usElapsed < 5000 + 2 * smu13::kPollStepUs);
		std::printf("  negative ok: pre-poll busy -> %s after %llu us, 0 writes\n", smu13::statusName(r.status),
		            (unsigned long long)d.usElapsed);
	}
	{  // pre-poll undefined code (Linux -EREMOTEIO)
		Dev d;
		d.reg[Dev::kResp] = 0x12;
		smu13::MsgResult r;
		CHECK(smu13::sendMsg(d.io(), mb, smu13::kMsgGetSmuVersion, 0, 5000, &r) == smu13::kErrPreUndefined && d.writes.empty());
		std::printf("  negative ok: pre-poll RESP 0x12 -> %s, 0 writes\n", smu13::statusName(r.status));
	}
	{  // no response -> timeout (bounded)
		Dev d;
		d.reg[Dev::kResp] = 1;
		d.smuRespond = false;
		smu13::MsgResult r;
		CHECK(smu13::sendMsg(d.io(), mb, smu13::kMsgGetSmuVersion, 0, 3000, &r) == smu13::kErrTimeout);
		CHECK(d.writes.size() == 3 && r.resp == 0);
		std::printf("  negative ok: no response -> %s\n", smu13::statusName(r.status));
	}
	{  // response code != OK
		Dev d;
		d.reg[Dev::kResp] = 1;
		d.smuResp = 0xFE;
		smu13::MsgResult r;
		CHECK(smu13::sendMsg(d.io(), mb, smu13::kMsgGetSmuVersion, 0, 3000, &r) == smu13::kErrResponse && r.resp == 0xFE);
		std::printf("  negative ok: RESP 0xFE -> %s (%s)\n", smu13::statusName(r.status), smu13::respName(r.resp));
	}
}

static void testPsp(const std::vector<uint8_t> &fw)
{
	psp::SosImage img;
	if (psp::parseSos(fw.data(), (uint32_t)fw.size(), &img) != psp::kOk) {
		CHECK(false);
		return;
	}
	const psp13::Regs regs{Dev::k33, Dev::k35, Dev::k36, Dev::k58, Dev::k81};
	const uint64_t mc = 0x8000200000ull;
	auto fresh = []() {
		Dev d;
		d.reg[Dev::k33] = 0x80000000u;
		d.reg[Dev::k35] = 0x80000000u;
		d.reg[Dev::k81] = 0;
		return d;
	};
	{
		Dev d = fresh();
		psp13::FwSink sink{&d, Dev::stage};
		psp13::LoadResult r;
		const int st = psp13::load(d.io(), regs, img, fw.data(), (uint32_t)fw.size(), sink, mc, 0, &r);
		CHECK(st == psp13::kOk && r.stepsDone == 4 && r.errorStep == -1 && !r.alreadyAlive);
		CHECK(r.sosAlive == 1 && r.sosFwVersion == 0x00310035u && r.c2p36Written == 0x80002u);
		CHECK((d.pspCmds == std::vector<uint32_t>{0x80000, 0x10000000, 0x10000, 0x20000}));
		CHECK((d.pspArg36 == std::vector<uint32_t>{0x80002, 0x80002, 0x80002, 0x80002}));
		CHECK((d.stagedLen == std::vector<uint32_t>{5888, 5888, 157584, 99200}));  // KDB, KDB (SPL cmd), SYS, SOS
		// only C2PMSG_36/35 are written, in that order per step
		bool onlyMailbox = d.writes.size() == 8;
		for (size_t i = 0; i < d.writes.size(); i++)
			onlyMailbox = onlyMailbox && d.writes[i].first == (i % 2 ? Dev::k35 : Dev::k36);
		CHECK(onlyMailbox);
		std::printf("psp13 sim: 4 steps ok, C2PMSG_36=0x%x, cmds 0x80000,0x10000000,0x10000,0x20000, staged "
		            "5888,5888,157584,99200, sos 0x%08x alive %u\n",
		            r.c2p36Written, r.sosFwVersion, r.sosAlive);
	}
	{  // already alive -> no writes (second boot without a PSP reset)
		Dev d = fresh();
		d.reg[Dev::k81] = 0x1;
		d.reg[Dev::k58] = 0x00310035;
		psp13::FwSink sink{&d, Dev::stage};
		psp13::LoadResult r;
		CHECK(psp13::load(d.io(), regs, img, fw.data(), (uint32_t)fw.size(), sink, mc, 0, &r) == psp13::kOk);
		CHECK(r.alreadyAlive && r.stepsDone == 0 && d.writes.empty() && r.sosFwVersion == 0x00310035u);
		std::printf("  ok: sOS already alive -> skipped, 0 writes\n");
	}
	{  // bootloader never ready -> error at step 0, no writes, bounded
		Dev d = fresh();
		d.reg[Dev::k35] = 0;
		psp13::FwSink sink{&d, Dev::stage};
		psp13::LoadResult r;
		CHECK(psp13::load(d.io(), regs, img, fw.data(), (uint32_t)fw.size(), sink, mc, 4000, &r) == psp13::kErrBlNotReady);
		CHECK(r.errorStep == 0 && d.writes.empty() && d.stagedLen.empty() && d.usElapsed < 4000 + 100);
		std::printf("  negative ok: bootloader not ready -> %s step %d, 0 writes\n", psp13::statusName(r.status), r.errorStep);
	}
	{  // IFWI not ready
		Dev d = fresh();
		d.reg[Dev::k33] = 0;
		psp13::FwSink sink{&d, Dev::stage};
		psp13::LoadResult r;
		CHECK(psp13::load(d.io(), regs, img, fw.data(), (uint32_t)fw.size(), sink, mc, 4000, &r) == psp13::kErrIfwiNotReady);
		CHECK(d.writes.empty());
		std::printf("  negative ok: IFWI not ready -> %s, 0 writes\n", psp13::statusName(r.status));
	}
	{  // error bits after SYS_DRV -> stop at step 2, SOS never sent
		Dev d = fresh();
		d.pspErrStep = 2;
		d.pspCmdErr = 0x5;
		psp13::FwSink sink{&d, Dev::stage};
		psp13::LoadResult r;
		CHECK(psp13::load(d.io(), regs, img, fw.data(), (uint32_t)fw.size(), sink, mc, 4000, &r) == psp13::kErrBlCmdTimeout);
		CHECK(r.errorStep == 2 && r.stepsDone == 2 && r.c2p35Last == 0x80000005u && d.pspCmds.size() == 3);
		std::printf("  negative ok: C2PMSG_35=0x%08x after SYS_DRV -> %s step %d, SOS not sent\n", r.c2p35Last,
		            psp13::statusName(r.status), r.errorStep);
	}
	{  // SOS never alive -> timeout
		Dev d = fresh();
		d.pspSosNeverAlive = true;
		psp13::FwSink sink{&d, Dev::stage};
		psp13::LoadResult r;
		CHECK(psp13::load(d.io(), regs, img, fw.data(), (uint32_t)fw.size(), sink, mc, 4000, &r) == psp13::kErrSosTimeout);
		CHECK(r.errorStep == 3 && r.sosAlive == 0);
		std::printf("  negative ok: sOS never alive -> %s step %d\n", psp13::statusName(r.status), r.errorStep);
	}
	{  // unaligned / zero MC address and stage failure
		Dev d = fresh();
		psp13::FwSink sink{&d, Dev::stage};
		psp13::LoadResult r;
		CHECK(psp13::load(d.io(), regs, img, fw.data(), (uint32_t)fw.size(), sink, mc + 0x1000, 0, &r) == psp13::kErrArgs);
		CHECK(psp13::load(d.io(), regs, img, fw.data(), (uint32_t)fw.size(), sink, 0, 0, &r) == psp13::kErrArgs);
		CHECK(psp13::load(d.io(), regs, img, fw.data(), (uint32_t)fw.size() - 1, sink, mc, 0, &r) == psp13::kErrArgs);
		psp13::FwSink badSink{&d, [](void *, const uint8_t *, uint32_t) { return false; }};
		CHECK(psp13::load(d.io(), regs, img, fw.data(), (uint32_t)fw.size(), badSink, mc, 0, &r) == psp13::kErrStage);
		CHECK(r.errorStep == 0 && d.writes.empty());
		std::printf("  negative ok: unaligned/zero MC address, short image, stage failure -> refused, 0 writes\n");
	}
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		std::fprintf(stderr, "usage: %s <psp_13_0_0_sos.bin>\n", argv[0]);
		return 2;
	}
	const std::vector<uint8_t> fw = readFile(argv[1]);
	if (fw.empty()) {
		std::fprintf(stderr, "cannot read %s\n", argv[1]);
		return 2;
	}
	testUcode(fw);
	testSmu();
	testPsp(fw);
	std::printf("test_psp: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
