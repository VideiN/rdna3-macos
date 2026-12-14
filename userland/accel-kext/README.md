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

Without `NMX_FB`, 0006–0012 change nothing that is compiled: the headless bundle, signature included, is byte-identical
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
