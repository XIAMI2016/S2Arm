// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(set = 0, binding = 4) uniform FsUboB {
    uvec4 magic;
} u_b;
layout(set = 0, binding = 16) buffer FsSsbo {
    uint out_val[4];
} s_out;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_col;
void main() {
    s_out.out_val[0] = u_b.magic.x;
    s_out.out_val[1] = u_b.magic.y;
    s_out.out_val[2] = u_b.magic.z;
    s_out.out_val[3] = u_b.magic.w;
    o_col = vec4(0.25, 0.5, 0.75, 1.0);
}
