// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_iconcomposer_test (task 055): what Icon Composer 2 needs from the driver, each part on its own with known pixels.
//  link     a fragment function whose visible function call is switched off by a function constant, the constant handed down
//           two helpers inside a struct (RenderBox's has_custom_blend): the pipeline must exist and draw (translator 0003)
//  sampler  the same with the constant tested directly, drawn while a pixel-coordinate sampler is bound: the draw must not
//           be dropped (translator 0004: Icon Composer lost the icon's background)
//  export   a Display P3 half-float IOSurface image saved as PNG by ImageIO, whose Metal kernel reaches its output through
//           an argument buffer: the file must hold the picture (metal-plugin 0014: exports were empty). Run twice, the second
//           time in a child with NVMTL_NO_SURFACE_HOST=1: the defect only shows when the surface is a private image that is
//           copied in and out, which the plugin otherwise does only once the kext's host import limit is reached.
//  seam     full-screen quads that read the RGBA16Float target they draw to: every pixel must be right, also where the two
//           triangles meet (metal-plugin 0015: specks on the diagonal). RADV_DEBUG=nobinning makes a failure near certain.
//  ictool   Icon Composer's own command line tool renders a small icon in both design generations; the picture must be
//           opaque and show the background (skipped when the tool is not there). Also run both ways.
// Usage: rdna3_iconcomposer_test [rounds of seam, default 40] [path of ictool]. Exit 0 = PASS. Uses the installed plugin.
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_iconcomposer_test.m -framework Foundation -framework Metal
//          -framework IOSurface -framework ImageIO -framework CoreGraphics -o rdna3_iconcomposer_test
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <dlfcn.h>

static NSString *const kSource =
	@"#include <metal_stdlib>\n"
	"using namespace metal;\n"
	"constant uint kState [[function_constant(0)]];\n"
	"constant bool kCustom = (kState & (1u << 30)) != 0;\n"
	"[[visible]] float4 custom_blend(float4 a);\n"
	"struct State { uint a, b; bool custom() const { return (a & (1u << 30)) != 0; } };\n"
	"struct V { float4 p [[position]]; };\n"
	"vertex V vs(uint i [[vertex_id]]) { V o; o.p = float4(float2(i & 1, i >> 1) * 2 - 1, 0, 1); return o; }\n"
	"[[gnu::noinline]] static float4 inner(State s, float4 c) { if (s.custom()) return custom_blend(c); return c; }\n"
	"[[gnu::noinline]] static float4 outer(State s, float4 c) { return inner(s, c * 0.5) + inner(s, c * 0.5); }\n"
	"fragment float4 deep(constant float4 &k [[buffer(0)]]) { State s = { kState, 1 }; return outer(s, k); }\n"
	"fragment float4 flat_(constant float4 &k [[buffer(0)]]) { if (kCustom) return custom_blend(k); return k; }\n"
	"fragment float4 tex(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant float4 &k [[buffer(0)]])\n"
	"{ if (kCustom) return custom_blend(k); return t.sample(s, v.p.xy); }\n"
	"fragment float4 fill(constant float4 &k [[buffer(0)]]) { return k; }\n"
	"fragment float4 turn(V v [[stage_in]], texture2d<float> d [[texture(0)]]) { return d.read(uint2(v.p.xy)).gbra; }\n";

static int g_fail;

static void result(BOOL ok, const char *name, NSString *what)
{
	if (!ok) g_fail++;
	printf("%s %-8s %s\n", ok ? "ok  " : "FAIL", name, what.UTF8String);
}

static id<MTLRenderPipelineState> pipeline(id<MTLLibrary> lib, NSString *fragment, MTLPixelFormat format, NSError **err)
{
	const uint32_t state = 4;   // bit 30 is off: the visible function is never called, and no pipeline here supplies it
	MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
	[v setConstantValue:&state type:MTLDataTypeUInt atIndex:0];
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	d.vertexFunction = [lib newFunctionWithName:@"vs"];
	d.fragmentFunction = [lib newFunctionWithName:fragment constantValues:v error:err];
	d.colorAttachments[0].pixelFormat = format;
	return d.fragmentFunction ? [lib.device newRenderPipelineStateWithDescriptor:d error:err] : nil;
}

static id<MTLTexture> texture(id<MTLDevice> dev, MTLPixelFormat format, NSUInteger size)
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:size height:size mipmapped:NO];
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	d.storageMode = MTLStorageModePrivate;
	return [dev newTextureWithDescriptor:d];
}

static MTLRenderPassDescriptor *pass(id<MTLTexture> t, MTLLoadAction load)
{
	MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
	p.colorAttachments[0].texture = t;
	p.colorAttachments[0].loadAction = load;
	p.colorAttachments[0].storeAction = MTLStoreActionStore;
	return p;
}

static void copy_out(id<MTLCommandBuffer> cb, id<MTLTexture> t, id<MTLBuffer> out, NSUInteger bpp)
{
	id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
	[b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(t.width, t.height, 1)
	          toBuffer:out destinationOffset:0 destinationBytesPerRow:t.width * bpp destinationBytesPerImage:t.width * t.height * bpp];
	[b endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
}

// the pipeline `first` (or none) draws first, then `second`; with pixel, a pixel-coordinate sampler is bound all along
static void test_link(id<MTLCommandQueue> q, id<MTLLibrary> lib, const char *name, NSString *first, NSString *second, BOOL pixel)
{
	enum { SIZE = 64 };
	const float color[4] = { 0.2f, 0.6f, 0.4f, 1.0f }, other[4] = { 0.9f, 0.1f, 0.7f, 1.0f };
	const uint8_t want[4] = { 102, 153, 51, 255 };   // BGRA
	NSError *err = nil;
	id<MTLRenderPipelineState> a = first ? pipeline(lib, first, MTLPixelFormatBGRA8Unorm, &err) : nil;
	id<MTLRenderPipelineState> b = pipeline(lib, second, MTLPixelFormatBGRA8Unorm, &err);
	id<MTLRenderPipelineState> fill = pipeline(lib, @"fill", MTLPixelFormatBGRA8Unorm, &err);
	if ((first && !a) || !b || !fill) {
		result(NO, name, [NSString stringWithFormat:@"%@: no pipeline: %@", second, err.localizedDescription]);
		return;
	}
	id<MTLTexture> t = texture(q.device, MTLPixelFormatBGRA8Unorm, SIZE), source = texture(q.device, MTLPixelFormatBGRA8Unorm, SIZE);
	id<MTLBuffer> out = [q.device newBufferWithLength:SIZE * SIZE * 4 options:MTLResourceStorageModeShared];
	id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(source, MTLLoadActionClear)];
	[e setRenderPipelineState:fill];
	[e setFragmentBytes:first ? other : color length:sizeof color atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[e endEncoding];
	e = [cb renderCommandEncoderWithDescriptor:pass(t, MTLLoadActionClear)];
	MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
	sd.normalizedCoordinates = !pixel;
	[e setFragmentSamplerState:[q.device newSamplerStateWithDescriptor:sd] atIndex:0];
	[e setFragmentTexture:source atIndex:0];
	[e setFragmentBytes:color length:sizeof color atIndex:0];
	if (a) {
		[e setRenderPipelineState:a];
		[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	}
	[e setRenderPipelineState:b];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[e endEncoding];
	copy_out(cb, t, out, 4);
	const uint8_t *px = out.contents;
	long bad = 0;
	for (int i = 0; i < SIZE * SIZE; i++)
		for (int c = 0; c < 4; c++)
			if (abs(px[i * 4 + c] - want[c]) > 1) { bad++; break; }
	result(!bad, name, [NSString stringWithFormat:@"%@%@ with a %s sampler bound: %ld of %d pixels wrong", first ? [first stringByAppendingString:@", then "] : @"",
	                    second, pixel ? "pixel-coordinate" : "normalized", bad, SIZE * SIZE]);
}

static void test_seam(id<MTLCommandQueue> q, id<MTLLibrary> lib, int rounds)
{
	enum { SIZE = 544, DRAWS = 4 };
	static const float base[4] = { 0.5f, 0.25f, 0.75f, 1.0f };
	_Float16 want[4] = { 0.25f, 0.75f, 0.5f, 1.0f };   // four turns of (r, g, b) are one
	id<MTLRenderPipelineState> fill = pipeline(lib, @"fill", MTLPixelFormatRGBA16Float, nil), turn = pipeline(lib, @"turn", MTLPixelFormatRGBA16Float, nil);
	if (!fill || !turn) { result(NO, "seam", @"no pipeline"); return; }
	id<MTLTexture> t = texture(q.device, MTLPixelFormatRGBA16Float, SIZE);
	id<MTLBuffer> out = [q.device newBufferWithLength:SIZE * SIZE * 8 options:MTLResourceStorageModeShared];
	long bad = 0;
	int runs = 0;
	for (int r = 0; r < rounds; r++) @autoreleasepool {
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(t, MTLLoadActionClear)];
		[e setRenderPipelineState:fill];
		[e setFragmentBytes:base length:sizeof base atIndex:0];
		[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		[e setFragmentTexture:t atIndex:0];
		for (int i = 0; i < DRAWS; i++) {
			[e memoryBarrierWithScope:MTLBarrierScopeRenderTargets afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment];
			[e setRenderPipelineState:turn];
			[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		}
		[e endEncoding];
		copy_out(cb, t, out, 8);
		const long before = bad;
		for (size_t i = 0; i < SIZE * SIZE; i++) bad += memcmp((uint8_t *)out.contents + i * 8, want, 8) != 0;
		runs += bad != before;
	}
	result(!bad, "seam", [NSString stringWithFormat:@"%d rounds of %d quads that read their RGBA16Float target: %d rounds wrong, %ld pixels", rounds, DRAWS, runs, bad]);
}

static void test_export(const char *how)
{
	enum { SIZE = 512 };
	typedef CGContextRef (*make_context)(IOSurfaceRef, size_t, size_t, size_t, size_t, CGColorSpaceRef, uint32_t);
	typedef CGImageRef (*make_image)(CGContextRef);
	make_context context = (make_context)dlsym(RTLD_DEFAULT, "CGIOSurfaceContextCreate");
	make_image image = (make_image)dlsym(RTLD_DEFAULT, "CGIOSurfaceContextCreateImage");
	if (!context || !image) { result(YES, "export", @"skipped: CoreGraphics has no IOSurface context here"); return; }
	IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth : @(SIZE), (id)kIOSurfaceHeight : @(SIZE),
		(id)kIOSurfaceBytesPerElement : @8, (id)kIOSurfacePixelFormat : @0x52476841 });   // 'RGhA'
	IOSurfaceLock(s, 0, NULL);
	for (int y = 0; y < SIZE; y++)
		for (int x = 0; x < SIZE; x++) {
			const _Float16 p[4] = { (float)x / SIZE, (float)y / SIZE, 0.5f, 1.0f };
			memcpy((uint8_t *)IOSurfaceGetBaseAddress(s) + (size_t)y * IOSurfaceGetBytesPerRow(s) + x * 8, p, 8);
		}
	IOSurfaceUnlock(s, 0, NULL);
	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceExtendedDisplayP3);
	CGContextRef c = context(s, SIZE, SIZE, 16, 64, space,
	                         (uint32_t)kCGImageAlphaPremultipliedLast | (uint32_t)kCGBitmapFloatComponents | (uint32_t)kCGBitmapByteOrder16Little);
	CGImageRef i = c ? image(c) : NULL;
	NSMutableData *png = [NSMutableData new];
	CGImageDestinationRef d = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL);
	if (i) CGImageDestinationAddImage(d, i, NULL);
	const BOOL saved = i && CGImageDestinationFinalize(d);
	CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)png, NULL);
	CGImageRef back = saved && src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
	NSData *px = back ? CFBridgingRelease(CGDataProviderCopyData(CGImageGetDataProvider(back))) : nil;
	const size_t bits = back ? CGImageGetBitsPerComponent(back) : 0, pixel = back ? CGImageGetBitsPerPixel(back) / 8 : 0;
	long bad = 0;
	if (back && CGImageGetWidth(back) == SIZE && CGImageGetHeight(back) == SIZE && pixel && (bits == 8 || bits == 16)) {
		for (size_t y = 0; y < SIZE; y++)
			for (size_t x = 0; x < SIZE; x++) {
				const uint8_t *p = (const uint8_t *)px.bytes + y * CGImageGetBytesPerRow(back) + x * pixel;
				const float want[3] = { (float)x / SIZE, (float)y / SIZE, 0.5f };
				for (int k = 0; k < 3; k++) {
					const float v = bits == 8 ? p[k] / 255.0f : (float)(CFSwapInt16LittleToHost(((const uint16_t *)p)[k])) / 65535.0f;
					if (fabsf(v - want[k]) > 0.02f) { bad++; break; }
				}
			}
	} else bad = -1;
	result(!bad, "export", [NSString stringWithFormat:@"Display P3 half-float image as PNG, %s: %ld pixels wrong (%lu bytes, %zu bits)", how, bad, png.length, bits]);
	if (back) CGImageRelease(back);
	if (src) CFRelease(src);
	if (i) CGImageRelease(i);
	if (c) CGContextRelease(c);
	CFRelease(d); CGColorSpaceRelease(space); CFRelease(s);
}

// the surfaces' own pages imported by the GPU (unless the limit is reached), or private images copied in and out
static NSDictionary *environment(BOOL copies)
{
	NSMutableDictionary *e = [NSProcessInfo.processInfo.environment mutableCopy];
	e[@"NVMTL_NO_SURFACE_HOST"] = copies ? @"1" : nil;
	return e;
}

static void test_export_copies(void)
{
	NSTask *t = [NSTask new];
	t.executableURL = NSBundle.mainBundle.executableURL;
	t.arguments = @[ @"export-copies" ];
	t.environment = environment(YES);
	fflush(stdout);
	const BOOL ran = [t launchAndReturnError:nil];
	if (ran) [t waitUntilExit];
	if (!ran) result(NO, "export", @"the second run did not start");
	else g_fail += t.terminationStatus != 0;
}

static void test_ictool(NSString *tool, BOOL copies)
{
	if (![NSFileManager.defaultManager isExecutableFileAtPath:tool]) {
		result(YES, "ictool", [NSString stringWithFormat:@"skipped: no %@", tool]);
		return;
	}
	NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:@"rdna3_iconcomposer_test"];
	NSString *icon = [dir stringByAppendingPathComponent:@"test.icon"], *assets = [icon stringByAppendingPathComponent:@"Assets"];
	[NSFileManager.defaultManager createDirectoryAtPath:assets withIntermediateDirectories:YES attributes:nil error:nil];
	[@"<svg width=\"1024\" height=\"1024\" xmlns=\"http://www.w3.org/2000/svg\"><circle cx=\"512\" cy=\"512\" r=\"200\" fill=\"#FFD60A\"/></svg>"
	    writeToFile:[assets stringByAppendingPathComponent:@"disc.svg"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
	[@"{ \"fill\" : { \"solid\" : \"display-p3:0.20,0.60,0.25,1.0\" }, \"groups\" : [ { \"layers\" : [ { \"glass\" : true, \"image-name\" : \"disc.svg\", "
	  "\"name\" : \"disc\" } ], \"shadow\" : { \"kind\" : \"neutral\", \"opacity\" : 0.5 }, \"specular\" : true, "
	  "\"translucency\" : { \"enabled\" : true, \"value\" : 0.5 } } ], \"supported-platforms\" : { \"squares\" : \"shared\" } }"
	    writeToFile:[icon stringByAppendingPathComponent:@"icon.json"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
	for (NSString *generation in @[ @"26", @"27" ])
		for (NSString *rendition in @[ @"Default", @"Dark", @"TintedLight", @"ClearLight" ]) @autoreleasepool {
			NSString *png = [dir stringByAppendingFormat:@"/%@-%@-%d-%d.png", generation, rendition, copies, getpid()];
			NSTask *t = [NSTask new];
			t.executableURL = [NSURL fileURLWithPath:tool];
			t.arguments = @[ icon, @"--export-image", @"--output-file", png, @"--platform", @"iOS", @"--rendition", rendition,
				@"--width", @"256", @"--height", @"256", @"--scale", @"1", @"--design-generation", generation ];
			t.environment = environment(copies);
			t.standardOutput = t.standardError = [NSFileHandle fileHandleWithNullDevice];
			const BOOL ran = [t launchAndReturnError:nil];
			if (ran) [t waitUntilExit];
			uint8_t *px = calloc(256 * 256, 4);
			CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:png], NULL);
			CGImageRef i = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
			CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
			CGContextRef c = CGBitmapContextCreate(px, 256, 256, 8, 1024, space, (uint32_t)kCGImageAlphaPremultipliedLast);
			if (i) CGContextDrawImage(c, CGRectMake(0, 0, 256, 256), i);
			long clear = 0;
			for (int k = 0; k < 256 * 256; k++) clear += px[k * 4 + 3] < 250;
			const uint8_t *ground = px + (128 * 256 + 24) * 4, *disc = px + (128 * 256 + 128) * 4;   // left of the disc, and its middle
			BOOL ok = i && clear < 256 * 256 / 10;   // only the rounded corners are clear
			if ([rendition isEqual:@"Default"]) ok = ok && ground[1] > ground[0] + 50 && ground[1] > ground[2] + 40;   // green
			if (![rendition hasPrefix:@"T"] && ![rendition hasPrefix:@"C"]) ok = ok && disc[0] > 150 && disc[0] > disc[2] + 60;   // yellow
			else ok = ok && abs(disc[1] - ground[1]) > 15;
			result(ok, "ictool", [NSString stringWithFormat:@"design %@ %-11s %s: %ld of 65536 pixels not opaque, background %d %d %d, disc %d %d %d", generation,
			                      rendition.UTF8String, copies ? "copies" : "import", clear, ground[0], ground[1], ground[2], disc[0], disc[1], disc[2]]);
			CGContextRelease(c); CGColorSpaceRelease(space);
			if (i) CGImageRelease(i);
			if (src) CFRelease(src);
			free(px);
		}
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc == 2 && !strcmp(argv[1], "export-copies")) {
			test_export("surfaces copied");
			return g_fail != 0;
		}
		const int rounds = argc > 1 ? atoi(argv[1]) : 40;
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		id<MTLCommandQueue> q = [dev newCommandQueue];
		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&err];
		if (!q || !lib) { printf("FAIL no device or library: %s\n", err.localizedDescription.UTF8String); return 1; }
		test_link(q, lib, "link", nil, @"deep", NO);
		test_link(q, lib, "sampler", nil, @"flat_", YES);
		test_link(q, lib, "sampler", nil, @"deep", YES);
		test_link(q, lib, "sampler", nil, @"tex", YES);
		test_link(q, lib, "sampler", @"tex", @"flat_", YES);
		test_export("surfaces imported");
		test_export_copies();
		test_seam(q, lib, rounds);
		NSString *tool = argc > 2 ? @(argv[2]) : @"/Applications/Icon Composer.app/Contents/Executables/ictool";
		test_ictool(tool, NO);
		if ([NSFileManager.defaultManager isExecutableFileAtPath:tool]) test_ictool(tool, YES);
		printf("%s: %d failed\n", g_fail ? "FAIL" : "PASS", g_fail);
	}
	return g_fail != 0;
}
