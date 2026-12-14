// SPDX-License-Identifier: (MIT OR GPL-2.0-only) AND BSD-3-Clause
/*
 * Copyright (c) 2026 luuumi-dev and the nullarc contributors (MIT, or at your option GPL-2.0-only)
 * Copyright (c) 2026 Vermilion contributors (MIT)
 * Copyright (c) 2026 the Navi48 project (BSD-3-Clause; user-client layouts after Cobalt64 navi48-bringup)
 *
 * RDNA3Graphics amd/n48n_abi.h: the selector 0..8 subset of Vermilion src/vermilion-boot/PhxNativeABI.h (see
 * THIRD_PARTY_NOTICES.md for the full license texts and attribution). Changes for RDNA3Graphics (task 018): only the
 * selectors 0..8, their structs and the amdgpu_drm.h values they use are kept; the scanout (9..14), host-import, surface
 * mark and debug selectors, the Phoenix register / PSP / SMU defines and Vermilion's VRAM layout (TMR at 96 MiB, page
 * tables at 164 MiB, ...) are dropped: RDNA3Graphics has its own layout (amd/cp_layout.hpp, amd/gpuvm.hpp).
 * The hardware VMID is no longer a constant (PHXN_VMID): HELLO / QUERYINFO report the client's bound VMID (1..7).
 * Plain C (also built into tools/rdna3_submit_test.c).
 *
 * Original header:
 * PhxNativeABI.h — the "N48N" user-client ABI (v1, selectors 0..8) as spoken by the Cobalt64 RADV Darwin
 * backend, for the Navi 31 bring-up kext (it began on the Phoenix Radeon 780M).
 *
 * Layouts and selector numbers follow Cobalt64 src/navi48-bringup/src/Navi48NativeABI.h
 * (BSD-3-Clause, (c) 2026 the Navi48 project); the AMDGPU_* values are those of Linux/Mesa
 * include/drm-uapi/amdgpu_drm.h (MIT). Only what selectors 0..8 need is here.
 *
 * Transport: IOServiceOpen(PhxBringup, task, PHXN_UC_TYPE), IOConnectCallMethod(selector, ...).
 * Scalar counts and struct sizes are checked exactly. CPU map of a BO: IOConnectMapMemory64(memoryType = handle).
 */
#ifndef RDNA3_N48N_ABI_H
#define RDNA3_N48N_ABI_H

#include <stdint.h>

#ifdef __cplusplus
#define N48N_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define N48N_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

#define PHXN_UC_TYPE      0x4E34384Eu   /* 'N48N' */
#define PHXN_ABI_VERSION  1u
#define PHXN_ABI_MINOR    12u           /* minor the RADV build expects in Hello / info.reserved[2] */
#define PHXN_HELLO_F_MINOR (1u << 8)
#define PHXN_MAX_IBS      64u
#define PHXN_MAX_BOS      4096u         /* handles 1..4095 */
#define PHXN_MAX_CTX      64u           /* ids 1..64 */
#define PHXN_FENCE_SLOTS  16u
#define PHXN_WAIT_CAP_NS  2000000000ull
#define PHXN_SEQ_LAST     0xFFFFFFFFFFFFFFFFull

enum {
    PHXN_SEL_HELLO     = 0,   /* in [0] ABI 1 [1] 0 | HELLO_F_MINOR   out [0] ver | minor << 16 [1] build [2] max IBs [3] VMID */
    PHXN_SEL_QUERYINFO = 1,   /* struct out: phxn_info (192 B) */
    PHXN_SEL_READREGS  = 2,   /* in [0] first dword [1] count 1..16 [2] 0xFFFFFFFF   struct out: count dwords (admin) */
    PHXN_SEL_BOCREATE  = 3,   /* struct in: phxn_gem_create_in   out [0] handle [1] size [2] domain [3] placement bits */
    PHXN_SEL_BOFREE    = 4,   /* in [0] handle */
    PHXN_SEL_GEMVA     = 5,   /* struct in: phxn_gem_va (MAP / UNMAP) */
    PHXN_SEL_CTX       = 6,   /* struct in / out: phxn_ctx */
    PHXN_SEL_SUBMIT    = 7,   /* struct in: phxn_cs_in + n x phxn_cs_ib   out [0] seqno */
    PHXN_SEL_WAITSEQ   = 8,   /* in [0] seqno (or SEQ_LAST) [1] timeout ns [2] 0   out [0] pending [1] retired [2] emitted */
    PHXN_SEL_BOIMPORTHOST = 21, /* in [0] host VA [1] size [2] flags 0 [3] GPU VA 0   out [0] handle [1] size [2] GPU VA 0
                                   [3] placement bits (HOST_IMPORT). Pins the caller's pages (task 021) */
    PHXN_SEL_SURFGPUMARK = 30, /* in [0] IOSurface id [1] plane (0x80000000 | pending)   out [0] status. WindowServer's
                                  completion marks, forwarded to NMXAccel (amd/rdna3_surfmark_abi.h, task 038) */
    /* rdna3-macos private extension, outside the N48N numbering (0..30 are N48N's; 22..26 = SCANX): */
    RDNA3_SEL_SMU_METRICS = 97, /* struct out: rdna3_smu_sample (RDNA3_SMU_SAMPLE_SIZE B). Administrator only, read-only:
                                 one TransferTableSmu2Dram(TABLE_SMU_METRICS) on the MP1 main mailbox, the raw SmuMetrics_t
                                 bytes, PCI PMCSR / IOPM states, the Stage R pins and the scanout status (task 026 R-f) */
    RDNA3_SEL_SCANOUT  = 98,  /* out [0] state (0 none, 1 live, 2 failed, 3 torn down) [1..13] OTG0 FRAME_COUNT, OTG0_CONTROL,
                                 ODM0 INPUT_GLOBAL_CONTROL, HUBP0 DCHUBP_CNTL, DPn VID_STREAM_CNTL, DIGn FIFO_CTRL0,
                                 OTG0_PIXEL_RATE_CNTL, DCN_VM_FAULT_STATUS, SURFACE_EARLIEST_INUSE, _HIGH, PRIMARY_SURFACE_ADDRESS,
                                 _HIGH, DPG0_CONTROL. Administrator only, register reads only (task 026) */
    RDNA3_SEL_FB_READ  = 99,  /* in [0] offset [1] length [2] user VA   out [0] bytes copied. Administrator only, read-only:
                                 copies [offset, offset + length) of the 48 MiB framebuffer slice (task 022) to the caller */
    RDNA3_SEL_DCN_FLIP = 100, /* in [0] action (0 vbl-info, 1 query, 2 flip to [1] = 0 A / 1 B, 3 prime B from A)
                                 struct out: rdna3_vbl_info (action 0) / rdna3_flip_req (amd/rdna3_fb_abi.h). Administrator
                                 only: the same calls PhxAMDFB makes through callPlatformFunction (task 032) */
};

/* RDNA3_SEL_SMU_METRICS (task 026 R-f). smu[] = SmuMetrics_t from Linux smu13_driver_if_v13_0_0.h (368c8aaaef5e,
 * driver-if 0x3D), byte offsets below (checked against the Linux header by tools/test_smu). */
#define RDNA3_SMU_METRICS_BYTES       248u   /* sizeof(SmuMetrics_t) = 244, rounded up to dwords */
#define RDNA3_SMU_M_CURR_CLOCK        0u     /* uint32_t[13], PPCLK order: GFX SOC UCLK FCLK DCLK0 VCLK0 DCLK1 VCLK1 DISP
                                                DPP DPREF DCF DTB (MHz) */
#define RDNA3_SMU_M_GFXCLK_TARGET     52u    /* uint16_t AverageGfxclkFrequencyTarget (task 036 --detail) */
#define RDNA3_SMU_M_GFXCLK_PREDS      54u    /* uint16_t AverageGfxclkFrequencyPreDs */
#define RDNA3_SMU_M_GFXCLK_POSTDS     56u    /* uint16_t AverageGfxclkFrequencyPostDs */
#define RDNA3_SMU_M_FCLK_POSTDS       60u    /* uint16_t AverageFclkFrequencyPostDs */
#define RDNA3_SMU_M_MEMCLK_PREDS      62u    /* uint16_t AverageMemclkFrequencyPreDs */
#define RDNA3_SMU_M_MEMCLK_POSTDS     64u    /* uint16_t AverageMemclkFrequencyPostDs */
#define RDNA3_SMU_M_PCIE_BUSY         74u    /* uint16_t PCIeBusy */
#define RDNA3_SMU_M_COUNTER           80u    /* uint32_t MetricsCounter */
#define RDNA3_SMU_M_GFX_ACTIVITY      104u   /* uint16_t AverageGfxActivity */
#define RDNA3_SMU_M_UCLK_ACTIVITY     106u   /* uint16_t AverageUclkActivity */
#define RDNA3_SMU_M_SOCKET_POWER      116u   /* uint16_t AverageSocketPower (W) */
#define RDNA3_SMU_M_BOARD_POWER       118u   /* uint16_t AverageTotalBoardPower (W) */
#define RDNA3_SMU_M_TEMPERATURE       120u   /* uint16_t[13] AvgTemperature: EDGE HOTSPOT HOTSPOT_G HOTSPOT_M MEM ... (C) */
#define RDNA3_SMU_M_PCIE_RATE         148u   /* uint8_t PcieRate */
#define RDNA3_SMU_M_PCIE_WIDTH        149u   /* uint8_t PcieWidth */
#define RDNA3_SMU_M_FAN_PWM           150u   /* uint8_t AvgFanPwm (%) */
#define RDNA3_SMU_M_FAN_RPM           152u   /* uint16_t AvgFanRpm */
#define RDNA3_SMU_M_THROTTLING        154u   /* uint8_t[22] ThrottlingPercentage, THROTTLER_*_BIT order: 0 TEMP_EDGE 1 TEMP_HOTSPOT
                                                2 HOTSPOT_G 3 HOTSPOT_M 4 MEM 5 VR_GFX 6 VR_MEM0 7 VR_MEM1 8 VR_SOC 9 VR_U
                                                10 LIQUID0 11 LIQUID1 12 PLX 13 TDC_GFX 14 TDC_SOC 15 TDC_U 16 PPT0 17 PPT1
                                                18 PPT2 19 PPT3 20 FIT 21 GFX_APCC_PLUS */
#define RDNA3_SMU_M_VMAX_THROTTLING   176u   /* uint8_t VmaxThrottlingPercentage */
#define RDNA3_SMU_M_D3HOT_ENTRY       180u   /* uint32_t[4] D3HotEntryCountPerMode (BACO MSR BAMACO ULPS) */
#define RDNA3_SMU_M_D3HOT_EXIT        196u   /* uint32_t[4] D3HotExitCountPerMode */
#define RDNA3_SMU_SAMPLE_VERSION      1u
#define RDNA3_SMU_PIN_UCLK            (1u << 0)   /* rdna3_smu_sample.pin bits: R-a UCLK hard min = max sent OK */
#define RDNA3_SMU_PIN_FCLK            (1u << 1)   /* R-a FCLK */
#define RDNA3_SMU_PIN_PCIE            (1u << 2)   /* R-b every LCLK level overridden to one gen / width */
#define RDNA3_SMU_PIN_SKIPPED         (1u << 3)   /* -rdna3-nosmupin */
struct rdna3_smu_sample {
    uint32_t version;          /* RDNA3_SMU_SAMPLE_VERSION; struct size RDNA3_SMU_SAMPLE_SIZE (416 B) */
    int32_t  status;           /* smu13 status of the TransferTableSmu2Dram (0 = ok; smu[] valid only then) */
    uint32_t resp;             /* MP1 RESP */
    uint32_t poll_us;
    uint64_t uptime_us;        /* kext monotonic clock */
    uint8_t  smu[RDNA3_SMU_METRICS_BYTES];
    uint32_t pmcsr;            /* PCI PM capability PMCSR as the guest sees it (bits 1:0 = D-state), 0xFFFFFFFF = none */
    uint32_t pci_pm_state;     /* IOPCIDevice getPowerState() */
    uint32_t drv_pm_state;     /* RDNA3Graphics getPowerState() */
    uint32_t pin;              /* RDNA3_SMU_PIN_* */
    uint32_t uclk_pin_mhz, fclk_pin_mhz;
    uint32_t pcie_gen, pcie_lanes;   /* the R-b frozen level (PPTable encoding: gen 0..3, lanes 1..6) */
    uint64_t scan[14];         /* RDNA3_SEL_SCANOUT's outputs, sampled in the same call */
};
#define RDNA3_SMU_SAMPLE_SIZE 416u
N48N_STATIC_ASSERT(sizeof(struct rdna3_smu_sample) == RDNA3_SMU_SAMPLE_SIZE, "smu sample is 416 B");

/* n48n_info.flags */
#define PHXN_INFO_HUNG         (1u << 0)
#define PHXN_INFO_S1B_POSITIVE (1u << 1)
#define PHXN_INFO_NATIVE_BOOT  (1u << 2)
#define PHXN_INFO_VCN          (1u << 3)   /* task 031: VCN0 unified ring up (-rdna3-vcn); SUBMIT ip_type 7 accepted */

/* BoCreate scalar out [3] */
#define PHXN_PLACED_CPU_MAPPABLE (1u << 0)
#define PHXN_PLACED_ZEROED       (1u << 1)
#define PHXN_PLACED_HI_POOL      (1u << 2)
#define PHXN_PLACED_HOST_IMPORT  (1u << 3)

#define PHXN_CS_HAS_FENCE (1u << 0)

/* amdgpu_drm.h values */
#define PHX_AMDGPU_GEM_DOMAIN_GTT  0x2u
#define PHX_AMDGPU_GEM_DOMAIN_VRAM 0x4u
#define PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED (1u << 0)
#define PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS       (1u << 1)
#define PHX_AMDGPU_GEM_CREATE_CP_MQD_GFX9         (1u << 8)
#define PHX_AMDGPU_GEM_CREATE_ENCRYPTED           (1u << 10)
#define PHX_AMDGPU_GEM_CREATE_PREEMPTIBLE         (1u << 11)
#define PHX_AMDGPU_VA_OP_MAP     1u
#define PHX_AMDGPU_VA_OP_UNMAP   2u
#define PHX_AMDGPU_VA_OP_CLEAR   3u
#define PHX_AMDGPU_VA_OP_REPLACE 4u
#define PHX_AMDGPU_VM_PAGE_READABLE   (1u << 1)
#define PHX_AMDGPU_VM_PAGE_WRITEABLE  (1u << 2)
#define PHX_AMDGPU_VM_PAGE_EXECUTABLE (1u << 3)
#define PHX_AMDGPU_VM_PAGE_PRT        (1u << 4)
#define PHX_AMDGPU_CTX_OP_ALLOC_CTX    1u
#define PHX_AMDGPU_CTX_OP_FREE_CTX     2u
#define PHX_AMDGPU_CTX_OP_QUERY_STATE2 4u
#define PHX_AMDGPU_HW_IP_GFX 0u
#define PHX_AMDGPU_HW_IP_COMPUTE 1u
#define PHX_AMDGPU_HW_IP_VCN_ENC 7u   /* task 031: VCN 4.0 unified queue (decode / encode IBs), ip_instance 0, ring 0 */
#define PHX_AMDGPU_IB_FLAG_CE                     (1u << 0)
#define PHX_AMDGPU_IB_FLAG_PREAMBLE               (1u << 1)
#define PHX_AMDGPU_IB_FLAG_PREEMPT                (1u << 2)
#define PHX_AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE   (1u << 3)
#define PHX_AMDGPU_IB_FLAG_RESET_GDS_MAX_WAVE_ID  (1u << 4)
#define PHX_AMDGPU_IB_FLAGS_SECURE                (1u << 5)
#define PHX_AMDGPU_IB_FLAG_EMIT_MEM_SYNC          (1u << 6)

struct phxn_gem_create_in { uint64_t bo_size, alignment, domains, domain_flags; };

struct phxn_gem_va {
    uint32_t handle, _pad, operation, flags;
    uint64_t va_address, offset_in_bo, map_size;
    uint64_t vm_timeline_point;
    uint32_t vm_timeline_syncobj_out, num_syncobj_handles;
    uint64_t input_fence_syncobj_handles;
};

struct phxn_ctx { uint32_t op, flags, ctx_id; int32_t priority; };

struct phxn_cs_ib { uint32_t _pad, flags; uint64_t va_start; uint32_t ib_bytes, ip_type, ip_instance, ring; };

struct phxn_cs_in {
    uint32_t abi, ctx_id, num_ibs, flags;
    uint32_t fence_handle, fence_offset;
    uint64_t reserved;
};

struct phxn_info {
    uint32_t abi_version, kext_build, flags, vmid;
    uint32_t gb_addr_config, gc_version, ring_size_dw, max_ibs;
    uint64_t vram_vis_total, vram_vis_free;
    uint64_t vram_hi_total, vram_hi_free;
    uint64_t gtt_cap, gtt_used, gtt_max_bo;
    uint64_t pt_cap, pt_used;
    uint64_t seq_emitted, seq_retired;
    uint64_t va_low_first, va_low_last;
    uint64_t va_high_first, va_high_last;
    uint32_t max_bos, fence_slots;
    uint32_t reserved[8];
};

N48N_STATIC_ASSERT(sizeof(struct phxn_gem_create_in) == 32, "gem_create_in is 32 B");
N48N_STATIC_ASSERT(sizeof(struct phxn_gem_va) == 64, "gem_va is 64 B");
N48N_STATIC_ASSERT(sizeof(struct phxn_ctx) == 16, "ctx is 16 B");
N48N_STATIC_ASSERT(sizeof(struct phxn_cs_ib) == 32, "cs_ib is 32 B");
N48N_STATIC_ASSERT(sizeof(struct phxn_cs_in) == 32, "cs_in is 32 B");
N48N_STATIC_ASSERT(sizeof(struct phxn_info) == 192, "info is 192 B");

#endif /* RDNA3_N48N_ABI_H */
