# VideoToolbox hardware decoder on VCN 4.0

`libphxdec_hevc.dylib` gives macOS programs hardware video decoding on the RX 7900 XTX: VideoToolbox -> this library ->
FFmpeg n7.1 (Vulkan Video) -> RADV (`patches/mesa/0027`) -> `RDNA3Graphics.kext` -> VCN 4.0. Pictures are decoded in
Hi-VRAM and copied by the GPU into the `IOSurface`-backed `CVPixelBuffer` that VideoToolbox hands out.

Adapted from Vermilion `src/video-decoder` (MIT). FFmpeg is LGPL-2.1-or-later and is not vendored: `build_ffmpeg.sh` builds
two separate, replaceable shared libraries from the n7.1 source and [`../../patches/ffmpeg`](../../patches/ffmpeg).

| Codec | Sample types | Output | Largest picture |
|---|---|---|---|
| H.264 8-bit 4:2:0, progressive | `avc1` | `420v` / `420f` | 4096x4096 |
| HEVC Main, Main 10 | `hvc1`, `hev1` | `420v` / `420f`, `x420` / `xf20` | 8192x4352 |
| AV1 Main, 8 and 10-bit | `av01` | the same | 8192x4352 |

Refused when the session starts, so that VideoToolbox takes Apple's decoder instead: interlaced, HEVC with alpha, 4:2:2 and
4:4:4, pictures under 128x128. VP9 is not there: FFmpeg has no Vulkan VP9 decoder before 8.0.

## How a program gets it

`NVMTLDriver` opens `NVMTLDriver.bundle/Contents/MacOS/libphxdec_hevc.dylib` and calls `phxdec_register` in every process
that has a Metal device, except WindowServer. From then on `VTDecompressionSession` picks it in that process, and
`VTIsHardwareDecodeSupported` answers yes for `avc1`, `hvc1` and `av01`.

`PhxVideoDecoder.bundle` is the other way, a static plug-in for processes without a Metal device (`VTDecoderXPCService`).
It is built but not installed, because of where it would have to go (macOS 26, read from VideoToolbox and tried in a
test process):

- `/Library/Video/Plug-Ins` is scanned with signature checks on: an ad-hoc signed bundle is dropped without a message.
- `/System/Library/Video/Plug-Ins` is scanned without them, but lies on the sealed system volume.

## Switching it off

`sudo touch <PhxGPU>/nvmtl/phxdec-off` (or `/Library/GPUBundles/nvmtl/phxdec-off`) stops new sessions at once;
`phxdec-off-h264`, `phxdec-off-hevc` and `phxdec-off-av1` stop one codec. Move the file away to switch it on again.
Session events go to the unified log as `phxdec[<program>]`, and to stderr with `PHXDEC_LOG=1`.

## Build and test (on the Mac)

```sh
export VULKAN_HEADERS=<mesa>/include
sh build_ffmpeg.sh <FFmpeg n7.1 source> <work>
sh build.sh <work>/prefix <out>
```

| Test | What it checks |
|---|---|
| `rdna3_vtdec_test <movie>` | every picture against Apple's software decoder (or `-ref x.yuv`), order, speed, pacing |
| `tests/sigkill_test.sh <out> <movies>` | `SIGKILL` in the middle of a decode; the kext's fault and leak counters; the next decode |
| `tests/plugin_test.sh <prefix> <NVMTLDriver.bundle> <work dir> <movies>` | the static plug-in's code, the off switches, damaged movies |
| `rdna3_iosurface_yuv_test` | `420v`, `420f`, `x420`, `BGRA` surfaces through Metal and `VTPixelTransferSession` (task 047 part A) |
| `mkmovie` | makes test movies from raw pictures or elementary streams |

Installer: [`../accel-kext/install_video_047.sh`](../accel-kext/install_video_047.sh).

## Known limits

- When VCN is idle for about 1 ms between pictures the SMU lowers its clock, and a 4K picture takes about 13 ms instead of 4.4.
  Decoding ahead hides this at full speed. Paced at 60 pictures a second, 4K AV1 keeps up, but single pictures were up to
  about 100 ms late (a sample can carry several hidden pictures).
- VideoToolbox's own pixel transfer computes in half floats: an `x420` copy can come out 1/65535 low, below the 10 bits used.
