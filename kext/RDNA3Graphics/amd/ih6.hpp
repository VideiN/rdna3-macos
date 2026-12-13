// SPDX-License-Identifier: MIT
// RDNA3Graphics — OSSSYS IH 6.0 (Navi 31) interrupt ring 0 bring-up / teardown (freestanding C++17, host-testable).
//
// Reference: torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/amdgpu/ih_v6_0.c
//   ih_v6_0_irq_init(): toggle_interrupts(false) -> nbio ih_control -> (IH_CHICKEN only for DIRECT/backdoor load)
//     -> enable_ring(ih0) -> nbio ih_doorbell_range -> IH_STORM_CLIENT_LIST_CNTL.CLIENT18_IS_STORM_CLIENT = 1
//     -> IH_INT_FLOOD_CNTL.FLOOD_CNTL_ENABLE = 1 -> IH_MSI_STORM_CTRL.DELAY = 3 -> (ih1 redirect) -> (retry CAM)
//     -> toggle_interrupts(true) -> force_update_wptr_for_self_int(adev, 0, 8, true)
//   ih_v6_0_enable_ring(): RB_BASE = gpu_addr >> 8, RB_BASE_HI = (gpu_addr >> 40) & 0xff, IH_RB_CNTL = rb_cntl(...)
//     | RPTR_REARM = msi_enabled, WPTR_ADDR_LO/HI = wptr_addr, WPTR = 0, RPTR = 0, IH_DOORBELL_RPTR (ENABLE = 0)
//   ih_v6_0_rb_cntl(): MC_SPACE = use_bus_addr ? 2 : 4, WPTR_OVERFLOW_CLEAR = 1, WPTR_OVERFLOW_ENABLE = 1,
//     RB_SIZE = order_base_2(ring_size / 4), WPTR_WRITEBACK_ENABLE = 1, MC_SNOOP = 1, MC_RO = 0, MC_VMID = 0
//   ih_v6_0_toggle_ring_interrupts(): enable: RB_ENABLE = 1, CLEAR 0 -> write, CLEAR 1 -> write, CLEAR 0,
//     ENABLE_INTR = 1 -> write; disable: RB_ENABLE = 0, ENABLE_INTR = 0 -> write, RPTR = 0, WPTR = 0
//   ih_v6_0_irq_disable(): force_update_wptr_for_self_int(false), toggle_interrupts(false), mdelay(1)
// Director answer 013 Q3(a)/Q4: ring 0 only, in VRAM (MC_SPACE 4), MSI (RPTR_REARM 1), no doorbell, no NBIO writes;
// enable only when the ring MC range lies inside the programmed MMHUB FB location and system aperture.
#pragma once

#include <stdint.h>

#include "hwio.hpp"

namespace rdna3 {
namespace ih6 {

// osssys_6_0_0_sh_mask.h
constexpr uint32_t kRbCntlRbEnable = 0x00000001u;
constexpr uint32_t kRbCntlRbSizeMask = 0x0000003Eu, kRbCntlRbSizeShift = 1;
constexpr uint32_t kRbCntlWptrWritebackEnable = 0x00000100u;
constexpr uint32_t kRbCntlRbFullDrainEnable = 0x00000200u;
constexpr uint32_t kRbCntlWptrOverflowEnable = 0x00010000u;
constexpr uint32_t kRbCntlEnableIntr = 0x00020000u;
constexpr uint32_t kRbCntlMcSnoop = 0x00100000u;
constexpr uint32_t kRbCntlRptrRearm = 0x00200000u;
constexpr uint32_t kRbCntlMcRo = 0x00400000u;
constexpr uint32_t kRbCntlMcVmidMask = 0x0F000000u;
constexpr uint32_t kRbCntlMcSpaceMask = 0x70000000u, kRbCntlMcSpaceShift = 28;
constexpr uint32_t kRbCntlWptrOverflowClear = 0x80000000u;
constexpr uint32_t kMcSpaceVmid0 = 4;   // !use_bus_addr
constexpr uint32_t kDoorbellRptrEnable = 0x10000000u;
constexpr uint32_t kStormClient18 = 0x00040000u;
constexpr uint32_t kFloodCntlEnable = 0x00000008u;
constexpr uint32_t kMsiStormDelayMask = 0x00000FFFu;
constexpr uint32_t kMsiStormDelay = 3;
constexpr uint32_t kCntl2SelfIvTimeoutMask = 0x0000001Fu;
constexpr uint32_t kCntl2SelfIvEnable = 0x00000100u;
constexpr uint32_t kRing1UsedIntThresholdMask = 0x0000F000u;
constexpr uint32_t kSelfIvTimeout = 8, kSelfIvThreshold = 0;
constexpr uint32_t kRbWptrOverflow = 0x00000001u;
constexpr uint32_t kRbOffsetMask = 0x0003FFFCu;   // IH_RB_WPTR__OFFSET_MASK == IH_RB_RPTR__OFFSET_MASK
constexpr uint32_t kRingSize = 256 * 1024;   // IH_RING_SIZE (amdgpu_ih.h)
constexpr uint32_t kIvEntrySize = 32;        // ih_v6_0 decode: 8 dwords per IV

struct Regs {
	uint32_t rbCntl, rbBase, rbBaseHi, rbRptr, rbWptr, rbWptrAddrHi, rbWptrAddrLo, doorbellRptr;
	uint32_t ihCntl, ihCntl2, rbCntlRing1, stormClientListCntl, intFloodCntl, msiStormCtrl;
};

// mmhub_3_0_0 (read only): the aperture the IH (an MMHUB client, VMID 0) translates through
struct ApertureRegs {
	uint32_t fbLocationBase, fbLocationTop, agpBase, agpBot, agpTop, sysApertureLow, sysApertureHigh,
	    sysDefaultLsb, sysDefaultMsb, mxL1TlbCntl, vmContext0Cntl, vmL2Cntl;
};

struct Aperture {
	uint32_t raw[12];        // in ApertureRegs order
	uint64_t fbStart, fbEnd;     // mmhub_v3_0_get_fb_location(): (BASE & 0xFFFFFF) << 24, (TOP & 0xFFFFFF) << 24 | 0xFFFFFF
	uint64_t sysLow, sysHigh;    // LOW_ADDR << 18, HIGH_ADDR << 18 | 0x3FFFF
	bool covered;            // [ringMc, wptrMc + 4) inside both
};

struct Layout {
	uint64_t fbBase;     // MC of VRAM offset 0
	uint64_t ringOff;    // VRAM offset, 256-byte aligned (RB_BASE is [39:8])
	uint32_t ringSize;   // power of two, >= 4 KiB
	uint64_t wptrOff;    // VRAM offset of the wptr write-back dword (4-byte aligned)
};

// Zero-fill hook for the ring + wptr memory (kext: BAR0 write; tests: simulated VRAM). May be null.
struct MemZero {
	void *ctx;
	bool (*zero)(void *ctx, uint64_t off, uint32_t len);
};

enum Status : int {
	kOk = 0,
	kErrArgs = 60,
	kErrAperture,       // ring not inside the programmed aperture -> nothing written
	kErrMem,            // zero-fill failed -> nothing written to IH registers
	kErrReadback,       // IH_RB_CNTL / RB_BASE did not read back as written
};

struct InitResult {
	int status;
	Aperture ap;
	uint64_t ringMc, wptrMc;
	uint32_t rbCntlBefore, rbCntlWritten, rbCntlAfter, rbBaseAfter, rbBaseHiAfter;
	uint32_t wptrAddrLoAfter, wptrAddrHiAfter, doorbellRptrAfter, rptrAfter, wptrAfter;
	uint32_t ihCntlAfter, ihCntl2After, stormAfter, floodAfter, msiStormAfter;
	uint32_t writes;
};

void readAperture(const RegIo &io, const ApertureRegs &a, uint64_t mcLo, uint64_t mcHiExcl, Aperture *out);

// ih_v6_0_rb_cntl() + RPTR_REARM for ring 0
uint32_t rbCntlValue(uint32_t current, uint32_t ringSize, bool msi);

// Full ring-0 bring-up as described above. `ap` must be filled by readAperture() for this layout. Nothing is written
// when the aperture does not cover the ring.
int init(const RegIo &io, const Regs &r, const Layout &l, const Aperture &ap, const MemZero &mz, bool msi,
         InitResult *res);

// ih_v6_0_irq_disable() for ring 0. Returns the number of register writes.
uint32_t disable(const RegIo &io, const Regs &r);

// amdgpu_ih_process() acknowledge: rptr <- wptr (masked to the ring); returns entries consumed.
uint32_t ackAll(const RegIo &io, const Regs &r, uint32_t ringSize, uint32_t *wptrOut);

// Storm guard: more than `limit` interrupts within one second trips it (stays tripped).
struct StormGuard {
	uint64_t windowStartNs;
	uint32_t inWindow;
	uint32_t limit;
	uint32_t maxPerWindow;
	bool tripped;
	// returns false when this interrupt trips (or has tripped) the guard
	bool onIrq(uint64_t nowNs);
};

const char *statusName(int s);

}  // namespace ih6
}  // namespace rdna3
