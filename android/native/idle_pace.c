// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 闲时省电：无输入且画面静止才降 30 帧（说明见 idle_pace.h）。原方案与作者：#3035 moongrant（无输入 5 秒降 30、条件变量即时唤醒、
//   闲时放开 GPU 提频与长帧日志）；12-12 复审改为再加「画面静止」一条（过场 / 演示这类无输入但画面在动的段不降）。
#include "idle_pace.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef S2A_IDLE_TEST
#include <stdio.h>
#define IDLE_LOG(...) (fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
static uint64_t idle_now(void) { return s2a_idle_test_now(); }
static int idle_enabled_platform(void) { const char *e = getenv("S2A_IDLE_POWER_SAVE"); return !(e && !strcmp(e, "0")); }
#else
#include <android/log.h>
#include <sys/system_properties.h>
#define IDLE_LOG(...) __android_log_print(ANDROID_LOG_INFO, "S2Arm", __VA_ARGS__)
static uint64_t idle_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static int idle_enabled_platform(void) {
    const char *e = getenv("S2A_IDLE_POWER_SAVE");
    if (e && !strcmp(e, "0")) return 0;
    char prop[PROP_VALUE_MAX] = {0};
    return !(__system_property_get("debug.s2a.idle_save", prop) > 0 && prop[0] == '0' && !prop[1]);
}
#endif

enum { IDLE_WARMUP_PRESENTS = 600, IDLE_STATIC_FRAMES = 30 };
#define IDLE_NO_INPUT_NS 5000000000ULL
#define IDLE_PERIOD_NS 33333333ULL

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv;
static int g_cv_ready;
static _Atomic uint64_t g_last_input_ns;
static _Atomic int g_active;            // 正按 30 帧节拍
static _Atomic int g_warm;              // 过了开局 600 帧
static _Atomic uint64_t g_input_gen;    // 每次输入 +1：签名计数据此作废
static int g_enabled = -1;
// 只在输入线程用
static uint32_t g_prev_btn;
static int32_t g_prev_s[4];
// 只在上屏线程用
static uint64_t g_presents, g_prev_present_ns, g_sig, g_sig_gen;
static unsigned g_static_n;

static int idle_enabled(void) {
    if (g_enabled < 0) g_enabled = idle_enabled_platform();
    return g_enabled;
}

static void idle_wake_locked(void) {
    if (g_cv_ready) pthread_cond_broadcast(&g_cv);
}

static void idle_input_now(void) {
    atomic_store_explicit(&g_last_input_ns, idle_now(), memory_order_relaxed);
    atomic_fetch_add_explicit(&g_input_gen, 1, memory_order_relaxed);
    if (atomic_load_explicit(&g_active, memory_order_relaxed)) {
        pthread_mutex_lock(&g_mu);
        atomic_store_explicit(&g_active, 0, memory_order_relaxed);
        idle_wake_locked();
        pthread_mutex_unlock(&g_mu);
        IDLE_LOG("[s2a-idle] 有输入，立刻回满帧");
    }
}

void s2a_idle_note_input(uint32_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry) {
    const int held = buttons || lx || ly || rx || ry;
    const int changed = buttons != g_prev_btn || lx != g_prev_s[0] || ly != g_prev_s[1] || rx != g_prev_s[2] || ry != g_prev_s[3];
    if (!held && !changed) return;
    g_prev_btn = buttons; g_prev_s[0] = lx; g_prev_s[1] = ly; g_prev_s[2] = rx; g_prev_s[3] = ry;
    idle_input_now();
}

void s2a_idle_note_activity(void) { idle_input_now(); }

int s2a_idle_is_active(void) { return atomic_load_explicit(&g_active, memory_order_relaxed); }

static int idle_no_input(uint64_t now) {
    const uint64_t last = atomic_load_explicit(&g_last_input_ns, memory_order_relaxed);
    return now > last && now - last >= IDLE_NO_INPUT_NS;
}

int s2a_idle_sig_wanted(void) {
    return idle_enabled() && atomic_load_explicit(&g_warm, memory_order_relaxed) && idle_no_input(idle_now());
}

void s2a_idle_note_sig(uint64_t sig, int ok) {
    const uint64_t gen = atomic_load_explicit(&g_input_gen, memory_order_relaxed);
    const int same = ok && g_static_n && gen == g_sig_gen && sig == g_sig;
    g_sig = sig; g_sig_gen = gen;
    if (!same) {
        g_static_n = ok;   // 这一帧本身是新一串的第一帧
        if (atomic_load_explicit(&g_active, memory_order_relaxed)) {
            atomic_store_explicit(&g_active, 0, memory_order_relaxed);   // 只有上屏线程会睡、也只有它报签名：不用叫醒
            IDLE_LOG("[s2a-idle] 画面变了，回满帧");
        }
        return;
    }
    if (g_static_n < IDLE_STATIC_FRAMES) g_static_n++;
    if (g_static_n >= IDLE_STATIC_FRAMES && idle_no_input(idle_now()) &&
        !atomic_exchange_explicit(&g_active, 1, memory_order_relaxed))
        IDLE_LOG("[s2a-idle] 无输入 5 秒且画面连续 %d 帧不变，上屏降到 30 帧", IDLE_STATIC_FRAMES);
}

void s2a_idle_pace_after_present(double period_s) {
    if (!idle_enabled()) return;
    uint64_t now = idle_now();
    if (++g_presents == 1) atomic_store_explicit(&g_last_input_ns, now, memory_order_relaxed);   // 开局算一次输入
    if (g_presents == IDLE_WARMUP_PRESENTS) atomic_store_explicit(&g_warm, 1, memory_order_relaxed);
    // 本来就 ≤ 30 帧（周期 > 20 ms）不管；没进闲时照常
    if (period_s > 0.020 || !atomic_load_explicit(&g_active, memory_order_relaxed)) { g_prev_present_ns = now; return; }
    pthread_mutex_lock(&g_mu);
#ifndef S2A_IDLE_TEST
    if (!g_cv_ready) {
        pthread_condattr_t a;
        pthread_condattr_init(&a);
        pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
        pthread_cond_init(&g_cv, &a);
        pthread_condattr_destroy(&a);
        g_cv_ready = 1;
    }
#endif
    // 补睡到上一帧 + 33.3 ms（上一帧太久以前就从现在起算）；输入一来 idle_input_now 清 g_active 并叫醒
    const uint64_t until = g_prev_present_ns && now > g_prev_present_ns && now - g_prev_present_ns < 100000000ULL
        ? g_prev_present_ns + IDLE_PERIOD_NS : now + IDLE_PERIOD_NS;
    while (atomic_load_explicit(&g_active, memory_order_relaxed) && (now = idle_now()) < until) {
#ifdef S2A_IDLE_TEST
        break;   // 测试钟不走：只核是否进了等待（见 idle_pace_test.c 的计时替身）
#else
        struct timespec ts = {(time_t)(until / 1000000000ULL), (long)(until % 1000000000ULL)};
        if (pthread_cond_timedwait(&g_cv, &g_mu, &ts)) break;
#endif
    }
    pthread_mutex_unlock(&g_mu);
    g_prev_present_ns = idle_now();
}

#ifdef S2A_IDLE_TEST
void s2a_idle_test_reset(void) {
    atomic_store(&g_last_input_ns, 0); atomic_store(&g_active, 0); atomic_store(&g_warm, 0); atomic_store(&g_input_gen, 0);
    g_enabled = -1; g_prev_btn = 0; memset(g_prev_s, 0, sizeof g_prev_s);
    g_presents = g_prev_present_ns = g_sig = g_sig_gen = 0; g_static_n = 0;
}
#endif
