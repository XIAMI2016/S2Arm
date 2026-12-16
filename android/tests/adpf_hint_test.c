// Host contract: only Android's ADPF API, thread identity, and monotonic clock are faked.
// 生产的 system_tuning.c（本局最短周期）原样链入；/proc/self/task 读数、可选 API 能力位、日志由下面的替身给。
#include "adpf_hint.h"
#include "system_tuning.h"
#include "capacity_affinity.h"
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>
static int failed;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); failed++; } } while (0)
static int64_t clock_ns;
static int32_t thread_id;
static uint64_t presenter_cpu_ns, recorder_cpu_ns;
static int capacity_notes;
void s2a_capacity_note_present(uint64_t now_ns) { (void)now_ns; capacity_notes++; }   // 容量调度替身：只数报了几次
uint64_t s2a_adpf_test_cpu_now(int32_t tid) {
    return tid == 42 ? presenter_cpu_ns : tid == 77 ? recorder_cpu_ns : 0;
}
static int creates, reports, closes, updates, fail_report, fail_create, fail_update;
static int active_during_report;
static uint64_t gpu_session_during_report;
static int enabled = 1;
static int device_api = 36;
int s2a_adpf_test_device_api(void) { return device_api; }
int s2a_adpf_test_enabled(void) { return enabled; }
static int32_t created_tid;
static int64_t created_target, actual, updated_target;
uint64_t s2a_adpf_test_now(void) { return (uint64_t)clock_ns; }
int32_t s2a_adpf_test_tid(void) { return thread_id; }
static int caps;                                   // 位：1 setThreads、2 report2、4 notifyWorkloadIncrease、8 图形管线会话
int s2a_adpf_test_caps(void) { return caps; }
static int pipeline_limit = 8;
int s2a_adpf_test_pipeline_limit(void) { return pipeline_limit; }
static int32_t created_tids[8]; static size_t created_n; static int created_pipeline;
static int plain_creates, pipeline_creates, pipeline_result, pipeline_handle_on_error;
static size_t pipeline_accept_limit;
static int64_t pipeline_create_delay_ns;
static void *last_closed;
static int refused_handle_slots[8];
static struct {
    size_t n;
    int32_t tids[8];
    void *handle, *closed_before;
} pipeline_attempts[8];
static size_t pipeline_attempt_count;
static void record_create(const int32_t *tids, size_t n, int64_t target, int pipeline) {
    creates++; created_tid=n ? tids[0] : 0; created_target=target;
    created_n = n; memcpy(created_tids, tids, sizeof tids[0] * (n < 8 ? n : 8));
    created_pipeline = pipeline;
}
void *s2a_adpf_test_create(const int32_t *tids, size_t n, int64_t target) {
    plain_creates++;
    record_create(tids, n, target, 0);
    return fail_create ? NULL : (void *)(uintptr_t)1;
}
int s2a_adpf_test_create_pipeline(const int32_t *tids, size_t n, int64_t target, void **out) {
    pipeline_creates++;
    clock_ns += pipeline_create_delay_ns;
    record_create(tids, n, target, 1);
    const int result = pipeline_accept_limit && n > pipeline_accept_limit ? EBUSY : pipeline_result;
    *out = !result ? (void *)(uintptr_t)2 : NULL;
    if (result && pipeline_handle_on_error && n < 8) *out = &refused_handle_slots[n];
    if (pipeline_attempt_count < 8 && n <= 8) {
        const size_t i = pipeline_attempt_count++;
        pipeline_attempts[i].n = n;
        memcpy(pipeline_attempts[i].tids, tids, sizeof tids[0] * n);
        pipeline_attempts[i].handle = *out;
        pipeline_attempts[i].closed_before = last_closed;
    }
    return result;
}
static int set_threads_n, set_threads_fail; static int32_t set_tids[8]; static size_t set_n;
int s2a_adpf_test_set_threads(void *s, const int32_t *tids, size_t n) {
    (void)s; set_threads_n++;
    if (set_threads_fail) return set_threads_fail;
    set_n = n; memcpy(set_tids, tids, sizeof tids[0] * (n < 8 ? n : 8)); return 0;
}
static int report2_n, fail_report2; static int64_t r2_start, r2_total, r2_cpu, r2_gpu;
int s2a_adpf_test_report2(void *s, int64_t start, int64_t total, int64_t cpu, int64_t gpu) {
    (void)s; report2_n++; r2_start=start; r2_total=total; r2_cpu=cpu; r2_gpu=gpu; return fail_report || fail_report2;
}
static int increase_n, inc_cpu, inc_gpu;
int s2a_adpf_test_increase(void *s, int cpu, int gpu) { (void)s; increase_n++; inc_cpu=cpu; inc_gpu=gpu; return 0; }
static struct s2a_adpf_task tasks[16]; static int ntasks, task_reads;
int s2a_adpf_test_read_tasks(struct s2a_adpf_task *out, int max) {
    task_reads++; int n = ntasks < max ? ntasks : max; memcpy(out, tasks, sizeof tasks[0] * (size_t)n); return n;
}
static char logbuf[8192];
void s2a_adpf_test_log(const char *fmt, ...) {
    size_t o = strlen(logbuf); if (o + 2 >= sizeof logbuf) return;
    va_list ap; va_start(ap, fmt); vsnprintf(logbuf + o, sizeof logbuf - o - 1, fmt, ap); va_end(ap);
    strcat(logbuf, "\n");
}
static int log_count(const char *needle) { int n = 0; for (const char *p = logbuf; (p = strstr(p, needle)); p++) n++; return n; }
int s2a_adpf_test_update(void *s, int64_t target) { (void)s; updates++; updated_target=target; return fail_update; }
int s2a_adpf_test_report(void *s, int64_t ns) {
    (void)s;
    active_during_report = s2a_adpf_session_active();
    gpu_session_during_report = s2a_adpf_gpu_session();
    reports++; actual=ns; return fail_report;
}
void s2a_adpf_test_close(void *s) { last_closed = s; closes++; }
static void test_lifecycle(void) {
    s2a_adpf_test_reset(); s2a_android_session_period_reset(); caps = 0;
    CHECK(!s2a_adpf_session_active());
    s2a_adpf_set_foreground(1); s2a_adpf_set_surface(1);
    // First frame: session is created for the worker tid at 3/4 of the present period (本局还没登记周期：用本帧的，16,666,667 × 3/4 = 12,500,000);
    // the reported span is measured begin->end, never the interval itself.
    thread_id=42; clock_ns=1000000000; s2a_adpf_work_begin(1);
    clock_ns=1005000000; s2a_adpf_work_begin(1);           // same frame: first begin wins
    clock_ns=1012000000; s2a_adpf_frame_end(16666667, 1);
    CHECK(creates==1 && created_tid==42 && created_n==1 && created_target==12500000);
    CHECK(reports==1 && actual==12000000);
    CHECK(!active_during_report && s2a_adpf_session_active());
    // Same target is not re-updated; a real target change is.
    clock_ns=2000000000; s2a_adpf_work_begin(2); clock_ns=2020000000; s2a_adpf_frame_end(16666667, 2);
    CHECK(updates==0 && reports==2 && actual==20000000);
    clock_ns=2030000000; s2a_adpf_work_begin(3); clock_ns=2040000000; s2a_adpf_frame_end(33333334, 3);
    CHECK(updates==1 && updated_target==25000000 && reports==3 && actual==10000000);   // 33,333,334 × 3/4 = 25,000,000
    // A failed report closes the session and rate-limits a retry for a second.
    fail_report=1; clock_ns=2050000000; s2a_adpf_work_begin(4); clock_ns=2060000000; s2a_adpf_frame_end(33333334, 4);
    CHECK(reports==4 && closes==1);
    CHECK(!s2a_adpf_session_active());
    fail_report=0; clock_ns=2500000000; s2a_adpf_work_begin(5); clock_ns=2510000000; s2a_adpf_frame_end(33333334, 5);
    CHECK(creates==1 && reports==4);
    clock_ns=3061000000; s2a_adpf_work_begin(6); clock_ns=3071000000; s2a_adpf_frame_end(33333334, 6);
    CHECK(creates==2 && reports==5);
    CHECK(s2a_adpf_session_active());
    // Backgrounding closes the session; work while backgrounded is not recorded.
    s2a_adpf_set_foreground(0); CHECK(closes==2);
    CHECK(!s2a_adpf_session_active());
    clock_ns=3200000000; s2a_adpf_work_begin(7); clock_ns=3210000000; s2a_adpf_frame_end(33333334, 7);
    CHECK(creates==2 && reports==5);
    s2a_adpf_set_foreground(1);
    clock_ns=3300000000; s2a_adpf_work_begin(8); clock_ns=3310000000; s2a_adpf_frame_end(33333334, 8);
    CHECK(creates==3 && reports==6);
    // A span whose present never ran (seq mismatch) is dropped, not charged on.
    clock_ns=3400000000; s2a_adpf_work_begin(9);
    clock_ns=3450000000; s2a_adpf_frame_end(33333334, 10);   // present skipped frame 9
    CHECK(reports==6);
    // ...and a later frame's first job replaces the stale record.
    clock_ns=3500000000; s2a_adpf_work_begin(11);
    clock_ns=3510000000; s2a_adpf_frame_end(33333334, 11);
    CHECK(reports==7 && actual==10000000);
    // A stale pending record from before the mismatch is likewise discarded.
    clock_ns=3600000000; s2a_adpf_work_begin(12);          // frame 12 work begins
    clock_ns=3610000000; s2a_adpf_work_begin(13);          // rollover: 12 never presented
    clock_ns=3620000000; s2a_adpf_frame_end(33333334, 13); // reports 13's span, not 12's
    CHECK(reports==8 && actual==10000000);
    // invisible() closes without touching host lifecycle; next visible frame recreates.
    s2a_adpf_invisible(); CHECK(closes==3);
    clock_ns=3700000000; s2a_adpf_work_begin(14); clock_ns=3710000000; s2a_adpf_frame_end(33333334, 14);
    CHECK(creates==4 && reports==9);
    // Surface loss closes and gates recording; restore resumes.
    s2a_adpf_set_surface(0); CHECK(closes==4);
    CHECK(!s2a_adpf_session_active());
    clock_ns=3800000000; s2a_adpf_work_begin(15); clock_ns=3810000000; s2a_adpf_frame_end(33333334, 15);
    CHECK(creates==4 && reports==9);
    s2a_adpf_set_surface(1);
    clock_ns=3900000000; s2a_adpf_work_begin(16); clock_ns=3910000000; s2a_adpf_frame_end(33333334, 16);
    CHECK(creates==5 && reports==10);
    // debug.s2a.adpf=0 (faked): nothing is recorded or reported while off, and
    // the open session is closed. The property is re-polled only ~1/s, so the
    // re-enable frame must sit more than a second later.
    enabled=0; clock_ns=4100000000; s2a_adpf_work_begin(17); clock_ns=4110000000; s2a_adpf_frame_end(33333334, 17);
    CHECK(creates==5 && reports==10 && closes==5);
    CHECK(!s2a_adpf_session_active());
    enabled=1; clock_ns=5200000000; s2a_adpf_work_begin(18); clock_ns=5210000000; s2a_adpf_frame_end(33333334, 18);
    CHECK(creates==6 && reports==11);
    // A changed owner replaces the session; no work from different threads is mixed.
    thread_id=43; clock_ns=5300000000; s2a_adpf_work_begin(19); clock_ns=5310000000; s2a_adpf_frame_end(33333334, 19);
    CHECK(creates==7 && created_tid==43 && closes==6 && reports==12);
    // update failure also closes + retries after a second.
    fail_update=1; clock_ns=5400000000; s2a_adpf_work_begin(20); clock_ns=5410000000; s2a_adpf_frame_end(16666667, 20);
    CHECK(updates==2 && closes==7 && reports==12);
    fail_update=0; clock_ns=5500000000; s2a_adpf_work_begin(21); clock_ns=5510000000; s2a_adpf_frame_end(16666667, 21);
    CHECK(creates==7 && reports==12);
    clock_ns=6420000000; s2a_adpf_work_begin(22); clock_ns=6430000000; s2a_adpf_frame_end(16666667, 22);
    CHECK(creates==8 && reports==13);
    // create failure retries after a second too (close first: a live session
    // would just report instead of creating).
    s2a_adpf_invisible(); CHECK(closes==8);
    fail_create=1; clock_ns=6500000000; s2a_adpf_work_begin(23); clock_ns=6510000000; s2a_adpf_frame_end(16666667, 23);
    CHECK(creates==9 && reports==13);
    CHECK(!s2a_adpf_session_active());
    fail_create=0; clock_ns=6600000000; s2a_adpf_work_begin(24); clock_ns=6610000000; s2a_adpf_frame_end(16666667, 24);
    CHECK(creates==9 && reports==13);
    clock_ns=7520000000; s2a_adpf_work_begin(25); clock_ns=7530000000; s2a_adpf_frame_end(16666667, 25);
    CHECK(creates==10 && reports==14);
    // A present without work reports nothing; a zero/negative target reports nothing.
    clock_ns=7600000000; s2a_adpf_frame_end(16666667, 26);
    CHECK(reports==14);
    clock_ns=7610000000; s2a_adpf_work_begin(27); clock_ns=7620000000; s2a_adpf_frame_end(0, 27);
    CHECK(reports==14);
    // Stop latches: closes the session and blocks further work.
    s2a_adpf_stop(); CHECK(closes==9);
    CHECK(!s2a_adpf_session_active());
    clock_ns=7700000000; s2a_adpf_work_begin(28); clock_ns=7710000000; s2a_adpf_frame_end(16666667, 28);
    CHECK(creates==10 && reports==14);
    CHECK(report2_n==0 && increase_n==0 && set_threads_n==0 && task_reads==0);   // API 33 能力：新路径一次都不走
}

// 一帧：t 毫秒开工、做 work 毫秒后到出图点
static uint64_t seqn = 1000;
static void frame(int64_t t_ms, int64_t work_ms, int64_t period) {
    seqn++; clock_ns = t_ms * 1000000; s2a_adpf_work_begin(seqn);
    clock_ns = (t_ms + work_ms) * 1000000; s2a_adpf_frame_end(period, seqn);
}
static void frame_us(int64_t t_us, int64_t work_us, int64_t period) {
    seqn++; clock_ns = t_us * 1000; s2a_adpf_work_begin(seqn);
    clock_ns = (t_us + work_us) * 1000; s2a_adpf_frame_end(period, seqn);
}

static void test_pipeline_refused(void) {
    s2a_adpf_test_reset();
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    thread_id = 42;
    caps = 15;
    pipeline_result = EBUSY;
    const int plain0 = plain_creates, pipe0 = pipeline_creates;
    const int report0 = reports, close0 = closes;
    frame(8000, 12, 16666667);
    CHECK(pipeline_creates == pipe0 + 1 && plain_creates == plain0);
    CHECK(!s2a_adpf_session_active() && reports == report0 && closes == close0);

    frame(8500, 12, 16666667);
    CHECK(pipeline_creates == pipe0 + 1 && plain_creates == plain0);

    // 下一次仍被拒，若平台写回了句柄，只关闭该句柄。
    pipeline_handle_on_error = 1;
    frame(9015, 12, 16666667);
    CHECK(pipeline_creates == pipe0 + 2 && plain_creates == plain0);
    CHECK(!s2a_adpf_session_active() && reports == report0 && closes == close0 + 1);

    pipeline_result = pipeline_handle_on_error = 0;
    // Graphics EBUSY retries one second after completion (9027 ms).
    frame(10026, 12, 16666667);
    CHECK(pipeline_creates == pipe0 + 2 && !s2a_adpf_session_active());
    frame(10030, 12, 16666667);
    CHECK(pipeline_creates == pipe0 + 3 && plain_creates == plain0);
    CHECK(s2a_adpf_session_active() && reports == report0 && created_pipeline);
    s2a_adpf_stop();
}

static void test_pipeline_step_down(void) {
    s2a_adpf_test_reset();
    caps = 15;
    pipeline_limit = 5;
    pipeline_accept_limit = 2;
    pipeline_handle_on_error = 1;
    pipeline_attempt_count = 0;
    logbuf[0] = 0;
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    thread_id = 77;
    s2a_adpf_pin_self();
    thread_id = 78;
    s2a_adpf_pin_self();
    thread_id = 42;

    const int plain0 = plain_creates, close0 = closes, set0 = set_threads_n;
    frame(10500, 12, 16666667);
    const int32_t prefix[] = {42, 77, 78};
    CHECK(pipeline_attempt_count == 2);
    CHECK(pipeline_attempts[0].n == 3 && !memcmp(pipeline_attempts[0].tids, prefix, sizeof prefix));
    CHECK(pipeline_attempts[1].n == 2 && !memcmp(pipeline_attempts[1].tids, prefix, 2 * sizeof prefix[0]));
    CHECK(closes == close0 + 1 && pipeline_attempts[0].handle &&
          pipeline_attempts[1].closed_before == pipeline_attempts[0].handle);
    CHECK(s2a_adpf_gpu_session() && s2a_adpf_session_active() && plain_creates == plain0);
    CHECK(log_count("max_cap=5 actual_threads=2") == 1);

    thread_id = 79;
    s2a_adpf_pin_self();
    thread_id = 42;
    frame(10520, 12, 16666667);
    CHECK(set_threads_n == set0 && pipeline_attempt_count == 2 && s2a_adpf_session_active());
    s2a_adpf_set_surface(0);
    CHECK(closes == close0 + 2 && last_closed == pipeline_attempts[1].handle);

    // The next session probes afresh after the old one has been closed.
    pipeline_accept_limit = pipeline_handle_on_error = 0;
    s2a_adpf_set_surface(1);
    frame(10540, 12, 16666667);
    CHECK(pipeline_attempt_count == 3 && pipeline_attempts[2].n == 4);
    CHECK(s2a_adpf_session_active());
    s2a_adpf_stop();
    pipeline_limit = 8;
}

static void test_pipeline_all_refused(void) {
    s2a_adpf_test_reset();
    caps = 15;
    pipeline_limit = 5;
    pipeline_result = EBUSY;
    pipeline_handle_on_error = 1;
    pipeline_create_delay_ns = 200000000;
    pipeline_attempt_count = 0;
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    thread_id = 77;
    s2a_adpf_pin_self();
    thread_id = 78;
    s2a_adpf_pin_self();
    thread_id = 42;

    const int plain0 = plain_creates, reports0 = reports, report2_0 = report2_n, close0 = closes;
    frame(10700, 12, 16666667);   // Last refusal at 11312 ms.
    CHECK(pipeline_attempt_count == 3 && pipeline_attempts[0].n == 3 &&
          pipeline_attempts[1].n == 2 && pipeline_attempts[2].n == 1);
    CHECK(closes == close0 + 3 && pipeline_attempts[0].handle && pipeline_attempts[1].handle &&
          pipeline_attempts[2].handle && pipeline_attempts[1].closed_before == pipeline_attempts[0].handle &&
          pipeline_attempts[2].closed_before == pipeline_attempts[1].handle &&
          last_closed == pipeline_attempts[2].handle);
    CHECK(!s2a_adpf_session_active() && !s2a_adpf_gpu_session() &&
          plain_creates == plain0 && reports == reports0 && report2_n == report2_0);

    pipeline_result = pipeline_handle_on_error = 0;
    pipeline_create_delay_ns = 0;
    frame(11900, 12, 16666667);   // More than a second after the first attempt, less after the last.
    CHECK(pipeline_attempt_count == 3 && !s2a_adpf_session_active());
    frame(12313, 12, 16666667);
    CHECK(pipeline_attempt_count == 4 && pipeline_attempts[3].n == 3 && s2a_adpf_gpu_session());
    s2a_adpf_stop();
    pipeline_limit = 8;
}

static void test_pipeline_limit(void) {
    s2a_adpf_test_reset();
    caps = 15;
    pipeline_limit = 1;
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    thread_id = 42;
    s2a_adpf_pin_self();
    thread_id = 77;
    s2a_adpf_pin_self();
    thread_id = 42;
    const int pipe0 = pipeline_creates, plain0 = plain_creates;
    frame(11000, 12, 16666667);
    CHECK(pipeline_creates == pipe0 + 1 && created_n == 1 && created_tids[0] == 42);
    s2a_adpf_stop();

    s2a_adpf_test_reset();
    pipeline_limit = 0;
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    frame(12000, 12, 16666667);
    CHECK(pipeline_creates == pipe0 + 1 && plain_creates == plain0);
    CHECK(!s2a_adpf_session_active() && !s2a_adpf_gpu_session());
    s2a_adpf_stop();

    s2a_adpf_test_reset();
    pipeline_limit = 2;
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    s2a_adpf_pin_self();  // 已登记的呈现线程只能占一个名额
    const int set0 = set_threads_n;
    frame(13000, 12, 16666667);
    CHECK(created_n == 1 && created_tids[0] == 42);
    thread_id = 77;
    s2a_adpf_pin_self();
    thread_id = 78;
    s2a_adpf_pin_self();
    thread_id = 42;
    frame(13020, 12, 16666667);
    CHECK(set_threads_n == set0 + 1 && set_n == 2 && set_tids[0] == 42 && set_tids[1] == 77);
    s2a_adpf_stop();
    pipeline_limit = 8;
}

static void set_tasks(const struct s2a_adpf_task *t, int n) { memcpy(tasks, t, sizeof t[0] * (size_t)n); ntasks = n; }

// 本局最短周期与 ADPF 目标（手算）：16,666,667 × 3/4 = 12,500,000；33,333,334 × 3/4 = 25,000,000；8,333,333 封到 16,666,667
static void test_target(void) {
    CHECK(s2a_adpf_target_ns(33333334) == 25000000);
    CHECK(s2a_adpf_target_ns(16666667) == 12500000);
    CHECK(s2a_adpf_target_ns(0) == 0);
    s2a_android_session_period_reset();
    CHECK(s2a_android_session_period_ns() == 0);
    s2a_android_present_note(16666667); s2a_android_present_note(33333334);
    CHECK(s2a_android_session_period_ns() == 16666667 && s2a_android_present_ns() == 33333334);
    s2a_android_present_note(0);                                   // 0 = 无上限路径：没有判据（同原先），但最短值留着
    CHECK(s2a_android_session_period_ns() == 0);
    s2a_android_present_note(33333334);
    CHECK(s2a_android_session_period_ns() == 16666667);
    s2a_android_session_period_reset();
    s2a_android_present_note(8333333); s2a_android_present_note(33333334);   // 120 帧周期：封到 60 帧
    CHECK(s2a_android_session_period_ns() == 16666667);
    s2a_android_set_battery_limit(1);                              // 省电档：按 30 帧判
    CHECK(s2a_android_session_period_ns() == 33333334);
    s2a_android_set_battery_limit(0);
    // 接线：本局最短 16.7 ms（菜单跑过 60 帧）、当前周期 33.3 ms → 会话目标跟当前周期 = 25,000,000，不是 12,500,000
    s2a_adpf_test_reset(); caps = 0;
    s2a_adpf_set_foreground(1); s2a_adpf_set_surface(1); thread_id = 42;
    s2a_android_session_period_reset(); s2a_android_present_note(16666667); s2a_android_present_note(33333334);
    const int c0 = creates;
    frame(10000, 20, 33333334);
    CHECK(creates == c0 + 1 && created_target == 25000000);
    frame(10100, 20, 16666667);                                    // 回到 60 帧档：目标跟着收紧到 12,500,000
    CHECK(updated_target == 12500000);
    s2a_android_session_period_reset();
}

// 忙线程挑选（hz 100、1 秒窗口 → 门槛 15 滴答）
static void test_pick(void) {
    const struct s2a_adpf_task prev[] = {{10,100},{11,100},{20,100},{21,100},{22,100},{23,100},{24,100}};
    const struct s2a_adpf_task cur[] = {{10,150},{11,103},{20,180},{21,114},{22,140},{23,115},{24,160},{30,900}};
    int32_t out[8]; const int32_t must1[] = {10}, must2[] = {10, 11};
    // 6 条线程（不计 11、30）：呈现 10 必入；20(80) 24(60) 22(40) 23(15，正好门槛) 入；21(14) 不够；30 上次不在、不算
    int n = s2a_adpf_pick_threads(cur, 8, prev, 7, 1000000000ull, 100, must1, 1, out, 5);
    CHECK(n == 5 && out[0] == 10 && out[1] == 20 && out[2] == 24 && out[3] == 22 && out[4] == 23);
    // 录制线程 11 只用了 3 滴答也必入；合计 5 条，最闲的 23 被挤掉
    n = s2a_adpf_pick_threads(cur, 8, prev, 7, 1000000000ull, 100, must2, 2, out, 5);
    CHECK(n == 5 && out[0] == 10 && out[1] == 11 && out[2] == 20 && out[3] == 24 && out[4] == 22);
    // 2 秒窗口 → 门槛 30 滴答：只剩 20 24 22
    n = s2a_adpf_pick_threads(cur, 8, prev, 7, 2000000000ull, 100, must1, 1, out, 5);
    CHECK(n == 4 && out[0] == 10 && out[1] == 20 && out[2] == 24 && out[3] == 22);
}

// 同帧 upcall 与跨帧异步 GPU 完成各走真实入口。CPU/GPU 有重叠，不能相加当端到端。
static void test_full(void) {
    s2a_adpf_test_reset();
    caps = 15;
    logbuf[0] = 0;
    set_threads_n = report2_n = increase_n = task_reads = 0;
    thread_id = 77;
    s2a_adpf_pin_self();
    thread_id = 42;
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    presenter_cpu_ns = recorder_cpu_ns = 1000000;
    const int plain0 = reports;
    frame(20000, 12, 16666667);
    const uint64_t epoch = s2a_adpf_gpu_session();
    CHECK(epoch && created_n == 2 && created_tids[0] == 42 && created_tids[1] == 77);
    CHECK(reports == plain0 && report2_n == 0 && task_reads == 0);

    frame(20020, 12, 16666667);
    const uint64_t a = s2a_adpf_gpu_seq();
    presenter_cpu_ns += 6000000;
    recorder_cpu_ns += 4000000;
    s2a_adpf_present_result(a, 1);
    s2a_adpf_gpu_segment(epoch, a, 5000000, 1);
    frame(20040, 12, 16666667);  // CPU 已进下一帧，前一帧还没有真实完成
    const uint64_t b = s2a_adpf_gpu_seq();
    CHECK(b == a + 1 && report2_n == 0);
    s2a_adpf_gpu_segment(epoch, b, 2000000, 1);
    s2a_adpf_gpu_segment(epoch, a, 3000000, 1);
    s2a_adpf_gpu_frame_end(epoch, a, 20041000000ULL);
    presenter_cpu_ns += 4000000;
    recorder_cpu_ns += 1000000;
    s2a_adpf_present_result(b, 1);
    frame(20060, 12, 16666667);
    CHECK(report2_n == 1 && r2_start == 20020000000LL && r2_total == 21000000);
    CHECK(r2_cpu == 10000000 && r2_gpu == 8000000 && reports == plain0);
    CHECK(log_count("total_ns=21000000 cpu_ns=10000000 gpu_ns=8000000") == 1);

    s2a_adpf_gpu_segment(epoch, b, 0, 0);  // 一段未测，仍有真实的 CPU 与端到端时长
    s2a_adpf_gpu_frame_end(epoch, b, 20057000000ULL);
    frame(20080, 12, 16666667);
    CHECK(report2_n == 2 && r2_start == 20040000000LL && r2_total == 17000000);
    CHECK(r2_cpu == 5000000 && r2_gpu == 0 && reports == plain0);

    const uint64_t rejected = s2a_adpf_gpu_seq();
    s2a_adpf_gpu_segment(epoch, rejected, 3000000, 1);
    s2a_adpf_gpu_frame_end(epoch, rejected, 20095000000ULL);
    s2a_adpf_present_result(rejected, 0);
    frame(20100, 12, 16666667);
    CHECK(report2_n == 2 && reports == plain0);
    s2a_adpf_stop();
}

static void test_gpu_session_lifecycle(void) {
    s2a_adpf_test_reset();
    caps = 15;
    report2_n = 0;
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    thread_id = 42;
    frame(40000, 12, 16666667);
    const uint64_t old = s2a_adpf_gpu_session();
    CHECK(old);
    frame(40020, 12, 16666667);
    const uint64_t old_frame = s2a_adpf_gpu_seq();
    s2a_adpf_gpu_segment(old, old_frame, 6000000, 1);
    s2a_adpf_set_surface(0);
    CHECK(!s2a_adpf_gpu_session() && !s2a_adpf_gpu_seq());
    s2a_adpf_set_surface(1);
    frame(41120, 12, 16666667);
    const uint64_t epoch = s2a_adpf_gpu_session();
    CHECK(epoch && epoch != old);
    frame(41140, 12, 16666667);
    const uint64_t valid = s2a_adpf_gpu_seq();
    s2a_adpf_gpu_segment(old, valid, 7000000, 1);
    s2a_adpf_gpu_frame_end(old, old_frame, 41156000000ULL);
    s2a_adpf_gpu_segment(epoch, valid, 2000000, 1);
    s2a_adpf_gpu_frame_end(epoch, valid, 41157000000ULL); // GPU 可先于 present 返回
    s2a_adpf_present_result(valid, 1);
    frame(41160, 12, 16666667);
    CHECK(report2_n == 1 && r2_gpu == 2000000 && r2_total == 17000000);

    thread_id = 77;
    s2a_adpf_pin_self();
    thread_id = 42;
    frame(41180, 12, 16666667);
    const uint64_t prior_membership = s2a_adpf_gpu_seq();
    s2a_adpf_present_result(prior_membership, 1);
    s2a_adpf_gpu_segment(epoch, prior_membership, 2000000, 1);
    s2a_adpf_gpu_frame_end(epoch, prior_membership, 41195000000ULL);
    frame(41200, 12, 16666667);
    CHECK(report2_n == 1);   // 前一帧的成员已在下一次结帧时发生变化。

    thread_id = 78;
    s2a_adpf_pin_self();
    thread_id = 42;
    const int close0 = closes;
    set_threads_fail = EBUSY;
    frame(41220, 12, 16666667);
    CHECK(closes == close0 + 1 && !s2a_adpf_gpu_session());
    set_threads_fail = 0;
    s2a_adpf_stop();
}

// API 33（没有 setThreads）：常驻线程登记后只能重建会话带上它；不扫线程、不走 report2 / 负载信号
static void test_api33(void) {
    s2a_adpf_test_reset(); s2a_android_session_period_reset(); caps = 0; logbuf[0] = 0;
    set_threads_n = report2_n = increase_n = task_reads = 0;
    s2a_adpf_set_foreground(1); s2a_adpf_set_surface(1); thread_id = 42;
    const int c0 = creates;
    frame_us(30000000, 12000, 16666667);
    CHECK(creates == c0 + 1 && created_n == 1 && !created_pipeline);
    CHECK(log_count("api=33 pipeline=0") == 1);
    thread_id = 77; s2a_adpf_pin_self(); thread_id = 42;
    CHECK(!s2a_adpf_gpu_session());
    for (int i = 1; i <= 400; i++) frame_us(30000000 + 20000 * i, 18000, 16666667);
    CHECK(creates == c0 + 2 && created_n == 2 && created_tids[1] == 77);
    CHECK(set_threads_n == 0 && report2_n == 0 && increase_n == 0 && task_reads == 0);
    s2a_adpf_stop();
}

static void test_plain_thread_scan(void) {
    s2a_adpf_test_reset();
    caps = 1;
    task_reads = set_threads_n = 0;
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    thread_id = 42;
    const struct s2a_adpf_task before[] = {{42, 1000}, {77, 1000}};
    const struct s2a_adpf_task after[] = {{42, 1200}, {77, 1200}};
    set_tasks(before, 2);
    frame(45000, 12, 16666667);
    CHECK(task_reads == 1 && set_threads_n == 0);
    set_tasks(after, 2);
    for (int i = 1; i <= 300; i++) frame(45000 + 20 * i, 12, 16666667);
    CHECK(task_reads == 2 && set_threads_n == 1 && set_n == 2 && set_tids[1] == 77);
    s2a_adpf_stop();
}

static void test_graphics_wait_for_completion(void) {
    s2a_adpf_test_reset();
    caps = 15;
    reports = report2_n = increase_n = task_reads = 0;
    thread_id = 42;
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    for (int i = 0; i <= 300; i++) frame(50000 + 24 * i, 21, 16666667);
    CHECK(reports == 0 && report2_n == 0);  // 没有 GPU 完成证据，图形会话不得上报
    CHECK(increase_n == 0);                // 持续过预算不代表下一帧即将有负载变化
    CHECK(task_reads == 0);                // 图形会话不按全进程忙度选人
    s2a_adpf_stop();
}

static void test_platform_default(void) {
    for (device_api = 34; device_api <= 36; device_api++) {
        s2a_adpf_test_reset();
        caps = 11;   // 即使测试替身提供了全部符号，34/35 也走普通会话。
        enabled = -1;   // debug.s2a.adpf 未设置
        thread_id = 42;
        s2a_adpf_set_foreground(1);
        s2a_adpf_set_surface(1);
        const int plain0 = plain_creates, pipe0 = pipeline_creates, reports0 = reports;
        frame(60000, 12, 16666667);
        if (device_api < 36) {
            CHECK(plain_creates == plain0 + 1 && pipeline_creates == pipe0 && s2a_adpf_session_active());
            CHECK(reports == reports0 + 1 && !s2a_adpf_gpu_session());
        } else {
            CHECK(plain_creates == plain0 && pipeline_creates == pipe0 + 1 && s2a_adpf_session_active());
            CHECK(reports == reports0 && s2a_adpf_gpu_session());
        }
        enabled = 0;
        frame(61100, 12, 16666667);
        CHECK(!s2a_adpf_session_active());
        s2a_adpf_stop();
    }
    enabled = 1;
    device_api = 36;
}

static void test_api35_legacy_report2(void) {
    s2a_adpf_test_reset();
    device_api = 35;
    caps = 3;
    enabled = -1;
    thread_id = 42;
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    const int plain0 = plain_creates, reports0 = reports, report2_0 = report2_n;

    s2a_adpf_legacy_gpu_segment(3000000);
    frame(70000, 12, 16666667);   // 呈现段尚未完成。
    CHECK(plain_creates == plain0 + 1 && reports == reports0 + 1 && report2_n == report2_0);
    s2a_adpf_legacy_gpu_segment(4000000);
    s2a_adpf_legacy_gpu_frame_end();
    frame(70020, 12, 16666667);
    CHECK(report2_n == report2_0 + 1 && reports == reports0 + 1);
    CHECK(r2_start == 70020000000LL && r2_total == 12000000 && r2_cpu == r2_total && r2_gpu == 7000000);
    frame(70040, 12, 16666667);   // 已经上报的 GPU 读数只用一次。
    CHECK(report2_n == report2_0 + 1 && reports == reports0 + 2);

    fail_report2 = 1;
    s2a_adpf_legacy_gpu_segment(2000000);
    s2a_adpf_legacy_gpu_frame_end();
    frame(70060, 12, 16666667);
    CHECK(report2_n == report2_0 + 2 && reports == reports0 + 3 && s2a_adpf_session_active());
    fail_report2 = 0;
    s2a_adpf_stop();
    device_api = 36;
    enabled = 1;
}

static void test_pipeline_ebusy_circuit_breaker(void) {
    s2a_adpf_test_reset();
    s2a_adpf_set_foreground(1);
    s2a_adpf_set_surface(1);
    thread_id = 42;
    caps = 15;
    pipeline_limit = 5;
    pipeline_result = EBUSY;
    const int pipe0 = pipeline_creates;
    frame(80000, 12, 16666667);   // refusal #1
    frame(81100, 12, 16666667);   // refusal #2
    frame(82200, 12, 16666667);   // refusal #3 -> latches circuit-breaker
    CHECK(pipeline_creates == pipe0 + 3);
    // Even 60s later, no further binder retries while latched
    frame(145000, 12, 16666667);
    CHECK(pipeline_creates == pipe0 + 3 && !s2a_adpf_session_active());
    // Lifecycle reset clears the circuit-breaker
    pipeline_result = 0;
    s2a_adpf_set_foreground(0);
    s2a_adpf_set_foreground(1);
    frame(146000, 12, 16666667);
    CHECK(pipeline_creates == pipe0 + 4 && s2a_adpf_session_active());
    s2a_adpf_stop();
    pipeline_limit = 8;
}

static void retry_frame(unsigned second) {
    clock_ns = (uint64_t)second * 1000000000;
    s2a_adpf_work_begin(second);
    clock_ns += 1000000;
    s2a_adpf_frame_end(16666667, second);
}

static void test_create_budget(void) {
    s2a_adpf_test_reset();
    s2a_adpf_set_foreground(1); s2a_adpf_set_surface(1);
    caps = 0; thread_id = 42; fail_create = 1;
    int before = creates;
    // 四次失败的时刻分别为 1、3、6、11 秒（失败时间比整数秒晚 1ms）。
    for (unsigned t = 1; t <= 30; t++) {
        s2a_adpf_set_foreground(1); s2a_adpf_set_surface(1);
        retry_frame(t);
        CHECK(creates - before == 1 + (t >= 3) + (t >= 6) + (t >= 11));
    }
    s2a_adpf_set_surface(0); s2a_adpf_set_surface(1); retry_frame(31);
    CHECK(creates == before + 5);
    fail_create = 0;
    s2a_adpf_set_foreground(0); s2a_adpf_set_foreground(1); retry_frame(32);
    CHECK(creates == before + 6 && s2a_adpf_session_active());
}

static void test_adaptive_60fps_headroom(void) {
    s2a_adpf_test_reset();
    caps = 0; fail_create = 0; fail_update = 0; fail_report = 0;
    creates = updates = reports = closes = 0;
    s2a_adpf_set_foreground(1); s2a_adpf_set_surface(1);
    thread_id = 42;
    uint64_t t = 1000000000ULL;
    const int64_t p60 = 16666667LL;
    const int64_t tight60 = 12500000LL;
    const int64_t calm60 = p60 / 32 * 31 + p60 % 32 * 31 / 32;   // 31/32：520833 * 31 + 11 * 31 / 32 = 16,145,833 ns
    // 测试里线程 CPU 时间恒为 0（S2A_ADPF_TEST），重帧判据退回墙钟 elapsed；重帧线 = 9/10 周期 = 15 ms，迟到线 = 周期 + 4 ms。
    // 前 29 个平稳帧（6 ms 工作、帧间隔正好一个周期）保持紧的 3/4（12.5 ms）。
    for (uint64_t seq = 1; seq <= 29; seq++) {
        clock_ns = t; s2a_adpf_work_begin(seq);
        clock_ns = t + 6000000ULL; s2a_adpf_frame_end(p60, seq);
        t += (uint64_t)p60;
    }
    CHECK(creates == 1 && created_target == tight60 && updates == 0);
    // 第 30 个平稳帧放宽到 31/32。
    clock_ns = t; s2a_adpf_work_begin(30);
    clock_ns = t + 6000000ULL; s2a_adpf_frame_end(p60, 30);
    t += (uint64_t)p60;
    CHECK(updates == 1 && updated_target == calm60);
    // 单个重帧（15.5 ms 工作，帧结束仍踩在周期节拍上、不迟到）不收紧；连续第 2 个重帧才收回 3/4。
    clock_ns = t + 6000000ULL - 15500000ULL; s2a_adpf_work_begin(31);
    clock_ns = t + 6000000ULL; s2a_adpf_frame_end(p60, 31);
    t += (uint64_t)p60;
    CHECK(updates == 1);
    clock_ns = t + 6000000ULL - 15500000ULL; s2a_adpf_work_begin(32);
    clock_ns = t + 6000000ULL; s2a_adpf_frame_end(p60, 32);
    t += (uint64_t)p60;
    CHECK(updates == 2 && updated_target == tight60);
    // 收紧后 90 帧保持 + 29 个热身平稳帧仍是 3/4，第 120 帧再放宽。
    for (uint64_t i = 0; i < 119; i++) {
        uint64_t seq = 33 + i;
        clock_ns = t; s2a_adpf_work_begin(seq);
        clock_ns = t + 6000000ULL; s2a_adpf_frame_end(p60, seq);
        t += (uint64_t)p60;
    }
    CHECK(updates == 2);
    clock_ns = t; s2a_adpf_work_begin(152);
    clock_ns = t + 6000000ULL; s2a_adpf_frame_end(p60, 152);
    CHECK(updates == 3 && updated_target == calm60);
    // 帧间隔多 2.5 ms（周期 + 4 ms 以内的抖动）不收紧。
    t += (uint64_t)p60 + 2500000ULL;
    clock_ns = t; s2a_adpf_work_begin(153);
    clock_ns = t + 6000000ULL; s2a_adpf_frame_end(p60, 153);
    CHECK(updates == 3);
    // 帧间隔多 4.5 ms（超过周期 + 4 ms）立即收回 3/4。
    t += (uint64_t)p60 + 4500000ULL;
    clock_ns = t; s2a_adpf_work_begin(154);
    clock_ns = t + 6000000ULL; s2a_adpf_frame_end(p60, 154);
    CHECK(updates == 4 && updated_target == tight60);
}

int main(void) {
    test_lifecycle();
    test_pipeline_refused();
    test_pipeline_step_down();
    test_pipeline_all_refused();
    test_pipeline_limit();
    test_target();
    test_pick();
    test_full();
    test_gpu_session_lifecycle();
    test_api33();
    test_plain_thread_scan();
    test_graphics_wait_for_completion();
    test_platform_default();
    test_api35_legacy_report2();
    test_pipeline_ebusy_circuit_breaker();
    test_create_budget();
    test_adaptive_60fps_headroom();
    CHECK(capacity_notes > 0);   // 报过工作时长的帧都告诉了容量调度
    if (failed) { fprintf(stderr, "adpf: %d checks failed\n", failed); return 1; }
    printf("adpf host lifecycle: passed\n"); return 0;
}
