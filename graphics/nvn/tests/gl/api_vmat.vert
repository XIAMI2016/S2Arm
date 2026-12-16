#version 320 es
in vec2 aPos;
in vec3 aCol;
uniform vec2 uOff;
struct Lit { vec3 c; float k; };
out mat3 vM;
out vec2 vA[2];
out Lit vS;
out VS_OUT { mat2 tbn; } vs_out;
out vec3 vCol;
void main() {
    vM = mat3(vec3(0.0, 1.0, 0.0), vec3(1.0, 0.0, 0.0), vec3(0.0, 0.0, 1.0));
    vA[0] = vec2(0.0, 0.0); vA[1] = vec2(0.0, 0.5);
    vS.c = vec3(0.0, 0.0, 0.25); vS.k = 2.0;
    vs_out.tbn = mat2(0.0, 0.0, 0.0, 0.5);
    vCol = aCol;
    gl_Position = vec4(aPos + uOff, 0.0, 1.0);
}
