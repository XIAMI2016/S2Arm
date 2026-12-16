// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// VK_KHR_dynamic_rendering E2E Lavapipe + Khronos VVL + SyncVal test:
//   - --dynrender-on: multi-format PRE/FS GPL library reuse (RGBA8 / RGBA8_SRGB+D32F / RGBA16F+D32FS8),
//     in-pass masked clear (clear.inc), DrawTexture (draw_tex.inc), zero-attachment pass (noatt),
//     MSAA 4x + resolve, deferred pending_pass + partial area reopen, attachment feedback snapshot copy,
//     and inter-pass RAW dependency (tested under both nvk_pass_overlap=2 and nvk_pass_overlap=0).
//   - --dynrender-off: default (nvk_gpl_dynrender=0) legacy RenderPass zero regression.
//   - --no-gpl: !use_gpl stays off even if nvk_gpl_dynrender=1 is set in env.
//   - --neg-no-dep-barrier: skip pass_deps equivalent barrier under nvk_pass_overlap=0 -> SyncVal MUST fire.
//   - --neg-pre-viewmask: force PRE library viewMask=1 vs OUT viewMask=0 -> VVL MUST fire.
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#include "t_backend_vk.c"
#undef nvn_plat_flag
#undef main

static int g_flag_dynrender = -1; /* -1 = use production default (0) */
static int g_flag_no_gpl = 0;
static int g_flag_pass_overlap = -1; /* -1 = default, 0 = force overlap off */

int nvn_plat_flag(const char *name, int dflt) {
    // llvmpipe 缺省关闭阶段独立集，夹具显式覆盖 Turnip 的组合；空描述符仍走 nset=0。
    if (!strcmp(name, "nvk_gpl_stage_sets")) return 1;
    if (!strcmp(name, "nvk_gpl_dynrender")) return g_flag_dynrender >= 0 ? g_flag_dynrender : dflt;
    if (!strcmp(name, "nvk_pipe_gpl") && g_flag_no_gpl) return 0;
    if (!strcmp(name, "nvk_pass_overlap") && g_flag_pass_overlap >= 0) return g_flag_pass_overlap;
    return backend_fixture_flag(name, dflt);
}

extern int nvn_vk_gpl_stage_sets_on(void);
extern int nvn_vk_gpl_dynrender_on(void);
extern void nvn_gpu_vk_test_gpl_last_key(unsigned part, uint8_t out[32]);
extern void nvn_gpu_vk_test_gpl_part_stats(unsigned part, uint64_t out[6]);
extern void nvn_gpu_vk_test_skip_dynrender_dep_barriers(int skip);
extern void nvn_gpu_vk_test_gpl_pre_view_mask(uint32_t mask);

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

static nvn_gpu_tex make_tex_ex(uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage, uint32_t samples) {
    nvn_gpu_tex_desc td = {0};
    td.d.target = samples > 1 ? NVN_TEXTURE_TARGET_2D_MULTISAMPLE : NVN_TEXTURE_TARGET_2D;
    td.d.format = (int)fmt;
    td.d.width = (int)w;
    td.d.height = (int)h;
    td.d.depth = 1;
    td.d.levels = 1;
    td.d.samples = samples > 1 ? (int)samples : 0;
    td.usage = usage;
    nvn_gpu_tex t = NULL;
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_tex_create(&td, &t, &err)) && t != NULL, "create tex fmt=0x%x s=%u: %s", fmt, samples, err.why);
    return t;
}

static nvn_gpu_pipe make_pipe_fmt(nvn_gpu_shader vs, nvn_gpu_shader fs,
                                  uint32_t cfmt, uint32_t dfmt, uint32_t sfmt,
                                  uint32_t samples, int depth_test) {
    nvn_gpu_pipe_desc d;
    fill_gpipe_desc(&d, vs, fs, 0);
    d.cfmt[0] = cfmt;
    d.dfmt = dfmt;
    d.sfmt = sfmt;
    d.samples = samples > 1 ? samples : 1;
    if (depth_test & 1) {
        d.ds.dt = 1;
        d.ds.dw = 1;
        d.ds.df = 2; /* NVN/backend LESS (1=NEVER, 2=LESS, ..., 8=ALWAYS) */
    }
    if (depth_test & 2) {
        d.ds.st = 1;
        d.ds.sf_f = 1; /* NEVER -> rejects fragment via stencil */
        d.ds.sf_b = 1;
    }
    nvn_gpu_pipe p = NULL;
    nvn_gpu_err err = {0};
    nvn_gpu_rc r = nvn_gpu_pipe_get(&d, NVN_GPU_PIPE_SYNC, &p, &err);
    CHECK(OK(r) && p != NULL, "create pipe cfmt=0x%x dfmt=0x%x s=%u: %s", cfmt, dfmt, samples, err.why);
    return p;
}

static int px_near(const uint8_t *px, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return abs((int)px[0] - (int)r) <= 4 && abs((int)px[1] - (int)g) <= 4 &&
           abs((int)px[2] - (int)b) <= 4 && abs((int)px[3] - (int)a) <= 4;
}

static void run_main_suite(const char *shader_dir, const char *mode) {
    const int mode_on   = !strcmp(mode, "--dynrender-on") || !strcmp(mode, "--dynrender-on-no-overlap");
    const int mode_off  = !strcmp(mode, "--dynrender-off");
    const int mode_nogpl = !strcmp(mode, "--no-gpl");

    CHECK(nvn_vk_gpl_stage_sets_on() == !mode_nogpl, "stage sets must follow GPL availability (%s)", mode);
    CHECK(nvn_vk_gpl_dynrender_on() == (mode_on ? 1 : 0),
          "nvn_vk_gpl_dynrender_on=%d want=%d (%s)", nvn_vk_gpl_dynrender_on(), mode_on ? 1 : 0, mode);

    nvn_gpu_layout lay_vs = {.ent = NULL, .nent = 0, .push_off = 0, .push_bytes = 0};
    nvn_gpu_layout lay_fs_const = {.ent = NULL, .nent = 0, .push_off = 0, .push_bytes = 16};
    nvn_gpu_layout_ent ent_fs_tex[1] = {
        {.set = 0, .binding = 0, .cls = NVN_GPU_RES_TEX_SAMP, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_FS},
    };
    nvn_gpu_layout lay_fs_tex = {.ent = ent_fs_tex, .nent = 1, .push_off = 0, .push_bytes = 16};

    nvn_gpu_shader sh_vs = NULL, sh_fs_const = NULL, sh_fs_tex = NULL;
    void *m_vs = NULL, *m_fsc = NULL, *m_fst = NULL;
    if (!load_spv_shader(shader_dir, "tri.vert", NVN_GPU_SH_VS, &lay_vs, 1, &sh_vs, &m_vs) ||
        !load_spv_shader(shader_dir, "const.frag", NVN_GPU_SH_FS, &lay_fs_const, 2, &sh_fs_const, &m_fsc) ||
        !load_spv_shader(shader_dir, "sample.frag", NVN_GPU_SH_FS, &lay_fs_tex, 3, &sh_fs_tex, &m_fst))
        goto done;

    // 1. Multi-format PRE/FS GPL library reuse check (RGBA8 / RGBA8_SRGB+D32F / RGBA16F+D32FS8)
    nvn_gpu_pipe p_rgba8 = make_pipe_fmt(sh_vs, sh_fs_const, NVN_FORMAT_RGBA8, 0, 0, 1, 0);
    uint8_t pre_k0[32], fs_k0[32], out_k0[32];
    nvn_gpu_vk_test_gpl_last_key(1, pre_k0);
    nvn_gpu_vk_test_gpl_last_key(2, fs_k0);
    nvn_gpu_vk_test_gpl_last_key(3, out_k0);

    nvn_gpu_pipe p_srgb_d32 = make_pipe_fmt(sh_vs, sh_fs_const, NVN_FORMAT_RGBA8_SRGB, NVN_FORMAT_DEPTH32F, 0, 1, 0);
    uint8_t pre_k1[32], fs_k1[32], out_k1[32];
    nvn_gpu_vk_test_gpl_last_key(1, pre_k1);
    nvn_gpu_vk_test_gpl_last_key(2, fs_k1);
    nvn_gpu_vk_test_gpl_last_key(3, out_k1);

    nvn_gpu_pipe p_f16_d32s8 = make_pipe_fmt(sh_vs, sh_fs_const, NVN_FORMAT_RGBA16F,
                                             NVN_FORMAT_DEPTH32F_STENCIL8, NVN_FORMAT_DEPTH32F_STENCIL8, 1, 0);
    uint8_t pre_k2[32], fs_k2[32], out_k2[32];
    nvn_gpu_vk_test_gpl_last_key(1, pre_k2);
    nvn_gpu_vk_test_gpl_last_key(2, fs_k2);
    nvn_gpu_vk_test_gpl_last_key(3, out_k2);

    uint64_t pre_st[6] = {0}, fs_st[6] = {0}, out_st[6] = {0};
    nvn_gpu_vk_test_gpl_part_stats(1, pre_st);
    nvn_gpu_vk_test_gpl_part_stats(2, fs_st);
    nvn_gpu_vk_test_gpl_part_stats(3, out_st);

    if (mode_on) {
        CHECK(memcmp(pre_k0, pre_k1, 32) == 0 && memcmp(pre_k0, pre_k2, 32) == 0,
              "dynrender: PRE key identical across RGBA8 / SRGB+D32F / RGBA16F+D32FS8");
        CHECK(memcmp(fs_k0, fs_k1, 32) == 0 && memcmp(fs_k0, fs_k2, 32) == 0,
              "dynrender: FS key identical across RGBA8 / SRGB+D32F / RGBA16F+D32FS8");
        CHECK(memcmp(out_k0, out_k1, 32) != 0 && memcmp(out_k0, out_k2, 32) != 0,
              "dynrender: OUT key distinguishes formats");
        CHECK(pre_st[1] == 2 && pre_st[2] == 1, "dynrender: PRE hit=%llu miss=%llu (want 2/1)",
              (unsigned long long)pre_st[1], (unsigned long long)pre_st[2]);
        CHECK(fs_st[1] == 2 && fs_st[2] == 1, "dynrender: FS hit=%llu miss=%llu (want 2/1)",
              (unsigned long long)fs_st[1], (unsigned long long)fs_st[2]);
        CHECK(out_st[1] == 0 && out_st[2] == 3, "dynrender: OUT hit=%llu miss=%llu (want 0/3)",
              (unsigned long long)out_st[1], (unsigned long long)out_st[2]);
        printf("GPL_DYNRENDER_ON pre_hit=%llu pre_miss=%llu fs_hit=%llu fs_miss=%llu out_miss=%llu\n",
               (unsigned long long)pre_st[1], (unsigned long long)pre_st[2],
               (unsigned long long)fs_st[1], (unsigned long long)fs_st[2],
               (unsigned long long)out_st[2]);
    } else if (mode_off) {
        CHECK(memcmp(pre_k0, pre_k1, 32) != 0 && memcmp(fs_k0, fs_k1, 32) != 0,
              "dynrender OFF: legacy RenderPass PRE/FS keys differ across formats");
        CHECK(pre_st[1] == 0 && pre_st[2] == 3 && fs_st[1] == 0 && fs_st[2] == 3,
              "dynrender OFF: PRE/FS miss 3x across 3 formats");
        printf("GPL_DYNRENDER_OFF pre_miss=%llu fs_miss=%llu\n",
               (unsigned long long)pre_st[2], (unsigned long long)fs_st[2]);
    } else if (mode_nogpl) {
        CHECK(pre_st[0] == 0 && fs_st[0] == 0, "NO-GPL: GPL completely bypassed");
    }

    // Additional pipelines: depth-tested (D32F & cross-format RGBA16F+D32FS8 reuse), depth+stencil-tested (D32FS8),
    // MSAA 4x, zero-attachment, and textured
    nvn_gpu_pipe p_depth      = make_pipe_fmt(sh_vs, sh_fs_const, NVN_FORMAT_RGBA8, NVN_FORMAT_DEPTH32F, 0, 1, 1);
    uint8_t fs_kd0[32], fs_kd1[32];
    nvn_gpu_vk_test_gpl_last_key(2, fs_kd0);
    nvn_gpu_pipe p_depth_f16  = make_pipe_fmt(sh_vs, sh_fs_const, NVN_FORMAT_RGBA16F,
                                              NVN_FORMAT_DEPTH32F_STENCIL8, NVN_FORMAT_DEPTH32F_STENCIL8, 1, 1);
    nvn_gpu_vk_test_gpl_last_key(2, fs_kd1);
    if (mode_on) {
        CHECK(memcmp(fs_kd0, fs_kd1, 32) == 0,
              "dynrender: depth-tested FS key identical across RGBA8+D32F and RGBA16F+D32FS8");
    }
    nvn_gpu_pipe p_ds_s8   = make_pipe_fmt(sh_vs, sh_fs_const, NVN_FORMAT_RGBA8, NVN_FORMAT_DEPTH32F_STENCIL8, NVN_FORMAT_DEPTH32F_STENCIL8, 1, 3);
    nvn_gpu_pipe p_msaa    = make_pipe_fmt(sh_vs, sh_fs_const, NVN_FORMAT_RGBA8, 0, 0, 4, 0);
    nvn_gpu_pipe p_noatt   = make_pipe_fmt(sh_vs, sh_fs_const, 0, 0, 0, 1, 0);
    nvn_gpu_pipe p_tex     = make_pipe_fmt(sh_vs, sh_fs_tex, NVN_FORMAT_RGBA8, 0, 0, 1, 0);
    if (!p_rgba8 || !p_srgb_d32 || !p_f16_d32s8 || !p_depth || !p_depth_f16 || !p_ds_s8 || !p_msaa || !p_noatt || !p_tex) goto done;

    enum { W = 8, H = 8, RGBA_BYTES = W * H * 4 };
    nvn_gpu_tex rt_a   = make_tex_ex(W, H, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED, 1);
    nvn_gpu_tex rt_b   = make_tex_ex(W, H, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED, 1);
    nvn_gpu_tex rt_srgb = make_tex_ex(W, H, NVN_FORMAT_RGBA8_SRGB, NVN_GPU_TEX_RENDER, 1);
    nvn_gpu_tex rt_f16 = make_tex_ex(W, H, NVN_FORMAT_RGBA16F, NVN_GPU_TEX_RENDER, 1);
    nvn_gpu_tex rt_ms4 = make_tex_ex(W, H, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED, 4);
    nvn_gpu_tex d32    = make_tex_ex(W, H, NVN_FORMAT_DEPTH32F, NVN_GPU_TEX_RENDER, 1);
    nvn_gpu_tex d32s8  = make_tex_ex(W, H, NVN_FORMAT_DEPTH32F_STENCIL8, NVN_GPU_TEX_RENDER, 1);

    nvn_gpu_view v_a = make_view(rt_a), v_b = make_view(rt_b);
    nvn_gpu_view v_srgb = make_view(rt_srgb), v_f16 = make_view(rt_f16);
    nvn_gpu_view v_ms4 = make_view(rt_ms4), v_d32 = make_view(d32), v_d32s8 = make_view(d32s8);

    samp_par sp; memset(&sp, 0, sizeof sp);
    nvn_gpu_samp samp = NULL;
    nvn_gpu_err serr = {0};
    CHECK(OK(nvn_gpu_samp_create(&sp, &samp, &serr)), "samp create: %s", serr.why);

    nvn_gpu_buf rb = make_buf(RGBA_BYTES * 8, NVN_GPU_MEM_SHARED, NULL);
    const nvn_gpu_draw_args tri = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
    nvn_gpu_cmd cmd = begin_cmd();

    // Case A: RGBA8 clear + draw (0.8, 0.2, 0.4, 1.0) -> (204, 51, 102, 255)
    {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        pass.color[0] = (nvn_gpu_att){.view = v_a, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        const float col[4] = {0.8f, 0.2f, 0.4f, 1.0f};
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_rgba8);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, col, sizeof col);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 0 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    // Case B: Inter-pass RAW (sample rt_a in Pass 2 + add (0, 0.4, 0, 0) -> write rt_b = (204, 153, 102, 255))
    {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        pass.color[0] = (nvn_gpu_att){.view = v_b, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        const float add[4] = {0.0f, 0.4f, 0.0f, 0.0f};
        nvn_gpu_binding bf = {.ent = 0, .cls = NVN_GPU_RES_TEX_SAMP, .u.ts = {.view = v_a, .samp = samp}};
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_tex);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &bf, 1);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, add, sizeof add);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_b, 0, 0, NULL, rb, 1 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    // Case C: Deferred pending_pass (LOAD+STORE) + partial area expand/reopen + in-pass masked clear_rect (green=1.0 -> (204, 255, 102, 255))
    {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1, .area_x = 0, .area_y = 0, .area_w = 2, .area_h = 2};
        pass.color[0] = (nvn_gpu_att){.view = v_a, .load = NVN_GPU_LOAD_LOAD, .store = NVN_GPU_STORE_STORE};
        nvn_gpu_pass_begin(cmd, &pass);
        // Trigger masked clear over full 8x8 (expands pending partial area & exercises clear.inc dynrender pipeline!)
        nvn_gpu_clear clr = {0};
        clr.color = 0; clr.color_mask = 0x2; /* green only */
        clr.value.f[1] = 1.0f;
        clr.x = 0; clr.y = 0; clr.w = W; clr.h = H;
        nvn_gpu_clear_rect(cmd, &clr);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 2 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    // Case D: Attachment feedback (draw into rt_a while sampling rt_a -> snapshot copy + reopen!)
    // rt_a is (0.8, 1.0, 0.4), sample.frag outputs tex * 0.5 + add(0.1, 0.0, 0.2) -> (0.5, 0.5, 0.4) -> (128, 128, 102, 255)
    {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        pass.color[0] = (nvn_gpu_att){.view = v_a, .load = NVN_GPU_LOAD_LOAD, .store = NVN_GPU_STORE_STORE};
        const float add[4] = {-0.3f, -0.5f, 0.0f, 0.0f}; // (0.8-0.3, 1.0-0.5, 0.4) = (0.5, 0.5, 0.4) -> (128, 128, 102, 255)
        nvn_gpu_binding bf = {.ent = 0, .cls = NVN_GPU_RES_TEX_SAMP, .u.ts = {.view = v_a, .samp = samp}};
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_tex);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &bf, 1);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, add, sizeof add);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 3 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    // Case E: Depth test (clear depth=0.25, draw at z=0.5 fails -> keeps clear color (0.0, 0.6, 0.8, 1.0) = (0, 153, 204, 255))
    {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1, .clear_depth = 0.25f};
        pass.color[0] = (nvn_gpu_att){.view = v_b, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        pass.color[0].clear.f[0] = 0.0f; pass.color[0].clear.f[1] = 0.6f; pass.color[0].clear.f[2] = 0.8f; pass.color[0].clear.f[3] = 1.0f;
        pass.depth = (nvn_gpu_att){.view = v_d32, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        const float col[4] = {1.0f, 0.0f, 0.0f, 1.0f};
        nvn_gpu_dyn dyn;
        full_dyn(&dyn);
        dyn.nvp = 1; dyn.vp[0][2] = (float)W; dyn.vp[0][3] = (float)H;
        dyn.has_sc = 1; dyn.sc[2] = W; dyn.sc[3] = H;
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_depth);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, NULL, 0);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, col, sizeof col);
        nvn_gpu_draw(cmd, &tri); // tri.vert outputs z=0.5 > 0.25 -> rejected by LESS!
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_b, 0, 0, NULL, rb, 4 * RGBA_BYTES, W * 4, RGBA_BYTES);

        // Case E2: Stencil reject (clear depth=1.0 so depth LESS passes, stencil NEVER rejects -> keeps (0.2, 0.4, 0.8, 1.0) = (51, 102, 204, 255))
        nvn_gpu_pass_desc pass_s = {.w = W, .h = H, .layers = 1, .ncolor = 1, .clear_depth = 1.0f, .clear_stencil = 0};
        pass_s.color[0] = (nvn_gpu_att){.view = v_b, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        pass_s.color[0].clear.f[0] = 0.2f; pass_s.color[0].clear.f[1] = 0.4f; pass_s.color[0].clear.f[2] = 0.8f; pass_s.color[0].clear.f[3] = 1.0f;
        pass_s.depth = (nvn_gpu_att){.view = v_d32s8, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        pass_s.stencil = (nvn_gpu_att){.view = v_d32s8, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        nvn_gpu_pass_begin(cmd, &pass_s);
        nvn_gpu_set_pipe(cmd, p_ds_s8);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, NULL, 0);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, col, sizeof col);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_b, 0, 0, NULL, rb, 7 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    // Case F: MSAA 4x draw (0.2, 0.8, 0.6, 1.0) + blit_msaa_color resolve to rt_b -> (51, 204, 153, 255)
    {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        pass.color[0] = (nvn_gpu_att){.view = v_ms4, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        const float col[4] = {0.2f, 0.8f, 0.6f, 1.0f};
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_msaa);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, col, sizeof col);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        NVNcopyRegion reg = {0, 0, 0, W, H, 1};
        CHECK(nvn_gpu_blit_msaa_color(cmd, v_ms4, &reg, v_b, &reg) == 1, "msaa resolve");
        nvn_gpu_copy_tex_buf(cmd, rt_b, 0, 0, NULL, rb, 5 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    // Case G: SRGB + D32F and RGBA16F + D32FS8 and Zero-Attachment pass (noatt) + DrawTexture
    {
        nvn_gpu_pass_desc p1 = {.w = W, .h = H, .layers = 1, .ncolor = 1, .clear_depth = 1.0f};
        p1.color[0] = (nvn_gpu_att){.view = v_srgb, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        p1.depth = (nvn_gpu_att){.view = v_d32, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        const float c1[4] = {0.5f, 0.5f, 0.5f, 1.0f};
        nvn_gpu_pass_begin(cmd, &p1);
        nvn_gpu_set_pipe(cmd, p_srgb_d32);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, c1, sizeof c1);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);

        nvn_gpu_pass_desc p2 = {.w = W, .h = H, .layers = 1, .ncolor = 1, .clear_depth = 1.0f};
        p2.color[0] = (nvn_gpu_att){.view = v_f16, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        p2.depth = (nvn_gpu_att){.view = v_d32s8, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        p2.stencil = (nvn_gpu_att){.view = v_d32s8, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        nvn_gpu_pass_begin(cmd, &p2);
        nvn_gpu_set_pipe(cmd, p_depth_f16);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, NULL, 0);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, c1, sizeof c1);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_set_pipe(cmd, p_f16_d32s8);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, c1, sizeof c1);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);

        // Zero-attachment pass (noatt dummy R8_UNORM)
        nvn_gpu_pass_desc p0 = {.w = W, .h = H, .layers = 1, .ncolor = 0};
        nvn_gpu_pass_begin(cmd, &p0);
        nvn_gpu_set_pipe(cmd, p_noatt);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, c1, sizeof c1);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);

        // In-pass DrawTexture (copy rt_a (128,128,102,255) into rt_b via draw_tex.inc!)
        nvn_gpu_pass_desc p3 = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        p3.color[0] = (nvn_gpu_att){.view = v_b, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        nvn_gpu_pass_begin(cmd, &p3);
        nvn_gpu_draw_tex_desc dt = {0};
        dt.src = v_a; dt.samp = samp;
        dt.dst[0] = 0; dt.dst[1] = 0; dt.dst[2] = (float)W; dt.dst[3] = (float)H;
        dt.uv[0] = 0; dt.uv[1] = 0; dt.uv[2] = 1; dt.uv[3] = 1;
        dt.color_mask = 0xf;
        nvn_gpu_draw_tex(cmd, &dt);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_b, 0, 0, NULL, rb, 6 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    if (finish_cmd(cmd)) {
        const uint8_t *pa = buf_cpu(rb) + 0 * RGBA_BYTES;
        const uint8_t *pb = buf_cpu(rb) + 1 * RGBA_BYTES;
        const uint8_t *pc = buf_cpu(rb) + 2 * RGBA_BYTES;
        const uint8_t *pd = buf_cpu(rb) + 3 * RGBA_BYTES;
        const uint8_t *pe = buf_cpu(rb) + 4 * RGBA_BYTES;
        const uint8_t *pf = buf_cpu(rb) + 5 * RGBA_BYTES;
        const uint8_t *pg = buf_cpu(rb) + 6 * RGBA_BYTES;
        const uint8_t *pe2 = buf_cpu(rb) + 7 * RGBA_BYTES;
        CHECK(px_near(pa, 204,  51, 102, 255), "Case A RGBA8 got (%u,%u,%u,%u)", pa[0], pa[1], pa[2], pa[3]);
        CHECK(px_near(pb, 204, 153, 102, 255), "Case B RAW got (%u,%u,%u,%u)", pb[0], pb[1], pb[2], pb[3]);
        CHECK(px_near(pc, 204, 255, 102, 255), "Case C masked clear got (%u,%u,%u,%u)", pc[0], pc[1], pc[2], pc[3]);
        CHECK(px_near(pd, 128, 128, 102, 255), "Case D feedback got (%u,%u,%u,%u)", pd[0], pd[1], pd[2], pd[3]);
        CHECK(px_near(pe,   0, 153, 204, 255), "Case E depth reject got (%u,%u,%u,%u)", pe[0], pe[1], pe[2], pe[3]);
        CHECK(px_near(pe2, 51, 102, 204, 255), "Case E2 stencil reject got (%u,%u,%u,%u)", pe2[0], pe2[1], pe2[2], pe2[3]);
        CHECK(px_near(pf,  51, 204, 153, 255), "Case F MSAA4x got (%u,%u,%u,%u)", pf[0], pf[1], pf[2], pf[3]);
        CHECK(px_near(pg, 128, 128, 102, 255), "Case G DrawTexture got (%u,%u,%u,%u)", pg[0], pg[1], pg[2], pg[3]);
    }

    if (samp) nvn_gpu_samp_release(samp);
    if (v_a) nvn_gpu_view_release(v_a);
    if (v_b) nvn_gpu_view_release(v_b);
    if (v_srgb) nvn_gpu_view_release(v_srgb);
    if (v_f16) nvn_gpu_view_release(v_f16);
    if (v_ms4) nvn_gpu_view_release(v_ms4);
    if (v_d32) nvn_gpu_view_release(v_d32);
    if (v_d32s8) nvn_gpu_view_release(v_d32s8);
    if (rt_a) nvn_gpu_tex_release(rt_a);
    if (rt_b) nvn_gpu_tex_release(rt_b);
    if (rt_srgb) nvn_gpu_tex_release(rt_srgb);
    if (rt_f16) nvn_gpu_tex_release(rt_f16);
    if (rt_ms4) nvn_gpu_tex_release(rt_ms4);
    if (d32) nvn_gpu_tex_release(d32);
    if (d32s8) nvn_gpu_tex_release(d32s8);
    if (rb) nvn_gpu_buf_release(rb, NULL, NULL);

done:
    if (sh_vs) nvn_gpu_shader_release(sh_vs);
    if (sh_fs_const) nvn_gpu_shader_release(sh_fs_const);
    if (sh_fs_tex) nvn_gpu_shader_release(sh_fs_tex);
    free(m_vs); free(m_fsc); free(m_fst);
}

static void run_neg_no_dep_barrier(const char *shader_dir) {
    CHECK(nvn_vk_gpl_dynrender_on() == 1, "neg-no-dep-barrier requires dynrender=1");
    nvn_gpu_layout lay_vs = {.ent = NULL, .nent = 0};
    nvn_gpu_layout lay_fsc = {.ent = NULL, .nent = 0, .push_off = 0, .push_bytes = 16};
    nvn_gpu_layout_ent ent[1] = {
        {.set = 0, .binding = 0, .cls = NVN_GPU_RES_TEX_SAMP, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_FS},
    };
    nvn_gpu_layout lay_fst = {.ent = ent, .nent = 1, .push_off = 0, .push_bytes = 16};
    nvn_gpu_shader sh_vs = NULL, sh_fsc = NULL, sh_fst = NULL;
    void *m0 = NULL, *m1 = NULL, *m2 = NULL;
    if (!load_spv_shader(shader_dir, "tri.vert", NVN_GPU_SH_VS, &lay_vs, 1, &sh_vs, &m0) ||
        !load_spv_shader(shader_dir, "const.frag", NVN_GPU_SH_FS, &lay_fsc, 2, &sh_fsc, &m1) ||
        !load_spv_shader(shader_dir, "sample.frag", NVN_GPU_SH_FS, &lay_fst, 3, &sh_fst, &m2))
        return;
    nvn_gpu_pipe p0 = make_pipe_fmt(sh_vs, sh_fsc, NVN_FORMAT_RGBA8, 0, 0, 1, 0);
    nvn_gpu_pipe p1 = make_pipe_fmt(sh_vs, sh_fst, NVN_FORMAT_RGBA8, 0, 0, 1, 0);
    nvn_gpu_tex rt_a = make_tex_ex(4, 4, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED, 1);
    nvn_gpu_tex rt_b = make_tex_ex(4, 4, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER, 1);
    nvn_gpu_view v_a = make_view(rt_a), v_b = make_view(rt_b);
    samp_par sp; memset(&sp, 0, sizeof sp);
    nvn_gpu_samp samp = NULL; nvn_gpu_err serr = {0};
    nvn_gpu_samp_create(&sp, &samp, &serr);

    // Disable pass_deps equivalent barriers: Pass 1 writes rt_a, Pass 2 immediately samples rt_a -> SyncVal MUST flag RAW!
    nvn_gpu_vk_test_skip_dynrender_dep_barriers(1);
    const nvn_gpu_draw_args tri = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
    const float col[4] = {0.8f, 0.2f, 0.4f, 1.0f};
    const float zero[4] = {0, 0, 0, 0};
    nvn_gpu_cmd cmd = begin_cmd();
    nvn_gpu_pass_desc pass1 = {.w = 4, .h = 4, .layers = 1, .ncolor = 1};
    pass1.color[0] = (nvn_gpu_att){.view = v_a, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
    nvn_gpu_pass_begin(cmd, &pass1);
    nvn_gpu_set_pipe(cmd, p0);
    nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, col, sizeof col);
    nvn_gpu_draw(cmd, &tri);
    nvn_gpu_pass_end(cmd);

    nvn_gpu_pass_desc pass2 = {.w = 4, .h = 4, .layers = 1, .ncolor = 1};
    pass2.color[0] = (nvn_gpu_att){.view = v_b, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
    nvn_gpu_binding bf = {.ent = 0, .cls = NVN_GPU_RES_TEX_SAMP, .u.ts = {.view = v_a, .samp = samp}};
    nvn_gpu_pass_begin(cmd, &pass2);
    nvn_gpu_set_pipe(cmd, p1);
    nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &bf, 1);
    nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, zero, sizeof zero);
    nvn_gpu_draw(cmd, &tri);
    nvn_gpu_pass_end(cmd);
    finish_cmd(cmd);
    nvn_gpu_vk_test_skip_dynrender_dep_barriers(0);

    if (samp) nvn_gpu_samp_release(samp);
    if (v_a) nvn_gpu_view_release(v_a);
    if (v_b) nvn_gpu_view_release(v_b);
    if (rt_a) nvn_gpu_tex_release(rt_a);
    if (rt_b) nvn_gpu_tex_release(rt_b);
    if (sh_vs) nvn_gpu_shader_release(sh_vs);
    if (sh_fsc) nvn_gpu_shader_release(sh_fsc);
    if (sh_fst) nvn_gpu_shader_release(sh_fst);
    free(m0); free(m1); free(m2);
}

static void run_neg_pre_viewmask(const char *shader_dir) {
    CHECK(nvn_vk_gpl_dynrender_on() == 1, "neg-pre-viewmask requires dynrender=1");
    nvn_gpu_layout lay_vs = {.ent = NULL, .nent = 0};
    nvn_gpu_layout lay_fsc = {.ent = NULL, .nent = 0, .push_off = 0, .push_bytes = 16};
    nvn_gpu_shader sh_vs = NULL, sh_fsc = NULL;
    void *m0 = NULL, *m1 = NULL;
    if (!load_spv_shader(shader_dir, "tri.vert", NVN_GPU_SH_VS, &lay_vs, 1, &sh_vs, &m0) ||
        !load_spv_shader(shader_dir, "const.frag", NVN_GPU_SH_FS, &lay_fsc, 2, &sh_fsc, &m1))
        return;
    // Inject viewMask=1 on PRE library while OUT library has viewMask=0 -> VVL MUST emit validation error!
    nvn_gpu_vk_test_gpl_pre_view_mask(1u);
    (void)make_pipe_fmt(sh_vs, sh_fsc, NVN_FORMAT_RGBA8, 0, 0, 1, 0);
    nvn_gpu_vk_test_gpl_pre_view_mask(0u);
    if (sh_vs) nvn_gpu_shader_release(sh_vs);
    if (sh_fsc) nvn_gpu_shader_release(sh_fsc);
    free(m0); free(m1);
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const char *shader_dir = argv[1];
    const char *mode = argv[2];
    setenv("debug.s2a.nvk_gpl_eds", "0", 1);
    if (!strcmp(mode, "--dynrender-on")) {
        g_flag_dynrender = 1; g_flag_no_gpl = 0; g_flag_pass_overlap = -1;
        setenv("debug.s2a.nvk_gpl_dynrender", "1", 1);
    } else if (!strcmp(mode, "--dynrender-on-no-overlap")) {
        g_flag_dynrender = 1; g_flag_no_gpl = 0; g_flag_pass_overlap = 0;
        setenv("debug.s2a.nvk_gpl_dynrender", "1", 1);
    } else if (!strcmp(mode, "--dynrender-off")) {
        g_flag_dynrender = -1; g_flag_no_gpl = 0; g_flag_pass_overlap = -1;
        unsetenv("debug.s2a.nvk_gpl_dynrender");
    } else if (!strcmp(mode, "--no-gpl")) {
        g_flag_dynrender = 1; g_flag_no_gpl = 1; g_flag_pass_overlap = -1;
        setenv("debug.s2a.nvk_pipe_gpl", "0", 1);
        setenv("debug.s2a.nvk_gpl_dynrender", "1", 1);
    } else if (!strcmp(mode, "--neg-no-dep-barrier")) {
        g_flag_dynrender = 1; g_flag_no_gpl = 0; g_flag_pass_overlap = 0;
        setenv("debug.s2a.nvk_gpl_dynrender", "1", 1);
    } else if (!strcmp(mode, "--neg-pre-viewmask")) {
        g_flag_dynrender = 1; g_flag_no_gpl = 0; g_flag_pass_overlap = -1;
        setenv("debug.s2a.nvk_gpl_dynrender", "1", 1);
    } else {
        return 2;
    }

    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "create device failed: %s\n", why);
        return 2;
    }
    g_desc.host_device = &g_dev;
    g_desc.app_label = "gpl-dynrender";
    if (!open_backend()) return 2;

    if (!strcmp(mode, "--neg-no-dep-barrier")) run_neg_no_dep_barrier(shader_dir);
    else if (!strcmp(mode, "--neg-pre-viewmask")) run_neg_pre_viewmask(shader_dir);
    else run_main_suite(shader_dir, mode);

    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close backend: %s", err.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy device");
    printf("gpl-dynrender %s: failures=%d\n", mode, g_fail);
    return g_fail ? 1 : 0;
}
