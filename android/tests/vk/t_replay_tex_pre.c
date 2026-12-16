// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 门禁间接：android/tests/vk/standalone/replay-tex-pre.sh 编译并运行本 Vulkan VVL+SyncVal 独立夹具。
// 验证：真实 Vulkan 后端（DQ=0/1）+ 真实 nvn_dirty 写保护 + Khronos Validation & SyncVal 下：
//   1. 首局 40ms 触发录制 <cache_dir>/tex_pre.tsv（v2）+ 65536 像素读回全对；
//   2. 次局双指纹校验（稳定 A 经 post-commit 旁路段预上传并排空待转布局表，写入抖动 B 被拒预传）；
//   3. 首次真用 A 零重传且 65536 像素全对；
//   4. 预上传后 CPU 真实写脏 A（触发 mprotect 脏页追踪），下次使用自动重传且 65536 像素全匹配新色；
//   5. nvk_tex_pre=0 撤回负对照：像素仍全对，预上传期望必红。
#define nvn_plat_flag backend_fixture_flag
#define main backend_fixture_main
#include "t_backend_vk.c"
#undef main
#undef nvn_plat_flag

#include "nvn_plat.h"
#include "nvn_mtl.h"
#include "rp_exec.h"
#include "rp_res.h"
#include "rp_state.h"
#include "nvn_dirty.h"
#include "nvn_tex.h"
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

void nvn_be_set_frame(uint64_t f);

static int (*g_fault_hook)(void *, int, void *);
void dm_fault_hook_register(int (*fn)(void *addr, int is_write, void *uc)) { g_fault_hook = fn; }
void dm_guest_write_prep_register(void (*fn)(void *addr, size_t len)) { (void)fn; }
static void on_dirty_sig(int s, siginfo_t *si, void *uc) {
    if (g_fault_hook && g_fault_hook(si->si_addr, 1, uc)) return;
    signal(s, SIG_DFL);
}

int rp_tm_on;
static int g_mode = 1;
static char g_cache_dir[512];
static uint64_t g_sub_ser = 1;
static uint64_t g_seg_ser = 1;
static uint64_t g_fence_val = 0;
static nvn_gpu_cmd g_active_cmd = NULL;
static uint64_t g_mock_now = 10000000000ull;
static uint64_t g_upload_tick_ns = 0;

uint64_t rp_tex_pre_now_ns(void) {
    uint64_t v = g_mock_now;
    g_mock_now += g_upload_tick_ns;
    return v;
}

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_tex_pre")) return g_mode;
    if (!strcmp(name, "nvk_tex_pre_diag")) return 0;
    if (!strcmp(name, "nvk_tex_byte_equal")) return 0;
    return backend_fixture_flag(name, dflt);
}

const char *nvn_plat_dir(int which) {
    return (which == NVN_PLAT_DIR_CACHE && g_cache_dir[0]) ? g_cache_dir : NULL;
}

void rp_perf_add(int index, uint64_t value) { (void)index; (void)value; }
uint64_t rp_seg_serial(void) { return g_seg_ser; }
uint64_t rp_sub_serial(void) { return g_sub_ser; }
int rp_hot_own(void) { return 0; }
int rp_in_submit(void) { return 0; }
void rp_draw_stats(uint64_t *draws, uint64_t *skips) { if (draws) *draws = 0; if (skips) *skips = 0; }
int rp_buf_gpu_pending(uint64_t addr, uint64_t size) { (void)addr; (void)size; return 0; }
void rp_buf_pool_gone(const void *mem) { (void)mem; }
void rp_exec_reset(void) {}
void rp_draw_reset(void) {}
void rp_shader_reset(void) {}
void rp_pass_reset(void) {}
void rp_buf_reset(void) {}
double rp_gpu_frame_ms(uint64_t f) { (void)f; return -1.0; }
uint64_t nvn_be_last_fence(void) { return g_fence_val; }
int nvn_be_wait(uint64_t f, uint64_t timeout_ns) {
    nvn_gpu_err err = {0};
    return OK(nvn_gpu_fence_wait(f, timeout_ns, &err));
}
uint64_t rp_shader_compiled_programs(void) { return 0; }
uint64_t rp_shader_compile_ns(void) { return 0; }
nvn_gpu_cmd rp_side_begin(const char *label) { (void)label; return NULL; }
uint64_t rp_side_commit(nvn_gpu_cmd c) { (void)c; return 0; }
nvn_gpu_cmd rp_pre_cmd(void) { return g_active_cmd; }
uint64_t rp_pre_flush(void) { return 0; }
int rp_sub_defer(void (*fn)(void *arg, int ok), void *arg) { if (fn) fn(arg, 1); return 1; }
int rp_buf_resolve(nvn_gpu_cmd c, uint64_t addr, uint64_t len, nvn_gpu_buf *buf, uint64_t *off) {
    (void)c; (void)addr; (void)len; (void)buf; (void)off; return 0;
}
uint64_t rp_buf_gpu_write_note(uint64_t addr, uint64_t len, uint64_t *pool_key) {
    (void)addr; (void)len; if (pool_key) *pool_key = 0; return 0;
}

nvn_gpu_cmd rp_xfer_cmd(uint64_t *last_sub) {
    *last_sub = g_sub_ser;
    return g_active_cmd;
}

static void post_done(void *user, const nvn_gpu_done *d) {
    (void)user;
    if (d->status == NVN_GPU_DONE_FAILED) CHECK(0, "post-sub failed: %s", d->why ? d->why : "?");
}

nvn_gpu_cmd rp_post_sub_begin(const char *label, uint64_t *sub_serial_out) {
    nvn_gpu_err err = {0};
    nvn_gpu_cmd_desc d = {0, label};
    nvn_gpu_cmd c = NULL;
    if (!OK(nvn_gpu_cmd_begin(&d, &c, &err)) || !c) return NULL;
    g_sub_ser++;
    if (sub_serial_out) *sub_serial_out = g_sub_ser;
    return c;
}

int rp_post_sub_commit(nvn_gpu_cmd c) {
    nvn_gpu_err err = {0};
    g_fence_val += 64;
    return OK(nvn_gpu_cmd_commit(c, g_fence_val, post_done, NULL, &err));
}

void rp_post_sub_abort(nvn_gpu_cmd c) {
    if (c) nvn_gpu_cmd_abort(c);
}

enum { TW = 256, TH = 256 };

static tex_t make_rgba8_tex(pool_t *pool, uint64_t ser, uint64_t off, const uint8_t rgba[4]) {
    tex_t t;
    memset(&t, 0, sizeof t);
    t.magic = MAGIC('T', 'E', 'X', 0);
    t.d.target = NVN_TEXTURE_TARGET_2D;
    t.d.format = NVN_FORMAT_RGBA8;
    t.d.width = TW;
    t.d.height = TH;
    t.d.depth = 1;
    t.d.levels = 1;
    t.d.samples = 1;
    t.has_layout = 1;
    t.pool = pool;
    t.off = (int64_t)off;
    t.mem = pool->mem + off;
    t.serial = ser;
    nvn_tex_layout(&t.d, &t.L);
    CHECK(t.L.size == (uint64_t)TW * TH * 4u, "expected 256x256 RGBA8 size=262144 got=%llu", (unsigned long long)t.L.size);
    for (uint64_t i = 0; i < t.L.size; i += 4) memcpy(t.mem + i, rgba, 4);
    return t;
}

static void readback_and_verify(const tex_t *t, const uint8_t want[4], const char *label) {
    nvn_gpu_err err = {0};
    nvn_gpu_buf rb = NULL;
    CHECK(OK(nvn_gpu_buf_create((uint64_t)TW * TH * 4u, NVN_GPU_MEM_SHARED, NULL, &rb, &err)), "%s create rb: %s", label, err.why);
    nvn_gpu_cmd_desc cd = {0, label};
    nvn_gpu_cmd cmd = NULL;
    CHECK(OK(nvn_gpu_cmd_begin(&cd, &cmd, &err)), "%s cmd begin: %s", label, err.why);
    g_active_cmd = cmd;
    g_sub_ser++;
    g_seg_ser++;
    nvn_gpu_tex g = rp_tex_resolve(t, cmd);
    CHECK(g != NULL, "%s resolve", label);
    const NVNcopyRegion reg = {0, 0, 0, TW, TH, 1};
    if (g && rb) nvn_gpu_copy_tex_buf(cmd, g, 0, 0, &reg, rb, 0, TW * 4u, (uint64_t)TW * TH * 4u);
    g_active_cmd = NULL;
    g_fence_val += 64;
    const uint64_t f = g_fence_val;
    CHECK(OK(nvn_gpu_cmd_commit(cmd, f, post_done, NULL, &err)), "%s commit: %s", label, err.why);
    CHECK(OK(nvn_gpu_fence_wait(f, S2A_TEST_FENCE_NS, &err)), "%s wait: %s", label, err.why);
    const uint8_t *px = buf_cpu(rb);
    unsigned good = 0;
    if (px) for (unsigned i = 0; i < TW * TH; i++) good += !memcmp(px + (size_t)i * 4u, want, 4);
    CHECK(good == TW * TH, "%s pixels=%u/%u", label, good, (unsigned)(TW * TH));
    nvn_gpu_buf_release(rb, NULL, NULL);
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: %s <cache_dir> <mode:0|1> <expect_pre:0|1>\n", argv[0]);
        return 2;
    }
    snprintf(g_cache_dir, sizeof g_cache_dir, "%s", argv[1]);
    const int test_mode = atoi(argv[2]);
    const int expect_pre = atoi(argv[3]);

    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) { fprintf(stderr, "device: %s\n", why); return 2; }
    g_desc = (nvn_gpu_open_desc){.host_device = &g_dev, .app_label = "replay-tex-pre"};
    if (!open_backend()) return 2;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_dirty_sig;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    const size_t psz = 2u << 20;
    uint8_t *mem = mmap(NULL, psz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mem != MAP_FAILED, "mmap guest pool");
    nvn_dirty_add_range(mem, psz);
    pool_t pool = {.magic = MAGIC('P', 'O', 'O', 'L'), .mem = mem, .size = psz};

    const uint8_t c1[4] = {0x12, 0x34, 0x56, 0xFF};
    const uint8_t c2[4] = {0x9A, 0xBC, 0xDE, 0xFF};
    const uint8_t c_jit[4] = {0x44, 0x88, 0xCC, 0xFF};

    // Run 1：总是以 mode=2（仅录制）生成真实 tex_pre.tsv，覆盖 A 与 B
    g_mode = 2;
    nvn_be_set_frame(1);
    nvn_be_pool_add(mem, psz);
    tex_t a1 = make_rgba8_tex(&pool, 100, 0, c1);
    tex_t b1 = make_rgba8_tex(&pool, 101, 512u << 10, c_jit);
    nvn_be_tex_init(&a1);
    nvn_be_tex_init(&b1);
    g_upload_tick_ns = 45000000ull; // 触发 >=40ms 录制门槛
    readback_and_verify(&a1, c1, "run1-a");
    readback_and_verify(&b1, c_jit, "run1-b");
    g_upload_tick_ns = 0;
    rp_tex_pre_frame_end();
    struct rp_tex_pre_stats st;
    rp_tex_pre_get_stats(&st);
    CHECK(st.rec_frames == 1 && st.save_count == 1 && st.saved_entries == 2,
          "run1 recorded=%llu saves=%llu entries=%llu",
          (unsigned long long)st.rec_frames, (unsigned long long)st.save_count, (unsigned long long)st.saved_entries);
    nvn_be_tex_release(&a1);
    nvn_be_tex_release(&b1);
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);
    rp_res_reset();

    // Run 2：按传入 mode（1 或 0）跑双指纹预上传 + 真 Vulkan 读回 + 预传后 CPU 写脏重传
    g_mode = test_mode;
    g_mock_now = 20000000000ull;
    g_upload_tick_ns = 0;
    nvn_be_pool_add(mem, psz);
    tex_t a2 = make_rgba8_tex(&pool, 200, 0, c1);
    tex_t b2 = make_rgba8_tex(&pool, 201, 512u << 10, c_jit);
    nvn_be_tex_init(&a2);
    nvn_be_tex_init(&b2);

    // 帧 1：第 1 次指纹轮询
    nvn_be_set_frame(1);
    g_mock_now += 16000000ull;
    rp_tex_pre_tick();
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 0, "poll1 must not preupload yet (pre_n=%llu)", (unsigned long long)st.pre_n);

    // 在第 2 次轮询前写抖动 B，保持 A 稳定
    b2.mem[0] ^= 0xFFu;
    nvn_be_set_frame(2);
    g_mock_now += 16000000ull;
    rp_tex_pre_tick();
    rp_tex_pre_get_stats(&st);
    CHECK((st.pre_n == 1) == (expect_pre != 0),
          "preupload behavior mode=%d expect=%d pre_n=%llu", test_mode, expect_pre, (unsigned long long)st.pre_n);

    // 帧 3：真实首次使用 A → expect_pre=1 时零额外上传、像素 100% 匹配 c1、VVL+SyncVal 0 错
    const uint64_t up_before = rp_res_uploads();
    nvn_be_set_frame(3);
    readback_and_verify(&a2, c1, "run2-first-use-a");
    const uint64_t up_delta = rp_res_uploads() - up_before;
    CHECK((up_delta == 0) == (expect_pre != 0),
          "first-use upload skip mode=%d expect=%d delta=%llu", test_mode, expect_pre, (unsigned long long)up_delta);

    // 帧 4：预上传并首次使用后，CPU 真实改写 A 内存（触发 mprotect SIGSEGV 脏页记录）→ 自动重传且像素全匹配 c2
    for (uint64_t i = 0; i < a2.L.size; i += 4) memcpy(a2.mem + i, c2, 4);
    const uint64_t up_before_dirty = rp_res_uploads();
    nvn_be_set_frame(4);
    readback_and_verify(&a2, c2, "run2-dirty-reupload-a");
    CHECK(rp_res_uploads() == up_before_dirty + 1, "dirty write must trigger reupload");

    nvn_be_tex_release(&a2);
    nvn_be_tex_release(&b2);
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);
    rp_res_reset();

    nvn_dirty_remove_range(mem);
    munmap(mem, psz);

    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close: %s", err.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy device");
    printf("replay-tex-pre Vulkan mode=%d expect=%d failures=%d\n", test_mode, expect_pre, g_fail);
    return g_fail ? 1 : 0;
}
