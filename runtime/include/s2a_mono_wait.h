// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 带超时的条件变量等待一律按单调钟（CLOCK_MONOTONIC）算截止时刻：墙钟会跳（NTP 步进、玩家改时间、自动校时），
//   按墙钟算的截止时刻一跳就让等待提前醒（往前跳）或被拉长（往回跳，10 秒上限可能变成几小时）。
//   安卓（bionic API 30 起，minSdk 30）与 glibc（2.30 起）有 pthread_cond_clockwait，不用改条件变量的初始化；
//   macOS 只给宿主做语法 / 单测，没有 clockwait，按剩余时长走 pthread_cond_timedwait_relative_np（调用方都是循环重判条件，提前醒无妨）。
#ifndef S2A_MONO_WAIT_INCLUDED_H
#define S2A_MONO_WAIT_INCLUDED_H
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>

#if defined(__APPLE__)
// macOS 只在 _DARWIN_C_SOURCE 下声明它；宿主单测常按 -std=c11 严格模式编（android_pipe_ht_test 等），补同签名声明
int pthread_cond_timedwait_relative_np(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
#endif
#if defined(__GLIBC__) && !defined(__USE_GNU)
// glibc 只在 _GNU_SOURCE 下声明 pthread_cond_clockwait（2.30 起有）；没开这个宏的宿主单测编译单元补同签名声明
int pthread_cond_clockwait(pthread_cond_t *__restrict, pthread_mutex_t *__restrict, clockid_t, const struct timespec *__restrict);
#endif

// 现在起 ns 纳秒后的单调钟截止时刻
static inline struct timespec s2a_mono_after_ns(uint64_t ns) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    const uint64_t n = (uint64_t)t.tv_nsec + ns % 1000000000ull;
    t.tv_sec += (time_t)(ns / 1000000000ull + n / 1000000000ull);
    t.tv_nsec = (long)(n % 1000000000ull);
    return t;
}

// 等到被唤醒或单调钟到 deadline；返回值同 pthread_cond_timedwait（0 / ETIMEDOUT / 其他错误码）
static inline int s2a_cond_wait_mono(pthread_cond_t *cv, pthread_mutex_t *mu, const struct timespec *deadline) {
#if defined(__APPLE__)
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    const long long left = (long long)(deadline->tv_sec - now.tv_sec) * 1000000000LL + (long long)(deadline->tv_nsec - now.tv_nsec);
    if (left <= 0) return ETIMEDOUT;
    const struct timespec rel = {(time_t)(left / 1000000000LL), (long)(left % 1000000000LL)};
    return pthread_cond_timedwait_relative_np(cv, mu, &rel);
#else
    return pthread_cond_clockwait(cv, mu, CLOCK_MONOTONIC, deadline);
#endif
}
#endif
