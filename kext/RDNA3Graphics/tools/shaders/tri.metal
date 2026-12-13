// SPDX-License-Identifier: MIT
// rdna3_msl_test 3D: one triangle from [[vertex_id]] (no vertex buffer), solid orange (255, 128, 0, 255).
// 256x256 target: (128,32) (32,224) (224,224) in pixels. Metal NDC has +y up, so y_ndc = 1 - y_px / 128.
#include <metal_stdlib>
using namespace metal;

struct VOut {
	float4 position [[position]];
};

vertex VOut tri_vs(uint vid [[vertex_id]])
{
	const float2 kPos[3] = {float2(0.0, 0.75), float2(-0.75, -0.75), float2(0.75, -0.75)};
	VOut o;
	o.position = float4(kPos[vid], 0.0, 1.0);
	return o;
}

fragment float4 tri_fs(VOut in [[stage_in]])
{
	return float4(1.0, 128.0 / 255.0, 0.0, 1.0);
}
