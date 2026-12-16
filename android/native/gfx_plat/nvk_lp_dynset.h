// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "nvn/nvn_vk_program_result.h"

/* Two-pass atomic LibPack graphics Dyn-UBO descriptor-set splitter.
 * Moves all set-0 UBO bindings (including program-level support, drv0, C1, CBUF)
 * into dedicated set 1 when the whole program mixes UBO and non-UBO descriptors
 * and deduplicated UBO descriptor count is within dyn_limit (<= 32).
 *
 * Pass 1 validates every present graphics stage and every binding read-only.
 * Pass 2 commits DescriptorSet literal 0->1 patches and fp->bindings[].set=1
 * only after Pass 1 succeeds completely, guaranteeing zero half-mutation. */

enum nvk_lp_dynset_reason {
    NVK_LP_DYNSET_OK = 0,
    /* Normal inapplicable / policy skips (return 0, zero bytes mutated, caller proceeds normally). */
    NVK_LP_DYNSET_SKIP_DISABLED,
    NVK_LP_DYNSET_SKIP_COMPUTE,
    NVK_LP_DYNSET_SKIP_EMPTY,
    NVK_LP_DYNSET_SKIP_NONZERO_SET,
    NVK_LP_DYNSET_SKIP_POOL,
    NVK_LP_DYNSET_SKIP_SINGLE_CLASS,
    NVK_LP_DYNSET_SKIP_OVER_LIMIT,
    NVK_LP_DYNSET_SKIP_BINDING_CONFLICT,
    NVK_LP_DYNSET_SKIP_DECORATION_GROUP,
    NVK_LP_DYNSET_SKIP_NOT_UBO_BLOCK,
    NVK_LP_DYNSET_SKIP_ALLOC_CAP,
    NVK_LP_DYNSET_SKIP_UNUSED_UBO_REFL,
    /* Real errors (return -1 for corrupt/mismatched input, -2 for real calloc OOM; zero bytes mutated). */
    NVK_LP_DYNSET_ERR_BAD_SPIRV,
    NVK_LP_DYNSET_ERR_BAD_DECORATION,
    NVK_LP_DYNSET_ERR_UNMATCHED_BINDING,
    NVK_LP_DYNSET_ERR_OOM,
};

struct nvk_lp_dynset_patch {
    uint8_t stage;
    size_t word_idx;
};

struct nvk_lp_dynset_id {
    uint8_t kind;        /* 1=OpVariable, 2=OpTypePointer, 3=OpTypeStruct, 4=OpTypeImage,
                            5=OpTypeSampler, 6=OpTypeSampledImage, 7=OpTypeArray/RuntimeArray */
    uint8_t has_block;
    uint8_t has_bufblock;
    uint8_t img_dim;     /* OpTypeImage Dim operand (5 = Buffer) */
    uint8_t img_sampled; /* OpTypeImage Sampled operand (1 = sampled, 2 = storage) */
    uint8_t n_set;
    uint8_t n_bind;
    uint32_t sc;         /* StorageClass for OpVariable / OpTypePointer */
    uint32_t type_id;    /* OpVariable: result type; Pointer: pointee; SampledImage: image; Array: elem */
    uint32_t set_val;
    uint32_t bind_val;
    size_t set_word_idx; /* word offset of DescriptorSet literal in SPIR-V */
};

static inline uint32_t nvk_dynset_rd32(const uint8_t *buf, size_t word_idx) {
    uint32_t v = 0;
    memcpy(&v, buf + word_idx * 4u, 4u);
    return v;
}

static inline void nvk_dynset_wr32(uint8_t *buf, size_t word_idx, uint32_t v) {
    memcpy(buf + word_idx * 4u, &v, 4u);
}

static inline int nvk_dynset_ret(enum nvk_lp_dynset_reason *out_reason, enum nvk_lp_dynset_reason r, int code) {
    if (out_reason) *out_reason = r;
    return code;
}

static inline int nvk_dynset_skip(enum nvk_lp_dynset_reason *out_reason, enum nvk_lp_dynset_reason r) {
    return nvk_dynset_ret(out_reason, r, 0);
}

static inline int nvk_dynset_err(enum nvk_lp_dynset_reason *out_reason, enum nvk_lp_dynset_reason r) {
    return nvk_dynset_ret(out_reason, r, r == NVK_LP_DYNSET_ERR_OOM ? -2 : -1);
}

static inline int nvk_dynset_is_err_reason(enum nvk_lp_dynset_reason r) {
    return r >= NVK_LP_DYNSET_ERR_BAD_SPIRV;
}

static inline int nvk_dynset_static_var_matches_binding(const struct nvk_lp_dynset_id *ids, uint32_t bound,
                                                        const struct nvk_lp_dynset_id *x,
                                                        const struct fd_binding *b) {
    enum {
        SPV_SC_UNIFORM_CONSTANT = 0u,
        SPV_SC_UNIFORM = 2u,
        SPV_SC_STORAGE_BUFFER = 12u,
        SPV_DIM_BUFFER = 5u,
    };
    if (x->type_id == 0 || x->type_id >= bound) return 0;
    const struct nvk_lp_dynset_id *ptr = &ids[x->type_id];
    if (ptr->kind != 2 || ptr->sc != x->sc) return 0;
    uint32_t tid = ptr->type_id;
    for (int d = 0; d < 8 && tid > 0 && tid < bound && ids[tid].kind == 7; d++)
        tid = ids[tid].type_id;
    if (tid == 0 || tid >= bound) return 0;
    const struct nvk_lp_dynset_id *leaf = &ids[tid];

    if (b->kind == 1) {
        /* Storage buffer (SSBO): StorageBuffer+Block or legacy Uniform+BufferBlock. */
        if (x->sc == SPV_SC_STORAGE_BUFFER)
            return leaf->kind == 3 && leaf->has_block;
        if (x->sc == SPV_SC_UNIFORM)
            return leaf->kind == 3 && leaf->has_bufblock;
        return 0;
    }
    if (b->kind == 2) {
        /* Texture / combined image sampler / separate sampler / read-only texel buffer. */
        if (x->sc != SPV_SC_UNIFORM_CONSTANT) return 0;
        if (leaf->kind == 5) return !b->texel_buffer; /* OpTypeSampler */
        const struct nvk_lp_dynset_id *img = leaf;
        if (leaf->kind == 6) { /* OpTypeSampledImage */
            if (leaf->type_id == 0 || leaf->type_id >= bound) return 0;
            img = &ids[leaf->type_id];
        }
        if (img->kind != 4 || img->img_sampled != 1) return 0;
        return b->texel_buffer ? (img->img_dim == SPV_DIM_BUFFER) : (img->img_dim != SPV_DIM_BUFFER);
    }
    if (b->kind == 3) {
        /* Storage image or storage imageBuffer. */
        if (x->sc != SPV_SC_UNIFORM_CONSTANT) return 0;
        if (leaf->kind != 4 || leaf->img_sampled != 2) return 0;
        return b->texel_buffer ? (leaf->img_dim == SPV_DIM_BUFFER) : (leaf->img_dim != SPV_DIM_BUFFER);
    }
    return 0;
}

/* max_alloc_bytes: 0 = default policy cap (16 MiB); non-zero = explicit cap.
 * alloc_fn: NULL = standard calloc; non-NULL = custom allocator for OOM unit testing.
 * Returns:
 *   1  = split atomically applied (NVK_LP_DYNSET_OK)
 *   0  = normal inapplicable / policy skip (NVK_LP_DYNSET_SKIP_*, zero bytes mutated)
 *  -1  = corrupt SPIR-V or invalid/unmatched binding (NVK_LP_DYNSET_ERR_*, zero bytes mutated)
 *  -2  = real temporary-table allocation failure (NVK_LP_DYNSET_ERR_OOM, zero bytes mutated) */
static inline int nvk_lp_dynset_split_ex(struct fd_program *fp, uint32_t dyn_limit, size_t max_alloc_bytes,
                                  void *(*alloc_fn)(size_t, size_t),
                                  uint32_t *out_moved_decls, enum nvk_lp_dynset_reason *out_reason) {
    enum {
        SPV_MAGIC = 0x07230203u,
        SPV_OP_TYPE_IMAGE = 25u,
        SPV_OP_TYPE_SAMPLER = 26u,
        SPV_OP_TYPE_SAMPLED_IMAGE = 27u,
        SPV_OP_TYPE_ARRAY = 28u,
        SPV_OP_TYPE_RUNTIME_ARRAY = 29u,
        SPV_OP_TYPE_STRUCT = 30u,
        SPV_OP_TYPE_POINTER = 32u,
        SPV_OP_FUNCTION = 54u,
        SPV_OP_VARIABLE = 59u,
        SPV_OP_DECORATE = 71u,
        SPV_OP_DECORATION_GROUP = 73u,
        SPV_OP_GROUP_DECORATE = 74u,
        SPV_OP_GROUP_MEMBER_DECORATE = 75u,
        SPV_OP_DECORATE_ID = 332u,
        SPV_OP_DECORATE_STRING = 5632u,
        SPV_SC_UNIFORM = 2u,
        SPV_DEC_BLOCK = 2u,
        SPV_DEC_BUFFER_BLOCK = 3u,
        SPV_DEC_BINDING = 33u,
        SPV_DEC_DESCRIPTOR_SET = 34u,
        GFX_STAGES = 5,
        MAX_DYN_CAP = 32u,
        MAX_PATCHES = FD_MAX_BINDINGS * 2,
    };

    if (out_moved_decls) *out_moved_decls = 0;
    if (!fp || dyn_limit == 0) return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_DISABLED);
    if (dyn_limit > MAX_DYN_CAP) dyn_limit = MAX_DYN_CAP;
    if (fp->stage[5].present) return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_COMPUTE);
    if (fp->binding_count <= 0 || fp->binding_count > FD_MAX_BINDINGS)
        return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_EMPTY);

    uint32_t present_mask = 0;
    for (int st = 0; st < GFX_STAGES; st++)
        if (fp->stage[st].present) present_mask |= 1u << st;
    if (!present_mask) return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_EMPTY);

    /* Deduplicated UBO binding table and per-binding match tracking. */
    uint32_t ubo_binds[MAX_DYN_CAP];
    uint32_t ubo_n = 0;
    uint32_t non_ubo_binds[FD_MAX_BINDINGS];
    uint32_t non_ubo_n = 0;
    int has_ubo = 0, has_non_ubo = 0;

    for (int i = 0; i < fp->binding_count; i++) {
        const struct fd_binding *b = &fp->bindings[i];
        if (b->set != 0) return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_NONZERO_SET);
        if (b->pool != 0) return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_POOL);
        if (b->binding < 0 || b->binding > UINT16_MAX)
            return nvk_dynset_err(out_reason, NVK_LP_DYNSET_ERR_BAD_DECORATION);
        if (b->stage_idx == 5)
            return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_COMPUTE);
        if (!b->is_support && (b->stage_idx < 0 || b->stage_idx >= GFX_STAGES || !fp->stage[b->stage_idx].present))
            return nvk_dynset_err(out_reason, NVK_LP_DYNSET_ERR_UNMATCHED_BINDING);

        const uint32_t bn = (uint32_t)b->binding;
        if (b->kind == 0) {
            /* Single-descriptor Uniform Block only (arrayed UBOs stay untouched). */
            if (b->count > 1) return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_NOT_UBO_BLOCK);
            has_ubo = 1;
            /* Reject duplicate identical (stage_idx, binding) non-support entries. */
            if (!b->is_support) {
                for (int j = 0; j < i; j++) {
                    const struct fd_binding *prev = &fp->bindings[j];
                    if (prev->kind == 0 && !prev->is_support &&
                        prev->stage_idx == b->stage_idx && (uint32_t)prev->binding == bn)
                        return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_BINDING_CONFLICT);
                }
            }
            int dup = 0;
            for (uint32_t k = 0; k < ubo_n; k++) {
                if (ubo_binds[k] == bn) { dup = 1; break; }
            }
            if (!dup) {
                if (ubo_n >= dyn_limit) return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_OVER_LIMIT);
                ubo_binds[ubo_n++] = bn;
            }
        } else {
            has_non_ubo = 1;
            if (non_ubo_n < FD_MAX_BINDINGS) non_ubo_binds[non_ubo_n++] = bn;
        }
    }

    if (!has_ubo || !has_non_ubo) return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_SINGLE_CLASS);
    if (ubo_n == 0 || ubo_n > dyn_limit) return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_OVER_LIMIT);

    /* Ensure no UBO binding number collides with any non-UBO binding number. */
    for (uint32_t i = 0; i < ubo_n; i++) {
        for (uint32_t j = 0; j < non_ubo_n; j++) {
            if (ubo_binds[i] == non_ubo_binds[j])
                return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_BINDING_CONFLICT);
        }
    }

    struct nvk_lp_dynset_patch patches[MAX_PATCHES];
    uint32_t npatches = 0;
    uint8_t bind_matched[FD_MAX_BINDINGS];
    memset(bind_matched, 0, (size_t)fp->binding_count);
    const size_t alloc_cap = max_alloc_bytes ? max_alloc_bytes : (16u * 1024u * 1024u);

    /* Pass 1: read-only validation across ALL present graphics stages. */
    for (int st = 0; st < GFX_STAGES; st++) {
        if (!fp->stage[st].present) continue;
        const uint8_t *bytes = fp->stage[st].spirv;
        const size_t len = fp->stage[st].spirv_bytes;
        if (!bytes || len < 20u || (len & 3u) != 0)
            return nvk_dynset_err(out_reason, NVK_LP_DYNSET_ERR_BAD_SPIRV);
        const size_t nw = len / 4u;
        if (nvk_dynset_rd32(bytes, 0) != SPV_MAGIC)
            return nvk_dynset_err(out_reason, NVK_LP_DYNSET_ERR_BAD_SPIRV);
        const uint32_t bound = nvk_dynset_rd32(bytes, 3);
        if (bound == 0 || bound > (1u << 20))
            return nvk_dynset_err(out_reason, NVK_LP_DYNSET_ERR_BAD_SPIRV);
        const size_t tbl_bytes = (size_t)bound * sizeof(struct nvk_lp_dynset_id);
        if (tbl_bytes > alloc_cap)
            return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_ALLOC_CAP);
        struct nvk_lp_dynset_id *ids = (struct nvk_lp_dynset_id *)(alloc_fn ? alloc_fn(bound, sizeof *ids)
                                                                             : calloc(bound, sizeof *ids));
        if (!ids) return nvk_dynset_err(out_reason, NVK_LP_DYNSET_ERR_OOM);

        enum nvk_lp_dynset_reason fail_r = NVK_LP_DYNSET_OK;
        int in_funcs = 0;
        for (size_t i = 5; i < nw; ) {
            const uint32_t hdr = nvk_dynset_rd32(bytes, i);
            const uint32_t op = hdr & 0xffffu;
            const uint32_t wc = hdr >> 16;
            if (wc == 0 || wc > nw - i) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
            if (op == SPV_OP_FUNCTION) in_funcs = 1;
            if (!in_funcs) {
                if (op == SPV_OP_DECORATION_GROUP || op == SPV_OP_GROUP_DECORATE || op == SPV_OP_GROUP_MEMBER_DECORATE) {
                    fail_r = NVK_LP_DYNSET_SKIP_DECORATION_GROUP; break;
                } else if (op == SPV_OP_DECORATE_ID || op == SPV_OP_DECORATE_STRING) {
                    if (wc < 3) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    const uint32_t dec = nvk_dynset_rd32(bytes, i + 2);
                    if (dec == SPV_DEC_BINDING || dec == SPV_DEC_DESCRIPTOR_SET ||
                        dec == SPV_DEC_BLOCK || dec == SPV_DEC_BUFFER_BLOCK) {
                        fail_r = NVK_LP_DYNSET_SKIP_DECORATION_GROUP; break;
                    }
                } else if (op == SPV_OP_DECORATE) {
                    if (wc < 3) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    const uint32_t tid = nvk_dynset_rd32(bytes, i + 1);
                    const uint32_t dec = nvk_dynset_rd32(bytes, i + 2);
                    if (tid == 0 || tid >= bound) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    if (dec == SPV_DEC_BLOCK) {
                        if (wc != 3) { fail_r = NVK_LP_DYNSET_ERR_BAD_DECORATION; break; }
                        ids[tid].has_block = 1;
                    } else if (dec == SPV_DEC_BUFFER_BLOCK) {
                        if (wc != 3) { fail_r = NVK_LP_DYNSET_ERR_BAD_DECORATION; break; }
                        ids[tid].has_bufblock = 1;
                    } else if (dec == SPV_DEC_DESCRIPTOR_SET) {
                        if (wc != 4) { fail_r = NVK_LP_DYNSET_ERR_BAD_DECORATION; break; }
                        if (ids[tid].n_set < 2) ids[tid].n_set++;
                        ids[tid].set_val = nvk_dynset_rd32(bytes, i + 3);
                        ids[tid].set_word_idx = i + 3;
                    } else if (dec == SPV_DEC_BINDING) {
                        if (wc != 4) { fail_r = NVK_LP_DYNSET_ERR_BAD_DECORATION; break; }
                        if (ids[tid].n_bind < 2) ids[tid].n_bind++;
                        ids[tid].bind_val = nvk_dynset_rd32(bytes, i + 3);
                    }
                } else if (op == SPV_OP_TYPE_IMAGE) {
                    if (wc < 9) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    const uint32_t rid = nvk_dynset_rd32(bytes, i + 1);
                    const uint32_t dim = nvk_dynset_rd32(bytes, i + 3);
                    const uint32_t sampled = nvk_dynset_rd32(bytes, i + 7);
                    if (rid == 0 || rid >= bound) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    ids[rid].kind = 4;
                    ids[rid].img_dim = (uint8_t)(dim > 255u ? 255u : dim);
                    ids[rid].img_sampled = (uint8_t)(sampled > 255u ? 255u : sampled);
                } else if (op == SPV_OP_TYPE_SAMPLER) {
                    if (wc != 2) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    const uint32_t rid = nvk_dynset_rd32(bytes, i + 1);
                    if (rid == 0 || rid >= bound) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    ids[rid].kind = 5;
                } else if (op == SPV_OP_TYPE_SAMPLED_IMAGE) {
                    if (wc != 3) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    const uint32_t rid = nvk_dynset_rd32(bytes, i + 1);
                    const uint32_t itid = nvk_dynset_rd32(bytes, i + 2);
                    if (rid == 0 || rid >= bound) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    ids[rid].kind = 6;
                    ids[rid].type_id = itid;
                } else if (op == SPV_OP_TYPE_ARRAY || op == SPV_OP_TYPE_RUNTIME_ARRAY) {
                    if (wc < 3) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    const uint32_t rid = nvk_dynset_rd32(bytes, i + 1);
                    const uint32_t etid = nvk_dynset_rd32(bytes, i + 2);
                    if (rid == 0 || rid >= bound) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    ids[rid].kind = 7;
                    ids[rid].type_id = etid;
                } else if (op == SPV_OP_TYPE_STRUCT) {
                    if (wc < 2) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    const uint32_t rid = nvk_dynset_rd32(bytes, i + 1);
                    if (rid == 0 || rid >= bound) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    ids[rid].kind = 3;
                } else if (op == SPV_OP_TYPE_POINTER) {
                    if (wc != 4) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    const uint32_t rid = nvk_dynset_rd32(bytes, i + 1);
                    const uint32_t sc = nvk_dynset_rd32(bytes, i + 2);
                    const uint32_t pty = nvk_dynset_rd32(bytes, i + 3);
                    if (rid == 0 || rid >= bound) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    ids[rid].kind = 2;
                    ids[rid].sc = sc;
                    ids[rid].type_id = pty;
                } else if (op == SPV_OP_VARIABLE) {
                    if (wc < 4) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    const uint32_t ty = nvk_dynset_rd32(bytes, i + 1);
                    const uint32_t rid = nvk_dynset_rd32(bytes, i + 2);
                    const uint32_t sc = nvk_dynset_rd32(bytes, i + 3);
                    if (rid == 0 || rid >= bound) { fail_r = NVK_LP_DYNSET_ERR_BAD_SPIRV; break; }
                    ids[rid].kind = 1;
                    ids[rid].sc = sc;
                    ids[rid].type_id = ty;
                }
            }
            i += wc;
        }

        if (fail_r != NVK_LP_DYNSET_OK) {
            free(ids);
            return nvk_dynset_is_err_reason(fail_r) ? nvk_dynset_err(out_reason, fail_r)
                                                    : nvk_dynset_skip(out_reason, fail_r);
        }

        /* Per-stage matched-UBO binding uniqueness guard. */
        uint8_t stage_ubo_seen[MAX_DYN_CAP];
        memset(stage_ubo_seen, 0, sizeof stage_ubo_seen);

        for (uint32_t id = 1; id < bound; id++) {
            const struct nvk_lp_dynset_id *x = &ids[id];
            if (!x->n_set && !x->n_bind) continue;
            /* Any descriptor-decorated ID must be a single OpVariable with exactly 1 set=0 & 1 valid binding. */
            if (x->n_set != 1 || x->n_bind != 1 || x->kind != 1) {
                fail_r = NVK_LP_DYNSET_ERR_BAD_DECORATION; break;
            }
            if (x->set_val != 0) {
                fail_r = NVK_LP_DYNSET_SKIP_NONZERO_SET; break;
            }
            if (x->bind_val > UINT16_MAX) {
                fail_r = NVK_LP_DYNSET_ERR_BAD_DECORATION; break;
            }
            /* Determine whether this variable is a Uniform Block (excluding BufferBlock / SSBO). */
            int is_ubo_block = 0;
            if (x->sc == SPV_SC_UNIFORM && x->type_id > 0 && x->type_id < bound) {
                const struct nvk_lp_dynset_id *ptr = &ids[x->type_id];
                if (ptr->kind == 2 && ptr->sc == SPV_SC_UNIFORM && ptr->type_id > 0 && ptr->type_id < bound) {
                    const struct nvk_lp_dynset_id *stty = &ids[ptr->type_id];
                    if (stty->kind == 3 && stty->has_block && !stty->has_bufblock)
                        is_ubo_block = 1;
                }
            }
            /* Check if this binding belongs to our UBO set for this stage. */
            int ubo_idx = -1;
            for (uint32_t k = 0; k < ubo_n; k++) {
                if (ubo_binds[k] == x->bind_val) { ubo_idx = (int)k; break; }
            }
            if (ubo_idx >= 0) {
                if (!is_ubo_block) {
                    fail_r = NVK_LP_DYNSET_SKIP_NOT_UBO_BLOCK; break;
                }
                /* Must match at least one fp->bindings[] entry applicable to this stage. */
                int matched_any = 0;
                for (int bi = 0; bi < fp->binding_count; bi++) {
                    const struct fd_binding *b = &fp->bindings[bi];
                    if (b->kind != 0 || (uint32_t)b->binding != x->bind_val) continue;
                    if (b->is_support || b->stage_idx == st) {
                        if (bind_matched[bi] < 255) bind_matched[bi]++;
                        matched_any = 1;
                    }
                }
                if (!matched_any) {
                    fail_r = NVK_LP_DYNSET_ERR_UNMATCHED_BINDING; break;
                }
                if (stage_ubo_seen[ubo_idx]) {
                    /* Two SPIR-V variables in the same stage share the same UBO binding. */
                    fail_r = NVK_LP_DYNSET_ERR_BAD_DECORATION; break;
                }
                stage_ubo_seen[ubo_idx] = 1;
                if (npatches >= MAX_PATCHES) {
                    fail_r = NVK_LP_DYNSET_SKIP_ALLOC_CAP; break;
                }
                patches[npatches++] = (struct nvk_lp_dynset_patch){ (uint8_t)st, x->set_word_idx };
            } else {
                /* Non-UBO binding stays in set 0; reject stray unreflected Uniform Block and any unreflected / wrong-stage static binding. */
                if (is_ubo_block) {
                    fail_r = NVK_LP_DYNSET_ERR_UNMATCHED_BINDING; break;
                }
                int matched_static = 0;
                for (int bi = 0; bi < fp->binding_count; bi++) {
                    const struct fd_binding *b = &fp->bindings[bi];
                    if (b->kind == 0 || (uint32_t)b->binding != x->bind_val) continue;
                    if ((b->is_support || b->stage_idx == st) &&
                        nvk_dynset_static_var_matches_binding(ids, bound, x, b)) {
                        matched_static = 1;
                        break;
                    }
                }
                if (!matched_static) {
                    fail_r = NVK_LP_DYNSET_ERR_UNMATCHED_BINDING; break;
                }
            }
        }
        free(ids);
        if (fail_r != NVK_LP_DYNSET_OK)
            return nvk_dynset_is_err_reason(fail_r) ? nvk_dynset_err(out_reason, fail_r)
                                                    : nvk_dynset_skip(out_reason, fail_r);
    }

    /* Redundant UBO reflection entries (e.g., dead-code-eliminated cbufs lawfully emitted
     * by libpack_vk.c) are NOT corrupt: skip dynset split cleanly (rc=0) rather than
     * rejecting/blacklisting a valid precompiled library entry. */
    for (int i = 0; i < fp->binding_count; i++) {
        const struct fd_binding *b = &fp->bindings[i];
        if (b->kind != 0) continue;
        if (bind_matched[i] == 0)
            return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_UNUSED_UBO_REFL);
        if (!b->is_support && bind_matched[i] != 1)
            return nvk_dynset_err(out_reason, NVK_LP_DYNSET_ERR_BAD_DECORATION);
    }
    if (npatches == 0) return nvk_dynset_skip(out_reason, NVK_LP_DYNSET_SKIP_UNUSED_UBO_REFL);

    /* Pass 2: atomic in-place commit (all stages validated, zero failure paths below). */
    for (uint32_t k = 0; k < npatches; k++)
        nvk_dynset_wr32(fp->stage[patches[k].stage].spirv, patches[k].word_idx, 1u);
    for (int i = 0; i < fp->binding_count; i++)
        if (fp->bindings[i].kind == 0) fp->bindings[i].set = 1;

    if (out_moved_decls) *out_moved_decls = npatches;
    if (out_reason) *out_reason = NVK_LP_DYNSET_OK;
    return 1;
}

static inline int nvk_lp_dynset_split(struct fd_program *fp, uint32_t dyn_limit,
                                      uint32_t *out_moved_decls, enum nvk_lp_dynset_reason *out_reason) {
    return nvk_lp_dynset_split_ex(fp, dyn_limit, 0, NULL, out_moved_decls, out_reason);
}
