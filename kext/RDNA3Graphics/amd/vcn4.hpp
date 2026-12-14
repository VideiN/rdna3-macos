// SPDX-License-Identifier: MIT
// RDNA3Graphics — VCN 4.0.0 instance 0 kernel bring-up and unified ring (task 031, freestanding C++17, no allocation).
//
// What this module does, and the Linux code each step follows (torvalds/linux 368c8aaaef5e,
// drivers/gpu/drm/amd/amdgpu/vcn_v4_0.c, amdgpu_vcn.{c,h}, amdgpu_ucode.h):
//   parseFw()      common_firmware_header v1.0 of vcn_4_0_0.bin: sizes, bounds, alignment, IP 4.0, zlib CRC32 of the
//                  ucode (amdgpu_ucode_validate + what PSP needs: ucode at ucode_array_offset_bytes, ucode_size_bytes).
//   buildSram()    the indirect DPG SRAM list PSP loads as VCN0_RAM (LOAD_IP_FW type 49): the 27 (offset, value)
//                  pairs vcn_v4_0_start_dpg_mode(indirect=1) generates with WREG32_SOC15_DPG_MODE, offsets through
//                  SOC15_DPG_MODE_OFFSET from the discovered VCN segment-1 base, values from the area's MC address and
//                  the live GB_ADDR_CONFIG (no clock gating writes: vcn_v4_0_disable_clock_gating_dpg_mode(sram_sel 0)
//                  and enable_ras are not in the list; same list as the proven Vermilion recipe).
//   area contents  fw_shared (present_flag_0 = UNIFIED_QUEUE | SMU_DPM_INTERFACE, sq.is_enabled = 1, dGPU SMU
//                  interface type 0), zeroed VCPU stack / context, ring, decode create / destroy messages and IBs
//                  (amdgpu_vcn_dec_get_create_msg / _destroy_msg / amdgpu_vcn_dec_sw_send_msg with the unified-queue
//                  header and checksum), fence slots.
//   packets        vcn_v2_0_enc_ring_emit_ib / emit_fence (FENCE + TRAP) / insert_end, NOP (0) padding to 64 dwords.
//   Engine         start (PSP LOAD_IP_FW(13) -> SMU PowerUpVcn(0) -> stage -> POWER_STATUS anti-hang / PG mode ->
//                  LOAD_IP_FW(49) -> ring setup with fw_shared RING_RESET), ringTest, ibTest, submit, stop
//                  (DPG_HOLD_OFF, vcn_v4_0_stop_dpg_mode, PowerDownVcn(0)). MMIO UVD_RB_WPTR, VCN_RB1_DB_CTRL untouched
//                  (Director answer 031 Q5). Strict read-back, every wait bounded.
// Register offsets: include/asic_reg/vcn/vcn_4_0_0_{offset,sh_mask}.h, all BASE_IDX 1 (segment-1 base 0x7E00 on
// Navi31 VCN0, IP discovery hw_id 12 instance 0).
#pragma once

#include <stdint.h>

#include "gfx11_cp.hpp"
#include "hwio.hpp"

namespace rdna3 {
namespace vcn4 {

// ---- registers (locals, BASE_IDX 1) ----
constexpr uint32_t kLocPgfsmStatus = 0x0001, kLocPowerStatus = 0x0002, kLocGfx10AddrConfig = 0x0042;
constexpr uint32_t kLocVersion = 0x006e, kLocRb1DbCtrl = 0x0072, kLocRbEnable = 0x0085;
constexpr uint32_t kLocRbRptr = 0x00ac, kLocRbWptr = 0x00ad, kLocMastintEn = 0x00e1;
constexpr uint32_t kLocRbBaseLo = 0x00ea, kLocRbBaseHi = 0x00eb, kLocRbSize = 0x00ec, kLocStatus = 0x0143;
constexpr uint32_t kLocCacheOffset0 = 0x0180, kLocCacheSize0 = 0x0181, kLocCacheOffset1 = 0x0182,
                   kLocCacheSize1 = 0x0183, kLocCacheOffset2 = 0x0184, kLocCacheSize2 = 0x0185;
constexpr uint32_t kLocNonCacheOffset0 = 0x0192, kLocNonCacheSize0 = 0x0193, kLocVcpuCntl = 0x0196;
constexpr uint32_t kLocMpcCntl = 0x01d4, kLocMpcMuxA0 = 0x01d6, kLocMpcMuxB0 = 0x01d8, kLocMpcMux = 0x01da;
constexpr uint32_t kLocNc0BarLo = 0x0240, kLocNc0BarHi = 0x0241, kLocCacheBarLo = 0x0244, kLocCacheBarHi = 0x0245;
constexpr uint32_t kLocCache1BarLo = 0x0270, kLocCache1BarHi = 0x0271, kLocCache2BarLo = 0x0274, kLocCache2BarHi = 0x0275;
constexpr uint32_t kLocLmiCtrl2 = 0x02ae, kLocLmiCtrl = 0x02b0;
constexpr uint32_t kGoldenSeg1 = 0x7E00;

// vcn_4_0_0_sh_mask.h
constexpr uint32_t kPowerStatusMask = 0x3u, kPgModeMask = 0x4u, kPgEnMask = 0x100u;
constexpr uint32_t kRb1EnMask = 0x4u;          // VCN_RB_ENABLE.RB1_EN
constexpr uint32_t kPowerStatusOff = 0xFFFFFFFFu;   // UVD_POWER_STATUS of a VCN the SMU has not powered up (reads 1s)

struct Regs {
	uint32_t seg1;
	uint32_t powerStatus, pgfsmStatus, version, status, rbEnable, rbRptr, rbWptr, rbBaseLo, rbBaseHi, rbSize, rb1DbCtrl;
};
bool regsFrom(uint32_t seg1, Regs *out);

// SOC15_DPG_MODE_OFFSET (amdgpu_vcn.h) for instance 0 (VCN_VID_SOC_ADDRESS_2_0 0x1fb00 for 4.0, VCN_AON 0x1f800)
constexpr uint32_t kVidSoc = 0x1fb00, kAonSoc = 0x1f800, kVid1Soc = 0x48300, kAon1Soc = 0x48000, kAonIp = 0x30000;
constexpr uint32_t dpgOffset(uint32_t seg1, uint32_t local)
{
	const uint32_t a = ((seg1 + local) << 2) & 0xFFFFFu;
	return ((a >= kVidSoc && a < kVidSoc + 0x2600)     ? a - kVidSoc
	        : (a >= kAonSoc && a < kAonSoc + 0x600)    ? a - kAonSoc + kAonIp
	        : (a >= kVid1Soc && a < kVid1Soc + 0x2600) ? a - kVid1Soc
	        : (a >= kAon1Soc && a < kAon1Soc + 0x600)  ? a - kAon1Soc + kAonIp
	                                                   : a) >> 2;
}
static_assert(dpgOffset(kGoldenSeg1, kLocVcpuCntl) == 0xd6 && dpgOffset(kGoldenSeg1, kLocMastintEn) == 0x21 &&
              dpgOffset(kGoldenSeg1, kLocGfx10AddrConfig) == 0xc042 && dpgOffset(kGoldenSeg1, kLocLmiCtrl2) == 0x1ee,
              "SOC15_DPG_MODE_OFFSET against the Vermilion-proven offsets");

// ---- firmware ----
struct FwInfo {
	uint32_t sizeBytes, headerSize, ucodeVersion, ucodeSize, ucodeOffset, crc32, crcComputed;
	uint16_t hdrMajor, hdrMinor, ipMajor, ipMinor;
};
constexpr int kFwOk = 0, kFwShort = -1, kFwSize = -2, kFwHeader = -3, kFwIp = -4, kFwBounds = -5, kFwAlign = -6,
              kFwCrc = -7, kFwEmpty = -8;
int parseFw(const uint8_t *data, uint32_t len, FwInfo *out);
const char *fwErrName(int e);
uint32_t crc32(uint32_t crc, const uint8_t *p, uint32_t n);   // zlib (reflected 0xEDB88320), crc32(0, ...) start
// PSP firmware types (psp_gfx_if.h enum psp_gfx_fw_type)
constexpr uint32_t kFwTypeVcn = 13, kFwTypeVcn0Ram = 49;

// ---- VRAM area (cp_layout.hpp kVcnLo..kVcnHi: [76, 80) MiB of the CP arena) ----
constexpr uint32_t kOffRing = 0x0, kRingBytes = 0x1000, kRingDw = kRingBytes / 4;
constexpr uint32_t kOffFence = 0x1000;          // u32 kernel fence (ring / IB tests, kernel submits)
constexpr uint32_t kOffUserFence = 0x1100;      // u32 user-queue fence (N48N VCN submits)
constexpr uint32_t kOffIbCreate = 0x2000, kOffIbDestroy = 0x3000, kOffMsgCreate = 0x4000, kOffMsgDestroy = 0x5000;
constexpr uint32_t kOffVcpu = 0x10000, kStackSize = 128 * 1024, kContextSize = 512 * 1024;
constexpr uint32_t kOffFwShared = 0xB0000, kFwSharedSize = 0x1000;
constexpr uint32_t kAreaSize = 0xB1000;
static_assert(kOffRing + kRingBytes <= kOffFence && kOffUserFence + 8 <= kOffIbCreate && kOffMsgDestroy + 0x1000 <= kOffVcpu,
              "small objects before the VCPU BO");
static_assert(kOffVcpu + kStackSize + kContextSize == kOffFwShared && kOffFwShared + kFwSharedSize == kAreaSize,
              "VCPU BO (stack + context) then fw_shared, page aligned");
static_assert((kOffVcpu & 0xFFF) == 0 && (kOffFwShared & 0xFFF) == 0 && (kOffMsgCreate & 0xFFF) == 0 &&
              (kOffMsgDestroy & 0xFFF) == 0, "pages");
constexpr uint32_t kRbSizeReg = kRingBytes / 4;   // UVD_RB_SIZE = ring_size / 4
static_assert(kRbSizeReg == 0x400, "UVD_RB_SIZE");

// fw_shared (struct amdgpu_vcn4_fw_shared)
constexpr uint32_t kFlagUnifiedQueue = 1u << 2, kFlagSmuDpmInterface = 1u << 11;
constexpr uint32_t kPresentFlag0 = kFlagUnifiedQueue | kFlagSmuDpmInterface;
static_assert(kPresentFlag0 == 0x804u, "present_flag_0");
constexpr uint32_t kFwSharedSqOff = 16;          // sq {is_enabled, queue_mode, queue_status, pad[5]}
constexpr uint32_t kQueueRingReset = 1, kQueueDpgHoldOff = 2;
constexpr uint32_t sqWord(uint32_t queueMode) { return 1u | (queueMode << 8); }   // is_enabled = 1

// ---- SRAM list ----
constexpr uint32_t kSramPairs = 27, kSramDwords = kSramPairs * 2, kSramBytes = kSramDwords * 4;
static_assert(kSramBytes == 216, "VCN0_RAM is 216 bytes");
// out: kSramDwords; returns kSramPairs, or 0 when the arguments are unusable
uint32_t buildSram(uint32_t *out, uint32_t seg1, uint64_t areaMc, uint32_t gbAddrConfig);
constexpr uint32_t kVcpuCntlRst = 0x1ff00200u, kVcpuCntlRun = 0x0ff00200u;   // PRB_TIMEOUT 0xff | CLK_EN (| BLK_RST)
constexpr uint32_t kLmiCtrl = 0x00307308u, kLmiCtrl2 = 0x003e0000u, kMastintVcpuEn = 0x2u;
constexpr uint32_t kMpcCntl = 0x10u, kMpcMuxAB = 0x040c2040u, kMpcMux = 0x88u;

// ---- packets (VCN_ENC_CMD_*) ----
constexpr uint32_t kCmdNop = 0, kCmdEnd = 1, kCmdIb = 2, kCmdFence = 3, kCmdTrap = 4;
constexpr uint32_t kFrameAlign = 64;               // every submission padded with NOPs to a 64-dword boundary
uint32_t emitIb(uint32_t *p, uint32_t vmid, uint64_t va, uint32_t dwords);     // 5 dwords
uint32_t emitFence(uint32_t *p, uint64_t addr, uint32_t seq);                  // 4 dwords (FENCE, lo, hi, seq)
uint32_t emitTrap(uint32_t *p);                                                // 1
uint32_t emitEnd(uint32_t *p);                                                 // 1
// A whole frame: n IBs, the fence, TRAP, END, NOP padding so that (wptr + len) % 64 == 0. Returns its length in
// dwords (0: does not fit in max).
struct FrameIb { uint64_t va; uint32_t dwords; };
uint32_t buildFrame(uint32_t *p, uint32_t max, uint64_t wptr, uint32_t vmid, const FrameIb *ibs, uint32_t n,
                    uint64_t fenceAddr, uint32_t seq);
constexpr uint32_t kMaxFrameIbs = 4;
constexpr uint32_t kMaxFrameDw = 128;   // 4 IBs (20) + fence/trap/end (6) padded to the next 64 boundary, worst case

// ---- decode create / destroy (kernel IB test, also the user tool's content) ----
constexpr uint32_t kMsgDwords = 1024, kDecodeIbDw = 43, kIbPackDw = 39;
void buildCreateMsg(uint32_t *msg1024, uint32_t handle);
void buildDestroyMsg(uint32_t *msg1024, uint32_t handle);
void buildDecodeIb(uint32_t *ib43, uint64_t msgAddr);   // unified-queue header + decode buffer, checksum filled
uint32_t ibChecksum(const uint32_t *ib43);

// ---- engine ----
struct Hooks {
	void *ctx;
	// PSP LOAD_IP_FW(fwType) of len bytes at data: stage them and run the command. 0 = ok.
	int (*pspLoad)(void *ctx, uint32_t fwType, const uint8_t *data, uint32_t len);
	// SMU PowerUpVcn(0) / PowerDownVcn(0). 0 = ok.
	int (*smuVcn)(void *ctx, bool up);
};
enum class State : uint8_t { kOff, kRunning, kStuck, kStopped };
struct Engine {
	RegIo io;
	gfx11cp::Mem mem;
	Hooks hooks;
	Regs r;
	uint64_t areaVram;   // VRAM offset of the area (BAR0 offset)
	uint64_t areaMc;     // its MC address (FB aperture, VMID 0)
	uint32_t gbAddrConfig;
	const uint8_t *fw;
	uint32_t fwLen;
	FwInfo fwInfo;
	State state;
	uint64_t wptr;       // dwords, monotonically increasing (ring index = wptr % kRingDw)
	uint32_t kseq;       // kernel fence seqno
	// evidence
	uint32_t powerStatus0, powerStatusUp, powerStatusPg, pgfsm, version, statusAfter, rptrAfterTest;
	uint32_t ringTestUs, ibTestUs, writes, step;
	int lastErr;
	const char *why;
};
constexpr int kOk = 0, kErrArgs = -1, kErrAlreadyPowered = -2, kErrPsp = -3, kErrSmu = -4, kErrPowerStatus = -5,
              kErrMem = -6, kErrReadback = -7, kErrRingTimeout = -8, kErrIbTimeout = -9, kErrState = -10,
              kErrNoSpace = -11, kErrStopTimeout = -12, kErrFw = -13;
const char *errName(int e);
// Read UVD_POWER_STATUS only (the -rdna3-vcn pre-check, Director answer 031 Q3): != kPowerStatusOff means someone
// already powered VCN0 up, and the kext refuses.
uint32_t readPowerStatus(const Engine &e);
int start(Engine &e);                       // PSP + SMU + DPG + ring; State kRunning on success
int ringTest(Engine &e, uint32_t timeoutUs);
int ibTest(Engine &e, uint32_t timeoutUs);  // decode create + destroy, kernel fence
// Kernel-side frame for user IBs: writes the frame at wptr, commits UVD_RB_WPTR. kErrNoSpace if the ring would
// overrun rptr (caller retries after retirement).
int submit(Engine &e, uint32_t vmid, const FrameIb *ibs, uint32_t n, uint64_t fenceAddr, uint32_t seq);
uint32_t rptr(const Engine &e);
bool idle(const Engine &e);                 // RPTR == WPTR (ring index)
// Wait for the ring to drain, DPG_HOLD_OFF, stop_dpg_mode, PowerDownVcn(0). Safe in kStuck (best effort, bounded).
int stop(Engine &e, uint32_t drainUs);

}  // namespace vcn4
}  // namespace rdna3
