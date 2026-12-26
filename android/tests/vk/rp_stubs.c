// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// Vulkan 独立夹具（android/tests/vk/standalone/*.sh）共用的回放层替身。
// 夹具只链回放层的一部分（rp_res.c / rp_pass.c / rp_state.c …），没链的那几个文件（rp_exec.c、rp_buf.c、rp_draw.c、
// rp_entry.c）里被引用到的 rp_* 都在这里给一份弱定义：
//   - 平凡的（计数、序号、帧号、「没有还没落地的 GPU 写」）给中性值，夹具一般不必再写；
//   - 夹具不该走到的（取缓冲、登记 GPU 写、旁路段 …）一走到就具名中止，不返回假结果。
// 夹具要别的行为就自己写同名强定义，链接时盖过这里。
// 漏了哪个由 fixture_cc.sh 在 gc 之前查出来（以前每个夹具手抄、靠 --gc-sections 藏着，#3305 合入后 fixtures-3of8 链接红）。
#include <stdio.h>
#include <stdlib.h>
#include "rp_exec.h"

#define RP_STUB __attribute__((weak))

static _Noreturn void rp_stub_unreached(const char *fn, const char *file) {
    fprintf(stderr, "【红】回放层替身 %s 被调到了：本夹具没链它的真实现（%s）。要么把真实现链进夹具，要么在夹具里写这个函数的替身\n",
            fn, file);
    abort();
}

// ---- 平凡：中性值 ----
RP_STUB void rp_perf_add(int index, uint64_t value) { (void)index; (void)value; }
RP_STUB uint64_t rp_frame(void) { return 0; }
RP_STUB void rp_draw_stats(uint64_t *draws, uint64_t *skips) { if (draws) *draws = 0; if (skips) *skips = 0; }
RP_STUB uint64_t rp_seg_serial(void) { return 1; }
RP_STUB uint64_t rp_sub_serial(void) { return 1; }
RP_STUB int rp_occl_want(void) { return 0; }
RP_STUB void rp_occl_pass_opened(int declared) { (void)declared; }
RP_STUB void rp_occl_pass_closed(void) {}
RP_STUB void rp_occl_pause(nvn_gpu_cmd c) { (void)c; }
RP_STUB int rp_buf_gpu_pending(uint64_t addr, uint64_t size) { (void)addr; (void)size; return 0; }
RP_STUB const void *rp_draw_stream;
RP_STUB int rp_draw_same_force = -1;
RP_STUB uint64_t rp_draw_resid_ns[11], rp_draw_resid_n[11];

// ---- 夹具不该走到：具名中止 ----
RP_STUB nvn_gpu_cmd rp_xfer_cmd(uint64_t *last_sub) { (void)last_sub; rp_stub_unreached(__func__, "rp_exec.c"); }
RP_STUB int rp_pool_find(uint64_t addr, uint64_t len, const uint8_t **mem, uint64_t *size) {
    (void)addr; (void)len; (void)mem; (void)size; rp_stub_unreached(__func__, "rp_entry.c");
}
RP_STUB int rp_buf_alias_span(uint64_t addr, uint64_t len, uint64_t *phys) {
    (void)addr; (void)len; (void)phys; rp_stub_unreached(__func__, "rp_buf.c");
}
RP_STUB int rp_buf_resolve(nvn_gpu_cmd c, uint64_t addr, uint64_t len, nvn_gpu_buf *buf, uint64_t *off) {
    (void)c; (void)addr; (void)len; (void)buf; (void)off; rp_stub_unreached(__func__, "rp_buf.c");
}
RP_STUB nvn_gpu_buf rp_buf_for_null_storage(void) { rp_stub_unreached(__func__, "rp_buf.c"); }
int rp_buf_gpu_unlanded(void);
RP_STUB int rp_buf_gpu_unlanded(void) { rp_stub_unreached(__func__, "rp_buf.c"); }
RP_STUB int rp_post_gpu_write(uint64_t addr, uint64_t len) { (void)addr; (void)len; rp_stub_unreached(__func__, "rp_exec.c"); }
RP_STUB int rp_post_gpu_write_rows(uint64_t addr, uint64_t row_bytes, uint64_t row_stride, uint64_t image_stride,
                                   uint32_t rows, uint32_t images) {
    (void)addr; (void)row_bytes; (void)row_stride; (void)image_stride; (void)rows; (void)images;
    rp_stub_unreached(__func__, "rp_exec.c");
}
RP_STUB nvn_gpu_cmd rp_side_begin(const char *label) { (void)label; rp_stub_unreached(__func__, "rp_exec.c"); }
RP_STUB uint64_t rp_side_commit(nvn_gpu_cmd c) { (void)c; rp_stub_unreached(__func__, "rp_exec.c"); }
RP_STUB int rp_sub_defer(void (*fn)(void *arg, int ok), void *arg) { (void)fn; (void)arg; rp_stub_unreached(__func__, "rp_exec.c"); }
uint64_t rp_gpu_busy_total_ns(uint64_t *pre);
RP_STUB uint64_t rp_gpu_busy_total_ns(uint64_t *pre) { (void)pre; rp_stub_unreached(__func__, "rp_exec.c"); }
RP_STUB void rp_perf_replay(int active) { (void)active; rp_stub_unreached(__func__, "rp_exec.c"); }
RP_STUB void rp_perf_take(uint64_t out[RP_PERF_N]) { (void)out; rp_stub_unreached(__func__, "rp_exec.c"); }
RP_STUB int rp_draw_prewarm_c1(void) { rp_stub_unreached(__func__, "rp_draw.c"); }
RP_STUB void rp_tm_reset(void) { rp_stub_unreached(__func__, "rp_draw.c"); }
void rp_draw_same_stats(uint64_t took[5], uint64_t same[5], uint64_t *draws);
RP_STUB void rp_draw_same_stats(uint64_t took[5], uint64_t same[5], uint64_t *draws) {
    (void)took; (void)same; (void)draws; rp_stub_unreached(__func__, "rp_draw.c");
}
RP_STUB void rp_pool_stats_end(void) { rp_stub_unreached(__func__, "rp_entry.c"); }
