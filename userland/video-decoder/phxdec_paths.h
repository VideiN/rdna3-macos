// SPDX-License-Identifier: MIT
// Copyright (c) 2026 rdna3-macos contributors
// Where the GPU files are: the PhxGPU directory, which sandboxed processes may read, then /Library/GPUBundles.
#pragma once
#include <stdio.h>
#include <unistd.h>
#ifndef PHX_GPU   // a test build may name another directory
#define PHX_GPU "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
#endif
#define PHX_NVMTL_DIRS 2
static const char *const phx_nvmtl_dirs[PHX_NVMTL_DIRS] = {PHX_GPU "/nvmtl", "/Library/GPUBundles/nvmtl"};

static inline int phx_switched_off(const char *file)
{
    char path[256];
    for (int i = 0; i < PHX_NVMTL_DIRS; i++) {
        snprintf(path, sizeof(path), "%s/%s", phx_nvmtl_dirs[i], file);
        if (access(path, F_OK) == 0)
            return 1;
    }
    return 0;
}
