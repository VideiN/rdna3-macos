// SPDX-License-Identifier: MIT
// test_recover: task 029 (W4) — amd/gfx11_recover (per-VMID SQ_CMD soft recovery) against a GC register simulator,
// plus the offset cross-check against Linux gc_11_0_0_offset.h (argv[1]; skipped with a NOTE when absent).
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "amd/gfx11_recover.hpp"
#include "amd/gpuvm.hpp"

static int g_pass, g_fail;
#define CHECK(c)                                                                     \
	do {                                                                             \
		if (c) g_pass++;                                                             \
		else { g_fail++; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
	} while (0)

namespace R = rdna3::recover;

namespace {
struct Sim {
	uint32_t cntl = 0x3FFFFFFCu;   // what our hub enable leaves (RDNA3UserVmInit, tasks 018..028)
	uint32_t status = 0;
	uint32_t addrLo = 0, addrHi = 0;
	unsigned moveAfter = 0;        // the fence moves after this many SQ_CMD kills (0 = never)
	unsigned kills = 0, cntlWrites = 0, stray = 0, delays = 0, polls = 0;
	std::vector<uint32_t> sqCmd;   // every value written to SQ_CMD
	std::vector<uint32_t> cntlLog; // every value written to CNTL
	bool clearSeen = false;
};
uint32_t rd(void *c, uint32_t dw)
{
	Sim *s = static_cast<Sim *>(c);
	if (dw == R::kCntlDw) return s->cntl;
	if (dw == R::kStatusDw) return s->status;
	if (dw == R::kAddrLoDw) return s->addrLo;
	if (dw == R::kAddrHiDw) return s->addrHi;
	if (dw == R::kSqCmdDw) return 0xbebebeefu;   // write-only
	s->stray++;
	return 0;
}
void wr(void *c, uint32_t dw, uint32_t v)
{
	Sim *s = static_cast<Sim *>(c);
	if (dw == R::kSqCmdDw) {
		s->kills++;
		s->sqCmd.push_back(v);
	} else if (dw == R::kCntlDw) {
		s->cntlWrites++;
		s->cntlLog.push_back(v);
		if (v & R::kCntlClear) {   // the hardware clears STATUS / ADDR while the bit is set
			s->clearSeen = true;
			s->status = 0;
			s->addrLo = s->addrHi = 0;
		}
		s->cntl = v;
	} else {
		s->stray++;
	}
}
void ud(void *c, uint32_t) { static_cast<Sim *>(c)->delays++; }
void md(void *c, uint32_t) { static_cast<Sim *>(c)->delays++; }
bool moved(void *c)
{
	Sim *s = static_cast<Sim *>(c);
	s->polls++;
	return s->moveAfter && s->kills >= s->moveAfter;
}
R::Env env(Sim &s, uint32_t active, uint32_t jobVmid = 0)
{
	R::Env e{};
	e.io.ctx = &s;
	e.io.rreg = rd;
	e.io.wreg = wr;
	e.io.udelay = ud;
	e.io.mdelay = md;
	e.r = R::kRegs;
	e.activeMask = active;
	e.jobVmid = jobVmid;
	e.ctx = &s;
	e.fenceMoved = moved;
	return e;
}
// a TCP (CID 8) write mapping fault in `vmid`
uint32_t tcpWriteFault(uint32_t vmid) { return (1u << 8) | (0x08u << 9) | (1u << 18) | (vmid << 20); }
}  // namespace

static void testConstants()
{
	CHECK(R::killValue(0) == 0);
	for (uint32_t v = 1; v <= 7; v++) {
		CHECK(R::killValue(v) == (0x93u | (v << 28)));
		CHECK((R::killValue(v) & 0x80u) == 0x80u);           // CHECK_VMID always set
		CHECK((R::killValue(v) & 0x7u) == 3u);               // CMD KILL
		CHECK(((R::killValue(v) >> 4) & 7u) == 1u);          // MODE BROADCAST
		CHECK((R::killValue(v) >> 28) == v);
	}
	for (uint32_t v = 8; v < 64; v++)
		CHECK(R::killValue(v) == 0);
	CHECK(R::killValue(0xFFFFFFFFu) == 0);
	// the same user VMID range as the VM code (answer 018 item 1)
	CHECK(R::kFirstUserVmid == rdna3::gpuvm::kFirstVmid && R::kLastUserVmid == rdna3::gpuvm::kFirstVmid + rdna3::gpuvm::kNumVmids - 1);
	CHECK(R::kGcBase0 == rdna3::gpuvm::kGoldenGcBase0);
	CHECK(R::kSqCmdDw == 0x237Bu && R::kCntlDw == 0x2824u && R::kStatusDw == 0x2828u);
	CHECK(R::kKillTries == 10 && R::kKillStepUs == 1000);
	// decodeFault: every field
	const R::Fault f = R::decodeFault(tcpWriteFault(3) | 1u | (5u << 1) | (0xAu << 4));
	CHECK(f.more && f.walker == 5 && f.perm == 0xA && f.mapping && f.cid == 8 && f.rw && f.vmid == 3);
	const R::Fault z = R::decodeFault(0);
	CHECK(!z.more && !z.walker && !z.perm && !z.mapping && !z.cid && !z.rw && !z.vmid && !R::latched(z));
	CHECK(R::decodeFault(0x1FFu << 9).cid == 0x1FF && R::decodeFault(0xFu << 20).vmid == 15);
	CHECK(R::latched(R::decodeFault(1u << 4)) && R::latched(R::decodeFault(1u << 8)) && !R::latched(R::decodeFault(1u)));
	CHECK(R::faultAddr(0xDEAD0, 0) == 0xDEAD0000ull && R::faultAddr(0x00000000u, 0xDu) == 0xD00000000000ull);
	CHECK(R::faultAddr(0xEAD00000u, 0xDu) == 0xDEAD00000000ull);
	CHECK(std::strcmp(R::resultName(R::kRecovered), "recovered") == 0 && R::resultName(99)[0] == '?');
}

static void testRecover()
{
	// recovered on the first kill
	{
		Sim s;
		s.status = tcpWriteFault(2);
		s.moveAfter = 1;
		R::Report r{};
		CHECK(R::softRecover(env(s, 1u << 2), &r) == R::kRecovered);
		CHECK(r.tries == 1 && s.kills == 1 && s.sqCmd[0] == 0x20000093u && r.kill == 0x20000093u);
		CHECK(r.fault.vmid == 2 && r.fault.cid == 8 && r.fault.rw && r.fault.mapping);
		CHECK(s.cntlWrites == 2 && s.cntlLog[0] == 0x3FFFFFFDu && s.cntlLog[1] == 0x3FFFFFFCu && s.clearSeen);
		CHECK(r.cntlBefore == 0x3FFFFFFCu && r.cntlPulse == 0x3FFFFFFDu && r.cntlAfter == 0x3FFFFFFCu);
		CHECK(r.statusAfter == 0 && r.writes == 3 && s.stray == 0);
	}
	// recovered on the third kill: exactly three writes, a 1 ms step after each
	{
		Sim s;
		s.status = tcpWriteFault(7);
		s.moveAfter = 3;
		R::Report r{};
		CHECK(R::softRecover(env(s, 0xFEu), &r) == R::kRecovered);
		CHECK(r.tries == 3 && s.kills == 3 && s.polls == 3 && s.delays == 3);
		for (uint32_t v : s.sqCmd) CHECK(v == 0x70000093u);
		CHECK(r.writes == 5);
	}
	// never moves: ten kills, then the clear pulse all the same
	{
		Sim s;
		s.status = tcpWriteFault(1);
		R::Report r{};
		CHECK(R::softRecover(env(s, 1u << 1), &r) == R::kFailed);
		CHECK(r.tries == 10 && s.kills == 10 && s.cntlWrites == 2 && r.writes == 12);
		CHECK(s.sqCmd.size() == 10 && s.sqCmd.back() == 0x10000093u);
	}
	// a permission fault (no mapping error) qualifies too
	{
		Sim s;
		s.status = (0x2u << 4) | (0x08u << 9) | (4u << 20);
		s.moveAfter = 1;
		CHECK(R::softRecover(env(s, 1u << 4), nullptr) == R::kRecovered && s.kills == 1);
	}
	// the clear pulse keeps every other CNTL bit: other values of CNTL (upper interrupt bits, bit 1) survive
	for (uint32_t base : {0x00001FFEu, 0x3FFFFFFCu, 0x3FFFFFFEu, 0x00001FFCu, 0x3FFFFFFDu}) {
		Sim s;
		s.cntl = base;
		s.status = tcpWriteFault(5);
		s.moveAfter = 2;
		R::Report r{};
		CHECK(R::softRecover(env(s, 1u << 5), &r) == R::kRecovered);
		CHECK(s.cntlLog.size() == 2 && s.cntlLog[0] == (base | 1u) && s.cntlLog[1] == (base & ~1u));
		CHECK(r.cntlAfter == (base & ~1u) && (r.cntlAfter & 0xFFFFFFFEu) == (base & 0xFFFFFFFEu));
	}
}

static void testRefusals()
{
	auto nothingWritten = [](const Sim &s) { return s.kills == 0 && s.cntlWrites == 0 && s.stray == 0; };
	// fault default page off: mesboot's 0x2, an ENABLE_DEFAULT bit missing, CRASH_ON_* set
	for (uint32_t cntl : {0x00000002u, 0x00000000u, 0x3FFFFFF8u, 0x3FFFEFFCu, 0x7FFFFFFCu, 0xBFFFFFFCu, 0xFFFFFFFCu}) {
		Sim s;
		s.cntl = cntl;
		s.status = tcpWriteFault(2);
		s.moveAfter = 1;
		R::Report r{};
		CHECK(R::softRecover(env(s, 0xFEu), &r) == R::kRefusedNoDefault && nothingWritten(s) && r.tries == 0);
	}
	// nothing latched (MORE_FAULTS / CID / VMID alone do not count)
	for (uint32_t st : {0u, 1u, 0x08u << 9, 2u << 20, 1u | (0x08u << 9) | (1u << 18) | (2u << 20)}) {
		Sim s;
		s.status = st;
		s.moveAfter = 1;
		CHECK(R::softRecover(env(s, 0xFEu), nullptr) == R::kRefusedNoFault && nothingWritten(s));
	}
	// VMID 0 (kernel) and 8..15 (MES): never a kill, whatever activeMask claims
	for (uint32_t v : {0u, 8u, 9u, 12u, 15u}) {
		Sim s;
		s.status = tcpWriteFault(v);
		s.moveAfter = 1;
		R::Report r{};
		CHECK(R::softRecover(env(s, 0xFFFFFFFFu), &r) == R::kRefusedVmid && nothingWritten(s) && r.fault.vmid == v);
	}
	// a user VMID no live context holds
	{
		Sim s;
		s.status = tcpWriteFault(3);
		s.moveAfter = 1;
		CHECK(R::softRecover(env(s, 0xFEu & ~(1u << 3)), nullptr) == R::kRefusedInactive && nothingWritten(s));
		CHECK(R::softRecover(env(s, 0), nullptr) == R::kRefusedInactive && nothingWritten(s));
	}
	// an incomplete Env
	{
		Sim s;
		s.status = tcpWriteFault(3);
		R::Env e = env(s, 0xFEu);
		e.fenceMoved = nullptr;
		CHECK(R::softRecover(e, nullptr) == R::kRefusedArgs && nothingWritten(s));
		e = env(s, 0xFEu);
		e.r.sqCmd = 0;
		CHECK(R::softRecover(e, nullptr) == R::kRefusedArgs && nothingWritten(s));
		e = env(s, 0xFEu);
		e.io.wreg = nullptr;
		CHECK(R::softRecover(e, nullptr) == R::kRefusedArgs && nothingWritten(s));
	}
	// exhaustive: every STATUS VMID x every activeMask bit pattern over 0..15: a kill only for 1..7 and active, and
	// then only ever that VMID's value with CHECK_VMID
	unsigned killsTotal = 0;
	for (uint32_t v = 0; v < 16; v++)
		for (uint32_t m = 0; m < 0x10000u; m += 0x111u) {
			Sim s;
			s.status = tcpWriteFault(v);
			s.moveAfter = 1;
			const int rc = R::softRecover(env(s, m), nullptr);
			const bool should = v >= 1 && v <= 7 && (m & (1u << v));
			CHECK((rc == R::kRecovered) == should);
			if (should) {
				CHECK(s.kills == 1 && s.sqCmd[0] == (0x93u | (v << 28)));
				killsTotal++;
			} else {
				CHECK(s.kills == 0 && s.cntlWrites == 0);
			}
		}
	CHECK(killsTotal > 0);
}

// answer 029-2: Linux job->vmid semantics: the stalled queue's oldest unretired submission names the VMID
static void testJobVmid()
{
	auto nothingWritten = [](const Sim &s) { return s.kills == 0 && s.cntlWrites == 0 && s.stray == 0; };
	// no fault latched (the s2 case: STATUS 0, wave stuck): SQ_CMD kills only, no CNTL write
	{
		Sim s;
		s.moveAfter = 2;
		R::Report r{};
		CHECK(R::softRecover(env(s, 1u << 4, 4), &r) == R::kRecovered);
		CHECK(r.trigger == R::kTrigStall && r.vmid == 4 && !r.mismatch && r.tries == 2 && r.writes == 2);
		CHECK(s.kills == 2 && s.sqCmd[0] == 0x40000093u && s.sqCmd[1] == 0x40000093u);
		CHECK(s.cntlWrites == 0 && !s.clearSeen && s.stray == 0 && r.cntlPulse == 0 && r.cntlAfter == 0);
		CHECK(std::strcmp(R::triggerName(r.trigger), "stall") == 0);
	}
	// no fault, never moves: 10 kills, still no CNTL write
	{
		Sim s;
		R::Report r{};
		CHECK(R::softRecover(env(s, 1u << 7, 7), &r) == R::kFailed);
		CHECK(r.tries == 10 && s.kills == 10 && s.delays == 10 && s.cntlWrites == 0 && r.writes == 10);
		for (uint32_t v : s.sqCmd) CHECK(v == 0x70000093u);
	}
	// a latched fault of the same VMID: the fault trigger, kills, then the clear pulse
	{
		Sim s;
		s.status = tcpWriteFault(3);
		s.addrLo = 0xEAD00000u;
		s.addrHi = 0xDu;
		s.moveAfter = 1;
		R::Report r{};
		CHECK(R::softRecover(env(s, 1u << 3, 3), &r) == R::kRecovered);
		CHECK(r.trigger == R::kTrigFault && r.vmid == 3 && !r.mismatch && r.tries == 1);
		CHECK(s.sqCmd[0] == 0x30000093u && s.cntlWrites == 2 && s.clearSeen && s.status == 0 && r.statusAfter == 0);
		CHECK(std::strcmp(R::triggerName(r.trigger), "fault") == 0);
	}
	// a latched fault of another VMID: the job's VMID is killed, the other status stays latched (not ours to clear)
	{
		Sim s;
		s.status = tcpWriteFault(5);
		s.moveAfter = 1;
		R::Report r{};
		CHECK(R::softRecover(env(s, (1u << 2) | (1u << 5), 2), &r) == R::kRecovered);
		CHECK(r.trigger == R::kTrigStall && r.vmid == 2 && r.mismatch && r.fault.vmid == 5);
		CHECK(s.kills == 1 && s.sqCmd[0] == 0x20000093u && s.cntlWrites == 0 && s.status == tcpWriteFault(5));
		CHECK(r.statusAfter == tcpWriteFault(5));
	}
	// a stale fault of VMID 0 / 8+ does not stop a valid job VMID
	{
		Sim s;
		s.status = tcpWriteFault(0);
		s.moveAfter = 1;
		R::Report r{};
		CHECK(R::softRecover(env(s, 1u << 1, 1), &r) == R::kRecovered && r.mismatch && s.sqCmd[0] == 0x10000093u);
	}
	// refusals with a job VMID: nothing written
	{
		Sim s;
		CHECK(R::softRecover(env(s, 0xFFFFFFFFu, 0), nullptr) == R::kRefusedNoFault && nothingWritten(s));
	}
	for (uint32_t j : {8u, 9u, 15u, 16u, 0xFFFFFFFFu}) {
		Sim s;
		s.status = tcpWriteFault(3);   // even a valid latched fault does not override a bad job VMID
		R::Report r{};
		CHECK(R::softRecover(env(s, 0xFFFFFFFFu, j), &r) == R::kRefusedVmid && nothingWritten(s) && r.tries == 0);
	}
	{
		Sim s;
		CHECK(R::softRecover(env(s, 0xFEu & ~(1u << 6), 6), nullptr) == R::kRefusedInactive && nothingWritten(s));
		CHECK(R::softRecover(env(s, 0, 6), nullptr) == R::kRefusedInactive && nothingWritten(s));
	}
	{
		Sim s;
		s.cntl = 0x3FFFFFFCu & ~0x4u;
		CHECK(R::softRecover(env(s, 0xFEu, 2), nullptr) == R::kRefusedNoDefault && nothingWritten(s));
		s.cntl = 0x3FFFFFFCu | 0x80000000u;
		CHECK(R::softRecover(env(s, 0xFEu, 2), nullptr) == R::kRefusedNoDefault && nothingWritten(s));
	}
	{
		Sim s;
		R::Env e = env(s, 0xFEu, 2);
		e.fenceMoved = nullptr;
		CHECK(R::softRecover(e, nullptr) == R::kRefusedArgs && nothingWritten(s));
	}
	// exhaustive: job VMID 0..16 x latched / not x STATUS VMID 0..15 x active masks: a kill only for the target in 1..7
	// and active, only ever its value with CHECK_VMID; the pulse only when the latched fault names the target
	unsigned kills = 0, pulses = 0;
	for (uint32_t j = 0; j <= 16; j++)
		for (uint32_t lat = 0; lat < 2; lat++)
			for (uint32_t v = 0; v < 16; v++)
				for (uint32_t m = 0; m < 0x10000u; m += 0x333u) {
					Sim s;
					s.status = lat ? tcpWriteFault(v) : (v << 20);
					s.moveAfter = 1;
					R::Report r{};
					const int rc = R::softRecover(env(s, m, j), &r);
					const uint32_t tgt = j ? j : (lat ? v : 0);
					const bool should = (j || lat) && tgt >= 1 && tgt <= 7 && (m & (1u << tgt));
					CHECK((rc == R::kRecovered) == should);
					if (should) {
						CHECK(s.kills == 1 && s.sqCmd[0] == (0x93u | (tgt << 28)) && r.vmid == tgt);
						const bool pulse = lat && v == tgt;
						CHECK((s.cntlWrites == 2) == pulse && (s.cntlWrites == 0) == !pulse);
						CHECK(r.trigger == (pulse ? R::kTrigFault : R::kTrigStall));
						CHECK(r.mismatch == (j && lat && v != j));
						kills++;
						pulses += pulse;
					} else {
						CHECK(nothingWritten(s));
					}
				}
	CHECK(kills > 0 && pulses > 0 && pulses < kills);
}

static void testOffsets(const char *hdr)
{
	FILE *f = hdr ? std::fopen(hdr, "r") : nullptr;
	if (!f) {
		std::printf("test_recover: NOTE %s not found: upstream offset cross-check skipped\n", hdr ? hdr : "(none)");
		return;
	}
	std::map<std::string, unsigned long> def;
	char line[512];
	while (std::fgets(line, sizeof(line), f)) {
		char name[256];
		unsigned long v;
		if (std::sscanf(line, "#define reg%255s %li", name, (long *)&v) == 2) def[name] = v;
	}
	std::fclose(f);
	auto want = [&](const char *n, uint32_t local) {
		const bool have = def.count(n) && def.count(std::string(n) + "_BASE_IDX");
		CHECK(have);
		if (!have) return;
		CHECK(def[n] == local);
		CHECK(def[std::string(n) + "_BASE_IDX"] == 0);
	};
	want("SQ_CMD", R::kSqCmdLocal);
	want("GCVM_L2_PROTECTION_FAULT_CNTL", R::kCntlLocal);
	want("GCVM_L2_PROTECTION_FAULT_STATUS", R::kStatusLocal);
	want("GCVM_L2_PROTECTION_FAULT_ADDR_LO32", R::kAddrLoLocal);
	want("GCVM_L2_PROTECTION_FAULT_ADDR_HI32", R::kAddrHiLocal);
	for (uint32_t i = 0; i < R::kDumpCount; i++) {
		want(R::kDump[i].name, R::kDump[i].local);
		CHECK(R::kDump[i].local + R::kGcBase0 < 0x1A000u);   // GC only, never the MMVM semaphores
		CHECK(R::kDump[i].local != R::kSqCmdLocal);
	}
}

int main(int argc, char **argv)
{
	testConstants();
	testRecover();
	testRefusals();
	testJobVmid();
	testOffsets(argc > 1 ? argv[1] : nullptr);
	std::printf("test_recover: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
