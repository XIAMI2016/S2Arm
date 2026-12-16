// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// Step 2D5-B (nvk_dq_async_submit) 真实 Vulkan 合同与压测夹具（lavapipe + VVL + SyncVal，DQ=0/1）。
// 验证全部硬约束（零伪造，全程真实 Vulkan 命令、新图转布局 init_cb、像素读回与队列提交）：
//  1) mode=on, dq=1：36 段连续提交（含中段新建纹理触发 g_newimg→init_cb、即时 fence_wait、
//     穿插 cmd_abort 与池复用），通过 --wrap=vkQueueSubmit / vkBeginCommandBuffer / vkResetCommandPool
//     证明提交、开段与池重置均在 DQ 录制线程（!= 主线程）执行，36 段回调严格按 signal 1..36 升序完成，
//     每段像素读回逐字节一致，VVL + SyncVal 0 错。
//  2) mode=on, dq=0 与 mode=off, dq=0/1：干净退回同步路径（off_main == 0，async_submits == 0），
//     36 段像素与回调完全等价，VVL + SyncVal 0 错。
//  3) mode=fault / fault-lost, dq=1：向 DQ 录制线程上的第 2 段 vkQueueSubmit 注入真实失败
//     （OUT_OF_HOST_MEMORY / DEVICE_LOST）并延迟 15ms，主线程同时把第 2..5 段全量入队；
//     验证契约 v2 时间线失败终态：第 2..5 段严格按序各回调一次 FAILED，第 3..5 段绝不再发 vkQueueSubmit，
//     fence_wait 返回 E_FAILED，新 cmd_begin 返回 E_FAILED，close 干净退出且 VVL + SyncVal 0 错。
//  4) mode=withdraw, dq=1（负对照）：nvk_dq_async_submit=0 却按启用期望验收，必须报红退出非零。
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
#include <unistd.h>

#include "nvn_backend.h"
#include "vk_die.h"
#include "nvn_plat.h"
#include "vk_device.h"

extern VkResult __real_vkQueueSubmit(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
extern VkResult __real_vkBeginCommandBuffer(VkCommandBuffer, const VkCommandBufferBeginInfo *);
extern VkResult __real_vkResetCommandPool(VkDevice, VkCommandPool, VkCommandPoolResetFlags);

extern uint64_t nvn_vk_dbg_dq_async_submits(void) __attribute__((weak));

static pthread_t g_main_th;
static int g_dq_on;
static int g_async_flag = 1;
static _Atomic int g_observe;
static _Atomic uint32_t g_submits_total, g_submits_off_main, g_submits_on_main;
static _Atomic uint32_t g_begin_off_main, g_reset_pool_off_main;

static _Atomic int g_fault_arm;        // 1 = 下一次提交注入错误
static _Atomic int g_fault_code;       // 注入的 VkResult
static _Atomic int g_fault_fired;      // 已注入完成
static _Atomic uint32_t g_submits_after_fault;
static _Atomic uint32_t g_abba_delay_us;   // >0 = 在 DQ 录制线程的 vkQueueSubmit 内延迟，强制与主线程持 g_mu 调 vk_dq_drain 撞窗

VkResult __wrap_vkQueueSubmit(VkQueue q, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    if (atomic_load_explicit(&g_observe, memory_order_acquire)) {
        atomic_fetch_add_explicit(&g_submits_total, 1, memory_order_relaxed);
        if (pthread_equal(pthread_self(), g_main_th))
            atomic_fetch_add_explicit(&g_submits_on_main, 1, memory_order_relaxed);
        else
            atomic_fetch_add_explicit(&g_submits_off_main, 1, memory_order_relaxed);
    }
    const uint32_t delay_us = atomic_load_explicit(&g_abba_delay_us, memory_order_relaxed);
    if (delay_us && !pthread_equal(pthread_self(), g_main_th)) {
        struct timespec ts = {0, (long)delay_us * 1000L};
        nanosleep(&ts, NULL);
    }
    if (atomic_load_explicit(&g_fault_fired, memory_order_acquire)) {
        atomic_fetch_add_explicit(&g_submits_after_fault, 1, memory_order_relaxed);
    }
    int expected = 1;
    if (atomic_compare_exchange_strong_explicit(&g_fault_arm, &expected, 0, memory_order_acq_rel, memory_order_relaxed)) {
        // 延迟 15ms，确保主线程已把后续 3..5 段也异步排进 DQ 环，真实验证时间线终态拦截在途后继段
        struct timespec ts = {0, 15000000L};
        nanosleep(&ts, NULL);
        atomic_store_explicit(&g_fault_fired, 1, memory_order_release);
        return (VkResult)atomic_load_explicit(&g_fault_code, memory_order_relaxed);
    }
    return __real_vkQueueSubmit(q, count, submits, fence);
}

VkResult __wrap_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {
    if (atomic_load_explicit(&g_observe, memory_order_acquire) && !pthread_equal(pthread_self(), g_main_th))
        atomic_fetch_add_explicit(&g_begin_off_main, 1, memory_order_relaxed);
    return __real_vkBeginCommandBuffer(cb, bi);
}

VkResult __wrap_vkResetCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags flags) {
    if (atomic_load_explicit(&g_observe, memory_order_acquire) && !pthread_equal(pthread_self(), g_main_th))
        atomic_fetch_add_explicit(&g_reset_pool_off_main, 1, memory_order_relaxed);
    return __real_vkResetCommandPool(d, p, flags);
}

int nvn_plat_flag(const char *name, int dflt) {
    if (!name) return dflt;
    if (!strcmp(name, "nvk_dq")) return g_dq_on;
    if (!strcmp(name, "nvk_dq_async_submit")) return g_async_flag;
    // 本夹具数主线程上的整池 reset（异步提交下应全挪到录制线程、关着时全在主线程）；完成线程预重置（nvk_seg_cmd_prereset，
    // 缺省 1）把 reset 挪到第三个线程，两种情形都会记成「不在主线程」，关掉。预重置路径由 seg-cmd-prereset 夹具测
    if (!strcmp(name, "nvk_seg_cmd_prereset")) return 0;
    return dflt;
}

static _Atomic uint32_t g_loss_report_seen;
static _Atomic uint32_t g_drain_stall_seen;

void nvn_plat_log(int level, const char *cls, const char *text) {
    (void)level; (void)cls;
    if (text && strstr(text, "device-lost first site=queue-submit"))
        atomic_fetch_add_explicit(&g_loss_report_seen, 1, memory_order_relaxed);
    if (text && strstr(text, "drain waits over")) {
        atomic_fetch_add_explicit(&g_drain_stall_seen, 1, memory_order_relaxed);
        fprintf(stderr, "[nvn_plat_log] %s\n", text);
    }
}

// 判红即 _exit(1)，不回 main 走 exit()：此时设备没关，录制线程（dq=1）可能还在建管线（缺 BC 的档按需建计算解码管线），
// exit() 跑 loader / 驱动的退出清理会和它抢，loader 报 Invalid device [VUID-…]、进程 abort。
// 负对照按「日志无 VUID」判，这条抢跑会把预期的红判成「触发了 VVL」（12-15 CI fixtures-1of8 no_bc 档）。
#define REQUIRE(cond) do { \
    if (!(cond)) { fprintf(stderr, "【红】dq-async-submit failed line %d: %s\n", __LINE__, #cond); fflush(NULL); _exit(1); } \
} while (0)
#define GPU(call) do { \
    nvn_gpu_rc rc_ = (call); \
    if (!nvn_gpu_ok(rc_)) { fprintf(stderr, "【红】gpu failed line %d: rc=%d why=%s\n", __LINE__, rc_.code, err.why); fflush(NULL); _exit(1); } \
} while (0)

enum { W = 8, H = 8, BYTES = W * H * 4, N_SEGS = 36 };

struct done_log {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint32_t count;
    uint64_t sigs[64];
    uint32_t statuses[64];
};

static void on_done_log(void *user, const nvn_gpu_done *d) {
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

static int wait_done_count(struct done_log *l, uint32_t want, uint64_t timeout_ms) {
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += (time_t)(timeout_ms / 1000);
    dl.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&l->mu);
    while (l->count < want) {
        if (pthread_cond_timedwait(&l->cv, &l->mu, &dl) != 0) break;
    }
    uint32_t got = l->count;
    pthread_mutex_unlock(&l->mu);
    return got >= want;
}

static void seg_color(uint32_t seg, uint8_t rgba[4]) {
    rgba[0] = (uint8_t)((seg * 7u + 17u) & 0xffu);
    rgba[1] = (uint8_t)((seg * 13u + 53u) & 0xffu);
    rgba[2] = (uint8_t)((seg * 29u + 97u) & 0xffu);
    rgba[3] = 255u;
}

static int record_clear_copy_seg(nvn_gpu_tex tex, nvn_gpu_view view, nvn_gpu_buf rb,
                                 uint32_t seg_idx, uint64_t signal, struct done_log *log) {
    nvn_gpu_err err = {0};
    nvn_gpu_cmd_desc cd = {0};
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(&cd, &cmd, &err));
    uint8_t c8[4];
    seg_color(seg_idx, c8);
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
    NVNcopyRegion reg = {0, 0, 0, W, H, 1};
    nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, &reg, rb, (uint64_t)seg_idx * BYTES, W * 4, BYTES);
    GPU(nvn_gpu_cmd_commit(cmd, signal, on_done_log, log, &err));
    return 0;
}

static int run_multi_seg(const char *mode, int expect_async) {
    struct s2a_vk_device dev = {0};
    char why[256] = "";
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);
    nvn_gpu_open_desc od = {.host_device = &dev};
    nvn_gpu_err err = {0};
    GPU(nvn_gpu_open(&od, &err));

    nvn_gpu_tex_desc td = {0};
    td.d.width = W; td.d.height = H; td.d.depth = 1; td.d.levels = 1;
    td.d.target = NVN_TEXTURE_TARGET_2D; td.d.format = NVN_FORMAT_RGBA8;
    td.usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED;
    nvn_gpu_tex main_tex = NULL;
    GPU(nvn_gpu_tex_create(&td, &main_tex, &err));
    nvn_gpu_view main_view = NULL;
    GPU(nvn_gpu_view_create(main_tex, NULL, &main_view, &err));
    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create((uint64_t)N_SEGS * BYTES, NVN_GPU_MEM_SHARED, NULL, &rb, &err));

    nvn_gpu_tex extra_tex[6] = {0};
    uint32_t n_extra = 0;

    struct done_log log = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};
    const uint64_t async_before = nvn_vk_dbg_dq_async_submits ? nvn_vk_dbg_dq_async_submits() : 0;
    atomic_store_explicit(&g_submits_total, 0, memory_order_relaxed);
    atomic_store_explicit(&g_submits_off_main, 0, memory_order_relaxed);
    atomic_store_explicit(&g_submits_on_main, 0, memory_order_relaxed);
    atomic_store_explicit(&g_begin_off_main, 0, memory_order_relaxed);
    atomic_store_explicit(&g_reset_pool_off_main, 0, memory_order_relaxed);
    atomic_store_explicit(&g_observe, 1, memory_order_release);

    for (uint32_t i = 0; i < N_SEGS; i++) {
        // 中段穿插新建纹理（进 g_newimg，异步提交里走 init_cb 转布局）
        if ((i % 6u) == 0u && n_extra < 6u) {
            GPU(nvn_gpu_tex_create(&td, &extra_tex[n_extra], &err));
            n_extra++;
        }
        // 中段穿插 cmd_abort（验证在途 OP_DQ_BEGIN_CMD 被放弃后零泄漏/零 VUID）
        if (i == 10u || i == 22u) {
            nvn_gpu_cmd_desc ab_d = {0};
            nvn_gpu_cmd ab = NULL;
            GPU(nvn_gpu_cmd_begin(&ab_d, &ab, &err));
            nvn_gpu_cmd_abort(ab);
        }
        const uint64_t sig = (uint64_t)i + 1u;
        REQUIRE(record_clear_copy_seg(main_tex, main_view, rb, i, sig, &log) == 0);
        // 立刻调 fence_wait 验证 submitted_add 已在 commit 返回前占位（绝不误报 E_ARG）
        if (i == 0u || i == 7u || i == 15u || i == 23u || i == N_SEGS - 1u) {
            GPU(nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &err));
            // 让 worker 把池归还回收表，确保后续段真实命中 seg_take_cmd
            if (i < N_SEGS - 1u) { struct timespec ts = {0, 10000000L}; nanosleep(&ts, NULL); }
        }
    }

    REQUIRE(wait_done_count(&log, N_SEGS, 10000));
    atomic_store_explicit(&g_observe, 0, memory_order_release);

    const uint64_t async_after = nvn_vk_dbg_dq_async_submits ? nvn_vk_dbg_dq_async_submits() : 0;
    const uint64_t async_delta = async_after - async_before;
    const uint32_t sub_tot = atomic_load_explicit(&g_submits_total, memory_order_relaxed);
    const uint32_t sub_off = atomic_load_explicit(&g_submits_off_main, memory_order_relaxed);
    const uint32_t sub_on = atomic_load_explicit(&g_submits_on_main, memory_order_relaxed);
    const uint32_t beg_off = atomic_load_explicit(&g_begin_off_main, memory_order_relaxed);
    const uint32_t rst_off = atomic_load_explicit(&g_reset_pool_off_main, memory_order_relaxed);

    printf("dq-async-submit mode=%s dq=%d expect_async=%d segs=%u submits=%u(off=%u,on=%u) async_dbg=%llu begin_off=%u reset_off=%u\n",
           mode, g_dq_on, expect_async, N_SEGS, sub_tot, sub_off, sub_on,
           (unsigned long long)async_delta, beg_off, rst_off);

    // 校验 36 段回调严格按 signal 1..36 升序且全部 OK
    REQUIRE(log.count == N_SEGS);
    for (uint32_t i = 0; i < N_SEGS; i++) {
        REQUIRE(log.sigs[i] == (uint64_t)i + 1u);
        REQUIRE(log.statuses[i] == NVN_GPU_DONE_OK);
    }

    // 校验每段读回像素精确匹配
    const uint8_t *cpu = (const uint8_t *)nvn_gpu_buf_cpu(rb);
    REQUIRE(cpu != NULL);
    for (uint32_t i = 0; i < N_SEGS; i++) {
        uint8_t want[4];
        seg_color(i, want);
        const uint8_t *segp = cpu + (size_t)i * BYTES;
        for (uint32_t p = 0; p < W * H; p++) {
            const uint8_t *px = segp + p * 4u;
            if (px[0] != want[0] || px[1] != want[1] || px[2] != want[2] || px[3] != want[3]) {
                fprintf(stderr, "【红】seg %u px %u mismatch: want=%02x%02x%02x%02x got=%02x%02x%02x%02x\n",
                        i, p, want[0], want[1], want[2], want[3], px[0], px[1], px[2], px[3]);
                return 1;
            }
        }
    }

    if (expect_async) {
        REQUIRE(nvn_vk_dbg_dq_async_submits != NULL);
        REQUIRE(async_delta >= 32u);
        REQUIRE(sub_off >= 32u);
        REQUIRE(beg_off >= 32u);
        REQUIRE(rst_off >= 8u);
    } else {
        REQUIRE(async_delta == 0u);
        REQUIRE(sub_off == 0u);
        REQUIRE(sub_on >= N_SEGS);
        // 开段 begin / 整池 reset 与异步提交无关：两级回放开着就走录制线程，关着全在主线程
        REQUIRE(g_dq_on ? beg_off >= 32u : beg_off == 0u);
        REQUIRE(g_dq_on ? rst_off >= 8u : rst_off == 0u);
    }

    for (uint32_t i = 0; i < n_extra; i++) nvn_gpu_tex_release(extra_tex[i]);
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_view_release(main_view);
    nvn_gpu_tex_release(main_tex);
    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    s2a_vk_device_destroy(&dev, 1);
    return 0;
}

static int run_fault_inject(const char *mode, VkResult inject_err) {
    struct s2a_vk_device dev = {0};
    char why[256] = "";
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);
    nvn_gpu_open_desc od = {.host_device = &dev};
    nvn_gpu_err err = {0};
    GPU(nvn_gpu_open(&od, &err));

    nvn_gpu_tex_desc td = {0};
    td.d.width = W; td.d.height = H; td.d.depth = 1; td.d.levels = 1;
    td.d.target = NVN_TEXTURE_TARGET_2D; td.d.format = NVN_FORMAT_RGBA8;
    td.usage = NVN_GPU_TEX_RENDER;
    nvn_gpu_tex tex = NULL;
    GPU(nvn_gpu_tex_create(&td, &tex, &err));
    nvn_gpu_view view = NULL;
    GPU(nvn_gpu_view_create(tex, NULL, &view, &err));
    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create((uint64_t)8 * BYTES, NVN_GPU_MEM_SHARED, NULL, &rb, &err));

    struct done_log log = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

    // 段 1 正常跑通
    REQUIRE(record_clear_copy_seg(tex, view, rb, 0, 1, &log) == 0);
    GPU(nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &err));
    REQUIRE(wait_done_count(&log, 1, 5000));
    REQUIRE(log.sigs[0] == 1 && log.statuses[0] == NVN_GPU_DONE_OK);

    // 武装：段 2 的异步 vkQueueSubmit 延迟 15ms 后失败；主线程同时将段 2..5 全部提交进 DQ 环
    atomic_store_explicit(&g_fault_fired, 0, memory_order_relaxed);
    atomic_store_explicit(&g_submits_after_fault, 0, memory_order_relaxed);
    atomic_store_explicit(&g_loss_report_seen, 0, memory_order_relaxed);
    atomic_store_explicit(&g_fault_code, (int)inject_err, memory_order_relaxed);
    atomic_store_explicit(&g_fault_arm, 1, memory_order_release);

    for (uint32_t i = 1; i <= 4; i++) {
        // 段 2..5 中前几段可能异步返回 OK，后面的可能已观察到 failed_state 直接返回 E_FAILED；两者均合法
        nvn_gpu_cmd_desc cd = {0};
        nvn_gpu_cmd cmd = NULL;
        nvn_gpu_rc brc = nvn_gpu_cmd_begin(&cd, &cmd, &err);
        if (!nvn_gpu_ok(brc)) {
            REQUIRE(brc.code == NVN_GPU_E_FAILED || brc.code == NVN_GPU_E_DEVICE);
            break;
        }
        nvn_gpu_pass_desc pass = {
            .ncolor = 1,
            .color = {{.view = view, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE}},
            .w = W, .h = H, .layers = 1,
        };
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_rc crc = nvn_gpu_cmd_commit(cmd, (uint64_t)i + 1u, on_done_log, &log, &err);
        REQUIRE(nvn_gpu_ok(crc) || crc.code == NVN_GPU_E_FAILED || crc.code == NVN_GPU_E_DEVICE);
    }

    // 至少段 2 与其后的在途段均须收到回调（因为延迟 15ms，段 2..5 全部进入 commit）
    REQUIRE(wait_done_count(&log, 5, 10000));
    REQUIRE(atomic_load_explicit(&g_fault_fired, memory_order_acquire) == 1);
    const uint32_t after_fault = atomic_load_explicit(&g_submits_after_fault, memory_order_relaxed);
    printf("dq-async-submit mode=%s dq=%d done_count=%u submits_after_fault=%u\n",
           mode, g_dq_on, log.count, after_fault);

    REQUIRE(after_fault == 0u);
    if (inject_err == VK_ERROR_DEVICE_LOST)
        REQUIRE(atomic_load_explicit(&g_loss_report_seen, memory_order_relaxed) == 1u);
    REQUIRE(log.count == 5u);
    for (uint32_t i = 1; i < 5u; i++) {
        REQUIRE(log.sigs[i] == (uint64_t)i + 1u);
        REQUIRE(log.statuses[i] == NVN_GPU_DONE_FAILED);
    }
    for (uint64_t sig = 2; sig <= 5; sig++) {
        nvn_gpu_rc wrc = nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &err);
        REQUIRE(wrc.code == NVN_GPU_E_FAILED);
    }
    {
        nvn_gpu_cmd_desc cd = {0};
        nvn_gpu_cmd cmd = NULL;
        nvn_gpu_rc brc = nvn_gpu_cmd_begin(&cd, &cmd, &err);
        REQUIRE(brc.code == NVN_GPU_E_FAILED || brc.code == NVN_GPU_E_DEVICE);
    }

    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_view_release(view);
    nvn_gpu_tex_release(tex);
    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    s2a_vk_device_destroy(&dev, 1);
    return 0;
}

// 并发 AB-BA 死锁压测：主线程刚把异步段排进 DQ 环（录制线程正在跑 OP_DQ_CALL = asub_exec），
// 主线程立刻释放未被引用的 view/tex/buf（触发持 g_mu 调 DQ_DESTROY -> vk_dq_drain()）。
// 若 asub_exec 任何路径获取 g_mu，此处在 10ms 内 100% 死锁并触发 drain > 1s 红报 / timeout。
static int run_gmu_drain_abba_stress(void) {
    enum { N_ITERS = 48 };
    struct s2a_vk_device dev = {0};
    char why[256] = "";
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);
    nvn_gpu_open_desc od = {.host_device = &dev};
    nvn_gpu_err err = {0};
    GPU(nvn_gpu_open(&od, &err));

    nvn_gpu_tex_desc td = {0};
    td.d.width = W; td.d.height = H; td.d.depth = 1; td.d.levels = 1;
    td.d.target = NVN_TEXTURE_TARGET_2D; td.d.format = NVN_FORMAT_RGBA8;
    td.usage = NVN_GPU_TEX_RENDER;
    nvn_gpu_tex main_tex = NULL;
    GPU(nvn_gpu_tex_create(&td, &main_tex, &err));
    nvn_gpu_view main_view = NULL;
    GPU(nvn_gpu_view_create(main_tex, NULL, &main_view, &err));
    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create((uint64_t)N_ITERS * BYTES, NVN_GPU_MEM_SHARED, NULL, &rb, &err));

    nvn_gpu_tex tmp_tex[N_ITERS];
    nvn_gpu_view tmp_view[N_ITERS];
    nvn_gpu_buf tmp_buf[N_ITERS];
    for (uint32_t i = 0; i < N_ITERS; i++) {
        tmp_tex[i] = NULL; tmp_view[i] = NULL; tmp_buf[i] = NULL;
        GPU(nvn_gpu_tex_create(&td, &tmp_tex[i], &err));
        GPU(nvn_gpu_view_create(tmp_tex[i], NULL, &tmp_view[i], &err));
        GPU(nvn_gpu_buf_create(256, NVN_GPU_MEM_SHARED, NULL, &tmp_buf[i], &err));
    }

    struct done_log log = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};
    atomic_store_explicit(&g_submits_total, 0, memory_order_relaxed);
    atomic_store_explicit(&g_submits_off_main, 0, memory_order_relaxed);
    atomic_store_explicit(&g_submits_on_main, 0, memory_order_relaxed);
    atomic_store_explicit(&g_drain_stall_seen, 0, memory_order_relaxed);
    atomic_store_explicit(&g_abba_delay_us, 2500, memory_order_release);
    atomic_store_explicit(&g_observe, 1, memory_order_release);

    for (uint32_t i = 0; i < N_ITERS; i++) {
        REQUIRE(record_clear_copy_seg(main_tex, main_view, rb, i, (uint64_t)i + 1u, &log) == 0);
        // 立刻在主线程持 g_mu 触发 vkDestroyImageView / vkDestroyImage / vkDestroyBuffer -> vk_dq_drain()
        nvn_gpu_view_release(tmp_view[i]);
        nvn_gpu_tex_release(tmp_tex[i]);
        nvn_gpu_buf_release(tmp_buf[i], NULL, NULL);
    }

    GPU(nvn_gpu_fence_wait(N_ITERS, S2A_TEST_FENCE_NS, &err));
    REQUIRE(wait_done_count(&log, N_ITERS, 10000));
    atomic_store_explicit(&g_observe, 0, memory_order_release);
    atomic_store_explicit(&g_abba_delay_us, 0, memory_order_release);

    const uint32_t sub_off = atomic_load_explicit(&g_submits_off_main, memory_order_relaxed);
    const uint32_t sub_on = atomic_load_explicit(&g_submits_on_main, memory_order_relaxed);
    const uint32_t stalls = atomic_load_explicit(&g_drain_stall_seen, memory_order_relaxed);
    printf("dq-async-submit mode=abba dq=%d iters=%u submits_off=%u submits_on=%u drain_stalls=%u\n",
           g_dq_on, (unsigned)N_ITERS, sub_off, sub_on, stalls);

    REQUIRE(stalls == 0u);
    REQUIRE(sub_off == N_ITERS);
    REQUIRE(sub_on == 0u);
    REQUIRE(log.count == N_ITERS);
    for (uint32_t i = 0; i < N_ITERS; i++) {
        REQUIRE(log.sigs[i] == (uint64_t)i + 1u);
        REQUIRE(log.statuses[i] == NVN_GPU_DONE_OK);
    }

    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_view_release(main_view);
    nvn_gpu_tex_release(main_tex);
    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    s2a_vk_device_destroy(&dev, 1);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <on|off|fault|fault-lost|abba|withdraw> <dq:0|1>\n", argv[0]);
        return 2;
    }
    g_main_th = pthread_self();
    const char *mode = argv[1];
    g_dq_on = atoi(argv[2]) != 0;

    if (!strcmp(mode, "on")) {
        g_async_flag = 1;
        return run_multi_seg(mode, g_dq_on ? 1 : 0);
    }
    if (!strcmp(mode, "off")) {
        g_async_flag = 0;
        return run_multi_seg(mode, 0);
    }
    if (!strcmp(mode, "withdraw")) {
        g_async_flag = 0;
        return run_multi_seg(mode, 1);   // 负对照：开关关闭却按异步期望验收，必须报红
    }
    if (!strcmp(mode, "fault")) {
        g_async_flag = 1;
        return run_fault_inject(mode, VK_ERROR_OUT_OF_HOST_MEMORY);
    }
    if (!strcmp(mode, "fault-lost")) {
        g_async_flag = 1;
        return run_fault_inject(mode, VK_ERROR_DEVICE_LOST);
    }
    if (!strcmp(mode, "abba")) {
        g_async_flag = 1;
        return run_gmu_drain_abba_stress();
    }
    return 2;
}
