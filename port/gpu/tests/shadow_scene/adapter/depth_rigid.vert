// SPDX-License-Identifier: GPL-2.0-or-later
// The port's own depth-only vertex stage for rigid opaque casters (shadow scene, DepthVariant::RigidOpaque). No pixel stage.
#version 450
layout(push_constant, row_major) uniform Constants {
    mat4 clip_from_object; // Packet::clip_from_object, rows first
} pc;
layout(location = 0) in vec3 position;
void main() {
    gl_Position = pc.clip_from_object * vec4(position, 1.0);
}
