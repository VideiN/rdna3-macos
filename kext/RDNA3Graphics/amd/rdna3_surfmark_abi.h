/* SPDX-License-Identifier: MIT */
/*
 * RDNA3Graphics -> VermilionAccel (NMXAccel) WindowServer completion marks, task 038.
 *
 * N48N selector 30 (PHXN_SEL_SURFGPUMARK): RADV's nvmtl_nvk_surface_dirty sends, for every WindowServer command buffer,
 * in [0] the IOSurface id it writes and in [1] plane = RDNA3_SURFMARK_PLANE | pending (1 at commit, 0 at GPU completion).
 * RDNA3Graphics forwards the mark to the accelerator with IOService::callPlatformFunction(RDNA3_SURFMARK_FN, false,
 * &esc, current_task(), (void *)RDNA3_SURFMARK_CMD, NULL); the accelerator's swap then waits, per surface, until the
 * mark is ready before it copies the surface to the scanout buffer. out [0] = esc.status (0 taken; RDNA3_SURFMARK_OFF
 * when the accelerator is missing, switched off or the caller is not WindowServer).
 *
 * The payload is the accelerator's surface-escape struct, written here from its documented layout (version 2: eight
 * 32-bit words, then a 64-bit size; 40 bytes). Plain C, no kernel types, so the host tests include it too.
 */
#ifndef RDNA3_SURFMARK_ABI_H
#define RDNA3_SURFMARK_ABI_H

#include <stdint.h>

#define RDNA3_SEL_SURFGPUMARK  30u           /* N48N selector number */
#define RDNA3_SURFMARK_FN      "nvSurfVram"  /* the accelerator's callPlatformFunction name */
#define RDNA3_SURFMARK_SERVICE "NMXAccel"    /* the accelerator's class */
#define RDNA3_SURFMARK_CMD     0xE3u         /* surface-dirty escape; with the plane bit below it is a completion mark */
#define RDNA3_SURFMARK_VERSION 2u
#define RDNA3_SURFMARK_PLANE   0x80000000u   /* plane bit: a WindowServer completion mark, bit 0 = pending */
#define RDNA3_SURFMARK_OFF     0x80000002u   /* status: nothing taken */

struct rdna3_surfmark_esc {
	uint32_t version;      /* RDNA3_SURFMARK_VERSION */
	uint32_t surface_id;   /* IOSurface id */
	uint32_t plane;        /* RDNA3_SURFMARK_PLANE | pending */
	uint32_t h_client;     /* 0 */
	uint32_t h_src_client; /* 0 (cleared by the accelerator) */
	uint32_t h_src_memory; /* 0 (cleared by the accelerator) */
	uint32_t status;       /* out: 0 taken, else RDNA3_SURFMARK_OFF or another 0x8000000x refusal */
	uint32_t pad;
	uint64_t size;         /* 0 */
};

#ifdef __cplusplus
static_assert(sizeof(struct rdna3_surfmark_esc) == 40, "surfmark escape is 40 B");
#else
_Static_assert(sizeof(struct rdna3_surfmark_esc) == 40, "surfmark escape is 40 B");
#endif

/* Only a mark is forwarded: the plane bit with pending 0 or 1, nothing else (no dirty planes, no trylock bit). */
static inline int rdna3_surfmark_plane_ok(uint64_t plane)
{
	return plane == RDNA3_SURFMARK_PLANE || plane == (RDNA3_SURFMARK_PLANE | 1u);
}

#endif
