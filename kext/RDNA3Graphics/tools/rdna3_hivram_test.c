// SPDX-License-Identifier: MIT
//
// rdna3_hivram_test: task 044, VRAM above the 1 GiB BAR0 ("Hi-VRAM") through the N48N user client.
// The HELLO / CTX / BOCREATE / GEMVA / SUBMIT / WAITSEQ calls follow tools/rdna3_submit_test.c (MIT, see
// THIRD_PARTY_NOTICES.md); the packets come from tools/fd3_shader.h. The copy shader, its checks and the pattern are ours.
//
//   1  QUERYINFO: vram_hi_total >= 20 GiB
//   2  --bos x --mib (default 10 x 256 MiB = 2.5 GiB) BOs with NO_CPU_ACCESS: each PLACED_HI_POOL | ZEROED, no CPU mapping,
//      vram_hi_free down by at least that much; a CPU_ACCESS_REQUIRED BO still comes from the visible pool and maps
//   3  all mapped into the GPU VA; a compute shader copies each one to a GTT BO: every byte reads 0
//   4  a pattern (no two dwords alike over all BOs) goes GTT -> Hi-VRAM into every BO, and only then every BO is read
//      back and compared, so two BOs or addresses sharing memory would show
//   5  everything freed and allocated again: the memory written in 4 reads 0 for its next owner
//   6  connection closed: vram_hi_free back to the start, no VM fault, no new leak, nothing quarantined
//   --big   also 3 BOs of 4 GiB, mapped together (one context past the old 8 GiB page-table cap), ends checked
//   --dry   accept any placement: runs the same copies on an older kext, or with -rdna3-nohivram
// Exit 0 = PASS, 1 = setup error, 2 = a check failed.
// build (guest): make hivram_test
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

#define MIB (1ull << 20)
#define VA_LOW  0x100000000ull          // IB, shader
#define VA_GTT  0x110000000ull          // the two GTT staging BOs
#define VA_HI   0xFFFF800200000000ull   // Hi-VRAM BOs, in RADV's upper half
#define PIECE   (64 * MIB)
#define MAX_BOS 64

static io_connect_t c;
static uint32_t ctx;
static int g_fail, g_dry;

#define EXPECT(cond, ...)                   \
	do {                                    \
		if (!(cond)) {                      \
			printf("  FAIL: " __VA_ARGS__); \
			printf("\n");                   \
			g_fail++;                       \
		}                                   \
	} while (0)

struct bo {
	uint32_t h, domain, bits;
	uint64_t size;
	volatile uint32_t *p;
	mach_vm_address_t a;
};

static double ms(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1e6; }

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

static struct phxn_info query(void)
{
	struct phxn_info i;
	size_t sz = sizeof i;
	memset(&i, 0, sizeof i);
	if (IOConnectCallStructMethod(c, PHXN_SEL_QUERYINFO, NULL, 0, &i, &sz)) { printf("QUERYINFO failed\n"); exit(1); }
	return i;
}

static kern_return_t bo_create(struct bo *b, uint64_t size, uint32_t domain, uint64_t flags)
{
	struct phxn_gem_create_in in = {size, 4096, domain, flags};
	uint64_t out[4] = {0};
	uint32_t n = 4;
	memset(b, 0, sizeof *b);
	kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_BOCREATE, NULL, 0, &in, sizeof in, out, &n, NULL, NULL);
	if (kr) return kr;
	b->h = (uint32_t)out[0];
	b->size = size;
	b->domain = (uint32_t)out[2];
	b->bits = (uint32_t)out[3];
	return 0;
}

static kern_return_t bo_map(struct bo *b)
{
	mach_vm_size_t sz = 0;
	kern_return_t kr = IOConnectMapMemory64(c, b->h, mach_task_self(), &b->a, &sz, kIOMapAnywhere);
	if (kr) b->a = 0;
	b->p = (volatile uint32_t *)(uintptr_t)b->a;
	return kr;
}

static void bo_free(struct bo *b)
{
	if (b->a) IOConnectUnmapMemory64(c, b->h, mach_task_self(), b->a);
	uint64_t h = b->h;
	if (h) {
		const kern_return_t kr = IOConnectCallScalarMethod(c, PHXN_SEL_BOFREE, &h, 1, NULL, NULL);
		EXPECT(!kr, "BOFREE kr 0x%x", kr);
	}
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

static int run_ib(uint32_t dw)   // the IB at VA_LOW on KCQ0, waited for
{
	struct {
		struct phxn_cs_in h;
		struct phxn_cs_ib ib[1];
	} req;
	memset(&req, 0, sizeof req);
	req.h.abi = PHXN_ABI_VERSION;
	req.h.ctx_id = ctx;
	req.h.num_ibs = 1;
	req.ib[0].va_start = VA_LOW;
	req.ib[0].ib_bytes = dw * 4;
	req.ib[0].ip_type = PHX_AMDGPU_HW_IP_COMPUTE;
	uint64_t seq = 0;
	uint32_t n = 1;
	_mm_mfence();
	kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_SUBMIT, NULL, 0, &req, sizeof req, &seq, &n, NULL, NULL);
	if (kr) { printf("  SUBMIT kr 0x%x\n", kr); return -1; }
	uint64_t in[3] = {seq, 2000000000ull, 0}, out[3] = {0};
	n = 3;
	kr = IOConnectCallScalarMethod(c, PHXN_SEL_WAITSEQ, in, 3, out, &n);
	if (kr || out[0]) { printf("  WAITSEQ kr 0x%x, pending %llu\n", kr, (unsigned long long)out[0]); return -1; }
	return 0;
}

// 16 bytes per thread, 64 threads per group: dst[i] = src[i], i = group * 64 + thread. s[0:1] src, s[2:3] dst, s4 group.
// Encodings: llvm-mc 21 -arch=amdgcn -mcpu=gfx1100 -mattr=+wavefrontsize64
static const uint32_t kCopy[] = {
    0x84048a04,               // s_lshl_b32 s4, s4, 10
    0x30000084,               // v_lshlrev_b32 v0, 4, v0
    0x4a000004,               // v_add_nc_u32 v0, s4, v0
    0xdc5e0000, 0x04000000,   // global_load_b128 v[4:7], v0, s[0:1]
    0xbf8903f7,               // s_waitcnt vmcnt(0)
    0xdc760000, 0x00020400,   // global_store_b128 v0, v[4:7], s[2:3]
    0xbc7c0000,               // s_waitcnt_vscnt null, 0
    0xbfb00000,               // s_endpgm
};

static struct bo ib, st[2];   // IB + shader; GTT staging

// bytes: a multiple of 1 KiB, below 4 GiB
static int copy(uint64_t dst, uint64_t src, uint64_t bytes)
{
	uint32_t w[96];
	const uint32_t n = fd3_ib(w, VA_LOW + 0x800, src, dst);
	for (uint32_t i = 0; i < n; i++) {
		if (w[i] == FD3_RSRC2) w[i] |= 1u << 7;   // TGID_X_EN: the group number in s4
		ib.p[i] = w[i];
	}
	// START_X/Y/Z, NUM_THREAD_X/Y/Z: 64 threads; DISPATCH_DIRECT x = groups
	int patched = 0;
	for (uint32_t i = 0; i < n; i += ((w[i] >> 16) & 0x3FFF) + 2) {   // packet by packet
		if (w[i] == pkt3(0x76, 7) && w[i + 1] == FD3_SH_START_X) { ib.p[i + 5] = 64; patched++; }
		if (w[i] == (pkt3(0x15, 4) | 2u)) { ib.p[i + 1] = (uint32_t)(bytes / 1024); patched++; }
	}
	if (patched != 2) { printf("  IB template changed\n"); return -1; }
	return run_ib(n);
}

static uint32_t pat(uint64_t dword) { return (uint32_t)dword * 0x9E3779B1u + 0x044u; }   // a bijection: all different

// mode 0: the BO must read 0; mode 1: write the pattern; mode 2: the pattern must read back
static uint64_t pass(const struct bo *b, int n, uint64_t size, int mode)
{
	uint64_t bad = 0;
	const double t0 = ms();
	double gpu = 0;
	for (int i = 0; i < n; i++)
		for (uint64_t o = 0; o < size; o += PIECE) {
			const uint64_t len = size - o < PIECE ? size - o : PIECE, va = VA_HI + i * size + o;
			const uint64_t d0 = (i * size + o) / 4;
			uint32_t *s = (uint32_t *)(uintptr_t)st[mode == 1 ? 0 : 1].a;
			if (mode == 1)
				for (uint64_t k = 0; k < len / 4; k++) s[k] = pat(d0 + k);
			else
				memset(s, 0x5A, len);   // a copy that does nothing must not pass
			const double g0 = ms();
			if (mode == 1 ? copy(va, VA_GTT, len) : copy(VA_GTT + PIECE, va, len)) { g_fail++; return ~0ull; }
			gpu += ms() - g0;
			for (uint64_t k = 0; mode != 1 && k < len / 4; k++) {
				const uint32_t want = mode ? pat(d0 + k) : 0;
				if (s[k] != want && !bad++)
					printf("  first mismatch: BO %d (handle %u) + 0x%llx: 0x%08x, want 0x%08x\n", i, b[i].h,
					       (unsigned long long)(o + k * 4), s[k], want);
			}
		}
	static const char *const what[] = {"reads zero", "pattern written", "pattern read back"};
	printf("  %s: %llu MiB, %llu wrong dwords, %.0f ms (GPU %.0f ms, %.1f GB/s)\n", what[mode],
	       (unsigned long long)(n * size / MIB), (unsigned long long)bad, ms() - t0, gpu, n * size / 1e6 / gpu);
	return bad;
}

static int alloc_all(struct bo *b, int n, uint64_t size)
{
	double tc = 0, tm = 0;
	for (int i = 0; i < n; i++) {
		double t = ms();
		const kern_return_t kr = bo_create(&b[i], size, PHX_AMDGPU_GEM_DOMAIN_VRAM, PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS);
		tc += ms() - t;
		if (kr) { printf("  BOCREATE %d kr 0x%x\n", i, kr); g_fail++; return -1; }
		if (!g_dry) {
			EXPECT(b[i].domain == PHX_AMDGPU_GEM_DOMAIN_VRAM && b[i].bits == (PHXN_PLACED_HI_POOL | PHXN_PLACED_ZEROED),
			       "BO %d: domain %u bits 0x%x, want 4 and HI_POOL | ZEROED", i, b[i].domain, b[i].bits);
			const kern_return_t mk = bo_map(&b[i]);
			EXPECT(mk, "BO %d: a CPU mapping was granted", i);
			if (!i) printf("  IOConnectMapMemory64 on a Hi-VRAM BO: kr 0x%x (must fail)\n", mk);
		}
		t = ms();
		const kern_return_t vk = gemva(b[i].h, PHX_AMDGPU_VA_OP_MAP, VA_HI + i * size, size);
		tm += ms() - t;
		if (vk) { printf("  GEMVA %d kr 0x%x\n", i, vk); g_fail++; return -1; }
	}
	printf("  %d x %llu MiB: BOCREATE (zeroing included) %.2f ms each, GEMVA %.2f ms each\n", n,
	       (unsigned long long)(size / MIB), tc / n, tm / n);
	return 0;
}

static void free_all(struct bo *b, int n, uint64_t size)
{
	for (int i = 0; i < n; i++) {
		if (!b[i].h) continue;
		const kern_return_t kr = gemva(b[i].h, PHX_AMDGPU_VA_OP_UNMAP, VA_HI + i * size, size);
		EXPECT(!kr, "unmap %d kr 0x%x", i, kr);
		bo_free(&b[i]);
	}
}

int main(int argc, char **argv)
{
	int n = 10, big = 0;
	uint64_t mib = 256;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--dry")) g_dry = 1;
		else if (!strcmp(argv[i], "--big")) big = 1;
		else if (!strcmp(argv[i], "--bos") && i + 1 < argc) n = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--mib") && i + 1 < argc) mib = strtoull(argv[++i], NULL, 0);
		else n = 0;
	}
	if (n < 1 || n > MAX_BOS || mib < 1 || mib > 4096 || n * mib > 16384) {
		printf("usage: rdna3_hivram_test [--bos 1..%d] [--mib 1..4096] [--big] [--dry]   (at most 16 GiB)\n", MAX_BOS);
		return 1;
	}
	const uint64_t size = mib * MIB;
	setvbuf(stdout, NULL, _IOLBF, 0);
	const int64_t leaks0 = prop("client_leaks"), tlb0 = prop("tlb_timeouts");
	uint64_t build = 0;
	if (open_conn(&build)) return 1;
	const struct phxn_info base = query();
	printf("test 1: kext build %llu, vram_hi %llu MiB free of %llu MiB, visible %llu of %llu\n", (unsigned long long)build,
	       (unsigned long long)(base.vram_hi_free / MIB), (unsigned long long)(base.vram_hi_total / MIB),
	       (unsigned long long)(base.vram_vis_free / MIB), (unsigned long long)(base.vram_vis_total / MIB));
	if (!g_dry) EXPECT(base.vram_hi_total >= 20480 * MIB, "vram_hi_total below 20 GiB");
	if (base.vram_hi_total == 0 && !g_dry) { printf("RESULT: FAIL (no Hi-VRAM)\n"); return 2; }

	if (bo_create(&ib, 4096, PHX_AMDGPU_GEM_DOMAIN_GTT, 0) || bo_map(&ib) || gemva(ib.h, PHX_AMDGPU_VA_OP_MAP, VA_LOW, 4096)) {
		printf("IB setup failed\n");
		return 1;
	}
	for (int i = 0; i < 2; i++)
		if (bo_create(&st[i], PIECE, PHX_AMDGPU_GEM_DOMAIN_GTT, 0) || bo_map(&st[i]) ||
		    gemva(st[i].h, PHX_AMDGPU_VA_OP_MAP, VA_GTT + i * PIECE, PIECE)) {
			printf("staging setup failed\n");
			return 1;
		}
	for (uint32_t i = 0; i < sizeof kCopy / 4; i++) ib.p[0x800 / 4 + i] = kCopy[i];

	static struct bo b[MAX_BOS];
	printf("test 2: %d private BOs of %llu MiB\n", n, (unsigned long long)mib);
	if (!alloc_all(b, n, size)) {
		const struct phxn_info now = query();
		if (!g_dry) {
			// other processes allocate and free meanwhile; they cannot hide the whole amount
			const int64_t d = (int64_t)base.vram_hi_free - (int64_t)now.vram_hi_free;
			printf("  vram_hi_free down by %lld MiB\n", (long long)(d / (int64_t)MIB));
			EXPECT(d > (int64_t)(n * size / 2), "vram_hi_free did not go down");
			struct bo v;
			const kern_return_t kr = bo_create(&v, 65536, PHX_AMDGPU_GEM_DOMAIN_VRAM, PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED);
			EXPECT(!kr && !(v.bits & PHXN_PLACED_HI_POOL) && (v.bits & PHXN_PLACED_CPU_MAPPABLE) && !bo_map(&v),
			       "CPU_ACCESS_REQUIRED BO: kr 0x%x bits 0x%x", kr, v.bits);
			if (!kr) bo_free(&v);
		}
		printf("test 3: fresh memory is zero\n");
		EXPECT(pass(b, n, size, 0) == 0, "fresh BOs not zero");
		printf("test 4: pattern\n");
		pass(b, n, size, 1);
		EXPECT(pass(b, n, size, 2) == 0, "pattern");
	}
	free_all(b, n, size);
	printf("test 5: the same memory again, for its next owner\n");
	if (!alloc_all(b, n, size)) EXPECT(pass(b, n, size, 0) == 0, "memory of a freed BO not zeroed");
	free_all(b, n, size);

	if (big) {
		printf("--big: 3 x 4096 MiB mapped together\n");
		const uint64_t g4 = 4096 * MIB;
		if (!alloc_all(b, 3, g4))
			for (int round = 0; round < 2; round++)   // write all ends, then read them all
				for (int i = 0; i < 3; i++)
					for (int e = 0; e < 2; e++) {
						const uint64_t va = VA_HI + i * g4 + (e ? g4 - MIB : 0);
						uint32_t *s = (uint32_t *)(uintptr_t)st[round].a;
						for (uint32_t k = 0; k < MIB / 4; k++) s[k] = round ? 0x5A5A5A5Au : pat((uint64_t)(i * 2 + e) * MIB + k);
						if (round ? copy(VA_GTT + PIECE, va, MIB) : copy(va, VA_GTT, MIB)) { g_fail++; continue; }
						uint32_t bad = 0;
						for (uint32_t k = 0; round && k < MIB / 4; k++) bad += s[k] != pat((uint64_t)(i * 2 + e) * MIB + k);
						EXPECT(!bad, "BO %d %s: %u wrong dwords", i, e ? "end" : "start", bad);
					}
		free_all(b, 3, g4);
	}

	printf("test 6: after close\n");
	bo_free(&ib);
	bo_free(&st[0]);
	bo_free(&st[1]);
	IOServiceClose(c);
	int64_t diff = 0;
	for (int i = 0; i < 50; i++) {   // other processes' BOs come and go: wait for the exact baseline, up to 5 s
		if (open_conn(NULL)) return 1;
		const struct phxn_info now = query();
		IOServiceClose(c);
		diff = (int64_t)base.vram_hi_free - (int64_t)now.vram_hi_free;
		if (!diff) break;
		usleep(100000);
	}
	printf("  vram_hi_free: %lld KiB from the start%s\n", (long long)(diff / 1024),
	       diff ? " (other processes allocate too; an idle desktop ends at 0)" : "");
	EXPECT(llabs(diff) < (int64_t)size, "vram_hi_free: more than one BO of this test missing");
	const int64_t leaks = prop("client_leaks"), q = prop("vram_hi_quarantined"), flt = prop("GCVM_L2_PROTECTION_FAULT_STATUS"),
	              tlb = prop("tlb_timeouts");
	printf("  client_leaks %lld -> %lld, tlb_timeouts %lld -> %lld, vram_hi_quarantined %lld, VM fault status 0x%llx\n",
	       (long long)leaks0, (long long)leaks, (long long)tlb0, (long long)tlb, (long long)q, (unsigned long long)flt);
	EXPECT(leaks == leaks0 && tlb == tlb0 && flt == 0 && (g_dry || q == 0), "leak, TLB timeout, quarantine or VM fault");
	printf("RESULT: %s (%d failure%s)%s\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s", g_dry ? " [dry: placement not checked]" : "");
	return g_fail ? 2 : 0;
}
