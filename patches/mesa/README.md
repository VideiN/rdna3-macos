# Mesa RADV Darwin patches (rdna3-macos)

`libvulkan_radeon.dylib` for the RX 7900 XTX on `RDNA3Graphics.kext` is Mesa RADV with a macOS backend.

Base: Mesa `f5cb8ee032adabef599ae892ec4e42d796b84da9` (26.3.0-devel), https://gitlab.freedesktop.org/mesa/mesa.git

Apply in order, with `git am`:

1. `0001..0017` from Vermilion `patches/mesa/` (not copied here; MIT, as Mesa). `0001..0009` are Cobalt64's
   Navi48-MacOS RADV Darwin backend (also in `twhippp/7000-macos` `mesa-patches/0001..0005`, earlier split);
   `0010..0017` are Vermilion's (selectable canned device, GOLDEN_TSC timestamps, `navi31_xt`, ...).
2. `0018-radv-darwin-canned-navi31_xtx-...patch` (this directory): the measured RX 7900 XTX entry (96 CU, 384-bit,
   `tcc_disabled_mask` 0, 96 MiB MALL, `GB_ADDR_CONFIG` 0x545, CP firmware ME 0x9a6 / PFP 0xa50 / MEC 0xa78,
   one GFX + one compute ring) as the default device, marketing name "AMD Radeon RX 7900 XTX".
3. `0019-radv-darwin-open-the-RDNA3Graphics-service-by-default.patch`: open the `RDNA3Graphics` IOService by default.
4. `0020-radv-darwin-no-vram-roundup.patch`: on Darwin, `ac_fill_memory_info` takes the kext's VRAM size as is
   instead of rounding it up to 256 MiB (`fix_vram_size`), which had invented a 144 MiB non-visible DEVICE_LOCAL heap
   on top of RDNA3Graphics' 880 MiB.
5. `0021-radv-darwin-fall-back-to-the-NMXAccel-proxy-for-RDNA3Graphics.patch`: a process that cannot open
   `RDNA3Graphics` (a sandbox admitting only `IOAccelerator`, e.g. WebKit's GPU process) falls back to
   VermilionAccel's `'N48N'` proxy (`NMXAccel`, accel patch 0013) unless the kext answered ExclusiveAccess;
   `RADV_DARWIN_PROXY=1` forces it. One stderr line names the proxy path whenever it is taken.

```
git init mesa && cd mesa
git fetch --depth 1 https://gitlab.freedesktop.org/mesa/mesa.git f5cb8ee032adabef599ae892ec4e42d796b84da9
git checkout FETCH_HEAD
git am <vermilion>/patches/mesa/*.patch <rdna3-macos>/patches/mesa/*.patch
```

Build (macOS x86_64; meson >= 1.4, Python >= 3.10 with mako / pyyaml / markupsafe / packaging, ninja,
glslangValidator): Vermilion `scripts/build/radv.sh` options (`-Dvulkan-drivers=amd -Dllvm=disabled
-Dgallium-drivers= -Dplatforms= ...`), `ninja src/amd/vulkan/libvulkan_radeon.dylib`, `codesign -fs -`.

License: MIT, as Mesa (`LICENSES/MIT.txt` for 0018..0021; see `THIRD_PARTY_NOTICES.md`).
