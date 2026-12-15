// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
// rdna3_iosurface_yuv_test: 420v, 420f, x420 and BGRA pixel buffers backed by IOSurfaces, through Metal and VideoToolbox.
//   rdna3_iosurface_yuv_test [vtclip]
// 1. Metal reads every sample of every plane of the surface: exact.  2. Metal writes every sample: exact.
// 3. VTPixelTransferSession, surface to surface, which VideoToolbox runs as a Metal compute shader (it left the output
//    black before userland/translator/patches/0001). Same format: 8-bit exact. x420: VideoToolbox's shader computes in
//    half (16-bit) floats, so each sample must be exactly what rounding to half gives, and the 10-bit code exact.
//    Other formats: near the same transfer between plain-memory buffers, which the CPU does. At most 4/255 apart: the two
//    place and round chroma differently, and one chroma step is 2 steps of blue.
// 4. With vtclip (tools/vkvideo): clips encoded from surface-backed pictures must match those from plain memory.
// Exit status 0 = everything passed.
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>

static int gPass, gFail;
static void result(BOOL ok, NSString *what) { ok ? gPass++ : gFail++; printf("%s  %s\n", ok ? "ok  " : "FAIL", what.UTF8String); }

typedef struct { uint8_t *b; size_t bpr, w, h; int comp, bytes; } Plane;   // w in texels
static int planes(CVPixelBufferRef p) { return CVPixelBufferGetPlaneCount(p) ? 2 : 1; }
static Plane plane(CVPixelBufferRef p, int k)
{
    if (planes(p) == 1) return (Plane){CVPixelBufferGetBaseAddress(p), CVPixelBufferGetBytesPerRow(p), CVPixelBufferGetWidth(p), CVPixelBufferGetHeight(p), 4, 1};
    return (Plane){CVPixelBufferGetBaseAddressOfPlane(p, k), CVPixelBufferGetBytesPerRowOfPlane(p, k), CVPixelBufferGetWidthOfPlane(p, k),
                   CVPixelBufferGetHeightOfPlane(p, k), k + 1, CVPixelBufferGetPixelFormatType(p) == 'x420' ? 2 : 1};
}
static unsigned get(Plane p, size_t x, size_t y, int c) { const uint8_t *r = p.b + y * p.bpr; return p.bytes == 2 ? ((const uint16_t *)r)[x * p.comp + c] : r[x * p.comp + c]; }
static unsigned pattern(OSType f, int k, size_t x, size_t y, int c)
{
    const unsigned v = (unsigned)(x + y * 7 + (unsigned)k * 85 + (unsigned)c * 41);
    if (f == 'x420') return (v & 1023) << 6;
    if (f == 'BGRA' && c == 3) return 255;
    return f == '420v' ? 16 + v % 220 : v & 255;
}
static CVPixelBufferRef make(OSType f, size_t w, size_t h, BOOL surface, int fill)   // fill: 0 a wrong value everywhere, 1 pattern, 2 smooth
{
    CVPixelBufferRef p = NULL;
    CVPixelBufferCreate(NULL, w, h, f, (__bridge CFDictionaryRef)(surface ? @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}} : @{}), &p);
    CVPixelBufferLockBaseAddress(p, 0);
    for (int k = 0; k < planes(p); k++) {
        const Plane q = plane(p, k);
        for (size_t y = 0; y < q.h; y++)
            for (size_t x = 0; x < q.w; x++)
                for (int c = 0; c < q.comp; c++) {
                    unsigned v = fill == 1 ? pattern(f, k, x, y, c) : fill == 2 ? (c == 3 ? 255 : (unsigned)(48 + (x * 100 / q.w) + (y * 60 / q.h) + (unsigned)c * 10)) << (f == 'x420' ? 8 : 0) : 0;
                    if (q.bytes == 2) ((uint16_t *)(q.b + y * q.bpr))[x * q.comp + c] = (uint16_t)v;
                    else q.b[y * q.bpr + x * q.comp + c] = (uint8_t)v;
                }
    }
    CVPixelBufferUnlockBaseAddress(p, 0);
    return p;
}
static NSString *fcc(OSType f) { return [NSString stringWithFormat:@"%c%c%c%c", (char)(f >> 24), (char)(f >> 16), (char)(f >> 8), (char)f]; }

static const char *kSrc = "#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void rd(texture2d<float, access::read> t [[texture(0)]], device ushort4 *o [[buffer(0)]], constant float &m [[buffer(1)]], uint2 p [[thread_position_in_grid]])"
    "{ o[p.y * t.get_width() + p.x] = ushort4(rint(t.read(p) * m)); }\n"
    "kernel void wr(texture2d<float, access::write> t [[texture(0)]], device const ushort4 *i [[buffer(0)]], constant float &m [[buffer(1)]], uint2 p [[thread_position_in_grid]])"
    "{ t.write(float4(i[p.y * t.get_width() + p.x]) / m, p); }\n";

static void metal_case(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLComputePipelineState> rd, id<MTLComputePipelineState> wr, OSType f, size_t w, size_t h)
{
    for (int write = 0; write < 2; write++) {
        CVPixelBufferRef p = make(f, w, h, YES, write ? 0 : 1);
        size_t wrong = 0, total = 0;
        for (int k = 0; k < planes(p); k++) {
            CVPixelBufferLockBaseAddress(p, kCVPixelBufferLock_ReadOnly);
            Plane s = plane(p, k);
            CVPixelBufferUnlockBaseAddress(p, kCVPixelBufferLock_ReadOnly);
            const MTLPixelFormat pf = s.comp == 4 ? MTLPixelFormatBGRA8Unorm : s.bytes == 2 ? (k ? MTLPixelFormatRG16Unorm : MTLPixelFormatR16Unorm) : (k ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm);
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:s.w height:s.h mipmapped:NO];
            d.usage = write ? MTLTextureUsageShaderWrite : MTLTextureUsageShaderRead;
            id<MTLTexture> t = [dev newTextureWithDescriptor:d iosurface:CVPixelBufferGetIOSurface(p) plane:k];
            id<MTLBuffer> b = [dev newBufferWithLength:s.w * s.h * 8 options:MTLResourceStorageModeShared];
            uint16_t *v = b.contents;
            const int order[4] = {s.comp == 4 ? 2 : 0, 1, s.comp == 4 ? 0 : 2, 3};   // BGRA in memory, RGBA in the shader
            if (write)
                for (size_t y = 0; y < s.h; y++) for (size_t x = 0; x < s.w; x++) for (int c = 0; c < s.comp; c++) v[(y * s.w + x) * 4 + order[c]] = (uint16_t)pattern(f, k, x, y, c);
            const float m = s.bytes == 2 ? 65535 : 255;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:write ? wr : rd];
            [e setTexture:t atIndex:0]; [e setBuffer:b offset:0 atIndex:0]; [e setBytes:&m length:4 atIndex:1];
            [e dispatchThreads:MTLSizeMake(s.w, s.h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            CVPixelBufferLockBaseAddress(p, kCVPixelBufferLock_ReadOnly);
            s = plane(p, k);
            for (size_t y = 0; y < s.h; y++) for (size_t x = 0; x < s.w; x++) for (int c = 0; c < s.comp; c++, total++)
                wrong += (write ? get(s, x, y, c) : v[(y * s.w + x) * 4 + order[c]]) != pattern(f, k, x, y, c);
            CVPixelBufferUnlockBaseAddress(p, kCVPixelBufferLock_ReadOnly);
            if (cb.error || !t) wrong = total;
        }
        result(total && !wrong, [NSString stringWithFormat:@"Metal %@ %@ %zux%zu: %zu of %zu samples wrong", write ? @"write" : @"read ", fcc(f), w, h, wrong, total]);
        CVPixelBufferRelease(p);
    }
}

static OSStatus transfer(CVPixelBufferRef a, CVPixelBufferRef b)
{
    VTPixelTransferSessionRef t = NULL;
    VTPixelTransferSessionCreate(NULL, &t);
    const OSStatus r = VTPixelTransferSessionTransferImage(t, a, b);
    VTPixelTransferSessionInvalidate(t); CFRelease(t);
    return r;
}

static void transfer_case(OSType from, OSType to, size_t w, size_t h)
{
    const BOOL same = from == to;
    CVPixelBufferRef a = make(from, w, h, YES, same ? 1 : 2), b = make(to, w, h, YES, 0), m = make(from, w, h, NO, same ? 1 : 2), n = make(to, w, h, NO, 0);
    const OSStatus st = transfer(a, b), sr = transfer(m, n);
    CVPixelBufferLockBaseAddress(b, 1); CVPixelBufferLockBaseAddress(n, 1);
    size_t total = 0, differ = 0, zero = 0, codes = 0, model = 0;
    int max = 0;
    for (int k = 0; k < planes(b); k++) {
        const Plane x = plane(b, k), r = plane(n, k);
        for (size_t j = 0; j < x.h; j++) for (size_t i = 0; i < x.w; i++) for (int c = 0; c < x.comp; c++, total++) {
            const int v = (int)get(x, i, j, c), e = same ? (int)pattern(to, k, i, j, c) : (int)get(r, i, j, c);
            const int shift = !same && to == 'x420' ? 8 : 0;   // between formats, in 8-bit steps
            const int d = abs(v - e) >> shift;
            differ += d != 0; zero += !v && e;
            if (d > max) max = d;
            if (same && to == 'x420') { codes += (v + 32) >> 6 != e >> 6; model += v != (int)((double)(_Float16)(e / 65535.) * 65535. + .5); }
        }
    }
    CVPixelBufferUnlockBaseAddress(b, 1); CVPixelBufferUnlockBaseAddress(n, 1);
    NSString *what = [NSString stringWithFormat:@"VTPixelTransferSession %@ -> %@ %zux%zu: ", fcc(from), fcc(to), w, h];
    if (st || sr) result(NO, [what stringByAppendingFormat:@"status %d / %d", (int)st, (int)sr]);
    else if (same && to == 'x420') result(!zero && !codes && !model, [what stringByAppendingFormat:@"%zu of %zu 10-bit codes wrong, %zu off the half-float model, max %d/65535", codes, total, model, max]);
    else if (same) result(!differ, [what stringByAppendingFormat:@"%zu of %zu samples wrong", differ, total]);
    else result(zero < total / 1000 && max <= 4, [what stringByAppendingFormat:@"max %d/255 from the CPU's result, %zu samples black", max, zero]);
    CVPixelBufferRelease(a); CVPixelBufferRelease(b); CVPixelBufferRelease(m); CVPixelBufferRelease(n);
}

static NSData *clip(const char *vtclip, NSString *codec, BOOL surface, NSString *dir)
{
    NSString *base = [dir stringByAppendingFormat:@"/%@-%d", codec, surface];
    NSTask *t = [NSTask new];
    t.executableURL = [NSURL fileURLWithPath:@(vtclip)];
    t.arguments = @[ codec, @"1920", @"1080", @"10", [base stringByAppendingString:@".bit"], [base stringByAppendingString:@".yuv"] ];
    NSMutableDictionary *env = [NSProcessInfo.processInfo.environment mutableCopy];
    if (surface) env[@"VTCLIP_IOSURFACE"] = @"1"; else [env removeObjectForKey:@"VTCLIP_IOSURFACE"];
    t.environment = env;
    t.standardOutput = NSFileHandle.fileHandleWithNullDevice;
    if (![t launchAndReturnError:nil]) return nil;
    [t waitUntilExit];
    return t.terminationStatus ? nil : [NSData dataWithContentsOfFile:[base stringByAppendingString:@".yuv"]];
}

static void clip_case(const char *vtclip, NSString *codec, NSString *dir)
{
    NSData *a = clip(vtclip, codec, NO, dir), *b = clip(vtclip, codec, YES, dir);
    const BOOL ten = [codec isEqual:@"hevc10"];
    const size_t y = 1920 * 1080 * (ten ? 2 : 1), frame = y * 3 / 2, n = a.length / frame;
    if (!n || a.length != b.length) { result(NO, [NSString stringWithFormat:@"vtclip %@: no clip", codec]); return; }
    const uint8_t *p = a.bytes, *q = b.bytes;
    size_t black = 0, differ = 0;
    double sq = 0;
    for (size_t f = 0; f < n; f++) {
        size_t nz = 0;
        for (size_t i = 0; i < y; i++) nz += q[f * frame + i] != 0;
        black += nz < y / 4;
        for (size_t i = 0; i < frame; i += ten ? 2 : 1) {
            const double d = ten ? *(const uint16_t *)(p + f * frame + i) - *(const uint16_t *)(q + f * frame + i) : p[f * frame + i] - q[f * frame + i];
            differ += d != 0; sq += d * d;
        }
    }
    const double psnr = differ ? 10 * log10((ten ? 1023. * 1023 : 255. * 255) / (sq / (a.length / (ten ? 2 : 1)))) : INFINITY;
    result(!black && (ten ? psnr > 50 : !differ), [NSString stringWithFormat:@"vtclip %@ from IOSurfaces: %zu of %zu pictures black, %zu samples differ from plain memory, PSNR %.1f dB", codec, black, n, differ, psnr]);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *e = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(kSrc) options:nil error:&e];
        id<MTLComputePipelineState> rd = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"rd"] error:&e], wr = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"wr"] error:&e];
        if (!rd || !wr) { printf("no Metal: %s\n", e.description.UTF8String ?: "no device"); return 1; }
        printf("device %s\n", dev.name.UTF8String);
        id<MTLCommandQueue> q = [dev newCommandQueue];
        const OSType fmt[] = {'420v', '420f', 'x420', 'BGRA'};
        const size_t size[][2] = {{1920, 1080}, {3840, 2160}, {1366, 768}};
        for (int s = 0; s < 3; s++) for (int i = 0; i < 4; i++) {
            metal_case(dev, q, rd, wr, fmt[i], size[s][0], size[s][1]);
            for (int j = 0; j < 4; j++) if (i == j || !s) transfer_case(fmt[i], fmt[j], size[s][0], size[s][1]);
        }
        if (argc > 1) {
            NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:@"rdna3_iosurface_yuv_test"];
            [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
            for (NSString *c in @[ @"h264", @"hevc", @"hevc10" ]) clip_case(argv[1], c, dir);
        }
        printf("%d passed, %d failed\n%s\n", gPass, gFail, gFail ? "FAIL" : "PASS");
        return gFail ? 1 : 0;
    }
}
