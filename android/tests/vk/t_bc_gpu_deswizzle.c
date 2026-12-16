// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#include "t_backend_vk.c"
#undef nvn_plat_flag
#undef main
#include "nvn_deswizzle.h"

static int force_cpu;
static uint64_t signal_value;
static atomic_uint ready_barriers, reuse_barriers;
static int fail_bc_temp;

int nvn_plat_flag(const char *name, int dflt) {
    if (force_cpu && !strcmp(name, "nvk_bc_gpu_desw")) return 0;
    return backend_fixture_flag(name, dflt);
}

static PFN_vkCmdPipelineBarrier real_barrier;

static VKAPI_ATTR void VKAPI_CALL observe_barrier(
    VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags flags,
    uint32_t nm, const VkMemoryBarrier *mem, uint32_t nb, const VkBufferMemoryBarrier *buf,
    uint32_t ni, const VkImageMemoryBarrier *img) {
    if (nb == 1 && src == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT && dst == VK_PIPELINE_STAGE_TRANSFER_BIT &&
        buf->srcAccessMask == VK_ACCESS_SHADER_WRITE_BIT && buf->dstAccessMask == VK_ACCESS_TRANSFER_READ_BIT)
        ++ready_barriers;
    if (nb == 1 && src == (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT) &&
        dst == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
        buf->srcAccessMask == (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT) &&
        buf->dstAccessMask == VK_ACCESS_SHADER_WRITE_BIT)
        ++reuse_barriers;
    real_barrier(cb, src, dst, flags, nm, mem, nb, buf, ni, img);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __real_vkGetDeviceProcAddr(VkDevice, const char *);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice d, const char *name) {
    PFN_vkVoidFunction real = __real_vkGetDeviceProcAddr(d, name);
    if (real && !strcmp(name, "vkCmdPipelineBarrier")) {
        real_barrier = (PFN_vkCmdPipelineBarrier)real;
        return (PFN_vkVoidFunction)observe_barrier;
    }
    return real;
}

VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreateImage(
    VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateImage(
    VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *allocator, VkImage *image) {
    if (fail_bc_temp && ci->usage == (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        fail_bc_temp = 0;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return __real_vkCreateImage(d, ci, allocator, image);
}

enum { WIDTH = 37, HEIGHT = 23, LEVELS = 6, BLOCK_BYTES = 16, MIP_BYTES = 10 * 6 * BLOCK_BYTES };
struct mip {
    unsigned w, h, row, bytes;
    uint8_t data[MIP_BYTES];
};

static void make_mips(const nvn_texdesc *desc, struct mip mips[LEVELS], uint8_t *raw, unsigned revision) {
    nvn_fmt_info fmt = {0};
    CHECK(nvn_fmt_info_of(desc->format, &fmt), "fixture format 0x%x", desc->format);
    for (unsigned l = 0; l < LEVELS; l++) {
        struct mip *m = &mips[l];
        m->w = WIDTH >> l; if (!m->w) m->w = 1;
        m->h = HEIGHT >> l; if (!m->h) m->h = 1;
        m->row = ((m->w + 3) / 4) * fmt.bytes;
        m->bytes = m->row * ((m->h + 3) / 4);
        for (unsigned b = 0; b < m->bytes; b += fmt.bytes) {
            uint32_t rng = 91771u * (1 + b) + 2437u * (1 + l) + 1277u * revision;
            for (int k = 0; k < fmt.bytes; k++) {
                rng = rng * 1664525u + 1013904223u;
                m->data[b + k] = (uint8_t)(rng >> 24);
            }
            if (desc->format == NVN_FORMAT_BPTC_UNORM || desc->format == NVN_FORMAT_BPTC_UNORM_SRGB)
                m->data[b] = (m->data[b] & 0x80u) | 0x40u; // BC7 mode 6
        }
        CHECK(!nvn_swizzle(desc, l, 0, m->data, m->row, raw), "encode GOB mip %u", l);
    }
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

static int submit(nvn_gpu_cmd c, int wait) {
    nvn_gpu_err e = {0};
    uint64_t sig = ++signal_value;
    nvn_gpu_rc r = nvn_gpu_cmd_commit(c, sig, on_done, NULL, &e);
    CHECK(OK(r), "submit %llu: %s", (unsigned long long)sig, e.why);
    if (!OK(r) || !wait) return OK(r);
    r = nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &e);
    CHECK(OK(r), "wait %llu: %s", (unsigned long long)sig, e.why);
    return OK(r);
}

static void check_mip(nvn_gpu_pipe pipe, nvn_gpu_samp sampler, nvn_gpu_tex a, nvn_gpu_tex b,
                      unsigned format, unsigned level, const struct mip *m) {
    nvn_gpu_tex tex[] = {a, b};
    nvn_gpu_view view[2] = {0};
    nvn_gpu_buf pixels[2] = {0};
    view_t vd = { .set_levels = 1, .base_level = (int)level, .nlevels = 1 };
    nvn_gpu_err e = {0};
    float uv[WIDTH * HEIGHT][2];
    for (unsigned y = 0; y < m->h; y++) for (unsigned x = 0; x < m->w; x++) {
        uv[y * m->w + x][0] = (x + 0.5f) / m->w;
        uv[y * m->w + x][1] = (y + 0.5f) / m->h;
    }
    unsigned n = m->w * m->h;
    size_t pixel_bytes = n * sizeof(float[4]);
    nvn_gpu_buf coords = make_buf(n * sizeof uv[0], NVN_GPU_MEM_SHARED, uv);
    nvn_gpu_buf packed = make_buf(2 * m->bytes, NVN_GPU_MEM_SHARED, NULL);
    for (unsigned i = 0; i < 2; i++) {
        pixels[i] = make_buf(pixel_bytes, NVN_GPU_MEM_SHARED, NULL);
        CHECK(OK(nvn_gpu_view_create(tex[i], &vd, &view[i], &e)), "mip %u view: %s", level, e.why);
    }
    if (coords && packed && view[0] && view[1] && pixels[0] && pixels[1]) {
        nvn_gpu_cmd c = begin_cmd();
        nvn_gpu_set_pipe(c, pipe);
        for (unsigned i = 0; i < 2; i++) {
            nvn_gpu_binding binds[] = {
                { .ent = 0, .cls = NVN_GPU_RES_TEX_SAMP, .u.ts = { .view = view[i], .samp = sampler } },
                { .ent = 1, .cls = NVN_GPU_RES_SSBO, .u.b = { .buf = coords, .len = n * sizeof uv[0] } },
                { .ent = 2, .cls = NVN_GPU_RES_SSBO, .u.b = { .buf = pixels[i], .len = pixel_bytes } },
            };
            nvn_gpu_bind(c, NVN_GPU_SH_CS, binds, 3);
            nvn_gpu_dispatch(c, pipe, n, 1, 1, NULL, 0);
            nvn_gpu_copy_tex_buf(c, tex[i], level, 0, NULL, packed, i * m->bytes, m->row, m->bytes);
        }
        if (submit(c, 1)) {
            const uint8_t *p = buf_cpu(packed);
            CHECK(!memcmp(p, m->data, m->bytes), "compressed shadow mismatch fmt=%#x mip=%u GPU", format, level);
            CHECK(!memcmp(p + m->bytes, m->data, m->bytes), "compressed shadow mismatch fmt=%#x mip=%u CPU", format, level);
            CHECK(!memcmp(buf_cpu(pixels[0]), buf_cpu(pixels[1]), pixel_bytes),
                  "decoded pixel mismatch fmt=%#x mip=%u (%ux%u)", format, level, m->w, m->h);
        }
    }
    for (unsigned i = 0; i < 2; i++) {
        if (view[i]) nvn_gpu_view_release(view[i]);
        if (pixels[i]) nvn_gpu_buf_release(pixels[i], NULL, NULL);
    }
    if (coords) nvn_gpu_buf_release(coords, NULL, NULL);
    if (packed) nvn_gpu_buf_release(packed, NULL, NULL);
}

static void exercise_format(nvn_gpu_pipe pipe, nvn_gpu_samp sampler, unsigned format, int expect_gpu) {
    nvn_gpu_tex_desc td = {
        .d = { .target = NVN_TEXTURE_TARGET_2D, .format = (int)format,
               .width = WIDTH, .height = HEIGHT, .depth = 1, .levels = LEVELS },
        .usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD,
    };
    nvn_texlayout layout;
    nvn_tex_layout(&td.d, &layout);
    nvn_gpu_err e = {0};
    nvn_gpu_tex gpu = NULL, cpu = NULL;
    CHECK(OK(nvn_gpu_tex_create(&td, &gpu, &e)) && gpu, "format %#x GPU tex: %s", format, e.why);
    CHECK(OK(nvn_gpu_tex_create(&td, &cpu, &e)) && cpu, "format %#x CPU tex: %s", format, e.why);
    uint8_t *raw = calloc(1, layout.size);
    CHECK(raw != NULL, "fixture GOB allocation");
    if (!gpu || !cpu || !raw) goto done;
    struct mip mips[LEVELS], discarded[LEVELS];
    make_mips(&td.d, mips, raw, 1);
    uint64_t before = nvn_gpu_vk_test_deswizzle_count();
    unsigned ready = atomic_load(&ready_barriers), reuse = atomic_load(&reuse_barriers);
    nvn_gpu_cmd c = begin_cmd();
    for (unsigned l = 0; l < LEVELS; l++) {
        nvn_gpu_rc r = nvn_gpu_tex_upload_blocklinear(c, gpu, l, 0, &layout, raw, layout.size);
        CHECK(OK(r), "blocklinear upload fmt=%#x mip=%u rc=%d", format, l, r.code);
        nvn_gpu_tex_upload(c, cpu, l, 0, NULL, mips[l].data, mips[l].row, mips[l].bytes);
    }
    // Queue a later segment without waiting for the upload fence. Abort overwrites of two mips.
    if (!submit(c, 0)) goto done;
    make_mips(&td.d, discarded, raw, 2);
    c = begin_cmd();
    for (unsigned l = 0; l < 2; l++) {
        nvn_gpu_rc r = nvn_gpu_tex_upload_blocklinear(c, gpu, l, 0, &layout, raw, layout.size);
        CHECK(OK(r), "abort upload fmt=%#x mip=%u rc=%d", format, l, r.code);
    }
    nvn_gpu_cmd_abort(c);
    unsigned shadow_bytes = 0, decoded_pixels = 0;
    for (unsigned l = 0; l < LEVELS; l++) {
        check_mip(pipe, sampler, gpu, cpu, format, l, &mips[l]);
        shadow_bytes += mips[l].bytes;
        decoded_pixels += mips[l].w * mips[l].h;
    }

    unsigned want = expect_gpu ? LEVELS + 2 : 0;
    unsigned want_reuse = expect_gpu ? LEVELS : 0;
    unsigned took = (unsigned)(nvn_gpu_vk_test_deswizzle_count() - before);
    CHECK(took == want, "GPU route count mismatch fmt=%#x expected=%u got=%u", format, want, took);
    CHECK(atomic_load(&ready_barriers) - ready == want, "scratch RAW barrier count mismatch fmt=%#x", format);
    CHECK(atomic_load(&reuse_barriers) - reuse == want_reuse, "scratch WAR barrier count mismatch fmt=%#x", format);
    printf("BC-GOB nvn2=%d fmt=%#x mips=%u shadow_bytes=%u decoded_pixels=%u GPU=%u RAW=%u WAR=%u abort=2\n",
           nvn_gob_switch2, format, LEVELS, shadow_bytes, decoded_pixels,
           took, atomic_load(&ready_barriers) - ready, atomic_load(&reuse_barriers) - reuse);
done:
    free(raw);
    if (gpu) nvn_gpu_tex_release(gpu);
    if (cpu) nvn_gpu_tex_release(cpu);
}

static void check_fallback(uint32_t target, unsigned depth, unsigned layer, int limit, int partial) {
    nvn_gpu_tex_desc td = {
        .d = { .target = (int)target, .format = NVN_FORMAT_RGTC1_UNORM,
               .width = 8, .height = 8, .depth = (int)depth, .levels = 1 },
        .usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD,
    };
    nvn_texlayout layout;
    nvn_tex_layout(&td.d, &layout);
    nvn_gpu_err e = {0};
    nvn_gpu_tex tex = NULL;
    CHECK(OK(nvn_gpu_tex_create(&td, &tex, &e)) && tex, "fallback target=%u: %s", target, e.why);
    uint8_t bytes[96], expected[32];
    for (unsigned i = 0; i < sizeof bytes; i++) bytes[i] = (uint8_t)(17 + i);
    uint8_t *raw = calloc(1, layout.size);
    CHECK(raw != NULL, "fixture fallback GOB allocation");
    nvn_gpu_buf readback = make_buf(sizeof expected, NVN_GPU_MEM_SHARED, NULL);
    if (tex && raw && readback) {
        CHECK(!nvn_swizzle(&td.d, 0, layer, bytes, 16, raw), "fallback GOB target=%u", target);
        uint64_t before = nvn_gpu_vk_test_deswizzle_count();
        uint32_t saved = g_dev.properties.limits.maxStorageBufferRange;
        if (limit) g_dev.properties.limits.maxStorageBufferRange = 16;
        nvn_gpu_cmd c = begin_cmd();
        nvn_gpu_rc r = nvn_gpu_tex_upload_blocklinear(c, tex, 0, layer, &layout, raw, layout.size);
        g_dev.properties.limits.maxStorageBufferRange = saved;
        CHECK(OK(r), "fallback target=%u limit=%d rc=%d", target, limit, r.code);
        memcpy(expected, bytes, sizeof expected);
        if (partial) {
            NVNcopyRegion patch = {4, 4, 0, 4, 4, 1};
            memset(expected + 24, 0x7e, 8);
            nvn_gpu_tex_upload(c, tex, 0, layer, &patch, expected + 24, 8, 8);
        }
        NVNcopyRegion plane = {0, 0, 0, 8, 8, 1};
        nvn_gpu_copy_tex_buf(c, tex, 0, layer, &plane, readback, 0, 16, sizeof expected);
        if (submit(c, 1))
            CHECK(!memcmp(buf_cpu(readback), expected, sizeof expected), "fallback shadow target=%u layer=%u", target, layer);
        CHECK(nvn_gpu_vk_test_deswizzle_count() == before, "fallback target=%u limit=%d recorded GPU GOB", target, limit);
    }
    if (readback) nvn_gpu_buf_release(readback, NULL, NULL);
    free(raw);
    if (tex) nvn_gpu_tex_release(tex);
}

static void check_sticky_after_dispatch(void) {
    nvn_gpu_tex_desc td = {
        .d = { .target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA_DXT5,
               .width = 4, .height = 4, .depth = 1, .levels = 1 },
        .usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD,
    };
    nvn_texlayout layout;
    nvn_tex_layout(&td.d, &layout);
    nvn_gpu_err e = {0};
    nvn_gpu_tex tex = NULL;
    CHECK(OK(nvn_gpu_tex_create(&td, &tex, &e)) && tex, "sticky fixture texture: %s", e.why);
    uint8_t *raw = calloc(1, layout.size);
    CHECK(raw != NULL, "sticky fixture GOB allocation");
    if (tex && raw) {
        unsigned ready = atomic_load(&ready_barriers);
        uint64_t before = nvn_gpu_vk_test_deswizzle_count();
        nvn_gpu_cmd c = begin_cmd();
        fail_bc_temp = 1;
        nvn_gpu_rc first = nvn_gpu_tex_upload_blocklinear(c, tex, 0, 0, &layout, raw, layout.size);
        CHECK(!fail_bc_temp && first.code == NVN_GPU_E_OOM, "BC temp failure after dispatch rc=%d", first.code);
        fail_bc_temp = 0;
        nvn_gpu_rc second = nvn_gpu_tex_upload_blocklinear(c, tex, 0, 0, &layout, raw, layout.size);
        CHECK(second.code == first.code, "sticky failure blocks next upload rc=%d", second.code);
        nvn_gpu_cmd_abort(c);
        CHECK(atomic_load(&ready_barriers) - ready == 1 && nvn_gpu_vk_test_deswizzle_count() == before,
              "sticky failure aborts after one GPU dispatch and no successful upload");
        printf("BC-GOB sticky temp failure rc=%d retry=%d\n", first.code, second.code);
    }
    free(raw);
    if (tex) nvn_gpu_tex_release(tex);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[2], "--off")) force_cpu = 1;
    else if (argc != 2) return 64;
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why) != 0) {
        fprintf(stderr, "create Vulkan device: %s\n", why);
        return 2;
    }
    printf("device: %s (%s) bc_decode_mask=0x%x\n", g_dev.properties.deviceName, g_dev.driver_name, g_dev.bc_decode_mask);
    CHECK(g_dev.bc_decode_mask == 0xffffu, "force all BC decode formats");
    g_desc.host_device = &g_dev;
    g_desc.app_label = "bc-gpu-deswizzle";
    if (!open_backend()) return 2;
    nvn_gpu_shader shader = NULL;
    nvn_gpu_pipe pipe = sample_pipe(argv[1], &shader);
    nvn_gpu_samp sampler = NULL;
    samp_par sp = {0}; // nearest/clamp
    nvn_gpu_err e = {0};
    CHECK(pipe && OK(nvn_gpu_samp_create(&sp, &sampler, &e)) && sampler, "fixture sampler: %s", e.why);
    if (pipe && sampler) {
        const unsigned formats[] = {
            NVN_FORMAT_RGBA_DXT5, NVN_FORMAT_RGBA_DXT5_SRGB, NVN_FORMAT_RGTC1_UNORM,
            NVN_FORMAT_RGTC2_UNORM, NVN_FORMAT_BPTC_UNORM, NVN_FORMAT_BPTC_UNORM_SRGB,
        };
        for (nvn_gob_switch2 = 0; nvn_gob_switch2 <= 1; nvn_gob_switch2++) {
            for (size_t i = 0; i < sizeof formats / sizeof formats[0]; i++)
                exercise_format(pipe, sampler, formats[i], !force_cpu);
            exercise_format(pipe, sampler, NVN_FORMAT_RGBA_DXT1, 0);
            exercise_format(pipe, sampler, NVN_FORMAT_RGB_DXT1_SRGB, 0);
        }
        nvn_gob_switch2 = 1;
        check_fallback(NVN_TEXTURE_TARGET_2D_ARRAY, 1, 0, 0, 0);
        check_fallback(NVN_TEXTURE_TARGET_2D_ARRAY, 2, 1, 0, 0);
        check_fallback(NVN_TEXTURE_TARGET_CUBEMAP, 1, 4, 0, 0);
        check_fallback(NVN_TEXTURE_TARGET_3D, 3, 0, 0, 0);
        check_fallback(NVN_TEXTURE_TARGET_2D, 1, 0, 1, 1);
        if (!force_cpu) check_sticky_after_dispatch();
    }
    if (sampler) nvn_gpu_samp_release(sampler);
    if (shader) nvn_gpu_shader_release(shader);
    CHECK(OK(nvn_gpu_close(5000000000ull, &e)), "close: %s", e.why);
    s2a_vk_device_destroy(&g_dev, 1);
    printf("bc-gpu-deswizzle: failures=%d\n", g_fail);
    return g_fail ? 1 : 0;
}
