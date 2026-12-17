# rdna3-macos

Native macOS Tahoe (`x86_64`) kernel driver, Metal/Vulkan acceleration stack, and DCN 3.2 physical DisplayPort scanout driver for **AMD Radeon RX 7900 XTX** (RDNA 3 / Navi 31, `gfx1100`, PCI `1002:744C`).

## Verified Target Environment

- **GPU**: Sapphire NITRO+ AMD Radeon RX 7900 XTX (`1002:744c`, `subsys 1da2:e471`, `rev c8`, 96 CU, 384-bit, 24 GiB)
- **Display**: Samsung Odyssey OLED G9 (`G93SC`) over DisplayPort (`HBR ×4` / `HBR2 ×4`)
- **Guest OS**: macOS Tahoe `26.7.3` (Darwin `25.6.0`, Build `25G342`, `x86_64`), OpenCore KVM/VFIO passthrough (`BAR0 = 1 GiB`)
- **Host OS**: Ubuntu `26.04.1 LTS` (Linux `7.0.0-48-generic`, KVM/QEMU + `vfio-pci`)

## Current Status (`RDNA3Graphics 0.16.3`, build 1603; staged, first boot pending)

- **Kernel driver (`kext/RDNA3Graphics/`, 100% MIT / BSD-3-Clause)**:
  - PCI BAR0/2/5 bring-up, IP Discovery (`61/61` instances verified against Linux golden dump), RSMU/SMN access
  - PSP 13.0.0 (`sOS`, KM ring, TOC, SMC FW, TMR, non-PSP IP FW autoload), SMU 13.0.0 (`78.131.0`), IH 6.0 MSI
  - SDMA 6.0 (SDMA0 copy/trap/fill + SDMA1 empty-ring idle), RS64 CP + Doorbells + MES 11.0 + KCQ0/KGQ0
  - 4-level GFXHUB GPUVM (96 VM contexts over hardware `VMID 1..7` with LRU steals; visible-VRAM BOs spill to a 2 GiB GTT budget when the 832 MiB pool is full) + `N48N` `IOUserClient` (selectors `0..8, 21, 30, 99, 100`, root-only telemetry selector `97`; selector `30` forwards WindowServer's GPU completion marks to `NMXAccel`, so its swap copy waits for the frame it shows)
  - Hi-VRAM: the 22 GiB above the 1 GiB BAR0 (`[1, 23) GiB`; the top 1 GiB is never touched) for BOs the CPU never maps (`NO_CPU_ACCESS`: Vulkan `DEVICE_LOCAL`, Metal private storage), 256 KiB granules, zeroed by SDMA0 `CONST_FILL` before every hand-out; switched on only after a boot fill / read-back test (`RDNA3HiVram` in ioreg), `-rdna3-nohivram` turns it off. One process can map up to 24 GiB, and a closed context gives its page tables back
  - Up to 8192 GPU mappings per process (1024 until `0.16.1`, which WindowServer reached: its new textures, app icons among them, stayed transparent), kept in address order so a submission looks its IBs up by binary search; `map_table_full`, `bo_table_full`, `maps_high_water` and `bos_high_water` in `RDNA3UserVm`
  - Submission path: user-queue ring / wptr writes go out write-combined with HDP flushes and no PCIe read-back (3 non-posted reads per submission instead of 524; `-rdna3-ringverify` restores the read-back), and fence polls read KCQ0 / KGQ0 fences straight through BAR0 without the GPU lock after a boot self-test (`fence_bar0_ok` in `RDNA3UserVmInit`; `-rdna3-nofencebar0` turns it off)
  - `gfx_v11_0` GFX clock gating + SMU UCLK/FCLK pin + Linux DCHUBBUB watermarks (`~68 W` pinned default) and opt-in `b15` low-power idle (`-rdna3-lowpower`: `DET0=9` + `DAL TABLE_WATERMARKS` + DRAM stutter + UCLK/FCLK unpin + `SetFclkSwitchAllow(1)` + 200 ms kernel underflow watchdog → **`18.2 W` @ 1080p60**, **`19.2 W` @ 2560×1440 120 Hz**, 0 RPM fan, 42°C hotspot, 0 underflows)
  - PCIe dead-link guard: the first all-ones read confirmed by `RCC_CONFIG_MEMSIZE` latches for the boot, after which no register, doorbell or VRAM access by the driver reaches the device (`RDNA3LinkDead` in ioreg); checked before every bring-up stage
  - PCIe link frozen at its top level (Gen4 ×16) right after the SMU setup, from the card's own `COMBO_PPTABLE` (`RDNA3PcieFreeze` in ioreg; `-rdna3-nopciefreeze` turns it off); `-rdna3-lowpower` leaves it in place
  - Hardened DAL `0x09` stale hard-minimum release (`145 MHz` true DPM0 on idle/noscanout, `156 MHz` for `1080p60`, `521 MHz` for `1440p120`)
  - Per-VMID `SQ_CMD` soft GPU recovery (`VMID 1..7`, `CHECK_VMID`) recovering both latched VM faults and endless shaders in `~1.02 s` without crashing `WindowServer`
  - Opt-in **VCN 4.0** hardware video engine (`-rdna3-vcn`: `vcn_4_0_0.bin` `0x09118010`, PSP `LOAD_IP_FW` 13/49, SMU `PowerUpVcn`/`PowerDownVcn`, DPG unified decode/encode ring + **MMHUB 3.0** user VM `VMID 1..7` + `N48N` `ip_type 7` submission — coexists with `b15` low-power & QHD 120 Hz at **`19.2 W` idle**, 0 MMHUB faults)
  - DCN 3.2 DMUB (`0x07002F00`), VBIOS board map, HPD/AUX/DDC live EDID (`256 B`) + DPCD discovery, native DP 8b/10b link training (`HBR ×4` and `HBR2 ×4`), live Pipe 0 (`OTG0/HUBP0/DPP0/MPC0/OPP0/DIG4`) physical scanout at `1920×1080 @ 60 Hz`, `2560×1440 @ 60 Hz`, and **`2560×1440 @ 120.0 Hz`** (`2-ppc`, `DET0=9`, `521 MHz`), plus active DP stream/HPD watchdog (`dcn32_dpwatch`); since `0.16.3` the link is trained again when the monitor comes back (HPD re-plug after a power-off, the sink's IRQ, or a lost lock seen by a 10 s DPCD check; OTG/HUBP keep running; `-rdna3-norelink` turns it off)
  - HUBP0 A/B flip (`rdna3-dcn-flip`, A = slice + 0, B = slice + 16 MiB, refused while pending, flip-home on teardown) and a read-only OTG0 VBL snapshot (`rdna3-dcn-vbl-info`) for `PhxAMDFB`; root-only selector `100` + `rdna3_fb_read --flip-test`
  - MIT `RDNA3FBSquatter` (`IOFramebuffer` category on `1002:744c`) + live `rdna3-fb-edid` / `rdna3-fb-active-*` / `rdna3-fb-native-*` properties + PCI `model = "AMD Radeon RX 7900 XTX"`
- **Userland & Desktop Stack (`userland/`, `patches/mesa/`, `tools/autoboot/`)**:
  - Mesa RADV Darwin backend patches (`patches/mesa/`) + Apple MSL / Metal shader translation (`userland/translator/`) + `NVMTLDriver.bundle` patches (`userland/metal-plugin/`)
  - `VermilionAccel.kext` (`NMX_FB`) patches (`userland/accel-kext/`) with dynamic `rdna3-fb-active-*` mode / `120 Hz` VBL and live EDID support; staged v3 (0013/0014): the `N48N` proxy of RDNA3Graphics for sandboxed apps (Mesa 0021 falls back to it), head-0 VBL locked to OTG0, opt-in A/B flip
  - `tools/autoboot/` (`local.rdna3boot.plist` + `rdna3boot.sh`): unattended cold-boot `LaunchDaemon` arming `PhxAGDC` + `WindowServer` with fail-safe pending/kill-switch guards, `pmset` sleep-off defaults, and `SHOWFULLNAME` loginwindow guard, the clean WindowServer session handoff (no `.ips`, respawned within 15 s) treated as success, and frame pacing (`debug.nvaccel_iop_vsync=1` once the VBL is locked to OTG0)

## Repository Layout

| Path | Description |
|---|---|
| `kext/RDNA3Graphics/` | Native macOS kernel driver (`RDNA3Graphics.kext`), userspace diagnostic tools, and host unit test suite (`make test`) |
| `tools/autoboot/` | Unattended macOS `LaunchDaemon` (`local.rdna3boot`) + host/guest bash mock test suite (`137/0`) |
| `patches/mesa/` | Mesa RADV Darwin patches for Navi 31 |
| `tools/vkvideo/` | Vulkan Video decode test: hardware pictures compared with a software decoder, sample by sample |
| `userland/translator/` | Build instructions and provenance pointer for `libnvmtl_translate.dylib` (LGPL-3.0-or-later) |
| `userland/video-decoder/` | VideoToolbox hardware decoder on VCN 4.0: H.264, HEVC and AV1 (MIT; uses FFmpeg n7.1, LGPL-2.1-or-later, not copied) |
| `userland/metal-plugin/` | Patches and build script for `NVMTLDriver.bundle` (PolyForm-Noncommercial-1.0.0) |
| `userland/accel-kext/` | Patches, ABI checks, build script, and staged installer for `VermilionAccel.kext` (PolyForm-Noncommercial-1.0.0) |
| `docs/` | Architecture plan and Linux VFIO host setup guide |
| `vm/` | QEMU/VFIO launch, BAR0 resize, and kext deployment scripts |
| `golden-dump/` | Linux `amdgpu` reference register/IP Discovery dumps from the target RX 7900 XTX |
| `LICENSES/`, `LICENSE`, `THIRD_PARTY_NOTICES.md` | Full license texts and per-file provenance/attribution |

## Running Host Unit Tests

```bash
make -C kext/RDNA3Graphics test
bash tools/autoboot/test_rdna3boot.sh
```

## Licensing & Third-Party Notices

This repository combines original MIT-licensed code with patches and pointers for third-party components under separate licenses. See [`LICENSE`](LICENSE), [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md), and [`LICENSES/`](LICENSES/) for full details:

- **`kext/RDNA3Graphics/` and `tools/autoboot/`**: MIT (with BSD-3-Clause ABI credit on `amd/n48n_abi.h`). Contains no LGPL or PolyForm-Noncommercial code.
- **`userland/translator/`**: Pointer/build recipe for LGPL-3.0-or-later shader translator (`libnvmtl_translate.dylib`, not copied).
- **`userland/accel-kext/patches/*` and `userland/metal-plugin/patches/*`**: PolyForm-Noncommercial-1.0.0 (**Noncommercial use only**).
  - **Required Notice: Copyright (c) 2026 NullMoth Systems (https://nullmothsystems.com)**
- **Not included in this repository**: AMD firmware binaries (`*.bin`), compiled `.kext`/`.dylib`/`.bundle` artifacts, Apple `air-opt`, Mesa source checkout, or upstream reference checkouts.
