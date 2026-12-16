// SPDX-License-Identifier: MIT
//
// rdna3_map_cap_test: task 048, more live GPU mappings on one N48N connection than the 1024 the kext allowed until
// 0.16.1. The HELLO / CTX / BOCREATE / GEMVA / SUBMIT / WAITSEQ calls follow tools/rdna3_submit_test.c (MIT, see
// THIRD_PARTY_NOTICES.md); the packets come from tools/fd3_shader.h.
//
//   1  --bos (default 2500) BOs live at once, GTT and Hi-VRAM, mapped in a shuffled VA order
//   2  compute work stores into BOs all over the table (also the 1023rd .. 1026th): each gets its value, before that 0
//   3  a map over a live range and an unmap of the wrong size are refused
//   4  SUBMIT call time with 8 mappings and with all of them
//   5  everything freed in another order, half of it without an unmap; then all of it again and the connection closed
//      with everything live: no new leak, TLB timeout or VM fault; the ioreg counters
//   --full  all 4095 handles: 4094 BOs mapped twice each plus the IB (8189 mappings), then one BO more: refused, bo_table_full counts it
// Exit 0 = PASS, 1 = setup error, 2 = a check failed. On 0.16.1 test 1 stops at 1024 mappings.
// build (guest): make map_cap_test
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

#define VA_IB    0x100000000ull
#define VA_BO    0xFFFF800200000000ull   // RADV's upper half
#define VA_ALIAS 0x200000000ull          // --full: the second mapping of each BO
#define STRIDE   0x20000ull              // 128 KiB apart, BOs are 4 or 64 KiB
#define MAX_N    4095
#define PROBES   48
#define RUNS     2000

static io_connect_t c;
static uint32_t ctx;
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
	uint64_t size, va;
	volatile uint32_t *p;
};
static struct bo ib, bo[MAX_N];
static int ord[MAX_N];

static double us(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e3; }
static int dcmp(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

static void shuffle(int n, uint32_t seed)
{
	for (int i = 0; i < n; i++) ord[i] = i;
	for (int i = n - 1; i > 0; i--) {
		seed = seed * 1664525u + 1013904223u;
		const int j = (int)((seed >> 8) % (uint32_t)(i + 1)), t = ord[i];
		ord[i] = ord[j];
		ord[j] = t;
	}
}

static int64_t prop(const char *key)   // a number of the ioreg RDNA3UserVm dictionary, -1 = absent
{
	int64_t v = -1;
	io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
	if (!s) return v;
	CFTypeRef d = IORegistryEntryCreateCFProperty(s, CFSTR("RDNA3UserVm"), kCFAllocatorDefault, 0);
	IOObjectRelease(s);
	if (d && CFGetTypeID(d) == CFDictionaryGetTypeID()) {
		CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
		CFTypeRef n = CFDictionaryGetValue((CFDictionaryRef)d, k);
		if (n && CFGetTypeID(n) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)n, kCFNumberSInt64Type, &v);
		CFRelease(k);
	}
	if (d) CFRelease(d);
	return v;
}

static int open_conn(uint64_t *build)
{
	io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
	if (!s) { printf("RDNA3Graphics not found\n"); return -1; }
	kern_return_t kr = IOServiceOpen(s, mach_task_self(), PHXN_UC_TYPE, &c);
	IOObjectRelease(s);
	if (kr) { printf("IOServiceOpen kr 0x%x\n", kr); return -1; }
	uint64_t in[2] = {PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR}, out[4] = {0};
	uint32_t n = 4;
	if ((kr = IOConnectCallScalarMethod(c, PHXN_SEL_HELLO, in, 2, out, &n))) { printf("HELLO kr 0x%x\n", kr); return -1; }
	if (build) *build = out[1];
	struct phxn_ctx ci = {PHX_AMDGPU_CTX_OP_ALLOC_CTX, 0, 0, 0}, co;
	size_t cs = sizeof co;
	memset(&co, 0, sizeof co);
	if ((kr = IOConnectCallStructMethod(c, PHXN_SEL_CTX, &ci, sizeof ci, &co, &cs))) { printf("CTX kr 0x%x\n", kr); return -1; }
	ctx = co.op;
	return 0;
}

static kern_return_t bo_create(struct bo *b, uint64_t size, int hi)
{
	struct phxn_gem_create_in in = {size, 4096, hi ? PHX_AMDGPU_GEM_DOMAIN_VRAM : PHX_AMDGPU_GEM_DOMAIN_GTT,
	                                hi ? PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS : 0};
	uint64_t out[4] = {0};
	uint32_t n = 4;
	memset(b, 0, sizeof *b);
	const kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_BOCREATE, NULL, 0, &in, sizeof in, out, &n, NULL, NULL);
	if (kr) return kr;
	b->h = (uint32_t)out[0];
	b->size = size;
	return 0;
}

static kern_return_t bo_cpu(struct bo *b)
{
	mach_vm_address_t a = 0;
	mach_vm_size_t sz = 0;
	const kern_return_t kr = IOConnectMapMemory64(c, b->h, mach_task_self(), &a, &sz, kIOMapAnywhere);
	b->p = kr ? NULL : (volatile uint32_t *)(uintptr_t)a;
	return kr;
}

static kern_return_t gemva(uint32_t h, uint32_t op, uint64_t va, uint64_t size)
{
	struct phxn_gem_va v;
	memset(&v, 0, sizeof v);
	v.handle = h;
	v.operation = op;
	v.flags = 0xe;   // READABLE | WRITEABLE | EXECUTABLE, as RADV for every BO
	v.va_address = va;
	v.map_size = size;
	return IOConnectCallMethod(c, PHXN_SEL_GEMVA, NULL, 0, &v, sizeof v, NULL, NULL, NULL, NULL);
}

static void bo_free(struct bo *b)
{
	if (b->p) IOConnectUnmapMemory64(c, b->h, mach_task_self(), (mach_vm_address_t)(uintptr_t)b->p);
	uint64_t h = b->h;
	const kern_return_t kr = IOConnectCallScalarMethod(c, PHXN_SEL_BOFREE, &h, 1, NULL, NULL);
	EXPECT(!kr, "BOFREE kr 0x%x", kr);
	memset(b, 0, sizeof *b);
}

static int submit(uint64_t va, uint32_t dw, uint64_t *seq)
{
	struct {
		struct phxn_cs_in h;
		struct phxn_cs_ib ib[1];
	} req;
	memset(&req, 0, sizeof req);
	req.h.abi = PHXN_ABI_VERSION;
	req.h.ctx_id = ctx;
	req.h.num_ibs = 1;
	req.ib[0].va_start = va;
	req.ib[0].ib_bytes = dw * 4;
	req.ib[0].ip_type = PHX_AMDGPU_HW_IP_COMPUTE;
	uint32_t n = 1;
	_mm_mfence();
	const kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_SUBMIT, NULL, 0, &req, sizeof req, seq, &n, NULL, NULL);
	if (kr) printf("  SUBMIT kr 0x%x\n", kr);
	return kr ? -1 : 0;
}

static int wait_seq(uint64_t seq)
{
	uint64_t in[3] = {seq, 2000000000ull, 0}, out[3] = {0};
	uint32_t n = 3;
	const kern_return_t kr = IOConnectCallScalarMethod(c, PHXN_SEL_WAITSEQ, in, 3, out, &n);
	if (kr || out[0]) printf("  WAITSEQ kr 0x%x, pending %llu\n", kr, (unsigned long long)out[0]);
	return kr || out[0] ? -1 : 0;
}

// the median time of the SUBMIT call itself; the IB is the store shader into `dst`
static double submit_us(uint64_t dst)
{
	static double t[RUNS];
	uint32_t w[96];
	const uint32_t n = fd3_ib(w, VA_IB + 0x800, dst, dst + 8);
	for (uint32_t i = 0; i < n; i++) ib.p[i] = w[i];
	for (int i = 0; i < RUNS; i++) {
		uint64_t seq = 0;
		const double a = us();
		if (submit(VA_IB, n, &seq)) { g_fail++; return 0; }
		t[i] = us() - a;
		if (wait_seq(seq)) { g_fail++; return 0; }
	}
	qsort(t, RUNS, sizeof t[0], dcmp);
	return t[RUNS / 2];
}

static int is_hi(int i) { return i % 4 == 3; }

// from..n: created in index order, mapped at shuffled VAs. Returns how many are live and mapped.
static int alloc_to(int from, int n, int alias)
{
	double t0 = us();
	for (int i = from; i < n; i++) {
		const uint64_t size = is_hi(i) ? 65536 : 4096;
		kern_return_t kr = bo_create(&bo[i], size, is_hi(i));
		if (kr) { printf("  FAIL: BOCREATE %d kr 0x%x\n", i, kr); g_fail++; return i; }
		bo[i].va = VA_BO + (uint64_t)ord[i] * STRIDE;
		kr = gemva(bo[i].h, PHX_AMDGPU_VA_OP_MAP, bo[i].va, size);
		if (!kr && alias) kr = gemva(bo[i].h, PHX_AMDGPU_VA_OP_MAP, VA_ALIAS + (uint64_t)ord[i] * STRIDE, size);
		if (kr) {
			printf("  FAIL: GEMVA of BO %d kr 0x%x (with the IB's, %d mappings are live)\n", i, kr, (alias ? 2 * i : i) + 1);
			g_fail++;
			bo_free(&bo[i]);
			return i;
		}
	}
	printf("  %d BOs live and mapped%s, %.1f us for each new one\n", n, alias ? " twice" : "", (us() - t0) / (n - from));
	return n;
}

static void probe(int n, int alias)
{
	int pick[PROBES + 4], k = 0, wrong = 0;
	for (int i = 0; i < PROBES; i++) pick[k++] = (int)((int64_t)i * (n - 1) / (PROBES - 1));
	for (int i = 1022; i < 1026 && i < n; i++) pick[k++] = i;
	for (int j = 0; j < k; j++) {
		while (pick[j] > 0 && is_hi(pick[j])) pick[j]--;   // a GTT BO: the CPU reads it
		struct bo *b = &bo[pick[j]];
		if (!b->p && bo_cpu(b)) { printf("  CPU map failed\n"); g_fail++; return; }
		b->p[0] = b->p[4] = 0;
	}
	uint32_t w[96];
	for (int j = 0; j < k; j++) {
		struct bo *b = &bo[pick[j]];
		const uint64_t va = alias && (j & 1) ? VA_ALIAS + (uint64_t)ord[pick[j]] * STRIDE : b->va;
		if (j && pick[j] != pick[j - 1] && b->p[0]) wrong++;   // written before its turn (a pick may repeat)
		b->p[0] = b->p[4] = 0;
		const uint32_t m = fd3_ib(w, VA_IB + 0x800, va, va + 16);
		for (uint32_t i = 0; i < m; i++) ib.p[i] = w[i];
		uint64_t seq = 0;
		if (submit(VA_IB, m, &seq) || wait_seq(seq)) { g_fail++; return; }
		if (b->p[0] != FD3_VALUE || b->p[4] != FD3_MARKER) wrong++;
	}
	printf("  %d stores into BOs 0 .. %d: %d wrong\n", k, n - 1, wrong);
	EXPECT(!wrong, "stores did not arrive where they belong");
}

static int setup(uint64_t *build)
{
	if (open_conn(build)) return -1;
	if (bo_create(&ib, 4096, 0) || bo_cpu(&ib) || gemva(ib.h, PHX_AMDGPU_VA_OP_MAP, VA_IB, 4096)) {
		printf("IB setup failed\n");
		return -1;
	}
	uint32_t sh[16];
	const uint32_t n = fd3_shader(sh);
	for (uint32_t i = 0; i < n; i++) ib.p[0x800 / 4 + i] = sh[i];
	return 0;
}

int main(int argc, char **argv)
{
	int want = 2500, full = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--full")) full = 1;
		else if (!strcmp(argv[i], "--bos") && i + 1 < argc) want = atoi(argv[++i]);
		else want = 0;
	}
	if (want < 16 || want > MAX_N - 1) {
		printf("usage: rdna3_map_cap_test [--bos 16..%d] [--full]\n", MAX_N - 1);
		return 1;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	const int64_t leaks0 = prop("client_leaks"), tlb0 = prop("tlb_timeouts"), mf0 = prop("map_table_full"),
	              bf0 = prop("bo_table_full"), fails0 = prop("map_fails");
	uint64_t build = 0;
	if (setup(&build)) return 1;
	printf("kext build %llu\ntest 1: %d BOs\n", (unsigned long long)build, want);
	shuffle(want, 48);
	int n = alloc_to(0, 8, 0);
	const double few = submit_us(bo[0].va);
	n = alloc_to(8, want, 0);
	printf("test 2: work\n");
	probe(n, 0);
	printf("test 3: refusals\n");
	kern_return_t kr = gemva(bo[1].h, PHX_AMDGPU_VA_OP_MAP, bo[n / 2 & ~3].va, 4096);
	EXPECT(kr == kIOReturnBadArgument, "map over a live range: kr 0x%x", kr);
	kr = gemva(bo[n - 1].h, PHX_AMDGPU_VA_OP_UNMAP, bo[n - 1].va, bo[n - 1].size + 4096);
	EXPECT(kr == kIOReturnBadArgument, "unmap of the wrong size: kr 0x%x", kr);
	kr = gemva(bo[0].h, PHX_AMDGPU_VA_OP_UNMAP, bo[1].va, bo[1].size);
	EXPECT(kr == kIOReturnBadArgument, "unmap of another BO's range: kr 0x%x", kr);
	const double many = submit_us(bo[0].va);
	printf("test 4: SUBMIT call, median of %d: %.2f us with 9 mappings, %.2f us with %d\n", RUNS, few, many, n + 1);

	printf("test 5: free, again, close with everything live\n");
	for (int i = 0; i < n; i++) {
		const int k = (int)(((int64_t)i * 1009 + 7) % n);   // 1009 is prime and no --bos value of interest divides by it
		if (!bo[k].h) continue;
		if (k & 1) {
			kr = gemva(bo[k].h, PHX_AMDGPU_VA_OP_UNMAP, bo[k].va, bo[k].size);
			EXPECT(!kr, "unmap %d kr 0x%x", k, kr);
		}
		bo_free(&bo[k]);
	}
	for (int i = 0; i < n; i++) if (bo[i].h) bo_free(&bo[i]);
	shuffle(want, 4848);
	n = alloc_to(0, want, 0);
	probe(n, 0);
	IOServiceClose(c);
	memset(bo, 0, sizeof bo);

	if (full) {
		printf("--full: every handle, two mappings each\n");
		if (setup(NULL)) return 1;
		shuffle(MAX_N - 1, 484848);
		n = alloc_to(0, MAX_N - 1, 1);
		probe(n, 1);
		struct bo x;
		kr = bo_create(&x, 4096, 0);
		EXPECT(kr == kIOReturnNoResources, "one BO past the table: kr 0x%x", kr);
		IOServiceClose(c);
	}
	usleep(200000);   // the last close publishes the counters
	const int64_t leaks = prop("client_leaks"), tlb = prop("tlb_timeouts"), flt = prop("GCVM_L2_PROTECTION_FAULT_STATUS"),
	              mf = prop("map_table_full"), bf = prop("bo_table_full"), mh = prop("maps_high_water"),
	              bh = prop("bos_high_water"), fails = prop("map_fails");
	printf("  client_leaks %lld -> %lld, tlb_timeouts %lld -> %lld, map_fails %lld -> %lld, VM fault status 0x%llx\n",
	       (long long)leaks0, (long long)leaks, (long long)tlb0, (long long)tlb, (long long)fails0, (long long)fails,
	       (unsigned long long)flt);
	printf("  map_table_full %lld -> %lld, bo_table_full %lld -> %lld, maps_high_water %lld, bos_high_water %lld\n",
	       (long long)mf0, (long long)mf, (long long)bf0, (long long)bf, (long long)mh, (long long)bh);
	EXPECT(leaks == leaks0 && tlb == tlb0 && fails == fails0 && flt == 0, "leak, TLB timeout, failed map or VM fault");
	if (build >= 1602) {
		EXPECT(mf == mf0, "map_table_full grew");
		EXPECT(mh >= (full ? 2 * (MAX_N - 1) : want) + 1, "maps_high_water %lld too low", (long long)mh);
		EXPECT(bh >= (full ? MAX_N : want + 1), "bos_high_water %lld too low", (long long)bh);
		EXPECT(full ? bf > bf0 : bf == bf0, "bo_table_full %lld -> %lld", (long long)bf0, (long long)bf);
	}
	printf("RESULT: %s (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
	return g_fail ? 2 : 0;
}
