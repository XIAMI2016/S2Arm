// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#include "t_backend_vk.c"
#undef nvn_plat_flag
#undef main

static int kill_switch;
static pthread_mutex_t g_spy_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_pl_creates, g_pl_destroys, g_poison_destroys;
static int g_fail_next_pl;
static const VkPipelineLayout g_poison_layout = (VkPipelineLayout)(uintptr_t)0xDEAD1A01ull;

enum { SPY_MAX = 256 };
struct bind_rec {
    VkPipelineBindPoint bp;
    VkPipelineLayout layout;
    uint32_t first_set;
    uint32_t set_count;
    VkDescriptorSet sets[4];
    uint32_t dyn_count;
    uint32_t dyn_offs[16];
};
static struct bind_rec g_binds[SPY_MAX];
static uint32_t g_nbinds;
static PFN_vkCmdBindDescriptorSets g_real_bind_ds;

VkPipelineLayout fixture_pipe_layout(nvn_gpu_pipe p);
int fixture_pipe_texel_binds(nvn_gpu_pipe p);
int fixture_test_playout_reordered_pr(void);
void nvn_vk_playout_stats(uint64_t out[7]);
uint64_t nvn_vk_dbg_dq_recs(void);

int nvn_plat_flag(const char *name, int dflt) {
    if (kill_switch && !strcmp(name, "nvk_playout_dedup")) return 0;
    return backend_fixture_flag(name, dflt);
}

VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreatePipelineLayout(VkDevice, const VkPipelineLayoutCreateInfo *,
                                                             const VkAllocationCallbacks *, VkPipelineLayout *);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreatePipelineLayout(VkDevice dev, const VkPipelineLayoutCreateInfo *ci,
                                                             const VkAllocationCallbacks *alloc, VkPipelineLayout *out) {
    pthread_mutex_lock(&g_spy_mu);
    if (g_fail_next_pl) {
        g_fail_next_pl = 0;
        pthread_mutex_unlock(&g_spy_mu);
        if (out) *out = g_poison_layout;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    pthread_mutex_unlock(&g_spy_mu);
    VkResult rc = __real_vkCreatePipelineLayout(dev, ci, alloc, out);
    if (rc == VK_SUCCESS) {
        pthread_mutex_lock(&g_spy_mu);
        g_pl_creates++;
        pthread_mutex_unlock(&g_spy_mu);
    }
    return rc;
}

VKAPI_ATTR void VKAPI_CALL __real_vkDestroyPipelineLayout(VkDevice, VkPipelineLayout, const VkAllocationCallbacks *);
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyPipelineLayout(VkDevice dev, VkPipelineLayout layout,
                                                          const VkAllocationCallbacks *alloc) {
    if (layout == g_poison_layout) {
        pthread_mutex_lock(&g_spy_mu);
        g_poison_destroys++;
        pthread_mutex_unlock(&g_spy_mu);
        return;
    }
    if (layout != VK_NULL_HANDLE) {
        pthread_mutex_lock(&g_spy_mu);
        g_pl_destroys++;
        pthread_mutex_unlock(&g_spy_mu);
    }
    __real_vkDestroyPipelineLayout(dev, layout, alloc);
}

static VKAPI_ATTR void VKAPI_CALL spy_vkCmdBindDescriptorSets(
        VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout,
        uint32_t first_set, uint32_t set_count, const VkDescriptorSet *sets,
        uint32_t dyn_count, const uint32_t *dyn_offs) {
    pthread_mutex_lock(&g_spy_mu);
    if (g_nbinds < SPY_MAX) {
        struct bind_rec *r = &g_binds[g_nbinds++];
        memset(r, 0, sizeof *r);
        r->bp = bp;
        r->layout = layout;
        r->first_set = first_set;
        r->set_count = set_count;
        for (uint32_t i = 0; i < set_count && i < 4; i++) r->sets[i] = sets[i];
        r->dyn_count = dyn_count;
        for (uint32_t i = 0; i < dyn_count && i < 16; i++) r->dyn_offs[i] = dyn_offs[i];
    }
    pthread_mutex_unlock(&g_spy_mu);
    g_real_bind_ds(cb, bp, layout, first_set, set_count, sets, dyn_count, dyn_offs);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __real_vkGetDeviceProcAddr(VkDevice, const char *);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice dev, const char *name) {
    PFN_vkVoidFunction fn = __real_vkGetDeviceProcAddr(dev, name);
    if (name && !strcmp(name, "vkCmdBindDescriptorSets") && fn) {
        g_real_bind_ds = (PFN_vkCmdBindDescriptorSets)fn;
        return (PFN_vkVoidFunction)spy_vkCmdBindDescriptorSets;
    }
    return fn;
}

static void spy_reset(void) {
    pthread_mutex_lock(&g_spy_mu);
    g_nbinds = 0;
    pthread_mutex_unlock(&g_spy_mu);
}

static uint32_t spy_snapshot(struct bind_rec *out, uint32_t cap) {
    pthread_mutex_lock(&g_spy_mu);
    const uint32_t n = g_nbinds < cap ? g_nbinds : cap;
    if (n) memcpy(out, g_binds, n * sizeof *out);
    pthread_mutex_unlock(&g_spy_mu);
    return n;
}

static uint64_t g_sig;

static int finish_cmd(nvn_gpu_cmd cmd) {
    nvn_gpu_err err = {0};
    const uint64_t s = ++g_sig;
    const int ok = OK(nvn_gpu_cmd_commit(cmd, s, NULL, NULL, &err)) &&
                   OK(nvn_gpu_fence_wait(s, S2A_TEST_FENCE_NS, &err));
    CHECK(ok, "submit cmd: %s", err.why);
    return ok;
}

static int load_spv_shader(const char *dir, const char *name, nvn_gpu_stage stage,
                           const nvn_gpu_layout *lay, uint8_t key0,
                           nvn_gpu_shader *out, void **mem) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s.spv", dir, name);
    size_t sz = 0;
    *mem = read_file(path, &sz);
    if (!*mem) { CHECK(0, "read shader %s", path); return 0; }
    nvn_gpu_layout empty = {0};
    nvn_gpu_shader_src src = {0};
    src.key[0] = key0;
    src.stage = stage;
    src.kind = NVN_GPU_BLOB_SPIRV;
    src.entry = "main";
    src.blob = *mem;
    src.bytes = sz;
    src.layout = lay ? lay : &empty;
    nvn_gpu_err err = {0};
    if (!OK(nvn_gpu_shader_load(&src, out, &err))) {
        CHECK(0, "load shader %s: %s", name, err.why);
        return 0;
    }
    return 1;
}

static nvn_gpu_pipe make_gfx_pipe(nvn_gpu_shader vs, nvn_gpu_shader fs, int blend_on, int expect_ok) {
    nvn_gpu_pipe_desc d;
    fill_gpipe_desc(&d, vs, fs, 0);
    if (blend_on) {
        d.color.blend_en = 1;
        d.blend[0].src_rgb = NVN_BLEND_FUNC_ONE;
        d.blend[0].dst_rgb = NVN_BLEND_FUNC_ZERO;
        d.blend[0].eq_rgb = NVN_BLEND_EQUATION_ADD;
        d.blend[0].src_a = NVN_BLEND_FUNC_ONE;
        d.blend[0].dst_a = NVN_BLEND_FUNC_ZERO;
        d.blend[0].eq_a = NVN_BLEND_EQUATION_ADD;
    }
    nvn_gpu_pipe p = NULL;
    nvn_gpu_err err = {0};
    nvn_gpu_rc r = nvn_gpu_pipe_get(&d, NVN_GPU_PIPE_SYNC, &p, &err);
    if (expect_ok) CHECK(OK(r) && p != NULL, "create gfx pipe (blend=%d): %s", blend_on, err.why);
    else CHECK(!OK(r) && p == NULL, "expected gfx pipe creation failure under injected OOM");
    return p;
}

static int px_near(const uint8_t *px, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return abs((int)px[0] - (int)r) <= 2 && abs((int)px[1] - (int)g) <= 2 &&
           abs((int)px[2] - (int)b) <= 2 && abs((int)px[3] - (int)a) <= 2;
}

static void run_suite(const char *shader_dir) {
    nvn_gpu_caps caps = {0};
    nvn_gpu_caps_get(&caps);
    const uint64_t ubo_stride = caps.min_ubo_align > 256 ? caps.min_ubo_align : 256;

    // Shaders
    nvn_gpu_shader sh_vs = NULL, sh_u0 = NULL, sh_s0u_s1b = NULL, sh_s0u_s1u = NULL,
                   sh_s0u_s1u_pc32 = NULL, sh_cs1 = NULL, sh_cs2 = NULL,
                   sh_nods = NULL, sh_tbuf = NULL, sh_itbuf = NULL;
    void *m_vs = NULL, *m_u0 = NULL, *m_s0u_s1b = NULL, *m_s0u_s1u = NULL,
         *m_s0u_s1u_pc32 = NULL, *m_cs1 = NULL, *m_cs2 = NULL,
         *m_nods = NULL, *m_tbuf = NULL, *m_itbuf = NULL;
    nvn_gpu_tex rt = NULL;
    nvn_gpu_view rt_view = NULL;
    nvn_gpu_buf ubo0 = NULL, ubo1 = NULL, ssbo_in = NULL, ssbo_cs = NULL, ssbo_dirty = NULL, readback = NULL;

    nvn_gpu_layout_ent ent_u0[1] = {
        {.set = 0, .binding = 0, .cls = NVN_GPU_RES_UBO, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_FS},
    };
    nvn_gpu_layout lay_u0 = {.ent = ent_u0, .nent = 1, .push_off = 0, .push_bytes = 16};

    nvn_gpu_layout_ent ent_s0u_s1b[2] = {
        {.set = 0, .binding = 0, .cls = NVN_GPU_RES_UBO,  .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_FS},
        {.set = 1, .binding = 0, .cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_FS},
    };
    nvn_gpu_layout lay_s0u_s1b = {.ent = ent_s0u_s1b, .nent = 2, .push_off = 0, .push_bytes = 16};

    nvn_gpu_layout_ent ent_s0u_s1u[2] = {
        {.set = 0, .binding = 0, .cls = NVN_GPU_RES_UBO, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_FS},
        {.set = 1, .binding = 0, .cls = NVN_GPU_RES_UBO, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_FS},
    };
    nvn_gpu_layout lay_s0u_s1u = {.ent = ent_s0u_s1u, .nent = 2, .push_off = 0, .push_bytes = 16};
    nvn_gpu_layout lay_s0u_s1u_pc32 = {.ent = ent_s0u_s1u, .nent = 2, .push_off = 0, .push_bytes = 32};

    nvn_gpu_layout_ent ent_cs[1] = {
        {.set = 0, .binding = 0, .cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_RW, .count = 1, .stages = 1u << NVN_GPU_SH_CS},
    };
    nvn_gpu_layout lay_cs = {.ent = ent_cs, .nent = 1, .push_off = 0, .push_bytes = 4};

    nvn_gpu_layout_ent ent_tbuf[1] = {
        {.set = 0, .binding = 0, .cls = NVN_GPU_RES_TBUF, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_FS},
    };
    nvn_gpu_layout lay_tbuf = {.ent = ent_tbuf, .nent = 1};

    nvn_gpu_layout_ent ent_itbuf[1] = {
        {.set = 0, .binding = 0, .cls = NVN_GPU_RES_IMAGE_TBUF, .access = NVN_GPU_ACC_RW, .count = 1, .stages = 1u << NVN_GPU_SH_CS},
    };
    nvn_gpu_layout lay_itbuf = {.ent = ent_itbuf, .nent = 1};

    if (!load_spv_shader(shader_dir, "fs_tri.vert", NVN_GPU_SH_VS, NULL, 1, &sh_vs, &m_vs) ||
        !load_spv_shader(shader_dir, "ubo0_pc16.frag", NVN_GPU_SH_FS, &lay_u0, 2, &sh_u0, &m_u0) ||
        !load_spv_shader(shader_dir, "s0u_s1b.frag", NVN_GPU_SH_FS, &lay_s0u_s1b, 3, &sh_s0u_s1b, &m_s0u_s1b) ||
        !load_spv_shader(shader_dir, "s0u_s1u.frag", NVN_GPU_SH_FS, &lay_s0u_s1u, 4, &sh_s0u_s1u, &m_s0u_s1u) ||
        !load_spv_shader(shader_dir, "s0u_s1u_pc32.frag", NVN_GPU_SH_FS, &lay_s0u_s1u_pc32, 5, &sh_s0u_s1u_pc32, &m_s0u_s1u_pc32) ||
        !load_spv_shader(shader_dir, "cs_fill.comp", NVN_GPU_SH_CS, &lay_cs, 6, &sh_cs1, &m_cs1) ||
        !load_spv_shader(shader_dir, "cs_fill.comp", NVN_GPU_SH_CS, &lay_cs, 7, &sh_cs2, &m_cs2) ||
        !load_spv_shader(shader_dir, "solid_red.frag", NVN_GPU_SH_FS, NULL, 8, &sh_nods, &m_nods) ||
        !load_spv_shader(shader_dir, "tbuf_ro.frag", NVN_GPU_SH_FS, &lay_tbuf, 9, &sh_tbuf, &m_tbuf) ||
        !load_spv_shader(shader_dir, "tbuf_img.comp", NVN_GPU_SH_CS, &lay_itbuf, 10, &sh_itbuf, &m_itbuf))
        goto done;

    // ---------------------------------------------------------------- Case 1: Shared VkPipelineLayout dedup + reordered push ranges + poison OOM
    const uint64_t pl_before = g_pl_creates;
    nvn_gpu_pipe p_a = make_gfx_pipe(sh_vs, sh_u0, 0, 1);
    const uint64_t pl_after_a = g_pl_creates;
    nvn_gpu_pipe p_b = make_gfx_pipe(sh_vs, sh_u0, 1, 1);
    if (!p_a || !p_b) goto done;
    const uint64_t pl_delta_a = pl_after_a - pl_before;
    const uint64_t pl_delta_b = g_pl_creates - pl_after_a;
    uint64_t st[7] = {0};
    nvn_vk_playout_stats(st);
    printf("PLAYOUT case1 shared=%d creates_a=%llu creates_b=%llu ask=%llu hit=%llu\n",
           fixture_pipe_layout(p_a) == fixture_pipe_layout(p_b),
           (unsigned long long)pl_delta_a, (unsigned long long)pl_delta_b,
           (unsigned long long)st[0], (unsigned long long)st[1]);
    if (!kill_switch) {
        CHECK(fixture_pipe_layout(p_a) == fixture_pipe_layout(p_b) &&
              (pl_delta_a == 1 || pl_delta_a == 3) && pl_delta_b == 0 && st[1] >= 1,
              "shared pipeline layout deduplicated across distinct pipeline state");
        CHECK(fixture_test_playout_reordered_pr(), "reordered push constant ranges share canonical pipeline layout");
    } else {
        CHECK(fixture_pipe_layout(p_a) != fixture_pipe_layout(p_b) &&
              pl_delta_a >= 1 && pl_delta_b >= 1 && st[0] == 0 && st[1] == 0,
              "kill-switch disables pipeline layout dedup");
    }

    // Poison OOM rollback test on vkCreatePipelineLayout
    pthread_mutex_lock(&g_spy_mu);
    g_fail_next_pl = 1;
    pthread_mutex_unlock(&g_spy_mu);
    nvn_gpu_pipe p_oom = make_gfx_pipe(sh_vs, sh_s0u_s1u_pc32, 0, 0);
    CHECK(p_oom == NULL && g_poison_destroys == 0, "poison pipeline layout handle never destroyed on OOM failure");

    // Create remaining pipelines cleanly
    nvn_gpu_pipe p_s0u_s1b = make_gfx_pipe(sh_vs, sh_s0u_s1b, 0, 1);
    nvn_gpu_pipe p_s0u_s1u = make_gfx_pipe(sh_vs, sh_s0u_s1u, 0, 1);
    nvn_gpu_pipe p_s0u_s1u_pc32 = make_gfx_pipe(sh_vs, sh_s0u_s1u_pc32, 0, 1);
    nvn_gpu_pipe p_nods = make_gfx_pipe(sh_vs, sh_nods, 0, 1);
    nvn_gpu_pipe p_tbuf = make_gfx_pipe(sh_vs, sh_tbuf, 0, 1);
    nvn_gpu_pipe p_cs1 = NULL, p_cs2 = NULL, p_itbuf = NULL;
    {
        nvn_gpu_err err = {0};
        const nvn_gpu_stage_desc cs1 = {.sh = sh_cs1};
        const nvn_gpu_stage_desc cs2 = {.sh = sh_cs2};
        const nvn_gpu_stage_desc itb = {.sh = sh_itbuf};
        CHECK(OK(nvn_gpu_cpipe_get(&cs1, NVN_GPU_PIPE_SYNC, &p_cs1, &err)) && p_cs1, "cpipe 1: %s", err.why);
        CHECK(OK(nvn_gpu_cpipe_get(&cs2, NVN_GPU_PIPE_SYNC, &p_cs2, &err)) && p_cs2, "cpipe 2: %s", err.why);
        CHECK(OK(nvn_gpu_cpipe_get(&itb, NVN_GPU_PIPE_SYNC, &p_itbuf, &err)) && p_itbuf, "cpipe image_tbuf: %s", err.why);
    }
    if (!p_s0u_s1b || !p_s0u_s1u || !p_s0u_s1u_pc32 || !p_nods || !p_tbuf || !p_cs1 || !p_cs2 || !p_itbuf) goto done;
    if (!kill_switch)
        CHECK(fixture_pipe_layout(p_cs1) == fixture_pipe_layout(p_cs2), "compute pipelines share canonical pipeline layout");
    // Build-time immutable texel_binds classification (checked BEFORE any bind/draw/dispatch)
    CHECK(fixture_pipe_texel_binds(p_nods) == -1, "descriptor-free pipeline texel_binds published as -1");
    CHECK(fixture_pipe_texel_binds(p_a) == -1 && fixture_pipe_texel_binds(p_cs1) == -1,
          "ordinary gfx/compute pipelines texel_binds published as -1");
    CHECK(fixture_pipe_texel_binds(p_tbuf) == 1 && fixture_pipe_texel_binds(p_itbuf) == 1,
          "TBUF and IMAGE_TBUF pipelines texel_binds published as 1");

    // Buffers & render target
    enum { RT_W = 4, RT_H = 4, RT_BYTES = RT_W * RT_H * 4, DIRTY_SSBO_BYTES = 256 * 1024 };
    rt = make_tex(RT_W, RT_H, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER);
    ubo0 = make_buf(ubo_stride * 2, NVN_GPU_MEM_SHARED, NULL);
    ubo1 = make_buf(ubo_stride, NVN_GPU_MEM_SHARED, NULL);
    ssbo_in = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
    ssbo_cs = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
    ssbo_dirty = make_buf(DIRTY_SSBO_BYTES, NVN_GPU_MEM_SHARED, NULL);
    readback = make_buf(RT_BYTES * 8, NVN_GPU_MEM_SHARED, NULL);
    {
        nvn_gpu_err err = {0};
        if (rt) CHECK(OK(nvn_gpu_view_create(rt, NULL, &rt_view, &err)), "rt view: %s", err.why);
    }
    if (!rt || !rt_view || !ubo0 || !ubo1 || !ssbo_in || !ssbo_cs || !ssbo_dirty || !readback) goto done;

    // Slot 0 of ubo0 = RED (1,0,0,1), Slot 1 of ubo0 = GREEN (0,1,0,1)
    const float red4[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    const float green4[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    const float blue4[4] = {0.0f, 0.0f, 1.0f, 0.0f};
    const float half_g[4] = {0.0f, 0.5f, 0.0f, 0.0f};
    memcpy(buf_cpu(ubo0), red4, sizeof red4);
    memcpy(buf_cpu(ubo0) + ubo_stride, green4, sizeof green4);
    memcpy(buf_cpu(ubo1), blue4, sizeof blue4);
    memcpy(buf_cpu(ssbo_in), half_g, sizeof half_g);
    memset(buf_cpu(ssbo_cs), 0, 64);

    nvn_gpu_pass_desc pass = {.w = RT_W, .h = RT_H, .layers = 1, .ncolor = 1};
    pass.color[0] = (nvn_gpu_att){.view = rt_view, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
    const nvn_gpu_draw_args tri = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
    const float mul_one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float mul_half_r[4] = {0.5f, 1.0f, 1.0f, 1.0f};

    // ---------------------------------------------------------------- Cases 2 & 3: Shared-layout skip + modified dyn offset NOT skipped
    {
        spy_reset();
        nvn_gpu_cmd cmd = begin_cmd();
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_binding b_u0_0 = {.ent = 0, .cls = NVN_GPU_RES_UBO, .u.b = {.buf = ubo0, .off = 0, .len = 16}};
        nvn_gpu_binding b_u0_1 = {.ent = 0, .cls = NVN_GPU_RES_UBO, .u.b = {.buf = ubo0, .off = ubo_stride, .len = 16}};

        // Draw 1: p_a with ubo0@0 -> RED (255,0,0,255)
        nvn_gpu_set_pipe(cmd, p_a);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &b_u0_0, 1);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, mul_one, sizeof mul_one);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt, 0, 0, NULL, readback, 0 * RT_BYTES, RT_W * 4, RT_BYTES);

        // Draw 2: switch to p_b (same shared layout), same ubo0@0, push mul=(0.5,1,1,1) -> (128,0,0,255)
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_b);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &b_u0_0, 1);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, mul_half_r, sizeof mul_half_r);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt, 0, 0, NULL, readback, 1 * RT_BYTES, RT_W * 4, RT_BYTES);

        // Draw 3: switch back to p_a, modified dynamic offset ubo0@ubo_stride -> GREEN (0,255,0,255)
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_a);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &b_u0_1, 1);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, mul_one, sizeof mul_one);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt, 0, 0, NULL, readback, 2 * RT_BYTES, RT_W * 4, RT_BYTES);

        if (finish_cmd(cmd)) {
            struct bind_rec recs[16];
            const uint32_t nb = spy_snapshot(recs, 16);
            nvn_vk_playout_stats(st);
            printf("PLAYOUT case2_3 binds=%u skip=%llu dyn1=%u\n",
                   nb, (unsigned long long)st[5], nb >= 2 ? recs[nb - 1].dyn_offs[0] : 0u);
            if (!kill_switch) {
                CHECK(nb == 2 && st[5] >= 1, "shared-layout pipeline switch skipped redundant bind (nb=%u)", nb);
                int extra_dyn_zero = 1;
                for (uint32_t di = 1; di < recs[1].dyn_count && di < 16; di++) {
                    if (recs[1].dyn_offs[di] != 0) extra_dyn_zero = 0;
                }
                CHECK(recs[1].dyn_count >= 1 && recs[1].dyn_count <= 16 &&
                      recs[1].dyn_offs[0] == (uint32_t)ubo_stride && extra_dyn_zero,
                      "modified dynamic UBO offset re-emitted bind with new offset (dyn_count=%u off0=%u)",
                      recs[1].dyn_count, recs[1].dyn_offs[0]);
            } else {
                CHECK(nb == 3 && st[5] == 0, "kill-switch emitted all 3 binds (nb=%u)", nb);
            }
            CHECK(px_near(buf_cpu(readback) + 0 * RT_BYTES, 255, 0, 0, 255), "case2 draw1 RED");
            CHECK(px_near(buf_cpu(readback) + 1 * RT_BYTES, 128, 0, 0, 255), "case2 draw2 half-RED");
            CHECK(px_near(buf_cpu(readback) + 2 * RT_BYTES, 0, 255, 0, 255), "case3 dyn-offset GREEN");
        }
    }

    // ---------------------------------------------------------------- Cases 4 & 5: Vulkan §14.2.2 prefix compat + push mismatch full rebind
    {
        spy_reset();
        nvn_gpu_cmd cmd = begin_cmd();
        nvn_gpu_binding b_ab[2] = {
            {.ent = 0, .cls = NVN_GPU_RES_UBO,  .u.b = {.buf = ubo0, .off = 0, .len = 16}},
            {.ent = 1, .cls = NVN_GPU_RES_SSBO, .u.b = {.buf = ssbo_in, .off = 0, .len = 16}},
        };
        nvn_gpu_binding b_au[2] = {
            {.ent = 0, .cls = NVN_GPU_RES_UBO, .u.b = {.buf = ubo0, .off = 0, .len = 16}},
            {.ent = 1, .cls = NVN_GPU_RES_UBO, .u.b = {.buf = ubo1, .off = 0, .len = 16}},
        };
        const float pc32[8] = {0.5f, 1.0f, 1.0f, 1.0f, 0.0f, 0.5f, 0.0f, 0.0f};

        // Draw A: p_s0u_s1b (set0=UBO0 red*0.5, set1=SSBO green=0.5) -> (128,128,0,255)
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_s0u_s1b);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, b_ab, 2);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, mul_half_r, sizeof mul_half_r);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt, 0, 0, NULL, readback, 3 * RT_BYTES, RT_W * 4, RT_BYTES);

        // Draw B: p_s0u_s1u (same set0=UBO0, different set1=UBO1 blue=1.0, same 16B push) -> (128,0,255,255)
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_s0u_s1u);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, b_au, 2);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, mul_half_r, sizeof mul_half_r);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt, 0, 0, NULL, readback, 4 * RT_BYTES, RT_W * 4, RT_BYTES);

        // Draw C: p_s0u_s1u_pc32 (same set0 & set1 dsl, DIFFERENT 32B push!) -> (128,128,255,255)
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_s0u_s1u_pc32);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, b_au, 2);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, pc32, sizeof pc32);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt, 0, 0, NULL, readback, 5 * RT_BYTES, RT_W * 4, RT_BYTES);

        if (finish_cmd(cmd)) {
            struct bind_rec recs[16];
            const uint32_t nb = spy_snapshot(recs, 16);
            nvn_vk_playout_stats(st);
            printf("PLAYOUT case4_5 binds=%u b1=(%u,%u) b2=(%u,%u) pfx=%llu\n",
                   nb, nb >= 2 ? recs[1].first_set : 99u, nb >= 2 ? recs[1].set_count : 99u,
                   nb >= 3 ? recs[2].first_set : 99u, nb >= 3 ? recs[2].set_count : 99u,
                   (unsigned long long)st[6]);
            CHECK(nb == 3, "case4_5 emitted 3 binds (nb=%u)", nb);
            if (nb == 3) {
                CHECK(recs[0].first_set == 0 && recs[0].set_count == 2, "case4 initial bind sets 0..1");
                if (!kill_switch) {
                    CHECK(recs[1].first_set == 1 && recs[1].set_count == 1 && st[6] >= 1,
                          "prefix compatibility bound only suffix set 1 (first=%u cnt=%u)",
                          recs[1].first_set, recs[1].set_count);
                } else {
                    CHECK(recs[1].first_set == 0 && recs[1].set_count == 2 && st[6] == 0,
                          "kill-switch bound full range on layout switch");
                }
                CHECK(recs[2].first_set == 0 && recs[2].set_count == 2,
                      "push constant range mismatch broke compatibility and rebound from set 0 (first=%u cnt=%u)",
                      recs[2].first_set, recs[2].set_count);
            }
            CHECK(px_near(buf_cpu(readback) + 3 * RT_BYTES, 128, 128, 0, 255), "case4 drawA pixels");
            CHECK(px_near(buf_cpu(readback) + 4 * RT_BYTES, 128, 0, 255, 255), "case4 drawB prefix-preserved pixels");
            CHECK(px_near(buf_cpu(readback) + 5 * RT_BYTES, 128, 128, 255, 255), "case5 push-mismatch full-rebind pixels");
        }
    }

    // ---------------------------------------------------------------- Case 6: Graphics vs Compute bind-point isolation + bound-skip
    {
        spy_reset();
        nvn_gpu_cmd cmd = begin_cmd();
        nvn_gpu_binding b_u0 = {.ent = 0, .cls = NVN_GPU_RES_UBO, .u.b = {.buf = ubo0, .off = 0, .len = 16}};
        nvn_gpu_binding b_cs = {.ent = 0, .cls = NVN_GPU_RES_SSBO, .u.b = {.buf = ssbo_cs, .off = 0, .len = 16}};
        const uint32_t v1 = 0x11223344u, v2 = 0x55667788u;

        // Graphics draw 1
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_a);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &b_u0, 1);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, mul_one, sizeof mul_one);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);

        // Compute dispatch 1 (p_cs1) + Compute dispatch 2 (p_cs2, same shared layout & SSBO)
        nvn_gpu_set_pipe(cmd, p_cs1);
        nvn_gpu_bind(cmd, NVN_GPU_SH_CS, &b_cs, 1);
        nvn_gpu_push(cmd, NVN_GPU_SH_CS, 0, &v1, sizeof v1);
        nvn_gpu_dispatch(cmd, p_cs1, 1, 1, 1, NULL, 0);
        nvn_gpu_barrier(cmd, NVN_BARRIER_INVALIDATE_SHADER_BIT);
        nvn_gpu_set_pipe(cmd, p_cs2);
        nvn_gpu_bind(cmd, NVN_GPU_SH_CS, &b_cs, 1);
        nvn_gpu_push(cmd, NVN_GPU_SH_CS, 0, &v2, sizeof v2);
        nvn_gpu_dispatch(cmd, p_cs2, 1, 1, 1, NULL, 0);
        nvn_gpu_barrier(cmd, NVN_BARRIER_INVALIDATE_SHADER_BIT);

        // Graphics draw 2 (resume after compute: bound[0] untouched -> dset_memo returns same handle -> bound-skip skips bind!)
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_a);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &b_u0, 1);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, mul_one, sizeof mul_one);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt, 0, 0, NULL, readback, 6 * RT_BYTES, RT_W * 4, RT_BYTES);

        if (finish_cmd(cmd)) {
            struct bind_rec recs[16];
            const uint32_t nb = spy_snapshot(recs, 16);
            uint32_t gfx_b = 0, cs_b = 0;
            for (uint32_t i = 0; i < nb; i++) {
                if (recs[i].bp == VK_PIPELINE_BIND_POINT_GRAPHICS) gfx_b++;
                else if (recs[i].bp == VK_PIPELINE_BIND_POINT_COMPUTE) cs_b++;
            }
            printf("PLAYOUT case6 gfx_binds=%u cs_binds=%u\n", gfx_b, cs_b);
            if (!kill_switch) {
                CHECK(gfx_b == 1 && cs_b == 1,
                      "bound-skip preserved graphics across compute and deduplicated compute bind (gfx=%u cs=%u)",
                      gfx_b, cs_b);
            } else {
                CHECK(gfx_b == 2 && cs_b == 2, "kill-switch emitted both gfx and compute binds (gfx=%u cs=%u)", gfx_b, cs_b);
            }
            uint32_t got_cs = 0;
            memcpy(&got_cs, buf_cpu(ssbo_cs), sizeof got_cs);
            CHECK(got_cs == v2, "compute SSBO readback 0x%x == 0x%x", got_cs, v2);
            CHECK(px_near(buf_cpu(readback) + 6 * RT_BYTES, 255, 0, 0, 255), "case6 graphics resume RED");
        }
    }

    // ---------------------------------------------------------------- Case 7: CB begin/reset invalidation across two CBs
    {
        nvn_gpu_binding b_u0 = {.ent = 0, .cls = NVN_GPU_RES_UBO, .u.b = {.buf = ubo0, .off = 0, .len = 16}};
        for (int iter = 0; iter < 2; iter++) {
            spy_reset();
            nvn_gpu_cmd cmd = begin_cmd();
            nvn_gpu_pass_begin(cmd, &pass);
            nvn_gpu_set_pipe(cmd, p_a);
            nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &b_u0, 1);
            nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, mul_one, sizeof mul_one);
            nvn_gpu_draw(cmd, &tri);
            nvn_gpu_pass_end(cmd);
            nvn_gpu_copy_tex_buf(cmd, rt, 0, 0, NULL, readback, 7 * RT_BYTES, RT_W * 4, RT_BYTES);
            if (finish_cmd(cmd)) {
                struct bind_rec recs[8];
                const uint32_t nb = spy_snapshot(recs, 8);
                CHECK(nb == 1, "CB %d re-emitted descriptor set bind after cmd_begin (nb=%u)", iter, nb);
                CHECK(px_near(buf_cpu(readback) + 7 * RT_BYTES, 255, 0, 0, 255), "CB %d RED pixels", iter);
            }
        }
    }

    // ---------------------------------------------------------------- Case 8: Dirty-tracked compute auxiliary set preserves [0, N) user sets
    {
        memset(buf_cpu(ssbo_dirty), 0, 64);
        spy_reset();
        nvn_gpu_cmd cmd = begin_cmd();
        nvn_gpu_binding b_dirty = {
            .ent = 0, .cls = NVN_GPU_RES_SSBO,
            .u.b = {.buf = ssbo_dirty, .off = 0, .len = DIRTY_SSBO_BYTES,
                    .land_skip = 0, .land_bytes = DIRTY_SSBO_BYTES},
        };
        const uint32_t d1 = 0x12345678u, d2 = 0x9ABCDEF0u;
        nvn_gpu_set_pipe(cmd, p_cs1);
        nvn_gpu_bind(cmd, NVN_GPU_SH_CS, &b_dirty, 1);
        nvn_gpu_push(cmd, NVN_GPU_SH_CS, 0, &d1, sizeof d1);
        nvn_gpu_dispatch(cmd, p_cs1, 1, 1, 1, NULL, 0);
        nvn_gpu_barrier(cmd, NVN_BARRIER_INVALIDATE_SHADER_BIT);
        nvn_gpu_push(cmd, NVN_GPU_SH_CS, 0, &d2, sizeof d2);
        nvn_gpu_dispatch(cmd, p_cs1, 1, 1, 1, NULL, 0);
        nvn_gpu_barrier(cmd, NVN_BARRIER_INVALIDATE_SHADER_BIT);
        if (finish_cmd(cmd)) {
            struct bind_rec recs[16];
            const uint32_t nb = spy_snapshot(recs, 16);
            uint32_t user_b = 0, aux_b = 0;
            for (uint32_t i = 0; i < nb; i++) {
                if (recs[i].bp != VK_PIPELINE_BIND_POINT_COMPUTE) continue;
                if (recs[i].first_set == 0 && recs[i].set_count == 1) user_b++;
                else if (recs[i].first_set == 1 && recs[i].set_count == 1) aux_b++;
            }
            printf("PLAYOUT case8 dirty_cs user_binds=%u aux_binds=%u\n", user_b, aux_b);
            CHECK(user_b == 1 && aux_b == 2,
                  "dirty-tracked compute kept user set 0 across 2 dispatches (user=%u aux=%u)", user_b, aux_b);
            uint32_t got = 0;
            memcpy(&got, buf_cpu(ssbo_dirty), sizeof got);
            CHECK(got == d2, "dirty-tracked compute SSBO readback 0x%x == 0x%x", got, d2);
        }
    }

    // ---------------------------------------------------------------- Case 9: Internal tensor_kernel invalidates compute bound-desc cache
    {
        nvn_gpu_tex t_src = make_tex(8, 8, NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED);
        nvn_gpu_tex t_dst = make_tex(8, 8, NVN_FORMAT_RGBA16F, NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_STORAGE);
        nvn_gpu_buf t_src_up = make_buf(8 * 8 * 4, NVN_GPU_MEM_SHARED, NULL);
        nvn_gpu_view v_src = NULL, v_dst = NULL;
        nvn_gpu_err err = {0};
        if (t_src) CHECK(OK(nvn_gpu_view_create(t_src, NULL, &v_src, &err)), "case9 src view: %s", err.why);
        if (t_dst) CHECK(OK(nvn_gpu_view_create(t_dst, NULL, &v_dst, &err)), "case9 dst view: %s", err.why);
        if (t_src && t_dst && t_src_up && v_src && v_dst) {
            memset(buf_cpu(t_src_up), 0x80, 8 * 8 * 4);
            memset(buf_cpu(ssbo_cs), 0, 64);
            spy_reset();
            nvn_gpu_cmd cmd = begin_cmd();
            nvn_gpu_copy_buf_tex(cmd, t_src_up, 0, 8 * 4, 8 * 8 * 4, t_src, 0, 0, NULL);
            nvn_gpu_binding b_cs = {.ent = 0, .cls = NVN_GPU_RES_SSBO, .u.b = {.buf = ssbo_cs, .off = 0, .len = 64}};
            const uint32_t t1 = 0xCAFE0001u, t2 = 0xCAFE0002u;
            nvn_gpu_set_pipe(cmd, p_cs1);
            nvn_gpu_bind(cmd, NVN_GPU_SH_CS, &b_cs, 1);
            nvn_gpu_push(cmd, NVN_GPU_SH_CS, 0, &t1, sizeof t1);
            nvn_gpu_dispatch(cmd, p_cs1, 1, 1, 1, NULL, 0);
            nvn_gpu_barrier(cmd, NVN_BARRIER_INVALIDATE_SHADER_BIT);
            const int32_t sr[4] = {0, 0, 8, 8};
            nvn_gpu_tensor_domain(cmd, v_src, sr, v_dst, 1);
            nvn_gpu_set_pipe(cmd, p_cs1);
            nvn_gpu_bind(cmd, NVN_GPU_SH_CS, &b_cs, 1);
            nvn_gpu_push(cmd, NVN_GPU_SH_CS, 0, &t2, sizeof t2);
            nvn_gpu_dispatch(cmd, p_cs1, 1, 1, 1, NULL, 0);
            nvn_gpu_barrier(cmd, NVN_BARRIER_INVALIDATE_SHADER_BIT);
            if (finish_cmd(cmd)) {
                struct bind_rec recs[16];
                const uint32_t nb = spy_snapshot(recs, 16);
                const VkPipelineLayout cs1_pl = fixture_pipe_layout(p_cs1);
                uint32_t cs1_binds = 0, total_cs_binds = 0;
                for (uint32_t i = 0; i < nb; i++) {
                    if (recs[i].bp != VK_PIPELINE_BIND_POINT_COMPUTE) continue;
                    total_cs_binds++;
                    if (recs[i].layout == cs1_pl) cs1_binds++;
                }
                printf("PLAYOUT case9 tensor_kernel cs1_binds=%u total_cs_binds=%u\n", cs1_binds, total_cs_binds);
                CHECK(cs1_binds == 2 && total_cs_binds >= 3,
                      "tensor_domain invalidated compute bound descriptor cache (cs1_binds=%u total_cs=%u)",
                      cs1_binds, total_cs_binds);
                uint32_t got_cs = 0;
                memcpy(&got_cs, buf_cpu(ssbo_cs), sizeof got_cs);
                CHECK(got_cs == t2, "post-tensor_domain compute SSBO readback 0x%x == 0x%x", got_cs, t2);
            }
        }
        if (v_src) nvn_gpu_view_release(v_src);
        if (v_dst) nvn_gpu_view_release(v_dst);
        if (t_src_up) nvn_gpu_buf_release(t_src_up, NULL, NULL);
        if (t_src) nvn_gpu_tex_release(t_src);
        if (t_dst) nvn_gpu_tex_release(t_dst);
    }

done:
    if (rt_view) nvn_gpu_view_release(rt_view);
    if (rt) nvn_gpu_tex_release(rt);
    if (ubo0) nvn_gpu_buf_release(ubo0, NULL, NULL);
    if (ubo1) nvn_gpu_buf_release(ubo1, NULL, NULL);
    if (ssbo_in) nvn_gpu_buf_release(ssbo_in, NULL, NULL);
    if (ssbo_cs) nvn_gpu_buf_release(ssbo_cs, NULL, NULL);
    if (ssbo_dirty) nvn_gpu_buf_release(ssbo_dirty, NULL, NULL);
    if (readback) nvn_gpu_buf_release(readback, NULL, NULL);
    if (sh_vs) nvn_gpu_shader_release(sh_vs);
    if (sh_u0) nvn_gpu_shader_release(sh_u0);
    if (sh_s0u_s1b) nvn_gpu_shader_release(sh_s0u_s1b);
    if (sh_s0u_s1u) nvn_gpu_shader_release(sh_s0u_s1u);
    if (sh_s0u_s1u_pc32) nvn_gpu_shader_release(sh_s0u_s1u_pc32);
    if (sh_cs1) nvn_gpu_shader_release(sh_cs1);
    if (sh_cs2) nvn_gpu_shader_release(sh_cs2);
    if (sh_nods) nvn_gpu_shader_release(sh_nods);
    if (sh_tbuf) nvn_gpu_shader_release(sh_tbuf);
    if (sh_itbuf) nvn_gpu_shader_release(sh_itbuf);
    free(m_vs); free(m_u0); free(m_s0u_s1b); free(m_s0u_s1u); free(m_s0u_s1u_pc32); free(m_cs1); free(m_cs2);
    free(m_nods); free(m_tbuf); free(m_itbuf);
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) return 2;
    const char *shader_dir = argv[1];
    if (argc == 3) {
        if (strcmp(argv[2], "--off")) return 2;
        kill_switch = 1;
    }
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "create playout fixture device: %s\n", why);
        return 2;
    }
    g_desc.host_device = &g_dev;
    g_desc.app_label = "playout-dedup";
    if (!open_backend()) return 2;

    run_suite(shader_dir);

    const uint64_t recorded = nvn_vk_dbg_dq_recs();
    CHECK(getenv("S2A_TEST_NVK_DQ") ? recorded > 0 : recorded == 0, "DQ fixture reached expected recording path");
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close playout fixture: %s", err.why);

    uint64_t st[7] = {0};
    nvn_vk_playout_stats(st);
    printf("PLAYOUT final made=%llu gone=%llu live=%llu vk_create=%llu vk_destroy=%llu poison_destroy=%llu dq=%llu\n",
           (unsigned long long)st[2], (unsigned long long)st[3], (unsigned long long)st[4],
           (unsigned long long)g_pl_creates, (unsigned long long)g_pl_destroys,
           (unsigned long long)g_poison_destroys, (unsigned long long)recorded);
    CHECK(st[2] == st[3] && st[4] == 0, "playout lifecycle invariant made==gone && live==0");
    CHECK(g_pl_creates == g_pl_destroys && g_poison_destroys == 0,
          "all created VkPipelineLayouts destroyed cleanly with zero poison destroys");
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy playout fixture device");
    printf("playout dedup fixture failures=%d\n", g_fail);
    return g_fail ? 1 : 0;
}
