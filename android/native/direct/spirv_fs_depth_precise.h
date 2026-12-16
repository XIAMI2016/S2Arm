// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Fragment DepthReplacing precision guard:
//   When a Fragment shader writes gl_FragDepth (OpExecutionMode <entry> DepthReplacing),
//   drivers using Mesa NIR algebraic optimization (e.g. Freedreno/Turnip, Lavapipe) may
//   rewrite undecorated FP arithmetic such as `fma(x, -z, x) + z` into `fma(1.0 - x, z, x)`.
//   That 1-ULP shift crosses D16_UNORM half-point rounding boundaries (e.g. 0x3f191919 ->
//   0x3f19191a, D16 0x9918 -> 0x9919) and causes downstream VK_COMPARE_OP_EQUAL passes whose
//   matching VS carries NoContraction to reject 100% of fragments.
//   Adding SpvDecorationNoContraction to floating-point arithmetic instructions in
//   DepthReplacing Fragment modules preserves the exact IEEE-754 operation order without
//   changing ID bounds or non-DepthReplacing shaders.
//   Covered target set: scalar/vector FP ops OpFNegate, OpFAdd, OpFSub, OpFMul, OpFDiv,
//   OpFRem, OpFMod, OpVectorTimesScalar, OpDot, plus GLSL.std.450 OpExtInst Fma (50).
//   Matrix multiply ops (OpMatrixTimes*, OpVectorTimesMatrix, OpOuterProduct) are excluded
//   because guest-to-SPIR-V translation lowers them to scalar/vector FP ops and does not
//   emit matrix arithmetic instructions.
#ifndef S2A_SPIRV_FS_DEPTH_PRECISE_H
#define S2A_SPIRV_FS_DEPTH_PRECISE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../../graphics/third_party/spirv_cross/GLSL.std.450.h"
#include "../../../graphics/third_party/spirv_cross/spirv.h"

enum {
    S2A_FSDP_MAX_BOUND = 0x3fffffu,
    S2A_FSDP_FLAG_FLOAT_SCALAR = 1u << 0,
    S2A_FSDP_FLAG_FLOAT_VECTOR = 1u << 1,
    S2A_FSDP_FLAG_GLSL_IMPORT  = 1u << 2,
    S2A_FSDP_FLAG_HAS_NC       = 1u << 3,
    S2A_FSDP_FLAG_NEED_NC      = 1u << 4,
    S2A_FSDP_FLAG_DEC_GROUP    = 1u << 5,
    S2A_FSDP_FLAG_FRAG_ENTRY   = 1u << 6,
    S2A_FSDP_FLAG_DEPTH_REPL   = 1u << 7,
};

static inline int s2a_fsdp_is_annot_op(uint32_t op) {
    return op == SpvOpDecorate || op == SpvOpMemberDecorate ||
           op == SpvOpDecorationGroup || op == SpvOpGroupDecorate ||
           op == SpvOpGroupMemberDecorate || op == SpvOpDecorateId ||
           op == SpvOpDecorateString || op == SpvOpMemberDecorateString;
}

static inline int s2a_fsdp_is_pre_section9_op(uint32_t op) {
    return op == SpvOpNop ||
           op == SpvOpCapability || op == SpvOpExtension || op == SpvOpExtInstImport ||
           op == SpvOpMemoryModel || op == SpvOpEntryPoint ||
           op == SpvOpExecutionMode || op == SpvOpExecutionModeId ||
           op == SpvOpString || op == SpvOpSourceExtension ||
           op == SpvOpSource || op == SpvOpSourceContinued ||
           op == SpvOpName || op == SpvOpMemberName || op == SpvOpModuleProcessed ||
           s2a_fsdp_is_annot_op(op);
}

static inline int s2a_fsdp_is_target_arith(const uint32_t *p, uint32_t op, uint32_t wc,
                                           const uint8_t *flags, uint32_t bound) {
    switch (op) {
    case SpvOpFNegate:
        return wc == 4;
    case SpvOpFAdd:
    case SpvOpFSub:
    case SpvOpFMul:
    case SpvOpFDiv:
    case SpvOpFRem:
    case SpvOpFMod:
    case SpvOpVectorTimesScalar:
    case SpvOpDot:
        return wc == 5;
    case SpvOpExtInst:
        return wc == 8 && p[3] != 0 && p[3] < bound &&
               (flags[p[3]] & S2A_FSDP_FLAG_GLSL_IMPORT) &&
               p[4] == (uint32_t)GLSLstd450Fma;
    default:
        return 0;
    }
}

static inline void s2a_fsdp_err(char *err, size_t err_cap, const char *msg) {
    if (err && err_cap) snprintf(err, err_cap, "%s", msg);
}

// Patch a Fragment SPIR-V module that declares OpExecutionMode <entry> DepthReplacing so all
// floating-point arithmetic instructions carry OpDecorate <id> NoContraction.
//
// Return:
//   > 0 : count of added NoContraction decorations; *out is malloc'd, *out_bytes is byte size.
//     0 : untouched (not DepthReplacing Fragment, or all target ops already carry NoContraction);
//         *out = NULL, *out_bytes = 0 (zero copy).
//    < 0: malformed / invalid SPIR-V or OOM; *out = NULL, *out_bytes = 0, reason written to err.
static inline int s2a_spirv_fs_depth_precise(const uint32_t *w, size_t bytes,
                                             uint32_t **out, size_t *out_bytes,
                                             char *err, size_t err_cap) {
    if (out) *out = NULL;
    if (out_bytes) *out_bytes = 0;
    if (err && err_cap) err[0] = '\0';

    if (!w || !out || !out_bytes) {
        s2a_fsdp_err(err, err_cap, "fs_depth_precise: null argument");
        return -1;
    }
    if (bytes < 20u || (bytes & 3u) != 0u) {
        s2a_fsdp_err(err, err_cap, "fs_depth_precise: truncated or unaligned SPIR-V");
        return -1;
    }
    if (w[0] != SpvMagicNumber || w[4] != 0u) {
        s2a_fsdp_err(err, err_cap, "fs_depth_precise: bad SPIR-V header");
        return -1;
    }
    const uint32_t bound = w[3];
    if (bound == 0u || bound > S2A_FSDP_MAX_BOUND) {
        s2a_fsdp_err(err, err_cap, "fs_depth_precise: invalid ID bound");
        return -1;
    }
    const size_t nw = bytes / sizeof(uint32_t);

    // Fast zero-alloc pass: validate framing over whole module and detect whether any
    // Fragment entry point declares OpExecutionMode <entry> DepthReplacing.
    uint32_t frag_eps[16];
    size_t n_frag_eps = 0;
    int overflow_eps = 0;
    int any_depth_repl = 0;
    uint32_t depth_repl_eps[16];
    size_t n_depth_repl = 0;

    for (size_t i = 5; i < nw;) {
        const uint32_t first = w[i];
        const uint32_t wc = first >> 16;
        const uint32_t op = first & 0xffffu;
        if (wc == 0u || wc > nw - i) {
            s2a_fsdp_err(err, err_cap, "fs_depth_precise: malformed instruction length");
            return -1;
        }
        if (op == SpvOpEntryPoint) {
            if (wc < 4u || w[i + 2] == 0u || w[i + 2] >= bound) {
                s2a_fsdp_err(err, err_cap, "fs_depth_precise: malformed OpEntryPoint");
                return -1;
            }
            if (w[i + 1] == SpvExecutionModelFragment) {
                if (n_frag_eps < 16u) frag_eps[n_frag_eps++] = w[i + 2];
                else overflow_eps = 1;
            }
        } else if (op == SpvOpExecutionMode) {
            if (wc < 3u || w[i + 1] == 0u || w[i + 1] >= bound) {
                s2a_fsdp_err(err, err_cap, "fs_depth_precise: malformed OpExecutionMode");
                return -1;
            }
            if (w[i + 2] == SpvExecutionModeDepthReplacing) {
                any_depth_repl = 1;
                if (n_depth_repl < 16u) depth_repl_eps[n_depth_repl++] = w[i + 1];
                else overflow_eps = 1;
            }
        }
        i += wc;
    }

    if (!any_depth_repl || (n_frag_eps == 0u && !overflow_eps)) {
        return 0;
    }
    if (!overflow_eps) {
        int matched = 0;
        for (size_t a = 0; a < n_frag_eps && !matched; a++) {
            for (size_t b = 0; b < n_depth_repl; b++) {
                if (frag_eps[a] == depth_repl_eps[b]) { matched = 1; break; }
            }
        }
        if (!matched) return 0;
    }

    uint8_t *flags = (uint8_t *)calloc(bound, sizeof(uint8_t));
    if (!flags) {
        s2a_fsdp_err(err, err_cap, "fs_depth_precise: out of memory");
        return -1;
    }

    size_t last_annot_end = 0;
    size_t first_section9 = 0;
    int in_function = 0;
    size_t need_count = 0;
    int matched_entry = 0;

    for (size_t i = 5; i < nw;) {
        const uint32_t *p = w + i;
        const uint32_t wc = p[0] >> 16;
        const uint32_t op = p[0] & 0xffffu;

        if (!in_function) {
            if (s2a_fsdp_is_annot_op(op)) {
                if (first_section9 != 0u) {
                    free(flags);
                    s2a_fsdp_err(err, err_cap, "fs_depth_precise: annotation after types/globals");
                    return -1;
                }
                last_annot_end = i + wc;
            } else if (!first_section9 && !s2a_fsdp_is_pre_section9_op(op)) {
                first_section9 = i;
            }
        }

        switch (op) {
        case SpvOpExtInstImport:
            if (wc < 3u || p[1] == 0u || p[1] >= bound) {
                free(flags);
                s2a_fsdp_err(err, err_cap, "fs_depth_precise: malformed OpExtInstImport");
                return -1;
            }
            {
                const char *s = (const char *)(p + 2);
                const size_t max_bytes = (size_t)(wc - 2u) * sizeof(uint32_t);
                if (!memchr(s, '\0', max_bytes)) {
                    free(flags);
                    s2a_fsdp_err(err, err_cap, "fs_depth_precise: unterminated OpExtInstImport");
                    return -1;
                }
                if (strcmp(s, "GLSL.std.450") == 0)
                    flags[p[1]] |= S2A_FSDP_FLAG_GLSL_IMPORT;
            }
            break;
        case SpvOpEntryPoint:
            if (p[1] == SpvExecutionModelFragment) {
                flags[p[2]] |= S2A_FSDP_FLAG_FRAG_ENTRY;
                if (flags[p[2]] & S2A_FSDP_FLAG_DEPTH_REPL) matched_entry = 1;
            }
            break;
        case SpvOpExecutionMode:
            if (p[2] == SpvExecutionModeDepthReplacing) {
                flags[p[1]] |= S2A_FSDP_FLAG_DEPTH_REPL;
                if (flags[p[1]] & S2A_FSDP_FLAG_FRAG_ENTRY) matched_entry = 1;
            }
            break;
        case SpvOpDecorationGroup:
            if (wc != 2u || p[1] == 0u || p[1] >= bound) {
                free(flags);
                s2a_fsdp_err(err, err_cap, "fs_depth_precise: malformed OpDecorationGroup");
                return -1;
            }
            flags[p[1]] |= S2A_FSDP_FLAG_DEC_GROUP;
            break;
        case SpvOpDecorate:
            if (wc < 3u || p[1] == 0u || p[1] >= bound) {
                free(flags);
                s2a_fsdp_err(err, err_cap, "fs_depth_precise: malformed OpDecorate");
                return -1;
            }
            if (wc == 3u && p[2] == SpvDecorationNoContraction)
                flags[p[1]] |= S2A_FSDP_FLAG_HAS_NC;
            break;
        case SpvOpGroupDecorate:
            if (wc < 2u || p[1] == 0u || p[1] >= bound) {
                free(flags);
                s2a_fsdp_err(err, err_cap, "fs_depth_precise: malformed OpGroupDecorate");
                return -1;
            }
            if (flags[p[1]] & S2A_FSDP_FLAG_HAS_NC) {
                for (uint32_t k = 2; k < wc; k++) {
                    if (p[k] == 0u || p[k] >= bound) {
                        free(flags);
                        s2a_fsdp_err(err, err_cap, "fs_depth_precise: out-of-bound OpGroupDecorate target");
                        return -1;
                    }
                    flags[p[k]] |= S2A_FSDP_FLAG_HAS_NC;
                }
            }
            break;
        case SpvOpTypeFloat:
            if (wc < 3u || p[1] == 0u || p[1] >= bound) {
                free(flags);
                s2a_fsdp_err(err, err_cap, "fs_depth_precise: malformed OpTypeFloat");
                return -1;
            }
            flags[p[1]] |= S2A_FSDP_FLAG_FLOAT_SCALAR;
            break;
        case SpvOpTypeVector:
            if (wc != 4u || p[1] == 0u || p[1] >= bound || p[2] == 0u || p[2] >= bound) {
                free(flags);
                s2a_fsdp_err(err, err_cap, "fs_depth_precise: malformed OpTypeVector");
                return -1;
            }
            if (flags[p[2]] & S2A_FSDP_FLAG_FLOAT_SCALAR)
                flags[p[1]] |= S2A_FSDP_FLAG_FLOAT_VECTOR;
            break;
        case SpvOpFunction:
            if (in_function || wc != 5u) {
                free(flags);
                s2a_fsdp_err(err, err_cap, "fs_depth_precise: malformed OpFunction");
                return -1;
            }
            in_function = 1;
            break;
        case SpvOpFunctionEnd:
            if (!in_function || wc != 1u) {
                free(flags);
                s2a_fsdp_err(err, err_cap, "fs_depth_precise: malformed OpFunctionEnd");
                return -1;
            }
            in_function = 0;
            break;
        default:
            if (in_function && s2a_fsdp_is_target_arith(p, op, wc, flags, bound)) {
                const uint32_t res_ty = p[1];
                const uint32_t res_id = p[2];
                if (res_ty == 0u || res_ty >= bound || res_id == 0u || res_id >= bound) {
                    free(flags);
                    s2a_fsdp_err(err, err_cap, "fs_depth_precise: out-of-bound arithmetic ID");
                    return -1;
                }
                if ((flags[res_ty] & (S2A_FSDP_FLAG_FLOAT_SCALAR | S2A_FSDP_FLAG_FLOAT_VECTOR)) != 0u &&
                    !(flags[res_id] & (S2A_FSDP_FLAG_HAS_NC | S2A_FSDP_FLAG_NEED_NC))) {
                    flags[res_id] |= S2A_FSDP_FLAG_NEED_NC;
                    need_count++;
                }
            }
            break;
        }
        i += wc;
    }

    if (in_function) {
        free(flags);
        s2a_fsdp_err(err, err_cap, "fs_depth_precise: unterminated OpFunction");
        return -1;
    }
    if (!matched_entry || need_count == 0u) {
        free(flags);
        return 0;
    }

    const size_t insert_at = last_annot_end ? last_annot_end : (first_section9 ? first_section9 : nw);
    if (insert_at < 5u || insert_at > nw) {
        free(flags);
        s2a_fsdp_err(err, err_cap, "fs_depth_precise: invalid decoration insertion point");
        return -1;
    }
    const size_t extra_words = need_count * 3u;
    if (extra_words / 3u != need_count || nw > SIZE_MAX / sizeof(uint32_t) - extra_words) {
        free(flags);
        s2a_fsdp_err(err, err_cap, "fs_depth_precise: patched module size overflow");
        return -1;
    }

    const size_t total_words = nw + extra_words;
    uint32_t *patched = (uint32_t *)malloc(total_words * sizeof(uint32_t));
    if (!patched) {
        free(flags);
        s2a_fsdp_err(err, err_cap, "fs_depth_precise: out of memory");
        return -1;
    }

    memcpy(patched, w, insert_at * sizeof(uint32_t));
    size_t dst = insert_at;
    const uint32_t op_decorate = (3u << 16) | (uint32_t)SpvOpDecorate;
    for (uint32_t id = 1; id < bound; id++) {
        if (flags[id] & S2A_FSDP_FLAG_NEED_NC) {
            patched[dst++] = op_decorate;
            patched[dst++] = id;
            patched[dst++] = (uint32_t)SpvDecorationNoContraction;
        }
    }
    memcpy(patched + dst, w + insert_at, (nw - insert_at) * sizeof(uint32_t));
    free(flags);

    *out = patched;
    *out_bytes = total_words * sizeof(uint32_t);
    return (int)need_count;
}

#endif
