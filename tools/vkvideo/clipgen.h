// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
//
// clipgen: the synthetic picture every test clip is made of. Frame n is a pure function of (n, w, h, bits): a drifting
// gradient, a texture that scrolls diagonally (real motion vectors), three moving boxes and a patch of fresh noise.
// Output: semi-planar 4:2:0, 8-bit NV12 or 10-bit P010 (value in the upper bits), studio range.
#ifndef RDNA3_CLIPGEN_H
#define RDNA3_CLIPGEN_H
#include <stdint.h>

static inline uint32_t cg_hash(uint32_t x, uint32_t y, uint32_t z)
{
	uint32_t h = x * 0x9E3779B1u ^ y * 0x85EBCA77u ^ z * 0xC2B2AE3Du;
	h ^= h >> 15;
	h *= 0x2C1B3C6Du;
	return h ^ (h >> 13);
}

static inline int cg_clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// 10-bit studio-range sample; plane 0 = Y, 1 = Cb, 2 = Cr; x, y in luma units
static inline int cg_sample(int n, int w, int h, int plane, int x, int y)
{
	int v;
	if (plane == 0) {
		const int tx = x + 3 * n, ty = y + 2 * n;
		v = 200 + (x * 300) / w + (y * 200) / h + (int)(cg_hash((uint32_t)tx >> 3, (uint32_t)ty >> 3, 1) & 63) +
		    (int)(cg_hash((uint32_t)tx, (uint32_t)ty, 2) & 15);
	} else {
		v = 512 + (plane == 1 ? (x * 200) / w - 100 : 100 - (y * 200) / h) + ((n * 4 + (x >> 4)) & 31);
	}
	for (int b = 0; b < 3; b++) {
		const int bw = w / 8, bh = h / 6;
		const int bx = (int)((unsigned)(n * (5 + 4 * b) + b * w / 3) % (unsigned)(w - bw));
		const int by = (int)((unsigned)(n * (3 + 2 * b) + b * h / 4) % (unsigned)(h - bh));
		if (x >= bx && x < bx + bw && y >= by && y < by + bh)
			v = plane == 0 ? 300 + 200 * b : plane == 1 ? 300 + 180 * b : 700 - 180 * b;
	}
	if (x < w / 16 && y < h / 16)
		v = 300 + (int)(cg_hash((uint32_t)x, (uint32_t)y, 100u + (uint32_t)n + (uint32_t)plane * 7919u) & 255);
	return cg_clamp(v, 64, plane ? 960 : 940);
}

static inline void cg_put(uint8_t *row, int i, int v10, int bits)
{
	if (bits == 8)
		row[i] = (uint8_t)(v10 >> 2);
	else
		((uint16_t *)(void *)row)[i] = (uint16_t)(v10 << 6);
}

static inline void cg_frame(int n, int w, int h, int bits, uint8_t *y, long ys, uint8_t *c, long cs)
{
	for (int j = 0; j < h; j++)
		for (int i = 0; i < w; i++)
			cg_put(y + j * ys, i, cg_sample(n, w, h, 0, i, j), bits);
	for (int j = 0; j < h / 2; j++)
		for (int i = 0; i < w / 2; i++) {
			cg_put(c + j * cs, 2 * i, cg_sample(n, w, h, 1, 2 * i, 2 * j), bits);
			cg_put(c + j * cs, 2 * i + 1, cg_sample(n, w, h, 2, 2 * i, 2 * j), bits);
		}
}
#endif
