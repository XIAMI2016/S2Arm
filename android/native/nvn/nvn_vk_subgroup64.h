// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
#include "nvn_vk_subgroup_stage.h"
#include "../../../graphics/third_party/spirv_cross/spirv.h"

// Portable programs use the low word of a ballot and logical lanes 0..31.
// Device-profile translations already select a word and rebase shuffle indices.
// Route by provenance, never by the presence of a literal 31 in the shader.
static inline int nvk_sg64_enabled(uint32_t size, int enabled, int portable, uint32_t supported, uint32_t stage) {
    return size == 64 && enabled && portable && (supported & stage);
}

struct sg64_buf { uint32_t *data, len, cap; };
struct sg64 {
    struct nvk_sg ids;
    struct sg64_buf decl, body, module;
    uint32_t *type, *index;
    uint32_t u, b, v4, boolvec[5], ptr, input, input_type, added;
    uint32_t zero, one, mask, width, scope, yes;
    uint32_t lane, base, high;
    unsigned required;
    int error;
};

static void sg64_append(struct sg64 *s, struct sg64_buf *buf, const uint32_t *words, uint32_t n) {
    if (s->error || !n) return;
    if (n > (1u << 24) - buf->len) { s->error = -1; return; }
    if (buf->len + n > buf->cap) {
        uint32_t cap = buf->cap ? buf->cap : 128;
        while (cap < buf->len + n) cap *= 2;
        uint32_t *p = realloc(buf->data, (size_t)cap * sizeof(*p));
        if (!p) { s->error = -2; return; }
        buf->data = p;
        buf->cap = cap;
    }
    memcpy(buf->data + buf->len, words, (size_t)n * sizeof(*words));
    buf->len += n;
}
#define SG64_EMIT(buf,op,...) do { \
    uint32_t inst_[] = { (uint32_t)(op), __VA_ARGS__ }; \
    uint32_t len_ = sizeof(inst_) / sizeof(*inst_); \
    inst_[0] |= len_ << 16; sg64_append(s, &s->buf, inst_, len_); \
} while (0)

static uint32_t sg64_id(struct sg64 *s) {
    if (s->ids.next >= 0x3fffff) { s->error = -1; return 0; }
    return s->ids.next++;
}

static uint32_t sg64_const(struct sg64 *s, uint32_t t, uint32_t bits) {
    uint32_t id = sg64_id(s);
    SG64_EMIT(decl, SpvOpConstant, t, id, bits);
    return id;
}

static uint32_t sg64_binary(struct sg64 *s, uint32_t op, uint32_t t, uint32_t a, uint32_t b) {
    uint32_t id = sg64_id(s);
    SG64_EMIT(body, op, t, id, a, b);
    return id;
}

static uint32_t sg64_bool_type(struct sg64 *s, unsigned n) {
    if (n == 1) return s->b;
    if (!s->boolvec[n]) {
        s->boolvec[n] = sg64_id(s);
        SG64_EMIT(decl, SpvOpTypeVector, s->boolvec[n], s->b, n);
    }
    return s->boolvec[n];
}

static uint32_t sg64_splat(struct sg64 *s, uint32_t t, unsigned n, uint32_t v, int constant) {
    if (n == 1) return v;
    uint32_t id = sg64_id(s);
    uint32_t ins[] = { ((n + 3) << 16) | (constant ? SpvOpConstantComposite : SpvOpCompositeConstruct),
                       t, id, v, v, v, v };
    sg64_append(s, constant ? &s->decl : &s->body, ins, n + 3);
    return id;
}

// A vector OpSelect before SPIR-V 1.4 needs a vector condition.
static uint32_t sg64_select(struct sg64 *s, uint32_t t, unsigned n, uint32_t cond, uint32_t a, uint32_t b) {
    uint32_t id = sg64_id(s);
    cond = sg64_splat(s, sg64_bool_type(s, n), n, cond, 0);
    SG64_EMIT(body, SpvOpSelect, t, id, cond, a, b);
    return id;
}

static uint32_t sg64_raw_word(struct sg64 *s, uint32_t vec) {
    uint32_t lo = sg64_id(s), hi = sg64_id(s);
    SG64_EMIT(body, SpvOpCompositeExtract, s->u, lo, vec, 0);
    SG64_EMIT(body, SpvOpCompositeExtract, s->u, hi, vec, 1);
    return sg64_select(s, s->u, 1, s->high, hi, lo);
}
static uint32_t sg64_vote(struct sg64 *s, uint32_t pred) {
    s->required |= 1u << (SpvCapabilityGroupNonUniformBallot - SpvCapabilityGroupNonUniform);
    uint32_t ballot = sg64_binary(s, SpvOpGroupNonUniformBallot, s->v4, s->scope, pred);
    return sg64_raw_word(s, ballot);
}
static uint32_t sg64_pop(struct sg64 *s, uint32_t x) {
    uint32_t id = sg64_id(s);
    SG64_EMIT(body, SpvOpBitCount, s->u, id, x);
    return id;
}
// Count bits below the first active lane of *this* half. No GLSL.std.450 import needed.
static uint32_t sg64_first(struct sg64 *s) {
    uint32_t a = sg64_vote(s, s->yes);
    uint32_t neg = sg64_binary(s, SpvOpISub, s->u, s->zero, a);
    uint32_t bit = sg64_binary(s, SpvOpBitwiseAnd, s->u, a, neg);
    return sg64_pop(s, sg64_binary(s, SpvOpISub, s->u, bit, s->one));
}
static uint32_t sg64_shuffle(struct sg64 *s, uint32_t t, uint32_t v, uint32_t index) {
    s->required |= 1u << (SpvCapabilityGroupNonUniformShuffle - SpvCapabilityGroupNonUniform);
    uint32_t local = sg64_binary(s, SpvOpBitwiseAnd, s->u, index, s->mask);
    uint32_t physical = sg64_binary(s, SpvOpBitwiseOr, s->u, s->base, local);
    uint32_t id = sg64_id(s);
    SG64_EMIT(body, SpvOpGroupNonUniformShuffle, t, id, s->scope, v, physical);
    return id;
}

static uint32_t sg64_shape(struct sg64 *s, uint32_t t, unsigned *n) {
    if (!t || t >= s->ids.bound || !s->ids.def[t]) return 0;
    const uint32_t *def = s->ids.w + s->ids.def[t];
    *n = 1;
    if ((def[0] & 65535) == SpvOpTypeVector) {
        *n = def[3]; t = def[2];
        if (*n < 2 || *n > 4 || !t || t >= s->ids.bound || !s->ids.def[t]) return 0;
    }
    return t;
}

// Identity for the other half of a native reduction or scan. No divergent control flow.
static uint32_t sg64_identity(struct sg64 *s, uint32_t op, uint32_t t) {
    const uint32_t *d = s->ids.w + s->ids.def[t];
    uint32_t kind = d[0] & 65535, id = sg64_id(s);
    if (kind == SpvOpTypeBool) {
        SG64_EMIT(decl, op == SpvOpGroupNonUniformLogicalAnd ? SpvOpConstantTrue : SpvOpConstantFalse, t, id);
        return id;
    }
    if (kind != SpvOpTypeInt && kind != SpvOpTypeFloat) return 0;
    uint32_t w = d[2];
    if (w != 8 && w != 16 && w != 32 && w != 64) return 0;
    uint64_t sign = UINT64_C(1) << (w - 1), bits = 0;
    uint64_t inf = w == 64 ? UINT64_C(0x7ff0000000000000) : w == 32 ? 0x7f800000 : 0x7c00;
    switch (op) {
    case SpvOpGroupNonUniformIMul: bits = 1; break;
    case SpvOpGroupNonUniformFMul: bits = w == 64 ? UINT64_C(0x3ff0000000000000) : w == 32 ? 0x3f800000 : 0x3c00; break;
    case SpvOpGroupNonUniformSMin: bits = sign - 1; break;
    case SpvOpGroupNonUniformSMax: bits = sign; break;
    case SpvOpGroupNonUniformUMin: case SpvOpGroupNonUniformBitwiseAnd: bits = sign * 2 - 1; break;
    case SpvOpGroupNonUniformFMin: bits = inf; break;
    case SpvOpGroupNonUniformFMax: bits = sign | inf; break;
    default: break;
    }
    if (w < 32 && kind == SpvOpTypeInt && d[3] && (bits & sign)) bits |= UINT64_MAX << w;
    if (w == 64) { SG64_EMIT(decl, SpvOpConstant, t, id, (uint32_t)bits, (uint32_t)(bits >> 32)); }
    else { SG64_EMIT(decl, SpvOpConstant, t, id, (uint32_t)bits); }
    return id;
}

static uint32_t sg64_reduce(struct sg64 *s, const uint32_t *q) {
    unsigned n;
    uint32_t op = q[0] & 65535, t = q[1], elem = sg64_shape(s, t, &n);
    if (!elem || q[4] > SpvGroupOperationExclusiveScan) return 0;
    uint32_t neutral = sg64_identity(s, op, elem);
    if (!neutral) return 0;
    neutral = sg64_splat(s, t, n, neutral, 1);
    uint32_t lo = sg64_select(s, t, n, s->high, neutral, q[5]);
    uint32_t hi = sg64_select(s, t, n, s->high, q[5], neutral);
    uint32_t a = sg64_id(s), b = sg64_id(s);
    SG64_EMIT(body, op, t, a, q[3], q[4], lo);
    SG64_EMIT(body, op, t, b, q[3], q[4], hi);
    return sg64_select(s, t, n, s->high, b, a);
}

static uint32_t sg64_equal(struct sg64 *s, uint32_t src) {
    if (src >= s->ids.bound) return 0;
    unsigned n;
    uint32_t t = s->type[src], elem = sg64_shape(s, t, &n);
    if (!elem) return 0;
    uint32_t kind = s->ids.w[s->ids.def[elem]] & 65535;
    uint32_t first = sg64_shuffle(s, t, src, sg64_first(s));
    uint32_t eq = sg64_binary(s, kind == SpvOpTypeBool ? SpvOpLogicalEqual :
                              kind == SpvOpTypeFloat ? SpvOpFOrdEqual : SpvOpIEqual,
                              sg64_bool_type(s, n), src, first);
    if (n == 1) return eq;
    uint32_t all = sg64_id(s);
    SG64_EMIT(body, SpvOpAll, s->b, all, eq);
    return all;
}

static uint32_t sg64_prefix(struct sg64 *s, int inclusive) {
    uint32_t bit = sg64_binary(s, SpvOpShiftLeftLogical, s->u, s->one, s->lane);
    uint32_t below = sg64_binary(s, SpvOpISub, s->u, bit, s->one);
    return inclusive ? sg64_binary(s, SpvOpBitwiseOr, s->u, below, bit) : below;
}

static uint32_t sg64_vector(struct sg64 *s, uint32_t word) {
    uint32_t id = sg64_id(s);
    SG64_EMIT(body, SpvOpCompositeConstruct, s->v4, id, word, s->zero, s->zero, s->zero);
    return id;
}

static uint32_t sg64_group(struct sg64 *s, const uint32_t *q) {
    uint32_t op = q[0] & 65535, wc = q[0] >> 16;
    if (wc < 4 || q[3] >= s->ids.bound || !s->ids.def[q[3]]) return 0;
    const uint32_t *scope = s->ids.w + s->ids.def[q[3]];
    if (scope[0] != (4u << 16 | SpvOpConstant) || scope[3] != SpvScopeSubgroup) return 0;
    if (op == SpvOpGroupNonUniformElect && wc == 4)
        return sg64_binary(s, SpvOpIEqual, s->b, s->lane, sg64_first(s));
    if (wc < 5) return 0;
    uint32_t src = q[4], t = q[1];
    switch (op) {
    case SpvOpGroupNonUniformAllEqual:
        src = sg64_equal(s, src);
        if (!src) return 0;
        // fall through
    case SpvOpGroupNonUniformAll: {
        uint32_t votes = sg64_vote(s, src);
        return sg64_binary(s, SpvOpIEqual, s->b, votes, sg64_vote(s, s->yes));
    }
    case SpvOpGroupNonUniformAny:
        return sg64_binary(s, SpvOpINotEqual, s->b, sg64_vote(s, src), s->zero);
    case SpvOpGroupNonUniformBallot:
        return sg64_vector(s, sg64_vote(s, src));
    case SpvOpGroupNonUniformBroadcastFirst:
        return sg64_shuffle(s, t, src, sg64_first(s));
    case SpvOpGroupNonUniformInverseBallot:
    case SpvOpGroupNonUniformBallotBitExtract:
    case SpvOpGroupNonUniformBallotBitCount: {
        int count = op == SpvOpGroupNonUniformBallotBitCount;
        if (wc != (op == SpvOpGroupNonUniformInverseBallot ? 5u : 6u)) return 0;
        uint32_t word = sg64_id(s);
        SG64_EMIT(body, SpvOpCompositeExtract, s->u, word, count ? q[5] : src, 0);
        if (count) {
            if (q[4] > SpvGroupOperationExclusiveScan) return 0;
            if (q[4] != SpvGroupOperationReduce)
                word = sg64_binary(s, SpvOpBitwiseAnd, s->u, word,
                                   sg64_prefix(s, q[4] == SpvGroupOperationInclusiveScan));
            return sg64_pop(s, word);
        }
        uint32_t idx = wc == 5 ? s->lane : q[5];
        uint32_t bit = sg64_binary(s, SpvOpShiftLeftLogical, s->u, s->one, idx);
        return sg64_binary(s, SpvOpINotEqual, s->b, sg64_binary(s, SpvOpBitwiseAnd, s->u, word, bit), s->zero);
    }
    case SpvOpGroupNonUniformBroadcast:
    case SpvOpGroupNonUniformShuffle:
    case SpvOpGroupNonUniformShuffleXor:
    case SpvOpGroupNonUniformShuffleUp:
    case SpvOpGroupNonUniformShuffleDown: {
        if (wc != 6) return 0;
        uint32_t i = q[5];
        if (op == SpvOpGroupNonUniformShuffleXor) i = sg64_binary(s, SpvOpBitwiseXor, s->u, s->lane, i);
        if (op == SpvOpGroupNonUniformShuffleUp) i = sg64_binary(s, SpvOpISub, s->u, s->lane, i);
        if (op == SpvOpGroupNonUniformShuffleDown) i = sg64_binary(s, SpvOpIAdd, s->u, s->lane, i);
        return sg64_shuffle(s, t, src, i);
    }
    default:
        if (wc == 6 && op >= SpvOpGroupNonUniformIAdd && op <= SpvOpGroupNonUniformLogicalXor)
            return sg64_reduce(s, q);
        return 0;
    }
}

static int sg64_builtin(uint32_t builtin) {
    return builtin == SpvBuiltInSubgroupSize || builtin == SpvBuiltInSubgroupLocalInvocationId ||
           (builtin >= SpvBuiltInSubgroupEqMask && builtin <= SpvBuiltInSubgroupLtMask);
}

static uint32_t sg64_load(struct sg64 *s, uint32_t ptr) {
    unsigned kind = s->ids.kind[ptr];
    if (kind == SpvBuiltInSubgroupSize) return s->width;
    if (kind == SpvBuiltInSubgroupLocalInvocationId) return s->lane;
    // ids.kind stores the five mask builtins as offsets 1..5 in a byte.
    unsigned mask = SpvBuiltInSubgroupEqMask + kind - 1;
    uint32_t word;
    if (mask == SpvBuiltInSubgroupEqMask) word = sg64_binary(s, SpvOpShiftLeftLogical, s->u, s->one, s->lane);
    else {
        word = sg64_prefix(s, mask == SpvBuiltInSubgroupGtMask || mask == SpvBuiltInSubgroupLeMask);
        if (mask == SpvBuiltInSubgroupGeMask || mask == SpvBuiltInSubgroupGtMask) {
            uint32_t inv = sg64_id(s);
            SG64_EMIT(body, SpvOpNot, s->u, inv, word);
            word = inv;
        }
    }
    uint32_t vec = sg64_vector(s, word);
    if (!s->index[ptr]) return vec;
    uint32_t id = sg64_id(s);
    SG64_EMIT(body, SpvOpVectorExtractDynamic, s->u, id, vec, s->index[ptr]);
    return id;
}

// Materialise the physical lane in the same basic block as its consumer. In
// particular, no definition from a divergent block may escape to another block.
static void sg64_lane(struct sg64 *s) {
    if (s->lane) return;
    uint32_t raw = sg64_id(s);
    SG64_EMIT(body, SpvOpLoad, s->input_type, raw, s->input);
    if (s->input_type != s->u) {
        uint32_t cast = sg64_id(s);
        SG64_EMIT(body, SpvOpBitcast, s->u, cast, raw);
        raw = cast;
    }
    s->lane = sg64_binary(s, SpvOpBitwiseAnd, s->u, raw, s->mask);
    s->base = sg64_binary(s, SpvOpBitwiseAnd, s->u, raw, s->width);
    s->high = sg64_binary(s, SpvOpUGreaterThanEqual, s->b, raw, s->width);
}

// Find the existing input and types before allocating ids. A vote-only
// module may declare neither a lane variable nor a uvec4.
static int sg64_prepare(struct sg64 *s, uint32_t fn) {
    const uint32_t *w = s->ids.w;
    uint32_t bound = s->ids.bound;
    for (uint32_t p = 5; p < fn; p += w[p] >> 16) {
        const uint32_t *q = w + p;
        uint32_t wc = q[0] >> 16, op = q[0] & 65535;
        if (op == SpvOpDecorate && wc == 4 && q[2] == SpvDecorationBuiltIn && sg64_builtin(q[3])) {
            if (q[1] >= bound) return 0;
            if (q[3] == SpvBuiltInSubgroupLocalInvocationId) s->input = q[1];
            s->ids.kind[q[1]] = q[3] < 256 ? q[3] : q[3] - SpvBuiltInSubgroupEqMask + 1;
        }
        if (op == SpvOpMemberDecorate && wc == 5 && q[3] == SpvDecorationBuiltIn && sg64_builtin(q[4])) return 0;
        if (wc >= 2 && q[1] < bound) {
            if (op == SpvOpTypeBool && wc == 2) s->b = q[1];
            if (op == SpvOpTypeInt && wc == 4 && q[2] == 32 && !q[3]) s->u = q[1];
            if (op == SpvOpTypeVector && wc == 4) {
                if (q[2] == s->u && q[3] == 4) s->v4 = q[1];
                if (q[2] == s->b && q[3] <= 4) s->boolvec[q[3]] = q[1];
            }
            if (op == SpvOpTypePointer && wc == 4 && q[2] == SpvStorageClassInput && q[3] == s->u)
                s->ptr = q[1];
            if ((op == SpvOpTypeBool && wc == 2) || (op == SpvOpTypeInt && wc == 4) ||
                (op == SpvOpTypeFloat && wc == 3) || (op == SpvOpTypeVector && wc == 4) ||
                (op == SpvOpTypePointer && wc == 4))
                s->ids.def[q[1]] = p;
        }
        if (op == SpvOpConstant && wc == 4 && q[2] < bound) s->ids.def[q[2]] = p;
        if (op == SpvOpVariable && wc >= 4 && q[2] == s->input && q[1] < bound) {
            const uint32_t *pt = w + s->ids.def[q[1]];
            if (pt[0] != (4u << 16 | SpvOpTypePointer) || !nvk_sg_int32(&s->ids, pt[3])) return 0;
            s->input_type = pt[3];
        }
    }
    if (!s->u) { s->u = sg64_id(s); SG64_EMIT(decl, SpvOpTypeInt, s->u, 32, 0); }
    if (!s->b) { s->b = sg64_id(s); SG64_EMIT(decl, SpvOpTypeBool, s->b); }
    if (!s->v4) { s->v4 = sg64_id(s); SG64_EMIT(decl, SpvOpTypeVector, s->v4, s->u, 4); }
    if (!s->input) {
        if (!s->ptr) { s->ptr = sg64_id(s); SG64_EMIT(decl, SpvOpTypePointer, s->ptr, SpvStorageClassInput, s->u); }
        s->input = s->added = sg64_id(s);
        s->input_type = s->u;
        SG64_EMIT(decl, SpvOpVariable, s->ptr, s->input, SpvStorageClassInput);
    }
    if (!s->input_type) return 0;
    s->zero = sg64_const(s, s->u, 0);
    s->one = sg64_const(s, s->u, 1);
    s->scope = sg64_const(s, s->u, SpvScopeSubgroup);
    s->mask = sg64_const(s, s->u, 31);
    s->width = sg64_const(s, s->u, 32);
    s->yes = sg64_id(s);
    SG64_EMIT(decl, SpvOpConstantTrue, s->b, s->yes);
    s->required = 1;
    return 1;
}

static int sg64_rewrite(struct sg64 *s, uint32_t fn, uint32_t nw) {
    const uint32_t *w = s->ids.w;
    uint32_t bound = s->ids.bound;
    for (uint32_t p = 5; p < nw && !s->error; p += w[p] >> 16) {
        const uint32_t *q = w + p;
        uint32_t wc = q[0] >> 16, op = q[0] & 65535;
        // A typed result starts with an existing type id. Track its type
        // for AllEqual, whose result type is always scalar bool.
        if (wc >= 3 && q[1] < bound && q[2] < bound && s->ids.def[q[1]] &&
            (w[s->ids.def[q[1]]] & 65535) <= SpvOpTypeVector) s->type[q[2]] = q[1];
        if (p < fn) continue;
        if (op == SpvOpLabel) s->lane = 0;
        int group = op >= SpvOpGroupNonUniformElect && op <= SpvOpGroupNonUniformLogicalXor &&
                    op != SpvOpGroupNonUniformBallotFindLSB && op != SpvOpGroupNonUniformBallotFindMSB;
        int input = wc >= 4 && q[3] < bound && s->ids.kind[q[3]];
        if ((op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain) && input) {
            if (wc != 5 || q[2] >= bound || s->ids.kind[q[3]] > 5 || s->index[q[3]]) return 0;
            s->ids.kind[q[2]] = s->ids.kind[q[3]];
            s->index[q[2]] = q[4];
        } else if ((op == SpvOpLoad && input) || group) {
            if (wc < 4) return 0;
            sg64_lane(s);
            uint32_t value = group ? sg64_group(s, q) : sg64_load(s, q[3]);
            if (!value) return 0;
            int cast = !group && q[1] != s->u && q[1] != s->v4;
            SG64_EMIT(body, cast ? SpvOpBitcast : SpvOpCopyObject, q[1], q[2], value);
            continue;
        } else if (nvk_sg_pointer_use(&s->ids, q)) return 0;
        // BallotFind* already sees the compact logical word; quad operations
        // never straddle the boundary between lanes 31 and 32.
        sg64_append(s, &s->body, q, wc);
    }
    return !s->error;
}

// 0 = no relevant instruction, 1 = rewritten, -1 = unsupported, -2 = allocation failure.
// Input is immutable. Only publish a complete module, with its original result ids.
static inline int nvn_vk_subgroup64(const uint32_t *w, uint32_t nw, uint32_t features,
                                    uint32_t **out, uint32_t *words) {
    *out = NULL; *words = nw;
    if (!w || nw < 5 || w[0] != SpvMagicNumber || !w[3] || w[3] > 1048576 || nw > (1u << 24)) return -1;
    uint32_t ep = 0, fn = 0, annotations = 0;
    unsigned caps = 0;
    int use = 0;
    for (uint32_t p = 5; p < nw;) {
        const uint32_t *q = w + p;
        uint32_t wc = q[0] >> 16, op = q[0] & 65535;
        if (!wc || wc > nw - p) return -1;
        // Every original declaration survives, even without an executable
        // subgroup instruction. The eight core capability offsets correspond
        // to the Vulkan subgroup feature bits from BASIC through QUAD.
        if (op == SpvOpCapability) {
            if (wc != 2) return -1;
            if (q[1] >= SpvCapabilityGroupNonUniform && q[1] <= SpvCapabilityGroupNonUniformQuad)
                caps |= 1u << (q[1] - SpvCapabilityGroupNonUniform);
        }
        if (op == SpvOpEntryPoint) {
            if (ep || wc < 4 || wc == 65535) return -1;
            ep = p;
        }
        if (!annotations && op >= SpvOpTypeVoid && op <= SpvOpTypeForwardPointer) annotations = p;
        if (!fn && op == SpvOpFunction) fn = p;
        if ((op == SpvOpDecorate && wc == 4 && q[2] == SpvDecorationBuiltIn && sg64_builtin(q[3])) ||
            (op == SpvOpMemberDecorate && wc == 5 && q[3] == SpvDecorationBuiltIn && sg64_builtin(q[4])) ||
            (op >= SpvOpGroupNonUniformElect && op <= SpvOpGroupNonUniformLogicalXor)) use = 1;
        p += wc;
    }
    if (caps & ~features) return -1;
    if (!use) return 0;
    if (!ep || !annotations || !fn || ep >= annotations || annotations >= fn) return -1;
    struct sg64 state = {.ids = {.w = w, .bound = w[3], .next = w[3]}};
    struct sg64 *s = &state;
    s->ids.kind = calloc(w[3], 1);
    s->ids.def = calloc(w[3], sizeof(uint32_t));
    s->type = calloc(w[3], sizeof(uint32_t));
    s->index = calloc(w[3], sizeof(uint32_t));
    int rc = -1;
    if (!s->ids.kind || !s->ids.def || !s->type || !s->index) { rc = -2; goto done; }
    if (!sg64_prepare(s, fn) || !sg64_rewrite(s, fn, nw)) goto done;
    // Also check the capabilities introduced by lowering (e.g. Broadcast to Shuffle).
    if (s->required & ~features) goto done;
    sg64_append(s, &s->module, w, 5);
    for (unsigned i = 0; i <= SpvCapabilityGroupNonUniformQuad - SpvCapabilityGroupNonUniform; ++i)
        if ((s->required & ~caps) & (1u << i)) {
            SG64_EMIT(module, SpvOpCapability, SpvCapabilityGroupNonUniform + i);
        }
    for (uint32_t p = 5; p < fn; p += w[p] >> 16) {
        uint32_t wc = w[p] >> 16;
        if (s->added && p == annotations) {
            SG64_EMIT(module, SpvOpDecorate, s->input, SpvDecorationBuiltIn, SpvBuiltInSubgroupLocalInvocationId);
            if (w[ep+1] == SpvExecutionModelFragment) {
                SG64_EMIT(module, SpvOpDecorate, s->input, SpvDecorationFlat);
            }
        }
        if (s->added && p == ep) {
            uint32_t head = w[p] + (1u << 16);
            sg64_append(s, &s->module, &head, 1);
            sg64_append(s, &s->module, w+p+1, wc-1);
            sg64_append(s, &s->module, &s->input, 1);
        } else sg64_append(s, &s->module, w+p, wc);
    }
    sg64_append(s, &s->module, s->decl.data, s->decl.len);
    sg64_append(s, &s->module, s->body.data, s->body.len);
    if (!s->error) {
        s->module.data[3] = s->ids.next;
        *out = s->module.data; *words = s->module.len;
        s->module.data = NULL; rc = 1;
    }
done:
    free(s->ids.kind); free(s->ids.def); free(s->type); free(s->index);
    free(s->decl.data); free(s->body.data); free(s->module.data);
    return s->error ? s->error : rc;
}
#undef SG64_EMIT
