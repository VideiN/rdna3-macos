/* SPDX-License-Identifier: MIT */
/*
 * RDNA3Graphics <-> PhxAMDFB (VermilionAccel NMX_FB) kernel ABI, task 032.
 *
 * PhxAMDFB never maps BAR5: it asks RDNA3Graphics, through IOService::callPlatformFunction on the RDNA3Graphics
 * service, for OTG0's timing (VBL phase lock) and for HUBP0 flips between two buffers inside the 48 MiB framebuffer
 * slice [976 MiB, 1024 MiB): A = slice + 0, B = slice + 16 MiB. The same calls back root-only N48N selector 100
 * (RDNA3_SEL_DCN_FLIP) for tools/rdna3_fb_read --flip-test.
 *
 * The accelerator patch carries an identical copy of this header (MIT). Plain C, no kernel types, so the guest tool
 * includes it too. Every struct starts with version + size; a caller fills both, the callee refuses a mismatch.
 */
#ifndef RDNA3_FB_ABI_H
#define RDNA3_FB_ABI_H

#include <stdint.h>

#define RDNA3_FB_ABI_VERSION 1u

/* callPlatformFunction names (p1 = the struct below, p2..p4 unused). kIOReturnNotReady while Stage E is not live. */
#define RDNA3_FN_DCN_VBL_INFO "rdna3-dcn-vbl-info" /* p1: struct rdna3_vbl_info * (out) */
#define RDNA3_FN_DCN_FLIP     "rdna3-dcn-flip"     /* p1: struct rdna3_flip_req * (in / out) */

/* The two buffers, as offsets in the slice. 16 MiB each: 2560 x 1440 x 4 = 14.06 MiB fits, 3840 x 1080 x 4 too. */
#define RDNA3_FB_BUF_STRIDE   (16ull << 20)
#define RDNA3_FB_BUF_COUNT    2u

struct rdna3_vbl_info {
	uint32_t version;         /* in: RDNA3_FB_ABI_VERSION */
	uint32_t size;            /* in: sizeof(struct rdna3_vbl_info) */
	uint32_t frame_count;     /* OTG0_OTG_STATUS_FRAME_COUNT (24 bits) */
	uint32_t v_pos;           /* OTG0_OTG_STATUS_POSITION.VERT_COUNT */
	uint32_t h_pos;           /* OTG0_OTG_STATUS_POSITION.HORZ_COUNT */
	uint32_t v_total;         /* OTG0_OTG_V_TOTAL + 1 (lines per frame) */
	uint32_t h_total;         /* OTG0_OTG_H_TOTAL + 1 (pixels per line) */
	uint32_t v_blank_start;   /* OTG0_OTG_V_BLANK_START_END.START (the line VUPDATE / the flip latch follows) */
	uint32_t v_blank_end;     /* OTG0_OTG_V_BLANK_START_END.END */
	uint32_t pclk_khz;        /* the mode Stage E programmed */
	uint32_t refresh_millihz; /* the same mode's refresh, mHz (119998 for QHD120) */
	uint32_t otg_control;     /* OTG0_OTG_CONTROL (bit 0 MASTER_EN) */
	uint64_t abs_time;        /* mach_absolute_time() between the position and frame-count reads */
	uint32_t front;           /* the buffer HUBP0 scans (0 = A, 1 = B) as last requested */
	uint32_t pending;         /* 1 = the last flip has not latched yet */
	uint64_t flips;           /* flips requested since Stage E went live */
};

enum {
	RDNA3_FLIP_QUERY = 1,     /* pending / front / addresses only, 0 register writes */
	RDNA3_FLIP_TO    = 2,     /* flip HUBP0 to buffer `index` at the next VUPDATE */
	RDNA3_FLIP_PRIME_B = 3,   /* selector 100 only (the --flip-test): copy A's surface into B in the kernel, only while
	                             A is the latched front, so a later flip to B shows the same picture */
};

/* Root-only N48N selector 100 (RDNA3_SEL_DCN_FLIP): scalar in [0] action (0 = vbl-info, else RDNA3_FLIP_*)
 * [1] index; struct out = struct rdna3_vbl_info (action 0) or struct rdna3_flip_req (1..3), version / size filled by
 * the kernel. */

struct rdna3_flip_req {
	uint32_t version;         /* in */
	uint32_t size;            /* in: sizeof(struct rdna3_flip_req) */
	uint32_t action;          /* in: RDNA3_FLIP_QUERY / RDNA3_FLIP_TO */
	uint32_t index;           /* in: 0 = A, 1 = B (RDNA3_FLIP_TO) */
	uint32_t pending;         /* out: SURFACE_FLIP_PENDING or EARLIEST_INUSE != the requested address */
	uint32_t front;           /* out: the buffer last requested */
	uint64_t request_mc;      /* out: PRIMARY_SURFACE_ADDRESS(_HIGH) as programmed */
	uint64_t inuse_mc;        /* out: SURFACE_EARLIEST_INUSE(_HIGH) */
	uint64_t buf_mc[2];       /* out: A's and B's MC addresses */
	uint32_t flip_control;    /* out: HUBPREQ0_DCSURF_FLIP_CONTROL */
	uint32_t writes;          /* out: register writes this call made */
};

#endif /* RDNA3_FB_ABI_H */
