#!/usr/bin/env python3
"""Run production direct present_period with a fake clock and game interval."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
source = (root / 'graphics/nvn/gfx/nvn/hle_nvn.c').read_text()
def function(signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]

preamble = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdatomic.h>
typedef struct { int interval; } win_t;
static _Atomic int g_game_itv = 1;
static _Atomic int g_itv_cap;   // 出图间隔上限（社区帧率补丁改 sdk 交换间隔时设，e78782b17）；用例不设 = 不封
static _Atomic uint64_t g_itv2_since;
static int s2a_cpatch_itv_cond(void) { return 0; }   /* runtime/src/cpatch.c FPSLocker 条件锁帧（#2580）：本测试不涉及，同 hle_nvn.c 的弱缺省回 0 */
static int g_hz = 60;
static void present_cfg(const win_t *o) { (void)o; }
static int present_itv(const win_t *o) { return o->interval > 0 ? o->interval : 1; }
static uint64_t now_ns(void) { return 1000000000; }
static uint64_t nvn_fps_period_ns(uint64_t input) { return input; }
#include <pthread.h>
static int g_rt_off;
static double g_rt_comp_ms;
static double g_rt_period_ms;
static _Atomic unsigned int g_rt_port;
static int rt_on(void) { return 1; }
static int tc_policy_calls;
static int tc_logs;
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
static void mach_timebase_info(mach_timebase_info_data_t *tb) { tb->numer = 1; tb->denom = 1; }
typedef struct { uint32_t period, computation, constraint, preemptible; } thread_time_constraint_policy_data_t;
typedef uint32_t mach_msg_type_number_t;
typedef int boolean_t;
typedef int kern_return_t;
typedef void *thread_policy_t;
#define KERN_SUCCESS 0
#define THREAD_TIME_CONSTRAINT_POLICY 8
#define THREAD_TIME_CONSTRAINT_POLICY_COUNT ((mach_msg_type_number_t)(sizeof(thread_time_constraint_policy_data_t) / sizeof(int)))
#define pthread_mach_thread_np(t) ((void)(t), 1u)
static kern_return_t thread_policy_set(unsigned int th, int flavor, thread_policy_t pol, mach_msg_type_number_t cnt) {
    (void)th; (void)flavor; (void)pol; (void)cnt; tc_policy_calls++; return KERN_SUCCESS;
}
static kern_return_t thread_policy_get(unsigned int th, int flavor, thread_policy_t pol, mach_msg_type_number_t *cnt, boolean_t *def) {
    (void)th; (void)flavor; (void)pol; (void)cnt; *def = 1; return 1;
}
#define LOG(...) do { tc_logs++; } while (0)
uint64_t s2a_android_limit_frame_period(uint64_t input);
void s2a_android_set_battery_limit(int enabled);
void s2a_android_present_note(uint64_t period_ns);
uint64_t s2a_android_present_ns(void);
'''
# Before production exists, an isolated API stub lets the real old present_period run
# and fail on behavior, rather than stopping at a missing symbol.
policy = root / 'android/native/system_tuning.c'
if policy.exists():
    support = '#include "' + str(policy) + '"\n'
else:
    support = r'''
static int battery_cap;
static uint64_t noted_ns;
void s2a_android_set_battery_limit(int enabled) { battery_cap = enabled; }
uint64_t s2a_android_limit_frame_period(uint64_t input) { return battery_cap && input < 33333334 ? 33333334 : input; }
void s2a_android_present_note(uint64_t period_ns) { noted_ns = period_ns; }
uint64_t s2a_android_present_ns(void) { return noted_ns; }
'''
main = r'''
static int fail;
static void check(int cap, int hz, int interval, uint64_t expect, const char *name) {
    s2a_android_set_battery_limit(cap); g_hz=hz; win_t w={interval};
    uint64_t actual=present_period(&w);
    if (actual != expect) { fprintf(stderr, "%s: expected %llu ns, got %llu ns\n", name, (unsigned long long)expect, (unsigned long long)actual); fail++; }
}
int main(void) {
    if (s2a_android_present_ns() != 0) { fputs("present note published before any present\n", stderr); fail++; }
    check(0,60,1,16666666,"off 60");
    check(1,60,1,33333334,"battery cap 60 to 30");
    check(1,60,2,33333334,"native 30 stays 30");
    check(1,60,3,50000000,"native 20 stays 20");
    check(1,0,0,33333334,"unbounded capped");
    check(0,0,0,0,"unbounded restored");
    // A3 投票源：登记的正是最终周期（含省电档上限）
    s2a_android_set_battery_limit(1); g_hz=60; win_t w={1};
    if (s2a_android_present_ns() != 0) { fputs("present note leaked across checks\n", stderr); fail++; }
    present_period(&w);
    if (s2a_android_present_ns() != 33333334) { fprintf(stderr, "present note: expected capped 33333334 ns, got %llu ns\n", (unsigned long long)s2a_android_present_ns()); fail++; }
    s2a_android_set_battery_limit(0); present_period(&w);
    if (s2a_android_present_ns() != 16666666) { fprintf(stderr, "present note: expected restored 16666666 ns, got %llu ns\n", (unsigned long long)s2a_android_present_ns()); fail++; }
    // 安卓下 XNU 实时声明是空桩：跟屏微调周期（16.585 / 16.576 / 16.596 ms）时不应调 thread_policy_set 或打刷屏日志
    const uint64_t live_periods[3] = {16585000ull, 16576000ull, 16596000ull};
    for (int i = 0; i < 3; i++) set_time_constraint_comp(live_periods[i], 2000000ull);
    if (tc_policy_calls != 0 || tc_logs != 0) {
        fprintf(stderr, "android time-constraint: expected 0 policy calls and 0 logs, got %d policy calls, %d logs\n", tc_policy_calls, tc_logs);
        fail++;
    }
    if (fail) return 1;
    puts("direct production present period / battery cap / present note / android no-rt-log passed"); return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='direct-game-mode-') as temp:
    d=Path(temp); (d/'test.c').write_text(preamble + support + function('static void set_time_constraint_comp(uint64_t period_ns, uint64_t comp_ns) {') + '\n' + function('static int game_itv(const win_t *o) {') + '\n' + function('static uint64_t present_period(const win_t *o) {') + main)
    subprocess.run([os.environ.get('CC','cc'),'-std=c11','-D__ANDROID__','-I',str(root/'android/native'),str(d/'test.c'),'-o',str(d/'test')],check=True)
    subprocess.run([str(d/'test')],check=True)
