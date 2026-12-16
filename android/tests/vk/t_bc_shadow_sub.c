// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// BC 压缩影子 16 MiB 共享缓冲子分配器（debug.s2a.nvk_bc_shadow_sub，缺省 1）专项测试：
//   1. 子分配收敛与上限：64 张 <=4 MiB BC1/BC3/BC7 贴图共享单个 16 MiB slab（sub_hits=64, real_allocs=1, ded=0），
//      所有区间 256B 对齐且两两不相交；1 张 >4 MiB（8 MiB）大 BC7 贴图走独占（ded=1, bc_sblk=NULL, bc_soff=0）；
//   2. 相邻双切片哨兵隔离（A / B / C 紧邻同一 16 MiB slab）：
//      - 释放 B（GPU 围栏后）再建 B2 复用 B 区间，仅局部上传 B2 的 4×4 块触发 vkCmdFillBuffer(B2.off, flen, 0)；
//      - 验证 A 哨兵(0xA5) 与 C 哨兵(0xC3) 100% 未被清零，B2 写入块精确且未写区为 0x00（不残留旧 B 的 0x5A）；
//      - 验证相邻新图 D 经 bc_readback 触发清零同样不伤 A/B2/C；
//      - 验证同 slab 内 E -> F 的 shadow_unwrap（srcBuffer == dstBuffer 不重叠区间拷贝）逐字节精确且 SyncVal 0 错；
//   3. GPU 退役安全与释放复用：16 张贴图录制完立即 release（未 commit 前），验证 freed_slices 不增加（cmd_ref 保护）；
//      commit + wait 后全部 16 份归还，重建 16 张同尺寸贴图 0 次新 slab 分配；
//   4. 开关回退：nvk_bc_shadow_sub=0 时每张独占（sub_hits=0, ded=4）且回读逐字节精确。
#include <stdbool.h>
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#include "t_backend_vk.c"
#undef nvn_plat_flag
#undef main

extern void nvn_vk_dbg_bc_shadow_sub_stat(uint64_t out[6], int reset);
void bc_shsub_fixture_probe(nvn_gpu_tex t, VkBuffer *buf, VkDeviceSize *off, VkDeviceSize *len, int *is_sub);
int bc_shsub_fixture_unwrap(nvn_gpu_cmd c, nvn_gpu_tex src_tex, nvn_gpu_tex dst_tex);
void bc_shsub_fixture_drain(void);

static int g_sub_override = -1;
static atomic_int g_sub_dflt = -1;

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_bc_shadow_sub")) {
        atomic_store(&g_sub_dflt, dflt);
        return g_sub_override >= 0 ? g_sub_override : dflt;
    }
    return backend_fixture_flag(name, dflt);
}

static uint64_t g_sig;

static int submit_wait(nvn_gpu_cmd c) {
    nvn_gpu_err e = {0};
    const uint64_t sig = ++g_sig;
    nvn_gpu_rc r = nvn_gpu_cmd_commit(c, sig, on_done, NULL, &e);
    CHECK(OK(r), "commit sig=%llu: %s", (unsigned long long)sig, e.why);
    if (!OK(r)) return 0;
    r = nvn_gpu_fence_wait(sig, S2A_TEST_FENCE_NS, &e);
    CHECK(OK(r), "wait sig=%llu: %s", (unsigned long long)sig, e.why);
    bc_shsub_fixture_drain();
    return OK(r);
}

static nvn_gpu_tex mk_bc_tex(uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels) {
    nvn_gpu_tex_desc d;
    memset(&d, 0, sizeof d);
    d.d.target = NVN_TEXTURE_TARGET_2D;
    d.d.format = (int)fmt;
    d.d.width = w;
    d.d.height = h;
    d.d.depth = 1;
    d.d.levels = levels;
    d.usage = NVN_GPU_TEX_SAMPLED;
    nvn_gpu_tex t = NULL;
    nvn_gpu_err e = {0};
    nvn_gpu_rc r = nvn_gpu_tex_create(&d, &t, &e);
    CHECK(OK(r) && t, "tex_create %#x %ux%u lv=%u: %s", fmt, w, h, levels, e.why);
    return t;
}

static void fill_pattern(uint8_t *dst, size_t n, uint8_t tag, uint32_t seed) {
    for (size_t i = 0; i < n; i++) {
        dst[i] = (uint8_t)((tag ^ ((i * 37u + seed * 13u) & 0xffu)) | 1u); // 非零哨兵字节
    }
}

static size_t bc_mip_bytes(uint32_t w, uint32_t h, uint32_t lvl, uint32_t bb, uint64_t *row_out) {
    uint32_t mw = w >> lvl; if (!mw) mw = 1;
    uint32_t mh = h >> lvl; if (!mh) mh = 1;
    uint64_t bw = (mw + 3u) / 4u, bh = (mh + 3u) / 4u;
    if (row_out) *row_out = bw * bb;
    return (size_t)(bw * bb * bh);
}

static void upload_all_mips(nvn_gpu_cmd c, nvn_gpu_tex t, uint32_t w, uint32_t h, uint32_t levels,
                            uint32_t bb, uint8_t tag, uint32_t seed) {
    for (uint32_t l = 0; l < levels; l++) {
        uint64_t row = 0;
        const size_t bytes = bc_mip_bytes(w, h, l, bb, &row);
        uint8_t *buf = malloc(bytes);
        CHECK(buf != NULL, "alloc upload buf");
        if (!buf) return;
        fill_pattern(buf, bytes, tag, seed + l * 17u);
        nvn_gpu_tex_upload(c, t, l, 0, NULL, buf, row, bytes);
        free(buf);
    }
}

static void readback_check_mip(nvn_gpu_tex t, uint32_t w, uint32_t h, uint32_t lvl, uint32_t bb,
                               const uint8_t *expect, const char *label) {
    uint64_t row = 0;
    const size_t bytes = bc_mip_bytes(w, h, lvl, bb, &row);
    nvn_gpu_err e = {0};
    nvn_gpu_buf rb = NULL;
    CHECK(OK(nvn_gpu_buf_create(bytes, NVN_GPU_MEM_SHARED, NULL, &rb, &e)) && rb, "rb buf %s: %s", label, e.why);
    if (!rb) return;
    memset(nvn_gpu_buf_cpu(rb), 0xEE, bytes);
    nvn_gpu_cmd c = begin_cmd();
    if (c) {
        nvn_gpu_copy_tex_buf(c, t, lvl, 0, NULL, rb, 0, row, bytes);
        submit_wait(c);
        const uint8_t *got = nvn_gpu_buf_cpu(rb);
        int diff = 0;
        size_t first_bad = 0;
        for (size_t i = 0; i < bytes; i++) {
            if (got[i] != expect[i]) {
                if (!diff) first_bad = i;
                diff++;
            }
        }
        CHECK(diff == 0, "%s mip=%u readback mismatch: %d/%zu bytes (first @%zu got=0x%02x exp=0x%02x)",
              label, lvl, diff, bytes, first_bad, got[first_bad], expect[first_bad]);
    }
    nvn_gpu_buf_release(rb, NULL, NULL);
}

static void verify_all_mips_pattern(nvn_gpu_tex t, uint32_t w, uint32_t h, uint32_t levels,
                                    uint32_t bb, uint8_t tag, uint32_t seed, const char *label) {
    for (uint32_t l = 0; l < levels; l++) {
        const size_t bytes = bc_mip_bytes(w, h, l, bb, NULL);
        uint8_t *exp = malloc(bytes);
        if (!exp) return;
        fill_pattern(exp, bytes, tag, seed + l * 17u);
        readback_check_mip(t, w, h, l, bb, exp, label);
        free(exp);
    }
}

static void test_scaling_and_large_dedicated(void) {
    enum { N = 64 };
    nvn_gpu_tex ts[N];
    VkBuffer bufs[N];
    VkDeviceSize offs[N], lens[N];
    int is_sub[N];
    uint64_t st[6] = {0};
    nvn_vk_dbg_bc_shadow_sub_stat(NULL, 1);

    nvn_gpu_cmd c = begin_cmd();
    for (int i = 0; i < N; i++) {
        const uint32_t fmt = (i % 3 == 0) ? NVN_FORMAT_BPTC_UNORM :
                             (i % 3 == 1) ? NVN_FORMAT_RGBA_DXT5 : NVN_FORMAT_RGBA_DXT1;
        const uint32_t bb = (fmt == NVN_FORMAT_RGBA_DXT1) ? 8u : 16u;
        const uint32_t dim = (i & 1) ? 64u : 32u;
        ts[i] = mk_bc_tex(fmt, dim, dim, 3);
        upload_all_mips(c, ts[i], dim, dim, 3, bb, (uint8_t)(0x21 + i), (uint32_t)i);
        bc_shsub_fixture_probe(ts[i], &bufs[i], &offs[i], &lens[i], &is_sub[i]);
    }
    submit_wait(c);

    nvn_vk_dbg_bc_shadow_sub_stat(st, 0);
    printf("scaling: sub_hits=%llu real_allocs=%llu ded=%llu freed=%llu live_slabs=%llu\n",
           (unsigned long long)st[0], (unsigned long long)st[1], (unsigned long long)st[2],
           (unsigned long long)st[3], (unsigned long long)st[4]);
    CHECK(st[0] == N, "expected %d suballoc hits, got %llu", N, (unsigned long long)st[0]);
    CHECK(st[1] == 1, "64 small BC textures must fit in 1x16MiB slab (real_allocs=%llu)", (unsigned long long)st[1]);
    CHECK(st[2] == 0, "expected 0 dedicated allocs for <=4MiB BC textures (got %llu)", (unsigned long long)st[2]);
    CHECK(st[4] == 1, "expected 1 live slab (got %llu)", (unsigned long long)st[4]);

    for (int i = 0; i < N; i++) {
        CHECK(is_sub[i] == 1 && bufs[i] == bufs[0], "tex %d must share slab VkBuffer", i);
        CHECK((offs[i] & 255u) == 0 && lens[i] > 0, "tex %d offset %llu not 256B aligned", i, (unsigned long long)offs[i]);
        for (int j = i + 1; j < N; j++) {
            const int overlap = offs[i] < offs[j] + lens[j] && offs[j] < offs[i] + lens[i];
            CHECK(!overlap, "slab ranges [%d] and [%d] overlap!", i, j);
        }
    }

    // Spot-check readback on first, middle, last textures.
    verify_all_mips_pattern(ts[0], 32, 32, 3, 16, 0x21, 0, "scale[0]");
    verify_all_mips_pattern(ts[31], 64, 64, 3, 16, (uint8_t)(0x21 + 31), 31, "scale[31]");
    verify_all_mips_pattern(ts[63], 64, 64, 3, 16, (uint8_t)(0x21 + 63), 63, "scale[63]");

    // >4 MiB BC7 texture (4096x2048 mip0 = 8 MiB) must bypass suballoc and use dedicated VkBuffer.
    nvn_gpu_tex big = mk_bc_tex(NVN_FORMAT_BPTC_UNORM, 4096, 2048, 1);
    nvn_gpu_cmd cbig = begin_cmd();
    uint8_t block16[16];
    fill_pattern(block16, sizeof block16, 0x77, 9);
    NVNcopyRegion r1 = {0, 0, 0, 4, 4, 1};
    nvn_gpu_tex_upload(cbig, big, 0, 0, &r1, block16, 16, 16);
    VkBuffer big_buf = VK_NULL_HANDLE;
    VkDeviceSize big_off = 999, big_len = 0;
    int big_sub = 1;
    bc_shsub_fixture_probe(big, &big_buf, &big_off, &big_len, &big_sub);
    submit_wait(cbig);
    nvn_vk_dbg_bc_shadow_sub_stat(st, 0);
    CHECK(big_sub == 0 && big_off == 0 && big_buf != bufs[0], "8MiB shadow must be dedicated");
    CHECK(st[2] == 1, "expected dedicated_allocs=1 after 8MiB shadow (got %llu)", (unsigned long long)st[2]);

    nvn_gpu_tex_release(big);
    for (int i = 0; i < N; i++) nvn_gpu_tex_release(ts[i]);
}

static void test_adjacent_sentinels_and_reuse(void) {
    // Allocate A, B, C contiguously in the shared 16 MiB slab.
    nvn_gpu_tex a = mk_bc_tex(NVN_FORMAT_BPTC_UNORM, 32, 32, 3);
    nvn_gpu_tex b = mk_bc_tex(NVN_FORMAT_BPTC_UNORM, 32, 32, 3);
    nvn_gpu_tex c_tex = mk_bc_tex(NVN_FORMAT_BPTC_UNORM, 32, 32, 3);
    nvn_gpu_cmd cmd = begin_cmd();
    upload_all_mips(cmd, a, 32, 32, 3, 16, 0xA5, 100);
    upload_all_mips(cmd, b, 32, 32, 3, 16, 0x5A, 200);
    upload_all_mips(cmd, c_tex, 32, 32, 3, 16, 0xC3, 300);
    submit_wait(cmd);

    VkBuffer ba, bb, bc;
    VkDeviceSize oa, ob, oc, la, lb, lc;
    int sa, sb, sc;
    bc_shsub_fixture_probe(a, &ba, &oa, &la, &sa);
    bc_shsub_fixture_probe(b, &bb, &ob, &lb, &sb);
    bc_shsub_fixture_probe(c_tex, &bc, &oc, &lc, &sc);
    printf("adjacent: A=%llu+%llu B=%llu+%llu C=%llu+%llu\n",
           (unsigned long long)oa, (unsigned long long)la,
           (unsigned long long)ob, (unsigned long long)lb,
           (unsigned long long)oc, (unsigned long long)lc);
    CHECK(sa && sb && sc && ba == bb && bb == bc, "A/B/C must share same slab");
    CHECK(oa + la == ob && ob + lb == oc, "A/B/C must be contiguous in slab");

    verify_all_mips_pattern(a, 32, 32, 3, 16, 0xA5, 100, "A-init");
    verify_all_mips_pattern(b, 32, 32, 3, 16, 0x5A, 200, "B-init");
    verify_all_mips_pattern(c_tex, 32, 32, 3, 16, 0xC3, 300, "C-init");

    // 2a) Release B (GPU idle after submit_wait), allocate B2 -> must reuse B's exact [ob, ob+lb) slot.
    uint64_t st0[6] = {0}, st1[6] = {0};
    nvn_vk_dbg_bc_shadow_sub_stat(st0, 0);
    nvn_gpu_tex_release(b);
    nvn_vk_dbg_bc_shadow_sub_stat(st1, 0);
    CHECK(st1[3] == st0[3] + 1, "releasing idle B must return slice immediately (freed %llu->%llu)",
          (unsigned long long)st0[3], (unsigned long long)st1[3]);

    nvn_gpu_tex b2 = mk_bc_tex(NVN_FORMAT_BPTC_UNORM, 32, 32, 3);
    cmd = begin_cmd();
    // Partial upload: only one 4x4 block of mip 0 -> triggers Wave 0 vkCmdFillBuffer(B2.off, flen, 0)!
    uint8_t blk[16];
    fill_pattern(blk, sizeof blk, 0x69, 444);
    NVNcopyRegion r_part = {0, 0, 0, 4, 4, 1};
    nvn_gpu_tex_upload(cmd, b2, 0, 0, &r_part, blk, 16, 16);
    submit_wait(cmd);

    VkBuffer bb2;
    VkDeviceSize ob2, lb2;
    int sb2;
    bc_shsub_fixture_probe(b2, &bb2, &ob2, &lb2, &sb2);
    CHECK(sb2 && bb2 == ba && ob2 == ob && lb2 == lb,
          "B2 must reuse B's exact slot (got off=%llu vs B off=%llu)",
          (unsigned long long)ob2, (unsigned long long)ob);

    // Crucial sentinel check: A and C MUST still hold 100% intact 0xA5 / 0xC3 (not zeroed by B2's fill)!
    verify_all_mips_pattern(a, 32, 32, 3, 16, 0xA5, 100, "A-after-B2-partial-fill");
    verify_all_mips_pattern(c_tex, 32, 32, 3, 16, 0xC3, 300, "C-after-B2-partial-fill");
    // And B2 must have blk at [0..15] and 0x00 everywhere else (NOT stale 0x5A from B)!
    {
        const size_t m0 = bc_mip_bytes(32, 32, 0, 16, NULL);
        uint8_t *exp0 = calloc(1, m0);
        memcpy(exp0, blk, 16);
        readback_check_mip(b2, 32, 32, 0, 16, exp0, "B2-mip0-partial");
        free(exp0);
        const size_t m1 = bc_mip_bytes(32, 32, 1, 16, NULL);
        uint8_t *z1 = calloc(1, m1);
        readback_check_mip(b2, 32, 32, 1, 16, z1, "B2-mip1-zero");
        free(z1);
    }

    // 2b) Fresh adjacent texture D read back without upload -> defer_zero=0 vkCmdFillBuffer(D.off, flen, 0)
    nvn_gpu_tex d_tex = mk_bc_tex(NVN_FORMAT_BPTC_UNORM, 32, 32, 3);
    {
        const size_t m0 = bc_mip_bytes(32, 32, 0, 16, NULL);
        uint8_t *z0 = calloc(1, m0);
        readback_check_mip(d_tex, 32, 32, 0, 16, z0, "D-fresh-zero");
        free(z0);
    }
    verify_all_mips_pattern(a, 32, 32, 3, 16, 0xA5, 100, "A-after-D-defer0-fill");
    verify_all_mips_pattern(c_tex, 32, 32, 3, 16, 0xC3, 300, "C-after-D-defer0-fill");

    // 2c) Same-slab shadow unwrap (srcBuffer == dstBuffer, disjoint offsets)
    nvn_gpu_tex e_tex = mk_bc_tex(NVN_FORMAT_RGBA_DXT1, 32, 32, 3);
    nvn_gpu_tex f_tex = mk_bc_tex(NVN_FORMAT_RGBA_DXT1, 32, 32, 3);
    cmd = begin_cmd();
    upload_all_mips(cmd, e_tex, 32, 32, 3, 8, 0xE1, 500);
    submit_wait(cmd);
    cmd = begin_cmd();
    CHECK(bc_shsub_fixture_unwrap(cmd, e_tex, f_tex), "same-slab shadow unwrap failed");
    submit_wait(cmd);
    VkBuffer be, bf; VkDeviceSize oe, of, le, lf; int se, sf;
    bc_shsub_fixture_probe(e_tex, &be, &oe, &le, &se);
    bc_shsub_fixture_probe(f_tex, &bf, &of, &lf, &sf);
    CHECK(se && sf && be == bf && oe != of, "E and F must share slab at disjoint offsets");
    verify_all_mips_pattern(e_tex, 32, 32, 3, 8, 0xE1, 500, "E-after-unwrap");
    verify_all_mips_pattern(f_tex, 32, 32, 3, 8, 0xE1, 500, "F-after-unwrap");

    nvn_gpu_tex_release(a);
    nvn_gpu_tex_release(b2);
    nvn_gpu_tex_release(c_tex);
    nvn_gpu_tex_release(d_tex);
    nvn_gpu_tex_release(e_tex);
    nvn_gpu_tex_release(f_tex);
}

static void test_retirement_safety_and_recycle(void) {
    enum { K = 16 };
    nvn_gpu_tex ts[K];
    nvn_gpu_cmd cmd = begin_cmd();
    for (int i = 0; i < K; i++) {
        ts[i] = mk_bc_tex(NVN_FORMAT_BPTC_UNORM, 64, 64, 3);
        upload_all_mips(cmd, ts[i], 64, 64, 3, 16, (uint8_t)(0x40 + i), (uint32_t)(700 + i));
    }
    uint64_t before_rel[6] = {0}, after_rel[6] = {0}, after_wait[6] = {0};
    nvn_vk_dbg_bc_shadow_sub_stat(before_rel, 0);
    // Release BEFORE commit: cmd_ref must keep all K slices pinned until GPU fence retires!
    for (int i = 0; i < K; i++) nvn_gpu_tex_release(ts[i]);
    nvn_vk_dbg_bc_shadow_sub_stat(after_rel, 0);
    CHECK(after_rel[3] == before_rel[3], "must NOT free slab slices while cmd is still live (freed %llu->%llu)",
          (unsigned long long)before_rel[3], (unsigned long long)after_rel[3]);
    submit_wait(cmd);
    nvn_vk_dbg_bc_shadow_sub_stat(after_wait, 0);
    CHECK(after_wait[3] == before_rel[3] + K, "all %d slices must return after GPU retire (freed %llu->%llu)",
          K, (unsigned long long)before_rel[3], (unsigned long long)after_wait[3]);

    // Re-allocate K same-size textures -> 0 new slab allocations!
    const uint64_t reals0 = after_wait[1];
    cmd = begin_cmd();
    for (int i = 0; i < K; i++) {
        ts[i] = mk_bc_tex(NVN_FORMAT_BPTC_UNORM, 64, 64, 3);
        upload_all_mips(cmd, ts[i], 64, 64, 3, 16, (uint8_t)(0x80 + i), (uint32_t)(900 + i));
    }
    submit_wait(cmd);
    uint64_t after_reuse[6] = {0};
    nvn_vk_dbg_bc_shadow_sub_stat(after_reuse, 0);
    CHECK(after_reuse[1] == reals0, "recycling %d slices must not allocate new slabs (reals %llu->%llu)",
          K, (unsigned long long)reals0, (unsigned long long)after_reuse[1]);
    verify_all_mips_pattern(ts[0], 64, 64, 3, 16, 0x80, 900, "recycle[0]");
    verify_all_mips_pattern(ts[K - 1], 64, 64, 3, 16, (uint8_t)(0x80 + K - 1), 900 + K - 1, "recycle[last]");
    for (int i = 0; i < K; i++) nvn_gpu_tex_release(ts[i]);
}

static void test_fallback_off(void) {
    nvn_gpu_err e = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &e)), "close before off: %s", e.why);
    g_sub_override = 0;
    CHECK(open_backend(), "reopen with nvk_bc_shadow_sub=0");
    nvn_vk_dbg_bc_shadow_sub_stat(NULL, 1);

    nvn_gpu_tex ts[4];
    nvn_gpu_cmd cmd = begin_cmd();
    for (int i = 0; i < 4; i++) {
        ts[i] = mk_bc_tex(NVN_FORMAT_BPTC_UNORM, 32, 32, 2);
        upload_all_mips(cmd, ts[i], 32, 32, 2, 16, (uint8_t)(0x11 + i), (uint32_t)(1000 + i));
    }
    submit_wait(cmd);
    uint64_t st[6] = {0};
    nvn_vk_dbg_bc_shadow_sub_stat(st, 0);
    CHECK(st[0] == 0 && st[1] == 0 && st[2] == 4,
          "nvk_bc_shadow_sub=0 must use dedicated buffers (hits=%llu reals=%llu ded=%llu)",
          (unsigned long long)st[0], (unsigned long long)st[1], (unsigned long long)st[2]);
    verify_all_mips_pattern(ts[0], 32, 32, 2, 16, 0x11, 1000, "off[0]");
    verify_all_mips_pattern(ts[3], 32, 32, 2, 16, 0x14, 1003, "off[3]");
    for (int i = 0; i < 4; i++) nvn_gpu_tex_release(ts[i]);
    g_sub_override = -1;
}

int main(void) {
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why) != 0) {
        fprintf(stderr, "create Vulkan device: %s\n", why);
        return 2;
    }
    printf("device: %s (%s) bc_decode_mask=0x%x\n", g_dev.properties.deviceName, g_dev.driver_name, g_dev.bc_decode_mask);
    CHECK(g_dev.bc_decode_mask == 0xffffu, "S2A_VK_BC_DECODE=force required");
    g_desc.host_device = &g_dev;
    g_desc.app_label = "bc-shadow-sub";
    if (!open_backend()) return 2;
    CHECK(atomic_load(&g_sub_dflt) == 1, "nvk_bc_shadow_sub default must be 1 (got %d)", atomic_load(&g_sub_dflt));

    test_scaling_and_large_dedicated();
    test_adjacent_sentinels_and_reuse();
    test_retirement_safety_and_recycle();
    test_fallback_off();

    nvn_gpu_err e = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &e)), "close: %s", e.why);
    s2a_vk_device_destroy(&g_dev, 1);
    printf("BC shadow-sub failures=%d\n", g_fail);
    printf("%s t_bc_shadow_sub：%s\n", g_fail ? "✗" : "✓", g_fail ? "有不通" : "全过");
    return g_fail ? 1 : 0;
}
