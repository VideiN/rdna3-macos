// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
// mkmovie: a movie file for rdna3_vtdec_test from the clips of tools/vkvideo.
//   mkmovie h264|hevc|hevc10 <width> <height> <in.yuv> <out.mp4>   encodes NV12 (10-bit: P010) pictures with Apple's
//                                                                  software encoder, B pictures allowed
//   mkmovie av1|av1-10 <width> <height> <in.ivf> <out.mp4>         puts an AV1 elementary stream in an MP4 unchanged
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>

static int fail(NSString *m) { fprintf(stderr, "mkmovie: %s\n", m.UTF8String); return 1; }
static void wait_ready(AVAssetWriterInput *in) { while (!in.readyForMoreMediaData) usleep(1000); }

static int finish(AVAssetWriter *w, AVAssetWriterInput *in, long n)
{
    [in markAsFinished];
    dispatch_semaphore_t s = dispatch_semaphore_create(0);
    [w finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(s); }];
    dispatch_semaphore_wait(s, DISPATCH_TIME_FOREVER);
    if (w.status != AVAssetWriterStatusCompleted) return fail(w.error.description ?: @"write failed");
    printf("%s: %ld pictures\n", w.outputURL.lastPathComponent.UTF8String, n);
    return 0;
}

static unsigned rbits(const uint8_t *p, size_t *pos, int n)
{
    unsigned v = 0;
    for (; n; n--, ++*pos) v = v << 1 | (p[*pos >> 3] >> (7 - (*pos & 7)) & 1);
    return v;
}

static int av1(int w, int h, NSData *d, AVAssetWriter *wr, BOOL ten)
{
    const uint8_t *p = d.bytes, *end = p + d.length;
    if (d.length < 44 || memcmp(p, "DKIF", 4)) return fail(@"not an IVF file");
    CMVideoFormatDescriptionRef fd = NULL;
    AVAssetWriterInput *in = nil;
    long n = 0;
    for (p += 32; p + 12 <= end; n++) {
        const size_t sz = OSReadLittleInt32(p, 0);
        const uint8_t *tu = p + 12;
        p = tu + sz;
        if (p > end) break;
        size_t len = sz;
        if (len > 2 && tu[0] == 0x12 && !tu[1]) { tu += 2; len -= 2; }   // MP4 samples carry no temporal delimiter
        if (!fd) {
            if ((tu[0] >> 3 & 15) != 1 || !(tu[0] & 2)) return fail(@"no sequence header first");
            size_t l = tu[1] & 127, hl = 2, pos = 0;
            if (tu[1] & 128) { l |= (size_t)(tu[2] & 127) << 7; hl = 3; }
            const uint8_t *s = tu + hl;
            const unsigned profile = rbits(s, &pos, 3);
            rbits(s, &pos, 1);
            if (rbits(s, &pos, 1) || rbits(s, &pos, 1)) return fail(@"unexpected sequence header");
            rbits(s, &pos, 1 + 5 + 12);
            const unsigned level = rbits(s, &pos, 5), tier = level > 7 ? rbits(s, &pos, 1) : 0;
            NSMutableData *c = [NSMutableData dataWithBytes:(uint8_t[]){0x81, (uint8_t)(profile << 5 | level), (uint8_t)(tier << 7 | (ten ? 0x40 : 0) | 0x0c), 0} length:4];
            [c appendBytes:tu length:hl + l];
            NSDictionary *ext = @{(id)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms : @{@"av1C" : c},
                                  (id)kCMFormatDescriptionExtension_BitsPerComponent : @(ten ? 10 : 8)};
            CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_AV1, w, h, (__bridge CFDictionaryRef)ext, &fd);
            in = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:nil sourceFormatHint:fd];
            [wr addInput:in];
            if (![wr startWriting]) return fail(wr.error.description);
            [wr startSessionAtSourceTime:kCMTimeZero];
        }
        CMBlockBufferRef bb = NULL;
        CMSampleBufferRef sb = NULL;
        CMBlockBufferCreateWithMemoryBlock(NULL, NULL, len, NULL, NULL, 0, len, kCMBlockBufferAssureMemoryNowFlag, &bb);
        CMBlockBufferReplaceDataBytes(tu, bb, 0, len);
        const CMSampleTimingInfo t = {CMTimeMake(1, 60), CMTimeMake(n, 60), kCMTimeInvalid};
        CMSampleBufferCreateReady(NULL, bb, fd, 1, 1, &t, 1, &len, &sb);
        if (n) CFDictionarySetValue((CFMutableDictionaryRef)CFArrayGetValueAtIndex(CMSampleBufferGetSampleAttachmentsArray(sb, true), 0), kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
        wait_ready(in);
        if (![in appendSampleBuffer:sb]) return fail(wr.error.description);
        CFRelease(sb); CFRelease(bb);
    }
    return finish(wr, in, n);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 6) return fail(@"usage: mkmovie h264|hevc|hevc10|av1|av1-10 <width> <height> <in> <out.mp4>");
        NSString *k = @(argv[1]);
        const int w = atoi(argv[2]), h = atoi(argv[3]);
        NSData *d = [NSData dataWithContentsOfFile:@(argv[4]) options:NSDataReadingMappedAlways error:nil];
        NSError *e = nil;
        const AVFileType type = [@(argv[5]) hasSuffix:@".mov"] ? AVFileTypeQuickTimeMovie : AVFileTypeMPEG4;
        AVAssetWriter *wr = [AVAssetWriter assetWriterWithURL:[NSURL fileURLWithPath:@(argv[5])] fileType:type error:&e];
        if (!d || !wr) return fail(e.description ?: @"cannot read the input");
        if ([k hasPrefix:@"av1"]) return av1(w, h, d, wr, [k isEqual:@"av1-10"]);
        const BOOL ten = [k isEqual:@"hevc10"];
        NSMutableDictionary *comp = [@{AVVideoAverageBitRateKey : @(w * h * 6), AVVideoAllowFrameReorderingKey : @YES, AVVideoMaxKeyFrameIntervalKey : @30} mutableCopy];
        if ([k isEqual:@"h264"]) comp[AVVideoProfileLevelKey] = AVVideoProfileLevelH264HighAutoLevel;
        if (ten) comp[AVVideoProfileLevelKey] = (__bridge id)kVTProfileLevel_HEVC_Main10_AutoLevel;
        AVAssetWriterInput *in = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:@{
            AVVideoCodecKey : [k isEqual:@"h264"] ? AVVideoCodecTypeH264 : AVVideoCodecTypeHEVC, AVVideoWidthKey : @(w), AVVideoHeightKey : @(h),
            AVVideoCompressionPropertiesKey : comp}];
        AVAssetWriterInputPixelBufferAdaptor *ad = [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:in sourcePixelBufferAttributes:nil];
        [wr addInput:in];
        if (![wr startWriting]) return fail(wr.error.description);
        [wr startSessionAtSourceTime:kCMTimeZero];
        const size_t bpp = ten ? 2 : 1, y = (size_t)w * h * bpp, frame = y * 3 / 2;
        long n = 0;
        for (; (n + 1) * frame <= d.length; n++) @autoreleasepool {
            const uint8_t *s = (const uint8_t *)d.bytes + n * frame;
            CVPixelBufferRef pb = NULL;
            CVPixelBufferCreate(NULL, w, h, ten ? 'x420' : '420v', NULL, &pb);
            CVPixelBufferLockBaseAddress(pb, 0);
            for (int p = 0; p < 2; p++)
                for (int r = 0; r < h >> p; r++)
                    memcpy((uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, p) + r * CVPixelBufferGetBytesPerRowOfPlane(pb, p), s + (p ? y : 0) + (size_t)r * w * bpp, w * bpp);
            CVPixelBufferUnlockBaseAddress(pb, 0);
            wait_ready(in);
            const BOOL ok = [ad appendPixelBuffer:pb withPresentationTime:CMTimeMake(n, 60)];
            CFRelease(pb);
            if (!ok) return fail(wr.error.description);
        }
        return finish(wr, in, n);
    }
}
