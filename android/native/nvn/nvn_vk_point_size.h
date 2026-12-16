// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Vertex point size only where points are rasterized (OHOS only).
//
// Vulkan reads the vertex PointSize builtin only when the pipeline rasterizes points
// (point topology, or polygon mode POINT). The translator always declares it in the
// gl_PerVertex output block. On Huawei Maleoon 916 the vertex -> fragment interface is
// 12 slots in practice (position, point size and each clip distance take one); a vertex
// shader with 10 generic outputs + position + point size + one clip distance fails pipeline
// creation with VK_ERROR_OUT_OF_HOST_MEMORY, and the same shader without point size builds.
//
// The fix lives here, on the device, and not in the translator: the translator's sources
// are hashed into every shader identity (direct compiler closure, dmsh xlate_fp), so a
// translator edit would re-key every published library on every platform. Android and macOS
// never call the rewrite (nvk_point_size_wanted is 0 there), so their modules stay
// byte-identical; on OHOS the version below is mixed into program keys.
//
// nvn_vk_drop_point_size: removes the PointSize member from the output gl_PerVertex block
// of a single-entry Vertex module. The struct loses the member, member decorations / names
// above it shift down, access chains that select a later member get the index minus one
// (an existing constant of the same type; none -> unchanged),
// and the access chains that select PointSize are removed with the stores through them
// (the stored value is dead and stays as dead code). Anything outside that shape (a second
// entry point, transform feedback, the block type used by another variable or storage class,
// a PointSize pointer used other than as a store target, a non-constant member index) ->
// unchanged, *why names the shape. Uses are found per operand (nvk_ps_id_word): literal positions
// (constant values, composite indexes, memory operands, ...) never count as uses.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Bumped whenever the rewrite's output changes; part of the OHOS program / library keys.
#define NVK_POINT_SIZE_PASS_VERSION 1u

// Whether this draw's vertex module should lose PointSize: OHOS only, the draw does not
// rasterize points (topology points = 0 / polygon mode POINT are passed in as points),
// the vertex stage feeds the fragment stage directly (stages = VS | FS only), and point
// size is not captured by transform feedback.
static inline int nvk_point_size_wanted(int rasterizes_points, uint32_t stages, int transform_feedback) {
#if defined(__OHOS__)
    return !rasterizes_points && stages == 3u && !transform_feedback;
#else
    (void)rasterizes_points; (void)stages; (void)transform_feedback;
    return 0;
#endif
}

enum { NVK_PS_UNCHANGED = 0, NVK_PS_REWRITTEN = 1 };

// Whether word k (1-based within the instruction) of opcode op can hold an <id>. Literal positions of the
// instructions that carry literals are excluded so a constant's value, a composite index or a memory-operand
// mask that happens to equal an id is not taken for a use of it; every other position counts as an id
// (conservative: an unknown opcode can only make the rewrite give up, never make it miss a use).
static int nvk_ps_id_word(uint32_t op, uint32_t k) {
    switch (op) {
    case 3: case 4: case 7: case 8: case 10: case 11: case 14: case 16: case 17: case 331:
        return 0;               // OpSource / SourceExtension / String / Line / Extension / ExtInstImport / MemoryModel / ExecutionMode / Capability / ModuleProcessed
    case 12: return k != 4;     // OpExtInst: <type> <result> <set> instruction-number <operands...>
    case 21: case 22: return k < 2;           // OpTypeInt / OpTypeFloat: width, signedness / encoding
    case 23: case 24: return k < 3;           // OpTypeVector / OpTypeMatrix: component / column count
    case 25: return k < 3;                    // OpTypeImage: dim, depth, arrayed, ms, sampled, format, access
    case 32: return k != 2;                   // OpTypePointer: storage class
    case 43: case 50: return k < 3;           // OpConstant / OpSpecConstant: the value words
    case 51: return k != 3;                   // OpSpecConstantOp: the opcode
    case 54: return k != 3;                   // OpFunction: function control
    case 59: return k != 3;                   // OpVariable: storage class
    case 61: return k < 4;                    // OpLoad: memory operands
    case 62: case 63: return k < 3;           // OpStore / OpCopyMemory: memory operands
    case 79: return k < 5;                    // OpVectorShuffle: components
    case 81: return k < 4;                    // OpCompositeExtract: indexes
    case 82: return k < 5;                    // OpCompositeInsert: indexes
    case 246: return k < 3;                   // OpLoopMerge: loop control and its parameters
    case 247: return k < 2;                   // OpSelectionMerge: selection control
    case 250: return k < 4;                   // OpBranchConditional: branch weights
    case 251: return k < 3 || (k - 3) % 2;    // OpSwitch: selector, default, then literal / label pairs (32-bit selector)
    default: return 1;
    }
}

static uint32_t *nvn_vk_drop_point_size(const uint32_t *w, uint32_t n, uint32_t *out_n, int *status, const char **why) {
    enum { OpName = 5, OpMemberName = 6, OpEntryPoint = 15, OpExecutionMode = 16, OpTypeInt = 21,
           OpTypeStruct = 30, OpTypePointer = 32, OpConstant = 43, OpVariable = 59, OpStore = 62,
           OpAccessChain = 65, OpInBoundsAccessChain = 66, OpDecorate = 71, OpMemberDecorate = 72 };
    enum { ModeXfb = 11, DecBuiltIn = 11, BuiltInPointSize = 1, ScOutput = 3, ModelVertex = 0 };
    *status = NVK_PS_UNCHANGED; *out_n = 0; *why = "";
    if (!w || n < 5 || w[0] != 0x07230203u) { *why = "not a SPIR-V module"; return NULL; }
    const uint32_t bound = w[3];
    // Pass 1: shape.
    uint32_t entries = 0, model = ~0u, st = 0, member = ~0u, ptr = 0, var = 0, nvars = 0;
    for (uint32_t i = 5; i < n;) {
        const uint32_t len = w[i] >> 16, op = w[i] & 0xffffu;
        if (!len || i + len > n) { *why = "truncated instruction"; return NULL; }
        if (op == OpEntryPoint && len >= 3) { entries++; model = w[i + 1]; }
        else if (op == OpExecutionMode && len >= 3 && w[i + 2] == ModeXfb) { *why = "transform feedback"; return NULL; }
        else if (op == OpMemberDecorate && len >= 5 && w[i + 3] == DecBuiltIn && w[i + 4] == BuiltInPointSize) {
            if (st) { *why = "two PointSize members"; return NULL; }
            st = w[i + 1]; member = w[i + 2];
        }
        i += len;
    }
    if (entries != 1 || model != ModelVertex) { *why = "not a single-entry vertex module"; return NULL; }
    if (!st) { *why = "no PointSize member"; return NULL; }
    for (uint32_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t len = w[i] >> 16, op = w[i] & 0xffffu;
        if (op == OpTypePointer && len == 4 && w[i + 3] == st) {
            if (w[i + 2] != ScOutput || ptr) { *why = "block type behind another pointer"; return NULL; }
            ptr = w[i + 1];
        } else if (op == OpVariable && len >= 4 && w[i + 1] == ptr && ptr) { var = w[i + 2]; nvars++; }
    }
    if (!ptr || nvars != 1) { *why = "output block variable not found once"; return NULL; }
    // Constants: value lookup for member indices (32-bit integer types only).
    uint32_t *cval = calloc(bound, sizeof *cval), *ctype = calloc(bound, sizeof *ctype);
    uint8_t *isint = calloc(bound, 1), *isconst = calloc(bound, 1), *dead = calloc(bound, 1);
    uint32_t *fix = calloc(bound, sizeof *fix);   // access chain id -> 1 when its member index must drop by one
    uint32_t *out = NULL;
    if (!cval || !ctype || !isint || !isconst || !dead || !fix) { *why = "out of memory"; goto done; }
    for (uint32_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t len = w[i] >> 16, op = w[i] & 0xffffu;
        if (op == OpTypeInt && len == 4 && w[i + 1] < bound && w[i + 2] == 32) isint[w[i + 1]] = 1;
        else if (op == OpConstant && len == 4 && w[i + 2] < bound && w[i + 1] < bound && isint[w[i + 1]]) {
            isconst[w[i + 2]] = 1; cval[w[i + 2]] = w[i + 3]; ctype[w[i + 2]] = w[i + 1];
        }
    }
    // Pass 2: uses of the block variable and of the PointSize pointers.
    for (uint32_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t len = w[i] >> 16, op = w[i] & 0xffffu;
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 5 && w[i + 3] == var) {
            const uint32_t idx = w[i + 4];
            if (idx >= bound || !isconst[idx]) { *why = "non-constant member index"; goto done; }
            if (cval[idx] == member) {
                if (len != 5) { *why = "PointSize chain goes deeper"; goto done; }
                dead[w[i + 2]] = 1;
            } else if (cval[idx] > member) { fix[w[i + 2]] = 1; }
        }
    }
    for (uint32_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t len = w[i] >> 16, op = w[i] & 0xffffu;
        if (op == OpEntryPoint || op == OpName || op == OpDecorate || op == OpMemberDecorate || op == OpMemberName) continue;
        const int chain_def = (op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 5 && w[i + 3] == var;
        for (uint32_t k = 1; k < len; k++) {
            if (!nvk_ps_id_word(op, k)) continue;
            const uint32_t v = w[i + k];
            if (v == var && !(chain_def && k == 3) && !(op == OpVariable && k == 2)) { *why = "block variable used other than through a constant access chain"; goto done; }
            if (v < bound && dead[v] && !(chain_def && k == 2) && !(op == OpStore && k == 1)) { *why = "PointSize pointer used other than as a store target"; goto done; }
        }
    }
    // Output: copy, dropping / rewriting (the module only shrinks; no new ids).
    out = malloc((size_t)n * sizeof *out);
    if (!out) { *why = "out of memory"; goto done; }
    uint32_t o = 5;
    uint32_t *minus = calloc(bound, sizeof *minus);   // constant id -> id of (value - 1) of the same type
    if (!minus) { free(out); out = NULL; *why = "out of memory"; goto done; }
    for (uint32_t i = 5; i < n; i += w[i] >> 16) {   // reuse existing (value - 1) constants of the same type
        const uint32_t len = w[i] >> 16, op = w[i] & 0xffffu;
        if (!((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 5 && w[i + 3] == var && fix[w[i + 2]])) continue;
        const uint32_t c = w[i + 4];
        for (uint32_t j = 0; j < bound && !minus[c]; j++)
            if (isconst[j] && ctype[j] == ctype[c] && cval[j] == cval[c] - 1u) minus[c] = j;
    }
    for (uint32_t i = 5; i < n; i += w[i] >> 16) {   // every later-member chain needs an existing (index - 1) constant
        const uint32_t len = w[i] >> 16, op = w[i] & 0xffffu;
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 5 && w[i + 3] == var && fix[w[i + 2]] && !minus[w[i + 4]]) {
            free(minus); free(out); out = NULL; *why = "no (index - 1) constant of the same type"; goto done;
        }
    }
    memcpy(out, w, 5 * sizeof *out);
    for (uint32_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t len = w[i] >> 16, op = w[i] & 0xffffu;
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 5 && dead[w[i + 2]]) continue;
        if (op == OpStore && len >= 3 && w[i + 1] < bound && dead[w[i + 1]]) continue;
        if ((op == OpName || op == OpDecorate) && len >= 2 && w[i + 1] < bound && dead[w[i + 1]]) continue;
        if ((op == OpMemberDecorate || op == OpMemberName) && len >= 3 && w[i + 1] == st) {
            if (w[i + 2] == member) continue;
            memcpy(out + o, w + i, len * sizeof *out);
            if (w[i + 2] > member) out[o + 2]--;
            o += len; continue;
        }
        if (op == OpTypeStruct && w[i + 1] == st) {
            out[o] = ((len - 1) << 16) | op; out[o + 1] = w[i + 1];
            uint32_t q = o + 2;
            for (uint32_t k = 2; k < len; k++) if (k - 2 != member) out[q++] = w[i + k];
            o = q; continue;
        }
        memcpy(out + o, w + i, len * sizeof *out);
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 5 && w[i + 3] == var && fix[w[i + 2]])
            out[o + 4] = minus[w[i + 4]];
        o += len;
    }
    free(minus);
    *out_n = o; *status = NVK_PS_REWRITTEN;
done:
    free(cval); free(ctype); free(isint); free(isconst); free(dead); free(fix);
    return out;
}
