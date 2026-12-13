// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_metal3d_test: a Metal 3D triangle on the RX 7900 XTX through standard Apple <Metal/Metal.h> (task 021):
// the MTLDevice from MTLCopyAllDevices() whose name contains "AMD Radeon RX 7900 XTX", an MSL vertex + fragment
// shader compiled at run time, MTLRenderPipelineDescriptor, a 256x256 MTLPixelFormatRGBA8Unorm render target
// (MTLStorageModePrivate) cleared to dark blue (0,0,64,255), drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0
// vertexCount:3 in orange (255,128,0,255), then an MTLBlitCommandEncoder copy into a shared buffer for readback.
// The geometry is Task 019's Vulkan triangle (pixel corners (128,32) (32,224) (224,224)): 18432 orange pixels,
// 47104 dark blue, 0 others, every pixel also checked against the edge functions at its centre (top-left rule).
// Renders --loops times (default 2); --ppm writes the last image. The process name must stay "rdna3_metal3d_test"
// (/Library/GPUBundles/nvmtl-allow.txt admits it by name).
//
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_metal3d_test.m -framework Metal -framework Foundation \
//          -o rdna3_metal3d_test
#import <Foundation/Foundation.h>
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
static const uint8_t kClear[4] = {0, 0, 64, 255}, kTri[4] = {255, 128, 0, 255};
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

static bool render(id<MTLDevice> dev, id<MTLRenderPipelineState> ps, id<MTLCommandQueue> q, int n, const char *ppm)
{
	const int f0 = g_fail;
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
	                                                                               width:W
	                                                                              height:H
	                                                                           mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModePrivate;
	id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
	id<MTLBuffer> rb = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
	EXPECT(tex && rb, "texture %p buffer %p", (__bridge void *)tex, (__bridge void *)rb);
	if (!tex || !rb)
		return false;
	memset(rb.contents, 0xCD, W * H * 4);

	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = tex;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 64.0 / 255.0, 1.0);
	const double t0 = now_ms();
	id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
	[re setRenderPipelineState:ps];
	[re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	[re endEncoding];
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
	const double ms = now_ms() - t0;
	EXPECT(cb.status == MTLCommandBufferStatusCompleted, "status %ld %s", (long)cb.status,
	       cb.error ? cb.error.description.UTF8String : "");

	const uint8_t *img = rb.contents;
	uint32_t tri = 0, bg = 0, other = 0, wrong = 0;
	for (uint32_t y = 0; y < H; y++)
		for (uint32_t x = 0; x < W; x++) {
			const uint8_t *p = img + (y * W + x) * 4;
			const bool t = px_is(p, kTri), c = px_is(p, kClear);
			tri += t;
			bg += c;
			other += !t && !c;
			if ((t || c) && t != inside(x + 0.5, y + 0.5))
				wrong++;
		}
	printf("  render %d: status %ld, %.3f ms commit->completed, %u orange / %u dark blue / %u other, %u off the "
	       "analytic edges\n", n, (long)cb.status, ms, tri, bg, other, wrong);
	EXPECT(tri == 18432, "%u orange pixels (want 18432)", tri);
	EXPECT(bg == 47104, "%u dark blue pixels (want 47104)", bg);
	EXPECT(other == 0, "%u pixels of another colour", other);
	EXPECT(wrong == 0, "%u pixels disagree with the edge functions", wrong);
	const uint8_t *c0 = img + (128 * W + 128) * 4, *c1 = img;
	EXPECT(px_is(c0, kTri) && px_is(c1, kClear), "centre %u,%u,%u,%u corner %u,%u,%u,%u", c0[0], c0[1], c0[2],
	       c0[3], c1[0], c1[1], c1[2], c1[3]);
	if (ppm) {
		FILE *f = fopen(ppm, "wb");
		EXPECT(f != NULL, "fopen %s", ppm);
		if (f) {
			fprintf(f, "P6\n%u %u\n255\n", W, H);
			for (uint32_t i = 0; i < W * H; i++)
				fwrite(img + i * 4, 1, 3, f);
			fclose(f);
			printf("  wrote %s\n", ppm);
		}
	}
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
		printf("Test 3: Metal 3D triangle (MTLRenderCommandEncoder + MTLBlitCommandEncoder)\n");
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
			pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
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
		printf("Test 3: %s\n", g_fail ? "FAIL" : "PASS");
	}
	printf("rdna3_metal3d_test: %d passed, %d failed -> %s\n", g_pass, g_fail, g_fail ? "FAIL" : "PASS");
	return g_fail ? 1 : 0;
}
