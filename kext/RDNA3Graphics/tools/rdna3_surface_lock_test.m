// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_surface_lock_test (task 058): a CPU read of an IOSurface right after its GPU writer was scheduled.
// Apple's accelerated CoreGraphics (CGIOSurfaceContext: WebKit's canvas and page tiles, QuartzCore CA::CG::AccelQueue)
// ends a flush with -[MTLCommandBuffer commit] + -waitUntilScheduled and then reads the surface under IOSurfaceLock; on
// Apple the kernel's lock waits for the GPU writer. Under NVMTL on AMD nothing made that lock wait, so a canvas read
// right after drawImage (getImageData / toDataURL / toBlob: a dropped screenshot's thumbnail in a web page) had rows of
// zeros or half-drawn rows. metal-plugin patch 0016 makes such a command buffer scheduled once its surface writes are
// in the pages. Checked:
//   1  CoreGraphics: a 841x872 image scaled into fresh IOSurface contexts of several sizes (rows on and off the 256-byte
//      linear pitch: host import, private image with GPU copy-out, private image with CPU readback), CGContextFlush,
//      then IOSurfaceLock: no row may be transparent and the pixels must match a CPU bitmap context's
//   2  Metal: a slow render pass into an IOSurface texture, commit, waitUntilScheduled, IOSurfaceLock: every pixel holds
//      the colour of that pass (8 passes in a row on one surface, each its own colour)
//   3  a command buffer that waits for a shared event the CPU signals only after waitUntilScheduled has returned, and
//      writes an IOSurface: waitUntilScheduled must still return (no deadlock), within 5 s
// Exit 0 = PASS. Uses the Metal device the system gives this process (also inside CoreGraphics); to test a staged
// plugin, run it with the plugin loaded process-wide (an isolated-bundle DYLD_INSERT_LIBRARIES runner), since
// CoreGraphics makes its own device. --iters N (default 8) per size; --quick: 2 per size.
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_surface_lock_test.m -framework Foundation -framework Metal
//          -framework IOSurface -framework CoreGraphics -o rdna3_surface_lock_test
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static IOSurfaceRef make_surface(unsigned w, unsigned h, size_t row)
{
	NSDictionary *p = @{(id)kIOSurfaceWidth : @(w), (id)kIOSurfaceHeight : @(h), (id)kIOSurfaceBytesPerElement : @4,
	                    (id)kIOSurfaceBytesPerRow : @(row), (id)kIOSurfacePixelFormat : @(0x42475241 /* 'BGRA' */)};
	IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)p);
	if (s && IOSurfaceGetBytesPerRow(s) != row) {
		CFRelease(s);
		return NULL;
	}
	return s;
}
#pragma clang diagnostic pop

// A deterministic opaque source image with smooth gradients and some edges (stands in for a screenshot)
static CGImageRef make_source(unsigned w, unsigned h, CGColorSpaceRef cs)
{
	const size_t row = (size_t)w * 4;
	uint8_t *px = malloc(row * h);
	for (unsigned y = 0; y < h; y++)
		for (unsigned x = 0; x < w; x++) {
			uint8_t *p = px + y * row + (size_t)x * 4;
			const int band = ((x / 97) + (y / 89)) & 1;
			p[0] = (uint8_t)(40 + (x * 180) / w);                 // B
			p[1] = (uint8_t)(30 + (y * 200) / h);                 // G
			p[2] = (uint8_t)(band ? 210 : 60 + ((x + y) & 63));   // R
			p[3] = 255;
		}
	CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, row * h, NULL);
	CGImageRef img = CGImageCreate(w, h, 8, 32, row, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little, dp, NULL,
	                               false, kCGRenderingIntentDefault);
	CGDataProviderRelease(dp);   // px stays alive for the process (the image may be drawn later)
	return img;
}

typedef CGContextRef (*surface_ctx_fn)(IOSurfaceRef, int, int, int, int, CGColorSpaceRef, CGBitmapInfo);

// 1
static void test_cg(surface_ctx_fn mk, CGImageRef img, CGColorSpaceRef cs, unsigned w, unsigned h, size_t row, int iters)
{
	const CGBitmapInfo bi = kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little;
	const double r = fmax((double)w / CGImageGetWidth(img), (double)h / CGImageGetHeight(img));
	const CGRect dr = CGRectMake((w - CGImageGetWidth(img) * r) / 2, (h - CGImageGetHeight(img) * r) / 2, CGImageGetWidth(img) * r,
	                             CGImageGetHeight(img) * r);
	uint8_t *ref = calloc(row * h, 1);
	CGContextRef rc = CGBitmapContextCreate(ref, w, h, 8, row, cs, bi);
	CGContextSetInterpolationQuality(rc, kCGInterpolationHigh);
	CGContextDrawImage(rc, dr, img);
	CGContextFlush(rc);
	unsigned badIters = 0, worstZero = 0;
	double worstMean = 0;
	for (int i = 0; i < iters; i++) {
		IOSurfaceRef s = make_surface(w, h, row);
		if (!s) {
			EXPECT(0, "1: IOSurfaceCreate %ux%u row %zu", w, h, row);
			break;
		}
		CGContextRef c = mk(s, (int)w, (int)h, 8, 32, cs, bi);
		if (!c) {
			EXPECT(0, "1: CGIOSurfaceContextCreate %ux%u", w, h);
			CFRelease(s);
			break;
		}
		CGContextSetInterpolationQuality(c, kCGInterpolationHigh);
		CGContextDrawImage(c, dr, img);
		CGContextFlush(c);
		IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
		const uint8_t *b = IOSurfaceGetBaseAddress(s);
		unsigned zero = 0;
		unsigned long long sum = 0;
		for (unsigned y = 0; y < h; y++) {
			int transparent = 1;
			for (unsigned x = 0; x < w; x++) {
				const uint8_t *p = b + (size_t)y * row + (size_t)x * 4, *q = ref + (size_t)y * row + (size_t)x * 4;
				if (p[3]) transparent = 0;
				for (int k = 0; k < 4; k++) sum += (unsigned)abs((int)p[k] - (int)q[k]);
			}
			zero += transparent;
		}
		IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
		const double mean = (double)sum / ((double)w * h * 4);
		if (zero > worstZero) worstZero = zero;
		if (mean > worstMean) worstMean = mean;
		if (zero || mean > 3.0) badIters++;
		CGContextRelease(c);
		CFRelease(s);
	}
	printf("1: CG %4ux%-4u row %5zu: %u of %d flushes read early (worst: %u transparent rows, mean |diff| %.2f)\n", w, h, row, badIters,
	       iters, worstZero, worstMean);
	EXPECT(!badIters, "1: CG %ux%u row %zu: %u of %d reads right after the flush missed the GPU's pixels", w, h, row, badIters, iters);
	CGContextRelease(rc);
	free(ref);
}

static const char *kShader =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 p [[position]]; };\n"
    "vertex V vs(uint v [[vertex_id]]) { float2 p[6] = {{-1,-1},{1,-1},{-1,1},{1,-1},{1,1},{-1,1}}; V o; o.p = float4(p[v], 0, 1); return o; }\n"
    // a fragment shader that takes a while (so the read races the GPU), and returns exactly the colour asked for
    "fragment float4 fs(V in [[stage_in]], constant float4 &c [[buffer(0)]], constant uint &n [[buffer(1)]]) {\n"
    "  float a = in.p.x * 0.001f;\n"
    "  for (uint i = 0; i < n; i++) a = fract(a * 1.37f + 0.11f);\n"
    "  return c + float4(a > 2.0f ? 1.0f : 0.0f);\n"
    "}\n";

static unsigned count_not(IOSurfaceRef s, unsigned w, unsigned h, uint32_t want)
{
	IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
	const uint8_t *b = IOSurfaceGetBaseAddress(s);
	const size_t row = IOSurfaceGetBytesPerRow(s);
	unsigned bad = 0;
	for (unsigned y = 0; y < h; y++)
		for (unsigned x = 0; x < w; x++) bad += ((const uint32_t *)(b + (size_t)y * row))[x] != want;
	IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	return bad;
}

static id<MTLCommandBuffer> draw_pass(id<MTLCommandQueue> q, id<MTLRenderPipelineState> ps, id<MTLTexture> t, const float c[4], uint32_t n)
{
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = t;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
	id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
	[e setRenderPipelineState:ps];
	[e setFragmentBytes:c length:16 atIndex:0];
	[e setFragmentBytes:&n length:4 atIndex:1];
	[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
	[e endEncoding];
	return cb;
}

// 2
static void test_metal(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLRenderPipelineState> ps, unsigned w, unsigned h, size_t row,
                       uint32_t work)
{
	IOSurfaceRef s = make_surface(w, h, row);
	if (!s) {
		EXPECT(0, "2: IOSurfaceCreate %ux%u row %zu", w, h, row);
		return;
	}
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:s plane:0];
	if (!t) {
		EXPECT(0, "2: newTextureWithDescriptor:iosurface: %ux%u row %zu", w, h, row);
		CFRelease(s);
		return;
	}
	unsigned early = 0, worst = 0;
	for (int i = 0; i < 8; i++) {
		const float c[4] = {(float)((i * 37) % 256) / 255.0f, (float)((i * 91 + 40) % 256) / 255.0f, (float)((i * 53 + 90) % 256) / 255.0f, 1};
		const uint32_t want = 0xFF000000u | (uint32_t)((i * 37) % 256) << 16 | (uint32_t)((i * 91 + 40) % 256) << 8 | (uint32_t)((i * 53 + 90) % 256);
		id<MTLCommandBuffer> cb = draw_pass(q, ps, t, c, work);
		[cb commit];
		[cb waitUntilScheduled];
		const unsigned bad = count_not(s, w, h, want);
		if (bad) early++;
		if (bad > worst) worst = bad;
		[cb waitUntilCompleted];
	}
	printf("2: Metal %4ux%-4u row %5zu: %u of 8 reads after waitUntilScheduled missed pixels (worst %u of %u)\n", w, h, row, early, worst, w * h);
	EXPECT(!early, "2: Metal %ux%u row %zu: %u of 8 reads after waitUntilScheduled missed the pass's pixels", w, h, row, early);
	CFRelease(s);
}

// 3
static void test_event(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLRenderPipelineState> ps)
{
	IOSurfaceRef s = make_surface(256, 64, 1024);
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:64 mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> t = s ? [dev newTextureWithDescriptor:td iosurface:s plane:0] : nil;
	id<MTLSharedEvent> ev = [dev newSharedEvent];
	if (!t || !ev) {
		EXPECT(0, "3: setup (texture %p, shared event %p)", (__bridge void *)t, (__bridge void *)ev);
		if (s) CFRelease(s);
		return;
	}
	const float c[4] = {0, 1, 0, 1};
	id<MTLCommandBuffer> cb = [q commandBuffer];
	[cb encodeWaitForEvent:ev value:1];
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = t;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
	const uint32_t n = 1;
	[e setRenderPipelineState:ps];
	[e setFragmentBytes:c length:16 atIndex:0];
	[e setFragmentBytes:&n length:4 atIndex:1];
	[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
	[e endEncoding];
	[cb commit];
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		[cb waitUntilScheduled];
		dispatch_semaphore_signal(done);
	});
	const long timedOut = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
	printf("3: waitUntilScheduled on a command buffer waiting for a CPU-signalled event: %s\n", timedOut ? "STUCK (5 s)" : "returned");
	EXPECT(!timedOut, "3: waitUntilScheduled did not return before the CPU signalled the event (deadlock in an app)");
	ev.signaledValue = 1;
	[cb waitUntilCompleted];
	if (timedOut) dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
	const unsigned bad = count_not(s, 256, 64, 0xFF00FF00u);
	EXPECT(!bad, "3: %u pixels wrong after the event was signalled and the command buffer completed", bad);
	CFRelease(s);
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		int iters = 8;
		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "--iters") && i + 1 < argc) iters = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--quick")) iters = 2;
			else {
				fprintf(stderr, "usage: %s [--iters N | --quick]\n", argv[0]);
				return 1;
			}
		}
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		if (!dev) {
			printf("no Metal device\n");
			return 1;
		}
		printf("device: %s\n", dev.name.UTF8String);
		CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);

		// sizes: WebKit-like canvases; rows on the 256-byte pitch (host import) and off it (private image + copy-out),
		// and a 1501-wide canvas (6016-byte rows, task 036's)
		static const struct { unsigned w, h; size_t row; } sz[] = {
		    {113, 113, 512}, {113, 113, 480}, {226, 226, 960}, {256, 256, 1024}, {841, 872, 3392}, {1501, 1154, 6016},
		};
		surface_ctx_fn mk = (surface_ctx_fn)dlsym(RTLD_DEFAULT, "CGIOSurfaceContextCreate");
		if (!mk) printf("1: CGIOSurfaceContextCreate not found - skipped\n");
		else {
			CGImageRef img = make_source(841, 872, cs);
			for (size_t i = 0; i < sizeof sz / sizeof sz[0]; i++) test_cg(mk, img, cs, sz[i].w, sz[i].h, sz[i].row, iters);
			CGImageRelease(img);
		}

		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:@(kShader) options:nil error:&err];
		MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
		pd.vertexFunction = [lib newFunctionWithName:@"vs"];
		pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
		pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		id<MTLRenderPipelineState> ps = pd.fragmentFunction ? [dev newRenderPipelineStateWithDescriptor:pd error:&err] : nil;
		EXPECT(ps != nil, "pipeline: %s", err.localizedDescription.UTF8String ?: "no function");
		if (ps) {
			id<MTLCommandQueue> q = [dev newCommandQueue];
			for (size_t i = 0; i < sizeof sz / sizeof sz[0]; i++) test_metal(dev, q, ps, sz[i].w, sz[i].h, sz[i].row, 4000);
			test_event(dev, q, ps);
		}
		CGColorSpaceRelease(cs);
		printf("rdna3_surface_lock_test: %d passed, %d failed -> %s\n", g_pass, g_fail, g_fail ? "FAIL" : "PASS");
		return g_fail ? 1 : 0;
	}
}
