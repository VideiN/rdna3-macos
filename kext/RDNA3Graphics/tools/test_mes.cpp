// SPDX-License-Identifier: MIT
// Host unit test for Phase 2.5 MES 11: API frame byte offsets (taken from upstream mes_v11_api_def.h with offsetof
// on a host build, pack(4)), frame contents for SET_HW_RESOURCES(_1) / ADD_QUEUE(map_legacy_kq) / REMOVE_QUEUE /
// QUERY_SCHEDULER_STATUS, and submit_pkt_and_poll_completion against a simulated MES that consumes the ring on the
// doorbell and writes the API status + the trailing QUERY_STATUS fence (plus hang / wrong-doorbell negatives).
#include <cstdio>
#include <cstring>
#include <vector>

#include "amd/cp_layout.hpp"
#include "amd/mes11.hpp"
#include "amd/nbio43_db.hpp"

using namespace rdna3;
using namespace rdna3::mes11;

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

constexpr uint64_t kFb = 0x8000000000ull;

struct MesSim {
	std::vector<uint8_t> vram = std::vector<uint8_t>(cplayout::kArenaHi - cplayout::kArenaLo, 0xEE);
	uint64_t consumed = 0;   // dwords
	bool hang = false;       // never answers
	bool noStatus = false;   // fence only, API status left 0
	std::vector<std::vector<uint32_t>> frames;
	uint64_t us = 0;
	uint32_t dbCount = 0;
};

static bool mWrite(void *c, uint64_t off, const void *src, uint32_t len)
{
	MesSim *s = static_cast<MesSim *>(c);
	if (cplayout::checkCpuWrite(off, len, 0x40000000ull) != cplayout::kWinOk || !cplayout::inArena(off, len)) return false;
	std::memcpy(&s->vram[off - cplayout::kArenaLo], src, len);
	return true;
}
static bool mRead(void *c, uint64_t off, void *dst, uint32_t len)
{
	MesSim *s = static_cast<MesSim *>(c);
	if (!cplayout::inArena(off, len)) return false;
	std::memcpy(dst, &s->vram[off - cplayout::kArenaLo], len);
	return true;
}
static bool mZero(void *c, uint64_t off, uint32_t len)
{
	std::vector<uint8_t> z(len, 0);
	return mWrite(c, off, z.data(), len);
}
static void gpuWrite64(MesSim *s, uint64_t mc, uint64_t v)
{
	if (!cplayout::mcInArena(kFb, mc, 8)) {
		std::printf("MES sim: write outside the arena 0x%llx\n", (unsigned long long)mc);
		g_fail++;
		return;
	}
	std::memcpy(&s->vram[mc - kFb - cplayout::kArenaLo], &v, 8);
}
static bool mDb(void *c, uint32_t off, uint64_t v)
{
	MesSim *s = static_cast<MesSim *>(c);
	if (nbio43db::checkDoorbell(off, 0x200000) != nbio43db::kDbOk) return false;
	s->dbCount++;
	if (off != nbio43db::kDbByteMes) return true;
	// the wptr shadow must equal the doorbell value
	uint64_t shadow = 0;
	std::memcpy(&shadow, &s->vram[cplayout::kMes.wb + cplayout::kWbWptr - cplayout::kArenaLo], 8);
	if (shadow != v) g_fail++;
	const uint32_t ringDw = cplayout::kRingSize / 4;
	while (s->consumed + kFrameDw <= v) {
		std::vector<uint32_t> f(kFrameDw);
		for (uint32_t i = 0; i < kFrameDw; i++)
			std::memcpy(&f[i], &s->vram[cplayout::kMes.ring + ((s->consumed + i) % ringDw) * 4 - cplayout::kArenaLo], 4);
		s->consumed += kFrameDw;
		s->frames.push_back(f);
		if (s->hang) continue;
		Frame fr{};
		std::memcpy(fr.dw, f.data(), sizeof(fr.dw));
		const uint32_t op = (f[0] >> 4) & 0xFF;
		uint32_t st = 0;
		switch (op) {
		case kOpSetHwRsrc: st = hwres::kApiStatus; break;
		case kOpSetHwRsrc1: st = hwres1::kApiStatus; break;
		case kOpAddQueue: st = addq::kApiStatus; break;
		case kOpRemoveQueue: st = remq::kApiStatus; break;
		case kOpQueryStatus: st = query::kApiStatus; break;
		default: g_fail++; continue;
		}
		if (op != kOpQueryStatus && s->noStatus) continue;
		gpuWrite64(s, get64(fr, st), get64(fr, st + 8));
	}
	// rptr report
	const uint32_t rp = (uint32_t)(s->consumed % ringDw);
	std::memcpy(&s->vram[cplayout::kMes.wb + cplayout::kWbRptr - cplayout::kArenaLo], &rp, 4);
	return true;
}
static uint32_t rRd(void *, uint32_t) { return 0; }
static void rWr(void *, uint32_t, uint32_t) {}
static void ud(void *c, uint32_t u) { static_cast<MesSim *>(c)->us += u; }
static void md(void *c, uint32_t m) { static_cast<MesSim *>(c)->us += 1000ull * m; }

static Sched makeSched()
{
	Sched s{};
	s.fbStart = kFb;
	s.ring.name = "mes";
	s.ring.ringOff = cplayout::kMes.ring;
	s.ring.sizeBytes = cplayout::kRingSize;
	s.ring.wbOff = cplayout::kMes.wb;
	s.ring.doorbellByte = nbio43db::kDbByteMes;
	s.ring.alignMask = 1;
	s.ring.mesPad = true;
	return s;
}

static void testOffsets()
{
	// values printed by offsetof() on upstream mes_v11_api_def.h (host gcc, the header's pack(4))
	CHECK_EQ(hwres::kComputeHqdMask, 20u);
	CHECK_EQ(hwres::kGfxHqdMask, 52u);
	CHECK_EQ(hwres::kSdmaHqdMask, 60u);
	CHECK_EQ(hwres::kAggregatedDoorbells, 68u);
	CHECK_EQ(hwres::kSchCtx, 88u);
	CHECK_EQ(hwres::kQueryFence, 96u);
	CHECK_EQ(hwres::kGcBase, 104u);
	CHECK_EQ(hwres::kMmhubBase, 136u);
	CHECK_EQ(hwres::kOsssysBase, 168u);
	CHECK_EQ(hwres::kApiStatus, 200u);
	CHECK_EQ(hwres::kFlags, 216u);
	CHECK_EQ(hwres::kOversubTimer, 220u);
	CHECK_EQ(hwres1::kApiStatus, 4u);
	CHECK_EQ(hwres1::kFlags, 28u);
	CHECK_EQ(hwres1::kCleanerFence, 52u);
	CHECK_EQ(addq::kDoorbellOffset, 72u);
	CHECK_EQ(addq::kMqdAddr, 76u);
	CHECK_EQ(addq::kWptrAddr, 84u);
	CHECK_EQ(addq::kQueueType, 108u);
	CHECK_EQ(addq::kVmContextCntl, 140u);
	CHECK_EQ(addq::kFlags, 144u);   // map_legacy_kq: dword 36 bit 13 (0x2000)
	CHECK_EQ(addq::kApiStatus, 148u);
	CHECK_EQ(addq::kPipeId, 192u);
	CHECK_EQ(addq::kQueueId, 196u);
	CHECK_EQ(remq::kFlags, 16u);    // unmap_legacy_queue: dword 4 bit 3 (0x8)
	CHECK_EQ(remq::kApiStatus, 20u);
	CHECK_EQ(remq::kPipeId, 36u);
	CHECK_EQ(remq::kQueueId, 40u);
	CHECK_EQ(remq::kQueueType, 56u);
	CHECK_EQ(query::kApiStatus, 8u);
	CHECK_EQ(addq::kMapLegacyKq, 0x2000u);
	CHECK_EQ(remq::kUnmapLegacyQueue, 0x8u);
	CHECK_EQ(hwres::kFlagsUpstream, 0x447u);
	CHECK_EQ(header(kOpSetHwRsrc), 0x00040001u);
	CHECK_EQ(header(kOpQueryStatus), 0x000400B1u);
	CHECK_EQ(header(kOpSetHwRsrc1), 0x00040131u);
	CHECK_EQ(kComputeHqdMask, 0xCu);
	CHECK_EQ(kGfxHqdMask, 0x2u);
	CHECK_EQ(hqdMask(4, 4, 1), 0xEu);
	CHECK_EQ(hqdMask(8, 4, 8), 0xFCu);
	CHECK_EQ(hqdMask(2, 0, 1), 0u);
}

static void testFrames()
{
	Frame f{};
	HwResParams p{};
	p.vmidMaskMmhub = p.vmidMaskGfxhub = kVmidMaskUq;
	for (int i = 0; i < 4; i++) p.computeHqdMask[i] = kComputeHqdMask;
	p.gfxHqdMask[0] = kGfxHqdMask;
	p.sdmaHqdMask[0] = p.sdmaHqdMask[1] = kSdmaHqdMask;
	p.schCtxMc = kFb + cplayout::kMes.wb + cplayout::kWbSchCtx;
	p.queryFenceMc = kFb + cplayout::kMes.wb + cplayout::kWbQueryFence;
	const uint32_t gc[5] = {0x1260, 0xA000, 0x1C000, 0x2402C00, 0}, mm[5] = {0x1A000, 0x2408800, 0, 0, 0},
	               os[5] = {0x10A0, 0x240A000, 0, 0, 0};
	for (int i = 0; i < 5; i++) {
		p.gcBase[i] = gc[i];
		p.mmhubBase[i] = mm[i];
		p.osssysBase[i] = os[i];
	}
	buildSetHwResources(f, p);
	CHECK_EQ(f.dw[0], 0x00040001u);
	CHECK(f.dw[1] == 0xFF00 && f.dw[2] == 0xFF00 && f.dw[3] == 0 && f.dw[4] == 0);
	CHECK(f.dw[5] == 0xC && f.dw[8] == 0xC && f.dw[9] == 0 && f.dw[12] == 0);
	CHECK(f.dw[13] == 0x2 && f.dw[14] == 0 && f.dw[15] == 0xFC && f.dw[16] == 0xFC);
	for (int i = 17; i < 22; i++) CHECK_EQ(f.dw[i], 0u);   // aggregated doorbells 0
	CHECK_EQ(get64(f, hwres::kSchCtx), kFb + 0x04012080ull);
	CHECK_EQ(get64(f, hwres::kQueryFence), kFb + 0x04012088ull);
	CHECK(f.dw[26] == 0x1260 && f.dw[27] == 0xA000 && f.dw[30] == 0 && f.dw[34] == 0x1A000 && f.dw[42] == 0x10A0);
	CHECK_EQ(f.dw[54], 0x447u);
	CHECK_EQ(f.apiStatusOff, 200u);

	buildSetHwResources1(f, kFb + cplayout::kHwRes1Off);
	CHECK_EQ(f.dw[0], 0x00040131u);
	CHECK_EQ(f.dw[7], 1u);
	CHECK_EQ(get64(f, hwres1::kCleanerFence), kFb + cplayout::kHwRes1Off);
	CHECK(f.dw[8] == 0 && f.dw[9] == 0 && f.dw[10] == 0);

	buildAddLegacyQueue(f, 0, 0, nbio43db::kDbIdxKcq0, kFb + cplayout::kKcq.mqd,
	                    kFb + cplayout::kKcq.wb + cplayout::kWbWptr, kQueueTypeCompute);
	CHECK_EQ(f.dw[0], 0x00040021u);
	CHECK_EQ(f.dw[18], 6u);
	CHECK_EQ(get64(f, addq::kMqdAddr), kFb + cplayout::kKcq.mqd);
	CHECK_EQ(get64(f, addq::kWptrAddr), kFb + cplayout::kKcq.wb + 0x10);
	CHECK_EQ(f.dw[27], 1u);
	CHECK_EQ(f.dw[36], 0x2000u);
	CHECK(f.dw[48] == 0 && f.dw[49] == 0 && f.dw[35] == 0);
	uint32_t nz = 0;
	for (uint32_t i = 1; i < kFrameDw; i++) nz += f.dw[i] != 0;
	CHECK_EQ(nz, 7u);   // doorbell, mqd lo/hi, wptr lo/hi, queue_type, flags (pipe/queue 0)

	buildRemoveLegacyQueue(f, 0, 0, nbio43db::kDbIdxKgq0, kQueueTypeGfx);
	CHECK_EQ(f.dw[0], 0x00040031u);
	CHECK(f.dw[1] == 0x116 && f.dw[4] == 0x8 && f.dw[14] == 0 && f.dw[9] == 0 && f.dw[10] == 0);
	buildQueryStatus(f);
	CHECK(f.dw[0] == 0x000400B1u && f.dw[1] == 0 && f.apiStatusOff == 8);
	// put/get bounds
	put32(f, 256, 1);
	put32(f, 2, 1);
	CHECK_EQ(get32(f, 256), 0u);
}

static void testSubmit()
{
	MesSim sim;
	const gfx11cp::Mem m{&sim, mWrite, mRead, mZero, mDb};
	const RegIo io{&sim, rRd, rWr, ud, md};
	mZero(&sim, cplayout::kMes.wb, cplayout::kPage);
	Sched s = makeSched();
	Frame f{};
	buildQueryStatus(f);
	SubmitResult r{};
	const uint64_t st = cplayout::kMes.wb + cplayout::kWbApiStatus, fe = cplayout::kMes.wb + cplayout::kWbFence;
	CHECK_EQ(submit(s, m, io, f, st, fe, kTimeoutUs, &r), gfx11cp::kOk);
	CHECK(r.apiStatus == 1 && r.fence == 1 && r.seq == 1 && r.waitedUs == 0);
	CHECK_EQ(sim.frames.size(), 2u);
	CHECK_EQ(get64(f, query::kApiStatus), kFb + st);
	CHECK_EQ(s.ring.wptr, 128u);
	// the trailing frame is a QUERY_SCHEDULER_STATUS whose fence is the ring fence with value seq
	Frame t{};
	std::memcpy(t.dw, sim.frames[1].data(), sizeof(t.dw));
	CHECK(t.dw[0] == 0x000400B1u && get64(t, query::kApiStatus) == kFb + fe && get64(t, query::kApiStatus + 8) == 1);

	// 20 submissions wrap the 2048-dword ring (128 dwords each)
	for (int i = 0; i < 20; i++) {
		buildAddLegacyQueue(f, 0, 0, 6, kFb + cplayout::kKcq.mqd, kFb + cplayout::kKcq.wb + 0x10, 1);
		CHECK_EQ(submit(s, m, io, f, st, fe, kTimeoutUs, &r), gfx11cp::kOk);
	}
	CHECK_EQ(s.seq, 21u);
	CHECK_EQ(sim.frames.size(), 42u);
	CHECK((sim.frames[40][0] >> 4 & 0xFF) == kOpAddQueue && sim.frames[40][36] == 0x2000);
	CHECK_EQ(s.failures, 0u);

	// hang: fence never written -> timeout after >= 2.1 s of simulated waiting
	sim.hang = true;
	const uint64_t us0 = sim.us;
	CHECK_EQ(submit(s, m, io, f, st, fe, kTimeoutUs, &r), gfx11cp::kErrTimeout);
	CHECK(sim.us - us0 >= kTimeoutUs && r.apiStatus == 0);
	CHECK_EQ(s.failures, 1u);
	sim.hang = false;
	// fence ok but API status never set -> failure (upstream: !*status_ptr)
	sim.noStatus = true;
	CHECK_EQ(submit(s, m, io, f, st, fe, 10000, &r), gfx11cp::kErrTimeout);
	CHECK(r.fence == (uint32_t)r.seq && r.apiStatus == 0);
	sim.noStatus = false;
	// unaligned status / doorbell refused / status outside the arena
	CHECK_EQ(submit(s, m, io, f, st + 4, fe, 1000, &r), gfx11cp::kErrArgs);
	Sched bad = makeSched();
	bad.ring.doorbellByte = 0x50;
	CHECK_EQ(submit(bad, m, io, f, st, fe, 1000, &r), gfx11cp::kErrDoorbell);
	CHECK_EQ(submit(s, m, io, f, 0x00712000, fe, 1000, &r), gfx11cp::kErrMem);
}

int main()
{
	testOffsets();
	testFrames();
	testSubmit();
	std::printf("test_mes: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
