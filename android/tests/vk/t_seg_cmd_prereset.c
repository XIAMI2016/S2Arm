// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// Step 2D12-B2 (nvk_seg_cmd_prereset) 真实 Vulkan 合同夹具（Lavapipe + VVL + SyncVal，DQ=0/1）：
//  1) mode=on（缺省 nvk_seg_cmd_prereset=1）：
//     - 40 段连续提交（超过 CMD_POOL_RELEASE_USES=32，含真实清屏通道、读回、nvk_pass_cache=0 强制每段
//       创建/销毁段自有 VkRenderPass + VkFramebuffer），校验 40 段回调按序完成、像素逐字节一致；
//     - 验证 vkResetCommandPool 全部在完成线程（!= 主线程 且 != DQ 录制线程）执行，主线程 0 次、DQ 录制线程 0 次；
//     - 验证达到 CMD_POOL_RELEASE_USES=32 时真实传入 VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT；
//     - 验证 DQ=1 下 40 段执行+退休期间 vk_dq_drain() 增量严格为 0（彻底消除 finish_cmd(executed=1) 误 drain）。
//  2) mode=off（nvk_seg_cmd_prereset=0 回退）：
//     - 验证干净退回旧行为：DQ=0 时在主线程重置（worker=0），DQ=1 时在 DQ 录制线程重置（worker=0）且透传 RELEASE_RESOURCES；
//     - 同样验证 40 段像素等价、0 VVL / 0 SyncVal。
//  3) mode=abort（DQ=1，nvk_seg_cmd_prereset=1）：
//     - 穿插 nvn_gpu_cmd_abort，验证放弃段仍走 vk_dq_drain() 后再释放/预重置，0 泄漏 0 VVL / 0 SyncVal。
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nvn_backend.h"
#include "nvn_plat.h"
#include "vk_device.h"
#include "vk_die.h"

extern VkResult __real_vkBeginCommandBuffer(VkCommandBuffer, const VkCommandBufferBeginInfo *);
extern VkResult __real_vkResetCommandPool(VkDevice, VkCommandPool, VkCommandPoolResetFlags);

extern uint64_t nvn_vk_dbg_dq_drain_calls(void) __attribute__((weak));
extern uint64_t nvn_vk_dbg_seg_cmd_preresets(void) __attribute__((weak));
extern uint64_t nvn_vk_dbg_seg_cmd_retired(void);

static pthread_t g_main_th;
static pthread_t g_dq_rec_th;
static _Atomic int g_dq_rec_valid;
static pthread_t g_worker_th;
static _Atomic int g_worker_valid;

static int g_dq_on = 1;
static int g_prereset_on = 1;
static _Atomic int g_observe;
static _Atomic uint32_t g_rst_main, g_rst_dq, g_rst_worker, g_rst_release_bit;

VkResult __wrap_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {
    if (!pthread_equal(pthread_self(), g_main_th) && !atomic_load_explicit(&g_dq_rec_valid, memory_order_acquire)) {
        g_dq_rec_th = pthread_self();
        atomic_store_explicit(&g_dq_rec_valid, 1, memory_order_release);
    }
    return __real_vkBeginCommandBuffer(cb, bi);
}

VkResult __wrap_vkResetCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags flags) {
    if (atomic_load_explicit(&g_observe, memory_order_acquire)) {
        const pthread_t self = pthread_self();
        if (pthread_equal(self, g_main_th)) {
            atomic_fetch_add_explicit(&g_rst_main, 1, memory_order_relaxed);
        } else if (atomic_load_explicit(&g_dq_rec_valid, memory_order_acquire) && pthread_equal(self, g_dq_rec_th)) {
            atomic_fetch_add_explicit(&g_rst_dq, 1, memory_order_relaxed);
        } else {
            atomic_fetch_add_explicit(&g_rst_worker, 1, memory_order_relaxed);
        }
        if (flags & VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT)
            atomic_fetch_add_explicit(&g_rst_release_bit, 1, memory_order_relaxed);
    }
    return __real_vkResetCommandPool(d, p, flags);
}

int nvn_plat_flag(const char *name, int dflt) {
    if (!name) return dflt;
    if (!strcmp(name, "nvk_dq")) return g_dq_on;
    if (!strcmp(name, "nvk_dq_async_submit")) return 1;
    if (!strcmp(name, "nvk_seg_cmd_prereset")) return g_prereset_on;
    if (!strcmp(name, "nvk_pass_cache")) return 0;   // 每段建独立 RP/FB，确保 finish_cmd(executed=1) 真实走段私有销毁路径
    if (!strcmp(name, "nvk_seg_prewarm")) return 0;  // 关闭预热命令池，让单池严格循环 >=32 次稳定触发 RELEASE_RESOURCES_BIT
    return dflt;
}

void nvn_plat_log(int level, const char *cls, const char *text) {
    (void)level; (void)cls; (void)text;
}

#define REQUIRE(cond) do { \
    if (!(cond)) { fprintf(stderr, "【红】seg-cmd-prereset failed line %d: %s\n", __LINE__, #cond); return 1; } \
} while (0)
#define GPU(call) do { \
    nvn_gpu_rc rc_ = (call); \
    if (!nvn_gpu_ok(rc_)) { fprintf(stderr, "【红】gpu failed line %d: rc=%d why=%s\n", __LINE__, rc_.code, err.why); return 1; } \
} while (0)

enum { W = 8, H = 8, BYTES = W * H * 4, N_SEGS = 40 };

struct done_log {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint32_t count;
    uint64_t sigs[64];
    uint32_t statuses[64];
};

static void on_done(void *user, const nvn_gpu_done *d) {
    if (!pthread_equal(pthread_self(), g_main_th) && !atomic_load_explicit(&g_worker_valid, memory_order_acquire)) {
        g_worker_th = pthread_self();
        atomic_store_explicit(&g_worker_valid, 1, memory_order_release);
    }
    struct done_log *l = (struct done_log *)user;
    pthread_mutex_lock(&l->mu);
    if (l->count < 64) {
        l->sigs[l->count] = d->signal;
        l->statuses[l->count] = d->status;
    }
    l->count++;
    pthread_cond_broadcast(&l->cv);
    pthread_mutex_unlock(&l->mu);
}

static void seg_color(uint32_t seg, uint8_t rgba[4]) {
    rgba[0] = (uint8_t)((seg * 11u + 19u) & 0xffu);
    rgba[1] = (uint8_t)((seg * 17u + 41u) & 0xffu);
    rgba[2] = (uint8_t)((seg * 23u + 83u) & 0xffu);
    rgba[3] = 255u;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

// 等完成线程把第 want 个段的命令池还回空闲表（seg_give_cmd 入表后计数）。原先睡 2 ms 猜它还完：
//   CI 机慢时没还完，下一段只好新建池，40 段分到两个池、谁都到不了 32 次，释放位断言落空（run 49418206136）。
static void wait_retired(uint64_t want) {
    for (int ms = 0; nvn_vk_dbg_seg_cmd_retired() < want; ms++) {
        if (ms >= 60000) { fprintf(stderr, "seg-cmd-prereset: 60 秒内命令池只还回 %llu 个，期望 %llu\n", (unsigned long long)nvn_vk_dbg_seg_cmd_retired(), (unsigned long long)want); exit(1); }
        sleep_ms(1);
    }
}

int main(int argc, char **argv) {
    REQUIRE(argc == 3);
    const char *mode = argv[1];
    g_dq_on = atoi(argv[2]) != 0;
    const int is_abort = !strcmp(mode, "abort");
    if (!strcmp(mode, "on") || is_abort) g_prereset_on = 1;
    else if (!strcmp(mode, "off")) g_prereset_on = 0;
    else REQUIRE(0 && "mode must be on|off|abort");

    g_main_th = pthread_self();
    struct s2a_vk_device dev = {0};
    char why[256] = "";
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);
    nvn_gpu_open_desc od = {.host_device = &dev, .app_label = "seg-cmd-prereset"};
    nvn_gpu_err err = {0};
    GPU(nvn_gpu_open(&od, &err));

    nvn_gpu_tex_desc td = {0};
    td.d.width = W; td.d.height = H; td.d.depth = 1; td.d.levels = 1;
    td.d.target = NVN_TEXTURE_TARGET_2D; td.d.format = NVN_FORMAT_RGBA8;
    td.usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED;
    nvn_gpu_tex tex = NULL;
    GPU(nvn_gpu_tex_create(&td, &tex, &err));
    nvn_gpu_view view = NULL;
    GPU(nvn_gpu_view_create(tex, NULL, &view, &err));
    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create((uint64_t)N_SEGS * BYTES, NVN_GPU_MEM_SHARED, NULL, &rb, &err));

    const uint64_t retired0 = nvn_vk_dbg_seg_cmd_retired();
    uint64_t begun = 1;   // 已开的段数（含预热段、abort 段）
    // 先跑 1 段预热（触发 init_cb 建图转布局，并让 g_dq_rec_th / g_worker_th 就位）
    struct done_log warm_log = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};
    {
        nvn_gpu_cmd c = NULL;
        GPU(nvn_gpu_cmd_begin(NULL, &c, &err));
        GPU(nvn_gpu_cmd_commit(c, 1, on_done, &warm_log, &err));
        GPU(nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &err));
        wait_retired(retired0 + 1);   // 等完成线程把首个池归还进空闲表
    }

    const uint64_t drains_before = nvn_vk_dbg_dq_drain_calls ? nvn_vk_dbg_dq_drain_calls() : 0;
    const uint64_t preresets_before = nvn_vk_dbg_seg_cmd_preresets ? nvn_vk_dbg_seg_cmd_preresets() : 0;
    atomic_store_explicit(&g_rst_main, 0, memory_order_relaxed);
    atomic_store_explicit(&g_rst_dq, 0, memory_order_relaxed);
    atomic_store_explicit(&g_rst_worker, 0, memory_order_relaxed);
    atomic_store_explicit(&g_rst_release_bit, 0, memory_order_relaxed);
    atomic_store_explicit(&g_observe, 1, memory_order_release);

    struct done_log log = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};
    uint64_t retire_drains = 0;
    uint64_t abort_drains = 0;
    for (uint32_t i = 0; i < N_SEGS; i++) {
        if (is_abort && (i % 8u) == 3u) {
            nvn_gpu_cmd ab = NULL;
            GPU(nvn_gpu_cmd_begin(NULL, &ab, &err));
            begun++;
            nvn_gpu_pass_desc ap = {
                .ncolor = 1,
                .color = {{.view = view, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE}},
                .w = W, .h = H, .layers = 1,
            };
            nvn_gpu_pass_begin(ab, &ap);
            nvn_gpu_pass_end(ab);
            const uint64_t ab0 = nvn_vk_dbg_dq_drain_calls ? nvn_vk_dbg_dq_drain_calls() : 0;
            nvn_gpu_cmd_abort(ab);
            const uint64_t ab1 = nvn_vk_dbg_dq_drain_calls ? nvn_vk_dbg_dq_drain_calls() : 0;
            abort_drains += ab1 - ab0;
        }
        nvn_gpu_cmd cmd = NULL;
        GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
        begun++;
        uint8_t c8[4];
        seg_color(i, c8);
        nvn_gpu_pass_desc pass = {
            .ncolor = 1,
            .color = {{.view = view, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE}},
            .w = W, .h = H, .layers = 1,
        };
        pass.color[0].clear.f[0] = c8[0] / 255.0f;
        pass.color[0].clear.f[1] = c8[1] / 255.0f;
        pass.color[0].clear.f[2] = c8[2] / 255.0f;
        pass.color[0].clear.f[3] = 1.0f;
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_pass_end(cmd);
        const NVNcopyRegion reg = {0, 0, 0, W, H, 1};
        nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, &reg, rb, (uint64_t)i * BYTES, W * 4, BYTES);
        const uint64_t sig = (uint64_t)i + 2u;
        GPU(nvn_gpu_cmd_commit(cmd, sig, on_done, &log, &err));
        const uint64_t rd0 = nvn_vk_dbg_dq_drain_calls ? nvn_vk_dbg_dq_drain_calls() : 0;
        // 逐段等待完成并等完成线程真把池还回空闲表，确保同一池稳定复用 40 次（跨过 CMD_POOL_RELEASE_USES=32）
        GPU(nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &err));
        wait_retired(retired0 + begun);
        const uint64_t rd1 = nvn_vk_dbg_dq_drain_calls ? nvn_vk_dbg_dq_drain_calls() : 0;
        retire_drains += rd1 - rd0;
    }
    const uint64_t tail0 = nvn_vk_dbg_dq_drain_calls ? nvn_vk_dbg_dq_drain_calls() : 0;
    wait_retired(retired0 + begun);   // 最后一段 finish_cmd 已归还（上面逐段已等，这里只是明示）
    const uint64_t tail1 = nvn_vk_dbg_dq_drain_calls ? nvn_vk_dbg_dq_drain_calls() : 0;
    retire_drains += tail1 - tail0;
    atomic_store_explicit(&g_observe, 0, memory_order_release);

    const uint64_t drain_delta = (nvn_vk_dbg_dq_drain_calls ? nvn_vk_dbg_dq_drain_calls() : 0) - drains_before;
    const uint64_t prereset_delta = (nvn_vk_dbg_seg_cmd_preresets ? nvn_vk_dbg_seg_cmd_preresets() : 0) - preresets_before;
    const uint32_t rst_main = atomic_load_explicit(&g_rst_main, memory_order_relaxed);
    const uint32_t rst_dq = atomic_load_explicit(&g_rst_dq, memory_order_relaxed);
    const uint32_t rst_worker = atomic_load_explicit(&g_rst_worker, memory_order_relaxed);
    const uint32_t rst_rel = atomic_load_explicit(&g_rst_release_bit, memory_order_relaxed);

    printf("seg-cmd-prereset mode=%s dq=%d prereset_on=%d segs=%u rst_main=%u rst_dq=%u rst_worker=%u rel_bit=%u prereset_dbg=%llu retire_drains=%llu abort_drains=%llu drains=%llu\n",
           mode, g_dq_on, g_prereset_on, N_SEGS, rst_main, rst_dq, rst_worker, rst_rel,
           (unsigned long long)prereset_delta, (unsigned long long)retire_drains,
           (unsigned long long)abort_drains, (unsigned long long)drain_delta);

    REQUIRE(log.count == N_SEGS);
    const uint8_t *cpu = (const uint8_t *)nvn_gpu_buf_cpu(rb);
    REQUIRE(cpu != NULL);
    for (uint32_t i = 0; i < N_SEGS; i++) {
        REQUIRE(log.sigs[i] == (uint64_t)i + 2u);
        REQUIRE(log.statuses[i] == NVN_GPU_DONE_OK);
        uint8_t want[4];
        seg_color(i, want);
        const uint8_t *segp = cpu + (size_t)i * BYTES;
        for (uint32_t p = 0; p < W * H; p++) {
            const uint8_t *px = segp + p * 4u;
            REQUIRE(px[0] == want[0] && px[1] == want[1] && px[2] == want[2] && px[3] == want[3]);
        }
    }

    if (!strcmp(mode, "on")) {
        REQUIRE(rst_main == 0u);
        REQUIRE(rst_dq == 0u);
        REQUIRE(rst_worker >= 32u);
        REQUIRE(prereset_delta >= 32u);
        REQUIRE(rst_rel >= 1u);   // 确认 CMD_POOL_RELEASE_USES=32 真实触发 RELEASE_RESOURCES_BIT
        if (g_dq_on) REQUIRE(retire_drains == 0u);   // 40 段退休期间零误 vk_dq_drain()
    } else if (!strcmp(mode, "off")) {
        REQUIRE(rst_worker == 0u);
        REQUIRE(prereset_delta == 0u);
        REQUIRE(rst_rel >= 1u);   // 即便关 prereset，取用路径也透传 RELEASE_RESOURCES_BIT
        if (g_dq_on) {
            REQUIRE(rst_dq >= 32u);
            REQUIRE(rst_main == 0u);
            REQUIRE(retire_drains >= (uint64_t)N_SEGS);   // 回退态下 finish_cmd 走 DQ_DESTROY 必然触发 drain
        } else {
            REQUIRE(rst_main >= 32u);
            REQUIRE(rst_dq == 0u);
        }
    } else {
        // abort 模式：放弃段在主线程走 vk_dq_drain() 后安全释放，其余执行段正常在完成线程预重置
        REQUIRE(rst_dq == 0u);
        REQUIRE(rst_worker >= 32u);
        REQUIRE(retire_drains == 0u);
        REQUIRE(abort_drains >= 5u);
    }

    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_view_release(view);
    nvn_gpu_tex_release(tex);
    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    REQUIRE(!s2a_vk_device_destroy(&dev, 1));
    return 0;
}
