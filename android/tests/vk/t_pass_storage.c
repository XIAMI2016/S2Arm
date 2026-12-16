// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define S2A_PASS_OVERLAP_TEST 1
#define main backend_fixture_main
#include "t_backend_vk.c"
#undef main

enum { W = 8, H = 8 };
enum reader {
    VERTEX_SHADER,
    INDIRECT,
    FRAGMENT_SHADER,
    TRANSFER,
    CS_NOATT_PO2,
    CS_NOATT_PO0,
    CS_ATT_PO2,
    CS_ATT_PO0,
    CS_IND_ATT_PO2,
    CS_INTERLEAVE_PO2,
};

static nvn_gpu_pipe make_pass_storage_pipe(const char *dir, const char *vs_name, const char *fs_name,
                                           int has_color, nvn_gpu_stage stage, unsigned access) {
    const nvn_gpu_layout_ent entry = {
        .cls = NVN_GPU_RES_SSBO, .count = 1, .access = access, .stages = 1u << stage,
    };
    const nvn_gpu_layout layout = {.nent = 1, .ent = &entry};
    nvn_gpu_shader vs = NULL, fs = NULL;
    void *vsm = NULL, *fsm = NULL;
    const int loaded = load_shader_pair(dir, vs_name, fs_name,
                                        access && stage == NVN_GPU_SH_VS ? &layout : NULL,
                                        access && stage == NVN_GPU_SH_FS ? &layout : NULL,
                                        &vs, &fs, &vsm, &fsm);
    free(vsm);
    free(fsm);
    CHECK(loaded, "load pass-storage shaders %s + %s", vs_name, fs_name);
    nvn_gpu_pipe pipe = NULL;
    if (loaded) {
        nvn_gpu_pipe_desc pd = {
            .st = {[NVN_GPU_SH_VS].sh = vs, [NVN_GPU_SH_FS].sh = fs},
            .cfmt = {has_color ? NVN_FORMAT_RGBA8 : 0},
            .chmask.mask = has_color ? 0xf : 0,
            .color.logic_op = NVN_LOGIC_OP_COPY,
            .poly.mode = NVN_POLYGON_MODE_FILL,
            .samples = 1, .prim = NVN_DRAW_PRIMITIVE_TRIANGLES,
        };
        nvn_gpu_err err = {0};
        CHECK(OK(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err)), "pass-storage pipe: %s", err.why);
    }
    if (vs) nvn_gpu_shader_release(vs);
    if (fs) nvn_gpu_shader_release(fs);
    return pipe;
}

static nvn_gpu_pipe make_compute_read_pipe(const char *dir) {
    const nvn_gpu_layout_ent ents[2] = {
        {.cls = NVN_GPU_RES_SSBO, .set = 0, .binding = 0, .count = 1, .access = NVN_GPU_ACC_R, .stages = 1u << NVN_GPU_SH_CS},
        {.cls = NVN_GPU_RES_SSBO, .set = 0, .binding = 1, .count = 1, .access = NVN_GPU_ACC_W, .stages = 1u << NVN_GPU_SH_CS},
    };
    const nvn_gpu_layout layout = {.nent = 2, .ent = ents};
    char path[512];
    snprintf(path, sizeof path, "%s/pass_store_read.comp.spv", dir);
    size_t bytes = 0;
    void *code = read_file(path, &bytes);
    CHECK(code && bytes, "read pass_store_read.comp.spv");
    nvn_gpu_shader cs = NULL;
    nvn_gpu_pipe pipe = NULL;
    if (code) {
        nvn_gpu_shader_src src = {
            .stage = NVN_GPU_SH_CS, .kind = NVN_GPU_BLOB_SPIRV,
            .blob = code, .bytes = bytes, .entry = "main", .layout = &layout,
        };
        nvn_gpu_err err = {0};
        if (OK(nvn_gpu_shader_load(&src, &cs, &err))) {
            nvn_gpu_stage_desc desc = {.sh = cs};
            CHECK(OK(nvn_gpu_cpipe_get(&desc, NVN_GPU_PIPE_SYNC, &pipe, &err)), "pass-storage cs pipe: %s", err.why);
        } else {
            CHECK(0, "pass-storage cs load: %s", err.why);
        }
        free(code);
    }
    if (cs) nvn_gpu_shader_release(cs);
    return pipe;
}

static int is_compute_reader(enum reader r) {
    return r >= CS_NOATT_PO2 && r <= CS_INTERLEAVE_PO2;
}

static unsigned run_pass_storage(const char *dir, enum reader reader) {
    const int copy = reader == TRANSFER;
    const int compute = is_compute_reader(reader);
    const int prod_att = reader == CS_ATT_PO2 || reader == CS_ATT_PO0 ||
                         reader == CS_IND_ATT_PO2 || reader == CS_INTERLEAVE_PO2;
    const int cs_ind = reader == CS_IND_ATT_PO2;
    const int cs_interleave = reader == CS_INTERLEAVE_PO2;
    const nvn_gpu_stage stage = reader == VERTEX_SHADER ? NVN_GPU_SH_VS : NVN_GPU_SH_FS;
    const char *prod_fs = cs_ind ? "pass_store_write_ind.frag"
                                 : (prod_att ? "pass_store_write_color.frag" : "pass_store_write.frag");
    nvn_gpu_pipe producer = make_pass_storage_pipe(dir, "fullscreen.vert", prod_fs,
                                                   prod_att, NVN_GPU_SH_FS, NVN_GPU_ACC_W);
    nvn_gpu_pipe consumer = copy ? NULL : (compute ? make_compute_read_pipe(dir) : make_pass_storage_pipe(
        dir, reader == VERTEX_SHADER ? "pass_store_read.vert" : "fullscreen.vert",
        reader == FRAGMENT_SHADER ? "pass_store_read.frag" : "solid_green.frag",
        1, stage, reader == INDIRECT ? 0 : NVN_GPU_ACC_R));
    if (!producer || (!copy && !consumer)) return 1;

    const VkDrawIndirectCommand initial = {0};
    const VkDrawIndirectCommand expected = {3, 1, 0, 0};
    const int buf_readback = copy || compute;
    nvn_gpu_buf storage = make_buf(sizeof initial, NVN_GPU_MEM_SHARED, &initial);
    nvn_gpu_buf cs_src = cs_ind ? make_buf(sizeof expected, NVN_GPU_MEM_SHARED, &expected) : NULL;
    nvn_gpu_buf readback = make_buf(buf_readback ? sizeof expected : W * H * 4, NVN_GPU_MEM_SHARED,
                                    buf_readback ? &initial : NULL);
    const int need_tex = !copy && (!compute || prod_att);
    const uint32_t tex_w = compute ? 1u : (uint32_t)W;
    const uint32_t tex_h = compute ? 1u : (uint32_t)H;
    nvn_gpu_tex tex = need_tex ? make_tex(tex_w, tex_h, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER) : NULL;
    nvn_gpu_view view = need_tex ? make_view(tex) : NULL;
    if (!storage || (cs_ind && !cs_src) || !readback || (need_tex && !view)) return 1;

    nvn_gpu_cmd cmd = begin_cmd();
    // 清除段首 xfer_dirty，确保派发路径实测「图形存储写 → 计算」，不被段首全屏障掩盖。
    if (compute) nvn_gpu_barrier(cmd, ~0u);
    // 生产端一律 1x1：单片元写入同一 SSBO，避免多片元非原子写竞态。
    nvn_gpu_pass_desc prod_pass = {.w = 1, .h = 1, .layers = 1, .ncolor = prod_att ? 1 : 0};
    if (prod_att) {
        prod_pass.color[0].view = view;
        prod_pass.color[0].load = NVN_GPU_LOAD_CLEAR;
        prod_pass.color[0].store = NVN_GPU_STORE_STORE;
    }
    const nvn_gpu_binding binding = {.cls = NVN_GPU_RES_SSBO, .u.b = {.buf = storage, .len = sizeof initial}};
    nvn_gpu_draw_args draw = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
    nvn_gpu_pass_begin(cmd, &prod_pass);
    nvn_gpu_set_pipe(cmd, producer);
    nvn_gpu_bind(cmd, NVN_GPU_SH_FS, &binding, 1);
    nvn_gpu_draw(cmd, &draw);
    nvn_gpu_pass_end(cmd);

    nvn_gpu_cmd others[64] = {0};
    if (cs_interleave) {
        // 交错开启 64 个独立命令缓冲并做全屏障，使 64 槽固定表完整轮转并清零，验证状态不跨命令缓冲串槽。
        for (unsigned i = 0; i < 64; i++) {
            others[i] = begin_cmd();
            if (others[i]) nvn_gpu_barrier(others[i], ~0u);
        }
    }

    if (copy) {
        nvn_gpu_copy_buf(cmd, storage, 0, readback, 0, sizeof expected);
    } else if (compute) {
        const nvn_gpu_binding cs_binds[2] = {
            {.ent = 0, .cls = NVN_GPU_RES_SSBO, .u.b = {.buf = cs_ind ? cs_src : storage, .len = sizeof initial}},
            {.ent = 1, .cls = NVN_GPU_RES_SSBO, .u.b = {.buf = readback, .len = sizeof expected}},
        };
        nvn_gpu_set_pipe(cmd, consumer);
        nvn_gpu_bind(cmd, NVN_GPU_SH_CS, cs_binds, 2);
        if (cs_ind) nvn_gpu_dispatch(cmd, consumer, 0, 0, 0, storage, 0);
        else nvn_gpu_dispatch(cmd, consumer, 1, 1, 1, NULL, 0);
    } else {
        nvn_gpu_pass_desc target = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        target.color[0].view = view;
        target.color[0].load = NVN_GPU_LOAD_CLEAR;
        target.color[0].store = NVN_GPU_STORE_STORE;
        nvn_gpu_pass_begin(cmd, &target);
        nvn_gpu_set_pipe(cmd, consumer);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, NULL, 0);
        if (reader == INDIRECT) draw.ind = storage;
        else nvn_gpu_bind(cmd, stage, &binding, 1);
        nvn_gpu_draw(cmd, &draw);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, NULL, readback, 0, W * 4, W * H * 4);
    }
    if (cs_interleave) {
        for (unsigned i = 0; i < 64; i++)
            if (others[i]) nvn_gpu_cmd_abort(others[i]);
    }
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_cmd_commit(cmd, 1, on_done, NULL, &err)), "pass-storage commit: %s", err.why);
    wait_done(1);
    CHECK(g_done[0].code == NVN_GPU_OK, "pass-storage completion: %d", g_done[0].code);

    unsigned bad = 0;
    const uint8_t *data = buf_cpu(readback);
    const uint8_t green[4] = {0, 255, 0, 255};
    if (buf_readback) bad = memcmp(data, &expected, sizeof expected) != 0;
    else for (unsigned i = 0; i < W * H; i++) bad += memcmp(data + i * 4, green, sizeof green) != 0;
    if (view) nvn_gpu_view_release(view);
    if (tex) nvn_gpu_tex_release(tex);
    nvn_gpu_buf_release(readback, NULL, NULL);
    if (cs_src) nvn_gpu_buf_release(cs_src, NULL, NULL);
    nvn_gpu_buf_release(storage, NULL, NULL);
    return bad;
}

int main(int argc, char **argv) {
    static const char *const names[] = {
        "vs", "indirect", "fs", "copy",
        "cs-noatt-po2", "cs-noatt-po0", "cs-att-po2", "cs-att-po0", "cs-ind-att-po2", "cs-interleave-po2",
    };
    if (argc != 3) return 2;
    enum reader reader = VERTEX_SHADER;
    while (reader <= CS_INTERLEAVE_PO2 && strcmp(argv[2], names[reader])) reader++;
    if (reader > CS_INTERLEAVE_PO2) return 2;

    if (reader == CS_NOATT_PO2 || reader == CS_ATT_PO2 ||
        reader == CS_IND_ATT_PO2 || reader == CS_INTERLEAVE_PO2)
        pass_overlap_requested = 2;
    else if (reader == CS_NOATT_PO0 || reader == CS_ATT_PO0)
        pass_overlap_requested = 0;

    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "device: %s\n", why);
        return 2;
    }
    g_desc = (nvn_gpu_open_desc){.host_device = &g_dev, .app_label = "pass-storage"};
    if (!open_backend()) return 2;
    const unsigned bad = run_pass_storage(argv[1], reader);
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close: %s", err.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy device");
    const unsigned total = (reader == TRANSFER || is_compute_reader(reader)) ? 1 : W * H;
    printf("pass-storage %s bad=%u/%u failures=%d\n", names[reader], bad, total, g_fail);
    return bad || g_fail ? 1 : 0;
}
