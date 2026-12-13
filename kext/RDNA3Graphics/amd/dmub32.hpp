// SPDX-License-Identifier: MIT
// RDNA3Graphics — DCN 3.2 DMCUB (DMUB) bring-up after a PSP load: task 023 Stage B (answer 023-2 option B0).
//
// Ported from Linux drivers/gpu/drm/amd/display/dmub/src/dmub_srv.c (dmub_srv_hw_init, dmub_srv_wait_for_auto_load,
// GPINT, inbox1 ring), dmub_dcn32.c (reset / reset_release / setup_windows / mailboxes) and
// amdgpu_dm/amdgpu_dm_dmub.c (dm_dmub_hw_init), all MIT, Copyright Advanced Micro Devices, Inc.
// Differences: PSP load only (no backdoor inst/stack copy, CW0/CW1 never written), fixed VRAM windows in the CP arena
// ([72, 76) MiB, cp_layout.hpp), no clock / timer / DAL-SMU register is ever written (answer 023-2), and every exit
// path that leaves the DMCUB half-started resets it back (dmub_dcn32_reset).
//
// Pure: registers through RegIo (dcn32::Regs dwords), VRAM through MemIo. No allocation.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "amd/dcn32.hpp"
#include "amd/hwio.hpp"

namespace rdna3 {
namespace dmub32 {

// ---- firmware file: amdgpu dmcub_firmware_header_v1_0 + "DMUB" metadata ---------------------------------------------
constexpr uint32_t kGfxFwTypeDmub = 51;            // psp_gfx_if.h GFX_FW_TYPE_DMUB
constexpr uint32_t kPspHeaderBytes = 0x100;        // PSP_HEADER_BYTES_256
constexpr uint32_t kPspFooterBytes = 0x100;        // PSP_FOOTER_BYTES_256
constexpr uint32_t kMetaMagic = 0x444D5542;        // DMUB_FW_META_MAGIC
constexpr uint32_t kMetaBytes = 64;                // union dmub_fw_meta
constexpr uint32_t kExpectedVersion = 0x07002F00;  // dcn_3_2_0_dmcub.bin (golden dmesg)

struct FwInfo {
	const uint8_t *psp;      // the LOAD_IP_FW payload: file[array_offset, +inst_const_bytes)
	uint32_t pspSize;
	uint32_t ucodeVersion;   // common header ucode_version
	uint32_t instConst, bss;
	uint32_t fwRegion, trace, metaVersion;   // metadata (fw_region_size, trace_buffer_size, fw_version)
	uint8_t dalFw;
	uint8_t metaSlot;        // 0..15: 16-byte alignment slot the metadata was found at
};
enum : int { kOk = 0, kErrShort, kErrHeader, kErrInst, kErrMeta, kErrArgs, kErrMem, kErrUnsupported, kErrBootTimeout,
             kErrGpintTimeout, kErrVersion, kErrFault, kErrRingTimeout, kErrRingDead, kErrRetStatus, kErrReadback };
int parseFw(const uint8_t *f, uint32_t len, FwInfo *out);
const char *statusName(int s);

// ---- DMCUB address map (dmub_srv.c) and our VRAM windows (answer 023 P2) -------------------------------------------
constexpr uint32_t kCw3Base = 0x63000000, kCw4Base = 0x64000000, kCw5Base = 0x65000000, kCw6Base = 0x66000000;
constexpr uint32_t kRegion5Base = 0xA0000000;
constexpr uint32_t kRbCmdSize = 64;                       // DMUB_RB_CMD_SIZE
constexpr uint32_t kRbSize = kRbCmdSize * 128;           // DMUB_RB_SIZE = 0x2000
constexpr uint32_t kMailboxSize = 2 * kRbSize;           // inbox1 + outbox1
constexpr uint32_t kTraceEntryOffset = 16;               // TRACE_BUFFER_ENTRY_OFFSET
constexpr uint32_t kTopMask = 0x1FFFFFFF, kTopEnable = 0x80000000u;

constexpr uint64_t kDmubLo = 0x04800000ull, kDmubHi = 0x04C00000ull;     // [72, 76) MiB
constexpr uint64_t kCw3Off = 0x04800000ull, kCw3Max = 0x40000;           // VBIOS image
constexpr uint64_t kCw4Off = 0x04840000ull, kCw4Max = 0x10000;           // mailbox
constexpr uint64_t kCw5Off = 0x04850000ull, kCw5Max = 0x20000;           // trace buffer / outbox0
constexpr uint64_t kCw6Off = 0x04870000ull, kCw6Max = 0x10000;           // fw state
static_assert(kCw3Off == kDmubLo && kCw3Off + kCw3Max <= kCw4Off && kCw4Off + kCw4Max <= kCw5Off &&
              kCw5Off + kCw5Max <= kCw6Off && kCw6Off + kCw6Max <= kDmubHi, "DMUB windows inside [72, 76) MiB");
static_assert(kCw3Off % 256 == 0 && kCw4Off % 256 == 0 && kCw5Off % 256 == 0 && kCw6Off % 256 == 0, "256 B bases");
static_assert(kMailboxSize <= kCw4Max, "mailbox fits");

constexpr uint32_t align64(uint32_t v) { return (v + 63u) & ~63u; }

struct Window {
	uint64_t off;    // VRAM offset
	uint64_t mc;     // fbStart + off (programmed OFFSET / OFFSET_HIGH)
	uint32_t base;   // DMCUB address
	uint32_t size;   // bytes (64-aligned)
	uint32_t top() const { return base + size; }
};
struct Layout {
	Window cw3, cw4, cw5, cw6;
	bool ok;
};
// vbiosLen may be 0 (no image). fbStart = gmc.fb_start (MC of VRAM offset 0).
Layout makeLayout(uint64_t fbStart, uint32_t vbiosLen, const FwInfo &fw);

// ---- VRAM access -------------------------------------------------------------------------------------------------
struct MemIo {
	void *ctx;
	bool (*write)(void *ctx, uint64_t off, const void *src, uint32_t len);   // BAR0 + barrier + HDP flush
	bool (*read)(void *ctx, uint64_t off, void *dst, uint32_t len);          // MM_INDEX path (uncached)
	bool valid() const { return write && read; }
};

// ---- bring-up ----------------------------------------------------------------------------------------------------
struct FeatureCaps {   // struct dmub_feature_caps (14 bytes)
	uint8_t psr, fwAssistedMclkSwitchVer, reserved[4], subvpPsrSupport, geccEnable, replaySupported, replayReserved[3],
	    abmAuxBacklightSupport, lsdmaSupportInDmu;
};
static_assert(sizeof(FeatureCaps) == 14, "dmub_feature_caps");

struct Result {
	int status;            // kOk / kErr*
	const char *step;      // where it stopped
	bool resetBefore;      // DMCUB was enabled at entry and was halted (STOP_FW)
	bool released;         // reset_release done
	bool booted;           // SCRATCH0 dal_fw + mailbox_rdy
	bool versionOk, capsOk;
	bool resetAfter;       // failure path: dmub_dcn32_reset done
	uint32_t bootStatus, bootUs;
	uint32_t version;      // GPINT GET_FW_VERSION (SCRATCH7)
	uint32_t gpintUs;
	uint32_t capsHeader;   // reply header dword
	FeatureCaps caps;
	uint32_t ringUs, rptr, wptr;
	uint32_t intStatus;    // DMCUB_INTERRUPT_STATUS at the end
	uint32_t faultUndef, faultIfetch, faultDwrite;
	uint32_t writes;       // register writes issued
};

constexpr uint32_t kBootTimeoutUs = 100000;    // dm_dmub_hw_init: dmub_srv_wait_for_auto_load(100000)
constexpr uint32_t kGpintTimeoutUs = 100000;
constexpr uint32_t kRingTimeoutUs = 100000;
constexpr uint32_t kStopTimeoutUs = 100000;

// dm_dmub_hw_init: zero mailbox / trace / fw-state windows, copy the VBIOS into CW3, dmub_srv_hw_init (reset, windows,
// mailboxes, boot options, reset_release), wait for auto-load, GPINT version, QUERY_FEATURE_CAPS. On any failure after
// reset_release the DMCUB is reset again (resetAfter).
int bringUp(const RegIo &io, const dcn32::Regs &r, const MemIo &mem, const Layout &lay, const uint8_t *vbios,
            uint32_t vbiosLen, uint32_t expectVersion, Result *res);

// dmub_dcn32_reset (also used by stop()): STOP_FW if running, SOFT_RESET, ENABLE = 0, CW2..7 off, pointers zeroed.
void reset(const RegIo &io, const dcn32::Regs &r, uint32_t *writes, bool *halted);

// ---- INBOX1 command submit (task 024 Stage D) ----------------------------------------------------------------------
// dmub_srv_cmd_queue + dmub_srv_cmd_execute + dmub_srv_wait_for_idle for one 64-byte command (16 dwords, little
// endian), on the ring bringUp set up (CW4 = kCw4Off). The caller allow-lists the command first; this only moves it.
// Writes: the slot in VRAM (read back, as dmub_rb_flush_pending) and DMCUB_INBOX1_WPTR. Waits up to timeoutUs for
// RPTR == WPTR, polling every pollUs (the measured latency is a lower bound: polls x pollUs). A wait past timeoutUs is
// kErrRingTimeout (the caller latches dmub_dead and sends nothing more); a fault bit in DMCUB_INTERRUPT_STATUS after
// the command is kErrFault.
constexpr uint32_t kCmdDw = kRbCmdSize / 4;
constexpr uint32_t kSubmitTimeoutUs = 200000;   // task 024: any ring wait > 200 ms = dmub_dead
struct Submit {
	uint32_t us;            // measured wait (lower bound)
	uint32_t wptr, rptr;    // after the command
	uint32_t intStatus;
	uint32_t writes;        // register writes (1: WPTR)
};
int submit(const RegIo &io, const dcn32::Regs &r, const MemIo &mem, const uint32_t cmd[kCmdDw], uint32_t timeoutUs,
           uint32_t pollUs, Submit *out);

// Every register bringUp / reset may write (the kext allow-lists exactly these).
extern const dcn32::Reg kWriteSet[];
extern const unsigned kWriteSetCount;

}  // namespace dmub32
}  // namespace rdna3
