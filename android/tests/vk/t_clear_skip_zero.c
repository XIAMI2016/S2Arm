// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Step 2D7-A 合同测试（Mesa lavapipe + VVL + SyncVal，DQ=0/1）：
// 验证：
// 1) 多 mip（16x16 levels=4）颜色目标首次解析：
//    - on（nvk_clear_skip_zero=1）：走 GPU nvn_gpu_tex_zero（vkCmdClearColorImage），CPU tex_upload == 0；
//      mip 0 左半绘制绿 (0,255,0,255)、右半恒为 (0,0,0,0)；mip 1..3 全部恒为 (0,0,0,0)！
//    - off（nvk_clear_skip_zero=0）：走旧 CPU zero_fill（tex_upload == 4），像素逐字节一致。
// 2) 3D 颜色贴图（16x16x4）：on 时 tex_upload == 0，全部 4 层深度片读回恒为 (0,0,0,0)。
// 3) 2D_ARRAY（16x16 layers=4 levels=1）：
//    - 部分层视图（只挂 layer 0）：on 时 tex_upload == 0（GPU 全层清零），layer 0 左半绿右半 0，layers 1..3 恒为 0！
//    - 全层视图（layered=1 覆盖全部 4 层 + 挂起整面清除）：on 时 tex_upload == 0 且不发冗余 vkCmdClearColorImage(0)，
//      4 层全部精确等于挂起清除色 (64,128,192,255)！
// 4) 整面 OP_CLEAR_TEX（单级单层 2D）：on 时 tex_upload == 0 且不发冗余零清，精确等于清除色 (32,96,160,255)；
//    局部 OP_CLEAR_TEX（左半矩形）：右半未清区恒为 (0,0,0,0)，左半为 (32,96,160,255)！
// 5) 深度+模板 D24S8：全清 depth+stencil 后仅清 depth（stencil_mask=0），渲染按 DEPTH_EQUAL + STENCIL_EQUAL 验收，
//    证明未清模板面精确保持且 VVL/SyncVal 0 错。
// 6) mode=withdraw（负对照）：关开关按开期望验收，必须报红退出非零。
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn_backend.h"
#include "vk_die.h"
#include "nvn_plat.h"
#include "vk_device.h"
#include "rp_exec.h"
#include "rp_res.h"
#include "replay_pre_cmd_fixture.h"
#include "rp_state.h"
#include "nvn_tex.h"

extern void __real_nvn_gpu_tex_upload(nvn_gpu_cmd, nvn_gpu_tex, uint32_t, uint32_t, const NVNcopyRegion *, const void *, uint64_t, uint64_t);
extern int __real_nvn_gpu_tex_zero(nvn_gpu_cmd, nvn_gpu_tex);

static int g_skip_zero_flag = 1;
static int g_dq_on = 0;
static int g_observe = 0;
static unsigned g_tex_uploads = 0;
static unsigned g_gpu_zeros = 0;

void __wrap_nvn_gpu_tex_upload(nvn_gpu_cmd c, nvn_gpu_tex t, uint32_t level, uint32_t layer,
                               const NVNcopyRegion *r, const void *src, uint64_t row_bytes, uint64_t image_bytes) {
    if (__atomic_load_n(&g_observe, __ATOMIC_ACQUIRE))
        __atomic_fetch_add(&g_tex_uploads, 1, __ATOMIC_RELAXED);
    __real_nvn_gpu_tex_upload(c, t, level, layer, r, src, row_bytes, image_bytes);
}

int __wrap_nvn_gpu_tex_zero(nvn_gpu_cmd c, nvn_gpu_tex t) {
    int ok = __real_nvn_gpu_tex_zero(c, t);
    if (ok && __atomic_load_n(&g_observe, __ATOMIC_ACQUIRE))
        __atomic_fetch_add(&g_gpu_zeros, 1, __ATOMIC_RELAXED);
    return ok;
}

int nvn_plat_flag(const char *name, int dflt) {
    if (!name) return dflt;
    if (!strcmp(name, "nvk_clear_skip_zero")) return g_skip_zero_flag;
    if (!strcmp(name, "nvk_dq")) return g_dq_on;
    return dflt;
}
void nvn_plat_log(int level, const char *cls, const char *text) {
    (void)level; (void)cls; (void)text;
}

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
static uint8_t g_guest[512 * 1024];
static pool_t g_pool = {.mem = g_guest, .size = sizeof g_guest};

static tex_t mk_guest_tex(uint64_t serial, uint64_t off, uint32_t target, uint32_t fmt,
                          uint32_t w, uint32_t h, uint32_t depth, uint32_t levels) {
    tex_t t = {.d = {.target = target, .format = fmt, .width = w, .height = h,
                     .depth = depth, .levels = levels},
               .serial = serial, .pool = &g_pool, .off = (int64_t)off, .mem = g_guest + off};
    nvn_tex_layout(&t.d, &t.L);
    return t;
}

static int check_solid_wh(const uint8_t *rgba, unsigned w, unsigned h, const uint8_t want[4], const char *tag) {
    for (unsigned i = 0; i < w * h; i++) {
        if (memcmp(rgba + i * 4, want, 4) != 0) {
            const uint8_t *p = rgba + i * 4;
            fprintf(stderr, "【红】%s pixel %u mismatch: want=%02x%02x%02x%02x got=%02x%02x%02x%02x\n",
                    tag, i, want[0], want[1], want[2], want[3], p[0], p[1], p[2], p[3]);
            return 1;
        }
    }
    return 0;
}

static int check_half_wh(const uint8_t *rgba, unsigned w, unsigned h,
                         const uint8_t left[4], const uint8_t right[4], const char *tag) {
    for (unsigned y = 0; y < h; y++) {
        for (unsigned x = 0; x < w; x++) {
            const uint8_t *p = rgba + (y * w + x) * 4;
            const uint8_t *want = x < (w / 2) ? left : right;
            if (memcmp(p, want, 4) != 0) {
                fprintf(stderr, "【红】%s (%u,%u) mismatch: want=%02x%02x%02x%02x got=%02x%02x%02x%02x\n",
                        tag, x, y, want[0], want[1], want[2], want[3], p[0], p[1], p[2], p[3]);
                return 1;
            }
        }
    }
    return 0;
}

static void on_done(void *user, const nvn_gpu_done *d) {
    *(uint32_t *)user = d->status;
}

int main(int argc, char **argv) {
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
    g_skip_zero_flag = is_on ? 1 : 0;
    const int expect_on = is_on || is_withdraw;

    char vp[512], fp[512];
    snprintf(vp, sizeof vp, "%s/fullscreen.vert.spv", sdir);
    snprintf(fp, sizeof fp, "%s/solid_green.frag.spv", sdir);
    void *vspv = NULL, *fspv = NULL;
    size_t vlen = 0, flen = 0;
    REQUIRE(load_spv(vp, &vspv, &vlen) && load_spv(fp, &fspv, &flen));

    struct s2a_vk_device dev = {0};
    char why[256] = "";
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);
    nvn_gpu_open_desc od = {.host_device = &dev};
    nvn_gpu_err err = {0};
    GPU(nvn_gpu_open(&od, &err));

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

    // D24S8 深度+模板测试管线（DEPTH_EQUAL + STENCIL_EQUAL）
    nvn_gpu_pipe_desc dpd = pd;
    dpd.dfmt = NVN_FORMAT_DEPTH24_STENCIL8;
    dpd.sfmt = NVN_FORMAT_DEPTH24_STENCIL8;
    dpd.ds.dt = 1; dpd.ds.dw = 0; dpd.ds.df = NVN_DEPTH_FUNC_EQUAL;
    dpd.ds.st = 1;
    dpd.ds.sf_f = dpd.ds.sf_b = NVN_STENCIL_FUNC_EQUAL;
    dpd.ds.fail_f = dpd.ds.zfail_f = dpd.ds.zpass_f = 1;
    dpd.ds.fail_b = dpd.ds.zfail_b = dpd.ds.zpass_b = 1;
    nvn_gpu_pipe ds_pipe = NULL;
    GPU(nvn_gpu_pipe_get(&dpd, NVN_GPU_PIPE_SYNC, &ds_pipe, &err));

    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create(BYTES * 8, NVN_GPU_MEM_SHARED, NULL, &rb, &err));
    nvn_gpu_dyn dyn_half = {.nvp = 1, .vp = {{0, 0, (float)W, (float)H, 0.0f, 1.0f}},
                            .has_sc = 1, .sc = {0, 0, W / 2, H}, .origin_ll = 1};
    nvn_gpu_dyn dyn_full = {.nvp = 1, .vp = {{0, 0, (float)W, (float)H, 0.0f, 1.0f}},
                            .has_sc = 1, .sc = {0, 0, W, H}, .origin_ll = 1,
                            .st_vmask = {0xff, 0xff}, .st_wmask = {0xff, 0xff}, .st_ref = {0x2A, 0x2A},
                            .ds = dpd.ds, .poly = dpd.poly};
    nvn_gpu_draw_args draw = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .count = 3, .instances = 1};
    const uint8_t zero4[4] = {0, 0, 0, 0};
    const uint8_t green4[4] = {0, 255, 0, 255};
    const uint8_t blue4[4] = {64, 128, 192, 255};
    const uint8_t clear4[4] = {32, 96, 160, 255};

    memset(g_guest, 0, sizeof g_guest);
    rp_res_reset(); rp_state_reset(); rp_pass_reset();
    nvn_gpu_cmd_desc cd = {0};
    uint64_t sig = 0;

    // ---- 1) 多 mip (16x16 levels=4) 颜色目标：mip 0 左半绘制，右半与 mip 1..3 恒为 0 ----
    tex_t mip_t = mk_guest_tex(9101, 0x00000, NVN_TEXTURE_TARGET_2D, NVN_FORMAT_RGBA8, W, H, 1, 4);
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(&cd, &cmd, &err));
    g_active_cmd = cmd;
    __atomic_store_n(&g_tex_uploads, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_gpu_zeros, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_observe, 1, __ATOMIC_RELEASE);

    p_set_rt rt1 = {.n = 1, .color = {&mip_t}};
    rp_pass_set_rt(cmd, &rt1);
    rp_pass_prepare_draw(cmd, 0xfu);
    REQUIRE(rp_pass_begin(cmd) == 1);
    nvn_gpu_set_pipe(cmd, pipe);
    nvn_gpu_set_dyn(cmd, &dyn_half);
    nvn_gpu_draw(cmd, &draw);
    rp_pass_flush(cmd);
    __atomic_store_n(&g_observe, 0, __ATOMIC_RELEASE);
    const unsigned mip_ups = __atomic_load_n(&g_tex_uploads, __ATOMIC_RELAXED);
    const unsigned mip_vkz = __atomic_load_n(&g_gpu_zeros, __ATOMIC_RELAXED);

    nvn_gpu_tex mip_g = rp_tex_resolve(&mip_t, cmd);
    REQUIRE(mip_g != NULL);
    uint64_t off_rb = 0;
    for (uint32_t lv = 0; lv < 4; lv++) {
        uint32_t lw = W >> lv, lh = H >> lv;
        NVNcopyRegion reg = {0, 0, 0, (int32_t)lw, (int32_t)lh, 1};
        nvn_gpu_copy_tex_buf(cmd, mip_g, lv, 0, &reg, rb, off_rb, lw * 4, lw * lh * 4);
        off_rb += lw * lh * 4;
    }
    uint32_t st = 0;
    GPU(nvn_gpu_cmd_commit(cmd, ++sig, on_done, &st, &err));
    GPU(nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &err));
    REQUIRE(st == NVN_GPU_DONE_OK);
    const uint8_t *cpu = (const uint8_t *)nvn_gpu_buf_cpu(rb);
    REQUIRE(check_half_wh(cpu, W, H, green4, zero4, "mip0") == 0);
    off_rb = BYTES;
    for (uint32_t lv = 1; lv < 4; lv++) {
        uint32_t lw = W >> lv, lh = H >> lv;
        REQUIRE(check_solid_wh(cpu + off_rb, lw, lh, zero4, "mipN") == 0);
        off_rb += lw * lh * 4;
    }

    // ---- 2) 3D 贴图 (16x16x4)：全部深度片恒为 0 ----
    tex_t vol_t = mk_guest_tex(9102, 0x10000, NVN_TEXTURE_TARGET_3D, NVN_FORMAT_RGBA8, W, H, 4, 1);
    GPU(nvn_gpu_cmd_begin(&cd, &cmd, &err));
    g_active_cmd = cmd;
    __atomic_store_n(&g_tex_uploads, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_gpu_zeros, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_observe, 1, __ATOMIC_RELEASE);
    nvn_gpu_tex vol_g = rp_tex_resolve(&vol_t, cmd);
    __atomic_store_n(&g_observe, 0, __ATOMIC_RELEASE);
    const unsigned vol_ups = __atomic_load_n(&g_tex_uploads, __ATOMIC_RELAXED);
    const unsigned vol_vkz = __atomic_load_n(&g_gpu_zeros, __ATOMIC_RELAXED);
    REQUIRE(vol_g != NULL);
    NVNcopyRegion vreg = {0, 0, 0, W, H, 4};
    nvn_gpu_copy_tex_buf(cmd, vol_g, 0, 0, &vreg, rb, 0, W * 4, BYTES * 4);
    st = 0;
    GPU(nvn_gpu_cmd_commit(cmd, ++sig, on_done, &st, &err));
    GPU(nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &err));
    REQUIRE(st == NVN_GPU_DONE_OK);
    REQUIRE(check_solid_wh(cpu, W, H * 4, zero4, "vol3d") == 0);

    // ---- 3) 2D_ARRAY (16x16 layers=4)：(a) 部分层视图未清层恒为 0；(b) 全层挂起清屏零冗余 ----
    tex_t arr_part = mk_guest_tex(9103, 0x20000, NVN_TEXTURE_TARGET_2D_ARRAY, NVN_FORMAT_RGBA8, W, H, 4, 1);
    GPU(nvn_gpu_cmd_begin(&cd, &cmd, &err));
    g_active_cmd = cmd;
    __atomic_store_n(&g_tex_uploads, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_gpu_zeros, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_observe, 1, __ATOMIC_RELEASE);
    p_set_rt rt_ap = {.n = 1, .color = {&arr_part}};
    rp_pass_set_rt(cmd, &rt_ap);
    rp_pass_prepare_draw(cmd, 0xfu);
    REQUIRE(rp_pass_begin(cmd) == 1);
    nvn_gpu_set_pipe(cmd, pipe);
    nvn_gpu_set_dyn(cmd, &dyn_half);
    nvn_gpu_draw(cmd, &draw);
    rp_pass_flush(cmd);
    __atomic_store_n(&g_observe, 0, __ATOMIC_RELEASE);
    const unsigned arrp_ups = __atomic_load_n(&g_tex_uploads, __ATOMIC_RELAXED);
    const unsigned arrp_vkz = __atomic_load_n(&g_gpu_zeros, __ATOMIC_RELAXED);
    nvn_gpu_tex arrp_g = rp_tex_resolve(&arr_part, cmd);
    for (uint32_t ly = 0; ly < 4; ly++) {
        NVNcopyRegion reg = {0, 0, 0, W, H, 1};
        nvn_gpu_copy_tex_buf(cmd, arrp_g, 0, ly, &reg, rb, (uint64_t)ly * BYTES, W * 4, BYTES);
    }
    st = 0;
    GPU(nvn_gpu_cmd_commit(cmd, ++sig, on_done, &st, &err));
    GPU(nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &err));
    REQUIRE(st == NVN_GPU_DONE_OK);
    REQUIRE(check_half_wh(cpu, W, H, green4, zero4, "arr_part_l0") == 0);
    for (uint32_t ly = 1; ly < 4; ly++)
        REQUIRE(check_solid_wh(cpu + ly * BYTES, W, H, zero4, "arr_part_lN") == 0);

    tex_t arr_full = mk_guest_tex(9104, 0x30000, NVN_TEXTURE_TARGET_2D_ARRAY, NVN_FORMAT_RGBA8, W, H, 4, 1);
    GPU(nvn_gpu_cmd_begin(&cd, &cmd, &err));
    g_active_cmd = cmd;
    __atomic_store_n(&g_tex_uploads, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_gpu_zeros, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_observe, 1, __ATOMIC_RELEASE);
    rp_pass_want_layered(cmd, 1);
    p_set_rt rt_af = {.n = 1, .color = {&arr_full}};
    rp_pass_set_rt(cmd, &rt_af);
    p_clear_color cc_af = {.index = 0, .mask = 0xf, .rgba = {64.0f/255.0f, 128.0f/255.0f, 192.0f/255.0f, 1.0f}};
    rp_pass_clear_color(cmd, &cc_af, NULL);
    rp_pass_prepare_draw(cmd, 0xfu);
    REQUIRE(rp_pass_begin(cmd) == 1);
    rp_pass_flush(cmd);
    rp_pass_want_layered(cmd, 0);
    __atomic_store_n(&g_observe, 0, __ATOMIC_RELEASE);
    const unsigned arrf_ups = __atomic_load_n(&g_tex_uploads, __ATOMIC_RELAXED);
    const unsigned arrf_vkz = __atomic_load_n(&g_gpu_zeros, __ATOMIC_RELAXED);
    nvn_gpu_tex arrf_g = rp_tex_resolve(&arr_full, cmd);
    for (uint32_t ly = 0; ly < 4; ly++) {
        NVNcopyRegion reg = {0, 0, 0, W, H, 1};
        nvn_gpu_copy_tex_buf(cmd, arrf_g, 0, ly, &reg, rb, (uint64_t)ly * BYTES, W * 4, BYTES);
    }
    st = 0;
    GPU(nvn_gpu_cmd_commit(cmd, ++sig, on_done, &st, &err));
    GPU(nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &err));
    REQUIRE(st == NVN_GPU_DONE_OK);
    for (uint32_t ly = 0; ly < 4; ly++)
        REQUIRE(check_solid_wh(cpu + ly * BYTES, W, H, blue4, "arr_full_lN") == 0);

    // ---- 4) OP_CLEAR_TEX：整面零冗余；局部矩形未清区恒为 0 ----
    tex_t ct_whole = mk_guest_tex(9105, 0x40000, NVN_TEXTURE_TARGET_2D, NVN_FORMAT_RGBA8, W, H, 1, 1);
    tex_t ct_part = mk_guest_tex(9106, 0x44000, NVN_TEXTURE_TARGET_2D, NVN_FORMAT_RGBA8, W, H, 1, 1);
    GPU(nvn_gpu_cmd_begin(&cd, &cmd, &err));
    g_active_cmd = cmd;
    __atomic_store_n(&g_tex_uploads, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_gpu_zeros, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_observe, 1, __ATOMIC_RELEASE);
    p_clear_tex op_w = {.tex = &ct_whole, .r = {0, 0, 0, W, H, 1}, .mask = 0xf,
                        .value_type = CLEAR_TEX_FLOAT, .c.f = {32.0f/255.0f, 96.0f/255.0f, 160.0f/255.0f, 1.0f}};
    rp_op_clear_tex(cmd, &op_w, NULL);
    rp_pass_flush(cmd);
    __atomic_store_n(&g_observe, 0, __ATOMIC_RELEASE);
    const unsigned ctw_ups = __atomic_load_n(&g_tex_uploads, __ATOMIC_RELAXED);
    const unsigned ctw_vkz = __atomic_load_n(&g_gpu_zeros, __ATOMIC_RELAXED);

    p_clear_tex op_p = {.tex = &ct_part, .r = {0, 0, 0, W / 2, H, 1}, .mask = 0xf,
                        .value_type = CLEAR_TEX_FLOAT, .c.f = {32.0f/255.0f, 96.0f/255.0f, 160.0f/255.0f, 1.0f}};
    rp_op_clear_tex(cmd, &op_p, NULL);
    rp_pass_flush(cmd);
    NVNcopyRegion reg1 = {0, 0, 0, W, H, 1};
    nvn_gpu_copy_tex_buf(cmd, rp_tex_resolve(&ct_whole, cmd), 0, 0, &reg1, rb, 0, W * 4, BYTES);
    nvn_gpu_copy_tex_buf(cmd, rp_tex_resolve(&ct_part, cmd), 0, 0, &reg1, rb, BYTES, W * 4, BYTES);
    st = 0;
    GPU(nvn_gpu_cmd_commit(cmd, ++sig, on_done, &st, &err));
    GPU(nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &err));
    REQUIRE(st == NVN_GPU_DONE_OK);
    REQUIRE(check_solid_wh(cpu, W, H, clear4, "ct_whole") == 0);
    REQUIRE(check_half_wh(cpu + BYTES, W, H, clear4, zero4, "ct_part") == 0);

    // ---- 5) D24S8 仅清 depth 不清 stencil：模板面精确保持 0x2A ----
    tex_t ds_col = mk_guest_tex(9107, 0x48000, NVN_TEXTURE_TARGET_2D, NVN_FORMAT_RGBA8, W, H, 1, 1);
    tex_t ds_tex = mk_guest_tex(9108, 0x4C000, NVN_TEXTURE_TARGET_2D, NVN_FORMAT_DEPTH24_STENCIL8, W, H, 1, 1);
    GPU(nvn_gpu_cmd_begin(&cd, &cmd, &err));
    g_active_cmd = cmd;
    p_set_rt rt_ds = {.n = 1, .color = {&ds_col}, .depth = &ds_tex};
    rp_pass_set_rt(cmd, &rt_ds);
    p_clear_color cc_ds0 = {.index = 0, .mask = 0xf, .rgba = {64.0f/255.0f, 128.0f/255.0f, 192.0f/255.0f, 1.0f}};
    p_clear_ds cd_both = {.depth = 0.5f, .depth_mask = 1, .stencil = 0x2A, .stencil_mask = 0xff};
    rp_pass_clear_color(cmd, &cc_ds0, NULL);
    rp_pass_clear_ds(cmd, &cd_both, NULL);
    rp_pass_flush(cmd);
    // 第二遍：只清深度到 0.0（fullscreen.vert 输出 z=0.0），stencil_mask=0 保持 0x2A
    p_clear_ds cd_donly = {.depth = 0.0f, .depth_mask = 1, .stencil = 0x00, .stencil_mask = 0};
    rp_pass_clear_ds(cmd, &cd_donly, NULL);
    rp_pass_prepare_draw(cmd, 0xfu);
    REQUIRE(rp_pass_begin(cmd) == 1);
    nvn_gpu_set_pipe(cmd, ds_pipe);
    nvn_gpu_set_dyn(cmd, &dyn_full);
    nvn_gpu_draw(cmd, &draw);
    rp_pass_flush(cmd);
    nvn_gpu_copy_tex_buf(cmd, rp_tex_resolve(&ds_col, cmd), 0, 0, &reg1, rb, 0, W * 4, BYTES);
    st = 0;
    GPU(nvn_gpu_cmd_commit(cmd, ++sig, on_done, &st, &err));
    GPU(nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &err));
    REQUIRE(st == NVN_GPU_DONE_OK);
    REQUIRE(check_solid_wh(cpu, W, H, green4, "d24s8_keep_stencil") == 0);

    printf("clear-skip-zero mode=%s dq=%d mip=%u/%u vol=%u/%u arrp=%u/%u arrf=%u/%u ctw=%u/%u\n",
           mode, g_dq_on, mip_ups, mip_vkz, vol_ups, vol_vkz, arrp_ups, arrp_vkz, arrf_ups, arrf_vkz, ctw_ups, ctw_vkz);

    g_active_cmd = NULL;
    rp_res_reset();
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_shader_release(vs);
    nvn_gpu_shader_release(fs);
    GPU(nvn_gpu_close(5000000000ull, &err));
    s2a_vk_device_destroy(&dev, 1);
    free(vspv); free(fspv);

    if (expect_on) {
        if (mip_ups != 0 || mip_vkz != 1 || vol_ups != 0 || vol_vkz != 1 ||
            arrp_ups != 0 || arrp_vkz != 1 || arrf_ups != 0 || arrf_vkz != 0 ||
            ctw_ups != 0 || ctw_vkz != 0) {
            fprintf(stderr, "【红】clear_skip_zero missed expectation: mip=%u/%u vol=%u/%u arrp=%u/%u arrf=%u/%u ctw=%u/%u\n",
                    mip_ups, mip_vkz, vol_ups, vol_vkz, arrp_ups, arrp_vkz, arrf_ups, arrf_vkz, ctw_ups, ctw_vkz);
            return 1;
        }
    } else {
        REQUIRE(mip_ups == 4 && mip_vkz == 0 && vol_ups == 1 && vol_vkz == 0 &&
                arrp_ups == 4 && arrp_vkz == 0 && arrf_ups == 4 && arrf_vkz == 0 &&
                ctw_ups == 1 && ctw_vkz == 0);
    }
    return 0;
}
