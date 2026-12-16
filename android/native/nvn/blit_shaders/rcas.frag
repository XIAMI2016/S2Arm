// SPDX-License-Identifier: MIT
// Copyright (C) 2026 Advanced Micro Devices, Inc. (RCAS port; see nvn_vk_easu_license.txt)
//
// RCAS (Robust Contrast-Adaptive Sharpening) from AMD FidelityFX FSR1, fragment-pass port.
// Upstream: GPUOpen-LibrariesAndSDKs/FidelityFX-SDK
//   Kits/FidelityFX/upscalers/fsr3/include/gpu/fsr1/ffx_fsr1.h (FsrRcasF, FP32 path)
// Runs after EASU: reads the EASU output (same size as the destination rect) with texelFetch
// and writes the sharpened pixel into the swapchain image.
// Differences from upstream:
//   * the medium-precision reciprocal approximations are exact 1.0/x;
//   * the two limiter divides are guarded away from zero (a flat white or black ring would
//     otherwise give 0 * INF = NaN; AMD's approximations happen to return finite values there);
//   * colour math runs at mediump (FP16 on Mali, the role of AMD's FsrRcasH); the divide guards
//     are 1/4096 so they stay normal FP16 numbers;
//   * FSR_RCAS_DENOISE is on (grainy game output, e.g. dithered alpha, would otherwise be amplified).

#version 450
precision mediump float;
precision highp int;

layout(location = 0) out mediump vec4 fragColor;

layout(set = 0, binding = 0) uniform mediump sampler2D srcTex;   // EASU output, sampled with texelFetch only

layout(push_constant) uniform RcasPc {
    highp vec2 dstOrigin;  // destination rect origin in framebuffer pixels
    highp vec2 srcMax;     // EASU output size minus one (clamp bound for the 5 taps)
    float sharp;     // exp2(-sharpness_in_stops); 1.0 = strongest
    uint encodeSrgb; // 1 = destination is a non-sRGB UNORM image; write sRGB-encoded bytes
} pc;

#define FSR_RCAS_LIMIT (0.25 - (1.0 / 16.0))

vec3 srgbEncode(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055;
    return mix(hi, lo, lessThanEqual(c, vec3(0.0031308)));
}

vec3 tap(ivec2 p) {
    p = clamp(p, ivec2(0), ivec2(pc.srcMax));
    return texelFetch(srcTex, p, 0).rgb;
}

float fmax3(float a, float b, float c) { return max(a, max(b, c)); }
float fmin3(float a, float b, float c) { return min(a, min(b, c)); }

void main() {
    ivec2 sp = ivec2(gl_FragCoord.xy - pc.dstOrigin);
    //   b
    // d e f
    //   h
    vec3 b = tap(sp + ivec2(0, -1));
    vec3 d = tap(sp + ivec2(-1, 0));
    vec3 e = tap(sp);
    vec3 f = tap(sp + ivec2(1, 0));
    vec3 h = tap(sp + ivec2(0, 1));

    // Luma times 2.
    float bL = b.b * 0.5 + (b.r * 0.5 + b.g);
    float dL = d.b * 0.5 + (d.r * 0.5 + d.g);
    float eL = e.b * 0.5 + (e.r * 0.5 + e.g);
    float fL = f.b * 0.5 + (f.r * 0.5 + f.g);
    float hL = h.b * 0.5 + (h.r * 0.5 + h.g);

    // Noise detection.
    float nz = 0.25 * bL + 0.25 * dL + 0.25 * fL + 0.25 * hL - eL;
    float range = max(fmax3(bL, dL, eL), max(fL, hL)) - min(fmin3(bL, dL, eL), min(fL, hL));
    nz = clamp(abs(nz) / max(range, 1.0 / 4096.0), 0.0, 1.0);
    nz = -0.5 * nz + 1.0;

    // Min and max of ring.
    vec3 mn4 = min(min(b, d), min(f, h));
    vec3 mx4 = max(max(b, d), max(f, h));

    // Limiters.
    const vec2 peakC = vec2(1.0, -4.0);
    vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1.0 / 4096.0));
    vec3 hitMax = (peakC.x - max(mx4, e)) / min(4.0 * mn4 + peakC.y, vec3(-1.0 / 4096.0));
    vec3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-FSR_RCAS_LIMIT, min(fmax3(lobeRGB.r, lobeRGB.g, lobeRGB.b), 0.0)) * pc.sharp;

    // Noise removal (FSR_RCAS_DENOISE).
    lobe *= nz;

    // Resolve.
    float rcpL = 1.0 / (4.0 * lobe + 1.0);
    vec3 pix = (lobe * b + lobe * d + lobe * h + lobe * f + e) * rcpL;
    pix = clamp(pix, 0.0, 1.0);
    if (pc.encodeSrgb != 0u) pix = srgbEncode(pix);
    fragColor = vec4(pix, 1.0);
}
