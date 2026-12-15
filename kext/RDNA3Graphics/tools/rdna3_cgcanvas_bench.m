// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_cgcanvas_bench (task 037): Safari's accelerated canvas without Safari. WebKit's GPU process draws a 2D canvas
// into an IOSurface CGContext (CGIOSurfaceContextCreate, CoreGraphics SPI), which Core Animation renders with Metal
// (CA::CG::Queue -> CA::OGL::MetalContext). Here: a 1501x1154 BGRA surface (--row 6016 as WebKit's, or 6144), a 96x64
// sprite with a soft alpha edge, and per frame --fish N CGContextDrawImage calls at moving spots, then
// CGContextFlush + IOSurfaceLock. CA commits on its own queue, so a read right after the lock can see an unfinished
// frame: the pixels are hashed only once that queue has drained. Prints ms per frame (a throughput over many frames)
// and an FNV-1a hash of the last frame, equal between runs of the same arguments; two plugins can be compared with it.
// --variant MASK: 1 a sub-rect of a 4x sprite sheet (CGImageCreateWithImageInRect, as a 9-argument drawImage), 2 every
//   other sprite mirrored (a CTM flip), 4 global alpha 0.9, 8 the sprite in Display P3 (colour-matched), 16 scaled 1.5x
//   with the default interpolation, 32 the canvas in Display P3, 64 the canvas in the main display's profile, 128 the
//   sprite cut from an 1800x1600 sheet, 256 that sheet in Display P3, 512 (with 128) the whole sheet drawn through a clip
//   to the sprite's cell (as WebKit's drawImage: the specialised "Timg"/"Tmua" pipelines), 1024 scaled 0.73x
// --blend N: a CGBlendMode (0..27) for the sprites. --dump FILE: the last frame's pixels, tightly packed BGRA
// Build: clang -fobjc-arc -O2 -Wall -Wextra -Werror rdna3_cgcanvas_bench.m -framework CoreGraphics -framework IOSurface
//          -framework Foundation -o rdna3_cgcanvas_bench
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <unistd.h>
#import <IOSurface/IOSurface.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern CGContextRef CGIOSurfaceContextCreate(IOSurfaceRef, size_t, size_t, size_t, size_t, CGColorSpaceRef, CGBitmapInfo);

#define W 1501
#define H 1154
#define SW 96
#define SH 64

static uint32_t sprite_px(unsigned x, unsigned y)   // premultiplied BGRA (little-endian 0xAARRGGBB)
{
	const int dx = (int)x - SW / 2, dy = (int)y - SH / 2, r2 = dx * dx * 4 / 9 + dy * dy;   // an ellipse
	if (r2 < 24 * 24) return 0xFF000000u | ((x * 2) & 0xFF) << 16 | ((y * 3) & 0xFF) << 8 | 0x40;
	if (r2 < 31 * 31) return 0x80000000u | 0x40 << 16 | 0x20 << 8 | 0x10;
	return 0;
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		int fish = 400, frames = 200, variant = 0, blend = 0;
		const char *dump = NULL;
		size_t row = 6016;
		for (int i = 1; i < argc; i++) {
			if (!strcmp(argv[i], "--fish") && i + 1 < argc) fish = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--row") && i + 1 < argc) row = strtoul(argv[++i], NULL, 0);
			else if (!strcmp(argv[i], "--variant") && i + 1 < argc) variant = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--blend") && i + 1 < argc) blend = atoi(argv[++i]);
			else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
			else {
				fprintf(stderr, "usage: %s [--fish N] [--frames N] [--row BYTES] [--variant MASK] [--blend N] [--dump FILE]\n", argv[0]);
				return 1;
			}
		}
		if (fish < 1 || frames < 3 || row < W * 4) return 1;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
		NSDictionary *p = @{(id)kIOSurfaceWidth : @W, (id)kIOSurfaceHeight : @H, (id)kIOSurfaceBytesPerElement : @4,
		                    (id)kIOSurfaceBytesPerRow : @(row), (id)kIOSurfacePixelFormat : @(0x42475241)};
#pragma clang diagnostic pop
		IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)p);
		if (!s || IOSurfaceGetBytesPerRow(s) != row) return 1;
		CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
		const CGBitmapInfo bi = kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little;
		// 32: the canvas in Display P3, 64: in the main display's own profile - the sprites then need colour matching
		CGColorSpaceRef dcs = (variant & 32) ? CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3)
		                      : (variant & 64) ? CGDisplayCopyColorSpace(CGMainDisplayID()) : CGColorSpaceRetain(cs);
		CGContextRef ctx = CGIOSurfaceContextCreate(s, W, H, 8, 32, dcs, bi);
		if (!ctx) {
			printf("CGIOSurfaceContextCreate failed\n");
			return 1;
		}
		uint32_t *sp = malloc(SW * SH * 4);
		for (unsigned y = 0; y < SH; y++)
			for (unsigned x = 0; x < SW; x++) sp[y * SW + x] = sprite_px(x, y);
		// a bitmap context's image (as a decoded <img> is): Core Animation keeps its texture between draws; an image over a
		// raw data provider is uploaded again at every CGContextDrawImage
		CGContextRef bc = CGBitmapContextCreate(sp, SW, SH, 8, SW * 4, cs, bi);
		CGImageRef img = bc ? CGBitmapContextCreateImage(bc) : NULL;
		if (!img) return 1;
		CGImageRef draw = img, sheet = NULL;
		if (variant & 8) draw = CGImageCreateCopyWithColorSpace(img, CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3));
		if (variant & 1) {   // the sprite is the second cell of a 4-cell sheet
			CGContextRef sc = CGBitmapContextCreate(NULL, SW * 4, SH, 8, 0, cs, bi);
			for (int c = 0; c < 4; c++) CGContextDrawImage(sc, CGRectMake(c * SW, 0, SW, SH), draw);
			sheet = CGBitmapContextCreateImage(sc);
			CGContextRelease(sc);
			draw = CGImageCreateWithImageInRect(sheet, CGRectMake(SW, 0, SW, SH));
		}
		const int big = variant & 128, icc = variant & 256, clip = variant & 512;
		if (big) {   // a large sheet (1800x1600, as Fish Bowl's fish sheets), decoded by ImageIO-like bitmap, one cell per draw
			CGColorSpaceRef ics = icc ? CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3) : cs;
			CGContextRef sc = CGBitmapContextCreate(NULL, 1800, 1600, 8, 0, ics, bi);
			for (int yy = 0; yy + (int)SH <= 1600; yy += SH)
				for (int xx = 0; xx + (int)SW <= 1800; xx += SW) CGContextDrawImage(sc, CGRectMake(xx, yy, SW, SH), img);
			sheet = CGBitmapContextCreateImage(sc);
			draw = clip ? sheet : CGImageCreateWithImageInRect(sheet, CGRectMake(SW * 3, SH * 2, SW, SH));
		}
		const double scale = (variant & 16) ? 1.5 : (variant & 1024) ? 0.73 : 1.0;
		if (variant & 4) CGContextSetAlpha(ctx, 0.9);
		if (!(variant & (16 | 1024))) CGContextSetInterpolationQuality(ctx, kCGInterpolationNone);
		double ms = 0;
		for (int f = 0; f < frames; f++) {
			const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
			CGContextSetRGBFillColor(ctx, 0.1, 0.3, 0.5, 1);
			CGContextSetBlendMode(ctx, kCGBlendModeNormal);
			CGContextFillRect(ctx, CGRectMake(0, 0, W, H));
			CGContextSetBlendMode(ctx, (CGBlendMode)blend);
			for (int k = 0; k < fish; k++) {
				if (clip) {
					const double cx = (k * 37 + f * 5) % (W - SW), cy = (k * 53 + f * 3) % (H - SH);
					CGContextSaveGState(ctx);
					CGContextClipToRect(ctx, CGRectMake(cx, cy, SW * scale, SH * scale));
					CGContextDrawImage(ctx, CGRectMake(cx - 3 * SW * scale, cy - 2 * SH * scale, 1800 * scale, 1600 * scale), draw);
					CGContextRestoreGState(ctx);
					continue;
				}
				const double x = (k * 37 + f * 5) % (W - SW), y = (k * 53 + f * 3) % (H - SH);
				if ((variant & 2) && (k & 1)) {
					CGContextSaveGState(ctx);
					CGContextTranslateCTM(ctx, x + SW * scale, y);
					CGContextScaleCTM(ctx, -1, 1);
					CGContextDrawImage(ctx, CGRectMake(0, 0, SW * scale, SH * scale), draw);
					CGContextRestoreGState(ctx);
				} else
					CGContextDrawImage(ctx, CGRectMake(x, y, SW * scale, SH * scale), draw);
			}
			CGContextFlush(ctx);
			IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);   // the compositor's read: waits for CA's GPU work
			IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
			if (f >= 2) ms += (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
		}
		printf("cgcanvas row %zu fish %d: %.3f ms/frame (%.0f fps)\n", row, fish, ms / (frames - 2), 1000.0 * (frames - 2) / ms);
		usleep(700000);   // CA commits on its own queue: let every frame land before the dump
		IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
		uint64_t hh = 1469598103934665603ull;
		FILE *df = dump ? fopen(dump, "wb") : NULL;
		for (unsigned y = 0; y < H; y++) {
			const uint8_t *r = (const uint8_t *)IOSurfaceGetBaseAddress(s) + y * row;
			for (unsigned x = 0; x < W * 4; x++) hh = (hh ^ r[x]) * 1099511628211ull;
			if (df) fwrite(r, 4, W, df);
		}
		if (df) fclose(df);
		IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
		printf("pixels %016llx\n", hh);
		const int rc = 0;
		CGImageRelease(img);
		CGContextRelease(bc);
		CGContextRelease(ctx);
		CGColorSpaceRelease(cs);
		CFRelease(s);
		free(sp);
		return rc;
	}
}
