// SPDX-License-Identifier: MIT
// Host tests for amd/sdma6 + amd/gfxhub3 (Phase 2.4): bit-exact packets, queue resume sequence, ring wrap, simulated
// NOP+FENCE and COPY+FENCE+TRAP execution, and negatives (unaligned, TMR overlap, 0-byte / oversized copy,
// fence timeout, ring full, refused register / VRAM writes).
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#include "amd/gfxhub3.hpp"
#include "amd/navi31_regs.hpp"
#include "amd/psp_ucode.hpp"
#include "amd/sdma6.hpp"

using namespace rdna3;
using namespace rdna3::sdma6;

static int g_pass, g_fail;
#define CHECK(c)                                                                     \
	do {                                                                             \
		if (c) g_pass++;                                                             \
		else { g_fail++; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
	} while (0)

constexpr uint64_t kFb = 0x8000000000ull;
constexpr uint64_t kVramSim = 0x01400000ull;   // 20 MiB simulated (covers the TMR start)

static Regs sdmaRegs()
{
	Regs r{};
	uint32_t *f = &r.rbCntl;
	static_assert(sizeof(Regs) == regs::kSdma0RegCount * sizeof(uint32_t), "Regs layout");
	for (unsigned i = 0; i < regs::kSdma0RegCount; i++) f[i] = regs::kSdma0RegDefs[i].expectDword;
	return r;
}
static gfxhub3::Regs hubRegs()
{
	gfxhub3::Regs r{};
	uint32_t *f = &r.fbLocationBase;
	static_assert(sizeof(gfxhub3::Regs) == regs::kGfxhubRegCount * sizeof(uint32_t), "gfxhub3::Regs layout");
	for (unsigned i = 0; i < regs::kGfxhubRegCount; i++) f[i] = regs::kGfxhubRegDefs[i].expectDword;
	return r;
}
static Layout layout()
{
	Layout l{};
	l.fbBase = kFb;
	l.ringOff = regs::kSdmaRingVramOffset;
	l.ringSize = regs::kSdmaRingSize;
	l.rptrWbOff = regs::kSdmaRptrWbVramOffset;
	l.wptrShadowOff = regs::kSdmaWptrShadowVramOffset;
	l.winLo = regs::kSdmaRegionVramOffset;
	l.winHi = regs::kSdmaRegionEnd;
	l.tmrLo = regs::kTmrVramOffset;
	l.tmrHi = regs::kTmrVramOffset + regs::kTmrMax;
	return l;
}

// ---------------- device simulator (registers + VRAM + SDMA0 F32 executing the ring) ----------------
struct Sim {
	std::map<uint32_t, uint32_t> reg;
	std::vector<uint8_t> vram = std::vector<uint8_t>(kVramSim, 0xEE);
	Regs r = sdmaRegs();
	std::vector<uint32_t> writeSeq;      // register dwords in write order
	std::vector<uint32_t> refuse;        // register dwords the allowlist refuses
	unsigned refused = 0, vramRefused = 0, writes = 0, hdpFlushes = 0;
	bool hang = false;                   // F32 never consumes the ring
	unsigned traps = 0;
	uint32_t trapCtx = 0;
	struct Fill { uint64_t off; uint32_t bytes, value; };
	std::vector<Fill> fills;             // task 044: CONST_FILL packets, recorded (Hi-VRAM is not simulated)
	unsigned badPkt = 0, shadowMismatch = 0, tmrTouched = 0;
	uint64_t rptrBytes = 0;
	unsigned wbDelayReads = 0;           // task 032: the RPTR write-back lands only after this many reads of it
	unsigned wbCountdown = 0;
	uint64_t wbPending = 0, wbOff = ~0ull;

	uint32_t rd32(uint64_t off) const { uint32_t v; std::memcpy(&v, &vram[off], 4); return v; }
	void wr32(uint64_t off, uint32_t v) { std::memcpy(&vram[off], &v, 4); }
	uint64_t mcToOff(uint64_t mc)
	{
		const uint64_t off = mc - kFb;
		if (off >= regs::kTmrVramOffset && off < regs::kTmrVramOffset + regs::kTmrMax) tmrTouched++;
		return off;
	}
	void run()
	{
		const uint32_t cntl = reg[r.rbCntl], f32 = reg[r.f32Cntl];
		if (hang || !(cntl & kRbCntlRbEnable) || (f32 & kF32Halt)) return;
		const uint64_t base = ((uint64_t)reg[r.rbBaseHi] << 40 | (uint64_t)reg[r.rbBase] << 8) - kFb;
		const uint32_t ringDw = 1u << ((cntl & kRbCntlRbSizeMask) >> kRbCntlRbSizeShift), mask = ringDw - 1;
		const uint64_t wptrBytes = (uint64_t)reg[r.rbWptrHi] << 32 | reg[r.rbWptr];
		// F32_WPTR_POLL: the shadow must already equal the MMIO wptr
		const uint64_t pollOff = ((uint64_t)reg[r.wptrPollAddrHi] << 32 | reg[r.wptrPollAddrLo]) - kFb;
		const uint64_t shadow = (uint64_t)rd32(pollOff + 4) << 32 | rd32(pollOff);
		if (shadow != wptrBytes) shadowMismatch++;
		uint64_t rp = rptrBytes / 4;
		const uint64_t wp = wptrBytes / 4;
		auto at = [&](uint64_t i) { return rd32(base + (i & mask) * 4); };
		while (rp < wp) {
			const uint32_t h = at(rp), op = h & 0xFF;
			if (op == kOpNop) {
				rp += 1 + ((h >> kNopCountShift) & kNopCountMask);
			} else if (op == kOpCopy && ((h >> 8) & 0xFF) == kSubOpCopyLinear) {
				const uint32_t bytes = (at(rp + 1) & kCopyCountMask) + 1;
				const uint64_t src = mcToOff((uint64_t)at(rp + 4) << 32 | at(rp + 3));
				const uint64_t dst = mcToOff((uint64_t)at(rp + 6) << 32 | at(rp + 5));
				if (src + bytes <= vram.size() && dst + bytes <= vram.size())
					std::memmove(&vram[dst], &vram[src], bytes);
				else
					badPkt++;
				rp += kCopyLinearDw;
			} else if (op == kOpFence) {
				const uint64_t a = mcToOff((uint64_t)at(rp + 2) << 32 | at(rp + 1));
				if (h != fenceHeader() || (a & 3)) badPkt++;
				wr32(a, at(rp + 3));
				rp += kFenceDw;
			} else if (op == kOpConstFill) {
				const uint64_t dst = mcToOff((uint64_t)at(rp + 2) << 32 | at(rp + 1));
				if (h != 0x8000000Bu || (dst & 3) || ((at(rp + 4) + 1) & 3) || at(rp + 4) >= 0x400000u) badPkt++;
				fills.push_back({dst, at(rp + 4) + 1, at(rp + 3)});
				rp += kFillDw;
			} else if (op == kOpTrap) {
				traps++;
				trapCtx = at(rp + 1);
				rp += kTrapDw;
			} else {
				badPkt++;
				rp = wp;
			}
		}
		rptrBytes = rp * 4;
		const uint64_t rwb = ((uint64_t)reg[r.rbRptrAddrHi] << 32 | reg[r.rbRptrAddrLo]) - kFb;
		if (wbDelayReads) {   // the fence is already in memory; the write-back follows later
			wbPending = rptrBytes;
			wbOff = rwb;
			wbCountdown = wbDelayReads;
		} else {
			wr32(rwb, (uint32_t)rptrBytes);
			wr32(rwb + 4, (uint32_t)(rptrBytes >> 32));
		}
		reg[r.rbRptr] = (uint32_t)rptrBytes;
		reg[r.rbRptrHi] = (uint32_t)(rptrBytes >> 32);
	}
};
static uint32_t s_r(void *c, uint32_t dw) { return static_cast<Sim *>(c)->reg[dw]; }
static void s_w(void *c, uint32_t dw, uint32_t v)
{
	Sim *s = static_cast<Sim *>(c);
	for (uint32_t x : s->refuse)
		if (x == dw) { s->refused++; return; }
	s->writes++;
	s->writeSeq.push_back(dw);
	s->reg[dw] = v;
	if (dw == s->r.rbRptr || dw == s->r.rbRptrHi) s->rptrBytes = (uint64_t)s->reg[s->r.rbRptrHi] << 32 | s->reg[s->r.rbRptr];
	if (dw == s->r.rbWptrHi) s->run();   // RB_WPTR then RB_WPTR_HI: the HI write completes the 64-bit pointer
}
static void s_ud(void *, uint32_t) {}
static void s_md(void *, uint32_t) {}
static bool inWin(uint64_t off, uint64_t len) { return off >= regs::kVramWriteLo && off + len <= regs::kVramWriteHi; }
static bool m_write(void *c, uint64_t off, const void *src, uint32_t len)
{
	Sim *s = static_cast<Sim *>(c);
	if (!inWin(off, len)) { s->vramRefused++; return false; }
	std::memcpy(&s->vram[off], src, len);
	s->hdpFlushes++;
	return true;
}
static bool m_read(void *c, uint64_t off, void *dst, uint32_t len)
{
	Sim *s = static_cast<Sim *>(c);
	if (off + len > s->vram.size()) return false;
	if (s->wbCountdown && off <= s->wbOff && s->wbOff < off + len && --s->wbCountdown == 0) {
		s->wr32(s->wbOff, (uint32_t)s->wbPending);
		s->wr32(s->wbOff + 4, (uint32_t)(s->wbPending >> 32));
	}
	std::memcpy(dst, &s->vram[off], len);
	return true;
}
static bool m_zero(void *c, uint64_t off, uint32_t len)
{
	Sim *s = static_cast<Sim *>(c);
	if (!inWin(off, len)) { s->vramRefused++; return false; }
	std::memset(&s->vram[off], 0, len);
	s->hdpFlushes++;
	return true;
}
static Queue queueOf(Sim &s)
{
	Queue q{};
	q.io = RegIo{&s, s_r, s_w, s_ud, s_md};
	q.r = s.r;
	q.l = layout();
	q.m = Mem{&s, m_write, m_read, m_zero};
	return q;
}
static void hwDefaults(Sim &s)
{
	// 015 hardware values after RLC autoload
	s.reg[s.r.f32Cntl] = 0x08084001u;
	s.reg[s.r.rbCntl] = 0x00040800u;
	s.reg[s.r.statusReg] = 0x46dee557u;
	s.reg[s.r.doorbell] = 0x10000000u;   // pretend firmware left ENABLE set: resume must clear it
	s.reg[s.r.utcl1Page] = 0xFFFFFFFFu;
}

static void test_packets()
{
	const Layout l = layout();
	uint32_t p[8] = {};
	int st = -1;
	const uint64_t src = kFb + regs::kSdmaSrcVramOffset, dst = kFb + regs::kSdmaDstVramOffset;
	CHECK(buildCopyLinear(l, p, src, dst, 65536, &st) == 7 && st == kOk);
	const uint32_t expCopy[7] = {0x00000001, 0x0000FFFF, 0, 0x00720000, 0x80, 0x00730000, 0x80};
	CHECK(std::memcmp(p, expCopy, sizeof(expCopy)) == 0);
	CHECK(buildCopyLinear(l, p, src, dst, 4, &st) == 7 && p[1] == 3);
	CHECK(buildFence(l, p, kFb + regs::kSdmaFenceVramOffset, 0xCAFE0001u, &st) == 4 && st == kOk);
	const uint32_t expFence[4] = {0x00030005, 0x00711000, 0x80, 0xCAFE0001};
	CHECK(std::memcmp(p, expFence, sizeof(expFence)) == 0);
	CHECK(buildTrap(p, 0xBEEF0002u) == 2 && p[0] == 0x00000006 && p[1] == 0x0EEF0002u);
	CHECK(buildTrap(p, regs::kSdmaTrapCtx) == 2 && p[1] == regs::kSdmaTrapCtx);
	CHECK(regs::kSdmaTrapCtx == (0xBEEF0002u & kTrapCtxMask));
	CHECK(nopHeader(0) == 0 && nopHeader(3) == 0x00030000u && nopHeader(0x4000) == 0);
	CHECK(rbSizeField(0x10000) == 14 && rbSizeField(4096) == 10);
	CHECK(testPattern(0) == 0xA5000000u && testPattern(1) == (0xA5000000u ^ 0x9E3779B1u));

	// negatives
	CHECK(buildFence(l, p, kFb + regs::kSdmaFenceVramOffset + 2, 1, &st) == 0 && st == kErrAlign);
	CHECK(buildFence(l, p, kFb + regs::kTmrVramOffset, 1, &st) == 0 && st == kErrTmr);
	CHECK(buildFence(l, p, kFb + 0x600000, 1, &st) == 0 && st == kErrRange);   // SMU table: outside window
	CHECK(buildFence(l, p, 0x1000, 1, &st) == 0 && st == kErrRange);           // below FB base
	CHECK(buildCopyLinear(l, p, src, dst, 0, &st) == 0 && st == kErrSize);
	CHECK(buildCopyLinear(l, p, src, dst, kCopyMaxBytes + 1u, &st) == 0 && st == kErrSize);
	CHECK(buildCopyLinear(l, p, src, dst, 0x10001, &st) == 0 && st == kErrRange);   // dst runs past the window
	CHECK(buildCopyLinear(l, p, src, kFb + regs::kTmrVramOffset - 0x100, 0x200, &st) == 0 && st == kErrTmr);
	CHECK(buildCopyLinear(l, p, kFb + regs::kTmrVramOffset, dst, 0x100, &st) == 0 && st == kErrTmr);
	CHECK(buildCopyLinear(l, nullptr, src, dst, 4, &st) == 0 && st == kErrArgs);
	CHECK(buildCopyLinear(l, p, ~0ull - 8, dst, 64, &st) == 0 && st == kErrRange);   // overflow
	CHECK(checkRange(l, kFb + regs::kSdmaRegionVramOffset, regs::kSdmaRegionEnd - regs::kSdmaRegionVramOffset) == kOk);

	Layout b = l;
	CHECK(checkLayout(l) == kOk);
	b.ringSize = 0x3000; CHECK(checkLayout(b) == kErrLayout);
	b = l; b.ringOff += 0x80; CHECK(checkLayout(b) == kErrLayout);
	b = l; b.rptrWbOff += 4; CHECK(checkLayout(b) == kErrLayout);
	b = l; b.rptrWbOff = l.ringOff + 0x100; CHECK(checkLayout(b) == kErrLayout);
	b = l; b.wptrShadowOff = l.rptrWbOff; CHECK(checkLayout(b) == kErrLayout);
	b = l; b.ringOff = regs::kTmrVramOffset; CHECK(checkLayout(b) == kErrLayout);
	b = l; b.winHi = b.winLo; CHECK(checkLayout(b) == kErrLayout);
}

static void test_resume_sequence()
{
	Sim s;
	hwDefaults(s);
	Queue q = queueOf(s);
	ResumeResult rr{};
	CHECK(resume(q, &rr) == kOk && q.running);
	const Regs &r = s.r;
	const uint32_t expRb = 0x00040800u | (14u << 1) | kRbCntlRbPriv | kRbCntlRptrWbEnable | kRbCntlF32WptrPollEnable |
	                       kRbCntlRbEnable;
	CHECK(expRb == 0x0084181Du);
	CHECK(s.reg[r.rbCntl] == expRb && rr.rbCntlAfter == expRb && q.rbCntl == expRb);
	CHECK(s.reg[r.rbBase] == 0x80007000u && s.reg[r.rbBaseHi] == 0);
	CHECK(s.reg[r.rbRptrAddrLo] == 0x00710000u && s.reg[r.rbRptrAddrHi] == 0x80);
	CHECK(s.reg[r.wptrPollAddrLo] == 0x00712000u && s.reg[r.wptrPollAddrHi] == 0x80);
	CHECK(s.reg[r.f32Cntl] == 0x08084000u && rr.f32Before == 0x08084001u);
	CHECK(s.reg[r.doorbell] == 0 && s.reg[r.minorPtrUpdate] == 0);
	CHECK(s.reg[r.watchdogCntl] == 1 && s.reg[r.utcl1Cntl] == ((3u << 9) | 9u));
	CHECK(s.reg[r.utcl1Page] == ((0xFFFFFFFFu & 0x00FF0FFFu) | (2u << 12) | (3u << 14) | 0x01000000u));
	CHECK(s.reg[r.ibCntl] == 1 && s.reg[r.cntl] == kCntlTrapEnable);
	CHECK((s.reg[r.cntl] & kCntlCtxEmptyIntEnable) == 0);
	CHECK(s.reg[r.rbWptr] == 0 && s.reg[r.rbWptrHi] == 0 && s.reg[r.rbRptr] == 0);
	// upstream write order
	const uint32_t exp[] = {r.f32Cntl, r.semWaitFailTimerCntl, r.rbCntl, r.rbRptr, r.rbRptrHi, r.rbWptr, r.rbWptrHi,
	                        r.wptrPollAddrLo, r.wptrPollAddrHi, r.rbRptrAddrHi, r.rbRptrAddrLo, r.rbBase, r.rbBaseHi,
	                        r.minorPtrUpdate, r.rbWptr, r.rbWptrHi, r.doorbell, r.doorbellOffset, r.minorPtrUpdate,
	                        r.watchdogCntl, r.utcl1Cntl, r.utcl1Page, r.f32Cntl, r.rbCntl, r.ibCntl, r.cntl};
	CHECK(s.writeSeq.size() == sizeof(exp) / sizeof(exp[0]));
	CHECK(s.writeSeq.size() == sizeof(exp) / sizeof(exp[0]) &&
	      std::memcmp(s.writeSeq.data(), exp, sizeof(exp)) == 0);
	CHECK(rr.writes == 26 && q.writes == 26);
	// SDMA1 / STATUS_REG never written
	for (uint32_t dw : s.writeSeq) CHECK(dw != r.statusReg && dw != 0x0F8BAu && dw != 0x018E0u);
	// memory zeroed: rptr wb, shadow, whole ring
	CHECK(s.rd32(regs::kSdmaRptrWbVramOffset) == 0 && s.rd32(regs::kSdmaWptrShadowVramOffset + 4) == 0);
	CHECK(s.rd32(regs::kSdmaRingVramOffset + regs::kSdmaRingSize - 4) == 0);
	// stop()
	CHECK(stop(q) == 4 && !q.running);
	CHECK(s.reg[r.f32Cntl] == 0x08084001u && (s.reg[r.rbCntl] & kRbCntlRbEnable) == 0 && s.reg[r.ibCntl] == 0 &&
	      s.reg[r.cntl] == 0);
}

static void test_nop_fence_copy_trap()
{
	Sim s;
	hwDefaults(s);
	Queue q = queueOf(s);
	ResumeResult rr{};
	CHECK(resume(q, &rr) == kOk);
	const Layout &l = q.l;
	// Step A: NOP + FENCE
	s.wr32(regs::kSdmaFenceVramOffset, 0);
	uint32_t pk[32];
	uint32_t n = 0;
	int st = -1;
	pk[n++] = nopHeader(0);
	n += buildFence(l, pk + n, kFb + regs::kSdmaFenceVramOffset, regs::kSdmaFenceNop, &st);
	SubmitInfo si{};
	CHECK(st == kOk && n == 5);
	CHECK(submit(q, pk, n, &si) == kOk && si.wptrBefore == 0 && si.wptrAfter == 16 && si.padNops == 11 && !si.wrapped);
	CHECK(s.reg[s.r.rbWptr] == 64 && s.reg[s.r.rbWptrHi] == 0);   // bytes
	CHECK(s.shadowMismatch == 0 && s.badPkt == 0);
	uint32_t v = 0, waited = 1;
	CHECK(pollDword(q, regs::kSdmaFenceVramOffset, regs::kSdmaFenceNop, 1000, &v, &waited) == kOk &&
	      v == regs::kSdmaFenceNop && waited == 0);
	uint64_t rp = 0;
	CHECK(readRptrWb(q, &rp) && rp == 16 && readRptrReg(q) == 64 && readWptrReg(q) == 64);

	// Step B: COPY 64 KiB + FENCE + TRAP
	std::vector<uint32_t> pat(regs::kSdmaBufSize / 4);
	for (uint32_t i = 0; i < pat.size(); i++) pat[i] = testPattern(i);
	CHECK(m_write(&s, regs::kSdmaSrcVramOffset, pat.data(), regs::kSdmaBufSize));
	CHECK(m_zero(&s, regs::kSdmaDstVramOffset, regs::kSdmaBufSize));
	const uint32_t crcSrc = psp::crc32(reinterpret_cast<const uint8_t *>(pat.data()), regs::kSdmaBufSize);
	n = 0;
	n += buildCopyLinear(l, pk + n, kFb + regs::kSdmaSrcVramOffset, kFb + regs::kSdmaDstVramOffset,
	                     regs::kSdmaBufSize, &st);
	n += buildFence(l, pk + n, kFb + regs::kSdmaFenceVramOffset, regs::kSdmaFenceCopy, &st);
	n += buildTrap(pk + n, regs::kSdmaTrapCtx);
	CHECK(n == 13 && st == kOk);
	CHECK(submit(q, pk, n, &si) == kOk && si.wptrBefore == 16 && si.wptrAfter == 32 && si.padNops == 3);
	CHECK(pollDword(q, regs::kSdmaFenceVramOffset, regs::kSdmaFenceCopy, 1000, &v, &waited) == kOk);
	CHECK(s.traps == 1 && s.trapCtx == regs::kSdmaTrapCtx);
	CHECK(std::memcmp(&s.vram[regs::kSdmaDstVramOffset], pat.data(), regs::kSdmaBufSize) == 0);
	const uint32_t crcDst = psp::crc32(&s.vram[regs::kSdmaDstVramOffset], regs::kSdmaBufSize);
	CHECK(crcDst == crcSrc);
	CHECK(s.tmrTouched == 0 && s.badPkt == 0 && s.shadowMismatch == 0);
}

// Task 044: CONST_FILL packets, the fill window, whole batches, a hang
static void test_fill()
{
	constexpr uint64_t kG = 1ull << 30;
	const Layout l = layout();
	const FillWindow w{kG, 23 * kG};
	uint32_t p[8] = {};
	int st = -1;
	CHECK(buildConstFill(l, w, p, kFb + kG, 0x400000, 0, &st) == 5 && st == kOk);
	const uint32_t exp[5] = {0x8000000B, 0x40000000, 0x80, 0, 0x3FFFFF};
	CHECK(std::memcmp(p, exp, sizeof(exp)) == 0);
	CHECK(buildConstFill(l, w, p, kFb + 23 * kG - 4096, 4096, 0xA5A5A5A5u, &st) == 5 && p[1] == 0xBFFFF000u && p[2] == 0x85 &&
	      p[3] == 0xA5A5A5A5u && p[4] == 4095);
	// never below 1 GiB, never in the top GiB, not across an edge, no wrap, no odd sizes
	CHECK(buildConstFill(l, w, p, kFb + kG - 4096, 8192, 0, &st) == 0 && st == kErrRange);
	CHECK(buildConstFill(l, w, p, kFb + 23 * kG - 4096, 8192, 0, &st) == 0 && st == kErrRange);
	CHECK(buildConstFill(l, w, p, kFb + 23 * kG, 4096, 0, &st) == 0 && st == kErrRange);
	CHECK(buildConstFill(l, w, p, kFb, 4096, 0, &st) == 0 && st == kErrRange);
	CHECK(buildConstFill(l, w, p, kG, 4096, 0, &st) == 0 && st == kErrRange);                 // an offset, not an MC address
	CHECK(buildConstFill(l, w, p, ~0ull - 4095, 4096, 0, &st) == 0 && st == kErrRange);
	CHECK(buildConstFill(l, FillWindow{0, 23 * kG}, p, kFb + regs::kTmrVramOffset, 4096, 0, &st) == 0 && st == kErrTmr);
	CHECK(buildConstFill(l, w, p, kFb + kG, 0, 0, &st) == 0 && st == kErrSize);
	CHECK(buildConstFill(l, w, p, kFb + kG, 0x400004, 0, &st) == 0 && st == kErrSize);
	CHECK(buildConstFill(l, w, p, kFb + kG + 2, 4096, 0, &st) == 0 && st == kErrAlign);
	CHECK(buildConstFill(l, w, p, kFb + kG, 4098, 0, &st) == 0 && st == kErrAlign);
	CHECK(buildConstFill(l, w, nullptr, kFb + kG, 4096, 0, &st) == 0 && st == kErrArgs);

	Sim s;
	hwDefaults(s);
	Queue q = queueOf(s);
	ResumeResult rr{};
	CHECK(resume(q, &rr) == kOk);
	const uint64_t fence = regs::kSdmaFenceVramOffset;
	// 200 full batches: the ring wraps (128 dw each, 16384 dw), each range covered once without gap or overlap
	uint32_t seq = 0, us = 0;
	bool ok = true;
	for (uint32_t b = 0; b < 200 && ok; b++) {
		s.fills.clear();
		const uint64_t off = kG + (uint64_t)b * kFillBatchBytes;
		ok = fillBatch(q, w, off, kFillBatchBytes, 0, fence, 0x5F000000u | ++seq, 1000, &us) == kOk && s.fills.size() == 24;
		uint64_t at = off;
		for (const auto &f : s.fills) { ok = ok && f.off == at && f.value == 0; at += f.bytes; }
		ok = ok && at == off + kFillBatchBytes;
	}
	CHECK(ok);
	CHECK(q.wptr == 200ull * 128 && s.badPkt == 0 && s.shadowMismatch == 0 && s.tmrTouched == 0 && s.vramRefused == 0);
	// a short tail
	s.fills.clear();
	CHECK(fillBatch(q, w, 2 * kG, 2 * kFillMaxBytes + 4096, 7, fence, 0x5F000000u | ++seq, 1000, &us) == kOk);
	CHECK(s.fills.size() == 3 && s.fills[2].off == 2 * kG + 2 * kFillMaxBytes && s.fills[2].bytes == 4096 && s.fills[2].value == 7);
	// refused as a whole before anything is queued
	const uint64_t w0 = q.wptr;
	CHECK(fillBatch(q, w, 23 * kG - kFillMaxBytes, 2 * kFillMaxBytes, 0, fence, ++seq, 1000, &us) == kErrRange);
	CHECK(fillBatch(q, w, kG, 0, 0, fence, ++seq, 1000, &us) == kErrSize);
	CHECK(fillBatch(q, w, kG, kFillBatchBytes + 4, 0, fence, ++seq, 1000, &us) == kErrSize);
	CHECK(fillBatch(q, w, kG, 4096, 0, kG, ++seq, 1000, &us) == kErrRange);   // the fence stays in the engine's window
	CHECK(q.wptr == w0);
	s.hang = true;
	CHECK(fillBatch(q, w, kG, 4096, 0, fence, 0x5F000000u | ++seq, 3000, &us) == kErrTimeout && us >= 3000);
	stop(q);
	CHECK(fillBatch(q, w, kG, 4096, 0, fence, ++seq, 1000, &us) == kErrNotRunning);
}

static void test_wrap()
{
	Sim s;
	hwDefaults(s);
	Queue q = queueOf(s);
	ResumeResult rr{};
	CHECK(resume(q, &rr) == kOk);
	const uint32_t ringDw = regs::kSdmaRingSize / 4;
	uint32_t pk[40];
	int st;
	uint32_t seq = 0, v = 0;
	SubmitInfo si{};
	// fill to 16 dwords before the end with 16-dword commits
	bool ok = true;
	while (q.wptr < ringDw - 16) {
		uint32_t n = buildFence(q.l, pk, kFb + regs::kSdmaFenceVramOffset, ++seq, &st);
		ok &= submit(q, pk, n, &si) == kOk && !si.wrapped;
	}
	CHECK(ok && q.wptr == ringDw - 16);
	CHECK(pollDword(q, regs::kSdmaFenceVramOffset, seq, 100, &v, nullptr) == kOk);
	// 2 NOPs + 4 fences = 18 dwords -> padded to 32; the 4th fence occupies ring dwords [end-2, end+2): straddles
	uint32_t n = 0;
	pk[n++] = kNop;
	pk[n++] = kNop;
	for (int i = 0; i < 4; i++) n += buildFence(q.l, pk + n, kFb + regs::kSdmaFenceVramOffset, ++seq, &st);
	CHECK(n == 18);
	CHECK(submit(q, pk, n, &si) == kOk && si.wrapped && si.padNops == 14 && si.wptrAfter == ringDw + 16);
	CHECK(s.reg[s.r.rbWptr] == (ringDw + 16) * 4);
	CHECK(pollDword(q, regs::kSdmaFenceVramOffset, seq, 100, &v, nullptr) == kOk && v == seq);
	// the straddling fence: header + addr_lo in the last two ring dwords, addr_hi + seq at the ring start
	CHECK(s.rd32(regs::kSdmaRingVramOffset + regs::kSdmaRingSize - 8) == fenceHeader());
	CHECK(s.rd32(regs::kSdmaRingVramOffset) == 0x80 && s.rd32(regs::kSdmaRingVramOffset + 4) == seq);
	CHECK(s.badPkt == 0 && s.shadowMismatch == 0);
	uint64_t rp = 0;
	CHECK(readRptrWb(q, &rp) && rp == ringDw + 16);
	// one more after the wrap
	n = buildFence(q.l, pk, kFb + regs::kSdmaFenceVramOffset, ++seq, &st);
	CHECK(submit(q, pk, n, &si) == kOk && !si.wrapped);
	CHECK(pollDword(q, regs::kSdmaFenceVramOffset, seq, 100, &v, nullptr) == kOk);
}

static void test_negatives()
{
	// fence timeout + ring full: F32 never consumes
	{
		Sim s;
		hwDefaults(s);
		s.hang = true;
		Queue q = queueOf(s);
		ResumeResult rr{};
		CHECK(resume(q, &rr) == kOk);
		uint32_t pk[8];
		int st;
		const uint32_t n = buildFence(q.l, pk, kFb + regs::kSdmaFenceVramOffset, 7, &st);
		CHECK(m_zero(&s, regs::kSdmaFenceVramOffset, 4));
		CHECK(submit(q, pk, n, nullptr) == kOk);
		uint32_t v = 1, waited = 0;
		CHECK(pollDword(q, regs::kSdmaFenceVramOffset, 7, 5000, &v, &waited) == kErrTimeout && v == 0 &&
		      waited >= 5000);
		int r = kOk;
		unsigned subs = 1;
		while ((r = submit(q, pk, n, nullptr)) == kOk && subs < 5000) subs++;
		CHECK(r == kErrRingFull && subs == regs::kSdmaRingSize / 4 / 16 - 1);
	}
	// refused register write (allowlist) -> readback mismatch, not running, submit refused
	{
		Sim s;
		hwDefaults(s);
		s.refuse.push_back(s.r.rbBase);
		Queue q = queueOf(s);
		ResumeResult rr{};
		CHECK(resume(q, &rr) == kErrReadback && !q.running && s.refused == 1);
		uint32_t pk[1] = {kNop};
		CHECK(submit(q, pk, 1, nullptr) == kErrNotRunning);
	}
	{
		Sim s;
		hwDefaults(s);
		s.refuse.push_back(s.r.f32Cntl);   // engine stays halted
		Queue q = queueOf(s);
		ResumeResult rr{};
		CHECK(resume(q, &rr) == kErrReadback && !q.running && s.refused == 2);
	}
	// refused VRAM write (CPU window) -> kErrMem before any register write
	{
		Sim s;
		hwDefaults(s);
		Queue q = queueOf(s);
		q.l.winLo = 0x100000;
		q.l.ringOff = 0x100000;   // below the CPU write window
		ResumeResult rr{};
		CHECK(resume(q, &rr) == kErrMem && s.writes == 0 && s.vramRefused == 1);
	}
	// bad layout / args -> nothing written
	{
		Sim s;
		hwDefaults(s);
		Queue q = queueOf(s);
		q.l.ringSize = 1000;
		ResumeResult rr{};
		CHECK(resume(q, &rr) == kErrLayout && s.writes == 0);
		CHECK(resume(q, nullptr) == kErrArgs);
		Queue z{};
		CHECK(resume(z, &rr) == kErrArgs);
		CHECK(stop(z) == 0);
	}
	// submit argument checks
	{
		Sim s;
		hwDefaults(s);
		Queue q = queueOf(s);
		ResumeResult rr{};
		CHECK(resume(q, &rr) == kOk);
		uint32_t big[130] = {};
		CHECK(submit(q, big, 0, nullptr) == kErrSize);
		CHECK(submit(q, big, 129, nullptr) == kErrSize);   // > 128 dwords per commit
		CHECK(submit(q, big, 120, nullptr) == kOk);        // 120 + 8 pad == 128: exactly the limit
		CHECK(submit(q, nullptr, 4, nullptr) == kErrArgs);
	}
}

static void test_gfxhub()
{
	using gfxhub3::ensureAperture;
	using gfxhub3::rangeCovered;
	using gfxhub3::ProgramResult;
	const gfxhub3::Regs hr = hubRegs();
	// already covered (firmware model): nothing written
	{
		Sim s;
		s.reg[hr.fbLocationBase] = 0x8000;
		s.reg[hr.fbLocationTop] = 0x85ff;
		s.reg[hr.sysApertureLow] = 0x200000;
		s.reg[hr.sysApertureHigh] = 0x217fff;
		s.reg[hr.mxL1TlbCntl] = 0x501;
		RegIo io{&s, s_r, s_w, s_ud, s_md};
		ProgramResult pr{};
		CHECK(ensureAperture(io, hr, kFb + regs::kSdmaScratchVramOffset, &pr) == gfxhub3::kOk && s.writes == 0 && pr.writes == 0);
		CHECK(pr.before.covered && pr.before.fbStart == kFb && pr.before.fbEnd == 0x85FFFFFFFFull);
		CHECK(pr.before.sysLow == kFb && pr.before.sysHigh == 0x85FFFFFFFFull && pr.before.l1TlbEnabled);
		CHECK(rangeCovered(pr.before, kFb + 0x700000, kFb + 0x740000));
		CHECK(!rangeCovered(pr.before, kFb + 0x700000, kFb + 0x700000));
		CHECK(!rangeCovered(pr.before, 0x1000, 0x2000));
	}
	// not covered: subset programmed with upstream values
	{
		Sim s;
		s.reg[hr.fbLocationBase] = 0x8000;
		s.reg[hr.fbLocationTop] = 0x85ff;
		s.reg[hr.fbOffset] = 0;
		s.reg[hr.mxL1TlbCntl] = 0;
		s.reg[hr.l2Cntl] = 0x00080602;   // default
		RegIo io{&s, s_r, s_w, s_ud, s_md};
		ProgramResult pr{};
		CHECK(ensureAperture(io, hr, kFb + regs::kSdmaScratchVramOffset, &pr) == gfxhub3::kProgrammed);
		CHECK(pr.writes == 13 && s.writes == 13 && pr.after.covered);
		CHECK(s.reg[hr.agpBase] == 0 && s.reg[hr.agpBot] == 0xFFFFFF && s.reg[hr.agpTop] == 0);
		CHECK(s.reg[hr.sysApertureLow] == 0x200000 && s.reg[hr.sysApertureHigh] == 0x217fff);
		CHECK(s.reg[hr.sysDefaultLsb] == 0x713 && s.reg[hr.sysDefaultMsb] == 0);
		CHECK(s.reg[hr.mxL1TlbCntl] == (1u | (3u << 3) | 0x40u | (3u << 11)));
		CHECK(s.reg[hr.l2Cntl] == (((0x00080602u | 1u | 0x800u) & ~0x100u & ~0x40000u & ~0x180000u & ~0x3E00000u &
		                            ~2u) | (1u << 19)));
		CHECK(s.reg[hr.l2Cntl2] == 3);
		CHECK(s.reg[hr.l2Cntl3] == ((0x80120007u & ~0x3Fu & ~0xF8000u) | 9u | (6u << 15)));
		CHECK(s.reg[hr.l2Cntl4] == 0x1);
		CHECK(s.reg[hr.l2Cntl5] == 0x3fe0);
		CHECK(s.reg[hr.ctx0Cntl] == 0 && s.reg[hr.ctx0PtBaseLo] == 0);   // CONTEXT0 untouched
		for (uint32_t dw : s.writeSeq) {
			bool allowed = false;
			for (unsigned i : regs::kGfxhubWritable) allowed |= dw == regs::kGfxhubRegDefs[i].expectDword;
			CHECK(allowed);
		}
		// FB_OFFSET honoured in DEFAULT_ADDR (mc2pa)
		Sim t;
		t.reg[hr.fbLocationBase] = 0x8000;
		t.reg[hr.fbLocationTop] = 0x85ff;
		t.reg[hr.fbOffset] = 0x10;
		RegIo io2{&t, s_r, s_w, s_ud, s_md};
		CHECK(ensureAperture(io2, hr, kFb + regs::kSdmaScratchVramOffset, &pr) == gfxhub3::kProgrammed);
		CHECK(t.reg[hr.sysDefaultLsb] == ((0x10ull << 24) + 0x713000) >> 12);
	}
	// FB not programmed / scratch outside / refused -> errors
	{
		Sim s;
		RegIo io{&s, s_r, s_w, s_ud, s_md};
		ProgramResult pr{};
		CHECK(ensureAperture(io, hr, kFb + 0x713000, &pr) == gfxhub3::kErrFb && s.writes == 0);
		s.reg[hr.fbLocationBase] = 0x8000;
		s.reg[hr.fbLocationTop] = 0x85ff;
		CHECK(ensureAperture(io, hr, 0x713000, &pr) == gfxhub3::kErrScratch && s.writes == 0);
		CHECK(ensureAperture(io, hr, kFb + 0x713004, &pr) == gfxhub3::kErrScratch && s.writes == 0);
		s.refuse.push_back(hr.mxL1TlbCntl);
		CHECK(ensureAperture(io, hr, kFb + 0x713000, &pr) == gfxhub3::kErrReadback && s.refused == 1);
		CHECK(ensureAperture(io, hr, kFb, nullptr) == gfxhub3::kErrArgs);
	}
}

// Task 032: step A's fence arrives before the RPTR write-back. waitRptrWb polls (<= 200 x 10 us) instead of failing.
static void test_rptr_wb_race()
{
	for (unsigned delay : {1u, 2u, 50u, 201u, 202u, 500u}) {
		Sim s;
		hwDefaults(s);
		Queue q = queueOf(s);
		ResumeResult rr{};
		CHECK(resume(q, &rr) == kOk);
		s.wbDelayReads = delay;
		s.wr32(regs::kSdmaFenceVramOffset, 0);
		uint32_t pk[16], n = 0;
		int st = -1;
		pk[n++] = nopHeader(0);
		n += buildFence(q.l, pk + n, kFb + regs::kSdmaFenceVramOffset, regs::kSdmaFenceNop, &st);
		SubmitInfo si{};
		CHECK(submit(q, pk, n, &si) == kOk);
		uint32_t v = 0, waited = 0;
		CHECK(pollDword(q, regs::kSdmaFenceVramOffset, regs::kSdmaFenceNop, 1000, &v, &waited) == kOk);
		uint64_t rp = 99;
		uint32_t polls = 999;
		const int w = waitRptrWb(q, q.wptr, &rp, &polls);
		// the first read is the delay-th read of the write-back when delay == 1; delay - 1 extra polls otherwise
		if (delay - 1 <= kRptrWbPolls) {
			CHECK(w == kOk && rp == q.wptr && polls == delay - 1);
		} else {
			CHECK(w == kErrTimeout && rp == 0 && polls == kRptrWbPolls);   // 2 ms, then the caller fails step A
		}
	}
	{   // no lag: 0 extra polls; a refused read: kErrMem
		Sim s;
		hwDefaults(s);
		Queue q = queueOf(s);
		ResumeResult rr{};
		CHECK(resume(q, &rr) == kOk);
		uint64_t rp = 1;
		uint32_t polls = 1;
		CHECK(waitRptrWb(q, 0, &rp, &polls) == kOk && rp == 0 && polls == 0);
		q.l.rptrWbOff = s.vram.size();
		CHECK(waitRptrWb(q, 0, &rp, &polls) == kErrMem);
	}
}

int main()
{
	test_rptr_wb_race();
	test_packets();
	test_resume_sequence();
	test_nop_fence_copy_trap();
	test_fill();
	test_wrap();
	test_negatives();
	test_gfxhub();
	std::printf("test_sdma: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
