// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_fishbowl_bench (task 037): Core Animation's canvas frame in Safari's GPU process, reduced to its Metal calls.
// One 1501x1154 BGRA IOSurface (--row 6016: WebKit's, off RADV's 256-byte pitch; 6144: on it), loaded (not cleared)
// each frame; --fish N draws of a nine-part rect (9 quads, 18 triangles, uint16 indices, CA::OGL::emit_nine_part_rect)
// sampling a 128x128 sprite with source-over blending in hardware, or (--fetch) reading [[color(0)]] and blending in
// the shader (programmable blending, as CA's fixed_frag_*_cpf pipelines do); then commit + waitUntilCompleted
// (MetalContext::finish at the next set_surface). Prints mean wall ms per frame and GPU ms (GPUEndTime - GPUStartTime).
// --bundle <NVMTLDriver.bundle>: a staged plugin (dlopened; -[NVMTLDevice initWithAcceleratorPort:] on NMXAccel).
// --check: after the frames, the pixels of the last frame against a CPU model of it (fetch and blend paths must agree).
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_fishbowl_bench.m -framework Metal -framework IOSurface
//          -framework IOKit -framework Foundation -o rdna3_fishbowl_bench
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 1501
#define H 1154

static const char *kShader =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 p [[position]]; float2 t; };\n"
    "vertex V vs(uint v [[vertex_id]], const device float4 *in [[buffer(0)]]) { V o; o.p = float4(in[v].xy, 0, 1); o.t = in[v].zw; return o; }\n"
    "fragment float4 fs_blend(V i [[stage_in]], texture2d<float> s [[texture(0)]]) {\n"
    "  constexpr sampler sm(filter::nearest); return s.sample(sm, i.t); }\n"
    "fragment float4 fs_fetch(V i [[stage_in]], texture2d<float> s [[texture(0)]], float4 dst [[color(0)]]) {\n"
    "  constexpr sampler sm(filter::nearest); float4 c = s.sample(sm, i.t); return c + dst * (1.0 - c.a); }\n";

static uint32_t sprite_px(unsigned x, unsigned y)   // premultiplied BGRA: an opaque body, a half-transparent rim, a clear border
{
	const int dx = (int)x - 64, dy = (int)y - 64, r2 = dx * dx + dy * dy;
	if (r2 < 40 * 40) return 0xFF000000u | ((x * 2) & 0xFF) << 16 | ((y * 2) & 0xFF) << 8 | 0x40;
	if (r2 < 60 * 60) return 0x80000000u | 0x40 << 16 | 0x20 << 8 | 0x10;
	return 0;
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		const char *bundle = NULL;
		int fish = 400, frames = 200, fetch = 0, check = 0;
		size_t row = 6016;
		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "--bundle") && i + 1 < argc) bundle = argv[++i];
			else if (!strcmp(argv[i], "--fish") && i + 1 < argc) fish = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--row") && i + 1 < argc) row = strtoul(argv[++i], NULL, 0);
			else if (!strcmp(argv[i], "--fetch")) fetch = 1;
			else if (!strcmp(argv[i], "--check")) check = 1;
			else {
				fprintf(stderr, "usage: %s [--bundle B] [--fish N] [--frames N] [--row BYTES] [--fetch] [--check]\n", argv[0]);
				return 1;
			}
		}
		if (fish < 1 || fish > 4000 || frames < 2 || row < W * 4) return 1;
		id<MTLDevice> dev = nil;
		if (bundle) {
			NSBundle *b = [NSBundle bundleWithPath:@(bundle)];
			void *h = b ? dlopen(b.executablePath.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL) : NULL;
			Class cls = objc_getClass("NVMTLDevice");
			io_service_t port = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NMXAccel"));
			if (!h || !cls || !port) return 1;
			dev = ((id (*)(id, SEL, io_service_t))objc_msgSend)([cls alloc], sel_registerName("initWithAcceleratorPort:"), port);
		} else
			dev = MTLCreateSystemDefaultDevice();
		if (!dev) return 1;
		id<MTLCommandQueue> q = [dev newCommandQueue];
		NSError *err = nil;
		id<MTLLibrary> lib = [dev newLibraryWithSource:@(kShader) options:nil error:&err];
		MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
		pd.vertexFunction = [lib newFunctionWithName:@"vs"];
		pd.fragmentFunction = [lib newFunctionWithName:fetch ? @"fs_fetch" : @"fs_blend"];
		pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		if (!fetch) {
			pd.colorAttachments[0].blendingEnabled = YES;
			pd.colorAttachments[0].sourceRGBBlendFactor = pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
			pd.colorAttachments[0].destinationRGBBlendFactor = pd.colorAttachments[0].destinationAlphaBlendFactor =
			    MTLBlendFactorOneMinusSourceAlpha;
		}
		id<MTLRenderPipelineState> ps = lib ? [dev newRenderPipelineStateWithDescriptor:pd error:&err] : nil;
		if (!ps) {
			printf("pipeline: %s\n", err.localizedDescription.UTF8String);
			return 1;
		}
		MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:128 height:128 mipmapped:NO];
		id<MTLTexture> spr = [dev newTextureWithDescriptor:sd];
		uint32_t *sp = malloc(128 * 128 * 4);
		for (unsigned y = 0; y < 128; y++)
			for (unsigned x = 0; x < 128; x++) sp[y * 128 + x] = sprite_px(x, y);
		[spr replaceRegion:MTLRegionMake2D(0, 0, 128, 128) mipmapLevel:0 withBytes:sp bytesPerRow:128 * 4];

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
		NSDictionary *p = @{(id)kIOSurfaceWidth : @W, (id)kIOSurfaceHeight : @H, (id)kIOSurfaceBytesPerElement : @4,
		                    (id)kIOSurfaceBytesPerRow : @(row), (id)kIOSurfacePixelFormat : @(0x42475241)};
#pragma clang diagnostic pop
		IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)p);
		if (!s || IOSurfaceGetBytesPerRow(s) != row) return 1;
		IOSurfaceLock(s, 0, NULL);
		memset(IOSurfaceGetBaseAddress(s), 0x20, IOSurfaceGetAllocSize(s));
		IOSurfaceUnlock(s, 0, NULL);
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:s plane:0];
		if (!t) return 1;

		// fish k: a 96x64 nine-part rect at a spot that moves each frame; 16 vertices, 54 indices
		const size_t vbytes = (size_t)fish * 16 * 16;
		id<MTLBuffer> vb[3];
		for (int i = 0; i < 3; i++) vb[i] = [dev newBufferWithLength:vbytes options:MTLResourceStorageModeShared];
		uint16_t idx[54];
		for (unsigned qy = 0, n = 0; qy < 3; qy++)
			for (unsigned qx = 0; qx < 3; qx++) {
				const uint16_t a = (uint16_t)(qy * 4 + qx), b = a + 1, c = a + 4, d = a + 5;
				const uint16_t six[6] = {a, b, c, b, d, c};
				memcpy(idx + n, six, sizeof six);
				n += 6;
			}
		id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof idx options:MTLResourceStorageModeShared];
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = t;
		rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		double wall = 0, gpu = 0;
		int gpuN = 0;
		for (int f = 0; f < frames; f++) {
			float *v = vb[f % 3].contents;
			for (int k = 0; k < fish; k++) {
				const float x0 = (float)((k * 37 + f * 5) % (W - 96)), y0 = (float)((k * 53 + f * 3) % (H - 64));
				const float xs[4] = {x0, x0 + 16, x0 + 80, x0 + 96}, ys[4] = {y0, y0 + 16, y0 + 48, y0 + 64};
				const float us[4] = {0, 16 / 128.f, 80 / 128.f, 96 / 128.f}, vs_[4] = {0, 16 / 128.f, 48 / 128.f, 64 / 128.f};
				for (int j = 0; j < 16; j++) {
					float *o = v + ((size_t)k * 16 + j) * 4;
					o[0] = xs[j % 4] / W * 2 - 1;
					o[1] = 1 - ys[j / 4] / H * 2;
					o[2] = us[j % 4];
					o[3] = vs_[j / 4];
				}
			}
			const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
			id<MTLCommandBuffer> cb = [q commandBuffer];
			id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
			[re setRenderPipelineState:ps];
			[re setFragmentTexture:spr atIndex:0];
			for (int k = 0; k < fish; k++) {
				[re setVertexBuffer:vb[f % 3] offset:(NSUInteger)k * 16 * 16 atIndex:0];
				[re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:54 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
			}
			[re endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			if (f >= 2) {   // the first frames (pipeline, first upload) are not counted
				wall += (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
				if (cb.GPUEndTime > cb.GPUStartTime) {
					gpu += (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
					gpuN++;
				}
			}
			if (cb.status != MTLCommandBufferStatusCompleted) {
				printf("frame %d: command buffer status %ld\n", f, (long)cb.status);
				return 2;
			}
		}
		const int n = frames - 2;
		printf("fishbench %s row %zu fish %d (%d tris/frame): wall %.3f ms/frame (%.0f fps)  gpu %.3f ms/frame (%d timed)\n",
		       fetch ? "fetch" : "blend", row, fish, fish * 18, wall / n, 1000.0 * n / wall, gpuN ? gpu / gpuN : -1.0, gpuN);
		int rc = 0;
		if (check) {   // the last frame's fish over the previous frames' pixels: compare one fish fully inside on top of
			// nothing else is not possible in general; instead redraw one frame of 1 fish on a known background in both modes
			IOSurfaceLock(s, 0, NULL);
			memset(IOSurfaceGetBaseAddress(s), 0x20, IOSurfaceGetAllocSize(s));
			IOSurfaceUnlock(s, 0, NULL);
			// overlapping fish: two at the same spot, then one 8 px right: the fetch path must order them like blending does
			float *v = vb[0].contents;
			const float off[3][2] = {{200, 300}, {200, 300}, {208, 300}};
			for (int k = 0; k < 3; k++) {
				const float x0 = off[k][0], y0 = off[k][1];
				const float xs[4] = {x0, x0 + 16, x0 + 80, x0 + 96}, ys[4] = {y0, y0 + 16, y0 + 48, y0 + 64};
				const float us[4] = {0, 16 / 128.f, 80 / 128.f, 96 / 128.f}, vs_[4] = {0, 16 / 128.f, 48 / 128.f, 64 / 128.f};
				for (int j = 0; j < 16; j++) {
					float *o = v + ((size_t)k * 16 + j) * 4;
					o[0] = xs[j % 4] / W * 2 - 1;
					o[1] = 1 - ys[j / 4] / H * 2;
					o[2] = us[j % 4];
					o[3] = vs_[j / 4];
				}
			}
			id<MTLCommandBuffer> cb = [q commandBuffer];
			id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
			[re setRenderPipelineState:ps];
			[re setFragmentTexture:spr atIndex:0];
			for (int k = 0; k < 3; k++) {
				[re setVertexBuffer:vb[0] offset:(NSUInteger)k * 16 * 16 atIndex:0];
				[re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:54 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
			}
			[re endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			// CPU model: dst = src + dst * (1 - src.a) per 8-bit channel, three times
			unsigned bad = 0, worst = 0;
			IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
			const uint8_t *base = IOSurfaceGetBaseAddress(s);
			for (unsigned y = 290; y < 374; y++)
				for (unsigned x = 190; x < 314; x++) {
					float d[4] = {0x20 / 255.f, 0x20 / 255.f, 0x20 / 255.f, 0x20 / 255.f};
					for (int k = 0; k < 3; k++) {
						const int lx = (int)x - (int)off[k][0], ly = (int)y - (int)off[k][1];
						if (lx < 0 || lx >= 96 || ly < 0 || ly >= 64) continue;
						const uint32_t sp_ = sprite_px((unsigned)lx, (unsigned)ly);
						const float sa = (sp_ >> 24) / 255.f;
						for (int ch = 0; ch < 4; ch++) d[ch] = ((sp_ >> (8 * ch)) & 0xFF) / 255.f + d[ch] * (1 - sa);
					}
					const uint8_t *px = base + (size_t)y * row + (size_t)x * 4;
					for (int ch = 0; ch < 4; ch++) {
						const int want = (int)(d[ch] * 255.f + 0.5f), got = px[ch], e = abs(want - got);
						if (e > (int)worst) worst = (unsigned)e;
						if (e > 2 && !bad++) printf("  check: (%u,%u) ch %d = %d, want %d\n", x, y, ch, got, want);
					}
				}
			IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
			printf("check (%s): 3 overlapping fish over 124x84 px: %u channel values off by more than 2 (worst %u) -> %s\n",
			       fetch ? "fetch" : "blend", bad, worst, bad ? "FAIL" : "PASS");
			rc = bad ? 2 : 0;
		}
		free(sp);
		t = nil;
		CFRelease(s);
		return rc;
	}
}
