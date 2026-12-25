// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include <stdio.h>
#include "include/nvn.h"
#include "nvn_vk_copy_blocks.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(void) {
    nvn_fmt_info astc, bc1, bc7, rect;
    CHECK(nvn_fmt_info_of(NVN_FORMAT_RGBA_ASTC_8x8, &astc));
    CHECK(nvn_fmt_info_of(NVN_FORMAT_RGBA_DXT1, &bc1));
    CHECK(nvn_fmt_info_of(NVN_FORMAT_BPTC_UNORM, &bc7));
    CHECK(nvn_fmt_info_of(NVN_FORMAT_RGBA_ASTC_6x5, &rect));
    const VkOffset3D zero = {0}, shift = {8, 0, 0}, bad = {0, 1, 0};
    const VkExtent2D small = {1020, 358}, big = {1024, 1024}, short_mip = {1023, 1024};
    const VkExtent3D e = {1020, 358, 1};
    nvn_vk_block_copy p;
    CHECK(nvn_vk_plan_block_copy(&astc, &astc, small, zero, big, zero, e, &p));
    CHECK(!p.round_src && p.padded.width == 1024 && p.padded.height == 360 && p.bytes == 92160);
    CHECK(nvn_vk_plan_block_copy(&astc, &astc, big, zero, small, zero, e, &p));
    CHECK(p.round_src && p.padded.width == 1024 && p.padded.height == 360 && p.bytes == 92160);
    CHECK(nvn_vk_plan_block_copy(&astc, &astc, small, zero, small, zero, e, &p) && !p.bytes);
    CHECK(nvn_vk_plan_block_copy(&astc, &astc, big, shift, big, zero, (VkExtent3D){16, 24, 1}, &p) && !p.bytes);

    const VkExtent2D bc = {1022, 359};
    const VkExtent3D slices = {1022, 359, 3};
    CHECK(nvn_vk_plan_block_copy(&bc1, &bc1, bc, zero, big, zero, slices, &p));
    CHECK(p.padded.width == 1024 && p.padded.height == 360 && p.padded.depth == 3 && p.bytes == 3 * 184320);
    CHECK(nvn_vk_plan_block_copy(&bc7, &bc7, big, zero, bc, zero, slices, &p));
    CHECK(p.round_src && p.bytes == 3 * 368640);
    CHECK(nvn_vk_plan_block_copy(&rect, &rect, (VkExtent2D){17, 9}, (VkOffset3D){6, 0, 0},
                                 big, (VkOffset3D){12, 5, 0}, (VkExtent3D){11, 9, 1}, &p));
    CHECK(p.padded.width == 12 && p.padded.height == 10 && p.bytes == 64);

    CHECK(!nvn_vk_plan_block_copy(&astc, &astc, small, zero, big, bad, e, &p));
    CHECK(!nvn_vk_plan_block_copy(&astc, &astc, big, bad, small, zero, e, &p));
    CHECK(!nvn_vk_plan_block_copy(&astc, &astc, small, zero, big, shift, e, &p));
    CHECK(!nvn_vk_plan_block_copy(&astc, &astc, small, zero, short_mip, zero, e, &p));
    CHECK(!nvn_vk_plan_block_copy(&astc, &astc, short_mip, zero, small, zero, e, &p));
    CHECK(!nvn_vk_plan_block_copy(&astc, &astc, big, zero, big, zero, e, &p));
    CHECK(!nvn_vk_plan_block_copy(&astc, &astc, small, zero, big, zero, (VkExtent3D){1020, 358, 0}, &p));
    CHECK(!nvn_vk_plan_block_copy(&astc, &bc7, small, zero, big, zero, e, &p));
    CHECK(!nvn_vk_plan_block_copy(&bc1, &bc7, bc, zero, big, zero, slices, &p));
    // 分别越过 uint32 宽度、Vulkan 行字节上限、uint64 体积。
    const VkExtent2D limit = {UINT32_MAX, UINT32_MAX};
    CHECK(!nvn_vk_plan_block_copy(&astc, &astc, (VkExtent2D){UINT32_MAX-1, 8}, zero, limit, zero,
                                  (VkExtent3D){UINT32_MAX-1, 8, 1}, &p));
    CHECK(!nvn_vk_plan_block_copy(&bc7, &bc7, (VkExtent2D){536870911, 4}, zero, limit, zero,
                                  (VkExtent3D){536870911, 4, 1}, &p));
    CHECK(!nvn_vk_plan_block_copy(&bc7, &bc7, (VkExtent2D){268435455, 1u << 30}, zero, limit, zero,
                                  (VkExtent3D){268435455, 1u << 30, 64}, &p));
    puts("PASS compressed copy plan: ASTC, BC1/7, direct, both edges, slices, bounds and overflow");
    return 0;
}
