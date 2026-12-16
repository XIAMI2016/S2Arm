// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// mono_wait.h：等待期间墙钟往前跳，按单调钟的等待不提前醒。
//   不改系统时间（门禁机共用）：-Wl,--wrap=clock_gettime 让本进程读到的墙钟比真实墙钟慢 SKEW 秒，
//   等价于「算好截止时刻之后墙钟往前跳了 SKEW 秒」——内核按真实墙钟判超时，老写法的截止时刻早已过去。
//   负对照：老写法（墙钟截止 + 缺省条件变量）在同一模拟下 50 ms 内就醒，证明模拟确实复现了这个缺陷。
#include "../../runtime/include/s2a_mono_wait.h"
#include <stdio.h>
#include <stdlib.h>

#define SKEW_S 10
#define WAIT_MS 300
int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t id, struct timespec *ts) {
    int rc = __real_clock_gettime(id, ts);
    if (!rc && id == CLOCK_REALTIME) ts->tv_sec -= SKEW_S;
    return rc;
}
static long long mono_ms(void) { struct timespec t; __real_clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; }
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;   // 缺省（墙钟）条件变量：生产代码里被改的那些都是这样建的
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("【红】"); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(int argc, char **argv) {
    const int neg = argc > 1 && argv[1][0] == 'n';   // neg：只跑负对照（老写法），由脚本包进负对照标记
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_nsec += WAIT_MS * 1000000L; if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&mu);
    long long t0 = mono_ms(); int rc = pthread_cond_timedwait(&cv, &mu, &dl); long long old_ms = mono_ms() - t0;
    pthread_mutex_unlock(&mu);
    CHECK(rc == ETIMEDOUT && old_ms < 50, "负对照没复现：老写法应在墙钟前跳下立刻超时，实际 rc=%d 用了 %lld ms", rc, old_ms);
    if (neg) { printf("%s: 负对照 老写法在墙钟前跳下 %lld ms 就醒（rc=%d）\n", fails ? "FAIL" : "PASS", old_ms, rc); return fails ? 1 : 0; }
    // 新写法：同一模拟下等满
    struct timespec md = s2a_mono_after_ns((uint64_t)WAIT_MS * 1000000ull);
    pthread_mutex_lock(&mu);
    t0 = mono_ms(); rc = s2a_cond_wait_mono(&cv, &mu, &md); long long new_ms = mono_ms() - t0;
    pthread_mutex_unlock(&mu);
    CHECK(rc == ETIMEDOUT && new_ms >= WAIT_MS - 5, "墙钟前跳 %d 秒后单调钟等待提前醒：rc=%d 只等了 %lld ms（要 %d ms）", SKEW_S, rc, new_ms, WAIT_MS);
    CHECK(new_ms < WAIT_MS + 2000, "单调钟等待多等了：%lld ms", new_ms);
    // 截止时刻进位：0.999 秒 + 2 ns 不出非法 tv_nsec
    struct timespec c = s2a_mono_after_ns(1999999999ull);
    CHECK(c.tv_nsec >= 0 && c.tv_nsec < 1000000000L, "截止时刻 tv_nsec 越界：%ld", c.tv_nsec);
    printf("%s: mono_wait 老写法 %lld ms（负对照）/ 新写法 %lld ms（要 ≥ %d）\n", fails ? "FAIL" : "PASS", old_ms, new_ms, WAIT_MS - 5);
    return fails ? 1 : 0;
}
