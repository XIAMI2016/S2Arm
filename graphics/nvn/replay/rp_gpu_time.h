// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 回放层逐帧 GPU 时间（nvn_be_gpu_ms 的账；#48 P8，维护者 issuecomment-7236819314 定）。
// 每交一段时记下前端当前帧号（rp_frame），后端完成回调给的这一段 GPU 时长（nvn_gpu_done.time_kind / gpu_dur_ns）累计到那一帧。
// 一帧的读数只在这一帧交的段全部完成、且每一段都给了时长时才有；还有段没完成、有段没给时长（设备不支持时间戳、段失败、在途段超过标签环）、
//   或这一帧根本没交段时都是 -1（没有读数），不拿部分和冒充读数。前端（hle_nvn.c）晚 8 帧读，拿到 -1 就跳过这一帧。
// 只有头文件：回放核心 rp_exec.c 包含它并导出 rp_gpu_frame_ms；宿主单测（android/tests/rp_gpu_time_test.c）与 lavapipe 夹具
//   （android/tests/vk/t_gpu_time.c）直接包含它，不用链整个回放层。
// 线程：rp_gt_commit 在 [提交]（各交段处都持提交锁，交段天然串行）；完成回调在后端的 [回调] 线程；rp_gt_frame_ms 在上屏线程。
#pragma once
#include <stdatomic.h>
#include <stdint.h>
#include "nvn_backend.h"
#include "rp_frame_gap.h"

static struct rp_gap g_gap;   // 仅完成线程读写，包含前置、中切、主段和旁路段，避免把旁路工作算作等待

enum { RP_GT_FRAMES = 256,     // 帧环：前端读 8 帧以前的帧，256 帧足够；环转回来时旧帧的记录作废
       RP_GT_TAGS = 4096 };    // 段标签环：在途段（交了、回调还没来）超过这么多时，多出来的段照常交，只是不记时间、它那一帧没有读数
typedef struct { _Atomic uint64_t frame, ns; _Atomic uint32_t pending, timed, missing, untagged; } rp_gt_frame_rec;
typedef struct { nvn_gpu_done_fn fn; void *user; uint64_t frame; _Atomic int busy; } rp_gt_tag;
static rp_gt_frame_rec g_rp_gt_frames[RP_GT_FRAMES];
static rp_gt_tag g_rp_gt_tags[RP_GT_TAGS];
static uint32_t g_rp_gt_next;   // [提交]

// 这一帧的记录：环里这一格还是别的帧（第一次给这一帧交段）就清零改归这一帧
static inline rp_gt_frame_rec *rp_gt_open(uint64_t f) {
    rp_gt_frame_rec *r = &g_rp_gt_frames[f % RP_GT_FRAMES];
    if (atomic_load(&r->frame) != f) {
        atomic_store(&r->ns, 0); atomic_store(&r->pending, 0); atomic_store(&r->timed, 0); atomic_store(&r->missing, 0); atomic_store(&r->untagged, 0);
        atomic_store(&r->frame, f);
    }
    return r;
}
// 标签溢出时，漏记的段可能在做活。整帧停止扣缝，含中切时已取快照但尚未写回的报告。
// 与一般查询缺样分开：后者由设备钟断接处理，不影响同一帧其它相邻有效段。
static inline int rp_gt_gap_ok(uint64_t f) {
    const rp_gt_frame_rec *r = &g_rp_gt_frames[f % RP_GT_FRAMES];
    return atomic_load(&r->frame) == f && !atomic_load(&r->untagged);
}
static inline uint64_t rp_gt_gap_idle(uint64_t f) {
    return rp_gt_gap_ok(f) ? rp_gap_idle(&g_gap, f) : 0;
}
// 一段完成：有时长就累计，没有就记一次缺；最后才减在途数——读侧看到在途数为 0 时，时长与缺数都已到位
static inline void rp_gt_account(uint64_t f, const nvn_gpu_done *d) {
    rp_gt_frame_rec *r = &g_rp_gt_frames[f % RP_GT_FRAMES];
    if (atomic_load(&r->frame) != f) return;   // 环已经转过去，这一帧没人读了
    if (d->status != NVN_GPU_DONE_FAILED && d->time_kind != NVN_GPU_TIME_NONE) { atomic_fetch_add(&r->ns, d->gpu_dur_ns); atomic_fetch_add(&r->timed, 1); }
    else atomic_fetch_add(&r->missing, 1);
    atomic_fetch_sub(&r->pending, 1);
}
// 完成回调的转接：先记时间，再原样调交段处给的回调（契约：每段恰好一次，失败也是）
static inline void rp_gt_done(void *user, const nvn_gpu_done *d) {
    rp_gt_tag *t = user;
    const nvn_gpu_done_fn fn = t->fn; void *const u = t->user; const uint64_t f = t->frame;
    atomic_store_explicit(&t->busy, 0, memory_order_release);
    rp_gt_account(f, d);
    if (d->time_kind == NVN_GPU_TIME_DEVICE && d->status != NVN_GPU_DONE_FAILED)
        rp_gap_add(&g_gap, f, d->gpu_t0, d->gpu_t1);
    if (fn) fn(u, d);
}
// 代替 nvn_gpu_cmd_commit：参数相同，多一个帧号（交段时前端的当前帧，rp_frame()）
static inline nvn_gpu_rc rp_gt_commit(nvn_gpu_cmd c, uint64_t signal, nvn_gpu_done_fn fn, void *user, uint64_t frame, nvn_gpu_err *err) {
    rp_gt_frame_rec *r = rp_gt_open(frame);
    rp_gt_tag *t = &g_rp_gt_tags[g_rp_gt_next++ % RP_GT_TAGS];
    int idle = 0;
    if (!atomic_compare_exchange_strong(&t->busy, &idle, 1)) {   // 这一格的段还没回调：标签用完了，这一段不记时间
        atomic_store(&r->untagged, 1);
        atomic_fetch_add(&r->missing, 1);
        return nvn_gpu_cmd_commit(c, signal, fn, user, err);
    }
    t->fn = fn; t->user = user; t->frame = frame;
    atomic_fetch_add(&r->pending, 1);   // 先记在途再交：交段失败时后端可能在 commit 里就回调
    return nvn_gpu_cmd_commit(c, signal, rp_gt_done, t, err);
}
// 第 f 帧的 GPU 时间（毫秒）；没有读数时 -1（见文件头）
static inline double rp_gt_frame_ms(uint64_t f) {
    rp_gt_frame_rec *r = &g_rp_gt_frames[f % RP_GT_FRAMES];
    if (atomic_load(&r->frame) != f || atomic_load(&r->pending) || atomic_load(&r->missing) || !atomic_load(&r->timed)) return -1;
    return (double)atomic_load(&r->ns) / 1e6;
}
