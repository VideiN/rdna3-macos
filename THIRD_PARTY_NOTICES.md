# Third-party notices

RDNA3Graphics reuses code from other projects under the licenses below. Each reused file keeps its SPDX line and
copyright notice and says what changed. Upstream Linux `amdgpu` (torvalds/linux 368c8aaaef5e) is the reference for
register values and sequences; no Linux source file is copied into this repository. The display (DCN 3.2) files listed
under "AMD Linux display code" below are ports of AMD's MIT-licensed Linux code and carry AMD's notice.

## Vermilion (MIT)

Source: the Vermilion project, `src/vermilion-boot` and `tools/phxctl` (MIT parts only).

| File in this repository | Taken from | Use |
|---|---|---|
| `kext/RDNA3Graphics/amd/vm_tables.hpp` | `src/vermilion-boot/PhxVmTables.h` | verbatim apart from the namespace and a header note |
| `kext/RDNA3Graphics/iokit/RDNA3UserVm.cpp` | `src/vermilion-boot/phx_vm.cpp`, `phx_queue.cpp` | adapted: VMID lending, TLB flush, retirement history; task 039: the client fence read directly through the BAR0 mapping (`queueFence`). Ours: the boot self-test, the lock-free view (`trackRetiredView`), the fallbacks and `amd/vram_write.hpp` |
| `kext/RDNA3Graphics/iokit/RDNA3UserClient.{hpp,cpp}` | `src/vermilion-boot/phx_client.cpp`, `phx_wait.cpp`, `phx_classes.cpp` | adapted: N48N user client selectors 0..8 |
| `kext/RDNA3Graphics/iokit/RDNA3UserClient.cpp` (`doSurfGpuMark`), `amd/rdna3_surfmark_abi.h` | `src/vermilion-boot/phx_client.cpp` (`doSurfGpuMark`, MIT) | adapted: task 038, selector 30 forwarded to `NMXAccel`'s `nvSurfVram` platform function (match the service once, keep it, send the mark, return its status). The escape struct is written in our own MIT header from its layout (eight 32-bit words and a 64-bit size, version 2, command `0xE3`, plane bit `0x80000000`); Vermilion's `nvrm_surfshare_abi.h` (PolyForm) is not included or copied. Ours: the plane check (only `0x80000000` / `0x80000001`), the counters and the host tests |
| `kext/RDNA3Graphics/amd/gpuvm.{hpp,cpp}` | `src/vermilion-boot/phx_vm.cpp`, `phx_queue.cpp` | adapted: PTE encodings, LRU, fence history |
| `kext/RDNA3Graphics/tools/fd3_shader.h` | `tools/phxctl/fd3_shader.h` | verbatim with a header note |
| `kext/RDNA3Graphics/tools/rdna3_submit_test.c` | `tools/phxctl/submit_test.c` | adapted test flow |
| `kext/RDNA3Graphics/tools/rdna3_ctx_stress.c` | `tools/phxctl/submit_test.c` (through `rdna3_submit_test.c`) | adapted test flow: task 033, the same HELLO / CTX / BOCREATE / GEMVA / WRITE_DATA / SUBMIT / WAITSEQ calls on 24 connections at once |
| `kext/RDNA3Graphics/tools/rdna3_hivram_test.c` | `tools/phxctl/submit_test.c` (through `rdna3_submit_test.c`), `tools/phxctl/fd3_shader.h` (the IB template) | adapted test flow: task 044, the same user-client calls. Ours: the copy shader, the placement / zero / pattern checks |
| `kext/RDNA3Graphics/iokit/RDNA3Graphics.hpp` (`kMaxVmCtx` 96), `iokit/RDNA3UserClient.cpp` (BO_CREATE VRAM → GTT spill), `amd/gpuvm.{hpp,cpp}` (`placeBo`, `gttFits`, `vmidBind`) | `src/vermilion-boot/phx_classes.cpp` (96 VM contexts, the `vmBind` VMID LRU), the `b70` visible-VRAM → GTT fallback | adapted: task 033 — the context count and the spill rule; the placement / budget helpers, the atomic GTT reservation, the counters and the host tests are ours |
| `kext/RDNA3Graphics/amd/dcn32_ddc.{hpp,cpp}` | `src/vermilion-boot/PhxDdc.h`, `PhxEdid.h`, `PhxDpcd.h` | adapted: DP AUX / DC_I2C / EDID / DPCD, VBIOS-driven connectors, upstream AUX init |
| `kext/RDNA3Graphics/amd/vbios_obj.hpp` | `src/vermilion-boot/PhxVbios.h` | adapted: ATOM display-object table parser, part number, UNIPHY0..3 rule |
| `kext/RDNA3Graphics/iokit/RDNA3FBSquatter.cpp` + its `Info.plist` personality | `src/vermilion-boot/phx_classes.cpp` (PhxFBSquatter), `src/vermilion-boot/Info.plist` | adapted: holds the `IOFramebuffer` match category on 1002:744c (score 30000) so IONDRVFramebuffer never starts; backs off on boot-args instead of the one-shot `phxfb-squat` NVRAM arming |
| `kext/RDNA3Graphics/amd/dcn32_dplink.{hpp,cpp}` | `src/vermilion-boot/PhxDpLink.h` | adapted: 8b/10b CR / EQ loop shape and the DMUB `DIG1_TRANSMITTER_CONTROL` v1_7 layout; the C3 PHY SRAM loader (`PhxC3Load.h`) is not used (task 024 relies on the firmware's own loader) |
| `kext/RDNA3Graphics/amd/dcn32_scanout.{hpp,cpp}`, `tools/test_dcn_so.inc` | `src/vermilion-boot/phx_p0_plan_1080p60.inc`, `phx_p0_plan_1080p144.inc`, `phx_s2_plan_1080p60.inc`, `PhxDpStream.h`, `PhxDpLink.h` (`streamPre` / `streamPost` / `disableStream`) | adapted: task 026 pipe-0 scanout — the DLG / TTU policy table and the closed-form DLG cross-check values (Linux register captures), the OTG / DPG / ODM bring-up order and masks, the DIG / DP stream sequence and FIFO reset handshake, and the plane-stage masks of the pipe-1 capture translated to pipe 0 |
| `kext/RDNA3Graphics/amd/dcn32_scanout.{hpp,cpp}` (`kWmValues`, `wmRegs`), `amd/smu13_pin.{hpp,cpp}`, `iokit/RDNA3SmuPin.cpp` | `tools/phxctl/wm144.sh` (`linux` mode), `uclk.sh` | adapted: task 026 Stage R — the DCHUBBUB watermark sets A..D (Linux DTN values for one display at a 50 MHz DCHUB refclk), their B, C, D, A write order and the stutter-off guard; the UCLK hard-minimum pin (main MP1 mailbox `SetHardMinByFreq`) |
| `kext/RDNA3Graphics/amd/gfx11_cg.{hpp,cpp}`, `amd/navi31_regs.hpp` (`kGfxCgRegDefs`, `kSdma1RegDefs`, SDMA1 layout), `iokit/RDNA3GfxCg.cpp`, `amd/sdma6.{hpp,cpp}` (`ctxEmpty`) | `tools/phxctl/gfx_cg.sh`, `sdma_idle.sh` | adapted: task 026 answer 5 (idle power) — the GFX clock-gating register values and order inside RLC safe mode (from a Linux register trace), and the SDMA1 empty-ring resume so the RLC sees both SDMA engines idle (`RLC_RLCS_SDMA_INT_STAT` 0x3) |
| `kext/RDNA3Graphics/amd/navi31_ids.hpp`, `amd/dcn32_scanout.{hpp,cpp}` (2-ppc DIG / DP values, `stageDet`), `amd/smu13_dal.{hpp,cpp}` | `src/vermilion-boot/phx_core.cpp` (PCI `model` by revision), `PhxDpLink.h` (two-pixels-per-clock DP stream values), `tools/phxctl/det.sh`, `hubp_dlg.sh`, its DAL-mailbox hazard notes (b76, `0x14`) | adapted: task 027 — the Navi31 revision → marketing-name map, the 2-ppc `DP_PIXEL_FORMAT` / FIFO / `VID_TIMING` values, the DET0 resize checks (CRB budget, CONFIG_ERROR, size / current), the 1080p144 `SURF0_TTU_CNTL0` / DLG cross-check values, and the DAL-mailbox hardening (pre-poll, dead latch, `0x14` never sent) |
| `kext/RDNA3Graphics/amd/gfx11_recover.{hpp,cpp}`, `tools/test_recover.cpp`, `iokit/RDNA3UserVm.cpp` (`uvmRecoverStall`), `tools/rdna3_recover_test.c` | `src/vermilion-boot/PhxRecover.h`, `PhxFaultDef.h`, `tools/phxctl/fd3_shader.h` | adapted: task 029 W4 — the per-VMID SQ_CMD kill (KILL / BROADCAST / CHECK_VMID), the 10 x 1 ms kill loop until the fence moves, the CNTL clear pulse, the fault-default-page gate and STATUS decode, re-based on our user VMIDs 1..7; the FD-3 probe flow of the live test |
| `kext/RDNA3Graphics/amd/dcn32_dpwatch.{hpp,cpp}`, `tools/test_dcn_watch.inc`, `iokit/RDNA3Dcn32.cpp` (`dpw*`) | `src/vermilion-boot/PhxDpWatch.h`, `PhxDpbFix.h` | adapted: task 029 D2 — the read-only DIG / DP / HPD watch registers and field bits, the STUCK rule (HPD >= 1 s, stream ENABLE 1 / STATUS 0 >= 500 ms), fifo-err episodes, and the stream re-enable with steer / DIG FIFO reset as allow-listed read-modify-writes, parameterised by the live connector |
| `kext/RDNA3Graphics/amd/dcn32_lowpower.{hpp,cpp}`, `amd/smu13_dal.{hpp,cpp}` (task 030 watermarks / FCLK switch), `amd/smu13.{hpp,cpp}` (`sendUnpin` / `sendRepin`), `iokit/RDNA3LowPower.cpp`, `tools/test_dcn_lowpower.inc` | `tools/phxctl/b15_boot.sh`, `dalwm.sh`, `uclk.sh`, `dal.sh` | adapted: task 030 — the b15 low-power recipe order (DET0 9, DAL watermarks table, ARB_DRAM_STATE stutter allow 0x1000, UCLK unpin, SetFclkSwitchAllow 1) and its mitigation (stutter forced off, switch disallowed, re-pin); re-pins to our Stage R boot pins and also unpins FCLK, which we pin |
| `kext/RDNA3Graphics/amd/vcn4.{hpp,cpp}`, `amd/mmhub3.{hpp,cpp}`, `iokit/RDNA3Vcn4.cpp`, `tools/rdna3_vcn_test.c` | `tools/phxctl/vcn_up.sh`, `vcn_m1_gen.py` (`vcn0_layout.txt`), `mmhub.c`, `submit_test.c` | adapted: task 031 — the VCN0 bring-up order (LOAD_IP_FW VCN, PowerUpVcn 0, POWER_STATUS anti-hang / PG mode, LOAD_IP_FW VCN0_RAM, ring setup), the 27-entry indirect SRAM list and area layout, the unified-ring frame (IB, FENCE, TRAP, END, NOP padding) and the MMHUB enable values; without Vermilion's ENG*_SEM accesses, its system-memory dummy page and its fixed GB_ADDR_CONFIG |
| `tools/autoboot/rdna3boot.sh`, `tools/autoboot/local.rdna3boot.plist`, `tools/autoboot/test_rdna3boot.sh` | `tools/phxctl/phxboot-navi31.sh` (the login-window guard `b21_on` / `b21_off`, the TERM-interruptible `nap`, the allow-list DENY entries, the arm order and the one-restart rule), `tools/phxctl/local.phxboot.plist.in` | adapted: task 028 unattended desktop bring-up — the SHOWFULLNAME save / set / restore around the one WindowServer restart (defaults first, the plist on disk when cfprefsd is gone), the `debug.phxagdc` → `nvaccel_iop` → `nvaccelfb` arm sequence with the AGDC read-back, and the env-overridable paths that let a shim harness test every path; the kill switches, the pending / failure markers (no reboot ever) and the verify window are ours, as is the task 032 clean session handoff rule (a WindowServer that exits with no new `.ips` and is respawned within 15 s, `iop_ok` advancing after it). Task 038: setting `debug.nvaccel_iop_vsync=1` after the arm follows phxboot (which turns it on once the panel is armed); gating it on `debug.phxfb_vbl_locked`, the switches and never failing are ours |

Not used in the kext, by design: the PolyForm-Noncommercial parts (`src/vermilion-accel`, `src/metal-plugin`,
`nvrm_surfshare_abi.h`) and the LGPL `src/translator`. They are referenced from `userland/` below, not copied.
Selector 21 (`BO_IMPORT_HOST`) in `RDNA3UserClient.cpp` follows the N48N ABI of `n48n_abi.h` and Mesa's RADV Darwin
winsys; its code is ours (MIT).

```
MIT License

Copyright (c) 2026 Vermilion contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## AMD Linux display code (MIT, `LICENSES/MIT-AMD.txt`)

Source: Linux `drivers/gpu/drm/amd` at torvalds/linux 368c8aaaef5e. These files port AMD's code or its register data; the
full AMD MIT notice is in `LICENSES/MIT-AMD.txt` (Copyright Advanced Micro Devices, Inc.).

| File in this repository | Ported from | Use |
|---|---|---|
| `kext/RDNA3Graphics/amd/dmub32.{hpp,cpp}` | `display/dmub/src/dmub_srv.c`, `dmub_dcn32.c`, `amdgpu_dm/amdgpu_dm_dmub.c` | DMCUB bring-up (PSP-loaded firmware only), GPINT, INBOX1 |
| `kext/RDNA3Graphics/amd/dcn32_regs.inc` (generated by `tools/gen_dcn32_regs.py`) | `include/asic_reg/dcn/dcn_3_2_0_offset.h` | register offsets of the DCN registers tasks 023 / 024 / 026 use (incl. `DPn_DP_*` and `DCIO_UNIPHYn_UNIPHY_MACRO_CNTL_RESERVED13`) |
| `kext/RDNA3Graphics/amd/dcn32.{hpp,cpp}` | `amdgpu_bios.c`, `nbio_v4_3.c`, `smuio_v13_0_6.c`, `dmub_dcn32.c` | ROM read sequence, DCN state survey |
| `kext/RDNA3Graphics/amd/dcn32_ddc.{hpp,cpp}`, `amd/vbios_obj.hpp` | `display/dc/dce/dce_aux.c`, `dce_i2c_hw.c`, `dcn32_dio_link_encoder.c`, `dc/bios/bios_parser2.c` | through Vermilion (above), plus the upstream AUX init values |
| `kext/RDNA3Graphics/amd/dcn32_dplink.{hpp,cpp}` | `display/dc/link/protocols/link_dp_training.c`, `link_dp_training_8b_10b.c`, `link_dp_phy.c`, `dc/dcn10/dcn10_link_encoder.c`, `dc/bios/command_table2.c`, `dmub/inc/dmub_cmd.h`, `include/atomfirmware.h` | task 024 train-only DP link check: lane-setting adjust, CR / EQ intervals, encoder configure / training-pattern / disable sequence, `DIG1_TRANSMITTER_CONTROL` v1_7 and `REG_WAIT` command layouts |
| `kext/RDNA3Graphics/amd/dcn32_scanout.{hpp,cpp}` | `display/dc/hwss/dcn32/dcn32_hwseq.c` (`dcn32_calculate_dccg_k1_k2_values`), `dcn20_hwseq.c`, `dcn10_hwseq.c`, `dc/dio/dcn32/dcn32_dio_stream_encoder.c`, `dc/dccg/dcn32/dcn32_dccg.c`, `include/asic_reg/dcn/dcn_3_2_0_sh_mask.h` | task 026 pipe-0 scanout: one-pixel-per-clock DP divider and DP_DTO, DP stream unblank / blank and FIFO reset, register field masks; the OTG / HUBP / DPP / MPC programming order through Vermilion (above) |
| `kext/RDNA3Graphics/amd/smu13_pin.{hpp,cpp}`, `amd/smu13.{hpp,cpp}` (Stage R messages), `amd/n48n_abi.h` (`RDNA3_SMU_M_*`) | `pm/swsmu/smu13/smu_v13_0.c` (`smu_v13_0_get_dpm_freq_by_index`, `smu_v13_0_get_dpm_level_count`, `smu_v13_0_set_hard_freq_limited_range`), `smu_v13_0_0_ppt.c` (`smu_v13_0_0_update_pcie_parameters`), `pm/swsmu/inc/smu_v13_0_0_pptable.h`, `pm/swsmu/inc/pmfw_if/smu13_driver_if_v13_0_0.h`, `smu_v13_0_0_ppsmc.h`, `display/dc/clk_mgr/dcn32/dcn32_clk_mgr.c` (`dcn32_update_clocks`), `dcn32_hubbub.c` | task 026 Stage R: message encodings, the PCIe-DPM-off override of every LCLK level, the COMBO_PPTABLE / `SmuMetrics_t` byte offsets (computed from the headers' layout), and the UCLK-min = max policy for a display that cannot take a p-state switch; the DCHUBBUB watermark register offsets |
| `kext/RDNA3Graphics/amd/vcn4.{hpp,cpp}`, `amd/mmhub3.{hpp,cpp}`, `amd/smu13.{hpp,cpp}` (`isVcnAllowed`), `iokit/RDNA3Vcn4.cpp`, `tools/rdna3_vcn_test.c`, `tools/test_vcn.cpp` | `amdgpu/vcn_v4_0.c` (`start_dpg_mode`, `mc_resume_dpg_mode`, `stop_dpg_mode`, `stop`), `amdgpu/amdgpu_vcn.{c,h}` (`SOC15_DPG_MODE_OFFSET`, fw_shared layout and flags, decode create / destroy messages, unified-queue IB header and checksum, `VCN_ENC_CMD_*`), `amdgpu/vcn_v2_0.c` (enc ring emit_ib / emit_fence / insert_end), `amdgpu/mmhub_v3_0.c` (system aperture, TLB, cache, identity aperture, VMID config, invalidation ranges), `amdgpu/gmc_v11_0.c` (`flush_gpu_tlb` MMIO REQ / ACK and the MMHUB private invalidation), `amdgpu/amdgpu_ucode.h` (`common_firmware_header`); headers `vcn_4_0_0_{offset,sh_mask}.h`, `mmhub_3_0_0_{offset,sh_mask}.h`, `psp_gfx_if.h`, `smu_v13_0_0_ppsmc.h` (vendored verbatim in `third_party/amdgpu-headers/`) | task 031: register offsets / field masks, the DPG SRAM and ring programming sequence, message / packet encodings and the MMHUB values (pin `368c8aaaef5e`) |
| `kext/RDNA3Graphics/amd/gfx11_cg.{hpp,cpp}`, `amd/sdma6.{hpp,cpp}`, `amd/navi31_regs.hpp` (`kGfxCgRegDefs`, `kSdma1RegDefs`), `tools/test_cg.cpp` | `amdgpu/gfx_v11_0.c` (`gfx_v11_0_update_gfx_clock_gating`, `gfx_v11_0_set_safe_mode` / `unset_safe_mode`), `amdgpu/sdma_v6_0.c` (`sdma_v6_0_gfx_resume_instance`, `sdma_v6_0_ctxempty_int_enable`), `include/asic_reg/gc/gc_11_0_0_offset.h` | task 026 answer 5: RLC safe-mode handshake, clock-gating sequence, SDMA1 queue resume, register offsets |
| `kext/RDNA3Graphics/amd/sdma6.{hpp,cpp}` (`buildConstFill`, `fillBatch`), `amd/gpuvm.{hpp,cpp}` (Hi-VRAM pool), `iokit/RDNA3UserVm.cpp` (`hiFill`, `uvmHiAlloc`) | `amdgpu/sdma_v6_0.c` (`sdma_v6_0_emit_fill_buffer`, `sdma_v6_0_buffer_funcs`: 4 MiB per fill), `include/uapi/drm/amdgpu_drm.h` (`NO_CPU_ACCESS` / `CPU_ACCESS_REQUIRED`) | task 044: the `CONST_FILL` packet (dword `FILLSIZE` as in Mesa `ac_emit_sdma_constant_fill`, MIT) and its per-packet limit. The allocator, the placement rule, the boot test and the page-table chunk pool are ours |
| `kext/RDNA3Graphics/amd/smu13_dal.{hpp,cpp}`, `amd/dcn32_scanout.{hpp,cpp}` (task 027: 2-ppc, DET0, QHD policies, `dml*` helpers, `ttuReason`), `iokit/RDNA3Dcn32.cpp` | `display/dc/clk_mgr/dcn32/dcn32_clk_mgr_smu_msg.c` (`dcn32_smu_send_msg_with_param`, `dcn32_smu_set_hard_min_by_freq`), `dc/clk_mgr/dcn32/dcn32_clk_mgr.c`, `dalsmc.h`, `dc/dml/dcn32/dcn32_fpu.c`, `dc/dml/dcn32/display_mode_vba_util_32.c`, `dc/dml/dcn32/display_rq_dlg_calc_32.c`, `dc/hwss/dcn32/dcn32_hwseq.c` (`enable_dp_dig_pixel_rate_div_policy`, K1 / K2), `dc/hubbub/dcn32/dcn32_hubbub.c` (`dcn32_program_det_size`, `dcn32_wait_for_det_apply`), `dc/dio/dcn32/dcn32_dio_stream_encoder.c`, `dc/dccg/dcn32/dcn32_dccg.c` (DENTIST DID table) | task 027 QHD 120 Hz: the DAL `SetHardMinByFreq` protocol and argument encoding, the DENTIST divider grid, the DML32 VUPDATE / VREADY / DST_AFTER_SCALER / deep-sleep formulas, the two-pixels-per-clock DP SST policy, the DET0 program-then-wait order, register field masks |
| `kext/RDNA3Graphics/amd/gfx11_recover.{hpp,cpp}`, `amd/dcn32_dpwatch.{hpp,cpp}`, `amd/smu13_dal.{hpp,cpp}` (task 029 `releaseBoth`) | `amdgpu/amdgpu_ring.c` (`amdgpu_ring_soft_recovery`), `amdgpu/amdgpu_job.c` (`amdgpu_job_timedout`: the timed-out job's `vmid` as the kill target), `amdgpu/gfx_v11_0.c` (`gfx_v11_0_ring_soft_recovery`), `amdgpu/gmc_v11_0.c` (`gmc_v11_0_process_interrupt`), `include/asic_reg/gc/gc_11_0_0_{offset,sh_mask}.h`, `dc/dio/dcn10/dcn10_stream_encoder.c` (`enc1_stream_encoder_dp_blank`), `dc/dio/dcn32/dcn32_dio_stream_encoder.c` (`enc32_stream_encoder_dp_unblank`, `enc32_reset_fifo`), `dcn_3_2_0_{offset,sh_mask}.h`, `dcn32_clk_mgr.c` (hard-minimum release to 0) | task 029: the soft-recovery SQ_CMD value and retry bound, the job-VMID target without a latched fault, the protection-fault status clear, the DP stream blank / FIFO reset / unblank order, register offsets and field masks |
| `kext/RDNA3Graphics/amd/smu13_dal.{hpp,cpp}` (task 030), `amd/dcn32_lowpower.{hpp,cpp}`, `amd/smu13.{hpp,cpp}` (`isUnpinAllowed`) | `dc/clk_mgr/dcn32/dcn32_clk_mgr.c` (`dcn32_notify_wm_ranges`, `dcn32_set_hard_min_memclk` / FCLK hard minimum 0), `dc/clk_mgr/dcn32/dcn32_clk_mgr_smu_msg.c`, `dc/dm/dalsmc.h` (message ids 0x05 / 0x06 / 0x08 / 0x11), `pm/swsmu/inc/pmfw_if/smu13_driver_if_v13_0_0.h` / `dcn32_smu13_driver_if.h` (`WatermarksExternal_t`, `TABLE_WATERMARKS` 2), `dc/dml/dcn32/dcn32_fpu.c` (watermark set rows / flags), `dc/hubbub/dcn32/dcn32_hubbub.c` (`ARB_DRAM_STATE_CNTL` allow-self-refresh bits), `dc/optc` / `dc/hubp` underflow status fields | task 030: the DAL message ids and argument meaning, the watermarks table layout (28 dwords: rows {WmSetting, Flags} and the high / low / TransferTableDram2Smu(2) order), the UCLK / FCLK hard-minimum 0 unpin, the stutter allow / force-off values and underflow sticky / clear bits |
| `kext/RDNA3Graphics/amd/dcn32_flip.{hpp,cpp}`, `iokit/RDNA3DcnFlip.cpp`, `amd/rdna3_fb_abi.h`, `tools/test_dcn_flip.inc`, `tools/rdna3_fb_read.c` (`--flip-test`) | `display/dc/hubp/dcn20/dcn20_hubp.c` (`hubp2_program_surface_flip_and_addr`: FLIP_TYPE, then the HIGH and LOW primary address halves, the LOW write arming the latch; `hubp2_is_flip_pending`: FLIP_PENDING or EARLIEST_INUSE != the requested address), `dc/optc/dcn10/dcn10_optc.c` (`optc1_get_position`, `optc1_get_crtc_scanoutpos`), headers `dcn_3_2_0_{offset,sh_mask}.h` | task 032: the HUBP0 A/B flip sequence and its pending test, the OTG0 position / vblank / frame-count fields of the VBL snapshot; the A/B layout in our 48 MiB slice, the refusal rules, the flip-home on teardown and the `rdna3-dcn-*` platform functions are ours. No code from Vermilion `phxfb.cpp` (PolyForm) |

## RedNavi and RX4Darwin (BSD-3-Clause) — method credit only, no code

The DP AUX defer / reply handling in `kext/RDNA3Graphics/amd/dcn32_ddc.cpp` (through Vermilion's `PhxDdc.h`) follows the
method of RedNavi's `auxTransfer` and RX4Darwin's `auxTransaction` (BSD-3-Clause). No code, table or text of either
project is in this repository; this is an acknowledgement, so their license text is not reproduced.

## nullarc (MIT, or at your option GPL-2.0-only)

`kext/RDNA3Graphics/amd/n48n_abi.h` is adapted from Vermilion `src/vermilion-boot/PhxNativeABI.h`, which derives
from nullarc. Under nullarc's terms it is MIT (below) or, at your option, GPL-2.0-only. Vermilion's changes and ours
are MIT.

```
MIT License

Copyright (c) 2026 luuumi-dev and the nullarc contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## Navi48 project (BSD-3-Clause)

The N48N user-client layouts and selector numbers in `kext/RDNA3Graphics/amd/n48n_abi.h` follow Cobalt64's
`navi48-bringup` `Navi48NativeABI.h`, so they are additionally under this license:

```
BSD 3-Clause License

Copyright (c) 2026 the Navi48 project
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

3. Neither the name of the copyright holder nor the names of its
   contributors may be used to endorse or promote products derived from
   this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## Mesa RADV Darwin patches (MIT, as Mesa)

`patches/mesa/0018`..`0027` (rdna3-macos, MIT) apply on top of Mesa `f5cb8ee0` plus Vermilion's
`patches/mesa/0001..0017`, which this repository references but does not copy. Those 17 patches are MIT, as Mesa:
`0001..0009` are Cobalt64's Navi48-MacOS RADV Darwin backend (`LICENSES/MIT-Cobalt64.txt`; the same work is in
`twhippp/7000-macos` `mesa-patches/`), `0010..0017` are Vermilion's (`LICENSES/MIT-Vermilion.txt`). The Mesa tree and
the built `libvulkan_radeon.dylib` are not committed. `kext/RDNA3Graphics/tools/rdna3_vk_test.c` uses only the Khronos
Vulkan headers from the Mesa tree at build time (Apache-2.0 OR MIT, not copied); so does `tools/vkvideo/` (MIT, written
from the codec specifications). `tools/vkvideo/xiphclip.c` opens an installed libaom / libvpx (BSD) at run time; nothing of
them is copied or distributed.

## Shader translator `libnvmtl_translate.dylib` (LGPL-3.0-or-later) — referenced, not copied

`userland/translator/` points at Vermilion (https://github.com/leolivm/vermilion.git, commit
`9f138ed265c7c6e2bee3f239e72534fa3d1e7482`) `src/translator`, changed by `userland/translator/patches/` (LGPL-3.0-or-later): the `metal2vulkan` core (NullMoth
`nvidia-macos-driver` tag `v2.6.5`; upstream https://github.com/steelbrain/metal2vulkan, Anees Iqbal) and the
`nvmtl_translate` wrapper with Vermilion's passes. It carries the LGPL 3.0 and GPL 3.0 texts shipped with that source
(`userland/translator/LICENSE`, `COPYING`; `LICENSES/LGPL-3.0-or-later.txt`, `LICENSES/GPL-3.0-only.txt`), a sha256
manifest of the 418 source files, and an MIT `build.sh`. The library is built from that source and only `dlopen`ed
(by `rdna3_msl_test` and the Metal plugin), never linked or committed; it can be rebuilt and replaced.

`kext/RDNA3Graphics/tools/rdna3_astc_test.mm` (MIT) includes Mesa's `src/util/texcompress_astc.cpp` (MIT, Philip Taylor and
AMD) from a Mesa tree at build time as its reference decoder. That file is not copied here.

## Video decoder `libphxdec_hevc.dylib`, `PhxVideoDecoder.bundle` (MIT)

`userland/video-decoder/` is adapted from Vermilion `src/video-decoder` (https://github.com/leolivm/vermilion.git, commit
`9f138ed265c7c6e2bee3f239e72534fa3d1e7482`), MIT, Copyright (c) 2026 Vermilion contributors (`LICENSES/MIT-Vermilion.txt`):
the VideoToolbox plug-in interface, the decoder, the static bundle, `stubreg.c` and the decode test. Ours (MIT): H.264 and
AV1, the decoding thread, the copy, the paths and switches, and the other tests.

## FFmpeg n7.1 (LGPL-2.1-or-later) — referenced, patched, not copied

`userland/video-decoder/build_ffmpeg.sh` builds `libavcodec_phx.61.dylib` and `libavutil_phx.59.dylib` from FFmpeg `n7.1`
(https://git.ffmpeg.org/ffmpeg.git, commit `b08d7969c550a804a59511c7b83f2dd8cc0499b8`), Copyright (c) the FFmpeg developers,
without GPL or nonfree parts. `patches/ffmpeg/0001` is Vermilion's and `0002` is ours, both LGPL-2.1-or-later
(`LICENSES/LGPL-2.1-or-later.txt`). The decoder links them as separate shared libraries, which can be rebuilt and replaced.

## Metal plugin `NVMTLDriver` (PolyForm-Noncommercial-1.0.0) — referenced, patched, not copied

Required Notice: Copyright (c) 2026 NullMoth Systems (https://nullmothsystems.com)

`userland/metal-plugin/` points at Vermilion `src/metal-plugin` (same commit): NullMoth Systems' NVIDIA Metal plugin
with Vermilion's changes, PolyForm-Noncommercial-1.0.0 (`LICENSES/PolyForm-Noncommercial-1.0.0.txt`,
`userland/metal-plugin/LICENSE.PolyForm-NC`). Noncommercial use only. `userland/metal-plugin/patches/0001..0016` are
rdna3-macos changes to that source (`NVMTL_RUNTIME_DIR`, a bundle-relative `libvulkan_radeon.dylib`, an RDNA3Graphics
GPU selects RADV, the system GPUCompiler `libLLVM.dylib` as the in-memory bitcode reader, GPU copy-out of unaligned
IOSurfaces, whole framebuffer-fetch draws in Safari's GPU process, no framebuffer fetch where the compiled shader
reads none, a command buffer that writes an IOSurface scheduled once its writes are in the pages; `libLLVM.dylib` is loaded at run
time from the dyld shared cache and is not redistributed) and are distributed under the same PolyForm Noncommercial license with the Required Notice. The
built bundle is not committed. `kext/RDNA3Graphics/tools/rdna3_msl_test.m` reproduces two of the plugin's conventions
(the 12-word `metal2vulkan_dispatch_region` push constant and SpecId 0..2 for the threadgroup size; the negative-height
viewport) from reading it; it copies no plugin code.

`kext/RDNA3Graphics/tools/rdna3_msl_test.m` also calls Apple's `libLLVM.dylib` (GPUCompiler.framework, in the macOS
dyld shared cache) through its public LLVM-C API at run time, and its `.metal` shaders are compiled by Apple's `metal`
(Xcode Metal Toolchain); neither is redistributed.

## Accelerator kext `VermilionAccel.kext` / `NMXAccel` (PolyForm-Noncommercial-1.0.0) — referenced, patched, not copied

Required Notice: Copyright (c) 2026 NullMoth Systems (https://nullmothsystems.com)

`userland/accel-kext/` points at Vermilion `src/vermilion-accel` (same commit `9f138ed265c7c6e2bee3f239e72534fa3d1e7482`):
NullMoth Systems' `IOGraphicsAccelerator2` subclass with Vermilion's AMD changes, PolyForm-Noncommercial-1.0.0
(`LICENSES/PolyForm-Noncommercial-1.0.0.txt`, `userland/accel-kext/LICENSE.PolyForm-NC`). Noncommercial use only. It
also includes four MIT headers of Vermilion `src/vermilion-boot` (`PhxDdc.h`, `PhxEdid.h`, `PhxGamma.h`,
`PhxSwitchABI.h`; MIT notice above). `userland/accel-kext/patches/0001..0009`, `0011`..`0017` are rdna3-macos changes
to that source (`0010` was withdrawn in task 028):
- the headless `Info.plist`;
- no `PhxDisplay` nub;
- `NMXHeadlessVram`, a VRAM / GPU-VA provider without a framebuffer (new `accel/nmx_headless.h`);
- `debug.nmxaccel_headless = 1`;
- the `'N48N'` proxy refused;
- under `NMX_FB` (0006..0010): the `PhxDisplay` nub again, `PhxAMDFB` on RDNA3Graphics' framebuffer slice with a
  synthetic "RDNA3 Virtual" EDID and no DCN access, `NMXHeadlessVram` kept as the VRAM provider,
  `debug.nmxaccel_headless = 0`;
- under `NMX_FB`, task 028 (0011, 0012): the mode RDNA3Graphics scans out (`rdna3-fb-active-*`) and the monitor's EDID
  (`rdna3-fb-edid`) instead of the fixed 1920×1080 virtual panel and its synthetic EDID (each falls back to them);
- under `NMX_FB`, task 032 (0013, 0014): the `'N48N'` proxy again, now of RDNA3Graphics (100 ms wait); `PhxAMDFB`'s
  head-0 VBL tick locked to OTG0 and an opt-in A/B flip, both through RDNA3Graphics' `rdna3-dcn-vbl-info` /
  `rdna3-dcn-flip` platform functions. 0014 adds `accel/rdna3_fb_abi.h`, a verbatim copy of our MIT
  `kext/RDNA3Graphics/amd/rdna3_fb_abi.h`; it stays MIT inside the patch;
- task 052 (0015): `NMXHeadlessVram` no longer asks for physically contiguous memory. 0015 adds `accel/nmx_segment.h`,
  ours and MIT, which `userland/accel-kext/tests/` (MIT) tests on the host;
- task 056 (0016): the mode change is sent inside IOGraphics' system and controller gates (no deadlock with
  WindowServer). 0016 adds `accel/nmx_gate_order.h`, ours and MIT, tested on the host like `nmx_segment.h`;
- task 060 (0017): `PhxAMDFB` puts buffer A back on HUBP0 after a flip to B never latched (owed state finished by the head 0
  VBL tick). 0017 adds `accel/nmx_flip_home.h`, ours and MIT, tested on the host like `nmx_segment.h`.

They are distributed under the same PolyForm Noncommercial license with the Required Notice. Built against
MacKernelSDK (acidanthera, `3f750085caa17ec3a7880f11c11bf4f48cd6a164`, BSD-3-Clause / APSL headers, not copied). The
built kext is not committed. `userland/accel-kext/install_qhd120_accel.sh` (task 028, MIT) and `install_v3_accel.sh` (task 032, MIT) only copy a
built bundle into `/Library/Extensions` (and, for v3, the built RADV dylib over its installed copies) and run `kmutil` /
`codesign`; they contain none of that code. `install_052.sh` (task 052, MIT) only copies the built v4 kext in. `install_radv_035.sh` (task 035, MIT) likewise only copies the built RADV
dylib over its installed copies and re-signs the NVMTLDriver bundle. `install_nvmtl_036.sh` (task 036, MIT) only copies the built
NVMTLDriver executable into the installed bundle and re-signs it; so does `install_nvmtl_037.sh` (task 037, MIT).

`kext/RDNA3Graphics/tools/kc_extract.py` (MIT, ours) reads Apple's kernel collections and the kext's own source to
check vtable layouts; it copies nothing. `kext/RDNA3Graphics/tools/metaltest.m` and `rdna3_metal3d_test.m` (MIT, ours)
use only Apple's public `<Metal/Metal.h>`. The Metal plugin's AIR reader spawns Apple's `air-opt` from the user's own
Xcode Metal Toolchain, installed in `/Library/GPUBundles/nvmtl/`; it is never redistributed.

Full license texts: [`LICENSES/`](LICENSES/) (summary in [`LICENSE`](LICENSE)).
