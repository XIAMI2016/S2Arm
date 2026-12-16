#version 320 es
precision highp float;
struct Lit { vec3 c; float k; };
in VS_OUT { mat2 tbn; } fs_in;
in Lit vS;
in vec2 vA[2];
in vec3 vCol;
in mat3 vM;
uniform vec4 uTint;
out vec4 oColor;
void main() {
    vec3 c = vM * vCol;
    c.r = vA[1].y;
    c.b = vS.c.b * vS.k * fs_in.tbn[1][1];
    oColor = vec4(c, 1.0) * uTint;
}
