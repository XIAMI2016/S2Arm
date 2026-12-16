// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(set = 0, binding = 0) uniform VsUbo {
    vec4 off;
} u_vs;
layout(set = 0, binding = 48) uniform VsSupport {
    vec4 pad;
} u_vsup;
layout(location = 0) out vec2 v_uv;
void main() {
    vec2 p[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    vec2 pos = p[gl_VertexIndex % 3] + u_vs.off.xy + u_vsup.pad.xy * 0.0;
    gl_Position = vec4(pos, 0.0, 1.0);
    v_uv = vec2(0.5, 0.5);
}
