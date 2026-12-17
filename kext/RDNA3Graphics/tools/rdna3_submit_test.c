// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors
//
// rdna3_submit_test: task 018 end-to-end test of the RDNA3Graphics N48N user client (no RADV needed).
// Adapted from Vermilion tools/phxctl/submit_test.c (MIT, see THIRD_PARTY_NOTICES.md): the HELLO -> CTX alloc ->
// BOCREATE -> IOConnectMapMemory64 -> GEMVA (flags 0xe) -> IB -> SUBMIT -> WAITSEQ flow, bo_create / va_map, the
// WRITE_DATA encoding and the FD-3 compute shader (tools/fd3_shader.h, its fd3ok form). Changes: the service is
// RDNA3Graphics, the fault-default / recovery probes are gone, VRAM BOs, both queues, five numbered tests.
//
//   1  HELLO (ABI 1.12) / QUERYINFO: kext build 1603 (0.16.3), ring 2048 dw, vram_vis_total 832 MiB, vram_hi 22528 MiB (0 with
//      -rdna3-nohivram), NATIVE_BOOT
//   2  GTT IB with WRITE_DATA 0x5EED0001 into a GTT BO, on KCQ0 (compute)
//   3  a VRAM BO at VA 0x800100000000 (canonical 0xFFFF800100000000) holding the IB and its target: WRITE_DATA on
//      KCQ0 (0x5EED0002) and on KGQ0 (0x5EED0012); the 48-bit form of the VA is refused (not canonical)
//   4  fd3 shader DISPATCH_DIRECT on KCQ0: (a) shader in GTT, 0xC0FFEE03 -> VRAM BO, 0x5EED0003 -> GTT BO;
//      (b) shader in VRAM, 0xC0FFEE03 -> GTT BO, 0x5EED0003 -> VRAM BO
//   5  run 2-4 again on a new connection; after each close QUERYINFO vram_vis_free / gtt_used / pt_used equal the
//      baseline taken before test 2
// Fault STATUS is read through READREGS when run as root (the kext refuses it otherwise; the ioreg RDNA3UserVm
// property carries it too). Exit 0 = all PASS, 1 = setup error, 2 = a test failed.
// build (guest): make submit_test   (clang -std=c11 -O2 ... -framework IOKit -framework CoreFoundation)
#include <IOKit/IOKitLib.h>
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "amd/n48n_abi.h"
#include "tools/fd3_shader.h"

#define VA_HIGH   0xFFFF800100000000ull   // RADV's form of 0x800100000000
#define VA_HIGH48 0x0000800100000000ull
#define VA_LOW    0x100000000ull

static io_connect_t c;
static int g_fail;
static int g_root;

#define EXPECT(cond, ...)                         \
	do {                                          \
		if (!(cond)) {                            \
			printf("  FAIL: " __VA_ARGS__);       \
			printf("\n");                         \
			g_fail++;                             \
		}                                         \
	} while (0)

struct bo {
	uint32_t h;
	uint64_t size;
	volatile uint32_t *p;
	mach_vm_address_t a;
	mach_vm_size_t ms;
	uint32_t domain;
};

static int open_conn(void)
{
	io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
	if (!s) {
		printf("RDNA3Graphics not found\n");
		return -1;
	}
	kern_return_t kr = IOServiceOpen(s, mach_task_self(), PHXN_UC_TYPE, &c);
	IOObjectRelease(s);
	if (kr) {
		printf("IOServiceOpen kr 0x%x\n", kr);
		return -1;
	}
	uint64_t hin[2] = {PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR}, hout[4] = {0};
	uint32_t hn = 4;
	kr = IOConnectCallScalarMethod(c, PHXN_SEL_HELLO, hin, 2, hout, &hn);
	if (kr) {
		printf("HELLO kr 0x%x\n", kr);
		return -1;
	}
	return 0;
}

static void close_conn(void)
{
	IOServiceClose(c);
	c = 0;
}

static int query(struct phxn_info *inf)
{
	size_t sz = sizeof *inf;
	memset(inf, 0, sizeof *inf);
	return IOConnectCallStructMethod(c, PHXN_SEL_QUERYINFO, NULL, 0, inf, &sz) ? -1 : 0;
}

static uint32_t ctx_alloc(void)
{
	struct phxn_ctx ci = {PHX_AMDGPU_CTX_OP_ALLOC_CTX, 0, 0, 0}, co;
	size_t cs = sizeof co;
	memset(&co, 0, sizeof co);
	kern_return_t kr = IOConnectCallStructMethod(c, PHXN_SEL_CTX, &ci, sizeof ci, &co, &cs);
	if (kr) {
		printf("CTX alloc kr 0x%x\n", kr);
		return 0;
	}
	return co.op;
}

static int bo_create(struct bo *b, uint64_t size, uint32_t domain)
{
	struct phxn_gem_create_in in = {size, 4096, domain, 0};
	uint64_t out[4] = {0};
	uint32_t n = 4;
	memset(b, 0, sizeof *b);
	kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_BOCREATE, NULL, 0, &in, sizeof in, out, &n, NULL, NULL);
	if (kr) {
		printf("BOCREATE size 0x%llx domain %u kr 0x%x\n", (unsigned long long)size, domain, kr);
		return -1;
	}
	b->h = (uint32_t)out[0];
	b->size = size;
	b->domain = (uint32_t)out[2];
	if (b->domain != domain) {
		printf("BOCREATE: placed in domain %u, asked %u\n", b->domain, domain);
		return -1;
	}
	kr = IOConnectMapMemory64(c, b->h, mach_task_self(), &b->a, &b->ms, kIOMapAnywhere);
	if (kr) {
		printf("map BO %u kr 0x%x\n", b->h, kr);
		return -1;
	}
	b->p = (volatile uint32_t *)(uintptr_t)b->a;
	return 0;
}

static void bo_free(struct bo *b)
{
	if (b->a) IOConnectUnmapMemory64(c, b->h, mach_task_self(), b->a);
	uint64_t h = b->h;
	if (b->h) IOConnectCallScalarMethod(c, PHXN_SEL_BOFREE, &h, 1, NULL, NULL);
	memset(b, 0, sizeof *b);
}

static kern_return_t gemva(uint32_t h, uint32_t op, uint64_t va, uint64_t size)
{
	struct phxn_gem_va v;
	memset(&v, 0, sizeof v);
	v.handle = h;
	v.operation = op;
	v.flags = 0xe;   // READABLE | WRITEABLE | EXECUTABLE
	v.va_address = va;
	v.map_size = size;
	return IOConnectCallMethod(c, PHXN_SEL_GEMVA, NULL, 0, &v, sizeof v, NULL, NULL, NULL, NULL);
}

static uint64_t submit(uint32_t ctx, uint64_t ibva, uint32_t dw, int gfx)
{
	struct {
		struct phxn_cs_in h;
		struct phxn_cs_ib ib[1];
	} req;
	memset(&req, 0, sizeof req);
	req.h.abi = PHXN_ABI_VERSION;
	req.h.ctx_id = ctx;
	req.h.num_ibs = 1;
	req.ib[0].va_start = ibva;
	req.ib[0].ib_bytes = dw * 4;
	req.ib[0].ip_type = gfx ? PHX_AMDGPU_HW_IP_GFX : PHX_AMDGPU_HW_IP_COMPUTE;
	uint64_t seq = 0;
	uint32_t sn = 1;
	_mm_mfence();   // CPU writes (WB GTT / WC VRAM) visible before the kernel rings the doorbell
	kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_SUBMIT, NULL, 0, &req, sizeof req, &seq, &sn, NULL, NULL);
	if (kr) {
		printf("  SUBMIT kr 0x%x\n", kr);
		return 0;
	}
	return seq;
}

// 1 when the fence retired
static int waitseq(uint64_t seq, uint64_t *retired)
{
	uint64_t win[3] = {seq, 2000000000ull, 0}, wout[3] = {0};
	uint32_t wn = 3;
	const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
	kern_return_t kr = IOConnectCallScalarMethod(c, PHXN_SEL_WAITSEQ, win, 3, wout, &wn);
	const uint64_t us = (clock_gettime_nsec_np(CLOCK_MONOTONIC) - t0) / 1000;
	if (retired) *retired = wout[1];
	printf("  WAITSEQ seq %llu: kr 0x%x pending %llu retired %llu emitted %llu (%llu us)\n", (unsigned long long)seq, kr,
	       (unsigned long long)wout[0], (unsigned long long)wout[1], (unsigned long long)wout[2], (unsigned long long)us);
	return !kr && !wout[0];
}

static void fault_check(const char *when)
{
	uint64_t in[3] = {0x2828, 3, 0xFFFFFFFFull};
	uint32_t st[3] = {0};
	size_t sz = sizeof st;
	kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_READREGS, in, 3, NULL, 0, NULL, NULL, st, &sz);
	if (kr) {
		if (g_root) {
			printf("  %s: READREGS kr 0x%x\n", when, kr);
			g_fail++;
		} else {
			printf("  %s: fault STATUS not read (not root; see ioreg RDNA3UserVm)\n", when);
		}
		return;
	}
	printf("  %s: GCVM_L2_PROTECTION_FAULT_STATUS 0x%08x ADDR 0x%x_%08x\n", when, st[0], st[2], st[1]);
	EXPECT(st[0] == 0, "%s: VM fault status 0x%08x", when, st[0]);
}

static uint32_t write_data(volatile uint32_t *p, uint32_t n, uint64_t va, uint32_t v)
{
	p[n++] = 0xC0033700u;   // PACKET3 WRITE_DATA, 4 dwords
	p[n++] = 0x00100500u;   // DST_SEL 5 (memory), WR_CONFIRM, ENGINE_SEL 0
	p[n++] = (uint32_t)va;
	p[n++] = (uint32_t)(va >> 32);
	p[n++] = v;
	return n;
}

// ---- test 1 -----------------------------------------------------------------------------------------------------
static int test1(struct phxn_info *base)
{
	printf("test 1: HELLO / QUERYINFO\n");
	uint64_t hin[2] = {PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR}, hout[4] = {0};
	uint32_t hn = 4;
	kern_return_t kr = IOConnectCallScalarMethod(c, PHXN_SEL_HELLO, hin, 2, hout, &hn);
	printf("  HELLO kr 0x%x: abi 0x%llx build %llu max_ibs %llu vmid %llu\n", kr, (unsigned long long)hout[0],
	       (unsigned long long)hout[1], (unsigned long long)hout[2], (unsigned long long)hout[3]);
	EXPECT(!kr, "HELLO");
	EXPECT(hout[0] == (PHXN_ABI_VERSION | ((uint64_t)PHXN_ABI_MINOR << 16)), "abi");
	EXPECT(hout[1] == 1603, "kext build");
	EXPECT(hout[2] == PHXN_MAX_IBS, "max_ibs");
	uint64_t bad[2] = {2, 0};
	hn = 4;
	EXPECT(IOConnectCallScalarMethod(c, PHXN_SEL_HELLO, bad, 2, hout, &hn) != 0, "HELLO ABI 2 accepted");
	struct phxn_info inf;
	if (query(&inf)) {
		printf("  QUERYINFO failed\n");
		g_fail++;
		return -1;
	}
	printf("  info: gb_addr_config 0x%08x gc 0x%x ring %u dw, vram_vis %llu/%llu MiB free, vram_hi %llu/%llu, gtt %llu/%llu "
	       "MiB, pt %llu/%llu KiB, seq %llu/%llu, flags 0x%x vmid %u\n",
	       inf.gb_addr_config, inf.gc_version, inf.ring_size_dw, (unsigned long long)(inf.vram_vis_free >> 20),
	       (unsigned long long)(inf.vram_vis_total >> 20), (unsigned long long)inf.vram_hi_free,
	       (unsigned long long)inf.vram_hi_total, (unsigned long long)(inf.gtt_used >> 20),
	       (unsigned long long)(inf.gtt_cap >> 20), (unsigned long long)(inf.pt_used >> 10),
	       (unsigned long long)(inf.pt_cap >> 10), (unsigned long long)inf.seq_retired,
	       (unsigned long long)inf.seq_emitted, inf.flags, inf.vmid);
	EXPECT(inf.abi_version == PHXN_ABI_VERSION && inf.kext_build == 1603, "info abi / build");
	EXPECT(inf.ring_size_dw == 2048, "ring_size_dw");
	EXPECT(inf.vram_vis_total == 832ull << 20, "vram_vis_total");
	EXPECT(inf.vram_hi_total == 22528ull << 20 || inf.vram_hi_total == 0, "vram_hi_total");
	EXPECT(inf.vram_hi_free <= inf.vram_hi_total, "vram_hi_free");
	EXPECT(inf.gb_addr_config != 0 && inf.gb_addr_config != 0xFFFFFFFFu, "gb_addr_config");
	EXPECT(inf.flags & PHXN_INFO_NATIVE_BOOT, "NATIVE_BOOT");
	EXPECT(!(inf.flags & PHXN_INFO_HUNG), "HUNG");
	EXPECT(inf.va_high_first == 0xFFFF800000000000ull, "va_high_first");
	*base = inf;
	fault_check("test 1");
	return 0;
}

// ---- test 2 -----------------------------------------------------------------------------------------------------
static void test2(uint32_t ctx)
{
	printf("test 2: GTT IB, WRITE_DATA into a GTT BO, KCQ0\n");
	struct bo ib, tg;
	if (bo_create(&ib, 4096, PHX_AMDGPU_GEM_DOMAIN_GTT) || bo_create(&tg, 4096, PHX_AMDGPU_GEM_DOMAIN_GTT)) {
		g_fail++;
		return;
	}
	EXPECT(!gemva(ib.h, PHX_AMDGPU_VA_OP_MAP, VA_LOW, 4096), "GEMVA ib");
	EXPECT(!gemva(tg.h, PHX_AMDGPU_VA_OP_MAP, VA_LOW + 0x10000, 4096), "GEMVA target");
	EXPECT(gemva(tg.h, PHX_AMDGPU_VA_OP_MAP, VA_LOW + 0x10000, 4096) != 0, "overlapping GEMVA accepted");
	tg.p[0] = 0;
	const uint32_t n = write_data(ib.p, 0, VA_LOW + 0x10000, 0x5EED0001u);
	const uint64_t seq = submit(ctx, VA_LOW, n, 0);
	EXPECT(seq && waitseq(seq, NULL), "fence");
	printf("  target 0x%08x (want 5eed0001)\n", tg.p[0]);
	EXPECT(tg.p[0] == 0x5EED0001u, "GTT target");
	// an IB outside any executable map is refused
	EXPECT(submit(ctx, VA_LOW + 0x20000, n, 0) == 0, "unmapped IB accepted");
	EXPECT(!gemva(tg.h, PHX_AMDGPU_VA_OP_UNMAP, VA_LOW + 0x10000, 4096), "GEMVA unmap");
	EXPECT(!gemva(ib.h, PHX_AMDGPU_VA_OP_UNMAP, VA_LOW, 4096), "GEMVA unmap ib");
	bo_free(&ib);
	bo_free(&tg);
	fault_check("test 2");
}

// ---- test 3 -----------------------------------------------------------------------------------------------------
static void test3(uint32_t ctx)
{
	printf("test 3: VRAM BO at VA 0x800100000000 (IB + target in VRAM), KCQ0 and KGQ0\n");
	struct bo vb;
	if (bo_create(&vb, 0x10000, PHX_AMDGPU_GEM_DOMAIN_VRAM)) {
		g_fail++;
		return;
	}
	EXPECT(gemva(vb.h, PHX_AMDGPU_VA_OP_MAP, VA_HIGH48, 0x10000) != 0, "48-bit (non-canonical) VA accepted");
	EXPECT(!gemva(vb.h, PHX_AMDGPU_VA_OP_MAP, VA_HIGH, 0x10000), "GEMVA VRAM BO");
	// fresh VRAM BOs read as zero (PLACED_ZEROED)
	int zero = 1;
	for (int i = 0; i < 0x4000; i += 97) zero &= vb.p[i] == 0;
	EXPECT(zero, "VRAM BO not zeroed");
	for (int q = 0; q < 2; q++) {
		const uint32_t ibo = q ? 0x800 : 0, tgo = 0x1000 + q * 4;
		const uint32_t want = q ? 0x5EED0012u : 0x5EED0002u;
		vb.p[tgo / 4] = 0xDEADBEEFu;
		const uint32_t n = write_data(vb.p + ibo / 4, 0, VA_HIGH + tgo, want);
		_mm_sfence();
		const uint64_t seq = submit(ctx, VA_HIGH + ibo, n, q);
		EXPECT(seq && waitseq(seq, NULL), "%s fence", q ? "KGQ0" : "KCQ0");
		printf("  %s: VRAM target 0x%08x (want %08x)\n", q ? "KGQ0" : "KCQ0", vb.p[tgo / 4], want);
		EXPECT(vb.p[tgo / 4] == want, "%s VRAM target", q ? "KGQ0" : "KCQ0");
	}
	struct phxn_info inf;
	if (!query(&inf)) {
		printf("  bound VMID %u\n", inf.vmid);
		EXPECT(inf.vmid >= 1 && inf.vmid <= 7, "VMID 1..7");
	}
	EXPECT(!gemva(vb.h, PHX_AMDGPU_VA_OP_UNMAP, VA_HIGH, 0x10000), "GEMVA unmap");
	bo_free(&vb);
	fault_check("test 3");
}

// ---- test 4 -----------------------------------------------------------------------------------------------------
static void test4(uint32_t ctx)
{
	printf("test 4: fd3 compute shader, DISPATCH_DIRECT on KCQ0, stores into GTT + VRAM BOs\n");
	struct bo g, v;
	if (bo_create(&g, 0x4000, PHX_AMDGPU_GEM_DOMAIN_GTT) || bo_create(&v, 0x10000, PHX_AMDGPU_GEM_DOMAIN_VRAM)) {
		g_fail++;
		return;
	}
	const uint64_t GV = VA_LOW + 0x200000, VV = VA_HIGH + 0x200000;
	EXPECT(!gemva(g.h, PHX_AMDGPU_VA_OP_MAP, GV, 0x4000), "GEMVA gtt");
	EXPECT(!gemva(v.h, PHX_AMDGPU_VA_OP_MAP, VV, 0x10000), "GEMVA vram");
	for (int k = 0; k < 2; k++) {
		// (a) IB + shader in GTT, value -> VRAM +0x3000, marker -> GTT +0x3000
		// (b) IB + shader in VRAM, value -> GTT +0x3010, marker -> VRAM +0x3010
		volatile uint32_t *base = k ? v.p : g.p;
		const uint64_t bva = k ? VV : GV;
		const uint64_t store = k ? GV + 0x3010 : VV + 0x3000, mark = k ? VV + 0x3010 : GV + 0x3000;
		volatile uint32_t *sp = k ? &g.p[0x3010 / 4] : &v.p[0x3000 / 4];
		volatile uint32_t *mp = k ? &v.p[0x3010 / 4] : &g.p[0x3000 / 4];
		*sp = 0x5EED5EEDu;
		*mp = 0;
		uint32_t sh[16], ibw[96];
		const uint32_t shn = fd3_shader(sh);
		const uint32_t n = fd3_ib(ibw, bva + 0x800, store, mark);
		for (uint32_t i = 0; i < shn; i++) base[0x800 / 4 + i] = sh[i];
		for (uint32_t i = 0; i < n; i++) base[i] = ibw[i];
		_mm_sfence();
		const uint64_t seq = submit(ctx, bva, n, 0);
		EXPECT(seq && waitseq(seq, NULL), "4%c fence", 'a' + k);
		printf("  4%c (shader in %s): value 0x%08x in %s (want c0ffee03), marker 0x%08x in %s (want 5eed0003)\n", 'a' + k,
		       k ? "VRAM" : "GTT", *sp, k ? "GTT" : "VRAM", *mp, k ? "VRAM" : "GTT");
		EXPECT(*sp == FD3_VALUE && *mp == FD3_MARKER, "4%c shader stores", 'a' + k);
	}
	EXPECT(!gemva(g.h, PHX_AMDGPU_VA_OP_UNMAP, GV, 0x4000), "unmap gtt");
	EXPECT(!gemva(v.h, PHX_AMDGPU_VA_OP_UNMAP, VV, 0x10000), "unmap vram");
	bo_free(&g);
	bo_free(&v);
	fault_check("test 4");
}

static int run234(void)
{
	const uint32_t ctx = ctx_alloc();
	if (!ctx) return -1;
	test2(ctx);
	test3(ctx);
	test4(ctx);
	return 0;
}

static int same_pool(const struct phxn_info *a, const struct phxn_info *b, const char *when)
{
	printf("  %s: vram_vis_free %llu (baseline %llu), gtt_used %llu (%llu), pt_used %llu (%llu)\n", when,
	       (unsigned long long)b->vram_vis_free, (unsigned long long)a->vram_vis_free, (unsigned long long)b->gtt_used,
	       (unsigned long long)a->gtt_used, (unsigned long long)b->pt_used, (unsigned long long)a->pt_used);
	return a->vram_vis_free == b->vram_vis_free && a->gtt_used == b->gtt_used && a->pt_used == b->pt_used;
}

int main(int argc, char **argv)
{
	(void)argv;
	if (argc > 1) {
		printf("usage: rdna3_submit_test   (tests 1-5 of task 018; run as root to read the fault STATUS)\n");
		return 1;
	}
	g_root = geteuid() == 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (open_conn()) return 1;
	struct phxn_info base, now;
	if (test1(&base)) return 1;
	if (run234()) return 1;
	close_conn();

	printf("test 5: back-to-back rerun on a new connection, pools back to the baseline\n");
	for (int round = 0; round < 2; round++) {
		if (open_conn() || query(&now)) return 1;
		EXPECT(same_pool(&base, &now, round ? "after the rerun" : "after the first run"), "pool usage not back to baseline");
		if (round) {
			fault_check("test 5");
			close_conn();
			break;
		}
		const int f0 = g_fail;
		if (run234()) return 1;
		EXPECT(g_fail == f0, "rerun of tests 2-4");
		close_conn();
	}
	printf("RESULT: %s (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
	return g_fail ? 2 : 0;
}
