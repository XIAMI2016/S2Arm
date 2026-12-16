// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 闲时省电状态机（android/native/idle_pace.c，#3035）：只替换单调钟。期望全按规则手算：
//   开局前 600 帧不要签名；无输入 ≥ 5 秒才要签名；签名连续 30 帧相同才降 30 帧；输入 / 画面变 / 签不了立刻回满帧；本来 ≤ 30 帧的局不降。
#include "idle_pace.h"
#include <stdio.h>
#include <stdlib.h>
static int failed, checks;
#define CHECK(x, ...) do { checks++; if (!(x)) { fprintf(stderr, "FAIL %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); failed++; } } while (0)
static uint64_t clock_ns;
uint64_t s2a_idle_test_now(void) { return clock_ns; }
#define MS 1000000ULL

static void frames(int n, double period_s) { for (int i = 0; i < n; i++) { clock_ns += 16 * MS; s2a_idle_pace_after_present(period_s); } }
static void sigs(int n, uint64_t v) { for (int i = 0; i < n; i++) s2a_idle_note_sig(v, 1); }

int main(void) {
    clock_ns = 1000 * MS;
    s2a_idle_test_reset();
    frames(599, 1.0 / 60);
    clock_ns += 10000 * MS;
    CHECK(!s2a_idle_sig_wanted(), "开局 599 帧内不要签名");
    frames(1, 1.0 / 60);   // 第 600 帧：热身完
    CHECK(s2a_idle_sig_wanted(), "600 帧后、距开局（算一次输入）已 > 5 秒：要签名");

    // 静止 29 帧不降，第 30 帧降
    sigs(29, 0xAA);
    CHECK(!s2a_idle_is_active(), "签名相同 29 帧：不降");
    sigs(1, 0xAA);
    CHECK(s2a_idle_is_active(), "签名相同 30 帧：降到 30 帧");
    // 画面变：立刻回
    sigs(1, 0xAB);
    CHECK(!s2a_idle_is_active(), "签名变了：立刻回满帧");
    sigs(29, 0xAB);
    CHECK(s2a_idle_is_active(), "新画面再连续 30 帧（变的那帧算第 1 帧）：再降");
    // 签不了：按变了算
    s2a_idle_note_sig(0, 0);
    CHECK(!s2a_idle_is_active(), "签不了：回满帧");
    sigs(29, 0xAB);
    CHECK(!s2a_idle_is_active(), "签不了之后只有 29 帧相同：不降");
    sigs(1, 0xAB);
    CHECK(s2a_idle_is_active(), "签不了之后 30 帧相同：降");

    // 输入：立刻回，5 秒内不要签名
    s2a_idle_note_input(0, 0, 0, 0, 0);
    CHECK(s2a_idle_is_active(), "摇杆零位、按键全松且和上次一样：不算输入");
    s2a_idle_note_input(1, 0, 0, 0, 0);
    CHECK(!s2a_idle_is_active(), "按下一个键：立刻回满帧");
    clock_ns += 4999 * MS;
    CHECK(!s2a_idle_sig_wanted(), "输入后 4.999 秒：不要签名");
    s2a_idle_note_input(0, 0, 0, 0, 0);   // 松开也算一次（和上次不同）
    clock_ns += 4999 * MS;
    CHECK(!s2a_idle_sig_wanted(), "松开后 4.999 秒：不要签名");
    clock_ns += 2 * MS;
    CHECK(s2a_idle_sig_wanted(), "松开后 5.001 秒：要签名");
    sigs(30, 0xAB);
    CHECK(s2a_idle_is_active(), "输入前后画面相同，但输入后要重新攒满 30 帧：攒满即降");
    s2a_idle_note_input(0, 0, 0, 0, 0);
    CHECK(s2a_idle_is_active(), "又一次全松（和上次相同）：不算输入");
    s2a_idle_note_input(0, 120, 0, 0, 0);
    CHECK(!s2a_idle_is_active(), "推摇杆：回满帧");
    clock_ns += 6000 * MS;
    s2a_idle_note_input(0, 120, 0, 0, 0);
    CHECK(!s2a_idle_sig_wanted(), "摇杆一直推着（不在零位）每次上报都算输入");

    // 触屏
    clock_ns += 6000 * MS;
    s2a_idle_note_input(0, 0, 0, 0, 0);   // 松摇杆
    clock_ns += 6000 * MS;
    sigs(30, 0xCC);
    CHECK(s2a_idle_is_active(), "静止 30 帧：降");
    s2a_idle_note_activity();
    CHECK(!s2a_idle_is_active() && !s2a_idle_sig_wanted(), "触屏：立刻回满帧、5 秒内不要签名");

    // 输入在攒帧中途到来：之后的相同签名不接着算
    clock_ns += 6000 * MS;
    sigs(20, 0xDD);
    s2a_idle_note_activity();
    clock_ns += 6000 * MS;
    sigs(10, 0xDD);
    CHECK(!s2a_idle_is_active(), "输入打断：20 + 10 帧不连着算");
    sigs(20, 0xDD);
    CHECK(s2a_idle_is_active(), "输入后从头攒满 30 帧：降");

    // 本来 ≤ 30 帧的局：上屏不睡（只核不进等待；周期判据在 s2a_idle_pace_after_present）
    frames(3, 1.0 / 30);
    CHECK(s2a_idle_is_active(), "30 帧局：状态照记，上屏照常");

    // 开关关
    setenv("S2A_IDLE_POWER_SAVE", "0", 1);
    s2a_idle_test_reset();
    frames(700, 1.0 / 60);
    clock_ns += 10000 * MS;
    CHECK(!s2a_idle_sig_wanted(), "S2A_IDLE_POWER_SAVE=0：从不要签名");
    printf("idle_pace: checks=%d failed=%d\n", checks, failed);
    return failed ? 1 : 0;
}
