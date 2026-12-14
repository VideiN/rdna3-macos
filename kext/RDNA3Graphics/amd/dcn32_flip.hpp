// SPDX-License-Identifier: MIT
// RDNA3Graphics — task 032: OTG0 VBL info and the HUBP0 A/B double-buffer flip inside the 48 MiB framebuffer slice,
// for PhxAMDFB (VermilionAccel NMX_FB, callPlatformFunction) and root-only N48N selector 100. Freestanding C++17 over
// rdna3::RegIo; tools/test_dcn.cpp runs it against a simulated register file.
//
// Upstream reference: Linux 368c8aaaef5e dc/dcn20/dcn20_hubp.c hubp2_program_surface_flip_and_addr (called by
// dcn30/dcn32 hubp3): SURFACE_FLIP_TYPE (immediate 0 = at VUPDATE), PRIMARY_SURFACE_ADDRESS_HIGH, then
// PRIMARY_SURFACE_ADDRESS (the low half arms the latch); no SURFACE_UPDATE_LOCK. hubp2_is_flip_pending:
// SURFACE_FLIP_PENDING, or SURFACE_EARLIEST_INUSE != the requested address. Field masks from dcn_3_2_0_sh_mask.h.
//
// Writes: HUBPREQ0_DCSURF_FLIP_CONTROL (only when FLIP_TYPE / UPDATE_LOCK are not already 0), _ADDRESS_HIGH and
// _ADDRESS: all three already kE (Stage E writes them), so no new register joins the allowlist.
#pragma once

#include <stdint.h>

#include "amd/cp_layout.hpp"
#include "amd/dcn32.hpp"
#include "amd/hwio.hpp"
#include "amd/rdna3_fb_abi.h"

namespace rdna3 {
namespace dcnflip {

constexpr uint64_t kStride = RDNA3_FB_BUF_STRIDE;
constexpr unsigned kBufs = RDNA3_FB_BUF_COUNT;
constexpr uint64_t bufVramOff(unsigned i) { return cplayout::kFbLo + kStride * i; }
static_assert(kBufs == 2 && bufVramOff(0) == 0x3D000000ull && bufVramOff(1) == 0x3E000000ull, "A = 976 MiB, B = 992 MiB");
static_assert(bufVramOff(1) + kStride <= cplayout::kFbHi, "B ends inside the slice [976, 1024) MiB");
static_assert(!cplayout::overlaps(bufVramOff(0), bufVramOff(1) + kStride, cplayout::kForbidTmrLo, cplayout::kForbidTmrHi) &&
                  !cplayout::overlaps(bufVramOff(0), bufVramOff(1) + kStride, cplayout::kForbidLowLo, cplayout::kForbidLowHi),
              "A / B never touch the TMR [16, 64) MiB or [0, 2) MiB");

// dcn_3_2_0_sh_mask.h
constexpr uint32_t kFlipUpdateLock = 0x1u, kFlipType = 0x2u, kFlipPending = 0x100u;
constexpr uint32_t kAddrHighMask = 0xffffu, kInuseHighMask = 0xffffu;
constexpr uint32_t kPosVert = 0x7fffu, kPosHorzShift = 16, kTotalMask = 0x7fffu, kFrameMask = 0xffffffu;
constexpr uint32_t kOtgMasterEn = 0x1u;

enum Status : int {
	kOk = 0,
	kErrArgs = 120,   // bad version / size / action / index
	kErrRegs,         // a register dword is unresolved (0)
	kErrSize,         // the surface does not fit one 16 MiB slot
	kErrBusy,         // the previous flip has not latched
	kErrNotLive,      // OTG0 not running
	kErrAddr,         // HUBP0 scans neither A nor B (someone else moved it): refused, 0 writes
};

struct Regs {   // absolute dwords
	uint32_t flipCtl, addrLo, addrHi, inuseLo, inuseHi, pos, frame, vTotal, hTotal, vBlank, otgCtl;
};
// from the kext's resolved DCN table; false if any is 0
bool regsFrom(const dcn32::Regs &t, Regs *out);

struct State {
	uint64_t fbBase = 0;      // FB_LOCATION_BASE << 24 (MC of VRAM offset 0)
	uint64_t surfBytes = 0;   // pitch x height of the scanned mode
	uint32_t front = 0;       // the buffer last requested
	uint64_t reqMc = 0;       // the address last programmed
	uint64_t flips = 0, refused = 0, busy = 0, writes = 0, homes = 0;
};

// MC of buffer i (0 = A, 1 = B); 0 if i > 1, the surface is empty or does not fit 16 MiB, or fbBase is 0
uint64_t bufferMc(const State &s, unsigned i);

// Start: HUBP0 must scan A (Stage E's address) -> front 0, reqMc A. kErrAddr if it scans anything else.
int init(const RegIo &io, const Regs &r, uint64_t fbBase, uint64_t surfBytes, State *s);
// OTG0 timing snapshot (0 writes). absTime is the caller's clock, read between position and frame count.
int vblInfo(const RegIo &io, const Regs &r, const State &s, uint64_t (*now)(void *), void *nowCtx, rdna3_vbl_info *out);
bool pending(const RegIo &io, const Regs &r, const State &s, uint32_t *flipCtl, uint64_t *inuse);
// RDNA3_FLIP_QUERY (0 writes) or RDNA3_FLIP_TO (<= 3 writes). Refuses with 0 writes: bad request, previous flip
// pending, OTG0 off, HUBP0 not on A or B.
int request(const RegIo &io, const Regs &r, State *s, rdna3_flip_req *q);
// Teardown / PhxAMDFB stop: back to A. Flip at VUPDATE, wait up to waitUs for the latch; if it never latches, an
// immediate flip to A (FLIP_TYPE 1, then 0 again). Returns kOk if A was already the front (0 writes).
int home(const RegIo &io, const Regs &r, State *s, uint32_t waitUs, bool *latched);

const char *statusName(int st);

}  // namespace dcnflip
}  // namespace rdna3
