// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#version 450
layout(location = 9) noperspective in vec4 missing;
layout(location = 0) out vec4 color;
void main() {
    // Check the float values before color attachment conversion can round them.
    color = all(equal(missing, vec4(0, 0, 0, 1))) ? missing : vec4(1, 0, 1, 1);
}
