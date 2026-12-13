// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// metaltest: standard Apple Metal compute on the RX 7900 XTX (task 021, Phase 4.1). Nothing but <Metal/Metal.h>:
//   MTLCopyAllDevices() -> the device whose name contains "AMD Radeon RX 7900 XTX" (NMXAccel -> NVMTLDriver ->
//   libnvmtl_translate -> RADV -> RDNA3Graphics), MSL compiled at run time with -newLibraryWithSource:, then
//   c[i] = a[i] + b[i] over 4096 floats in MTLResourceStorageModeShared buffers (4096/4096 exact), and the same
//   kernel writing into a -newBufferWithBytesNoCopy: buffer over posix_memalign memory (kext selector 21).
// Every step runs --loops times (default 2) in one process. Prints PASS/FAIL lines; exit 0 only if all passed.
// The process name must stay "metaltest": /Library/GPUBundles/nvmtl-allow.txt admits it by name.
//
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror metaltest.m -framework Metal -framework Foundation -o metaltest
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_pass, g_fail;
#define EXPECT(cond, ...)                                                    \
	do {                                                                     \
		if (cond) {                                                          \
			g_pass++;                                                        \
		} else {                                                             \
			g_fail++;                                                        \
			printf("  FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);         \
			printf(__VA_ARGS__);                                             \
			printf("\n");                                                    \
		}                                                                    \
	} while (0)

#define N 4096u
static NSString *const kSrc = @"#include <metal_stdlib>\n"
                               "using namespace metal;\n"
                               "kernel void add(device const float *a [[buffer(0)]],\n"
                               "                device const float *b [[buffer(1)]],\n"
                               "                device float *c [[buffer(2)]],\n"
                               "                uint i [[thread_position_in_grid]])\n"
                               "{\n"
                               "    c[i] = a[i] + b[i];\n"
                               "}\n";

static double now_ms(void) { return [NSDate timeIntervalSinceReferenceDate] * 1000.0; }

static bool run(id<MTLDevice> dev, id<MTLComputePipelineState> ps, id<MTLCommandQueue> q, id<MTLBuffer> a,
                id<MTLBuffer> b, id<MTLBuffer> c, const char *what, uint32_t salt)
{
	float *pa = a.contents, *pb = b.contents, *pc = c.contents;
	for (uint32_t i = 0; i < N; i++) {
		pa[i] = (float)((i * 2654435761u ^ salt) & 0xFFFF);        // integers < 2^16: the sums are exact
		pb[i] = (float)((i * 40503u + salt) & 0x7FFF) + 0.5f;
		pc[i] = -1.0f;
	}
	const double t0 = now_ms();
	id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
	[e setComputePipelineState:ps];
	[e setBuffer:a offset:0 atIndex:0];
	[e setBuffer:b offset:0 atIndex:1];
	[e setBuffer:c offset:0 atIndex:2];
	[e dispatchThreadgroups:MTLSizeMake(N / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
	[e endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	const double ms = now_ms() - t0;
	uint32_t ok = 0, bad = UINT32_MAX;
	for (uint32_t i = 0; i < N; i++) {
		if (pc[i] == pa[i] + pb[i])
			ok++;
		else if (bad == UINT32_MAX)
			bad = i;
	}
	printf("  %s: status %ld, %u/%u exact, %.3f ms commit->completed%s\n", what, (long)cb.status, ok, N, ms,
	       cb.error ? " (error)" : "");
	EXPECT(cb.status == MTLCommandBufferStatusCompleted, "status %ld %s", (long)cb.status,
	       cb.error ? cb.error.description.UTF8String : "");
	EXPECT(ok == N, "%u/%u, first bad [%u] = %g (want %g)", ok, N, bad, bad < N ? pc[bad] : 0.0,
	       bad < N ? pa[bad] + pb[bad] : 0.0);
	(void)dev;
	return cb.status == MTLCommandBufferStatusCompleted && ok == N;
}

static bool loop(int n)
{
	const int f0 = g_fail;
	printf("==== loop %d ====\n", n);
	NSArray<id<MTLDevice>> *all = MTLCopyAllDevices();
	printf("Test 2a: MTLCopyAllDevices() -> %lu device(s)\n", (unsigned long)all.count);
	id<MTLDevice> dev = nil;
	unsigned found = 0;
	for (id<MTLDevice> d in all) {
		printf("  \"%s\" registryID 0x%llx headless %d lowPower %d removable %d class %s\n", d.name.UTF8String,
		       (unsigned long long)d.registryID, d.isHeadless, d.isLowPower, d.isRemovable,
		       NSStringFromClass([d class]).UTF8String);
		if ([d.name containsString:@"AMD Radeon RX 7900 XTX"]) {
			found++;
			if (!dev)
				dev = d;
		}
	}
	EXPECT(found == 1, "%u devices named AMD Radeon RX 7900 XTX", found);
	if (!dev)
		goto out;
	printf("  using \"%s\", recommendedMaxWorkingSetSize %llu MiB, hasUnifiedMemory %d\n", dev.name.UTF8String,
	       (unsigned long long)(dev.recommendedMaxWorkingSetSize >> 20), dev.hasUnifiedMemory);

	{
		printf("Test 2b: -newLibraryWithSource: (MSL compiled through Metal.framework)\n");
		NSError *err = nil;
		double t0 = now_ms();
		id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&err];
		printf("  newLibraryWithSource %.1f ms -> %s%s\n", now_ms() - t0, lib ? "library" : "nil",
		       err ? err.localizedDescription.UTF8String : "");
		EXPECT(lib != nil, "%s", err ? err.description.UTF8String : "no error object");
		id<MTLFunction> fn = [lib newFunctionWithName:@"add"];
		EXPECT(fn != nil, "no function add");
		t0 = now_ms();
		id<MTLComputePipelineState> ps = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
		printf("  compute pipeline %.1f ms, maxTotalThreadsPerThreadgroup %lu, threadExecutionWidth %lu\n",
		       now_ms() - t0, (unsigned long)ps.maxTotalThreadsPerThreadgroup,
		       (unsigned long)ps.threadExecutionWidth);
		EXPECT(ps != nil, "%s", err ? err.description.UTF8String : "no pipeline");
		id<MTLCommandQueue> q = [dev newCommandQueue];
		EXPECT(q != nil, "no command queue");
		if (!ps || !q)
			goto out;

		printf("Test 2c: c[i] = a[i] + b[i], %u floats, MTLResourceStorageModeShared\n", N);
		id<MTLBuffer> a = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
		id<MTLBuffer> b = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
		id<MTLBuffer> c = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
		EXPECT(a && b && c, "newBufferWithLength");
		if (a && b && c) {
			run(dev, ps, q, a, b, c, "shared buffers", 0x9E3779B9u * (uint32_t)(n + 1));
			run(dev, ps, q, a, b, c, "shared buffers, again", 0x7F4A7C15u * (uint32_t)(n + 1));
		}

		printf("Test 2d: -newBufferWithBytesNoCopy: over posix_memalign memory (host import)\n");
		const size_t page = (size_t)getpagesize(), bytes = ((N * 4 + page - 1) / page) * page;
		void *host = NULL;
		EXPECT(!posix_memalign(&host, page, bytes), "posix_memalign");
		if (host) {
			memset(host, 0, bytes);
			id<MTLBuffer> h = [dev newBufferWithBytesNoCopy:host length:bytes options:MTLResourceStorageModeShared
			                                    deallocator:nil];
			printf("  newBufferWithBytesNoCopy(%p, %zu) -> %s, contents %s the malloc pointer\n", host, bytes,
			       h ? "buffer" : "nil", h && h.contents == host ? "==" : "!=");
			EXPECT(h != nil, "newBufferWithBytesNoCopy returned nil");
			EXPECT(!h || h.contents == host, "contents %p != %p", h.contents, host);
			if (h && a && b)
				run(dev, ps, q, a, b, h, "output in the no-copy buffer", 0x51ED270Bu * (uint32_t)(n + 1));
			h = nil;
			free(host);
		}
	}
out:
	printf("==== loop %d: %s ====\n", n, g_fail == f0 ? "PASS" : "FAIL");
	return g_fail == f0;
}

int main(int argc, char **argv)
{
	int loops = 2;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--loops") && i + 1 < argc) {
			loops = atoi(argv[++i]);
		} else {
			fprintf(stderr, "usage: %s [--loops N]\n", argv[0]);
			return 2;
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	@autoreleasepool {
		for (int i = 0; i < loops; i++)
			@autoreleasepool {
				loop(i);
			}
	}
	printf("metaltest: %d passed, %d failed -> %s\n", g_pass, g_fail, g_fail ? "FAIL" : "PASS");
	return g_fail ? 1 : 0;
}
