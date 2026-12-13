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

// golden-dump/amdgpu_firmware_info.txt
constexpr uint32_t kGoldenSdma = 0x1b, kGoldenPfp = 0xa50, kGoldenMe = 0x9a6, kGoldenMec = 0xa78, kGoldenMes = 0x86,
                   kGoldenMesKiq = 0x104, kGoldenImu = 0x0b1f4b00, kGoldenRlc = 0x80, kGoldenRlcp = 0x19,
                   kGoldenRlcv = 0x22;

constexpr uint16_t kPciVendorAmd   = 0x1002;
constexpr uint16_t kPciDeviceNavi31 = 0x744C;

}  // namespace regs
}  // namespace rdna3
