// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
#include "nvn_backend.h"
#include "nvn_vk_ts_math.h"

static inline int nvk_gt_device_enabled(int calibrated, int requested) {
    return calibrated && requested;
}

// 完成线程按队列顺序调用。游戏段与 ADPF 各持自己的 raw_end，后者还含上屏段。
static inline uint64_t nvk_gt_exclusive(uint64_t t0, uint64_t t1, int64_t span, uint32_t bits,
                                        double period, uint64_t *raw_end, int *have) {
    int64_t ticks = span;
    if (*have) {
        const int64_t overlap = s2a_ts_wrap_diff(*raw_end, t0, bits);
        if (overlap > 0) ticks = overlap >= span ? 0 : span - overlap;
    }
    if (!*have || s2a_ts_wrap_diff(t1, *raw_end, bits) > 0) {
        *raw_end = t1;
        *have = 1;
    }
    return (uint64_t)((double)ticks * period);
}

struct nvk_gt_clock { uint64_t raw_end, end_ns; int have, connected; };
struct nvk_gt_sample { uint64_t ns, begin, end; };

// 设备相对钟，从 1 ns 起（rp_gap_add 保留尾为 0）。只换算有符号模差，绝不乘绝对计数。
// 两段交叠时裁掉已计区间，全覆盖则给零宽段。丢样或中间有上屏工作时不把未知区间算成空等。
static inline struct nvk_gt_sample nvk_gt_take(struct nvk_gt_clock *c, uint64_t t0, uint64_t t1,
                                              int64_t span, uint32_t bits, double period, int device) {
    const int64_t delta = device && c->connected ? s2a_ts_wrap_diff(t0, c->raw_end, bits) : 0;
    struct nvk_gt_sample s = {.ns = nvk_gt_exclusive(t0, t1, span, bits, period, &c->raw_end, &c->have)};
    if (!device) return s;
    uint64_t start = c->end_ns ? c->end_ns : 1;
    const double idle = delta > 0 ? (double)delta * period : 0;
    if (idle < 0x1p64 && (uint64_t)idle <= UINT64_MAX - start) start += (uint64_t)idle;
    if (s.ns > UINT64_MAX - start) { c->connected = 0; return s; }
    s.begin = start;
    c->end_ns = s.end = start + s.ns;
    c->connected = 1;
    return s;
}

static inline void nvk_gt_publish(nvn_gpu_done *d, struct nvk_gt_sample s) {
    if (d->status == NVN_GPU_DONE_FAILED) return;
    d->gpu_dur_ns = s.ns;
    d->time_kind = s.end && d->status == NVN_GPU_DONE_OK ? NVN_GPU_TIME_DEVICE : NVN_GPU_TIME_DURATION;
    d->gpu_t0 = d->time_kind == NVN_GPU_TIME_DEVICE ? s.begin : 0;
    d->gpu_t1 = d->time_kind == NVN_GPU_TIME_DEVICE ? s.end : 0;
}
