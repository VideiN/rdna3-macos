// SPDX-License-Identifier: MIT
// RDNA3Graphics — the minimum Navi 31 register set for Phase 1.0, all verified against Linux upstream
// (torvalds/linux 368c8aaaef5e; see third_party/amdgpu-headers/README.md). All offsets are DWORD offsets
// into BAR5 (the MMIO register BAR); byte offset = dword * 4.
#pragma once

#include <stdint.h>

namespace rdna3 {
namespace regs {

// amdgpu_discovery.c: "These registers are consistent across all the SOCs"
//   #define mmRCC_CONFIG_MEMSIZE 0xde3   -> VRAM size in MiB (RREG32, before IP discovery is known)
//   #define mmMM_INDEX    0x0
//   #define mmMM_INDEX_HI 0x6
//   #define mmMM_DATA     0x1
//   #define mmMP0_SMN_C2PMSG_33 0x16061  -> bit 31 set once IFWI init has completed (polled up to 2 s)
//   #define mmDRIVER_SCRATCH_0/1/2 0x94/0x95/0x96 -> TMR offset lo/hi and size (fallback discovery location)
// Cross-check with nbio_4_3_0_offset.h (NBIF 4.3.0, hw_id 108):
//   regRCC_DEV0_EPF0_RCC_CONFIG_MEMSIZE = 0x00c3, BASE_IDX 2; golden-dump NBIF base_addr[2] = 0x00000D20
//     -> 0x0D20 + 0x00C3 = 0x0DE3  (== mmRCC_CONFIG_MEMSIZE)
//   regBIF_BX_PF0_MM_INDEX = 0x0000, regBIF_BX_PF0_MM_DATA = 0x0001, regBIF_BX_PF0_MM_INDEX_HI = 0x0006, BASE_IDX 0;
//     NBIF base_addr[0] = 0x00000000 -> 0x0 / 0x1 / 0x6
constexpr uint32_t kRccConfigMemsize = 0x0DE3;
constexpr uint32_t kMmIndex          = 0x0000;
constexpr uint32_t kMmData           = 0x0001;
constexpr uint32_t kMmIndexHi        = 0x0006;
constexpr uint32_t kMp0SmnC2pmsg33   = 0x16061;
constexpr uint32_t kDriverScratch0   = 0x0094;
constexpr uint32_t kDriverScratch1   = 0x0095;
constexpr uint32_t kDriverScratch2   = 0x0096;

// amdgpu_device_mm_access(): per dword
//   WREG32(mmMM_INDEX, (uint32_t)pos | 0x80000000);   // bit 31 selects the VRAM (framebuffer) aperture
//   if ((pos >> 31) != last_hi) WREG32(mmMM_INDEX_HI, pos >> 31);
//   value = RREG32(mmMM_DATA);
// pos and size must be 4-byte aligned. Linux serialises with adev->mmio_idx_lock.
constexpr uint32_t kMmIndexVramFlag = 0x80000000u;
constexpr unsigned kMmIndexHiShift  = 31;

// ---- Phase 1.1: indirect / SMN access ------------------------------------------------------------------------
// amdgpu_reg_access.c amdgpu_device_rreg(): if (reg * 4) < rmmio_size -> readl(rmmio + reg * 4),
//   else amdgpu_reg_pcie_rd32(adev, reg * 4)  (NOT MM_INDEX: MM_INDEX/MM_DATA is only used for VRAM, bit 31 = 1).
// soc21.c soc21_common_early_init(): adev->reg.pcie.rreg = amdgpu_device_indirect_rreg, which does
//   writel(addr, rmmio + pcie_index * 4); readl(rmmio + pcie_index * 4); r = readl(rmmio + pcie_data * 4);
// nbio_v4_3.c: pcie_index = SOC15_REG_OFFSET(NBIO, 0, regBIF_BX_PF0_RSMU_INDEX),
//              pcie_data  = SOC15_REG_OFFSET(NBIO, 0, regBIF_BX_PF0_RSMU_DATA)
// nbio_4_3_0_offset.h: regBIF_BX_PF0_RSMU_INDEX 0x0000 / RSMU_DATA 0x0001, BASE_IDX 1; NBIF base[1] = 0x14
//   (NBIO 4.3.0 has no regBIF_BX_PF0_PCIE_INDEX2/PCIE_DATA2.)
constexpr uint8_t  kNbifRsmuSeg       = 1;
constexpr uint32_t kRsmuIndexLocal    = 0x0000;
constexpr uint32_t kRsmuDataLocal     = 0x0001;
constexpr uint32_t kRsmuIndexExpected = 0x0014;  // golden NBIF base[1] 0x14 + 0
constexpr uint32_t kRsmuDataExpected  = 0x0015;

// smu_v13_0.c smu_v13_0_check_fw_status(): RREG32_PCIE(MP1_Public | (smnMP1_FIRMWARE_FLAGS & 0xffffffff))
// smu_v13_0.h: MP1_Public 0x03b00000, smnMP1_FIRMWARE_FLAGS 0x3010024
// mp_13_0_2_sh_mask.h: MP1_FIRMWARE_FLAGS__INTERRUPTS_ENABLED_MASK 0x1 (Linux: 1 = SMU firmware running)
constexpr uint32_t kSmnMp1FirmwareFlags = 0x03b00000u | 0x3010024u;  // = 0x03B10024
// mp_13_0_0_offset.h: regMP1_FIRMWARE_FLAGS 0xbee009, BASE_IDX 0 -> MP1 base[0] 0x16000 + 0xbee009 = 0xC04009,
// beyond the 1 MiB BAR5 (0x40000 dwords): amdgpu_device_rreg() reads it via pcie_rd32(0xC04009 * 4 = 0x3010024).
constexpr uint32_t kMp1FirmwareFlagsLocal = 0xbee009;

// ---- Phase 1.1: read-only probe set ---------------------------------------------------------------------------
// (hw_id, instance, BASE_IDX, local dword offset) from torvalds/linux 368c8aaaef5e drivers/gpu/drm/amd/include/asic_reg/:
//   gc/gc_11_0_0_offset.h, mmhub/mmhub_3_0_0_offset.h, mp/mp_13_0_0_offset.h, oss/osssys_6_0_0_offset.h,
//   dcn/dcn_3_2_0_offset.h, nbio/nbio_4_3_0_offset.h. IP <-> hw_id as Linux maps it (amdgpu_discovery.c hw_id_map):
//   SDMA 6.0 registers live in the GC block: sdma_v6_0.c sdma_v6_0_get_reg_offset() uses reg_offset[GC_HWIP][0][0|1]
//   and adds SDMA1_REG_OFFSET 0x600 (or SDMA1_HYP_DEC_REG_OFFSET 0x20 for 0x5880..0x589a) for instance 1, which is
//   what the SDMA1_* entries of gc_11_0_0_offset.h already encode. DCN registers use DCE_HWIP = DMU_HWID 271.
struct ProbeReg {
	const char *ip;
	const char *name;
	uint16_t hwId;
	uint8_t instance;
	uint8_t seg;       // BASE_IDX
	uint32_t local;    // reg* value
	uint32_t expectDword;  // final dword computed by hand from the golden dump (host test + kext self-check)
	const char *source;    // Linux user of the register
};

constexpr ProbeReg kProbeRegs[] = {
	{"NBIF", "RCC_CONFIG_MEMSIZE",                     108, 0, 2, 0x00c3, 0x00DE3, "nbio_v4_3_get_memsize"},
	{"GC",   "GRBM_STATUS",                             11, 0, 0, 0x0da4, 0x02004, "gc_11_0_0_offset.h"},
	{"GC",   "GRBM_STATUS2",                            11, 0, 0, 0x0da2, 0x02002, "gc_11_0_0_offset.h"},
	{"GC",   "CP_STAT",                                 11, 0, 0, 0x0f40, 0x021A0, "gc_11_0_0_offset.h"},
	{"GC",   "RLC_CNTL",                                11, 0, 1, 0x4c00, 0x0EC00, "gc_11_0_0_offset.h"},
	{"GC",   "GCMC_VM_FB_LOCATION_BASE",                11, 0, 0, 0x1678, 0x028D8, "gc_11_0_0_offset.h"},
	{"GC",   "GCMC_VM_FB_LOCATION_TOP",                 11, 0, 0, 0x1679, 0x028D9, "gc_11_0_0_offset.h"},
	{"MMHUB","MMMC_VM_FB_LOCATION_BASE",                34, 0, 0, 0x08ec, 0x1A8EC, "mmhub_3_0_0_offset.h"},
	{"MMHUB","MMMC_VM_FB_LOCATION_TOP",                 34, 0, 0, 0x08ed, 0x1A8ED, "mmhub_3_0_0_offset.h"},
	{"MMHUB","MMMC_VM_AGP_BASE",                        34, 0, 0, 0x08f0, 0x1A8F0, "mmhub_3_0_0_offset.h"},
	{"MMHUB","MMMC_VM_AGP_TOP",                         34, 0, 0, 0x08ee, 0x1A8EE, "mmhub_3_0_0_offset.h"},
	{"MMHUB","MMMC_VM_AGP_BOT",                         34, 0, 0, 0x08ef, 0x1A8EF, "mmhub_3_0_0_offset.h"},
	{"MP0",  "MP0_SMN_C2PMSG_33",                      255, 0, 0, 0x0061, 0x16061, "psp_v13_0 wait_for_bootloader (IFWI ready bit31)"},
	{"MP0",  "MP0_SMN_C2PMSG_35",                      255, 0, 0, 0x0063, 0x16063, "psp_v13_0 bootloader mailbox (ready bit31)"},
	{"MP0",  "MP0_SMN_C2PMSG_58",                      255, 0, 0, 0x007a, 0x1607A, "psp_v13_0: sos.fw_version"},
	{"MP0",  "MP0_SMN_C2PMSG_81",                      255, 0, 0, 0x0091, 0x16091, "psp_v13_0 is_sos_alive (!= 0)"},
	{"MP1",  "MP1_SMN_C2PMSG_66",                        1, 0, 0, 0x0282, 0x16282, "smu_v13_0 msg_reg"},
	{"MP1",  "MP1_SMN_C2PMSG_82",                        1, 0, 0, 0x0292, 0x16292, "smu_v13_0 arg_regs[0]"},
	{"MP1",  "MP1_SMN_C2PMSG_90",                        1, 0, 0, 0x029a, 0x1629A, "smu_v13_0 resp_reg"},
	{"OSSSYS","IH_RB_CNTL",                             40, 0, 0, 0x0080, 0x01120, "osssys_6_0_0_offset.h"},
	{"OSSSYS","IH_CNTL",                                40, 0, 0, 0x00c0, 0x01160, "osssys_6_0_0_offset.h"},
	{"SDMA0","SDMA0_F32_CNTL",                          11, 0, 1, 0x589a, 0x0F89A, "sdma_v6_0 (GC base[1], HYP_DEC range)"},
	{"SDMA0","SDMA0_QUEUE0_RB_CNTL",                    11, 0, 0, 0x0080, 0x012E0, "sdma_v6_0 (GC base[0])"},
	{"SDMA1","SDMA1_F32_CNTL",                          11, 0, 1, 0x58ba, 0x0F8BA, "sdma_v6_0 (GC base[1] + 0x20)"},
	{"SDMA1","SDMA1_QUEUE0_RB_CNTL",                    11, 0, 0, 0x0680, 0x018E0, "sdma_v6_0 (GC base[0] + 0x600)"},
	{"DCN",  "OTG0_OTG_CONTROL",                       271, 0, 2, 0x1b41, 0x05001, "dcn_3_2_0_offset.h"},
	{"DCN",  "OTG1_OTG_CONTROL",                       271, 0, 2, 0x1bc1, 0x05081, "dcn_3_2_0_offset.h"},
	{"DCN",  "OTG2_OTG_CONTROL",                       271, 0, 2, 0x1c41, 0x05101, "dcn_3_2_0_offset.h"},
	{"DCN",  "OTG3_OTG_CONTROL",                       271, 0, 2, 0x1cc1, 0x05181, "dcn_3_2_0_offset.h"},
	{"DCN",  "HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS", 271, 0, 2, 0x060a, 0x03ACA, "dcn_3_2_0_offset.h"},
	{"DCN",  "HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH", 271, 0, 2, 0x060b, 0x03ACB, "dcn_3_2_0_offset.h"},
	{"MP1",  "MP1_FIRMWARE_FLAGS",                       1, 0, 0, 0xbee009, 0xC04009, "smu_v13_0 check_fw_status (beyond BAR5 -> indirect)"},
};
constexpr unsigned kProbeRegCount = sizeof(kProbeRegs) / sizeof(kProbeRegs[0]);

// ---- Phase 2.0: register WRITES (SMU 13.0.0 mailbox, PSP 13.0.0 bootloader mailbox, HDP flush) ---------------
// Every dword below is resolved at runtime through IpRegTable and must equal the expected value computed by hand
// from the golden-dump bases, otherwise the write path stays disabled (the kext keeps a write allowlist).
// smu_v13_0.c smu_v13_0_set_smu_mailbox_registers() / smu_cmn.c __smu_msg_v1_send():
//   msg_reg = MP1 C2PMSG_66 (0x0282), arg_regs[0] = C2PMSG_82 (0x0292), resp_reg = C2PMSG_90 (0x029a), BASE_IDX 0
//   MP1 base[0] = 0x16000 -> 0x16282 / 0x16292 / 0x1629A (BAR5-direct)
constexpr uint32_t kMp1C2pmsg66Local = 0x0282, kMp1C2pmsg66Expected = 0x16282;
constexpr uint32_t kMp1C2pmsg82Local = 0x0292, kMp1C2pmsg82Expected = 0x16292;
constexpr uint32_t kMp1C2pmsg90Local = 0x029a, kMp1C2pmsg90Expected = 0x1629A;
// mp_13_0_0_offset.h (BASE_IDX 0), MP0 base[0] = 0x16000
constexpr uint32_t kMp0C2pmsg33Local = 0x0061, kMp0C2pmsg33Expected = 0x16061;
constexpr uint32_t kMp0C2pmsg35Local = 0x0063, kMp0C2pmsg35Expected = 0x16063;
constexpr uint32_t kMp0C2pmsg36Local = 0x0064, kMp0C2pmsg36Expected = 0x16064;
constexpr uint32_t kMp0C2pmsg58Local = 0x007a, kMp0C2pmsg58Expected = 0x1607A;
constexpr uint32_t kMp0C2pmsg81Local = 0x0091, kMp0C2pmsg81Expected = 0x16091;
// HDP flush: amdgpu_hdp.c amdgpu_hdp_generic_flush() writes 0 to (rmmio_remap.reg_offset + KFD_MMIO_REMAP_HDP_MEM_FLUSH_CNTL)
// and then reads nbio get_memsize() as the posting read. nbio_v4_3_set_reg_remap(): without the remapped MMIO hole the
// target is SOC15_REG_OFFSET(NBIO, 0, regBIF_BX_DEV0_EPF0_VF0_HDP_MEM_COHERENCY_FLUSH_CNTL) = the same 0x00f7/BASE_IDX 2
// as regBIF_BX_PF0_HDP_MEM_COHERENCY_FLUSH_CNTL (nbio_4_3_0_offset.h). NBIF base[2] 0xD20 + 0xF7 = 0xE17.
// Using the register itself avoids reprogramming BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL (nbio_v4_3_remap_hdp_registers).
constexpr uint8_t  kNbifHdpSeg = 2;
constexpr uint32_t kHdpMemCoherencyFlushCntlLocal = 0x00f7, kHdpMemCoherencyFlushCntlExpected = 0x0E17;
// mmhub_v3_0_get_fb_location(): (RREG32(regMMMC_VM_FB_LOCATION_BASE) & 0x00FFFFFF) << 24 = gmc.vram_start (MC address
// of VRAM offset 0). Golden (Linux dmesg / Phase 1.1 probe): 0x8000 -> 0x80_0000_0000.
constexpr uint32_t kMmhubFbLocationBaseDw = 0x1A8EC, kMmhubFbLocationTopDw = 0x1A8ED;
constexpr uint32_t kFbLocationMask = 0x00FFFFFFu;
constexpr uint64_t kExpectedVramStart = 0x8000000000ull;
// PSP firmware staging buffer (Linux: psp->fw_pri_bo, PSP_1_MEG size and alignment; VRAM domain when
// debug_use_vram_fw_buf / SR-IOV). We place it at VRAM offset 2 MiB (1 MiB and 2 MiB aligned) through BAR0.
constexpr uint64_t kPspFwBufVramOffset = 0x00200000ull;
constexpr uint32_t kPspFwBufSize = 0x00100000u;

// ---- Phase 2.1: PSP 13.0.0 KM ring registers (psp_v13_0_ring_create/stop/get_wptr/set_wptr, bare-metal branch) --
// mp_13_0_0_offset.h, BASE_IDX 0; MP0 base[0] = 0x16000:
//   C2PMSG_64 0x0080 -> 0x16080 (ring cmd/response), C2PMSG_67 0x0083 -> 0x16083 (KM wptr, DWORDs),
//   C2PMSG_69 0x0085 -> 0x16085 (ring MC lo), C2PMSG_70 0x0086 -> 0x16086 (ring MC hi), C2PMSG_71 0x0087 -> 0x16087 (size)
constexpr uint32_t kMp0C2pmsg64Local = 0x0080, kMp0C2pmsg64Expected = 0x16080;
constexpr uint32_t kMp0C2pmsg67Local = 0x0083, kMp0C2pmsg67Expected = 0x16083;
constexpr uint32_t kMp0C2pmsg69Local = 0x0085, kMp0C2pmsg69Expected = 0x16085;
constexpr uint32_t kMp0C2pmsg70Local = 0x0086, kMp0C2pmsg70Expected = 0x16086;
constexpr uint32_t kMp0C2pmsg71Local = 0x0087, kMp0C2pmsg71Expected = 0x16087;
// mmhub_v3_0_get_mc_fb_offset(): RREG32_SOC15(MMHUB, 0, regMMMC_VM_FB_OFFSET) << 24 = vm_manager.vram_base_offset
// (gmc_v11_0_vram_gtt_location, bare metal). mmhub_3_0_0_offset.h regMMMC_VM_FB_OFFSET 0x08d7, BASE_IDX 0;
// MMHUB base[0] 0x1A000 -> 0x1A8D7. Used for SETUP_TMR system_phy_addr (amdgpu_gmc_vram_mc2pa). Read only.
constexpr uint32_t kMmhubFbOffsetLocal = 0x08d7, kMmhubFbOffsetExpected = 0x1A8D7;

// VRAM layout (all inside the 1 GiB BAR0 window; Director answers 012 Q3 and 013 Q1/Q3):
//   [2 MiB, 3 MiB)            fw_pri (PSP_1_MEG)           kPspFwBufVramOffset
//   3 MiB / +4 KiB / +8 KiB   KM ring / cmd_resp / fence   (4 KiB each, PAGE aligned like amdgpu_bo_create_kernel)
//   [4 MiB, 5 MiB)            SMC ucode (fw_buf, PAGE aligned; payload 0x3fe00)
//   [5 MiB, 5 MiB + 256 KiB)  IH ring 0 (IH_RING_SIZE), wptr write-back dword at 5 MiB + 256 KiB  (Phase 2.2)
//   [6 MiB, 6 MiB + 64 KiB)   SMU driver table (SetDriverDramAddr; COMBO_PPTABLE lands here)   (Phase 2.3)
//   [6 MiB + 128 KiB, +0x19000) SMU tool table PMSTATUSLOG (SetToolsDramAddr, SMU13_TOOL_SIZE)  (Phase 2.3)
//   [8 MiB, 16 MiB)           non-PSP ucodes for PSP autoload, one PAGE-aligned slot each      (Phase 2.2)
//   [16 MiB, 64 MiB)          TMR (PSP_TMR_ALIGNMENT; size from LOAD_TOC, golden 0x1300000) -- never CPU-written
// CPU writes to VRAM are refused outside [kVramWriteLo, kVramWriteHi); kVramWriteHi is the TMR start.
constexpr uint64_t kPspRingVramOffset = 0x00300000ull;
constexpr uint64_t kPspCmdVramOffset = 0x00301000ull;
constexpr uint64_t kPspFenceVramOffset = 0x00302000ull;
constexpr uint64_t kSmcFwVramOffset = 0x00400000ull;
constexpr uint32_t kSmcFwMax = 0x00100000u;
constexpr uint64_t kIhRingVramOffset = 0x00500000ull;
constexpr uint32_t kIhRingSize = 256 * 1024;
constexpr uint64_t kIhWptrVramOffset = 0x00540000ull;
constexpr uint64_t kSmuDriverTableVramOffset = 0x00600000ull;
constexpr uint32_t kSmuDriverTableSize = 0x10000u;      // >= every SMU 13.0.0 table except PMSTATUSLOG (COMBO 0x4000)
// task 030: the DAL WatermarksExternal_t page (DALSMC SetDalDramAddrHigh / Low + TransferTableDram2Smu TABLE_WATERMARKS),
// in the free 64 KiB between the SMU driver table (SmuMetrics_t lands there) and the tool table
constexpr uint64_t kDalWmVramOffset = 0x00610000ull;
constexpr uint32_t kDalWmSize = 0x1000u;
constexpr uint64_t kSmuToolTableVramOffset = 0x00620000ull;
constexpr uint32_t kSmuToolTableSize = 0x19000u;        // SMU13_TOOL_SIZE
constexpr uint32_t kSmuComboPptableSize = 0x4000u;      // MP0_MP1_DATA_REGION_SIZE_COMBOPPTABLE
constexpr uint64_t kNpFwBufVramOffset = 0x00800000ull;
constexpr uint32_t kNpFwBufMax = 0x00800000u;
constexpr uint64_t kTmrVramOffset = 0x01000000ull;
constexpr uint32_t kTmrMax = 0x03000000u;
constexpr uint64_t kVramWriteLo = 0x00200000ull, kVramWriteHi = 0x01000000ull;
static_assert(kVramWriteHi <= kTmrVramOffset, "the CPU write window must end at or before the TMR");
static_assert(kSmcFwVramOffset + kSmcFwMax <= kIhRingVramOffset, "SMC slot / IH ring overlap");
static_assert(kIhRingVramOffset + kIhRingSize <= kIhWptrVramOffset, "IH ring / wptr overlap");
static_assert(kIhWptrVramOffset + 4 <= kSmuDriverTableVramOffset, "IH wptr / SMU driver table overlap");
static_assert(kSmuDriverTableVramOffset + kSmuDriverTableSize <= kSmuToolTableVramOffset, "SMU tables overlap");
static_assert(kSmuDriverTableVramOffset + kSmuDriverTableSize <= kDalWmVramOffset, "SMU driver table / DAL WM page overlap");
static_assert(kDalWmVramOffset + kDalWmSize <= kSmuToolTableVramOffset, "DAL WM page / SMU tool table overlap");
static_assert((kDalWmVramOffset & 0xfffu) == 0 && kDalWmSize == 0x1000u, "DAL WM page: one 4 KiB page");
static_assert(kDalWmVramOffset >= 0x00200000ull && kDalWmVramOffset + kDalWmSize <= 0x01000000ull,
              "DAL WM page outside [0, 2) MiB and the [16, 64) MiB TMR (inside the CPU write window)");
static_assert(kDalWmVramOffset + kDalWmSize <= 0x04000000ull || kDalWmVramOffset >= 0x05000000ull,
              "DAL WM page outside the [64, 80) MiB CP arena");
static_assert(kDalWmVramOffset + kDalWmSize <= 0x3D000000ull, "DAL WM page below the [976, 1024) MiB FB slice");
static_assert(kSmuToolTableVramOffset + kSmuToolTableSize <= kNpFwBufVramOffset, "SMU tool table / fw_buf overlap");
static_assert(kSmuComboPptableSize <= kSmuDriverTableSize, "COMBO_PPTABLE must fit the driver table");
static_assert((kSmuDriverTableVramOffset & 0xfff) == 0 && (kSmuToolTableVramOffset & 0xfff) == 0, "PAGE alignment");
static_assert(kIhWptrVramOffset + 4 <= kNpFwBufVramOffset, "IH wptr / fw_buf overlap");
static_assert(kNpFwBufVramOffset + kNpFwBufMax <= kTmrVramOffset, "fw_buf / TMR overlap");
// smu_v13_0_check_fw_status(): SMN MP1_Public | smnMP1_FIRMWARE_FLAGS (kSmnMp1FirmwareFlags above), bit 0.
constexpr uint32_t kGoldenSmuVersion = 0x004e8300u;     // amdgpu_firmware_info.txt SMC 78.131.0
constexpr uint32_t kGoldenSmuIfVersion = 0x00000040u;   // dmesg "smu fw if version = 0x00000040"
constexpr uint32_t kGoldenTmrSize = 0x01300000u;        // dmesg "reserve 0x1300000 ... for PSP TMR"

// ---- Phase 2.2: OSSSYS IH 6.0 (osssys_6_0_0_offset.h, BASE_IDX 0; golden OSSSYS base[0] = 0x10A0) ------------
struct RegDef {
	const char *name;
	uint16_t hwId;
	uint8_t seg;
	uint32_t local;
	uint32_t expectDword;
};
// order == ih6::Regs field order
constexpr RegDef kIhRegDefs[] = {
	{"IH_RB_CNTL", 40, 0, 0x0080, 0x1120},          {"IH_RB_BASE", 40, 0, 0x0081, 0x1121},
	{"IH_RB_BASE_HI", 40, 0, 0x0082, 0x1122},       {"IH_RB_RPTR", 40, 0, 0x0083, 0x1123},
	{"IH_RB_WPTR", 40, 0, 0x0084, 0x1124},          {"IH_RB_WPTR_ADDR_HI", 40, 0, 0x0085, 0x1125},
	{"IH_RB_WPTR_ADDR_LO", 40, 0, 0x0086, 0x1126},  {"IH_DOORBELL_RPTR", 40, 0, 0x0087, 0x1127},
	{"IH_CNTL", 40, 0, 0x00c0, 0x1160},             {"IH_CNTL2", 40, 0, 0x00c1, 0x1161},
	{"IH_RB_CNTL_RING1", 40, 0, 0x008c, 0x112C},    {"IH_STORM_CLIENT_LIST_CNTL", 40, 0, 0x00da, 0x117A},
	{"IH_INT_FLOOD_CNTL", 40, 0, 0x00d5, 0x1175},   {"IH_MSI_STORM_CTRL", 40, 0, 0x00f1, 0x1191},
};
constexpr unsigned kIhRegCount = sizeof(kIhRegDefs) / sizeof(kIhRegDefs[0]);
// IH_CNTL (0x00c0) is never written (ih_v6_0 does not touch it); everything else above is written by ih6::init/disable.
// Read only:
constexpr RegDef kIhChicken = {"IH_CHICKEN", 40, 0, 0x018d, 0x122D};
// nbio_4_3_0_offset.h regBIF_BX0_INTERRUPT_CNTL/CNTL2 0x00f1/0x00f2 BASE_IDX 2 (NBIF base[2] 0xD20). Linux
// nbio_v4_3_ih_control() writes them (dummy page, IH_DUMMY_RD_OVERRIDE 0 = "dummy read disabled with msi"); out of
// scope for 013 (Director answer Q4), published read-only.
constexpr RegDef kNbioInterruptCntl = {"BIF_BX0_INTERRUPT_CNTL", 108, 2, 0x00f1, 0x0E11};
constexpr RegDef kNbioInterruptCntl2 = {"BIF_BX0_INTERRUPT_CNTL2", 108, 2, 0x00f2, 0x0E12};
// mmhub_3_0_0_offset.h (BASE_IDX 0, MMHUB base[0] 0x1A000), order == ih6::ApertureRegs; read only
constexpr RegDef kMmhubApertureDefs[] = {
	{"MMMC_VM_FB_LOCATION_BASE", 34, 0, 0x08ec, 0x1A8EC},
	{"MMMC_VM_FB_LOCATION_TOP", 34, 0, 0x08ed, 0x1A8ED},
	{"MMMC_VM_AGP_BASE", 34, 0, 0x08f0, 0x1A8F0},
	{"MMMC_VM_AGP_BOT", 34, 0, 0x08ef, 0x1A8EF},
	{"MMMC_VM_AGP_TOP", 34, 0, 0x08ee, 0x1A8EE},
	{"MMMC_VM_SYSTEM_APERTURE_LOW_ADDR", 34, 0, 0x08f1, 0x1A8F1},
	{"MMMC_VM_SYSTEM_APERTURE_HIGH_ADDR", 34, 0, 0x08f2, 0x1A8F2},
	{"MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB", 34, 0, 0x08d8, 0x1A8D8},
	{"MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB", 34, 0, 0x08d9, 0x1A8D9},
	{"MMMC_VM_MX_L1_TLB_CNTL", 34, 0, 0x08f3, 0x1A8F3},
	{"MMVM_CONTEXT0_CNTL", 34, 0, 0x0740, 0x1A740},
	{"MMVM_L2_CNTL", 34, 0, 0x0700, 0x1A700},
};
constexpr unsigned kMmhubApertureCount = sizeof(kMmhubApertureDefs) / sizeof(kMmhubApertureDefs[0]);

// ---- Phase 2.2: post-bringup read-only probe (gc_11_0_0_offset.h; GC base[0] 0x1260, base[1] 0xA000) ------------
// gfx_v11_0_wait_for_rlc_autoload_complete(): done when CP_STAT == 0 and RLC_RLCS_BOOTLOAD_STATUS.BOOTLOAD_COMPLETE
// (bit 31) == 1 (GC 11.0.0 uses regRLC_RLCS_BOOTLOAD_STATUS, not the _gc_11_0_1 variant).
constexpr RegDef kPostProbeDefs[] = {
	{"GRBM_STATUS", 11, 0, 0x0da4, 0x2004},
	{"GRBM_STATUS2", 11, 0, 0x0da2, 0x2002},
	{"CP_STAT", 11, 0, 0x0f40, 0x21A0},
	{"RLC_CNTL", 11, 1, 0x4c00, 0xEC00},
	{"RLC_STAT", 11, 1, 0x4c04, 0xEC04},
	{"RLC_RLCS_BOOTLOAD_STATUS", 11, 1, 0x4e82, 0xEE82},
	{"GFX_IMU_SCRATCH_0", 11, 1, 0x4068, 0xE068},
	{"GCMC_VM_FB_LOCATION_BASE", 11, 0, 0x1678, 0x28D8},
	{"GCMC_VM_FB_LOCATION_TOP", 11, 0, 0x1679, 0x28D9},
	{"SDMA0_F32_CNTL", 11, 1, 0x589a, 0xF89A},
	{"SDMA0_QUEUE0_RB_CNTL", 11, 0, 0x0080, 0x12E0},
	{"SDMA0_STATUS_REG", 11, 0, 0x0025, 0x1285},
	{"SDMA1_F32_CNTL", 11, 1, 0x58ba, 0xF8BA},
	{"SDMA1_QUEUE0_RB_CNTL", 11, 0, 0x0680, 0x18E0},
	{"SDMA1_STATUS_REG", 11, 0, 0x0625, 0x1885},
	{"IH_RB_CNTL", 40, 0, 0x0080, 0x1120},
	{"IH_RB_RPTR", 40, 0, 0x0083, 0x1123},
	{"IH_RB_WPTR", 40, 0, 0x0084, 0x1124},
	{"IH_CNTL", 40, 0, 0x00c0, 0x1160},
};
constexpr unsigned kPostProbeCount = sizeof(kPostProbeDefs) / sizeof(kPostProbeDefs[0]);
constexpr unsigned kPpCpStat = 2, kPpBootloadStatus = 5;
constexpr uint32_t kBootloadComplete = 0x80000000u;   // RLC_RLCS_BOOTLOAD_STATUS__BOOTLOAD_COMPLETE_MASK
constexpr uint32_t kAutoloadPollMs = 2000;            // Director answer 013 Q2(a)
constexpr uint32_t kLateProbeMs = 10000;             // RDNA3PostProbeLate (task 014: GFXOFF disallowed -> GC stays up)
constexpr uint64_t kGoldenSmuFeatureMask = 0x0003ebb871ffffffull;   // golden amdgpu_pm_info "SMC Feature Mask" (idle)

// ---- Phase 2.4: GFXHUB 3.0 + SDMA 6.0 queue 0 (gc_11_0_0_offset.h; GC base[0] 0x1260, base[1] 0xA000) ----------
// order == gfxhub3::Regs. Written only when the aperture is not already covered (Director 016 Q1(a)):
// AGP_BASE/BOT/TOP, SYSTEM_APERTURE_LOW/HIGH, DEFAULT_ADDR_LSB/MSB, MX_L1_TLB_CNTL, GCVM_L2_CNTL..5. Rest read only.
constexpr RegDef kGfxhubRegDefs[] = {
	{"GCMC_VM_FB_LOCATION_BASE", 11, 0, 0x1678, 0x028D8},
	{"GCMC_VM_FB_LOCATION_TOP", 11, 0, 0x1679, 0x028D9},
	{"GCMC_VM_FB_OFFSET", 11, 0, 0x15a7, 0x02807},
	{"GCMC_VM_AGP_BASE", 11, 0, 0x167c, 0x028DC},
	{"GCMC_VM_AGP_BOT", 11, 0, 0x167b, 0x028DB},
	{"GCMC_VM_AGP_TOP", 11, 0, 0x167a, 0x028DA},
	{"GCMC_VM_SYSTEM_APERTURE_LOW_ADDR", 11, 0, 0x167d, 0x028DD},
	{"GCMC_VM_SYSTEM_APERTURE_HIGH_ADDR", 11, 0, 0x167e, 0x028DE},
	{"GCMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB", 11, 0, 0x15a8, 0x02808},
	{"GCMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB", 11, 0, 0x15a9, 0x02809},
	{"GCMC_VM_MX_L1_TLB_CNTL", 11, 0, 0x167f, 0x028DF},
	{"GCVM_L2_CNTL", 11, 0, 0x15bc, 0x0281C},
	{"GCVM_L2_CNTL2", 11, 0, 0x15bd, 0x0281D},
	{"GCVM_L2_CNTL3", 11, 0, 0x15be, 0x0281E},
	{"GCVM_L2_CNTL4", 11, 0, 0x15d4, 0x02834},
	{"GCVM_L2_CNTL5", 11, 0, 0x15da, 0x0283A},
	{"GCVM_CONTEXT0_CNTL", 11, 0, 0x1688, 0x028E8},
	{"GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32", 11, 0, 0x16f3, 0x02953},
	{"GCVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32", 11, 0, 0x16f4, 0x02954},
	{"GCVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32", 11, 0, 0x1713, 0x02973},
	{"GCVM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32", 11, 0, 0x1714, 0x02974},
	{"GCVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32", 11, 0, 0x1733, 0x02993},
	{"GCVM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32", 11, 0, 0x1734, 0x02994},
	{"GCVM_L2_PROTECTION_FAULT_CNTL", 11, 0, 0x15c4, 0x02824},
	{"GCVM_L2_PROTECTION_FAULT_CNTL2", 11, 0, 0x15c5, 0x02825},
	{"GCVM_L2_PROTECTION_FAULT_STATUS", 11, 0, 0x15c8, 0x02828},
	{"GCVM_L2_PROTECTION_FAULT_ADDR_LO32", 11, 0, 0x15c9, 0x02829},
	{"GCVM_L2_PROTECTION_FAULT_ADDR_HI32", 11, 0, 0x15ca, 0x0282A},
};
constexpr unsigned kGfxhubRegCount = sizeof(kGfxhubRegDefs) / sizeof(kGfxhubRegDefs[0]);
constexpr unsigned kGfxhubWritable[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
// order == sdma6::Regs. All written by sdma6::resume/submit/stop except STATUS_REG (read only).
constexpr RegDef kSdma0RegDefs[] = {
	{"SDMA0_QUEUE0_RB_CNTL", 11, 0, 0x0080, 0x012E0},
	{"SDMA0_QUEUE0_RB_BASE", 11, 0, 0x0081, 0x012E1},
	{"SDMA0_QUEUE0_RB_BASE_HI", 11, 0, 0x0082, 0x012E2},
	{"SDMA0_QUEUE0_RB_RPTR", 11, 0, 0x0083, 0x012E3},
	{"SDMA0_QUEUE0_RB_RPTR_HI", 11, 0, 0x0084, 0x012E4},
	{"SDMA0_QUEUE0_RB_WPTR", 11, 0, 0x0085, 0x012E5},
	{"SDMA0_QUEUE0_RB_WPTR_HI", 11, 0, 0x0086, 0x012E6},
	{"SDMA0_QUEUE0_RB_RPTR_ADDR_HI", 11, 0, 0x0088, 0x012E8},
	{"SDMA0_QUEUE0_RB_RPTR_ADDR_LO", 11, 0, 0x0089, 0x012E9},
	{"SDMA0_QUEUE0_RB_WPTR_POLL_ADDR_HI", 11, 0, 0x00b2, 0x01312},
	{"SDMA0_QUEUE0_RB_WPTR_POLL_ADDR_LO", 11, 0, 0x00b3, 0x01313},
	{"SDMA0_QUEUE0_IB_CNTL", 11, 0, 0x008a, 0x012EA},
	{"SDMA0_QUEUE0_DOORBELL", 11, 0, 0x0092, 0x012F2},
	{"SDMA0_QUEUE0_DOORBELL_OFFSET", 11, 0, 0x00ab, 0x0130B},
	{"SDMA0_QUEUE0_MINOR_PTR_UPDATE", 11, 0, 0x00b5, 0x01315},
	{"SDMA0_SEM_WAIT_FAIL_TIMER_CNTL", 11, 0, 0x0022, 0x01282},
	{"SDMA0_WATCHDOG_CNTL", 11, 0, 0x002e, 0x0128E},
	{"SDMA0_UTCL1_CNTL", 11, 0, 0x003c, 0x0129C},
	{"SDMA0_UTCL1_PAGE", 11, 0, 0x003f, 0x0129F},
	{"SDMA0_F32_CNTL", 11, 1, 0x589a, 0x0F89A},
	{"SDMA0_CNTL", 11, 0, 0x001c, 0x0127C},
	{"SDMA0_STATUS_REG", 11, 0, 0x0025, 0x01285},
};
constexpr unsigned kSdma0RegCount = sizeof(kSdma0RegDefs) / sizeof(kSdma0RegDefs[0]);
constexpr unsigned kSdma0ReadOnlyIdx = 21;   // SDMA0_STATUS_REG
// task 026 answer 5 R-CG1 (Vermilion sdma_idle.sh, MIT; Linux sdma_v6_0_gfx_resume): SDMA1 queue 0, same order as
// sdma6::Regs (gc_11_0_0_offset.h: SDMA1 = SDMA0 + 0x600 in GC base[0], F32_CNTL + 0x20 in GC base[1]).
constexpr RegDef kSdma1RegDefs[] = {
	{"SDMA1_QUEUE0_RB_CNTL", 11, 0, 0x0680, 0x018E0},
	{"SDMA1_QUEUE0_RB_BASE", 11, 0, 0x0681, 0x018E1},
	{"SDMA1_QUEUE0_RB_BASE_HI", 11, 0, 0x0682, 0x018E2},
	{"SDMA1_QUEUE0_RB_RPTR", 11, 0, 0x0683, 0x018E3},
	{"SDMA1_QUEUE0_RB_RPTR_HI", 11, 0, 0x0684, 0x018E4},
	{"SDMA1_QUEUE0_RB_WPTR", 11, 0, 0x0685, 0x018E5},
	{"SDMA1_QUEUE0_RB_WPTR_HI", 11, 0, 0x0686, 0x018E6},
	{"SDMA1_QUEUE0_RB_RPTR_ADDR_HI", 11, 0, 0x0688, 0x018E8},
	{"SDMA1_QUEUE0_RB_RPTR_ADDR_LO", 11, 0, 0x0689, 0x018E9},
	{"SDMA1_QUEUE0_RB_WPTR_POLL_ADDR_HI", 11, 0, 0x06b2, 0x01912},
	{"SDMA1_QUEUE0_RB_WPTR_POLL_ADDR_LO", 11, 0, 0x06b3, 0x01913},
	{"SDMA1_QUEUE0_IB_CNTL", 11, 0, 0x068a, 0x018EA},
	{"SDMA1_QUEUE0_DOORBELL", 11, 0, 0x0692, 0x018F2},
	{"SDMA1_QUEUE0_DOORBELL_OFFSET", 11, 0, 0x06ab, 0x0190B},
	{"SDMA1_QUEUE0_MINOR_PTR_UPDATE", 11, 0, 0x06b5, 0x01915},
	{"SDMA1_SEM_WAIT_FAIL_TIMER_CNTL", 11, 0, 0x0622, 0x01882},
	{"SDMA1_WATCHDOG_CNTL", 11, 0, 0x062e, 0x0188E},
	{"SDMA1_UTCL1_CNTL", 11, 0, 0x063c, 0x0189C},
	{"SDMA1_UTCL1_PAGE", 11, 0, 0x063f, 0x0189F},
	{"SDMA1_F32_CNTL", 11, 1, 0x58ba, 0x0F8BA},
	{"SDMA1_CNTL", 11, 0, 0x061c, 0x0187C},
	{"SDMA1_STATUS_REG", 11, 0, 0x0625, 0x01885},
};
constexpr unsigned kSdma1RegCount = sizeof(kSdma1RegDefs) / sizeof(kSdma1RegDefs[0]);
static_assert(kSdma1RegCount == kSdma0RegCount, "SDMA1 table mirrors SDMA0");
// SDMA1: empty 4 KiB ring, rptr write-back and wptr poll pages in the CP arena (cp_layout.hpp [64, 80) MiB, free
// between kSysDefaultPage and the DMUB windows); no work is ever queued, the engine only has to report idle.
constexpr uint64_t kSdma1RegionVramOffset = 0x04070000ull, kSdma1RegionEnd = 0x04080000ull;
constexpr uint64_t kSdma1RingVramOffset = 0x04070000ull;
constexpr uint32_t kSdma1RingSize = 0x1000u;
constexpr uint64_t kSdma1RptrWbVramOffset = 0x04071000ull;
constexpr uint64_t kSdma1WptrShadowVramOffset = 0x04072000ull;
// RLC_RLCS_SDMA_INT_STAT: 0x003 = both engines idle (sdma_idle.sh); a halted engine reads busy (0x300)
constexpr uint32_t kRlcSdmaIdleBoth = 0x00000003u;

// task 026 answer 5 R-CG2 (Linux gfx_v11_0_update_gfx_clock_gating; Vermilion gfx_cg.sh, MIT). Order == gfx11cg::Regs.
// Note: gfx_cg.sh labels 0x3049 "CP_INT_CNTL_RING0" and 0x306a "CP_INT_CNTL"; the header names are the reverse
// (both get the same |= 0x003c0000, so the result is identical).
constexpr RegDef kGfxCgRegDefs[] = {
	{"RLC_SAFE_MODE", 11, 1, 0x0980, 0x0A980},
	{"RLC_CGTT_MGCG_OVERRIDE", 11, 1, 0x4c48, 0x0EC48},
	{"RLC_CGCG_CGLS_CTRL", 11, 1, 0x4c49, 0x0EC49},
	{"CP_RB_WPTR_POLL_CNTL", 11, 0, 0x0f62, 0x021C2},
	{"CP_INT_CNTL_RING0", 11, 0, 0x1e0a, 0x0306A},
	{"CP_INT_CNTL", 11, 0, 0x1de9, 0x03049},
	{"SDMA0_RLC_CGCG_CTRL", 11, 0, 0x005c, 0x012BC},
	{"SDMA1_RLC_CGCG_CTRL", 11, 0, 0x065c, 0x018BC},
	{"RLC_RLCS_SDMA_INT_STAT", 11, 1, 0x4ef5, 0x0EEF5},
};
constexpr unsigned kGfxCgRegCount = sizeof(kGfxCgRegDefs) / sizeof(kGfxCgRegDefs[0]);
constexpr unsigned kGfxCgReadOnlyIdx = 8;   // RLC_RLCS_SDMA_INT_STAT

// VRAM layout (Director answer 016): SDMA0 region [0x700000, 0x740000)
constexpr uint64_t kSdmaRegionVramOffset = 0x00700000ull, kSdmaRegionEnd = 0x00740000ull;
constexpr uint64_t kSdmaRingVramOffset = 0x00700000ull;
constexpr uint32_t kSdmaRingSize = 0x10000u;
constexpr uint64_t kSdmaRptrWbVramOffset = 0x00710000ull;
constexpr uint64_t kSdmaFenceVramOffset = 0x00711000ull;
constexpr uint64_t kSdmaWptrShadowVramOffset = 0x00712000ull;
constexpr uint64_t kSdmaScratchVramOffset = 0x00713000ull;   // GFXHUB DEFAULT_ADDR page (only if programmed)
constexpr uint64_t kSdmaSrcVramOffset = 0x00720000ull, kSdmaDstVramOffset = 0x00730000ull;
constexpr uint32_t kSdmaBufSize = 0x10000u;
constexpr uint32_t kSdmaFenceNop = 0xCAFE0001u, kSdmaFenceCopy = 0xCAFE0002u;
constexpr uint32_t kSdmaTrapCtx = 0x0EEF0002u;               // 0xBEEF0002 & 0x0FFFFFFF (Director 016 Q4(a))
constexpr uint32_t kSdmaFenceTimeoutUs = 2000000, kSdmaTrapWaitMs = 100;
static_assert(kSmuToolTableVramOffset + kSmuToolTableSize <= kSdmaRegionVramOffset, "SMU tool table / SDMA overlap");
static_assert(kSdmaRegionEnd <= kNpFwBufVramOffset, "SDMA region / fw_buf overlap");
static_assert(kSdmaRingVramOffset + kSdmaRingSize <= kSdmaRptrWbVramOffset, "SDMA ring / rptr wb overlap");
static_assert(kSdmaScratchVramOffset + 0x1000 <= kSdmaSrcVramOffset, "SDMA scratch / src overlap");
static_assert(kSdmaSrcVramOffset + kSdmaBufSize <= kSdmaDstVramOffset, "SDMA src / dst overlap");
static_assert(kSdmaDstVramOffset + kSdmaBufSize <= kSdmaRegionEnd, "SDMA dst / region end");
static_assert(kSdmaRegionVramOffset >= kVramWriteLo && kSdmaRegionEnd <= kVramWriteHi, "SDMA region / CPU window");

// ---- Phase 2.5: RS64 CP + doorbells + MES 11 (gc_11_0_0_offset.h; GC base[0] 0x1260, base[1] 0xA000) ----------
// order == gfx11cp::Regs; the first 41 entries are written (gfx11cp::kWritableCount), the rest are read only.
constexpr RegDef kCpRegDefs[] = {
	{"GRBM_GFX_CNTL", 11, 1, 0x0900, 0x0A900},
	{"CP_ME_CNTL", 11, 1, 0x0803, 0x0A803},
	{"CP_MEC_RS64_CNTL", 11, 1, 0x2904, 0x0C904},
	{"CP_MES_CNTL", 11, 1, 0x2807, 0x0C807},
	{"CP_PFP_PRGRM_CNTR_START", 11, 0, 0x1e44, 0x030A4},
	{"CP_PFP_PRGRM_CNTR_START_HI", 11, 0, 0x1e59, 0x030B9},
	{"CP_ME_PRGRM_CNTR_START", 11, 0, 0x1e45, 0x030A5},
	{"CP_ME_PRGRM_CNTR_START_HI", 11, 0, 0x1e79, 0x030D9},
	{"CP_MEC_RS64_PRGRM_CNTR_START", 11, 1, 0x2900, 0x0C900},
	{"CP_MEC_RS64_PRGRM_CNTR_START_HI", 11, 1, 0x2938, 0x0C938},
	{"CP_MES_PRGRM_CNTR_START", 11, 1, 0x2800, 0x0C800},
	{"CP_MES_PRGRM_CNTR_START_HI", 11, 1, 0x289d, 0x0C89D},
	{"CP_INT_CNTL_RING0", 11, 0, 0x1e0a, 0x0306A},
	{"CP_RB_DOORBELL_RANGE_LOWER", 11, 0, 0x1dfa, 0x0305A},
	{"CP_RB_DOORBELL_RANGE_UPPER", 11, 0, 0x1dfb, 0x0305B},
	{"CP_MEC_DOORBELL_RANGE_LOWER", 11, 0, 0x1dfc, 0x0305C},
	{"CP_MEC_DOORBELL_RANGE_UPPER", 11, 0, 0x1dfd, 0x0305D},
	{"SH_MEM_CONFIG", 11, 1, 0x09e4, 0x0A9E4},
	{"RLC_CSIB_ADDR_LO", 11, 1, 0x0987, 0x0A987},
	{"RLC_CSIB_ADDR_HI", 11, 1, 0x0988, 0x0A988},
	{"RLC_CSIB_LENGTH", 11, 1, 0x0989, 0x0A989},
	{"RLC_SRM_CNTL", 11, 1, 0x4c80, 0x0EC80},
	{"RLC_CP_SCHEDULERS", 11, 1, 0x098a, 0x0A98A},
	{"SCRATCH_REG0", 11, 1, 0x2040, 0x0C040},
	{"SCRATCH_REG1", 11, 1, 0x2041, 0x0C041},
	{"CP_MAX_CONTEXT", 11, 0, 0x1e4e, 0x030AE},
	{"CP_DEVICE_ID", 11, 0, 0x1deb, 0x0304B},
	{"CP_HQD_VMID", 11, 0, 0x1fac, 0x0320C},
	{"CP_HQD_PQ_DOORBELL_CONTROL", 11, 0, 0x1fb8, 0x03218},
	{"CP_MQD_BASE_ADDR", 11, 0, 0x1fa9, 0x03209},
	{"CP_MQD_BASE_ADDR_HI", 11, 0, 0x1faa, 0x0320A},
	{"CP_MQD_CONTROL", 11, 0, 0x1fcb, 0x0322B},
	{"CP_HQD_PQ_BASE", 11, 0, 0x1fb1, 0x03211},
	{"CP_HQD_PQ_BASE_HI", 11, 0, 0x1fb2, 0x03212},
	{"CP_HQD_PQ_RPTR_REPORT_ADDR", 11, 0, 0x1fb4, 0x03214},
	{"CP_HQD_PQ_RPTR_REPORT_ADDR_HI", 11, 0, 0x1fb5, 0x03215},
	{"CP_HQD_PQ_CONTROL", 11, 0, 0x1fba, 0x0321A},
	{"CP_HQD_PQ_WPTR_POLL_ADDR", 11, 0, 0x1fb6, 0x03216},
	{"CP_HQD_PQ_WPTR_POLL_ADDR_HI", 11, 0, 0x1fb7, 0x03217},
	{"CP_HQD_PERSISTENT_STATE", 11, 0, 0x1fad, 0x0320D},
	{"CP_HQD_ACTIVE", 11, 0, 0x1fab, 0x0320B},
	// read only
	{"CP_STAT", 11, 0, 0x0f40, 0x021A0},
	{"RLC_STAT", 11, 1, 0x4c04, 0x0EC04},
	{"CP_HQD_PQ_RPTR", 11, 0, 0x1fb3, 0x03213},
	{"CP_HQD_PQ_WPTR_LO", 11, 0, 0x1fdf, 0x0323F},
	{"CP_HQD_PQ_WPTR_HI", 11, 0, 0x1fe0, 0x03240},
	{"CP_GFX_HQD_ACTIVE", 11, 0, 0x1e80, 0x030E0},
	{"CP_GFX_HQD_RPTR", 11, 0, 0x1e88, 0x030E8},
	{"CP_GFX_HQD_WPTR", 11, 0, 0x1e91, 0x030F1},
	{"CP_MES_GP3_LO", 11, 1, 0x2849, 0x0C849},
	{"CP_MES_INSTR_PNTR", 11, 1, 0x2813, 0x0C813},
	{"CP_MEC_RS64_INSTR_PNTR", 11, 1, 0x2908, 0x0C908},
	{"CP_ME_INSTR_PNTR", 11, 0, 0x0f46, 0x021A6},
	{"GRBM_STATUS", 11, 0, 0x0da4, 0x02004},
	{"CP_CPC_STATUS", 11, 0, 0x0e24, 0x02084},
	{"CP_CPF_STATUS", 11, 0, 0x0e27, 0x02087},
	{"GCVM_L2_PROTECTION_FAULT_STATUS", 11, 0, 0x15c8, 0x02828},
};
constexpr unsigned kCpRegCount = sizeof(kCpRegDefs) / sizeof(kCpRegDefs[0]);
constexpr unsigned kCpWritableCount = 41;
// PA_SC_TILE_STEERING_OVERRIDE (SET_CONTEXT_REG target in the CSB, never MMIO-written)
constexpr RegDef kCpTileSteering = {"PA_SC_TILE_STEERING_OVERRIDE", 11, 1, 0x00d7, 0x0A0D7};
// nbio_4_3_0_offset.h regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN 0x00c0 BASE_IDX 2 (NBIF base[2] 0xD20)
constexpr RegDef kNbioDoorbellAperEn = {"RCC_DEV0_EPF0_RCC_DOORBELL_APER_EN", 108, 2, 0x00c0, 0x0DE0};
// HUBPREQ0..3_DCSURF_PRIMARY_SURFACE_ADDRESS(_HIGH) (dcn_3_2_0_offset.h, BASE_IDX 2, DMU base[2] 0x34C0; HUBP
// instances 0x00dc dwords apart): read-only arena guard (Director answer 017 Q4)
constexpr RegDef kHubpSurfaceDefs[] = {
	{"HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS", 271, 2, 0x060a, 0x03ACA},
	{"HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH", 271, 2, 0x060b, 0x03ACB},
	{"HUBPREQ1_DCSURF_PRIMARY_SURFACE_ADDRESS", 271, 2, 0x06e6, 0x03BA6},
	{"HUBPREQ1_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH", 271, 2, 0x06e7, 0x03BA7},
	{"HUBPREQ2_DCSURF_PRIMARY_SURFACE_ADDRESS", 271, 2, 0x07c2, 0x03C82},
	{"HUBPREQ2_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH", 271, 2, 0x07c3, 0x03C83},
	{"HUBPREQ3_DCSURF_PRIMARY_SURFACE_ADDRESS", 271, 2, 0x089e, 0x03D5E},
	{"HUBPREQ3_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH", 271, 2, 0x089f, 0x03D5F},
};
constexpr unsigned kHubpSurfaceCount = sizeof(kHubpSurfaceDefs) / sizeof(kHubpSurfaceDefs[0]);

// ---- Phase 2.6 (task 018): GFXHUB user VM (gc_11_0_0_offset.h; GC base[0] 0x1260, base[1] 0xA000) ---------------
// Per-VMID GCVM_CONTEXTn_* and GCVM_INVALIDATE_ENGn_ADDR_RANGE_* come from gpuvm::vmidLocals() / engRangeLocal() and are
// resolved with the same golden check (local + golden GC base[0]). Order == the kext's vm register block.
constexpr RegDef kVmRegDefs[] = {
	// written (runtime, allowlisted)
	{"GCVM_INVALIDATE_ENG17_REQ", 11, 0, 0x16bc, 0x0291C},
	{"SH_MEM_BASES", 11, 1, 0x09e3, 0x0A9E3},
	// read only
	{"GCVM_INVALIDATE_ENG17_ACK", 11, 0, 0x16ce, 0x0292E},
	{"GCVM_L2_STATUS", 11, 0, 0x15bf, 0x0281F},
	{"GCVM_L2_PROTECTION_FAULT_ADDR_LO32", 11, 0, 0x15c9, 0x02829},
	{"GCVM_L2_PROTECTION_FAULT_ADDR_HI32", 11, 0, 0x15ca, 0x0282A},
	{"GCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32", 11, 0, 0x15cb, 0x0282B},
	{"GCVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32", 11, 0, 0x15cc, 0x0282C},
	{"CP_DEBUG", 11, 0, 0x1e1f, 0x0307F},
	{"GB_ADDR_CONFIG", 11, 0, 0x13de, 0x0263E},
	{"CP_ME1_PIPE0_INT_CNTL", 11, 0, 0x1e25, 0x03085},
};
constexpr unsigned kVmRegCount = sizeof(kVmRegDefs) / sizeof(kVmRegDefs[0]);
constexpr unsigned kVmWritableCount = 2;

// Phase 2.6 stall diagnostics (read only, never written; gc_11_0_0_offset.h). The last three are header-dump FIFOs
// read kDiagHeaderReads times each.
constexpr RegDef kDiagRegDefs[] = {
	{"CP_STAT", 11, 0, 0x0f40, 0x021A0},
	{"CP_BUSY_STAT", 11, 0, 0x0f3f, 0x0219F},
	{"CP_STALLED_STAT1", 11, 0, 0x0f3d, 0x0219D},
	{"CP_STALLED_STAT2", 11, 0, 0x0f3e, 0x0219E},
	{"CP_STALLED_STAT3", 11, 0, 0x0f3c, 0x0219C},
	{"CP_CPC_STATUS", 11, 0, 0x0e24, 0x02084},
	{"CP_CPC_BUSY_STAT", 11, 0, 0x0e25, 0x02085},
	{"CP_CPC_BUSY_STAT2", 11, 0, 0x0e2a, 0x0208A},
	{"CP_CPC_STALLED_STAT1", 11, 0, 0x0e26, 0x02086},
	{"CP_CPF_STATUS", 11, 0, 0x0e27, 0x02087},
	{"CP_CPF_BUSY_STAT", 11, 0, 0x0e28, 0x02088},
	{"CP_CPF_STALLED_STAT1", 11, 0, 0x0e29, 0x02089},
	{"GRBM_STATUS2", 11, 0, 0x0da2, 0x02002},
	{"CP_IB1_BASE_LO", 11, 1, 0x20cc, 0x0C0CC},
	{"CP_IB1_BASE_HI", 11, 1, 0x20cd, 0x0C0CD},
	{"CP_IB1_BUFSZ", 11, 1, 0x20ce, 0x0C0CE},
	{"CP_MEC_RS64_INSTR_PNTR", 11, 1, 0x2908, 0x0C908},
	{"CP_ME_INSTR_PNTR", 11, 0, 0x0f46, 0x021A6},
	{"CP_GFX_HQD_RPTR", 11, 0, 0x1e88, 0x030E8},
	{"CP_MEC_ME1_HEADER_DUMP", 11, 0, 0x0e2e, 0x0208E},
	{"CP_ME_HEADER_DUMP", 11, 0, 0x0f41, 0x021A1},
	{"CP_PFP_HEADER_DUMP", 11, 0, 0x0f42, 0x021A2},
};
constexpr unsigned kDiagRegCount = sizeof(kDiagRegDefs) / sizeof(kDiagRegDefs[0]);
constexpr unsigned kDiagHeaderDumps = 3, kDiagHeaderReads = 8;

// ---- Phase 3.1 (task 019) ----------------------------------------------------------------------------------------
// Read-only harvest / RB / TCC configuration, published in RDNA3UserVmInit on every boot to confirm the Mesa navi31_xtx
// entry (answer 019 item 2). Never written; GRBM_GFX_INDEX is only read to record which SE/SH the banked
// CC_GC_SHADER_ARRAY_CONFIG / GC_USER_SHADER_ARRAY_CONFIG values belong to. gc_11_0_0_offset.h.
constexpr RegDef kHarvestRegDefs[] = {
	{"GRBM_GFX_INDEX", 11, 1, 0x2200, 0x0C200},
	{"CC_GC_SHADER_ARRAY_CONFIG", 11, 0, 0x100f, 0x0226F},
	{"GC_USER_SHADER_ARRAY_CONFIG", 11, 1, 0x5b90, 0x0FB90},
	{"CC_RB_BACKEND_DISABLE", 11, 0, 0x13dd, 0x0263D},
	{"GC_USER_RB_BACKEND_DISABLE", 11, 1, 0x5b94, 0x0FB94},
	{"CGTS_TCC_DISABLE", 11, 1, 0x5006, 0x0F006},
	{"CGTS_USER_TCC_DISABLE", 11, 1, 0x5b96, 0x0FB96},
};
constexpr unsigned kHarvestRegCount = sizeof(kHarvestRegDefs) / sizeof(kHarvestRegDefs[0]);

// SMUIO 13.0.6 GOLDEN_TSC (smuio_13_0_6_offset.h, BASE_IDX 1; golden SMUIO base[1] 0x16A00): the 100 MHz counter
// gfx_v11_0_get_gpu_clock_counter reads and Mesa's AMDGPU_INFO_TIMESTAMP reads through ReadRegs (UPPER, LOWER).
// The only registers a non-privileged N48N client may read, strictly inside [UPPER, UPPER + 2).
constexpr RegDef kTscRegDefs[] = {
	{"GOLDEN_TSC_COUNT_UPPER", 4, 1, 0x002d, 0x16A2D},
	{"GOLDEN_TSC_COUNT_LOWER", 4, 1, 0x002e, 0x16A2E},
};
constexpr unsigned kTscRegCount = sizeof(kTscRegDefs) / sizeof(kTscRegDefs[0]);

// golden-dump/amdgpu_firmware_info.txt
constexpr uint32_t kGoldenSdma = 0x1b, kGoldenPfp = 0xa50, kGoldenMe = 0x9a6, kGoldenMec = 0xa78, kGoldenMes = 0x86,
                   kGoldenMesKiq = 0x104, kGoldenImu = 0x0b1f4b00, kGoldenRlc = 0x80, kGoldenRlcp = 0x19,
                   kGoldenRlcv = 0x22;

constexpr uint16_t kPciVendorAmd   = 0x1002;
constexpr uint16_t kPciDeviceNavi31 = 0x744C;

}  // namespace regs
}  // namespace rdna3
