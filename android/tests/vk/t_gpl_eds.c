// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// GPL EDS1/2/3 + dynamic rasterizationSamples + DS 6 dynamic states E2E Lavapipe + Khronos VVL + SyncVal test:
//   - --gpl-eds-on: nvk_gpl_dynrender=1 + nvk_gpl_eds=1
//     * VI key collapses across primitiveRestartEnable (static vertex input)
//     * PRE key collapses across cullMode / frontFace / polygonMode / depthBiasEnable / depthClampEnable /
//       clip_neg1 / formats / samples (pre_miss==1)
//     * FS key collapses across samples=1 vs 4 & formats & depth/stencil state (fs_miss==1)
//     * Pixel-exact runtime verification:
//       - Static vertex input layout A vs layout B
//       - CullMode + FrontFace (CCW visible vs CW culled)
//       - DepthClampEnable (z=2.0 clipped when 0 vs visible when 1)
//       - DepthClipNegativeOneToOne (z=-0.5 clipped when 0 vs visible when 1)
//       - MSAA 4x draw + resolve reusing the SAME PRE & FS libraries as 1x draws
//       - In-pass masked clear_rect (internal static pipeline bind) followed by EDS draw (es_reset re-emit)
//   - --driver-default: real llvmpipe ID, no overrides, legacy keys and pixels.
//   - --gpl-eds-off: explicit (nvk_gpl_eds=0) legacy behavior zero regression.
//   - --no-gpl: !use_gpl stays off even when nvk_gpl_eds=1 is requested.
//   - --neg-skip-cull: skip vkCmdSetCullModeEXT -> VVL MUST fire.
#define main backend_fixture_main
#include "t_backend_vk.c"
#undef main

extern int nvn_vk_gpl_dynrender_on(void);
extern int nvn_vk_gpl_eds_on(void);
extern void nvn_gpu_vk_test_gpl_last_key(unsigned part, uint8_t out[32]);
extern void nvn_gpu_vk_test_gpl_part_stats(unsigned part, uint64_t out[6]);
extern void nvn_gpu_vk_test_skip_eds_mask(uint32_t mask);
extern void nvn_gpu_vk_test_gpl_fs_omit_ds_ri(int omit);
extern void nvn_gpu_vk_test_gpl_fs_last_ri(uint32_t out_fmt[2]);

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
                           uint8_t key0, nvn_gpu_shader *out, void **mem) {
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
    src.layout = &empty;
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

struct pipe_cfg {
    int layout_b;       /* 0 = RGB32F + RGBA8 (stride 16), 1 = RGB32F + RGBA32F (stride 28) */
    uint8_t cull;       /* 0=NONE, 2=BACK */
    uint8_t front;      /* 0=CW, 1=CCW */
    uint8_t poly_mode;  /* NVN_POLYGON_MODE_FILL / LINE */
    uint8_t offset_en;  /* 0 or 4 */
    uint8_t depth_clamp;
    uint8_t clip_neg1;
    uint8_t prim_restart;
    uint8_t depth_test; /* bit0 = depth LESS, bit1 = stencil NEVER */
    uint32_t cfmt;
    uint32_t dfmt;
    uint32_t sfmt;
    uint32_t samples;
};

static nvn_gpu_pipe make_eds_pipe(nvn_gpu_shader vs, nvn_gpu_shader fs, const struct pipe_cfg *cfg) {
    nvn_gpu_pipe_desc d;
    fill_gpipe_desc(&d, vs, fs, cfg->dfmt);
    d.cfmt[0] = cfg->cfmt ? cfg->cfmt : NVN_FORMAT_RGBA8;
    d.dfmt = cfg->dfmt;
    d.sfmt = cfg->sfmt;
    d.samples = cfg->samples > 1 ? cfg->samples : 1;
    d.poly.cull = cfg->cull;
    d.poly.front = cfg->front;
    d.poly.mode = cfg->poly_mode ? cfg->poly_mode : NVN_POLYGON_MODE_FILL;
    d.poly.offset_en = cfg->offset_en;
    d.depth_clamp = cfg->depth_clamp;
    d.clip_neg1 = cfg->clip_neg1;
    d.prim_restart = cfg->prim_restart;
    if (cfg->depth_test & 1u) {
        d.ds.dt = 1; d.ds.dw = 1; d.ds.df = 2; /* LESS */
    }
    if (cfg->depth_test & 2u) {
        d.ds.st = 1; d.ds.sf_f = 1; d.ds.sf_b = 1; /* NEVER */
    }

    memset(d.attr, 0, sizeof d.attr);
    memset(d.stream, 0, sizeof d.stream);
    d.attr[0].fmt = NVN_FORMAT_RGB32F; d.attr[0].offset = 0;  d.attr[0].stream = 0;
    if (!cfg->layout_b) {
        d.attr[1].fmt = NVN_FORMAT_RGBA8;   d.attr[1].offset = 12; d.attr[1].stream = 0;
        d.stream[0].stride = 16;
    } else {
        d.attr[1].fmt = NVN_FORMAT_RGBA32F; d.attr[1].offset = 12; d.attr[1].stream = 0;
        d.stream[0].stride = 28;
    }
    nvn_gpu_pipe p = NULL;
    nvn_gpu_err err = {0};
    nvn_gpu_rc r = nvn_gpu_pipe_get(&d, NVN_GPU_PIPE_SYNC, &p, &err);
    CHECK(OK(r) && p != NULL, "create eds pipe (lay=%d cull=%u front=%u dc=%u cn1=%u s=%u): %s",
          cfg->layout_b, cfg->cull, cfg->front, cfg->depth_clamp, cfg->clip_neg1, cfg->samples, err.why);
    return p;
}

static void make_dyn_for_cfg(nvn_gpu_dyn *dyn, uint32_t w, uint32_t h, const struct pipe_cfg *cfg) {
    full_dyn(dyn);
    dyn->nvp = 1;
    dyn->vp[0][2] = (float)w;
    dyn->vp[0][3] = (float)h;
    dyn->has_sc = 1;
    dyn->sc[2] = (int32_t)w;
    dyn->sc[3] = (int32_t)h;
    dyn->origin_ll = 1;
    dyn->depth_clamp = cfg->depth_clamp;
    dyn->poly.cull = cfg->cull;
    dyn->poly.front = cfg->front;
    dyn->poly.mode = cfg->poly_mode ? cfg->poly_mode : NVN_POLYGON_MODE_FILL;
    dyn->poly.offset_en = cfg->offset_en;
}

static int px_near(const uint8_t *px, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return abs((int)px[0] - (int)r) <= 4 && abs((int)px[1] - (int)g) <= 4 &&
           abs((int)px[2] - (int)b) <= 4 && abs((int)px[3] - (int)a) <= 4;
}

struct vtx_a { float x, y, z; uint8_t r, g, b, a; };        /* 16 bytes */
struct vtx_b { float x, y, z; float r, g, b, a; };          /* 28 bytes */

static nvn_gpu_buf make_vb_a(float z, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const struct vtx_a v[3] = {
        {-1.0f, -1.0f, z, r, g, b, a},
        { 3.0f, -1.0f, z, r, g, b, a},
        {-1.0f,  3.0f, z, r, g, b, a},
    };
    return make_buf(sizeof v, NVN_GPU_MEM_SHARED, v);
}

static nvn_gpu_buf make_vb_b(float z, float r, float g, float b, float a) {
    const struct vtx_b v[3] = {
        {-1.0f, -1.0f, z, r, g, b, a},
        { 3.0f, -1.0f, z, r, g, b, a},
        {-1.0f,  3.0f, z, r, g, b, a},
    };
    return make_buf(sizeof v, NVN_GPU_MEM_SHARED, v);
}

static const struct pipe_cfg cfg_base = { .layout_b = 0, .cull = 0, .front = 1, .poly_mode = NVN_POLYGON_MODE_FILL, .samples = 1 };

static void check_gpl_fs_ds_ri(const char *tag) {
    uint64_t fs_st[6] = {0};
    uint32_t fs_ri[2] = {0};
    nvn_gpu_vk_test_gpl_part_stats(2, fs_st);
    nvn_gpu_vk_test_gpl_fs_last_ri(fs_ri);
    // 两档各在新进程中建第一条管线。未走 GPL_FS 时，初始的零快照不能算漏挂。
    CHECK(fs_st[0] == 1 && fs_st[1] == 0 && fs_st[2] == 1,
          "%s: expected one fresh GPL_FS build (lookup=%llu hit=%llu miss=%llu)", tag,
          (unsigned long long)fs_st[0], (unsigned long long)fs_st[1], (unsigned long long)fs_st[2]);
    CHECK(fs_ri[0] != 0 && fs_ri[1] != 0 && fs_ri[0] == fs_ri[1],
          "%s: GPL_FS missing DS part_ri (depth=%u stencil=%u)", tag, fs_ri[0], fs_ri[1]);
}

static void run_main_suite(const char *shader_dir, const char *mode) {
    const int mode_on    = !strcmp(mode, "--gpl-eds-on");
    const int mode_off   = !strcmp(mode, "--gpl-eds-off") || !strcmp(mode, "--driver-default");
    const int mode_nogpl = !strcmp(mode, "--no-gpl");

    CHECK(nvn_vk_gpl_eds_on() == (mode_on ? 1 : 0),
          "nvn_vk_gpl_eds_on=%d want=%d (%s)", nvn_vk_gpl_eds_on(), mode_on ? 1 : 0, mode);
    CHECK(nvn_vk_gpl_dynrender_on() == mode_on, "dynrender=%d want=%d (%s)", nvn_vk_gpl_dynrender_on(), mode_on, mode);

    nvn_gpu_shader sh_vs = NULL, sh_fs = NULL;
    void *m_vs = NULL, *m_fs = NULL;
    if (!load_spv_shader(shader_dir, "vattr.vert", NVN_GPU_SH_VS, 1, &sh_vs, &m_vs) ||
        !load_spv_shader(shader_dir, "vcol.frag",  NVN_GPU_SH_FS, 2, &sh_fs, &m_fs))
        goto done;

    // 7 pipelines sharing ONE VS + ONE FS, varying VI (layout A/B, prim_restart),
    // PRE (cull, frontFace, polyMode, offset_en, depthClamp, clip_neg1), and MSAA/format (samples=1 vs 4, RGBA8 vs RGBA8_SRGB)
    const struct pipe_cfg cfg_layb = { .layout_b = 1, .cull = 0, .front = 1, .poly_mode = NVN_POLYGON_MODE_FILL, .prim_restart = 1, .samples = 1 };
    const struct pipe_cfg cfg_cull_vis = { .layout_b = 0, .cull = 2, .front = 1, .poly_mode = NVN_POLYGON_MODE_FILL, .offset_en = 4, .samples = 1 };
    const struct pipe_cfg cfg_cull_hid = { .layout_b = 0, .cull = 2, .front = 0, .poly_mode = NVN_POLYGON_MODE_FILL, .samples = 1 };
    const struct pipe_cfg cfg_dclamp   = { .layout_b = 0, .cull = 0, .front = 1, .poly_mode = NVN_POLYGON_MODE_FILL, .depth_clamp = 1, .samples = 1 };
    const struct pipe_cfg cfg_clipn1   = { .layout_b = 0, .cull = 0, .front = 1, .poly_mode = NVN_POLYGON_MODE_FILL, .clip_neg1 = 1, .samples = 1 };
    const struct pipe_cfg cfg_msaa4    = { .layout_b = 1, .cull = 2, .front = 1, .poly_mode = NVN_POLYGON_MODE_FILL, .samples = 4 };
    const struct pipe_cfg cfg_line     = { .layout_b = 0, .cull = 0, .front = 1, .poly_mode = NVN_POLYGON_MODE_LINE, .cfmt = NVN_FORMAT_RGBA8_SRGB, .samples = 1 };
    const struct pipe_cfg cfg_depth    = { .layout_b = 0, .cull = 0, .front = 1, .poly_mode = NVN_POLYGON_MODE_FILL, .depth_test = 1, .dfmt = NVN_FORMAT_DEPTH32F, .samples = 1 };
    const struct pipe_cfg cfg_stencil  = { .layout_b = 0, .cull = 0, .front = 1, .poly_mode = NVN_POLYGON_MODE_FILL, .depth_test = 3, .dfmt = NVN_FORMAT_DEPTH32F_STENCIL8, .sfmt = NVN_FORMAT_DEPTH32F_STENCIL8, .samples = 1 };

    nvn_gpu_pipe p_base     = make_eds_pipe(sh_vs, sh_fs, &cfg_base);
    uint8_t vi_k0[32], pre_k0[32], fs_k0[32];
    nvn_gpu_vk_test_gpl_last_key(0, vi_k0);
    nvn_gpu_vk_test_gpl_last_key(1, pre_k0);
    nvn_gpu_vk_test_gpl_last_key(2, fs_k0);
    if (mode_on) check_gpl_fs_ds_ri("GPL EDS DS");

    nvn_gpu_pipe p_layb     = make_eds_pipe(sh_vs, sh_fs, &cfg_layb);
    uint8_t vi_klayb[32];
    nvn_gpu_vk_test_gpl_last_key(0, vi_klayb);
    nvn_gpu_pipe p_cull_vis = make_eds_pipe(sh_vs, sh_fs, &cfg_cull_vis);
    nvn_gpu_pipe p_cull_hid = make_eds_pipe(sh_vs, sh_fs, &cfg_cull_hid);
    nvn_gpu_pipe p_dclamp   = make_eds_pipe(sh_vs, sh_fs, &cfg_dclamp);
    nvn_gpu_pipe p_clipn1   = make_eds_pipe(sh_vs, sh_fs, &cfg_clipn1);
    nvn_gpu_pipe p_msaa4    = make_eds_pipe(sh_vs, sh_fs, &cfg_msaa4);
    nvn_gpu_pipe p_line     = make_eds_pipe(sh_vs, sh_fs, &cfg_line);
    nvn_gpu_pipe p_depth    = make_eds_pipe(sh_vs, sh_fs, &cfg_depth);
    nvn_gpu_pipe p_stencil  = make_eds_pipe(sh_vs, sh_fs, &cfg_stencil);
    uint8_t vi_km[32], pre_km[32], fs_km[32];
    nvn_gpu_vk_test_gpl_last_key(0, vi_km);
    nvn_gpu_vk_test_gpl_last_key(1, pre_km);
    nvn_gpu_vk_test_gpl_last_key(2, fs_km);
    if (!p_base || !p_layb || !p_cull_vis || !p_cull_hid || !p_dclamp || !p_clipn1 || !p_msaa4 || !p_line || !p_depth || !p_stencil) goto done;

    uint64_t vi_st[6] = {0}, pre_st[6] = {0}, fs_st[6] = {0};
    nvn_gpu_vk_test_gpl_part_stats(0, vi_st);
    nvn_gpu_vk_test_gpl_part_stats(1, pre_st);
    nvn_gpu_vk_test_gpl_part_stats(2, fs_st);

    if (mode_on) {
        CHECK(memcmp(vi_k0, vi_klayb, 32) != 0 && memcmp(vi_k0, vi_km, 32) == 0,
              "GPL EDS EDS: VI splits layout A vs B while sharing same layout");
        CHECK(vi_st[2] == 2 && vi_st[1] == 8, "GPL EDS EDS: VI hit=%llu miss=%llu (want 8/2, prim_restart collapsed)",
              (unsigned long long)vi_st[1], (unsigned long long)vi_st[2]);
        CHECK(memcmp(pre_k0, pre_km, 32) == 0, "GPL EDS+dynrender: PRE key identical across cull/front/poly/bias/clamp/clip_neg1/samples=1vs4");
        CHECK(memcmp(fs_k0, fs_km, 32) == 0, "GPL EDS+dynrender: FS key identical across samples=1 vs 4, formats, AND depth/stencil states");
        CHECK(pre_st[2] == 1 && pre_st[1] == 9, "GPL EDS: PRE hit=%llu miss=%llu (want 9/1)",
              (unsigned long long)pre_st[1], (unsigned long long)pre_st[2]);
        CHECK(fs_st[2] == 1 && fs_st[1] == 9, "GPL EDS DS: FS hit=%llu miss=%llu (want 9/1)",
              (unsigned long long)fs_st[1], (unsigned long long)fs_st[2]);
        printf("GPL_EDS_ON vi=%llu/%llu pre=%llu/%llu fs=%llu/%llu\n",
               (unsigned long long)vi_st[1], (unsigned long long)vi_st[2],
               (unsigned long long)pre_st[1], (unsigned long long)pre_st[2],
               (unsigned long long)fs_st[1], (unsigned long long)fs_st[2]);
    } else if (mode_off) {
        CHECK(vi_st[2] >= 2 && pre_st[2] >= 8 && fs_st[2] >= 5,
              "GPL EDS OFF: legacy keys differentiate (vi_miss=%llu pre_miss=%llu fs_miss=%llu)",
              (unsigned long long)vi_st[2], (unsigned long long)pre_st[2], (unsigned long long)fs_st[2]);
        printf("GPL_EDS_OFF vi_miss=%llu pre_miss=%llu fs_miss=%llu\n",
               (unsigned long long)vi_st[2], (unsigned long long)pre_st[2], (unsigned long long)fs_st[2]);
    } else if (mode_nogpl) {
        CHECK(vi_st[0] == 0 && pre_st[0] == 0 && fs_st[0] == 0, "NO-GPL: GPL completely bypassed");
    }

    enum { W = 8, H = 8, RGBA_BYTES = W * H * 4 };
    nvn_gpu_tex rt_a   = make_tex_ex(W, H, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED, 1);
    nvn_gpu_tex rt_ms4 = make_tex_ex(W, H, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED, 4);
    nvn_gpu_tex d32    = make_tex_ex(W, H, NVN_FORMAT_DEPTH32F, NVN_GPU_TEX_RENDER, 1);
    nvn_gpu_tex d32s8  = make_tex_ex(W, H, NVN_FORMAT_DEPTH32F_STENCIL8, NVN_GPU_TEX_RENDER, 1);
    nvn_gpu_view v_a = make_view(rt_a), v_ms4 = make_view(rt_ms4), v_d32 = make_view(d32), v_d32s8 = make_view(d32s8);

    nvn_gpu_buf vb_a_red   = make_vb_a(0.5f, 204,  51, 102, 255);
    nvn_gpu_buf vb_b_green = make_vb_b(0.5f, 0.2f, 0.8f, 0.4f, 1.0f); /* (51, 204, 102, 255) */
    nvn_gpu_buf vb_a_z2    = make_vb_a(2.0f, 255, 204,   0, 255);
    nvn_gpu_buf vb_a_zn05  = make_vb_a(-0.5f,  0, 153, 255, 255);
    nvn_gpu_buf vb_b_blue  = make_vb_b(0.5f, 0.1f, 0.3f, 0.9f, 1.0f); /* (26, 77, 230, 255) */
    nvn_gpu_buf rb = make_buf(RGBA_BYTES * 10, NVN_GPU_MEM_SHARED, NULL);
    const nvn_gpu_draw_args tri = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
    nvn_gpu_dyn dyn;

    nvn_gpu_cmd cmd = begin_cmd();

    // Case 0: static VI layout A (RGBA8 vertex color, stride 16) -> (204, 51, 102, 255)
    // Case 1: static VI layout B (RGBA32F vertex color, stride 28) in SAME pass -> (51, 204, 102, 255)
    {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        pass.color[0] = (nvn_gpu_att){.view = v_a, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_base);
        make_dyn_for_cfg(&dyn, W, H, &cfg_base);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_set_vbuf(cmd, 0, vb_a_red, 0);
        nvn_gpu_draw(cmd, &tri);
        /* Repeat draw with SAME pipe to exercise eds_last_pipe fast-path! */
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 0 * RGBA_BYTES, W * 4, RGBA_BYTES);

        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_layb);
        make_dyn_for_cfg(&dyn, W, H, &cfg_layb);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_set_vbuf(cmd, 0, vb_b_green, 0);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 1 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    // Case 2: Cull + FrontFace in SAME pass: draw CCW visible (red), then CW culled (must NOT overwrite with green!)
    // Also proves vkCmdSetCullModeEXT + vkCmdSetFrontFaceEXT + vkCmdSetDepthBiasEnableEXT work.
    {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        pass.color[0] = (nvn_gpu_att){.view = v_a, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        pass.color[0].clear.f[0] = 0.0f; pass.color[0].clear.f[1] = 0.0f; pass.color[0].clear.f[2] = 0.0f; pass.color[0].clear.f[3] = 1.0f;
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_cull_vis);
        make_dyn_for_cfg(&dyn, W, H, &cfg_cull_vis);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_set_vbuf(cmd, 0, vb_a_red, 0);
        nvn_gpu_draw(cmd, &tri);

        nvn_gpu_set_pipe(cmd, p_cull_hid);
        make_dyn_for_cfg(&dyn, W, H, &cfg_cull_hid);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_set_vbuf(cmd, 0, vb_a_z2, 0); /* would overwrite if not culled */
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 2 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    // Case 3 (z=2.0, depth_clamp=0 -> clipped, keeps clear (10,20,30)) vs
    // Case 4 (z=2.0, depth_clamp=1 -> clamped, draws yellow (255,204,0))
    {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        pass.color[0] = (nvn_gpu_att){.view = v_a, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        pass.color[0].clear.f[0] = 10.0f/255.0f; pass.color[0].clear.f[1] = 20.0f/255.0f; pass.color[0].clear.f[2] = 30.0f/255.0f; pass.color[0].clear.f[3] = 1.0f;
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_base);
        make_dyn_for_cfg(&dyn, W, H, &cfg_base);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_set_vbuf(cmd, 0, vb_a_z2, 0);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 3 * RGBA_BYTES, W * 4, RGBA_BYTES);

        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_dclamp);
        make_dyn_for_cfg(&dyn, W, H, &cfg_dclamp);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_set_vbuf(cmd, 0, vb_a_z2, 0);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 4 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    // Case 5 (z=-0.5, clip_neg1=0 -> clipped, keeps clear (10,20,30)) vs
    // Case 6 (z=-0.5, clip_neg1=1 -> visible, draws cyan (0,153,255))
    // Plus interleaved in-pass masked clear_rect -> subsequent EDS draw (proves es_reset re-emit!)
    {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        pass.color[0] = (nvn_gpu_att){.view = v_a, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        pass.color[0].clear.f[0] = 10.0f/255.0f; pass.color[0].clear.f[1] = 20.0f/255.0f; pass.color[0].clear.f[2] = 30.0f/255.0f; pass.color[0].clear.f[3] = 1.0f;
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_base);
        make_dyn_for_cfg(&dyn, W, H, &cfg_base);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_set_vbuf(cmd, 0, vb_a_zn05, 0);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 5 * RGBA_BYTES, W * 4, RGBA_BYTES);

        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_clear clr = {0};
        clr.color = 0; clr.color_mask = 0x2; /* masked clear binds internal static pipeline & calls es_reset */
        clr.value.f[1] = 1.0f;
        clr.x = 0; clr.y = 0; clr.w = W; clr.h = H;
        nvn_gpu_clear_rect(cmd, &clr);
        nvn_gpu_set_pipe(cmd, p_clipn1);
        make_dyn_for_cfg(&dyn, W, H, &cfg_clipn1);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_set_vbuf(cmd, 0, vb_a_zn05, 0);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 6 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    // Case 7: MSAA 4x draw using layout B + dynamic RASTERIZATION_SAMPLES_EXT + resolve -> (26, 77, 230, 255)
    {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        pass.color[0] = (nvn_gpu_att){.view = v_ms4, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_set_pipe(cmd, p_msaa4);
        make_dyn_for_cfg(&dyn, W, H, &cfg_msaa4);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_set_vbuf(cmd, 0, vb_b_blue, 0);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        NVNcopyRegion reg = {0, 0, 0, W, H, 1};
        CHECK(nvn_gpu_blit_msaa_color(cmd, v_ms4, &reg, v_a, &reg) == 1, "msaa4 resolve");
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 7 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    // Case 8 (EDS1 DS): Dynamic depth-test LESS reject reusing color-only GPL_FS (z=0.5 > clear_depth=0.25 -> keeps (15,25,35,255))
    // Case 9 (EDS1 DS): Dynamic stencil-test NEVER reject reusing color-only GPL_FS (z=0.5 < 1.0, stencil NEVER -> keeps (45,55,65,255))
    {
        nvn_gpu_pass_desc pd = {.w = W, .h = H, .layers = 1, .ncolor = 1, .clear_depth = 0.25f};
        pd.color[0] = (nvn_gpu_att){.view = v_a, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        pd.color[0].clear.f[0] = 15.0f/255.0f; pd.color[0].clear.f[1] = 25.0f/255.0f; pd.color[0].clear.f[2] = 35.0f/255.0f; pd.color[0].clear.f[3] = 1.0f;
        pd.depth = (nvn_gpu_att){.view = v_d32, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        nvn_gpu_pass_begin(cmd, &pd);
        nvn_gpu_set_pipe(cmd, p_depth);
        make_dyn_for_cfg(&dyn, W, H, &cfg_depth);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_set_vbuf(cmd, 0, vb_a_red, 0);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 8 * RGBA_BYTES, W * 4, RGBA_BYTES);

        nvn_gpu_pass_desc ps = {.w = W, .h = H, .layers = 1, .ncolor = 1, .clear_depth = 1.0f, .clear_stencil = 0};
        ps.color[0] = (nvn_gpu_att){.view = v_a, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        ps.color[0].clear.f[0] = 45.0f/255.0f; ps.color[0].clear.f[1] = 55.0f/255.0f; ps.color[0].clear.f[2] = 65.0f/255.0f; ps.color[0].clear.f[3] = 1.0f;
        ps.depth = (nvn_gpu_att){.view = v_d32s8, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        ps.stencil = (nvn_gpu_att){.view = v_d32s8, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        nvn_gpu_pass_begin(cmd, &ps);
        nvn_gpu_set_pipe(cmd, p_stencil);
        make_dyn_for_cfg(&dyn, W, H, &cfg_stencil);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_set_vbuf(cmd, 0, vb_a_red, 0);
        nvn_gpu_draw(cmd, &tri);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, rt_a, 0, 0, NULL, rb, 9 * RGBA_BYTES, W * 4, RGBA_BYTES);
    }

    if (finish_cmd(cmd)) {
        const uint8_t *p0 = buf_cpu(rb) + 0 * RGBA_BYTES;
        const uint8_t *p1 = buf_cpu(rb) + 1 * RGBA_BYTES;
        const uint8_t *p2 = buf_cpu(rb) + 2 * RGBA_BYTES;
        const uint8_t *p3 = buf_cpu(rb) + 3 * RGBA_BYTES;
        const uint8_t *p4 = buf_cpu(rb) + 4 * RGBA_BYTES;
        const uint8_t *p5 = buf_cpu(rb) + 5 * RGBA_BYTES;
        const uint8_t *p6 = buf_cpu(rb) + 6 * RGBA_BYTES;
        const uint8_t *p7 = buf_cpu(rb) + 7 * RGBA_BYTES;
        const uint8_t *p8 = buf_cpu(rb) + 8 * RGBA_BYTES;
        const uint8_t *p9 = buf_cpu(rb) + 9 * RGBA_BYTES;
        CHECK(px_near(p0, 204,  51, 102, 255), "Case 0 static-VI layA got (%u,%u,%u,%u)", p0[0], p0[1], p0[2], p0[3]);
        CHECK(px_near(p1,  51, 204, 102, 255), "Case 1 static-VI layB got (%u,%u,%u,%u)", p1[0], p1[1], p1[2], p1[3]);
        CHECK(px_near(p2, 204,  51, 102, 255), "Case 2 Cull CCW/CW got (%u,%u,%u,%u)", p2[0], p2[1], p2[2], p2[3]);
        CHECK(px_near(p3,  10,  20,  30, 255), "Case 3 depthClamp=0 clip got (%u,%u,%u,%u)", p3[0], p3[1], p3[2], p3[3]);
        CHECK(px_near(p4, 255, 204,   0, 255), "Case 4 depthClamp=1 draw got (%u,%u,%u,%u)", p4[0], p4[1], p4[2], p4[3]);
        CHECK(px_near(p5,  10,  20,  30, 255), "Case 5 clip_neg1=0 clip got (%u,%u,%u,%u)", p5[0], p5[1], p5[2], p5[3]);
        CHECK(px_near(p6,   0, 153, 255, 255), "Case 6 clip_neg1=1+clear_rect got (%u,%u,%u,%u)", p6[0], p6[1], p6[2], p6[3]);
        CHECK(px_near(p7,  26,  77, 230, 255), "Case 7 MSAA4x+static-VI got (%u,%u,%u,%u)", p7[0], p7[1], p7[2], p7[3]);
        CHECK(px_near(p8,  15,  25,  35, 255), "Case 8 GPL EDS dyn depth reject got (%u,%u,%u,%u)", p8[0], p8[1], p8[2], p8[3]);
        CHECK(px_near(p9,  45,  55,  65, 255), "Case 9 GPL EDS dyn stencil reject got (%u,%u,%u,%u)", p9[0], p9[1], p9[2], p9[3]);
    }

    if (v_a) nvn_gpu_view_release(v_a);
    if (v_ms4) nvn_gpu_view_release(v_ms4);
    if (v_d32) nvn_gpu_view_release(v_d32);
    if (v_d32s8) nvn_gpu_view_release(v_d32s8);
    if (rt_a) nvn_gpu_tex_release(rt_a);
    if (rt_ms4) nvn_gpu_tex_release(rt_ms4);
    if (d32) nvn_gpu_tex_release(d32);
    if (d32s8) nvn_gpu_tex_release(d32s8);
    if (vb_a_red) nvn_gpu_buf_release(vb_a_red, NULL, NULL);
    if (vb_b_green) nvn_gpu_buf_release(vb_b_green, NULL, NULL);
    if (vb_a_z2) nvn_gpu_buf_release(vb_a_z2, NULL, NULL);
    if (vb_a_zn05) nvn_gpu_buf_release(vb_a_zn05, NULL, NULL);
    if (vb_b_blue) nvn_gpu_buf_release(vb_b_blue, NULL, NULL);
    if (rb) nvn_gpu_buf_release(rb, NULL, NULL);

done:
    if (sh_vs) nvn_gpu_shader_release(sh_vs);
    if (sh_fs) nvn_gpu_shader_release(sh_fs);
    free(m_vs); free(m_fs);
}

static void run_neg_skip_eds(const char *shader_dir, uint32_t skip_mask) {
    CHECK(nvn_vk_gpl_eds_on() == 1, "neg skip_eds requires gpl_eds=1");
    nvn_gpu_shader sh_vs = NULL, sh_fs = NULL;
    void *m_vs = NULL, *m_fs = NULL;
    if (!load_spv_shader(shader_dir, "vattr.vert", NVN_GPU_SH_VS, 1, &sh_vs, &m_vs) ||
        !load_spv_shader(shader_dir, "vcol.frag",  NVN_GPU_SH_FS, 2, &sh_fs, &m_fs))
        return;
    const struct pipe_cfg cfg = { .layout_b = 0, .cull = 0, .front = 1, .poly_mode = NVN_POLYGON_MODE_FILL, .samples = 1 };
    nvn_gpu_pipe p = make_eds_pipe(sh_vs, sh_fs, &cfg);
    nvn_gpu_tex rt = make_tex_ex(4, 4, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER, 1);
    nvn_gpu_view v = make_view(rt);
    nvn_gpu_buf vb = make_vb_a(0.5f, 255, 0, 0, 255);
    const nvn_gpu_draw_args tri = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
    nvn_gpu_dyn dyn;
    make_dyn_for_cfg(&dyn, 4, 4, &cfg);

    nvn_gpu_vk_test_skip_eds_mask(skip_mask);
    nvn_gpu_cmd cmd = begin_cmd();
    nvn_gpu_pass_desc pass = {.w = 4, .h = 4, .layers = 1, .ncolor = 1};
    pass.color[0] = (nvn_gpu_att){.view = v, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
    nvn_gpu_pass_begin(cmd, &pass);
    nvn_gpu_set_pipe(cmd, p);
    nvn_gpu_set_dyn(cmd, &dyn);
    nvn_gpu_set_vbuf(cmd, 0, vb, 0);
    nvn_gpu_draw(cmd, &tri);
    nvn_gpu_pass_end(cmd);
    finish_cmd(cmd);
    nvn_gpu_vk_test_skip_eds_mask(0u);

    if (v) nvn_gpu_view_release(v);
    if (rt) nvn_gpu_tex_release(rt);
    if (vb) nvn_gpu_buf_release(vb, NULL, NULL);
    if (sh_vs) nvn_gpu_shader_release(sh_vs);
    if (sh_fs) nvn_gpu_shader_release(sh_fs);
    free(m_vs); free(m_fs);
}

static void run_neg_fs_no_ds_ri(const char *shader_dir) {
    CHECK(nvn_vk_gpl_dynrender_on() == 1 && nvn_vk_gpl_eds_on() == 1, "neg fs-no-ds-ri requires dynrender=1, gpl_eds=1");
    nvn_gpu_shader sh_vs = NULL, sh_fs = NULL;
    void *m_vs = NULL, *m_fs = NULL;
    if (!load_spv_shader(shader_dir, "vattr.vert", NVN_GPU_SH_VS, 1, &sh_vs, &m_vs) ||
        !load_spv_shader(shader_dir, "vcol.frag",  NVN_GPU_SH_FS, 2, &sh_fs, &m_fs))
        goto done;

    // 只撤掉正测首条纯颜色管线的 FS 渲染信息，检查送入驱动的固定深度和模板格式。
    // 旧静态深度用例漏挂时，Mesa 24/25 写入绘制色，26.0 保留清屏色，像素不能判定是否漏挂。
    nvn_gpu_vk_test_gpl_fs_omit_ds_ri(1);
    (void)make_eds_pipe(sh_vs, sh_fs, &cfg_base);
    check_gpl_fs_ds_ri("NEG_FS_NO_DS_RI");
    nvn_gpu_vk_test_gpl_fs_omit_ds_ri(0);

done:
    if (sh_vs) nvn_gpu_shader_release(sh_vs);
    if (sh_fs) nvn_gpu_shader_release(sh_fs);
    free(m_vs); free(m_fs);
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const char *shader_dir = argv[1];
    const char *mode = argv[2];
    if (!strcmp(mode, "--driver-default")) {
        unsetenv("debug.s2a.nvk_pipe_gpl");
        unsetenv("debug.s2a.nvk_gpl_dynrender");
        unsetenv("debug.s2a.nvk_gpl_eds");
        unsetenv("debug.s2a.nvk_gpl_stage_sets");
    } else if (!strcmp(mode, "--gpl-eds-on") || !strcmp(mode, "--neg-fs-no-ds-ri")) {
        unsetenv("debug.s2a.nvk_pipe_gpl");
        setenv("debug.s2a.nvk_gpl_dynrender", "1", 1);
        setenv("debug.s2a.nvk_gpl_eds", "1", 1);
    } else if (!strcmp(mode, "--gpl-eds-off")) {
        unsetenv("debug.s2a.nvk_pipe_gpl");
        setenv("debug.s2a.nvk_gpl_dynrender", "0", 1);
        setenv("debug.s2a.nvk_gpl_eds", "0", 1);
    } else if (!strcmp(mode, "--no-gpl")) {
        setenv("debug.s2a.nvk_pipe_gpl", "0", 1);
        setenv("debug.s2a.nvk_gpl_dynrender", "1", 1);
        setenv("debug.s2a.nvk_gpl_eds", "1", 1);
    } else if (!strcmp(mode, "--neg-skip-cull") || !strcmp(mode, "--neg-skip-ds")) {
        unsetenv("debug.s2a.nvk_pipe_gpl");
        setenv("debug.s2a.nvk_gpl_dynrender", "1", 1);
        setenv("debug.s2a.nvk_gpl_eds", "1", 1);
    } else {
        return 2;
    }

    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "create device failed: %s\n", why);
        return 2;
    }
    if (!strcmp(mode, "--driver-default")) {
        CHECK(g_dev.driver_id == VK_DRIVER_ID_MESA_LLVMPIPE, "expected llvmpipe, got driver_id=%d", g_dev.driver_id);
        CHECK(g_dev.graphics_pipeline_library_enabled && !g_dev.dynamic_rendering_enabled && !g_dev.gpl_eds_enabled,
              "non-Turnip defaults: GPL=%d dynrender=%d EDS=%d", g_dev.graphics_pipeline_library_enabled,
              g_dev.dynamic_rendering_enabled, g_dev.gpl_eds_enabled);
    }
    g_desc.host_device = &g_dev;
    g_desc.app_label = "gpl-eds";
    if (!open_backend()) return 2;

    if (!strcmp(mode, "--neg-skip-cull")) run_neg_skip_eds(shader_dir, 1u);
    else if (!strcmp(mode, "--neg-skip-ds")) run_neg_skip_eds(shader_dir, 4u);
    else if (!strcmp(mode, "--neg-fs-no-ds-ri")) run_neg_fs_no_ds_ri(shader_dir);
    else run_main_suite(shader_dir, mode);

    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close backend: %s", err.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy device");
    printf("gpl-eds %s: failures=%d\n", mode, g_fail);
    return g_fail ? 1 : 0;
}
