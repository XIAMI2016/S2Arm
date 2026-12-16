// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#define nvn_plat_log backend_fixture_log
#include "t_backend_vk.c"
#undef nvn_plat_log
#undef nvn_plat_flag
#undef main
#include "nvn_deswizzle.h"

static int fused_off;
static unsigned legacy_reads, classifications;
static int opaque;
static uint64_t signal_value;
extern uint64_t nvn_vk_dbg_dq_recs(void);

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_bc_upload_time")) return 1;  // 允许在不支持 ASTC LDR 的 lavapipe 走完整 BC1 快照。
    if (fused_off && !strcmp(name, "nvk_bc1_fused_alpha")) return 0;
    return backend_fixture_flag(name, dflt);
}

void nvn_plat_log(int level, const char *category, const char *message) {
    if (!strcmp(category, "bc-upload") && !strncmp(message, "snapshot ", 9)) {
        ++classifications;
        opaque = strstr(message, " alpha=opaque ") != NULL;
    }
    backend_fixture_log(level, category, message);
}

int __real_nvn_deswizzle(const nvn_texdesc *, unsigned, unsigned, const void *, void *, size_t);
int __wrap_nvn_deswizzle(const nvn_texdesc *d, unsigned level, unsigned layer, const void *src, void *dst, size_t pitch) {
    ++legacy_reads;
    return __real_nvn_deswizzle(d, level, layer, src, dst, pitch);
}

static int submit(nvn_gpu_cmd c) {
    nvn_gpu_err e = {0};
    uint64_t sig = ++signal_value;
    nvn_gpu_rc r = nvn_gpu_cmd_commit(c, sig, on_done, NULL, &e);
    CHECK(OK(r), "submit: %s", e.why);
    if (!OK(r)) return 0;
    r = nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &e);
    CHECK(OK(r), "fence: %s", e.why);
    return OK(r);
}

static nvn_gpu_pipe sample_pipe(const char *dir, nvn_gpu_shader *shader) {
    nvn_gpu_layout_ent entries[] = {
        { .set = 0, .binding = 0, .cls = NVN_GPU_RES_TEX_SAMP, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_CS },
        { .set = 0, .binding = 1, .cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_CS },
        { .set = 0, .binding = 2, .cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_W, .count = 1, .stages = 1u << NVN_GPU_SH_CS },
    };
    nvn_gpu_layout layout = { .ent = entries, .nent = 3 };
    return mk_cpipe(dir, "samp_at.comp", &layout, shader);
}

enum { WIDTH = 35, HEIGHT = 37, LEVELS = 6, LAYERS = 2 };
static unsigned dim(unsigned size, unsigned level) { return size >> level ? size >> level : 1; }
struct specimen { const char *name; unsigned level, layer, block_x; int transparent; };

static void observe_pixel(nvn_gpu_cmd c, nvn_gpu_pipe pipe, nvn_gpu_samp sampler,
                          nvn_gpu_view view, nvn_gpu_buf coords, nvn_gpu_buf pixels) {
    nvn_gpu_binding bindings[] = {
        { .ent = 0, .cls = NVN_GPU_RES_TEX_SAMP, .u.ts = { .view = view, .samp = sampler } },
        { .ent = 1, .cls = NVN_GPU_RES_SSBO, .u.b = { .buf = coords, .len = sizeof(float[2]) } },
        { .ent = 2, .cls = NVN_GPU_RES_SSBO, .u.b = { .buf = pixels, .len = sizeof(float[4]) } },
    };
    nvn_gpu_set_pipe(c, pipe);
    nvn_gpu_bind(c, NVN_GPU_SH_CS, bindings, 3);
    nvn_gpu_dispatch(c, pipe, 1, 1, 1, NULL, 0);
}

static void exercise(nvn_gpu_pipe pipe, nvn_gpu_samp sampler, unsigned format, const struct specimen *test) {
    const nvn_gpu_tex_desc td = {
        .d = { .target = NVN_TEXTURE_TARGET_2D_ARRAY, .format = (int)format,
               .width = WIDTH, .height = HEIGHT, .depth = LAYERS, .levels = LEVELS, .samples = 1 },
        .usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD | NVN_GPU_TEX_VIEW_FMT,
    };
    nvn_texlayout layout;
    nvn_tex_layout(&td.d, &layout);
    nvn_gpu_err e = {0};
    nvn_gpu_tex tex = NULL;
    nvn_gpu_view view = NULL;
    CHECK(OK(nvn_gpu_tex_create(&td, &tex, &e)) && tex, "BC1 fixture image: %s", e.why);

    unsigned row[LEVELS], plane[LEVELS], total = 0;
    for (unsigned l = 0; l < LEVELS; l++) {
        row[l] = ((dim(WIDTH, l) + 3) / 4) * 8;
        plane[l] = row[l] * ((dim(HEIGHT, l) + 3) / 4);
        total += LAYERS * plane[l];
    }
    uint32_t *expected = malloc(total);
    uint8_t *guest = malloc(layout.size);
    float uv[] = { (test->block_x * 4 + 0.5f) / dim(WIDTH, test->level), 0.5f / dim(HEIGHT, test->level) };
    nvn_gpu_buf packed = make_buf(total, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf coords = make_buf(sizeof uv, NVN_GPU_MEM_SHARED, uv);
    nvn_gpu_buf pixels = make_buf(sizeof(float[4]), NVN_GPU_MEM_SHARED, NULL);
    CHECK(expected && guest, "BC1 fixture storage");
    if (!tex || !packed || !coords || !pixels || !guest || !expected) goto done;
    // 未初始化的 GOB 填透明字节，读到 padding 时分类须在 opaque 用例报红。
    memset(guest, 0xff, layout.size);
    unsigned at = 0;
    for (unsigned l = 0; l < LEVELS; l++) for (unsigned layer = 0; layer < LAYERS; layer++) {
        uint32_t *block = expected + at / 4;
        for (unsigned i = 0; i < plane[l] / 8; i++) {
            block[2 * i] = 0x07e0f800u;                 // c0>c1，即使索引 3 也不透明。
            block[2 * i + 1] = 0xe4e4e4e4u ^ (i << 2) ^ (l << 18) ^ (layer << 24);
        }
        if (!l) {
            block[4] = 0xf80007e0u;  // c0<c1，有三色模式但没有索引 3。
            block[5] = 0xa4a4a4a4u;
        }
        if (l == test->level && layer == test->layer) {
            block[2 * test->block_x] = test->transparent ? 0xf800f800u : 0x07e0f800u;
            block[2 * test->block_x + 1] = test->transparent ? 3 : 0;
        }
        CHECK(!nvn_swizzle(&td.d, l, layer, block, row[l], guest), "fixture swizzle");
        at += plane[l];
    }
    view_t vd = {
        .set_levels = 1, .base_level = (int)test->level, .nlevels = 1,
        .set_layers = 1, .min_layer = (int)test->layer, .nlayers = 1,
        .set_target = 1, .target = NVN_TEXTURE_TARGET_2D,
    };
    CHECK(OK(nvn_gpu_view_create(tex, &vd, &view, &e)) && view, "BC1 fixture slice view: %s", e.why);
    if (!view) goto done;

    nvn_gpu_cmd c = begin_cmd();
    uint64_t plain_bytes = 0;
    nvn_gpu_tex replacement = NULL;
    classifications = legacy_reads = 0;
    const int rc = nvn_gpu_tex_bc1_snapshot(c, tex, guest, layout.size, 1, &replacement, &plain_bytes);
    const unsigned legacy_want = fused_off ? LEVELS * LAYERS :
        test->transparent ? LEVELS * LAYERS - (test->level * LAYERS + test->layer + 1) : 0;
    CHECK(rc == 1 && !replacement && plain_bytes == total, "BC1 snapshot upload: %s rc=%d bytes=%llu",
          test->name, rc, (unsigned long long)plain_bytes);
    CHECK(classifications == 1 && opaque == !test->transparent,
          "alpha classification mismatch: %s expected opaque=%d got=%d", test->name, !test->transparent, opaque);
    CHECK(legacy_reads == legacy_want, "legacy deswizzle count mismatch: %s expected=%u got=%u",
          test->name, legacy_want, legacy_reads);
    if (replacement) nvn_gpu_tex_release(replacement);
    if (rc != 1 || replacement) {
        nvn_gpu_cmd_abort(c);
        goto done;
    }
    at = 0;
    for (unsigned l = 0; l < LEVELS; l++) for (unsigned layer = 0; layer < LAYERS; layer++) {
        nvn_gpu_copy_tex_buf(c, tex, l, layer, NULL, packed, at, row[l], plane[l]);
        at += plane[l];
    }
    observe_pixel(c, pipe, sampler, view, coords, pixels);
    if (submit(c)) {
        CHECK(!memcmp(buf_cpu(packed), expected, total), "compressed snapshot mismatch: %s", test->name);
        const float transparent[4] = {0, 0, 0, 0}, red[4] = {1, 0, 0, 1};
        CHECK(!memcmp(buf_cpu(pixels), test->transparent ? transparent : red, sizeof red),
              "sampled RGBA mismatch: %s", test->name);
    }
    printf("BC1 fused nvn2=%d format=%#x %s opaque=%d legacy=%u/%u bytes=%u\n",
           nvn_gob_switch2, format, test->name, opaque, legacy_reads, legacy_want, total);
done:
    if (pixels) nvn_gpu_buf_release(pixels, NULL, NULL);
    if (coords) nvn_gpu_buf_release(coords, NULL, NULL);
    if (packed) nvn_gpu_buf_release(packed, NULL, NULL);
    free(guest);
    free(expected);
    if (view) nvn_gpu_view_release(view);
    if (tex) nvn_gpu_tex_release(tex);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[2], "--off")) fused_off = 1;
    else if (argc != 2) return 64;
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why) != 0) {
        fprintf(stderr, "create Vulkan device: %s\n", why);
        return 2;
    }
    printf("device: %s (%s) bc_decode_mask=0x%x\n", g_dev.properties.deviceName, g_dev.driver_name, g_dev.bc_decode_mask);
    CHECK(g_dev.bc_decode_mask == 0xffffu, "force exact BC decode format route");
    g_dev.core_features.textureCompressionASTC_LDR = VK_FALSE;
    g_desc.host_device = &g_dev;
    g_desc.app_label = "bc1-fused-alpha";
    if (!open_backend()) return 2;
    nvn_gpu_shader shader = NULL;
    nvn_gpu_pipe pipe = sample_pipe(argv[1], &shader);
    nvn_gpu_samp sampler = NULL;
    samp_par sp = {0};  // nearest/clamp
    nvn_gpu_err e = {0};
    CHECK(pipe && OK(nvn_gpu_samp_create(&sp, &sampler, &e)) && sampler, "fixture sampler: %s", e.why);
    const struct specimen cases[] = {
        {"opaque", 0, 0, 0, 0},
        {"second", 0, 0, 1, 1},
        {"half-tail", 0, 0, 8, 1},
        {"last-mip-layer", LEVELS - 1, LAYERS - 1, 0, 1},
    };
    if (pipe && sampler) {
        for (nvn_gob_switch2 = 0; nvn_gob_switch2 < 2; nvn_gob_switch2++) {
            for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
                exercise(pipe, sampler, NVN_FORMAT_RGBA_DXT1, &cases[i]);
                exercise(pipe, sampler, NVN_FORMAT_RGBA_DXT1_SRGB, &cases[i]);
            }
        }
    }
    if (sampler) nvn_gpu_samp_release(sampler);
    uint64_t records = nvn_vk_dbg_dq_recs();
    const int dq = getenv("S2A_TEST_NVK_DQ") != NULL;
    CHECK(dq ? records > 0 : records == 0, "DQ=%d records=%llu", dq, (unsigned long long)records);
    printf("BC1 fused DQ=%d records=%llu\n", dq, (unsigned long long)records);
    if (shader) nvn_gpu_shader_release(shader);
    CHECK(OK(nvn_gpu_close(5000000000ull, &e)), "close: %s", e.why);
    s2a_vk_device_destroy(&g_dev, 1);
    printf("bc1-fused-alpha: failures=%d\n", g_fail);
    return g_fail ? 1 : 0;
}
