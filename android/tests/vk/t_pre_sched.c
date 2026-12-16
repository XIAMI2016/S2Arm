// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 跨局预建共用层（android/native/nvn/backend_vulkan_pre.inc）本身的单测，不建 Vulkan 对象、只用替身类：
//   ① 调度：低 order 先做完；同 order 一组内轮转（大池镜像与贴图 / RT 同在 order 2，不轮转则镜像排在贴图整轮之后）
//   ② 清单头不符 / 旧格式：文件在就给本类 load(NULL, 0)（各类据此照打「局中：…做完」读数行，manifest=0）
//   ③ 弃用旧清单后本局打脏落新格式，下一局读得回正文；工作线程没清单、没活时不起
//   ④ 预算：pre_budget_take / give 配对后 pre_reserved 归零，多还不下溢
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "s2a_hostapi.h"

#define S2A_PRE_TEST 1
static uint64_t add_sat(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }
static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void deadline_after(struct timespec *ts, uint64_t ns) {
    uint64_t t = add_sat(now_ns(), ns);
    ts->tv_sec = (time_t)(t / 1000000000ull);
    ts->tv_nsec = (long)(t % 1000000000ull);
}
enum { NVN_PLAT_LOG_INFO = 0 };
void nvn_plat_log(int level, const char *cls, const char *text) { (void)level; fprintf(stderr, "[%s] %s\n", cls, text); }
int nvn_plat_flag(const char *name, int dflt) { (void)name; return dflt; }
int nvn_gpu_memory_budget(uint64_t *usage, uint64_t *budget) { *usage = *budget = 0; return 0; }
static struct { VkPhysicalDeviceProperties properties; int transform_feedback_enabled; } g_dev;
static struct { __typeof__(&g_dev) dev; } g = {&g_dev};

#include "backend_vulkan_pre.inc"

int pre_test_meminfo(uint64_t *avail, uint64_t *total) { *avail = 64ull << 30; *total = 128ull << 30; return 1; }

static unsigned g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; fprintf(stderr, "FAIL pre_sched: " __VA_ARGS__); fputc('\n', stderr); } } while (0)

// 替身类：left 项活，每建一项把类字母记进 seq
static pthread_mutex_t seq_mu = PTHREAD_MUTEX_INITIALIZER;
static char seq[64];
static int seq_n;
static int left_r, left_a, left_b;
static int build(int *left, char tag) {
    pthread_mutex_lock(&seq_mu);
    const int did = *left > 0;
    if (did) { (*left)--; if (seq_n < (int)sizeof seq - 1) seq[seq_n++] = tag; }
    pthread_mutex_unlock(&seq_mu);
    return did;
}
static int build_r(uint64_t now) { (void)now; return build(&left_r, 'R'); }
static int build_a(uint64_t now) { (void)now; return build(&left_a, 'A'); }
static int build_b(uint64_t now) { (void)now; return build(&left_b, 'B'); }
static const struct pre_kind kind_r = {.name = "r", .order = 0, .build_one = build_r};
static const struct pre_kind kind_a = {.name = "a", .order = 2, .build_one = build_a};
static const struct pre_kind kind_b = {.name = "b", .order = 2, .build_one = build_b};

// 落盘替身：load 记下收到的正文（NULL = 文件在但头不符）
static int loads;
static char loaded[64];
static int loaded_null;
static void s_load(const char *body, size_t n) {
    loads++;
    loaded_null = body == NULL;
    snprintf(loaded, sizeof loaded, "%.*s", (int)(n < 63 ? n : 63), body ? body : "");
}
static void s_save(FILE *out) { fputs("row 1\n", out); }
static const struct pre_kind kind_s = {.name = "s", .file = "s.tsv", .order = 1, .debounce_ns = 0, .load = s_load, .save = s_save};

static void wait_until(int (*done)(void), const char *what) {
    for (int i = 0; i < 500 && !done(); i++) usleep(10000);
    CHECK(done(), "等不到：%s", what);
}
static int sched_done(void) { pthread_mutex_lock(&seq_mu); const int d = left_r + left_a + left_b == 0; pthread_mutex_unlock(&seq_mu); return d; }
static int loaded_once(void) { return loads >= 1; }
static int saved_new(void) {
    FILE *f = fopen("s.tsv", "r");
    char head[64] = "";
    if (f) { if (!fgets(head, sizeof head, f)) head[0] = 0; fclose(f); }
    return !strncmp(head, "S2A_PRE_V1\ts\t", 13);
}

int main(int argc, char **argv) {
    if (argc != 2 || chdir(argv[1])) { fprintf(stderr, "用法：t_pre_sched <空目录>\n"); return 2; }
    char dir[512];
    if (!getcwd(dir, sizeof dir)) return 2;

    // ① 调度：R（order 0）3 项，A、B（同 order 2，A 先登记）各 4 项
    pre_open();
    left_r = 3; left_a = left_b = 4;
    CHECK(pre_activate(&kind_r, dir, NULL) && pre_activate(&kind_a, dir, NULL) && pre_activate(&kind_b, dir, NULL), "登记三类");
    pthread_mutex_lock(&pre_mu);
    const int started_early = pre_started;
    pthread_mutex_unlock(&pre_mu);
    CHECK(!started_early, "没清单、没活：登记时不起工作线程");
    pre_kick();
    wait_until(sched_done, "三类建完");
    CHECK(!strcmp(seq, "RRRABABABAB"), "建的先后 期望 RRRABABABAB（order 0 先做完，同 order 2 两类轮转）→ 实 %s", seq);
    CHECK(pre_stop_until(add_sat(now_ns(), 5000000000ull)), "停机");

    // ②③ 旧格式清单：文件在 → load(NULL, 0)；打脏落新格式；下一局读回正文
    FILE *f = fopen("s.tsv", "w");
    assert(f);
    fputs("S2A_RPP_V0\told header\nrow old\n", f);
    fclose(f);
    pre_open();
    loads = 0;
    CHECK(pre_activate(&kind_s, dir, NULL), "登记落盘类");
    wait_until(loaded_once, "读旧格式清单");
    CHECK(loads == 1 && loaded_null, "旧格式清单 期望 load(NULL, 0) 一次 → 实 %d 次、正文%s", loads, loaded_null ? "空" : loaded);
    pre_dirty(&kind_s);
    wait_until(saved_new, "落新格式清单");
    CHECK(pre_stop_until(add_sat(now_ns(), 5000000000ull)), "停机");
    pre_open();
    loads = 0;
    CHECK(pre_activate(&kind_s, dir, NULL), "下一局登记");
    wait_until(loaded_once, "读新格式清单");
    CHECK(loads == 1 && !loaded_null && !strcmp(loaded, "row 1\n"), "下一局 期望读回正文「row 1」→ 实 %d 次、%s", loads, loaded_null ? "空" : loaded);
    CHECK(pre_stop_until(add_sat(now_ns(), 5000000000ull)), "停机");
    unlink("s.tsv");

    // ④ 预算取还
    pre_open();
    const char *why = NULL;
    CHECK(pre_budget_take(100 << 20, &why) && pre_budget_take(50 << 20, &why), "取预算 期望成功 → 实拒（%s）", why ? why : "-");
    pre_budget_give(100 << 20);
    pre_budget_give(50 << 20);
    CHECK(pre_reserved == 0, "取还配对后 pre_reserved 期望 0 → 实 %llu", (unsigned long long)pre_reserved);
    pre_budget_give(1);
    CHECK(pre_reserved == 0, "多还不下溢 期望 0 → 实 %llu", (unsigned long long)pre_reserved);

    if (g_fail) { fprintf(stderr, "t_pre_sched：%u 项红\n", g_fail); return 1; }
    printf("PASS pre_sched：同 order 轮转、旧格式按 0 行交给本类、弃用后下一局读回、预算取还归零\n");
    return 0;
}
