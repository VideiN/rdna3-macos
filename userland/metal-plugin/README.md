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
| `0005-metal-plugin-whole-fetch-draws-in-Safari-s-GPU-proce.patch` | task 037: in `com.apple.WebKit.GPU` only, `NVMTL_FETCH_SPLIT_MAX` defaults to 0, so a draw whose pipeline reads `[[color(n)]]` is drawn whole instead of one triangle at a time behind a barrier each; the barrier at each fetch bind (the order between draws) stays, and an explicit `NVMTL_FETCH_SPLIT_MAX` still wins. Core Animation draws a canvas sprite as one nine-part rect (18 triangles): `rdna3_fishbowl_bench` at 400 sprites, 14.4 → 1.7 ms of GPU per frame. Each submit census also logs a fetch census (binds, draws, triangles, split pieces and barriers, top pipelines by tag), and a fetch pipeline's creation logs its tag with the fragment function's name. Trade-off: overlapping triangles inside one fetch draw can read a stale pixel in that process |
| `0006-metal-plugin-no-framebuffer-fetch-for-color-n-the-co.patch` | task 040: a pipeline whose fragment function declares `[[color(n)]]` but, once compiled, reads none of it is built again for the plain pass: no input attachments (DCC stays), no descriptor set and no barrier per draw. RADV answers the question (Mesa patch 0023); without that export, or in any doubt, it stays a fetch pipeline, and `NVMTL_FETCH_DECLARED=1` keeps it always. Pipelines that do read it use one descriptor set per pass instead of one per draw (the barrier stays). The pending-surface-write key is a number instead of a formatted string. `rdna3_cgcanvas_bench --variant 1728`, 2,000 sprites: 17.4 → 9.4 ms per frame, same pixels |
| `0007-metal-plugin-a-draw-pays-only-for-what-changed.patch` | task 041, every Metal app: a function's constexpr samplers and argument-buffer plan are one C struct instead of associated-object lookups and array walks per draw; the command buffer's resource set finds recent objects by address without a message; the per-draw address table writes only entries that can differ; diagnostic polls read the clock every 64th call while off; no pipeline label or descriptor message per draw. A command buffer not known to have finished is leaked, not freed (Mesa patch 0024 reuses freed ones' memory). With that RADV, `rdna3_cgcanvas_bench --variant 1728`: 2,000 sprites 9.3 → 5.2 ms, 6,000 sprites 30.4 → 16.4 ms per frame, same pixels |
| `0008-metal-plugin-small-passes-wait-at-the-fragment-stage.patch` | task 043, every Metal app: a pass that writes only its attachments ends, and a pass directly after it starts, with a dependency to the fragment stages instead of `ALL_COMMANDS`. A pipeline that writes memory or whose vertex stage reads an image puts the full barrier back, as do attachments sharing memory with a buffer or heap, any dispatch, copy or clear in between, framebuffer fetch and multisampling. A whole-attachment clear under a smaller render area becomes part of the pass (wider area, scissored draws) instead of a separate draw. RADV says what a pipeline does (Mesa patch 0026); without that export the barriers stay. `NVMTL_SMALL_PASS=0` turns both off (bit 0 waits, bit 1 clear). 600 sprites drawn through offscreen groups (1,201 passes), same pixels: 40.3 → 31.5 ms per frame, of which waiting for the GPU 25.2 → 17.5 ms. `rdna3_pass_hazard_test` checks the order |
| `0009-metal-plugin-AIR-text-with-opaque-pointers.patch` | task 050: the system's libLLVM (patch 0003) printed typed pointers (`float addrspace(2)* %x`), while the plugin and the translator are written for `ptr addrspace(2) %x`. Without an error, a vertex function that walks a buffer with a pointer read zeros, and visible-function references were not found: every app icon of macOS 26's Apps view was transparent. The reader asks its own `LLVMContext` for opaque pointers; the text and SPIR-V caches get another name, so translations made from the old text are not used again (each process translates its shaders once more after the update). Off: `NVMTL_TYPED_POINTERS=1`. `rdna3_icon_test` checks it |
| `0010-metal-plugin-a-texture-bound-before-the-first-pipeli.patch` | task 050: the bindless heap is made when the first texture asks for a slot, not with the process's first pipeline. A texture bound before that read as transparent black (RenderBox, an icon made from a bitmap). `rdna3_icon_test` checks it |
| `0011-metal-plugin-a-barrier-asked-for-before-the-first-pi.patch` | task 051: a barrier asked for before the encoder's first pipeline is recorded again once the pass, with its clears, has begun. Core Animation's generic shader, used while a specialised one is compiled, reads its own render target behind such a barrier; it read what the texture held before the clear. `rdna3_dest_read_test` checks it |
| `0012-metal-plugin-an-entry-the-translator-refuses-is-not-.patch` | task 053: a library entry the translator refuses is refused at once the next time, with the same error, instead of being translated again. The iOS Simulator asks for its ASTC decoder again and again; each request cost 0.3 s or more of CPU. The kernel still does not work. `rdna3_refused_entry_test` checks it |
| `0013-metal-plugin-the-shader-cache-works-in-a-sandbox.patch` | task 054: every shader cache file is stored with plain open, write and rename, and a folder counts as writable when a file can be stored in it. Safari's GPU process may use its cache folder, but Foundation's file writers are refused there, so each Safari launch translated its shaders again. The Darwin user temporary folder is tried behind the cache folder. Test: `rdna3_sandbox_cache_test` |
| `0014-metal-plugin-an-IOSurface-written-through-an-argument.patch` | task 055: an IOSurface texture that a kernel writes through an argument buffer is copied out to its surface. This matters when the surface's pages could not be imported (the kext's limit of 1 GiB is reached) and the texture is a private image: ImageIO then saved extended-range images as empty files. `NVMTL_NO_SURFACE_HOST=1` forces that path. Test: `rdna3_iconcomposer_test` |
| `0015-metal-plugin-a-pass-that-reads-its-own-wide-target.patch` | task 055: a pass whose draws read their own colour target as a texture is resumed without DCC when the target has 64 bits a pixel or more. Two triangles of one draw share DCC blocks along their seam, which left wrong pixels there at random. Not in WindowServer (no framebuffer fetch there). `NVMTL_NO_FEEDBACK_PASS=1` turns it off. Test: `rdna3_iconcomposer_test` |
| `0016-metal-plugin-a-canvas-read-right-after-drawImage-wai.patch` | task 058: a command buffer that writes an IOSurface is scheduled once its writes are in the surface's pages (the `NVMTL_SCHEDULE_AFTER_SURFACE_WRITES=1` path, until now opt-in), by default outside WindowServer. Apple's accelerated CoreGraphics (`CGIOSurfaceContext`: WebKit's 2D canvas and page tiles) ends a flush with `commit` + `waitUntilScheduled` and then reads the surface under `IOSurfaceLock`, which on Apple waits for the GPU writer; here nothing did, and `getImageData` / `toDataURL` / `toBlob` right after `drawImage` read rows of zeros (a screenshot dropped into a web page got black bands in its thumbnail). A command buffer that also waits for an event keeps scheduling at submit. Off: `NVMTL_SCHEDULE_AFTER_SURFACE_WRITES=0` or `/private/tmp/nvmtl-schedule-at-submit`. Test: `rdna3_surface_lock_test` |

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
