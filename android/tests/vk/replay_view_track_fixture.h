// SPDX-License-Identifier: Apache-2.0
// 链 rp_draw.c、不链 rp_res.c 的夹具：「沿用上一笔」（rp_draw_same.inc，开关 nvk_draw_same，宿主缺省 0）的贴图侧输入。
//   夹具没有取视图备忘，跟踪一律不成立：下一笔不沿用贴图、照走完整路径；本线程没有贴图上传。
#pragma once
#include "rp_res.h"
#include <string.h>

void rp_view_track_begin(void) {}
void rp_view_track_note(int cpu) { (void)cpu; }
int rp_view_track_end(struct rp_view_track *out) { memset(out, 0, sizeof *out); return 0; }
int rp_view_track_reuse(const struct rp_view_track *t) { (void)t; return 0; }
uint64_t rp_res_thread_uploads(void) { return 0; }
uint64_t rp_res_thread_upload_last(int *how) { if (how) *how = 0; return 0; }
uint64_t rp_res_thread_upload_prevser(void) { return 0; }
void rp_res_thread_upload_late(int *all_proven, uint64_t *min_prev_clean, uint64_t *min_ev) {
    if (all_proven) *all_proven = 0;
    if (min_prev_clean) *min_prev_clean = 0;
    if (min_ev) *min_ev = 0;
}
// 「序号 → 存储」映射的代号（rp_res.c）：本夹具不链 rp_res.c，存储映射从不变，代号恒定
uint64_t rp_tex_ser_gen(void) { return 0; }
