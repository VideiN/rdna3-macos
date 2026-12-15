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
6. `0022-radv-darwin-place-cs-and-upload-buffers-in-gtt.patch` (task 035): on Darwin, `radv_amdgpu_cs_domain()`
   returns GTT (VRAM only with `RADV_PERFTEST=sam`). Every CPU-written command-stream BO takes that domain: the IB
   chunks, the command buffer's upload buffer, the fence / EOP-bug BOs, the shadow-register and gfx init preambles.
   Application allocations are unchanged. Upstream chose VRAM ("SAM") here because visible VRAM was mostly free and the
   Darwin winsys reports no PCIe bandwidth. But the CPU reaches VRAM through a write-combined BAR, where reads are
   uncached, and clang stores zero dwords as `and $0, mem` (load + store): 1.8 us each into BAR VRAM, 0.4 ns into
   cached GTT, measured (task 034). That was about a third of a CPU core inside `radv_CmdDrawIndexed` in Safari's GPU
   process. The patch body carries no prose and the trailer `Generated-by: LLM`, as Mesa's `AGENTS.md` asks of
   AI-written commits; this README is its description.
7. `0023-radv-darwin-query-whether-a-fragment-shader-uses-a-set.patch` (task 040): one more Darwin export,
   `nvmtl_radv_fragment_uses_set_v1(VkPipeline, set)`: 1 or 0 from the compiled fragment shader's `desc_set_used_mask`
   (gathered from the optimised NIR, so a declared but dead descriptor reads as unused), negative when unknown. Read-only;
   nothing in RADV changes. Metal-plugin patch 0006 uses it; without it that plugin behaves as before.
8. `0024-radv-darwin-reuse-the-ib-bos-of-idle-command-buffers.patch` (task 041): on Darwin, the command-stream (IB) BOs of
   a reset or destroyed command buffer go to a per-winsys cache (at most 32 BOs and 32 MiB, oldest out first) and the
   next command stream takes one of the same size, placement and flags. A command buffer starts at 80 KiB and doubles, and
   each step was an IOKit create plus a CPU map: about 2.4 ms per frame at 6,000 canvas sprites. Only command buffers opt
   in (`cs_set_idle_release`), since Vulkan lets them be freed only once the GPU is done; queue preambles may still be in
   flight when RADV destroys them and are freed as before. Needs metal-plugin patch 0007, which no longer frees a command
   buffer whose completion it did not see.
9. `0025-vulkan-runtime-no-transfer-stage-in-the-transitions-.patch` (task 043): the automatic layout transitions of a
   render pass name the transfer stage only if the pass has a resolve attachment. Otherwise it made RADV wait in the command
   processor instead of in front of the depth/colour stages.
10. `0026-radv-darwin-query-what-a-graphics-pipeline-touches-b.patch` (task 043): Darwin export
   `nvmtl_radv_graphics_traits_v1(VkPipeline)`: bit 0 a shader writes memory, bit 1 the vertex stage reads an image,
   negative when unknown or when the pipeline has stages other than vertex and fragment. Metal-plugin patch 0008 uses it;
   without it that plugin keeps its full barriers.
11. `0027-radv-darwin-video-decode-on-navi31_xtx.patch` (task 045): Vulkan Video decode (H.264, HEVC, AV1, VP9) on VCN 4.0.
   Vermilion 0017 turned the decode queue on only for the canned device `navi31_xt`, so our `navi31_xtx` had none; now both
   have it. `navi31_xtx` reports the VCN firmware it runs, `0x09118010`. A VCN submission goes to the kext in parts of at most
   4 IBs, its limit. With no encoder built in, RADV on Darwin no longer offers an empty encode queue.
   No environment variable is needed; `RADV_DARWIN_VCN=0` turns video off. The build needs
   `-Dvideo-codecs=` with the decoders wanted (Vermilion's script has them). Test: `tools/vkvideo/`.

**Do not backport upstream's order of `num_rb` and `tcc_rb_non_coherent` (`ac_gpu_info.c`) for this card.** Here
`tcc_rb_non_coherent` is computed before `num_rb` is set, so it is always true and RADV writes back and invalidates L2 before
a drawn image is read. In upstream's order Navi31 (24 RBs, 24 TCC blocks) counts as coherent and RADV leaves that out.
Task 043 tried it, with the same rule for barriers that name no image and metal-plugin 0008: a mip level of a compressed
1800x1600 image, drawn and read by the next pass, came back with old 8x8 blocks in about 1 of 500 to 1,000 reads
(`rdna3_pass_hazard_test 2000 images`). The cause inside the GPU is not known.

```
git init mesa && cd mesa
git fetch --depth 1 https://gitlab.freedesktop.org/mesa/mesa.git f5cb8ee032adabef599ae892ec4e42d796b84da9
git checkout FETCH_HEAD
git am <vermilion>/patches/mesa/*.patch <rdna3-macos>/patches/mesa/*.patch
```

Build (macOS x86_64; meson >= 1.4, Python >= 3.10 with mako / pyyaml / markupsafe / packaging, ninja,
glslangValidator): Vermilion `scripts/build/radv.sh` options (`-Dvulkan-drivers=amd -Dllvm=disabled
-Dgallium-drivers= -Dplatforms= ...`), `ninja src/amd/vulkan/libvulkan_radeon.dylib`, `codesign -fs -`.

License: MIT, as Mesa (`LICENSES/MIT.txt` for 0018..0027; see `THIRD_PARTY_NOTICES.md`).
