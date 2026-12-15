# FFmpeg n7.1 patches for the video decoder

On `n7.1` (`b08d7969c550a804a59511c7b83f2dd8cc0499b8`), applied in order by
[`userland/video-decoder/build_ffmpeg.sh`](../../userland/video-decoder/build_ffmpeg.sh) to a copy of the source.
License: LGPL-2.1-or-later, like the files they change (`LICENSES/LGPL-2.1-or-later.txt`).

| Patch | From | What |
|---|---|---|
| 0001 | Vermilion `patches/ffmpeg/0001`, unchanged | HEVC: Vulkan changes the decoder needs, and output in decode order with `LOW_DELAY` |
| 0002 | rdna3-macos | H.264: output in decode order with `LOW_DELAY` |

FFmpeg itself is not vendored (`third_party/ffmpeg-n7.1/` is ignored by git). The build uses no GPL or nonfree part.
