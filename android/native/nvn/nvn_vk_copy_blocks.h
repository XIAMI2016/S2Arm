// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once

#include <stdint.h>
#include <vulkan/vulkan.h>
#include "nvn_fmt_info.h"

typedef struct {
    VkExtent3D padded;
    uint64_t bytes;   // 0 表示两侧都能按原区域直拷
    int round_src;
} nvn_vk_block_copy;

static inline int copy_block_region_ok(VkExtent2D room, VkExtent3D e, const nvn_fmt_info *f) {
    return (e.width % f->bw == 0 || e.width == room.width) &&
           (e.height % f->bh == 0 || e.height == room.height);
}

// 同一 VkFormat 的原生压缩图。数组 / cube 由回放层逐层调用，3D 一次搬 e.depth 片。
// 一端贴边时，另一端必须能容下同一批完整块。两端都不贴边的短拷贝没有整块语义。
static inline int nvn_vk_plan_block_copy(const nvn_fmt_info *s, const nvn_fmt_info *d,
                                         VkExtent2D sm, VkOffset3D so, VkExtent2D dm, VkOffset3D dst,
                                         VkExtent3D e, nvn_vk_block_copy *out) {
    if (s->bw <= 1 || s->bh <= 1 || !s->bytes ||
        s->bw != d->bw || s->bh != d->bh || s->bytes != d->bytes ||
        !e.width || !e.height || !e.depth || so.x < 0 || so.y < 0 || dst.x < 0 || dst.y < 0 ||
        so.x % s->bw || so.y % s->bh || dst.x % s->bw || dst.y % s->bh ||
        (uint32_t)so.x > sm.width || (uint32_t)so.y > sm.height ||
        (uint32_t)dst.x > dm.width || (uint32_t)dst.y > dm.height) return 0;

    const VkExtent2D sr = {sm.width - so.x, sm.height - so.y};
    const VkExtent2D dr = {dm.width - dst.x, dm.height - dst.y};
    if (e.width > sr.width || e.height > sr.height || e.width > dr.width || e.height > dr.height) return 0;
    const int src_ok = copy_block_region_ok(sr, e, s), dst_ok = copy_block_region_ok(dr, e, d);
    if (!src_ok && !dst_ok) return 0;
    out->bytes = 0;
    if (src_ok && dst_ok) return 1;

    const VkExtent2D room = src_ok ? dr : sr;
    const uint64_t nx = (e.width - 1) / s->bw + 1, ny = (e.height - 1) / s->bh + 1;
    const uint64_t rw = nx * s->bw, rh = ny * s->bh, row = nx * s->bytes;
    // VUID-bufferRowLength-09108 限制行字节数；ny 至多 UINT32_MAX，故 row * ny 不溢出。
    if (rw > room.width || rh > room.height || row > INT32_MAX || row * ny > UINT64_MAX / e.depth) return 0;
    out->padded = (VkExtent3D){(uint32_t)rw, (uint32_t)rh, e.depth};
    out->bytes = row * ny * e.depth;
    out->round_src = !src_ok;
    return 1;
}
