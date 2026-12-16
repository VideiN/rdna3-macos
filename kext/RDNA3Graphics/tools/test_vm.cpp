// SPDX-License-Identifier: MIT
// Host unit test for Phase 2.6 (task 018): amd/vm_tables.hpp (4-level walk, map / unmap / empty-leaf reclaim, park /
// cancel / reset) against a simulated VRAM page-table pool and a simulated GPU walker; amd/gpuvm.hpp (PTE / PDE
// encodings, VRAM vs scatter-gather GTT PTEs, canonical VA, pool / TMR / arena refusal, VMID LRU, PM4 submission
// stream, queue retirement + ring wrap through the 017 gfx11cp::commit, visible-VRAM granule allocator, register
// locals vs gc_11_0_0_offset.h); amd/cp_layout.hpp pool windows; amd/n48n_abi.h layouts; task 021 selector 21
// host-import checks / pin accounting / deferred release order and the NMXAccel claim gate; task 022 the 48 MiB
// framebuffer slice [976 MiB, 1 GiB) (partition, CPU write window, never a BO) and selector 99 FB_READ bounds.
// usage: test_vm [path to gc_11_0_0_offset.h]   (register cross-check skipped with a note if the header is absent)
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "amd/cp_layout.hpp"
#include "amd/gfx11_cp.hpp"
#include "amd/gpuvm.hpp"
#include "amd/map_table.hpp"
#include "amd/rdna3_surfmark_abi.h"
#include "amd/n48n_abi.h"
#include "amd/navi31_regs.hpp"
#include "amd/vm_tables.hpp"
#include "amd/vram_write.hpp"

using namespace rdna3;

static int g_fail = 0, g_pass = 0;
#define CHECK(c)                                                                     \
	do {                                                                             \
		if (c) {                                                                     \
			g_pass++;                                                                \
		} else {                                                                     \
			g_fail++;                                                                \
			std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                 \
		}                                                                            \
	} while (0)
#define CHECK_EQ(a, b)                                                                                     \
	do {                                                                                                   \
		const unsigned long long va_ = (unsigned long long)(a), vb_ = (unsigned long long)(b);             \
		if (va_ == vb_) {                                                                                  \
			g_pass++;                                                                                      \
		} else {                                                                                           \
			g_fail++;                                                                                      \
			std::printf("FAIL %s:%d: %s == %s (0x%llx != 0x%llx)\n", __FILE__, __LINE__, #a, #b, va_, vb_); \
		}                                                                                                  \
	} while (0)

// ---- simulated page-table pool + GPU walker -------------------------------------------------------------------
// The pool sits at VRAM [80 MiB, 144 MiB) as in the kext (poolPhys = vram_base_offset 0 + kPtPoolLo).
struct Sim {
	std::vector<uint8_t> pool = std::vector<uint8_t>((size_t)(gpuvm::kPtPoolHi - gpuvm::kPtPoolLo), 0xCD);
	std::vector<uint8_t> shadowMem = std::vector<uint8_t>(vmt::Shadow::bytes(gpuvm::kPtTables));
	vmt::Shadow sh{};
	uint32_t next = 0;           // chunks handed out
	uint32_t ev[vmt::EvCount] = {};
	uint64_t seq = 0, ret = 0;
	int md = 1;
	uint32_t kp = 0;
	uint32_t flushes = 0;
	Sim() { sh.carve(shadowMem.data(), gpuvm::kPtTables); }
	uint64_t poolPhys() const { return gpuvm::kPtPoolLo; }
	uint64_t *at(uint64_t phys)
	{
		if (phys < gpuvm::kPtPoolLo || phys + 8 > gpuvm::kPtPoolHi) return nullptr;
		return reinterpret_cast<uint64_t *>(pool.data() + (phys - gpuvm::kPtPoolLo));
	}
};
struct Env {
	Sim *s;
	vmt::Shadow *sh;
	uint64_t poolPhys;
	uint8_t *poolCpu;
	uint64_t tablePhys(vmt::Ctx &c, uint32_t i)
	{
		const uint32_t k = i / vmt::kChunkPages;
		if (k >= vmt::kChunks) return 0;
		if (!c.chunk[k]) {
			if (s->next >= gpuvm::kPtChunks) return 0;
			const uint64_t off = gpuvm::kPtPoolLo + (uint64_t)s->next * gpuvm::kPtChunkBytes;
			if (!gpuvm::inPtPool(off, gpuvm::kPtChunkBytes) || !gpuvm::poolRangeSafe(off, gpuvm::kPtChunkBytes)) return 0;
			s->next++;
			uint8_t *p = s->pool.data() + (off - gpuvm::kPtPoolLo);
			memset(p, 0, gpuvm::kPtChunkBytes);
			c.chunk[k] = p;
			c.chunkPhys[k] = off;
		}
		return c.chunkPhys[k] + (uint64_t)(i % vmt::kChunkPages) * 4096;
	}
	void flush(const volatile void *) const { s->flushes++; }
	void event(vmt::Ev e) const { s->ev[e]++; }
	int mode() const { return s->md; }
	uint32_t keep() const { return s->kp; }
	uint64_t emitted() const { return s->seq; }
	uint64_t retired() const { return s->ret; }
};
static Env env(Sim &s) { return Env{&s, &s.sh, s.poolPhys(), s.pool.data()}; }

// GPU walk (gmc_v11 4 levels, 9 bits each, 4 KiB leaves): 0 = fault
static uint64_t gpuWalk(Sim &s, uint64_t rootPhys, uint64_t va, uint64_t *pdes = nullptr)
{
	uint64_t tbl = rootPhys;
	int lvl = 0;
	for (int shift = 39; shift >= 21; shift -= 9, lvl++) {
		uint64_t *e = s.at(tbl + ((va >> shift) & 511) * 8);
		if (!e || !(*e & 1)) return 0;
		if (*e & (gpuvm::kPteSystem)) return 0;   // navi31: PDEs must be local (VRAM)
		if (pdes) pdes[lvl] = *e;
		tbl = *e & gpuvm::kPteAddrMask;
	}
	uint64_t *p = s.at(tbl + ((va >> 12) & 511) * 8);
	return p && (*p & 1) ? *p : 0;
}

static vmt::Ctx newCtx(Sim &s)
{
	vmt::Ctx c{};
	Env e = env(s);
	c.phys = e.tablePhys(c, 0);
	c.pages = vmt::kTables;
	c.used = 1;
	c.busy = true;
	vmt::reset(e, c);
	return c;
}

static void testWalk()
{
	Sim s;
	vmt::Ctx c = newCtx(s);
	CHECK_EQ(c.phys, gpuvm::kPtPoolLo);
	Env e = env(s);
	bool noPage = false;
	// RADV upper-half VA 0xFFFF800100000000 -> 48-bit 0x800100000000, a 3 x 64 KiB VRAM BO at 144 MiB + 64 KiB
	const uint64_t va = 0x800100000000ull, vram = gpuvm::kBoPoolLo + 0x10000;
	const uint64_t done = vmt::map(e, c, va, 0x30000, [&](uint64_t p) { return gpuvm::pteVram(vram + p, 0xe); }, &noPage);
	CHECK_EQ(done, 0x30000ull);
	CHECK_EQ(c.used, 4u);   // root + PDB1 + PDB0 + PTB
	uint64_t pdes[3] = {};
	for (uint64_t p = 0; p < 0x30000; p += 4096) {
		const uint64_t pte = gpuWalk(s, c.phys, va + p, pdes);
		CHECK_EQ(pte, gpuvm::pteVram(vram + p, 0xe));
	}
	CHECK_EQ(pdes[0] & 0xFFF, 1u);   // PDE = child | VALID (local), no SYSTEM / C / BFS
	CHECK_EQ(pdes[1] & 0xFFF, 1u);
	CHECK_EQ(pdes[2] & 0xFFF, 1u);
	CHECK_EQ(pdes[0] & gpuvm::kPteAddrMask, gpuvm::kPtPoolLo + 0x1000);
	CHECK_EQ(gpuvm::pdeLocal(gpuvm::kPtPoolLo + 0x1000), pdes[0]);
	// level indices of the upper-half VA: root slot 256 (bit 47), PDB1 4, PDB0 0, PTE 0..2
	CHECK_EQ((va >> 39) & 511, 256u);
	CHECK_EQ((va >> 30) & 511, 4u);
	CHECK(*s.at(c.phys + 256 * 8) & 1);
	CHECK_EQ(gpuWalk(s, c.phys, va + 0x30000), 0u);   // past the BO: fault
	CHECK_EQ(gpuWalk(s, c.phys, va - 0x1000), 0u);
	// low VA in the same context: a new root slot, new directories
	const uint64_t lva = 0x100000000ull;
	CHECK_EQ(vmt::map(e, c, lva, 0x1000, [&](uint64_t) { return gpuvm::pteVram(vram, 0x6); }, &noPage), 0x1000ull);
	CHECK_EQ(c.used, 7u);
	CHECK_EQ(gpuWalk(s, c.phys, lva) & (gpuvm::kPteExec | gpuvm::kPteRead | gpuvm::kPteWrite),
	         gpuvm::kPteRead | gpuvm::kPteWrite);
	// a mapping across a 2 MiB leaf boundary
	const uint64_t xva = 0x200000000ull - 0x2000;
	CHECK_EQ(vmt::map(e, c, xva, 0x4000, [&](uint64_t p) { return gpuvm::pteVram(vram + p, 0xe); }, &noPage), 0x4000ull);
	for (uint64_t p = 0; p < 0x4000; p += 4096) CHECK_EQ(gpuWalk(s, c.phys, xva + p), gpuvm::pteVram(vram + p, 0xe));
	CHECK(s.flushes > 0);
	// census: every table accounted
	const vmt::Census z = vmt::census(e, c, 0);
	CHECK_EQ(z.tables, c.used);
	CHECK_EQ(z.dirs + z.leaves, c.used);
	CHECK_EQ(z.livePtes, 48u + 1u + 4u);
}

static void testGttSg()
{
	Sim s;
	vmt::Ctx c = newCtx(s);
	Env e = env(s);
	// a deliberately fragmented scatter list (no contiguity assumed): page i -> sg[i]
	const uint64_t sg[8] = {0x12345000ull, 0x7000ull, 0x2FFFFF000ull, 0x12346000ull, 0x1000ull,
	                        0x3ABCD000ull, 0xFEDCB000ull, 0x400000000ull};
	bool noPage = false;
	const uint64_t va = 0x200000ull;
	CHECK_EQ(vmt::map(e, c, va, 0x8000, [&](uint64_t p) { return gpuvm::pteGtt(sg[p / 4096], 0xe); }, &noPage), 0x8000ull);
	for (int i = 0; i < 8; i++) {
		const uint64_t pte = gpuWalk(s, c.phys, va + (uint64_t)i * 4096);
		CHECK_EQ(pte & gpuvm::kPteAddrMask, sg[i]);
		CHECK_EQ(pte & 0xFFF, 0x77u);                     // VALID SYSTEM SNOOPED EXEC READ WRITE
		CHECK_EQ((pte >> 48) & 7, (uint64_t)gpuvm::kMtypeNc);
	}
	// a missing physical page fails the map and undoes what it wrote
	const uint64_t sg2[3] = {0x9000ull, 0, 0xA000ull};
	noPage = false;
	const uint64_t va2 = 0x400000ull;
	CHECK_EQ(vmt::map(e, c, va2, 0x3000, [&](uint64_t p) { return gpuvm::pteGtt(sg2[p / 4096], 0xe); }, &noPage), 0x1000ull);
	CHECK(noPage);
	CHECK_EQ(gpuWalk(s, c.phys, va2), 0u);
	CHECK_EQ(gpuvm::pteGtt(0, 0xe), 0u);
	// permissions follow the GEMVA flags
	CHECK_EQ(gpuvm::pteGtt(0x5000, gpuvm::kVmPageReadable) & 0x7F, 0x27u);
	CHECK_EQ(gpuvm::pteVram(0x5000, 0) & 0x7F, 0x01u);
	CHECK_EQ(gpuvm::pteVram(0x0000123456789000ull, 0xe) & gpuvm::kPteAddrMask, 0x0000123456789000ull);
	CHECK_EQ(gpuvm::pteVram(0xFFFF123456789FFFull, 0xe) & ~0x7FFull & ~gpuvm::kPteAddrMask, 0u);   // no stray bits
}

static void testReclaim()
{
	Sim s;
	s.kp = 1;   // keep one empty leaf attached
	vmt::Ctx c = newCtx(s);
	Env e = env(s);
	bool np = false;
	const auto v = [](uint64_t p) { return gpuvm::pteVram(gpuvm::kBoPoolLo + p, 0xe); };
	// 3 leaves (3 x 2 MiB regions)
	for (int r = 0; r < 3; r++) CHECK_EQ(vmt::map(e, c, 0x40000000ull + (uint64_t)r * 0x200000, 0x2000, v, &np), 0x2000ull);
	const uint32_t used = c.used;
	CHECK_EQ(s.ev[vmt::EvFresh], 3u);
	s.seq = 10;
	// unmap all three: 3 leaves empty, keep 1 -> 2 parked (detached) with seq 10
	for (int r = 0; r < 3; r++) {
		vmt::Park mk = vmt::unmap(e, c, 0x40000000ull + (uint64_t)r * 0x200000, 0x2000);
		(void)mk;
	}
	CHECK_EQ(c.parked, 2u);
	CHECK_EQ(c.empties, 1u);
	CHECK_EQ(s.ev[vmt::EvReclaim], 2u);
	for (int r = 0; r < 3; r++) CHECK_EQ(gpuWalk(s, c.phys, 0x40000000ull + (uint64_t)r * 0x200000), 0u);
	// a new leaf while seq 10 is not retired: a fresh table, not a parked one
	s.ret = 9;
	CHECK_EQ(vmt::map(e, c, 0x80000000ull, 0x1000, v, &np), 0x1000ull);
	CHECK_EQ(c.used, used + 2);   // new PDB0 + new leaf (same root / PDB1 slot? 0x80000000 is PDB1 slot 2)
	CHECK_EQ(s.ev[vmt::EvReuse], 0u);
	// retired: the next new leaf reuses a parked table
	s.ret = 10;
	const uint32_t used2 = c.used;
	CHECK_EQ(vmt::map(e, c, 0x80200000ull, 0x1000, v, &np), 0x1000ull);
	CHECK_EQ(c.used, used2);
	CHECK_EQ(s.ev[vmt::EvReuse], 1u);
	CHECK_EQ(gpuWalk(s, c.phys, 0x80200000ull), v(0));
	// cancel: an unacknowledged TLB flush after unmap makes what that unmap parked lost
	s.seq = 20;
	CHECK_EQ(vmt::map(e, c, 0xC0000000ull, 0x1000, v, &np), 0x1000ull);
	vmt::Park mk1 = vmt::unmap(e, c, 0x80000000ull, 0x1000);
	vmt::Park mk2 = vmt::unmap(e, c, 0xC0000000ull, 0x1000);
	const uint32_t parkedBefore = c.parked;
	vmt::cancel(e, c, mk2);
	CHECK_EQ(c.parked, parkedBefore - mk2.n);
	(void)mk1;
	const vmt::Census z = vmt::census(e, c, s.ret);
	CHECK_EQ(z.lost, mk2.n);
	CHECK_EQ(z.tables, c.used);
	// reset (context freed after its tables were zeroed): everything forgotten, root a directory again
	for (uint32_t i = 0; i < c.used; i++) {
		const uint64_t tp = c.chunkPhys[i / vmt::kChunkPages] + (uint64_t)(i % vmt::kChunkPages) * 4096;
		memset(s.at(tp), 0, 4096);
	}
	vmt::reset(e, c);
	c.used = 1;
	CHECK_EQ(c.parked, 0u);
	CHECK_EQ(c.empties, 0u);
	const vmt::Census z2 = vmt::census(e, c, s.ret);
	CHECK_EQ(z2.tables, 1u);
	CHECK_EQ(z2.dirs, 1u);
	CHECK_EQ(gpuWalk(s, c.phys, 0x80200000ull), 0u);
	// the context reuses its chunks: no new pool chunk for the same mapping again
	const uint32_t chunks = s.next;
	CHECK_EQ(vmt::map(e, c, 0x40000000ull, 0x2000, v, &np), 0x2000ull);
	CHECK_EQ(s.next, chunks);
	// table cap per context: pages = 4 forces EvCap
	vmt::Ctx small = newCtx(s);
	small.pages = 3;
	Env e2 = env(s);
	CHECK(vmt::map(e2, small, 0x1000000ull, 0x1000, v, &np) < 0x1000ull);
	CHECK(s.ev[vmt::EvCap] >= 1u);
}

static void testPoolExhaustion()
{
	Sim s;
	s.next = gpuvm::kPtChunks - 1;   // one chunk left: the root's
	vmt::Ctx c = newCtx(s);
	Env e = env(s);
	bool np = false;
	const auto v = [](uint64_t p) { return gpuvm::pteVram(gpuvm::kBoPoolLo + p, 0xe); };
	// 16 tables in the chunk: root + 3 levels -> fine; regions far apart need more than 16 -> pool full
	uint32_t fails = 0;
	for (int r = 0; r < 12; r++)
		if (vmt::map(e, c, (uint64_t)r << 39, 0x1000, v, &np) < 0x1000) fails++;
	CHECK(fails > 0);
	CHECK(s.ev[vmt::EvPoolFull] > 0);
	CHECK(s.next <= gpuvm::kPtChunks);
	// every pool chunk lies inside the PT pool, never in the refused ranges
	for (uint32_t k = 0; k < gpuvm::kPtChunks; k++) {
		const uint64_t off = gpuvm::kPtPoolLo + (uint64_t)k * gpuvm::kPtChunkBytes;
		CHECK(gpuvm::poolRangeSafe(off, gpuvm::kPtChunkBytes));
	}
}

static void testLayout()
{
	using namespace cplayout;
	const uint64_t bar = 0x40000000ull;
	// pools refused without the flag (017 behaviour unchanged), accepted inside with it
	CHECK_EQ(checkCpuWrite(kPtPoolLo, 4, bar), kWinOutside);
	CHECK_EQ(checkCpuWrite(kPtPoolLo, 4, bar, true), kWinOk);
	CHECK_EQ(checkCpuWrite(kPtPoolHi - 4, 4, bar, true), kWinOk);
	CHECK_EQ(checkCpuWrite(kPtPoolHi - 4, 8, bar, true), kWinOutside);   // straddles PT / BO pools
	CHECK_EQ(checkCpuWrite(kBoPoolLo, 4, bar, true), kWinOk);
	CHECK_EQ(checkCpuWrite(kBoPoolHi - 4, 4, bar, true), kWinOk);
	CHECK_EQ(checkCpuWrite(kBoPoolHi, 4, bar, true), kWinOk);          // task 022: window 5, the framebuffer slice
	CHECK_EQ(checkCpuWrite(kBoPoolHi - 4, 8, bar, true), kWinOutside);  // never straddling BO pool and slice
	CHECK_EQ(checkCpuWrite(kFbHi, 4, bar + 4096, true), kWinOutside);
	CHECK_EQ(checkCpuWrite(kFbHi - 4, 4, bar - 4, true), kWinBar);
	CHECK_EQ(checkCpuWrite(kArenaHi - 4, 8, bar, true), kWinOutside);    // arena / PT pool straddle
	// the refused ranges stay refused first, with or without pools
	for (int pools = 0; pools < 2; pools++) {
		CHECK_EQ(checkCpuWrite(0, 4, bar, pools), kWinForbiddenLow);
		CHECK_EQ(checkCpuWrite(kForbidLowHi - 4, 4, bar, pools), kWinForbiddenLow);
		CHECK_EQ(checkCpuWrite(kForbidTmrLo, 4, bar, pools), kWinForbiddenTmr);
		CHECK_EQ(checkCpuWrite(kForbidTmrLo - 4, 8, bar, pools), kWinForbiddenTmr);
		CHECK_EQ(checkCpuWrite(kForbidTmrHi - 4, 4, bar, pools), kWinForbiddenTmr);
		CHECK_EQ(checkCpuWrite(kForbidTmrHi - 4, 8, bar, pools), kWinForbiddenTmr);
		CHECK_EQ(checkCpuWrite(kForbidTmrLo, kBoPoolHi - kForbidTmrLo, bar, pools), kWinForbiddenTmr);
		CHECK_EQ(checkCpuWrite(0, bar, bar, pools), kWinForbiddenLow);
	}
	CHECK_EQ(checkCpuWrite(kForbidTmrHi, 4, bar, true), kWinOk);   // arena
	// gpuvm pool predicates
	CHECK(gpuvm::inPtPool(gpuvm::kPtPoolLo, 4096) && !gpuvm::inPtPool(gpuvm::kPtPoolLo - 4096, 4096));
	CHECK(!gpuvm::inPtPool(gpuvm::kPtPoolHi - 4096, 8192) && !gpuvm::inPtPool(gpuvm::kPtPoolLo, 0));
	CHECK(gpuvm::inBoPool(gpuvm::kBoPoolLo, 4096) && !gpuvm::inBoPool(gpuvm::kBoPoolLo - 4096, 8192));
	CHECK(!gpuvm::inBoPool(0xFFFFFFFFFFFFF000ull, 0x2000));
	CHECK(!gpuvm::poolRangeSafe(16 * gpuvm::kMiB, 4) && !gpuvm::poolRangeSafe(64 * gpuvm::kMiB - 4, 8) &&
	      !gpuvm::poolRangeSafe(1 * gpuvm::kMiB, 4) && !gpuvm::poolRangeSafe(64 * gpuvm::kMiB, 4) &&
	      !gpuvm::poolRangeSafe(80 * gpuvm::kMiB - 4, 8) && gpuvm::poolRangeSafe(80 * gpuvm::kMiB, 4));
	CHECK_EQ(gpuvm::kPtTables, 16384u);
	CHECK_EQ(gpuvm::kPtChunks, 1024u);
	CHECK(gpuvm::kPtTables < vmt::kNil);
	CHECK_EQ(kPtPoolLo, gpuvm::kPtPoolLo);
	CHECK_EQ(kBoPoolHi, gpuvm::kBoPoolHi);
}

static void testCanonical()
{
	CHECK_EQ(gpuvm::canonical(0x800100000000ull), 0xFFFF800100000000ull);
	CHECK_EQ(gpuvm::canonical(0xFFFF800100000000ull & gpuvm::kVaMask), 0xFFFF800100000000ull);
	CHECK_EQ(gpuvm::canonical(0x7FFFFFFFF000ull), 0x7FFFFFFFF000ull);
	CHECK(gpuvm::vaCanonical(0));
	CHECK(gpuvm::vaCanonical(0x00007FFFFFFFFFFFull));
	CHECK(!gpuvm::vaCanonical(0x0000800000000000ull));
	CHECK(gpuvm::vaCanonical(0xFFFF800000000000ull));
	CHECK(!gpuvm::vaCanonical(0xFFFF7FFFFFFFFFFFull));
	CHECK(!gpuvm::vaCanonical(0x0001000000000000ull));
	uint32_t ib[4];
	gpuvm::buildIndirectBuffer(ib, 0x800100000000ull, 16, 3, true);
	CHECK_EQ(ib[0], 0xC0023F00u);
	CHECK_EQ(ib[1], 0x00000000u);
	CHECK_EQ(ib[2], 0xFFFF8001u);   // canonical high half
	CHECK_EQ(ib[3], 16u | (1u << 23) | (3u << 24));
	gpuvm::buildIndirectBuffer(ib, 0xFFFF800100000040ull, 7, 1, false);
	CHECK_EQ(ib[1], 0x40u);
	CHECK_EQ(ib[2], 0xFFFF8001u);
	CHECK_EQ(ib[3], 7u | (1u << 24));   // gfx: no VALID bit
	gpuvm::buildIndirectBuffer(ib, 0x100000000ull, 5, 7, true);
	CHECK_EQ(ib[2], 1u);
	CHECK_EQ(ib[3], 5u | (1u << 23) | (7u << 24));
}

static void testPackets()
{
	uint32_t b[gpuvm::submissionDw(64)];
	gpuvm::Ib ibs[2] = {{0x800100000000ull, 64}, {0x100000000ull, 8}};
	const uint64_t fence = 0x8004022030ull, seq = 0x100000005ull;
	uint32_t n = gpuvm::buildSubmission(b, sizeof(b) / 4, ibs, 2, 2, true, fence, seq);
	CHECK_EQ(n, 8u + 8u + 8u);
	// ACQUIRE_MEM exactly as gfx_v11_0_emit_mem_sync
	const uint32_t acq[8] = {0xC0065800u, 0, 0xFFFFFFFFu, 0x00FFFFFFu, 0, 0, 0xAu, 0xC3B1u};
	for (int i = 0; i < 8; i++) CHECK_EQ(b[i], acq[i]);
	CHECK_EQ(b[8], 0xC0023F00u);
	CHECK_EQ(b[10], 0xFFFF8001u);
	CHECK_EQ(b[11], 64u | (1u << 23) | (2u << 24));
	CHECK_EQ(b[15], 8u | (1u << 23) | (2u << 24));
	// RELEASE_MEM 64-bit, INT_SEL 0 (gfx_v11_0_ring_emit_fence, 017 encoding without IRQ)
	CHECK_EQ(b[16], 0xC0064900u);
	CHECK_EQ(b[17], 0x06603514u);
	CHECK_EQ(b[18], 0x40000000u);
	CHECK_EQ(b[19], 0x04022030u);
	CHECK_EQ(b[20], 0x80u);
	CHECK_EQ(b[21], 5u);
	CHECK_EQ(b[22], 1u);
	CHECK_EQ(b[23], 0u);
	// the same through the 017 builder
	uint32_t r17[8];
	gfx11cp::buildReleaseMem64(r17, fence, seq, false);
	for (int i = 0; i < 8; i++) CHECK_EQ(b[16 + i], r17[i]);
	n = gpuvm::buildSubmission(b, sizeof(b) / 4, ibs, 1, 1, false, fence, seq);
	CHECK_EQ(n, 20u);
	CHECK_EQ(b[11], 64u | (1u << 24));   // gfx IB
	// refusals
	CHECK_EQ(gpuvm::buildSubmission(b, 23, ibs, 2, 2, true, fence, seq), 0u);    // too small
	CHECK_EQ(gpuvm::buildSubmission(b, 512, ibs, 2, 0, true, fence, seq), 0u);   // VMID 0
	CHECK_EQ(gpuvm::buildSubmission(b, 512, ibs, 2, 2, true, fence + 4, seq), 0u);
	gpuvm::Ib bad = {0x1002, 4};
	CHECK_EQ(gpuvm::buildSubmission(b, 512, &bad, 1, 2, true, fence, seq), 0u);
	gpuvm::Ib zero = {0x1000, 0};
	CHECK_EQ(gpuvm::buildSubmission(b, 512, &zero, 1, 2, true, fence, seq), 0u);
	CHECK_EQ(gpuvm::submissionDw(64), 8u + 256u + 8u);
	// GCVM_CONTEXTn_CNTL / invalidate request / SH_MEM values (answer 018 items 1-2)
	CHECK_EQ(gpuvm::ctxCntl(0), 0x007FFE07u);
	CHECK_EQ(gpuvm::ctxCntl(0x00000100u), 0x007FFF07u);   // RETRY_OTHER_FAULT kept
	CHECK_EQ(gpuvm::ctxCntl(0x01fffe07u), 0x01FFFE07u);   // Vermilion value: bits 23..24 kept
	CHECK_EQ(gpuvm::ctxCntl(0x000000F8u), 0x007FFE07u);   // block size / retry-permission cleared
	CHECK_EQ(gpuvm::invReq(1), 0x00F80002u);
	CHECK_EQ(gpuvm::invReq(5) & 1u, 0u);   // no VMID 0 bit
	CHECK_EQ(gpuvm::kShMemBases, 0x20001000u);
	CHECK_EQ(gpuvm::kShMemConfig, gfx11cp::kShMemConfigVmid0);
}

// ---- queue retirement + ring wrap through gfx11cp::commit -----------------------------------------------------
struct RingSim {
	std::vector<uint32_t> ring = std::vector<uint32_t>(cplayout::kRingSize / 4, 0);
	uint64_t shadow = 0;
	uint32_t doorbells = 0;
	uint64_t lastDb = 0;
	uint64_t rptr = 0;   // CP consumed (dwords, monotonic)
};
static bool rsWrite(void *ctx, uint64_t off, const void *src, uint32_t len)
{
	RingSim *r = static_cast<RingSim *>(ctx);
	if (off >= cplayout::kKcq.ring && off + len <= cplayout::kKcq.ring + cplayout::kRingSize) {
		memcpy(reinterpret_cast<uint8_t *>(r->ring.data()) + (off - cplayout::kKcq.ring), src, len);
		return true;
	}
	if (off == cplayout::kKcq.wb + cplayout::kWbWptr && len == 8) {
		memcpy(&r->shadow, src, 8);
		return true;
	}
	return false;
}
static bool rsRead(void *, uint64_t, void *, uint32_t) { return false; }
static bool rsZero(void *, uint64_t, uint32_t) { return true; }
static bool rsDb(void *ctx, uint32_t, uint64_t v)
{
	RingSim *r = static_cast<RingSim *>(ctx);
	r->doorbells++;
	r->lastDb = v;
	return true;
}

static void testRingWrap()
{
	RingSim rs;
	gfx11cp::Mem m{&rs, rsWrite, rsRead, rsZero, rsDb};
	gfx11cp::Ring q{};
	q.name = "kcq";
	q.ringOff = cplayout::kKcq.ring;
	q.sizeBytes = cplayout::kRingSize;
	q.wbOff = cplayout::kKcq.wb;
	q.alignMask = 0xff;
	q.wptr = 768;   // the 017 boot tests left KCQ0 here (wptr 768 in the 017 report)
	gpuvm::Track t;
	gpuvm::trackInit(t, q.wptr);
	const uint32_t ringDw = cplayout::kRingSize / 4;
	uint64_t seq = 0, fence = 0;
	uint32_t refusedFull = 0, wraps = 0;
	gpuvm::Ib ib = {0x800100000000ull, 16};
	uint32_t buf[gpuvm::submissionDw(64)];
	std::map<uint64_t, uint64_t> endOf;
	for (int i = 0; i < 100; i++) {
		const uint32_t need = gpuvm::submissionDw(1);
		if (!gpuvm::trackHasSpace(t, q.wptr, need, 256, ringDw)) {
			refusedFull++;
			// the CP finishes the oldest two submissions; the RELEASE_MEM fence says so
			fence = t.fseq[(t.head + 1) % gpuvm::kHist];
			gpuvm::trackRetire(t, fence);
			CHECK(gpuvm::trackHasSpace(t, q.wptr, need, 256, ringDw));
		}
		const uint64_t s = ++seq;
		const uint32_t n = gpuvm::buildSubmission(buf, sizeof(buf) / 4, &ib, 1, 1, true, 0x8000000030ull, s);
		const uint64_t w0 = q.wptr;
		CHECK_EQ(gfx11cp::commit(q, m, buf, n), gfx11cp::kOk);
		if ((w0 % ringDw) + 256 > ringDw || (q.wptr % ringDw) < (w0 % ringDw)) wraps++;
		CHECK_EQ(q.wptr % 256, 0u);
		CHECK_EQ(rs.shadow, q.wptr);
		CHECK_EQ(rs.lastDb, q.wptr);
		// the packet landed at w0 modulo the ring
		CHECK_EQ(rs.ring[w0 % ringDw], 0xC0065800u);
		CHECK_EQ(rs.ring[(w0 + 8) % ringDw], 0xC0023F00u);
		CHECK_EQ(rs.ring[(w0 + 12) % ringDw], 0xC0064900u);
		gpuvm::trackPush(t, s, q.wptr);
		endOf[s] = q.wptr;
		// never more than ringDw - 256 dwords between the oldest unretired start and the new end
		CHECK(q.wptr - t.doneEnd <= ringDw - 256);
	}
	CHECK(refusedFull > 0);
	CHECK(wraps > 0);
	CHECK_EQ(rs.doorbells, 100u);
	// retirement arithmetic: everything up to the fence is retired, the global seqno caps it
	CHECK_EQ(gpuvm::trackRetiredUpTo(t, fence, seq), t.head == t.tail ? seq : t.fseq[t.head % gpuvm::kHist] - 1);
	gpuvm::trackRetire(t, seq);
	CHECK_EQ(t.head, t.tail);
	CHECK_EQ(t.doneEnd, q.wptr);
	CHECK_EQ(gpuvm::trackRetiredUpTo(t, seq, seq), seq);
	// history cap: 63 entries in flight at most
	gpuvm::Track h;
	gpuvm::trackInit(h, 0);
	for (uint32_t i = 0; i < 63; i++) gpuvm::trackPush(h, i + 1, 0);
	CHECK(!gpuvm::trackHasSpace(h, 0, 8, 256, 1u << 20));
	gpuvm::trackRetire(h, 1);
	CHECK(gpuvm::trackHasSpace(h, 0, 8, 256, 1u << 20));
	CHECK_EQ(gpuvm::trackRetiredUpTo(h, 1, 100), 1u);
	// task 029: the oldest entry in flight and its VMID (Linux job->vmid)
	{
		gpuvm::Track o;
		gpuvm::trackInit(o, 0);
		uint64_t sq = 0;
		uint32_t vm = 99;
		CHECK(!gpuvm::trackOldest(o, 0, &sq, &vm));
		CHECK_EQ(vm, 99u);
		gpuvm::trackPush(o, 10, 256, 3);
		gpuvm::trackPush(o, 12, 512, 5);
		gpuvm::trackPush(o, 13, 768);   // not recorded: 0
		CHECK(gpuvm::trackOldest(o, 9, &sq, &vm) && sq == 10 && vm == 3);
		CHECK(gpuvm::trackOldest(o, 10, &sq, &vm) && sq == 12 && vm == 5);   // fence 10: entry 10 done
		CHECK(gpuvm::trackOldest(o, 11, &sq, &vm) && sq == 12 && vm == 5);
		CHECK(gpuvm::trackOldest(o, 12, &sq, &vm) && sq == 13 && vm == 0);
		CHECK(!gpuvm::trackOldest(o, 13, &sq, &vm));
		CHECK(gpuvm::trackOldest(o, 11, nullptr, nullptr));
		// it agrees with trackRetiredUpTo: the oldest in flight is retired + 1
		CHECK_EQ(gpuvm::trackRetiredUpTo(o, 10, 13), 11u);
		gpuvm::trackRetire(o, 12);
		CHECK(gpuvm::trackOldest(o, 0, &sq, &vm) && sq == 13);   // retired entries are gone even for an old fence
		// wrap: 200 pushes through the 64-entry history keep the VMID of each slot
		gpuvm::Track w;
		gpuvm::trackInit(w, 0);
		for (uint64_t i = 1; i <= 200; i++) {
			gpuvm::trackPush(w, i, i * 256, (uint32_t)(i % 7) + 1);
			if (i > 40) gpuvm::trackRetire(w, i - 40);
			CHECK(gpuvm::trackOldest(w, i > 40 ? i - 40 : 0, &sq, &vm));
			CHECK_EQ(sq, i > 40 ? i - 39 : 1);
			CHECK_EQ(vm, (uint32_t)(sq % 7) + 1);
		}
	}
	CHECK_EQ(gpuvm::padTo(768, 24, 256), 232u);
	CHECK_EQ(gpuvm::padTo(1024, 256, 256), 0u);
}

// ---- task 039: MMIO reads of one user submission ----------------------------------------------------------------
// The kext's vramWrite (amd/vram_write.hpp) and commit() over a model of the write path: stores sit in the WC / HDP
// buffers until a flush; a flush is one non-posted read, an indirect read is one per dword.
struct BusSim {
	std::map<uint64_t, uint32_t> vram, pending;
	bool verify = false;
	uint32_t reads = 0, doorbells = 0;
	uint64_t dropOff = ~0ull;      // this store never arrives
	bool shadowEarly = false;      // the wptr shadow was stored while ring stores were unflushed
	bool doorbellEarly = false;    // the doorbell rang with anything unflushed
	void store32(uint64_t off, uint32_t v)
	{
		if (off == cplayout::kKcq.wb + cplayout::kWbWptr && !pending.empty()) shadowEarly = true;
		if (off != dropOff) pending[off] = v;
	}
	void flush()
	{
		for (auto &p : pending) vram[p.first] = p.second;
		pending.clear();
		reads++;
	}
	bool read(uint64_t off, uint32_t *dst, uint32_t bytes)
	{
		for (uint32_t i = 0; i < bytes / 4; i++, reads++) dst[i] = vram.count(off + 4 * i) ? vram[off + 4 * i] : 0;
		return true;
	}
};
static bool bsWrite(void *ctx, uint64_t off, const void *src, uint32_t len)
{
	BusSim *b = static_cast<BusSim *>(ctx);
	if (cplayout::checkCpuWrite(off, len, 0x40000000ull) != cplayout::kWinOk || !cplayout::inArena(off, len)) return false;
	return vramwr::write(*b, off, src, len, b->verify, nullptr) == vramwr::kOk;
}
static bool bsDb(void *ctx, uint32_t, uint64_t)
{
	BusSim *b = static_cast<BusSim *>(ctx);
	b->flush();   // doorbellWrite: wcFence + hdpFlush, then the store
	b->doorbells++;
	if (!b->pending.empty()) b->doorbellEarly = true;
	return true;
}
static void bsFlush(void *ctx) { static_cast<BusSim *>(ctx)->flush(); }

static void testSubmitReads()
{
	std::map<uint64_t, uint32_t> image[2];
	for (int verify = 0; verify < 2; verify++)
		for (uint32_t n : {1u, 2u, 4u, 64u}) {
			BusSim b;
			b.verify = verify;
			gfx11cp::Mem m{&b, bsWrite, rsRead, rsZero, bsDb, verify ? nullptr : bsFlush};
			gfx11cp::Ring q{};
			q.ringOff = cplayout::kKcq.ring;
			q.sizeBytes = cplayout::kRingSize;
			q.wbOff = cplayout::kKcq.wb;
			q.alignMask = 0xff;
			q.wptr = cplayout::kRingSize / 4 - 256 + 2048;   // the last 256 dwords: n = 64 wraps
			gpuvm::Ib ib[64];
			for (uint32_t i = 0; i < n; i++) ib[i] = {0x800100000000ull + i * 0x1000, 16};
			uint32_t buf[gpuvm::submissionDw(64)];
			const uint32_t k = gpuvm::buildSubmission(buf, gpuvm::submissionDw(64), ib, n, 1, true, 0x8000000030ull, 7);
			b.flush();   // uvmSubmit: the client's IBs out through the HDP
			CHECK_EQ(gfx11cp::commit(q, m, buf, k), gfx11cp::kOk);
			CHECK_EQ(b.doorbells, 1u);
			CHECK(!b.shadowEarly);
			CHECK(!b.doorbellEarly);
			if (verify && n <= 4) CHECK_EQ(b.reads, 523u + 1u);   // 523 in commit() + the flush before it
			if (!verify) CHECK_EQ(b.reads, 3u);
			if (n == 4) image[verify] = b.vram;
		}
	CHECK(!image[0].empty());
	CHECK(image[0] == image[1]);   // the same VRAM contents either way
	// the read-back still catches a lost store; the range checks hold in both modes
	const uint32_t w[3] = {1, 2, 3};
	for (int verify = 0; verify < 2; verify++) {
		BusSim b;
		b.verify = verify;
		CHECK(!bsWrite(&b, 0x01000000ull, w, 12));   // TMR
		CHECK(!bsWrite(&b, 0x1000, w, 12));          // [0, 2 MiB)
		CHECK(!bsWrite(&b, cplayout::kArenaHi - 4, w, 12));
		CHECK(b.pending.empty() && b.vram.empty());
		b.dropOff = cplayout::kKcq.ring + 4;
		CHECK_EQ(bsWrite(&b, cplayout::kKcq.ring, w, 12), !verify);
	}
	// a tail of 1..3 bytes is zero-extended
	BusSim t;
	const uint8_t bytes[6] = {1, 2, 3, 4, 5, 6};
	CHECK_EQ(vramwr::write(t, 0x100, bytes, 6, true, nullptr), vramwr::kOk);
	CHECK_EQ(t.vram[0x100], 0x04030201u);
	CHECK_EQ(t.vram[0x104], 0x0605u);
}

// ---- task 039: retirement without the lock ----------------------------------------------------------------------
static void testRetiredView()
{
	using namespace gpuvm;
	Track kcq, kgq, vcn;
	trackInit(kcq, 768);
	trackInit(kgq, 0);
	trackInit(vcn, 0);
	const Track *const tr[3] = {&kcq, &kgq, &vcn};
	uint32_t ver = 0;
	uint64_t g = 0, out = 99;
	uint64_t f[3] = {0, 0, 0};
	bool have[3] = {false, false, false};
	CHECK_EQ(trackRetiredView(&ver, &g, tr, f, have, 3, &out), kViewOk);
	CHECK_EQ(out, 0u);
	auto push = [&](Track &t, uint64_t end) {
		trackWriteBegin(&ver);
		g++;
		trackPush(t, g, end);
		trackWriteEnd(&ver);
	};
	push(kcq, 1024);   // 1
	push(kcq, 1280);   // 2
	CHECK_EQ(trackRetiredView(&ver, &g, tr, f, have, 3, &out), kViewAgain);   // busy, its fence not read
	have[0] = true;
	// KGQ0 and VCN never submitted: their fence 0 does not hold `retired` at 0
	f[0] = 2;
	CHECK_EQ(trackRetiredView(&ver, &g, tr, f, have, 3, &out), kViewOk);
	CHECK_EQ(out, 2u);
	f[0] = 1;
	CHECK_EQ(trackRetiredView(&ver, &g, tr, f, have, 3, &out), kViewOk);
	CHECK_EQ(out, 1u);
	push(kgq, 256);    // 3
	push(vcn, 64);     // 4
	push(kcq, 1536);   // 5
	have[1] = have[2] = true;
	struct { uint64_t a, b, c, want; } cases[] = {{0, 0, 0, 0}, {5, 0, 0, 2}, {5, 3, 0, 3}, {5, 3, 4, 5}, {2, 3, 4, 4},
	                                              {1, 3, 4, 1}, {5, 0, 4, 2}, {6, 3, 4, 5}};
	for (auto &c : cases) {
		f[0] = c.a; f[1] = c.b; f[2] = c.c;
		CHECK_EQ(trackRetiredView(&ver, &g, tr, f, have, 3, &out), kViewOk);
		CHECK_EQ(out, c.want);
		uint64_t locked = g;   // uvmRetiredLocked's minimum
		for (int q = 0; q < 3; q++) locked = std::min(locked, trackRetiredUpTo(*tr[q], f[q], g));
		CHECK_EQ(out, locked);
	}
	// a queue that went idle again (its stale fence is far behind) does not count
	trackRetire(kgq, 3);
	CHECK(!trackBusy(kgq));
	f[0] = 5; f[1] = 0; f[2] = 4; have[1] = false;
	CHECK_EQ(trackRetiredView(&ver, &g, tr, f, have, 3, &out), kViewOk);
	CHECK_EQ(out, 5u);
	// a failed PCIe read (~0) must not retire everything; an idle queue's is not looked at
	out = 77;
	f[0] = ~0ull;
	CHECK_EQ(trackRetiredView(&ver, &g, tr, f, have, 3, &out), kViewBadFence);
	CHECK_EQ(out, 77u);
	CHECK(fencePlausible(6, 5) && !fencePlausible(7, 5));
	f[0] = 5; f[1] = ~0ull;
	CHECK_EQ(trackRetiredView(&ver, &g, tr, f, have, 3, &out), kViewOk);
	// a writer in the middle
	trackWriteBegin(&ver);
	CHECK_EQ(trackRetiredView(&ver, &g, tr, f, have, 3, &out), kViewAgain);
	trackWriteEnd(&ver);
	CHECK_EQ(trackRetiredView(&ver, &g, tr, f, have, 3, &out), kViewOk);
}

// One submitter (gpuLock_), one GPU per queue, two readers: a seqno reported retired has finished on every queue.
static void testRetiredRace()
{
	using namespace gpuvm;
	constexpr uint64_t kN = 60000;
	static Track t[2];
	trackInit(t[0], 0);
	trackInit(t[1], 0);
	static uint64_t fence[2];
	static std::vector<uint8_t> done(kN + 1, 0);
	static uint64_t emitted[2];   // newest seqno handed to each queue's GPU, as the doorbell
	uint64_t g = 0;
	uint32_t ver = 0;
	bool stop = false;
	const Track *const tr[2] = {&t[0], &t[1]};
	// queue 1 gets every third seqno
	auto qOf = [](uint64_t s) { return s % 3 == 0 ? 1 : 0; };
	auto gpu = [&](int q) {
		for (uint64_t s = 1; s <= kN; s++) {
			if (qOf(s) != q) continue;
			while (__atomic_load_n(&emitted[q], __ATOMIC_ACQUIRE) < s) std::this_thread::yield();
			__atomic_store_n(&done[s], 1, __ATOMIC_RELEASE);
			__atomic_store_n(&fence[q], s, __ATOMIC_RELEASE);
		}
	};
	uint64_t bad[2] = {0, 0}, ok[2] = {0, 0}, implausible[2] = {0, 0};
	auto reader = [&](int id) {
		uint64_t checked = 0;
		while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
			uint64_t f[2] = {0, 0}, r = 0;
			bool have[2] = {false, false};
			for (int q = 0; q < 2; q++)
				if (trackBusy(*tr[q])) { f[q] = __atomic_load_n(&fence[q], __ATOMIC_ACQUIRE); have[q] = true; }
			const RetireView v = trackRetiredView(&ver, &g, tr, f, have, 2, &r);
			if (v == kViewBadFence) implausible[id]++;
			if (v != kViewOk) { std::this_thread::yield(); continue; }
			ok[id]++;
			for (; checked < r; checked++)
				if (!__atomic_load_n(&done[checked + 1], __ATOMIC_ACQUIRE)) bad[id]++;
		}
	};
	std::thread g0(gpu, 0), g1(gpu, 1), r0(reader, 0), r1(reader, 1);
	for (uint64_t s = 1; s <= kN; s++) {
		const int q = qOf(s);
		for (;;) {
			const uint64_t f = __atomic_load_n(&fence[q], __ATOMIC_ACQUIRE);
			trackWriteBegin(&ver);
			trackRetire(t[q], f);
			trackWriteEnd(&ver);
			if (t[q].tail - t[q].head < 7) break;   // the 2048-dword ring holds 7 submissions
			std::this_thread::yield();
		}
		__atomic_store_n(&emitted[q], s, __ATOMIC_RELEASE);   // the doorbell comes before the bookkeeping, as in uvmSubmit
		trackWriteBegin(&ver);
		__atomic_store_n(&g, s, __ATOMIC_RELAXED);
		trackPush(t[q], s, s * 256);
		trackWriteEnd(&ver);
	}
	g0.join();
	g1.join();
	__atomic_store_n(&stop, true, __ATOMIC_RELEASE);
	r0.join();
	r1.join();
	CHECK_EQ(bad[0] + bad[1], 0u);
	CHECK_EQ(implausible[0] + implausible[1], 0u);
	CHECK(ok[0] + ok[1] > 0);
	uint64_t r = 0;
	const bool have[2] = {true, true};
	CHECK_EQ(trackRetiredView(&ver, &g, tr, fence, have, 2, &r), kViewOk);
	CHECK_EQ(r, kN);
	std::printf("  retired race: %llu views, %llu early\n", (unsigned long long)(ok[0] + ok[1]),
	            (unsigned long long)(bad[0] + bad[1]));
}

static void testVmidLru()
{
	gpuvm::HwVmid hv[gpuvm::kNumVmids] = {};
	// free first, in order
	CHECK_EQ(gpuvm::pickVmid(hv, gpuvm::kNumVmids, 0), 0);
	for (uint32_t i = 0; i < gpuvm::kNumVmids; i++) {
		const int p = gpuvm::pickVmid(hv, gpuvm::kNumVmids, 0);
		CHECK_EQ(p, (int)i);
		hv[p] = gpuvm::HwVmid{i + 1, 100 + i, 10 + i};
	}
	// all busy, nothing retired: none
	CHECK_EQ(gpuvm::pickVmid(hv, gpuvm::kNumVmids, 99), -1);
	// only VMID slot 3 retired (lastSeq 103): that one, even if not least recently used
	CHECK_EQ(gpuvm::pickVmid(hv, gpuvm::kNumVmids, 103), 0);   // slots 0..3 retired: LRU = slot 0
	hv[0].lastUse = 50;
	CHECK_EQ(gpuvm::pickVmid(hv, gpuvm::kNumVmids, 103), 1);   // slot 1 now least recently used among retired
	hv[1].lastSeq = 500;
	hv[2].lastSeq = 500;
	CHECK_EQ(gpuvm::pickVmid(hv, gpuvm::kNumVmids, 103), 3);   // never an unretired one
	hv[5].ctx = 0;
	CHECK_EQ(gpuvm::pickVmid(hv, gpuvm::kNumVmids, 0), 5);     // a free one beats any LRU
	// hardware VMIDs 1..7, never 0 or MES's 8..15
	CHECK_EQ(gpuvm::kFirstVmid, 1u);
	CHECK_EQ(gpuvm::kFirstVmid + gpuvm::kNumVmids - 1, 7u);
}

static void testGranules()
{
	static gpuvm::Granules g;
	gpuvm::granInit(g);
	const int32_t a = gpuvm::granAlloc(g, 1), b = gpuvm::granAlloc(g, 16), c = gpuvm::granAlloc(g, 2);
	CHECK_EQ(a, 0);
	CHECK_EQ(b, 1);
	CHECK_EQ(c, 17);
	CHECK_EQ(g.used, 19u);
	CHECK(gpuvm::granFree(g, (uint32_t)b, 16));
	CHECK(!gpuvm::granFree(g, (uint32_t)b, 16));   // double free refused
	CHECK(!gpuvm::granFree(g, 17, 3));             // granule 19 never allocated
	CHECK_EQ(gpuvm::granAlloc(g, 8), 1);           // first fit into the hole
	CHECK_EQ(gpuvm::granAlloc(g, 9), 19);          // too big for the remaining hole (8)
	CHECK_EQ(g.highWater, 20u);   // most granules in use at once
	CHECK_EQ(gpuvm::granAlloc(g, gpuvm::kBoGranules), -1);
	CHECK_EQ(gpuvm::granAlloc(g, 0), -1);
	CHECK(!gpuvm::granFree(g, gpuvm::kBoGranules - 1, 2));
	// fill everything, then nothing more
	gpuvm::granInit(g);
	CHECK_EQ(gpuvm::granAlloc(g, gpuvm::kBoGranules), 0);
	CHECK_EQ(gpuvm::granAlloc(g, 1), -1);
	CHECK(gpuvm::granFree(g, 0, gpuvm::kBoGranules));
	CHECK_EQ(g.used, 0u);
	// every granule lies in the BO pool and none touches the refused ranges
	for (uint32_t i = 0; i < gpuvm::kBoGranules; i++) {
		const uint64_t off = gpuvm::granOff(i);
		if (!gpuvm::inBoPool(off, gpuvm::kBoGranule) || !gpuvm::poolRangeSafe(off, gpuvm::kBoGranule) ||
		    cplayout::checkCpuWrite(off, gpuvm::kBoGranule, 0x40000000ull, true) != cplayout::kWinOk) {
			CHECK(false);
			break;
		}
	}
	CHECK_EQ(gpuvm::granOff(gpuvm::kBoGranules - 1) + gpuvm::kBoGranule, gpuvm::kBoPoolHi);
	CHECK_EQ(gpuvm::granCount(1), 1u);
	CHECK_EQ(gpuvm::granCount(0x10001), 2u);
}

// answer 018-2 Option A values (gfxhub_v3_0_init_tlb_regs / init_cache_regs / disable_identity_aperture)
static void testHubEnable()
{
	using namespace gpuvm;
	CHECK_EQ(hubTlbCntl(0x00000501u), 0x00001859u);            // from the reset default seen live
	CHECK_EQ(hubTlbCntl(0x00001859u), 0x00001859u);            // idempotent
	CHECK_EQ(hubTlbCntl(0xFFFFFFFFu) & 0x3FFFu, 0x0000185Fu);  // named fields forced; reserved bits 1-2 kept (RMW)
	CHECK_EQ(hubTlbCntl(0xFFFFFFFFu) >> 14, 0xFFFFFFFFu >> 14);
	CHECK_EQ(hubL2Cntl(0x00080602u, true), 0x00080E01u);
	CHECK_EQ(hubL2Cntl(0x00080E01u, true), 0x00080E01u);
	CHECK_EQ(hubL2Cntl(0x00080602u, false) & kL2PageOutSys, 0u);
	CHECK_EQ(hubL2Cntl(0xFFFFFFFFu, true) & 0x03E40103u, 0x00000001u);   // FRAG, PDE0_TAG, FAULT_CLASS, ID_FRAG cleared
	CHECK_EQ(kL2Cntl3, 0x80130009u);
	CHECK_EQ(kL2Cntl4, 0x00000001u);
	CHECK_EQ(kL2Cntl5, 0x00003fe0u);
	CHECK_EQ(kL2Cntl2Invalidate, 3u);
	CHECK_EQ(kIdentityValue[0], 0xFFFFFFFFu);
	CHECK_EQ(kIdentityValue[1], 0xFu);
	// the system-aperture default page sits in the arena, CPU-writable, outside every refused range
	CHECK_EQ(cplayout::checkCpuWrite(cplayout::kSysDefaultPage, cplayout::kPage, 0x40000000ull), cplayout::kWinOk);
	CHECK(cplayout::inArena(cplayout::kSysDefaultPage, cplayout::kPage));
	CHECK(cplayout::kSysDefaultPage >= cplayout::kUsedHi);
	CHECK((cplayout::kSysDefaultPage >> 12) != 0);
	// the guard fence packet (VMID 0, RELEASE_MEM only) as the 017 builder makes it
	uint32_t a[8], b[8];
	CHECK_EQ(gpuvm::buildReleaseMemFence(a, 0x8004022030ull, 0x6A7D0001ull), 8u);
	gfx11cp::buildReleaseMem64(b, 0x8004022030ull, 0x6A7D0001ull, false);
	for (int i = 0; i < 8; i++) CHECK_EQ(a[i], b[i]);
}

static void testAbi()
{
	CHECK_EQ(PHXN_UC_TYPE, 0x4E34384Eu);
	CHECK_EQ(PHXN_ABI_VERSION, 1u);
	CHECK_EQ(PHXN_ABI_MINOR, 12u);
	CHECK_EQ(PHXN_SEL_HELLO, 0);
	CHECK_EQ(PHXN_SEL_WAITSEQ, 8);
	CHECK_EQ(sizeof(phxn_gem_create_in), 32u);
	CHECK_EQ(sizeof(phxn_gem_va), 64u);
	CHECK_EQ(sizeof(phxn_ctx), 16u);
	CHECK_EQ(sizeof(phxn_cs_ib), 32u);
	CHECK_EQ(sizeof(phxn_cs_in), 32u);
	CHECK_EQ(sizeof(phxn_info), 192u);
	CHECK_EQ(offsetof(phxn_gem_va, va_address), 16u);
	CHECK_EQ(offsetof(phxn_gem_va, input_fence_syncobj_handles), 56u);
	CHECK_EQ(offsetof(phxn_cs_ib, va_start), 8u);
	CHECK_EQ(offsetof(phxn_cs_ib, ip_type), 20u);
	CHECK_EQ(offsetof(phxn_cs_in, fence_offset), 20u);
	CHECK_EQ(offsetof(phxn_info, gb_addr_config), 16u);
	CHECK_EQ(offsetof(phxn_info, vram_vis_total), 32u);
	CHECK_EQ(offsetof(phxn_info, seq_emitted), 104u);   // = Vermilion PhxNativeABI.h
	CHECK_EQ(offsetof(phxn_info, va_low_first), 120u);
	CHECK_EQ(offsetof(phxn_info, max_bos), 152u);
	CHECK_EQ(offsetof(phxn_info, reserved), 160u);
	CHECK_EQ(PHX_AMDGPU_VM_PAGE_EXECUTABLE, gpuvm::kVmPageExecutable);
	CHECK_EQ(PHX_AMDGPU_VM_PAGE_READABLE, gpuvm::kVmPageReadable);
	CHECK_EQ(PHX_AMDGPU_VM_PAGE_WRITEABLE, gpuvm::kVmPageWriteable);
	CHECK_EQ(PHX_AMDGPU_VM_PAGE_PRT, gpuvm::kVmPagePrt);
	CHECK_EQ(gpuvm::kVaLowFirst, 0x10000u);
	CHECK_EQ(gpuvm::kVaHighFirst, 0xFFFF800000000000ull);
	// SUBMIT struct size bounds: 32 + 32 * n, n 1..64
	CHECK_EQ(sizeof(phxn_cs_in) + sizeof(phxn_cs_ib) * PHXN_MAX_IBS, 32u + 32u * 64u);
}

// ---- register locals vs the upstream header --------------------------------------------------------------------
static void testRegs(const char *hdr)
{
	using namespace gpuvm;
	for (uint32_t v = kFirstVmid; v < kFirstVmid + kNumVmids; v++) {
		const VmidRegs l = vmidLocals(v);
		CHECK_EQ(l.cntl + kGoldenGcBase0, 0x28E8u + v);
		CHECK_EQ(l.baseLo + kGoldenGcBase0, 0x2953u + 2 * v);
		CHECK_EQ(l.startLo + kGoldenGcBase0, 0x2973u + 2 * v);
		CHECK_EQ(l.endLo + kGoldenGcBase0, 0x2993u + 2 * v);
	}
	CHECK_EQ(regs::kVmRegDefs[0].expectDword, 0x291Cu);   // Vermilion kRegInvEng17Req
	CHECK_EQ(regs::kVmRegDefs[2].expectDword, 0x292Eu);   // kRegInvEng17Ack
	for (unsigned i = 0; i < regs::kVmRegCount; i++)
		CHECK_EQ(regs::kVmRegDefs[i].expectDword,
		         regs::kVmRegDefs[i].local + (regs::kVmRegDefs[i].seg ? kGoldenGcBase1 : kGoldenGcBase0));
	FILE *f = hdr ? fopen(hdr, "r") : nullptr;
	if (!f) {
		std::printf("test_vm: NOTE %s not found: upstream offset cross-check skipped\n", hdr ? hdr : "(none)");
		return;
	}
	std::map<std::string, unsigned long> def;
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		char name[256];
		unsigned long v;
		if (sscanf(line, "#define reg%255s %li", name, (long *)&v) == 2) def[name] = v;
	}
	fclose(f);
	auto want = [&](const std::string &n, uint32_t local, uint32_t seg) {
		const bool have = def.count(n) && def.count(n + "_BASE_IDX");
		if (!have) {
			std::printf("FAIL upstream header lacks reg%s\n", n.c_str());
			g_fail++;
			return;
		}
		CHECK_EQ(def[n], local);
		CHECK_EQ(def[n + "_BASE_IDX"], seg);
	};
	for (uint32_t v = kFirstVmid; v < kFirstVmid + kNumVmids; v++) {
		const VmidRegs l = vmidLocals(v);
		const std::string p = "GCVM_CONTEXT" + std::to_string(v);
		want(p + "_CNTL", l.cntl, 0);
		want(p + "_PAGE_TABLE_BASE_ADDR_LO32", l.baseLo, 0);
		want(p + "_PAGE_TABLE_BASE_ADDR_HI32", l.baseHi, 0);
		want(p + "_PAGE_TABLE_START_ADDR_LO32", l.startLo, 0);
		want(p + "_PAGE_TABLE_START_ADDR_HI32", l.startHi, 0);
		want(p + "_PAGE_TABLE_END_ADDR_LO32", l.endLo, 0);
		want(p + "_PAGE_TABLE_END_ADDR_HI32", l.endHi, 0);
	}
	for (uint32_t e = 0; e < kInvEngines; e++) {
		want("GCVM_INVALIDATE_ENG" + std::to_string(e) + "_ADDR_RANGE_LO32", engRangeLocal(e, false), 0);
		want("GCVM_INVALIDATE_ENG" + std::to_string(e) + "_ADDR_RANGE_HI32", engRangeLocal(e, true), 0);
	}
	for (unsigned i = 0; i < regs::kVmRegCount; i++)
		want(regs::kVmRegDefs[i].name, regs::kVmRegDefs[i].local, regs::kVmRegDefs[i].seg);
	want("SH_MEM_CONFIG", 0x09e4, 1);
	for (unsigned i = 0; i < regs::kDiagRegCount; i++)
		want(regs::kDiagRegDefs[i].name, regs::kDiagRegDefs[i].local, regs::kDiagRegDefs[i].seg);
	const char *idn[kIdentityRegs] = {"GCVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32",
	                                  "GCVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_HI32",
	                                  "GCVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_LO32",
	                                  "GCVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_HI32",
	                                  "GCVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_LO32",
	                                  "GCVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_HI32"};
	for (uint32_t i = 0; i < kIdentityRegs; i++) want(idn[i], kIdentityLocal0 + i, 0);
	want("GCVM_L2_PROTECTION_FAULT_STATUS", 0x15c8, 0);
	for (unsigned i = 0; i < regs::kHarvestRegCount; i++)
		want(regs::kHarvestRegDefs[i].name, regs::kHarvestRegDefs[i].local, regs::kHarvestRegDefs[i].seg);
}

// Task 019: SMUIO GOLDEN_TSC (smuio_13_0_6_offset.h, the header gfx_v11_0.c includes) and the non-privileged window.
static void testTsc(const char *hdr)
{
	using namespace gpuvm;
	constexpr uint32_t kGoldenSmuioBase1 = 0x16A00;   // golden-dump ip_discovery die/0/4/0/base_addr[1]
	for (unsigned i = 0; i < regs::kHarvestRegCount; i++)
		CHECK_EQ(regs::kHarvestRegDefs[i].expectDword,
		         regs::kHarvestRegDefs[i].local + (regs::kHarvestRegDefs[i].seg ? kGoldenGcBase1 : kGoldenGcBase0));
	CHECK_EQ(regs::kTscRegCount, 2u);
	for (unsigned i = 0; i < regs::kTscRegCount; i++) {
		CHECK_EQ(regs::kTscRegDefs[i].hwId, (uint16_t)4 /* SMUIO_HWID */);
		CHECK_EQ(regs::kTscRegDefs[i].seg, 1u);
		CHECK_EQ(regs::kTscRegDefs[i].expectDword, regs::kTscRegDefs[i].local + kGoldenSmuioBase1);
	}
	const uint32_t up = regs::kTscRegDefs[0].expectDword;
	CHECK_EQ(up, 0x16A2Du);
	CHECK_EQ(regs::kTscRegDefs[1].expectDword, 0x16A2Eu);
	// window: allowed
	CHECK(tscWindow(up, up, 1));
	CHECK(tscWindow(up, up, 2));
	CHECK(tscWindow(up, up + 1, 1));
	// refused: boundaries, counts, unresolved
	CHECK(!tscWindow(up, up - 1, 1));
	CHECK(!tscWindow(up, up - 1, 2));
	CHECK(!tscWindow(up, up + 2, 1));
	CHECK(!tscWindow(up, up + 1, 2));
	CHECK(!tscWindow(up, up, 3));
	CHECK(!tscWindow(up, up, 0));
	CHECK(!tscWindow(up, up, 16));
	CHECK(!tscWindow(0, up, 1));
	CHECK(!tscWindow(0, 0, 1));
	CHECK(!tscWindow(up, 0xFFFFFFFFull, 2));
	CHECK(!tscWindow(up, 0x0263E, 1));   // GB_ADDR_CONFIG stays admin-only
	FILE *f = hdr ? fopen(hdr, "r") : nullptr;
	if (!f) {
		std::printf("FAIL smuio_13_0_6_offset.h not found (%s)\n", hdr ? hdr : "(none)");
		g_fail++;
		return;
	}
	std::map<std::string, unsigned long> def;
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		char name[256];
		unsigned long v;
		if (sscanf(line, "#define reg%255s %li", name, (long *)&v) == 2) def[name] = v;
	}
	fclose(f);
	for (unsigned i = 0; i < regs::kTscRegCount; i++) {
		const std::string n = regs::kTscRegDefs[i].name;
		CHECK(def.count(n) && def.count(n + "_BASE_IDX"));
		CHECK_EQ(def[n], regs::kTscRegDefs[i].local);
		CHECK_EQ(def[n + "_BASE_IDX"], regs::kTscRegDefs[i].seg);
	}
}

// ---- task 021: selector 21 BO_IMPORT_HOST checks, pin accounting, deferred release order, NMXAccel claim gate ----
static void testFbSlice()
{
	using namespace rdna3::cplayout;
	const uint64_t bar = 0x40000000ull, M = gpuvm::kMiB;
	// partition: [0,2) [2,16) [16,64) TMR [64,80) arena [80,144) PT [144,976) BO [976,1024) FB, contiguous, no overlap
	const uint64_t edges[][2] = {{0, 2 * M}, {2 * M, 16 * M}, {16 * M, 64 * M}, {64 * M, 80 * M},
	                             {gpuvm::kPtPoolLo, gpuvm::kPtPoolHi}, {gpuvm::kBoPoolLo, gpuvm::kBoPoolHi},
	                             {gpuvm::kFbLo, gpuvm::kFbHi}};
	for (size_t i = 0; i + 1 < sizeof edges / sizeof *edges; i++)
		CHECK_EQ(edges[i][1], edges[i + 1][0]);
	for (size_t i = 0; i < sizeof edges / sizeof *edges; i++)
		for (size_t j = i + 1; j < sizeof edges / sizeof *edges; j++)
			CHECK(!gpuvm::overlaps(edges[i][0], edges[i][1], edges[j][0], edges[j][1]));
	CHECK_EQ(gpuvm::kFbHi, bar);
	CHECK_EQ(gpuvm::kFbSize, 48 * M);
	CHECK_EQ(gpuvm::kBoPoolHi - gpuvm::kBoPoolLo, 832 * M);
	CHECK_EQ(gpuvm::kBoGranules, 13312u);
	CHECK_EQ(kFbLo, gpuvm::kFbLo);
	CHECK_EQ(kFbHi, gpuvm::kFbHi);
	CHECK_EQ(kBoPoolHi, gpuvm::kBoPoolHi);
	// 4K (3840 x 2160 x 4 = 33.2 MB) and 5120 x 1440 x 4 fit; 1080p's 7680-byte rows fit 4096 times over
	CHECK(3840ull * 2160 * 4 <= gpuvm::kFbSize && 5120ull * 1440 * 4 <= gpuvm::kFbSize && 1920ull * 1080 * 4 <= gpuvm::kFbSize);
	// CPU write window 5: only with pools, only fully inside, never straddling the BO pool or past BAR0
	CHECK_EQ(checkCpuWrite(kFbLo, kFbHi - kFbLo, bar, true), kWinOk);
	CHECK_EQ(checkCpuWrite(kFbLo, 4, bar, false), kWinOutside);
	CHECK_EQ(checkCpuWrite(kFbLo - 4, 8, bar, true), kWinOutside);
	CHECK_EQ(checkCpuWrite(kFbHi - 4, 8, bar, true), kWinOutside);
	CHECK_EQ(checkCpuWrite(kFbLo, kFbHi - kFbLo, bar - 4096, true), kWinBar);
	CHECK_EQ(checkCpuWrite(kForbidTmrLo, kFbHi - kForbidTmrLo, bar, true), kWinForbiddenTmr);
	CHECK(gpuvm::inFb(gpuvm::kFbLo, gpuvm::kFbSize) && !gpuvm::inFb(gpuvm::kFbLo - 4, 8) && !gpuvm::inFb(gpuvm::kFbHi - 4, 8));
	// never a BO: the granule allocator's last granule ends exactly at the slice
	CHECK_EQ(gpuvm::granOff(gpuvm::kBoGranules - 1) + gpuvm::kBoGranule, gpuvm::kFbLo);
	CHECK(!gpuvm::inBoPool(gpuvm::kFbLo, 4) && gpuvm::inBoPool(gpuvm::kFbLo - 4, 4));
	// FB_READ bounds
	const uint64_t fs = gpuvm::kFbSize, mx = gpuvm::kFbReadMax;
	CHECK(gpuvm::fbReadCheck(0, 4, fs) && gpuvm::fbReadCheck(fs - 4, 4, fs) && gpuvm::fbReadCheck(0, mx, fs));
	CHECK(gpuvm::fbReadCheck(fs - mx, mx, fs) && gpuvm::fbReadCheck(0, 1920 * 1080 * 4, fs));
	CHECK(!gpuvm::fbReadCheck(0, 0, fs) && !gpuvm::fbReadCheck(0, mx + 4, fs) && !gpuvm::fbReadCheck(fs, 4, fs));
	CHECK(!gpuvm::fbReadCheck(fs - 4, 8, fs) && !gpuvm::fbReadCheck(1, 4, fs) && !gpuvm::fbReadCheck(0, 6, fs));
	CHECK(!gpuvm::fbReadCheck(~0ull - 3, 4, fs) && !gpuvm::fbReadCheck(~0ull & ~3ull, 8, fs));
	CHECK(!gpuvm::fbReadCheck(0, 4, 0) && !gpuvm::fbReadCheck(0, 4, fs + 4));   // not published / larger than the slice
	// the slice is published only with a working user VM, a 1 GiB BAR0 and no -rdna3-nofb
	CHECK(gpuvm::fbSliceAllowed(true, bar, false));
	CHECK(!gpuvm::fbSliceAllowed(false, bar, false) && !gpuvm::fbSliceAllowed(true, bar, true) &&
	      !gpuvm::fbSliceAllowed(true, bar - 4096, false));
	// selector 99 sits outside N48N's numbering (0..30, SCANX 22..26)
	CHECK_EQ((int)RDNA3_SEL_FB_READ, 99);
	CHECK(RDNA3_SEL_FB_READ > 30 && RDNA3_SEL_FB_READ != PHXN_SEL_BOIMPORTHOST);
	// task 026: selector 98 (scanout status), beside it
	CHECK_EQ((int)RDNA3_SEL_SCANOUT, 98);
	CHECK(RDNA3_SEL_SCANOUT > 30 && RDNA3_SEL_SCANOUT != RDNA3_SEL_FB_READ);
}

static void testHostImport()
{
	using namespace gpuvm;
	const uint64_t va = 0x7f0000000000ull;
	CHECK_EQ(PHXN_SEL_BOIMPORTHOST, 21u);
	CHECK_EQ(PHXN_PLACED_HOST_IMPORT, 8u);
	CHECK_EQ(PHXN_PLACED_HOST_IMPORT & (PHXN_PLACED_CPU_MAPPABLE | PHXN_PLACED_ZEROED | PHXN_PLACED_HI_POOL), 0u);
	CHECK_EQ(hostImportCheck(va, 4096, 0, 0, 0, 0), kHostOk);
	// zero / map-at-import refused
	CHECK_EQ(hostImportCheck(0, 4096, 0, 0, 0, 0), kHostBadArgument);
	CHECK_EQ(hostImportCheck(va, 0, 0, 0, 0, 0), kHostBadArgument);
	CHECK_EQ(hostImportCheck(va, 4096, 1, 0, 0, 0), kHostBadArgument);
	CHECK_EQ(hostImportCheck(va, 4096, 0, 0x100000, 0, 0), kHostBadArgument);
	// alignment
	CHECK_EQ(hostImportCheck(va + 8, 4096, 0, 0, 0, 0), kHostBadArgument);
	CHECK_EQ(hostImportCheck(va, 4095, 0, 0, 0, 0), kHostBadArgument);
	CHECK_EQ(hostImportCheck(va, 4096 + 64, 0, 0, 0, 0), kHostBadArgument);
	// wrap and the user-VA top
	CHECK_EQ(hostImportCheck(0xFFFFFFFFFFFFF000ull, 0x2000, 0, 0, 0, 0), kHostBadArgument);
	CHECK_EQ(hostImportCheck(kUserVaTop - 0x1000, 0x1000, 0, 0, 0, 0), kHostOk);
	CHECK_EQ(hostImportCheck(kUserVaTop - 0x1000, 0x2000, 0, 0, 0, 0), kHostBadArgument);
	CHECK_EQ(hostImportCheck(0x0000800000000000ull, 0x1000, 0, 0, 0, 0), kHostBadArgument);   // kernel half
	// per-BO size: kGttMaxBo exactly is fine, one page more is refused (NoResources -> -ENOMEM)
	CHECK_EQ(hostImportCheck(0x100000000ull, kGttMaxBo, 0, 0, 0, 0), kHostOk);
	CHECK_EQ(hostImportCheck(0x100000000ull, kGttMaxBo + 4096, 0, 0, 0, 0), kHostNoResources);
	// per-client and global caps, exact fit
	CHECK_EQ(hostImportCheck(va, 4096, 0, 0, kHostPinCap - 4096, 0), kHostOk);
	CHECK_EQ(hostImportCheck(va, 8192, 0, 0, kHostPinCap - 4096, 0), kHostNoResources);
	CHECK_EQ(hostImportCheck(va, 4096, 0, 0, 0, kHostPinCap - 4096), kHostOk);
	CHECK_EQ(hostImportCheck(va, 8192, 0, 0, 0, kHostPinCap - 4096), kHostNoResources);
	CHECK_EQ(hostImportCheck(va, 4096, 0, 0, ~0ull - 100, 0), kHostNoResources);   // counter overflow
	static_assert(kHostPinCap == 1024ull << 20 && kGttMaxBo == 256ull << 20, "answer 021 D2 caps");

	// accounting model of the user client: host pins never touch the GTT counters
	const uint64_t gtt = 3 * 4096;
	uint64_t host = 0, global = 0;
	for (int i = 0; i < 4; i++) {
		CHECK_EQ(hostImportCheck(0x100000000ull, kGttMaxBo, 0, 0, host, global), kHostOk);
		host += kGttMaxBo;
		global += kGttMaxBo;
	}
	CHECK_EQ(host, kHostPinCap);
	CHECK_EQ(hostImportCheck(0x100000000ull, 4096, 0, 0, host, global), kHostNoResources);   // full
	CHECK_EQ(hostImportCheck(0x100000000ull, 4096, 0, 0, 0, global), kHostNoResources);      // other client, global full
	CHECK_EQ(gtt, 3u * 4096);
	for (int i = 0; i < 4; i++) { host -= kGttMaxBo; global -= kGttMaxBo; }
	CHECK_EQ(host, 0u);
	CHECK_EQ(global, 0u);

	// deferred release: BOFREE while the last submission is in flight keeps the BO (and its pins) until it retired
	CHECK(freeMustDefer(true, 9, 10));
	CHECK(!freeMustDefer(true, 10, 10));
	CHECK(!freeMustDefer(false, 0, 10));   // no VM context: nothing could have run
	CHECK(!deferredReady(10, 9));
	CHECK(deferredReady(10, 10));
	CHECK(deferredReady(10, 11));
	CHECK(!deferredReady(0, 99));          // not a deferred BO

	// release order on the simulated walker: host pages mapped SYSTEM|SNOOPED, unmap leaves no PTE before unpinning
	Sim s;
	vmt::Ctx c = newCtx(s);
	Env e = env(s);
	const uint64_t sg[4] = {0x5551000ull, 0x1230000ull, 0x77777000ull, 0x2000ull};
	bool noPage = false;
	const uint64_t gva = 0x800000ull;
	CHECK_EQ(vmt::map(e, c, gva, 0x4000, [&](uint64_t p) { return pteGtt(sg[p / 4096], 0xe); }, &noPage), 0x4000ull);
	for (int i = 0; i < 4; i++) {
		const uint64_t pte = gpuWalk(s, c.phys, gva + (uint64_t)i * 4096);
		CHECK_EQ(pte & kPteAddrMask, sg[i]);
		CHECK_EQ(pte & 0xFFF, 0x77u);
	}
	vmt::unmap(e, c, gva, 0x4000);
	for (int i = 0; i < 4; i++) CHECK_EQ(gpuWalk(s, c.phys, gva + (uint64_t)i * 4096), 0u);

	// NMXAccel hand-off gate (-rdna3-noaccel, implied by -rdna3-novm / -rdna3-nouc; -rdna3-nocp -> uvmOk false)
	CHECK(accelClaimAllowed(true, false, false, false));
	CHECK(!accelClaimAllowed(false, false, false, false));
	CHECK(!accelClaimAllowed(true, true, false, false));
	CHECK(!accelClaimAllowed(true, false, true, false));
	CHECK(!accelClaimAllowed(true, false, false, true));
	for (int m = 0; m < 16; m++)
		CHECK_EQ(accelClaimAllowed(m & 1, m & 2, m & 4, m & 8), m == 1);
}

// Task 033: 96 VM contexts in one PT pool, each with a root and a mapping; freed the kext's way (tables zeroed, shadow
// reset) and reused without taking new chunks
static void testCtx96()
{
	constexpr uint32_t kCtx = 96;
	static_assert(kCtx * 4 <= gpuvm::kPtChunks, "the kext's static_assert");
	Sim s;
	Env e = env(s);
	static vmt::Ctx c[kCtx];
	bool noPage = false;
	const uint64_t va = 0x800100000000ull;
	for (uint32_t i = 0; i < kCtx; i++) {
		c[i] = newCtx(s);
		const uint64_t bo = gpuvm::kBoPoolLo + (uint64_t)i * 0x10000;
		CHECK_EQ(vmt::map(e, c[i], va, 0x2000, [&](uint64_t p) { return gpuvm::pteVram(bo + p, 0xe); }, &noPage), 0x2000ull);
	}
	CHECK_EQ(s.next, kCtx);   // one chunk each: root + 3 directories / leaf fit its first 16 tables
	uint32_t distinctRoots = 0;
	for (uint32_t i = 0; i < kCtx; i++) {
		CHECK_EQ(gpuWalk(s, c[i].phys, va + 0x1000), gpuvm::pteVram(gpuvm::kBoPoolLo + (uint64_t)i * 0x10000 + 0x1000, 0xe));
		distinctRoots += (i == 0 || c[i].phys != c[i - 1].phys) ? 1u : 0u;
		const vmt::Census z = vmt::census(e, c[i], 0);
		CHECK_EQ(z.dirs + z.leaves, c[i].used);
		CHECK_EQ(z.livePtes, 2u);   // leaf PTEs
	}
	CHECK_EQ(distinctRoots, kCtx);
	// free all (RDNA3Graphics::uvmCtxFree): zero the used tables, reset the shadow, used = 1
	for (uint32_t i = 0; i < kCtx; i++) {
		for (uint32_t t = 0; t < c[i].used; t++) memset(c[i].chunk[0] + (size_t)t * 4096, 0, 4096);
		vmt::reset(e, c[i]);
		c[i].used = 1;
		c[i].busy = false;
		CHECK_EQ(gpuWalk(s, c[i].phys, va), 0u);
	}
	// reuse every slot with a different mapping: no new chunk, every walk sees only its own tables
	for (uint32_t i = 0; i < kCtx; i++) {
		c[i].busy = true;
		vmt::reset(e, c[i]);
		const uint64_t bo = gpuvm::kBoPoolLo + 0x1000000 + (uint64_t)i * 0x10000;
		CHECK_EQ(vmt::map(e, c[i], 0x100000000ull, 0x1000, [&](uint64_t) { return gpuvm::pteVram(bo, 0x6); }, &noPage),
		         0x1000ull);
	}
	CHECK_EQ(s.next, kCtx);
	for (uint32_t i = 0; i < kCtx; i++) {
		CHECK_EQ(gpuWalk(s, c[i].phys, 0x100000000ull) & gpuvm::kPteAddrMask,
		         gpuvm::kBoPoolLo + 0x1000000 + (uint64_t)i * 0x10000);
		CHECK_EQ(gpuWalk(s, c[i].phys, va), 0u);   // the old mapping is gone
	}
}

// Task 033: 24 contexts through hardware VMIDs 1..7 in round-robin waves (rdna3_ctx_stress on the host): the kext's
// bind bookkeeping (gpuvm::vmidBind) steals only VMIDs whose work retired, every submission runs on its own context's
// root, and nothing leaks when all close.
static void testVmidSteal()
{
	constexpr uint32_t kCtx = 24, kWaves = 12;
	Sim s;
	Env e = env(s);
	static vmt::Ctx c[kCtx + 1];
	bool noPage = false;
	const uint64_t va = 0x800200000000ull;
	for (uint32_t h = 1; h <= kCtx; h++) {
		c[h] = newCtx(s);
		const uint64_t bo = gpuvm::kBoPoolLo + (uint64_t)h * 0x10000;
		CHECK_EQ(vmt::map(e, c[h], va, 0x1000, [&](uint64_t) { return gpuvm::pteVram(bo, 0xe); }, &noPage), 0x1000ull);
	}
	gpuvm::HwVmid hw[gpuvm::kNumVmids] = {};
	uint32_t ctxHw[kCtx + 1] = {};
	uint64_t regRoot[8] = {};   // VMID n's PAGE_TABLE_BASE as the kext last programmed it
	uint64_t seq = 0, retired = 0, tick = 0;
	uint32_t steals = 0, waits = 0, fresh = 0, badSteal = 0, badRoot = 0, badOwner = 0, submits = 0;
	constexpr uint64_t kLag = 9;   // the GPU retires up to 9 submissions behind
	for (uint32_t w = 0; w < kWaves; w++) {
		for (uint32_t h = 1; h <= kCtx; h++) {
			uint32_t victim = 0, vmid = 0;
			bool fr = false;
			gpuvm::HwVmid before[gpuvm::kNumVmids];
			for (;;) {
				memcpy(before, hw, sizeof hw);
				vmid = gpuvm::vmidBind(hw, gpuvm::kNumVmids, h, &ctxHw[h], retired, ++tick, &victim, &fr);
				if (vmid)
					break;
				waits++;
				CHECK(retired < seq);   // only ever stuck while work is in flight
				retired++;              // the GPU retires one more
			}
			CHECK(vmid >= gpuvm::kFirstVmid && vmid < gpuvm::kFirstVmid + gpuvm::kNumVmids);
			const gpuvm::HwVmid &was = before[vmid - gpuvm::kFirstVmid];
			if (victim) {
				steals++;
				if (was.ctx != victim || was.lastSeq > retired) badSteal++;
				ctxHw[victim] = 0;   // RDNA3Graphics::vmBind clears the victim's VMID
			}
			for (uint32_t i = 0; i < gpuvm::kNumVmids; i++)   // an unretired VMID never changes hands
				if (before[i].ctx && before[i].lastSeq > retired && hw[i].ctx != before[i].ctx) badSteal++;
			if (fr) {
				fresh++;
				regRoot[vmid] = c[h].phys;   // program PAGE_TABLE_BASE, flush the TLB
			}
			// submit: the GPU walks VMID vmid's root and must find this context's BO
			seq++;
			hw[vmid - gpuvm::kFirstVmid].lastSeq = seq;
			submits++;
			if (gpuWalk(s, regRoot[vmid], va) != gpuvm::pteVram(gpuvm::kBoPoolLo + (uint64_t)h * 0x10000, 0xe)) badRoot++;
			if (seq > kLag && retired < seq - kLag) retired = seq - kLag;
			// owner invariant: VMID slot <-> context, one to one
			for (uint32_t i = 0; i < gpuvm::kNumVmids; i++)
				if (hw[i].ctx && ctxHw[hw[i].ctx] != gpuvm::kFirstVmid + i) badOwner++;
			for (uint32_t x = 1; x <= kCtx; x++)
				if (ctxHw[x] && hw[ctxHw[x] - gpuvm::kFirstVmid].ctx != x) badOwner++;
		}
	}
	CHECK_EQ(submits, kCtx * kWaves);
	CHECK_EQ(badSteal, 0u);
	CHECK_EQ(badRoot, 0u);
	CHECK_EQ(badOwner, 0u);
	CHECK(steals > 0);
	CHECK_EQ(fresh, steals + gpuvm::kNumVmids);   // 7 first binds, then one fresh bind per steal
	CHECK(waits > 0);                            // 24 > 7 with a lagging GPU: binds waited for retirement
	// a context bound again right away keeps its VMID, no reprogramming
	{
		const uint32_t h = (uint32_t)hw[0].ctx, old = ctxHw[h];
		uint32_t victim = 1;
		bool fr = true;
		CHECK_EQ(gpuvm::vmidBind(hw, gpuvm::kNumVmids, h, &ctxHw[h], retired, ++tick, &victim, &fr), old);
		CHECK(!fr);
		CHECK_EQ(victim, 0u);
	}
	// a GPU that retires nothing: once every VMID holds unretired work, binds of others fail (the kext waits ~2 s)
	{
		for (uint32_t i = 0; i < gpuvm::kNumVmids; i++) hw[i].lastSeq = seq + 1;
		uint32_t h = 0;
		for (uint32_t x = 1; x <= kCtx && !h; x++) if (!ctxHw[x]) h = x;
		uint32_t victim = 0;
		bool fr = false;
		CHECK(h != 0);
		CHECK_EQ(gpuvm::vmidBind(hw, gpuvm::kNumVmids, h, &ctxHw[h], seq, ++tick, &victim, &fr), 0u);
		CHECK_EQ(ctxHw[h], 0u);
	}
	// all close (uvmCtxFree after retirement): every VMID free, every table released
	retired = seq + 1;
	for (uint32_t h = 1; h <= kCtx; h++) {
		if (ctxHw[h]) {
			hw[ctxHw[h] - gpuvm::kFirstVmid].ctx = 0;
			ctxHw[h] = 0;
		}
		vmt::reset(e, c[h]);
		c[h].used = 1;
	}
	for (uint32_t i = 0; i < gpuvm::kNumVmids; i++) CHECK_EQ(hw[i].ctx, 0u);
	CHECK_EQ(s.next, kCtx);
}

// Task 033: BO_CREATE placement and the 2 GiB GTT budget
static void testPlaceBo()
{
	using namespace gpuvm;
	static_assert(kGttCap == 2048ull << 20 && kGttMaxBo == 256ull << 20 && kHostPinCap == 1024ull << 20, "task 033 caps");
	CHECK_EQ(placeBo(true, true, 4096, 0), kPlaceVram);
	CHECK_EQ(placeBo(true, true, 4096, kGttCap), kPlaceVram);          // VRAM placed: the GTT budget does not matter
	CHECK_EQ(placeBo(false, false, 4096, 0), kPlaceGtt);
	CHECK_EQ(placeBo(true, false, 4096, 0), kPlaceSpill);              // pool full: spill
	CHECK_EQ(placeBo(true, false, kGttMaxBo, 0), kPlaceSpill);
	CHECK_EQ(placeBo(true, false, kGttMaxBo + 4096, 0), kPlaceRefuse); // larger than a GTT BO may be
	CHECK_EQ(placeBo(false, false, kGttMaxBo + 4096, 0), kPlaceRefuse);
	CHECK_EQ(placeBo(true, false, 4096, kGttCap - 4096), kPlaceSpill); // exactly fills the budget
	CHECK_EQ(placeBo(true, false, 8192, kGttCap - 4096), kPlaceRefuse);
	CHECK_EQ(placeBo(false, false, 8192, kGttCap - 4096), kPlaceRefuse);
	CHECK_EQ(placeBo(true, false, 4096, ~0ull - 100), kPlaceRefuse);   // no wrap
	CHECK_EQ(placeBo(true, false, 0, 0), kPlaceRefuse);
	CHECK(gttFits(0, kGttMaxBo));
	CHECK(!gttFits(kGttCap, 4096));
	// 8 BOs of 256 MiB fill 2 GiB; the ninth does not fit
	uint64_t used = 0;
	int placed = 0;
	for (int i = 0; i < 9; i++)
		if (placeBo(true, false, kGttMaxBo, used) == kPlaceSpill) { used += kGttMaxBo; placed++; }
	CHECK_EQ(placed, 8);
	CHECK_EQ(used, kGttCap);
}

// Task 044: Hi-VRAM geometry, allocator, placement, mmap refusal
static void testHiVram()
{
	using namespace gpuvm;
	const uint64_t hi = hiPoolHi(24 * kGiB, false);
	CHECK_EQ(hi - kHiVramLo, 22528 * kMiB);
	CHECK_EQ(hiPoolHi(24 * kGiB, true), kHiVramLo);   // -rdna3-nohivram
	CHECK_EQ(hiPoolHi(0, false), kHiVramLo);
	CHECK_EQ(hiPoolHi(8 * kGiB, false), 7 * kGiB);
	// the live FB aperture (GCMC_VM_FB_LOCATION_BASE 0x8000 / TOP 0x85ff)
	CHECK_EQ(hiPoolHi((((uint64_t)0x85FF << 24) | 0xFFFFFF) - ((uint64_t)0x8000 << 24) + 1, false), 23 * kGiB);
	static HiGranules g;
	hiInit(g, hi);
	CHECK_EQ(g.total, 90112u);
	// every granule: inside the pool, outside BAR0 and the top GiB, never CPU-writable, no visible-pool range
	bool ok = true;
	for (uint32_t i = 0; i < g.total; i++) {
		const uint64_t o = hiOff(i);
		ok = ok && inHiPool(o, kHiGranule, hi) && o >= 0x40000000ull && o + kHiGranule <= 23 * kGiB && !inBoPool(o, kHiGranule) &&
		     !inPtPool(o, kHiGranule) && !inFb(o, kHiGranule) &&
		     cplayout::checkCpuWrite(o, 4, 0x40000000ull, true) != cplayout::kWinOk &&
		     cplayout::checkCpuWrite(o, 4, 24 * kGiB, true) != cplayout::kWinOk;
	}
	CHECK(ok);
	CHECK(!inHiPool(kHiVramLo, 4096, kHiVramLo) && !inHiPool(~0ull - 4095, 8192, hi) && !inHiPool(kHiVramLo, 0, hi));
	CHECK(!inHiPool(kBoPoolLo, 4096, hi) && !inHiPool(23 * kGiB, 4096, hi) && !inHiPool(kHiVramLo, 4096, 24 * kGiB));
	// allocator: first fit, holes joined again, exact accounting, high water, refusals change nothing
	const uint32_t n4g = (uint32_t)(4 * kGiB / kHiGranule);
	int32_t a[5];
	for (int i = 0; i < 5; i++) CHECK_EQ(a[i] = hiAlloc(g, n4g), (int32_t)(i * n4g));
	CHECK_EQ(hiAlloc(g, n4g), -1);                 // 2 GiB left
	CHECK_EQ(g.used, 5 * n4g);
	CHECK(hiFree(g, (uint32_t)a[1], n4g) && hiFree(g, (uint32_t)a[2], n4g));
	CHECK(!hiFree(g, (uint32_t)a[1], n4g) && !hiFree(g, (uint32_t)a[2] + n4g - 1, 2));
	CHECK_EQ(g.used, 3 * n4g);
	CHECK_EQ(hiAlloc(g, 2 * n4g), a[1]);           // the two holes are one
	CHECK_EQ(g.highWater, 5 * n4g);
	CHECK_EQ(hiAlloc(g, g.total - 5 * n4g), (int32_t)(5 * n4g));
	CHECK_EQ(hiAlloc(g, 1), -1);
	CHECK(hiFree(g, 0, g.total) && !hiFree(g, 0, 1) && g.used == 0 && g.highWater == g.total);
	CHECK(!hiFree(g, g.total - 1, 2) && !hiFree(g, g.total, 1) && hiAlloc(g, 0) == -1 && hiAlloc(g, g.total + 1) == -1);
	// against a plain model: random sizes, word-crossing runs
	{
		std::vector<uint8_t> m(g.total, 0);
		struct R { uint32_t f, n; };
		std::vector<R> live;
		uint32_t rnd = 12345, used = 0;
		bool same = true;
		for (int it = 0; it < 3000 && same; it++) {
			rnd = rnd * 1103515245u + 12345u;
			const uint32_t x = rnd >> 8;
			if (live.size() > 60 || (!live.empty() && x % 3 == 0)) {
				const size_t k = x % live.size();
				same = hiFree(g, live[k].f, live[k].n);
				for (uint32_t i = 0; i < live[k].n; i++) m[live[k].f + i] = 0;
				used -= live[k].n;
				live.erase(live.begin() + (long)k);
			} else {
				const uint32_t n = 1 + x % (x & 1 ? 300u : 5000u);
				int32_t want = -1;
				for (uint32_t i = 0, run = 0; i < g.total; i++)
					if (m[i]) run = 0;
					else if (++run == n) { want = (int32_t)(i + 1 - n); break; }
				const int32_t got = hiAlloc(g, n);
				same = got == want;
				if (got >= 0) {
					for (uint32_t i = 0; i < n; i++) m[(uint32_t)got + i] = 1;
					live.push_back({(uint32_t)got, n});
					used += n;
				}
			}
			same = same && g.used == used;
		}
		CHECK(same);
	}
	// smaller card, and off: nothing to allocate
	hiInit(g, hiPoolHi(16 * kGiB, false));
	CHECK_EQ(g.total, 14u * 4096);
	CHECK_EQ(hiAlloc(g, g.total + 1), -1);
	hiInit(g, kHiVramLo);
	CHECK(g.total == 0 && hiAlloc(g, 1) == -1);
	hiInit(g, 24 * kGiB);                          // never past the bitmap
	CHECK_EQ(g.total, 0u);
	CHECK_EQ(hiRound(1), (uint64_t)kHiGranule);
	CHECK_EQ(hiRound(4 * kGiB), 4 * kGiB);
	// placement: NO_CPU_ACCESS without CPU_ACCESS_REQUIRED only
	const uint64_t no = PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS, rq = PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;
	CHECK(wantHiVram(true, no, true) && wantHiVram(true, no | 0xF00, true));
	CHECK(!wantHiVram(true, rq, true) && !wantHiVram(true, no | rq, true) && !wantHiVram(true, 0, true));
	CHECK(!wantHiVram(false, no, true) && !wantHiVram(true, no, false));
	CHECK_EQ(placeBo(true, true, false, 4 * kGiB, kGttCap), kPlaceHi);
	CHECK_EQ(placeBo(true, false, true, 4096, 0), kPlaceVram);
	CHECK_EQ(placeBo(true, false, false, 4096, 0), kPlaceSpill);
	CHECK_EQ(placeBo(true, false, false, kGttMaxBo + 4096, 0), kPlaceRefuse);
	CHECK_EQ(placeBo(false, false, false, 4096, 0), kPlaceGtt);
	CHECK(!boMmapAllowed(PHXN_PLACED_HI_POOL | PHXN_PLACED_ZEROED) && !boMmapAllowed(PHXN_PLACED_HOST_IMPORT));
	CHECK(boMmapAllowed(PHXN_PLACED_CPU_MAPPABLE | PHXN_PLACED_ZEROED) && boMmapAllowed(PHXN_PLACED_ZEROED));
	// PTEs: the physical address (FB_OFFSET 0 on this card), = MC 0x80_4000_0000 .. 0x85_BFFF_F000 minus fb_start
	const uint64_t fbStart = 0x8000000000ull;
	CHECK_EQ(pteVram(0x8040000000ull - fbStart, 0xe), 0x40000071ull);
	CHECK_EQ(pteVram(0x85BFFFF000ull - fbStart, 0xe), 0x5BFFFF071ull);
	CHECK_EQ(hiOff(0) + fbStart, 0x8040000000ull);
	CHECK_EQ(hiOff(kHiGranules - 1) + kHiGranule - 1 + fbStart, 0x85BFFFFFFFull);
}

// Task 044: one context maps all 22 GiB; its chunks return to the pool when it closes
static void testHiMap22G()
{
	using namespace gpuvm;
	Sim s;
	Env e = env(s);
	vmt::Ctx c = newCtx(s);
	bool noPage = false;
	const uint64_t va = 0x800200000000ull, size = 22 * kGiB;
	CHECK_EQ(vmt::map(e, c, va, size, [&](uint64_t p) { return pteVram(kHiVramLo + p, 0xe); }, &noPage), size);
	bool ok = true;
	for (uint64_t p = 0; p < size; p += 2 * kMiB - 4096) ok = ok && gpuWalk(s, c.phys, va + p) == pteVram(kHiVramLo + p, 0xe);
	CHECK(ok);
	CHECK_EQ(gpuWalk(s, c.phys, va + size - 4096), pteVram(23 * kGiB - 4096, 0xe));
	CHECK_EQ(gpuWalk(s, c.phys, va + size), 0ull);
	CHECK(s.next <= 720 && c.used <= vmt::kTables);   // leaves > 300 chunks for every other context
	// the kext's pool bookkeeping
	static ChunkPool p;
	memset(&p, 0, sizeof p);
	for (uint32_t i = 0; i < kPtChunks; i++) ok = ok && chunkTake(p) == (int32_t)i;
	CHECK(ok && chunkTake(p) == -1);
	CHECK(chunkGive(p, 7) && chunkGive(p, 1023) && !chunkGive(p, kPtChunks));
	CHECK_EQ(chunkTake(p), 1023);
	CHECK_EQ(chunkTake(p), 7);
	CHECK_EQ(chunkTake(p), -1);
	memset(&p, 0, sizeof p);
	CHECK(!chunkGive(p, 0));                            // never handed out
	CHECK(chunkTake(p) == 0 && chunkGive(p, 0) && !chunkGive(p, 0));
	CHECK(p.next - p.freeN == 0);
}

// Task 038: selector 30's plane check and the accelerator escape layout (version 2: 8 x u32, u64 size, 40 B)
static void testSurfMark()
{
	CHECK_EQ(RDNA3_SEL_SURFGPUMARK, (unsigned)PHXN_SEL_SURFGPUMARK);
	CHECK(rdna3_surfmark_plane_ok(0x80000000ull));
	CHECK(rdna3_surfmark_plane_ok(0x80000001ull));
	const uint64_t bad[] = {0, 1, 2, 0x80000002ull, 0x80000003ull, 0x40000000ull, 0xC0000000ull, 0xC0000001ull,
	                        0x80000000ull | 0xFull, 0x100000000ull | 0x80000000ull, 0x8000000080000000ull, ~0ull, 0x7FFFFFFFull};
	for (uint64_t p : bad)
		CHECK(!rdna3_surfmark_plane_ok(p));
	uint32_t accepted = 0;
	for (uint64_t p = 0; p < 0x100000000ull; p += 0x10001ull)
		accepted += rdna3_surfmark_plane_ok(p) ? 1 : 0;
	CHECK_EQ(accepted, 0u);   // the stride never lands on the two accepted planes
	CHECK_EQ(sizeof(rdna3_surfmark_esc), (size_t)40);
	CHECK_EQ(offsetof(rdna3_surfmark_esc, version), (size_t)0);
	CHECK_EQ(offsetof(rdna3_surfmark_esc, surface_id), (size_t)4);
	CHECK_EQ(offsetof(rdna3_surfmark_esc, plane), (size_t)8);
	CHECK_EQ(offsetof(rdna3_surfmark_esc, h_client), (size_t)12);
	CHECK_EQ(offsetof(rdna3_surfmark_esc, h_src_client), (size_t)16);
	CHECK_EQ(offsetof(rdna3_surfmark_esc, h_src_memory), (size_t)20);
	CHECK_EQ(offsetof(rdna3_surfmark_esc, status), (size_t)24);
	CHECK_EQ(offsetof(rdna3_surfmark_esc, pad), (size_t)28);
	CHECK_EQ(offsetof(rdna3_surfmark_esc, size), (size_t)32);
	CHECK_EQ(RDNA3_SURFMARK_VERSION, 2u);
	CHECK_EQ(RDNA3_SURFMARK_CMD, 0xE3u);
	CHECK_EQ(RDNA3_SURFMARK_OFF, 0x80000002u);
}

// Task 048: the client's mapping table against the flat array it replaced (every lookup a walk), through every growth
// step to 8192, with the overlap, unmap and IB-cover answers compared all along
static void testMapTable()
{
	using gpuvm::Map;
	using gpuvm::MapTable;
	CHECK_EQ(MapTable::nextCap(0), 256u);
	CHECK_EQ(MapTable::nextCap(256), 1024u);
	CHECK_EQ(MapTable::nextCap(1024), 4096u);
	CHECK_EQ(MapTable::nextCap(4096), 8192u);
	CHECK_EQ(MapTable::nextCap(8192), 0u);
	CHECK(gpuvm::kMaxMaps >= 2 * PHXN_MAX_BOS);
	CHECK(MapTable::bytes(256) <= 16384);
	CHECK(MapTable::bytes(8192) <= 512u << 10);

	MapTable t;
	std::vector<uint64_t> mem;   // exactly bytes(cap): the sanitizer sees a write past either part
	auto grow = [&]() {
		const uint32_t c = MapTable::nextCap(t.cap);
		if (!c) return false;
		std::vector<uint64_t> nm((MapTable::bytes(c) + 7) / 8, 0xCDCDCDCDCDCDCDCDull);
		void *was = t.m;
		CHECK(t.adopt(nm.data(), c) == was);
		mem.swap(nm);
		return true;
	};
	CHECK(!t.insert(Map{1, 0, 0x1000, 0x1000, 0, 0}));   // no memory yet
	CHECK_EQ(t.find(0x1000), 0u);
	CHECK(!t.overlaps(0, ~0ull));

	std::vector<Map> ref;
	uint64_t rnd = 0x048;
	auto next = [&]() { rnd ^= rnd << 13; rnd ^= rnd >> 7; rnd ^= rnd << 17; return rnd; };
	const uint64_t kHi = 0x800000000000ull;
	auto randVa = [&]() { return ((next() & 1) ? kHi : 0x100000ull) + (next() % 65536) * 4096; };
	uint32_t bad = 0, full = 0, high = 0;
	auto same = [&]() {   // sorted, disjoint, a permutation of the slots, the same set as ref
		std::vector<uint8_t> seen(t.cap, 0);
		for (uint32_t i = 0; i < t.cap; i++)
			if (t.ix[i] >= t.cap || seen[t.ix[i]]++) return false;
		std::vector<Map> r = ref;
		std::sort(r.begin(), r.end(), [](const Map &a, const Map &b) { return a.va < b.va; });
		if (r.size() != t.n) return false;
		for (uint32_t i = 0; i < t.n; i++)
			if (t.at(i).va != r[i].va || t.at(i).size != r[i].size || t.at(i).handle != r[i].handle ||
			    t.at(i).off != r[i].off || t.at(i).flags != r[i].flags || t.at(i).unmapSeq != r[i].unmapSeq)
				return false;
		return true;
	};
	uint32_t id = 0;
	for (uint32_t step = 0; step < 120000; step++) {
		// fill, shrink to a third, fill again: growth happens on the way up, reuse of freed slots on the second
		const uint32_t phase = step / 40000;
		const bool add = phase == 1 ? next() % 4 == 0 : next() % 16 != 0;
		if (add) {
			const Map e{++id, (uint32_t)next(), randVa(), (next() % 8 ? 1 : 1 + next() % 5) * 4096, next(), 0};
			bool ov = false;
			for (const Map &r : ref) ov |= e.va < r.va + r.size && r.va < e.va + e.size;
			bad += t.overlaps(e.va, e.size) != ov;
			if (!ov && t.n == t.cap && !grow()) {
				full++;
				bad += t.insert(e);
				continue;
			}
			bad += t.insert(e) == ov;
			if (!ov) ref.push_back(e);
		} else if (!ref.empty()) {
			const size_t k = next() % ref.size();
			const uint32_t pos = t.find(ref[k].va + next() % ref[k].size);
			if (pos >= t.n || t.at(pos).handle != ref[k].handle) { bad++; continue; }
			if (!t.at(pos).unmapSeq && next() % 4 == 0) {   // deferred: still there
				t.at(pos).unmapSeq = ref[k].unmapSeq = step + 1;
			} else {
				t.removeAt(pos);
				ref[k] = ref.back();
				ref.pop_back();
			}
		}
		const uint64_t q = randVa() + next() % 4096;
		uint32_t want = 0;
		for (const Map &r : ref) if (q >= r.va && q < r.va + r.size) want = r.handle;
		const uint32_t p = t.find(q);
		bad += (p < t.n ? t.at(p).handle : 0u) != want;
		high = std::max(high, t.n);
		if (step % 1000 == 0) CHECK(same());
	}
	CHECK_EQ(bad, 0u);
	CHECK(same());
	CHECK_EQ(t.cap, 8192u);
	CHECK_EQ(high, 8192u);
	CHECK(full > 0);

	// reap()'s walk: downwards, removing some on the way, visits every entry once
	const uint32_t before = t.n;
	uint32_t visited = 0, removed = 0;
	for (uint32_t i = t.n; i-- > 0;) {
		visited++;
		if (t.at(i).handle % 3 == 0) { t.removeAt(i); removed++; }
	}
	CHECK_EQ(visited, before);
	CHECK_EQ(t.n, before - removed);
	for (uint32_t i = 0; i < t.n; i++) if (t.at(i).handle % 3 == 0) bad++;
	CHECK_EQ(bad, 0u);

	t.reset();
	CHECK_EQ(t.find(kHi), 0u);
	// neighbours: touching ranges do not overlap; the first and last byte belong to the range
	CHECK(t.insert(Map{1, 0, 0x2000, 0x1000, 0, 0}));
	CHECK(t.insert(Map{2, 0, 0x3000, 0x1000, 0, 0}));
	CHECK(t.insert(Map{3, 0, 0x1000, 0x1000, 0, 0}));
	CHECK(!t.insert(Map{4, 0, 0x1000, 0x3000, 0, 0}));
	CHECK(!t.insert(Map{4, 0, 0, 0x1001, 0, 0}));
	CHECK(!t.insert(Map{4, 0, 0x9000, 0, 0, 0}));
	CHECK(!t.overlaps(0, 0x1000));
	CHECK(!t.overlaps(0x4000, 0x1000));
	CHECK_EQ(t.at(t.find(0x2FFF)).handle, 1u);
	CHECK_EQ(t.at(t.find(0x3000)).handle, 2u);
	CHECK_EQ(t.find(0xFFF), t.n);
	CHECK_EQ(t.find(0x4000), t.n);
	CHECK_EQ(t.n, 3u);
}

int main(int argc, char **argv)
{
	const char *hdr = argc > 1 ? argv[1] : nullptr;
	testWalk();
	testGttSg();
	testReclaim();
	testPoolExhaustion();
	testLayout();
	testCanonical();
	testPackets();
	testRingWrap();
	testSubmitReads();
	testRetiredView();
	testRetiredRace();
	testVmidLru();
	testCtx96();
	testVmidSteal();
	testPlaceBo();
	testGranules();
	testHiVram();
	testHiMap22G();
	testHubEnable();
	testAbi();
	testSurfMark();
	testMapTable();
	testHostImport();
	testFbSlice();
	testRegs(hdr);
	testTsc(argc > 2 ? argv[2] : nullptr);
	std::printf("test_vm: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
