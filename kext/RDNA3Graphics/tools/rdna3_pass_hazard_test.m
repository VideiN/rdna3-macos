// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
// rdna3_pass_hazard_test: consecutive render passes whose second half consumes, as early as it can, what the first one wrote.
// Each case runs a slow full-size pass (or dispatch) that writes a value which changes every round, then reads it from a
// vertex stage, a vertex / index / indirect buffer, a compute shader or a blit of the same command buffer. A missing wait
// reads the value of the round before. The last cases check what a Clear pass with a small render area leaves outside it.
//   clang -fobjc-arc -framework Foundation -framework Metal rdna3_pass_hazard_test.m -o rdna3_pass_hazard_test
//   rdna3_pass_hazard_test [rounds [images]]     images: only the compressed image cases; exit 0: all cases pass
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#define BIG 2048
#define SMALL 64
static NSString *const SRC = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct V { float4 p [[position]]; float4 c [[flat]]; };\n"
"vertex V vfull(uint i [[vertex_id]]) { V o; o.p = float4(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0, 0, 1); o.c = 0; return o; }\n"
"static float slow(float2 p, float v) { float a = p.x * 1e-3; for (int i = 0; i < 300; i++) a = sin(a + p.y * 1e-3); return a > 5.0 ? 0.0 : v; }\n"
"fragment float4 fslow(V in [[stage_in]], constant float &v [[buffer(0)]]) { return float4(slow(in.p.xy, v), 0, 0, 1); }\n"
"fragment float4 fslowbuf(V in [[stage_in]], constant float &v [[buffer(0)]], device float *o [[buffer(1)]]) { float r = slow(in.p.xy, v); o[uint(in.p.x) & 1023] = r; return float4(r, 0, 0, 1); }\n"
"fragment float4 fflat(V in [[stage_in]]) { return in.c; }\n"
"fragment float4 fconst(constant float4 &c [[buffer(0)]]) { return c; }\n"
"fragment float4 fread(V in [[stage_in]], texture2d<float> t [[texture(0)]]) { return float4(t.read(uint2(2040, 2040)).r, 0, 0, 1); }\n"
"fragment float4 fmip(V in [[stage_in]], texture2d<float> t [[texture(0)]], constant uint &l [[buffer(0)]]) { return t.read(uint2(in.p.xy) % uint2(t.get_width(l), t.get_height(l)), l); }\n"
"vertex V vtex(uint i [[vertex_id]], texture2d<float> t [[texture(0)]]) { V o; o.p = float4(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0, 0, 1); o.c = float4(t.read(uint2(2040, 2040)).r, 0, 0, 1); return o; }\n"
"vertex V vbuf(uint i [[vertex_id]], const device float *b [[buffer(0)]]) { V o; o.p = float4(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0, 0, 1); o.c = float4(b[1000], 0, 0, 1); return o; }\n"
"vertex V vbuflast(uint i [[vertex_id]], const device float *b [[buffer(0)]], constant uint &at [[buffer(1)]]) { V o; o.p = float4(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0, 0, 1); o.c = float4(b[at], 0, 0, 1); return o; }\n"
"kernel void kslow(device float *o [[buffer(0)]], constant float &v [[buffer(1)]], uint2 g [[thread_position_in_grid]]) { float r = slow(float2(g), v); o[g.x & 1023] = r; }\n"
"kernel void kread(texture2d<float> t [[texture(0)]], device float *o [[buffer(0)]]) { o[0] = t.read(uint2(2040, 2040)).r; }\n";
static id<MTLDevice> D; static id<MTLCommandQueue> Q; static id<MTLLibrary> L;
static id<MTLTexture> big, bigbt, small; static id<MTLBuffer> btb, buf, rb;
static id<MTLRenderPipelineState> pso(NSString *v, NSString *f, MTLPixelFormat fmt)
{
	MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new]; NSError *e = nil;
	d.vertexFunction = [L newFunctionWithName:v]; d.fragmentFunction = [L newFunctionWithName:f]; d.colorAttachments[0].pixelFormat = fmt;
	id<MTLRenderPipelineState> p = [D newRenderPipelineStateWithDescriptor:d error:&e];
	if (!p) { printf("pipeline %s + %s: %s\n", v.UTF8String, f.UTF8String, e.description.UTF8String); exit(2); }
	return p;
}
static id<MTLRenderCommandEncoder> enc(id<MTLCommandBuffer> cb, id<MTLTexture> t, MTLLoadAction a, NSUInteger w, NSUInteger h)
{
	MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor renderPassDescriptor];
	r.colorAttachments[0].texture = t; r.colorAttachments[0].loadAction = a; r.colorAttachments[0].storeAction = MTLStoreActionStore;
	r.colorAttachments[0].clearColor = MTLClearColorMake(0.5, 0.25, 0.125, 1);
	if (w) { r.renderTargetWidth = w; r.renderTargetHeight = h; }
	return [cb renderCommandEncoderWithDescriptor:r];
}
static void tri(id<MTLRenderCommandEncoder> e) { [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; }
static void back(id<MTLCommandBuffer> cb, id<MTLTexture> t, NSUInteger x, NSUInteger y, NSUInteger off)
{
	id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
	[b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(x, y, 0) sourceSize:MTLSizeMake(1, 1, 1)
	          toBuffer:rb destinationOffset:off destinationBytesPerRow:256 destinationBytesPerImage:256];
	[b endEncoding];
}
static int fails;
static void verdict(const char *n, int bad, int total) { printf("%-58s %s (%d/%d wrong)\n", n, bad ? "FAIL" : "ok", bad, total); if (bad) fails++; }
int main(int argc, char **argv)
{
	@autoreleasepool {
		const int rounds = argc > 1 ? atoi(argv[1]) : 40, only_images = argc > 2 && !strcmp(argv[2], "images"); NSError *e = nil;
		D = MTLCreateSystemDefaultDevice(); Q = [D newCommandQueue]; L = [D newLibraryWithSource:SRC options:nil error:&e];
		if (!L) { printf("library: %s\n", e.description.UTF8String); return 2; }
		printf("device %s, %d rounds\n", D.name.UTF8String, rounds);
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:BIG height:BIG mipmapped:NO];
		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
		big = [D newTextureWithDescriptor:td];
		btb = [D newBufferWithLength:BIG * 4 * BIG options:MTLResourceStorageModePrivate];
		bigbt = [btb newTextureWithDescriptor:td offset:0 bytesPerRow:BIG * 4];
		td.width = td.height = SMALL; small = [D newTextureWithDescriptor:td];
		buf = [D newBufferWithLength:65536 options:MTLResourceStorageModePrivate]; rb = [D newBufferWithLength:65536 options:MTLResourceStorageModeShared];
		id<MTLRenderPipelineState> slow = pso(@"vfull", @"fslow", MTLPixelFormatR32Float), slowbuf = pso(@"vfull", @"fslowbuf", MTLPixelFormatR32Float),
			vtex = pso(@"vtex", @"fflat", MTLPixelFormatR32Float), vbuf = pso(@"vbuf", @"fflat", MTLPixelFormatR32Float),
			vlast = pso(@"vbuflast", @"fflat", MTLPixelFormatR32Float), plain = pso(@"vfull", @"fconst", MTLPixelFormatR32Float),
			fread_ = pso(@"vfull", @"fread", MTLPixelFormatR32Float), col = pso(@"vfull", @"fconst", MTLPixelFormatRGBA8Unorm);
		id<MTLComputePipelineState> kslow = [D newComputePipelineStateWithFunction:[L newFunctionWithName:@"kslow"] error:&e],
			kread = [D newComputePipelineStateWithFunction:[L newFunctionWithName:@"kread"] error:&e];
		const char *names[] = { "texture drawn, then read by the next fragment stage", "texture drawn, then read by the next vertex stage",
			"texture drawn, then read by the vertex stage of a 2nd draw", "buffer written by a fragment, then read by a vertex stage",
			"buffer written by a 2nd pipeline of the pass, same", "buffer-backed texture drawn, buffer read by a vertex stage",
			"pass, dispatch writing a buffer, then a vertex stage", "texture drawn, then read by a dispatch", "texture drawn, then blitted" };
		for (int c = only_images ? 9 : 0; c < 9; c++) {
			int bad = 0;
			if (c == 5 && !bigbt) { printf("%-58s skipped: no buffer-backed target\n", names[c]); continue; }
			for (int r = 0; r < rounds; r++) @autoreleasepool {
				const float v = 1 + r + 1000 * c;
				id<MTLCommandBuffer> cb = [Q commandBuffer];
				for (int k = 0; k < 2; k++) {	/* a narrow pass first, so that the next one starts from that state */
					id<MTLRenderCommandEncoder> a = enc(cb, small, MTLLoadActionClear, 0, 0); float q[4] = { 0 };
					[a setRenderPipelineState:plain]; [a setFragmentBytes:q length:16 atIndex:0]; tri(a); [a endEncoding]; }
				id<MTLRenderCommandEncoder> a = enc(cb, c == 5 ? bigbt : big, MTLLoadActionClear, 0, 0);
				if (c == 4) { [a setRenderPipelineState:slow]; [a setFragmentBytes:&v length:4 atIndex:0]; tri(a); }
				[a setRenderPipelineState:c == 3 || c == 4 ? slowbuf : slow]; [a setFragmentBytes:&v length:4 atIndex:0];
				if (c == 3 || c == 4) [a setFragmentBuffer:buf offset:0 atIndex:1];
				tri(a); [a endEncoding];
				if (c == 6) {
					id<MTLComputeCommandEncoder> k = [cb computeCommandEncoder]; [k setComputePipelineState:kslow];
					[k setBuffer:buf offset:0 atIndex:0]; [k setBytes:&v length:4 atIndex:1];
					[k dispatchThreads:MTLSizeMake(BIG, BIG, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [k endEncoding]; }
				if (c == 7) {
					id<MTLComputeCommandEncoder> k = [cb computeCommandEncoder]; [k setComputePipelineState:kread];
					[k setTexture:big atIndex:0]; [k setBuffer:rb offset:0 atIndex:0];
					[k dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)]; [k endEncoding];
				} else if (c == 8) back(cb, big, 2040, 2040, 0);
				else {
					a = enc(cb, small, MTLLoadActionClear, 0, 0); const uint32_t at = BIG * 2040 + 2040;
					if (c == 2) { float q[4] = { 0 }; [a setRenderPipelineState:plain]; [a setFragmentBytes:q length:16 atIndex:0]; tri(a); }
					[a setRenderPipelineState:c == 0 ? fread_ : c < 3 ? vtex : c == 5 ? vlast : vbuf];
					if (c == 0) [a setFragmentTexture:big atIndex:0]; else if (c < 3) [a setVertexTexture:big atIndex:0];
					else { [a setVertexBuffer:c == 5 ? btb : buf offset:0 atIndex:0]; if (c == 5) [a setVertexBytes:&at length:4 atIndex:1]; }
					tri(a); [a endEncoding]; back(cb, small, 32, 32, 0);
				}
				[cb commit]; [cb waitUntilCompleted];
				if (*(float *)rb.contents != v) bad++;
			}
			verdict(names[c], bad, rounds);
		}
		/* Compressed images, whose data and metadata the colour blocks and the shaders may cache apart: draw a level, read it in
		   the next pass, every round with another colour. A missing L2 write-back shows in about 1 of 500 reads, so give this
		   thousands of rounds. */
		const struct { NSUInteger w, h; BOOL mips; const char *name; } img[] = {
			{ 1800, 1600, YES, "each level of a mipmapped image, then read" }, { 1501, 1154, NO, "1501x1154 image, then read" },
			{ 450, 400, NO, "450x400 image, then read" }, { 128, 64, NO, "128x64 image, then read" } };
		for (int n = 0; n < 4; n++) {
			MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:img[n].w height:img[n].h mipmapped:img[n].mips];
			md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; md.storageMode = MTLStorageModePrivate;
			id<MTLTexture> m = [D newTextureWithDescriptor:md]; md.mipmapLevelCount = 1; md.width = md.height = SMALL; id<MTLTexture> o = [D newTextureWithDescriptor:md];
			id<MTLRenderPipelineState> fm = pso(@"vfull", @"fmip", MTLPixelFormatRGBA8Unorm);
			int bad = 0, total = 0;
			for (int r = 0; r < rounds; r++) for (uint32_t l = 0; l < m.mipmapLevelCount; l++) @autoreleasepool {
				float q[4] = { ((r * 37 + l * 11) & 255) / 255.f, ((r * 91 + l) & 255) / 255.f, (r & 1) ? 1.f : 0.f, 1 };
				id<MTLCommandBuffer> cb = [Q commandBuffer];
				MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
				rp.colorAttachments[0].texture = m; rp.colorAttachments[0].level = l; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
				rp.colorAttachments[0].loadAction = (r & 2) ? MTLLoadActionClear : MTLLoadActionLoad; rp.colorAttachments[0].clearColor = MTLClearColorMake(q[0], q[1], q[2], q[3]);
				id<MTLRenderCommandEncoder> a = [cb renderCommandEncoderWithDescriptor:rp];
				[a setRenderPipelineState:col]; [a setFragmentBytes:q length:16 atIndex:0]; if (!(r & 2) || (r & 4)) tri(a); [a endEncoding];
				a = enc(cb, o, MTLLoadActionClear, 0, 0); [a setRenderPipelineState:fm]; [a setFragmentTexture:m atIndex:0]; [a setFragmentBytes:&l length:4 atIndex:0]; tri(a); [a endEncoding];
				id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
				[b copyFromTexture:o sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SMALL, SMALL, 1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256 * SMALL];
				[b endEncoding]; [cb commit]; [cb waitUntilCompleted];
				const uint8_t *p = rb.contents; int w = 0, first = -1;
				for (int i = 0; i < SMALL * SMALL; i++, p += 4) for (int k = 0; k < 4; k++) if (abs((int)p[k] - (int)lroundf(q[k] * 255)) > 0) { w++; if (first < 0) first = i; break; }
				if (w) {
					const uint8_t *g = (const uint8_t *)rb.contents + first * 4;
					printf("  level %u round %d (%s): %d of %d pixels, first (%d,%d) got %d,%d,%d,%d want %ld,%ld,%ld,%ld, status %ld\n", l, r,
						!(r & 2) ? "load + draw" : (r & 4) ? "clear + draw" : "clear only", w, SMALL * SMALL, first % SMALL, first / SMALL,
						g[0], g[1], g[2], g[3], lroundf(q[0] * 255), lroundf(q[1] * 255), lroundf(q[2] * 255), lroundf(q[3] * 255), (long)cb.status);
				}
				bad += w != 0; total++;
			}
			verdict(img[n].name, bad, total);
		}
		/* Clear with a render area smaller than the attachment: Metal clears the whole attachment and draws only inside the area */
		td.pixelFormat = MTLPixelFormatRGBA8Unorm; td.width = 128; td.height = 64; id<MTLTexture> t = [D newTextureWithDescriptor:td];
		for (int c = 0; c < 4; c++) {
			id<MTLCommandBuffer> cb = [Q commandBuffer]; float red[4] = { 1, 0, 0, 1 }, green[4] = { 0, 1, 0, 1 };
			id<MTLRenderCommandEncoder> a = enc(cb, t, MTLLoadActionClear, 0, 0); [a setRenderPipelineState:col]; [a setFragmentBytes:red length:16 atIndex:0]; tri(a); [a endEncoding];
			a = enc(cb, t, c == 3 ? MTLLoadActionLoad : MTLLoadActionClear, 80, 40); [a setRenderPipelineState:col]; [a setFragmentBytes:green length:16 atIndex:0];
			if (c == 1) [a setScissorRect:(MTLScissorRect){ 10, 10, 20, 20 }];
			if (c == 2) [a setViewport:(MTLViewport){ 0, 0, 128, 64, 0, 1 }];
			tri(a); [a endEncoding];
			id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
			[b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(128, 64, 1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:512 destinationBytesPerImage:512 * 64];
			[b endEncoding]; [cb commit]; [cb waitUntilCompleted];
			int bad = 0; const uint8_t *p = rb.contents;
			for (int y = 0; y < 64; y++) for (int x = 0; x < 128; x++, p += 4) {
				const int in = c == 1 ? x >= 10 && x < 30 && y >= 10 && y < 30 : x < 80 && y < 40;
				const int g = p[0] == 0 && p[1] == 255, o = c == 3 ? p[0] == 255 && p[1] == 0 : p[0] >= 127 && p[0] <= 128 && p[1] >= 63 && p[1] <= 64;
				if (in ? !g : !o) bad++; }
			const char *cn[] = { "small area, Clear: whole attachment cleared, draw inside", "small area, Clear, scissor", "small area, Clear, viewport larger than the area", "small area, Load: the rest is kept" };
			verdict(cn[c], bad, 128 * 64);
		}
		printf("%s\n", fails ? "FAIL" : "PASS"); return fails ? 1 : 0;
	}
}
