// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// xiphclip (Linux host): makes an AV1 / VP9 test clip with the installed libaom / libvpx and its reference pictures with
// the same library's software decoder. The libraries are opened at run time and the few ABI pieces used are declared
// here, so no development package is needed; every offset is checked against the library's own defaults first.
//   xiphclip av1|av1-10|vp9|vp9-10 <w> <h> <frames> <out.ivf> <out.yuv>
// build: cc -O2 -o xiphclip xiphclip.c -ldl
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "clipgen.h"

// aom_image_t / vpx_image_t up to stride[]
struct aom_img { int fmt, cp, tc, mc, mono, csp, range; unsigned w, h, bd, d_w, d_h, r_w, r_h, xs, ys; uint8_t *p[3]; int s[3]; };
struct vpx_img { int fmt, cs, range; unsigned w, h, bd, d_w, d_h, r_w, r_h, xs, ys; uint8_t *p[4]; int s[4]; };
struct pkt { int kind; void *buf; size_t sz; };

static void *L;
static const char *PX;
static void *sym(const char *n)
{
	char b[96];
	snprintf(b, sizeof b, "%s_%s", PX, n);
	void *p = dlsym(L, b);
	if (!p) {
		printf("%s missing\n", b);
		exit(1);
	}
	return p;
}

int main(int argc, char **argv)
{
	if (argc != 7) {
		printf("usage: xiphclip av1|av1-10|vp9|vp9-10 <w> <h> <frames> <out.ivf> <out.yuv>\n");
		return 1;
	}
	const int av1 = !strncmp(argv[1], "av1", 3), bits = strstr(argv[1], "-10") ? 10 : 8, bpp = bits == 8 ? 1 : 2;
	const int w = atoi(argv[2]), h = atoi(argv[3]), frames = atoi(argv[4]);
	PX = av1 ? "aom" : "vpx";
	L = dlopen(av1 ? "libaom.so.3" : "libvpx.so.12", RTLD_NOW);
	if (!L) {
		printf("%s\n", dlerror());
		return 1;
	}
	void *(*cx)(void) = sym(av1 ? "codec_av1_cx" : "codec_vp9_cx"), *(*dx)(void) = sym(av1 ? "codec_av1_dx" : "codec_vp9_dx");
	int (*defcfg)(void *, void *, unsigned) = sym("codec_enc_config_default");
	int (*einit)(void *, void *, const void *, long, int) = sym("codec_enc_init_ver");
	int (*dinit)(void *, void *, const void *, long, int) = sym("codec_dec_init_ver");
	int (*ctl)(void *, int, ...) = sym(av1 ? "codec_control" : "codec_control_");
	int (*enc)(void *, const void *, int64_t, unsigned long, long, unsigned long) = sym("codec_encode");
	const struct pkt *(*getpkt)(void *, const void **) = sym("codec_get_cx_data");
	int (*dec)(void *, const uint8_t *, unsigned, void *, long) = sym("codec_decode");
	void *(*getfrm)(void *, const void **) = sym("codec_get_frame");
	void *(*ialloc)(void *, int, unsigned, unsigned, unsigned) = sym("img_alloc");

	static uint32_t cfg[1024];
	static uint64_t ec[512], dc[512];
	if (defcfg(cx(), cfg, 0)) return 1;
	// aom: usage threads profile w h limit fmw fmh bit_depth input_bit_depth tb.num tb.den; vpx: no limit / fmw / fmh
	const int iw = 3, ibd = av1 ? 8 : 5, itb = ibd + 2;
	if (cfg[iw] != 320 || cfg[iw + 1] != 240 || cfg[ibd] != 8 || cfg[ibd + 1] != 8 || cfg[itb] != 1 || cfg[itb + 1] != 30) {
		printf("unexpected encoder config layout\n");
		for (int i = 0; i < 24; i++) printf("%d:%u ", i, cfg[i]);
		printf("\n");
		return 1;
	}
	int irate = 0, nrate = 0;
	for (int i = itb + 2; i < 48; i++)
		if (cfg[i] == 256) irate = i, nrate++;   // rc_target_bitrate, kbit/s
	if (nrate != 1) {
		printf("rc_target_bitrate not found\n");
		return 1;
	}
	cfg[irate] = (uint32_t)((long)w * h * 6 / 1000);
	cfg[1] = 8;
	cfg[2] = av1 ? 0 : bits == 8 ? 0 : 2;
	cfg[iw] = (uint32_t)w;
	cfg[iw + 1] = (uint32_t)h;
	cfg[ibd] = cfg[ibd + 1] = (uint32_t)bits;
	cfg[itb + 1] = 60;
	int r = 3;
	for (int v = 1; v < 200 && r == 3; v++) r = einit(ec, cx(), cfg, bits == 8 ? 0 : (av1 ? 0x40000 : 0x40000), v);   // 3 = ABI mismatch
	if (r) {
		printf("enc init %d\n", r);
		return 1;
	}
	r = ctl(ec, 13, av1 ? 5 : 4);   // SET_CPUUSED
	if (r) printf("cpu-used: %d\n", r);
	r = 3;
	for (int v = 1; v < 200 && r == 3; v++) r = dinit(dc, dx(), NULL, 0, v);
	if (r) {
		printf("dec init %d\n", r);
		return 1;
	}
	void *im = ialloc(NULL, bits == 8 ? 0x102 : 0x902, (unsigned)w, (unsigned)h, 32);   // I420 / I42016
	if (!im) return 1;
	uint8_t *P[3];
	long S[3];
	for (int i = 0; i < 3; i++) {
		P[i] = av1 ? ((struct aom_img *)im)->p[i] : ((struct vpx_img *)im)->p[i];
		S[i] = av1 ? ((struct aom_img *)im)->s[i] : ((struct vpx_img *)im)->s[i];
	}
	if (bits == 10 && av1) ((struct aom_img *)im)->bd = 10;
	if (bits == 10 && !av1) ((struct vpx_img *)im)->bd = 10;
	FILE *f = fopen(argv[5], "wb"), *y = fopen(argv[6], "wb");
	if (!f || !y) return 1;
	uint8_t hd[32] = "DKIF";
	hd[6] = 32;
	memcpy(hd + 8, av1 ? "AV01" : "VP90", 4);
	hd[12] = (uint8_t)w, hd[13] = (uint8_t)(w >> 8), hd[14] = (uint8_t)h, hd[15] = (uint8_t)(h >> 8);
	hd[16] = 60, hd[20] = 1;
	fwrite(hd, 1, 32, f);
	uint8_t *row = malloc((size_t)w * 2);
	int npkt = 0, npic = 0;
	size_t bytes = 0;
	for (int n = 0;; n++) {
		if (n < frames) {
			for (int p = 0; p < 3; p++)
				for (int j = 0; j < (p ? h / 2 : h); j++)
					for (int i = 0; i < (p ? w / 2 : w); i++) {
						const int v = cg_sample(n, w, h, p, p ? 2 * i : i, p ? 2 * j : j);
						if (bits == 8) P[p][j * S[p] + i] = (uint8_t)(v >> 2);
						else ((uint16_t *)(void *)(P[p] + j * S[p]))[i] = (uint16_t)v;
					}
		}
		r = enc(ec, n < frames ? im : NULL, n, 1, 0, av1 ? 0 : 1000000);
		if (r) {
			printf("encode %d: %d\n", n, r);
			return 1;
		}
		const void *it = NULL;
		const struct pkt *k;
		int got = 0;
		while ((k = getpkt(ec, &it))) {
			if (k->kind) continue;
			got = 1;
			uint8_t fh[12] = {(uint8_t)k->sz, (uint8_t)(k->sz >> 8), (uint8_t)(k->sz >> 16), (uint8_t)(k->sz >> 24), (uint8_t)npkt, (uint8_t)(npkt >> 8)};
			npkt++;
			bytes += k->sz;
			fwrite(fh, 1, 12, f);
			fwrite(k->buf, 1, k->sz, f);
			if ((r = dec(dc, k->buf, (unsigned)k->sz, NULL, 0))) {
				printf("decode: %d\n", r);
				return 1;
			}
			const void *di = NULL;
			void *o;
			while ((o = getfrm(dc, &di))) {
				uint8_t *q[3];
				long s[3];
				for (int i = 0; i < 3; i++) {
					q[i] = av1 ? ((struct aom_img *)o)->p[i] : ((struct vpx_img *)o)->p[i];
					s[i] = av1 ? ((struct aom_img *)o)->s[i] : ((struct vpx_img *)o)->s[i];
				}
				const int fmt = *(int *)o, hb = (fmt & 0x800) != 0;
				for (int p = 0; p < 2; p++)
					for (int j = 0; j < (p ? h / 2 : h); j++) {
						for (int i = 0; i < w; i++) {
							const uint8_t *src = !p ? q[0] + j * s[0] : q[1 + (i & 1)] + j * s[1 + (i & 1)];
							const int x = p ? i >> 1 : i, v = hb ? ((const uint16_t *)(const void *)src)[x] : src[x];
							if (bits == 8) row[i] = (uint8_t)v;
							else ((uint16_t *)(void *)row)[i] = (uint16_t)(v << 6);
						}
						fwrite(row, 1, (size_t)w * bpp, y);
					}
				npic++;
			}
		}
		if (n >= frames && !got) break;
	}
	fseek(f, 24, SEEK_SET);
	fwrite(&npkt, 4, 1, f);
	fclose(f);
	fclose(y);
	printf("xiphclip %s %dx%d: %d frames, %zu bytes in %d packets, %d reference pictures\n", argv[1], w, h, frames, bytes, npkt, npic);
	return npic == frames ? 0 : 2;
}
