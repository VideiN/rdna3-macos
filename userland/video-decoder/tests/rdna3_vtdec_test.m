// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors
// Copyright (c) 2026 rdna3-macos contributors
// rdna3_vtdec_test: the VCN decoder against Apple's software decoder, through VTDecompressionSession, on any movie.
// Adapted from Vermilion src/video-decoder/vtdec_test.m; the comparison, the modes and the counters are ours.
//
//   rdna3_vtdec_test <movie> [-n samples] [-d libphxdec_hevc.dylib] [-m compare|order|perf|play|loop] [-r rounds] [-ref x.yuv] [-metal]
//
// compare (default): every sample goes to both decoders; pictures are matched by time and compared in full.
// -ref:  compare with NV12 / P010 pictures from a file instead, in order of time (there is no software AV1 decoder to
//        ask in most processes).
// order: decode with temporal processing; every picture must come out once, in presentation order.
// perf:  samples are read first, then decoded for speed, reading no picture back; -r decodes them that many times.
// play:  samples are sent 60 times a second; prints how long pictures took, and fails if one took more than
//        50 ms after the first half second.
// loop:  decode the movie over and over until killed; prints "decoding" when the first picture is out.
// -d registers the library in this process (default: PHXDEC_LIB, else whatever is already registered or installed).
// -metal opens the Metal device and draws nothing: its plug-in registers the decoder as it does in an app.
// Exit status 0 = the hardware decoder was used, VCN submissions went up, and the mode's check passed.
#import <AVFoundation/AVFoundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>

static NSString *const kHW = @"EnableHardwareAcceleratedVideoDecoder";
typedef struct { uint64_t n, dropped, err, disorder; double last; BOOL keep; } Out;
static NSMutableDictionary *gPics[2];
static Out gOut[2];
static dispatch_semaphore_t gLock;
static uint64_t gSent[1 << 16];   // play: when each sample was sent, by its number
static double gLate, gFirst, gSum;

static void on_picture(void *ref, void *src, OSStatus st, VTDecodeInfoFlags flags, CVImageBufferRef img, CMTime pts, CMTime dur)
{
    (void)dur;
    const long i = (long)ref;
    Out *o = &gOut[i];
    dispatch_semaphore_wait(gLock, DISPATCH_TIME_FOREVER);
    if (st) o->err++;
    else if (!img) { if (flags & kVTDecodeInfo_FrameDropped) o->dropped++; else o->err++; }
    else {
        const double t = CMTimeGetSeconds(pts);
        if (o->n && t <= o->last) o->disorder++;
        o->last = t;
        if (o->n++ == 0 && getenv("VTDEC_ATTACH")) {
            NSDictionary *a = CFBridgingRelease(CVBufferCopyAttachments(img, kCVAttachmentMode_ShouldPropagate));
            printf("attachments %s: %s\n", i ? "VCN" : "software", a.description.UTF8String);
        }
        if (src) {
            const double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - gSent[(uintptr_t)src & 0xffff]) / 1e6;
            gSum += ms;
            double *m = (uintptr_t)src <= 30 ? &gFirst : &gLate;   // the first samples wait for the decoder to be set up
            if (ms > *m) *m = ms;
        }
        if (o->keep) gPics[i][@(pts.value)] = (__bridge id)img;
    }
    dispatch_semaphore_signal(gLock);
}

static VTDecompressionSessionRef session(CMFormatDescriptionRef fd, long i, BOOL *hw)
{
    CFNumberRef bpc = CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_BitsPerComponent);
    int depth = 8;
    if (bpc) CFNumberGetValue(bpc, kCFNumberIntType, &depth);
    NSDictionary *atoms = (__bridge NSDictionary *)CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    NSData *hv = atoms[@"hvcC"], *av = atoms[@"av1C"];
    if ([hv isKindOfClass:NSData.class] && hv.length > 18) depth = 8 + (((const uint8_t *)hv.bytes)[17] & 7);
    if ([av isKindOfClass:NSData.class] && av.length > 2) depth = ((const uint8_t *)av.bytes)[2] & 0x40 ? 10 : 8;
    CFBooleanRef full = CMFormatDescriptionGetExtension(fd, kCMFormatDescriptionExtension_FullRangeVideo);
    const BOOL fr = full && CFBooleanGetValue(full);
    const OSType fmt = depth == 10 ? (fr ? 'xf20' : 'x420') : (fr ? '420f' : '420v');
    NSDictionary *dst = @{(id)kCVPixelBufferPixelFormatTypeKey : @(fmt), (id)kCVPixelBufferIOSurfacePropertiesKey : @{}};
    const VTDecompressionOutputCallbackRecord cb = {on_picture, (void *)i};
    VTDecompressionSessionRef s = NULL;
    const OSStatus st = VTDecompressionSessionCreate(NULL, fd, (__bridge CFDictionaryRef) @{kHW : @(i == 1)}, (__bridge CFDictionaryRef)dst, &cb, &s);
    if (st) { printf("VTDecompressionSessionCreate (%s): %d\n", i ? "hardware" : "software", (int)st); return NULL; }
    CFBooleanRef b = NULL;
    VTSessionCopyProperty(s, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &b);
    *hw = b && CFBooleanGetValue(b);
    if (b) CFRelease(b);
    return s;
}

static long long counter(NSString *name)
{
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("RDNA3Graphics"));
    if (!s) s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
    NSDictionary *d = s ? CFBridgingRelease(IORegistryEntryCreateCFProperty(s, CFSTR("RDNA3Vcn4"), NULL, 0)) : nil;
    if (s) IOObjectRelease(s);
    return [d isKindOfClass:NSDictionary.class] && d[name] ? [d[name] longLongValue] : -1;
}

typedef struct { uint64_t samples, wrong; int max; double sq; } Diff;
static BOOL compare(CVPixelBufferRef a, CVPixelBufferRef b, Diff *d)
{
    const OSType f = CVPixelBufferGetPixelFormatType(a);
    if (f != CVPixelBufferGetPixelFormatType(b) || CVPixelBufferGetWidth(a) != CVPixelBufferGetWidth(b) ||
        CVPixelBufferGetHeight(a) != CVPixelBufferGetHeight(b)) return NO;
    const BOOL ten = f == 'x420' || f == 'xf20';
    CVPixelBufferLockBaseAddress(a, 1); CVPixelBufferLockBaseAddress(b, 1);
    for (size_t p = 0; p < 2; p++) {
        const uint8_t *x = CVPixelBufferGetBaseAddressOfPlane(a, p), *y = CVPixelBufferGetBaseAddressOfPlane(b, p);
        const size_t sx = CVPixelBufferGetBytesPerRowOfPlane(a, p), sy = CVPixelBufferGetBytesPerRowOfPlane(b, p);
        const size_t w = CVPixelBufferGetWidthOfPlane(a, p) * (p + 1), h = CVPixelBufferGetHeightOfPlane(a, p);
        for (size_t r = 0; r < h; r++, x += sx, y += sy) {
            d->samples += w;
            if (!memcmp(x, y, w * (ten ? 2 : 1))) continue;
            for (size_t c = 0; c < w; c++) {
                const int e = ten ? (((const uint16_t *)x)[c] >> 6) - (((const uint16_t *)y)[c] >> 6) : x[c] - y[c];
                if (!e) continue;
                d->wrong++; d->sq += (double)e * e;
                if (abs(e) > d->max) d->max = abs(e);
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(a, 1); CVPixelBufferUnlockBaseAddress(b, 1);
    return YES;
}

// One picture of an NV12 / P010 file as a pixel buffer like `like`.
static CVPixelBufferRef from_file(FILE *f, long n, CVPixelBufferRef like)
{
    const OSType fmt = CVPixelBufferGetPixelFormatType(like);
    const size_t w = CVPixelBufferGetWidth(like), h = CVPixelBufferGetHeight(like), row = w * (fmt == 'x420' || fmt == 'xf20' ? 2 : 1);
    CVPixelBufferRef b = NULL;
    CVPixelBufferCreate(NULL, w, h, fmt, NULL, &b);
    CVPixelBufferLockBaseAddress(b, 0);
    BOOL ok = !fseeko(f, (off_t)(row * h * 3 / 2) * n, SEEK_SET);
    for (int p = 0; p < 2; p++)
        for (size_t y = 0; y < h >> p; y++)
            ok = ok && fread((uint8_t *)CVPixelBufferGetBaseAddressOfPlane(b, p) + y * CVPixelBufferGetBytesPerRowOfPlane(b, p), 1, row, f) == row;
    CVPixelBufferUnlockBaseAddress(b, 0);
    if (ok) return b;
    CFRelease(b);
    return NULL;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        const char *movie = NULL, *lib = getenv("PHXDEC_LIB");
        NSString *mode = @"compare";
        long want = LONG_MAX, times = 1;
        BOOL metal = NO;
        const char *refFile = NULL;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "-n") && i + 1 < argc) want = atol(argv[++i]);
            else if (!strcmp(argv[i], "-d") && i + 1 < argc) lib = argv[++i];
            else if (!strcmp(argv[i], "-m") && i + 1 < argc) mode = @(argv[++i]);
            else if (!strcmp(argv[i], "-r") && i + 1 < argc) times = atol(argv[++i]);
            else if (!strcmp(argv[i], "-ref") && i + 1 < argc) refFile = argv[++i];
            else if (!strcmp(argv[i], "-metal")) metal = YES;
            else if (argv[i][0] != '-' && !movie) movie = argv[i];
            else movie = NULL, i = argc;
        }
        if (!movie || ![@[ @"compare", @"order", @"perf", @"play", @"loop" ] containsObject:mode]) {
            fprintf(stderr, "usage: rdna3_vtdec_test <movie> [-n samples] [-d dylib] [-m compare|order|perf|play|loop] [-r rounds] [-ref x.yuv] [-metal]\n");
            return 2;
        }
        const BOOL cmp = [mode isEqual:@"compare"], order = [mode isEqual:@"order"], perf = [mode isEqual:@"perf"], loop = [mode isEqual:@"loop"], play = [mode isEqual:@"play"];
        id<MTLDevice> dev = metal ? MTLCreateSystemDefaultDevice() : nil;
        if (metal) printf("Metal device %s\n", dev.name.UTF8String ?: "none");
        if (lib) {
            void *h = dlopen(lib, RTLD_NOW);
            OSStatus (*reg)(void) = h ? (OSStatus(*)(void))dlsym(h, "phxdec_register") : NULL;
            const OSStatus r = reg ? reg() : -1;
            if (r) { printf("register %s: %d %s\n", lib, (int)r, h ? "" : dlerror()); return 1; }
        }
        VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_AV1);   // Apple's software AV1 decoder, the reference
        gLock = dispatch_semaphore_create(1);
        gPics[0] = [NSMutableDictionary dictionary]; gPics[1] = [NSMutableDictionary dictionary];
        gOut[0].keep = gOut[1].keep = cmp;
        AVURLAsset *a = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(movie)] options:nil];
        __block NSArray<AVAssetTrack *> *tracks = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [a loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray *t, NSError *e) { (void)e; tracks = t; dispatch_semaphore_signal(sem); }];
        dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
        if (!tracks.count) { printf("no video track in %s\n", movie); return 1; }
        AVAssetReader *r = [AVAssetReader assetReaderWithAsset:a error:nil];
        AVAssetReaderTrackOutput *to = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:tracks[0] outputSettings:nil];
        [r addOutput:to];
        if (![r startReading]) { printf("startReading: %s\n", r.error.description.UTF8String); return 1; }
        NSMutableArray *samples = [NSMutableArray array];
        CMSampleBufferRef sb;
        while ((long)samples.count < want && (sb = [to copyNextSampleBuffer])) {
            if (CMSampleBufferGetFormatDescription(sb) && CMSampleBufferGetDataBuffer(sb) && CMSampleBufferGetNumSamples(sb) == 1)
                [samples addObject:(__bridge id)sb];
            CFRelease(sb);
        }
        if (!samples.count) { printf("no samples\n"); return 1; }
        CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)samples[0]);
        const CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fd);
        const FourCharCode cc = CFSwapInt32HostToBig(CMFormatDescriptionGetMediaSubType(fd));
        const long long v0 = counter(@"vcn_submits");
        BOOL hw = NO, sw = NO;
        uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        VTDecompressionSessionRef s = session(fd, 1, &hw), ref = cmp && !refFile ? session(fd, 0, &sw) : NULL;
        FILE *yuv = refFile ? fopen(refFile, "rb") : NULL;
        if (!s || (cmp && !ref && !yuv)) return 1;
        const double create = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
        printf("%.4s %dx%d, %lu samples, %s: hardware decoder %s, session %.0f ms\n", (const char *)&cc, dim.width, dim.height,
               (unsigned long)samples.count, mode.UTF8String, hw ? "yes" : "NO", create);
        if (cmp && sw) { printf("the reference decoder is not software\n"); return 1; }
        Diff d = {0};
        uint64_t pics = 0, unmatched = 0, rounds = 0, failed = 0, sent = 0;
        t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        do {
            for (id obj in samples) @autoreleasepool {
                CMSampleBufferRef b = (__bridge CMSampleBufferRef)obj;
                sent++;
                if (play) {
                    const uint64_t due = t0 + sent * 16666667, now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                    if (now < due) usleep((useconds_t)((due - now) / 1000));
                    gSent[sent & 0xffff] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                }
                failed += VTDecompressionSessionDecodeFrame(s, b, (order ? kVTDecodeFrame_EnableTemporalProcessing : 0) | (cmp ? 0 : kVTDecodeFrame_EnableAsynchronousDecompression), (void *)(uintptr_t)(play ? sent : 0), NULL) != 0;
                if (loop && !rounds && obj == samples[0]) printf("decoding\n");
                if (!cmp) continue;
                if (ref) VTDecompressionSessionDecodeFrame(ref, b, 0, NULL, NULL);
                VTDecompressionSessionWaitForAsynchronousFrames(s);
                if (ref) VTDecompressionSessionWaitForAsynchronousFrames(ref);
                dispatch_semaphore_wait(gLock, DISPATCH_TIME_FOREVER);
                for (NSNumber *k in yuv ? gPics[1].allKeys : @[]) {
                    CVPixelBufferRef x = from_file(yuv, (long)pics, (__bridge CVPixelBufferRef)gPics[1][k]);
                    if (x) gPics[0][k] = CFBridgingRelease(x);
                }
                for (NSNumber *k in gPics[0].allKeys) {
                    id x = gPics[0][k], y = gPics[1][k];
                    if (!y) continue;
                    if (!compare((__bridge CVPixelBufferRef)x, (__bridge CVPixelBufferRef)y, &d)) { printf("formats differ\n"); return 1; }
                    pics++;
                    [gPics[0] removeObjectForKey:k]; [gPics[1] removeObjectForKey:k];
                }
                dispatch_semaphore_signal(gLock);
            }
            rounds++;
        } while (loop || ((perf || play) && (long)rounds < times));
        VTDecompressionSessionFinishDelayedFrames(s);
        VTDecompressionSessionWaitForAsynchronousFrames(s);
        const double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
        unmatched = gPics[0].count + gPics[1].count;
        VTDecompressionSessionInvalidate(s); CFRelease(s);
        if (ref) { VTDecompressionSessionInvalidate(ref); CFRelease(ref); }
        long long dv = 0;   // the kext publishes its counters when a connection closes
        for (int i = 0; i < (metal ? 1 : 40) && (dv = counter(@"vcn_submits") - v0) < (long long)gOut[1].n; i++) usleep(50000);
        const Out o = gOut[1];
        BOOL ok = hw && (metal || dv >= (long long)o.n) && o.n && !o.err && !failed;
        printf("pictures %llu, dropped %llu, errors %llu, ", o.n, o.dropped, o.err + failed);
        if (metal) printf("vcn_submits: see the registry after this process ends\n");   // Metal keeps the connection open
        else printf("vcn_submits +%lld\n", dv);
        if (cmp) {

            const double mse = d.samples ? d.sq / d.samples : 0;
            printf("compared %llu pictures, %llu unmatched: wrong samples %llu of %llu, max diff %d, %s", pics, unmatched, d.wrong, d.samples, d.max,
                   d.wrong ? "" : "PSNR infinite\n");
            if (d.wrong) printf("PSNR (8-bit peak) %.2f dB\n", 10 * log10(255.0 * 255.0 / mse));
            ok = ok && pics && !unmatched && !d.wrong;
        }
        if (order) { printf("out of order %llu\n", o.disorder); ok = ok && !o.disorder && o.n + o.dropped == samples.count; }
        if (play) { printf("latency: mean %.1f ms, max %.1f ms; first 30 pictures at most %.1f ms\n", gSum / o.n, gLate, gFirst); ok = ok && gLate <= 50; }
        if (perf) printf("%.0f fps, %.2f ms per picture\n", o.n * 1e3 / ms, ms / o.n);
        printf("%s\n", ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
}
