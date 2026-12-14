// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors
//
// rdna3_vcn_test: task 031 end-to-end test of VCN 4.0 instance 0 through the RDNA3Graphics N48N user client, in a user
// VMID (1..7) translated by the MMHUB. The connection helpers are those of tools/rdna3_submit_test.c (adapted from
// Vermilion tools/phxctl/submit_test.c, MIT, see THIRD_PARTY_NOTICES.md); the VCN decode create / destroy messages and
// the unified-queue IB are Linux amdgpu_vcn.c's (amdgpu_vcn_dec_get_create_msg / _destroy_msg /
// amdgpu_vcn_dec_sw_send_msg + amdgpu_vcn_unified_ring_ib_header, MIT), as the kext's own IB test uses them.
//
//   1  HELLO / QUERYINFO: kext build >= 1500 (VCN since 0.15.0), PHXN_INFO_VCN set
//   2  a VRAM BO at VA 0x100200000 holding the decode create message (handle 2), the destroy message and their IBs;
//      SUBMIT ip_type 7 (create), SUBMIT ip_type 7 (destroy), WAITSEQ on the second: pending 0
//   3  the same on a GTT BO (the MMHUB walks system pages too)
//   4  MMVM_L2_PROTECTION_FAULT_STATUS == 0 and GCVM_L2_PROTECTION_FAULT_STATUS == 0 (READREGS, root)
//   5  GFX / compute after VCN: WRITE_DATA on KCQ0 and KGQ0 and the fd3 compute DISPATCH, all retire with the right
//      values (no interference), then the fault registers again
//   6  refusals: ip_type 7 with an IB flag, 5 IBs, and mixed GFX + VCN IBs are refused (kIOReturnBadArgument)
// Exit 0 = all PASS, 1 = setup error, 2 = a test failed, 3 = VCN not enabled (boot without -rdna3-vcn).
// build (guest): make vcn_test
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

#define VA_VCN  0x100200000ull
#define VA_GTT  0x100400000ull
#define VA_GFX  0x100600000ull
#define MMHUB_FAULT_STATUS 0x1A70Cu   // MMHUB base0 0x1A000 + regMMVM_L2_PROTECTION_FAULT_STATUS 0x070c
#define GCVM_FAULT_STATUS  0x2828u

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
	printf("HELLO: kext build %llu\n", (unsigned long long)hout[1]);
	EXPECT(hout[1] >= 1500, "kext build %llu", (unsigned long long)hout[1]);
	return 0;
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

// n IBs of one ip_type; returns the seqno (0 on error, *kro = the kern_return_t)
static uint64_t submit_n(uint32_t ctx, const uint64_t *va, const uint32_t *dw, const uint32_t *ip, const uint32_t *flags,
                         uint32_t n, kern_return_t *kro)
{
	struct {
		struct phxn_cs_in h;
		struct phxn_cs_ib ib[8];
	} req;
	memset(&req, 0, sizeof req);
	req.h.abi = PHXN_ABI_VERSION;
	req.h.ctx_id = ctx;
	req.h.num_ibs = n;
	for (uint32_t i = 0; i < n; i++) {
		req.ib[i].va_start = va[i];
		req.ib[i].ib_bytes = dw[i] * 4;
		req.ib[i].ip_type = ip[i];
		req.ib[i].flags = flags ? flags[i] : 0;
	}
	uint64_t seq = 0;
	uint32_t sn = 1;
	_mm_mfence();
	kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_SUBMIT, NULL, 0, &req,
	                                       sizeof req.h + n * sizeof req.ib[0], &seq, &sn, NULL, NULL);
	if (kro) *kro = kr;
	return kr ? 0 : seq;
}
static uint64_t submit1(uint32_t ctx, uint64_t va, uint32_t dw, uint32_t ip)
{
	kern_return_t kr = 0;
	const uint64_t s = submit_n(ctx, &va, &dw, &ip, NULL, 1, &kr);
	if (kr) printf("  SUBMIT ip %u kr 0x%x\n", ip, kr);
	return s;
}

static int waitseq(uint64_t seq)
{
	uint64_t win[3] = {seq, 2000000000ull, 0}, wout[3] = {0};
	uint32_t wn = 3;
	const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
	kern_return_t kr = IOConnectCallScalarMethod(c, PHXN_SEL_WAITSEQ, win, 3, wout, &wn);
	const uint64_t us = (clock_gettime_nsec_np(CLOCK_MONOTONIC) - t0) / 1000;
	printf("  WAITSEQ seq %llu: kr 0x%x pending %llu retired %llu emitted %llu (%llu us)\n", (unsigned long long)seq, kr,
	       (unsigned long long)wout[0], (unsigned long long)wout[1], (unsigned long long)wout[2], (unsigned long long)us);
	return !kr && !wout[0];
}

static void fault_check(const char *when)
{
	const uint32_t regs[2] = {MMHUB_FAULT_STATUS, GCVM_FAULT_STATUS};
	const char *names[2] = {"MMVM", "GCVM"};
	for (int i = 0; i < 2; i++) {
		uint64_t in[3] = {regs[i], 3, 0xFFFFFFFFull};
		uint32_t st[3] = {0};
		size_t sz = sizeof st;
		kern_return_t kr = IOConnectCallMethod(c, PHXN_SEL_READREGS, in, 3, NULL, 0, NULL, NULL, st, &sz);
		if (kr) {
			if (g_root) {
				printf("  %s: READREGS %s kr 0x%x\n", when, names[i], kr);
				g_fail++;
			} else {
				printf("  %s: %s fault STATUS not read (not root; see ioreg RDNA3Vcn4 mmhub_fault_status)\n", when,
				       names[i]);
			}
			continue;
		}
		printf("  %s: %s_L2_PROTECTION_FAULT_STATUS 0x%08x ADDR 0x%x_%08x\n", when, names[i], st[0], st[2], st[1]);
		EXPECT(st[0] == 0, "%s: %s fault status 0x%08x", when, names[i], st[0]);
	}
}

// ---- VCN content (amdgpu_vcn.c) ----------------------------------------------------------------------------------
static void create_msg(volatile uint32_t *m, uint32_t handle)
{
	const uint32_t h[14] = {0x28, 0x38, 1, 0, handle, 0, 1, 0x28, 0x10, 0, 7, 0, 0x780, 0x440};
	for (int i = 0; i < 1024; i++) m[i] = i < 14 ? h[i] : 0;
}
static void destroy_msg(volatile uint32_t *m, uint32_t handle)
{
	const uint32_t h[6] = {0x28, 0x18, 0, 2, handle, 0};
	for (int i = 0; i < 1024; i++) m[i] = i < 6 ? h[i] : 0;
}
static uint32_t decode_ib(volatile uint32_t *ib, uint64_t msgVa)
{
	uint32_t b[43];
	memset(b, 0, sizeof b);
	b[0] = 0x10;
	b[1] = 0x30000002;
	b[3] = 39;
	b[4] = 0x10;
	b[5] = 0x30000001;
	b[6] = 3;           // decode
	b[7] = 39 * 4;
	b[8] = 33 * 4 + 8;  // sizeof(amdgpu_vcn_decode_buffer) + 8
	b[9] = 1;           // AMDGPU_VCN_IB_FLAG_DECODE_BUFFER
	b[10] = 1;          // AMDGPU_VCN_CMD_FLAG_MSG_BUFFER
	b[11] = (uint32_t)(msgVa >> 32);
	b[12] = (uint32_t)msgVa;
	uint32_t sum = 0;
	for (int i = 4; i < 43; i++) sum += b[i];
	b[2] = sum;
	for (int i = 0; i < 43; i++) ib[i] = b[i];
	return 43;
}

// create (handle) + destroy (handle) in one BO mapped at va: IBs at +0 / +0x400, messages at +0x1000 / +0x2000
static void vcn_round(uint32_t ctx, struct bo *b, uint64_t va, uint32_t handle, const char *tag)
{
	create_msg(b->p + 0x1000 / 4, handle);
	destroy_msg(b->p + 0x2000 / 4, handle);
	const uint32_t n0 = decode_ib(b->p, va + 0x1000);
	const uint32_t n1 = decode_ib(b->p + 0x400 / 4, va + 0x2000);
	_mm_sfence();
	const uint64_t s0 = submit1(ctx, va, n0, PHX_AMDGPU_HW_IP_VCN_ENC);
	const uint64_t s1 = submit1(ctx, va + 0x400, n1, PHX_AMDGPU_HW_IP_VCN_ENC);
	printf("  %s: create seq %llu, destroy seq %llu (handle %u)\n", tag, (unsigned long long)s0, (unsigned long long)s1,
	       handle);
	EXPECT(s0 && s1 && s1 > s0, "%s: VCN submits", tag);
	EXPECT(s1 && waitseq(s1), "%s: VCN destroy fence (pending 0)", tag);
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

int main(int argc, char **argv)
{
	(void)argv;
	if (argc > 1) {
		printf("usage: rdna3_vcn_test   (task 031; run as root to read the fault STATUS registers)\n");
		return 1;
	}
	g_root = geteuid() == 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (open_conn()) return 1;
	struct phxn_info inf;
	if (query(&inf)) return 1;
	printf("test 1: QUERYINFO flags 0x%x (VCN %s)\n", inf.flags, (inf.flags & PHXN_INFO_VCN) ? "up" : "OFF");
	if (!(inf.flags & PHXN_INFO_VCN)) {
		printf("RESULT: VCN not enabled (boot with -rdna3-vcn)\n");
		return 3;
	}
	const uint32_t ctx = ctx_alloc();
	if (!ctx) return 1;

	printf("test 2: decode create / destroy in a VRAM BO, user VMID through the MMHUB\n");
	struct bo v, g;
	if (bo_create(&v, 0x10000, PHX_AMDGPU_GEM_DOMAIN_VRAM) || bo_create(&g, 0x10000, PHX_AMDGPU_GEM_DOMAIN_GTT)) return 1;
	EXPECT(!gemva(v.h, PHX_AMDGPU_VA_OP_MAP, VA_VCN, 0x10000), "GEMVA vram");
	EXPECT(!gemva(g.h, PHX_AMDGPU_VA_OP_MAP, VA_GTT, 0x10000), "GEMVA gtt");
	vcn_round(ctx, &v, VA_VCN, 2, "test 2 (VRAM)");
	if (!query(&inf)) {
		printf("  bound VMID %u\n", inf.vmid);
		EXPECT(inf.vmid >= 1 && inf.vmid <= 7, "VMID 1..7");
	}

	printf("test 3: the same in a GTT BO\n");
	vcn_round(ctx, &g, VA_GTT, 3, "test 3 (GTT)");

	printf("test 4: fault status after VCN\n");
	fault_check("test 4");

	printf("test 5: GFX / compute after VCN (no interference)\n");
	struct bo w;
	if (bo_create(&w, 0x10000, PHX_AMDGPU_GEM_DOMAIN_VRAM)) return 1;
	EXPECT(!gemva(w.h, PHX_AMDGPU_VA_OP_MAP, VA_GFX, 0x10000), "GEMVA gfx");
	for (int q = 0; q < 2; q++) {
		const uint32_t ibo = q ? 0x800 : 0, tgo = 0x1000 + q * 4, want = q ? 0x5EED0312u : 0x5EED0302u;
		w.p[tgo / 4] = 0xDEADBEEFu;
		const uint32_t n = write_data(w.p + ibo / 4, 0, VA_GFX + tgo, want);
		_mm_sfence();
		const uint64_t seq = submit1(ctx, VA_GFX + ibo, n, q ? PHX_AMDGPU_HW_IP_GFX : PHX_AMDGPU_HW_IP_COMPUTE);
		EXPECT(seq && waitseq(seq), "%s fence", q ? "KGQ0" : "KCQ0");
		printf("  %s: target 0x%08x (want %08x)\n", q ? "KGQ0" : "KCQ0", w.p[tgo / 4], want);
		EXPECT(w.p[tgo / 4] == want, "%s target", q ? "KGQ0" : "KCQ0");
	}
	{
		uint32_t sh[16], ibw[96];
		volatile uint32_t *sp = &w.p[0x3000 / 4], *mp = &w.p[0x3010 / 4];
		*sp = 0x5EED5EEDu;
		*mp = 0;
		const uint32_t shn = fd3_shader(sh);
		const uint32_t n = fd3_ib(ibw, VA_GFX + 0x2800, VA_GFX + 0x3000, VA_GFX + 0x3010);
		for (uint32_t i = 0; i < shn; i++) w.p[0x2800 / 4 + i] = sh[i];
		for (uint32_t i = 0; i < n; i++) w.p[0x2000 / 4 + i] = ibw[i];
		_mm_sfence();
		const uint64_t seq = submit1(ctx, VA_GFX + 0x2000, n, PHX_AMDGPU_HW_IP_COMPUTE);
		EXPECT(seq && waitseq(seq), "fd3 dispatch fence");
		printf("  fd3 dispatch: value 0x%08x (want c0ffee03), marker 0x%08x (want 5eed0003)\n", *sp, *mp);
		EXPECT(*sp == FD3_VALUE && *mp == FD3_MARKER, "fd3 shader stores");
	}
	// VCN once more after GFX (both directions)
	vcn_round(ctx, &v, VA_VCN, 4, "test 5 (VCN after GFX)");
	fault_check("test 5");

	printf("test 6: refusals\n");
	{
		uint64_t va[5] = {VA_VCN, VA_VCN, VA_VCN, VA_VCN, VA_VCN};
		uint32_t dw[5] = {43, 43, 43, 43, 43}, ip[5], fl[5] = {PHX_AMDGPU_IB_FLAG_PREAMBLE, 0, 0, 0, 0};
		for (int i = 0; i < 5; i++) ip[i] = PHX_AMDGPU_HW_IP_VCN_ENC;
		kern_return_t kr = 0;
		submit_n(ctx, va, dw, ip, fl, 1, &kr);
		printf("  ip 7 with IB flag PREAMBLE: kr 0x%x\n", kr);
		EXPECT(kr == kIOReturnBadArgument, "IB flag on VCN accepted (kr 0x%x)", kr);
		submit_n(ctx, va, dw, ip, NULL, 5, &kr);
		printf("  ip 7 with 5 IBs: kr 0x%x\n", kr);
		EXPECT(kr == kIOReturnBadArgument, "5 VCN IBs accepted (kr 0x%x)", kr);
		ip[1] = PHX_AMDGPU_HW_IP_GFX;
		submit_n(ctx, va, dw, ip, NULL, 2, &kr);
		printf("  VCN + GFX IBs in one submit: kr 0x%x\n", kr);
		EXPECT(kr == kIOReturnBadArgument, "mixed VCN + GFX accepted (kr 0x%x)", kr);
	}
	EXPECT(!gemva(v.h, PHX_AMDGPU_VA_OP_UNMAP, VA_VCN, 0x10000), "unmap vram");
	EXPECT(!gemva(g.h, PHX_AMDGPU_VA_OP_UNMAP, VA_GTT, 0x10000), "unmap gtt");
	EXPECT(!gemva(w.h, PHX_AMDGPU_VA_OP_UNMAP, VA_GFX, 0x10000), "unmap gfx");
	bo_free(&v);
	bo_free(&g);
	bo_free(&w);
	fault_check("end");
	IOServiceClose(c);
	printf("RESULT: %s (%d failure%s)\n", g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
	return g_fail ? 2 : 0;
}
