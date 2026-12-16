// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_icon_test (task 050): the defects that left app icons transparent in macOS 26's Apps view, and the icons.
//   1  the first texture a process binds, bound before the process has made any pipeline, is the texture the draw reads
//      (metal-plugin patch 0010; it read transparent black)
//   2  a vertex function that walks a buffer with a pointer (binary search, as RenderBox's path_exterior_vertex does on its
//      cubic segments) gets the buffer's values (metal-plugin patch 0009; every load through the pointer was 0)
//   3  Core Image's symmetric 3x3 convolution (a Gaussian blur of a small radius) gives what its CPU renderer gives
//      (metal-plugin patch 0009; the kernel "ci_conv3x3sym" was refused by the translator)
//   4  app icons drawn in this process by IconServices' own generator, so neither the icon cache nor iconservicesagent can
//      answer: each has at least 20% of its pixels visible (alpha > 8) and colored. --icons N limits their number,
//      --size P their size in pixels (default 128), --png DIR saves them.
// Exit 0 = PASS. Uses the installed plugin; NVMTL_TYPED_POINTERS=1 in the environment turns patch 0009 off (2, 3 and 4 fail,
// on an empty shader cache: NVMTL_AIRCACHE=<new directory>).
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_icon_test.m -framework Cocoa -framework Metal
//          -framework CoreImage -framework QuartzCore -o rdna3_icon_test
#import <Cocoa/Cocoa.h>
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>

#include <dlfcn.h>

static int g_pass, g_fail;
static void check(BOOL ok, NSString *what)
{
	if (ok) g_pass++; else g_fail++;
	printf("%s %s\n", ok ? "ok  " : "FAIL", what.UTF8String);
}

static NSString *const kSource = @
	"#include <metal_stdlib>\n"
	"using namespace metal;\n"
	"struct Seg { float start; float value[3]; };\n"
	"struct Out { float4 p [[position]]; float v [[flat]]; };\n"
	"vertex float4 full(uint i [[vertex_id]]) { return float4(float2(i & 1, i >> 1) * 2 - 1, 0, 1); }\n"
	"fragment float4 copy(float4 p [[position]], texture2d<float> t [[texture(0)]]) { return t.read(uint2(p.xy)); }\n"
	"vertex Out walk(uint i [[vertex_id]], uint n [[instance_id]], constant Seg *s [[buffer(0)]], constant uint &count [[buffer(1)]]) {\n"
	"  constant Seg *at = s; uint left = count;\n"
	"  while (left > 1) { uint h = left / 2; if (at[h].start <= float(n)) at += h; left -= h; }\n"
	"  Out o; o.v = at->value[n % 3];\n"
	"  o.p = float4((n + float(i & 1)) / 8 * 2 - 1, float(i >> 1) * 2 - 1, 0, 1); return o; }\n"
	"fragment float4 shade(Out o [[stage_in]]) { return float4(o.v, 0, 0, 1); }\n";

static id<MTLRenderPipelineState> pipeline(id<MTLDevice> d, id<MTLLibrary> l, NSString *v, NSString *f)
{
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
	pd.vertexFunction = [l newFunctionWithName:v];
	pd.fragmentFunction = [l newFunctionWithName:f];
	pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	NSError *e = nil;
	id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:pd error:&e];
	if (!p) printf("pipeline %s/%s: %s\n", v.UTF8String, f.UTF8String, e.description.UTF8String);
	return p;
}

#define SIDE 64u
static void gpu_checks(id<MTLDevice> d)
{
	NSError *e = nil;
	id<MTLLibrary> l = [d newLibraryWithSource:kSource options:nil error:&e];
	if (!l) { check(NO, [NSString stringWithFormat:@"shader library: %@", e]); return; }
	id<MTLCommandQueue> q = [d newCommandQueue];
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIDE height:SIDE mipmapped:NO];
	id<MTLTexture> src = [d newTextureWithDescriptor:td];
	static uint32_t px[SIDE * SIDE];
	for (uint32_t i = 0; i < SIDE * SIDE; i++) px[i] = 0xFF000000u | i;
	[src replaceRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0 withBytes:px bytesPerRow:SIDE * 4];
	td.usage = MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModePrivate;
	id<MTLTexture> dst = [d newTextureWithDescriptor:td];
	id<MTLBuffer> back = [d newBufferWithLength:SIDE * SIDE * 4 options:MTLResourceStorageModeShared];
	const uint32_t *got = back.contents;

	struct { float start, value[3]; } seg[8];
	for (int i = 0; i < 8; i++) { seg[i].start = i; for (int k = 0; k < 3; k++) seg[i].value[k] = (i * 3 + k + 1) / 255.0f; }
	const uint32_t count = 8;
	for (int step = 0; step < 2; step++) {
		id<MTLCommandBuffer> cb = [q commandBuffer];
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
		rp.colorAttachments[0].texture = dst;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
		if (!step) [en setFragmentTexture:src atIndex:0];   // on purpose before this process's first pipeline
		id<MTLRenderPipelineState> ps = pipeline(d, l, step ? @"walk" : @"full", step ? @"shade" : @"copy");
		if (!ps) { [en endEncoding]; check(NO, @"pipeline"); return; }
		[en setRenderPipelineState:ps];
		if (step) {
			[en setVertexBytes:seg length:sizeof seg atIndex:0];
			[en setVertexBytes:&count length:sizeof count atIndex:1];
		}
		[en drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:step ? 8 : 1];
		[en endEncoding];
		id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
		[bl copyFromTexture:dst sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SIDE, SIDE, 1)
		           toBuffer:back destinationOffset:0 destinationBytesPerRow:SIDE * 4 destinationBytesPerImage:SIDE * SIDE * 4];
		[bl endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		unsigned bad = 0, first = ~0u;
		for (uint32_t i = 0; i < SIDE * SIDE; i++) {
			const uint32_t n = i % SIDE / 8, want = step ? 0xFF000000u | (n * 3 + n % 3 + 1) : px[i];
			if (got[i] != want) { bad++; if (first == ~0u) first = i; }
		}
		NSString *what = step ? @"vertex function walking a buffer with a pointer" : @"texture bound before the first pipeline";
		check(!bad, bad ? [NSString stringWithFormat:@"%@: %u of %u pixels wrong, pixel %u is %08x", what, bad, SIDE * SIDE, first, got[first]] : what);
	}
}

#define BLUR 32u
static void blur_check(id<MTLDevice> d)
{
	static uint32_t px[BLUR * BLUR];
	static uint8_t out[2][BLUR * BLUR * 4];
	for (uint32_t i = 0; i < BLUR * BLUR; i++) px[i] = 0xFF000000u | (i % BLUR * 8) << 16 | (i / BLUR * 8) << 8 | (i % 7 * 30);
	CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CIImage *im = [CIImage imageWithBitmapData:[NSData dataWithBytes:px length:sizeof px] bytesPerRow:BLUR * 4 size:CGSizeMake(BLUR, BLUR)
	                                    format:kCIFormatRGBA8 colorSpace:cs];
	im = [im.imageByClampingToExtent imageByApplyingFilter:@"CIGaussianBlur" withInputParameters:@{ @"inputRadius" : @0.35 }];
	for (int cpu = 0; cpu < 2; cpu++) {
		CIContext *c = cpu ? [CIContext contextWithOptions:@{ kCIContextUseSoftwareRenderer : @YES }] : [CIContext contextWithMTLDevice:d];
		[c render:im toBitmap:out[cpu] rowBytes:BLUR * 4 bounds:CGRectMake(0, 0, BLUR, BLUR) format:kCIFormatRGBA8 colorSpace:cs];
	}
	CGColorSpaceRelease(cs);
	int worst = 0;
	for (size_t i = 0; i < sizeof out[0]; i++) worst = MAX(worst, abs(out[0][i] - out[1][i]));
	check(worst <= 6, [NSString stringWithFormat:@"Core Image blur of a small radius: at most %d of 255 from the CPU renderer", worst]);
}

#define SEND(r, ...) ((r (*)(__VA_ARGS__))objc_msgSend)
static CGImageRef draw_icon(NSURL *app, int size)
{
	id icon = SEND(id, id, SEL, id)([NSClassFromString(@"ISBundleIcon") alloc], NSSelectorFromString(@"initWithBundleURL:"), app);
	id desc = SEND(id, id, SEL, CGSize, double)([NSClassFromString(@"ISImageDescriptor") alloc], NSSelectorFromString(@"initWithSize:scale:"),
	                                            CGSizeMake(size, size), 1.0);
	id req = [NSClassFromString(@"ISGenerationRequest") new];
	if (!icon || !desc || !req) return NULL;
	SEND(void, id, SEL, id)(req, NSSelectorFromString(@"setIcon:"), icon);
	SEND(void, id, SEL, id)(req, NSSelectorFromString(@"setImageDescriptor:"), desc);
	id image = SEND(id, id, SEL)(req, NSSelectorFromString(@"generateImage"));
	return [image respondsToSelector:@selector(CGImage)] ? CGImageRetain(SEND(CGImageRef, id, SEL)(image, @selector(CGImage))) : NULL;
}

static void icon_checks(int limit, int size, NSString *png)
{
	dlopen("/System/Library/PrivateFrameworks/IconServices.framework/IconServices", RTLD_NOW);
	NSMutableArray<NSString *> *apps = [NSMutableArray new];
	for (NSString *dir in @[ @"/System/Applications", @"/System/Applications/Utilities", @"/Applications" ])
		for (NSString *f in [[NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil] sortedArrayUsingSelector:@selector(compare:)])
			if ([f hasSuffix:@".app"]) [apps addObject:[dir stringByAppendingPathComponent:f]];
	int n = 0, blank = 0;
	double ms = 0;
	for (NSString *path in apps) @autoreleasepool {
		if (limit >= 0 && n >= limit) break;
		n++;
		double t = CACurrentMediaTime();
		CGImageRef im = draw_icon([NSURL fileURLWithPath:path], size);
		ms += (CACurrentMediaTime() - t) * 1e3;
		size_t w = im ? CGImageGetWidth(im) : 0, h = im ? CGImageGetHeight(im) : 0, vis = 0, col = 0;
		if (w && h) {
			NSMutableData *data = [NSMutableData dataWithLength:w * h * 4];
			const uint8_t *b = data.bytes;
			CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
			CGContextRef cx = CGBitmapContextCreate(data.mutableBytes, w, h, 8, w * 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
			CGContextDrawImage(cx, CGRectMake(0, 0, w, h), im);
			for (size_t i = 0; i < w * h; i++) { vis += b[i * 4 + 3] > 8; col += (b[i * 4] | b[i * 4 + 1] | b[i * 4 + 2]) != 0; }
			if (png) {
				NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:im];
				[[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}]
				    writeToFile:[NSString stringWithFormat:@"%@/%@.png", png, path.lastPathComponent] atomically:YES];
			}
			CGContextRelease(cx);
			CGColorSpaceRelease(cs);
		}
		CGImageRelease(im);
		if (!w || vis * 5 < w * h || col * 5 < w * h) {
			blank++;
			printf("     blank: %s (%zux%zu, %zu visible pixels, %zu colored)\n", path.lastPathComponent.UTF8String, w, h, vis, col);
		}
	}
	check(n && !blank, [NSString stringWithFormat:@"app icons at %d px: %d drawn, %d blank, %.0f ms each", size, n, blank, n ? ms / n : 0]);
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		int limit = -1, size = 128;
		NSString *png = nil;
		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "--icons") && i + 1 < argc) limit = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--size") && i + 1 < argc) size = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--png") && i + 1 < argc) png = @(argv[++i]);
			else { fprintf(stderr, "usage: %s [--icons N] [--size PIXELS] [--png DIR]\n", argv[0]); return 2; }
		}
		id<MTLDevice> d = MTLCreateSystemDefaultDevice();
		// without a Metal device RenderBox draws on the CPU and every icon is right: that would prove nothing
		if (!d) { printf("FAIL no Metal device\n"); return 1; }
		printf("device: %s (%s)\n", d.name.UTF8String, object_getClassName(d));
		gpu_checks(d);
		blur_check(d);
		if (limit) icon_checks(limit, size, png);
		printf("rdna3_icon_test: %d passed, %d failed\n", g_pass, g_fail);
		return g_fail ? 1 : 0;
	}
}
