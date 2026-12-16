// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Real-Vulkan contract fixture for submit_cbs() batched direct init_cb recording:
//   1) N=16 new images (stack path <=64): 1 batched vkCmdPipelineBarrier with 16 VkImageMemoryBarriers
//      (instead of 16 x 1 barriers), 0 DQ records emitted during submit_cbs(), exact GPU readback.
//   2) N=96 new images (heap fallback >64): 1 batched vkCmdPipelineBarrier with 96 VkImageMemoryBarriers,
//      0 DQ records emitted during submit_cbs(), exact GPU readback.
//   3) Combined path (need_ts_reset=1 with nvk_host_query_reset=0 + N=10 new images):
//      direct vkCmdResetQueryPool + 1 reset barrier + 1 batched image barrier (10 images), 0 DQ records.
//   4) Pool + init_cb reuse stress (32 back-to-back commits recycling the same c->pool and c->init_cb):
//      asserts 0 concurrent VkCommandPool accesses between DQ thread and submit thread, DQ pending == 0
//      before dq_direct_begin_cb(c->init_cb), and c->cb ended before c->init_cb begins (covers async
//      OP_DQ_RESET_POOL + OP_DQ_END_CMD).
//   5) Runs under both nvk_dq=1 and nvk_dq=0 with Khronos VVL + SyncVal (0 errors).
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
#include <time.h>

extern uint64_t nvn_vk_dbg_dq_recs(void) __attribute__((weak));
extern uint64_t nvn_vk_dbg_dq_pending(void) __attribute__((weak));

static nvn_gpu_err err;
static int g_dq_mode = 1;
static int g_hqr_flag = 1;
static int g_hitch_flag = 0;
static unsigned g_failures = 0;
static uint64_t g_sig = 0;

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "submit-cbs-batch failed line %d: %s rc=%d why=%s\n", __LINE__, #x, err.rc.code, err.why); s2a_vk_die(2); } } while (0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))
#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL " __VA_ARGS__); fprintf(stderr, "\n"); g_failures++; } } while (0)

// ---- Platform stubs ----
const char *const *nvn_plat_vk_instance_exts(uint32_t *n) { *n = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *w, VkSurfaceKHR *s) { (void)i; (void)w; *s = VK_NULL_HANDLE; return VK_ERROR_EXTENSION_NOT_PRESENT; }
int nvn_plat_window_size(void *w, uint32_t *x, uint32_t *y) { (void)w; (void)x; (void)y; return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *n, int d) {
    if (!strcmp(n, "nvk_dq")) return g_dq_mode;
    if (!strcmp(n, "nvk_host_query_reset")) return g_hqr_flag;
    // 本夹具数的是「主命令缓冲 end 之后提交路径不再往录制线程塞记录」（同步提交顺序）；异步提交按设计在 end 之后排一条
    // 提交调用（OP_DQ_CALL），关掉。异步提交路径由 dq-async-submit 夹具测
    if (!strcmp(n, "nvk_dq_async_submit")) return 0;
    // 本夹具的池竞态计数不分池：完成线程预重置别的池（合法）也会被记成竞态；预重置路径由 seg-cmd-prereset 夹具（含校验层线程检查）测
    if (!strcmp(n, "nvk_seg_cmd_prereset")) return 0;
    if (!strcmp(n, "nvk_hitch_log")) return g_hitch_flag;
    if (!strcmp(n, "nvk_tex_upload_pool")) return 0;
    if (!strcmp(n, "nvk_stg_pretouch")) return 0;
    return d;
}
void nvn_plat_log(int l, const char *c, const char *s) {
    (void)l;
    fprintf(stderr, "[%s] %s\n", c ? c : "", s ? s : "");
}

// ---- Vulkan interceptors for init_cb window & pool concurrency ----
extern __typeof__(vkResetCommandPool) __real_vkResetCommandPool, __wrap_vkResetCommandPool;
extern __typeof__(vkBeginCommandBuffer) __real_vkBeginCommandBuffer, __wrap_vkBeginCommandBuffer;
extern __typeof__(vkEndCommandBuffer) __real_vkEndCommandBuffer, __wrap_vkEndCommandBuffer;
extern __typeof__(vkCmdPipelineBarrier) __real_vkCmdPipelineBarrier, __wrap_vkCmdPipelineBarrier;
extern __typeof__(vkCmdResetQueryPool) __real_vkCmdResetQueryPool, __wrap_vkCmdResetQueryPool;

static pthread_t g_submit_tid;
static _Atomic int g_arm_commit;
static _Atomic int g_cb_ended;
static _Atomic int g_in_init_cb;
static _Atomic int g_stress_yield;
static _Atomic int g_pool_active;
static _Atomic unsigned g_pool_races;
static _Atomic uint64_t g_dq_recs_at_cb_end;
static _Atomic uint64_t g_init_pending_max;
static _Atomic unsigned g_init_before_cb_end;
static _Atomic unsigned g_init_begin_calls;
static _Atomic unsigned g_init_end_calls;
static _Atomic unsigned g_init_img_barrier_calls;
static _Atomic unsigned g_init_img_barrier_total;
static _Atomic unsigned g_init_img_barrier_max;
static _Atomic unsigned g_init_reset_qp_calls;

static void brief_delay_us(long us) {
    struct timespec ts = { 0, us * 1000l };
    nanosleep(&ts, NULL);
}

static void pool_enter(void) {
    if (atomic_fetch_add_explicit(&g_pool_active, 1, memory_order_acq_rel) != 0)
        atomic_fetch_add_explicit(&g_pool_races, 1, memory_order_relaxed);
}
static void pool_leave(void) {
    atomic_fetch_sub_explicit(&g_pool_active, 1, memory_order_acq_rel);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkResetCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags f) {
    pool_enter();
    if (atomic_load_explicit(&g_stress_yield, memory_order_relaxed)) brief_delay_us(200);
    VkResult r = __real_vkResetCommandPool(d, p, f);
    pool_leave();
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {
    pool_enter();
    if (atomic_load_explicit(&g_arm_commit, memory_order_acquire) && pthread_equal(pthread_self(), g_submit_tid)) {
        const uint64_t pend = nvn_vk_dbg_dq_pending ? nvn_vk_dbg_dq_pending() : 0;
        uint64_t prev = atomic_load_explicit(&g_init_pending_max, memory_order_relaxed);
        while (pend > prev && !atomic_compare_exchange_weak_explicit(&g_init_pending_max, &prev, pend, memory_order_relaxed, memory_order_relaxed)) {}
        if (!atomic_load_explicit(&g_cb_ended, memory_order_acquire))
            atomic_fetch_add_explicit(&g_init_before_cb_end, 1, memory_order_relaxed);
        atomic_store_explicit(&g_in_init_cb, 1, memory_order_release);
        atomic_fetch_add_explicit(&g_init_begin_calls, 1, memory_order_relaxed);
    }
    VkResult r = __real_vkBeginCommandBuffer(cb, bi);
    pool_leave();
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkEndCommandBuffer(VkCommandBuffer cb) {
    pool_enter();
    const int is_init = atomic_load_explicit(&g_in_init_cb, memory_order_acquire) && pthread_equal(pthread_self(), g_submit_tid);
    if (!is_init && atomic_load_explicit(&g_stress_yield, memory_order_relaxed)) brief_delay_us(200);
    VkResult r = __real_vkEndCommandBuffer(cb);
    if (atomic_load_explicit(&g_arm_commit, memory_order_acquire)) {
        if (is_init) {
            atomic_fetch_add_explicit(&g_init_end_calls, 1, memory_order_relaxed);
            atomic_store_explicit(&g_in_init_cb, 0, memory_order_release);
            atomic_store_explicit(&g_arm_commit, 0, memory_order_release);
        } else {
            atomic_store_explicit(&g_dq_recs_at_cb_end, nvn_vk_dbg_dq_recs ? nvn_vk_dbg_dq_recs() : 0, memory_order_relaxed);
            atomic_store_explicit(&g_cb_ended, 1, memory_order_release);
        }
    }
    pool_leave();
    return r;
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdPipelineBarrier(
        VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags dep,
        uint32_t nm, const VkMemoryBarrier *m,
        uint32_t nb, const VkBufferMemoryBarrier *b,
        uint32_t ni, const VkImageMemoryBarrier *im) {
    pool_enter();
    if (atomic_load_explicit(&g_in_init_cb, memory_order_acquire) && pthread_equal(pthread_self(), g_submit_tid) && ni > 0) {
        atomic_fetch_add_explicit(&g_init_img_barrier_calls, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_init_img_barrier_total, ni, memory_order_relaxed);
        unsigned prev = atomic_load_explicit(&g_init_img_barrier_max, memory_order_relaxed);
        while (ni > prev && !atomic_compare_exchange_weak_explicit(&g_init_img_barrier_max, &prev, ni, memory_order_relaxed, memory_order_relaxed)) {}
    }
    __real_vkCmdPipelineBarrier(cb, src, dst, dep, nm, m, nb, b, ni, im);
    pool_leave();
}

VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdResetQueryPool(
        VkCommandBuffer cb, VkQueryPool qp, uint32_t first, uint32_t count) {
    pool_enter();
    if (atomic_load_explicit(&g_in_init_cb, memory_order_acquire) && pthread_equal(pthread_self(), g_submit_tid))
        atomic_fetch_add_explicit(&g_init_reset_qp_calls, 1, memory_order_relaxed);
    __real_vkCmdResetQueryPool(cb, qp, first, count);
    pool_leave();
}

static uint32_t g_last_done_nts;
static void on_done_ok(void *u, const nvn_gpu_done *d) {
    (void)u;
    REQUIRE(d->status == NVN_GPU_DONE_OK);
    g_last_done_nts = d->ntimestamps;
}

static void run_batch_case(uint32_t n_tex, int with_ts_report, const char *tag) {
    enum { W = 4, H = 4, TEX_BYTES = W * H * 4 };
    nvn_gpu_caps caps = {0};
    nvn_gpu_caps_get(&caps);
    const int do_ts = with_ts_report && ((caps.caps & NVN_GPU_CAP_REPORT_TIMESTAMP) != 0);

    nvn_gpu_tex *texs = calloc(n_tex, sizeof *texs);
    REQUIRE(texs != NULL);

    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D;
    td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = W;
    td.d.height = H;
    td.d.depth = 1;
    td.d.levels = 1;
    td.d.samples = 1;
    td.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD;

    for (uint32_t i = 0; i < n_tex; i++) {
        GPU(nvn_gpu_tex_create(&td, &texs[i], &err));
    }

    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create((uint64_t)n_tex * TEX_BYTES, NVN_GPU_MEM_SHARED, NULL, &rb, &err));
    memset(nvn_gpu_buf_cpu(rb), 0xEE, (size_t)n_tex * TEX_BYTES);

    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));

    uint8_t px[TEX_BYTES];
    NVNcopyRegion rg = {0, 0, 0, W, H, 1};
    for (uint32_t i = 0; i < n_tex; i++) {
        for (uint32_t p = 0; p < TEX_BYTES; p += 4) {
            px[p + 0] = (uint8_t)((i * 7u + p) & 0xFFu);
            px[p + 1] = (uint8_t)((i * 13u + 17u) & 0xFFu);
            px[p + 2] = (uint8_t)((255u - i) & 0xFFu);
            px[p + 3] = 0xFFu;
        }
        nvn_gpu_tex_upload(cmd, texs[i], 0, 0, &rg, px, W * 4, TEX_BYTES);
        nvn_gpu_copy_tex_buf(cmd, texs[i], 0, 0, &rg, rb, (uint64_t)i * TEX_BYTES, W * 4, TEX_BYTES);
    }
    if (do_ts) {
        nvn_gpu_timestamp(cmd, 0, NVN_COUNTER_TYPE_TIMESTAMP);
    }

    g_submit_tid = pthread_self();
    atomic_store_explicit(&g_init_begin_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_init_end_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_init_img_barrier_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_init_img_barrier_total, 0, memory_order_relaxed);
    atomic_store_explicit(&g_init_img_barrier_max, 0, memory_order_relaxed);
    atomic_store_explicit(&g_init_reset_qp_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_dq_recs_at_cb_end, 0, memory_order_relaxed);
    atomic_store_explicit(&g_init_pending_max, 0, memory_order_relaxed);
    atomic_store_explicit(&g_init_before_cb_end, 0, memory_order_relaxed);
    atomic_store_explicit(&g_pool_races, 0, memory_order_relaxed);
    g_last_done_nts = 0;
    atomic_store_explicit(&g_cb_ended, 0, memory_order_relaxed);
    atomic_store_explicit(&g_in_init_cb, 0, memory_order_relaxed);
    atomic_store_explicit(&g_arm_commit, 1, memory_order_release);

    GPU(nvn_gpu_cmd_commit(cmd, ++g_sig, on_done_ok, NULL, &err));
    const uint64_t dq_after_commit = nvn_vk_dbg_dq_recs ? nvn_vk_dbg_dq_recs() : 0;
    atomic_store_explicit(&g_arm_commit, 0, memory_order_release);
    atomic_store_explicit(&g_in_init_cb, 0, memory_order_release);

    GPU(nvn_gpu_fence_wait(g_sig, S2A_TEST_FENCE_NS, &err));

    const unsigned begin_calls = atomic_load_explicit(&g_init_begin_calls, memory_order_relaxed);
    const unsigned end_calls = atomic_load_explicit(&g_init_end_calls, memory_order_relaxed);
    const unsigned bar_calls = atomic_load_explicit(&g_init_img_barrier_calls, memory_order_relaxed);
    const unsigned bar_total = atomic_load_explicit(&g_init_img_barrier_total, memory_order_relaxed);
    const unsigned bar_max = atomic_load_explicit(&g_init_img_barrier_max, memory_order_relaxed);
    const unsigned reset_qp_calls = atomic_load_explicit(&g_init_reset_qp_calls, memory_order_relaxed);
    const unsigned pool_races = atomic_load_explicit(&g_pool_races, memory_order_relaxed);
    const uint64_t pend_max = atomic_load_explicit(&g_init_pending_max, memory_order_relaxed);
    const unsigned before_end = atomic_load_explicit(&g_init_before_cb_end, memory_order_relaxed);
    const uint64_t dq_at_end = atomic_load_explicit(&g_dq_recs_at_cb_end, memory_order_relaxed);
    const uint64_t dq_during_init = dq_after_commit - dq_at_end;
    CHECK(begin_calls == 1 && end_calls == 1,
          "%s init_cb begin/end expected 1/1 got %u/%u", tag, begin_calls, end_calls);
    CHECK(bar_calls == 1 && bar_total == n_tex && bar_max == n_tex,
          "%s batched barrier expected calls=1 total=%u max=%u got calls=%u total=%u max=%u",
          tag, n_tex, n_tex, bar_calls, bar_total, bar_max);
    CHECK(dq_during_init == 0,
          "%s submit_cbs must emit 0 DQ recs (no 2nd drain) got %llu",
          tag, (unsigned long long)dq_during_init);
    CHECK(pool_races == 0 && pend_max == 0 && before_end == 0,
          "%s submit_cbs DQ/pool sync violation races=%u pend_max=%llu before_cb_end=%u",
          tag, pool_races, (unsigned long long)pend_max, before_end);
    if (do_ts) {
        CHECK(reset_qp_calls == 1, "%s need_ts_reset expected 1 vkCmdResetQueryPool got %u",
              tag, reset_qp_calls);
        CHECK(g_last_done_nts >= 1, "%s expected >=1 timestamp result got %u", tag, g_last_done_nts);
    }

    // Verify exact pixel readback across all n_tex newly initialized textures.
    const uint8_t *got = nvn_gpu_buf_cpu(rb);
    unsigned bad_tex = 0;
    for (uint32_t i = 0; i < n_tex; i++) {
        const uint8_t *row = got + (size_t)i * TEX_BYTES;
        for (uint32_t p = 0; p < TEX_BYTES; p += 4) {
            uint8_t r0 = (uint8_t)((i * 7u + p) & 0xFFu);
            uint8_t g0 = (uint8_t)((i * 13u + 17u) & 0xFFu);
            uint8_t b0 = (uint8_t)((255u - i) & 0xFFu);
            if (row[p + 0] != r0 || row[p + 1] != g0 || row[p + 2] != b0 || row[p + 3] != 0xFFu) {
                bad_tex++;
                break;
            }
        }
    }
    CHECK(bad_tex == 0, "%s pixel readback mismatch in %u/%u textures", tag, bad_tex, n_tex);

    printf("submit-cbs %s n=%u calls=%u total=%u max=%u dq_recs=%llu reset_qp=%u races=%u pend=%llu before_end=%u bad=%u\n",
           tag, n_tex, bar_calls, bar_total, bar_max,
           (unsigned long long)dq_during_init, reset_qp_calls,
           pool_races, (unsigned long long)pend_max, before_end, bad_tex);

    nvn_gpu_buf_release(rb, NULL, NULL);
    for (uint32_t i = 0; i < n_tex; i++) nvn_gpu_tex_release(texs[i]);
    free(texs);
}

// Recycle the exact same c->pool + c->init_cb 32 times with DQ thread delay on vkResetCommandPool / vkEndCommandBuffer.
static void run_reuse_stress(uint32_t iters) {
    enum { W = 4, H = 4, TEX_BYTES = W * H * 4, N_TEX = 4 };
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D;
    td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = W;
    td.d.height = H;
    td.d.depth = 1;
    td.d.levels = 1;
    td.d.samples = 1;
    td.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD;

    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create((uint64_t)N_TEX * TEX_BYTES, NVN_GPU_MEM_SHARED, NULL, &rb, &err));

    atomic_store_explicit(&g_stress_yield, 1, memory_order_release);
    unsigned tot_races = 0, tot_before_end = 0, tot_bad = 0;
    uint64_t max_pend = 0, tot_dq_recs = 0;
    uint8_t px[TEX_BYTES];
    NVNcopyRegion rg = {0, 0, 0, W, H, 1};

    for (uint32_t it = 0; it < iters; it++) {
        nvn_gpu_tex texs[N_TEX] = {0};
        for (uint32_t i = 0; i < N_TEX; i++) GPU(nvn_gpu_tex_create(&td, &texs[i], &err));
        memset(nvn_gpu_buf_cpu(rb), 0xCC, (size_t)N_TEX * TEX_BYTES);

        nvn_gpu_cmd cmd = NULL;
        GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
        for (uint32_t i = 0; i < N_TEX; i++) {
            for (uint32_t p = 0; p < TEX_BYTES; p += 4) {
                px[p + 0] = (uint8_t)((it * 5u + i * 11u + p) & 0xFFu);
                px[p + 1] = (uint8_t)((it * 3u + 29u) & 0xFFu);
                px[p + 2] = (uint8_t)((200u - i * 17u) & 0xFFu);
                px[p + 3] = 0xFFu;
            }
            nvn_gpu_tex_upload(cmd, texs[i], 0, 0, &rg, px, W * 4, TEX_BYTES);
            nvn_gpu_copy_tex_buf(cmd, texs[i], 0, 0, &rg, rb, (uint64_t)i * TEX_BYTES, W * 4, TEX_BYTES);
        }

        g_submit_tid = pthread_self();
        atomic_store_explicit(&g_init_begin_calls, 0, memory_order_relaxed);
        atomic_store_explicit(&g_init_end_calls, 0, memory_order_relaxed);
        atomic_store_explicit(&g_init_img_barrier_calls, 0, memory_order_relaxed);
        atomic_store_explicit(&g_init_img_barrier_total, 0, memory_order_relaxed);
        atomic_store_explicit(&g_init_img_barrier_max, 0, memory_order_relaxed);
        atomic_store_explicit(&g_dq_recs_at_cb_end, 0, memory_order_relaxed);
        atomic_store_explicit(&g_init_pending_max, 0, memory_order_relaxed);
        atomic_store_explicit(&g_init_before_cb_end, 0, memory_order_relaxed);
        atomic_store_explicit(&g_pool_races, 0, memory_order_relaxed);
        atomic_store_explicit(&g_cb_ended, 0, memory_order_relaxed);
        atomic_store_explicit(&g_in_init_cb, 0, memory_order_relaxed);
        atomic_store_explicit(&g_arm_commit, 1, memory_order_release);

        GPU(nvn_gpu_cmd_commit(cmd, ++g_sig, on_done_ok, NULL, &err));
        const uint64_t dq_after = nvn_vk_dbg_dq_recs ? nvn_vk_dbg_dq_recs() : 0;
        atomic_store_explicit(&g_arm_commit, 0, memory_order_release);
        atomic_store_explicit(&g_in_init_cb, 0, memory_order_release);
        GPU(nvn_gpu_fence_wait(g_sig, S2A_TEST_FENCE_NS, &err));

        tot_races += atomic_load_explicit(&g_pool_races, memory_order_relaxed);
        tot_before_end += atomic_load_explicit(&g_init_before_cb_end, memory_order_relaxed);
        const uint64_t pend = atomic_load_explicit(&g_init_pending_max, memory_order_relaxed);
        if (pend > max_pend) max_pend = pend;
        const uint64_t dq_at_end = atomic_load_explicit(&g_dq_recs_at_cb_end, memory_order_relaxed);
        if (dq_after > dq_at_end) tot_dq_recs += dq_after - dq_at_end;

        const uint8_t *got = nvn_gpu_buf_cpu(rb);
        for (uint32_t i = 0; i < N_TEX; i++) {
            const uint8_t *row = got + (size_t)i * TEX_BYTES;
            for (uint32_t p = 0; p < TEX_BYTES; p += 4) {
                if (row[p + 0] != (uint8_t)((it * 5u + i * 11u + p) & 0xFFu) ||
                    row[p + 1] != (uint8_t)((it * 3u + 29u) & 0xFFu) ||
                    row[p + 2] != (uint8_t)((200u - i * 17u) & 0xFFu) ||
                    row[p + 3] != 0xFFu) {
                    tot_bad++;
                    break;
                }
            }
        }
        for (uint32_t i = 0; i < N_TEX; i++) nvn_gpu_tex_release(texs[i]);
    }
    atomic_store_explicit(&g_stress_yield, 0, memory_order_release);
    nvn_gpu_buf_release(rb, NULL, NULL);

    CHECK(tot_races == 0 && max_pend == 0 && tot_before_end == 0 && tot_dq_recs == 0 && tot_bad == 0,
          "reuse_stress(%u) failed races=%u max_pend=%llu before_end=%u dq_recs=%llu bad=%u",
          iters, tot_races, (unsigned long long)max_pend, tot_before_end, (unsigned long long)tot_dq_recs, tot_bad);
    printf("submit-cbs reuse_stress iters=%u races=%u pend=%llu before_end=%u dq_recs=%llu bad=%u\n",
           iters, tot_races, (unsigned long long)max_pend, tot_before_end, (unsigned long long)tot_dq_recs, tot_bad);
}

int main(int argc, char **argv) {
    g_dq_mode = (argc >= 2 && !strcmp(argv[1], "dq0")) ? 0 : 1;

    struct s2a_vk_device dev = {0};
    char why[256] = {0};
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);

    // Session 1: default (hqr=1, hitch_log=0) -> stack batch (16) + heap batch (96) + reuse stress (32x).
    g_hqr_flag = 1;
    g_hitch_flag = 0;
    nvn_gpu_open_desc od = { .host_device = &dev };
    GPU(nvn_gpu_open(&od, &err));
    run_batch_case(16, 0, "stack16");
    run_batch_case(96, 0, "heap96");
    run_reuse_stress(32);
    GPU(nvn_gpu_close(5000000000ull, &err));

    // Session 2: host_query_reset=0 + hitch_log=1 -> combined ts_reset + 10 new images.
    g_hqr_flag = 0;
    g_hitch_flag = 1;
    GPU(nvn_gpu_open(&od, &err));
    run_batch_case(10, 1, "ts_plus10");
    GPU(nvn_gpu_close(5000000000ull, &err));

    s2a_vk_device_destroy(&dev, 1);
    printf("submit-cbs-batch dq=%d failures=%u\n", g_dq_mode, g_failures);
    return g_failures ? 1 : 0;
}
