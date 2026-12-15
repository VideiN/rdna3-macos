// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors
// Copyright (c) 2026 rdna3-macos contributors
// PhxVideoDecoder.bundle's executable: a static VideoToolbox decoder plug-in, from Vermilion
// src/video-decoder/vtbundle/phxvt_stub.c. VideoToolbox reads the bundle's Info.plist in every client; this file links
// nothing heavy, and opens libphxdec_hevc.dylib (FFmpeg + RADV) only when a decoder is created. Ours: the paths.
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include "../phxdec_paths.h"

#define LIB "NVMTLDriver.bundle/Contents/MacOS/libphxdec_hevc.dylib"
enum { kNoDecoder = -12906 };   // kVTCouldNotFindVideoDecoderErr
typedef int32_t (*phx_factory)(uint32_t codec, CFAllocatorRef alloc, void **out);

__attribute__((visibility("default"))) int32_t PhxVideoDecoder_CreateInstance(uint32_t codec, CFAllocatorRef alloc, void **out)
{
    static phx_factory factory;
    static dispatch_once_t once;
    if (phx_switched_off("phxdec-off"))
        return kNoDecoder;
    dispatch_once(&once, ^{
        void *h = dlopen(PHX_GPU "/" LIB, RTLD_NOW | RTLD_LOCAL);
        if (!h)
            h = dlopen("/Library/GPUBundles/" LIB, RTLD_NOW | RTLD_LOCAL);
        if (h)
            factory = (phx_factory)dlsym(h, "PhxDecHEVC_CreateInstance");
    });
    return factory ? factory(codec, alloc, out) : kNoDecoder;
}
