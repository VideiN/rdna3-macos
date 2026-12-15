// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// vtclip: makes an H.264 / HEVC test clip with VideoToolbox's software encoder, and its reference pictures with
// VideoToolbox's software decoder (the hardware decoder is refused, so this never goes through VCN).
//   vtclip h264|hevc|hevc10 <w> <h> <frames> <out.bit> <out.yuv>
// out.bit: Annex B with parameter sets first. out.yuv: NV12 / P010 pictures in presentation order.
// build: clang -fobjc-arc -O2 vtclip.m -o vtclip -framework Foundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include "clipgen.h"

static FILE *g_bit;
static int g_yuv, g_w, g_h, g_bits, g_hevc, g_err, g_dec, g_bframes;
static VTDecompressionSessionRef g_ds;
static CMTime g_last;
static size_t g_bytes;

static void put_nal(const uint8_t *p, size_t n)
{
	static const uint8_t sc[4] = {0, 0, 0, 1};
	fwrite(sc, 1, 4, g_bit);
	fwrite(p, 1, n, g_bit);
	g_bytes += n + 4;
}

static void on_decoded(void *rc, void *frc, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef ib, CMTime pts, CMTime dur)
{
	(void)rc; (void)frc; (void)fl; (void)dur;
	if (st || !ib) {
		printf("decode: status %d\n", (int)st);
		g_err++;
		return;
	}
	CVPixelBufferLockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
	const size_t bpp = g_bits == 8 ? 1 : 2, fsz = (size_t)g_w * g_h * 3 / 2 * bpp;
	off_t at = (off_t)(fsz * (size_t)pts.value);
	for (int p = 0; p < 2; p++) {
		const uint8_t *b = CVPixelBufferGetBaseAddressOfPlane(ib, p);
		const size_t s = CVPixelBufferGetBytesPerRowOfPlane(ib, p), row = (size_t)g_w * bpp;
		for (int y = 0; y < (p ? g_h / 2 : g_h); y++, at += (off_t)row)
			if (pwrite(g_yuv, b + (size_t)y * s, row, at) != (ssize_t)row) g_err++;
	}
	CVPixelBufferUnlockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
	g_dec++;
}

static int open_decoder(CMFormatDescriptionRef fd)
{
	NSDictionary *spec = @{(id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @NO};
	NSDictionary *attr = @{(id)kCVPixelBufferPixelFormatTypeKey :
		                       @(g_bits == 8 ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
		                                     : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)};
	VTDecompressionOutputCallbackRecord cb = {on_decoded, NULL};
	OSStatus st = VTDecompressionSessionCreate(NULL, fd, (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)attr, &cb, &g_ds);
	if (st) {
		printf("VTDecompressionSessionCreate: %d\n", (int)st);
		return -1;
	}
	CFBooleanRef hw = NULL;
	VTSessionCopyProperty(g_ds, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hw);
	printf("reference decoder: %s\n", hw == kCFBooleanTrue ? "HARDWARE (not a reference!)" : "software");
	if (hw == kCFBooleanTrue) g_err++;
	return 0;
}

static void on_encoded(void *rc, void *frc, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb)
{
	(void)rc; (void)frc;
	if (st || !sb || (fl & kVTEncodeInfo_FrameDropped)) {
		printf("encode: status %d flags %u\n", (int)st, (unsigned)fl);
		g_err++;
		return;
	}
	CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
	if (!g_ds) {
		size_t n = 0;
		for (size_t i = 0; i == 0 || i < n; i++) {
			const uint8_t *p = NULL;
			size_t sz = 0;
			OSStatus r = g_hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fd, i, &p, &sz, &n, NULL)
			                    : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fd, i, &p, &sz, &n, NULL);
			if (r) {
				g_err++;
				break;
			}
			put_nal(p, sz);
		}
		if (open_decoder(fd)) {
			g_err++;
			return;
		}
	}
	CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
	const size_t len = CMBlockBufferGetDataLength(bb);
	NSMutableData *d = [NSMutableData dataWithLength:len];
	CMBlockBufferCopyDataBytes(bb, 0, len, d.mutableBytes);
	const uint8_t *p = d.bytes;
	for (size_t o = 0; o + 4 <= len;) {
		const size_t n = (size_t)p[o] << 24 | (size_t)p[o + 1] << 16 | (size_t)p[o + 2] << 8 | p[o + 3];
		if (n == 0 || o + 4 + n > len) break;
		put_nal(p + o + 4, n);
		o += 4 + n;
	}
	const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
	if (CMTIME_IS_VALID(g_last) && CMTimeCompare(pts, g_last) < 0) g_bframes++;
	g_last = pts;
	if (g_ds && VTDecompressionSessionDecodeFrame(g_ds, sb, 0, NULL, NULL)) g_err++;
}

int main(int argc, char **argv)
{
	if (argc != 7) {
		printf("usage: vtclip h264|hevc|hevc10 <w> <h> <frames> <out.bit> <out.yuv>\n");
		return 1;
	}
	@autoreleasepool {
		g_hevc = !strncmp(argv[1], "hevc", 4);
		g_bits = strcmp(argv[1], "hevc10") ? 8 : 10;
		g_w = atoi(argv[2]);
		g_h = atoi(argv[3]);
		const int frames = atoi(argv[4]);
		g_last = kCMTimeInvalid;
		g_bit = fopen(argv[5], "wb");
		g_yuv = open(argv[6], O_RDWR | O_CREAT | O_TRUNC, 0644);
		if (!g_bit || g_yuv < 0) return 1;
		const OSType fmt = g_bits == 8 ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
		VTCompressionSessionRef es = NULL;
		OSStatus st = VTCompressionSessionCreate(NULL, g_w, g_h, g_hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264, NULL, NULL, NULL,
		                                         on_encoded, NULL, &es);
		if (st) {
			printf("VTCompressionSessionCreate: %d\n", (int)st);
			return 2;
		}
		CFStringRef prof = !g_hevc ? kVTProfileLevel_H264_High_AutoLevel
		                   : g_bits == 8 ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_HEVC_Main10_AutoLevel;
		st = VTSessionSetProperty(es, kVTCompressionPropertyKey_ProfileLevel, prof);
		if (st) printf("profile: %d\n", (int)st);
		VTSessionSetProperty(es, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanTrue);
		VTSessionSetProperty(es, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@(30));
		VTSessionSetProperty(es, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@((long)g_w * g_h * 6));
		VTSessionSetProperty(es, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(60));
		VTCompressionSessionPrepareToEncodeFrames(es);
		for (int i = 0; i < frames; i++) {
			@autoreleasepool {
				CVPixelBufferRef pb = NULL;
				NSDictionary *a = getenv("VTCLIP_IOSURFACE") ? @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}} : @{};
				if (CVPixelBufferCreate(NULL, g_w, g_h, fmt, (__bridge CFDictionaryRef)a, &pb)) return 2;
				CVPixelBufferLockBaseAddress(pb, 0);
				cg_frame(i, g_w, g_h, g_bits, CVPixelBufferGetBaseAddressOfPlane(pb, 0), (long)CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
				         CVPixelBufferGetBaseAddressOfPlane(pb, 1), (long)CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
				CVPixelBufferUnlockBaseAddress(pb, 0);
				st = VTCompressionSessionEncodeFrame(es, pb, CMTimeMake(i, 60), CMTimeMake(1, 60), NULL, NULL, NULL);
				if (st) {
					printf("encode frame %d: %d\n", i, (int)st);
					g_err++;
				}
				CVPixelBufferRelease(pb);
			}
		}
		VTCompressionSessionCompleteFrames(es, kCMTimeInvalid);
		if (g_ds) VTDecompressionSessionWaitForAsynchronousFrames(g_ds);
		VTCompressionSessionInvalidate(es);
		fclose(g_bit);
		close(g_yuv);
		printf("vtclip %s %dx%d: %d frames, %zu bytes, %d reference pictures, %d out-of-order samples, %d errors\n", argv[1], g_w, g_h, frames,
		       g_bytes, g_dec, g_bframes, g_err);
		return g_err || g_dec != frames ? 2 : 0;
	}
}
