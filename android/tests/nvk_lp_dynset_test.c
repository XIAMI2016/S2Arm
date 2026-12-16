// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Standalone unit test for nvk_lp_dynset.h (Plain + ASan/UBSan + spirv-val --target-env vulkan1.1).
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "nvk_lp_dynset.h"

static int g_checks = 0, g_fails = 0;
static const char *g_spirv_val = NULL;
static int g_spirv_val_runs = 0;

#define CHECK(cond, fmt, ...) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
    } \
} while (0)

/* Minimal SPIR-V 1.3 (Vulkan 1.1) builder for descriptor-interface unit testing. */
struct spv_buf {
    uint32_t *w;
    size_t n, cap;
};

static void sb_init(struct spv_buf *b) {
    memset(b, 0, sizeof *b);
}
static void sb_free(struct spv_buf *b) {
    free(b->w);
    memset(b, 0, sizeof *b);
}
static void sb_push(struct spv_buf *b, uint32_t v) {
    if (b->n == b->cap) {
        size_t nc = b->cap ? b->cap * 2u : 256u;
        uint32_t *nw = (uint32_t *)realloc(b->w, nc * sizeof(uint32_t));
        if (!nw) abort();
        b->w = nw;
        b->cap = nc;
    }
    b->w[b->n++] = v;
}
static void sb_op(struct spv_buf *b, uint16_t op, uint16_t wc) {
    sb_push(b, ((uint32_t)wc << 16) | (uint32_t)op);
}

enum desc_shape {
    DS_UBO = 0,          /* Uniform + Block */
    DS_TEX = 1,          /* UniformConstant + SampledImage(2D) */
    DS_SSBO = 2,         /* StorageBuffer (12) + Block */
    DS_BUFBLOCK = 3,     /* Uniform (2) + BufferBlock (legacy SSBO) */
    DS_STORAGE_IMG = 4,  /* UniformConstant + Image(2D, Sampled=2, Rgba8) */
    DS_SAMPLER = 5,      /* UniformConstant + Sampler */
    DS_TBUF = 6,         /* UniformConstant + Image(Buffer, Sampled=1) */
    DS_IMAGE_BUF = 7,    /* UniformConstant + Image(Buffer, Sampled=2, Rgba8) */
};

struct desc_spec {
    enum desc_shape shape;
    uint32_t set;
    uint32_t binding;
    int reverse_dec_order; /* emit DescriptorSet before Binding */
    int omit_set;
    int omit_bind;
    int dup_set;
    int dup_bind;
    int use_dec_group;
    int add_nonwritable;
};

/* Execution model: 0=Vertex, 1=TessControl, 2=TessEval, 3=Geometry, 4=Fragment, 5=GLCompute */
static uint8_t *build_spv_stage(uint32_t exec_model, const struct desc_spec *descs, int ndesc,
                                size_t *out_bytes, uint32_t extra_bound_pad) {
    struct spv_buf dec, types, vars, out;
    sb_init(&dec); sb_init(&types); sb_init(&vars); sb_init(&out);

    uint32_t next_id = 1;
    uint32_t id_void = next_id++;
    uint32_t id_fn_ty = next_id++;
    uint32_t id_main = next_id++;
    uint32_t id_label = next_id++;
    uint32_t id_u32 = next_id++;
    uint32_t id_f32 = next_id++;
    uint32_t id_img = next_id++;
    uint32_t id_simg = next_id++;
    uint32_t id_ptr_simg = next_id++;
    uint32_t id_stimg = next_id++;
    uint32_t id_ptr_stimg = next_id++;
    uint32_t id_samp = next_id++;
    uint32_t id_ptr_samp = next_id++;
    uint32_t id_tbuf = next_id++;
    uint32_t id_ptr_tbuf = next_id++;
    uint32_t id_ibuf = next_id++;
    uint32_t id_ptr_ibuf = next_id++;
    uint32_t id_c1 = next_id++;

    int need_geom_cap = (exec_model == 3);
    int need_tess_cap = (exec_model == 1 || exec_model == 2);
    int need_sbuf_cap = 0, need_ibuf_cap = 0;
    for (int i = 0; i < ndesc; i++) {
        if (descs[i].shape == DS_TBUF) need_sbuf_cap = 1;
        if (descs[i].shape == DS_IMAGE_BUF) need_ibuf_cap = 1;
    }

    /* Base types */
    sb_op(&types, 19, 2); sb_push(&types, id_void);                              /* OpTypeVoid */
    sb_op(&types, 33, 3); sb_push(&types, id_fn_ty); sb_push(&types, id_void);   /* OpTypeFunction */
    sb_op(&types, 21, 4); sb_push(&types, id_u32); sb_push(&types, 32); sb_push(&types, 0); /* OpTypeInt 32 0 */
    sb_op(&types, 22, 3); sb_push(&types, id_f32); sb_push(&types, 32);          /* OpTypeFloat 32 */
    sb_op(&types, 25, 9); sb_push(&types, id_img); sb_push(&types, id_f32);      /* OpTypeImage 2D Sampled=1 */
        sb_push(&types, 1); sb_push(&types, 0); sb_push(&types, 0); sb_push(&types, 0);
        sb_push(&types, 1); sb_push(&types, 0);
    sb_op(&types, 27, 3); sb_push(&types, id_simg); sb_push(&types, id_img);     /* OpTypeSampledImage */
    sb_op(&types, 32, 4); sb_push(&types, id_ptr_simg); sb_push(&types, 0); sb_push(&types, id_simg); /* Ptr UniformConstant */
    sb_op(&types, 25, 9); sb_push(&types, id_stimg); sb_push(&types, id_f32);    /* OpTypeImage 2D Sampled=2 Rgba8 */
        sb_push(&types, 1); sb_push(&types, 0); sb_push(&types, 0); sb_push(&types, 0);
        sb_push(&types, 2); sb_push(&types, 4);
    sb_op(&types, 32, 4); sb_push(&types, id_ptr_stimg); sb_push(&types, 0); sb_push(&types, id_stimg);
    sb_op(&types, 26, 2); sb_push(&types, id_samp);                              /* OpTypeSampler */
    sb_op(&types, 32, 4); sb_push(&types, id_ptr_samp); sb_push(&types, 0); sb_push(&types, id_samp);
    if (need_sbuf_cap) {
        sb_op(&types, 25, 9); sb_push(&types, id_tbuf); sb_push(&types, id_f32); /* OpTypeImage Buffer Sampled=1 */
            sb_push(&types, 5); sb_push(&types, 0); sb_push(&types, 0); sb_push(&types, 0);
            sb_push(&types, 1); sb_push(&types, 0);
        sb_op(&types, 32, 4); sb_push(&types, id_ptr_tbuf); sb_push(&types, 0); sb_push(&types, id_tbuf);
    }
    if (need_ibuf_cap) {
        sb_op(&types, 25, 9); sb_push(&types, id_ibuf); sb_push(&types, id_f32); /* OpTypeImage Buffer Sampled=2 Rgba8 */
            sb_push(&types, 5); sb_push(&types, 0); sb_push(&types, 0); sb_push(&types, 0);
            sb_push(&types, 2); sb_push(&types, 4);
        sb_op(&types, 32, 4); sb_push(&types, id_ptr_ibuf); sb_push(&types, 0); sb_push(&types, id_ibuf);
    }
    sb_op(&types, 43, 4); sb_push(&types, id_u32); sb_push(&types, id_c1); sb_push(&types, 1); /* OpConstant 1 */

    for (int i = 0; i < ndesc; i++) {
        const struct desc_spec *d = &descs[i];
        uint32_t var_id = next_id++;
        if (d->shape == DS_TEX) {
            sb_op(&vars, 59, 4); sb_push(&vars, id_ptr_simg); sb_push(&vars, var_id); sb_push(&vars, 0);
        } else if (d->shape == DS_STORAGE_IMG) {
            sb_op(&vars, 59, 4); sb_push(&vars, id_ptr_stimg); sb_push(&vars, var_id); sb_push(&vars, 0);
        } else if (d->shape == DS_SAMPLER) {
            sb_op(&vars, 59, 4); sb_push(&vars, id_ptr_samp); sb_push(&vars, var_id); sb_push(&vars, 0);
        } else if (d->shape == DS_TBUF) {
            sb_op(&vars, 59, 4); sb_push(&vars, id_ptr_tbuf); sb_push(&vars, var_id); sb_push(&vars, 0);
        } else if (d->shape == DS_IMAGE_BUF) {
            sb_op(&vars, 59, 4); sb_push(&vars, id_ptr_ibuf); sb_push(&vars, var_id); sb_push(&vars, 0);
        } else {
            uint32_t st_id = next_id++;
            uint32_t ptr_id = next_id++;
            uint32_t sc = (d->shape == DS_SSBO) ? 12u : 2u; /* StorageBuffer=12, Uniform=2 */
            sb_op(&types, 30, 3); sb_push(&types, st_id); sb_push(&types, id_u32); /* OpTypeStruct { u32 } */
            sb_op(&types, 32, 4); sb_push(&types, ptr_id); sb_push(&types, sc); sb_push(&types, st_id);
            sb_op(&vars, 59, 4); sb_push(&vars, ptr_id); sb_push(&vars, var_id); sb_push(&vars, sc);
            /* Member offset 0 */
            sb_op(&dec, 72, 5); sb_push(&dec, st_id); sb_push(&dec, 0); sb_push(&dec, 35); sb_push(&dec, 0);
            /* Block (2) or BufferBlock (3) */
            sb_op(&dec, 71, 3); sb_push(&dec, st_id); sb_push(&dec, d->shape == DS_BUFBLOCK ? 3u : 2u);
        }
        if (d->add_nonwritable) {
            sb_op(&dec, 71, 3); sb_push(&dec, var_id); sb_push(&dec, 24u); /* NonWritable */
        }
        if (d->use_dec_group) {
            uint32_t grp = next_id++;
            sb_op(&dec, 71, 4); sb_push(&dec, grp); sb_push(&dec, 34u); sb_push(&dec, d->set);
            sb_op(&dec, 73, 2); sb_push(&dec, grp); /* OpDecorationGroup */
            sb_op(&dec, 74, 3); sb_push(&dec, grp); sb_push(&dec, var_id); /* OpGroupDecorate */
            if (!d->omit_bind) { sb_op(&dec, 71, 4); sb_push(&dec, var_id); sb_push(&dec, 33u); sb_push(&dec, d->binding); }
        } else if (d->reverse_dec_order) {
            if (!d->omit_set)  { sb_op(&dec, 71, 4); sb_push(&dec, var_id); sb_push(&dec, 34u); sb_push(&dec, d->set); }
            if (d->dup_set)    { sb_op(&dec, 71, 4); sb_push(&dec, var_id); sb_push(&dec, 34u); sb_push(&dec, d->set); }
            if (!d->omit_bind) { sb_op(&dec, 71, 4); sb_push(&dec, var_id); sb_push(&dec, 33u); sb_push(&dec, d->binding); }
            if (d->dup_bind)   { sb_op(&dec, 71, 4); sb_push(&dec, var_id); sb_push(&dec, 33u); sb_push(&dec, d->binding); }
        } else {
            if (!d->omit_bind) { sb_op(&dec, 71, 4); sb_push(&dec, var_id); sb_push(&dec, 33u); sb_push(&dec, d->binding); }
            if (d->dup_bind)   { sb_op(&dec, 71, 4); sb_push(&dec, var_id); sb_push(&dec, 33u); sb_push(&dec, d->binding); }
            if (!d->omit_set)  { sb_op(&dec, 71, 4); sb_push(&dec, var_id); sb_push(&dec, 34u); sb_push(&dec, d->set); }
            if (d->dup_set)    { sb_op(&dec, 71, 4); sb_push(&dec, var_id); sb_push(&dec, 34u); sb_push(&dec, d->set); }
        }
    }

    uint32_t bound = next_id + extra_bound_pad;
    /* Header: SPIR-V 1.3 (0x00010300) for Vulkan 1.1 */
    sb_push(&out, 0x07230203u);
    sb_push(&out, 0x00010300u);
    sb_push(&out, 0u);
    sb_push(&out, bound);
    sb_push(&out, 0u);

    /* Capabilities */
    sb_op(&out, 17, 2); sb_push(&out, 1u); /* Shader */
    if (need_geom_cap) { sb_op(&out, 17, 2); sb_push(&out, 2u); } /* Geometry */
    if (need_tess_cap) { sb_op(&out, 17, 2); sb_push(&out, 3u); } /* Tessellation */
    if (need_sbuf_cap) { sb_op(&out, 17, 2); sb_push(&out, 46u); } /* SampledBuffer */
    if (need_ibuf_cap) { sb_op(&out, 17, 2); sb_push(&out, 47u); } /* ImageBuffer */

    /* OpMemoryModel Logical GLSL450 */
    sb_op(&out, 14, 3); sb_push(&out, 0u); sb_push(&out, 1u);

    /* OpEntryPoint <exec_model> %main "main" */
    sb_op(&out, 15, 5); sb_push(&out, exec_model); sb_push(&out, id_main);
    sb_push(&out, 0x6e69616du); /* "main" */
    sb_push(&out, 0u);

    /* Required ExecutionMode per stage for spirv-val */
    if (exec_model == 4) { /* Fragment: OriginUpperLeft (7) */
        sb_op(&out, 16, 3); sb_push(&out, id_main); sb_push(&out, 7u);
    } else if (exec_model == 3) { /* Geometry: InputPoints(19), OutputPoints(27), OutputVertices(26), Invocations(0) */
        sb_op(&out, 16, 3); sb_push(&out, id_main); sb_push(&out, 19u); /* InputPoints */
        sb_op(&out, 16, 3); sb_push(&out, id_main); sb_push(&out, 27u); /* OutputPoints */
        sb_op(&out, 16, 4); sb_push(&out, id_main); sb_push(&out, 26u); sb_push(&out, 1u); /* OutputVertices 1 */
        sb_op(&out, 16, 4); sb_push(&out, id_main); sb_push(&out, 0u); sb_push(&out, 1u); /* Invocations 1 */
    } else if (exec_model == 1) { /* TessControl: OutputVertices(26) 3 */
        sb_op(&out, 16, 4); sb_push(&out, id_main); sb_push(&out, 26u); sb_push(&out, 3u);
    } else if (exec_model == 2) { /* TessEval: Triangles(22), SpacingEqual(1), VertexOrderCw(4) */
        sb_op(&out, 16, 3); sb_push(&out, id_main); sb_push(&out, 22u);
        sb_op(&out, 16, 3); sb_push(&out, id_main); sb_push(&out, 1u);
        sb_op(&out, 16, 3); sb_push(&out, id_main); sb_push(&out, 4u);
    } else if (exec_model == 5) { /* GLCompute: LocalSize 1 1 1 */
        sb_op(&out, 16, 6); sb_push(&out, id_main); sb_push(&out, 17u); sb_push(&out, 1u); sb_push(&out, 1u); sb_push(&out, 1u);
    }

    for (size_t i = 0; i < dec.n; i++) sb_push(&out, dec.w[i]);
    for (size_t i = 0; i < types.n; i++) sb_push(&out, types.w[i]);
    for (size_t i = 0; i < vars.n; i++) sb_push(&out, vars.w[i]);

    /* OpFunction %void %main None %fn_ty; OpLabel; OpReturn; OpFunctionEnd */
    sb_op(&out, 54, 5); sb_push(&out, id_void); sb_push(&out, id_main); sb_push(&out, 0u); sb_push(&out, id_fn_ty);
    sb_op(&out, 248, 2); sb_push(&out, id_label);
    sb_op(&out, 253, 1);
    sb_op(&out, 56, 1);

    sb_free(&dec); sb_free(&types); sb_free(&vars);
    *out_bytes = out.n * 4u;
    return (uint8_t *)out.w;
}

static void free_fp(struct fd_program *fp) {
    for (int st = 0; st < FD_MAX_STAGES; st++) {
        free(fp->stage[st].spirv);
        fp->stage[st].spirv = NULL;
    }
}

static void add_stage(struct fd_program *fp, int st, uint32_t exec_model,
                      const struct desc_spec *descs, int ndesc, uint32_t pad) {
    fp->stage[st].present = 1;
    fp->stage[st].spirv = build_spv_stage(exec_model, descs, ndesc, &fp->stage[st].spirv_bytes, pad);
}

static void add_bind(struct fd_program *fp, int stage_idx, int is_support, int set, int binding, int kind) {
    struct fd_binding *b = &fp->bindings[fp->binding_count++];
    memset(b, 0, sizeof *b);
    b->set = set;
    b->binding = binding;
    b->kind = kind;
    b->count = 1;
    b->stage_idx = (int8_t)(is_support ? -1 : stage_idx);
    b->is_support = (uint8_t)is_support;
    snprintf(b->stage, sizeof b->stage, "%s", is_support ? "program" : "stage");
}

/* Verify SPIR-V descriptor-set decorations exactly match fp->bindings[] across all present stages. */
static int verify_spv_layout_consistency(const struct fd_program *fp, int check_spirv_val, const char *tag) {
    for (int st = 0; st < 5; st++) {
        if (!fp->stage[st].present) continue;
        const uint8_t *bytes = fp->stage[st].spirv;
        const size_t len = fp->stage[st].spirv_bytes;
        const size_t nw = len / 4u;
        const uint32_t bound = nvk_dynset_rd32(bytes, 3);
        uint32_t *set_of = (uint32_t *)calloc(bound, sizeof(uint32_t));
        uint32_t *bind_of = (uint32_t *)calloc(bound, sizeof(uint32_t));
        uint8_t *has_set = (uint8_t *)calloc(bound, 1);
        uint8_t *has_bind = (uint8_t *)calloc(bound, 1);
        for (size_t i = 5; i < nw; ) {
            uint32_t hdr = nvk_dynset_rd32(bytes, i);
            uint32_t op = hdr & 0xffffu, wc = hdr >> 16;
            if (op == 54) break;
            if (op == 71 && wc == 4) {
                uint32_t id = nvk_dynset_rd32(bytes, i + 1);
                uint32_t dec = nvk_dynset_rd32(bytes, i + 2);
                uint32_t val = nvk_dynset_rd32(bytes, i + 3);
                if (dec == 34u) { set_of[id] = val; has_set[id] = 1; }
                if (dec == 33u) { bind_of[id] = val; has_bind[id] = 1; }
            }
            i += wc;
        }
        int ok = 1;
        for (uint32_t id = 1; id < bound; id++) {
            if (!has_set[id] || !has_bind[id]) continue;
            int found = 0;
            for (int bi = 0; bi < fp->binding_count; bi++) {
                const struct fd_binding *b = &fp->bindings[bi];
                if (!b->is_support && b->stage_idx != st) continue;
                if ((uint32_t)b->binding == bind_of[id]) {
                    if ((uint32_t)b->set != set_of[id]) ok = 0;
                    found = 1;
                }
            }
            if (!found) ok = 0;
        }
        free(set_of); free(bind_of); free(has_set); free(has_bind);
        if (!ok) return 0;

        if (check_spirv_val && g_spirv_val) {
            char path[256];
            snprintf(path, sizeof path, "/tmp/nvk_dynset_val_%d_%d.spv", (int)getpid(), st);
            FILE *f = fopen(path, "wb");
            CHECK(f && fwrite(bytes, 1, len, f) == len, "%s write spv", tag);
            if (f) fclose(f);
            char cmd[512];
            snprintf(cmd, sizeof cmd, "%s --target-env vulkan1.1 %s >/dev/null 2>&1", g_spirv_val, path);
            int rc = system(cmd);
            unlink(path);
            g_spirv_val_runs++;
            CHECK(rc == 0, "%s stage %d spirv-val failed rc=%d", tag, st, rc);
        }
    }
    return 1;
}

/* Snapshot helper to prove zero bytes mutated on any skip/reject/OOM. */
struct fp_snap {
    uint8_t *spv[FD_MAX_STAGES];
    size_t len[FD_MAX_STAGES];
    struct fd_binding binds[FD_MAX_BINDINGS];
    int nbinds;
};
static void snap_take(const struct fd_program *fp, struct fp_snap *s) {
    memset(s, 0, sizeof *s);
    s->nbinds = fp->binding_count;
    memcpy(s->binds, fp->bindings, sizeof s->binds);
    for (int st = 0; st < FD_MAX_STAGES; st++) {
        if (fp->stage[st].spirv && fp->stage[st].spirv_bytes) {
            s->len[st] = fp->stage[st].spirv_bytes;
            s->spv[st] = (uint8_t *)malloc(s->len[st]);
            memcpy(s->spv[st], fp->stage[st].spirv, s->len[st]);
        }
    }
}
static int snap_equal(const struct fd_program *fp, const struct fp_snap *s) {
    if (fp->binding_count != s->nbinds) return 0;
    if (memcmp(fp->bindings, s->binds, sizeof s->binds) != 0) return 0;
    for (int st = 0; st < FD_MAX_STAGES; st++) {
        if (fp->stage[st].spirv_bytes != s->len[st]) return 0;
        if (s->len[st] && memcmp(fp->stage[st].spirv, s->spv[st], s->len[st]) != 0) return 0;
    }
    return 1;
}
static void snap_free(struct fp_snap *s) {
    for (int st = 0; st < FD_MAX_STAGES; st++) free(s->spv[st]);
}

static int g_fail_alloc_at = -1, g_alloc_calls = 0;
static void *test_fail_calloc(size_t n, size_t sz) {
    if (g_alloc_calls++ == g_fail_alloc_at) return NULL;
    return calloc(n, sz);
}

static void expect_skip(struct fd_program *fp, uint32_t limit, size_t max_alloc,
                        enum nvk_lp_dynset_reason want, const char *tag) {
    struct fp_snap snap;
    snap_take(fp, &snap);
    enum nvk_lp_dynset_reason r = NVK_LP_DYNSET_OK;
    uint32_t moved = 99;
    int rc = nvk_lp_dynset_split_ex(fp, limit, max_alloc, NULL, &moved, &r);
    CHECK(rc == 0 && r == want && moved == 0, "%s: expected skip=%d got rc=%d r=%d moved=%u", tag, want, rc, r, moved);
    CHECK(snap_equal(fp, &snap), "%s: ZERO bytes mutated invariant violated!", tag);
    snap_free(&snap);
}

static void expect_err(struct fd_program *fp, uint32_t limit, size_t max_alloc,
                       void *(*alloc_fn)(size_t, size_t), int want_rc,
                       enum nvk_lp_dynset_reason want, const char *tag) {
    struct fp_snap snap;
    snap_take(fp, &snap);
    enum nvk_lp_dynset_reason r = NVK_LP_DYNSET_OK;
    uint32_t moved = 99;
    int rc = nvk_lp_dynset_split_ex(fp, limit, max_alloc, alloc_fn, &moved, &r);
    CHECK(rc == want_rc && r == want && moved == 0, "%s: expected err rc=%d r=%d got rc=%d r=%d moved=%u",
          tag, want_rc, want, rc, r, moved);
    CHECK(snap_equal(fp, &snap), "%s: ZERO bytes mutated invariant violated!", tag);
    snap_free(&snap);
}

int main(void) {
    const char *sv = getenv("SPIRV_VAL");
    if (sv && sv[0]) g_spirv_val = sv;
    else if (system("command -v spirv-val >/dev/null 2>&1") == 0) g_spirv_val = "spirv-val";

    /* 1. VS-only UBO + FS-only texture */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 10, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0);
        add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0);
        add_bind(&fp, 1, 0, 0, 10, 2);
        uint32_t moved = 0; enum nvk_lp_dynset_reason r = NVK_LP_DYNSET_SKIP_DISABLED;
        CHECK(nvk_lp_dynset_split(&fp, 16, &moved, &r) == 1 && r == NVK_LP_DYNSET_OK && moved == 1, "T1 VS-UBO+FS-tex");
        CHECK(fp.bindings[0].set == 1 && fp.bindings[1].set == 0, "T1 binding sets");
        CHECK(verify_spv_layout_consistency(&fp, 1, "T1"), "T1 consistency+spirv-val");
        free_fp(&fp);
    }

    /* 2. Shared program-level support across VS+FS (same binding counted ONCE, both patched!) */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 48, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_UBO, 0, 48, 1, 0, 0, 0, 0, 0, 0}, {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0);
        add_stage(&fp, 1, 4, fsd, 2, 0);
        add_bind(&fp, -1, 1, 0, 48, 0); /* program-level support */
        add_bind(&fp, 1, 0, 0, 4, 2);
        uint32_t moved = 0; enum nvk_lp_dynset_reason r = NVK_LP_DYNSET_SKIP_DISABLED;
        /* dyn_limit=1 proves cross-stage support is deduplicated to 1 descriptor while moving BOTH decls! */
        CHECK(nvk_lp_dynset_split(&fp, 1, &moved, &r) == 1 && r == NVK_LP_DYNSET_OK && moved == 2, "T2 shared support");
        CHECK(fp.bindings[0].set == 1 && fp.bindings[1].set == 0, "T2 sets");
        CHECK(verify_spv_layout_consistency(&fp, 1, "T2"), "T2 consistency+spirv-val");
        free_fp(&fp);
    }

    /* 3. Distinct VS/FS support bindings (48 / 52) + sparse out-of-order + reversed decs */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = {
            {DS_UBO, 0, 262, 1, 0, 0, 0, 0, 0, 0},
            {DS_UBO, 0, 48,  0, 0, 0, 0, 0, 0, 0},
        };
        struct desc_spec fsd[] = {
            {DS_TEX, 0, 100, 1, 0, 0, 0, 0, 0, 0},
            {DS_UBO, 0, 52,  1, 0, 0, 0, 0, 0, 0},
            {DS_UBO, 0, 6,   0, 0, 0, 0, 0, 0, 0},
        };
        add_stage(&fp, 0, 0, vsd, 2, 0);
        add_stage(&fp, 1, 4, fsd, 3, 0);
        add_bind(&fp, 1, 0, 0, 100, 2);
        add_bind(&fp, -1, 1, 0, 52, 0);
        add_bind(&fp, 0, 0, 0, 262, 0);
        add_bind(&fp, -1, 1, 0, 48, 0);
        add_bind(&fp, 1, 0, 0, 6, 0);
        uint32_t moved = 0; enum nvk_lp_dynset_reason r = NVK_LP_DYNSET_SKIP_DISABLED;
        CHECK(nvk_lp_dynset_split(&fp, 4, &moved, &r) == 1 && moved == 4, "T3 distinct support+sparse");
        CHECK(verify_spv_layout_consistency(&fp, 1, "T3"), "T3 consistency+spirv-val");
        free_fp(&fp);
    }

    /* 4. 5-stage graphics pipeline (VS + FS + GS + TCS + TES) */
    {
        struct fd_program fp = {0};
        struct desc_spec d0[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec d1[] = { {DS_UBO, 0, 4, 1, 0, 0, 0, 0, 0, 0}, {DS_TEX, 0, 10, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec d2[] = { {DS_UBO, 0, 3, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec d3[] = { {DS_UBO, 0, 1, 1, 0, 0, 0, 0, 0, 0} };
        struct desc_spec d4[] = { {DS_UBO, 0, 2, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, d0, 1, 0);
        add_stage(&fp, 1, 4, d1, 2, 0);
        add_stage(&fp, 2, 3, d2, 1, 0);
        add_stage(&fp, 3, 1, d3, 1, 0);
        add_stage(&fp, 4, 2, d4, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0);
        add_bind(&fp, 1, 0, 0, 4, 0);
        add_bind(&fp, 1, 0, 0, 10, 2);
        add_bind(&fp, 2, 0, 0, 3, 0);
        add_bind(&fp, 3, 0, 0, 1, 0);
        add_bind(&fp, 4, 0, 0, 2, 0);
        uint32_t moved = 0; enum nvk_lp_dynset_reason r = NVK_LP_DYNSET_SKIP_DISABLED;
        CHECK(nvk_lp_dynset_split(&fp, 8, &moved, &r) == 1 && moved == 5, "T4 5-stage GS/TCS/TES");
        CHECK(verify_spv_layout_consistency(&fp, 1, "T4"), "T4 consistency+spirv-val");
        free_fp(&fp);
    }

    /* 5. Exact 32 UBO limit (OK) vs 33 UBOs (OVER_LIMIT) & 9 UBOs with limit=8 */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[16], fsd[17];
        for (int i = 0; i < 16; i++) {
            vsd[i] = (struct desc_spec){DS_UBO, 0, (uint32_t)(i * 2), i & 1, 0, 0, 0, 0, 0, 0};
            add_bind(&fp, 0, 0, 0, i * 2, 0);
        }
        for (int i = 0; i < 16; i++) {
            fsd[i] = (struct desc_spec){DS_UBO, 0, (uint32_t)(i * 2 + 1), i & 1, 0, 0, 0, 0, 0, 0};
            add_bind(&fp, 1, 0, 0, i * 2 + 1, 0);
        }
        fsd[16] = (struct desc_spec){DS_TEX, 0, 100, 0, 0, 0, 0, 0, 0, 0};
        add_bind(&fp, 1, 0, 0, 100, 2);
        add_stage(&fp, 0, 0, vsd, 16, 0);
        add_stage(&fp, 1, 4, fsd, 17, 0);
        expect_skip(&fp, 31, 0, NVK_LP_DYNSET_SKIP_OVER_LIMIT, "T5a 32>31");
        uint32_t moved = 0; enum nvk_lp_dynset_reason r = NVK_LP_DYNSET_SKIP_DISABLED;
        CHECK(nvk_lp_dynset_split(&fp, 32, &moved, &r) == 1 && moved == 32, "T5b exact 32");
        CHECK(verify_spv_layout_consistency(&fp, 1, "T5b"), "T5b consistency+spirv-val");
        free_fp(&fp);
    }
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[17], fsd[17];
        for (int i = 0; i < 17; i++) { vsd[i] = (struct desc_spec){DS_UBO, 0, (uint32_t)i, 0, 0, 0, 0, 0, 0, 0}; add_bind(&fp, 0, 0, 0, i, 0); }
        for (int i = 0; i < 16; i++) { fsd[i] = (struct desc_spec){DS_UBO, 0, (uint32_t)(17 + i), 0, 0, 0, 0, 0, 0, 0}; add_bind(&fp, 1, 0, 0, 17 + i, 0); }
        fsd[16] = (struct desc_spec){DS_TEX, 0, 100, 0, 0, 0, 0, 0, 0, 0}; add_bind(&fp, 1, 0, 0, 100, 2);
        add_stage(&fp, 0, 0, vsd, 17, 0);
        add_stage(&fp, 1, 4, fsd, 17, 0);
        expect_skip(&fp, 32, 0, NVK_LP_DYNSET_SKIP_OVER_LIMIT, "T5c 33>32");
        free_fp(&fp);
    }

    /* 6. Mixed UBO + StorageBuffer (SC=12) + legacy BufferBlock (SC=2): only UBO moves */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = {
            {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0},
            {DS_SSBO, 0, 12, 0, 0, 0, 0, 0, 0, 1},
            {DS_BUFBLOCK, 0, 18, 1, 0, 0, 0, 0, 0, 1},
        };
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 3, 0);
        add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0);
        add_bind(&fp, 0, 0, 0, 12, 1);
        add_bind(&fp, 0, 0, 0, 18, 1);
        add_bind(&fp, 1, 0, 0, 4, 2);
        uint32_t moved = 0; enum nvk_lp_dynset_reason r = NVK_LP_DYNSET_SKIP_DISABLED;
        CHECK(nvk_lp_dynset_split(&fp, 16, &moved, &r) == 1 && moved == 1, "T6 UBO+SSBO+BufBlock");
        CHECK(fp.bindings[0].set == 1 && fp.bindings[1].set == 0 && fp.bindings[2].set == 0 && fp.bindings[3].set == 0, "T6 sets");
        CHECK(verify_spv_layout_consistency(&fp, 1, "T6"), "T6 consistency+spirv-val");
        free_fp(&fp);
    }

    /* 7. Negative/skip cases (all must assert ZERO bytes mutated!) */
    /* 7a. Disabled */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        expect_skip(&fp, 0, 0, NVK_LP_DYNSET_SKIP_DISABLED, "T7a disabled");
        free_fp(&fp);
    }
    /* 7b. Single class: pure UBO */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_UBO, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 0);
        expect_skip(&fp, 16, 0, NVK_LP_DYNSET_SKIP_SINGLE_CLASS, "T7b pure UBO");
        free_fp(&fp);
    }
    /* 7c. Single class: no UBO */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_SSBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 1); add_bind(&fp, 1, 0, 0, 4, 2);
        expect_skip(&fp, 16, 0, NVK_LP_DYNSET_SKIP_SINGLE_CLASS, "T7c no UBO");
        free_fp(&fp);
    }
    /* 7d. BufferBlock or StorageBuffer mistakenly tagged kind=0 */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_BUFBLOCK, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        expect_skip(&fp, 16, 0, NVK_LP_DYNSET_SKIP_NOT_UBO_BLOCK, "T7d1 BufferBlock as UBO");
        free_fp(&fp);
    }
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_SSBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        expect_skip(&fp, 16, 0, NVK_LP_DYNSET_SKIP_NOT_UBO_BLOCK, "T7d2 StorageBuffer as UBO");
        free_fp(&fp);
    }
    /* 7e. Non-zero set in binding / SPIR-V set 1 conflict */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 1, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        expect_skip(&fp, 16, 0, NVK_LP_DYNSET_SKIP_NONZERO_SET, "T7e1 SPIR-V set 1 conflict");
        fp.bindings[1].set = 1;
        expect_skip(&fp, 16, 0, NVK_LP_DYNSET_SKIP_NONZERO_SET, "T7e2 binding set 1");
        free_fp(&fp);
    }
    /* 7f. Pool & Compute stage untouched */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        fp.bindings[1].pool = 1;
        expect_skip(&fp, 16, 0, NVK_LP_DYNSET_SKIP_POOL, "T7f1 pool binding");
        fp.bindings[1].pool = 0;
        add_stage(&fp, 5, 5, vsd, 1, 0);
        expect_skip(&fp, 16, 0, NVK_LP_DYNSET_SKIP_COMPUTE, "T7f2 CS present");
        free_fp(&fp);
    }
    /* 7g. Missing/duplicate decorations (corrupt -> -1) & DecorationGroup (normal skip -> 0) */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 1, 0, 0, 0, 0, 0} }; /* omit_set */
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_BAD_DECORATION, "T7g1 missing DescriptorSet");
        free_fp(&fp);
    }
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 1, 0, 0, 0} }; /* dup_set */
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_BAD_DECORATION, "T7g2 dup DescriptorSet");
        free_fp(&fp);
    }
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 1, 0} }; /* DecorationGroup */
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        expect_skip(&fp, 16, 0, NVK_LP_DYNSET_SKIP_DECORATION_GROUP, "T7g3 DecorationGroup");
        free_fp(&fp);
    }
    /* 7h. Tail-stage bad word (VS valid, FS has corrupt word count) -> -1 & ZERO half-mutation! */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        /* Corrupt last instruction word count in FS to 0 */
        size_t last_w = fp.stage[1].spirv_bytes / 4u - 1u;
        nvk_dynset_wr32(fp.stage[1].spirv, last_w, 0x00000038u);
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_BAD_SPIRV, "T7h tail-stage bad word");
        free_fp(&fp);
    }
    /* 7i. Policy alloc cap (skip=0) vs real stage-1 calloc OOM (err=-2) -> ZERO half-mutation! */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0);
        add_stage(&fp, 1, 4, fsd, 1, 200); /* FS has larger id bound */
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        size_t cap = 64u * sizeof(struct nvk_lp_dynset_id);
        expect_skip(&fp, 16, cap, NVK_LP_DYNSET_SKIP_ALLOC_CAP, "T7i1 policy alloc cap zero half-mutation");
        g_fail_alloc_at = 1; g_alloc_calls = 0; /* stage 0 succeeds, stage 1 calloc returns NULL */
        expect_err(&fp, 16, 0, test_fail_calloc, -2, NVK_LP_DYNSET_ERR_OOM, "T7i2 real stage-1 calloc OOM");
        free_fp(&fp);
    }
    /* 7j. Stray unreflected UBO in SPIR-V -> -1 */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = {
            {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0},
            {DS_UBO, 0, 9, 0, 0, 0, 0, 0, 0, 0}, /* not in fp.bindings! */
        };
        struct desc_spec fsd[] = { {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 2, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_UNMATCHED_BINDING, "T7j stray unreflected UBO");
        free_fp(&fp);
    }
    /* 7k. Static non-UBO SPIR-V validation: out-of-range binding (65536), unreflected binding, wrong stage -> -1 & byte-for-byte unchanged! */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 65536u, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 10, 2);
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_BAD_DECORATION, "T7k1 static FS tex binding=65536 out-of-range");
        free_fp(&fp);
    }
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 11, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 10, 2);
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_UNMATCHED_BINDING, "T7k2 static FS tex unreflected binding=11");
        free_fp(&fp);
    }
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 10, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 0, 0, 0, 10, 2); /* wrong stage: VS instead of FS */
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_UNMATCHED_BINDING, "T7k3 static FS tex wrong reflection stage");
        free_fp(&fp);
    }
    /* 7k4..7k8. Same-stage same-binding resource-type mismatch -> -1 & ZERO bytes mutated! */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_SSBO, 0, 10, 0, 0, 0, 0, 0, 0, 0} }; /* SSBO declared in SPIR-V */
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 10, 2); /* reflection claims texture (kind=2)! */
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_UNMATCHED_BINDING, "T7k4 static FS SSBO vs kind=2 texture mismatch");
        free_fp(&fp);
    }
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_BUFBLOCK, 0, 10, 0, 0, 0, 0, 0, 0, 0} }; /* legacy BufferBlock SSBO */
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 10, 2); /* reflection claims texture */
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_UNMATCHED_BINDING, "T7k5 static FS BufferBlock vs kind=2 texture mismatch");
        free_fp(&fp);
    }
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 10, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 10, 1); /* reflection claims SSBO */
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_UNMATCHED_BINDING, "T7k6 static FS tex vs kind=1 SSBO mismatch");
        free_fp(&fp);
    }
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_STORAGE_IMG, 0, 10, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 10, 2); /* reflection claims sampled tex */
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_UNMATCHED_BINDING, "T7k7 static FS storage image vs kind=2 tex mismatch");
        free_fp(&fp);
    }
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 10, 0, 0, 0, 0, 0, 0, 0} }; /* 2D texture */
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0); add_bind(&fp, 1, 0, 0, 10, 2);
        fp.bindings[1].texel_buffer = 1; /* reflection claims read-only texel buffer */
        expect_err(&fp, 16, 0, NULL, -1, NVK_LP_DYNSET_ERR_UNMATCHED_BINDING, "T7k8 static FS 2D tex vs texel_buffer=1 mismatch");
        free_fp(&fp);
    }
    /* 7k9. Positive control: all valid static resource classes (SSBO, BufferBlock, StorageImg, Sampler, TexelBuffer, ImageBuffer) split cleanly! */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = {
            {DS_SSBO, 0, 10, 0, 0, 0, 0, 0, 0, 0},
            {DS_BUFBLOCK, 0, 11, 0, 0, 0, 0, 0, 0, 0},
            {DS_STORAGE_IMG, 0, 12, 0, 0, 0, 0, 0, 0, 0},
            {DS_SAMPLER, 0, 13, 0, 0, 0, 0, 0, 0, 0},
            {DS_TBUF, 0, 14, 0, 0, 0, 0, 0, 0, 0},
            {DS_IMAGE_BUF, 0, 15, 0, 0, 0, 0, 0, 0, 0},
        };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 6, 0);
        add_bind(&fp, 0, 0, 0, 0, 0);
        add_bind(&fp, 1, 0, 0, 10, 1);
        add_bind(&fp, 1, 0, 0, 11, 1);
        add_bind(&fp, 1, 0, 0, 12, 3);
        add_bind(&fp, 1, 0, 0, 13, 2);
        add_bind(&fp, 1, 0, 0, 14, 2); fp.bindings[5].texel_buffer = 1;
        add_bind(&fp, 1, 0, 0, 15, 3); fp.bindings[6].texel_buffer = 1;
        uint32_t moved = 0; enum nvk_lp_dynset_reason r = NVK_LP_DYNSET_SKIP_DISABLED;
        CHECK(nvk_lp_dynset_split(&fp, 16, &moved, &r) == 1 && r == NVK_LP_DYNSET_OK && moved == 1, "T7k9 all valid static classes split");
        CHECK(verify_spv_layout_consistency(&fp, 1, "T7k9"), "T7k9 consistency+spirv-val");
        free_fp(&fp);
    }
    /* 7l. Lawful redundant reflection (DCE-eliminated cbuf / support in fp.bindings, absent from SPIR-V) -> clean skip (rc=0), NOT corrupt (-1)! */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 10, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0);
        add_bind(&fp, 1, 0, 0, 6, 0); /* DCE-eliminated FS cbuf lawfully kept in reflection */
        add_bind(&fp, 1, 0, 0, 10, 2);
        expect_skip(&fp, 16, 0, NVK_LP_DYNSET_SKIP_UNUSED_UBO_REFL, "T7l1 DCE-eliminated FS cbuf reflection skips cleanly");
        free_fp(&fp);
    }
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 0, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_TEX, 0, 10, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 1, 0);
        add_bind(&fp, 0, 0, 0, 0, 0);
        add_bind(&fp, -1, 1, 0, 48, 0); /* DCE-eliminated support reflection */
        add_bind(&fp, 1, 0, 0, 10, 2);
        expect_skip(&fp, 16, 0, NVK_LP_DYNSET_SKIP_UNUSED_UBO_REFL, "T7l2 DCE-eliminated support reflection skips cleanly");
        free_fp(&fp);
    }

    /* 8. Exact negative-control proofs: mutating only one side or omitting FS support MUST be caught! */
    {
        struct fd_program fp = {0};
        struct desc_spec vsd[] = { {DS_UBO, 0, 48, 0, 0, 0, 0, 0, 0, 0} };
        struct desc_spec fsd[] = { {DS_UBO, 0, 48, 0, 0, 0, 0, 0, 0, 0}, {DS_TEX, 0, 4, 0, 0, 0, 0, 0, 0, 0} };
        add_stage(&fp, 0, 0, vsd, 1, 0); add_stage(&fp, 1, 4, fsd, 2, 0);
        add_bind(&fp, -1, 1, 0, 48, 0); add_bind(&fp, 1, 0, 0, 4, 2);
        CHECK(nvk_lp_dynset_split(&fp, 16, NULL, NULL) == 1, "T8 base split");
        CHECK(verify_spv_layout_consistency(&fp, 0, "T8 base"), "T8 base consistent");
        /* Neg A: revert only fp.bindings[0].set = 0 (only SPIR-V mutated) */
        fp.bindings[0].set = 0;
        CHECK(!verify_spv_layout_consistency(&fp, 0, "T8 negA"), "T8 negA: SPIR-V-only mutation caught");
        fp.bindings[0].set = 1;
        /* Neg B: revert only FS SPIR-V support set back to 0 (missed FS support declaration) */
        size_t nw = fp.stage[1].spirv_bytes / 4u;
        int reverted = 0;
        for (size_t i = 5; i < nw; ) {
            uint32_t hdr = nvk_dynset_rd32(fp.stage[1].spirv, i);
            uint32_t op = hdr & 0xffffu, wc = hdr >> 16;
            if (op == 54) break;
            if (op == 71 && wc == 4 && nvk_dynset_rd32(fp.stage[1].spirv, i + 2) == 34u &&
                nvk_dynset_rd32(fp.stage[1].spirv, i + 3) == 1u) {
                nvk_dynset_wr32(fp.stage[1].spirv, i + 3, 0u);
                reverted = 1;
                break;
            }
            i += wc;
        }
        CHECK(reverted == 1 && !verify_spv_layout_consistency(&fp, 0, "T8 negB"), "T8 negB: missed FS support caught");
        free_fp(&fp);
    }

    printf("nvk_lp_dynset_test: %d checks, %d failures (spirv-val runs=%d, tool=%s)\n",
           g_checks, g_fails, g_spirv_val_runs, g_spirv_val ? g_spirv_val : "none");
    return g_fails ? 1 : 0;
}
