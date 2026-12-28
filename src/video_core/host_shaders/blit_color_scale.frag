// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(binding = 0) uniform sampler2D tex;

layout(location = 0) in vec2 texcoord;
layout(location = 0) out vec4 color;

layout(constant_id = 2) const float SCALE = 2.0;

// Copy that scales each color channel by a constant (Pokemon Z-A upscale fallback: the game's
// metering expects the network's output a few times brighter than its scene colour).
void main() {
    const vec4 value = textureLod(tex, texcoord, 0);
    color = vec4(value.rgb * SCALE, value.a);
}
