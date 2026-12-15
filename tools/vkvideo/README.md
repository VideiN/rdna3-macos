# Vulkan Video decode test

`rdna3_vkvideo_test` decodes a clip on VCN through `libvulkan_radeon.dylib` and compares every picture with a software
decoder's. Clips are generated (`clipgen.h`), none are stored here.

| File | Runs on | Purpose |
|---|---|---|
| `vtclip.m` | macOS | H.264, HEVC 8/10-bit clip and reference, by VideoToolbox's software codecs |
| `xiphclip.c` | Linux | AV1 and VP9 8/10-bit clip and reference, by the installed libaom / libvpx |
| `rdna3_vkvideo_test.cpp`, `parse.hpp` | macOS | the test |

```
vtclip hevc10 3840 2160 30 c.bit c.yuv
rdna3_vkvideo_test libvulkan_radeon.dylib c.bit c.yuv            # compare
rdna3_vkvideo_test libvulkan_radeon.dylib c.bit --perf 20        # throughput
```

The build line is at the top of each source file. `parse.hpp` stops with a message on syntax the clips do not use: interlace,
scaling lists, film grain, reference scaling.
