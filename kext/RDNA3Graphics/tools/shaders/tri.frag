// SPDX-License-Identifier: MIT
// rdna3_vk_test Test 3: solid orange (255, 128, 0, 255) in R8G8B8A8_UNORM.
#version 450
layout(location = 0) out vec4 color;
void main()
{
	color = vec4(1.0, 128.0 / 255.0, 0.0, 1.0);
}
