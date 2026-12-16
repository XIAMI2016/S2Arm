// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(set = 0, binding = 0, std430) writeonly buffer DrawArgs {
    uvec4 args;
};
layout(location = 0) out vec4 out_color;
void main() {
    args = uvec4(3, 1, 0, 0);
    out_color = vec4(0.0, 1.0, 0.0, 1.0);
}
