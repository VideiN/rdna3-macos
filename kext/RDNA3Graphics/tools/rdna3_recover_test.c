// SPDX-License-Identifier: MIT
// rdna3_recover_test: task 029 (W4) live test of the per-VMID SQ_CMD soft recovery of RDNA3Graphics 0.13.0.
// Uses the N48N user client exactly as rdna3_submit_test (tools/rdna3_submit_test.c, MIT, after Vermilion's
// submit_test.c) and the FD-3 compute shader of tools/fd3_shader.h (Vermilion, MIT). See THIRD_PARTY_NOTICES.md.
//
// Phases (argv[1], letters in order; default "cab"), each after C0 (a normal dispatch) and each its own submission:
//   c  a wave that can never end on its own, every store MAPPED: s_sleep / s_branch forever after the marker. No fault
//      at all: only the kext's no-fault (job->vmid, answer 029-2) SQ_CMD kill can retire it. RDNA3Recover attempts and
//      ok +1, trigger "stall", the WAITSEQ comes back retired.
//   a  the FD-3 shader with its first store to an unmapped VA inside the BO's own page-table leaf (GV + 1 MiB: the
//      PDB0 entry exists, the PTE is 0): a PTE-level miss.
//   b  the same to 0xDEAD00000000 (no PDB2 entry: a top-level miss). The live s2 run of 0.13.0 b1 saw this stall
//      with no fault latched (STATUS 0, no IV) and the GPU busy.
//   a / b are reported as observed (retired by itself, or after the recovery and with which trigger, the stall dump
//   before / after); their fence must retire one way or the other.
//   A fence that never comes back ends the run at once (exit 3, WEDGED): nothing more is submitted.
//   C  afterwards: the normal FD-3 dispatch on the same context and on a new connection, fault STATUS read back.
// Exit 0 = PASS, 1 = setup error, 2 = a check failed, 3 = a fence never retired. Run as root (fault STATUS through READREGS).
// build (guest): make recover_test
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
#include "tools/fd3_shader.h"

#define VA_LOW     0x100000000ull
#define VA_UNMAPPED 0x0000DEAD00000000ull

static io_connect_t c;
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
	uint32_t h;
	uint64_t size;
	volatile uint32_t *p;
	mach_vm_address_t a;
	mach_vm_size_t ms;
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
	printf("  HELLO: kext build %llu\n", (unsigned long long)hout[1]);
	return 0;
}

static void close_conn(void)
{
	IOServiceClose(c);
	c = 0;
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

static int bo_create(struct bo *b, uint64_t size)
{
	struct phxn_gem_create_in in = {size, 4096, PHX_AMDGPU_GEM_DOMAIN_GTT, 0};
	uint64_t out[4] = {0};
	uint32_t n = 4;
	memset(b, 0, sizeof *b);
	kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_BOCREATE, NULL, 0, &in, sizeof in, out, &n, NULL, NULL);
	if (kr) {
		printf("BOCREATE kr 0x%x\n", kr);
		return -1;
	}
	b->h = (uint32_t)out[0];
	b->size = size;
	kr = IOConnectMapMemory64(c, b->h, mach_task_self(), &b->a, &b->ms, kIOMapAnywhere);
	if (kr) {
		printf("map BO kr 0x%x\n", kr);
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
	v.flags = 0xe;
	v.va_address = va;
	v.map_size = size;
	return IOConnectCallMethod(c, PHXN_SEL_GEMVA, NULL, 0, &v, sizeof v, NULL, NULL, NULL, NULL);
}

static uint64_t submit(uint32_t ctx, uint64_t ibva, uint32_t dw)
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
	req.ib[0].ip_type = PHX_AMDGPU_HW_IP_COMPUTE;
	uint64_t seq = 0;
	uint32_t sn = 1;
	_mm_mfence();
	kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_SUBMIT, NULL, 0, &req, sizeof req, &seq, &sn, NULL, NULL);
	if (kr) {
		printf("  SUBMIT kr 0x%x\n", kr);
		return 0;
	}
	return seq;
}

// 1 when retired; *us = the call's duration
static int waitseq(uint64_t seq, uint64_t timeoutNs, uint64_t *us)
{
	uint64_t win[3] = {seq, timeoutNs, 0}, wout[3] = {0};
	uint32_t wn = 3;
	const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
	kern_return_t kr = IOConnectCallScalarMethod(c, PHXN_SEL_WAITSEQ, win, 3, wout, &wn);
	const uint64_t d = (clock_gettime_nsec_np(CLOCK_MONOTONIC) - t0) / 1000;
	if (us) *us = d;
	printf("  WAITSEQ seq %llu (timeout %llu ms): kr 0x%x pending %llu retired %llu emitted %llu (%llu us)\n",
	       (unsigned long long)seq, (unsigned long long)(timeoutNs / 1000000), kr, (unsigned long long)wout[0],
	       (unsigned long long)wout[1], (unsigned long long)wout[2], (unsigned long long)d);
	return !kr && !wout[0];
}

static int read_fault(uint32_t st[3])
{
	uint64_t in[3] = {0x2828, 3, 0xFFFFFFFFull};
	size_t sz = 3 * sizeof(uint32_t);
	memset(st, 0, sz);
	kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_READREGS, in, 3, NULL, 0, NULL, NULL, st, &sz);
	if (kr) {
		printf("  READREGS kr 0x%x (run as root)\n", kr);
		return -1;
	}
	printf("  GCVM_L2_PROTECTION_FAULT_STATUS 0x%08x (VMID %u CID 0x%x %s%s%s) ADDR 0x%x_%08x\n", st[0],
	       (st[0] >> 20) & 15, (st[0] >> 9) & 0x1ff, (st[0] >> 18) & 1 ? "write" : "read",
	       (st[0] >> 8) & 1 ? " MAPPING" : "", (st[0] >> 4) & 15 ? " PERM" : "", st[2], st[1]);
	return 0;
}

// RDNA3Recover.<key> (-1 when absent)
static long long rec_num(const char *key)
{
	io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
	if (!s) return -1;
	long long v = -1;
	CFTypeRef d = IORegistryEntryCreateCFProperty(s, CFSTR("RDNA3Recover"), kCFAllocatorDefault, 0);
	if (d && CFGetTypeID(d) == CFDictionaryGetTypeID()) {
		CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
		CFTypeRef x = CFDictionaryGetValue((CFDictionaryRef)d, k);
		if (x && CFGetTypeID(x) == CFNumberGetTypeID())
			CFNumberGetValue((CFNumberRef)x, kCFNumberLongLongType, &v);
		else if (x && CFGetTypeID(x) == CFBooleanGetTypeID())
			v = CFBooleanGetValue((CFBooleanRef)x);
		CFRelease(k);
	}
	if (d) CFRelease(d);
	IOObjectRelease(s);
	return v;
}

static CFTypeRef rec_get(const char *key)
{
	io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
	if (!s) return NULL;
	CFTypeRef x = NULL;
	CFTypeRef d = IORegistryEntryCreateCFProperty(s, CFSTR("RDNA3Recover"), kCFAllocatorDefault, 0);
	if (d && CFGetTypeID(d) == CFDictionaryGetTypeID()) {
		CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
		x = CFDictionaryGetValue((CFDictionaryRef)d, k);
		if (x) CFRetain(x);
		CFRelease(k);
	}
	if (d) CFRelease(d);
	IOObjectRelease(s);
	return x;
}

static const char *rec_str(const char *key, char *buf, size_t n)
{
	snprintf(buf, n, "?");
	CFTypeRef x = rec_get(key);
	if (x && CFGetTypeID(x) == CFStringGetTypeID()) CFStringGetCString((CFStringRef)x, buf, (CFIndex)n, kCFStringEncodingUTF8);
	if (x) CFRelease(x);
	return buf;
}

static void dump_kv(const void *k, const void *v, void *ctx)
{
	(void)ctx;
	char kb[64] = "?";
	long long n = -1;
	CFStringGetCString((CFStringRef)k, kb, sizeof(kb), kCFStringEncodingUTF8);
	if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n);
	else if (CFGetTypeID(v) == CFStringGetTypeID()) {
		char vb[32] = "";
		CFStringGetCString((CFStringRef)v, vb, sizeof(vb), kCFStringEncodingUTF8);
		printf("    %-34s %s\n", kb, vb);
		return;
	}
	printf("    %-34s 0x%08llx\n", kb, (unsigned long long)n & 0xFFFFFFFFull);
}

static void rec_dump(const char *key)
{
	CFTypeRef x = rec_get(key);
	if (x && CFGetTypeID(x) == CFDictionaryGetTypeID()) {
		printf("  %s:\n", key);
		CFDictionaryApplyFunction((CFDictionaryRef)x, dump_kv, NULL);
	}
	if (x) CFRelease(x);
}

static void rec_print(const char *when)
{
	printf("  RDNA3Recover (%s): enabled %lld attempts %lld ok %lld failed %lld refused %lld last_vmid %lld "
	       "last_addr 0x%llx last_cid 0x%llx last_tries %lld\n",
	       when, rec_num("enabled"), rec_num("attempts"), rec_num("ok"), rec_num("failed"), rec_num("refused"),
	       rec_num("last_vmid"), (unsigned long long)rec_num("last_addr"), (unsigned long long)rec_num("last_cid"),
	       rec_num("last_tries"));
}

// the c shader: the fd3 first store, its waitcnt, the marker, then s_sleep / s_branch forever (never s_endpgm)
#define G11_S_SLEEP 3u
#define G11_S_BRANCH 32u
static uint32_t stall_shader(uint32_t *s)
{
	uint32_t n = 0;
	s[n++] = g11_vop1(G11_V_MOV_B32, 0, G11_SRC_ZERO);
	s[n++] = g11_vop1(G11_V_MOV_B32, 1, G11_SRC_LIT); s[n++] = FD3_VALUE;
	s[n++] = g11_global0(G11_GLOBAL_STORE_B32, 0); s[n++] = g11_flat1(0, 1, 0, 0);   // v0, v1, s[0:1]
	s[n++] = g11_sopk(G11_S_WAITCNT_VSCNT, G11_NULL, 0);
	s[n++] = g11_vop1(G11_V_MOV_B32, 2, G11_SRC_LIT); s[n++] = FD3_MARKER;
	s[n++] = g11_global0(G11_GLOBAL_STORE_B32, 0); s[n++] = g11_flat1(0, 2, 2, 0);   // v0, v2, s[2:3]
	s[n++] = g11_sopk(G11_S_WAITCNT_VSCNT, G11_NULL, 0);
	s[n++] = g11_sopp(G11_S_SLEEP, 10);
	s[n++] = g11_sopp(G11_S_BRANCH, 0xFFFEu);   // back to the s_sleep (PC + 4 + simm16 * 4)
	s[n++] = g11_sopp(G11_S_ENDPGM, 0);         // never reached
	return n;
}

// one dispatch of `sh` with store -> store_va, marker -> the BO at +0x3000; returns 1 when the fence retired
static int dispatch(uint32_t ctx, struct bo *g, uint64_t gv, const uint32_t *sh, uint32_t shn, uint64_t store_va,
                    uint64_t firstNs, uint64_t secondNs, int *retiredFirst, uint64_t *usTotal)
{
	g->p[0x3000 / 4] = 0;
	g->p[0x3010 / 4] = 0x5EED5EEDu;
	uint32_t ibw[96];
	const uint32_t n = fd3_ib(ibw, gv + 0x800, store_va, gv + 0x3000);
	for (uint32_t i = 0; i < shn; i++) g->p[0x800 / 4 + i] = sh[i];
	for (uint32_t i = 0; i < n; i++) g->p[i] = ibw[i];
	_mm_sfence();
	const uint64_t seq = submit(ctx, gv, n);
	if (!seq) return 0;
	uint64_t us1 = 0, us2 = 0;
	int ok = waitseq(seq, firstNs, &us1);
	if (retiredFirst) *retiredFirst = ok;
	if (!ok && secondNs) ok = waitseq(seq, secondNs, &us2);
	if (usTotal) *usTotal = us1 + us2;
	return ok;
}

static int run_normal(uint32_t ctx, struct bo *g, uint64_t gv, const char *what)
{
	uint32_t sh[16];
	const uint32_t shn = fd3_shader(sh);
	const int ok = dispatch(ctx, g, gv, sh, shn, gv + 0x3010, 2000000000ull, 0, NULL, NULL);
	printf("  %s: value 0x%08x (want c0ffee03), marker 0x%08x (want 5eed0003)\n", what, g->p[0x3010 / 4], g->p[0x3000 / 4]);
	EXPECT(ok && g->p[0x3010 / 4] == FD3_VALUE && g->p[0x3000 / 4] == FD3_MARKER, "%s", what);
	return ok;
}

// one injection: returns 0 when the fence retired (by itself or after the recovery), 3 when it never did
static int inject(char ph, uint32_t ctx, struct bo *g, uint64_t gv)
{
	uint32_t sh[16], st[3];
	uint32_t shn;
	uint64_t va;
	const char *what;
	if (ph == 'c') {
		shn = stall_shader(sh);
		va = gv + 0x3010;
		what = "c: endless wave, every store mapped (no fault): only the no-fault SQ_CMD kill ends it";
	} else if (ph == 'a') {
		shn = fd3_shader(sh);
		va = gv + 0x100000;
		what = "a: FD-3 store to an unmapped VA inside the BO's page-table leaf (PTE-level miss)";
	} else {
		shn = fd3_shader(sh);
		va = VA_UNMAPPED;
		what = "b: FD-3 store to 0xDEAD00000000 (no PDB2 entry: top-level miss)";
	}
	printf("%s\n  store VA 0x%llx\n", what, (unsigned long long)va);
	const long long a0 = rec_num("attempts"), ok0 = rec_num("ok");
	int first = 0;
	uint64_t us = 0;
	const int ok = dispatch(ctx, g, gv, sh, shn, va, 300000000ull, 2000000000ull, &first, &us);
	const long long a1 = rec_num("attempts"), ok1 = rec_num("ok");
	char trig[32], res[48];
	rec_str("last_trigger", trig, sizeof(trig));
	rec_str("last_result", res, sizeof(res));
	read_fault(st);
	printf("  %c: fence %s after %llu us (first 300 ms wait %s); marker 0x%08x; recovery attempts +%lld ok +%lld; "
	       "last %s trigger %s target VMID %lld job VMID %lld queue %lld writes %lld mismatch %lld; STATUS now 0x%08x\n",
	       ph, ok ? "RETIRED" : "NOT retired", (unsigned long long)us, first ? "retired" : "timed out", g->p[0x3000 / 4],
	       a1 - a0, ok1 - ok0, res, trig, rec_num("last_vmid"), rec_num("last_job_vmid"), rec_num("last_job_queue"),
	       rec_num("last_writes"), rec_num("last_mismatch"), st[0]);
	if (a1 != a0) {
		rec_dump("stall_dump_before");
		rec_dump("stall_dump_after");
	}
	if (!ok) {
		printf("  %c: WEDGED - the fence never retired; stopping here (nothing more is submitted)\n", ph);
		return 3;
	}
	if (ph == 'c') {
		EXPECT(!first, "c: an endless wave cannot retire by itself");
		EXPECT(a1 - a0 == 1 && ok1 - ok0 == 1, "c: exactly one recovery, ok");
		EXPECT(strcmp(trig, "stall") == 0, "c: trigger stall (%s)", trig);
		EXPECT(rec_num("last_vmid") >= 1 && rec_num("last_vmid") <= 7, "c: user VMID");
		EXPECT(rec_num("last_vmid") == rec_num("last_job_vmid"), "c: the job's VMID");
		EXPECT(st[0] == 0, "c: no fault latched (0x%08x)", st[0]);
		EXPECT(g->p[0x3000 / 4] == FD3_MARKER, "c: the marker before the loop");
	} else if (first) {
		EXPECT(a1 == a0, "%c: no recovery when the fence retired by itself", ph);
	} else {
		EXPECT(a1 - a0 == 1 && ok1 - ok0 == 1, "%c: exactly one recovery, ok", ph);
	}
	return 0;
}

int main(int argc, char **argv)
{
	const char *phases = argc > 1 ? argv[1] : "cab";
	if (argc > 2 || strspn(phases, "cabn") != strlen(phases) || !*phases) {
		printf("usage: sudo rdna3_recover_test [phases]   (task 029 W4; phases from c a b in order, default cab; n = none)\n");
		return 1;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (geteuid() != 0) printf("note: not root - the fault STATUS cannot be read\n");
	if (open_conn()) return 1;
	rec_print("before");
	if (rec_num("enabled") != 1) {
		printf("RESULT: FAIL (soft recovery not enabled in the kext)\n");
		return 2;
	}
	const long long a0 = rec_num("attempts"), ok0 = rec_num("ok");
	uint32_t st[3];
	const uint32_t ctx = ctx_alloc();
	struct bo g;
	if (!ctx || bo_create(&g, 0x4000)) return 1;
	const uint64_t GV = VA_LOW + 0x200000;
	if (gemva(g.h, PHX_AMDGPU_VA_OP_MAP, GV, 0x4000)) {
		printf("GEMVA kr\n");
		return 1;
	}
	printf("C0: a normal dispatch first\n");
	run_normal(ctx, &g, GV, "C0 normal fd3");
	read_fault(st);
	printf("  fault STATUS before the injections 0x%08x\n", st[0]);
	for (const char *p = phases; *p; p++) {
		if (*p == 'n') continue;
		if (inject(*p, ctx, &g, GV)) {
			rec_print("wedged");
			printf("RESULT: WEDGED (%d failure%s before)\n", g_fail, g_fail == 1 ? "" : "s");
			return 3;
		}
		rec_print("after");
		printf("  normal dispatch right after %c, same context\n", *p);
		run_normal(ctx, &g, GV, "after-injection normal fd3");
	}

	printf("C: the same context and a new connection keep working\n");
	run_normal(ctx, &g, GV, "C1 normal fd3, same context");
	read_fault(st);
	printf("  C1: fault STATUS 0x%08x\n", st[0]);
	gemva(g.h, PHX_AMDGPU_VA_OP_UNMAP, GV, 0x4000);
	bo_free(&g);
	close_conn();
	if (open_conn()) return 1;
	const uint32_t ctx2 = ctx_alloc();
	if (!ctx2 || bo_create(&g, 0x4000) || gemva(g.h, PHX_AMDGPU_VA_OP_MAP, GV, 0x4000)) return 1;
	run_normal(ctx2, &g, GV, "C2 normal fd3, new connection");
	read_fault(st);
	printf("  C2: fault STATUS 0x%08x\n", st[0]);
	gemva(g.h, PHX_AMDGPU_VA_OP_UNMAP, GV, 0x4000);
	bo_free(&g);
	close_conn();
	rec_print("end");
	printf("totals: recovery attempts +%lld ok +%lld over the run\n", rec_num("attempts") - a0, rec_num("ok") - ok0);
	printf("RESULT: %s (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
	return g_fail ? 2 : 0;
}
