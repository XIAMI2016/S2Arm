// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Host unit test for android/native/direct/spirv_fs_depth_precise.h.
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spirv_fs_depth_precise.h"

#define OP(op, wc) (((uint32_t)(wc) << 16) | (uint32_t)(op))
#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
        exit(1); \
    } \
} while (0)

typedef struct {
    uint32_t *w;
    size_t n;
    size_t cap;
} spv_buf;

static void sb_init(spv_buf *b, uint32_t bound) {
    b->cap = 256;
    b->w = (uint32_t *)malloc(b->cap * sizeof(uint32_t));
    CHECK(b->w != NULL);
    b->n = 0;
    b->w[b->n++] = SpvMagicNumber;
    b->w[b->n++] = 0x00010300u;
    b->w[b->n++] = 0u;
    b->w[b->n++] = bound;
    b->w[b->n++] = 0u;
}

static void sb_push(spv_buf *b, uint32_t v) {
    if (b->n == b->cap) {
        b->cap *= 2;
        uint32_t *nw = (uint32_t *)realloc(b->w, b->cap * sizeof(uint32_t));
        CHECK(nw != NULL);
        b->w = nw;
    }
    b->w[b->n++] = v;
}

static void sb_str(spv_buf *b, const char *s) {
    size_t len = strlen(s) + 1;
    size_t words = (len + 3) / 4;
    for (size_t i = 0; i < words; i++) {
        uint32_t w = 0;
        for (size_t k = 0; k < 4; k++) {
            size_t idx = i * 4 + k;
            if (idx < len) w |= ((uint32_t)(uint8_t)s[idx]) << (8u * k);
        }
        sb_push(b, w);
    }
}

static int has_nc_decorate(const uint32_t *w, size_t nw, uint32_t target_id) {
    int count = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t wc = w[i] >> 16;
        uint32_t op = w[i] & 0xffffu;
        CHECK(wc > 0 && i + wc <= nw);
        if (op == SpvOpDecorate && wc == 3u && w[i + 1] == target_id &&
            w[i + 2] == SpvDecorationNoContraction) {
            count++;
        }
        i += wc;
    }
    return count;
}

static void assert_decorations_before_types(const uint32_t *w, size_t nw) {
    int seen_section9 = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t wc = w[i] >> 16;
        uint32_t op = w[i] & 0xffffu;
        CHECK(wc > 0 && i + wc <= nw);
        if (s2a_fsdp_is_annot_op(op)) {
            CHECK(!seen_section9);
        } else if (!s2a_fsdp_is_pre_section9_op(op)) {
            seen_section9 = 1;
        }
        i += wc;
    }
}

// Build a synthetic DepthReplacing FS (or non-DepthReplacing / VS) with all 10 target FP ops,
// integer arithmetic, and non-Fma GLSL.std.450 FMax.
enum {
    ID_GLSL = 1, ID_MAIN = 2, ID_VOID = 3, ID_FN = 4, ID_F32 = 5, ID_V2F = 6, ID_I32 = 7,
    ID_V2I = 8, ID_PF_OUT = 9, ID_FRAGDEPTH = 10, ID_C0 = 11, ID_C1 = 12, ID_CV2 = 13,
    ID_CI0 = 14, ID_CI1 = 15, ID_ENTRY = 16,
    ID_FNEG = 20, ID_FADD = 21, ID_FSUB = 22, ID_FMUL = 23, ID_FDIV = 24,
    ID_FREM = 25, ID_FMOD = 26, ID_VTS  = 27, ID_DOT  = 28, ID_FMA  = 29,
    ID_FMAX = 30, ID_IADD = 31, ID_IMUL = 32, ID_SDIV = 33, ID_VADD = 34,
    ID_DECGRP = 35,
    ID_BOUND = 40
};

static void build_synthetic(spv_buf *b, uint32_t exec_model, int depth_replacing,
                            int pre_decorate_all, int use_dec_group) {
    sb_init(b, ID_BOUND);
    sb_push(b, OP(SpvOpCapability, 2)); sb_push(b, SpvCapabilityShader);
    // OpExtInstImport %ID_GLSL "GLSL.std.450" (4 words for string -> total 6 words)
    sb_push(b, OP(SpvOpExtInstImport, 6)); sb_push(b, ID_GLSL); sb_str(b, "GLSL.std.450");
    sb_push(b, OP(SpvOpMemoryModel, 3)); sb_push(b, SpvAddressingModelLogical); sb_push(b, SpvMemoryModelGLSL450);
    sb_push(b, OP(SpvOpEntryPoint, 6)); sb_push(b, exec_model); sb_push(b, ID_MAIN);
    sb_str(b, "main"); sb_push(b, ID_FRAGDEPTH);
    if (exec_model == SpvExecutionModelFragment) {
        sb_push(b, OP(SpvOpExecutionMode, 3)); sb_push(b, ID_MAIN); sb_push(b, SpvExecutionModeOriginUpperLeft);
    }
    if (depth_replacing) {
        sb_push(b, OP(SpvOpExecutionMode, 3)); sb_push(b, ID_MAIN); sb_push(b, SpvExecutionModeDepthReplacing);
    }
    sb_push(b, OP(SpvOpDecorate, 4)); sb_push(b, ID_FRAGDEPTH); sb_push(b, SpvDecorationBuiltIn); sb_push(b, SpvBuiltInFragDepth);
    static const uint32_t targets[] = {
        ID_FNEG, ID_FADD, ID_FSUB, ID_FMUL, ID_FDIV, ID_FREM, ID_FMOD, ID_VTS, ID_DOT, ID_FMA, ID_VADD
    };
    if (pre_decorate_all && !use_dec_group) {
        for (size_t i = 0; i < sizeof targets / sizeof targets[0]; i++) {
            sb_push(b, OP(SpvOpDecorate, 3)); sb_push(b, targets[i]); sb_push(b, SpvDecorationNoContraction);
        }
    } else if (pre_decorate_all && use_dec_group) {
        sb_push(b, OP(SpvOpDecorate, 3)); sb_push(b, ID_DECGRP); sb_push(b, SpvDecorationNoContraction);
        sb_push(b, OP(SpvOpDecorationGroup, 2)); sb_push(b, ID_DECGRP);
        sb_push(b, OP(SpvOpGroupDecorate, 2 + (uint32_t)(sizeof targets / sizeof targets[0])));
        sb_push(b, ID_DECGRP);
        for (size_t i = 0; i < sizeof targets / sizeof targets[0]; i++) sb_push(b, targets[i]);
    }

    sb_push(b, OP(SpvOpTypeVoid, 2)); sb_push(b, ID_VOID);
    sb_push(b, OP(SpvOpTypeFunction, 3)); sb_push(b, ID_FN); sb_push(b, ID_VOID);
    sb_push(b, OP(SpvOpTypeFloat, 3)); sb_push(b, ID_F32); sb_push(b, 32u);
    sb_push(b, OP(SpvOpTypeVector, 4)); sb_push(b, ID_V2F); sb_push(b, ID_F32); sb_push(b, 2u);
    sb_push(b, OP(SpvOpTypeInt, 4)); sb_push(b, ID_I32); sb_push(b, 32u); sb_push(b, 1u);
    sb_push(b, OP(SpvOpTypeVector, 4)); sb_push(b, ID_V2I); sb_push(b, ID_I32); sb_push(b, 2u);
    sb_push(b, OP(SpvOpTypePointer, 4)); sb_push(b, ID_PF_OUT); sb_push(b, SpvStorageClassOutput); sb_push(b, ID_F32);
    sb_push(b, OP(SpvOpVariable, 4)); sb_push(b, ID_PF_OUT); sb_push(b, ID_FRAGDEPTH); sb_push(b, SpvStorageClassOutput);
    sb_push(b, OP(SpvOpConstant, 4)); sb_push(b, ID_F32); sb_push(b, ID_C0); sb_push(b, 0x3f000000u);
    sb_push(b, OP(SpvOpConstant, 4)); sb_push(b, ID_F32); sb_push(b, ID_C1); sb_push(b, 0x3b808081u);
    sb_push(b, OP(SpvOpConstantComposite, 5)); sb_push(b, ID_V2F); sb_push(b, ID_CV2); sb_push(b, ID_C0); sb_push(b, ID_C1);
    sb_push(b, OP(SpvOpConstant, 4)); sb_push(b, ID_I32); sb_push(b, ID_CI0); sb_push(b, 50u);
    sb_push(b, OP(SpvOpConstant, 4)); sb_push(b, ID_I32); sb_push(b, ID_CI1); sb_push(b, 3u);

    sb_push(b, OP(SpvOpFunction, 5)); sb_push(b, ID_VOID); sb_push(b, ID_MAIN); sb_push(b, 0u); sb_push(b, ID_FN);
    sb_push(b, OP(SpvOpLabel, 2)); sb_push(b, ID_ENTRY);
    sb_push(b, OP(SpvOpFNegate, 4)); sb_push(b, ID_F32); sb_push(b, ID_FNEG); sb_push(b, ID_C0);
    sb_push(b, OP(SpvOpFAdd, 5)); sb_push(b, ID_F32); sb_push(b, ID_FADD); sb_push(b, ID_C0); sb_push(b, ID_C1);
    sb_push(b, OP(SpvOpFSub, 5)); sb_push(b, ID_F32); sb_push(b, ID_FSUB); sb_push(b, ID_C0); sb_push(b, ID_C1);
    sb_push(b, OP(SpvOpFMul, 5)); sb_push(b, ID_F32); sb_push(b, ID_FMUL); sb_push(b, ID_C0); sb_push(b, ID_C1);
    sb_push(b, OP(SpvOpFDiv, 5)); sb_push(b, ID_F32); sb_push(b, ID_FDIV); sb_push(b, ID_C0); sb_push(b, ID_C1);
    sb_push(b, OP(SpvOpFRem, 5)); sb_push(b, ID_F32); sb_push(b, ID_FREM); sb_push(b, ID_C0); sb_push(b, ID_C1);
    sb_push(b, OP(SpvOpFMod, 5)); sb_push(b, ID_F32); sb_push(b, ID_FMOD); sb_push(b, ID_C0); sb_push(b, ID_C1);
    sb_push(b, OP(SpvOpVectorTimesScalar, 5)); sb_push(b, ID_V2F); sb_push(b, ID_VTS); sb_push(b, ID_CV2); sb_push(b, ID_C0);
    sb_push(b, OP(SpvOpFAdd, 5)); sb_push(b, ID_V2F); sb_push(b, ID_VADD); sb_push(b, ID_VTS); sb_push(b, ID_CV2);
    sb_push(b, OP(SpvOpDot, 5)); sb_push(b, ID_F32); sb_push(b, ID_DOT); sb_push(b, ID_VADD); sb_push(b, ID_CV2);
    sb_push(b, OP(SpvOpExtInst, 8)); sb_push(b, ID_F32); sb_push(b, ID_FMA); sb_push(b, ID_GLSL);
    sb_push(b, GLSLstd450Fma); sb_push(b, ID_FMUL); sb_push(b, ID_FNEG); sb_push(b, ID_FMUL);
    // Non-Fma GLSL.std.450 extinst (FMax = 40) must NOT be decorated
    sb_push(b, OP(SpvOpExtInst, 7)); sb_push(b, ID_F32); sb_push(b, ID_FMAX); sb_push(b, ID_GLSL);
    sb_push(b, GLSLstd450FMax); sb_push(b, ID_FMA); sb_push(b, ID_DOT);
    // Integer arithmetic must NOT be decorated
    sb_push(b, OP(SpvOpIAdd, 5)); sb_push(b, ID_I32); sb_push(b, ID_IADD); sb_push(b, ID_CI0); sb_push(b, ID_CI1);
    sb_push(b, OP(SpvOpIMul, 5)); sb_push(b, ID_I32); sb_push(b, ID_IMUL); sb_push(b, ID_IADD); sb_push(b, ID_CI1);
    sb_push(b, OP(SpvOpSDiv, 5)); sb_push(b, ID_I32); sb_push(b, ID_SDIV); sb_push(b, ID_IMUL); sb_push(b, ID_CI1);
    sb_push(b, OP(SpvOpStore, 3)); sb_push(b, ID_FRAGDEPTH); sb_push(b, ID_FMAX);
    sb_push(b, OP(SpvOpReturn, 1));
    sb_push(b, OP(SpvOpFunctionEnd, 1));
}

static void run_unit_tests(void) {
    char err[160];
    uint32_t *out = NULL;
    size_t out_bytes = 0;

    // 1. DepthReplacing FS missing NoContraction -> adds all 11 FP targets, skips int/FMax, idempotent
    spv_buf m;
    build_synthetic(&m, SpvExecutionModelFragment, 1, 0, 0);
    int r = s2a_spirv_fs_depth_precise(m.w, m.n * 4, &out, &out_bytes, err, sizeof err);
    CHECK(r == 11 && out != NULL && out_bytes == (m.n + 11 * 3) * 4);
    CHECK(out[3] == m.w[3]); // ID bound unchanged
    assert_decorations_before_types(out, out_bytes / 4);
    static const uint32_t expected_nc[] = {
        ID_FNEG, ID_FADD, ID_FSUB, ID_FMUL, ID_FDIV, ID_FREM, ID_FMOD, ID_VTS, ID_DOT, ID_FMA, ID_VADD
    };
    for (size_t i = 0; i < sizeof expected_nc / sizeof expected_nc[0]; i++)
        CHECK(has_nc_decorate(out, out_bytes / 4, expected_nc[i]) == 1);
    CHECK(has_nc_decorate(out, out_bytes / 4, ID_FMAX) == 0);
    CHECK(has_nc_decorate(out, out_bytes / 4, ID_IADD) == 0);
    CHECK(has_nc_decorate(out, out_bytes / 4, ID_IMUL) == 0);
    CHECK(has_nc_decorate(out, out_bytes / 4, ID_SDIV) == 0);

    // Idempotent second pass -> zero copy
    uint32_t *out2 = NULL; size_t out2_bytes = 0;
    r = s2a_spirv_fs_depth_precise(out, out_bytes, &out2, &out2_bytes, err, sizeof err);
    CHECK(r == 0 && out2 == NULL && out2_bytes == 0);
    free(out); free(m.w);

    // 2. Pre-decorated (direct + OpGroupDecorate) -> zero copy
    for (int grp = 0; grp <= 1; grp++) {
        build_synthetic(&m, SpvExecutionModelFragment, 1, 1, grp);
        r = s2a_spirv_fs_depth_precise(m.w, m.n * 4, &out, &out_bytes, err, sizeof err);
        CHECK(r == 0 && out == NULL && out_bytes == 0);
        free(m.w);
    }

    // 3. Non-DepthReplacing FS and VS -> zero copy
    build_synthetic(&m, SpvExecutionModelFragment, 0, 0, 0);
    r = s2a_spirv_fs_depth_precise(m.w, m.n * 4, &out, &out_bytes, err, sizeof err);
    CHECK(r == 0 && out == NULL && out_bytes == 0);
    free(m.w);

    build_synthetic(&m, SpvExecutionModelVertex, 0, 0, 0);
    r = s2a_spirv_fs_depth_precise(m.w, m.n * 4, &out, &out_bytes, err, sizeof err);
    CHECK(r == 0 && out == NULL && out_bytes == 0);
    free(m.w);

    // 4. Malformed SPIR-V -> negative return + named error, never silent
    uint32_t bad_magic[5] = {0xdeadbeefu, 0x10300u, 0u, 8u, 0u};
    r = s2a_spirv_fs_depth_precise(bad_magic, sizeof bad_magic, &out, &out_bytes, err, sizeof err);
    CHECK(r < 0 && out == NULL && err[0] != '\0');

    uint32_t bad_bound[5] = {SpvMagicNumber, 0x10300u, 0u, 0u, 0u};
    r = s2a_spirv_fs_depth_precise(bad_bound, sizeof bad_bound, &out, &out_bytes, err, sizeof err);
    CHECK(r < 0 && out == NULL && err[0] != '\0');

    r = s2a_spirv_fs_depth_precise(bad_magic, 16, &out, &out_bytes, err, sizeof err);
    CHECK(r < 0 && out == NULL && err[0] != '\0');

    r = s2a_spirv_fs_depth_precise(bad_bound, 22, &out, &out_bytes, err, sizeof err);
    CHECK(r < 0 && out == NULL && err[0] != '\0');

    // Truncated instruction word count
    build_synthetic(&m, SpvExecutionModelFragment, 1, 0, 0);
    r = s2a_spirv_fs_depth_precise(m.w, (m.n - 2) * 4, &out, &out_bytes, err, sizeof err);
    CHECK(r < 0 && out == NULL && err[0] != '\0');
    // Zero word count
    m.w[5] = SpvOpCapability;
    r = s2a_spirv_fs_depth_precise(m.w, m.n * 4, &out, &out_bytes, err, sizeof err);
    CHECK(r < 0 && out == NULL && err[0] != '\0');
    free(m.w);

    // Out-of-order annotation after OpTypeFloat -> error
    spv_buf bad_order;
    sb_init(&bad_order, 16);
    sb_push(&bad_order, OP(SpvOpEntryPoint, 5)); sb_push(&bad_order, SpvExecutionModelFragment);
    sb_push(&bad_order, 2u); sb_str(&bad_order, "main");
    sb_push(&bad_order, OP(SpvOpExecutionMode, 3)); sb_push(&bad_order, 2u); sb_push(&bad_order, SpvExecutionModeDepthReplacing);
    sb_push(&bad_order, OP(SpvOpTypeFloat, 3)); sb_push(&bad_order, 3u); sb_push(&bad_order, 32u);
    sb_push(&bad_order, OP(SpvOpDecorate, 3)); sb_push(&bad_order, 4u); sb_push(&bad_order, SpvDecorationNoContraction);
    r = s2a_spirv_fs_depth_precise(bad_order.w, bad_order.n * 4, &out, &out_bytes, err, sizeof err);
    CHECK(r < 0 && out == NULL && err[0] != '\0');
    free(bad_order.w);

    printf("✓ t_spv_fs_depth_precise: PASS (all unit & malformed-input checks)\n");
}

static int cli_patch_file(const char *in_path, const char *out_path) {
    FILE *fp = fopen(in_path, "rb");
    if (!fp) { fprintf(stderr, "open %s failed\n", in_path); return 2; }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); fprintf(stderr, "seek %s failed\n", in_path); return 2; }
    long sz = ftell(fp);
    if (sz <= 0 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); fprintf(stderr, "empty/seek %s\n", in_path); return 2; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(fp); fprintf(stderr, "oom reading %s\n", in_path); return 2; }
    size_t nread = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (nread != (size_t)sz) { free(buf); fprintf(stderr, "short read %s\n", in_path); return 2; }

    uint32_t *out = NULL; size_t out_bytes = 0; char err[256] = {0};
    int r = s2a_spirv_fs_depth_precise((const uint32_t *)buf, (size_t)sz, &out, &out_bytes, err, sizeof err);
    if (r < 0) {
        fprintf(stderr, "patch failed: %s\n", err);
        free(buf);
        return 1;
    }
    const void *wptr = (r > 0 && out) ? (const void *)out : (const void *)buf;
    const size_t wlen = (r > 0 && out) ? out_bytes : (size_t)sz;
    FILE *of = fopen(out_path, "wb");
    if (!of) { free(out); free(buf); fprintf(stderr, "open %s failed\n", out_path); return 2; }
    size_t nwritten = fwrite(wptr, 1, wlen, of);
    int close_rc = fclose(of);
    if (nwritten != wlen || close_rc != 0) { free(out); free(buf); fprintf(stderr, "write %s failed\n", out_path); return 2; }
    printf("added=%d in_bytes=%ld out_bytes=%zu\n", r, sz, wlen);
    free(out);
    free(buf);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "--patch") == 0)
        return cli_patch_file(argv[2], argv[3]);
    run_unit_tests();
    return 0;
}
