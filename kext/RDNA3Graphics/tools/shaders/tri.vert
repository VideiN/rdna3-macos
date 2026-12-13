// SPDX-License-Identifier: MIT
// rdna3_vk_test Test 3: one triangle from gl_VertexIndex, no vertex buffer.
// 256x256 target: (128,32) (32,224) (224,224) in pixels -> NDC = p / 128 - 1.
#version 450
const vec2 kPos[3] = vec2[3](vec2(0.0, -0.75), vec2(-0.75, 0.75), vec2(0.75, 0.75));
void main()
{
	gl_Position = vec4(kPos[gl_VertexIndex], 0.0, 1.0);
}
