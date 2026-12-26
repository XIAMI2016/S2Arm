// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 池表槽按位图补字（rp_pass.c 内联，rp_gmem.h 用）。CPU 隔几个字改一个字时，一片能碎成上万段：一段一次 buf_write 录不起；
//   段间的字又不能顺手盖过去——在飞的派发可能刚往里写过，CPU 录制时无从知道写没写。所以数据和位图一次传上去，由一小段计算
//   （gm_mix/mix.comp）只写位图点到的字。槽里相邻的片并成一块，一块一次派发。
#include "rp_gm_mix_spv.h"
enum { MIX_ROW = 128, MIX_CAP = 1 << 20 };   // 位图一个字管的字节数；一块攒到这么大就换下一块（单片更大时按单片）
static struct {
    nvn_gpu_pipe pipe; int bad;   // 管线归后端缓存（同 g_cvt）
    nvn_gpu_buf dst; nvn_gpu_slice src;   // src：cap 字节数据，后面跟位图
    uint64_t at, used, cap; int open;   // 正在攒的一块：槽里的起点、已用与能装的字节；open = 本批已录过派发
} g_mix;
static int mix_open(void) {
    if (g_mix.pipe) return 1;
    if (g_mix.bad) return 0;
    nvn_gpu_layout_ent ent[2]; memset(ent, 0, sizeof ent);
    for (int k = 0; k < 2; k++) {
        ent[k].binding = (uint16_t)k; ent[k].cls = NVN_GPU_RES_SSBO; ent[k].count = 1; ent[k].stages = 1u << NVN_GPU_SH_CS;
        ent[k].access = k ? NVN_GPU_ACC_W : NVN_GPU_ACC_R;
    }
    nvn_gpu_layout lay; memset(&lay, 0, sizeof lay); lay.ent = ent; lay.nent = 2; lay.push_bytes = 12;
    nvn_gpu_shader_src ss; memset(&ss, 0, sizeof ss);
    ss.stage = NVN_GPU_SH_CS; ss.kind = NVN_GPU_BLOB_SPIRV; ss.entry = "main"; ss.layout = &lay;
    ss.blob = rp_gm_mix_spv; ss.bytes = sizeof rp_gm_mix_spv;
    nvn_gpu_err err = {0}; nvn_gpu_stage_desc sd; memset(&sd, 0, sizeof sd);
    if (nvn_gpu_ok(nvn_gpu_shader_load(&ss, &sd.sh, &err))) {
        if (!nvn_gpu_ok(nvn_gpu_cpipe_get(&sd, NVN_GPU_PIPE_SYNC, &g_mix.pipe, &err))) g_mix.pipe = NULL;
        nvn_gpu_shader_release(sd.sh);
    }
    if (!g_mix.pipe) { if (nvn_unimpl("pass", "pool_map_mix_unavailable", NULL) == 1 && err.why[0]) nvn_plat_log(NVN_PLAT_LOG_RED, "gpu", err.why); g_mix.bad = 1; return 0; }
    return 1;
}
static uint32_t mix_align(void) {
    nvn_gpu_caps cp; nvn_gpu_caps_get(&cp);
    return cp.min_ssbo_align > 16 ? cp.min_ssbo_align : 16;
}
static void mix_flush(nvn_gpu_cmd c) {
    if (!g_mix.used) return;
    const uint64_t pad = g_mix.at % mix_align();   // 存储缓冲的绑定偏移要对齐：往前取整，余数进推送常量
    nvn_gpu_binding b[2]; memset(b, 0, sizeof b);
    b[0].cls = b[1].cls = NVN_GPU_RES_SSBO; b[1].ent = 1;
    b[0].u.b.buf = g_mix.src.buf; b[0].u.b.off = g_mix.src.off; b[0].u.b.len = g_mix.cap + g_mix.cap / 32;
    b[1].u.b.buf = g_mix.dst; b[1].u.b.off = g_mix.at - pad; b[1].u.b.len = pad + g_mix.used;
    const uint32_t job[3] = {(uint32_t)(pad / 4), (uint32_t)(g_mix.cap / 4), (uint32_t)(g_mix.used / 4)};
    if (!g_mix.open) {   // 各块、以及同一次同步里别的上传，写的字互不相交：只在整批前后各排一道
        nvn_gpu_barrier(c, 0);
        nvn_gpu_set_pipe(c, g_mix.pipe);
        g_mix.open = 1;
    }
    nvn_gpu_bind(c, NVN_GPU_SH_CS, b, 2);
    nvn_gpu_push(c, NVN_GPU_SH_CS, 0, job, sizeof job);
    nvn_gpu_dispatch(c, g_mix.pipe, (job[2] + 255) / 256, 1, 1, NULL, 0);
    g_mix.used = 0;
}
int rp_gm_mix_add(nvn_gpu_cmd c, nvn_gpu_buf dst, uint64_t off, const void *data, const uint32_t *bits, uint64_t bytes) {
    if (!mix_open()) return 0;
    uint64_t at = off - g_mix.at;
    if (!g_mix.used || g_mix.dst != dst || off < g_mix.at + g_mix.used || at + bytes > g_mix.cap || at % MIX_ROW) {
        mix_flush(c);
        uint64_t cap = g_mix.cap * 2 < MIX_CAP ? g_mix.cap * 2 : MIX_CAP;   // 从单片起步逐块翻倍：只碎一片时不多占暂存
        if (cap < bytes) cap = bytes;
        cap = (cap + MIX_ROW - 1) / MIX_ROW * MIX_ROW;
        nvn_gpu_err e = {0};
        if (!nvn_gpu_ok(nvn_gpu_arena_alloc(c, cap + cap / 32, mix_align(), &g_mix.src, &e)) || !g_mix.src.cpu) return 0;
        g_mix.dst = dst; g_mix.at = off; g_mix.cap = cap; at = 0;
    }
    uint8_t *const map = g_mix.src.cpu + g_mix.cap;
    const uint64_t row = (g_mix.used + MIX_ROW - 1) / MIX_ROW, first = at / MIX_ROW;
    memcpy(g_mix.src.cpu + at, data, (size_t)bytes);
    if (first > row) memset(map + row * 4, 0, (size_t)(first - row) * 4);   // 两片之间没改过的
    memcpy(map + first * 4, bits, (size_t)((bytes + MIX_ROW - 1) / MIX_ROW) * 4);
    g_mix.used = at + bytes;
    return 1;
}
void rp_gm_mix_end(nvn_gpu_cmd c) {
    mix_flush(c);
    g_mix.cap = 0;
    if (!g_mix.open) return;
    nvn_gpu_barrier(c, 0);
    rp_dirty_all();   // 后端的当前管线换成了计算管线：之后的绘制全部重发（同 shadow_cvt）
    g_mix.open = 0;
}
