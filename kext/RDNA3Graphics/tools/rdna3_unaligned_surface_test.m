// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_unaligned_surface_test (task 036): IOSurfaces whose row is NOT on RADV's 256-byte linear pitch alignment (WebKit's
// canvas: 1501 px, 6016-byte rows). NVMTL keeps such a surface as a private image; with metal-plugin patch 0004 its pages
// are written by a GPU copy at the end of each command buffer and only the seed moves at completion. Checked, on a
// 1501x300 BGRA surface with 6016-byte rows, prefilled 0xCD:
//   1  GPU clear -> this process reads every pixel from the pages; the seed moved
//   2  another process (this binary, --child) reads the pages: the same color (cross-process visibility)
//   3  that process writes a gradient under IOSurfaceLock -> the GPU blits the texture into a buffer: the gradient
//      (copy-in after a foreign write)
//   4  a render pass that loads and stores without drawing -> the pages still hold the gradient (copy-out keeps data)
//   5  8 command buffers in flight, each clearing to its own color -> the pages hold the last one
//   6  a scissored draw over part of the surface (a quad from a tiny shader) -> inside the new color, outside the old
// --bench N: then N command buffers on a 1501x1154 surface (6016-byte rows, the Fish Bowl canvas), each one draw +
//   commit + waitUntilCompleted (Core Animation's finish() per surface switch); prints the mean ms per command buffer.
// Exit 0 = PASS. Run with --bundle <NVMTLDriver.bundle> to test a staged plugin without installing it (the test dlopens it
// and makes the device as Metal does, -[NVMTLDevice initWithAcceleratorPort:] on NMXAccel); without, the installed plugin.
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_unaligned_surface_test.m -framework Metal -framework IOSurface
//          -framework IOKit -framework Foundation -o rdna3_unaligned_surface_test
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

extern char **environ;

#define W 1501
#define H 300
#define ROW 6016

static int g_pass, g_fail;
#define EXPECT(cond, ...)                                    \
	do {                                                     \
		if (cond) {                                          \
			g_pass++;                                        \
		} else {                                             \
			g_fail++;                                        \
			printf("  FAIL %s:%d: ", __FILE__, __LINE__);    \
			printf(__VA_ARGS__);                             \
			printf("\n");                                    \
		}                                                    \
	} while (0)

static uint32_t grad(uint32_t x, uint32_t y) { return 0xFF000000u | ((x * 7u) & 0xFF) << 16 | ((y * 13u) & 0xFF) << 8 | ((x ^ y) & 0xFF); }

// pixels of the pages that differ from want (or from grad when want == 0); first mismatch reported
static unsigned count_bad(IOSurfaceRef s, uint32_t want, unsigned x0, unsigned y0, unsigned x1, unsigned y1, const char *what)
{
	IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
	const uint8_t *b = IOSurfaceGetBaseAddress(s);
	unsigned bad = 0;
	for (unsigned y = y0; y < y1; y++)
		for (unsigned x = x0; x < x1; x++) {
			const uint32_t v = ((const uint32_t *)(b + (size_t)y * ROW))[x], w = want ? want : grad(x, y);
			if (v != w && !bad++) printf("  %s: (%u,%u) = 0x%08x, want 0x%08x\n", what, x, y, v, w);
		}
	IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	return bad;
}

static int child(uint32_t sid, uint32_t want)
{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	IOSurfaceRef s = IOSurfaceLookup(sid);
#pragma clang diagnostic pop
	if (!s) {
		printf("  child: IOSurfaceLookup(%u) failed\n", sid);
		return 3;
	}
	const unsigned bad = count_bad(s, want, 0, 0, W, H, "child read");
	printf("  child pid %d: surface %u seed %u, %u of %u pixels differ from 0x%08x\n", getpid(), sid, IOSurfaceGetSeed(s), bad,
	       W * H, want);
	IOSurfaceLock(s, 0, NULL);
	uint8_t *b = IOSurfaceGetBaseAddress(s);
	for (unsigned y = 0; y < H; y++)
		for (unsigned x = 0; x < W; x++) ((uint32_t *)(b + (size_t)y * ROW))[x] = grad(x, y);
	IOSurfaceUnlock(s, 0, NULL);
	CFRelease(s);
	return bad ? 2 : 0;
}

static void clear_to(id<MTLCommandQueue> q, id<MTLTexture> t, float r, float g, float b, BOOL wait, id<MTLCommandBuffer> *out)
{
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = t;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1.0);
	id<MTLCommandBuffer> cb = [q commandBuffer];
	[[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
	[cb commit];
	if (wait) [cb waitUntilCompleted];
	if (out) *out = cb;
}

static const char *kShader =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "vertex float4 vs(uint v [[vertex_id]]) { float2 p[6] = {{-1,-1},{1,-1},{-1,1},{1,-1},{1,1},{-1,1}}; return float4(p[v], 0, 1); }\n"
    "fragment float4 fs() { return float4(0, 1, 0, 1); }\n";

int main(int argc, char **argv)
{
	@autoreleasepool {
		const char *bundle = NULL;
		int bench = 0;
		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "--child") && i + 2 < argc) return child((uint32_t)strtoul(argv[i + 1], NULL, 0), (uint32_t)strtoul(argv[i + 2], NULL, 0));
			if (!strcmp(argv[i], "--bundle") && i + 1 < argc) bundle = argv[++i];
			else if (!strcmp(argv[i], "--bench") && i + 1 < argc) bench = atoi(argv[++i]);
			else {
				fprintf(stderr, "usage: %s [--bundle NVMTLDriver.bundle] [--bench N]\n", argv[0]);
				return 1;
			}
		}
		id<MTLDevice> dev = nil;
		if (bundle) {
			NSBundle *b = [NSBundle bundleWithPath:@(bundle)];
			void *h = b ? dlopen(b.executablePath.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL) : NULL;
			Class cls = objc_getClass("NVMTLDevice");
			io_service_t port = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NMXAccel"));
			if (!h || !cls || !port) {
				printf("staged plugin: dlopen %p (%s), NVMTLDevice %p, NMXAccel %u\n", h, h ? "" : dlerror(), (__bridge void *)cls, port);
				return 1;
			}
			Dl_info di;
			dladdr((const void *)class_getMethodImplementation(cls, @selector(name)), &di);
			printf("plugin: %s (staged, dlopened)\n", di.dli_fname);
			dev = ((id (*)(id, SEL, io_service_t))objc_msgSend)([cls alloc], sel_registerName("initWithAcceleratorPort:"), port);
		} else {
			dev = MTLCreateSystemDefaultDevice();
			printf("plugin: the installed one (MTLCreateSystemDefaultDevice)\n");
		}
		if (!dev) {
			printf("no Metal device\n");
			return 1;
		}
		printf("device: %s\n", dev.name.UTF8String);
		id<MTLCommandQueue> q = [dev newCommandQueue];

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
		NSDictionary *p = @{(id)kIOSurfaceWidth : @W, (id)kIOSurfaceHeight : @H, (id)kIOSurfaceBytesPerElement : @4,
		                    (id)kIOSurfaceBytesPerRow : @ROW, (id)kIOSurfacePixelFormat : @(0x42475241 /* 'BGRA' */),
		                    (id)kIOSurfaceIsGlobal : @YES};
#pragma clang diagnostic pop
		IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)p);
		if (!s || IOSurfaceGetBytesPerRow(s) != ROW) {
			printf("IOSurfaceCreate: %p row %zu (want %d)\n", (void *)s, s ? IOSurfaceGetBytesPerRow(s) : 0, ROW);
			return 1;
		}
		IOSurfaceLock(s, 0, NULL);
		memset(IOSurfaceGetBaseAddress(s), 0xCD, IOSurfaceGetAllocSize(s));
		IOSurfaceUnlock(s, 0, NULL);
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		td.storageMode = MTLStorageModeShared;
		id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:s plane:0];
		EXPECT(t != nil, "newTextureWithDescriptor:iosurface:");
		if (!t) return 2;
		printf("surface %u %dx%d row %d\n", IOSurfaceGetID(s), W, H, ROW);

		// 1
		uint32_t seed0 = IOSurfaceGetSeed(s);
		clear_to(q, t, 1, 0, 0, YES, NULL);   // red: BGRA 0xFFFF0000
		unsigned bad = count_bad(s, 0xFFFF0000u, 0, 0, W, H, "1 red");
		printf("1: GPU clear red -> %u bad pixels, seed %u -> %u\n", bad, seed0, IOSurfaceGetSeed(s));
		EXPECT(!bad, "1: pages after the GPU clear");
		EXPECT(IOSurfaceGetSeed(s) != seed0, "1: seed did not move");

		// 2 + 3: another process reads red, writes the gradient
		char ids[16], want[16];
		snprintf(ids, sizeof ids, "%u", IOSurfaceGetID(s));
		snprintf(want, sizeof want, "0x%08x", 0xFFFF0000u);
		char *cargv[] = {argv[0], "--child", ids, want, NULL};
		pid_t pid;
		int st = -1;
		if (!posix_spawn(&pid, argv[0], NULL, NULL, cargv, environ)) waitpid(pid, &st, 0);
		printf("2: child read red: exit %d\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
		EXPECT(WIFEXITED(st) && WEXITSTATUS(st) == 0, "2: the other process did not see the GPU's pixels");
		id<MTLBuffer> out = [dev newBufferWithLength:(NSUInteger)W * H * 4 options:MTLResourceStorageModeShared];
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
		[bl copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
		           toBuffer:out destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:(NSUInteger)W * H * 4];
		[bl endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		bad = 0;
		const uint32_t *o = out.contents;
		for (unsigned y = 0; y < H; y++)
			for (unsigned x = 0; x < W; x++)
				if (o[y * W + x] != grad(x, y) && !bad++) printf("  3: (%u,%u) = 0x%08x want 0x%08x\n", x, y, o[y * W + x], grad(x, y));
		printf("3: GPU blit after the other process wrote the gradient: %u bad\n", bad);
		EXPECT(!bad, "3: copy-in missed the other process's write");

		// 4
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = t;
		rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		cb = [q commandBuffer];
		[[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		bad = count_bad(s, 0, 0, 0, W, H, "4 gradient");
		printf("4: load/store pass -> %u pixels differ from the gradient\n", bad);
		EXPECT(!bad, "4: pages lost the gradient");

		// 5
		id<MTLCommandBuffer> last = nil;
		for (int i = 0; i < 8; i++) clear_to(q, t, 0, 0, (i + 1) / 8.0f, NO, &last);
		[last waitUntilCompleted];
		bad = count_bad(s, 0xFF0000FFu, 0, 0, W, H, "5 blue");
		printf("5: 8 command buffers in flight -> %u pixels differ from the last (blue)\n", bad);
		EXPECT(!bad, "5: pages do not hold the last command buffer's clear");

		// 6
		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:@(kShader) options:nil error:&err];
		MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
		pd.vertexFunction = [lib newFunctionWithName:@"vs"];
		pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
		pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		id<MTLRenderPipelineState> ps = lib ? [dev newRenderPipelineStateWithDescriptor:pd error:&err] : nil;
		EXPECT(ps != nil, "6: pipeline: %s", err.localizedDescription.UTF8String);
		if (ps) {
			cb = [q commandBuffer];
			id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
			[re setRenderPipelineState:ps];
			[re setScissorRect:(MTLScissorRect){100, 50, 1000, 100}];
			[re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
			[re endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			const unsigned in = count_bad(s, 0xFF00FF00u, 100, 50, 1100, 150, "6 inside");
			const unsigned top = count_bad(s, 0xFF0000FFu, 0, 0, W, 50, "6 above"), below = count_bad(s, 0xFF0000FFu, 0, 150, W, H, "6 below");
			const unsigned left = count_bad(s, 0xFF0000FFu, 0, 50, 100, 150, "6 left"), right = count_bad(s, 0xFF0000FFu, 1100, 50, W, 150, "6 right");
			printf("6: scissored green quad -> inside %u bad, outside %u bad\n", in, top + below + left + right);
			EXPECT(!in && !(top + below + left + right), "6: scissored draw");
		}
		if (bench > 0 && ps) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
			NSDictionary *bp = @{(id)kIOSurfaceWidth : @1501, (id)kIOSurfaceHeight : @1154, (id)kIOSurfaceBytesPerElement : @4,
			                     (id)kIOSurfaceBytesPerRow : @ROW, (id)kIOSurfacePixelFormat : @(0x42475241)};
#pragma clang diagnostic pop
			IOSurfaceRef bs = IOSurfaceCreate((__bridge CFDictionaryRef)bp);
			MTLTextureDescriptor *bd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1501 height:1154 mipmapped:NO];
			bd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
			id<MTLTexture> bt = bs ? [dev newTextureWithDescriptor:bd iosurface:bs plane:0] : nil;
			MTLRenderPassDescriptor *brp = [MTLRenderPassDescriptor renderPassDescriptor];
			brp.colorAttachments[0].texture = bt;
			brp.colorAttachments[0].loadAction = MTLLoadActionLoad;
			brp.colorAttachments[0].storeAction = MTLStoreActionStore;
			uint64_t t0 = 0;
			for (int i = 0; i <= bench && bt; i++) {
				if (i == 1) t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);   // the first one (setup, first upload) is not timed
				id<MTLCommandBuffer> c2 = [q commandBuffer];
				id<MTLRenderCommandEncoder> re = [c2 renderCommandEncoderWithDescriptor:brp];
				[re setRenderPipelineState:ps];
				[re setScissorRect:(MTLScissorRect){(NSUInteger)(i * 7) % 1400, (NSUInteger)(i * 3) % 1100, 64, 48}];
				[re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
				[re endEncoding];
				[c2 commit];
				[c2 waitUntilCompleted];
			}
			const double ms = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
			printf("bench: %d command buffers (draw + commit + wait) on a 1501x1154 surface, 6016-byte rows: %.1f ms, %.3f ms each\n",
			       bench, ms, ms / bench);
			EXPECT(bt != nil, "bench surface");
			bt = nil;
			if (bs) CFRelease(bs);
		}
		t = nil;
		CFRelease(s);
		printf("rdna3_unaligned_surface_test: %d passed, %d failed -> %s\n", g_pass, g_fail, g_fail ? "FAIL" : "PASS");
		return g_fail ? 2 : 0;
	}
}
