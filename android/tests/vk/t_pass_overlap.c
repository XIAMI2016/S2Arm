// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define S2A_PASS_OVERLAP_TEST 1
#define main backend_fixture_main
#include "t_backend_vk.c"
#undef main

enum { PO_W = 8, PO_H = 8, PO_3D_W = 16, PO_3D_H = 16, PO_3D_D = 8 };
enum { PO_ST_OVERLAP = 0, PO_ST_ATT = 1, PO_ST_BIND = 2, PO_ST_POOL = 3, PO_ST_OTHER = 4, PO_ST_N = 5 };
extern void nvn_vk_pass_overlap_stats(uint64_t out[PO_ST_N]);
extern void nvn_vk_pass_overlap_stats_reset(void);

static nvn_gpu_pipe make_fill_pipe(const char *dir, uint32_t cfmt) {
    const nvn_gpu_layout fs_lay = {.push_off = 0, .push_bytes = 16};
    nvn_gpu_shader vs = NULL, fs = NULL;
    void *vsm = NULL, *fsm = NULL;
    const int loaded = load_shader_pair(dir, "fullscreen.vert", "po_fill.frag", NULL, &fs_lay, &vs, &fs, &vsm, &fsm);
    free(vsm); free(fsm);
    CHECK(loaded, "load po_fill shaders");
    nvn_gpu_pipe pipe = NULL;
    if (loaded) {
        nvn_gpu_pipe_desc pd = {
            .st = {[NVN_GPU_SH_VS].sh = vs, [NVN_GPU_SH_FS].sh = fs},
            .cfmt = {cfmt}, .chmask.mask = 0xf,
            .color.logic_op = NVN_LOGIC_OP_COPY, .poly.mode = NVN_POLYGON_MODE_FILL,
            .samples = 1, .prim = NVN_DRAW_PRIMITIVE_TRIANGLES,
        };
        nvn_gpu_err err = {0};
        CHECK(OK(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err)), "po_fill pipe: %s", err.why);
    }
    if (vs) nvn_gpu_shader_release(vs);
    if (fs) nvn_gpu_shader_release(fs);
    return pipe;
}

static nvn_gpu_pipe make_sample_pipe(const char *dir) {
    const nvn_gpu_layout_ent ent = {
        .cls = NVN_GPU_RES_TEX_SAMP, .set = 0, .binding = 0, .count = 1,
        .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_FS,
    };
    const nvn_gpu_layout fs_lay = {.nent = 1, .ent = &ent};
    nvn_gpu_shader vs = NULL, fs = NULL;
    void *vsm = NULL, *fsm = NULL;
    const int loaded = load_shader_pair(dir, "fullscreen.vert", "po_sample.frag", NULL, &fs_lay, &vs, &fs, &vsm, &fsm);
    free(vsm); free(fsm);
    CHECK(loaded, "load po_sample shaders");
    nvn_gpu_pipe pipe = NULL;
    if (loaded) {
        nvn_gpu_pipe_desc pd = {
            .st = {[NVN_GPU_SH_VS].sh = vs, [NVN_GPU_SH_FS].sh = fs},
            .cfmt = {NVN_FORMAT_RGBA8}, .chmask.mask = 0xf,
            .color.logic_op = NVN_LOGIC_OP_COPY, .poly.mode = NVN_POLYGON_MODE_FILL,
            .samples = 1, .prim = NVN_DRAW_PRIMITIVE_TRIANGLES,
        };
        nvn_gpu_err err = {0};
        CHECK(OK(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err)), "po_sample pipe: %s", err.why);
    }
    if (vs) nvn_gpu_shader_release(vs);
    if (fs) nvn_gpu_shader_release(fs);
    return pipe;
}

static nvn_gpu_pipe make_cs_read_pipe(const char *dir) {
    const nvn_gpu_layout_ent ents[2] = {
        {.cls = NVN_GPU_RES_TEX_SAMP, .set = 0, .binding = 0, .count = 1, .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_CS},
        {.cls = NVN_GPU_RES_SSBO, .set = 0, .binding = 1, .count = 1, .access = NVN_GPU_ACC_W, .stages = 1u << NVN_GPU_SH_CS},
    };
    const nvn_gpu_layout cs_lay = {.nent = 2, .ent = ents};
    size_t bytes = 0;
    char path[512];
    snprintf(path, sizeof path, "%s/po_read.comp.spv", dir);
    void *code = read_file(path, &bytes);
    CHECK(code && bytes, "read_file po_read.comp.spv");
    nvn_gpu_shader cs = NULL;
    nvn_gpu_pipe pipe = NULL;
    if (code) {
        nvn_gpu_shader_src src = {.stage = NVN_GPU_SH_CS, .kind = NVN_GPU_BLOB_SPIRV, .blob = code, .bytes = bytes, .entry = "main", .layout = &cs_lay};
        nvn_gpu_err err = {0};
        if (OK(nvn_gpu_shader_load(&src, &cs, &err))) {
            nvn_gpu_stage_desc cs_desc = {.sh = cs};
            CHECK(OK(nvn_gpu_cpipe_get(&cs_desc, NVN_GPU_PIPE_SYNC, &pipe, &err)), "po_read cs pipe: %s", err.why);
        } else {
            CHECK(0, "po_read cs load: %s", err.why);
        }
        free(code);
    }
    if (cs) nvn_gpu_shader_release(cs);
    return pipe;
}

static nvn_gpu_tex make_tex_ex(int target, uint32_t w, uint32_t h, uint32_t d, uint32_t fmt) {
    nvn_gpu_tex_desc td = {0};
    td.d.target = target; td.d.format = fmt; td.d.width = w; td.d.height = h; td.d.depth = d; td.d.levels = 1; td.d.samples = 1;
    td.usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_VIEW_FMT;
    nvn_gpu_tex t = NULL; nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_tex_create(&td, &t, &err)), "tex target=%d fmt=%#x: %s", target, fmt, err.why);
    return t;
}

static nvn_gpu_view make_slice_view(nvn_gpu_tex t, uint32_t layer) {
    view_t vd = {0};
    vd.set_target = 1; vd.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    vd.set_levels = 1; vd.base_level = 0; vd.nlevels = 1;
    vd.set_layers = 1; vd.min_layer = (uint16_t)layer; vd.nlayers = 1;
    nvn_gpu_view v = NULL; nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_view_create(t, &vd, &v, &err)), "slice view %u: %s", layer, err.why);
    return v;
}

static nvn_gpu_samp make_nearest_samp(void) {
    samp_par sp = {0};
    nvn_gpu_samp s = NULL; nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_samp_create(&sp, &s, &err)), "samp: %s", err.why);
    return s;
}

static void draw_solid_pass(nvn_gpu_cmd cmd, nvn_gpu_pipe pipe, nvn_gpu_view view, uint32_t w, uint32_t h,
                            int load_op, const float rgba[4]) {
    nvn_gpu_pass_desc pd = {.w = w, .h = h, .layers = 1, .ncolor = 1};
    pd.color[0].view = view;
    pd.color[0].load = load_op;
    pd.color[0].store = NVN_GPU_STORE_STORE;
    nvn_gpu_draw_args dr = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
    nvn_gpu_pass_begin(cmd, &pd);
    nvn_gpu_set_pipe(cmd, pipe);
    nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, rgba, 16);
    nvn_gpu_draw(cmd, &dr);
    nvn_gpu_pass_end(cmd);
}

static void check_rgba8(const uint8_t *buf, unsigned n, const uint8_t exp[4], const char *tag) {
    unsigned bad = 0;
    for (unsigned i = 0; i < n; i++) bad += memcmp(buf + i * 4, exp, 4) != 0;
    CHECK(bad == 0, "%s pixel mismatch bad=%u/%u got=(%u,%u,%u,%u) exp=(%u,%u,%u,%u)",
          tag, bad, n, buf[0], buf[1], buf[2], buf[3], exp[0], exp[1], exp[2], exp[3]);
}

static void case_disjoint_2d_array(const char *dir, int mode) {
    pass_overlap_requested = mode;
    if (!open_backend()) return;
    if (mode < 0) CHECK(pass_overlap_dflt_seen == 2, "default nvk_pass_overlap=%d expected=2", pass_overlap_dflt_seen);
    nvn_vk_pass_overlap_stats_reset();
    nvn_gpu_pipe fill = make_fill_pipe(dir, NVN_FORMAT_RGBA8);
    nvn_gpu_tex t2d[4]; nvn_gpu_view v2d[4]; nvn_gpu_buf rb2d[4];
    for (int i = 0; i < 4; i++) {
        t2d[i] = make_tex_ex(NVN_TEXTURE_TARGET_2D, PO_W, PO_H, 1, NVN_FORMAT_RGBA8);
        v2d[i] = make_view(t2d[i]);
        rb2d[i] = make_buf(PO_W * PO_H * 4, NVN_GPU_MEM_SHARED, NULL);
    }
    nvn_gpu_tex tarr = make_tex_ex(NVN_TEXTURE_TARGET_2D_ARRAY, PO_W, PO_H, 4, NVN_FORMAT_RGBA8);
    nvn_gpu_view varr[4]; nvn_gpu_buf rbarr[4];
    for (int i = 0; i < 4; i++) {
        varr[i] = make_slice_view(tarr, (uint32_t)i);
        rbarr[i] = make_buf(PO_W * PO_H * 4, NVN_GPU_MEM_SHARED, NULL);
    }
    static const uint8_t exp[8][4] = {
        {0x10, 0x20, 0x30, 0xff}, {0x40, 0x50, 0x60, 0xff}, {0x70, 0x80, 0x90, 0xff}, {0xa0, 0xb0, 0xc0, 0xff},
        {0x18, 0x28, 0x38, 0xff}, {0x48, 0x58, 0x68, 0xff}, {0x78, 0x88, 0x98, 0xff}, {0xa8, 0xb8, 0xc8, 0xff},
    };
    nvn_gpu_cmd cmd = begin_cmd();
    for (int i = 0; i < 4; i++) {
        const float c[4] = {exp[i][0] / 255.0f, exp[i][1] / 255.0f, exp[i][2] / 255.0f, 1.0f};
        draw_solid_pass(cmd, fill, v2d[i], PO_W, PO_H, NVN_GPU_LOAD_LOAD, c);
    }
    for (int i = 0; i < 4; i++) {
        const float c[4] = {exp[4 + i][0] / 255.0f, exp[4 + i][1] / 255.0f, exp[4 + i][2] / 255.0f, 1.0f};
        draw_solid_pass(cmd, fill, varr[i], PO_W, PO_H, NVN_GPU_LOAD_LOAD, c);
    }
    for (int i = 0; i < 4; i++) {
        nvn_gpu_copy_tex_buf(cmd, t2d[i], 0, 0, NULL, rb2d[i], 0, PO_W * 4, PO_W * PO_H * 4);
        nvn_gpu_copy_tex_buf(cmd, tarr, 0, (uint32_t)i, NULL, rbarr[i], 0, PO_W * 4, PO_W * PO_H * 4);
    }
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_cmd_commit(cmd, 1, on_done, NULL, &err)), "disjoint commit: %s", err.why);
    wait_done(1);
    CHECK(g_done[0].code == NVN_GPU_OK, "disjoint done: %d", g_done[0].code);
    for (int i = 0; i < 4; i++) {
        check_rgba8(buf_cpu(rb2d[i]), PO_W * PO_H, exp[i], "2d");
        check_rgba8(buf_cpu(rbarr[i]), PO_W * PO_H, exp[4 + i], "2d_array");
    }
    uint64_t st[PO_ST_N]; nvn_vk_pass_overlap_stats(st);
    if (mode == 0) {
        CHECK(st[PO_ST_OVERLAP] == 0, "mode=0 overlap=%llu expected=0", (unsigned long long)st[PO_ST_OVERLAP]);
    } else {
        CHECK(st[PO_ST_OVERLAP] == 7, "mode=%d disjoint overlap=%llu expected=7", mode, (unsigned long long)st[PO_ST_OVERLAP]);
        CHECK(st[PO_ST_ATT] == 0 && st[PO_ST_BIND] == 0, "mode=%d unexpected att=%llu bind=%llu",
              mode, (unsigned long long)st[PO_ST_ATT], (unsigned long long)st[PO_ST_BIND]);
    }
    printf("pass-overlap disjoint mode=%d overlap=%llu att=%llu bind=%llu other=%llu\n",
           mode, (unsigned long long)st[0], (unsigned long long)st[1], (unsigned long long)st[2], (unsigned long long)st[4]);
    for (int i = 0; i < 4; i++) {
        nvn_gpu_view_release(v2d[i]); nvn_gpu_tex_release(t2d[i]); nvn_gpu_buf_release(rb2d[i], NULL, NULL);
        nvn_gpu_view_release(varr[i]); nvn_gpu_buf_release(rbarr[i], NULL, NULL);
    }
    nvn_gpu_tex_release(tarr);
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close: %s", err.why);
}

static void case_3d_slices(const char *dir, int mode) {
    pass_overlap_requested = mode;
    if (!open_backend()) return;
    nvn_vk_pass_overlap_stats_reset();
    nvn_gpu_pipe fill = make_fill_pipe(dir, NVN_FORMAT_R8);
    nvn_gpu_tex t3d = make_tex_ex(NVN_TEXTURE_TARGET_3D, PO_3D_W, PO_3D_H, PO_3D_D, NVN_FORMAT_R8);
    nvn_gpu_view v3d[PO_3D_D];
    for (int z = 0; z < PO_3D_D; z++) v3d[z] = make_slice_view(t3d, (uint32_t)z);
    nvn_gpu_buf rb = make_buf(PO_3D_W * PO_3D_H * PO_3D_D, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_cmd cmd = begin_cmd();
    for (int z = 0; z < PO_3D_D; z++) {
        const uint8_t val = (uint8_t)(0x11 * (z + 1));
        const float c[4] = {val / 255.0f, 0.0f, 0.0f, 1.0f};
        draw_solid_pass(cmd, fill, v3d[z], PO_3D_W, PO_3D_H, NVN_GPU_LOAD_LOAD, c);
    }
    NVNcopyRegion reg = {0, 0, 0, PO_3D_W, PO_3D_H, PO_3D_D};
    nvn_gpu_copy_tex_buf(cmd, t3d, 0, 0, &reg, rb, 0, PO_3D_W, PO_3D_W * PO_3D_H);
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_cmd_commit(cmd, 1, on_done, NULL, &err)), "3d commit: %s", err.why);
    wait_done(1);
    CHECK(g_done[0].code == NVN_GPU_OK, "3d done: %d", g_done[0].code);
    const uint8_t *p = buf_cpu(rb);
    unsigned bad = 0;
    for (int z = 0; z < PO_3D_D; z++) {
        const uint8_t exp = (uint8_t)(0x11 * (z + 1));
        for (int i = 0; i < PO_3D_W * PO_3D_H; i++) bad += p[z * PO_3D_W * PO_3D_H + i] != exp;
    }
    CHECK(bad == 0, "3d mode=%d bad=%u", mode, bad);
    uint64_t st[PO_ST_N]; nvn_vk_pass_overlap_stats(st);
    if (mode == 1 || mode == 2) {   // 3D 同一级的 Z 切片整级隔离：两档都不重叠、每相邻一对冲清一次
        CHECK(st[PO_ST_OVERLAP] == 0 && st[PO_ST_ATT] == PO_3D_D - 1,
              "3d mode=%d overlap=%llu att=%llu expected=0/%d",
              mode, (unsigned long long)st[PO_ST_OVERLAP], (unsigned long long)st[PO_ST_ATT], PO_3D_D - 1);
    }
    printf("pass-overlap 3d mode=%d overlap=%llu att=%llu bind=%llu other=%llu bad=%u\n",
           mode, (unsigned long long)st[0], (unsigned long long)st[1], (unsigned long long)st[2], (unsigned long long)st[4], bad);
    for (int z = 0; z < PO_3D_D; z++) nvn_gpu_view_release(v3d[z]);
    nvn_gpu_tex_release(t3d); nvn_gpu_buf_release(rb, NULL, NULL);
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close: %s", err.why);
}

static void case_hazards(const char *dir) {
    pass_overlap_requested = 1;
    if (!open_backend()) return;
    nvn_vk_pass_overlap_stats_reset();
    nvn_gpu_pipe fill = make_fill_pipe(dir, NVN_FORMAT_RGBA8);
    nvn_gpu_pipe samp_pipe = make_sample_pipe(dir);
    nvn_gpu_pipe cs_pipe = make_cs_read_pipe(dir);
    nvn_gpu_samp samp = make_nearest_samp();

    nvn_gpu_tex ta = make_tex_ex(NVN_TEXTURE_TARGET_2D, PO_W, PO_H, 1, NVN_FORMAT_RGBA8);
    nvn_gpu_tex tb = make_tex_ex(NVN_TEXTURE_TARGET_2D, PO_W, PO_H, 1, NVN_FORMAT_RGBA8);
    nvn_gpu_tex tc = make_tex_ex(NVN_TEXTURE_TARGET_2D, PO_W, PO_H, 1, NVN_FORMAT_RGBA8);
    nvn_gpu_view va = make_view(ta), vb = make_view(tb), vc = make_view(tc);
    nvn_gpu_buf rbb = make_buf(PO_W * PO_H * 4, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rbc = make_buf(PO_W * PO_H * 4, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rba = make_buf(PO_W * PO_H * 4, NVN_GPU_MEM_SHARED, NULL);
    uint32_t zero_out[4] = {0};
    nvn_gpu_buf cs_out = make_buf(sizeof zero_out, NVN_GPU_MEM_SHARED, zero_out);

    nvn_gpu_cmd cmd = begin_cmd();
    // 1) Pass A writes ta -> Pass B (pending LOAD) samples ta -> must flush PO_ST_BIND before pass_materialize
    const uint8_t exp1[4] = {0x22, 0x44, 0x66, 0xff};
    const float c1[4] = {exp1[0] / 255.0f, exp1[1] / 255.0f, exp1[2] / 255.0f, 1.0f};
    draw_solid_pass(cmd, fill, va, PO_W, PO_H, NVN_GPU_LOAD_LOAD, c1);
    {
        nvn_gpu_pass_desc pd = {.w = PO_W, .h = PO_H, .layers = 1, .ncolor = 1};
        pd.color[0].view = vb; pd.color[0].load = NVN_GPU_LOAD_LOAD; pd.color[0].store = NVN_GPU_STORE_STORE;
        nvn_gpu_binding b = {.cls = NVN_GPU_RES_TEX_SAMP, .ent = 0, .u.ts = {va, samp}};
        nvn_gpu_draw_args dr = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
        nvn_gpu_pass_begin(cmd, &pd);
        nvn_gpu_set_pipe(cmd, samp_pipe);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &b, 1);
        nvn_gpu_draw(cmd, &dr);
        nvn_gpu_pass_end(cmd);
    }
    // 2) Pass B (tb) is now open -> Pass C (CLEAR, materialized immediately) draw 0 fills tc, draw 1 samples tb -> must reopen+flush!
    {
        nvn_gpu_pass_desc pd = {.w = PO_W, .h = PO_H, .layers = 1, .ncolor = 1};
        pd.color[0].view = vc; pd.color[0].load = NVN_GPU_LOAD_CLEAR; pd.color[0].store = NVN_GPU_STORE_STORE;
        const float dummy[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        nvn_gpu_binding b = {.cls = NVN_GPU_RES_TEX_SAMP, .ent = 0, .u.ts = {vb, samp}};
        nvn_gpu_draw_args dr = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
        nvn_gpu_pass_begin(cmd, &pd);
        nvn_gpu_set_pipe(cmd, fill);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, dummy, 16);
        nvn_gpu_draw(cmd, &dr);
        nvn_gpu_set_pipe(cmd, samp_pipe);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &b, 1);
        nvn_gpu_draw(cmd, &dr);
        nvn_gpu_pass_end(cmd);
    }
    // 3) WAW on ta: clear xfer_dirty first so step 4 dispatch relies strictly on open_att_flush (not had_xfer_bar)
    nvn_gpu_barrier(cmd, ~0u);
    const uint8_t exp2[4] = {0x11, 0x11, 0x11, 0xff};
    const uint8_t exp3[4] = {0x88, 0xaa, 0xcc, 0xff};
    const float c2[4] = {exp2[0] / 255.0f, exp2[1] / 255.0f, exp2[2] / 255.0f, 1.0f};
    const float c3[4] = {exp3[0] / 255.0f, exp3[1] / 255.0f, exp3[2] / 255.0f, 1.0f};
    draw_solid_pass(cmd, fill, va, PO_W, PO_H, NVN_GPU_LOAD_LOAD, c2);
    draw_solid_pass(cmd, fill, va, PO_W, PO_H, NVN_GPU_LOAD_LOAD, c3);
    // 4) Compute dispatch reads ta -> must flush PO_ST_OTHER before dispatch!
    {
        nvn_gpu_binding bs[2] = {
            {.cls = NVN_GPU_RES_TEX_SAMP, .ent = 0, .u.ts = {va, samp}},
            {.cls = NVN_GPU_RES_SSBO, .ent = 1, .u.b = {cs_out, 0, sizeof zero_out}},
        };
        nvn_gpu_set_pipe(cmd, cs_pipe);
        nvn_gpu_bind(cmd, NVN_GPU_SH_CS, bs, 2);
        nvn_gpu_dispatch(cmd, cs_pipe, 1, 1, 1, NULL, 0);
    }
    nvn_gpu_copy_tex_buf(cmd, tb, 0, 0, NULL, rbb, 0, PO_W * 4, PO_W * PO_H * 4);
    nvn_gpu_copy_tex_buf(cmd, tc, 0, 0, NULL, rbc, 0, PO_W * 4, PO_W * PO_H * 4);
    nvn_gpu_copy_tex_buf(cmd, ta, 0, 0, NULL, rba, 0, PO_W * 4, PO_W * PO_H * 4);
    // 5) 乒乓写后读：G 通道采样 te（写 td），紧接着 H 通道把 te 当附件写 -> H 开通道前必须补 dep[0]
    //    （dep[1] 源阶段不含片元着色器，挡不住采样读；漏了 SyncVal 报 WRITE_AFTER_READ）
    nvn_gpu_tex td = make_tex_ex(NVN_TEXTURE_TARGET_2D, PO_W, PO_H, 1, NVN_FORMAT_RGBA8);
    nvn_gpu_tex te = make_tex_ex(NVN_TEXTURE_TARGET_2D, PO_W, PO_H, 1, NVN_FORMAT_RGBA8);
    nvn_gpu_view vd = make_view(td), ve = make_view(te);
    nvn_gpu_buf rbd = make_buf(PO_W * PO_H * 4, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rbe = make_buf(PO_W * PO_H * 4, NVN_GPU_MEM_SHARED, NULL);
    const uint8_t exp4[4] = {0x30, 0x60, 0x90, 0xff}, exp5[4] = {0xc0, 0x20, 0x40, 0xff};
    const float c4[4] = {exp4[0] / 255.0f, exp4[1] / 255.0f, exp4[2] / 255.0f, 1.0f};
    const float c5[4] = {exp5[0] / 255.0f, exp5[1] / 255.0f, exp5[2] / 255.0f, 1.0f};
    draw_solid_pass(cmd, fill, ve, PO_W, PO_H, NVN_GPU_LOAD_LOAD, c4);
    nvn_gpu_barrier(cmd, ~0u);   // te 的写已可见、此前的读写都已排好：下面只剩 G 采样 te 与 H 写 te 这一对
    {
        nvn_gpu_pass_desc pd = {.w = PO_W, .h = PO_H, .layers = 1, .ncolor = 1};
        pd.color[0].view = vd; pd.color[0].load = NVN_GPU_LOAD_LOAD; pd.color[0].store = NVN_GPU_STORE_STORE;
        nvn_gpu_binding b = {.cls = NVN_GPU_RES_TEX_SAMP, .ent = 0, .u.ts = {ve, samp}};
        nvn_gpu_draw_args dr = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
        nvn_gpu_pass_begin(cmd, &pd);
        nvn_gpu_set_pipe(cmd, samp_pipe);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &b, 1);
        nvn_gpu_draw(cmd, &dr);
        nvn_gpu_pass_end(cmd);
    }
    draw_solid_pass(cmd, fill, ve, PO_W, PO_H, NVN_GPU_LOAD_LOAD, c5);
    // 6) draw_tex 读先前重叠写的附件：K 写 tf，L 通道（CLEAR，开通道即物化）里先画一笔再 draw_tex 采样 tf -> 必须重开冲清
    nvn_gpu_tex tf = make_tex_ex(NVN_TEXTURE_TARGET_2D, PO_W, PO_H, 1, NVN_FORMAT_RGBA8);
    nvn_gpu_tex tg = make_tex_ex(NVN_TEXTURE_TARGET_2D, PO_W, PO_H, 1, NVN_FORMAT_RGBA8);
    nvn_gpu_view vf = make_view(tf), vg = make_view(tg);
    nvn_gpu_buf rbg = make_buf(PO_W * PO_H * 4, NVN_GPU_MEM_SHARED, NULL);
    const uint8_t exp6[4] = {0x50, 0xa0, 0x28, 0xff};
    const float c6[4] = {exp6[0] / 255.0f, exp6[1] / 255.0f, exp6[2] / 255.0f, 1.0f};
    draw_solid_pass(cmd, fill, vf, PO_W, PO_H, NVN_GPU_LOAD_LOAD, c6);
    {
        nvn_gpu_pass_desc pd = {.w = PO_W, .h = PO_H, .layers = 1, .ncolor = 1};
        pd.color[0].view = vg; pd.color[0].load = NVN_GPU_LOAD_CLEAR; pd.color[0].store = NVN_GPU_STORE_STORE;
        const float dummy[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        nvn_gpu_draw_args dr = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
        nvn_gpu_pass_begin(cmd, &pd);
        nvn_gpu_set_pipe(cmd, fill);
        nvn_gpu_push(cmd, NVN_GPU_SH_FS, 0, dummy, 16);
        nvn_gpu_draw(cmd, &dr);
        nvn_gpu_draw_tex_desc dt = {.src = vf, .samp = samp, .dst = {0, 0, PO_W, PO_H}, .uv = {0, 0, 1, 1}, .color_mask = 0xf};
        nvn_gpu_draw_tex(cmd, &dt);
        nvn_gpu_pass_end(cmd);
    }
    nvn_gpu_copy_tex_buf(cmd, td, 0, 0, NULL, rbd, 0, PO_W * 4, PO_W * PO_H * 4);
    nvn_gpu_copy_tex_buf(cmd, te, 0, 0, NULL, rbe, 0, PO_W * 4, PO_W * PO_H * 4);
    nvn_gpu_copy_tex_buf(cmd, tg, 0, 0, NULL, rbg, 0, PO_W * 4, PO_W * PO_H * 4);

    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_cmd_commit(cmd, 1, on_done, NULL, &err)), "hazards commit: %s", err.why);
    wait_done(1);
    CHECK(g_done[0].code == NVN_GPU_OK, "hazards done: %d", g_done[0].code);
    check_rgba8(buf_cpu(rbb), PO_W * PO_H, exp1, "raw-first-draw");
    check_rgba8(buf_cpu(rbc), PO_W * PO_H, exp1, "raw-reopen-draw");
    check_rgba8(buf_cpu(rba), PO_W * PO_H, exp3, "waw-same-att");
    check_rgba8(buf_cpu(rbd), PO_W * PO_H, exp4, "war-sampled-before");
    check_rgba8(buf_cpu(rbe), PO_W * PO_H, exp5, "war-att-after");
    check_rgba8(buf_cpu(rbg), PO_W * PO_H, exp6, "raw-draw-tex");
    uint32_t cs_got[4] = {0};
    memcpy(cs_got, buf_cpu(cs_out), sizeof cs_got);
    CHECK(cs_got[0] == exp3[0] && cs_got[1] == exp3[1] && cs_got[2] == exp3[2] && cs_got[3] == exp3[3],
          "cs-read got=(%u,%u,%u,%u) exp=(%u,%u,%u,%u)",
          cs_got[0], cs_got[1], cs_got[2], cs_got[3], exp3[0], exp3[1], exp3[2], exp3[3]);
    uint64_t st[PO_ST_N]; nvn_vk_pass_overlap_stats(st);
    CHECK(st[PO_ST_BIND] >= 2, "hazards bind=%llu expected>=2", (unsigned long long)st[PO_ST_BIND]);
    CHECK(st[PO_ST_ATT] >= 1, "hazards att=%llu expected>=1", (unsigned long long)st[PO_ST_ATT]);
    CHECK(st[PO_ST_OTHER] >= 1, "hazards other=%llu expected>=1", (unsigned long long)st[PO_ST_OTHER]);
    printf("pass-overlap hazards overlap=%llu att=%llu bind=%llu other=%llu\n",
           (unsigned long long)st[0], (unsigned long long)st[1], (unsigned long long)st[2], (unsigned long long)st[4]);
    nvn_gpu_samp_release(samp);
    nvn_gpu_view_release(va); nvn_gpu_view_release(vb); nvn_gpu_view_release(vc);
    nvn_gpu_tex_release(ta); nvn_gpu_tex_release(tb); nvn_gpu_tex_release(tc);
    nvn_gpu_buf_release(rbb, NULL, NULL); nvn_gpu_buf_release(rbc, NULL, NULL);
    nvn_gpu_buf_release(rba, NULL, NULL); nvn_gpu_buf_release(cs_out, NULL, NULL);
    nvn_gpu_view_release(vd); nvn_gpu_view_release(ve); nvn_gpu_tex_release(td); nvn_gpu_tex_release(te);
    nvn_gpu_buf_release(rbd, NULL, NULL); nvn_gpu_buf_release(rbe, NULL, NULL);
    nvn_gpu_view_release(vf); nvn_gpu_view_release(vg); nvn_gpu_tex_release(tf); nvn_gpu_tex_release(tg);
    nvn_gpu_buf_release(rbg, NULL, NULL);
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close: %s", err.why);
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const char *dir = argv[1], *arm = argv[2];
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "device: %s\n", why);
        return 2;
    }
    g_desc = (nvn_gpu_open_desc){.host_device = &g_dev, .app_label = "pass-overlap"};
    if (!strcmp(arm, "disjoint")) {
        case_disjoint_2d_array(dir, -1);
        case_disjoint_2d_array(dir, 0);
    } else if (!strcmp(arm, "3d-mode1")) {
        case_3d_slices(dir, 1);
    } else if (!strcmp(arm, "3d-mode2")) {
        case_3d_slices(dir, 2);
    } else if (!strcmp(arm, "hazards")) {
        case_hazards(dir);
    } else {
        fprintf(stderr, "unknown arm: %s\n", arm);
        return 2;
    }
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy device");
    printf("pass-overlap %s failures=%d\n", arm, g_fail);
    printf("%s t_pass_overlap：%s\n", g_fail ? "✗" : "✓", g_fail ? "有不通" : "全过");
    return g_fail ? 1 : 0;
}
