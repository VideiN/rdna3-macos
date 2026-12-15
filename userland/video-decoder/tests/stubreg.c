// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Vermilion contributors
// Copyright (c) 2026 rdna3-macos contributors
// stubreg.dylib (test only), from Vermilion src/video-decoder/vtbundle/stubreg.c: registers the factory of the static
// bundle (its executable is named by PHXVT_STUB) in this process, so that rdna3_vtdec_test runs the whole chain
// stub -> libphxdec_hevc.dylib without an installed bundle. PHXDEC_LIB=.../stubreg.dylib rdna3_vtdec_test <movie>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

extern OSStatus VTRegisterVideoDecoderWithInfo(FourCharCode codec, CFDictionaryRef info, void *factory);

__attribute__((visibility("default"))) OSStatus phxdec_register(void)
{
    const char *path = getenv("PHXVT_STUB");
    void *lib = path ? dlopen(path, RTLD_NOW | RTLD_LOCAL) : NULL;
    void *factory = lib ? dlsym(lib, "PhxVideoDecoder_CreateInstance") : NULL;
    if (!factory) {
        fprintf(stderr, "stubreg: %s\n", lib ? "no factory" : path ? dlerror() : "PHXVT_STUB is not set");
        return -1;
    }
    int rating = 2000;
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &rating);
    const void *keys[] = {CFSTR("CMClassImplementationID"), CFSTR("VTRating"), CFSTR("VTIsHardwareAccelerated")};
    const void *values[] = {CFSTR("com.phx.videodecoder.stubtest"), number, kCFBooleanTrue};
    CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const FourCharCode codecs[] = {'avc1', 'hvc1', 'hev1', 'av01'};
    OSStatus st = 0;
    for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]) && !st; i++)
        st = VTRegisterVideoDecoderWithInfo(codecs[i], info, factory);
    CFRelease(info);
    CFRelease(number);
    return st;
}
