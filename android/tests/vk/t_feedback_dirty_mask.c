// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main feedback_bar_unused_main
#include "t_feedback_bar.c"
#undef main

enum { FIRST, SECOND, STABLE, SINGLE_RESTORE, FINAL_RESTORE, NIMAGE };

static unsigned writes_before_draw, draw_index, write_bad;
static const struct {
    const char *name;
    unsigned writes;
} steps[] = {
    {"snapshot-set0", 4},
    {"same-set0", 0},
    {"restore-set0", 1},
    {"borrow-set0-again", 1},
    {"switch-set0-to-set1", 2},
    {"same-set1", 0},
    {"switch-set1-to-set0", 2},
    {"force-fresh-blend", 1},
    {"restore-after-blend", 1},
};

static void count_writes(void) {
    REQUIRE(draw_index < sizeof steps / sizeof steps[0]);
    // DQ=1 时描述符更新与绘制在录制线程上按序执行。
    // vkCmdDraw 的观察钩子持有 observed_mu，此时前面的描述符更新均已观察到。
    const unsigned total_writes = observed_descriptor_writes;
    unsigned writes = total_writes - writes_before_draw;
    unsigned bad = writes != steps[draw_index].writes;
    printf("feedback-dirty dq=%d step=%s writes=%u/%u bad=%u\n",
           dq_mode, steps[draw_index].name, writes, steps[draw_index].writes, bad);
    write_bad += bad;
    writes_before_draw = total_writes;
    draw_index++;
}

static void mask_case(struct s2a_vk_device *device, const char *dir) {
    observer_stop();
    nvn_gpu_open_desc od = {.host_device = device, .app_label = "feedback-dirty-mask"};
    GPU(nvn_gpu_open(&od, &err));
    observer_reset();
    observed_expect_samples = 3;

    nvn_gpu_layout_ent ent[4] = {0};
    for (unsigned i = 0; i < 4; i++) {
        ent[i].set = i;
        ent[i].cls = i == 3 ? NVN_GPU_RES_SAMP : NVN_GPU_RES_TEX;
        ent[i].count = 1;
        ent[i].access = NVN_GPU_ACC_R;
        ent[i].stages = 1u << NVN_GPU_SH_FS;
    }
    nvn_gpu_layout layout = {.ent = ent, .nent = 4};
    nvn_gpu_shader vs = shader(dir, "fullscreen.vert", NVN_GPU_SH_VS, NULL);
    nvn_gpu_shader fs = shader(dir, "feedback-dirty-mask.frag", NVN_GPU_SH_FS, &layout);
    nvn_gpu_pipe_desc pd = {0};
    pd.poly.mode = NVN_POLYGON_MODE_FILL;
    pd.color.logic_op = 3;
    pd.prim = 4;
    pd.samples = 1;
    pd.chmask.mask = 15;
    pd.cfmt[0] = NVN_FORMAT_RGBA8;
    pd.st[NVN_GPU_SH_VS].sh = vs;
    pd.st[NVN_GPU_SH_FS].sh = fs;
    nvn_gpu_pipe pipe = NULL;
    GPU(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err));

    nvn_gpu_tex_desc td = {
        .d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8,
              .width = 4, .height = 4, .depth = 1, .levels = 1},
        .usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED,
    };
    const float initial[NIMAGE] = {.25f, .125f, .25f, 0, 0};
    nvn_gpu_tex image[NIMAGE] = {0};
    nvn_gpu_view view[NIMAGE] = {0};
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    for (unsigned i = 0; i < NIMAGE; i++) {
        GPU(nvn_gpu_tex_create(&td, &image[i], &err));
        GPU(nvn_gpu_view_create(image[i], NULL, &view[i], &err));
        begin_color_pass(cmd, view[i], NULL, NVN_GPU_LOAD_CLEAR, initial[i]);
        nvn_gpu_pass_end(cmd);
    }

    samp_par sp = {0};
    nvn_gpu_samp samp = NULL;
    GPU(nvn_gpu_samp_create(&sp, &samp, &err));
    nvn_gpu_binding binds[4] = {
        {.ent = 0, .cls = NVN_GPU_RES_TEX, .u.view = view[FIRST]},
        {.ent = 1, .cls = NVN_GPU_RES_TEX, .u.view = view[SECOND]},
        {.ent = 2, .cls = NVN_GPU_RES_TEX, .u.view = view[STABLE]},
        {.ent = 3, .cls = NVN_GPU_RES_SAMP, .u.samp = samp},
    };
    nvn_gpu_dyn dyn = {.nvp = 1, .vp = {{0, 0, 4, 4, 0, 1}}, .has_sc = 1, .sc = {0, 0, 4, 4}};
    nvn_gpu_draw_args draw = {.prim = 4, .count = 3, .instances = 1};
    const unsigned targets[] = {FIRST, FIRST, SINGLE_RESTORE, FIRST, SECOND, SECOND,
                                FIRST, FIRST, FINAL_RESTORE};
    pthread_mutex_lock(&observed_mu);
    observed_on_draw = count_writes;
    pthread_mutex_unlock(&observed_mu);
    for (unsigned i = 0; i < sizeof targets / sizeof targets[0]; i++) {
        if (!i || targets[i] != targets[i - 1]) {
            if (i) nvn_gpu_pass_end(cmd);
            begin_pass(cmd, view[targets[i]], NVN_GPU_LOAD_LOAD);
        }
        // Advanced blend forces a visibility point before sampling the destination.
        if (i == 7) nvn_gpu_note_texture_barrier(cmd);
        nvn_gpu_set_pipe(cmd, pipe);
        nvn_gpu_set_dyn(cmd, &dyn);
        nvn_gpu_bind(cmd, NVN_GPU_SH_FS, binds, 4);
        nvn_gpu_draw(cmd, &draw);
    }
    nvn_gpu_pass_end(cmd);

    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create(NIMAGE * 64, NVN_GPU_MEM_SHARED, NULL, &rb, &err));
    for (unsigned i = 0; i < NIMAGE; i++)
        nvn_gpu_copy_tex_buf(cmd, image[i], 0, 0, NULL, rb, i * 64, 16, 64);
    GPU(nvn_gpu_cmd_commit(cmd, 1, done, NULL, &err));
    GPU(nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &err));
    pthread_mutex_lock(&observed_mu);
    observed_on_draw = NULL;
    REQUIRE(draw_index == sizeof steps / sizeof steps[0]);
    REQUIRE(observed_overlap == 0 && observed_early_destroy == 0 && observed_copies == 3);
    const unsigned draws = draw_index, copies = observed_copies, bad_writes = write_bad;
    pthread_mutex_unlock(&observed_mu);

    const unsigned char *bytes = nvn_gpu_buf_cpu(rb);
    REQUIRE(bytes && !nvn_gpu_fence_failed());
    const unsigned char expected[NIMAGE][4] = {
        {192, 192, 64, 255}, {192, 32, 64, 255}, {64, 0, 0, 255},
        {192, 32, 64, 255}, {255, 192, 64, 255},
    };
    const char *const names[NIMAGE] = {"first", "second", "stable", "single-restore", "blend-restore"};
    unsigned pixel_bad = 0;
    for (unsigned i = 0; i < NIMAGE; i++) {
        const unsigned char *channel = bytes + i * 64;
        unsigned bad = 0;
        for (unsigned pixel = 0; pixel < 16; pixel++) {
            unsigned mismatch = 0;
            for (unsigned c = 0; c < 4; c++) {
                int delta = (int)channel[pixel * 4 + c] - (int)expected[i][c];
                mismatch |= c == 3 ? delta != 0 : abs(delta) > 1;
            }
            bad += mismatch;
        }
        printf("feedback-dirty dq=%d image=%s pixel=%u,%u,%u,%u bad=%u/16\n",
               dq_mode, names[i], channel[0], channel[1], channel[2], channel[3], bad);
        pixel_bad += bad;
    }
    printf("feedback-dirty dq=%d draws=%u copies=%u write-bad=%u pixel-bad=%u/80\n",
           dq_mode, draws, copies, bad_writes, pixel_bad);
    failures += bad_writes + pixel_bad;
    for (unsigned i = 0; i < NIMAGE; i++) {
        nvn_gpu_view_release(view[i]);
        nvn_gpu_tex_release(image[i]);
    }
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_samp_release(samp);
    nvn_gpu_shader_release(vs);
    nvn_gpu_shader_release(fs);
    GPU(nvn_gpu_close(5000000000ull, &err));
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    desc_memo = 0;  // Count every dirty group, including writes normally hidden by a memo hit.
    dq_mode = atoi(argv[2]);
    REQUIRE(dq_mode == 0 || dq_mode == 1);
    struct s2a_vk_device device;
    char why[256];
    if (s2a_vk_device_create(&device, why, sizeof why)) {
        fprintf(stderr, "%s\n", why);
        return 2;
    }
    REQUIRE(!strncmp(device.properties.deviceName, "llvmpipe", 8));
    printf("device: %s\n", device.properties.deviceName);
    mask_case(&device, argv[1]);
    REQUIRE(!s2a_vk_device_destroy(&device, 1));
    return failures ? 1 : 0;
}
