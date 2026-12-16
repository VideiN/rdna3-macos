// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_dest_read_test (task 051): a draw that reads the render target it draws to, behind the barrier Metal asks for.
// Core Animation's generic shader blends like that while its specialised shaders are still being compiled, and it asks for
// the barrier BEFORE it sets the encoder's first pipeline. The plug-in starts the pass, and the clear, with that pipeline,
// so the barrier stood before the clear and the first draw read what the texture held earlier (metal-plugin patch 0011):
// shadows, masks and grouped layers were garbled for seconds after a login with an empty shader cache.
// Each case runs 1 to 3 full-size draws of "half of what is there + a constant", in a pass that clears or loads, into a
// private texture or an IOSurface that held something else before; the result is compared with the same sum on the CPU.
// Exit 0 = PASS. Uses the installed plugin.
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_dest_read_test.m -framework Foundation -framework Metal
//          -framework IOSurface -o rdna3_dest_read_test
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

static NSString *const kSource =
	@"#include <metal_stdlib>\n"
	"using namespace metal;\n"
	"struct V { float4 p [[position]]; };\n"
	"vertex V vs(uint i [[vertex_id]]) { V o; o.p = float4(float2(i & 1, i >> 1) * 2 - 1, 0, 1); return o; }\n"
	"fragment float4 half_plus(V v [[stage_in]], texture2d<float> d [[texture(0)]], constant float4 &k [[buffer(0)]])\n"
	"{ return d.read(uint2(v.p.xy)) * 0.5 + k; }\n"
	"fragment float4 fill(constant float4 &k [[buffer(0)]]) { return k; }\n";

static const float kClear[4] = { 0.8f, 0.4f, 0.6f, 1.0f }, kAdd[4] = { 0.1f, 0.2f, 0.05f, 0.25f };
static int g_pass, g_fail;

static id<MTLRenderPipelineState> pipeline(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fragment)
{
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
	d.vertexFunction = [lib newFunctionWithName:@"vs"];
	d.fragmentFunction = [lib newFunctionWithName:fragment];
	d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	return [dev newRenderPipelineStateWithDescriptor:d error:nil];
}

static id<MTLTexture> target(id<MTLDevice> dev, NSUInteger w, NSUInteger h, BOOL surface)
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	                                                                             width:w height:h mipmapped:NO];
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	d.storageMode = MTLStorageModePrivate;
	if (!surface) return [dev newTextureWithDescriptor:d];
	IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth : @(w), (id)kIOSurfaceHeight : @(h),
		(id)kIOSurfaceBytesPerElement : @4, (id)kIOSurfacePixelFormat : @0x42475241 });
	id<MTLTexture> t = s ? [dev newTextureWithDescriptor:d iosurface:s plane:0] : nil;
	if (s) CFRelease(s);
	return t;
}

static void test(id<MTLCommandQueue> q, id<MTLRenderPipelineState> read, id<MTLRenderPipelineState> fill,
                 NSUInteger w, NSUInteger h, BOOL surface, BOOL load, int draws, BOOL barrier_first)
{
	id<MTLTexture> t = target(q.device, w, h, surface);
	id<MTLBuffer> out = [q.device newBufferWithLength:w * h * 4 options:MTLResourceStorageModeShared];
	const float old[4] = { 0.1f, 0.9f, 0.2f, 0.5f };
	double want[4];
	long bad = 0;
	int worst = 0;
	MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
	p.colorAttachments[0].texture = t;
	p.colorAttachments[0].storeAction = MTLStoreActionStore;
	p.colorAttachments[0].loadAction = MTLLoadActionClear;
	p.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);

	// what the texture held before
	id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
	[e setRenderPipelineState:fill];
	[e setFragmentBytes:old length:sizeof old atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[e endEncoding];
	[cb commit];
	for (int c = 0; c < 4; c++) want[c] = load ? old[c] : kClear[c];

	p.colorAttachments[0].loadAction = load ? MTLLoadActionLoad : MTLLoadActionClear;
	p.colorAttachments[0].clearColor = MTLClearColorMake(kClear[0], kClear[1], kClear[2], kClear[3]);
	cb = [q commandBuffer];
	e = [cb renderCommandEncoderWithDescriptor:p];
	for (int i = 0; i < draws; i++) {
		if (!barrier_first) [e setRenderPipelineState:read];
		[e memoryBarrierWithScope:MTLBarrierScopeRenderTargets afterStages:MTLRenderStageFragment
		             beforeStages:MTLRenderStageFragment];
		if (barrier_first) [e setRenderPipelineState:read];
		[e setFragmentTexture:t atIndex:0];
		[e setFragmentBytes:kAdd length:sizeof kAdd atIndex:0];
		[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		for (int c = 0; c < 4; c++) want[c] = want[c] * 0.5 + kAdd[c];
	}
	[e endEncoding];
	id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
	[b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
	        sourceSize:MTLSizeMake(w, h, 1) toBuffer:out destinationOffset:0
	   destinationBytesPerRow:w * 4 destinationBytesPerImage:w * h * 4];
	[b endEncoding];
	[cb commit];
	[cb waitUntilCompleted];

	const uint8_t *px = out.contents;
	for (NSUInteger i = 0; t && i < w * h; i++) {
		static const int order[4] = { 2, 1, 0, 3 };
		int d = 0;
		for (int c = 0; c < 4; c++) d = MAX(d, abs(px[i * 4 + order[c]] - (int)lround(want[c] * 255)));
		bad += d > 2;
		worst = MAX(worst, d);
	}
	const BOOL ok = t && cb.status == MTLCommandBufferStatusCompleted && !bad;
	if (ok) g_pass++; else g_fail++;
	printf("%s %4lux%-4lu %-9s %-5s %d draw(s), barrier %s the pipeline: %ld pixels wrong, worst %d\n", ok ? "ok  " : "FAIL",
	       (unsigned long)w, (unsigned long)h, surface ? "IOSurface" : "private", load ? "load" : "clear", draws,
	       barrier_first ? "before" : "after", bad, worst);
}

int main(void)
{
	@autoreleasepool {
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		id<MTLCommandQueue> q = [dev newCommandQueue];
		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&err];
		id<MTLRenderPipelineState> read = lib ? pipeline(dev, lib, @"half_plus") : nil, fill = lib ? pipeline(dev, lib, @"fill") : nil;
		if (!q || !read || !fill) { printf("FAIL no device or pipeline: %s\n", err.localizedDescription.UTF8String); return 1; }
		static const NSUInteger size[][2] = { { 64, 64 }, { 128, 128 }, { 160, 120 }, { 1024, 600 } };
		for (size_t s = 0; s < sizeof size / sizeof size[0]; s++)
			for (int v = 0; v < 8; v++)
				for (int n = 1; n <= 3; n++)
					@autoreleasepool { test(q, read, fill, size[s][0], size[s][1], v & 1, v & 2, n, !(v & 4)); }
		printf("%s: %d passed, %d failed\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
	}
	return g_fail != 0;
}
