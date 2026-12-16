// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Packed-row layout and gather reuse are based on Swap2-Native's HMMA lowering:
// https://github.com/mamcjr/Swap2-Native/blob/55bc8187c032c2e9bf0a34c0f86d1107f5c79fca/dm/gfx/tools/vk_android_spv.py
// That code is under the MIT License:
//
// Copyright (c) 2026 Swap2-Native contributors
// Copyright (c) 2026 moceure (Banana Native)
// Copyright (c) 2026 seedds
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
#pragma once
#include "../direct/spirv_result.h"
#include "../../../graphics/third_party/spirv_cross/GLSL.std.450.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct nvk_hmma_shape {
    uint32_t begin, end, first_function, scratch, scratch_decl, scratch_words;
    uint32_t i32, u32, glsl, barrier[2][9], barrier_words, fma[64];
    uint64_t no_contraction;
};

struct nvk_hmma_builder {
    uint32_t *words, n, next;
    uint32_t i32, u32, f32, v2f, u4, p4, pu, glsl, scratch;
    uint32_t i[33], one;
};

struct nvk_hmma_row_pair {
    uint32_t key[6], half[2][8][2];
    unsigned kind, touched;
};

static int nvk_hmma_name(const uint32_t *p, unsigned skip, unsigned words, const char *name)
{
    size_t bytes = strlen(name) + 1;
    return (words - skip) * sizeof *p >= bytes && !memcmp(p + skip, name, bytes);
}

static const uint32_t *nvk_hmma_def(const uint32_t *w, const uint32_t *defs, uint32_t id)
{
    return id < w[3] && defs[id] ? w + defs[id] : NULL;
}

static int nvk_hmma_is(const uint32_t *p, SpvOp op, unsigned words)
{
    return p && (p[0] & 65535) == (unsigned)op && p[0] >> 16 == words;
}

// The rewrite below hard-codes the data flow of the translator's helper (HelperFunctionManager.GenerateHmma16816F16):
// row = lane >> 2, pair = lane & 3, which block words A / B / C occupy, the FMA chain order and the two packs.
// Counting instructions cannot prove that, so the helper body must match the translator's output word for word
// after normalization: ids defined inside the function are renumbered in definition order, ids defined outside
// are replaced by their structure (constants by type and value, types by shape, variables by storage class; the
// scratch array length is left out because it scales with the workgroup). Unknown opcodes reject the function.
// NVK_HMMA_PIN is the FNV-1a 64 of that stream for the current translator; android/tests/hmma_gather_test.py
// compiles the helper through the real compiler, so a translator change turns the test red instead of silently
// disabling or, worse, mis-rewriting the lowering.
#define NVK_HMMA_PIN UINT64_C(0x4c0e482fda672f23)
// 新形态（#2861 / #2912 之后的翻译器）：暂存区直接声明成 uvec4 数组，写是「元素 + 分量」两级下标指向单个 uint（6 次），
//   读是一级下标整读 uvec4（8 次）——就是本改写器自己做的读取合并，翻译器已经做了。函数的参数契约、64 个 FMA、两次打包、
//   两组相同的子组屏障与旧形态一致，所以调用点照同一套改写重写（内联 + 三格行缓存的跨调用复用），暂存区照样按 uvec4 重新声明
//   （长度 = 元素数 × 4 个字，与原声明逐位相同）。旧形态的翻译器出的库还在玩家机上，两种都认。
#define NVK_HMMA_PIN_VEC4 UINT64_C(0xbab33f807740e47f)

struct nvk_hmma_fp {
    uint64_t hash;
    uint32_t *local, next;
};

static void nvk_hmma_fp_word(struct nvk_hmma_fp *f, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) {
        f->hash ^= (v >> (8 * i)) & 255;
        f->hash *= UINT64_C(0x100000001b3);
    }
}

static int nvk_hmma_fp_outer(struct nvk_hmma_fp *f, const uint32_t *w, const uint32_t *defs, uint32_t id,
                             unsigned depth)
{
    const uint32_t *p = nvk_hmma_def(w, defs, id);
    if (!p || depth > 6) return 0;
    unsigned k = p[0] >> 16, op = p[0] & 65535;
    nvk_hmma_fp_word(f, 0x40000000u | op);
    switch (op) {
    case SpvOpTypeVoid: case SpvOpTypeBool: case SpvOpExtInstImport:
        return 1;
    case SpvOpTypeInt:
        if (k != 4) return 0;
        nvk_hmma_fp_word(f, p[2]); nvk_hmma_fp_word(f, p[3]);
        return 1;
    case SpvOpTypeFloat:
        if (k != 3) return 0;
        nvk_hmma_fp_word(f, p[2]);
        return 1;
    case SpvOpTypeVector:
        if (k != 4) return 0;
        nvk_hmma_fp_word(f, p[3]);
        return nvk_hmma_fp_outer(f, w, defs, p[2], depth + 1);
    case SpvOpTypePointer:
        if (k != 4) return 0;
        nvk_hmma_fp_word(f, p[2]);
        return nvk_hmma_fp_outer(f, w, defs, p[3], depth + 1);
    case SpvOpTypeArray:
        if (k != 4) return 0;
        return nvk_hmma_fp_outer(f, w, defs, p[2], depth + 1) && nvk_hmma_fp_outer(f, w, defs, p[3], depth + 1);
    case SpvOpTypeFunction:
        for (unsigned q = 2; q < k; q++)
            if (!nvk_hmma_fp_outer(f, w, defs, p[q], depth + 1)) return 0;
        return 1;
    case SpvOpConstant:
        if (k < 4) return 0;
        for (unsigned q = 3; q < k; q++) nvk_hmma_fp_word(f, p[q]);
        return nvk_hmma_fp_outer(f, w, defs, p[1], depth + 1);
    case SpvOpVariable:
        // The scratch block: storage class only (its length follows the workgroup size and is checked below).
        if (k != 4) return 0;
        nvk_hmma_fp_word(f, p[3]);
        return p[3] == SpvStorageClassWorkgroup || nvk_hmma_fp_outer(f, w, defs, p[1], depth + 1);
    default:
        return 0;
    }
}

// Literal (non-id) operand positions of the opcodes the helper may contain; -1 = opcode not accepted.
static int nvk_hmma_fp_literal(unsigned op, unsigned q)
{
    switch (op) {
    case SpvOpFunction: case SpvOpVariable: return q == 3;
    case SpvOpLoad: return q >= 4;
    case SpvOpStore: return q >= 3;
    case SpvOpExtInst: return q == 4;
    case SpvOpCompositeExtract: return q >= 4;
    case SpvOpFunctionParameter: case SpvOpLabel: case SpvOpAccessChain: case SpvOpInBoundsAccessChain:
    case SpvOpBitcast: case SpvOpCopyObject: case SpvOpCompositeConstruct: case SpvOpIAdd: case SpvOpISub:
    case SpvOpShiftLeftLogical: case SpvOpShiftRightLogical: case SpvOpBitwiseAnd: case SpvOpBitwiseOr:
    case SpvOpControlBarrier: case SpvOpMemoryBarrier: case SpvOpReturnValue: case SpvOpFunctionEnd:
        return 0;
    default:
        return -1;
    }
}

static int nvk_hmma_fingerprint(const uint32_t *w, const uint32_t *defs, const struct nvk_hmma_shape *h,
                                uint64_t *hash)
{
    struct nvk_hmma_fp f = {UINT64_C(0xcbf29ce484222325), calloc(w[3], sizeof(uint32_t)), 0};
    if (!f.local) return 0;
    int ok = 1;
    for (uint32_t j = h->begin; ok && j < h->end; j += w[j] >> 16) {
        const uint32_t *p = w + j;
        unsigned k = p[0] >> 16, op = p[0] & 65535;
        if (op == SpvOpLine || op == SpvOpNoLine) continue;
        unsigned result = s2a_spv_result_word(op);
        nvk_hmma_fp_word(&f, p[0]);
        for (unsigned q = 1; ok && q < k; q++) {
            int literal = nvk_hmma_fp_literal(op, q);
            if (literal < 0) {
                ok = 0;
            } else if (q == result) {
                f.local[p[q]] = ++f.next;
                nvk_hmma_fp_word(&f, 0x80000000u | f.next);
            } else if (literal) {
                nvk_hmma_fp_word(&f, p[q]);
            } else if (p[q] < w[3] && defs[p[q]] >= h->begin && defs[p[q]] < h->end) {
                // Inside the helper: must already be defined (no forward references in a single block).
                if (!f.local[p[q]]) ok = 0;
                else nvk_hmma_fp_word(&f, 0x80000000u | f.local[p[q]]);
            } else {
                ok = nvk_hmma_fp_outer(&f, w, defs, p[q], 0);
            }
        }
    }
    free(f.local);
    *hash = f.hash;
    return ok;
}

static int nvk_hmma_shape(const uint32_t *w, uint32_t n, uint32_t fid, const uint32_t *defs,
                          struct nvk_hmma_shape *h)
{
    const uint32_t *f = nvk_hmma_def(w, defs, fid);
    if (!nvk_hmma_is(f, SpvOpFunction, 5)) return 0;
    h->begin = (uint32_t)(f - w);
    h->i32 = f[1];
    const uint32_t *it = nvk_hmma_def(w, defs, h->i32);
    if (!nvk_hmma_is(it, SpvOpTypeInt, 4) || it[2] != 32 || it[3] != 1) return 0;

    uint32_t params = 0, labels = 0, stores = 0, loads = 0, chains = 0, fmas = 0, packs = 0;
    uint32_t chains_vec = 0, chains_comp = 0, vec4 = 0;   // 新形态：一级下标指向 uvec4 / 两级下标指向分量 uint
    uint32_t barrier_group = 0, barrier_words[2] = {0};
    int in_barrier = 0;
    for (uint32_t j = h->begin + 5; j < n;) {
        const uint32_t *p = w + j;
        uint32_t k = p[0] >> 16, op = p[0] & 65535;
        if (op == SpvOpFunctionEnd) {
            h->end = j + k;
            break;
        }
        if (op == SpvOpFunction || op == SpvOpFunctionCall || op == SpvOpBranch ||
            op == SpvOpBranchConditional || op == SpvOpSwitch) return 0;
        if (op == SpvOpFunctionParameter) {
            if (labels || k != 3) return 0;
            const uint32_t *t = nvk_hmma_def(w, defs, p[1]);
            if (!nvk_hmma_is(t, SpvOpTypePointer, 4) ||
                t[2] != SpvStorageClassFunction || t[3] != h->i32) return 0;
            params++;
        }
        if (op == SpvOpLabel) labels++;
        if (op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain) {
            const uint32_t *t = k >= 5 ? nvk_hmma_def(w, defs, p[1]) : NULL;
            if (!nvk_hmma_is(t, SpvOpTypePointer, 4)) return 0;
            if (t[2] == SpvStorageClassWorkgroup) {
                if ((k != 5 && k != 6) || (h->scratch && h->scratch != p[3])) return 0;
                h->scratch = p[3];
                const uint32_t *e = nvk_hmma_def(w, defs, t[3]);
                if (k == 5 && nvk_hmma_is(e, SpvOpTypeVector, 4)) {   // 新形态整读：uvec4
                    if (e[3] != 4) return 0;
                    vec4 = t[3];
                    chains_vec++;
                } else if (k == 6) {                                  // 新形态分量写：uint
                    h->u32 = t[3];
                    chains_comp++;
                } else {
                    h->u32 = t[3];
                    chains++;
                }
            } else if (t[2] != SpvStorageClassFunction) {
                return 0;
            }
        }
        if ((op == SpvOpLoad && k == 4) || (op == SpvOpStore && k == 3)) {
            uint32_t ptr = p[op == SpvOpLoad ? 3 : 1];
            const uint32_t *d = nvk_hmma_def(w, defs, ptr);
            if (d && ((d[0] & 65535) == SpvOpAccessChain || (d[0] & 65535) == SpvOpInBoundsAccessChain) &&
                (d[0] >> 16 == 5 || d[0] >> 16 == 6)) {
                if (d[3] == h->scratch) {
                    if (op == SpvOpLoad) loads++;
                    else stores++;
                }
            }
        }
        if (op == SpvOpExtInst && k >= 6) {
            if (p[3] != h->glsl) return 0;
            if (p[4] == GLSLstd450Fma) {
                if (fmas == 64) return 0;
                h->fma[fmas++] = p[2];
            }
            packs += p[4] == GLSLstd450PackHalf2x16;
        }
        if (op == SpvOpMemoryBarrier || op == SpvOpControlBarrier) {
            if (!in_barrier) barrier_group++;
            if (barrier_group > 2 || barrier_words[barrier_group - 1] + k > 9) return 0;
            memcpy(h->barrier[barrier_group - 1] + barrier_words[barrier_group - 1], p, k * sizeof *p);
            barrier_words[barrier_group - 1] += k;
            in_barrier = 1;
        } else {
            in_barrier = 0;
        }
        j += k;
    }
    h->barrier_words = barrier_words[0];
    const int old_shape = chains == 72 && !chains_vec && !chains_comp && stores == 8 && loads == 64;
    const int vec_shape = !chains && chains_vec == 8 && chains_comp == 6 && stores == 6 && loads == 8;
    if (!h->end || params != 11 || labels != 1 || (!old_shape && !vec_shape) ||
        fmas != 64 || packs != 2 || barrier_group != 2 || barrier_words[0] != barrier_words[1] ||
        memcmp(h->barrier[0], h->barrier[1], h->barrier_words * sizeof(uint32_t))) return 0;

    // Reuse may remove a barrier pair. It must synchronize only the subgroup's tile.
    unsigned execution_barriers = 0;
    for (unsigned j = 0; j < h->barrier_words;) {
        const uint32_t *p = h->barrier[0] + j;
        unsigned k = p[0] >> 16, op = p[0] & 65535;
        if ((op == SpvOpControlBarrier && k != 4) || (op == SpvOpMemoryBarrier && k != 3)) return 0;
        for (unsigned q = 1; q < k; q++) {
            const uint32_t *value = nvk_hmma_def(w, defs, p[q]);
            if (!nvk_hmma_is(value, SpvOpConstant, 4)) return 0;
            if (q + 1 < k) {
                if (value[3] != SpvScopeSubgroup) return 0;
            } else if (value[3] & ~(unsigned)(SpvMemorySemanticsWorkgroupMemoryMask |
                        SpvMemorySemanticsAcquireReleaseMask | SpvMemorySemanticsAcquireMask |
                        SpvMemorySemanticsReleaseMask)) {
                return 0;
            }
        }
        execution_barriers += op == SpvOpControlBarrier;
        j += k;
    }
    if (execution_barriers != 1) return 0;

    const uint32_t *ut = nvk_hmma_def(w, defs, h->u32);
    const uint32_t *v = nvk_hmma_def(w, defs, h->scratch);
    if (!nvk_hmma_is(ut, SpvOpTypeInt, 4) || ut[2] != 32 || ut[3] ||
        !nvk_hmma_is(v, SpvOpVariable, 4) || v[3] != SpvStorageClassWorkgroup) return 0;
    const uint32_t *pt = nvk_hmma_def(w, defs, v[1]);
    if (!nvk_hmma_is(pt, SpvOpTypePointer, 4) || pt[2] != SpvStorageClassWorkgroup) return 0;
    const uint32_t *at = nvk_hmma_def(w, defs, pt[3]);
    if (!nvk_hmma_is(at, SpvOpTypeArray, 4) || at[2] != (vec_shape ? vec4 : h->u32)) return 0;
    if (vec_shape) {   // uvec4 的分量类型须就是分量写用的 uint
        const uint32_t *vt = nvk_hmma_def(w, defs, vec4);
        if (!nvk_hmma_is(vt, SpvOpTypeVector, 4) || vt[2] != h->u32) return 0;
    }
    const uint32_t *size = nvk_hmma_def(w, defs, at[3]);
    const uint32_t words = size && nvk_hmma_is(size, SpvOpConstant, 4) ? size[3] * (vec_shape ? 4u : 1u) : 0;
    if (!words || words % 256) return 0;
    h->scratch_decl = (uint32_t)(v - w);
    h->scratch_words = words;
    uint64_t pin = 0;
    if (!nvk_hmma_fingerprint(w, defs, h, &pin)) return 0;
#ifdef NVK_HMMA_PRINT_PIN
    fprintf(stderr, "nvk_hmma pin %s 0x%016llx\n", vec_shape ? "vec4" : "u32", (unsigned long long)pin);
#endif
    return pin == (vec_shape ? NVK_HMMA_PIN_VEC4 : NVK_HMMA_PIN);
}

static void nvk_hmma_append(struct nvk_hmma_builder *b, const uint32_t *p, uint32_t n)
{
    // The module allocation is bounded by the number of call sites and the largest emitted call.
    memcpy(b->words + b->n, p, n * sizeof *p);
    b->n += n;
}

static void nvk_hmma_op(struct nvk_hmma_builder *b, SpvOp op, unsigned n, ...)
{
    b->words[b->n++] = ((n + 1) << 16) | (unsigned)op;
    va_list values;
    va_start(values, n);
    for (unsigned j = 0; j < n; j++) b->words[b->n++] = va_arg(values, uint32_t);
    va_end(values);
}

#define NVK_HMMA_EMIT(b, op, type, ...) \
    nvk_hmma_emit((b), (op), (type), (const uint32_t[]){__VA_ARGS__}, \
                  sizeof((const uint32_t[]){__VA_ARGS__}) / sizeof(uint32_t))

static uint32_t nvk_hmma_emit(struct nvk_hmma_builder *b, SpvOp op, uint32_t type,
                             const uint32_t *operands, unsigned n)
{
    uint32_t id = b->next++;
    b->words[b->n++] = ((n + 3) << 16) | (unsigned)op;
    b->words[b->n++] = type;
    b->words[b->n++] = id;
    nvk_hmma_append(b, operands, n);
    return id;
}

static uint32_t nvk_hmma_type(struct nvk_hmma_builder *b, SpvOp op, unsigned fields,
                              uint32_t first, uint32_t second)
{
    for (uint32_t j = 5; j < b->n; j += b->words[j] >> 16) {
        const uint32_t *p = b->words + j;
        if (nvk_hmma_is(p, op, fields + 2) && p[2] == first &&
            (fields == 1 || p[3] == second)) return p[1];
    }
    uint32_t id = b->next++;
    if (fields == 1) nvk_hmma_op(b, op, 2, id, first);
    else nvk_hmma_op(b, op, 3, id, first, second);
    return id;
}

static void nvk_hmma_types(struct nvk_hmma_builder *b, const struct nvk_hmma_shape *h)
{
    b->i32 = h->i32; b->u32 = h->u32; b->glsl = h->glsl; b->scratch = h->scratch;
    b->f32 = nvk_hmma_type(b, SpvOpTypeFloat, 1, 32, 0);
    b->v2f = nvk_hmma_type(b, SpvOpTypeVector, 2, b->f32, 2);
    b->u4 = nvk_hmma_type(b, SpvOpTypeVector, 2, b->u32, 4);
    uint32_t size = NVK_HMMA_EMIT(b, SpvOpConstant, b->u32, h->scratch_words / 4);
    uint32_t array = b->next++;
    nvk_hmma_op(b, SpvOpTypeArray, 3, array, b->u4, size);
    uint32_t p_array = nvk_hmma_type(b, SpvOpTypePointer, 2, SpvStorageClassWorkgroup, array);
    b->p4 = nvk_hmma_type(b, SpvOpTypePointer, 2, SpvStorageClassWorkgroup, b->u4);
    b->pu = nvk_hmma_type(b, SpvOpTypePointer, 2, SpvStorageClassWorkgroup, b->u32);
    const uint32_t constants[] = {1, 2, 3, 8, 32};
    for (unsigned j = 0; j < sizeof constants / sizeof constants[0]; j++)
        b->i[constants[j]] = NVK_HMMA_EMIT(b, SpvOpConstant, b->i32, constants[j]);
    b->one = NVK_HMMA_EMIT(b, SpvOpConstant, b->u32, 1);
    nvk_hmma_op(b, SpvOpVariable, 3, p_array, b->scratch, (uint32_t)SpvStorageClassWorkgroup);
}

static uint32_t nvk_hmma_index(struct nvk_hmma_builder *b, uint32_t base, uint32_t row, unsigned kind)
{
    uint32_t r = NVK_HMMA_EMIT(b, SpvOpShiftLeftLogical, b->i32, row, b->i[1]);
    if (kind) r = NVK_HMMA_EMIT(b, SpvOpIAdd, b->i32, r, b->i[32]);
    return NVK_HMMA_EMIT(b, SpvOpIAdd, b->i32, base, r);
}

static void nvk_hmma_store_pair(struct nvk_hmma_builder *b, uint32_t row, uint32_t vector,
                                const uint32_t component[2], uint32_t lo, uint32_t hi)
{
    uint32_t offset = NVK_HMMA_EMIT(b, SpvOpIAdd, b->i32, row, vector);
    uint32_t input[] = {lo, hi};
    for (unsigned j = 0; j < 2; j++) {
        uint32_t ptr = NVK_HMMA_EMIT(b, SpvOpAccessChain, b->pu, b->scratch, offset, component[j]);
        uint32_t v = NVK_HMMA_EMIT(b, SpvOpBitcast, b->u32, input[j]);
        nvk_hmma_op(b, SpvOpStore, 2, ptr, v);
    }
}

static void nvk_hmma_load_row(struct nvk_hmma_builder *b, uint32_t row, uint32_t half[8][2])
{
    uint32_t vec[2];
    for (unsigned j = 0; j < 2; j++) {
        uint32_t offset = j ? NVK_HMMA_EMIT(b, SpvOpIAdd, b->i32, row, b->i[1]) : row;
        uint32_t ptr = NVK_HMMA_EMIT(b, SpvOpAccessChain, b->p4, b->scratch, offset);
        vec[j] = NVK_HMMA_EMIT(b, SpvOpLoad, b->u4, ptr);
    }
    for (unsigned k = 0; k < 8; k++) {
        // Each pair of adjacent components holds packed k words t and t+4.
        uint32_t component = (k & 1) * 2 + (k >> 2);
        uint32_t word = NVK_HMMA_EMIT(b, SpvOpCompositeExtract, b->u32, vec[(k & 3) >> 1], component);
        uint32_t halves = NVK_HMMA_EMIT(b, SpvOpExtInst, b->v2f, b->glsl, GLSLstd450UnpackHalf2x16, word);
        for (unsigned j = 0; j < 2; j++)
            half[k][j] = NVK_HMMA_EMIT(b, SpvOpCompositeExtract, b->f32, halves, j);
    }
}

static struct nvk_hmma_row_pair *nvk_hmma_cache(struct nvk_hmma_row_pair cache[3], unsigned kind,
                                                const uint32_t *key, unsigned call, int *needed)
{
    struct nvk_hmma_row_pair *old = NULL;
    unsigned words = kind ? 4 : 6;
    for (unsigned j = 0; j < 3; j++) {
        struct nvk_hmma_row_pair *e = &cache[j];
        if (e->touched && e->kind == kind && !memcmp(e->key, key, words * sizeof *key)) {
            e->touched = call;
            *needed = 0;
            return e;
        }
        if (!old || e->touched < old->touched) old = e;
    }
    old->kind = kind;
    old->touched = call;
    memcpy(old->key, key, words * sizeof *key);
    *needed = 1;
    return old;
}

static void nvk_hmma_call(struct nvk_hmma_builder *b, const struct nvk_hmma_shape *h, const uint32_t *p,
                           uint32_t *locals, struct nvk_hmma_row_pair cache[3], unsigned sequence)
{
    uint32_t v[10], key[10];
    for (unsigned j = 0; j < 10; j++) {
        v[j] = NVK_HMMA_EMIT(b, SpvOpLoad, b->i32, p[j + 4]);
        key[j] = locals[p[j + 4]] ? locals[p[j + 4]] : v[j];
    }
    const uint32_t kb[] = {key[0], key[1], key[6], key[7]};
    int need_a, need_b;
    struct nvk_hmma_row_pair *a = nvk_hmma_cache(cache, 0, key, sequence, &need_a);
    struct nvk_hmma_row_pair *c = nvk_hmma_cache(cache, 1, kb, sequence, &need_b);
    if (need_a || need_b) {
        uint32_t row = NVK_HMMA_EMIT(b, SpvOpShiftRightLogical, b->i32, v[0], b->i[2]);
        uint32_t pair = NVK_HMMA_EMIT(b, SpvOpBitwiseAnd, b->i32, v[0], b->i[3]);
        uint32_t base = NVK_HMMA_EMIT(b, SpvOpShiftRightLogical, b->i32, v[1], b->i[2]);
        uint32_t vector = NVK_HMMA_EMIT(b, SpvOpShiftRightLogical, b->i32, pair, b->i[1]);
        uint32_t odd = NVK_HMMA_EMIT(b, SpvOpBitwiseAnd, b->i32, pair, b->i[1]);
        uint32_t x = NVK_HMMA_EMIT(b, SpvOpShiftLeftLogical, b->i32, odd, b->i[1]);
        uint32_t component[] = {NVK_HMMA_EMIT(b, SpvOpBitcast, b->u32, x), 0};
        component[1] = NVK_HMMA_EMIT(b, SpvOpIAdd, b->u32, component[0], b->one);
        uint32_t a_rows[2] = {0}, b_rows[2] = {0};
        if (need_a) {
            uint32_t row8 = NVK_HMMA_EMIT(b, SpvOpIAdd, b->i32, row, b->i[8]);
            a_rows[0] = nvk_hmma_index(b, base, row, 0);
            a_rows[1] = nvk_hmma_index(b, base, row8, 0);
            nvk_hmma_store_pair(b, a_rows[0], vector, component, v[2], v[4]);
            nvk_hmma_store_pair(b, a_rows[1], vector, component, v[3], v[5]);
        }
        if (need_b) {
            uint32_t col = NVK_HMMA_EMIT(b, SpvOpShiftLeftLogical, b->i32, pair, b->i[1]);
            uint32_t col1 = NVK_HMMA_EMIT(b, SpvOpIAdd, b->i32, col, b->i[1]);
            b_rows[0] = nvk_hmma_index(b, base, col, 1);
            b_rows[1] = nvk_hmma_index(b, base, col1, 1);
            nvk_hmma_store_pair(b, nvk_hmma_index(b, base, row, 1), vector, component, v[6], v[7]);
        }
        nvk_hmma_append(b, h->barrier[0], h->barrier_words);
        for (unsigned j = 0; j < 2; j++) {
            if (need_a) nvk_hmma_load_row(b, a_rows[j], a->half[j]);
            if (need_b) nvk_hmma_load_row(b, b_rows[j], c->half[j]);
        }
        nvk_hmma_append(b, h->barrier[0], h->barrier_words);
    }
    uint32_t d[2];
    for (unsigned q = 0; q < 2; q++) {
        uint32_t packed = NVK_HMMA_EMIT(b, SpvOpBitcast, b->u32, v[8 + q]);
        uint32_t acc_pair = NVK_HMMA_EMIT(b, SpvOpExtInst, b->v2f, b->glsl, GLSLstd450UnpackHalf2x16, packed);
        uint32_t acc[2];
        for (unsigned j = 0; j < 2; j++) {
            acc[j] = NVK_HMMA_EMIT(b, SpvOpCompositeExtract, b->f32, acc_pair, j);
            for (unsigned k = 0; k < 8; k++)
                for (unsigned half = 0; half < 2; half++)
                    acc[j] = NVK_HMMA_EMIT(b, SpvOpExtInst, b->f32, b->glsl, GLSLstd450Fma,
                                           a->half[q][k][half], c->half[j][k][half], acc[j]);
        }
        uint32_t final = NVK_HMMA_EMIT(b, SpvOpCompositeConstruct, b->v2f, acc[0], acc[1]);
        uint32_t out = NVK_HMMA_EMIT(b, SpvOpExtInst, b->u32, b->glsl, GLSLstd450PackHalf2x16, final);
        d[q] = NVK_HMMA_EMIT(b, SpvOpBitcast, b->i32, out);
    }
    nvk_hmma_op(b, SpvOpStore, 2, p[14], d[1]);
    nvk_hmma_op(b, SpvOpCopyObject, 3, b->i32, p[2], d[0]);
    locals[p[14]] = d[1];
}

#undef NVK_HMMA_EMIT

static SpvStorageClass nvk_hmma_storage(const uint32_t *w, const uint32_t *defs, uint32_t id)
{
    const uint32_t *p = nvk_hmma_def(w, defs, id);
    if (!p || s2a_spv_result_word(p[0] & 65535) != 2) return SpvStorageClassMax;
    const uint32_t *type = nvk_hmma_def(w, defs, p[1]);
    if (!nvk_hmma_is(type, SpvOpTypePointer, 4)) return SpvStorageClassMax;
    return (SpvStorageClass)type[2];
}

static int nvk_hmma_local(const uint32_t *w, const uint32_t *defs, uint32_t id)
{
    const uint32_t *p = nvk_hmma_def(w, defs, id);
    return nvk_hmma_is(p, SpvOpVariable, 4) && p[3] == SpvStorageClassFunction;
}

struct nvk_hmma_number {
    uint32_t op, type, left, right, id, block;
};

// A direct-mapped table bounds bookkeeping even for a very large shader. A
// collision can lose a reuse opportunity but cannot match unequal expressions.
static uint32_t nvk_hmma_number(struct nvk_hmma_number table[2048], uint32_t block,
                                uint32_t op, uint32_t type, uint32_t left, uint32_t right, uint32_t id)
{
    uint32_t hash = (op * 16777619u ^ type) * 16777619u;
    hash = (hash ^ left) * 16777619u;
    hash = (hash ^ right) * 16777619u;
    struct nvk_hmma_number *slot = &table[(hash ^ (hash >> 14)) & 2047];
    if (slot->block == block && slot->op == op && slot->type == type &&
        slot->left == left && slot->right == right) return slot->id;
    *slot = (struct nvk_hmma_number){op, type, left, right, id, block};
    return id;
}

static uint32_t nvk_hmma_value(const uint32_t *numbers, uint32_t id)
{
    return numbers[id] ? numbers[id] : id;
}

static int nvk_hmma_binary(uint32_t op)
{
    return op == SpvOpIAdd || op == SpvOpISub || op == SpvOpIMul ||
           op == SpvOpShiftRightLogical || op == SpvOpShiftRightArithmetic ||
           op == SpvOpShiftLeftLogical || op == SpvOpBitwiseAnd ||
           op == SpvOpBitwiseOr || op == SpvOpBitwiseXor;
}

// Compute-only pass, before the Vulkan module is sent to the driver. Neither the
// SPIR-V input nor on-disk shader caches are edited. Unrecognized layouts stay intact.
static uint32_t *nvn_vk_hmma_gather(const uint32_t *w, uint32_t n, uint32_t *words, uint32_t *sites)
{
    *words = 0; *sites = 0;
    if (!w || n < 5 || w[0] != SpvMagicNumber || w[3] == 0 || w[3] > (1u << 21)) return NULL;

    struct nvk_hmma_shape h = {0};
    uint32_t fid = 0;
    for (uint32_t j = 5; j < n;) {
        const uint32_t *p = w + j;
        uint32_t k = p[0] >> 16, op = p[0] & 65535;
        if (!k || k > n - j) return NULL;
        if (op == SpvOpFunction && !h.first_function) h.first_function = j;
        if (op == SpvOpName && k >= 3 && (nvk_hmma_name(p, 2, k, "dmsh_hmma16816_f16") ||
                                           nvk_hmma_name(p, 2, k, "dmsh_hmma16816_f16_ordered"))) {   // 新翻译器的名字带 _ordered；把关靠后面的形态与指纹
            if (fid) return NULL;
            fid = p[1];
        }
        if (op == SpvOpExtInstImport && k >= 3 && nvk_hmma_name(p, 2, k, "GLSL.std.450"))
            h.glsl = p[1];
        j += k;
    }
    if (!fid || !h.glsl || !h.first_function) return NULL;

    uint32_t *defs = calloc(w[3], sizeof *defs);
    if (!defs) return NULL;
    struct nvk_hmma_builder b = {0};
    uint32_t *locals = NULL, *numbers = NULL, *out = NULL;
    uint32_t call_count = 0, first_type = 0;
    for (uint32_t j = 5; j < n; j += w[j] >> 16) {
        unsigned pos = s2a_spv_result_word(w[j] & 65535);
        if (!pos) continue;
        if (pos >= w[j] >> 16 || w[j + pos] >= w[3]) goto done;
        defs[w[j + pos]] = j;
    }
    if (!nvk_hmma_shape(w, n, fid, defs, &h)) goto done;

    for (uint32_t j = 5; j < n; j += w[j] >> 16) {
        if (j >= h.begin && j < h.end) continue;
        const uint32_t *p = w + j;
        uint32_t k = p[0] >> 16, op = p[0] & 65535;
        if (op == SpvOpName || op == SpvOpEntryPoint || j == h.scratch_decl) continue;
        if (!first_type && op >= SpvOpTypeVoid && op <= SpvOpTypeForwardPointer) first_type = j;
        if (op == SpvOpFunctionCall && k >= 4 && p[3] == fid) {
            if (k != 15 || p[1] != h.i32) goto done;
            for (unsigned q = 4; q < 15; q++)
                if (!nvk_hmma_local(w, defs, p[q])) goto done;
            call_count++;
        } else if (j >= h.first_function && op != SpvOpLine && op != SpvOpNoLine) {
            for (unsigned q = 1; q < k; q++)
                if (p[q] == h.scratch) goto done;
        }
        if ((op == SpvOpDecorate || op == SpvOpDecorateId) && k > 1) {
            if (p[1] == h.scratch) goto done;
            if (p[1] < w[3] && defs[p[1]] >= h.begin && defs[p[1]] < h.end) {
                if (op != SpvOpDecorate || k != 3 || p[2] != SpvDecorationNoContraction) goto done;
                unsigned q = 0;
                while (q < 64 && h.fma[q] != p[1]) q++;
                if (q == 64) goto done;
                h.no_contraction |= UINT64_C(1) << q;
            }
        }
        if (op == SpvOpGroupDecorate || op == SpvOpGroupMemberDecorate) {
            unsigned stride = op == SpvOpGroupDecorate ? 1 : 2;
            for (unsigned q = 2; q < k; q += stride)
                if (p[q] == h.scratch || (p[q] < w[3] && defs[p[q]] >= h.begin && defs[p[q]] < h.end)) goto done;
        }
    }
    if (!call_count || !first_type || n > UINT32_MAX - 128 || call_count > (UINT32_MAX - n - 128) / 2048) goto done;
    uint32_t capacity = n + call_count * 2048 + 128;
    b.words = malloc((size_t)capacity * sizeof *b.words);
    locals = calloc(w[3], sizeof *locals);
    numbers = calloc(w[3], sizeof *numbers);
    if (!b.words || !locals || !numbers) goto done;
    b.next = w[3];
    nvk_hmma_append(&b, w, 5);

    struct nvk_hmma_row_pair cache[3] = {0};
    struct nvk_hmma_number table[2048] = {0};
    unsigned sequence = 0, block = 0;
    uint32_t annotations = 0;
    for (uint32_t j = 5; j < n; j += w[j] >> 16) {
        if (j == first_type) annotations = b.n;
        if (j == h.first_function) nvk_hmma_types(&b, &h);
        if (j == h.scratch_decl || (j >= h.begin && j < h.end)) continue;
        const uint32_t *p = w + j;
        uint32_t k = p[0] >> 16, op = p[0] & 65535;
        if ((op == SpvOpName || op == SpvOpDecorate) && k > 1 &&
            p[1] < w[3] && defs[p[1]] >= h.begin && defs[p[1]] < h.end) continue;
        if (op == SpvOpFunctionCall && k == 15 && p[3] == fid) {
            nvk_hmma_call(&b, &h, p, locals, cache, ++sequence);
            continue;
        }
        if (op == SpvOpLabel) {
            ++block;
            memset(locals, 0, w[3] * sizeof *locals);
            memset(numbers, 0, w[3] * sizeof *numbers);
            memset(cache, 0, sizeof cache);
        } else if (op == SpvOpFunctionCall || op == SpvOpCopyMemory || op == SpvOpCopyMemorySized) {
            memset(locals, 0, w[3] * sizeof *locals);
        } else if (op == SpvOpStore && k >= 3) {
            SpvStorageClass storage = nvk_hmma_storage(w, defs, p[1]);
            if (k == 3 && p[2] < w[3] && nvk_hmma_local(w, defs, p[1])) {
                locals[p[1]] = nvk_hmma_value(numbers, p[2]);
            } else if (storage == SpvStorageClassFunction || storage == SpvStorageClassMax) {
                // An indirect store might alias a local; forget any tracked stores.
                memset(locals, 0, w[3] * sizeof *locals);
            }
        } else if (k == 4 && p[2] < w[3] && p[3] < w[3]) {
            if (op == SpvOpLoad) {
                numbers[p[2]] = locals[p[3]];
                if (nvk_hmma_storage(w, defs, p[3]) == SpvStorageClassInput)
                    numbers[p[2]] = nvk_hmma_number(table, block, op, p[1], nvk_hmma_value(numbers, p[3]), 0, p[2]);
            } else if (op == SpvOpCopyObject || op == SpvOpBitcast) {
                numbers[p[2]] = nvk_hmma_value(numbers, p[3]);
            }
        } else if (k == 5 && p[2] < w[3] && p[3] < w[3] && p[4] < w[3]) {
            if (nvk_hmma_binary(op) ||
                ((op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain) &&
                 nvk_hmma_storage(w, defs, p[3]) == SpvStorageClassInput))
                numbers[p[2]] = nvk_hmma_number(table, block, op, p[1], nvk_hmma_value(numbers, p[3]),
                                                 nvk_hmma_value(numbers, p[4]), p[2]);
        }
        nvk_hmma_append(&b, p, k);
    }
    if (b.next > 0x3fffff) goto done;
    if (h.no_contraction) {
        uint32_t count = 0;
        for (unsigned q = 0; q < 64; q++) count += (h.no_contraction >> q) & 1;
        uint32_t added = call_count * count * 3;
        memmove(b.words + annotations + added, b.words + annotations,
                (b.n - annotations) * sizeof *b.words);
        uint32_t ordinal = 0, dst = annotations;
        for (uint32_t j = annotations + added; j < b.n + added; j += b.words[j] >> 16) {
            const uint32_t *p = b.words + j;
            if (nvk_hmma_is(p, SpvOpExtInst, 8) && p[2] >= w[3] && p[3] == h.glsl && p[4] == GLSLstd450Fma) {
                if ((h.no_contraction >> (ordinal % 64)) & 1) {
                    b.words[dst++] = (3u << 16) | SpvOpDecorate;
                    b.words[dst++] = p[2];
                    b.words[dst++] = SpvDecorationNoContraction;
                }
                ordinal++;
            }
        }
        if (dst != annotations + added || ordinal != call_count * 64) goto done;
        b.n += added;
    }
    b.words[3] = b.next;
    *words = b.n;
    *sites = call_count;
    out = b.words;
done:
    if (!out) free(b.words);
    free(numbers);
    free(locals);
    free(defs);
    return out;
}
