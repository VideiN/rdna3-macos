// SPDX-License-Identifier: MIT
// Host tests for amd/link_guard (task 046): the latch the kext puts under every BAR5 access, alone and under the real
// SMU sequences, with the link dying at every possible access.
#include <cstdio>
#include <cstring>
#include <map>

#include "amd/link_guard.hpp"
#include "amd/smu13_pin.hpp"
#include "amd/vram_write.hpp"

using namespace rdna3;
using namespace rdna3::smu13;

static int g_pass, g_fail;
#define CHECK(c)                                                                     \
	do {                                                                             \
		if (c) g_pass++;                                                             \
		else { g_fail++; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
	} while (0)

constexpr uint32_t kMemsize = 0xDE3, kOnes = 0x500;   // kOnes: a register that really holds 0xFFFFFFFF
constexpr uint32_t kMsgDw = 0x16282, kArgDw = 0x16292, kRespDw = 0x1629A;

// The device. It dies before access number dieAt (0 = first); then reads are all ones and writes are counted as lost.
struct Dev {
	std::map<uint32_t, uint32_t> regs;
	long n = 0, dieAt = -1;
	bool down = false;
	unsigned writes = 0, lostWrites = 0, lostReads = 0, lostAfterRead = 0;
	void tick() { if (dieAt >= 0 && n >= dieAt) down = true; n++; }
	uint32_t rd(uint32_t dw)
	{
		tick();
		if (down) { lostReads++; return kLinkAllOnes; }
		if (dw == kMemsize) return 24560;
		if (dw == kOnes) return kLinkAllOnes;
		return regs[dw];
	}
	void wr(uint32_t dw, uint32_t v)
	{
		tick();
		if (down) { lostWrites++; if (lostReads) lostAfterRead++; return; }
		writes++;
		regs[dw] = v;
		if (dw == kMsgDw) {   // a PMFW that answers everything: 4 levels, 1249 MHz
			const uint32_t p = regs[kArgDw];
			regs[kArgDw] = v == kMsgGetDpmFreqByIndex ? ((p & 0xffff) == 0xff ? 4 : 1249) : 0;
			regs[kRespDw] = kRespOk;
		}
	}
};
struct Kext {   // what RDNA3Graphics::rreg32 / wreg32 do
	Dev dev;
	LinkGuard g;
	unsigned latched = 0;
	uint32_t r(uint32_t dw) { bool f = false; const uint32_t v = linkRead(g, dev, dw, kMemsize, &f); latched += f; return v; }
	bool w(uint32_t dw, uint32_t v) { return linkWrite(g, dev, dw, v); }
	bool alive(uint16_t vid = 0x1002) { bool f = false; const bool a = linkProbe(g, dev, vid, 0x1002, kMemsize, &f); latched += f; return a; }
};
static uint32_t kr(void *c, uint32_t dw) { return static_cast<Kext *>(c)->r(dw); }
static void kw(void *c, uint32_t dw, uint32_t v) { static_cast<Kext *>(c)->w(dw, v); }
static void kd(void *, uint32_t) {}
static RegIo ioOf(Kext &k) { RegIo io{}; io.ctx = &k; io.rreg = kr; io.wreg = kw; io.udelay = kd; io.mdelay = kd; return io; }

static void test_latch()
{
	{	// a healthy link: nothing is blocked, and a register holding all ones does not latch
		Kext k;
		CHECK(k.alive() && k.w(7, 5) && k.r(7) == 5 && k.r(kOnes) == kLinkAllOnes);
		CHECK(!k.g.isDead() && k.latched == 0 && k.alive() && k.w(7, 6) && k.dev.writes == 2);
	}
	{	// the first all-ones read latches once; then neither reads nor writes reach the device
		Kext k;
		CHECK(k.w(7, 5));
		k.dev.down = true;
		CHECK(k.r(7) == kLinkAllOnes && k.g.isDead() && k.latched == 1 && k.g.deadDw == 7);
		const long n = k.dev.n;
		for (int i = 0; i < 1000; i++)
			CHECK(!k.w(i, i) && k.r(i) == kLinkAllOnes && !k.alive());
		CHECK(k.dev.n == n && k.dev.lostWrites == 0 && k.latched == 1);
		CHECK(k.g.blockedWrites == 1000 && k.g.blockedReads == 1000);
		k.dev.down = false;   // sticky: a link that comes back is an uninitialized GPU
		CHECK(!k.alive() && !k.w(7, 1) && k.r(7) == kLinkAllOnes && k.dev.n == n);
	}
	{	// the stage gate: MEMSIZE alone (a vendor ID emulated by vfio), the vendor ID alone
		Kext a, b, c;
		a.dev.down = true;
		CHECK(!a.alive(0x1002) && a.latched == 1 && a.g.deadDw == kMemsize && !a.w(1, 1) && a.dev.lostWrites == 0);
		CHECK(!b.alive(0xFFFF) && b.latched == 1 && !b.w(1, 1) && b.dev.writes == 0);
		CHECK(!c.alive(0x8086) && c.latched == 1);
	}
}

static PcieLevels levels()
{
	PcieLevels l{};
	l.status = kPcieOk;
	l.n = 3;
	l.freezeGen = 3;
	l.freezeLanes = 6;
	return l;
}

// The bring-up in small: gated stages over the real sendPinMsg / runPin / freezePcie.
static unsigned bringUp(Kext &k)
{
	const RegIo io = ioOf(k);
	const Mailbox mb{kMsgDw, kArgDw, kRespDw};
	unsigned ran = 0;
	k.dev.regs[kRespDw] = kRespOk;
	if (k.alive()) { PcieFreeze f{}; freezePcie(io, mb, levels(), 50, &f); ran += f.sent; }
	if (k.alive()) { PinResult p{}; runPin(io, mb, PinPlan{50}, &p); ran += pinAllowsScanout(p); }
	if (k.alive()) { ran += k.w(100, 1) && k.w(101, 2) && k.r(101) == 2; }
	return ran;
}

static void test_sweep()
{
	Kext ok;
	CHECK(bringUp(ok) == 3 && !ok.g.isDead() && ok.dev.lostWrites == 0);
	const long total = ok.dev.n;
	CHECK(total > 40);   // 9 messages and 3 gates: the sweep is not trivially short
	unsigned worst = 0;
	for (long at = 0; at < total; at++) {
		Kext k;
		k.dev.dieAt = at;
		const unsigned ran = bringUp(k);
		// the loss is always seen (by the next gate at the latest) and no stage is reported good after it
		CHECK(!k.alive() && k.latched == 1 && (ran < 3 || at >= total - 1));
		CHECK(k.dev.lostAfterRead == 0);   // zero writes once one read returned all ones
		if (k.dev.lostWrites > worst)
			worst = k.dev.lostWrites;
		const long n = k.dev.n;
		CHECK(bringUp(k) == 0 && k.dev.n == n);
	}
	CHECK(worst <= 3);   // a mailbox message is three posted writes, then a read
	std::printf("test_link: link lost at each of %ld accesses: 0 writes after the first all-ones read, at most %u posted "
	            "before it\n", total, worst);
}

// vramWrite(): verify on = the flush read latches and the write is reported failed
static void test_vram()
{
	struct Io {
		Kext &k;
		unsigned stores;
		void store32(uint64_t, uint32_t) { stores++; }
		void flush() { (void)k.r(kMemsize); }
		bool read(uint64_t o, uint32_t *d, uint32_t b)
		{
			for (uint32_t i = 0; i < b / 4; i++) d[i] = k.r(static_cast<uint32_t>(o / 4) + i);
			return !k.g.isDead();
		}
	};
	Kext k;
	k.dev.down = true;
	Io io{k, 0};
	uint8_t ones[64];
	std::memset(ones, 0xff, sizeof(ones));   // all ones would "verify" against a dead link
	CHECK(vramwr::write(io, 0, ones, sizeof(ones), true, nullptr) == vramwr::kReadFailed && k.g.isDead());
}

int main()
{
	test_latch();
	test_sweep();
	test_vram();
	std::printf("test_link: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
