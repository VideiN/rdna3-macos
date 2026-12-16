// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_astc_test (task 054): the iOS Simulator's ASTC decoder on the GPU, compared pixel by pixel with Mesa's CPU decoder.
// The kernel "astc" of MTLSimDriver's default.metallib copies a 16-byte block into a local union and reads it by byte; the
// translator refused that (translator patch 0002). For 4x4, 5x5, 6x6, 8x8, 10x6 and 12x12 blocks this makes random valid LDR
// blocks (1 to 4 partitions, dual plane, every colour mode without HDR, void extents), decodes them with both, and compares
// the top 8 bits of each channel, which is what Mesa's decoder returns.
//   rdna3_astc_test <default.metallib of the simulator's MTLSimDriver.framework> [blocks per size]      Exit 0 = PASS.
// The metallib is Apple's and is only read from the installed simulator runtime. Mesa's decoder (MIT, Copyright Philip
// Taylor and AMD) is compiled in from a Mesa tree; it is not copied here.
// Build: make astc_test MESA=<Mesa source tree> MESABUILD=<its configured build directory>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <vector>
#include "util/texcompress_astc.cpp"

// referenced by the parts of Mesa's file that are not used here (its GL entry point and its half-float output)
extern "C" const struct util_format_description *util_format_description(enum pipe_format) { abort(); }
extern "C" uint16_t _mesa_uint16_div_64k_to_half(uint16_t) { abort(); }

struct Params {   // DecodeParameters, from the kernel's own reflection data
	uint32_t width, height, srcRow, outRow; uint8_t srgb, pad[3];
	uint32_t offA, offB, offC, offD, originX, originY, hdr, blockW, blockH;
};
static_assert(sizeof(Params) == 56, "DecodeParameters is 56 bytes");

static uint64_t g_seed = 0x9E3779B97F4A7C15ull;
static uint32_t rnd() { g_seed ^= g_seed << 13; g_seed ^= g_seed >> 7; g_seed ^= g_seed << 17; return (uint32_t)(g_seed >> 32); }

// a random block that the reference decodes without error and that holds no HDR colour mode
static void randomBlock(const Decoder &dec, uint8_t out[16], uint16_t *want, int *parts, bool *dual)
{
	for (;;) {
		uint32_t w[4] = { rnd(), rnd(), rnd(), rnd() };
		if (rnd() % 64 == 0) { w[0] = 0xFFFFFDFCu; w[1] = 0xFFFFFFFFu; }   // void extent, LDR, no coordinates
		Block b; InputBitVector in;
		memcpy(in.data, w, 16);
		if (b.decode(dec, in) != decode_error::ok || b.bogus_colour_endpoints || b.bogus_weights) continue;
		if (!b.is_void_extent) {
			bool hdr = false;
			for (int p = 0; p < b.num_parts; p++) {
				const int c = b.cems[p];
				hdr |= c == 2 || c == 3 || c == 7 || c == 11 || c == 14 || c == 15;
			}
			if (hdr) continue;
		}
		*parts = b.is_void_extent ? 0 : b.num_parts; *dual = !b.is_void_extent && b.dual_plane;
		memcpy(out, w, 16);
		dec.decode(out, want);
		return;
	}
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc < 2) { fprintf(stderr, "usage: %s <default.metallib> [blocks per size]\n", argv[0]); return 64; }
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		NSError *e = nil;
		id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&e];
		id<MTLFunction> fn = [lib newFunctionWithName:@"astc"];
		if (!fn) { printf("FAIL: no function astc (%s)\n", e.localizedDescription.UTF8String ?: "refused by the translator"); return 1; }
		id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&e];
		if (!pso) { printf("FAIL: pipeline: %s\n", e.localizedDescription.UTF8String); return 1; }
		id<MTLCommandQueue> q = [dev newCommandQueue];
		const uint32_t columns = 64, rows = (uint32_t)MAX(1, ((argc > 2 ? atoi(argv[2]) : 8192) + 63) / 64);
		static const int sizes[][2] = { {4, 4}, {5, 5}, {6, 6}, {8, 8}, {10, 6}, {12, 12} };
		int failed = 0;
		for (const auto &s : sizes) @autoreleasepool {
			const int bw = s[0], bh = s[1], texels = bw * bh;
			const uint32_t n = columns * rows;
			const Decoder dec(bw, bh, 1, false, true);
			id<MTLBuffer> src = [dev newBufferWithLength:n * 16 options:MTLResourceStorageModeShared];
			std::vector<uint16_t> want(n * texels * 4);
			int histogram[5] = {}, duals = 0;
			for (uint32_t i = 0; i < n; i++) {
				int parts; bool dual;
				randomBlock(dec, (uint8_t *)src.contents + i * 16, &want[i * texels * 4], &parts, &dual);
				histogram[parts]++; duals += dual;
			}
			// table[(partitions - 2) * 1024 + seed][texel] = the texel's partition
			id<MTLBuffer> table = [dev newBufferWithLength:3 * 1024 * texels options:MTLResourceStorageModeShared];
			for (int p = 2; p <= 4; p++) for (int seed = 0; seed < 1024; seed++) for (int t = 0; t < texels; t++)
				((uint8_t *)table.contents)[((p - 2) * 1024 + seed) * texels + t] = (uint8_t)select_partition(seed, t % bw, t / bw, 0, p, texels < 31);
			id<MTLBuffer> zero = [dev newBufferWithLength:texels options:MTLResourceStorageModeShared];
			memset(zero.contents, 0, texels);
			const uint32_t w = columns * bw, h = rows * bh;
			MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:w height:h mipmapped:NO];
			td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
			id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
			id<MTLBuffer> out = [dev newBufferWithLength:(NSUInteger)w * h * 16 options:MTLResourceStorageModeShared];
			Params p = {};
			p.width = w; p.height = h; p.srcRow = columns * 16; p.outRow = w * 4; p.blockW = bw; p.blockH = bh;
			id<MTLCommandBuffer> cb = [q commandBuffer];
			id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
			[c setComputePipelineState:pso];
			[c setBuffer:src offset:0 atIndex:0]; [c setBuffer:table offset:0 atIndex:1]; [c setBytes:&p length:sizeof p atIndex:2];
			[c setBuffer:zero offset:0 atIndex:3]; [c setTexture:tex atIndex:0];
			[c dispatchThreads:MTLSizeMake(columns, rows, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
			[c endEncoding];
			id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
			[bl copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
			           toBuffer:out destinationOffset:0 destinationBytesPerRow:w * 16 destinationBytesPerImage:(NSUInteger)w * h * 16];
			[bl endEncoding];
			[cb commit]; [cb waitUntilCompleted];
			if (cb.status != MTLCommandBufferStatusCompleted) { printf("FAIL: command buffer: %s\n", cb.error.localizedDescription.UTF8String); return 1; }
			const float *got = (const float *)out.contents;
			uint32_t badBlocks = 0, badSamples = 0, shown = 0; int worst = 0;
			for (uint32_t i = 0; i < n; i++) {
				uint32_t bad = 0;
				for (int t = 0; t < texels; t++) for (int ch = 0; ch < 4; ch++) {
					const uint32_t x = (i % columns) * bw + t % bw, y = (i / columns) * bh + t / bw;
					const int g = (int)lrintf(got[((size_t)y * w + x) * 4 + ch] * 65535.0f) >> 8, r = want[(i * texels + t) * 4 + ch];
					if (g != r) { bad++; worst = MAX(worst, abs(g - r)); }
				}
				badSamples += bad; badBlocks += bad != 0;
				if (bad && shown++ < 2) {
					const uint32_t *b = (const uint32_t *)src.contents + i * 4;
					printf("  block %u %08x %08x %08x %08x: %u samples differ\n", i, b[0], b[1], b[2], b[3], bad);
				}
			}
			printf("%s astc %2dx%-2d: %u blocks (void %d, partitions 1/2/3/4: %d/%d/%d/%d, dual plane %d): %u blocks, %u of %u samples differ, max %d\n",
			       badBlocks ? "FAIL" : "ok  ", bw, bh, n, histogram[0], histogram[1], histogram[2], histogram[3], histogram[4], duals,
			       badBlocks, badSamples, n * texels * 4, worst);
			failed += badBlocks != 0;
		}
		printf("rdna3_astc_test on %s: %s\n", dev.name.UTF8String, failed ? "FAIL" : "PASS");
		return failed ? 1 : 0;
	}
}
