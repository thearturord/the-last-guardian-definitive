// SPDX-License-Identifier: GPL-2.0-or-later
// Alpha-tested depth (program 268b7235): discarded where the texture's alpha is below the reference; equal stays. No colour output.
#version 450
layout(push_constant, row_major) uniform Constants {
    mat4 clip_from_object;
    vec4 uv_transform;
    float alpha_reference;
    uint use_list;
} pc;
layout(location = 0) in vec2 alpha_uv;
layout(set = 1, binding = 0) uniform sampler2D albedo;
void main() {
    if (pc.alpha_reference > texture(albedo, alpha_uv).a) discard;
}
