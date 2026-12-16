// 条件变量按单调钟等到截止时刻。默认的 pthread_cond_timedwait 按 CLOCK_REALTIME 判超时：墙上时间被校时往前拨（WSL、手机联网对时）
//   就提前超时，往回拨就多等，等待上限形同虚设（报告读数 nvn_be_report_settle 的单测因此在门禁机上偶发红）。
//   截止时刻一律用 mono_now_ns() 算，等待交给 mono_cond_wait_until：
//   安卓（bionic，minSdk 30）/ 鸿蒙（musl）/ Linux glibc 2.30+ 用 pthread_cond_clockwait(CLOCK_MONOTONIC)，条件变量不用改属性；
//   macOS / iOS 没有它，用相对时长等，剩余时长每次按单调钟重算。返回 0 / ETIMEDOUT（到点才报），语义同 pthread_cond_timedwait。
#pragma once
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>

#if defined(__GLIBC__) && !defined(__USE_GNU) && !defined(__ANDROID__)
// glibc 只在 _GNU_SOURCE 下声明它（2.30 起导出）；宿主单测用 -D_DEFAULT_SOURCE 编
extern int pthread_cond_clockwait(pthread_cond_t *__restrict, pthread_mutex_t *__restrict, clockid_t, const struct timespec *__restrict);
#endif

static inline uint64_t mono_now_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static inline int mono_cond_wait_until(pthread_cond_t *cv, pthread_mutex_t *mu, uint64_t deadline_ns) {
    const uint64_t now = mono_now_ns();
    if (now >= deadline_ns) return ETIMEDOUT;
#ifdef __APPLE__
    const uint64_t left = deadline_ns - now;
    const struct timespec rel = {(time_t)(left / 1000000000ull), (long)(left % 1000000000ull)};
    const int rc = pthread_cond_timedwait_relative_np(cv, mu, &rel);
#else
    const struct timespec at = {(time_t)(deadline_ns / 1000000000ull), (long)(deadline_ns % 1000000000ull)};
    const int rc = pthread_cond_clockwait(cv, mu, CLOCK_MONOTONIC, &at);
#endif
    return rc == ETIMEDOUT && mono_now_ns() < deadline_ns ? 0 : rc;
}
