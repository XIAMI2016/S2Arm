// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Step 2D6 合同测试（Mesa lavapipe + VVL + SyncVal，DQ=0/1）：
// 1) 64 槽 VK_QUERY_TYPE_TIMESTAMP（report_ts）会话预热：
//    - mode=on（缺省 nvk_seg_prewarm=1）：并发两段在途各调 nvn_gpu_timestamp，前台 vkCreateQueryPool(64)==0，
//      SEGC_QNEW==0，SEGC_QREUSE>=2，时间戳单调有效，像素读回逐字节精确，VVL+SyncVal 0 错。
//    - mode=off（nvk_seg_prewarm=0）：并发两段在途前台新建 2 个 64 槽池（SEGC_QNEW==2），像素与时间戳完全一致。
//    - mode=withdraw（负对照）：关预热却按开预热期望验收，必须报红退出非零。
// 2) 挂起颜色清除 + 通道前/通道内 nvn_gpu_timestamp（不调 rp_pass_flush）+ 真实绘制 + RGBA 读回：
//    - 全程仅开 1 个渲染通道（挂起清除折入 LOAD_CLEAR，通道内时间戳不切通道），背景精确为挂起清除色 (64,128,192,255)、
//      左半区精确为绘制绿色 (0,255,0,255)，双时间戳有效单调，VVL+SyncVal 0 错。
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nvn_backend.h"
#include "vk_die.h"
#include "nvn_plat.h"
#include "vk_device.h"
#include "rp_exec.h"
#include "rp_res.h"
#include "replay_pre_cmd_fixture.h"
#include "rp_state.h"
#include "nvn_tex.h"

extern VkResult __real_vkCreateQueryPool(VkDevice, const VkQueryPoolCreateInfo *, const VkAllocationCallbacks *, VkQueryPool *);
extern void __real_nvn_gpu_pass_begin(nvn_gpu_cmd, const nvn_gpu_pass_desc *);

static int g_prewarm_flag = 1;
static int g_dq_on = 0;
static int g_observe_qcreate = 0;
static unsigned g_fg_ts64_creates = 0;
static int g_observe_passes = 0;
static unsigned g_pass_begins = 0;

VkResult __wrap_vkCreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo *ci,
                                  const VkAllocationCallbacks *alloc, VkQueryPool *out) {
    if (__atomic_load_n(&g_observe_qcreate, __ATOMIC_ACQUIRE) && ci &&
        ci->queryType == VK_QUERY_TYPE_TIMESTAMP && ci->queryCount == NVN_GPU_TIMESTAMP_SLOTS) {
        __atomic_fetch_add(&g_fg_ts64_creates, 1, __ATOMIC_RELAXED);
    }
    return __real_vkCreateQueryPool(d, ci, alloc, out);
}

void __wrap_nvn_gpu_pass_begin(nvn_gpu_cmd c, const nvn_gpu_pass_desc *d) {
    if (g_observe_passes) g_pass_begins++;
    __real_nvn_gpu_pass_begin(c, d);
}

int nvn_plat_flag(const char *name, int dflt) {
    if (!name) return dflt;
    if (!strcmp(name, "nvk_seg_prewarm")) return g_prewarm_flag;
    if (!strcmp(name, "nvk_dq")) return g_dq_on;
    return dflt;
}
void nvn_plat_log(int level, const char *cls, const char *text) {
    (void)level; (void)cls; (void)text;
}

// rp_pass.c / rp_res.c 最小外部钩子（rp_exec.c 不编入本夹具）
int rp_tm_on;
static nvn_gpu_cmd g_active_cmd;
void rp_perf_add(int index, uint64_t value) { (void)index; (void)value; }
uint64_t rp_frame(void) { return 0; }
void rp_draw_stats(uint64_t *draws, uint64_t *skips) { if (draws) *draws = 0; if (skips) *skips = 0; }
uint64_t rp_seg_serial(void) { return 1; }
uint64_t rp_sub_serial(void) { return 1; }
int rp_occl_want(void) { return 0; }
void rp_occl_pass_opened(int declared) { (void)declared; }
void rp_occl_pass_closed(void) {}
void rp_occl_pause(nvn_gpu_cmd c) { (void)c; }
int rp_buf_gpu_pending(uint64_t addr, uint64_t size) { (void)addr; (void)size; return 0; }
nvn_gpu_cmd rp_xfer_cmd(uint64_t *last_sub) { if (last_sub) *last_sub = 1; return g_active_cmd; }

void nvn_gpu_seg_cost_take(uint64_t out[8]);

#define REQUIRE(cond) do { \
    if (!(cond)) { fprintf(stderr, "【红】fixture failed line %d: %s\n", __LINE__, #cond); return 1; } \
} while (0)
#define GPU(call) do { \
    nvn_gpu_rc rc_ = (call); \
    if (!nvn_gpu_ok(rc_)) { fprintf(stderr, "【红】gpu failed line %d: rc=%d why=%s\n", __LINE__, rc_.code, err.why); return 1; } \
} while (0)

static int load_spv(const char *path, void **buf, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return 0; }
    *buf = malloc((size_t)sz);
    if (!*buf || fread(*buf, 1, (size_t)sz, f) != (size_t)sz) { free(*buf); fclose(f); return 0; }
    fclose(f);
    *len = (size_t)sz;
    return 1;
}

enum { W = 16, H = 16, BYTES = W * H * 4 };

struct done_rec {
    uint32_t status, nts;
    nvn_gpu_timestamp_result ts[4];
};

static void on_done(void *user, const nvn_gpu_done *d) {
    struct done_rec *r = (struct done_rec *)user;
    r->status = d->status;
    r->nts = d->ntimestamps < 4 ? d->ntimestamps : 4;
    for (uint32_t i = 0; i < r->nts; i++) r->ts[i] = d->timestamps[i];
}

static int check_half_image(const uint8_t rgba[BYTES], const uint8_t left[4], const uint8_t right[4]) {
    for (unsigned y = 0; y < H; y++) {
        for (unsigned x = 0; x < W; x++) {
            const uint8_t *p = rgba + (y * W + x) * 4;
            const uint8_t *w = x < (W / 2) ? left : right;
            if (memcmp(p, w, 4) != 0) {
                fprintf(stderr, "【红】pixel (%u,%u) mismatch: want=%02x%02x%02x%02x got=%02x%02x%02x%02x\n",
                        x, y, w[0], w[1], w[2], w[3], p[0], p[1], p[2], p[3]);
                return 1;
            }
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    // argv: <shader_dir> <mode: on|off|withdraw> <dq: 0|1>
    if (argc != 4) {
        fprintf(stderr, "usage: %s <shader_dir> <on|off|withdraw> <0|1>\n", argv[0]);
        return 2;
    }
    const char *sdir = argv[1];
    const char *mode = argv[2];
    g_dq_on = atoi(argv[3]) != 0;
    const int is_on = !strcmp(mode, "on");
    const int is_off = !strcmp(mode, "off");
    const int is_withdraw = !strcmp(mode, "withdraw");
    if (!is_on && !is_off && !is_withdraw) return 2;
    g_prewarm_flag = is_on ? 1 : 0;
    const int expect_prewarm = is_on || is_withdraw;

    char vp[512], fp[512];
    snprintf(vp, sizeof vp, "%s/fullscreen.vert.spv", sdir);
    snprintf(fp, sizeof fp, "%s/solid_green.frag.spv", sdir);
    void *vspv = NULL, *fspv = NULL;
    size_t vlen = 0, flen = 0;
    REQUIRE(load_spv(vp, &vspv, &vlen) && load_spv(fp, &fspv, &flen));

    struct s2a_vk_device dev = {0};
    char why[256] = "";
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);
    nvn_gpu_open_desc od = {0};
    od.host_device = &dev;
    nvn_gpu_err err = {0};
    GPU(nvn_gpu_open(&od, &err));

    nvn_gpu_caps caps = {0};
    nvn_gpu_caps_get(&caps);
    const int has_ts_cap = (caps.caps & NVN_GPU_CAP_REPORT_TIMESTAMP) != 0;
    REQUIRE(has_ts_cap);

    static const nvn_gpu_layout empty_layout = {0};
    nvn_gpu_shader vs = NULL, fs = NULL;
    nvn_gpu_shader_src vsd = {.stage = NVN_GPU_SH_VS, .kind = NVN_GPU_BLOB_SPIRV, .blob = vspv, .bytes = vlen, .entry = "main", .layout = &empty_layout};
    nvn_gpu_shader_src fsd = {.stage = NVN_GPU_SH_FS, .kind = NVN_GPU_BLOB_SPIRV, .blob = fspv, .bytes = flen, .entry = "main", .layout = &empty_layout};
    GPU(nvn_gpu_shader_load(&vsd, &vs, &err));
    GPU(nvn_gpu_shader_load(&fsd, &fs, &err));

    nvn_gpu_pipe_desc pd = {0};
    pd.st[NVN_GPU_SH_VS].sh = vs;
    pd.st[NVN_GPU_SH_FS].sh = fs;
    pd.prim = NVN_DRAW_PRIMITIVE_TRIANGLES;
    pd.cfmt[0] = NVN_FORMAT_RGBA8;
    pd.samples = 1;
    pd.origin_ll = 1;
    pd.poly.mode = NVN_POLYGON_MODE_FILL;
    pd.color.logic_op = 3;
    pd.chmask.mask = 0xFu;
    nvn_gpu_pipe pipe = NULL;
    GPU(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err));

    nvn_gpu_tex_desc td = {0};
    td.d.width = W; td.d.height = H; td.d.depth = 1; td.d.levels = 1;
    td.d.target = NVN_TEXTURE_TARGET_2D; td.d.format = NVN_FORMAT_RGBA8;
    td.usage = NVN_GPU_TEX_RENDER;
    nvn_gpu_tex tex1 = NULL, tex2 = NULL;
    nvn_gpu_view view1 = NULL, view2 = NULL;
    nvn_gpu_buf rb1 = NULL, rb2 = NULL;
    GPU(nvn_gpu_tex_create(&td, &tex1, &err));
    GPU(nvn_gpu_tex_create(&td, &tex2, &err));
    GPU(nvn_gpu_view_create(tex1, NULL, &view1, &err));
    GPU(nvn_gpu_view_create(tex2, NULL, &view2, &err));
    GPU(nvn_gpu_buf_create(BYTES, NVN_GPU_MEM_SHARED, NULL, &rb1, &err));
    GPU(nvn_gpu_buf_create(BYTES, NVN_GPU_MEM_SHARED, NULL, &rb2, &err));

    // ---- 阶段 1：并发两段同时在途（不先回收段 1），验证 2×64 槽 report_ts 查询池全部命中预热 ----
    { uint64_t z[8]; nvn_gpu_seg_cost_take(z); }
    __atomic_store_n(&g_fg_ts64_creates, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_observe_qcreate, 1, __ATOMIC_RELEASE);

    nvn_gpu_cmd cmd1 = NULL, cmd2 = NULL;
    nvn_gpu_cmd_desc cd = {0};
    GPU(nvn_gpu_cmd_begin(&cd, &cmd1, &err));
    GPU(nvn_gpu_cmd_begin(&cd, &cmd2, &err));

    nvn_gpu_dyn dyn = {.nvp = 1, .vp = {{0, 0, (float)W, (float)H, 0.0f, 1.0f}},
                       .has_sc = 1, .sc = {0, 0, W / 2, H}, .origin_ll = 1};
    nvn_gpu_draw_args draw = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
    NVNcopyRegion reg = {0, 0, 0, W, H, 1};

    nvn_gpu_cmd cmds[2] = {cmd1, cmd2};
    nvn_gpu_tex texs[2] = {tex1, tex2};
    nvn_gpu_view views[2] = {view1, view2};
    nvn_gpu_buf rbs[2] = {rb1, rb2};
    struct done_rec recs[2] = {{0}, {0}};

    for (int i = 0; i < 2; i++) {
        nvn_gpu_pass_desc pass = {
            .ncolor = 1,
            .color = {{.view = views[i], .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE}},
            .w = W, .h = H, .layers = 1,
        };
        pass.color[0].clear.f[0] = 64.0f / 255.0f;
        pass.color[0].clear.f[1] = 128.0f / 255.0f;
        pass.color[0].clear.f[2] = 192.0f / 255.0f;
        pass.color[0].clear.f[3] = 1.0f;
        nvn_gpu_pass_begin(cmds[i], &pass);
        nvn_gpu_timestamp(cmds[i], 0, NVN_COUNTER_TYPE_TIMESTAMP_TOP);
        nvn_gpu_set_pipe(cmds[i], pipe);
        nvn_gpu_set_dyn(cmds[i], &dyn);
        nvn_gpu_draw(cmds[i], &draw);
        nvn_gpu_timestamp(cmds[i], 1, NVN_COUNTER_TYPE_TIMESTAMP);
        nvn_gpu_pass_end(cmds[i]);
        nvn_gpu_copy_tex_buf(cmds[i], texs[i], 0, 0, &reg, rbs[i], 0, W * 4, BYTES);
    }
    GPU(nvn_gpu_cmd_commit(cmd1, 1, on_done, &recs[0], &err));
    GPU(nvn_gpu_cmd_commit(cmd2, 2, on_done, &recs[1], &err));
    GPU(nvn_gpu_fence_wait(2, S2A_TEST_FENCE_NS, &err));
    __atomic_store_n(&g_observe_qcreate, 0, __ATOMIC_RELEASE);

    const uint8_t green[4] = {0, 255, 0, 255};
    const uint8_t bg[4] = {64, 128, 192, 255};
    for (int i = 0; i < 2; i++) {
        REQUIRE(recs[i].status == NVN_GPU_DONE_OK);
        REQUIRE(recs[i].nts >= 2 && recs[i].ts[0].valid && recs[i].ts[1].valid);
        REQUIRE(recs[i].ts[1].host_ns >= recs[i].ts[0].host_ns);
        REQUIRE(check_half_image((const uint8_t *)nvn_gpu_buf_cpu(rbs[i]), green, bg) == 0);
    }

    uint64_t segc[8] = {0};
    nvn_gpu_seg_cost_take(segc);
    const unsigned fg_creates = __atomic_load_n(&g_fg_ts64_creates, __ATOMIC_RELAXED);

    // ---- 阶段 2：真实 rp_pass 挂起清除 + 通道前/通道内 nvn_gpu_timestamp（不调 rp_pass_flush）+ 绘制 + 读回 ----
    static uint8_t guest_mem[65536];
    memset(guest_mem, 0, sizeof guest_mem);
    pool_t pool = {.mem = guest_mem, .size = sizeof guest_mem};
    tex_t rt_tex = {.d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8,
                          .width = W, .height = H, .depth = 1, .levels = 1},
                    .serial = 9001, .pool = &pool, .off = 0, .mem = guest_mem};
    nvn_tex_layout(&rt_tex.d, &rt_tex.L);
    rp_res_reset();
    rp_state_reset();
    rp_pass_reset();

    nvn_gpu_cmd cmd3 = NULL;
    GPU(nvn_gpu_cmd_begin(&cd, &cmd3, &err));
    g_active_cmd = cmd3;
    g_pass_begins = 0;
    g_observe_passes = 1;

    p_set_rt srt = {0};
    srt.n = 1;
    srt.color[0] = &rt_tex;
    rp_pass_set_rt(cmd3, &srt);
    p_clear_color cc = {0};
    cc.index = 0;
    cc.mask = 0xf;
    cc.rgba[0] = 64.0f / 255.0f;
    cc.rgba[1] = 128.0f / 255.0f;
    cc.rgba[2] = 192.0f / 255.0f;
    cc.rgba[3] = 1.0f;
    rp_pass_clear_color(cmd3, &cc, NULL);
    // 关键路径：挂起清除尚未落地时记录时间戳，不调 rp_pass_flush
    nvn_gpu_timestamp(cmd3, 0, NVN_COUNTER_TYPE_TIMESTAMP_TOP);
    rp_pass_prepare_draw(cmd3, 0xfu);
    REQUIRE(rp_pass_begin(cmd3) == 1);
    nvn_gpu_set_pipe(cmd3, pipe);
    nvn_gpu_set_dyn(cmd3, &dyn);
    nvn_gpu_draw(cmd3, &draw);
    // 关键路径：已开渲染通道内再记时间戳，不切通道
    nvn_gpu_timestamp(cmd3, 1, NVN_COUNTER_TYPE_TIMESTAMP);
    rp_pass_flush(cmd3);
    g_observe_passes = 0;

    nvn_gpu_tex host_rt = rp_tex_resolve(&rt_tex, cmd3);
    REQUIRE(host_rt != NULL);
    nvn_gpu_copy_tex_buf(cmd3, host_rt, 0, 0, &reg, rb1, 0, W * 4, BYTES);

    struct done_rec rec3 = {0};
    GPU(nvn_gpu_cmd_commit(cmd3, 3, on_done, &rec3, &err));
    GPU(nvn_gpu_fence_wait(3, S2A_TEST_FENCE_NS, &err));
    g_active_cmd = NULL;

    REQUIRE(rec3.status == NVN_GPU_DONE_OK);
    REQUIRE(rec3.nts >= 2 && rec3.ts[0].valid && rec3.ts[1].valid);
    REQUIRE(rec3.ts[1].host_ns >= rec3.ts[0].host_ns);
    REQUIRE(g_pass_begins == 1);
    REQUIRE(check_half_image((const uint8_t *)nvn_gpu_buf_cpu(rb1), green, bg) == 0);

    printf("report-ts-no-flush mode=%s dq=%d fg_ts64=%u qnew=%llu qreuse=%llu parked_passes=%u\n",
           mode, g_dq_on, fg_creates, (unsigned long long)segc[6], (unsigned long long)segc[7], g_pass_begins);

    rp_res_reset();
    nvn_gpu_buf_release(rb1, NULL, NULL);
    nvn_gpu_buf_release(rb2, NULL, NULL);
    nvn_gpu_view_release(view1);
    nvn_gpu_view_release(view2);
    nvn_gpu_tex_release(tex1);
    nvn_gpu_tex_release(tex2);
    nvn_gpu_shader_release(vs);
    nvn_gpu_shader_release(fs);
    GPU(nvn_gpu_close(5000000000ull, &err));
    s2a_vk_device_destroy(&dev, 1);
    free(vspv);
    free(fspv);

    if (expect_prewarm) {
        if (fg_creates != 0 || segc[6] != 0 || segc[7] < 2) {
            fprintf(stderr, "【红】report_ts prewarm missed expectation: fg_ts64=%u qnew=%llu qreuse=%llu\n",
                    fg_creates, (unsigned long long)segc[6], (unsigned long long)segc[7]);
            return 1;
        }
    } else {
        REQUIRE(fg_creates == 2 && segc[6] == 2 && segc[7] == 0);
    }
    return 0;
}
