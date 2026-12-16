// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(set = 0, binding = 4) uniform FsUbo {
    vec4 scale;
} u_fs;
layout(set = 0, binding = 10) uniform sampler2D u_tex;
layout(set = 0, binding = 52) uniform FsSupport {
    vec4 pad;
} u_fsup;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_col;
void main() {
    vec4 t = texture(u_tex, v_uv);
    o_col = vec4(clamp(t.rgb * u_fs.scale.rgb + u_fsup.pad.rgb * 0.0, 0.0, 1.0), 1.0);
}
