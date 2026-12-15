// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors
// From Vermilion src/video-decoder/phxdec_copy.h. Ours: no measurement calls, the time limit.
// phxdec_copy: GPU copy of a decoded picture (libavutil Vulkan frame) into a CVPixelBuffer's IOSurface, with each
// IOSurface imported as host memory once and reused (WP6 B6b). VideoToolbox's pixel buffer pool recycles a handful of
// surfaces, so after the first frames no import, GPU map, unmap or free happens per frame.
#pragma once
#include <CoreVideo/CoreVideo.h>
#include <libavutil/frame.h>

#define PHXDEC_GPU_TIMEOUT_NS 10000000000ull   // a picture or a copy that takes this long never finishes

typedef struct PhxCopier PhxCopier;

// hwdev: the AVBufferRef of the AV_HWDEVICE_TYPE_VULKAN device the frames come from. NULL if the device cannot do it
// (no VK_EXT_external_memory_host, no graphics queue).
PhxCopier *phx_copier_create(AVBufferRef *hwdev);
// Copies hw (a Vulkan frame, P010 or NV12) into the 2-plane pixel buffer pb. 0, or <0 (the caller falls back): -2 no
// surface / lock, -3 base or size not import-aligned, -4 host pointer refused, -5 buffer, -6 memory, -7 plane layout,
// -8 image count, -9 submit / wait.
int phx_copier_copy(PhxCopier *c, const AVFrame *hw, CVPixelBufferRef pb);
void phx_copier_destroy(PhxCopier *c);
