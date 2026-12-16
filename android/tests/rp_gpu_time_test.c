// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 回放层逐帧 GPU 时间（graphics/nvn/replay/rp_gpu_time.h，nvn_be_gpu_ms 的账；#48 P8）宿主单测：假后端只把交来的段排队，
//   用例自己按顺序调完成回调（给定状态 / 时长），看每帧的读数。期望手算：
//   ① 没交过段的帧：-1
//   ② 第 10 帧两段：都没完成 -1；第一段完成（3 ms）后仍 -1（还有段在途）；第二段完成（2 ms）后 5.0；原回调各调一次、user 原样
//   ③ 第 11 帧一段 4 ms、一段没给时长（设备不支持时间戳）：-1，不拿 4 ms 的部分和冒充读数
//   ④ 第 12 帧一段失败（带了时长也不算）：-1
//   ⑤ 第 13 帧只有空段（时长 0）：0.0，是读数
//   ⑥ 帧环转回同一格：第 30 帧的段还在途时第 286 帧（30 + 256）开交，之后第 30 帧那段才完成（7 ms）：
//      第 30 帧已作废（-1），第 286 帧只算自己的段（2 ms → 2.0），不混进 7 ms
//   ⑦ 在途段超过标签环（4096）：多出来的那段照常交、原回调与 user 原样直达后端；它那一帧（第 41 帧）没有读数（-1）；前面那批完成后标签回收，第 42 帧照常有读数
// 反证（rp_gpu_time_test.sh 的变异）：去掉「有段没给时长」那道判断 → ③ 红；去掉「还有段在途」→ ② 红；没有读数改回报 0（修前 rp_entry.c）→ ① 红；
//   完成时不核帧号 → ⑥ 红
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rp_gpu_time.h"
#include "nvn_vk_gpu_time.h"

static int n, bad;
#define CHECK(c, ...) do { n++; if (!(c)) { bad++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

// 假后端：交来的段排队，用例按下标完成
enum { QN = 8192 };
static struct { nvn_gpu_done_fn fn; void *user; uint64_t signal; } g_q[QN];
static int g_nq;
nvn_gpu_rc nvn_gpu_cmd_commit(nvn_gpu_cmd c, uint64_t signal, nvn_gpu_done_fn done, void *user, nvn_gpu_err *err) {
    (void)c; (void)err;
    if (g_nq < QN) { g_q[g_nq].fn = done; g_q[g_nq].user = user; g_q[g_nq].signal = signal; g_nq++; }
    return (nvn_gpu_rc){NVN_GPU_OK};
}
static void fire(int i, uint32_t status, uint32_t kind, uint64_t ns) {
    nvn_gpu_done d; memset(&d, 0, sizeof d);
    d.signal = g_q[i].signal; d.status = status; d.time_kind = kind; d.gpu_dur_ns = ns;
    g_q[i].fn(g_q[i].user, &d);
}
// 交段处的原回调：记被调了几次、拿到的 user
static int g_calls[QN]; static void *g_last_user;
static void user_done(void *user, const nvn_gpu_done *d) { (void)d; int k = (int)(intptr_t)user; if (k >= 0 && k < QN) g_calls[k]++; g_last_user = user; }
static uint64_t g_sig;
static int commit(uint64_t frame, int user) {   // 返回这一段在假后端队列里的下标
    rp_gt_commit(NULL, ++g_sig, user_done, (void *)(intptr_t)user, frame, NULL);
    return g_nq - 1;
}
#define MS(f) rp_gt_frame_ms(f)

// 48 / 64 位绕回前后：第一段 10 tick，空 3，第二段 8，第三段重叠 5 只算 4，末段全覆盖。
// 计数周期 2.5 ns，旧独占账每段截尾，合计 55 ns；空等单独截尾为 7 ns。
static void device_time(uint32_t bits, int device) {
    const uint64_t mask = s2a_ts_valid_mask(bits), frame = 100 + bits + device;
    const uint64_t raw[][2] = {{mask-14,mask-4},{mask-1,6},{1,10},{3,9}};
    const uint64_t dur[] = {25,20,10,0}, begin[] = {1,33,53,63}, end[] = {26,53,63,63};
    struct nvk_gt_clock clock = {0};
    for (int i = 0; i < 4; ++i) {
        const uint64_t a = raw[i][0], b = raw[i][1];
        struct nvk_gt_sample s = nvk_gt_take(&clock, a, b, s2a_ts_wrap_diff(b, a, bits), bits, 2.5, nvk_gt_device_enabled(1, device));
        nvn_gpu_done d = {.status = NVN_GPU_DONE_OK};
        nvk_gt_publish(&d, s);
        CHECK(d.gpu_dur_ns == dur[i], "独占时长 %d", i);
        CHECK(d.time_kind == (device ? NVN_GPU_TIME_DEVICE : NVN_GPU_TIME_DURATION), "时间种类 %d", i);
        CHECK(d.gpu_t0 == (device ? begin[i] : 0) && d.gpu_t1 == (device ? end[i] : 0), "%u 位设备边界 %d", bits, i);
        const int k = commit(frame, 0);
        d.signal = g_q[k].signal;
        g_q[k].fn(g_q[k].user, &d);
    }
    CHECK(MS(frame) == 55.0 / 1e6, "开关两侧帧时长一致");
    CHECK(rp_gap_idle(&g_gap, frame) == (device ? 7u : 0u), "帧空等只在 DEVICE 生效");
    if (!device) return;
    clock.connected = 0;
    struct nvk_gt_sample s = nvk_gt_take(&clock, 1000, 1004, 4, bits, 2.5, 1);
    CHECK(s.begin == 63 && s.end == 73, "断样不跨段推测空等");
    nvn_gpu_done d = {.status = NVN_GPU_DONE_FAILED};
    nvk_gt_publish(&d, s);
    CHECK(d.time_kind == NVN_GPU_TIME_NONE && !d.gpu_dur_ns && !d.gpu_t1, "失败段没有时长");
    d.status = NVN_GPU_DONE_FAULT;
    nvk_gt_publish(&d, s);
    CHECK(d.time_kind == NVN_GPU_TIME_DURATION && d.gpu_dur_ns == 10 && !d.gpu_t1, "故障段不传边界");
}

// 无校准时两臂只报独占时长。两段之间 3 ms，误开 DEVICE 会把 CPU 回落的 128 ms 扣成 125 ms。
static void uncalibrated(int requested) {
    const uint64_t frame = 190 + requested;
    uint64_t adpf_end = 0, adpf_ns = 0;
    int have = 0;
    struct nvk_gt_clock clock = {0};
    for (int i = 0; i < 2; i++) {
        const uint64_t a = i ? 13 : 0, b = i ? 25 : 10;
        const int64_t span = s2a_ts_wrap_diff(b, a, 48);
        const int device = nvk_gt_device_enabled(0, requested);
        struct nvk_gt_sample s = nvk_gt_take(&clock, a, b, span, 48, 1e6, device);
        nvn_gpu_done d = {.status = NVN_GPU_DONE_OK};
        nvk_gt_publish(&d, s);
        adpf_ns += nvk_gt_exclusive(a, b, span, 48, 1e6, &adpf_end, &have);
        CHECK(d.time_kind == NVN_GPU_TIME_DURATION && !d.gpu_t0 && !d.gpu_t1, "无校准只报时长 开关=%d", requested);
        const int k = commit(frame, 0);
        d.signal = g_q[k].signal;
        g_q[k].fn(g_q[k].user, &d);
    }
    CHECK(MS(frame) == 22.0 && adpf_ns == 22000000, "无校准时长与 ADPF 开关=%d", requested);
    CHECK(rp_gap_report_tick(2457600, rp_gt_gap_idle(frame), 19200000) == 2457600, "无校准回落 开关=%d", requested);
}

int main(void) {
    CHECK(MS(5) == -1, "① 没交过段的第 5 帧 %.3f，期望 -1", MS(5));

    int a = commit(10, 1), b = commit(10, 2);
    CHECK(MS(10) == -1, "② 两段都在途 %.3f，期望 -1", MS(10));
    fire(a, NVN_GPU_DONE_OK, NVN_GPU_TIME_DURATION, 3000000);
    CHECK(MS(10) == -1, "② 还有一段在途 %.3f，期望 -1", MS(10));
    fire(b, NVN_GPU_DONE_OK, NVN_GPU_TIME_DURATION, 2000000);
    CHECK(MS(10) == 5.0, "② 两段都完成 %.3f，期望 5.000", MS(10));
    CHECK(g_calls[1] == 1 && g_calls[2] == 1 && g_last_user == (void *)(intptr_t)2, "② 原回调各一次、user 原样：%d %d", g_calls[1], g_calls[2]);

    int c = commit(11, 3), d = commit(11, 4);
    fire(c, NVN_GPU_DONE_OK, NVN_GPU_TIME_DURATION, 4000000);
    fire(d, NVN_GPU_DONE_OK, NVN_GPU_TIME_NONE, 0);
    CHECK(MS(11) == -1, "③ 有一段没给时长 %.3f，期望 -1（不拿部分和）", MS(11));

    int e = commit(12, 5);
    fire(e, NVN_GPU_DONE_FAILED, NVN_GPU_TIME_DURATION, 1000000);
    CHECK(MS(12) == -1, "④ 段失败 %.3f，期望 -1", MS(12));
    CHECK(g_calls[5] == 1, "④ 失败段的原回调也调一次：%d", g_calls[5]);

    int f = commit(13, 6);
    fire(f, NVN_GPU_DONE_OK, NVN_GPU_TIME_DURATION, 0);
    CHECK(MS(13) == 0.0, "⑤ 只有空段 %.3f，期望 0.000", MS(13));

    int old = commit(30, 7), cur = commit(30 + RP_GT_FRAMES, 8);
    CHECK(MS(30) == -1, "⑥ 第 30 帧的格已改归第 %d 帧：%.3f，期望 -1", 30 + RP_GT_FRAMES, MS(30));
    fire(old, NVN_GPU_DONE_OK, NVN_GPU_TIME_DURATION, 7000000);
    CHECK(MS(30 + RP_GT_FRAMES) == -1, "⑥ 第 286 帧自己的段还在途 %.3f，期望 -1", MS(30 + RP_GT_FRAMES));
    fire(cur, NVN_GPU_DONE_OK, NVN_GPU_TIME_DURATION, 2000000);
    CHECK(MS(30 + RP_GT_FRAMES) == 2.0, "⑥ 第 286 帧 %.3f，期望 2.000（不混进第 30 帧的 7 ms）", MS(30 + RP_GT_FRAMES));

    int first = g_nq;
    for (int i = 0; i < RP_GT_TAGS; i++) commit(40, 100);
    int over = commit(41, 9);
    CHECK(g_q[over].fn == user_done && g_q[over].user == (void *)(intptr_t)9, "⑦ 标签用完：这一段的原回调与 user 原样交给后端");
    for (int i = first; i < over; i++) fire(i, NVN_GPU_DONE_OK, NVN_GPU_TIME_DURATION, 1000);
    fire(over, NVN_GPU_DONE_OK, NVN_GPU_TIME_DURATION, 1000000);
    CHECK(g_calls[9] == 1, "⑦ 原回调照常调一次：%d", g_calls[9]);
    CHECK(MS(41) == -1, "⑦ 没记上时间的那一帧 %.3f，期望 -1", MS(41));
    CHECK(MS(40) > 4.095 && MS(40) < 4.097, "⑦ 第 40 帧 4096 段各 1 微秒 %.3f，期望 4.096", MS(40));
    int g = commit(42, 10);
    fire(g, NVN_GPU_DONE_OK, NVN_GPU_TIME_DURATION, 1500000);
    CHECK(MS(42) == 1.5, "⑦ 标签回收后第 42 帧 %.3f，期望 1.500", MS(42));

    // 漏段前后两段相隔 1 ms，即使回调恢复也不能把漏记工作当作空等。环复用后恢复。
    rp_gap_add(&g_gap, 41, 1, 1000000);
    rp_gap_add(&g_gap, 41, 2000000, 3000000);
    CHECK(rp_gap_idle(&g_gap, 41) == 1000000 && rp_gt_gap_idle(41) == 0, "标签溢出整帧停扣");
    const uint64_t next = 41 + RP_GT_FRAMES;
    rp_gt_open(next);
    rp_gap_add(&g_gap, next, 1, 1000000);
    rp_gap_add(&g_gap, next, 2000000, 3000000);
    CHECK(rp_gt_gap_idle(next) == 1000000 && rp_gt_gap_idle(41) == 0, "换帧解除溢出");
    for (int on = 0; on < 2; ++on) {
        device_time(48, on); device_time(64, on); uncalibrated(on);
    }
    printf("%s rp_gpu_time：%d 项，%d 项没过\n", bad ? "FAIL" : "PASS", n, bad);
    return bad != 0;
}
