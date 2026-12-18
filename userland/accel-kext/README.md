# Headless IOAccelerator (`VermilionAccel.kext`, `NMXAccel`): pointer + patch series, not a copy

Required Notice: Copyright (c) 2026 NullMoth Systems (https://nullmothsystems.com)

`NMXAccel` is an `IOGraphicsAccelerator2` subclass (IOAcceleratorFamily2). It gives Metal the IOAccelerator port that
[`../metal-plugin`](../metal-plugin)'s `NVMTLDevice` is made on, so `MTLCopyAllDevices()` lists the RX 7900 XTX. Task
021 builds it **headless**:
- no framebuffer, no `PhxDisplay` nub, so `PhxAMDFB` never starts and the display stays with macOS;
- the Metal device is for allow-listed apps only and WindowServer is refused (`debug.nmxaccel_headless = 1`);
- GPU work still goes through RDNA3Graphics' N48N user client, via RADV inside the plugin.

**License: PolyForm-Noncommercial-1.0.0** ([`LICENSE.PolyForm-NC`](LICENSE.PolyForm-NC), also
[`../../LICENSES/PolyForm-Noncommercial-1.0.0.txt`](../../LICENSES/PolyForm-Noncommercial-1.0.0.txt)), NullMoth Systems,
with Vermilion's changes under the same terms. **Noncommercial use only.** The patches in [`patches/`](patches) are
changes to that source and are distributed under the same PolyForm Noncommercial license, with the Required Notice
above. The rest of this directory (`build.sh`, `SOURCE.sha256`, this README) is MIT. The built kext is never committed.
`kext/RDNA3Graphics` neither contains nor links any of it.

## Where the source is

| | |
|---|---|
| Repository | Vermilion, https://github.com/leolivm/vermilion.git |
| Commit | `9f138ed265c7c6e2bee3f239e72534fa3d1e7482` |
| Directories | `src/vermilion-accel` (48 files, PolyForm-NC) + 4 headers it includes from `src/vermilion-boot` (`PhxDdc.h`, `PhxEdid.h`, `PhxGamma.h`, `PhxSwitchABI.h`, MIT) |
| Manifest | [`SOURCE.sha256`](SOURCE.sha256) (52 files), paths relative to Vermilion's `src/` |
| Kernel SDK | MacKernelSDK, https://github.com/acidanthera/MacKernelSDK, commit `3f750085caa17ec3a7880f11c11bf4f48cd6a164` (Wed Sep 23 2026) |

## rdna3-macos patches (`patch -p1` inside `vermilion-accel/`, in order)

| Patch | Change |
|---|---|
| `0001-accel-headless-Info.plist-no-PhxFB-personality.patch` | `Info.plist` keeps only the `NMXAccel` personality (`IOPCIPrimaryMatch 0x744c1002` + `IOPropertyMatch nmxgpu-claimed`); the `PhxFB` framebuffer personality is removed |
| `0002-accel-NMX_HEADLESS-publishes-no-PhxDisplay-nub.patch` | `#ifndef NMX_HEADLESS` around the `PhxDisplay` nub publish |
| `0003-accel-NMX_HEADLESS-VRAM-GPU-VA-provider-without-a-fr.patch` | new `accel/nmx_headless.h`: `NMXHeadlessVram`, an `IOService` answering the six `callPlatformFunction` VRAM / GPU-VA requests the accelerator makes of its framebuffer (contiguous `IOBufferMemoryDescriptor` cap 256 MiB, `IORangeAllocator` VA at `0x1000_0000_0000` over 1 TiB); everything else `kIOReturnUnsupported`. `nvrm-accel.cpp` asks it instead of the absent framebuffer |
| `0004-accel-NMX_HEADLESS-forces-debug.nmxaccel_headless-1.patch` | `gNvHeadless = 1` and `NMXAccelHeadless = Yes` in the registry |
| `0005-accel-NMX_HEADLESS-refuses-the-N48N-proxy.patch` | the accelerator's own `'N48N'` user-client proxy returns `kIOReturnUnsupported`; RADV opens RDNA3Graphics' user client directly |
| `0006-accel-NMX_FB-publishes-the-PhxDisplay-nub.patch` | the `PhxDisplay` nub is published again under `NMX_FB`. `build.sh` adds the `PhxFB` personality (`IOProviderClass PhxDisplay`) to the `Info.plist` of an `NMX_FB` build only |
| `0007-accel-NMX_FB-PhxAMDFB-on-RDNA3Graphics-slice-virtual.patch` | under `NMX_FB`, `PhxAMDFB` takes its surface from `rdna3-fb-phys` / `rdna3-fb-size` on the `IOPCIDevice` (1920×1080, row 7680) and refuses to start without them. It skips `phxfb-boot` arming and `getConsoleInfo`, serves the synthetic `RDNA3 Virtual` 1920×1080@60 EDID, never maps BAR5 (no OTG reads, no flips, no flip-B in the TMR) and has no VRAM pool, rotated modes, head 1 or hp0 hot-plug |
| `0008-accel-NMX_FB-keeps-NMXHeadlessVram-as-the-VRAM-provi.patch` | `vramService()` prefers `NMXHeadlessVram` under `NMX_FB` |
| `0009-accel-NMX_FB-leaves-debug.nmxaccel_headless-at-0.patch` | under `NMX_FB`, `debug.nmxaccel_headless` stays 0 and `NMXAccelHeadless = No` (WindowServer may use the device) |
| ~~`0010-accel-NMX_FB-arms-the-display-pipe-when-the-virtual-.patch`~~ | **withdrawn in task 028.** Its 500 ms auto-arm (`debug.nvaccelfb=3` + `debug.nvaccel_iop=1` from a thread call after head 0 published) ran before WindowServer had opened `PhxAMDFB` and panicked (task 025 `v1`, CR2 `0x120` in `getAttributeExt`); every later boot needed `-nmxfbnoarm`. The LaunchDaemon `local.rdna3boot` ([`../../tools/autoboot`](../../tools/autoboot)) now arms after WindowServer is up. The `debug.phxagdc`, `debug.nvaccel_iop` and `debug.nvaccelfb` sysctls are unchanged. `-nmxfbnoarm` is now a no-op for this kext (the 1080p60 build `908e6ad8…` still honours it) |
| `0011-accel-NMX_FB-PhxAMDFB-takes-its-mode-from-rdna3-fb-a.patch` | task 028: `PhxAMDFB` takes width, height, row and refresh from `rdna3-fb-active-{width,height,pitch,refresh-mhz}` (RDNA3Graphics 0.12.1+: the mode its DCN pipe scans out). Accepted whole: width 640..7680 and even, height 480..4320, row >= 4 x width and 256-byte aligned, row x height inside `rdna3-fb-size`; refresh 30..240 Hz, or 60 Hz alone. Otherwise the 1920×1080 row 7680 60 Hz panel of 0007. Mode info (16.16 refresh, 119.998 Hz = `0x0077FF7C`), pixel info, the display pipe's surface description, `PhxFB*` for the AGDC and the software VBL period (8,333,472 ns at 119.998 Hz) all follow |
| `0012-accel-NMX_FB-PhxAMDFB-serves-the-monitor-s-EDID-from.patch` | task 028: `loadEdid` serves `rdna3-fb-edid` (RDNA3Graphics 0.12.0+, the monitor's EDID over DP AUX) when `phxedid::check` accepts it (128 / 256 bytes, header, block checksums): `phx-edid-live` true. Otherwise 0007's "RDNA3 Virtual" EDID, `phx-edid-live` false |
| `0013-accel-NMX_FB-proxies-RDNA3Graphics-N48N-client-for-s.patch` | task 032: under `NMX_FB` the accelerator's `'N48N'` proxy is back (0005 still refuses it in the headless build): `newNativeProxy` matches `RDNA3Graphics` instead of `PhxBringup`, waits at most 100 ms, and forwards every call, BO_CREATE / BO_IMPORT_HOST also as 15 / 16. Sandboxed processes that may open only `IOAccelerator` (WebKit's GPU process) reach RDNA3Graphics through it; Mesa 0021 (`RADV_DARWIN_PROXY`) falls back to it |
| `0014-accel-NMX_FB-PhxAMDFB-locks-head-0-s-VBL-and-flips-t.patch` | task 032: `PhxAMDFB` (still no BAR5) asks RDNA3Graphics 0.15.1+ through `rdna3_fb_abi.h` (MIT, a verbatim copy of `kext/RDNA3Graphics/amd/rdna3_fb_abi.h`). `rdna3-dcn-vbl-info`: head 0's VBL tick moves to OTG0's vblank start within a quarter frame of the free-running deadline (`debug.phxfb_vbl_locked`, default 1; `debug.phxfb_vbl_locked_ticks`, `debug.phxfb_vbl_info_fail`; not live = free-running as before). `rdna3-dcn-flip`: `debug.phxfb_flip=1` (default 0) double-buffers between A (slice start) and B (slice + 16 MiB), both in RDNA3Graphics' slice, B mapped write-combined and filled from A once; `stop` flips back to A. `debug.phxfb_flip_test` answers `ENOTSUP` (`rdna3_fb_read --flip-test` covers it) |
| `0015-accel-NMX_HEADLESS-surface-memory-need-not-be-contig.patch` | task 052: `NMXHeadlessVram` backs surfaces with ordinary wired pages. It asked for one physically contiguous run per surface (14.7 MB at 2560×1440); on fragmented memory that failed after about 0.7 s, WindowServer's swap was refused and the screen froze. `NVVidMemory::getPhysicalSegment` now answers run by run (new `accel/nmx_segment.h`, MIT; host test `tests/run.sh`). Applies to the headless build too |
| `0016-accel-a-mode-change-is-sent-in-IOGraphics-lock-order.patch` | task 056: `deliverModeChange` and `wireFramebufferVBL` run inside IOGraphics' system gate and then the framebuffer controller's gate (new `accel/nmx_gate_order.h`, MIT; host test `tests/run.sh`). Before, the boot arm (`debug.nvaccelfb=3`) took the accelerator's lock and then waited for the controller gate, while WindowServer held that gate and waited for the accelerator lock: a deadlock in the kernel and a dark display, when the two met. `found_framebuffer` stays outside the gates. Without a framebuffer nothing changes |
| `0017-accel-NMX_FB-PhxAMDFB-puts-A-back-after-a-flip-to-B.patch` | task 060: with `debug.phxfb_flip=1`, a flip to B that has not latched after three frames turned flipping off and asked RDNA3Graphics for A while the flip was still pending (refused), then took A for the front buffer. If B latched later, HUBP0 scanned B for good while the copies went to A: a frozen picture until `debug.phxfb_flip=0`. A is now owed (new `accel/nmx_flip_home.h`, MIT; host test `tests/run.sh`, `SAN=1` for AddressSanitizer + UBSan with fatal reports): the timeout, `flipHomeLocked` and a refused commit record it, and head 0's VBL tick (`IOLockTryLock` on `fFlipLock`, never blocking) asks for A once nothing is pending and clears it when the query shows A requested and latched. `fFrontB` stays true until A is accepted; flipping on again is refused (stays on the copy) while A is owed. State is file-scope (class layout as 0014); read-only `debug.phxfb_flip_home_owed` / `_home_tries` / `_home_done`. Lock order unchanged |

Without `NMX_FB`, 0006–0014 change nothing that is compiled: the headless bundle, signature included, is byte-identical
to task 021's (`f1bb7712…`, checked in task 022).

## The hand-off (`nmxgpu-claimed`)

`NMXAccel` only matches a PCI device carrying `nmxgpu-claimed`. RDNA3Graphics 0.7.0 sets it, then calls
`registerService()` on the `IOPCIDevice`. It does this at the end of `start()`, and only when the user VM came up and
none of `-rdna3-novm`, `-rdna3-nouc`, `-rdna3-noaccel` is in `boot-args`. `RDNA3AccelClaim` in the registry says which
case happened (`claimed`, `disabled:-rdna3-noaccel`, `not-ready`). `-rdna3-noaccel` is the kill switch: RDNA3Graphics
keeps working and `NMXAccel` never matches. `stop()` removes the property.

## Building and installing (guest, macOS 26.7.3)

```sh
userland/accel-kext/build.sh vermilion/src MacKernelSDK out/            # headless (021): apps only
NMX_FB=1 userland/accel-kext/build.sh vermilion/src MacKernelSDK out/   # 022: virtual panel + WindowServer
```

`build.sh` does the following:
- verifies the manifest and copies the listed files;
- applies the patches;
- compiles with Vermilion's `src/vermilion-accel/build.sh` flags plus `-DNMX_HEADLESS`, and `-DNMX_FB` on every file
  when `NMX_FB=1`;
- links against MacKernelSDK, runs `plutil -lint` and signs.

Before loading, check the binary against the running kernel collections with `kext/RDNA3Graphics/tools/kc_extract.py`:
- `vtcheck`: the 68 `tahoe_fwd.h` thunks;
- `vtlayout`: the vtables the kext defines against their parents;
- `linkgate`: every undefined symbol resolved.

Task 021's result is in `bridge/artifacts/021_kc_check.log`.

`IOAcceleratorFamily2` and `IOGraphicsFamily` are only in the system KC, so OpenCore cannot inject this kext. It
goes through the auxiliary KC. In the task 021 VM, `csr-active-config` is `0x203` (untrusted + unrestricted-FS +
unapproved kexts; `0x800` stays off) and `SecureBootModel` is `Disabled`. The steps:
1. `sudo cp -R VermilionAccel.kext /Library/Extensions/ && sudo chown -R root:wheel /Library/Extensions/VermilionAccel.kext`
2. `sudo kmutil load -p /Library/Extensions/VermilionAccel.kext`. This stages the auxiliary KC even when it answers
   "not approved".
3. Allow it once in System Settings > Privacy & Security, then reboot. The approval is tied to this build: a rebuilt
   kext may ask again.

The Metal plugin goes to `/Library/GPUBundles` (needs `CSR_ALLOW_UNRESTRICTED_FS`):
- `NVMTLDriver.bundle`, with `libvulkan_radeon.dylib` and `libnvmtl_translate.dylib` in `Contents/MacOS` and in `nvmtl/`;
- `nvmtl/air-opt`, Apple's, from your own Metal toolchain: the real binary in `Metal.xctoolchain/usr/metal/<ver>/bin/`,
  not the `usr/bin` launcher; not redistributed;
- `nvmtl-allow.txt`, listing only the programs that may get the device.

All files `root:wheel`, `go-w`.

## Task 028: the QHD 120 Hz build, staged

`NMX_FB=1 build.sh` with patches 0011 / 0012 gives the build that follows RDNA3Graphics 0.12.1's scanout
(`rdna3-fb-active-*`: 2560×1440 @ 119.998 Hz with `rdna3-mode=native`, 1920×1080 @ 60 otherwise) and serves the
monitor's EDID. It is **staged, not installed**: the installed, approved 1080p60 build `908e6ad8…` stays in
`/Library/Extensions` until the user can click Allow. On the guest, `~/rdna3-staging/` holds `VermilionAccel-qhd120.kext`,
`VermilionAccel-qhd120.sha256` and [`install_qhd120_accel.sh`](install_qhd120_accel.sh) (MIT):
1. `sudo sh ~/rdna3-staging/install_qhd120_accel.sh`: it checks the staged hashes, backs up the installed kext once to
   `VermilionAccel-1080p60-backup.kext`, copies the staged bundle in (root:wheel, 0755 / 0644) and runs `kmutil load -p`;
2. System Settings > Privacy & Security > Allow, then restart;
3. on the host, switch the OpenCore boot-args to `rdna3-mode=native` (snapshot / restore procedure).

The LaunchDaemon in [`../../tools/autoboot`](../../tools/autoboot) arms the display pipe at every boot. Roll back with
`sudo ROLLBACK=1 sh install_qhd120_accel.sh`, then Allow + restart.

## Task 032: v3 (proxy, VBL lock, flip) and RADV, staged

`NMX_FB=1 build.sh` with patches 0013 / 0014 gives v3 (`e2958ab7…`; KC gates: fieldcheck 21/21 with its negative
control failing, vtlayout 20 / 0, linkgate 980 / 980, vtcheck 68 / 68). It needs RDNA3Graphics 0.15.1+ for the VBL lock
and the flip; with an older RDNA3Graphics both stay off and the head-0 tick free-runs as before. Without 0013 / 0014 the
same build.sh reproduces the installed `54744950…` byte for byte. It is **staged, not installed**: on the guest,
`~/rdna3-staging/` holds `VermilionAccel-v3.kext`, `libvulkan_radeon-v3.dylib` (Mesa with `patches/mesa/0021`),
`VermilionAccel-v3.sha256` and [`install_v3_accel.sh`](install_v3_accel.sh) (MIT):
1. `sudo sh ~/rdna3-staging/install_v3_accel.sh`: checks the staged hashes. It backs up the installed kext once to
   `VermilionAccel-v2-backup.kext` and copies v3 in. Each installed `libvulkan_radeon.dylib` (the NVMTLDriver bundle's,
   `PhxGPU/nvmtl`'s and `~/vk`'s: separate files) is backed up once to `*.pre-v3` and replaced; the bundle's backup is
   kept next to the bundle so `codesign --deep` leaves it alone. Then it re-signs the bundle
   (`codesign --force --deep -s -`, `--verify --strict`) and runs `kmutil load -p`;
2. System Settings > Privacy & Security > Allow, then restart.

Afterwards, `debug.phxfb_vbl_locked_ticks` advances, and `RADV_DARWIN_PROXY=1 ~/vk/rdna3_vk_test` takes the proxy
(one stderr line says so). The A/B flip stays off until `sudo sysctl debug.phxfb_flip=1`. Roll back both with
`sudo ROLLBACK=1 sh install_v3_accel.sh`, then Allow + restart. The installer was exercised end to end against copies
in `/tmp`: install, idempotent re-run, rollback, and a tampered stage refused.

## Task 052: v4 (surface memory need not be contiguous), staged

`NMX_FB=1 build.sh` with patch 0015 gives v4 (`ecfb20ae…`; KC gates as v3: fieldcheck 21 / 21 with its negative control
failing, vtlayout 20 / 0, linkgate 980 / 980, vtcheck 68 / 68). 574 of its 577 functions are v3's; without 0015 the same
build.sh reproduces v3 byte for byte. Staged as `~/rdna3-staging/VermilionAccel-v4.kext` with
[`install_052.sh`](install_052.sh) (MIT), which replaces the kext only:
1. `sudo sh ~/rdna3-staging/install_052.sh` (backup `VermilionAccel-v3-backup.kext`; the replaced kext is moved to the
   staging folder, nothing is deleted);
2. System Settings > Privacy & Security > Allow, then restart. `sysctl debug.nvaccel_vm_refused` should stay 0.

Roll back: `sudo ROLLBACK=1 sh install_052.sh`, then Allow + restart. Tested on copies: install, re-run, rollback, a
tampered stage, an unknown installed kext and a missing backup refused.

## Task 056b: v5 (no deadlock between the boot arm and WindowServer), staged

`NMX_FB=1 build.sh` with patch 0016 gives v5 (`73e0f62d…`, UUID `9536794E-6C8F-3EF0-86E9-CE1DE9824281`). 572 of v4's 574
functions are unchanged; `deliverModeChange` and `wireFramebufferVBL` changed, and six small functions were added (their
bodies and the `runAction` callbacks). The `Info.plist` is v4's. Two new imports, `IOFramebuffer::getGraphicsSystemWorkLoop`
and `getControllerWorkLoop`; the gates are entered with `IOWorkLoop::runAction` (vtable slot +0x1b0 of 25G342's
`IOWorkLoop`, which IOGraphics' work loops inherit). KC gates: fieldcheck 21 / 21 with its negative control failing,
vtlayout 20 / 0, linkgate 982 / 982, vtcheck 68 / 68. Without 0016 the same build.sh reproduces v4 byte for byte.
Staged as `~/rdna3-staging/VermilionAccel-v5.kext` with [`install_056.sh`](install_056.sh) (MIT), which replaces the
kext only, like `install_052.sh`:
1. `sudo sh ~/rdna3-staging/install_056.sh` (backup `VermilionAccel-v4-backup.kext`; nothing is deleted);
2. System Settings > Privacy & Security > Allow, then restart.

Roll back: `sudo ROLLBACK=1 sh install_056.sh`, then Allow + restart. Tested on copies: install, re-run, rollback,
reinstall, a tampered stage and non-root refused.

## Task 060: v6 (a flip that never latched no longer freezes the picture on B), staged

`NMX_FB=1 build.sh` with patch 0017 gives v6 (`d9d1f0fd…`, UUID `282900EA-D4EF-3341-850D-D80D4D6FC017`, `Info.plist` v5's).
Building 0001..0016 first reproduced v5 byte for byte. 574 of v5's 580 functions are unchanged: `PhxAMDFB::start`
(one more sysctl set), `vblFire` (the owed-home call), `flipEnable`, `stop`, `flipHomeLocked` and `callPlatformFunction`
(where `flipBack` / `flipCommit` / `flipWaitLocked` are inlined) changed, and `nmxflip::homeStep<HomeDev>` was added. No
new imports. KC gates (`bridge/artifacts/060_kc_check.log`, `060_kc_check.sh`): fieldcheck 21 / 21 with its negative
control failing, vtlayout 20 / 0, linkgate 982 / 982, vtcheck 68 / 68. Host tests: `sh tests/run.sh` and `SAN=1 sh tests/run.sh`
(the old 0014 logic is reproduced freezing on B). Staged as `~/rdna3-staging/VermilionAccel-v6.kext` with
[`install_060.sh`](install_060.sh) (MIT), which replaces the kext only (backup `VermilionAccel-v5-backup.kext`; nothing is
deleted):
1. `sudo sh ~/rdna3-staging/install_060.sh`;
2. System Settings > Privacy & Security > Allow, then restart.

Roll back: `sudo ROLLBACK=1 sh install_060.sh`, then Allow + restart. Tested on copies as the normal user: install,
re-run, rollback, reinstall, a tampered stage and non-root refused. Nothing is installed.

**RADV only (task 035, Mesa 0022):** [`install_radv_035.sh`](install_radv_035.sh) (MIT) replaces the three installed
copies of `libvulkan_radeon.dylib` (NVMTLDriver bundle, `PhxGPU/nvmtl`, `~/vk`) with the staged
`~/rdna3-staging/libvulkan_radeon-035.dylib` (sha256 `c613405e…`, checked). Each copy is backed up once to
`.pre-035`; the bundle's backup goes next to the bundle. The script then re-signs and verifies the bundle.

- **Run:** `sudo sh ~/rdna3-staging/install_radv_035.sh`. There is no kext change and no reboot: quit and reopen Safari
  so its new WebKit GPU process loads the new dylib. WindowServer keeps the old dylib until logout or restart.
- **Roll back:** `sudo ROLLBACK=1 sh install_radv_035.sh`.
- **Tested** as root against copies in `/tmp`: install, idempotent re-run, rollback to the original bytes, and
  `codesign --verify --strict`.

**Metal plugin only (task 036, metal-plugin 0004):** [`install_nvmtl_036.sh`](install_nvmtl_036.sh) (MIT) replaces the
`NVMTLDriver` executable of the installed bundle with the staged `~/rdna3-staging/NVMTLDriver-036` (sha256 `e99c9e49…`,
checked). It keeps the bundle's dylibs and `Info.plist`, backs the executable up once next to the bundle
(`NVMTLDriver.bundle-NVMTLDriver.pre-036`), and re-signs the bundle with `--verify --deep --strict`.

- **Run:** `sudo sh ~/rdna3-staging/install_nvmtl_036.sh`, then reopen Safari.
- **Roll back:** `sudo ROLLBACK=1 sh install_nvmtl_036.sh`.
- **Tested** against a copy: install, idempotent re-run, `rdna3_unaligned_surface_test --bundle` on the installed copy
  (9/0), and rollback to the original bytes.

**Metal plugin, task 037 (metal-plugin 0005):** [`install_nvmtl_037.sh`](install_nvmtl_037.sh) (MIT) does the same with
`~/rdna3-staging/NVMTLDriver-037` (sha256 `4ceb6c40…`), backup `NVMTLDriver.bundle-NVMTLDriver.pre-037` (the 036
executable). It deletes nothing: its two comparison copies stay in `/tmp/nvmtl037.*` for you to remove.

- **Run:** `sudo sh ~/rdna3-staging/install_nvmtl_037.sh`, then reopen Safari.
- **Roll back:** `sudo ROLLBACK=1 sh install_nvmtl_037.sh` (back to 036).
- **Tested** against a copy: install, re-run, `rdna3_unaligned_surface_test --bundle` (9/0),
  `rdna3_fishbowl_bench --fetch --check` named `com.apple.WebKit.GPU` (whole draws, check PASS), rollback to the live
  bytes.

**Metal plugin and RADV, task 040 (metal-plugin 0006 + Mesa 0023):** [`install_nvmtl_040.sh`](install_nvmtl_040.sh) (MIT)
installs `~/rdna3-staging/NVMTLDriver-040` (sha256 `e0ed0ca5…`) and `libvulkan_radeon-040.dylib` (`b0644b40…`, all three
installed copies) together; backups `*.pre-040`. The two work with each other's older version (the plugin then draws as
037 does). It deletes nothing: its comparison copies stay in `/tmp/nvmtl040.*` for you to remove.

- **Run:** `sudo sh ~/rdna3-staging/install_nvmtl_040.sh`, then reopen Safari.
- **Roll back:** `sudo ROLLBACK=1 sh install_nvmtl_040.sh` (back to 037 + RADV 035).

**Metal plugin and RADV, task 041 (metal-plugin 0007 + Mesa 0024):** [`install_nvmtl_041.sh`](install_nvmtl_041.sh) (MIT)
installs `~/rdna3-staging/NVMTLDriver-041` (sha256 `843d5e4b…`) and `libvulkan_radeon-041.dylib` (`837e64a8…`); backups
`*.pre-041`. Install both or neither: that RADV reuses memory which an older plugin may free too early.

- **Run:** `sudo sh ~/rdna3-staging/install_nvmtl_041.sh`, then reopen Safari.
- **Roll back:** `sudo ROLLBACK=1 sh install_nvmtl_041.sh` (back to what was installed before, i.e. 040).
- **Tested** against copies: install, re-run, `rdna3_unaligned_surface_test` (9/0), `rdna3_fishbowl_bench --fish 2000
  --check` with and without `--fetch` (PASS), rollback to the original bytes.

**Metal plugin, task 051 (metal-plugin 0011: garbled shadows, masks and groups after login):**
[`install_051.sh`](install_051.sh) (MIT) installs `~/rdna3-staging/NVMTLDriver-051` (sha256 `ff18e444…`) over 050's; RADV
045, translator 047 and the decoder stay. Backup `NVMTLDriver.bundle-NVMTLDriver.pre-051`. Shader caches stay valid.

- **Run:** `sudo sh ~/rdna3-staging/install_051.sh`, then restart.
- **Roll back:** `sudo ROLLBACK=1 sh install_051.sh`, then restart.

**Metal plugin, task 053 (metal-plugin 0012: a refused shader is not translated again):**
[`install_053.sh`](install_053.sh) (MIT) installs `~/rdna3-staging/NVMTLDriver-053` (sha256 `bdd97f37…`) over 051's; the
rest stays. Backup `NVMTLDriver.bundle-NVMTLDriver.pre-053`. Run and roll back as for 051, with `install_053.sh`.
- **Tested** against a copy: install, re-run, rollback, reinstall, a wrong staged file.

**Metal plugin and translator, task 054 (metal-plugin 0013, translator 0002, PerfPowerServices):**
[`install_054.sh`](install_054.sh) (MIT) installs `~/rdna3-staging/NVMTLDriver-054` (sha256 `850dd99c…`: the shader cache
works in Safari's sandbox) and `libnvmtl_translate-054.dylib` (`9160e65b…`: the iOS Simulator's ASTC decoder), and sets
`SMCMonitorCadence` to 0 in `/Library/Preferences/com.apple.powerlogd`. PerfPowerServices asks the SMC for its keys by index
until the SMC says that the index is out of range (0xB8). QEMU's `isa-applesmc` answers "bad command" (0x82) to every index,
so the loop never ends and takes one virtual CPU. With 0 that monitor does not start. `KEEP_SMC_MONITOR=1` leaves it out.

- **Run:** `sudo sh ~/rdna3-staging/install_054.sh`, then restart. The first login is slower once: a new translator makes
  every cached shader again.
- **Roll back:** `sudo ROLLBACK=1 sh install_054.sh`, then restart (backups `*.pre-054` next to the bundle).
- **Tested** against a copy of the bundle and of the preferences file: install, re-run, rollback, reinstall.

**Metal plugin, task 050 (metal-plugin 0009, 0010: app icons):** [`install_050.sh`](install_050.sh) (MIT) installs
`~/rdna3-staging/NVMTLDriver-050` (sha256 `0dff321b…`) over 043's; RADV 045, translator 047 and the decoder stay. Backup
`NVMTLDriver.bundle-NVMTLDriver.pre-050`.

- **Run:** `sudo sh ~/rdna3-staging/install_050.sh`, then restart. Blank pictures that IconServices stored before the
  update can stay: move its store aside before the restart (nothing is deleted):
  `sudo mv /Library/Caches/com.apple.iconservices.store{,.off-050}`,
  `C=$(getconf DARWIN_USER_CACHE_DIR); mv "${C}com.apple.iconservices" "${C}com.apple.iconservices.off-050"; mv "${C}com.apple.dock.iconcache" "${C}com.apple.dock.iconcache.off-050"`.
- **Roll back:** `sudo ROLLBACK=1 sh install_050.sh`, then restart.
- **Tested** against a copy: install, re-run, rollback, reinstall, a wrong staged file. The icon commands were not run.

**RADV, task 045 (Mesa 0027, Vulkan Video decode):** [`install_vulkan_045.sh`](install_vulkan_045.sh) (MIT) installs
`~/rdna3-staging/libvulkan_radeon-045.dylib` (sha256 `824ca377…`) over 043's; the Metal plugin stays. Backups `*.pre-045`.

- **Run:** `sudo sh ~/rdna3-staging/install_vulkan_045.sh`, then reopen Safari.
- **Roll back:** `sudo ROLLBACK=1 sh install_vulkan_045.sh`.

**Metal plugin and RADV, task 043 (metal-plugin 0008 + Mesa 0025, 0026):** [`install_nvmtl_043.sh`](install_nvmtl_043.sh)
(MIT) installs `~/rdna3-staging/NVMTLDriver-043` (sha256 `b225423f…`) and `libvulkan_radeon-043.dylib` (`0081846f…`) over
041; backups `*.pre-043`.

- **Run:** `sudo sh ~/rdna3-staging/install_nvmtl_043.sh`, then reopen Safari.
- **Roll back:** `sudo ROLLBACK=1 sh install_nvmtl_043.sh` (back to what was installed before, i.e. 041).
- **Turn off without rolling back:** `NVMTL_SMALL_PASS=0` in a process's environment.
- **Tested** against copies: install, re-run, rollback to the original bytes.

**Metal plugin and translator, task 055 (metal-plugin 0014, 0015, translator 0003, 0004: Icon Composer 2):**
[`install_055.sh`](install_055.sh) (MIT) installs `~/rdna3-staging/NVMTLDriver-055` (sha256 `af7abe50…`) and
`libnvmtl_translate-055.dylib` (`21890972…`) over 054's; RADV 045 and the decoder stay. Icon Composer 2 drew nothing, then
(with only the first fix) lost backgrounds, had specks on diagonals and saved empty Display P3 files.

- **Run:** `sudo sh ~/rdna3-staging/install_055.sh`, then reopen Icon Composer; restart when convenient.
- **Roll back:** `sudo ROLLBACK=1 sh install_055.sh`, then restart (backups `*.pre-055` next to the bundle).
- **Tested** against a copy: install, re-run, rollback, reinstall, a wrong staged file.

**Metal plugin, task 058 (metal-plugin 0016: a canvas read right after drawImage):**
[`install_058.sh`](install_058.sh) (MIT) installs `~/rdna3-staging/NVMTLDriver-058` (sha256 `f5316ad8…`) over 055's; the
translator (055), RADV 045 and the decoder stay. A screenshot dropped into a web page (Gemini in Safari) had black bands in
its thumbnail: CoreGraphics reads the canvas surface right after `waitUntilScheduled`, and nothing waited for the GPU.

- **Run:** `sudo sh ~/rdna3-staging/install_058.sh`, then quit and reopen Safari; restart when convenient.
- **Roll back:** `sudo ROLLBACK=1 sh install_058.sh`, then restart (backup `NVMTLDriver.bundle-NVMTLDriver.pre-058` next to the bundle).
- **Turn off without rolling back:** `NVMTL_SCHEDULE_AFTER_SURFACE_WRITES=0` in a process's environment, or the file `/private/tmp/nvmtl-schedule-at-submit`.
- **Tested** against a copy: install, re-run, rollback to the original bytes, reinstall, a wrong staged file; `codesign --verify --deep --strict` OK.
