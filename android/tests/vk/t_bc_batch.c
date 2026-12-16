// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Step 2D9-A2（debug.s2a.nvk_bc_batch，缺省 1）专项测试：
//   1. 多贴图多 mip（BC1 不透明 / BC1 透明 RGBA / BC3 / BC7）整图全覆盖上传：
//      - 0 次 full_barrier、0 次 vkCmdFillBuffer(VK_WHOLE_SIZE, 0)、管线屏障数从 O(N) 坍缩到 O(1)；
//      - 解码像素（多 mip）与压缩影子回读与 nvk_bc_batch=0 旧路径逐字节一致；
//   2. 局部上传（只传 2-mip 里的 mip 0）：不跳过 vkCmdFillBuffer(0)，未传 mip 1 回读全零；
//      同图不重叠子区域合批 + 同图重叠子区域自动刷新保 WAW 顺序（后写赢）；
//   3. GPU 写源 copy_buf_tex（bc_copy_from_buf）+ bc_readback 往返：0 full_barrier、逐字节一致；
//   4. BC1 快照（不透明 + 透明）整图上传与 GPU 影子源解包链（BC_SRC_GPU_BUF 读前序影子）；
//   5. 批内并行 BC1→ASTC 编码（用 Lavapipe 16 B/texel RGBA32UI 承载）：
//      - 批内 6 片共享同一 ASTC 暂存缓冲的 6 个互不相交偏移，0 次派发间 WAR 屏障；
//      - 同段连续两批复用 c->bc1_astc_scratch，VVL + SyncVal 0 错 0 告警，每块 16 字节与单槽编码逐位一致。
#include <stdbool.h>
#include "nvn_deswizzle.h"
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#include "t_backend_vk.c"
#undef nvn_plat_flag
#undef main

extern void nvn_vk_dbg_bc_batch_stat(uint64_t out[8], int reset);
int bc_batch_fixture_astc_open(void);
void bc_batch_fixture_drain(void);
void bc_batch_fixture_flush(nvn_gpu_cmd c);
int bc_batch_fixture_astc_single(nvn_gpu_cmd c, nvn_gpu_tex t, nvn_gpu_buf src, VkExtent3D ext);
int bc_batch_fixture_astc_enqueue(nvn_gpu_cmd c, nvn_gpu_tex t, nvn_gpu_buf src, uint64_t soff,
                                  uint32_t level, uint32_t layer, VkOffset3D off, VkExtent3D ext);
int bc_batch_fixture_shadow_unwrap(nvn_gpu_cmd c, nvn_gpu_tex src_tex, nvn_gpu_tex dst_tex);
void bc_batch_fixture_mark_astc_carrier(nvn_gpu_cmd c, nvn_gpu_tex t, uint64_t total_bc1_bytes);

static int g_bc_batch_override = -1;
static atomic_int g_bc_batch_dflt = -1;
static int g_bc_time_on = 1;

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_bc_batch")) {
        atomic_store(&g_bc_batch_dflt, dflt);
        return g_bc_batch_override >= 0 ? g_bc_batch_override : dflt;
    }
    if (!strcmp(name, "nvk_bc_upload_time")) return g_bc_time_on;
    // 本夹具按「每张影子独占一个缓冲、清零用 VK_WHOLE_SIZE」数影子清零次数（观测器分不出共享缓冲里切出的区间清零和
    // 别的零填充），所以关影子子分配；子分配 + 批上传（局部上传清零只清本张区间、合并拷贝带本张偏移）由 bc-shadow-sub 夹具测
    if (!strcmp(name, "nvk_bc_shadow_sub")) return 0;
    return backend_fixture_flag(name, dflt);
}

// ---------- Vulkan 拦截观测：屏障计数、full_barrier、整缓冲清零、ASTC 偏移 ----------
static PFN_vkCmdPipelineBarrier g_real_bar;
static PFN_vkCmdFillBuffer g_real_fill;
static PFN_vkUpdateDescriptorSets g_real_upd;

static _Atomic int g_obs_on;
static _Atomic uint32_t g_obs_any_bar;
static _Atomic uint32_t g_obs_full_bar;
static _Atomic uint32_t g_obs_whole_fill;
static _Atomic uint32_t g_obs_c2t_bar;

enum { ASTC_OBS_MAX = 32 };
static pthread_mutex_t g_astc_obs_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_astc_obs_on;
static uint32_t g_astc_obs_n;
static VkDescriptorBufferInfo g_astc_obs_out[ASTC_OBS_MAX];

static void obs_reset(void) {
    bc_batch_fixture_drain();
    atomic_store(&g_obs_any_bar, 0);
    atomic_store(&g_obs_full_bar, 0);
    atomic_store(&g_obs_whole_fill, 0);
    atomic_store(&g_obs_c2t_bar, 0);
    atomic_store(&g_obs_on, 1);
}

static void obs_stop(uint32_t *any, uint32_t *full, uint32_t *wfill, uint32_t *c2t) {
    bc_batch_fixture_drain();
    atomic_store(&g_obs_on, 0);
    if (any) *any = atomic_load(&g_obs_any_bar);
    if (full) *full = atomic_load(&g_obs_full_bar);
    if (wfill) *wfill = atomic_load(&g_obs_whole_fill);
    if (c2t) *c2t = atomic_load(&g_obs_c2t_bar);
}

static void VKAPI_CALL obs_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                                   VkDependencyFlags flags, uint32_t nm, const VkMemoryBarrier *m,
                                   uint32_t nb, const VkBufferMemoryBarrier *b,
                                   uint32_t ni, const VkImageMemoryBarrier *im) {
    if (atomic_load(&g_obs_on)) {
        atomic_fetch_add(&g_obs_any_bar, 1);
        if (src == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT && dst == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT &&
            nm == 1 && (m[0].srcAccessMask & VK_ACCESS_MEMORY_WRITE_BIT) &&
            (m[0].dstAccessMask & VK_ACCESS_MEMORY_READ_BIT)) {
            atomic_fetch_add(&g_obs_full_bar, 1);
        }
        if (src == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT && dst == VK_PIPELINE_STAGE_TRANSFER_BIT) {
            atomic_fetch_add(&g_obs_c2t_bar, 1);
        }
    }
    g_real_bar(cb, src, dst, flags, nm, m, nb, b, ni, im);
}

static void VKAPI_CALL obs_fill(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkDeviceSize sz, uint32_t data) {
    if (atomic_load(&g_obs_on) && sz == VK_WHOLE_SIZE && data == 0) {
        atomic_fetch_add(&g_obs_whole_fill, 1);
    }
    g_real_fill(cb, buf, off, sz, data);
}

static void VKAPI_CALL obs_update(VkDevice d, uint32_t n, const VkWriteDescriptorSet *w,
                                  uint32_t nc, const VkCopyDescriptorSet *c) {
    pthread_mutex_lock(&g_astc_obs_mu);
    if (g_astc_obs_on) {
        for (uint32_t i = 0; i < n; i++) {
            if (w[i].dstBinding == 1 && w[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
                g_astc_obs_n < ASTC_OBS_MAX) {
                g_astc_obs_out[g_astc_obs_n++] = *w[i].pBufferInfo;
            }
        }
    }
    pthread_mutex_unlock(&g_astc_obs_mu);
    g_real_upd(d, n, w, nc, c);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __real_vkGetDeviceProcAddr(VkDevice, const char *);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice d, const char *name) {
    PFN_vkVoidFunction f = __real_vkGetDeviceProcAddr(d, name);
    if (f && !strcmp(name, "vkCmdPipelineBarrier")) {
        if (!g_real_bar) g_real_bar = (PFN_vkCmdPipelineBarrier)f;
        return (PFN_vkVoidFunction)obs_barrier;
    }
    if (f && !strcmp(name, "vkCmdFillBuffer")) {
        if (!g_real_fill) g_real_fill = (PFN_vkCmdFillBuffer)f;
        return (PFN_vkVoidFunction)obs_fill;
    }
    if (f && !strcmp(name, "vkUpdateDescriptorSets")) {
        if (!g_real_upd) g_real_upd = (PFN_vkUpdateDescriptorSets)f;
        return (PFN_vkVoidFunction)obs_update;
    }
    return f;
}

static uint64_t g_serial = 1;
static int submit_wait(nvn_gpu_cmd c, const char *tag) {
    nvn_gpu_err e = {0};
    const uint64_t s = g_serial++;
    nvn_gpu_rc r = nvn_gpu_cmd_commit(c, s, on_done, NULL, &e);
    CHECK(OK(r), "%s commit: %d %s", tag, r.code, e.why);
    if (!OK(r)) return 0;
    r = nvn_gpu_fence_wait(s, S2A_TEST_FENCE_NS, &e);
    CHECK(OK(r), "%s wait: %d %s", tag, r.code, e.why);
    return OK(r);
}

static nvn_gpu_tex make_bc_tex(uint32_t w, uint32_t h, uint32_t levels, uint32_t fmt) {
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D;
    td.d.format = fmt;
    td.d.width = w;
    td.d.height = h;
    td.d.depth = 1;
    td.d.levels = levels;
    td.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD;
    nvn_gpu_tex t = NULL;
    nvn_gpu_err e = {0};
    nvn_gpu_rc r = nvn_gpu_tex_create(&td, &t, &e);
    CHECK(OK(r) && t, "make_bc_tex fmt=%#x %ux%u L=%u: %d %s", fmt, w, h, levels, r.code, e.why);
    return t;
}

static void fill_pattern_blocks(uint8_t *dst, uint32_t blocks, uint32_t bb, const uint8_t *tpl) {
    for (uint32_t i = 0; i < blocks; i++) memcpy(dst + (size_t)i * bb, tpl, bb);
}

// 把 BC 贴图的指定 mip 解码像素读到 RGBA8 缓冲（经 copy_tex → RGBA8 → copy_tex_buf）
static void read_decoded_mip(nvn_gpu_cmd c, nvn_gpu_tex bc, uint32_t level, uint32_t w, uint32_t h,
                             nvn_gpu_tex tmp_rgba, nvn_gpu_buf dst, uint64_t dst_off) {
    NVNcopyRegion reg = {0, 0, 0, (int)w, (int)h, 1};
    nvn_gpu_copy_tex(c, bc, level, 0, &reg, tmp_rgba, 0, 0, &reg);
    nvn_gpu_copy_tex_buf(c, tmp_rgba, 0, 0, &reg, dst, dst_off, (uint64_t)w * 4, (uint64_t)w * h * 4);
}

// 1) 多格式多 mip 整图上传（BC1 不透明 / BC1 透明 / BC3 / BC7）：与 batch=0 逐字节对拍 + 0 full_barrier + 0 整缓冲清零
struct multi_result {
    uint8_t mip0[4][64 * 64 * 4];
    uint8_t mip2[4][16 * 16 * 4];
    uint8_t shadow0[4][16 * 16 * 16];
    uint32_t any_bar, full_bar, whole_fill;
    uint64_t stat[8];
};

static void run_multi_format(int batch_on, struct multi_result *out) {
    memset(out, 0, sizeof *out);
    g_bc_batch_override = batch_on;
    g_serial = 1;
    nvn_gpu_err e = {0};
    if (!open_backend()) { CHECK(0, "open multi batch=%d", batch_on); return; }

    // 4 种代表性格式：BC1 不透明红、BC1 透明黑、BC3 半透绿(0,255,0,128)、BC7 Mode 6 实心紫红
    static const uint32_t fmts[4] = {
        NVN_FORMAT_RGBA_DXT1, NVN_FORMAT_RGBA_DXT1, NVN_FORMAT_RGBA_DXT5, 0x4du /* BC7 UNORM */
    };
    static const uint32_t bbs[4] = {8, 8, 16, 16};
    static const uint8_t blk_bc1_red[8]   = {0x00, 0xF8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t blk_bc1_trans[8] = {0x00, 0x00, 0x00, 0xF8, 0xFF, 0xFF, 0xFF, 0xFF};
    static const uint8_t blk_bc3_grn[16]  = {128, 128, 0, 0, 0, 0, 0, 0, 0xE0, 0x07, 0xE0, 0x07, 0, 0, 0, 0};
    // BC7 Mode 6 (bit6=1, bits0..5=0): 7-bit endpoints + p-bit, all index=0
    static const uint8_t blk_bc7_pat[16]  = {0x40, 0x7F, 0x00, 0x3F, 0x80, 0x7F, 0xC0, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    const uint8_t *tpls[4] = {blk_bc1_red, blk_bc1_trans, blk_bc3_grn, blk_bc7_pat};

    enum { SIDE = 64, LEVELS = 7 };   // 64,32,16,8,4,2,1 → 4 * 7 = 28 slices
    nvn_gpu_tex tex[4];
    for (int i = 0; i < 4; i++) tex[i] = make_bc_tex(SIDE, SIDE, LEVELS, fmts[i]);
    nvn_gpu_tex tmp64 = make_tex(SIDE, SIDE, NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED);
    nvn_gpu_buf rb_pix = make_buf(4 * (SIDE * SIDE * 4 + 16 * 16 * 4), NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rb_sh  = make_buf(4 * (16 * 16 * 16), NVN_GPU_MEM_SHARED, NULL);
    uint8_t *src = malloc(16 * 16 * 16);

    nvn_vk_dbg_bc_batch_stat(NULL, 1);
    nvn_gpu_cmd c = begin_cmd();
    obs_reset();
    for (int i = 0; i < 4; i++) {
        for (uint32_t lv = 0; lv < LEVELS; lv++) {
            uint32_t mw = SIDE >> lv ? SIDE >> lv : 1;
            uint32_t mh = SIDE >> lv ? SIDE >> lv : 1;
            uint32_t bw = (mw + 3) / 4, bh = (mh + 3) / 4;
            uint32_t row = bw * bbs[i], bytes = row * bh;
            fill_pattern_blocks(src, bw * bh, bbs[i], tpls[i]);
            nvn_gpu_tex_upload(c, tex[i], lv, 0, NULL, src, row, bytes);
        }
    }
    bc_batch_fixture_flush(c);
    obs_stop(&out->any_bar, &out->full_bar, &out->whole_fill, NULL);
    nvn_vk_dbg_bc_batch_stat(out->stat, 0);

    // 读回 mip 0、mip 2 解码像素与 mip 0 压缩影子
    uint64_t poff = 0, soff = 0;
    for (int i = 0; i < 4; i++) {
        read_decoded_mip(c, tex[i], 0, SIDE, SIDE, tmp64, rb_pix, poff);
        poff += SIDE * SIDE * 4;
        read_decoded_mip(c, tex[i], 2, 16, 16, tmp64, rb_pix, poff);
        poff += 16 * 16 * 4;
        uint32_t sh_row = (SIDE / 4) * bbs[i], sh_bytes = sh_row * (SIDE / 4);
        nvn_gpu_copy_tex_buf(c, tex[i], 0, 0, NULL, rb_sh, soff, sh_row, sh_bytes);
        soff += 16 * 16 * 16;
    }
    if (submit_wait(c, batch_on ? "multi-batch1" : "multi-batch0")) {
        poff = 0; soff = 0;
        for (int i = 0; i < 4; i++) {
            memcpy(out->mip0[i], buf_cpu(rb_pix) + poff, SIDE * SIDE * 4);
            poff += SIDE * SIDE * 4;
            memcpy(out->mip2[i], buf_cpu(rb_pix) + poff, 16 * 16 * 4);
            poff += 16 * 16 * 4;
            uint32_t sh_bytes = (SIDE / 4) * (SIDE / 4) * bbs[i];
            memcpy(out->shadow0[i], buf_cpu(rb_sh) + soff, sh_bytes);
            soff += 16 * 16 * 16;
        }
    }
    free(src);
    for (int i = 0; i < 4; i++) nvn_gpu_tex_release(tex[i]);
    nvn_gpu_tex_release(tmp64);
    nvn_gpu_buf_release(rb_pix, NULL, NULL);
    nvn_gpu_buf_release(rb_sh, NULL, NULL);
    nvn_gpu_close(S2A_TEST_FENCE_NS, &e);
}

static void test_multi_format_and_default(void) {
    struct multi_result *r0 = calloc(1, sizeof *r0);
    struct multi_result *r1 = calloc(1, sizeof *r1);
    run_multi_format(0, r0);
    run_multi_format(-1, r1);   // -1 = 使用默认开关值，核对默认=1

    CHECK(atomic_load(&g_bc_batch_dflt) == 1, "nvk_bc_batch default must be 1");
    printf("multi batch=0: any_bar=%u full_bar=%u whole_fill=%u\n", r0->any_bar, r0->full_bar, r0->whole_fill);
    printf("multi batch=1: any_bar=%u full_bar=%u whole_fill=%u slices=%llu flushes=%llu skip=%llu fill=%llu\n",
           r1->any_bar, r1->full_bar, r1->whole_fill,
           (unsigned long long)r1->stat[0], (unsigned long long)r1->stat[1],
           (unsigned long long)r1->stat[2], (unsigned long long)r1->stat[3]);

    CHECK(r0->full_bar >= 28, "legacy batch=0 emits per-slice full_barrier (%u)", r0->full_bar);
    CHECK(r0->whole_fill == 4, "legacy batch=0 fills all 4 new shadows (%u)", r0->whole_fill);
    CHECK(r1->full_bar == 0, "batch=1 must emit 0 full_barrier (got %u)", r1->full_bar);
    CHECK(r1->whole_fill == 0, "batch=1 whole-image upload skips shadow fill (got %u)", r1->whole_fill);
    CHECK(r1->any_bar <= 6 && r1->any_bar * 10 < r0->any_bar,
          "batch=1 collapses barriers (got %u vs %u)", r1->any_bar, r0->any_bar);
    CHECK(r1->stat[0] == 28 && r1->stat[1] == 1 && r1->stat[2] == 4 && r1->stat[3] == 0,
          "batch=1 stats slices=28 flushes=1 skip=4 fill=0");

    // 与 batch=0 逐字节对拍 + 核对已知基准像素（红、透明黑、半透绿）
    static const uint8_t want_red[4] = {255, 0, 0, 255};
    static const uint8_t want_tr[4]  = {0, 0, 0, 0};
    static const uint8_t want_grn[4] = {0, 255, 0, 128};
    for (int i = 0; i < 4; i++) {
        CHECK(!memcmp(r0->mip0[i], r1->mip0[i], sizeof r0->mip0[i]), "fmt[%d] mip0 bit-exact vs legacy", i);
        CHECK(!memcmp(r0->mip2[i], r1->mip2[i], sizeof r0->mip2[i]), "fmt[%d] mip2 bit-exact vs legacy", i);
        CHECK(!memcmp(r0->shadow0[i], r1->shadow0[i], sizeof r0->shadow0[i]), "fmt[%d] shadow bit-exact vs legacy", i);
    }
    CHECK(!memcmp(r1->mip0[0], want_red, 4) && !memcmp(r1->mip2[0], want_red, 4), "BC1 opaque red exact");
    CHECK(!memcmp(r1->mip0[1], want_tr, 4)  && !memcmp(r1->mip2[1], want_tr, 4),  "BC1 punch-through alpha=0 exact");
    CHECK(!memcmp(r1->mip0[2], want_grn, 4) && !memcmp(r1->mip2[2], want_grn, 4), "BC3 RGBA(0,255,0,128) exact");
    free(r0);
    free(r1);
}

// 2) 局部上传（不得跳清零）+ 同图不重叠合批 + 同图重叠自动刷新（WAW 后写赢）
static void test_partial_and_overlap(void) {
    g_bc_batch_override = 1;
    g_serial = 1;
    nvn_gpu_err e = {0};
    if (!open_backend()) { CHECK(0, "open partial"); return; }

    static const uint8_t blk_red[8]  = {0x00, 0xF8, 0x00, 0x00, 0, 0, 0, 0};
    static const uint8_t blk_grn[8]  = {0xE0, 0x07, 0x00, 0x00, 0, 0, 0, 0};
    static const uint8_t blk_blu[8]  = {0x1F, 0x00, 0x00, 0x00, 0, 0, 0, 0};
    static const uint8_t blk_bc3[16] = {200, 200, 0, 0, 0, 0, 0, 0, 0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0};
    static const uint8_t want_red[4] = {255, 0, 0, 255};
    static const uint8_t want_grn[4] = {0, 255, 0, 255};
    static const uint8_t want_blu[4] = {0, 0, 255, 255};

    // 2a) 局部上传：2-mip 16x16 BC3 只上传 mip 0 → 影子必须清零，mip 1 回读全 0
    nvn_gpu_tex partial = make_bc_tex(16, 16, 2, NVN_FORMAT_RGBA_DXT5);
    nvn_gpu_buf rb_m1 = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
    memset(buf_cpu(rb_m1), 0xA5, 64);
    uint8_t src_m0[4 * 4 * 16];
    fill_pattern_blocks(src_m0, 16, 16, blk_bc3);

    nvn_vk_dbg_bc_batch_stat(NULL, 1);
    nvn_gpu_cmd c = begin_cmd();
    obs_reset();
    nvn_gpu_tex_upload(c, partial, 0, 0, NULL, src_m0, 4 * 16, sizeof src_m0);
    bc_batch_fixture_flush(c);
    uint32_t full_bar = 0, wfill = 0;
    obs_stop(NULL, &full_bar, &wfill, NULL);
    uint64_t st[8]; nvn_vk_dbg_bc_batch_stat(st, 0);
    CHECK(full_bar == 0, "partial upload emits 0 full_barrier");
    CHECK(wfill >= 1 && st[3] >= 1 && st[2] == 0,
          "partial upload MUST zero-fill shadow (wfill=%u fill=%llu skip=%llu)",
          wfill, (unsigned long long)st[3], (unsigned long long)st[2]);
    // 回读未上传的 mip 1（8x8 = 2x2 块 = 64 字节），必全 0
    nvn_gpu_copy_tex_buf(c, partial, 1, 0, NULL, rb_m1, 0, 2 * 16, 64);
    if (submit_wait(c, "partial-shadow")) {
        int nonzero = 0;
        for (int k = 0; k < 64; k++) if (buf_cpu(rb_m1)[k] != 0) nonzero++;
        CHECK(nonzero == 0, "partial upload unread mip1 shadow is all zero (nonzero=%d)", nonzero);
    }

    // 2b) 同图不重叠 + 重叠子区域：先 (0,0) 红 + (4,0) 绿（合批），再 (0,0) 蓝（触发重叠刷新，后写赢）
    nvn_gpu_tex sub = make_bc_tex(8, 8, 1, NVN_FORMAT_RGBA_DXT1);
    nvn_gpu_tex tmp8 = make_tex(8, 8, NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED);
    nvn_gpu_buf rb_sub = make_buf(8 * 8 * 4 + 32, NVN_GPU_MEM_SHARED, NULL);
    NVNcopyRegion r00 = {0, 0, 0, 4, 4, 1}, r40 = {4, 0, 0, 4, 4, 1};

    nvn_vk_dbg_bc_batch_stat(NULL, 1);
    c = begin_cmd();
    nvn_gpu_tex_upload(c, sub, 0, 0, &r00, blk_red, 8, 8);
    nvn_gpu_tex_upload(c, sub, 0, 0, &r40, blk_grn, 8, 8);
    nvn_gpu_tex_upload(c, sub, 0, 0, &r00, blk_blu, 8, 8);   // 与 r00 重叠 → 自动刷新
    bc_batch_fixture_flush(c);
    nvn_vk_dbg_bc_batch_stat(st, 0);
    CHECK(st[7] >= 1 && st[1] >= 2, "overlap auto-flush triggered (overlap=%llu flushes=%llu)",
          (unsigned long long)st[7], (unsigned long long)st[1]);
    read_decoded_mip(c, sub, 0, 8, 8, tmp8, rb_sub, 0);
    nvn_gpu_copy_tex_buf(c, sub, 0, 0, &r00, rb_sub, 8 * 8 * 4, 8, 8);
    if (submit_wait(c, "sub-overlap")) {
        const uint8_t *px = buf_cpu(rb_sub);
        // (0,0) 必须是蓝（后写赢），(4,0) 必须是绿
        CHECK(!memcmp(px + (0 * 8 + 0) * 4, want_blu, 4) && !memcmp(px + (3 * 8 + 3) * 4, want_blu, 4),
              "overlap (0,0) second write blue wins");
        CHECK(!memcmp(px + (0 * 8 + 4) * 4, want_grn, 4) && !memcmp(px + (3 * 8 + 7) * 4, want_grn, 4),
              "disjoint (4,0) green intact");
        CHECK(!memcmp(px + 8 * 8 * 4, blk_blu, 8), "overlap shadow (0,0) is blue");
        (void)want_red;
    }

    nvn_gpu_tex_release(partial);
    nvn_gpu_tex_release(sub);
    nvn_gpu_tex_release(tmp8);
    nvn_gpu_buf_release(rb_m1, NULL, NULL);
    nvn_gpu_buf_release(rb_sub, NULL, NULL);
    nvn_gpu_close(S2A_TEST_FENCE_NS, &e);
}

// 3) GPU 写源 copy_buf_tex (bc_copy_from_buf) + bc_readback + BC1 快照 + 影子解包源依赖
static void test_gpu_src_and_snapshot(void) {
    g_bc_batch_override = 1;
    g_serial = 1;
    nvn_gpu_err e = {0};
    if (!open_backend()) { CHECK(0, "open gpu_src"); return; }

    static const uint8_t blk_bc3_a[16] = {240, 240, 0, 0, 0, 0, 0, 0, 0x1F, 0x00, 0x1F, 0x00, 0, 0, 0, 0}; // (0,0,255,240)
    static const uint8_t want_a[4] = {0, 0, 255, 240};

    nvn_gpu_tex src = make_bc_tex(16, 16, 3, NVN_FORMAT_RGBA_DXT5);
    nvn_gpu_tex dst = make_bc_tex(16, 16, 3, NVN_FORMAT_RGBA_DXT5);
    nvn_gpu_tex tmp16 = make_tex(16, 16, NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED);
    nvn_gpu_buf xfer = make_buf(512, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf rb = make_buf(16 * 16 * 4 + 8 * 8 * 4 + 4 * 4 * 4 + 256, NVN_GPU_MEM_SHARED, NULL);

    uint8_t raw[16 * 16];
    fill_pattern_blocks(raw, 16, 16, blk_bc3_a);
    nvn_gpu_cmd c = begin_cmd();
    nvn_gpu_tex_upload(c, src, 0, 0, NULL, raw, 4 * 16, 4 * 4 * 16);
    nvn_gpu_tex_upload(c, src, 1, 0, NULL, raw, 2 * 16, 2 * 2 * 16);
    nvn_gpu_tex_upload(c, src, 2, 0, NULL, raw, 1 * 16, 1 * 1 * 16);
    // 回读全部 3 级到 GPU 缓冲 xfer（同一段内）
    nvn_gpu_copy_tex_buf(c, src, 0, 0, NULL, xfer, 0,   4 * 16, 4 * 4 * 16);
    nvn_gpu_copy_tex_buf(c, src, 1, 0, NULL, xfer, 256, 2 * 16, 2 * 2 * 16);
    nvn_gpu_copy_tex_buf(c, src, 2, 0, NULL, xfer, 320, 1 * 16, 1 * 1 * 16);

    // 经 copy_buf_tex (bc_copy_from_buf) 整图灌进 dst，验证 0 full_barrier + 跳过影清零
    nvn_vk_dbg_bc_batch_stat(NULL, 1);
    obs_reset();
    nvn_gpu_copy_buf_tex(c, xfer, 0,   4 * 16, 4 * 4 * 16, dst, 0, 0, NULL);
    nvn_gpu_copy_buf_tex(c, xfer, 256, 2 * 16, 2 * 2 * 16, dst, 1, 0, NULL);
    nvn_gpu_copy_buf_tex(c, xfer, 320, 1 * 16, 1 * 1 * 16, dst, 2, 0, NULL);
    bc_batch_fixture_flush(c);
    uint32_t full_bar = 0, wfill = 0;
    obs_stop(NULL, &full_bar, &wfill, NULL);
    uint64_t st[8]; nvn_vk_dbg_bc_batch_stat(st, 0);
    CHECK(full_bar == 0 && wfill == 0, "bc_copy_from_buf batch: 0 full_barrier & 0 whole_fill (full=%u fill=%u)", full_bar, wfill);
    CHECK(st[2] == 1 && st[3] == 0, "bc_copy_from_buf full-image skipped shadow fill");

    read_decoded_mip(c, dst, 0, 16, 16, tmp16, rb, 0);
    read_decoded_mip(c, dst, 1, 8, 8, tmp16, rb, 16 * 16 * 4);
    read_decoded_mip(c, dst, 2, 4, 4, tmp16, rb, 16 * 16 * 4 + 8 * 8 * 4);
    nvn_gpu_copy_tex_buf(c, dst, 0, 0, NULL, rb, 16 * 16 * 4 + 8 * 8 * 4 + 4 * 4 * 4, 4 * 16, 4 * 4 * 16);
    if (submit_wait(c, "gpu-src-roundtrip")) {
        const uint8_t *p = buf_cpu(rb);
        CHECK(!memcmp(p, want_a, 4) && !memcmp(p + (15 * 16 + 15) * 4, want_a, 4), "copy_buf_tex mip0 exact");
        CHECK(!memcmp(p + 16 * 16 * 4, want_a, 4), "copy_buf_tex mip1 exact");
        CHECK(!memcmp(p + 16 * 16 * 4 + 8 * 8 * 4, want_a, 4), "copy_buf_tex mip2 exact");
        CHECK(!memcmp(p + 16 * 16 * 4 + 8 * 8 * 4 + 4 * 4 * 4, raw, 256), "copy_buf_tex shadow exact");
    }

    // 3b) 同批内影子解包依赖（src1 刚入批，立即把 src1->bc_sbuf 当 GPU 源解包到 dst1 → 自动先刷 src1 再解包）
    static const uint8_t blk_bc1_grn[8] = {0xE0, 0x07, 0x00, 0x00, 0, 0, 0, 0};
    static const uint8_t want_grn[4] = {0, 255, 0, 255};
    nvn_gpu_tex s1 = make_bc_tex(16, 16, 2, NVN_FORMAT_RGBA_DXT1);
    nvn_gpu_tex d1 = make_bc_tex(16, 16, 2, NVN_FORMAT_RGBA_DXT1);
    uint8_t raw1[4 * 4 * 8];
    fill_pattern_blocks(raw1, 16, 8, blk_bc1_grn);
    nvn_vk_dbg_bc_batch_stat(NULL, 1);
    c = begin_cmd();
    nvn_gpu_tex_upload(c, s1, 0, 0, NULL, raw1, 4 * 8, 4 * 4 * 8);
    nvn_gpu_tex_upload(c, s1, 1, 0, NULL, raw1, 2 * 8, 2 * 2 * 8);
    CHECK(bc_batch_fixture_shadow_unwrap(c, s1, d1), "shadow unwrap enqueued");
    bc_batch_fixture_flush(c);
    nvn_vk_dbg_bc_batch_stat(st, 0);
    CHECK(st[7] >= 1 && st[2] == 2, "shadow unwrap triggered dep flush and skipped both shadow fills");
    read_decoded_mip(c, d1, 0, 16, 16, tmp16, rb, 0);
    read_decoded_mip(c, d1, 1, 8, 8, tmp16, rb, 16 * 16 * 4);
    if (submit_wait(c, "shadow-unwrap")) {
        CHECK(!memcmp(buf_cpu(rb), want_grn, 4) && !memcmp(buf_cpu(rb) + 16 * 16 * 4, want_grn, 4),
              "shadow unwrap mip0+mip1 green exact");
    }

    // 3c) BC1 快照（不透明 + 透明）整图上传
    nvn_gpu_tex snap_t = make_bc_tex(16, 16, 3, NVN_FORMAT_RGBA_DXT1);
    nvn_texdesc sd = {0};
    sd.target = NVN_TEXTURE_TARGET_2D;
    sd.format = NVN_FORMAT_RGBA_DXT1;
    sd.width = 16; sd.height = 16; sd.depth = 1; sd.levels = 3;
    nvn_texlayout sl = {0};
    nvn_tex_layout(&sd, &sl);
    uint8_t *swz = calloc(1, (size_t)sl.size);
    static const uint8_t blk_bc1_tr[8] = {0x00, 0x00, 0x00, 0xF8, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t lin[16 * 8];
    fill_pattern_blocks(lin, 16, 8, blk_bc1_tr);
    for (uint32_t lv = 0; lv < 3; lv++) {
        uint32_t mw = 16 >> lv;
        nvn_swizzle(&sd, lv, 0, lin, (size_t)(mw / 4) * 8, swz);
    }
    nvn_gpu_tex repl = NULL;
    uint64_t pbytes = 0;
    nvn_vk_dbg_bc_batch_stat(NULL, 1);
    c = begin_cmd();
    obs_reset();
    int sres = nvn_gpu_tex_bc1_snapshot(c, snap_t, swz, sl.size, 777, &repl, &pbytes);
    bc_batch_fixture_flush(c);
    obs_stop(NULL, &full_bar, &wfill, NULL);
    nvn_vk_dbg_bc_batch_stat(st, 0);
    CHECK(sres == 1 && full_bar == 0 && wfill == 0 && st[2] == 1,
          "BC1 snapshot batched: sres=%d full=%u wfill=%u skip=%llu",
          sres, full_bar, wfill, (unsigned long long)st[2]);
    nvn_gpu_tex use_snap = repl ? repl : snap_t;
    read_decoded_mip(c, use_snap, 0, 16, 16, tmp16, rb, 0);
    if (submit_wait(c, "bc1-snapshot")) {
        static const uint8_t zero4[4] = {0, 0, 0, 0};
        CHECK(!memcmp(buf_cpu(rb), zero4, 4), "BC1 transparent snapshot decoded alpha=0 exact");
    }
    free(swz);
    if (repl) nvn_gpu_tex_release(repl);
    nvn_gpu_tex_release(snap_t);
    nvn_gpu_tex_release(s1);
    nvn_gpu_tex_release(d1);
    nvn_gpu_tex_release(src);
    nvn_gpu_tex_release(dst);
    nvn_gpu_tex_release(tmp16);
    nvn_gpu_buf_release(xfer, NULL, NULL);
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_close(S2A_TEST_FENCE_NS, &e);
}

// 4) 批内并行 BC1→ASTC 编码：6 片批 1 + 4 片批 2（同段复用 c->bc1_astc_scratch），逐块 16B 对拍 + 0 full_barrier + 独立偏移
static void test_astc_batched_waves(void) {
    g_bc_batch_override = 1;
    g_serial = 1;
    nvn_gpu_err e = {0};
    if (!open_backend()) { CHECK(0, "open astc batch"); return; }
    CHECK(bc_batch_fixture_astc_open(), "bc1_astc_open");

    // 6 组不同的不透明 BC1 块（16B/texel RGBA32UI 承载 4x4 块 = 16 块/片）
    enum { NB1 = 6, NB2 = 4, SIDE = 4, BLKS = SIDE * SIDE };
    nvn_gpu_buf src_buf = make_buf((NB1 + NB2) * 256, NVN_GPU_MEM_SHARED, NULL);
    for (int i = 0; i < NB1 + NB2; i++) {
        uint8_t *p = buf_cpu(src_buf) + (size_t)i * 256;
        for (int b = 0; b < BLKS; b++) {
            uint16_t c0 = (uint16_t)(0x8000u | ((uint32_t)(i * 19 + b * 7 + 5) & 0x7FFFu));
            uint16_t c1 = (uint16_t)((c0 - 1u) & 0x7FFFu);   // c0 > c1 → 必不透明
            uint32_t sel = 0x12345678u ^ ((uint32_t)i * 0x11111111u) ^ ((uint32_t)b * 0x01020304u);
            uint32_t w[2] = {(uint32_t)c0 | ((uint32_t)c1 << 16), sel};
            memcpy(p + b * 8, w, 8);
        }
    }

    // 先用原单槽 bc1_astc_encode 跑出 10 份参考真值
    uint8_t ref[NB1 + NB2][BLKS * 16];
    nvn_gpu_tex ref_tex = make_tex(SIDE, SIDE, NVN_FORMAT_RGBA32UI, NVN_GPU_TEX_SAMPLED);
    nvn_gpu_buf ref_rb = make_buf(BLKS * 16, NVN_GPU_MEM_SHARED, NULL);
    for (int i = 0; i < NB1 + NB2; i++) {
        nvn_gpu_buf one = make_buf(BLKS * 8, NVN_GPU_MEM_SHARED, NULL);
        memcpy(buf_cpu(one), buf_cpu(src_buf) + (size_t)i * 256, BLKS * 8);
        nvn_gpu_cmd c = begin_cmd();
        CHECK(bc_batch_fixture_astc_single(c, ref_tex, one, (VkExtent3D){SIDE, SIDE, 1}), "ref astc single %d", i);
        nvn_gpu_copy_tex_buf(c, ref_tex, 0, 0, NULL, ref_rb, 0, SIDE * 16, BLKS * 16);
        if (submit_wait(c, "ref-astc")) memcpy(ref[i], buf_cpu(ref_rb), BLKS * 16);
        nvn_gpu_buf_release(one, NULL, NULL);
    }

    // 同段跑两批：批 1 含 6 张承载图并行编码；批 2 含 4 张承载图复用同一 c->bc1_astc_scratch
    nvn_gpu_tex dst[NB1 + NB2];
    for (int i = 0; i < NB1 + NB2; i++) dst[i] = make_tex(SIDE, SIDE, NVN_FORMAT_RGBA32UI, NVN_GPU_TEX_SAMPLED);
    nvn_gpu_buf rb = make_buf((NB1 + NB2) * BLKS * 16, NVN_GPU_MEM_SHARED, NULL);

    nvn_vk_dbg_bc_batch_stat(NULL, 1);
    nvn_gpu_cmd c = begin_cmd();
    for (int i = 0; i < NB1 + NB2; i++) bc_batch_fixture_mark_astc_carrier(c, dst[i], BLKS * 8);

    // 批 1（6 片）
    pthread_mutex_lock(&g_astc_obs_mu);
    g_astc_obs_n = 0; g_astc_obs_on = 1;
    pthread_mutex_unlock(&g_astc_obs_mu);
    obs_reset();
    for (int i = 0; i < NB1; i++) {
        CHECK(bc_batch_fixture_astc_enqueue(c, dst[i], src_buf, (uint64_t)i * 256,
                                            0, 0, (VkOffset3D){0}, (VkExtent3D){SIDE, SIDE, 1}), "astc b1 %d", i);
    }
    bc_batch_fixture_flush(c);
    uint32_t any1 = 0, full1 = 0, wfill1 = 0, c2t1 = 0;
    obs_stop(&any1, &full1, &wfill1, &c2t1);
    pthread_mutex_lock(&g_astc_obs_mu);
    g_astc_obs_on = 0;
    const uint32_t n_obs = g_astc_obs_n;
    VkDescriptorBufferInfo obs_out[ASTC_OBS_MAX];
    memcpy(obs_out, g_astc_obs_out, sizeof obs_out);
    pthread_mutex_unlock(&g_astc_obs_mu);

    printf("astc batch1 (6 slices): any_bar=%u full_bar=%u wfill=%u c2t_bar=%u obs_desc=%u\n",
           any1, full1, wfill1, c2t1, n_obs);
    CHECK(full1 == 0 && wfill1 == 0, "ASTC batch1: 0 full_barrier & 0 whole_fill");
    CHECK(c2t1 == 1, "ASTC batch1: single COMPUTE->TRANSFER barrier across all 6 dispatches (got %u)", c2t1);
    CHECK(n_obs == NB1, "ASTC batch1 updated %u output descriptors (got %u)", (unsigned)NB1, n_obs);
    if (n_obs == NB1) {
        int same_buf = 1, disjoint = 1;
        for (uint32_t i = 0; i < n_obs; i++) {
            if (obs_out[i].buffer != obs_out[0].buffer) same_buf = 0;
            for (uint32_t j = i + 1; j < n_obs; j++) {
                uint64_t a0 = obs_out[i].offset, a1 = a0 + obs_out[i].range;
                uint64_t b0 = obs_out[j].offset, b1 = b0 + obs_out[j].range;
                if (a0 < b1 && b0 < a1) disjoint = 0;
            }
        }
        CHECK(same_buf && disjoint, "ASTC batch1 shares 1 scratch buffer with 6 strictly disjoint offsets");
    }

    // 批 2（4 片，同段复用 c->bc1_astc_scratch，验证 SyncVal 无 WAR/WAW 告警）
    obs_reset();
    for (int i = 0; i < NB2; i++) {
        CHECK(bc_batch_fixture_astc_enqueue(c, dst[NB1 + i], src_buf, (uint64_t)(NB1 + i) * 256,
                                            0, 0, (VkOffset3D){0}, (VkExtent3D){SIDE, SIDE, 1}), "astc b2 %d", i);
    }
    bc_batch_fixture_flush(c);
    uint32_t full2 = 0, wfill2 = 0, c2t2 = 0;
    obs_stop(NULL, &full2, &wfill2, &c2t2);
    CHECK(full2 == 0 && wfill2 == 0 && c2t2 == 1, "ASTC batch2 reuse: 0 full, 0 whole_fill, 1 c2t");

    for (int i = 0; i < NB1 + NB2; i++) {
        nvn_gpu_copy_tex_buf(c, dst[i], 0, 0, NULL, rb, (uint64_t)i * BLKS * 16, SIDE * 16, BLKS * 16);
    }
    if (submit_wait(c, "astc-batched-2waves")) {
        for (int i = 0; i < NB1 + NB2; i++) {
            CHECK(!memcmp(buf_cpu(rb) + (size_t)i * BLKS * 16, ref[i], BLKS * 16),
                  "ASTC batched slice %d bit-identical to single-slot encode", i);
        }
    }
    uint64_t st[8]; nvn_vk_dbg_bc_batch_stat(st, 0);
    CHECK(st[4] == NB1 + NB2 && st[2] == NB1 + NB2,
          "ASTC batched stats: astc_batched=%llu shadow_skip=%llu",
          (unsigned long long)st[4], (unsigned long long)st[2]);

    for (int i = 0; i < NB1 + NB2; i++) nvn_gpu_tex_release(dst[i]);
    nvn_gpu_tex_release(ref_tex);
    nvn_gpu_buf_release(ref_rb, NULL, NULL);
    nvn_gpu_buf_release(src_buf, NULL, NULL);
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_close(S2A_TEST_FENCE_NS, &e);
}

int main(void) {
    char why[256];
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "BC batch fixture device: %s\n", why);
        return 2;
    }
    printf("device: %s ASTC_LDR=%u bc_decode_mask=%#x\n",
           g_dev.properties.deviceName, g_dev.core_features.textureCompressionASTC_LDR, g_dev.bc_decode_mask);
    CHECK(g_dev.bc_decode_mask == 0xffffu, "S2A_VK_BC_DECODE=force must enable all 16 BC decode bits (got %#x)",
          g_dev.bc_decode_mask);
    g_desc.host_device = &g_dev;
    g_desc.app_label = "bc-batch";
    test_multi_format_and_default();
    test_partial_and_overlap();
    test_gpu_src_and_snapshot();
    test_astc_batched_waves();
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "BC batch fixture device destroy");
    printf("BC batch failures=%d\n", g_fail);
    printf("%s t_bc_batch：%s\n", g_fail ? "✗" : "✓", g_fail ? "有不通" : "全过");
    return g_fail != 0;
}
