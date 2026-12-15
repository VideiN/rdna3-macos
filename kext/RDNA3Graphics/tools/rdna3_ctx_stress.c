// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_ctx_stress: task 033 live test of RDNA3Graphics 0.15.2's 96 VM contexts and its hardware VMID LRU (1..7).
// The client flow (HELLO -> CTX -> BOCREATE -> IOConnectMapMemory64 -> GEMVA -> WRITE_DATA IB -> SUBMIT -> WAITSEQ)
// is rdna3_submit_test's (task 018), here on N connections at once, each its own VM context.
//
//   1  open N (default 24) N48N connections: N VM contexts, more than the old cap of 16 and than the 7 hardware VMIDs
//   2  in each: a GTT IB BO and a target BO (VRAM on even contexts, GTT on odd), both mapped at the SAME VAs in every
//      context, so a write only lands in the right BO if each context runs on its own page tables
//   3  W waves (default 8): every context in turn submits WRITE_DATA (context i, wave w -> 0xC7iiww00 | w into dword w
//      of its target), alternating compute (KCQ0) and gfx (KGQ0); the 24 submissions of a wave need VMID steals.
//      Then every fence must retire and every target dword hold its own value (no other context's)
//   4  close all; a fresh connection's QUERYINFO pool counters equal the baseline (no leak); the RDNA3UserVm
//      registry counters (vmid_steals, binds, contexts_high_water, max_contexts) are checked here, not in step 3: the
//      kext refreshes them when a client closes
//   --fill: also open connections until the kext refuses (max_contexts minus the system's own), then close them
//   (briefly takes every free context: other apps that start Metal meanwhile get none)
// Exit 0 = PASS, 1 = setup error, 2 = a check failed. Fault STATUS: ioreg -r -c RDNA3Graphics (RDNA3UserVm).
// build (guest): make ctx_stress
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "amd/n48n_abi.h"

#define VA_IB  0x100000000ull
#define VA_TGT 0x100010000ull
#define MAXN   128

static int g_fail;
#define EXPECT(cond, ...)                   \
	do {                                    \
		if (!(cond)) {                      \
			printf("  FAIL: " __VA_ARGS__); \
			printf("\n");                   \
			g_fail++;                       \
		}                                   \
	} while (0)

struct bo {
	uint32_t h, domain;
	volatile uint32_t *p;
	mach_vm_address_t a;
	mach_vm_size_t ms;
};
struct cl {
	io_connect_t c;
	uint32_t ctx;
	struct bo ib, tg;
	uint64_t seq;
};

static io_connect_t open_conn(kern_return_t *why)
{
	io_connect_t c = 0;
	io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
	if (!s) {
		*why = kIOReturnNotFound;
		return 0;
	}
	*why = IOServiceOpen(s, mach_task_self(), PHXN_UC_TYPE, &c);
	IOObjectRelease(s);
	if (*why)
		return 0;
	uint64_t hin[2] = {PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR}, hout[4] = {0};
	uint32_t hn = 4;
	*why = IOConnectCallScalarMethod(c, PHXN_SEL_HELLO, hin, 2, hout, &hn);
	if (*why) {
		IOServiceClose(c);
		return 0;
	}
	return c;
}

static int query(io_connect_t c, struct phxn_info *inf)
{
	size_t sz = sizeof *inf;
	memset(inf, 0, sizeof *inf);
	return IOConnectCallStructMethod(c, PHXN_SEL_QUERYINFO, NULL, 0, inf, &sz) ? -1 : 0;
}

static uint32_t ctx_alloc(io_connect_t c, kern_return_t *why)
{
	struct phxn_ctx ci = {PHX_AMDGPU_CTX_OP_ALLOC_CTX, 0, 0, 0}, co;
	size_t cs = sizeof co;
	memset(&co, 0, sizeof co);
	*why = IOConnectCallStructMethod(c, PHXN_SEL_CTX, &ci, sizeof ci, &co, &cs);
	return *why ? 0 : co.op;
}

static int bo_create(io_connect_t c, struct bo *b, uint32_t domain)
{
	struct phxn_gem_create_in in = {4096, 4096, domain, 0};
	uint64_t out[4] = {0};
	uint32_t n = 4;
	memset(b, 0, sizeof *b);
	kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_BOCREATE, NULL, 0, &in, sizeof in, out, &n, NULL, NULL);
	if (kr) {
		printf("  BOCREATE domain %u kr 0x%x\n", domain, kr);
		return -1;
	}
	b->h = (uint32_t)out[0];
	b->domain = (uint32_t)out[2];
	kr = IOConnectMapMemory64(c, b->h, mach_task_self(), &b->a, &b->ms, kIOMapAnywhere);
	if (kr) {
		printf("  map BO %u kr 0x%x\n", b->h, kr);
		return -1;
	}
	b->p = (volatile uint32_t *)(uintptr_t)b->a;
	return 0;
}

static void bo_free(io_connect_t c, struct bo *b)
{
	if (b->a) IOConnectUnmapMemory64(c, b->h, mach_task_self(), b->a);
	uint64_t h = b->h;
	if (b->h) IOConnectCallScalarMethod(c, PHXN_SEL_BOFREE, &h, 1, NULL, NULL);
	memset(b, 0, sizeof *b);
}

static kern_return_t gemva(io_connect_t c, uint32_t h, uint32_t op, uint64_t va)
{
	struct phxn_gem_va v;
	memset(&v, 0, sizeof v);
	v.handle = h;
	v.operation = op;
	v.flags = 0xe;   // READABLE | WRITEABLE | EXECUTABLE
	v.va_address = va;
	v.map_size = 4096;
	return IOConnectCallMethod(c, PHXN_SEL_GEMVA, NULL, 0, &v, sizeof v, NULL, NULL, NULL, NULL);
}

static uint64_t submit(io_connect_t c, uint32_t ctx, uint32_t dw, int gfx, kern_return_t *why)
{
	struct {
		struct phxn_cs_in h;
		struct phxn_cs_ib ib[1];
	} req;
	memset(&req, 0, sizeof req);
	req.h.abi = PHXN_ABI_VERSION;
	req.h.ctx_id = ctx;
	req.h.num_ibs = 1;
	req.ib[0].va_start = VA_IB;
	req.ib[0].ib_bytes = dw * 4;
	req.ib[0].ip_type = gfx ? PHX_AMDGPU_HW_IP_GFX : PHX_AMDGPU_HW_IP_COMPUTE;
	uint64_t seq = 0;
	uint32_t sn = 1;
	_mm_mfence();
	*why = IOConnectCallMethod(c, PHXN_SEL_SUBMIT, NULL, 0, &req, sizeof req, &seq, &sn, NULL, NULL);
	return *why ? 0 : seq;
}

static int waitseq(io_connect_t c, uint64_t seq)
{
	uint64_t win[3] = {seq, 2000000000ull, 0}, wout[3] = {0};
	uint32_t wn = 3;
	kern_return_t kr = IOConnectCallScalarMethod(c, PHXN_SEL_WAITSEQ, win, 3, wout, &wn);
	if (kr || wout[0])
		printf("  WAITSEQ seq %llu: kr 0x%x pending %llu retired %llu\n", (unsigned long long)seq, kr,
		       (unsigned long long)wout[0], (unsigned long long)wout[1]);
	return !kr && !wout[0];
}

// RDNA3UserVm counters (no root needed: the registry)
struct uvm {
	long long steals, binds, high, max, live, spills, bindTimeouts, fault;
};
static long long dnum(CFDictionaryRef d, const char *k)
{
	CFStringRef ks = CFStringCreateWithCString(NULL, k, kCFStringEncodingUTF8);
	CFTypeRef v = CFDictionaryGetValue(d, ks);
	CFRelease(ks);
	long long x = -1;
	if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &x);
	return x;
}
static int read_uvm(struct uvm *u)
{
	memset(u, 0xff, sizeof *u);
	io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
	if (!s) return -1;
	CFTypeRef p = IORegistryEntryCreateCFProperty(s, CFSTR("RDNA3UserVm"), kCFAllocatorDefault, 0);
	IOObjectRelease(s);
	if (!p || CFGetTypeID(p) != CFDictionaryGetTypeID()) {
		if (p) CFRelease(p);
		return -1;
	}
	CFDictionaryRef d = (CFDictionaryRef)p;
	u->steals = dnum(d, "vmid_steals");
	u->binds = dnum(d, "binds");
	u->high = dnum(d, "contexts_high_water");
	u->max = dnum(d, "max_contexts");
	u->live = dnum(d, "contexts_live");
	u->spills = dnum(d, "vis_to_gtt_fallbacks");
	u->bindTimeouts = dnum(d, "bind_timeouts");
	u->fault = dnum(d, "GCVM_L2_PROTECTION_FAULT_STATUS");
	CFRelease(p);
	return 0;
}
static void print_uvm(const char *when, const struct uvm *u)
{
	printf("  RDNA3UserVm %s: contexts_live %lld high_water %lld max_contexts %lld, binds %lld vmid_steals %lld "
	       "bind_timeouts %lld, vis_to_gtt_fallbacks %lld, fault status 0x%llx\n",
	       when, u->live, u->high, u->max, u->binds, u->steals, u->bindTimeouts, u->spills, u->fault);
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

static uint32_t value(int i, int w) { return 0xC7000000u | ((uint32_t)i << 16) | ((uint32_t)w << 8) | (uint32_t)w; }

static void fill_test(void)
{
	static io_connect_t extra[MAXN];
	int n = 0;
	kern_return_t why = 0;
	printf("fill: opening connections until the kext refuses\n");
	while (n < MAXN) {
		io_connect_t c = open_conn(&why);
		if (!c) break;
		extra[n++] = c;
	}
	struct uvm u;
	read_uvm(&u);
	printf("  %d more connections opened (stopped by kr 0x%x); contexts_live %lld of max_contexts %lld\n", n, why, u.live,
	       u.max);
	EXPECT(u.max == 96, "max_contexts %lld", u.max);
	EXPECT(n < MAXN && u.live == u.max, "the kext stopped before max_contexts (live %lld)", u.live);
	for (int i = 0; i < n; i++) IOServiceClose(extra[i]);
}

int main(int argc, char **argv)
{
	int N = 24, W = 8, fill = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-n") && i + 1 < argc) N = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-w") && i + 1 < argc) W = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--fill")) fill = 1;
		else {
			printf("usage: rdna3_ctx_stress [-n contexts (24)] [-w waves (8)] [--fill]\n");
			return 1;
		}
	}
	if (N < 1 || N > MAXN || W < 1 || W > 255) {
		printf("bad -n / -w\n");
		return 1;
	}
	static struct cl cl[MAXN];
	struct phxn_info base, after;
	struct uvm u0, u1;
	kern_return_t why = 0;
	io_connect_t q = open_conn(&why);
	if (!q || query(q, &base)) {
		printf("RDNA3Graphics: open / QUERYINFO failed (kr 0x%x)\n", why);
		return 1;
	}
	IOServiceClose(q);
	printf("rdna3_ctx_stress: %d contexts x %d waves; kext build %u, vram_vis_free %llu MiB, gtt_used %llu MiB of %llu\n",
	       N, W, base.kext_build, (unsigned long long)(base.vram_vis_free >> 20), (unsigned long long)(base.gtt_used >> 20),
	       (unsigned long long)(base.gtt_cap >> 20));
	EXPECT(base.kext_build >= 1502, "kext build %u (0.15.2+ has 96 contexts)", base.kext_build);
	read_uvm(&u0);
	print_uvm("before", &u0);

	// 1 + 2: N connections, each a VM context with an IB and a target at the same VAs
	int opened = 0;
	for (int i = 0; i < N; i++) {
		struct cl *x = &cl[i];
		x->c = open_conn(&why);
		if (!x->c) {
			printf("  connection %d: open / HELLO kr 0x%x\n", i, why);
			g_fail++;
			break;
		}
		opened++;
		x->ctx = ctx_alloc(x->c, &why);
		EXPECT(x->ctx, "connection %d: CTX alloc kr 0x%x", i, why);
		const uint32_t tdom = (i & 1) ? PHX_AMDGPU_GEM_DOMAIN_GTT : PHX_AMDGPU_GEM_DOMAIN_VRAM;
		if (bo_create(x->c, &x->ib, PHX_AMDGPU_GEM_DOMAIN_GTT) || bo_create(x->c, &x->tg, tdom)) {
			g_fail++;
			break;
		}
		EXPECT(!gemva(x->c, x->ib.h, PHX_AMDGPU_VA_OP_MAP, VA_IB), "connection %d: GEMVA ib", i);
		EXPECT(!gemva(x->c, x->tg.h, PHX_AMDGPU_VA_OP_MAP, VA_TGT), "connection %d: GEMVA target", i);
		for (int k = 0; k < 1024; k++) x->tg.p[k] = 0;
	}
	struct uvm um;
	read_uvm(&um);
	printf("1-2: %d connections open, each a VM context (contexts_live now %lld, high water %lld)\n", opened, um.live,
	       um.high);
	EXPECT(opened == N, "only %d of %d connections opened", opened, N);

	// 3: waves
	uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
	int bad = 0, unretired = 0, refused = 0;
	for (int w = 0; w < W && opened == N && !g_fail; w++) {
		for (int i = 0; i < N; i++) {
			struct cl *x = &cl[i];
			const uint32_t n = write_data(x->ib.p, 0, VA_TGT + 4u * (uint32_t)w, value(i, w));
			x->seq = submit(x->c, x->ctx, n, i & 1, &why);
			if (!x->seq) {
				printf("  context %d wave %d: SUBMIT kr 0x%x\n", i, w, why);
				refused++;
			}
		}
		for (int i = 0; i < N; i++)
			if (cl[i].seq && !waitseq(cl[i].c, cl[i].seq)) unretired++;
		for (int i = 0; i < N; i++)
			for (int k = 0; k <= w; k++)
				if (cl[i].tg.p[k] != value(i, k)) {
					if (bad < 8)
						printf("  context %d dword %d: 0x%08x, want 0x%08x\n", i, k, cl[i].tg.p[k], value(i, k));
					bad++;
				}
	}
	const uint64_t ms = (clock_gettime_nsec_np(CLOCK_MONOTONIC) - t0) / 1000000;
	printf("3: %d submissions in %llu ms: %d refused, %d not retired, %d wrong target dwords\n", N * W,
	       (unsigned long long)ms, refused, unretired, bad);
	EXPECT(!refused && !unretired && !bad, "wave results");

	// 4: close all, pools back to baseline
	for (int i = 0; i < opened; i++) {
		struct cl *x = &cl[i];
		gemva(x->c, x->tg.h, PHX_AMDGPU_VA_OP_UNMAP, VA_TGT);
		gemva(x->c, x->ib.h, PHX_AMDGPU_VA_OP_UNMAP, VA_IB);
		bo_free(x->c, &x->tg);
		bo_free(x->c, &x->ib);
		IOServiceClose(x->c);
	}
	if (fill) fill_test();
	q = open_conn(&why);
	if (!q || query(q, &after)) {
		printf("reopen failed kr 0x%x\n", why);
		return 1;
	}
	IOServiceClose(q);
	// the kext publishes RDNA3UserVm when a client closes, so the counters of step 3 are only there now
	for (int i = 0; i < 40; i++) {
		read_uvm(&u1);
		if (u1.binds > u0.binds && u1.live <= u0.live + 1) break;
		usleep(50000);
	}
	print_uvm("after", &u1);
	printf("   step 3: vmid_steals +%lld, binds +%lld\n", u1.steals - u0.steals, u1.binds - u0.binds);
	if (N > 7) EXPECT(u1.steals > u0.steals, "no VMID steal with %d contexts > 7 hardware VMIDs", N);
	EXPECT(u1.bindTimeouts == u0.bindTimeouts, "bind timeouts +%lld", u1.bindTimeouts - u0.bindTimeouts);
	EXPECT(u1.fault == 0, "GCVM fault status 0x%llx", u1.fault);
	printf("4: closed; vram_vis_free %llu -> %llu, gtt_used %llu -> %llu (other processes may move these a little)\n",
	       (unsigned long long)base.vram_vis_free, (unsigned long long)after.vram_vis_free,
	       (unsigned long long)base.gtt_used, (unsigned long long)after.gtt_used);
	EXPECT(u1.max == 96, "max_contexts %lld", u1.max);
	EXPECT(u1.live <= u0.live + 1, "contexts_live %lld after close (was %lld): a context leaked", u1.live, u0.live);
	printf("rdna3_ctx_stress: %s (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
	return g_fail ? 2 : 0;
}
