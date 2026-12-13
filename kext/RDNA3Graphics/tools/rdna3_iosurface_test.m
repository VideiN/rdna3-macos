// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_iosurface_test: IOSurface-backed Metal textures on the RX 7900 XTX through standard Apple <Metal/Metal.h>
// (task 022, stage 1). A 256x256 BGRA8 IOSurface ('BGRA', kIOSurfaceBytesPerElement 4) is wrapped with
// -newTextureWithDescriptor:iosurface:plane:0 and used three ways:
//   A  GPU writes, CPU reads: task 019/021's triangle rendered straight into the IOSurface texture (clear dark blue,
//      orange triangle), then IOSurfaceLock(read-only) + IOSurfaceGetBaseAddress -> 18432 orange / 47104 dark blue /
//      0 other, every pixel checked against the edge functions (top-left rule).
//   B  GPU writes, GPU reads: the same texture blitted into a shared MTLBuffer -> the same counts.
//   C  CPU writes, GPU reads: a CPU gradient written under IOSurfaceLock, blitted by the GPU into a shared buffer
//      -> every byte equal.
// The surface is pre-filled with 0xCD so a GPU that never reaches the IOSurface memory is caught. Runs --loops
// times (default 2); --ppm writes the last CPU-read image. The process name must stay "rdna3_iosurface_test"
// (/Library/GPUBundles/nvmtl-allow.txt admits it by name).
//
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_iosurface_test.m -framework Metal -framework IOSurface \
//          -framework Foundation -o rdna3_iosurface_test
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

#define W 256u
#define H 256u
// BGRA byte order in memory
static const uint8_t kClear[4] = {64, 0, 0, 255}, kTri[4] = {0, 128, 255, 255};
static const double kV[3][2] = {{128, 32}, {32, 224}, {224, 224}};

// pixel corners -> Metal NDC (x right, y up; the texture's row 0 is the top, at NDC y = +1)
static NSString *const kSrc = @"#include <metal_stdlib>\n"
                               "using namespace metal;\n"
                               "struct VOut { float4 pos [[position]]; };\n"
                               "vertex VOut vs(uint vid [[vertex_id]])\n"
                               "{\n"
                               "    const float2 px[3] = { float2(128.0, 32.0), float2(32.0, 224.0), float2(224.0, 224.0) };\n"
                               "    VOut o;\n"
                               "    o.pos = float4(px[vid].x / 128.0 - 1.0, 1.0 - px[vid].y / 128.0, 0.0, 1.0);\n"
                               "    return o;\n"
                               "}\n"
                               "fragment float4 fs(VOut in [[stage_in]])\n"
                               "{\n"
                               "    return float4(1.0, 128.0 / 255.0, 0.0, 1.0);\n"
                               "}\n";

static double edge(const double *a, const double *b, double x, double y)
{
	return (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]);
}
// strictly inside, or on a top / left edge (the vertices are integers: centres never sit exactly on an edge here
// except along the horizontal bottom edge y = 224, which is a bottom edge and excluded)
static bool inside(double x, double y)
{
	const double e0 = edge(kV[0], kV[1], x, y), e1 = edge(kV[1], kV[2], x, y), e2 = edge(kV[2], kV[0], x, y);
	return (e0 > 0 && e1 > 0 && e2 > 0) || (e0 < 0 && e1 < 0 && e2 < 0);
}
static bool px_is(const uint8_t *p, const uint8_t *want) { return !memcmp(p, want, 4); }
static double now_ms(void) { return [NSDate timeIntervalSinceReferenceDate] * 1000.0; }

typedef struct {
	uint32_t tri, bg, other, wrong;
} Count;
static Count count(const uint8_t *img, size_t pitch)
{
	Count c = {0, 0, 0, 0};
	for (uint32_t y = 0; y < H; y++)
		for (uint32_t x = 0; x < W; x++) {
			const uint8_t *p = img + y * pitch + x * 4;
			const bool t = px_is(p, kTri), k = px_is(p, kClear);
			c.tri += t;
			c.bg += k;
			c.other += !t && !k;
			if ((t || k) && t != inside(x + 0.5, y + 0.5))
				c.wrong++;
		}
	return c;
}
static void expect_triangle(const char *what, Count c)
{
	printf("  %s: %u orange / %u dark blue / %u other, %u off the analytic edges\n", what, c.tri, c.bg, c.other,
	       c.wrong);
	EXPECT(c.tri == 18432, "%s: %u orange pixels (want 18432)", what, c.tri);
	EXPECT(c.bg == 47104, "%s: %u dark blue pixels (want 47104)", what, c.bg);
	EXPECT(c.other == 0, "%s: %u pixels of another colour", what, c.other);
	EXPECT(c.wrong == 0, "%s: %u pixels disagree with the edge functions", what, c.wrong);
}
static IOSurfaceRef make_surface(void)
{
	NSDictionary *p = @{
		(id)kIOSurfaceWidth : @(W),
		(id)kIOSurfaceHeight : @(H),
		(id)kIOSurfaceBytesPerElement : @4,
		(id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'),
	};
	return IOSurfaceCreate((__bridge CFDictionaryRef)p);
}
static void blit_to(id<MTLCommandQueue> q, id<MTLTexture> tex, id<MTLBuffer> rb, const char *what)
{
	id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
	[be copyFromTexture:tex
	           sourceSlice:0
	           sourceLevel:0
	          sourceOrigin:MTLOriginMake(0, 0, 0)
	            sourceSize:MTLSizeMake(W, H, 1)
	              toBuffer:rb
	     destinationOffset:0
	destinationBytesPerRow:W * 4
	destinationBytesPerImage:W * H * 4];
	[be endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	EXPECT(cb.status == MTLCommandBufferStatusCompleted, "%s: status %ld %s", what, (long)cb.status,
	       cb.error ? cb.error.description.UTF8String : "");
}

static bool render(id<MTLDevice> dev, id<MTLRenderPipelineState> ps, id<MTLCommandQueue> q, int n, const char *ppm)
{
	const int f0 = g_fail;
	IOSurfaceRef s = make_surface();
	EXPECT(s != NULL, "IOSurfaceCreate");
	if (!s)
		return false;
	const size_t pitch = IOSurfaceGetBytesPerRow(s);
	printf("  surface %d: id %u, %zux%zu, bytesPerRow %zu, allocSize %zu, pixelFormat 0x%08x\n", n,
	       IOSurfaceGetID(s), IOSurfaceGetWidth(s), IOSurfaceGetHeight(s), pitch, IOSurfaceGetAllocSize(s),
	       IOSurfaceGetPixelFormat(s));
	IOSurfaceLock(s, 0, NULL);
	memset(IOSurfaceGetBaseAddress(s), 0xCD, IOSurfaceGetAllocSize(s));
	IOSurfaceUnlock(s, 0, NULL);

	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	                                                                               width:W
	                                                                              height:H
	                                                                           mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:s plane:0];
	id<MTLBuffer> rb = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
	EXPECT(tex && rb, "iosurface texture %p buffer %p", (__bridge void *)tex, (__bridge void *)rb);
	EXPECT(!tex || tex.iosurface == s, "texture.iosurface %p (want %p)", tex ? (void *)tex.iosurface : NULL,
	       (void *)s);
	if (!tex || !rb) {
		CFRelease(s);
		return false;
	}

	// A: GPU renders into the IOSurface, the CPU reads it
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = tex;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 64.0 / 255.0, 1.0);
	double t0 = now_ms();
	id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
	[re setRenderPipelineState:ps];
	[re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[re endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	printf("  A render into the IOSurface: status %ld, %.3f ms commit->completed\n", (long)cb.status, now_ms() - t0);
	EXPECT(cb.status == MTLCommandBufferStatusCompleted, "A: status %ld %s", (long)cb.status,
	       cb.error ? cb.error.description.UTF8String : "");
	IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
	const uint8_t *img = IOSurfaceGetBaseAddress(s);
	expect_triangle("A CPU read (IOSurfaceLock)", count(img, pitch));
	const uint8_t *c0 = img + 128 * pitch + 128 * 4;
	EXPECT(px_is(c0, kTri) && px_is(img, kClear), "A: centre %u,%u,%u,%u corner %u,%u,%u,%u", c0[0], c0[1], c0[2],
	       c0[3], img[0], img[1], img[2], img[3]);
	if (ppm) {
		FILE *f = fopen(ppm, "wb");
		EXPECT(f != NULL, "fopen %s", ppm);
		if (f) {
			fprintf(f, "P6\n%u %u\n255\n", W, H);
			for (uint32_t y = 0; y < H; y++)
				for (uint32_t x = 0; x < W; x++) {
					const uint8_t *p = img + y * pitch + x * 4;
					const uint8_t rgb[3] = {p[2], p[1], p[0]};
					fwrite(rgb, 1, 3, f);
				}
			fclose(f);
			printf("  wrote %s\n", ppm);
		}
	}
	IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);

	// B: the GPU reads back what it rendered
	memset(rb.contents, 0xCD, W * H * 4);
	blit_to(q, tex, rb, "B");
	expect_triangle("B GPU blit to a buffer", count(rb.contents, W * 4));

	// C: the CPU writes a gradient, the GPU reads it
	IOSurfaceLock(s, 0, NULL);
	uint8_t *w = IOSurfaceGetBaseAddress(s);
	for (uint32_t y = 0; y < H; y++)
		for (uint32_t x = 0; x < W; x++) {
			uint8_t *p = w + y * pitch + x * 4;
			p[0] = (uint8_t)x, p[1] = (uint8_t)y, p[2] = (uint8_t)(x ^ y), p[3] = (uint8_t)(n + 1);
		}
	IOSurfaceUnlock(s, 0, NULL);
	memset(rb.contents, 0xCD, W * H * 4);
	blit_to(q, tex, rb, "C");
	uint32_t bad = 0;
	const uint8_t *g = rb.contents;
	for (uint32_t y = 0; y < H; y++)
		for (uint32_t x = 0; x < W; x++) {
			const uint8_t *p = g + (y * W + x) * 4;
			bad += p[0] != (uint8_t)x || p[1] != (uint8_t)y || p[2] != (uint8_t)(x ^ y) || p[3] != (uint8_t)(n + 1);
		}
	printf("  C CPU gradient -> GPU blit: %u of %u pixels differ\n", bad, W * H);
	EXPECT(bad == 0, "C: %u pixels differ", bad);
	CFRelease(s);
	return g_fail == f0;
}

int main(int argc, char **argv)
{
	int loops = 2;
	const char *ppm = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--loops") && i + 1 < argc) {
			loops = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) {
			ppm = argv[++i];
		} else {
			fprintf(stderr, "usage: %s [--loops N] [--ppm out.ppm]\n", argv[0]);
			return 2;
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	@autoreleasepool {
		NSArray<id<MTLDevice>> *all = MTLCopyAllDevices();
		printf("Test 5: IOSurface-backed MTLTexture (render, CPU read, GPU read, CPU write)\n");
		printf("  MTLCopyAllDevices() -> %lu device(s)\n", (unsigned long)all.count);
		id<MTLDevice> dev = nil;
		for (id<MTLDevice> d in all) {
			printf("  \"%s\"\n", d.name.UTF8String);
			if (!dev && [d.name containsString:@"AMD Radeon RX 7900 XTX"])
				dev = d;
		}
		EXPECT(dev != nil, "no AMD Radeon RX 7900 XTX device");
		if (dev) {
			NSError *err = nil;
			double t0 = now_ms();
			id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&err];
			printf("  newLibraryWithSource %.1f ms\n", now_ms() - t0);
			EXPECT(lib != nil, "%s", err ? err.description.UTF8String : "nil library");
			MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
			pd.vertexFunction = [lib newFunctionWithName:@"vs"];
			pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
			pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
			EXPECT(pd.vertexFunction && pd.fragmentFunction, "functions vs / fs");
			t0 = now_ms();
			id<MTLRenderPipelineState> ps =
			    pd.vertexFunction && pd.fragmentFunction ? [dev newRenderPipelineStateWithDescriptor:pd error:&err]
			                                             : nil;
			printf("  render pipeline %.1f ms -> %s\n", now_ms() - t0, ps ? "ok" : "nil");
			EXPECT(ps != nil, "%s", err ? err.description.UTF8String : "nil pipeline");
			id<MTLCommandQueue> q = [dev newCommandQueue];
			EXPECT(q != nil, "no command queue");
			if (ps && q)
				for (int i = 0; i < loops; i++)
					@autoreleasepool {
						render(dev, ps, q, i, i == loops - 1 ? ppm : NULL);
					}
		}
		printf("Test 5: %s\n", g_fail ? "FAIL" : "PASS");
	}
	printf("rdna3_iosurface_test: %d passed, %d failed -> %s\n", g_pass, g_fail, g_fail ? "FAIL" : "PASS");
	return g_fail ? 1 : 0;
}
