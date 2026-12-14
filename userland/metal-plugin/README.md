# Metal plugin (`NVMTLDriver.bundle`): pointer + patch series, not a copy

Required Notice: Copyright (c) 2026 NullMoth Systems (https://nullmothsystems.com)

`NVMTLDriver` is a Metal driver plugin: `NVMTLDevice`, a subclass of Apple's private `MTLIOAccelDevice`, implements
`<MTLDevice>` on top of Vulkan (RADV for an AMD GPU) and translates Metal shaders with
[`libnvmtl_translate.dylib`](../translator). A Metal device is made on an IOAccelerator port, which RDNA3Graphics does
not provide yet (Phase 4). Task 020 builds it, checks that it loads (`kext/RDNA3Graphics/tools/rdna3_mtl_probe.m`) and
runs its shader pipeline without a Metal device (`rdna3_msl_test.m`).

**License: PolyForm-Noncommercial-1.0.0** ([`LICENSE.PolyForm-NC`](LICENSE.PolyForm-NC), also
[`../../LICENSES/PolyForm-Noncommercial-1.0.0.txt`](../../LICENSES/PolyForm-Noncommercial-1.0.0.txt)), NullMoth Systems,
with Vermilion's changes under the same terms. **Noncommercial use only.** The patches in [`patches/`](patches) are
changes to that source and are distributed under the same PolyForm Noncommercial license, with the Required Notice
above. The rest of this directory (`build.sh`, `SOURCE.sha256`, this README) is MIT.

## Where the source is

| | |
|---|---|
| Repository | Vermilion, https://github.com/leolivm/vermilion.git |
| Commit | `9f138ed265c7c6e2bee3f239e72534fa3d1e7482` |
| Directory | `src/metal-plugin` (58 files; NullMoth's NVIDIA Metal plugin with Vermilion's AMD changes) |
| Manifest | [`SOURCE.sha256`](SOURCE.sha256), paths relative to Vermilion's `src/` |

## rdna3-macos patches (`git am`/`patch -p1` order)

| Patch | Change |
|---|---|
| `0001-metal-plugin-NVMTL_RUNTIME_DIR-and-a-bundle-relative.patch` | every `/Library/GPUBundles/nvmtl/...` runtime path goes through one define, `NVMTL_RUNTIME_DIR` (default unchanged), and a `libvulkan_radeon.dylib` next to the plugin executable is preferred for an AMD GPU (the translator already was bundle-relative) |
| `0002-metal-plugin-an-RDNA3Graphics-GPU-selects-RADV.patch` | with neither `NVAccel` nor `NMXAccel` registered, the vendor of the `RDNA3Graphics` service's PCI parent (0x1002) selects RADV instead of the NVK default |
| `0003-metal-plugin-system-GPUCompiler-libLLVM-as-the-in-me.patch` | without a bundled `air-runtime/libLLVM.dylib`, the in-memory bitcode reader opens the system's `GPUCompiler.framework` `libLLVM.dylib` (dyld shared cache, by its own path; a symlink does not load). The `air-opt` subprocess becomes the fallback, and `NVMTL_NO_SYSTEM_LLVM=1` turns this off. The optional AIR loop-unroll pre-pass stays off, because the system library lacks `LLVMGetArrayLength2` |
| `0004-metal-plugin-unaligned-IOSurfaces-copied-out-by-the-.patch` | task 036 (B1): a single-plane IOSurface whose row is off RADV's 256-byte linear pitch (WebKit's canvas, 6016-byte rows) stays a private image, but its pages are imported for the GPU too. Each part that drew it copies the image to the pages on the GPU at its seal; the completion only moves the seed (write lock + unlock), where it used to read the image back on the CPU through a separate submit. The copy-in is the existing in-command-buffer GPU copy, only on a new seed. Not in WindowServer. Off: `NVMTL_UNALIGNED_GPU_OUT=0` or `/private/tmp/nvmtl-no-gpu-out` (outside sandboxes). `rdna3_unaligned_surface_test --bench`: 3.2 → 1.6 ms per draw + commit + wait on a 1501x1154 surface |

No Vulkan-header fix was needed: the plugin builds against Mesa's `include/vulkan` (the tree of
[`../../patches/mesa`](../../patches/mesa), Vulkan 1.4.363) with `-Werror=unguarded-availability-new`.
The 329 remaining warnings are upstream's (nullability, protocol synthesis, deprecations), the same with or without
the patches.

## Building

```sh
userland/metal-plugin/build.sh vermilion/src/metal-plugin <mesa>/include out/
cp libvulkan_radeon.dylib libnvmtl_translate.dylib out/NVMTLDriver.bundle/Contents/MacOS/ && codesign -fs - out/NVMTLDriver.bundle
```

`build.sh` verifies the source, copies it to `out/metal-plugin-src`, applies `patches/*.patch`, compiles the single
translation unit `NVMTLDevice.m` like Vermilion's `scripts/build/plugin.sh` (x86_64, macOS 26.0,
`-Werror=unguarded-availability-new`, `PLUGIN_DEFS` passed through) and writes an ad-hoc signed `NVMTLDriver.bundle`.
Task 021 installs it in `/Library/GPUBundles` with `NMXAccel` from [`../accel-kext`](../accel-kext); see that README for the layout
(including Apple's `air-opt`, which the plugin needs to read the AIR in `newLibraryWithSource:` libraries).
