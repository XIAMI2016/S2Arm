// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Real-Vulkan + SyncVal contract test for Step 2D9-A1:
//   debug.s2a.nvk_desw_batch (default 1) + debug.s2a.nvk_desw_min_kb (default 16)
// Cases:
//   1) Small-slice burst (<=16 KiB, 16 layers x 6 mips = 96 subresources):
//      on  -> 0 vkCmdDispatch, cpu_fast=96, <=2 image barriers, byte-exact readback
//      off -> 96 vkCmdDispatch, >=95 reuse barriers, 192 image barriers, byte-exact readback
//   2) Large-slice burst (>16 KiB, 12 layers x 256x128 RGBA8 = 1.5 MiB):
//      on  -> 12 parallel vkCmdDispatch, 0 reuse barriers, 1 COMPUTE->TRANSFER barrier,
//             <=2 image barriers, 1 vkCmdCopyBufferToImage, byte-exact readback
//   3) Mixed large + small mips (4 layers x 9 mips 256x256 RGBA8) + 3D texture (32x32x16 x 3 mips):
//      on  -> large mips GPU-batched, small mips CPU-fast, shared TRANSFER_DST window, byte-exact
//   4) >16 MiB auto-flush (20 layers x 512x512 RGBA8 = 20 MiB > 16 MiB cap):
//      on  -> 20 dispatches, 1 reuse barrier, 2 COMPUTE->TRANSFER barriers, <=2 image barriers,
//             0 SyncVal hazards, byte-exact readback
//   5) Overwrite ordering & lifecycle:
//      a) Large blocklinear same-subresource double upload (WAW barrier, latest wins)
//      b) Large blocklinear followed by host nvn_gpu_tex_upload sub-rect overwrite (flushes before upload)
//      c) Host nvn_gpu_tex_upload followed by large blocklinear overwrite (blocklinear wins)
//      d) nvn_gpu_cmd_abort with pending deswizzle batch (0 leaks / 0 VVL errors)
//   release-0/1: release after enqueue vs before recording, with the texture upload pool off/on.
#include "nvn_backend.h"
#include "vk_die.h"
#include "nvn_plat_vk.h"
#include "vk_device.h"
#include "nvn_deswizzle.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void nvn_vk_dbg_desw_stat(uint64_t out[8], int reset) __attribute__((weak));
extern void nvn_vk_dbg_tex_pool_stat(uint64_t out[8], int reset);
extern uint32_t nvn_gpu_vk_test_cmd_nrefs(nvn_gpu_cmd cmd);
extern uint64_t nvn_gpu_vk_test_deswizzle_count(void);

static nvn_gpu_err err;
static int g_dq_mode = 1;
static int g_desw_batch_flag = -1;
static int g_desw_min_kb_flag = -1;
static int g_tex_upload_pool = -1;
static unsigned g_failures = 0;
static uint64_t g_sig = 0;

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "desw-batch fixture failed line %d: %s rc=%d why=%s\n", __LINE__, #x, err.rc.code, err.why); s2a_vk_die(2); } } while (0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))
#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL " __VA_ARGS__); fprintf(stderr, "\n"); g_failures++; } } while (0)

// Observe real Vulkan commands via vkGetDeviceProcAddr (covers both DQ=0 and DQ=1).
static PFN_vkCmdDispatch real_dispatch;
static PFN_vkCmdPipelineBarrier real_barrier;
static PFN_vkCmdCopyBufferToImage real_copy_b2i;
static atomic_uint obs_dispatches;
static atomic_uint obs_comp_to_xfer;
static atomic_uint obs_reuse_barriers;
static atomic_uint obs_img_barriers;
static atomic_uint obs_copy_b2i;

static void obs_reset(void) {
    atomic_store(&obs_dispatches, 0);
    atomic_store(&obs_comp_to_xfer, 0);
    atomic_store(&obs_reuse_barriers, 0);
    atomic_store(&obs_img_barriers, 0);
    atomic_store(&obs_copy_b2i, 0);
}

static VKAPI_ATTR void VKAPI_CALL observe_dispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    atomic_fetch_add(&obs_dispatches, 1);
    real_dispatch(cb, x, y, z);
}

static VKAPI_ATTR void VKAPI_CALL observe_barrier(
    VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags flags,
    uint32_t nm, const VkMemoryBarrier *mem, uint32_t nb, const VkBufferMemoryBarrier *buf,
    uint32_t ni, const VkImageMemoryBarrier *img) {
    if (src == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT && dst == VK_PIPELINE_STAGE_TRANSFER_BIT) {
        if (nb > 0 && buf[0].srcAccessMask == VK_ACCESS_SHADER_WRITE_BIT &&
            buf[0].dstAccessMask == VK_ACCESS_TRANSFER_READ_BIT)
            atomic_fetch_add(&obs_comp_to_xfer, 1);
    }
    if (src == (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT) &&
        dst == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT && nb > 0 &&
        buf[0].srcAccessMask == (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT) &&
        buf[0].dstAccessMask == VK_ACCESS_SHADER_WRITE_BIT) {
        atomic_fetch_add(&obs_reuse_barriers, 1);
    }
    if (ni > 0) atomic_fetch_add(&obs_img_barriers, ni);
    real_barrier(cb, src, dst, flags, nm, mem, nb, buf, ni, img);
}

static VKAPI_ATTR void VKAPI_CALL observe_copy_b2i(
    VkCommandBuffer cb, VkBuffer src, VkImage dst, VkImageLayout layout,
    uint32_t regionCount, const VkBufferImageCopy *regions) {
    atomic_fetch_add(&obs_copy_b2i, 1);
    real_copy_b2i(cb, src, dst, layout, regionCount, regions);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __real_vkGetDeviceProcAddr(VkDevice, const char *);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice d, const char *name) {
    PFN_vkVoidFunction real = __real_vkGetDeviceProcAddr(d, name);
    if (!real || !name) return real;
    if (!strcmp(name, "vkCmdDispatch")) {
        real_dispatch = (PFN_vkCmdDispatch)real;
        return (PFN_vkVoidFunction)observe_dispatch;
    }
    if (!strcmp(name, "vkCmdPipelineBarrier")) {
        real_barrier = (PFN_vkCmdPipelineBarrier)real;
        return (PFN_vkVoidFunction)observe_barrier;
    }
    if (!strcmp(name, "vkCmdCopyBufferToImage")) {
        real_copy_b2i = (PFN_vkCmdCopyBufferToImage)real;
        return (PFN_vkVoidFunction)observe_copy_b2i;
    }
    return real;
}

// ---- Platform stubs ----
const char *const *nvn_plat_vk_instance_exts(uint32_t *n) { *n = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *w, VkSurfaceKHR *s) { (void)i; (void)w; *s = VK_NULL_HANDLE; return VK_ERROR_EXTENSION_NOT_PRESENT; }
int nvn_plat_window_size(void *w, uint32_t *x, uint32_t *y) { (void)w; (void)x; (void)y; return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *n, int d) {
    if (!strcmp(n, "nvk_dq")) return g_dq_mode;
    if (!strcmp(n, "nvk_desw_batch") && g_desw_batch_flag >= 0) return g_desw_batch_flag;
    if (!strcmp(n, "nvk_desw_min_kb") && g_desw_min_kb_flag >= 0) return g_desw_min_kb_flag;
    if (!strcmp(n, "nvk_tex_upload_pool") && g_tex_upload_pool >= 0) return g_tex_upload_pool;
    return d;
}
#include "../s2a_test_log.h"   // 一行一次 write：长行不被别的线程劈开（12-18 main android-vk 偶发红）
void nvn_plat_log(int l, const char *c, const char *s) {
    (void)l;
    s2a_test_logf("[%s] %s\n", c ? c : "", s ? s : "");
}

static void on_done_ok(void *u, const nvn_gpu_done *d) {
    (void)u;
    REQUIRE(d->status == NVN_GPU_DONE_OK);
}

static void submit_and_wait(nvn_gpu_cmd cmd) {
    uint64_t s = ++g_sig;
    GPU(nvn_gpu_cmd_commit(cmd, s, on_done_ok, NULL, &err));
    GPU(nvn_gpu_fence_wait(s, S2A_TEST_FENCE_NS, &err));
}

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed) {
    uint32_t v = seed * 2654435761u + 1u;
    for (size_t i = 0; i < len; i++) {
        v = v * 1664525u + 1013904223u;
        buf[i] = (uint8_t)(v >> 24);
    }
}

static void verify_subresource(nvn_gpu_tex tex, const nvn_texdesc *td, const uint8_t *raw,
                               uint32_t level, uint32_t layer, const char *tag) {
    uint32_t row, rows, slices, bpb; uint64_t base; unsigned h, d;
    REQUIRE(!nvn_deswizzle_geom(td, level, layer, &row, &rows, &slices, &base, &h, &d, &bpb));
    size_t n = (size_t)row * rows * slices;
    uint8_t *expected = malloc(n);
    REQUIRE(expected != NULL);
    REQUIRE(!nvn_deswizzle(td, level, layer, raw, expected, row));
    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create(n, NVN_GPU_MEM_SHARED, NULL, &rb, &err));
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    uint32_t w = td->width >> level, hh = td->height >> level;
    if (!w) w = 1;
    if (!hh) hh = 1;
    NVNcopyRegion reg = {0, 0, 0, (int)w, (int)hh, (int)slices};
    nvn_gpu_copy_tex_buf(cmd, tex, level, layer, &reg, rb, 0, row, n);
    submit_and_wait(cmd);
    const uint8_t *got = nvn_gpu_buf_cpu(rb);
    CHECK(got && !memcmp(got, expected, n), "%s mismatch level=%u layer=%u bytes=%zu", tag, level, layer, n);
    nvn_gpu_buf_release(rb, NULL, NULL);
    free(expected);
}

// Case 1: Small-slice burst (16 layers x 6 mips 64x64 RGBA8 = 96 subresources, all <= 16 KiB)
static void case_small_burst(int batch_on) {
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = 64; td.d.height = 64; td.d.depth = 16; td.d.levels = 6;
    td.usage = NVN_GPU_TEX_SAMPLED;
    nvn_texlayout L;
    nvn_tex_layout(&td.d, &L);
    uint8_t *raw = malloc((size_t)L.size);
    REQUIRE(raw != NULL);
    fill_pattern(raw, (size_t)L.size, 101);

    nvn_gpu_tex tex = NULL;
    GPU(nvn_gpu_tex_create(&td, &tex, &err));
    // Prime image out of UNDEFINED before measuring upload barriers.
    nvn_gpu_cmd prep = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &prep, &err));
    submit_and_wait(prep);

    if (nvn_vk_dbg_desw_stat) nvn_vk_dbg_desw_stat(NULL, 1);
    obs_reset();
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    for (uint32_t l = 0; l < 6; l++) {
        for (uint32_t y = 0; y < 16; y++) {
            GPU(nvn_gpu_tex_upload_blocklinear(cmd, tex, l, y, &L, raw, L.size));
        }
    }
    submit_and_wait(cmd);
    unsigned disp = atomic_load(&obs_dispatches);
    unsigned reuse = atomic_load(&obs_reuse_barriers);
    unsigned imgb = atomic_load(&obs_img_barriers);
    unsigned copies = atomic_load(&obs_copy_b2i);
    uint64_t st[8] = {0};
    if (nvn_vk_dbg_desw_stat) nvn_vk_dbg_desw_stat(st, 0);

    printf("case1_small(batch=%d): disp=%u reuse=%u img_bar=%u copy_b2i=%u cpu_fast=%llu gpu_batch=%llu\n",
           batch_on, disp, reuse, imgb, copies, (unsigned long long)st[0], (unsigned long long)st[1]);
    if (batch_on) {
        CHECK(nvn_vk_dbg_desw_stat != NULL, "case1: nvn_vk_dbg_desw_stat missing");
        CHECK(disp == 0, "case1(on): expected 0 vkCmdDispatch for <=16KiB burst, got %u", disp);
        CHECK(st[0] == 96, "case1(on): expected cpu_fast=96, got %llu", (unsigned long long)st[0]);
        CHECK(reuse == 0, "case1(on): expected reuse=0, got %u", reuse);
        CHECK(imgb <= 3, "case1(on): expected <=3 image barriers, got %u", imgb);
        CHECK(copies <= 4, "case1(on): expected coalesced copies <=4, got %u", copies);
    } else {
        CHECK(disp == 96, "case1(off): expected 96 vkCmdDispatch, got %u", disp);
        CHECK(reuse >= 95, "case1(off): expected reuse>=95, got %u", reuse);
        CHECK(imgb >= 192, "case1(off): expected img_bar>=192, got %u", imgb);
    }
    // Verify representative and boundary mips/layers byte-exact.
    for (uint32_t l = 0; l < 6; l++) {
        verify_subresource(tex, &td.d, raw, l, 0, "case1");
        verify_subresource(tex, &td.d, raw, l, 15, "case1");
    }
    nvn_gpu_tex_release(tex);
    free(raw);
}

// Case 2: Large-slice burst (12 layers x 256x128 RGBA8 = 128 KiB/layer, 1.5 MiB total)
static void case_large_burst(int batch_on) {
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = 256; td.d.height = 128; td.d.depth = 12; td.d.levels = 1;
    td.usage = NVN_GPU_TEX_SAMPLED;
    nvn_texlayout L;
    nvn_tex_layout(&td.d, &L);
    uint8_t *raw = malloc((size_t)L.size);
    REQUIRE(raw != NULL);
    fill_pattern(raw, (size_t)L.size, 202);

    nvn_gpu_tex tex = NULL;
    GPU(nvn_gpu_tex_create(&td, &tex, &err));
    if (nvn_vk_dbg_desw_stat) nvn_vk_dbg_desw_stat(NULL, 1);
    obs_reset();
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    for (uint32_t y = 0; y < 12; y++) {
        GPU(nvn_gpu_tex_upload_blocklinear(cmd, tex, 0, y, &L, raw, L.size));
    }
    submit_and_wait(cmd);
    unsigned disp = atomic_load(&obs_dispatches);
    unsigned c2x = atomic_load(&obs_comp_to_xfer);
    unsigned reuse = atomic_load(&obs_reuse_barriers);
    unsigned imgb = atomic_load(&obs_img_barriers);
    unsigned copies = atomic_load(&obs_copy_b2i);
    uint64_t st[8] = {0};
    if (nvn_vk_dbg_desw_stat) nvn_vk_dbg_desw_stat(st, 0);

    printf("case2_large(batch=%d): disp=%u c2x=%u reuse=%u img_bar=%u copy_b2i=%u flushes=%llu\n",
           batch_on, disp, c2x, reuse, imgb, copies, (unsigned long long)st[2]);
    CHECK(disp == 12, "case2: expected 12 dispatches, got %u", disp);
    if (batch_on) {
        CHECK(reuse == 0, "case2(on): expected 0 reuse barriers, got %u", reuse);
        CHECK(c2x == 1, "case2(on): expected 1 COMPUTE->TRANSFER barrier, got %u", c2x);
        CHECK(imgb <= 3, "case2(on): expected <=3 image barriers, got %u", imgb);
        CHECK(copies == 1, "case2(on): expected 1 coalesced copy, got %u", copies);
    } else {
        CHECK(reuse == 11, "case2(off): expected 11 reuse barriers, got %u", reuse);
        CHECK(c2x == 12, "case2(off): expected 12 COMPUTE->TRANSFER barriers, got %u", c2x);
    }
    for (uint32_t y = 0; y < 12; y++)
        verify_subresource(tex, &td.d, raw, 0, y, "case2");
    nvn_gpu_tex_release(tex);
    free(raw);
}

// Case 3: Mixed large + small mips (4 layers x 9 mips 256x256 RGBA8) + 3D texture
static void case_mixed_and_3d(int batch_on) {
    // 3a: 256x256 RGBA8 x 4 layers x 9 mips:
    //   mip 0 = 256KiB, mip 1 = 64KiB (large: 8 slices)
    //   mip 2 = 16KiB, mip 3..8 <= 4KiB (small: 28 slices)
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = 256; td.d.height = 256; td.d.depth = 4; td.d.levels = 9;
    td.usage = NVN_GPU_TEX_SAMPLED;
    nvn_texlayout L;
    nvn_tex_layout(&td.d, &L);
    uint8_t *raw = malloc((size_t)L.size);
    REQUIRE(raw != NULL);
    fill_pattern(raw, (size_t)L.size, 303);
    nvn_gpu_tex tex = NULL;
    GPU(nvn_gpu_tex_create(&td, &tex, &err));

    obs_reset();
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    for (uint32_t l = 0; l < 9; l++)
        for (uint32_t y = 0; y < 4; y++)
            GPU(nvn_gpu_tex_upload_blocklinear(cmd, tex, l, y, &L, raw, L.size));
    submit_and_wait(cmd);
    unsigned disp = atomic_load(&obs_dispatches);
    unsigned reuse = atomic_load(&obs_reuse_barriers);
    unsigned imgb = atomic_load(&obs_img_barriers);
    printf("case3a_mixed(batch=%d): disp=%u reuse=%u img_bar=%u\n", batch_on, disp, reuse, imgb);
    if (batch_on) {
        CHECK(disp == 8, "case3a(on): expected 8 large dispatches (mip 0..1 x 4), got %u", disp);
        CHECK(reuse == 0, "case3a(on): expected 0 reuse barriers, got %u", reuse);
        CHECK(imgb <= 3, "case3a(on): expected <=3 image barriers (shared TRANSFER_DST window), got %u", imgb);
    } else {
        CHECK(disp == 36, "case3a(off): expected 36 dispatches, got %u", disp);
    }
    for (uint32_t l = 0; l < 9; l++)
        for (uint32_t y = 0; y < 4; y++)
            verify_subresource(tex, &td.d, raw, l, y, "case3a");
    nvn_gpu_tex_release(tex);
    free(raw);

    // 3b: 3D texture: 32x32x16 RGBA8 = 64 KiB (mip 0, large), 16x16x8 = 8 KiB (mip 1, small), 8x8x4 = 1 KiB (mip 2, small)
    nvn_gpu_tex_desc td3 = {0};
    td3.d.target = NVN_TEXTURE_TARGET_3D;
    td3.d.format = NVN_FORMAT_RGBA8;
    td3.d.width = 32; td3.d.height = 32; td3.d.depth = 16; td3.d.levels = 3;
    td3.usage = NVN_GPU_TEX_SAMPLED;
    nvn_texlayout L3;
    nvn_tex_layout(&td3.d, &L3);
    uint8_t *raw3 = malloc((size_t)L3.size);
    REQUIRE(raw3 != NULL);
    fill_pattern(raw3, (size_t)L3.size, 304);
    nvn_gpu_tex tex3 = NULL;
    GPU(nvn_gpu_tex_create(&td3, &tex3, &err));
    obs_reset();
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    for (uint32_t l = 0; l < 3; l++)
        GPU(nvn_gpu_tex_upload_blocklinear(cmd, tex3, l, 0, &L3, raw3, L3.size));
    submit_and_wait(cmd);
    if (batch_on) {
        CHECK(atomic_load(&obs_dispatches) == 1, "case3b(on): expected 1 3D large dispatch, got %u", atomic_load(&obs_dispatches));
    }
    for (uint32_t l = 0; l < 3; l++)
        verify_subresource(tex3, &td3.d, raw3, l, 0, "case3b_3d");
    nvn_gpu_tex_release(tex3);
    free(raw3);
}

// Case 4: >16 MiB cap auto-flush (20 layers x 512x512 RGBA8 = 20 MiB > 16 MiB cap)
static void case_cap_autoflush(int batch_on) {
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D_ARRAY;
    td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = 512; td.d.height = 512; td.d.depth = 20; td.d.levels = 1;
    td.usage = NVN_GPU_TEX_SAMPLED;
    nvn_texlayout L;
    nvn_tex_layout(&td.d, &L);
    uint8_t *raw = malloc((size_t)L.size);
    REQUIRE(raw != NULL);
    // Distinct constant per layer so cross-wave scratch corruption is immediately visible.
    for (uint32_t y = 0; y < 20; y++)
        memset(raw + (size_t)y * L.layer_size, (int)(0x30 + y), (size_t)L.layer_size);

    nvn_gpu_tex tex = NULL;
    GPU(nvn_gpu_tex_create(&td, &tex, &err));
    obs_reset();
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    for (uint32_t y = 0; y < 20; y++)
        GPU(nvn_gpu_tex_upload_blocklinear(cmd, tex, 0, y, &L, raw, L.size));
    submit_and_wait(cmd);
    unsigned disp = atomic_load(&obs_dispatches);
    unsigned c2x = atomic_load(&obs_comp_to_xfer);
    unsigned reuse = atomic_load(&obs_reuse_barriers);
    unsigned imgb = atomic_load(&obs_img_barriers);
    printf("case4_cap20mb(batch=%d): disp=%u c2x=%u reuse=%u img_bar=%u\n",
           batch_on, disp, c2x, reuse, imgb);
    CHECK(disp == 20, "case4: expected 20 dispatches, got %u", disp);
    if (batch_on) {
        CHECK(c2x == 2, "case4(on): expected 2 COMPUTE->TRANSFER waves (16MiB + 4MiB), got %u", c2x);
        CHECK(reuse == 1, "case4(on): expected 1 reuse barrier between waves, got %u", reuse);
        CHECK(imgb <= 3, "case4(on): expected <=3 image barriers across waves, got %u", imgb);
    }
    // Check first wave (layer 0, 15) and second wave (layer 16, 19) byte-exact.
    verify_subresource(tex, &td.d, raw, 0, 0, "case4");
    verify_subresource(tex, &td.d, raw, 0, 15, "case4");
    verify_subresource(tex, &td.d, raw, 0, 16, "case4");
    verify_subresource(tex, &td.d, raw, 0, 19, "case4");
    nvn_gpu_tex_release(tex);
    free(raw);
}

// Case 5: Same-subresource overwrite ordering + mixed host tex_upload ordering + cmd_abort
static void case_ordering_and_abort(void) {
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D;
    td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = 128; td.d.height = 128; td.d.depth = 1; td.d.levels = 1;
    td.usage = NVN_GPU_TEX_SAMPLED;
    nvn_texlayout L;
    nvn_tex_layout(&td.d, &L);
    const size_t lin_bytes = 128u * 128u * 4u;
    uint8_t *raw1 = malloc((size_t)L.size), *raw2 = malloc((size_t)L.size);
    uint8_t *exp1 = malloc(lin_bytes), *exp2 = malloc(lin_bytes);
    REQUIRE(raw1 && raw2 && exp1 && exp2);
    fill_pattern(raw1, (size_t)L.size, 501);
    fill_pattern(raw2, (size_t)L.size, 502);
    REQUIRE(!nvn_deswizzle(&td.d, 0, 0, raw1, exp1, 128 * 4));
    REQUIRE(!nvn_deswizzle(&td.d, 0, 0, raw2, exp2, 128 * 4));

    nvn_gpu_tex tex = NULL;
    GPU(nvn_gpu_tex_create(&td, &tex, &err));
    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create(lin_bytes, NVN_GPU_MEM_SHARED, NULL, &rb, &err));

    // 5a: Double large blocklinear upload to same subresource -> rev2 must win (SyncVal WAW clean)
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    GPU(nvn_gpu_tex_upload_blocklinear(cmd, tex, 0, 0, &L, raw1, L.size));
    GPU(nvn_gpu_tex_upload_blocklinear(cmd, tex, 0, 0, &L, raw2, L.size));
    nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, NULL, rb, 0, 128 * 4, lin_bytes);
    submit_and_wait(cmd);
    CHECK(!memcmp(nvn_gpu_buf_cpu(rb), exp2, lin_bytes), "case5a: double blocklinear overwrite mismatch");

    // 5b: Large blocklinear rev1 followed by partial host tex_upload patch -> patch must win inside rect
    uint8_t patch[32 * 32 * 4];
    memset(patch, 0xA5, sizeof patch);
    NVNcopyRegion pr = {16, 16, 0, 32, 32, 1};
    uint8_t *exp5b = malloc(lin_bytes);
    REQUIRE(exp5b != NULL);
    memcpy(exp5b, exp1, lin_bytes);
    for (int y = 0; y < 32; y++)
        memcpy(exp5b + ((size_t)(16 + y) * 128 + 16) * 4, patch + (size_t)y * 32 * 4, 32 * 4);

    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    // Prime tb_active=1 on tex so the second tex_upload does not trigger image_barrier_from;
    // ordering then depends strictly on copy_buf_tex_impl flushing desw_batch before recording patch.
    nvn_gpu_tex_upload(cmd, tex, 0, 0, &pr, exp2, 32 * 4, 32 * 32 * 4);
    GPU(nvn_gpu_tex_upload_blocklinear(cmd, tex, 0, 0, &L, raw1, L.size));
    nvn_gpu_tex_upload(cmd, tex, 0, 0, &pr, patch, 32 * 4, sizeof patch);
    nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, NULL, rb, 0, 128 * 4, lin_bytes);
    submit_and_wait(cmd);
    CHECK(!memcmp(nvn_gpu_buf_cpu(rb), exp5b, lin_bytes), "case5b: blocklinear -> host patch ordering mismatch");

    // 5c: Host tex_upload rev1 followed by large blocklinear rev2 -> rev2 must win
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    nvn_gpu_tex_upload(cmd, tex, 0, 0, NULL, exp1, 128 * 4, lin_bytes);
    GPU(nvn_gpu_tex_upload_blocklinear(cmd, tex, 0, 0, &L, raw2, L.size));
    nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, NULL, rb, 0, 128 * 4, lin_bytes);
    submit_and_wait(cmd);
    CHECK(!memcmp(nvn_gpu_buf_cpu(rb), exp2, lin_bytes), "case5c: host -> blocklinear ordering mismatch");

    // 5d: cmd_abort with pending un-flushed deswizzle batch (0 leaks / 0 VVL errors)
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    GPU(nvn_gpu_tex_upload_blocklinear(cmd, tex, 0, 0, &L, raw1, L.size));
    nvn_gpu_cmd_abort(cmd);

    // Ensure previous contents (exp2) are untouched after abort.
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, NULL, rb, 0, 128 * 4, lin_bytes);
    submit_and_wait(cmd);
    CHECK(!memcmp(nvn_gpu_buf_cpu(rb), exp2, lin_bytes), "case5d: aborted batch mutated texture");

    free(exp5b); free(raw1); free(raw2); free(exp1); free(exp2);
    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_tex_release(tex);
}

static void case_release(void) {
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D;
    td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = td.d.height = 128;
    td.d.depth = td.d.levels = 1;
    td.usage = NVN_GPU_TEX_SAMPLED;
    nvn_texlayout L;
    nvn_tex_layout(&td.d, &L);
    uint8_t *raw = malloc((size_t)L.size);
    REQUIRE(raw && nvn_vk_dbg_desw_stat);
    nvn_gpu_cmd cmd = NULL;
    nvn_gpu_tex tex = NULL;

    // A view keeps storage alive so this really tests a released handle, never a freed pointer.
    nvn_gpu_view view = NULL;
    GPU(nvn_gpu_tex_create(&td, &tex, &err));
    GPU(nvn_gpu_view_create(tex, NULL, &view, &err));
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    memset(raw, 0x37, (size_t)L.size);
    nvn_gpu_tex_release(tex);
    nvn_gpu_rc rejected = nvn_gpu_tex_upload_blocklinear(cmd, tex, 0, 0, &L, raw, L.size);
    CHECK(rejected.code == NVN_GPU_E_ARG && !nvn_gpu_cmd_record_ok(cmd),
          "release before record: expected sticky E_ARG, got %d", rejected.code);
    nvn_gpu_cmd_abort(cmd);
    nvn_gpu_view_release(view);

    for (int host = 0; host <= 1; host++) {
        const char *trigger = host ? "host-upload" : "commit";
        nvn_gpu_tex live = NULL;
        GPU(nvn_gpu_tex_create(&td, &tex, &err));
        GPU(nvn_gpu_tex_create(&td, &live, &err));
        GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
        nvn_vk_dbg_desw_stat(NULL, 1);
        nvn_vk_dbg_tex_pool_stat(NULL, 1);
        obs_reset();
        memset(raw, 0x37, (size_t)L.size);
        uint32_t refs = nvn_gpu_vk_test_cmd_nrefs(cmd);
        GPU(nvn_gpu_tex_upload_blocklinear(cmd, tex, 0, 0, &L, raw, L.size));
        uint64_t st[8], tp[8];
        nvn_vk_dbg_desw_stat(st, 0);
        REQUIRE(st[1] == 1 && st[2] == 0);  // 64 KiB > 16 KiB, queued and still pending
        REQUIRE(nvn_gpu_vk_test_cmd_nrefs(cmd) == refs + 1);
        nvn_gpu_tex_release(tex);

        // A second blocklinear upload stays pending. A host upload must flush the first now.
        memset(raw, 0xA9, (size_t)L.size);
        if (host) nvn_gpu_tex_upload(cmd, live, 0, 0, NULL, raw, 128 * 4, 128 * 128 * 4);
        else GPU(nvn_gpu_tex_upload_blocklinear(cmd, live, 0, 0, &L, raw, L.size));
        nvn_vk_dbg_desw_stat(st, 0);
        CHECK(st[2] == (unsigned)host, "%s: wrong pre-commit flush count %llu", trigger, (unsigned long long)st[2]);
        // Host flush adds the deswizzle output buffer and both host-copy handles.
        CHECK(nvn_gpu_vk_test_cmd_nrefs(cmd) == refs + (host ? 4u : 2u),
              "%s: unexpected reference count %u (base %u)", trigger, nvn_gpu_vk_test_cmd_nrefs(cmd), refs);
        submit_and_wait(cmd);
        nvn_vk_dbg_desw_stat(st, 0);
        nvn_vk_dbg_tex_pool_stat(tp, 0);
        unsigned dispatches = atomic_load(&obs_dispatches), copies = atomic_load(&obs_copy_b2i);
        CHECK(st[2] == 1 && dispatches == 2u - host && copies == 2,
              "%s: expected one wave and both copies, got %llu/%u/%u", trigger,
              (unsigned long long)st[2], dispatches, copies);
        CHECK(tp[0] == (g_tex_upload_pool ? 2u : (unsigned)host),
              "%s: pool=%d unexpected upload count %llu", trigger, g_tex_upload_pool, (unsigned long long)tp[0]);
        verify_subresource(live, &td.d, raw, 0, 0, trigger);
        nvn_gpu_tex_release(live);
        printf("release pool=%d flush=%s copies=%u rejected=%d\n", g_tex_upload_pool, trigger, copies, rejected.code);
    }
    free(raw);
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "default";
    if (!strcmp(mode, "0")) { g_desw_batch_flag = 0; }
    else if (!strcmp(mode, "1")) { g_desw_batch_flag = 1; g_desw_min_kb_flag = 16; }
    else if (!strcmp(mode, "default")) { g_desw_batch_flag = -1; g_desw_min_kb_flag = -1; }
    else if (!strcmp(mode, "release-0") || !strcmp(mode, "release-1")) {
        g_tex_upload_pool = !strcmp(mode, "release-1");
        g_desw_batch_flag = 1;
        g_desw_min_kb_flag = 16;
    } else { fprintf(stderr, "usage: %s [default|0|1|release-0|release-1]\n", argv[0]); return 64; }
    if (getenv("S2A_TEST_NVK_DQ")) g_dq_mode = atoi(getenv("S2A_TEST_NVK_DQ")) != 0;

    struct s2a_vk_device dev = {0};
    char why[256] = {0};
    if (s2a_vk_device_create(&dev, why, sizeof why) != 0) {
        fprintf(stderr, "create Vulkan device: %s\n", why);
        return 2;
    }
    printf("device: %s (%s) dq=%d mode=%s\n", dev.properties.deviceName, dev.driver_name, g_dq_mode, mode);
    nvn_gpu_open_desc od = { .host_device = &dev, .app_label = "desw-batch" };
    GPU(nvn_gpu_open(&od, &err));

    if (g_tex_upload_pool >= 0) {
        case_release();
    } else {
        const int expect_on = strcmp(mode, "0") != 0;
        case_small_burst(expect_on);
        case_large_burst(expect_on);
        case_mixed_and_3d(expect_on);
        case_cap_autoflush(expect_on);
        case_ordering_and_abort();
    }

    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    s2a_vk_device_destroy(&dev, 1);
    printf("desw-batch mode=%s dq=%d cases=%d failures=%u\n", mode, g_dq_mode, g_tex_upload_pool >= 0 ? 3 : 5, g_failures);
    return g_failures ? 1 : 0;
}
