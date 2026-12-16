// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Real-Vulkan contract fixture for Step 2D4-B (backend_vulkan_rp_pre.inc):
//   1) Session 1: opens 3 distinct render passes (RGBA8 clear, RGBA8+D32F load/clear, RGBA16F clear),
//      verifies exact pixel readback, and flushes <cache_dir>/rp_pre.tsv on close.
//   2) Session 2 (same cache_dir, nvk_rp_pre=1): background worker asynchronously prewarms all 3
//      VkRenderPass objects into g_pc_rp (pre_ok>=3); foreground nvn_gpu_pass_begin hits all 3
//      with 0 foreground vkCreateRenderPass calls (fg_rp==0, pre_hit>=3) and exact pixel readback.
//   3) Session 3 (kill-switch nvk_rp_pre=0): verifies pre_ok==0, pre_hit==0, and foreground calls
//      vkCreateRenderPass normally (fg_rp>=3).
//   4) Runs under both nvk_dq=1 and nvk_dq=0 with Khronos VVL + SyncVal (0 errors).
#include "nvn_backend.h"
#include "nvn_plat_vk.h"
#include "vk_device.h"
#include "vk_die.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    RPP_STAT_MANIFEST_ROWS,
    RPP_STAT_PRE_OK,
    RPP_STAT_PRE_HIT,
    RPP_STAT_SAVED_ROWS,
    RPP_STAT_N
};

extern void nvn_vk_rp_pre_stats(uint64_t out[RPP_STAT_N]) __attribute__((weak));

static nvn_gpu_err err;
static int g_dq_mode = 1;
static int g_rpp_flag = 1;
static unsigned g_failures = 0;
static uint64_t g_sig = 0;
static pthread_t g_main_tid;
static _Atomic int g_count_fg;
static _Atomic unsigned g_fg_create_rp;

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "rp-pre failed line %d: %s rc=%d why=%s\n", __LINE__, #x, err.rc.code, err.why); s2a_vk_die(2); } } while (0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))
#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL " __VA_ARGS__); fprintf(stderr, "\n"); g_failures++; } } while (0)

// ---- Platform stubs ----
const char *const *nvn_plat_vk_instance_exts(uint32_t *n) { *n = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *w, VkSurfaceKHR *s) { (void)i; (void)w; *s = VK_NULL_HANDLE; return VK_ERROR_EXTENSION_NOT_PRESENT; }
int nvn_plat_window_size(void *w, uint32_t *x, uint32_t *y) { (void)w; (void)x; (void)y; return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *n, int d) {
    if (!strcmp(n, "nvk_dq")) return g_dq_mode;
    if (!strcmp(n, "nvk_rp_pre")) return g_rpp_flag;
    if (!strcmp(n, "nvk_pass_cache")) return 1;
    if (!strcmp(n, "nvk_tex_upload_pool")) return 0;
    if (!strcmp(n, "nvk_stg_pretouch")) return 0;
    if (!strcmp(n, "nvk_pipe_cache")) return 0;
    return d;
}
void nvn_plat_log(int l, const char *c, const char *s) {
    (void)l;
    fprintf(stderr, "[%s] %s\n", c ? c : "", s ? s : "");
}

extern __typeof__(vkCreateRenderPass) __real_vkCreateRenderPass, __wrap_vkCreateRenderPass;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateRenderPass(VkDevice d, const VkRenderPassCreateInfo *ci,
                                                         const VkAllocationCallbacks *ac, VkRenderPass *rp) {
    if (atomic_load_explicit(&g_count_fg, memory_order_acquire) && pthread_equal(pthread_self(), g_main_tid))
        atomic_fetch_add_explicit(&g_fg_create_rp, 1, memory_order_relaxed);
    return __real_vkCreateRenderPass(d, ci, ac, rp);
}

static void on_done_ok(void *u, const nvn_gpu_done *d) {
    (void)u;
    REQUIRE(d->status == NVN_GPU_DONE_OK);
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000l };
    nanosleep(&ts, NULL);
}

static nvn_gpu_tex make_tex(uint32_t fmt, uint32_t usage) {
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D;
    td.d.format = fmt;
    td.d.width = 16;
    td.d.height = 16;
    td.d.depth = 1;
    td.d.levels = 1;
    td.d.samples = 1;
    td.usage = usage;
    nvn_gpu_tex t = NULL;
    GPU(nvn_gpu_tex_create(&td, &t, &err));
    return t;
}

static void run_3_passes(const char *tag, float r, float g, float b) {
    nvn_gpu_tex c8 = make_tex(NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_RENDER);
    nvn_gpu_tex d32 = make_tex(NVN_FORMAT_DEPTH32F, NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_RENDER);
    nvn_gpu_tex c16 = make_tex(NVN_FORMAT_RGBA16F, NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_RENDER);
    nvn_gpu_view vc8 = NULL, vd32 = NULL, vc16 = NULL;
    GPU(nvn_gpu_view_create(c8, NULL, &vc8, &err));
    GPU(nvn_gpu_view_create(d32, NULL, &vd32, &err));
    GPU(nvn_gpu_view_create(c16, NULL, &vc16, &err));
    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create(16, NVN_GPU_MEM_SHARED, NULL, &rb, &err));
    memset(nvn_gpu_buf_cpu(rb), 0x22, 16);

    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));

    // Pass 1: RGBA8 color-only CLEAR/STORE
    nvn_gpu_pass_desc p1 = {0};
    p1.ncolor = 1; p1.w = 16; p1.h = 16; p1.layers = 1;
    p1.color[0].view = vc8;
    p1.color[0].load = NVN_GPU_LOAD_CLEAR;
    p1.color[0].store = NVN_GPU_STORE_STORE;
    p1.color[0].clear.f[0] = r; p1.color[0].clear.f[1] = g; p1.color[0].clear.f[2] = b; p1.color[0].clear.f[3] = 1.0f;
    nvn_gpu_pass_begin(cmd, &p1);
    nvn_gpu_pass_end(cmd);

    // Pass 2: RGBA8 LOAD/STORE + DEPTH32F CLEAR/STORE
    nvn_gpu_pass_desc p2 = {0};
    p2.ncolor = 1; p2.w = 16; p2.h = 16; p2.layers = 1;
    p2.color[0].view = vc8;
    p2.color[0].load = NVN_GPU_LOAD_LOAD;
    p2.color[0].store = NVN_GPU_STORE_STORE;
    p2.depth.view = vd32;
    p2.depth.load = NVN_GPU_LOAD_CLEAR;
    p2.depth.store = NVN_GPU_STORE_STORE;
    p2.clear_depth = 0.75f;
    nvn_gpu_pass_begin(cmd, &p2);
    nvn_gpu_pass_end(cmd);

    // Pass 3: RGBA16F CLEAR/STORE
    nvn_gpu_pass_desc p3 = {0};
    p3.ncolor = 1; p3.w = 16; p3.h = 16; p3.layers = 1;
    p3.color[0].view = vc16;
    p3.color[0].load = NVN_GPU_LOAD_CLEAR;
    p3.color[0].store = NVN_GPU_STORE_STORE;
    p3.color[0].clear.f[0] = 0.25f; p3.color[0].clear.f[1] = 0.5f; p3.color[0].clear.f[2] = 0.75f; p3.color[0].clear.f[3] = 1.0f;
    nvn_gpu_pass_begin(cmd, &p3);
    nvn_gpu_pass_end(cmd);

    NVNcopyRegion rg = {0, 0, 0, 2, 2, 1};
    nvn_gpu_copy_tex_buf(cmd, c8, 0, 0, &rg, rb, 0, 8, 16);
    GPU(nvn_gpu_cmd_commit(cmd, ++g_sig, on_done_ok, NULL, &err));
    GPU(nvn_gpu_fence_wait(g_sig, S2A_TEST_FENCE_NS, &err));

    const uint8_t *px = nvn_gpu_buf_cpu(rb);
    const uint8_t er = (uint8_t)(r * 255.0f + 0.5f);
    const uint8_t eg = (uint8_t)(g * 255.0f + 0.5f);
    const uint8_t eb = (uint8_t)(b * 255.0f + 0.5f);
    CHECK(px[0] == er && px[1] == eg && px[2] == eb && px[3] == 255,
          "%s pixel mismatch expected (%u,%u,%u,255) got (%u,%u,%u,%u)",
          tag, er, eg, eb, px[0], px[1], px[2], px[3]);

    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_view_release(vc8);
    nvn_gpu_view_release(vd32);
    nvn_gpu_view_release(vc16);
    nvn_gpu_tex_release(c8);
    nvn_gpu_tex_release(d32);
    nvn_gpu_tex_release(c16);
}

int main(int argc, char **argv) {
    g_dq_mode = (argc >= 2 && !strcmp(argv[1], "dq0")) ? 0 : 1;
    g_main_tid = pthread_self();

    struct s2a_vk_device dev = {0};
    char why[256] = {0};
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);

    char cache_dir[256];
    snprintf(cache_dir, sizeof cache_dir, "/tmp/s2a-rp-pre-%d-%d", (int)getpid(), g_dq_mode);
    mkdir(cache_dir, 0700);
    char manifest[300];
    snprintf(manifest, sizeof manifest, "%s/rp_pre.tsv", cache_dir);
    unlink(manifest);

    CHECK(nvn_vk_rp_pre_stats != NULL, "nvn_vk_rp_pre_stats hook missing");

    // ---- Session 1: learn 3 render passes & flush rp_pre.tsv ----
    g_rpp_flag = 1;
    nvn_gpu_open_desc od = { .host_device = &dev, .cache_dir = cache_dir, .app_label = "rp-pre" };
    GPU(nvn_gpu_open(&od, &err));
    run_3_passes("s1", 1.0f, 0.0f, 0.0f);
    GPU(nvn_gpu_close(5000000000ull, &err));

    struct stat ms;
    CHECK(stat(manifest, &ms) == 0 && ms.st_size > 0, "s1 close must flush non-empty manifest %s", manifest);

    // ---- Session 2: async prewarm into g_pc_rp -> 0 foreground vkCreateRenderPass ----
    GPU(nvn_gpu_open(&od, &err));
    uint64_t st2[RPP_STAT_N] = {0};
    for (int wait = 0; wait < 300; wait++) {
        if (nvn_vk_rp_pre_stats) nvn_vk_rp_pre_stats(st2);
        if (st2[RPP_STAT_PRE_OK] >= 3) break;
        sleep_ms(10);
    }
    CHECK(st2[RPP_STAT_MANIFEST_ROWS] >= 3 && st2[RPP_STAT_PRE_OK] >= 3,
          "s2 expected manifest>=3 pre_ok>=3 got manifest=%llu pre_ok=%llu",
          (unsigned long long)st2[RPP_STAT_MANIFEST_ROWS], (unsigned long long)st2[RPP_STAT_PRE_OK]);

    atomic_store_explicit(&g_fg_create_rp, 0, memory_order_relaxed);
    atomic_store_explicit(&g_count_fg, 1, memory_order_release);
    run_3_passes("s2-prewarmed", 0.0f, 1.0f, 0.0f);
    atomic_store_explicit(&g_count_fg, 0, memory_order_release);
    const unsigned s2_fg_rp = atomic_load_explicit(&g_fg_create_rp, memory_order_relaxed);
    if (nvn_vk_rp_pre_stats) nvn_vk_rp_pre_stats(st2);
    CHECK(s2_fg_rp == 0, "s2 prewarmed render passes must do 0 fg vkCreateRenderPass got %u", s2_fg_rp);
    CHECK(st2[RPP_STAT_PRE_HIT] >= 3, "s2 expected pre_hit>=3 got %llu", (unsigned long long)st2[RPP_STAT_PRE_HIT]);
    printf("rp-pre s2 manifest=%llu pre_ok=%llu pre_hit=%llu fg_rp=%u\n",
           (unsigned long long)st2[RPP_STAT_MANIFEST_ROWS], (unsigned long long)st2[RPP_STAT_PRE_OK],
           (unsigned long long)st2[RPP_STAT_PRE_HIT], s2_fg_rp);
    GPU(nvn_gpu_close(5000000000ull, &err));

    // ---- Session 3: kill-switch nvk_rp_pre=0 ----
    g_rpp_flag = 0;
    GPU(nvn_gpu_open(&od, &err));
    sleep_ms(50);
    atomic_store_explicit(&g_fg_create_rp, 0, memory_order_relaxed);
    atomic_store_explicit(&g_count_fg, 1, memory_order_release);
    run_3_passes("s3-off", 0.0f, 0.0f, 1.0f);
    atomic_store_explicit(&g_count_fg, 0, memory_order_release);
    const unsigned s3_fg_rp = atomic_load_explicit(&g_fg_create_rp, memory_order_relaxed);
    uint64_t st3[RPP_STAT_N] = {0};
    if (nvn_vk_rp_pre_stats) nvn_vk_rp_pre_stats(st3);
    CHECK(st3[RPP_STAT_PRE_OK] == 0 && st3[RPP_STAT_PRE_HIT] == 0 && s3_fg_rp >= 3,
          "s3 off expected pre_ok=0 pre_hit=0 fg_rp>=3 got pre_ok=%llu pre_hit=%llu fg_rp=%u",
          (unsigned long long)st3[RPP_STAT_PRE_OK], (unsigned long long)st3[RPP_STAT_PRE_HIT], s3_fg_rp);
    printf("rp-pre s3 off pre_ok=%llu pre_hit=%llu fg_rp=%u\n",
           (unsigned long long)st3[RPP_STAT_PRE_OK], (unsigned long long)st3[RPP_STAT_PRE_HIT], s3_fg_rp);
    GPU(nvn_gpu_close(5000000000ull, &err));

    unlink(manifest);
    rmdir(cache_dir);
    s2a_vk_device_destroy(&dev, 1);
    printf("rp-pre dq=%d failures=%u\n", g_dq_mode, g_failures);
    return g_failures ? 1 : 0;
}
