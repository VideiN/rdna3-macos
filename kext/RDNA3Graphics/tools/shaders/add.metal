// SPDX-License-Identifier: MIT
// rdna3_msl_test compute: the metaltest.m kernel, c[i] = a[i] + b[i]
#include <metal_stdlib>
using namespace metal;

kernel void add(device const float *a [[buffer(0)]],
                device const float *b [[buffer(1)]],
                device float *c [[buffer(2)]],
                uint i [[thread_position_in_grid]])
{
	c[i] = a[i] + b[i];
}
