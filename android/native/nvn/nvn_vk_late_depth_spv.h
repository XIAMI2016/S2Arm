// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../../../graphics/third_party/spirv_cross/spirv.h"

enum {
    NVK_FS_WRITES_DEPTH = 1, NVK_FS_EARLY_TESTS = 2, NVK_FS_SIDE_EFFECTS = 4, NVK_FS_UNSAFE_COVERAGE = 8,
};

// Scan the selected execution mode. Unusual observable coverage operations
// anywhere in the module are conservatively excluded from the late variant.
static unsigned nvk_late_depth_facts(const uint32_t *w, size_t n, const char *entry) {
    if (n < 5 || w[0] != SpvMagicNumber) return NVK_FS_UNSAFE_COVERAGE;
    unsigned facts = 0;
    uint32_t id = 0;
    for (size_t i = 5; i < n;) {
        const uint32_t *p = w + i;
        const unsigned wc = p[0] >> 16, op = p[0] & 0xffffu;
        if (!wc || wc > n - i) return NVK_FS_UNSAFE_COVERAGE;
        if (op == SpvOpEntryPoint && wc >= 4 && p[1] == SpvExecutionModelFragment) {
            const char *name = (const char *)(p + 3);
            if (!memchr(name, 0, (wc - 3) * sizeof(uint32_t))) return NVK_FS_UNSAFE_COVERAGE;
            if (!strcmp(name, entry)) id = p[2];
        } else if (op == SpvOpExecutionMode && wc >= 3 && id && p[1] == id) {
            if (p[2] == SpvExecutionModeDepthReplacing) facts |= NVK_FS_WRITES_DEPTH;
            if (p[2] == SpvExecutionModeEarlyFragmentTests) facts |= NVK_FS_EARLY_TESTS;
            if (p[2] == SpvExecutionModePostDepthCoverage || p[2] == SpvExecutionModeEarlyAndLateFragmentTestsAMD ||
                p[2] == SpvExecutionModeDepthGreater || p[2] == SpvExecutionModeDepthLess ||
                p[2] == SpvExecutionModeDepthUnchanged)
                facts |= NVK_FS_UNSAFE_COVERAGE;
        } else if ((op == SpvOpDecorate && wc == 4 && p[2] == SpvDecorationBuiltIn) ||
                   (op == SpvOpMemberDecorate && wc == 5 && p[3] == SpvDecorationBuiltIn)) {
            const uint32_t builtin = p[wc - 1];
            if (builtin == SpvBuiltInSampleMask || builtin == SpvBuiltInSampleId || builtin == SpvBuiltInSamplePosition ||
                builtin == SpvBuiltInHelperInvocation || builtin == SpvBuiltInFragStencilRefEXT)
                facts |= NVK_FS_UNSAFE_COVERAGE;
        } else if ((op >= SpvOpGroupNonUniformElect && op <= SpvOpGroupNonUniformQuadSwap) ||
                   op == SpvOpGroupNonUniformRotateKHR || op == SpvOpReadClockKHR ||
                   op == SpvOpBeginInvocationInterlockEXT || op == SpvOpEndInvocationInterlockEXT ||
                   op == SpvOpIsHelperInvocationEXT || op == SpvOpDemoteToHelperInvocation) {
            facts |= NVK_FS_UNSAFE_COVERAGE;
        }
        i += wc;
    }
    return facts | (id ? 0 : NVK_FS_UNSAFE_COVERAGE);
}

// Add FragDepth = FragCoord.z before each normal exit of the selected fragment
// entry point. Refuse inputs already writing depth or using a block built-in.
static int nvk_late_depth_rewrite(const uint32_t *src, size_t n, const char *entry,
                               uint32_t **words, size_t *count) {
    if (words) *words = NULL;
    if (count) *count = 0;
    if (n < 5 || src[0] != SpvMagicNumber || !src[3] || src[3] >= 0x3fffffu - 8u) return 0;
    uint32_t main_id = 0, fragcoord = 0, f32 = 0, vec4 = 0, in_ptr = 0, out_ptr = 0, func = 0;
    size_t ep = 0, ep_last = 0, types = 0, first_fn = 0, returns = 0;
    int listed = 0;
    for (size_t i = 5; i < n;) {
        const uint32_t *p = src + i;
        const unsigned wc = p[0] >> 16, op = p[0] & 0xffffu;
        if (!wc || wc > n - i) return 0;
        if (op == SpvOpEntryPoint && wc >= 4) {
            ep_last = i + wc;
            const char *name = (const char *)(p + 3);
            const size_t bytes = (wc - 3) * sizeof(uint32_t);
            const char *end = memchr(name, 0, bytes);
            if (!end) return 0;
            if (p[1] == SpvExecutionModelFragment && !strcmp(name, entry)) {
                ep = i;
                main_id = p[2];
            }
        } else if (op == SpvOpExecutionMode && wc >= 3 && main_id && p[1] == main_id &&
                   (p[2] == SpvExecutionModePostDepthCoverage || p[2] == SpvExecutionModeEarlyAndLateFragmentTestsAMD)) {
            return 0;
        } else if (op == SpvOpDecorate && wc == 4 && p[2] == SpvDecorationBuiltIn) {
            if (p[3] == SpvBuiltInFragDepth) return 0;
            if (p[3] == SpvBuiltInFragCoord) fragcoord = p[1];
        } else if (op == SpvOpMemberDecorate && wc == 5 && p[3] == SpvDecorationBuiltIn) {
            if (p[4] == SpvBuiltInFragCoord || p[4] == SpvBuiltInFragDepth) return 0;
        }
        if (!types && op >= SpvOpTypeVoid && op <= SpvOpTypeForwardPointer) types = i;
        if (op == SpvOpFunction && wc == 5) {
            if (!first_fn) first_fn = i;
            func = p[2];
        } else if (op == SpvOpFunctionEnd) func = 0;
        else if (op == SpvOpReturn && func && func == main_id) returns++;
        if (op == SpvOpTypeFloat && wc == 3 && p[2] == 32) f32 = p[1];
        if (op == SpvOpTypeVector && wc == 4 && p[2] == f32 && p[3] == 4) vec4 = p[1];
        if (op == SpvOpTypePointer && wc == 4) {
            if (p[2] == SpvStorageClassInput && vec4 && p[3] == vec4) in_ptr = p[1];
            if (p[2] == SpvStorageClassOutput && f32 && p[3] == f32) out_ptr = p[1];
        }
        i += wc;
    }
    if (!main_id || !types || !first_fn || !returns) return 0;
    if (fragcoord) {
        const char *name = (const char *)(src + ep + 3);
        const size_t start = ep + 3 + strlen(name) / 4 + 1;
        for (size_t j = start; j < ep + (src[ep] >> 16); j++) listed |= src[j] == fragcoord;
        int typed = 0;
        for (size_t i = types; i < first_fn; i += src[i] >> 16)
            if ((src[i] & 0xffffu) == SpvOpVariable && (src[i] >> 16) >= 4 &&
                src[i + 1] == in_ptr && src[i + 2] == fragcoord && src[i + 3] == SpvStorageClassInput)
                typed = 1;
        if (!typed) return 0;
    }
    if ((src[ep] >> 16) > 65533u || n > SIZE_MAX / sizeof(uint32_t) - 64 ||
        returns > (SIZE_MAX / sizeof(uint32_t) - n - 64) / 12 ||
        returns > (0x3fffffu - src[3] - 8u) / 2) return 0;
    if (!words || !count) return 1;   // 只核查是否可改写，装载时不生成代码。
    uint32_t *out = malloc((n + 64 + returns * 12) * sizeof *out);
    if (!out) return -1;
    memcpy(out, src, 5 * sizeof *out);
    size_t j = 5;
    uint32_t id = src[3];
    const int new_input = !fragcoord, new_float = !f32, new_vec4 = !vec4, new_in_ptr = !in_ptr, new_out_ptr = !out_ptr;
    if (new_float) f32 = id++;
    if (new_vec4) vec4 = id++;
    if (new_in_ptr) in_ptr = id++;
    if (new_out_ptr) out_ptr = id++;
    if (new_input) fragcoord = id++;
    const uint32_t fragdepth = id++;
#define NVK_FD_EMIT(op, len, ...) do { const uint32_t ins[] = {((len) << 16) | (op), __VA_ARGS__}; \
        memcpy(out + j, ins, sizeof ins); j += (len); } while (0)
    func = 0;
    for (size_t i = 5; i < n;) {
        const uint32_t *p = src + i;
        const unsigned wc = p[0] >> 16, op = p[0] & 0xffffu;
        if (i == ep_last) NVK_FD_EMIT(SpvOpExecutionMode, 3, main_id, SpvExecutionModeDepthReplacing);
        if (i == types) {
            if (new_input) NVK_FD_EMIT(SpvOpDecorate, 4, fragcoord, SpvDecorationBuiltIn, SpvBuiltInFragCoord);
            NVK_FD_EMIT(SpvOpDecorate, 4, fragdepth, SpvDecorationBuiltIn, SpvBuiltInFragDepth);
        }
        if (i == first_fn) {
            if (new_float) NVK_FD_EMIT(SpvOpTypeFloat, 3, f32, 32);
            if (new_vec4) NVK_FD_EMIT(SpvOpTypeVector, 4, vec4, f32, 4);
            if (new_in_ptr) NVK_FD_EMIT(SpvOpTypePointer, 4, in_ptr, SpvStorageClassInput, vec4);
            if (new_out_ptr) NVK_FD_EMIT(SpvOpTypePointer, 4, out_ptr, SpvStorageClassOutput, f32);
            if (new_input) NVK_FD_EMIT(SpvOpVariable, 4, in_ptr, fragcoord, SpvStorageClassInput);
            NVK_FD_EMIT(SpvOpVariable, 4, out_ptr, fragdepth, SpvStorageClassOutput);
        }
        if (i == ep) {
            memcpy(out + j, p, wc * sizeof *out);
            out[j] = ((wc + 1u + !listed) << 16) | SpvOpEntryPoint;
            j += wc;
            if (!listed) out[j++] = fragcoord;
            out[j++] = fragdepth;
        } else if (op != SpvOpExecutionMode || wc < 3 || p[1] != main_id ||
                   (p[2] != SpvExecutionModeEarlyFragmentTests && p[2] != SpvExecutionModeDepthReplacing)) {
            if (op == SpvOpFunction && wc == 5) func = p[2];
            else if (op == SpvOpFunctionEnd) func = 0;
            else if (op == SpvOpReturn && func == main_id) {
                const uint32_t v = id++, z = id++;
                NVK_FD_EMIT(SpvOpLoad, 4, vec4, v, fragcoord);
                NVK_FD_EMIT(SpvOpCompositeExtract, 5, f32, z, v, 2);
                NVK_FD_EMIT(SpvOpStore, 3, fragdepth, z);
            }
            memcpy(out + j, p, wc * sizeof *out);
            j += wc;
        }
        i += wc;
    }
#undef NVK_FD_EMIT
    out[3] = id;
    *words = out;
    *count = j;
    return 1;
}
