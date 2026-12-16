// SPDX-License-Identifier: Apache-2.0
// ADPF is a scheduling hint; it does not choose CPUs or prove performance.
// All session calls and the pending span are serialized by mu because the NDK
// session API is not thread safe. The recorded worker (async translation thread
// or, in synchronous mode, the submit caller) may differ from the presenter.
// 补齐（参照 nx2android perf_android.c、BananaNative vka_perf.c、BOTWRecompAndroid，均 MIT）：多线程入会（API 34 setThreads）、
// 带 GPU 时长上报（API 35 reportActualWorkDuration2）和图形管线会话（API 36）。按同一帧的完成证据上报。
#include "adpf_hint.h"
#include "system_tuning.h"
#include "capacity_affinity.h"
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <time.h>
#include <limits.h>
#include <string.h>
#include <stdio.h>
#ifndef S2A_ADPF_TEST
#include <dirent.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <android/api-level.h>
#include <android/log.h>
#include <sys/system_properties.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

enum { ADPF_MAX_THREADS = 5, ADPF_MAX_PINNED = 4, ADPF_SCAN_FRAMES = 300, ADPF_MAX_TASKS = 512 };
// 运行时探到的可选能力（backend_caps）：缺哪一位就走那一步的旧行为
enum { CAP_THREADS = 1, CAP_REPORT2 = 2, CAP_PIPELINE = 8 };
typedef int (*duration_fn)(void *, int64_t);
typedef void (*close_fn)(void *);
typedef int (*threads_fn)(void *, const int32_t *, size_t);
typedef int (*report2_fn)(void *, int64_t, int64_t, int64_t, int64_t);
#ifdef S2A_ADPF_TEST
extern uint64_t s2a_adpf_test_now(void);
extern uint64_t s2a_adpf_test_cpu_now(int32_t);
extern int32_t s2a_adpf_test_tid(void);
extern void *s2a_adpf_test_create(const int32_t *, size_t, int64_t);
extern int s2a_adpf_test_create_pipeline(const int32_t *, size_t, int64_t, void **);
extern int s2a_adpf_test_update(void *, int64_t);
extern int s2a_adpf_test_report(void *, int64_t);
extern void s2a_adpf_test_close(void *);
extern int s2a_adpf_test_enabled(void);
extern int s2a_adpf_test_device_api(void);
extern int s2a_adpf_test_caps(void);
extern int s2a_adpf_test_pipeline_limit(void);
extern int s2a_adpf_test_set_threads(void *, const int32_t *, size_t);
extern int s2a_adpf_test_report2(void *, int64_t, int64_t, int64_t, int64_t);
extern int s2a_adpf_test_read_tasks(struct s2a_adpf_task *, int);
extern void s2a_adpf_test_log(const char *, ...) __attribute__((format(printf, 1, 2)));
#define ADPF_LOG(...) s2a_adpf_test_log(__VA_ARGS__)
static uint64_t monotonic_ns(void) { return s2a_adpf_test_now(); }
static int32_t current_tid(void) { return s2a_adpf_test_tid(); }
#define backend_create_plain s2a_adpf_test_create
#define backend_create_pipeline s2a_adpf_test_create_pipeline
#define backend_pipeline_limit s2a_adpf_test_pipeline_limit
static duration_fn backend_update = s2a_adpf_test_update, backend_report = s2a_adpf_test_report;
static close_fn backend_close = s2a_adpf_test_close;
static threads_fn backend_set_threads = s2a_adpf_test_set_threads;
static report2_fn backend_report2 = s2a_adpf_test_report2;
static int backend_init(void) { return 1; }
static void backend_release(void) {}
static int backend_caps(void) {
    const int features = s2a_adpf_test_caps();
    return s2a_adpf_test_device_api() >= 36 ? features : features & ~CAP_PIPELINE;
}
static int platform_enabled(void) { return s2a_adpf_test_enabled() != 0; }
static int read_tasks(struct s2a_adpf_task *out, int max) { return s2a_adpf_test_read_tasks(out, max); }
static long clk_tck(void) { return 100; }
#else
struct APerformanceHintManager;
struct APerformanceHintSession;
struct AWorkDuration;
struct ASessionCreationConfig;
static struct APerformanceHintManager *(*get_manager)(void);
static struct APerformanceHintSession *(*create_session)(struct APerformanceHintManager *, const int32_t *, size_t, int64_t);
static int (*update_session)(struct APerformanceHintSession *, int64_t);
static int (*report_session)(struct APerformanceHintSession *, int64_t);
static void (*close_session)(struct APerformanceHintSession *);
static int (*set_threads_session)(struct APerformanceHintSession *, const pid_t *, size_t);  // API 34
static int (*report2_session)(struct APerformanceHintSession *, struct AWorkDuration *);  // API 35
static struct AWorkDuration *(*wd_create)(void);
static void (*wd_release)(struct AWorkDuration *);
static void (*wd_start)(struct AWorkDuration *, int64_t), (*wd_total)(struct AWorkDuration *, int64_t),
            (*wd_cpu)(struct AWorkDuration *, int64_t), (*wd_gpu)(struct AWorkDuration *, int64_t);
static struct ASessionCreationConfig *(*cfg_create)(void);
static void (*cfg_release)(struct ASessionCreationConfig *),
            (*cfg_tids)(struct ASessionCreationConfig *, const pid_t *, size_t),
            (*cfg_target)(struct ASessionCreationConfig *, int64_t),
            (*cfg_pipeline)(struct ASessionCreationConfig *, _Bool);
static int (*create_with_cfg)(struct APerformanceHintManager *, struct ASessionCreationConfig *, struct APerformanceHintSession **);
static int (*get_pipeline_limit)(struct APerformanceHintManager *);
static int caps;
static struct AWorkDuration *work_duration;   // 复用的 AWorkDuration（只在 mu 里用）
#define ADPF_LOG(...) __android_log_print(ANDROID_LOG_INFO, "S2Arm", __VA_ARGS__)
static int platform_enabled(void) {
    char value[PROP_VALUE_MAX] = {0};
    return __system_property_get("debug.s2a.adpf", value) <= 0 || strcmp(value, "0") != 0;
}
static void *android_lib;
static int attempted_load, api_supported;
static uint64_t monotonic_ns(void) {
    struct timespec t;
    return clock_gettime(CLOCK_MONOTONIC, &t) ? 0 : (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}
static int32_t current_tid(void) {
#if defined(__APPLE__)
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);   // macOS 无 SYS_gettid，仅宿主语法检查走到
    return (int32_t)tid;
#else
    return (int32_t)syscall(SYS_gettid);
#endif
}
static void *backend_create_plain(const int32_t *tids, size_t n, int64_t target) {
    struct APerformanceHintManager *manager = get_manager();
    return manager ? create_session(manager, tids, n, target) : NULL;
}
static int backend_pipeline_limit(void) {
    struct APerformanceHintManager *manager = get_manager();
    return manager && get_pipeline_limit ? get_pipeline_limit(manager) : 0;
}
static int backend_create_pipeline(const int32_t *tids, size_t n, int64_t target, void **out) {
    struct APerformanceHintManager *manager = get_manager();
    if (!manager) return ENODEV;
    struct ASessionCreationConfig *c = cfg_create();
    if (!c) return ENOMEM;
    struct APerformanceHintSession *s = NULL;
    cfg_tids(c, tids, n); cfg_target(c, target); cfg_pipeline(c, 1);
    const int r = create_with_cfg(manager, c, &s);
    cfg_release(c);
    *out = s;
    return r;
}
static int backend_update_real(void *s, int64_t ns) { return update_session(s, ns); }
static int backend_report_real(void *s, int64_t ns) { return report_session(s, ns); }
static void backend_close_real(void *s) { close_session(s); }
static int backend_set_threads_real(void *s, const int32_t *tids, size_t n) { return set_threads_session(s, tids, n); }
static int backend_report2_real(void *s, int64_t start, int64_t total, int64_t cpu, int64_t gpu) {
    if (!work_duration && !(work_duration = wd_create())) return -1;
    wd_start(work_duration, start); wd_total(work_duration, total); wd_cpu(work_duration, cpu); wd_gpu(work_duration, gpu);
    return report2_session(s, work_duration);
}
// 停局：释放复用的 AWorkDuration（mu 里调）
static void backend_release(void) { if (work_duration && wd_release) wd_release(work_duration); work_duration = NULL; }
static duration_fn backend_update = backend_update_real, backend_report = backend_report_real;
static close_fn backend_close = backend_close_real;
static threads_fn backend_set_threads = backend_set_threads_real;
static report2_fn backend_report2 = backend_report2_real;
static int backend_caps(void) { return caps; }
static long clk_tck(void) { static long hz; if (!hz) { hz = sysconf(_SC_CLK_TCK); if (hz <= 0) hz = 100; } return hz; }
// /proc/self/task/<tid>/stat 第 14、15 项 utime + stime（时钟滴答；参照 nx2android perf_android.c task_ticks）
static uint64_t task_ticks(int tid) {
    char path[64], b[512];
    snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
    FILE *f = fopen(path, "re");
    if (!f) return 0;
    const size_t n = fread(b, 1, sizeof b - 1, f); fclose(f); b[n] = 0;
    const char *c = strrchr(b, ')');
    if (!c) return 0;
    unsigned long long ut = 0, st = 0; int field = 2;
    for (const char *t = c + 1; *t && field < 15; t++)
        if (*t == ' ') { field++; if (field == 14) ut = strtoull(t + 1, NULL, 10); else if (field == 15) st = strtoull(t + 1, NULL, 10); }
    return ut + st;
}
static int read_tasks(struct s2a_adpf_task *out, int max) {
    DIR *d = opendir("/proc/self/task");
    if (!d) return 0;
    int n = 0; struct dirent *e;
    while (n < max && (e = readdir(d))) {
        const int tid = atoi(e->d_name);
        if (tid > 0) { out[n].tid = tid; out[n].ticks = task_ticks(tid); n++; }
    }
    closedir(d);
    return n;
}
// APerformanceHint_* needs API 33+ (absent on API 30-32: dlsym misses, hint off): resolve the
// symbols lazily so the API 35/36 additions stay optional instead of requiring
// a newer platform or failing to load.
// APK 门禁以较高 API 真头核对动态函数类型。生产对象仍可按 API 34 编译，
// 因为 typeof(&symbol) 本身也会触发 availability 检查。
#define ADPF_LOOKUP(ptr, symbol) ((ptr) = (__typeof__(ptr))dlsym(android_lib, #symbol))
#ifdef S2A_ADPF_CHECK_SIGNATURES
#include <android/performance_hint.h>
#define ADPF_LOAD(ptr, symbol) do { \
    _Static_assert(__builtin_types_compatible_p(__typeof__(ptr), __typeof__(&symbol)), #symbol " signature"); \
    ADPF_LOOKUP(ptr, symbol); \
} while (0)
#else
#define ADPF_LOAD ADPF_LOOKUP
#endif
#if defined(S2A_ADPF_CHECK_SIGNATURES) && __ANDROID_API__ >= 36
#define ADPF_LOAD_36 ADPF_LOAD
#else
#define ADPF_LOAD_36 ADPF_LOOKUP
#endif

static int backend_init(void) {
    if (attempted_load) return api_supported;
    attempted_load = 1;
    android_lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (!android_lib) { ADPF_LOG("[s2a-adpf] libandroid.so unavailable; hint disabled"); return 0; }
    ADPF_LOAD(get_manager, APerformanceHint_getManager);
    ADPF_LOAD(create_session, APerformanceHint_createSession);
    ADPF_LOAD(update_session, APerformanceHint_updateTargetWorkDuration);
    ADPF_LOAD(report_session, APerformanceHint_reportActualWorkDuration);
    ADPF_LOAD(close_session, APerformanceHint_closeSession);
    api_supported = get_manager && create_session && update_session && report_session && close_session;
    if (!api_supported) { ADPF_LOG("[s2a-adpf] APerformanceHint_* missing; hint disabled"); return 0; }
    ADPF_LOAD(set_threads_session, APerformanceHint_setThreads);
    ADPF_LOAD(report2_session, APerformanceHint_reportActualWorkDuration2);
    ADPF_LOAD(wd_create, AWorkDuration_create);
    ADPF_LOAD(wd_start, AWorkDuration_setWorkPeriodStartTimestampNanos);
    ADPF_LOAD(wd_total, AWorkDuration_setActualTotalDurationNanos);
    ADPF_LOAD(wd_cpu, AWorkDuration_setActualCpuDurationNanos);
    ADPF_LOAD(wd_gpu, AWorkDuration_setActualGpuDurationNanos);
    if (android_get_device_api_level() >= 36) {
        ADPF_LOAD_36(cfg_create, ASessionCreationConfig_create);
        ADPF_LOAD_36(cfg_release, ASessionCreationConfig_release);
        ADPF_LOAD_36(cfg_tids, ASessionCreationConfig_setTids);
        ADPF_LOAD_36(cfg_target, ASessionCreationConfig_setTargetWorkDurationNanos);
        ADPF_LOAD_36(cfg_pipeline, ASessionCreationConfig_setGraphicsPipeline);
        ADPF_LOAD_36(create_with_cfg, APerformanceHint_createSessionUsingConfig);
        ADPF_LOAD_36(get_pipeline_limit, APerformanceHint_getMaxGraphicsPipelineThreadsCount);
    }
    ADPF_LOAD(wd_release, AWorkDuration_release);
    caps = (set_threads_session ? CAP_THREADS : 0)
         | (report2_session && wd_create && wd_start && wd_total && wd_cpu && wd_gpu ? CAP_REPORT2 : 0)
         | (cfg_create && cfg_release && cfg_tids && cfg_target && cfg_pipeline && create_with_cfg ? CAP_PIPELINE : 0);
    return api_supported;
}
#endif
static void *backend_create(int cap, int max_cap, const int32_t *tids, int *n, int64_t target, int *last_rc) {
    if (last_rc) *last_rc = 0;
    if (!(cap & CAP_PIPELINE)) return backend_create_plain(tids, (size_t)*n, target);

    static int logged;
    const int log_probe = logged < 3;
    int result = ENOTSUP;
    if (max_cap > 0 && (cap & CAP_REPORT2)) {
        for (int count = *n; count > 0; count--) {
            void *s = NULL;
            const int rc = backend_create_pipeline(tids, (size_t)count, target, &s);
            if (!rc && s) {
                if (log_probe && count < *n) logged++;
                *n = count;
                return s;
            }
            result = rc ? rc : EIO;
            // Android 可能在 EBUSY 时返回占用累计额度的句柄，下探前先关闭。
            const int has_failed_handle = s != NULL;
            if (has_failed_handle) backend_close(s);
            if (log_probe)
                ADPF_LOG("[s2a-adpf] graphics pipeline probe max_cap=%d requested_threads=%d rc=%d failed_handle_closed=%d",
                         max_cap, count, result, has_failed_handle);
        }
    }
    if (last_rc) *last_rc = result;
    // 全拒仍停用图形负载的提示：普通会话接管曾伴随 GPU 降频。
    if (log_probe) {
        logged++;
        ADPF_LOG("[s2a-adpf] graphics pipeline session refused (%d) max_cap=%d actual_threads=0; ADPF skipped", result, max_cap);
    }
    return NULL;
}
// ---- 纯函数 ----
int64_t s2a_adpf_target_ns(int64_t frame_period_ns) {
    // 目标收紧到当前周期的 3/4（参照 BOTWRecompAndroid）：给满整个周期时，21 ms 的帧在 33 ms 目标下显得宽裕，调度器把频率压到
    //   「刚好够」，稍重一帧就晚一个刷新。用当前周期、不用本局最短周期：锁 30 帧的游戏若菜单跑过 60 帧，按最短周期会一直要
    //   12.5 ms 的时钟，白耗电也涨不了帧（ADPF 没有「没收益就退避」）；掉档追回由 CPU 托底按本局最短周期判（它有退避）。
    const int64_t base = frame_period_ns;
    return base > 0 ? base / 4 * 3 + base % 4 * 3 / 4 : 0;   // = floor(base × 3 / 4)，不溢出
}
static int tid_in(const int32_t *a, int n, int32_t t) {
    for (int i = 0; i < n; i++) if (a[i] == t) return 1;
    return 0;
}
// 参照 nx2android perf_android.c hint_threads_scan：增量 ≥ 15% 一个核、从忙到闲依次入，上次扫描不在的新线程这次不算
int s2a_adpf_pick_threads(const struct s2a_adpf_task *cur, int ncur, const struct s2a_adpf_task *prev, int nprev,
                          uint64_t wall_ns, long hz, const int32_t *must, int nmust, int32_t *out, int max) {
    int n = 0;
    for (int i = 0; i < nmust && n < max; i++) if (must[i] > 0 && !tid_in(out, n, must[i])) out[n++] = must[i];
    if (!wall_ns || hz <= 0) return n;
    const double need = 0.15 * (double)wall_ns / 1e9 * (double)hz;   // 滴答数
    while (n < max) {
        int best = -1; uint64_t best_used = 0;
        for (int i = 0; i < ncur; i++) {
            if (cur[i].tid <= 0 || tid_in(out, n, cur[i].tid)) continue;
            int j = 0;
            while (j < nprev && prev[j].tid != cur[i].tid) j++;
            if (j == nprev) continue;
            const uint64_t used = cur[i].ticks > prev[j].ticks ? cur[i].ticks - prev[j].ticks : 0;
            if (used > 0 && (double)used >= need && (best < 0 || used > best_used)) { best = i; best_used = used; }
        }
        if (best < 0) break;
        out[n++] = cur[best].tid;
    }
    return n;
}
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int foreground, surface, stopping;
static void *session;
static _Atomic int session_active;
static int32_t session_tid;
static int session_max_cap;   // 系统报告的图形线程上限，普通会话为 0
static int session_thread_limit;   // 本轮发生降阶时，仅在本会话内沿用成功的额度
static int64_t session_target;
enum { ADPF_CALM_WARMUP = 30, ADPF_BURST_HOLD = 90 };
static uint64_t adpf_prev_end_ns;
static int adpf_calm_streak, adpf_burst_left, adpf_heavy_streak;
// One in-flight frame span: the sequence it belongs to, the CLOCK_MONOTONIC
// instant its first job began, and the tid that ran that job.
static uint64_t work_seq, work_begin, work_cpu_begin;
static uint64_t self_thread_cpu_ns(void) {
#ifdef S2A_ADPF_TEST
    return 0;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}
static int32_t work_tid;
// Lock-free fast path mirror of work_seq: repeat jobs of the same frame skip mu.
static _Atomic uint64_t pending_seq;
#ifndef S2A_ADPF_TEST
static _Thread_local int32_t cached_tid;
#endif
static uint64_t retry_at;
enum { MAX_CREATE_FAILURES = 4 };
static unsigned create_failures;
static uint64_t property_checked;
static int enabled = 1;
// 会话成员（全在 mu 里动）：pinned = 登记的常驻帧线程（录制线程），跨会话保留；extra = 最近一次扫描挑出的忙线程；
//   members = 会话里现在的成员。threads_dirty：pinned 变了，下一帧补进会话。session_gen：扫描在锁外读 /proc，回来时会话换过就作废
static int32_t pinned[ADPF_MAX_PINNED], extra[ADPF_MAX_THREADS], members[ADPF_MAX_THREADS];
#ifndef S2A_ADPF_TEST
static clockid_t pinned_clock[ADPF_MAX_PINNED];
#endif
static int npinned, nextra, nmembers, threads_dirty, scan_frames;
static uint64_t session_gen, members_gen;
static int thread_logs;
static int pipeline_ebusy_streak;
static int logged_legacy_report2;
// 普通会话沿用 nvk_diag 的 GPUTIME 位 已结算的诊断读数。
static _Atomic uint64_t legacy_gpu_acc, legacy_gpu_last;
static _Atomic int legacy_gpu_seen;
static struct { unsigned report2, report2_fail; } stats;
// 帧起点、呈现接纳和 GPU 完成可以乱序到达。会话代号防止旧设备回调污染新会话。
// 完成线程只持 gpu_mu，绝不经过持 mu 的 NDK 会话调用。
enum { ADPF_FRAME_SLOTS = 32 };
struct adpf_frame {
    uint64_t seq, begin, cpu_begin, cpu, gpu, complete, membership;
    int64_t target;
    int accepted, gpu_missing;
};
static pthread_mutex_t gpu_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t gpu_session, gpu_seq;
static struct adpf_frame gpu_frames[ADPF_FRAME_SLOTS];
// 忙线程扫描的上一份快照（scan_mu 里动，不占 mu）
static pthread_mutex_t scan_mu = PTHREAD_MUTEX_INITIALIZER;
static struct s2a_adpf_task scan_prev[ADPF_MAX_TASKS], scan_cur[ADPF_MAX_TASKS];
static int scan_nprev;
static uint64_t scan_prev_ns;
int s2a_adpf_session_active(void) {
    return atomic_load_explicit(&session_active, memory_order_relaxed);
}
static int enabled_locked(uint64_t now) {
    if (!property_checked || now < property_checked || now - property_checked >= 1000000000ULL) {
        int was = enabled;
        enabled = platform_enabled(); property_checked = now;
        if (was != enabled) ADPF_LOG("[s2a-adpf] enabled=%d (debug.s2a.adpf)", enabled);
    }
    return enabled;
}
static void clear_work_locked(void) {
    work_seq = work_begin = work_cpu_begin = 0; work_tid = 0;
    atomic_store_explicit(&pending_seq, 0, memory_order_release);
}
static void log_stats_locked(void) {
    ADPF_LOG("[s2a-adpf] stats tid=%d max_cap=%d actual_threads=%d report2=%u report2_fail=%u workload_inc=0 workload_inc_fail=0 workload_inc_gpu=0",
             session_tid, session_max_cap, nmembers, stats.report2, stats.report2_fail);
}
static void close_locked(void) {
    if (s2a_adpf_gpu_session()) {
        pthread_mutex_lock(&gpu_mu);
        atomic_store_explicit(&gpu_session, 0, memory_order_release);
        atomic_store_explicit(&gpu_seq, 0, memory_order_release);
        memset(gpu_frames, 0, sizeof gpu_frames);
        pthread_mutex_unlock(&gpu_mu);
    }
    atomic_store_explicit(&session_active, 0, memory_order_relaxed);
    if (session) {
        if (session_max_cap) log_stats_locked();
        ADPF_LOG("[s2a-adpf] close tid=%d", session_tid);
        backend_close(session);
    }
    session = NULL; session_tid = 0; session_target = 0; session_max_cap = session_thread_limit = 0;
    nextra = nmembers = 0;
    adpf_prev_end_ns = 0; adpf_calm_streak = 0; adpf_burst_left = 0; adpf_heavy_streak = 0;
    clear_work_locked();
}
static void fail_locked(uint64_t now) {
    close_locked();
    retry_at = now > UINT64_MAX - 1000000000ULL ? UINT64_MAX : now + 1000000000ULL;
}
// 呈现（测量）线程优先，再按顺序加入去重后的常驻线程、忙线程。
static int build_members_locked(int32_t presenter, int32_t *out, int max_cap) {
    const int limit = max_cap > 0 && max_cap < ADPF_MAX_THREADS ? max_cap : ADPF_MAX_THREADS;
    int n = 0;
    if (presenter > 0) out[n++] = presenter;
    for (int i = 0; i < npinned && n < limit; i++) if (!tid_in(out, n, pinned[i])) out[n++] = pinned[i];
    for (int i = 0; i < nextra && n < limit; i++) if (!tid_in(out, n, extra[i])) out[n++] = extra[i];
    return n;
}
static void apply_members_locked(void) {
    int32_t list[ADPF_MAX_THREADS];
    const int n = build_members_locked(session_tid, list, session_thread_limit);
    threads_dirty = 0;
    int same = n == nmembers;
    for (int i = 0; same && i < n; i++) same = tid_in(members, nmembers, list[i]);
    if (same || !session) return;
    const int result = backend_set_threads(session, list, (size_t)n);
    if (result) {
        if (thread_logs++ < 3) ADPF_LOG("[s2a-adpf] setThreads refused (threads=%d) max_cap=%d actual_threads=%d", n, session_max_cap, nmembers);
        // 超额度时 Android 可能已改成员，继续用这个图形会话的结果未定义。
        if (result == EBUSY && session_max_cap) fail_locked(monotonic_ns());
        return;
    }
    memcpy(members, list, sizeof list[0] * (size_t)n); nmembers = n;
    members_gen++;
    if (thread_logs++ < 8) {
        char text[96]; int o = 0;
        for (int i = 0; i < n && o < (int)sizeof text; i++) o += snprintf(text + o, sizeof text - o, " %d", list[i]);
        ADPF_LOG("[s2a-adpf] threads=%d:%s max_cap=%d actual_threads=%d", n, text, session_max_cap, nmembers);
    }
}
void s2a_adpf_pin_self(void) {
    const int32_t tid = current_tid();
    if (tid <= 0) return;
    pthread_mutex_lock(&mu);
    if (!tid_in(pinned, npinned, tid) && npinned < ADPF_MAX_PINNED) {
#ifndef S2A_ADPF_TEST
        pinned_clock[npinned] = 0;
        (void)pthread_getcpuclockid(pthread_self(), &pinned_clock[npinned]);
#endif
        pinned[npinned++] = tid;
        threads_dirty = 1;
    }
    pthread_mutex_unlock(&mu);
}
// 图形会话的 CPU 分项是成员线程的实际运行时间，可以与 GPU 执行重叠。
static uint64_t graphics_cpu_now_locked(void) {
    uint64_t total = 0;
    for (int i = 0; i < nmembers; i++) {
#ifdef S2A_ADPF_TEST
        uint64_t ns = s2a_adpf_test_cpu_now(members[i]);
#else
        clockid_t clock = CLOCK_THREAD_CPUTIME_ID;
        if (members[i] != session_tid) {
            int p = 0;
            while (p < npinned && pinned[p] != members[i]) p++;
            if (p == npinned || !pinned_clock[p]) return 0;
            clock = pinned_clock[p];
        }
        struct timespec ts;
        if (clock_gettime(clock, &ts)) return 0;
        uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
        if (!ns || ns > UINT64_MAX - total) return 0;
        total += ns;
    }
    return total;
}
uint64_t s2a_adpf_gpu_session(void) {
    return atomic_load_explicit(&gpu_session, memory_order_acquire);
}
uint64_t s2a_adpf_gpu_seq(void) {
    return atomic_load_explicit(&gpu_seq, memory_order_acquire);
}
static struct adpf_frame *gpu_frame(uint64_t seq) { return &gpu_frames[seq % ADPF_FRAME_SLOTS]; }

void s2a_adpf_legacy_gpu_segment(uint64_t gpu_ns) {
    if (s2a_adpf_gpu_session()) return;
    atomic_fetch_add_explicit(&legacy_gpu_acc, gpu_ns, memory_order_relaxed);
    atomic_store_explicit(&legacy_gpu_seen, 1, memory_order_relaxed);
}
void s2a_adpf_legacy_gpu_frame_end(void) {
    if (atomic_exchange_explicit(&legacy_gpu_seen, 0, memory_order_relaxed)) {
        const uint64_t ns = atomic_exchange_explicit(&legacy_gpu_acc, 0, memory_order_relaxed);
        atomic_store_explicit(&legacy_gpu_last, ns, memory_order_relaxed);
    }
}

void s2a_adpf_gpu_segment(uint64_t epoch, uint64_t seq, uint64_t gpu_ns, int measured) {
    if (!epoch || !seq) return;
    pthread_mutex_lock(&gpu_mu);
    struct adpf_frame *f = gpu_frame(seq);
    if (epoch == s2a_adpf_gpu_session() && f->seq == seq && !f->complete) {
        if (measured && gpu_ns <= UINT64_MAX - f->gpu) f->gpu += gpu_ns;
        else f->gpu_missing = 1;
    }
    pthread_mutex_unlock(&gpu_mu);
}
void s2a_adpf_gpu_frame_end(uint64_t epoch, uint64_t seq, uint64_t completed_ns) {
    if (!epoch || !seq) return;
    pthread_mutex_lock(&gpu_mu);
    struct adpf_frame *f = gpu_frame(seq);
    if (epoch == s2a_adpf_gpu_session() && f->seq == seq) {
        if (completed_ns > f->begin) f->complete = completed_ns;
        else *f = (struct adpf_frame){0};
    }
    pthread_mutex_unlock(&gpu_mu);
}
void s2a_adpf_present_result(uint64_t seq, int accepted) {
    if (!seq || !s2a_adpf_gpu_session()) return;
    pthread_mutex_lock(&mu);
    const uint64_t cpu = accepted && session_max_cap && current_tid() == session_tid ? graphics_cpu_now_locked() : 0;
    pthread_mutex_lock(&gpu_mu);
    struct adpf_frame *f = gpu_frame(seq);
    if (f->seq == seq) {
        if (accepted) {
            f->accepted = 1;
            if (f->membership == members_gen && f->cpu_begin && cpu > f->cpu_begin) f->cpu = cpu - f->cpu_begin;
        } else *f = (struct adpf_frame){0};
    }
    pthread_mutex_unlock(&gpu_mu);
    pthread_mutex_unlock(&mu);
}
// 每 ADPF_SCAN_FRAMES 帧一次，在呈现线程上、mu 外读 /proc；第一次只记基线
static void threads_scan(uint64_t now, uint64_t gen, const int32_t *must, int nmust) {
    if (pthread_mutex_trylock(&scan_mu)) return;
    const int n = read_tasks(scan_cur, ADPF_MAX_TASKS);
    int32_t pick[ADPF_MAX_THREADS]; int np = 0;
    if (n > 0 && scan_nprev > 0 && now > scan_prev_ns)
        np = s2a_adpf_pick_threads(scan_cur, n, scan_prev, scan_nprev, now - scan_prev_ns, clk_tck(), must, nmust, pick, ADPF_MAX_THREADS);
    if (n > 0) { memcpy(scan_prev, scan_cur, sizeof scan_cur[0] * (size_t)n); scan_nprev = n; scan_prev_ns = now; }
    pthread_mutex_unlock(&scan_mu);
    if (np <= 0) return;
    pthread_mutex_lock(&mu);
    if (session && session_gen == gen) {
        nextra = 0;
        for (int i = 0; i < np; i++) if (!tid_in(must, nmust, pick[i])) extra[nextra++] = pick[i];
        apply_members_locked();
    }
    pthread_mutex_unlock(&mu);
}
static int report_graphics_frames_locked(void) {
    for (;;) {
        struct adpf_frame sample = {0};
        pthread_mutex_lock(&gpu_mu);
        struct adpf_frame *first = NULL;
        for (unsigned i = 0; i < ADPF_FRAME_SLOTS; i++) {
            struct adpf_frame *f = &gpu_frames[i];
            if (f->seq && f->accepted && f->complete && (!first || f->seq < first->seq)) first = f;
        }
        if (first) { sample = *first; *first = (struct adpf_frame){0}; }
        pthread_mutex_unlock(&gpu_mu);
        if (!sample.seq) return 0;

        const uint64_t raw_total = sample.complete - sample.begin;
        const uint64_t gpu = sample.gpu_missing ? 0 : sample.gpu;
        if (sample.membership != members_gen || sample.target != session_target ||
            sample.begin > INT64_MAX || raw_total > INT64_MAX || sample.cpu > INT64_MAX ||
            gpu > raw_total || (!sample.cpu && !gpu)) continue;
        uint64_t total = raw_total;
        // In verified 60 FPS calm mode, sample.begin was stamped before the ~5.5ms VSync sleep,
        // inflating raw_total past the 16.15ms target and tricking SM8650 PowerHAL into 2.5 GHz boost.
        // Report true active work (max(cpu, gpu) + 10% pipeline overlap headroom, clamped to [gpu, raw_total]).
        if (adpf_burst_left == 0 && adpf_calm_streak >= ADPF_CALM_WARMUP) {
            uint64_t active = sample.cpu > gpu ? sample.cpu : gpu;
            if (active > 0) {
                uint64_t est = active + active / 10;
                if (est < gpu) est = gpu;
                if (est < total) total = est;
            }
        }
        const int result = backend_report2(session, (int64_t)sample.begin, (int64_t)total,
                                           (int64_t)sample.cpu, (int64_t)gpu);
        if (result) { stats.report2_fail++; return result; }
        if (++stats.report2 == 1)
            ADPF_LOG("[s2a-adpf] report2 ok seq=%llu total_ns=%llu cpu_ns=%llu gpu_ns=%llu",
                     (unsigned long long)sample.seq, (unsigned long long)total,
                     (unsigned long long)sample.cpu, (unsigned long long)gpu);
    }
}
void s2a_adpf_set_foreground(int v) {
    pthread_mutex_lock(&mu); foreground = !!v;
    if (!foreground) { close_locked(); retry_at = 0; pipeline_ebusy_streak = 0; create_failures = 0; }
    pthread_mutex_unlock(&mu);
}
void s2a_adpf_set_surface(int v) {
    pthread_mutex_lock(&mu); surface = !!v;
    if (!surface) { close_locked(); retry_at = 0; pipeline_ebusy_streak = 0; create_failures = 0; }
    pthread_mutex_unlock(&mu);
}
void s2a_adpf_work_begin(uint64_t seq) {
    if (!seq || atomic_load_explicit(&pending_seq, memory_order_acquire) == seq) return;
#ifdef S2A_ADPF_TEST
    const int32_t tid = current_tid();
#else
    if (!cached_tid) cached_tid = current_tid();
    const int32_t tid = cached_tid;
#endif
    const uint64_t now = monotonic_ns();
    pthread_mutex_lock(&mu);
    if (!stopping && foreground && surface && now && tid > 0 && now >= retry_at) {
        if (work_seq != seq) {
            work_seq = seq; work_begin = now; work_cpu_begin = self_thread_cpu_ns(); work_tid = tid;
            if (session_max_cap && tid == session_tid) {
                const uint64_t cpu = graphics_cpu_now_locked();
                pthread_mutex_lock(&gpu_mu);
                *gpu_frame(seq) = (struct adpf_frame){
                    .seq = seq, .begin = now, .cpu_begin = cpu, .membership = members_gen,
                };
                atomic_store_explicit(&gpu_seq, seq, memory_order_release);
                pthread_mutex_unlock(&gpu_mu);
            } else if (session_max_cap) atomic_store_explicit(&gpu_seq, 0, memory_order_release);
        }
        atomic_store_explicit(&pending_seq, work_seq, memory_order_release);
    }
    pthread_mutex_unlock(&mu);
}
static int api_level(int cap) {
    return cap & CAP_PIPELINE ? 36 : cap & CAP_REPORT2 ? 35 : cap & CAP_THREADS ? 34 : 33;
}
static int report_plain_frame_locked(int cap, uint64_t began, uint64_t elapsed) {
    const uint64_t measured = atomic_exchange_explicit(&legacy_gpu_last, 0, memory_order_relaxed);
    const int64_t gpu = measured > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)measured;
    if ((cap & CAP_REPORT2) && gpu > 0 &&
        !backend_report2(session, (int64_t)began, (int64_t)elapsed, (int64_t)elapsed, gpu)) {
        if (!logged_legacy_report2) {
            logged_legacy_report2 = 1;
            ADPF_LOG("[s2a-adpf] report2 ok work_ns=%lld gpu_ns=%lld", (long long)elapsed, (long long)gpu);
        }
        return 0;
    }
    return backend_report(session, (int64_t)elapsed);
}

void s2a_adpf_frame_end(int64_t target_ns, uint64_t seq) {
    const uint64_t now = monotonic_ns();
    pthread_mutex_lock(&mu);
    if (now && !enabled_locked(now)) { close_locked(); pthread_mutex_unlock(&mu); return; }
    if (work_seq != seq) {
        // A span whose present never ran (skipped/lost frame) is stale: it must
        // not be charged to a later frame. Discard it; the next matching pair
        // records a fresh span.
        clear_work_locked();
        pthread_mutex_unlock(&mu); return;
    }
    const uint64_t began = work_begin; const uint64_t cpu_began = work_cpu_begin; const int32_t tid = work_tid;
    const uint64_t cpu_now = (cpu_began && current_tid() == tid) ? self_thread_cpu_ns() : 0;
    const uint64_t cpu_delta = (cpu_now > cpu_began) ? (cpu_now - cpu_began) : 0;
    clear_work_locked();
    if (stopping || !foreground || !surface || !began || now <= began || target_ns <= 0 || now < retry_at) {
        pthread_mutex_unlock(&mu); return;
    }
    const uint64_t elapsed = now - began;
    if (elapsed > (uint64_t)INT64_MAX || !backend_init()) { pthread_mutex_unlock(&mu); return; }
    s2a_capacity_note_present(now);   // capacity_affinity.cpp 与本文件同进 core-link；宿主单测由替身给
    int cap = backend_caps();
#ifndef S2A_ADPF_TEST
    if (cap & CAP_PIPELINE) {
        static int force_pipeline = -1;
        if (force_pipeline < 0) {
            char v[PROP_VALUE_MAX] = {0};
            force_pipeline = (__system_property_get("debug.s2a.adpf_pipeline", v) > 0 && v[0] == '1') ? 1 : 0;
            if (!force_pipeline) {
                ADPF_LOG("[s2a-adpf] using plain CPU-only ADPF (avoids GPU-clock false CPU boost; set debug.s2a.adpf_pipeline=1 to force)");
            }
        }
        if (!force_pipeline) cap &= ~CAP_PIPELINE;
    }
#endif
    const int64_t tight_target = s2a_adpf_target_ns(target_ns);
    int64_t adpf_target = tight_target;
    // Adaptive headroom for 60 FPS (<=20ms period): ignore harmless 1-2ms Choreographer vsync jitter
    // (require >period+4ms genuinely late interval or 2 consecutive heavy frames >9/10 period) so
    // Snapdragon 8 Gen 3 PowerHAL stays at calm energy-optimal OPP instead of false-bursting to 2.5 GHz.
    if (target_ns > 0 && target_ns <= 20000000LL) {
        const uint64_t frame_wall_ns = adpf_prev_end_ns && now > adpf_prev_end_ns ? (now - adpf_prev_end_ns) : 0;
        adpf_prev_end_ns = now;
        const uint64_t late_wall = (uint64_t)target_ns + 4000000ULL;
        const uint64_t heavy_work = (uint64_t)(target_ns * 9 / 10);
        // v4.0: Do NOT ignore >200ms loading freezes or render-thread switches (Character Select A -> Act 1)!
        const int is_stall = (frame_wall_ns > 40000000ULL) || (session && session_tid != tid);
        const int is_late = (frame_wall_ns > late_wall);
        // Measure REAL active CPU work (not wall-clock elapsed which includes 5.5ms VSync sleep!)
        const uint64_t work_probe = cpu_delta > 0 ? cpu_delta : elapsed;
        if (work_probe > heavy_work) adpf_heavy_streak++;
        else adpf_heavy_streak = 0;
        if (is_stall || is_late || adpf_heavy_streak >= 2) {
            adpf_calm_streak = 0;
            if (is_stall) adpf_burst_left = 45;
            else if (adpf_burst_left < ADPF_BURST_HOLD) adpf_burst_left = ADPF_BURST_HOLD;
        } else if (adpf_burst_left > 0) {
            adpf_burst_left--;
        } else if (adpf_calm_streak < ADPF_CALM_WARMUP) {
            adpf_calm_streak++;
        }
        if (adpf_burst_left == 0 && adpf_calm_streak >= ADPF_CALM_WARMUP) {
            adpf_target = target_ns / 32 * 31 + target_ns % 32 * 31 / 32;
        }
    } else {
        adpf_prev_end_ns = now;
        adpf_calm_streak = 0;
        adpf_burst_left = 0;
        adpf_heavy_streak = 0;
    }
    if (session && session_tid != tid) {
        adpf_calm_streak = 0;
        adpf_burst_left = 45;
        adpf_target = tight_target;
        close_locked();
    }
    if (session && threads_dirty && !(cap & CAP_THREADS)) close_locked();   // API 33 没有 setThreads：换成员只能重建
    if (!session) {
        if (create_failures >= MAX_CREATE_FAILURES) { pthread_mutex_unlock(&mu); return; }
        int32_t list[ADPF_MAX_THREADS];
        int max_cap = cap & CAP_PIPELINE ? backend_pipeline_limit() : 0;
        const int requested = build_members_locked(tid, list, max_cap);
        int n = requested;
        int create_rc = 0;
        session = backend_create(cap, max_cap, list, &n, adpf_target, &create_rc);
#ifndef S2A_ADPF_TEST
        if (!session && max_cap > 0 && create_rc == EBUSY) {
            // OEM Android 16 PowerHAL (e.g. SM8650 Legion Y700) refuses graphics_pipeline sessions with EBUSY.
            // Fall back to a plain ADPF session so real-CPU calm headroom (16.15ms target) still saves CPU power.
            n = requested;
            session = backend_create_plain(list, (size_t)n, adpf_target);
            if (session) {
                max_cap = 0;
                create_rc = 0;
                ADPF_LOG("[s2a-adpf] graphics pipeline EBUSY; fell back to plain ADPF session threads=%d target_ns=%lld",
                         n, (long long)adpf_target);
            }
        }
#endif
        if (!session) {
            const uint64_t failed_at = monotonic_ns();
            const uint64_t since = failed_at > now ? failed_at : now;
            const int busy = max_cap > 0 && create_rc == EBUSY;
            const uint64_t delay = busy ? 1000000000ULL : 1000000000ULL << create_failures;
            create_failures++;
            pipeline_ebusy_streak = busy ? pipeline_ebusy_streak + 1 : 0;
            close_locked();
            if (pipeline_ebusy_streak >= 3) {
                retry_at = UINT64_MAX;
                ADPF_LOG("[s2a-adpf] graphics pipeline EBUSY circuit-breaker latched after %d refusals; skipping retries",
                         pipeline_ebusy_streak);
            } else {
                retry_at = since > UINT64_MAX - delay ? UINT64_MAX : since + delay;
            }
            pthread_mutex_unlock(&mu);
            return;
        }
        pipeline_ebusy_streak = 0;
        create_failures = 0;
        session_tid = tid; session_target = adpf_target; session_max_cap = max_cap;
        session_thread_limit = n < requested ? n : max_cap;
        memcpy(members, list, sizeof list[0] * (size_t)n); nmembers = n;
        session_gen++; members_gen++; threads_dirty = 0; scan_frames = ADPF_SCAN_FRAMES - 1;
        memset(&stats, 0, sizeof stats);
        ADPF_LOG("[s2a-adpf] session tid=%d threads=%d api=%d pipeline=%d target_ns=%lld max_cap=%d actual_threads=%d",
                 tid, n, api_level(cap), max_cap > 0, (long long)adpf_target, max_cap, n);
        if (max_cap > 0) {
            atomic_store_explicit(&gpu_session, session_gen, memory_order_release);
            atomic_store_explicit(&session_active, 1, memory_order_relaxed);
        }
    }
    if (session_max_cap && report_graphics_frames_locked()) {
        fail_locked(now); pthread_mutex_unlock(&mu); return;
    }
    if (threads_dirty) {
        apply_members_locked();
        if (!session) { pthread_mutex_unlock(&mu); return; }
    }
    if (session_target != adpf_target) {
        if (backend_update(session, adpf_target)) { fail_locked(now); pthread_mutex_unlock(&mu); return; }
        session_target = adpf_target;
        ADPF_LOG("[s2a-adpf] target_ns=%lld", (long long)adpf_target);
    }
    if (session_max_cap) {
        pthread_mutex_lock(&gpu_mu);
        struct adpf_frame *f = gpu_frame(seq);
        if (f->seq == seq) f->target = adpf_target;
        pthread_mutex_unlock(&gpu_mu);
    } else {
        const uint64_t report_work = (adpf_burst_left == 0 && adpf_calm_streak >= ADPF_CALM_WARMUP && cpu_delta > 0 && cpu_delta < elapsed)
                                   ? cpu_delta : elapsed;
        if (report_plain_frame_locked(cap, began, report_work)) { fail_locked(now); pthread_mutex_unlock(&mu); return; }
        atomic_store_explicit(&session_active, 1, memory_order_relaxed);
    }
    // 过预算的稳态只走真实时长上报。这里没有可提前预告的负载变化。
    int scan = 0, nmust = 0; int32_t must[ADPF_MAX_THREADS]; const uint64_t gen = session_gen;
    if ((cap & CAP_THREADS) && ++scan_frames >= ADPF_SCAN_FRAMES) {
        scan_frames = 0;
        if (session_max_cap) {
            if (stats.report2 || stats.report2_fail) log_stats_locked();
        } else {
            scan = 1;
            must[nmust++] = session_tid;
            for (int i = 0; i < npinned && nmust < ADPF_MAX_THREADS; i++) if (!tid_in(must, nmust, pinned[i])) must[nmust++] = pinned[i];
        }
    }
    pthread_mutex_unlock(&mu);
    if (scan) threads_scan(now, gen, must, nmust);
}
void s2a_adpf_discard(void) {
    pthread_mutex_lock(&mu);
    if (s2a_adpf_gpu_session()) {
        pthread_mutex_lock(&gpu_mu);
        const uint64_t seq = atomic_exchange_explicit(&gpu_seq, 0, memory_order_acq_rel);
        if (seq && gpu_frame(seq)->seq == seq) *gpu_frame(seq) = (struct adpf_frame){0};
        pthread_mutex_unlock(&gpu_mu);
    }
    clear_work_locked();
    pthread_mutex_unlock(&mu);
}
void s2a_adpf_invisible(void) { pthread_mutex_lock(&mu); close_locked(); pthread_mutex_unlock(&mu); }
void s2a_adpf_stop(void) { pthread_mutex_lock(&mu); stopping = 1; foreground = surface = 0; create_failures = 0; pipeline_ebusy_streak = 0; close_locked(); backend_release(); pthread_mutex_unlock(&mu); }
#ifdef S2A_ADPF_TEST
void s2a_adpf_test_reset(void) {
    pthread_mutex_lock(&mu); close_locked(); foreground = surface = stopping = 0; retry_at = property_checked = 0; create_failures = 0; enabled = 1;
    npinned = threads_dirty = scan_frames = thread_logs = logged_legacy_report2 = pipeline_ebusy_streak = 0;
    atomic_store(&legacy_gpu_acc, 0);
    atomic_store(&legacy_gpu_last, 0);
    atomic_store(&legacy_gpu_seen, 0);
    pthread_mutex_unlock(&mu);
    pthread_mutex_lock(&scan_mu); scan_nprev = 0; scan_prev_ns = 0; pthread_mutex_unlock(&scan_mu);
}
#endif
