// SPDX-License-Identifier: MIT
// Host unit tests for amd/psp_ucode, amd/smu_ucode, amd/smu13 and amd/psp13 (ASan/UBSan, no kernel headers).
//   test_psp <psp_13_0_0_sos.bin> <smu_13_0_0.bin>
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
#include "amd/smu_ucode.hpp"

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

	std::map<uint32_t, uint32_t> smn;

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
	static bool sm(void *c, uint32_t a, uint32_t *o)
	{
		Dev *d = static_cast<Dev *>(c);
		*o = d->smn.count(a) ? d->smn[a] : 0xFFFFFFFFu;
		return true;
	}
	RegIo io() { return RegIo{this, r, w, ud, md, sm}; }
};

static void testSmu()
{
	const smu13::Mailbox mb{Dev::kMsg, Dev::kArg, Dev::kResp};
	{
		Dev d;
		d.reg[Dev::kResp] = 1;
		RegIo io = d.io();
		smu13::MsgResult r;
		CHECK(smu13::sendMsg(io, mb, smu13::kMsgGetDriverIfVersion, 0, 0, &r) == smu13::kOk && r.out == 0x40);
		CHECK(smu13::sendMsg(io, mb, smu13::kMsgGetSmuVersion, 0, 0, &r) == smu13::kOk && r.out == 0x004e8300);
		// write order per message: RESP <- 0, ARG <- param, MSG <- index
		CHECK(d.writes.size() == 6 && d.writes[0] == std::make_pair(Dev::kResp, 0u) &&
		      d.writes[1] == std::make_pair(Dev::kArg, 0u) && d.writes[2] == std::make_pair(Dev::kMsg, 3u));
		std::printf("smu13 sim: GetDriverIfVersion/GetSmuVersion ok, write order RESP,ARG,MSG\n");
	}
	{  // TestMessage is no longer allowed at runtime (task 012)
		Dev d;
		d.reg[Dev::kResp] = 1;
		smu13::MsgResult r;
		CHECK(!smu13::isAllowed(smu13::kMsgTestMessage));
		CHECK(smu13::sendMsg(d.io(), mb, smu13::kMsgTestMessage, 0x12345678, 0, &r) == smu13::kErrNotAllowed);
		CHECK(d.writes.empty() && r.writes == 0);
		std::printf("  negative ok: TestMessage (0x1) refused, 0 writes\n");
	}
	{  // SMU_FW_INIT: first message after PMFW load skips the pre-poll (RESP still 0) -> Linux get_smc_version order
		Dev d;
		d.reg[Dev::kResp] = 0;
		smu13::VersionResult v;
		CHECK(smu13::queryVersions(d.io(), mb, true, 0, &v) == smu13::kOk);
		CHECK(v.driverIfVersion == 0x40 && v.smuVersion == 0x004e8300 && v.ifv.preResp == 0 && v.ver.preResp == 1);
		CHECK(d.writes.size() == 6 && d.writes[2] == std::make_pair(Dev::kMsg, 3u) && d.writes[5] == std::make_pair(Dev::kMsg, 2u));
		std::printf("smu13 sim: queryVersions(skip first pre-poll): if 0x%x ver 0x%08x (%u.%u.%u), order 0x3 then 0x2\n",
		            v.driverIfVersion, v.smuVersion, (v.smuVersion >> 16) & 0xff, (v.smuVersion >> 8) & 0xff, v.smuVersion & 0xff);
		Dev e;
		e.reg[Dev::kResp] = 0;
		CHECK(smu13::queryVersions(e.io(), mb, false, 2000, &v) == smu13::kErrPreBusy && e.writes.empty());
		std::printf("  negative ok: same without skip -> %s, 0 writes (boot #2 path uses the normal pre-poll)\n",
		            smu13::statusName(v.status));
		Dev f;
		f.reg[Dev::kResp] = 1;
		f.smuResp = 0xFF;
		CHECK(smu13::queryVersions(f.io(), mb, false, 2000, &v) == smu13::kErrResponse && f.writes.size() == 3);
		std::printf("  negative ok: GetDriverIfVersion CMD_FAIL -> GetSmuVersion not sent\n");
	}
	{  // check_fw_status via SMN
		Dev d;
		d.smn[0x03B10024u] = 0x1;
		smu13::FwStatus f = smu13::checkFwStatus(d.io(), 0x03B10024u, 5000);
		CHECK(f.ok && f.readable && f.flags == 1 && f.waitUs == 0);
		Dev e;
		e.smn[0x03B10024u] = 0x0;
		f = smu13::checkFwStatus(e.io(), 0x03B10024u, 5000);
		CHECK(!f.ok && f.readable && f.waitUs >= 5000 && e.writes.empty());
		RegIo noSmn = e.io();
		noSmn.rsmn = nullptr;
		f = smu13::checkFwStatus(noSmn, 0x03B10024u, 5000);
		CHECK(!f.ok && !f.readable);
		std::printf("smu13 sim: check_fw_status bit0 ok; negative ok: flags 0 -> not ready after %u us; no SMN path\n", 5000u);
	}
	{  // allowlist: a DPM-style message is refused without touching the device
		Dev d;
		d.reg[Dev::kResp] = 1;
		smu13::MsgResult r;
		CHECK(smu13::sendMsg(d.io(), mb, 0x5 /* e.g. EnableAllSmuFeatures region */, 0, 0, &r) == smu13::kErrNotAllowed);
		CHECK(smu13::sendMsg(d.io(), mb, 0x5, 0, 0, &r, true) == smu13::kErrNotAllowed);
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

// ---------------------------------------------------------------------------------------------------------------
// smu_ucode (smu_13_0_0.bin)
// ---------------------------------------------------------------------------------------------------------------
static void testSmcUcode(const std::vector<uint8_t> &fw)
{
	smuucode::SmcImage img;
	CHECK(smuucode::parseSmc(fw.data(), (uint32_t)fw.size(), &img) == smuucode::kOk);
	std::printf("smu_13_0_0.bin: %zu bytes, header v%u.%u (hdr %u B) ip %u.%u ucode_version 0x%08x (%u.%u.%u) ucode %u "
	            "(0x%x) bytes @%u, ucode_start_addr 0x%x, crc32 field 0x%08x, file crc32 0x%08x, payload crc32 0x%08x\n",
	            fw.size(), img.hdrMajor, img.hdrMinor, img.headerSizeBytes, img.ipMajor, img.ipMinor, img.ucodeVersion,
	            (img.ucodeVersion >> 16) & 0xff, (img.ucodeVersion >> 8) & 0xff, img.ucodeVersion & 0xff,
	            img.ucodeSizeBytes, img.ucodeSizeBytes, img.ucodeArrayOffset, img.ucodeStartAddr, img.crc32Field,
	            psp::crc32(fw.data(), fw.size()), psp::crc32(fw.data() + img.payloadOffset(), img.payloadSize()));
	std::printf("  v2.1 pptable_count %u entry_offset 0x%x\n", img.pptableCount, img.pptableEntryOffset);
	for (uint32_t i = 0; i < img.pptableCount; i++)
		std::printf("  pptable[%u] id 0x%x offset 0x%x size 0x%x\n", i, img.pptables[i].id, img.pptables[i].offsetBytes,
		            img.pptables[i].sizeBytes);
	CHECK(img.hdrMajor == 2 && img.hdrMinor == 1 && img.headerSizeBytes == 44);
	CHECK(img.ipMajor == 13 && img.ipMinor == 0);
	CHECK(img.ucodeVersion == 0x004e8300u);  // golden: SMC firmware version 0x004e8300 (78.131.0)
	CHECK(img.ucodeArrayOffset == 0x100 && img.ucodeSizeBytes == 0x3fe00);
	CHECK(img.pptableCount == 6 && img.pptableEntryOffset == 0x3ff00);

	struct Neg {
		const char *what;
		int expect;
		std::vector<uint8_t> data;
	};
	std::vector<Neg> negs;
	{ auto d = fw; d.resize(d.size() - 1); negs.push_back({"truncated by 1 byte", smuucode::kErrSizeMismatch, d}); }
	{ auto d = fw; d.resize(40); negs.push_back({"truncated to 40 bytes", smuucode::kErrTooSmall, d}); }
	{ auto d = fw; d[8] = 1; negs.push_back({"header major 1", smuucode::kErrHeaderVersion, d}); }
	{ auto d = fw; d[10] = 2; negs.push_back({"header minor 2", smuucode::kErrHeaderVersion, d}); }
	{ auto d = fw; d[12] = 11; negs.push_back({"ip major 11", smuucode::kErrIpVersion, d}); }
	{ auto d = fw; put32(d, 4, 0x10); negs.push_back({"header_size 16", smuucode::kErrHeaderLayout, d}); }
	{ auto d = fw; put32(d, 24, 0x20); negs.push_back({"ucode overlaps header", smuucode::kErrHeaderLayout, d}); }
	{ auto d = fw; put32(d, 20, (uint32_t)d.size()); negs.push_back({"ucode past end of file", smuucode::kErrHeaderLayout, d}); }
	{ auto d = fw; put32(d, 20, 0); negs.push_back({"ucode size 0", smuucode::kErrUcodeSize, d}); }
	{ auto d = fw; put32(d, 20, 0x3fdfe); negs.push_back({"ucode size unaligned", smuucode::kErrUcodeSize, d}); }
	{ auto d = fw; put32(d, 36, 33); negs.push_back({"pptable_count 33", smuucode::kErrPptable, d}); }
	{ auto d = fw; put32(d, 40, (uint32_t)d.size() - 8); negs.push_back({"pptable entries past end", smuucode::kErrPptable, d}); }
	{ auto d = fw; put32(d, 0x3ff00 + 8, 0x100000); negs.push_back({"pptable[0] size past end", smuucode::kErrPptable, d}); }
	{ auto d = fw; put32(d, 0x3ff00 + 4, 0x200); negs.push_back({"pptable[0] inside ucode", smuucode::kErrPptable, d}); }
	for (const Neg &ng : negs) {
		smuucode::SmcImage bad;
		const int st = smuucode::parseSmc(ng.data.data(), (uint32_t)ng.data.size(), &bad);
		CHECK(st == ng.expect);
		std::printf("  negative ok: %-28s -> %s\n", ng.what, smuucode::statusName(st));
	}
	{  // > 4 MiB ucode (synthetic header, the size check happens before any read of the payload)
		std::vector<uint8_t> d(0x500000 + 0x100, 0);
		put32(d, 0, (uint32_t)d.size());
		put32(d, 4, 44);
		d[8] = 2; d[10] = 1; d[12] = 13;
		put32(d, 20, 0x500000);
		put32(d, 24, 0x100);
		smuucode::SmcImage bad;
		CHECK(smuucode::parseSmc(d.data(), (uint32_t)d.size(), &bad) == smuucode::kErrUcodeSize);
		std::printf("  negative ok: %-28s -> %s\n", "ucode 5 MiB (> window)", smuucode::statusName(bad.status));
	}
	{
		auto d = fw;
		d[0x1000] ^= 0x80;  // payload bit flip: parses, CRC differs (the kext compares with the bin2c CRC)
		smuucode::SmcImage x;
		CHECK(smuucode::parseSmc(d.data(), (uint32_t)d.size(), &x) == smuucode::kOk);
		CHECK(psp::crc32(d.data(), d.size()) != psp::crc32(fw.data(), fw.size()));
		std::printf("  negative ok: %-28s -> crc32 differs\n", "payload bit flip");
	}
	CHECK(smuucode::parseSmc(nullptr, 100, &img) == smuucode::kErrNull);
	CHECK(smuucode::parseSmc(fw.data(), (uint32_t)fw.size(), nullptr) == smuucode::kErrNull);
}

// ---------------------------------------------------------------------------------------------------------------
// PSP KM ring simulator
// ---------------------------------------------------------------------------------------------------------------
struct PspKm {
	static constexpr uint32_t k64 = 0x16080, k67 = 0x16083, k69 = 0x16085, k70 = 0x16086, k71 = 0x16087, k81 = 0x16091;
	static constexpr uint64_t kFb = 0x8000000000ull;
	std::map<uint32_t, uint32_t> reg;
	std::vector<std::pair<uint32_t, uint32_t>> writes;
	std::vector<uint8_t> vram = std::vector<uint8_t>(8u << 20, 0xCC);  // [0, 8 MiB); garbage until written
	uint64_t us = 0;
	uint32_t hdpFlushes = 0, memWrites = 0;
	// behaviour
	uint32_t ringCreateStatus = 0;  // low 16 bits reported in C2PMSG_64 after create
	bool fenceStall = false;        // never write the fence
	uint32_t failCmdId = 0, failStatus = 0;
	uint32_t tmrSizeResp = 0x1300000;
	// observations
	uint64_t ringMc = 0;
	uint32_t ringSizeSeen = 0;
	bool ringLive = false;
	std::vector<uint32_t> cmdIds;
	std::vector<std::vector<uint32_t>> cmds;
	std::vector<uint32_t> frames;
	std::vector<std::vector<uint8_t>> tocStaged;

	uint32_t rd32(uint64_t off) const { uint32_t v; std::memcpy(&v, &vram[off], 4); return v; }
	void wr32(uint64_t off, uint32_t v) { std::memcpy(&vram[off], &v, 4); }
	uint32_t rd(uint32_t dw) { return reg.count(dw) ? reg[dw] : 0; }
	void wr(uint32_t dw, uint32_t v)
	{
		writes.push_back({dw, v});
		const uint32_t old = rd(dw);
		reg[dw] = v;
		if (dw == k64) {
			if (v == (2u << 16)) {
				ringMc = ((uint64_t)rd(k70) << 32) | rd(k69);
				ringSizeSeen = rd(k71);
				ringLive = ringCreateStatus == 0;
				reg[k64] = 0x80000000u | ringCreateStatus;
			} else if (v == 0x30000) {
				ringLive = false;
				reg[k64] = 0x80000000u;
			}
		}
		if (dw == k67 && ringLive) {
			const uint64_t ringOff = ringMc - kFb;
			const uint32_t frame = (old % 1024 == 0) ? 0 : old / 16;
			frames.push_back(frame);
			const uint64_t f = ringOff + frame * 64ull;
			const uint64_t cmdOff = (((uint64_t)rd32(f + 4) << 32) | rd32(f)) - kFb;
			const uint64_t fenceOff = (((uint64_t)rd32(f + 16) << 32) | rd32(f + 12)) - kFb;
			const uint32_t fv = rd32(f + 20);
			std::vector<uint32_t> c(256);
			std::memcpy(c.data(), &vram[cmdOff], 1024);
			cmds.push_back(c);
			cmdIds.push_back(c[2]);
			uint32_t st = (c[2] == failCmdId) ? failStatus : 0;
			wr32(cmdOff + 864, st);
			if (c[2] == psp13::kGfxCmdLoadToc) wr32(cmdOff + 864 + 16, tmrSizeResp);
			if (!fenceStall) wr32(fenceOff, fv);
		}
	}
	static uint32_t r(void *c, uint32_t dw) { return static_cast<PspKm *>(c)->rd(dw); }
	static void w(void *c, uint32_t dw, uint32_t v) { static_cast<PspKm *>(c)->wr(dw, v); }
	static void ud(void *c, uint32_t x) { static_cast<PspKm *>(c)->us += x; }
	static void md(void *c, uint32_t x) { static_cast<PspKm *>(c)->us += 1000ull * x; }
	static bool mw(void *c, uint64_t off, const void *src, uint32_t len)
	{
		PspKm *d = static_cast<PspKm *>(c);
		if (off + len > d->vram.size()) return false;
		std::memcpy(&d->vram[off], src, len);
		d->memWrites++;
		d->hdpFlushes++;
		return true;
	}
	static bool mr(void *c, uint64_t off, void *dst, uint32_t len)
	{
		PspKm *d = static_cast<PspKm *>(c);
		if ((off & 3) || (len & 3) || off + len > d->vram.size()) return false;
		std::memcpy(dst, &d->vram[off], len);
		return true;
	}
	static bool tocStage(void *c, const uint8_t *data, uint32_t len)
	{
		static_cast<PspKm *>(c)->tocStaged.emplace_back(data, data + len);
		return true;
	}
	psp13::KmRing ring()
	{
		reg[k64] = 0x80000000u;  // TOS ready after SOS load
		reg[k81] = 0x5BFBAFECu;
		psp13::KmRing k{};
		k.io = RegIo{this, r, w, ud, md};
		k.mem = psp13::VramIo{this, mw, mr};
		k.regs = psp13::RingRegs{k64, k67, k69, k70, k71, k81};
		k.lay = psp13::KmLayout{kFb, 0, 0x300000, 0x301000, 0x302000, 0x400000, 0x400000, 0x1000000, 0x3000000};
		return k;
	}
};

static void testKm(const std::vector<uint8_t> &sosFw, const std::vector<uint8_t> &smcFw)
{
	psp::SosImage sos;
	smuucode::SmcImage smc;
	if (psp::parseSos(sosFw.data(), (uint32_t)sosFw.size(), &sos) != psp::kOk ||
	    smuucode::parseSmc(smcFw.data(), (uint32_t)smcFw.size(), &smc) != smuucode::kOk) {
		CHECK(false);
		return;
	}
	const psp::Component *toc = sos.find(psp::kTypeToc);
	CHECK(toc && toc->sizeBytes == 2304);
	const uint8_t *tocP = sosFw.data() + toc->fileOffset;
	const uint8_t *smcP = smcFw.data() + smc.payloadOffset();
	const uint32_t smcN = smc.payloadSize();
	const uint64_t fwPri = PspKm::kFb + 0x200000;

	// struct layout sanity (psp_gfx_if.h): cmd_resp 1024 B, resp @864, rb_frame 64 B, ring of 64 frames
	CHECK(psp13::kCmdDwResp * 4 == 864 && psp13::kCmdDwCmd * 4 == 28 && psp13::kCmdDwCmdId * 4 == 8);
	CHECK(psp13::kRingSize / psp13::kFrameSize == 64);
	{
		uint32_t c[psp13::kCmdDw];
		psp13::prepSetupTmr(c, 0x8001000000ull, 0x1300000, 0x1000000);
		CHECK(c[2] == 5 && c[7] == 0x01000000 && c[8] == 0x80 && c[9] == 0x1300000 && c[10] == 2 && c[11] == 0x1000000 && c[12] == 0);
		psp13::prepLoadIpFw(c, 0x8000400000ull, 0x3fe00, 18);
		CHECK(c[2] == 6 && c[7] == 0x00400000 && c[8] == 0x80 && c[9] == 0x3fe00 && c[10] == 18 && c[11] == 0);
		psp13::prepLoadToc(c, 0x8000200000ull, 2304);
		CHECK(c[2] == 0x20 && c[7] == 0x00200000 && c[8] == 0x80 && c[9] == 2304 && c[10] == 0);
	}

	{  // happy path, upstream order
		PspKm d;
		psp13::KmRing k = d.ring();
		psp13::FwSink sink{&d, PspKm::tocStage};
		psp13::KmResult r;
		const int st = psp13::runKm(k, tocP, toc->sizeBytes, sink, fwPri, smcP, smcN, psp13::kOrderUpstream, &r);
		CHECK(st == psp13::kKmOk && r.ringOk && r.tocOk && r.smcOk && r.tmrOk && r.failedStage == psp13::kStageNone);
		CHECK((d.cmdIds == std::vector<uint32_t>{0x20, 0x06, 0x05}));
		CHECK(d.ringMc == 0x8000300000ull && d.ringSizeSeen == 0x1000);
		CHECK((d.frames == std::vector<uint32_t>{0, 1, 2}) && d.rd(PspKm::k67) == 48);
		CHECK(r.toc.fenceSeen == 1 && r.smc.fenceSeen == 2 && r.tmr.fenceSeen == 3);
		CHECK(r.tmrSize == 0x1300000 && r.tmrMc == 0x8001000000ull && r.tmrPa == 0x1000000);
		CHECK(d.cmds[1][9] == 0x3fe00 && d.cmds[1][10] == 18 && d.cmds[1][7] == 0x400000 && d.cmds[1][8] == 0x80);
		CHECK(d.cmds[2][9] == 0x1300000 && d.cmds[2][10] == 2 && d.cmds[2][7] == 0x1000000);
		CHECK(d.tocStaged.size() == 1 && d.tocStaged[0].size() == 2304 && std::memcmp(d.tocStaged[0].data(), tocP, 2304) == 0);
		CHECK(std::memcmp(&d.vram[0x400000], smcP, smcN) == 0);
		// ring create register order: 69, 70, 71, 64; then one C2PMSG_67 write per command
		CHECK(d.writes.size() == 7 && d.writes[0].first == PspKm::k69 && d.writes[0].second == 0x00300000 &&
		      d.writes[1] == std::make_pair(PspKm::k70, 0x80u) && d.writes[2] == std::make_pair(PspKm::k71, 0x1000u) &&
		      d.writes[3] == std::make_pair(PspKm::k64, 0x20000u) && d.writes[4] == std::make_pair(PspKm::k67, 16u) &&
		      d.writes[5] == std::make_pair(PspKm::k67, 32u) && d.writes[6] == std::make_pair(PspKm::k67, 48u));
		std::printf("psp13 KM sim (upstream order): ring MC 0x%llx size 0x%x; cmds LOAD_TOC, LOAD_IP_FW(SMU 18, 0x%x B @0x%llx), "
		            "SETUP_TMR(0x%x @0x%llx pa 0x%llx); wptr 0->48 dw; %u reg writes\n",
		            (unsigned long long)d.ringMc, d.ringSizeSeen, smcN, (unsigned long long)r.smcMc, r.tmrSize,
		            (unsigned long long)r.tmrMc, (unsigned long long)r.tmrPa, r.writes);
		// ring stop (psp_v13_0_ring_destroy)
		psp13::RingOpResult so;
		CHECK(psp13::ringStop(k, &so) == psp13::kKmOk && d.writes.back() == std::make_pair(PspKm::k64, 0x30000u) && !k.created);
		std::printf("  ok: ring stop -> C2PMSG_64 <- 0x30000, response 0x%08x\n", so.c2p64After);
	}
	{  // task-text order (host only)
		PspKm d;
		psp13::KmRing k = d.ring();
		psp13::FwSink sink{&d, PspKm::tocStage};
		psp13::KmResult r;
		CHECK(psp13::runKm(k, tocP, toc->sizeBytes, sink, fwPri, smcP, smcN, psp13::kOrderTaskText, &r) == psp13::kKmOk);
		CHECK((d.cmdIds == std::vector<uint32_t>{0x20, 0x05, 0x06}));
		std::printf("  ok: task-text order -> LOAD_TOC, SETUP_TMR, LOAD_IP_FW (not used by the kext)\n");
	}
	{  // wptr wraps: C2PMSG_67 = 1024 - 16 -> frame 63, next 0
		PspKm d;
		psp13::KmRing k = d.ring();
		psp13::RingOpResult ro;
		CHECK(psp13::ringCreate(k, &ro) == psp13::kKmOk);
		d.reg[PspKm::k67] = 1008;
		uint32_t c[psp13::kCmdDw];
		psp13::prepLoadToc(c, fwPri, 2304);
		psp13::CmdRecord rec;
		CHECK(psp13::submitCmd(k, c, 0, &rec) == psp13::kKmOk && rec.frame == 63 && rec.wptrAfter == 0);
		CHECK(psp13::submitCmd(k, c, 0, &rec) == psp13::kKmOk && rec.frame == 0 && rec.wptrAfter == 16 && rec.fenceSeen == 2);
		std::printf("  ok: wptr 1008 -> frame 63 -> wraps to 0\n");
	}
	struct KmNeg {
		const char *what;
		int status, stage;
		std::vector<uint32_t> cmds;
	};
	auto runNeg = [&](PspKm &d, psp13::KmRing &k, const KmNeg &n, uint32_t smcLen = 0) {
		psp13::FwSink sink{&d, PspKm::tocStage};
		psp13::KmResult r;
		const int st = psp13::runKm(k, tocP, toc->sizeBytes, sink, fwPri, smcP, smcLen ? smcLen : smcN, psp13::kOrderUpstream, &r);
		CHECK(st == n.status && r.failedStage == n.stage && d.cmdIds == n.cmds);
		std::printf("  negative ok: %-34s -> %s at %s, cmds sent %zu, %llu us\n", n.what, psp13::kmStatusName(st),
		            psp13::stageName(r.failedStage), d.cmdIds.size(), (unsigned long long)d.us);
		return r;
	};
	{
		PspKm d;
		psp13::KmRing k = d.ring();
		d.ringCreateStatus = 0x5;
		runNeg(d, k, {"ring create fails (C2PMSG_64 0x80000005)", psp13::kKmErrRingResp, psp13::kStageRing, {}});
		CHECK(!k.created);
	}
	{
		PspKm d;
		psp13::KmRing k = d.ring();
		d.reg[PspKm::k64] = 0;
		runNeg(d, k, {"TOS not ready (C2PMSG_64 0)", psp13::kKmErrNotReady, psp13::kStageRing, {}});
		CHECK(d.writes.empty() && d.us < psp13::kRingWaitUs + 100);
	}
	{
		PspKm d;
		psp13::KmRing k = d.ring();
		d.reg[PspKm::k81] = 0;
		runNeg(d, k, {"sOS not alive", psp13::kKmErrSosNotAlive, psp13::kStageRing, {}});
		CHECK(d.writes.empty() && d.memWrites == 0);
	}
	{
		PspKm d;
		psp13::KmRing k = d.ring();
		d.fenceStall = true;
		runNeg(d, k, {"fence timeout on LOAD_TOC", psp13::kKmErrFenceTimeout, psp13::kStageToc, {0x20}});
		CHECK(d.us >= psp13::kCmdTimeoutUs && d.us < psp13::kCmdTimeoutUs + 100000);
	}
	{
		PspKm d;
		psp13::KmRing k = d.ring();
		d.failCmdId = 0x06;
		d.failStatus = 0xFFFF000A;
		psp13::KmResult r = runNeg(d, k, {"LOAD_IP_FW resp.status 0xFFFF000A", psp13::kKmErrRespStatus, psp13::kStageSmc, {0x20, 0x06}});
		CHECK(r.smc.respStatus == 0xFFFF000Au && !r.tmrOk);
	}
	{
		PspKm d;
		psp13::KmRing k = d.ring();
		d.failCmdId = 0x05;
		d.failStatus = 0x1;
		runNeg(d, k, {"SETUP_TMR resp.status 0x1", psp13::kKmErrRespStatus, psp13::kStageTmr, {0x20, 0x06, 0x05}});
	}
	for (uint32_t bad : {0u, 0x1300800u, 0x3001000u}) {
		PspKm d;
		psp13::KmRing k = d.ring();
		d.tmrSizeResp = bad;
		char what[64];
		std::snprintf(what, sizeof what, "bad TMR size 0x%x", bad);
		runNeg(d, k, {what, psp13::kKmErrTmrSize, psp13::kStageToc, {0x20}});
	}
	{
		PspKm d;
		psp13::KmRing k = d.ring();
		psp13::RingOpResult ro;
		CHECK(psp13::ringCreate(k, &ro) == psp13::kKmOk);
		d.reg[PspKm::k67] = 0x2010;  // 8208 dw: not a ring multiple -> frame 513 (outside the 64-frame ring)
		uint32_t c[psp13::kCmdDw];
		psp13::prepLoadToc(c, fwPri, 2304);
		psp13::CmdRecord rec;
		const size_t w0 = d.writes.size();
		CHECK(psp13::submitCmd(k, c, 0, &rec) == psp13::kKmErrWptr && !rec.sent && d.writes.size() == w0);
		std::printf("  negative ok: %-34s -> %s, C2PMSG_67 not written\n", "C2PMSG_67 = 0x2010", psp13::kmStatusName(rec.status));
	}
	{
		PspKm d;
		psp13::KmRing k = d.ring();
		k.lay.tmrOff = 0x1080000;  // not 1 MiB aligned
		runNeg(d, k, {"TMR offset not 1 MiB aligned", psp13::kKmErrArgs, psp13::kStageNone, {}});
		PspKm e;
		psp13::KmRing k2 = e.ring();
		k2.lay.cmdOff = k2.lay.ringOff;  // overlap
		runNeg(e, k2, {"ring/cmd overlap", psp13::kKmErrArgs, psp13::kStageNone, {}});
		PspKm f;
		psp13::KmRing k3 = f.ring();
		runNeg(f, k3, {"SMC payload larger than window", psp13::kKmErrPayload, psp13::kStageNone, {}}, 0x400004);
		CHECK(d.writes.empty() && e.writes.empty() && f.writes.empty());
	}
	{  // submit before create
		PspKm d;
		psp13::KmRing k = d.ring();
		uint32_t c[psp13::kCmdDw];
		psp13::prepLoadToc(c, fwPri, 2304);
		psp13::CmdRecord rec;
		CHECK(psp13::submitCmd(k, c, 0, &rec) == psp13::kKmErrArgs && d.writes.empty());
		std::printf("  negative ok: %-34s -> %s\n", "submit without ring", psp13::kmStatusName(rec.status));
	}
}

int main(int argc, char **argv)
{
	if (argc != 3) {
		std::fprintf(stderr, "usage: %s <psp_13_0_0_sos.bin> <smu_13_0_0.bin>\n", argv[0]);
		return 2;
	}
	const std::vector<uint8_t> fw = readFile(argv[1]);
	const std::vector<uint8_t> smc = readFile(argv[2]);
	if (fw.empty() || smc.empty()) {
		std::fprintf(stderr, "cannot read %s / %s\n", argv[1], argv[2]);
		return 2;
	}
	testUcode(fw);
	testSmcUcode(smc);
	testSmu();
	testPsp(fw);
	testKm(fw, smc);
	std::printf("test_psp: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
