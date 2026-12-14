// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// rdna3_fb_read: read the RDNA3Graphics 48 MiB framebuffer slice back through the private selector 99
// (RDNA3_SEL_FB_READ, task 022) and write it as a PPM. This proves that pixels reached our VRAM framebuffer
// (BAR0 + 976 MiB), independent of WindowServer's own capture path. Administrator only: run it with sudo.
//   rdna3_fb_read [--w 1920] [--h 1080] [--pitch 7680] [--size WxH] [--out fb.ppm] [--twice MS] [--selftest]
//                 [--scanout MS] [--rate-hz N]
// Geometry (task 028): --w / --h / --pitch / --size win; otherwise rdna3-fb-active-{width,height,pitch} of the
// RDNA3Graphics service (0.12.1+: the live Stage E mode, else 1920x1080); without them 1920x1080 pitch 7680.
// --size WxH sets the pitch to W x 4 unless --pitch is given too.
// The format is 32 bpp BGRA (PhxAMDFB, IOFramebuffer kIO32BGRAPixelFormat).
// --twice MS     reads twice, MS ms apart, and prints both SHA-256s and the number of changed pixels
//                (live frames change, a frozen framebuffer does not).
// --rate-hz N    the refresh --scanout expects (default 60): PASS needs the measured rate in [0.92 N, 1.08 N]
//                (the window of rdna3_telemetry --rate-hz).
// --selftest     the kext's refusals: an empty range, an unaligned range, a range past the slice, a read
//                over 16 MiB, and a user address of 0 must all be refused; the slice's last 4 bytes must read.
// Prints a summary line: "fb_read: WxH pitch P, N non-black pixels, sha256 ...".
//
// Build: clang -std=c11 -O2 -Wall -Wextra -Werror -I.. rdna3_fb_read.c -framework IOKit -framework CoreFoundation \
//          -o rdna3_fb_read
#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "amd/n48n_abi.h"

#define FB_SIZE (48ull << 20)
#define CHUNK (16ull << 20)

static io_connect_t c;
static int g_pass, g_fail;
#define EXPECT(cond, ...)                                                    \
	do {                                                                     \
		if (cond) {                                                          \
			g_pass++;                                                        \
		} else {                                                             \
			g_fail++;                                                        \
			printf("  FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);         \
			printf(__VA_ARGS__);                                             \
			printf("\n");                                                    \
		}                                                                    \
	} while (0)

static int open_conn(void)
{
	io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
	if (!s) {
		printf("RDNA3Graphics not found\n");
		return -1;
	}
	kern_return_t kr = IOServiceOpen(s, mach_task_self(), PHXN_UC_TYPE, &c);
	IOObjectRelease(s);
	if (kr) {
		printf("IOServiceOpen kr 0x%x\n", kr);
		return -1;
	}
	uint64_t hin[2] = {PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR}, hout[4] = {0};
	uint32_t hn = 4;
	kr = IOConnectCallScalarMethod(c, PHXN_SEL_HELLO, hin, 2, hout, &hn);
	if (kr) {
		printf("HELLO kr 0x%x\n", kr);
		return -1;
	}
	return 0;
}

static kern_return_t fb_read(uint64_t off, uint64_t len, void *dst)
{
	uint64_t in[3] = {off, len, (uint64_t)(uintptr_t)dst}, out[1] = {0};
	uint32_t n = 1;
	kern_return_t kr = IOConnectCallScalarMethod(c, RDNA3_SEL_FB_READ, in, 3, out, &n);
	if (!kr && out[0] != len)
		return kIOReturnIOError;
	return kr;
}

static kern_return_t read_all(uint8_t *buf, uint64_t len)
{
	for (uint64_t o = 0; o < len; o += CHUNK) {
		const uint64_t n = len - o < CHUNK ? len - o : CHUNK;
		kern_return_t kr = fb_read(o, n, buf + o);
		if (kr)
			return kr;
	}
	return 0;
}

// task 026: --scanout MS samples the live pipe-0 scanout (RDNA3_SEL_SCANOUT, register reads in the kext) every
// 10 ms for MS ms: frame rate, underflow, stream, FIFO / DIO errors, VM faults, the surface in use.
static int scanout_watch(uint32_t ms, uint32_t rateHz)
{
	enum { N = 14 };
	uint64_t o[N], first[N];
	uint32_t n = N;
	kern_return_t kr = IOConnectCallScalarMethod(c, RDNA3_SEL_SCANOUT, NULL, 0, first, &n);
	if (kr) {
		printf("scanout: SCANOUT kr 0x%x%s\n", kr, kr == kIOReturnNotPrivileged ? " (not administrator)" : "");
		return 1;
	}
	static const char *const kState[] = {"none", "live", "failed", "torn-down"};
	printf("scanout: state %s\n", first[0] < 4 ? kState[first[0]] : "?");
	if (first[0] != 1)
		return 1;
	uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC), samples = 0, under = 0, notStream = 0, fifoErr = 0, dioErr = 0,
	         vmFault = 0, notInuse = 0;
	memcpy(o, first, sizeof(o));
	const uint32_t steps = ms / 10 ? ms / 10 : 1;
	for (uint32_t i = 0; i < steps; i++) {
		usleep(10000);
		n = N;
		kr = IOConnectCallScalarMethod(c, RDNA3_SEL_SCANOUT, NULL, 0, o, &n);
		if (kr || o[0] != 1) {
			printf("scanout: sample %u kr 0x%x state %llu\n", i, kr, (unsigned long long)o[0]);
			return 1;
		}
		samples++;
		under += (o[3] & 0x400) || (o[4] & 0x70000000);
		notStream += !(o[5] & 0x10000);
		fifoErr += (o[6] & 0x30000000) != 0;
		dioErr += (o[7] & 0xc000) != 0;
		vmFault += o[8] != 0;
		notInuse += o[9] != o[11] || (o[10] & 0xffff) != (o[12] & 0xffff);
	}
	const uint64_t dt = clock_gettime_nsec_np(CLOCK_MONOTONIC) - t0;
	const uint64_t frames = (o[1] - first[1]) & 0xffffff;
	const double hz = dt ? (double)frames * 1e9 / (double)dt : 0;
	printf("scanout: OTG0_CONTROL 0x%08llx, %llu frames in %.3f s = %.2f Hz, %llu samples: underflow %llu, stream off %llu, "
	       "DIG FIFO err %llu, DIO err %llu, VM fault %llu, EARLIEST_INUSE != address %llu; EARLIEST_INUSE 0x%llx_%08llx DPG 0x%08llx\n",
	       (unsigned long long)o[2], (unsigned long long)frames, dt / 1e9, hz, (unsigned long long)samples,
	       (unsigned long long)under, (unsigned long long)notStream, (unsigned long long)fifoErr,
	       (unsigned long long)dioErr, (unsigned long long)vmFault, (unsigned long long)notInuse,
	       (unsigned long long)(o[10] & 0xffff), (unsigned long long)o[9], (unsigned long long)o[13]);
	const double lo = rateHz * 0.92, hi = rateHz * 1.08;   // task 028: --rate-hz (60 before 0.12.1: 55..65)
	printf("scanout: expected %u Hz (%.2f .. %.2f): %s\n", rateHz, lo, hi, hz >= lo && hz <= hi ? "in range" : "OUT OF RANGE");
	const int ok = (o[2] & 0x10001) == 0x10001 && hz >= lo && hz <= hi && !under && !notStream && !fifoErr && !dioErr &&
	               !vmFault && !notInuse;
	printf("scanout: %s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}

// task 028: a 32-bit number property of the RDNA3Graphics service (0 = absent)
static uint32_t reg_u32(const char *key)
{
	io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RDNA3Graphics"));
	if (!s)
		return 0;
	uint32_t v = 0;
	CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
	CFTypeRef p = k ? IORegistryEntryCreateCFProperty(s, k, kCFAllocatorDefault, 0) : NULL;
	if (p && CFGetTypeID(p) == CFNumberGetTypeID())
		CFNumberGetValue((CFNumberRef)p, kCFNumberSInt32Type, &v);
	if (p)
		CFRelease(p);
	if (k)
		CFRelease(k);
	IOObjectRelease(s);
	return v;
}

static void sha(const uint8_t *p, uint64_t len, char out[65])
{
	unsigned char h[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256(p, (CC_LONG)len, h);
	for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++)
		snprintf(out + 2 * i, 3, "%02x", h[i]);
}

int main(int argc, char **argv)
{
	uint32_t w = 0, h = 0, pitch = 0, twice = 0, rateHz = 60;
	const char *out = NULL;
	int selftest = 0;
	int scan = -1;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--w") && i + 1 < argc) w = (uint32_t)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--h") && i + 1 < argc) h = (uint32_t)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--pitch") && i + 1 < argc) pitch = (uint32_t)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
		else if (!strcmp(argv[i], "--twice") && i + 1 < argc) twice = (uint32_t)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--selftest")) selftest = 1;
		else if (!strcmp(argv[i], "--scanout") && i + 1 < argc) scan = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--rate-hz") && i + 1 < argc) rateHz = (uint32_t)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--size") && i + 1 < argc) {
			unsigned sw = 0, sh = 0;
			char tail = 0;
			if (sscanf(argv[++i], "%ux%u%c", &sw, &sh, &tail) != 2) {
				fprintf(stderr, "--size wants WxH (e.g. 2560x1440)\n");
				return 2;
			}
			w = sw;
			h = sh;
		} else {
			fprintf(stderr, "usage: %s [--w W] [--h H] [--pitch P] [--size WxH] [--out fb.ppm] [--twice MS] [--selftest] "
			        "[--scanout MS] [--rate-hz N]\n", argv[0]);
			return 2;
		}
	}
	if (!rateHz || rateHz > 1000) {
		fprintf(stderr, "bad --rate-hz %u\n", rateHz);
		return 2;
	}
	const char *src = "options";
	if (!w && !h && !pitch) {   // task 028: the active surface RDNA3Graphics publishes, else the 0.10 layout
		w = reg_u32("rdna3-fb-active-width");
		h = reg_u32("rdna3-fb-active-height");
		pitch = reg_u32("rdna3-fb-active-pitch");
		src = "rdna3-fb-active-*";
		if (!w || !h || !pitch) {
			w = 1920, h = 1080, pitch = 7680;
			src = "default (no rdna3-fb-active-*)";
		}
	} else {
		if (!w)
			w = 1920;
		if (!h)
			h = 1080;
		if (!pitch)
			pitch = w * 4;
	}
	const uint64_t len = (uint64_t)pitch * h;
	if (!w || !h || pitch < w * 4 || (pitch & 3) || len > FB_SIZE) {
		fprintf(stderr, "bad geometry %ux%u pitch %u (%llu bytes, slice %llu)\n", w, h, pitch,
		        (unsigned long long)len, FB_SIZE);
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	printf("fb_read: geometry %ux%u pitch %u from %s\n", w, h, pitch, src);
	if (open_conn())
		return 1;
	if (scan >= 0)
		return scanout_watch((uint32_t)scan, rateHz);
	uint8_t *a = malloc(len), *b = twice ? malloc(len) : NULL;
	if (!a || (twice && !b))
		return 1;
	if (selftest) {
		uint8_t small[8];
		uint8_t *big = malloc(CHUNK + 4096);
		EXPECT(fb_read(0, 0, small) != 0, "empty range accepted");
		EXPECT(fb_read(2, 4, small) != 0, "unaligned offset accepted");
		EXPECT(fb_read(0, 6, small) != 0, "unaligned length accepted");
		EXPECT(fb_read(FB_SIZE - 4, 8, small) != 0, "range past the slice accepted");
		EXPECT(fb_read(FB_SIZE, 4, small) != 0, "offset at the slice end accepted");
		EXPECT(big && fb_read(0, CHUNK + 4, big) != 0, "read over 16 MiB accepted");
		EXPECT(fb_read(0, 4, NULL) != 0, "user address 0 accepted");
		EXPECT(fb_read(FB_SIZE - 4, 4, small) == 0, "last 4 bytes of the slice refused");
		free(big);
		printf("  selftest: %d passed, %d failed\n", g_pass, g_fail);
	}
	kern_return_t kr = read_all(a, len);
	EXPECT(kr == 0, "FB_READ kr 0x%x", kr);
	if (kr) {
		printf("rdna3_fb_read: FAIL (FB_READ kr 0x%x%s)\n", kr,
		       kr == kIOReturnNotPrivileged ? ", not administrator" : kr == kIOReturnNotReady ? ", no slice" : "");
		return 1;
	}
	uint64_t nonblack = 0;
	for (uint32_t y = 0; y < h; y++)
		for (uint32_t x = 0; x < w; x++) {
			const uint8_t *p = a + (uint64_t)y * pitch + x * 4;
			nonblack += (p[0] | p[1] | p[2]) != 0;
		}
	char s1[65], s2[65];
	sha(a, len, s1);
	printf("fb_read: %ux%u pitch %u, %llu non-black pixels, sha256 %s\n", w, h, pitch, (unsigned long long)nonblack, s1);
	if (twice) {
		usleep(twice * 1000u);
		kr = read_all(b, len);
		EXPECT(kr == 0, "second FB_READ kr 0x%x", kr);
		if (!kr) {
			uint64_t changed = 0;
			for (uint32_t y = 0; y < h; y++)
				for (uint32_t x = 0; x < w; x++)
					changed += memcmp(a + (uint64_t)y * pitch + x * 4, b + (uint64_t)y * pitch + x * 4, 4) != 0;
			sha(b, len, s2);
			printf("fb_read: after %u ms sha256 %s, %llu pixels changed\n", twice, s2, (unsigned long long)changed);
		}
	}
	if (out) {
		FILE *f = fopen(out, "wb");
		EXPECT(f != NULL, "fopen %s", out);
		if (f) {
			fprintf(f, "P6\n%u %u\n255\n", w, h);
			for (uint32_t y = 0; y < h; y++)
				for (uint32_t x = 0; x < w; x++) {
					const uint8_t *p = a + (uint64_t)y * pitch + x * 4;
					const uint8_t rgb[3] = {p[2], p[1], p[0]};
					fwrite(rgb, 1, 3, f);
				}
			fclose(f);
			printf("  wrote %s\n", out);
		}
	}
	IOServiceClose(c);
	printf("rdna3_fb_read: %d passed, %d failed -> %s\n", g_pass, g_fail, g_fail ? "FAIL" : "PASS");
	return g_fail ? 1 : 0;
}
