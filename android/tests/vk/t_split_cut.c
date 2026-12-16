// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 通道中间交段（活动遮挡查询跨段自然收槽 + 借用反馈快照阻断）的 lavapipe + VVL + SyncVal 夹具。
// 正控：occl-cut / occl-cut-pending / occl-cut-fbcont / fb-borrow-block（DQ=0/1 全绿、0 VVL / 0 SyncVal）。
#include "nvn_backend.h"
#include "vk_die.h"
#include "nvn_plat_vk.h"
#include "nvn_unimpl.h"
#include "vk_device.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

unsigned nvn_gpu_cmd_pass_cut_why(nvn_gpu_cmd ch);

static nvn_gpu_err err;
static int dq_mode;
static unsigned failures, ncases;
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "fixture failed line %d: %s rc=%d why=%s\n", __LINE__, #x, err.rc.code, err.why); s2a_vk_die(2); } } while (0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))
#define EXPECT(cond, ...) do { if (!(cond)) { failures++; printf("  EXPECT 失败 line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

const char *const *nvn_plat_vk_instance_exts(uint32_t *n) { *n = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *w, VkSurfaceKHR *s) { (void)i; (void)w; *s = VK_NULL_HANDLE; return VK_ERROR_EXTENSION_NOT_PRESENT; }
int nvn_plat_window_size(void *w, uint32_t *x, uint32_t *y) { (void)w; (void)x; (void)y; return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *n, int d) {
    if (!strcmp(n, "nvk_dq")) return dq_mode;
    return d;
}
void nvn_plat_log(int l, const char *c, const char *s) { (void)l; fprintf(stderr, "[%s] %s\n", c ? c : "", s ? s : ""); }

struct done_rec { _Atomic int n; uint32_t status, nocc; uint64_t occ[8]; char why[200]; };
static void on_done(void *u, const nvn_gpu_done *d) {
    struct done_rec *r = u;
    r->status = d->status;
    r->nocc = d->nocclusion;
    memset(r->occ, 0, sizeof r->occ);
    if (d->occlusion) memcpy(r->occ, d->occlusion, (d->nocclusion < 8 ? d->nocclusion : 8) * sizeof r->occ[0]);
    snprintf(r->why, sizeof r->why, "%s", d->why ? d->why : "");
    atomic_store(&r->n, 1);
}
static void wait_done(struct done_rec *r, uint64_t sig) {
    GPU(nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &err));
    for (int i = 0; i < 5000 && !atomic_load(&r->n); i++) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); }
    REQUIRE(atomic_load(&r->n) == 1 && r->status == NVN_GPU_DONE_OK);
}

static nvn_gpu_shader load_shader(const char *dir, const char *name, nvn_gpu_stage stage, const nvn_gpu_layout *layout) {
    char path[1024];
    REQUIRE(snprintf(path, sizeof path, "%s/%s.spv", dir, name) < (int)sizeof path);
    FILE *f = fopen(path, "rb"); REQUIRE(f);
    REQUIRE(!fseek(f, 0, SEEK_END));
    long n = ftell(f); REQUIRE(n > 0);
    rewind(f);
    void *data = malloc((size_t)n); REQUIRE(data);
    REQUIRE(fread(data, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    nvn_gpu_shader_src s = {0};
    s.stage = stage; s.kind = NVN_GPU_BLOB_SPIRV; s.entry = "main"; s.blob = data; s.bytes = (size_t)n; s.layout = layout;
    nvn_gpu_shader h = NULL;
    GPU(nvn_gpu_shader_load(&s, &h, &err));
    free(data);
    return h;
}

static void pass_clear(nvn_gpu_cmd cmd, nvn_gpu_view view, float r) {
    nvn_gpu_pass_desc p = {0};
    p.ncolor = 1; p.color[0].view = view; p.color[0].load = NVN_GPU_LOAD_CLEAR; p.color[0].store = NVN_GPU_STORE_STORE;
    p.color[0].clear.f[0] = r; p.color[0].clear.f[3] = 1.0f;
    p.w = p.h = 4; p.layers = 1;
    nvn_gpu_pass_begin(cmd, &p);
    nvn_gpu_pass_end(cmd);
}

static void pass_load(nvn_gpu_cmd cmd, nvn_gpu_view view, int occl) {
    nvn_gpu_pass_desc p = {0};
    p.ncolor = 1; p.color[0].view = view; p.color[0].load = NVN_GPU_LOAD_LOAD; p.color[0].store = NVN_GPU_STORE_STORE;
    p.w = p.h = 4; p.layers = 1; p.occlusion = (uint8_t)occl;
    nvn_gpu_pass_begin(cmd, &p);
}

static unsigned expected_red(unsigned draws) {
    unsigned v = 64;
    for (unsigned i = 0; i < draws; i++) {
        float f = (float)v / 255.0f + 0.25f;
        if (f > 1.0f) f = 1.0f;
        v = (unsigned)(f * 255.0f + 0.5f);
    }
    return v;
}

struct cut_env {
    nvn_gpu_shader vs, fs;
    nvn_gpu_pipe pipe;
    nvn_gpu_tex img, src;
    nvn_gpu_view att, self_samp, src_att, src_samp;
    nvn_gpu_samp sampler;
    nvn_gpu_buf rb;
    nvn_gpu_dyn dyn;
    nvn_gpu_draw_args da;
};

static void env_init(struct cut_env *e, struct s2a_vk_device *device, const char *dir) {
    memset(e, 0, sizeof *e);
    nvn_gpu_open_desc od = {0};
    od.host_device = device; od.app_label = "split-cut";
    GPU(nvn_gpu_open(&od, &err));

    nvn_gpu_layout_ent ent[2] = {{0}};
    ent[0].cls = NVN_GPU_RES_TEX; ent[1].cls = NVN_GPU_RES_SAMP; ent[1].binding = 1;
    for (unsigned i = 0; i < 2; i++) { ent[i].access = NVN_GPU_ACC_R; ent[i].count = 1; ent[i].stages = 1u << NVN_GPU_SH_FS; }
    nvn_gpu_layout layout = {0}; layout.ent = ent; layout.nent = 2;
    e->vs = load_shader(dir, "fullscreen.vert", NVN_GPU_SH_VS, NULL);
    e->fs = load_shader(dir, "feedback.frag", NVN_GPU_SH_FS, &layout);
    nvn_gpu_pipe_desc pd = {0};
    pd.poly.mode = NVN_POLYGON_MODE_FILL; pd.color.logic_op = 3; pd.prim = 4; pd.samples = 1; pd.chmask.mask = 15;
    pd.st[NVN_GPU_SH_VS].sh = e->vs; pd.st[NVN_GPU_SH_FS].sh = e->fs; pd.cfmt[0] = NVN_FORMAT_RGBA8;
    GPU(nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &e->pipe, &err));

    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D; td.d.format = NVN_FORMAT_RGBA8; td.d.width = td.d.height = 4;
    td.d.depth = 1; td.d.levels = 1; td.usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED;
    view_t av = {0}; av.set_layers = 1; av.nlayers = 1; av.set_target = 1; av.target = NVN_TEXTURE_TARGET_2D;
    view_t sv = {0}; sv.set_levels = 1; sv.nlevels = 1;
    GPU(nvn_gpu_tex_create(&td, &e->img, &err)); GPU(nvn_gpu_view_create(e->img, &av, &e->att, &err)); GPU(nvn_gpu_view_create(e->img, &sv, &e->self_samp, &err));
    GPU(nvn_gpu_tex_create(&td, &e->src, &err)); GPU(nvn_gpu_view_create(e->src, &av, &e->src_att, &err)); GPU(nvn_gpu_view_create(e->src, &sv, &e->src_samp, &err));
    samp_par sp = {0}; GPU(nvn_gpu_samp_create(&sp, &e->sampler, &err));
    unsigned char sentinel[80]; memset(sentinel, 0xa5, sizeof sentinel);
    GPU(nvn_gpu_buf_create(sizeof sentinel, NVN_GPU_MEM_SHARED, sentinel, &e->rb, &err));

    e->dyn.nvp = 1; e->dyn.vp[0][2] = e->dyn.vp[0][3] = 4; e->dyn.vp[0][5] = 1; e->dyn.has_sc = 1; e->dyn.sc[2] = e->dyn.sc[3] = 4;
    e->da.prim = 4; e->da.count = 3; e->da.instances = 1;
}

static void env_draw(const struct cut_env *e, nvn_gpu_cmd cmd, nvn_gpu_view samp_view) {
    nvn_gpu_binding b[2] = {{0}};
    b[0].cls = NVN_GPU_RES_TEX; b[0].u.view = samp_view;
    b[1].ent = 1; b[1].cls = NVN_GPU_RES_SAMP; b[1].u.samp = e->sampler;
    nvn_gpu_set_pipe(cmd, e->pipe);
    nvn_gpu_set_dyn(cmd, &e->dyn);
    nvn_gpu_bind(cmd, NVN_GPU_SH_FS, b, 2);
    nvn_gpu_draw(cmd, &e->da);
}

static void env_fini(struct cut_env *e) {
    nvn_gpu_samp_release(e->sampler);
    nvn_gpu_view_release(e->self_samp); nvn_gpu_view_release(e->src_samp);
    nvn_gpu_view_release(e->att); nvn_gpu_view_release(e->src_att);
    nvn_gpu_tex_release(e->img); nvn_gpu_tex_release(e->src);
    nvn_gpu_buf_release(e->rb, NULL, NULL);
    nvn_gpu_shader_release(e->vs); nvn_gpu_shader_release(e->fs);
    GPU(nvn_gpu_close(5000000000ull, &err));
}

// case_id: 0 = occl-cut (N=3 + M=2), 1 = occl-cut-pending (N=0 pending + M=2), 2 = occl-cut-fbcont (反馈续段槽 + 跨段切)
static void run_occl_case(struct s2a_vk_device *device, const char *dir, int case_id) {
    static const char *const names[3] = {"occl-cut", "occl-cut-pending", "occl-cut-fbcont"};
    ncases++;
    struct cut_env e; env_init(&e, device, dir);
    nvn_gpu_view samp_v = (case_id == 2) ? e.self_samp : e.src_samp;
    const unsigned draws_a = (case_id == 0) ? 3u : (case_id == 1) ? 0u : 2u;
    const unsigned draws_b = 2u;
    nvn_gpu_cmd_desc cd = {.occlusion_slots = 4, .label = names[case_id]};

    nvn_gpu_cmd cmd_a = NULL;
    GPU(nvn_gpu_cmd_begin(&cd, &cmd_a, &err));
    EXPECT(nvn_gpu_cmd_pass_cut_why(cmd_a) == 1u && nvn_gpu_cmd_pass_cut_ok(cmd_a) == 0,
           "case=%s pass 外 why=%u ok=%d", names[case_id], nvn_gpu_cmd_pass_cut_why(cmd_a), nvn_gpu_cmd_pass_cut_ok(cmd_a));
    pass_clear(cmd_a, e.att, 0.25f);
    pass_clear(cmd_a, e.src_att, 0.25f);
    pass_load(cmd_a, e.att, 1);
    nvn_gpu_occlusion(cmd_a, 0);
    for (unsigned i = 0; i < draws_a; i++) {
        if (case_id == 2) nvn_gpu_note_texture_barrier(cmd_a);
        env_draw(&e, cmd_a, samp_v);
    }
    EXPECT(nvn_gpu_cmd_pass_cut_why(cmd_a) == 0u && nvn_gpu_cmd_pass_cut_ok(cmd_a) == 1,
           "case=%s 活动遮挡切点 why=%u ok=%d", names[case_id], nvn_gpu_cmd_pass_cut_why(cmd_a), nvn_gpu_cmd_pass_cut_ok(cmd_a));
    nvn_gpu_pass_end(cmd_a);   // 不显式调 nvn_gpu_occlusion(cmd_a, -1)，依赖 pass_end 自然收槽
    struct done_rec da = {0}, db = {0};
    GPU(nvn_gpu_cmd_commit(cmd_a, 1, on_done, &da, &err));

    nvn_gpu_cmd cmd_b = NULL;
    GPU(nvn_gpu_cmd_begin(&cd, &cmd_b, &err));
    pass_load(cmd_b, e.att, 1);
    nvn_gpu_occlusion(cmd_b, 0);
    for (unsigned i = 0; i < draws_b; i++) {
        if (case_id == 2) nvn_gpu_note_texture_barrier(cmd_b);
        env_draw(&e, cmd_b, samp_v);
    }
    nvn_gpu_occlusion(cmd_b, -1);
    nvn_gpu_pass_end(cmd_b);
    nvn_gpu_copy_tex_buf(cmd_b, e.img, 0, 0, NULL, e.rb, 0, 16, 64);
    GPU(nvn_gpu_cmd_commit(cmd_b, 2, on_done, &db, &err));

    wait_done(&da, 1);
    wait_done(&db, 2);
    REQUIRE(nvn_gpu_fence_failed() == 0);
    const uint64_t got_a = da.occ[0], got_b = db.occ[0], sum = got_a + got_b;
    const uint64_t want_a = 16ull * draws_a, want_b = 16ull * draws_b, want_sum = want_a + want_b;
    EXPECT(da.nocc == 4 && db.nocc == 4, "case=%s nocc=%u,%u", names[case_id], da.nocc, db.nocc);
    EXPECT(got_a == want_a && got_b == want_b && sum == want_sum,
           "case=%s 样本 A=%llu(期望 %llu) B=%llu(期望 %llu) 和=%llu(期望 %llu)",
           names[case_id], (unsigned long long)got_a, (unsigned long long)want_a,
           (unsigned long long)got_b, (unsigned long long)want_b,
           (unsigned long long)sum, (unsigned long long)want_sum);
    const unsigned char *bytes = nvn_gpu_buf_cpu(e.rb);
    const unsigned want_r = (case_id == 2) ? expected_red(draws_a + draws_b) : 128u;
    unsigned pixel_bad = 0;
    for (unsigned i = 0; i < 16; i++) {
        const unsigned r = bytes[i * 4];
        if (r + 1u < want_r || r > want_r + 1u || bytes[i * 4 + 1] != 0 || bytes[i * 4 + 2] != 0 || bytes[i * 4 + 3] != 255) pixel_bad++;
    }
    for (unsigned i = 64; i < 80; i++) if (bytes[i] != 0xa5) pixel_bad++;
    EXPECT(pixel_bad == 0, "case=%s pixel_bad=%u want_r=%u got_r=%u", names[case_id], pixel_bad, want_r, bytes[0]);
    printf("split-cut dq=%d case=%s samples=%llu+%llu=%llu(期望 %llu) red=%u pixel-bad=%u\n",
           dq_mode, names[case_id], (unsigned long long)got_a, (unsigned long long)got_b,
           (unsigned long long)sum, (unsigned long long)want_sum, bytes[0], pixel_bad);
    fflush(stdout);
    env_fini(&e);
}

// 借用反馈快照阻断正控：第 1 笔新拍快照（why=0, ok=1），第 2 笔借用快照（why=4, ok=0），第 3 笔非反馈绘制恢复（why=0, ok=1）
static void run_fb_borrow_block(struct s2a_vk_device *device, const char *dir) {
    ncases++;
    struct cut_env e; env_init(&e, device, dir);
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    pass_clear(cmd, e.att, 0.25f);
    pass_clear(cmd, e.src_att, 0.25f);
    pass_load(cmd, e.att, 0);
    env_draw(&e, cmd, e.self_samp);   // 笔 1：新拍反馈快照，不属借用
    EXPECT(nvn_gpu_cmd_pass_cut_why(cmd) == 0u && nvn_gpu_cmd_pass_cut_ok(cmd) == 1,
           "fb-borrow-block 笔 1 新拍 why=%u ok=%d", nvn_gpu_cmd_pass_cut_why(cmd), nvn_gpu_cmd_pass_cut_ok(cmd));
    env_draw(&e, cmd, e.self_samp);   // 笔 2：借用第 1 笔快照 → 必须返回 NVK_CUT_FB_BORROW(4) 且 ok=0
    EXPECT(nvn_gpu_cmd_pass_cut_why(cmd) == 4u && nvn_gpu_cmd_pass_cut_ok(cmd) == 0,
           "fb-borrow-block 笔 2 借用 why=%u ok=%d", nvn_gpu_cmd_pass_cut_why(cmd), nvn_gpu_cmd_pass_cut_ok(cmd));
    env_draw(&e, cmd, e.src_samp);    // 笔 3：非反馈绘制 → feedback_borrowed 清零，恢复可切
    EXPECT(nvn_gpu_cmd_pass_cut_why(cmd) == 0u && nvn_gpu_cmd_pass_cut_ok(cmd) == 1,
           "fb-borrow-block 笔 3 恢复 why=%u ok=%d", nvn_gpu_cmd_pass_cut_why(cmd), nvn_gpu_cmd_pass_cut_ok(cmd));
    nvn_gpu_pass_end(cmd);
    EXPECT(nvn_gpu_cmd_pass_cut_why(cmd) == 1u && nvn_gpu_cmd_pass_cut_ok(cmd) == 0,
           "fb-borrow-block pass_end 后 why=%u ok=%d", nvn_gpu_cmd_pass_cut_why(cmd), nvn_gpu_cmd_pass_cut_ok(cmd));
    struct done_rec dr = {0};
    GPU(nvn_gpu_cmd_commit(cmd, 1, on_done, &dr, &err));
    wait_done(&dr, 1);
    printf("split-cut dq=%d case=fb-borrow-block ok\n", dq_mode);
    fflush(stdout);
    env_fini(&e);
}

int main(int argc, char **argv) {
    if (argc < 3 || argc > 4) return 2;
    dq_mode = atoi(argv[2]);
    const char *mode = argc == 4 ? argv[3] : "all";
    REQUIRE(dq_mode == 0 || dq_mode == 1);
    struct s2a_vk_device device;
    char why[256];
    if (s2a_vk_device_create(&device, why, sizeof why)) { fprintf(stderr, "%s\n", why); return 2; }
    if (!strcmp(mode, "all")) {
        for (int c = 0; c < 3; c++) run_occl_case(&device, argv[1], c);
        run_fb_borrow_block(&device, argv[1]);
    } else if (!strcmp(mode, "--occl-cut")) {
        run_occl_case(&device, argv[1], 0);
    } else if (!strcmp(mode, "--fb-borrow-block")) {
        run_fb_borrow_block(&device, argv[1]);
    } else {
        fprintf(stderr, "unknown mode: %s\n", mode);
        return 2;
    }
    REQUIRE(!s2a_vk_device_destroy(&device, 1));
    printf("split-cut cases=%u failures=%u\n", ncases, failures);
    return failures ? 1 : 0;
}
