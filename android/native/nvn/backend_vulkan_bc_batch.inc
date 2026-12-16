// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// BC 现解贴图段内 3-Phase 批解码（开关 debug.s2a.nvk_bc_batch，缺省 1；=0 回退逐片旧路径供 ABBA）：
//   目标：消除 Mali 进景帧 BC 上传的逐片 full_barrier 全管线排空、整图新建影子的冗余 vkCmdFillBuffer(0)、
//   以及 BC1→ASTC 逐片派发的串行屏障开销。
//   Wave 0（仅按需）：局部覆盖新影子的清零 + GPU 源窄同步 + 同段影子 WAW/WAR 窄同步；
//   Wave 1（Copy-In）：合并所有 RGBA rec->in 布局迁移 + 合并影子拷贝 + 所有 rec->in 拷贝 + 每唯一目标图单次转 TRANSFER_DST；
//   Wave 2（Compute）：单道 TRANSFER→COMPUTE 屏障后并行派发全部 RGBA 解码与 BC1→ASTC 编码（ASTC 批内连续 arena 独立偏移）；
//   Wave 3（Copy-Out）：单道 COMPUTE→TRANSFER 屏障 + 拷回目标贴图 + 单道 TRANSFER_DST→GENERAL 屏障。全链路 0 次 full_barrier。

enum {
    BC_SRC_HOST = 0,
    BC_SRC_GPU_BUF = 1,
    BC_SRC_GPU_SCRATCH = 2,
};

enum {
    BC_BATCH_MAX = 64,
    BC_BATCH_ASTC_MAX = 8u << 20,
};

enum {
    BCB_SLICES = 0,
    BCB_FLUSHES,
    BCB_SHADOW_SKIP,
    BCB_SHADOW_FILL,
    BCB_ASTC_BATCHED,
    BCB_RGBA_BATCHED,
    BCB_LEGACY_SLICES,
    BCB_OVERLAP_FLUSH,
    BCB_STAT_N,
};
static uint64_t g_bcb_stat[BCB_STAT_N];

struct bc_batch_item {
    struct nvn_gpu_tex_s *t;
    VkBuffer sb;
    uint64_t soff;
    uint64_t bh;
    uint64_t packed_row;
    uint64_t shadow_dst;
    uint64_t sh_rp;
    uint32_t level;
    uint32_t layer;
    VkOffset3D off;
    VkExtent3D ext;
    uint32_t z;
    uint8_t astc;
    uint8_t whole_mip;
    uint8_t src_kind;
    struct bc_temp *tmp;
    VkBuffer out_buf;
    uint64_t out_off;
    uint8_t *out_cpu;
    VkDescriptorSet astc_set;
    uint64_t blocks;
};

struct bc_batch {
    struct bc_batch_item items[BC_BATCH_MAX];
    uint32_t n;
    uint32_t n_astc;
    uint32_t n_rgba;
    uint64_t astc_bytes;
    int has_gpu_src;
};

void nvn_vk_dbg_bc_batch_stat(uint64_t out[8], int reset);
void nvn_vk_dbg_bc_batch_stat(uint64_t out[8], int reset) {
    for (int i = 0; i < BCB_STAT_N; i++) {
        uint64_t v = reset ? __atomic_exchange_n(&g_bcb_stat[i], 0, __ATOMIC_RELAXED)
                           : __atomic_load_n(&g_bcb_stat[i], __ATOMIC_RELAXED);
        if (out) out[i] = v;
    }
}

static int bc_batch_item_overlaps(const struct bc_batch_item *a, const struct nvn_gpu_tex_s *t,
                                  uint32_t level, uint32_t layer, VkOffset3D off, VkExtent3D ext, uint32_t z) {
    if (a->t != t || a->level != level) return 0;
    const uint32_t az = t->target == NVN_TEXTURE_TARGET_3D ? (uint32_t)a->off.z + a->z : a->layer;
    const uint32_t bz = t->target == NVN_TEXTURE_TARGET_3D ? (uint32_t)off.z + z : layer;
    if (az != bz) return 0;
    return off.x < a->off.x + (int32_t)a->ext.width && a->off.x < off.x + (int32_t)ext.width &&
           off.y < a->off.y + (int32_t)a->ext.height && a->off.y < off.y + (int32_t)ext.height;
}

static void bc_batch_flush(struct nvn_gpu_cmd_s *c) {
    if (!c || !c->bcb_active || !c->bc_batch) return;
    c->bcb_active = 0;   // 先清状态，防止后续调用递归进入 bc_batch_flush
    struct bc_batch *b = c->bc_batch;
    const uint32_t n = b->n;
    const uint32_t n_astc = b->n_astc;
    const uint32_t n_rgba = b->n_rgba;
    const int has_gpu_src = b->has_gpu_src;
    b->n = 0;
    b->n_astc = 0;
    b->n_rgba = 0;
    b->astc_bytes = 0;
    b->has_gpu_src = 0;
    if (!n || !rc_is(c->sticky, NVN_GPU_OK)) return;
    __atomic_fetch_add(&g_bcb_stat[BCB_FLUSHES], 1, __ATOMIC_RELAXED);

    // 1) 汇总唯一目标贴图与各贴图本批覆盖的影子字节数（同批内同图无重叠，字节和精确等于覆盖量）
    struct nvn_gpu_tex_s *utex[BC_BATCH_MAX];
    uint64_t ucov[BC_BATCH_MAX];
    uint8_t ufill[BC_BATCH_MAX];
    uint32_t nu = 0, nfill = 0;
    for (uint32_t i = 0; i < n; i++) {
        struct nvn_gpu_tex_s *t = b->items[i].t;
        uint32_t u = 0;
        while (u < nu && utex[u] != t) u++;
        if (u == nu) { utex[nu] = t; ucov[nu] = 0; ufill[nu] = 0; nu++; }
        ucov[u] += b->items[i].packed_row * b->items[i].bh;
    }
    const uint64_t cid = bc_cmd_id(c);
    int shadow_waw = 0;
    for (uint32_t u = 0; u < nu; u++) {
        if (utex[u]->bc_shadow_cmd_id == cid) shadow_waw = 1;
        utex[u]->bc_shadow_cmd_id = cid;
        if (!utex[u]->bc_shadow_uninit) continue;
        // 整图全覆盖上传跳过整缓冲清零；局部上传照旧清零以保证未上传区域回读为 0
        if (ucov[u] >= utex[u]->bc_shadow_total) {
            __atomic_fetch_add(&g_bcb_stat[BCB_SHADOW_SKIP], 1, __ATOMIC_RELAXED);
        } else {
            ufill[u] = 1;
            nfill++;
            __atomic_fetch_add(&g_bcb_stat[BCB_SHADOW_FILL], 1, __ATOMIC_RELAXED);
        }
        utex[u]->bc_shadow_uninit = 0;
    }

    // 2) ASTC 批内连续输出区分配（按对齐独立偏移）+ 描述符批量更新
    const uint32_t align = n_astc ? bc1_astc_alignment() : 16;
    uint64_t astc_total = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!b->items[i].astc) continue;
        const uint64_t bytes = 16 + b->items[i].blocks * 16;
        astc_total += (bytes + align - 1) & ~(uint64_t)(align - 1);
    }
    nvn_gpu_slice astc_arena = {0};
    int astc_single_buf = 0;
    if (n_astc && astc_total <= TEX_STG_MAX) {
        nvn_gpu_err aerr = {0};
        if (rc_is(nvn_gpu_arena_alloc(c, astc_total, align, &astc_arena, &aerr), NVN_GPU_OK))
            astc_single_buf = 1;
    }
    if (n_astc) {
        uint64_t cursor = 0;
        VkDescriptorBufferInfo astc_bi[BC_BATCH_MAX * 2];
        VkWriteDescriptorSet astc_wr[BC_BATCH_MAX * 2];
        uint32_t n_wr = 0;
        for (uint32_t i = 0; i < n; i++) {
            struct bc_batch_item *it = &b->items[i];
            if (!it->astc) continue;
            const uint64_t bytes = 16 + it->blocks * 16;
            const uint64_t aligned = (bytes + align - 1) & ~(uint64_t)(align - 1);
            if (astc_single_buf) {
                memset(astc_arena.cpu + cursor, 0, 16);
                it->out_buf = astc_arena.buf->buffer;
                it->out_off = astc_arena.off + cursor;
                it->out_cpu = astc_arena.cpu + cursor;
                cursor += aligned;
            } else {
                nvn_gpu_slice out_sl = {0};
                nvn_gpu_err err = {0};
                if (!rc_is(nvn_gpu_arena_alloc(c, bytes, align, &out_sl, &err), NVN_GPU_OK)) {
                    set_sticky(c, NVN_GPU_E_OOM, "BC1 ASTC 批输出暂存不可用：%s", err.why);
                    return;
                }
                memset(out_sl.cpu, 0, 16);
                it->out_buf = out_sl.buf->buffer;
                it->out_off = out_sl.off;
                it->out_cpu = out_sl.cpu;
            }
            if (!alloc_sets(c, &g_bc1_astc.dsl, 1, &it->astc_set, NULL, 0, 0)) {
                set_sticky(c, NVN_GPU_E_OOM, "BC1 ASTC 批描述符集分配失败");
                return;
            }
            astc_bi[n_wr] = (VkDescriptorBufferInfo){it->sb, it->soff, it->blocks * 8};
            astc_wr[n_wr] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = it->astc_set, .dstBinding = 0,
                .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &astc_bi[n_wr],
            };
            n_wr++;
            astc_bi[n_wr] = (VkDescriptorBufferInfo){it->out_buf, it->out_off, bytes};
            astc_wr[n_wr] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = it->astc_set, .dstBinding = 1,
                .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &astc_bi[n_wr],
            };
            n_wr++;
        }
        if (n_wr) vkUpdateDescriptorSets(g.d, n_wr, astc_wr, 0, NULL);
    }

    // ---- Wave 0（仅按需）：局部影子清零 + GPU 源同步 + 同段影子 WAW/WAR 同步 ----
    for (uint32_t u = 0; u < nu; u++) {
        if (!ufill[u]) continue;
        // 影子可能切自共享 slab（bc_soff ≠ 0）：只清本张的区间，整块清会抹掉同块里别的贴图
        vkCmdFillBuffer(c->cb, utex[u]->bc_sbuf, utex[u]->bc_soff, bc_shadow_fill_len(utex[u]), 0);
        c->xfer_dirty = 1;
    }
    if (has_gpu_src || nfill || shadow_waw) {
        const VkMemoryBarrier mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT |
                             (shadow_waw ? VK_ACCESS_TRANSFER_READ_BIT : 0u),
            .dstAccessMask = (has_gpu_src ? VK_ACCESS_TRANSFER_READ_BIT : 0u) |
                             ((has_gpu_src && n_astc) ? VK_ACCESS_SHADER_READ_BIT : 0u) |
                             ((nfill || shadow_waw) ? VK_ACCESS_TRANSFER_WRITE_BIT : 0u),
        };
        const VkPipelineStageFlags dst_stage = VK_PIPELINE_STAGE_TRANSFER_BIT |
            ((has_gpu_src && n_astc) ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : 0u);
        vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, dst_stage,
                             0, 1, &mb, 0, NULL, 0, NULL);
    }

    // ---- Wave 1（Copy-In）：并行拷入影子、RGBA 输入图与 ASTC 16B 头清零 ----
    if (n_rgba) {
        VkImageMemoryBarrier in_bars[BC_BATCH_MAX];
        uint32_t k = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (b->items[i].astc) continue;
            in_bars[k++] = (VkImageMemoryBarrier){
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = b->items[i].tmp->rec.in,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            };
        }
        vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, k, in_bars);
    }

    // 1b) 压缩影子拷贝：同源同目标的连续紧排整级切片合并为单次 vkCmdCopyBuffer
    {
        VkBufferCopy tight_rg[BC_BATCH_MAX];
        uint32_t i = 0;
        while (i < n) {
            const struct bc_batch_item *it = &b->items[i];
            if (it->whole_mip && it->packed_row == it->sh_rp) {
                const VkBuffer sb = it->sb, db = it->t->bc_sbuf;
                uint32_t cnt = 0;
                while (i < n && b->items[i].whole_mip && b->items[i].packed_row == b->items[i].sh_rp &&
                       b->items[i].sb == sb && b->items[i].t->bc_sbuf == db) {
                    tight_rg[cnt++] = (VkBufferCopy){b->items[i].soff, b->items[i].t->bc_soff + b->items[i].shadow_dst,
                                                     b->items[i].packed_row * b->items[i].bh};
                    i++;
                }
                vkCmdCopyBuffer(c->cb, sb, db, cnt, tight_rg);
                c->xfer_dirty = 1;
            } else {
                const uint32_t count = (uint32_t)it->bh;
                VkBufferCopy *rg = calloc(count, sizeof *rg);
                if (!rg) { set_sticky(c, NVN_GPU_E_OOM, "BC 批上传：压缩影子拷贝表分配失败"); return; }
                for (uint64_t y = 0; y < it->bh; y++)
                    rg[y] = (VkBufferCopy){it->soff + y * it->packed_row, it->t->bc_soff + it->shadow_dst + y * it->sh_rp, it->packed_row};
                vkCmdCopyBuffer(c->cb, it->sb, it->t->bc_sbuf, count, rg);
                c->xfer_dirty = 1;
                free(rg);
                i++;
            }
        }
    }

    // 1c) RGBA 解码输入图拷入
    if (n_rgba) {
        for (uint32_t i = 0; i < n; i++) {
            const struct bc_batch_item *it = &b->items[i];
            if (it->astc) continue;
            const VkBufferImageCopy cp = {
                .bufferOffset = it->soff,
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .imageExtent = {it->tmp->rec.bw, it->tmp->rec.bh, 1},
            };
            vkCmdCopyBufferToImage(c->cb, it->sb, it->tmp->rec.in, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        }
    }

    // 提前把所有唯一目标贴图转到 TRANSFER_DST_OPTIMAL（每图仅一次；dstStage=TRANSFER 不阻挡 Wave 2 计算）
    {
        VkImageMemoryBarrier to_dst[BC_BATCH_MAX];
        VkPipelineStageFlags src_stages = 0;
        for (uint32_t u = 0; u < nu; u++) {
            struct nvn_gpu_tex_s *t = utex[u];
            struct cmd_lay *e = lay_get(c, t, 0);
            const VkImageLayout from = e ? e->cur : VK_IMAGE_LAYOUT_GENERAL;
            to_dst[u] = (VkImageMemoryBarrier){
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = t->image,
                .subresourceRange = {t->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS},
                .oldLayout = from, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcAccessMask = layout_src_access(from), .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            };
            src_stages |= layout_src_stage(from);
            if (e) e->cur = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            t->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        }
        vkCmdPipelineBarrier(c->cb, src_stages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, nu, to_dst);
    }

    // ---- Wave 1 → Wave 2 单道合并屏障（TRANSFER → COMPUTE） ----
    if (n_rgba) {
        VkImageMemoryBarrier img_bars[BC_BATCH_MAX * 2];
        uint32_t n_ib = 0;
        for (uint32_t i = 0; i < n; i++) {
            const struct bc_batch_item *it = &b->items[i];
            if (it->astc) continue;
            img_bars[n_ib++] = (VkImageMemoryBarrier){
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = it->tmp->rec.in,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            };
            img_bars[n_ib++] = (VkImageMemoryBarrier){
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = it->tmp->image,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            };
        }
        vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, NULL, 0, NULL, n_ib, img_bars);
    }

    // ---- Wave 2（Compute）：全部 RGBA 解码与 BC1→ASTC 编码无障碍并行派发 ----
    if (n_rgba) {
        VkPipeline bound_pipe = VK_NULL_HANDLE;
        for (uint32_t i = 0; i < n; i++) {
            const struct bc_batch_item *it = &b->items[i];
            if (it->astc) continue;
            const struct nvn_vk_bcdec_rec *rec = &it->tmp->rec;
            if (rec->pipe != bound_pipe) {
                vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, rec->pipe);
                bound_pipe = rec->pipe;
            }
            vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, rec->pl, 0, 1, &rec->ds, 0, NULL);
            int32_t res[2] = {(int32_t)it->ext.width, (int32_t)it->ext.height};
            vkCmdPushConstants(c->cb, rec->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, res);
            int tq = bc_time_begin(c, BC_TIME_RGBA, it->t->nvn_format, (uint64_t)rec->bw * rec->bh);
            vkCmdDispatch(c->cb, (it->ext.width + 7) / 8, (it->ext.height + 7) / 8, 1);
            bc_time_end(c, tq);
        }
        __atomic_fetch_add(&g_bcb_stat[BCB_RGBA_BATCHED], n_rgba, __ATOMIC_RELAXED);
    }
    if (n_astc) {
        vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_bc1_astc.pipe);
        for (uint32_t i = 0; i < n; i++) {
            const struct bc_batch_item *it = &b->items[i];
            if (!it->astc) continue;
            const uint32_t count = (uint32_t)it->blocks;
            vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_bc1_astc.layout, 0, 1, &it->astc_set, 0, NULL);
            vkCmdPushConstants(c->cb, g_bc1_astc.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof count, &count);
            int tq = bc_time_begin(c, BC_TIME_ASTC, it->t->nvn_format, it->blocks);
            vkCmdDispatch(c->cb, (count + 63) / 64, 1, 1);
            bc_time_end(c, tq);
        }
        __atomic_fetch_add(&g_bcb_stat[BCB_ASTC_BATCHED], n_astc, __ATOMIC_RELAXED);
    }

    // ---- Wave 2 → Wave 3 单道合并屏障（COMPUTE → TRANSFER） ----
    {
        VkMemoryBarrier mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        };
        VkBufferMemoryBarrier bb = {0};
        uint32_t n_mb = 0, n_bb = 0;
        if (n_astc) {
            if (astc_single_buf) {
                bb = (VkBufferMemoryBarrier){
                    .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                    .buffer = astc_arena.buf->buffer, .offset = astc_arena.off, .size = astc_total,
                };
                n_bb = 1;
            } else {
                n_mb = 1;
            }
        }
        VkImageMemoryBarrier out_bars[BC_BATCH_MAX];
        uint32_t n_ib = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (b->items[i].astc) continue;
            out_bars[n_ib++] = (VkImageMemoryBarrier){
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = b->items[i].tmp->image,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            };
        }
        vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, n_mb, n_mb ? &mb : NULL, n_bb, n_bb ? &bb : NULL, n_ib, n_ib ? out_bars : NULL);
    }

    // ---- Wave 3（Copy-Out）：并行拷回目标贴图 + 单道合并转回 GENERAL ----
    if (n_rgba) {
        for (uint32_t i = 0; i < n; i++) {
            const struct bc_batch_item *it = &b->items[i];
            if (it->astc) continue;
            VkImageCopy cp = {0};
            cp.srcSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            cp.dstSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, it->level, it->layer, 1};
            cp.dstOffset = it->off;
            cp.dstOffset.z += (int32_t)it->z;
            cp.extent = (VkExtent3D){it->ext.width, it->ext.height, 1};
            vkCmdCopyImage(c->cb, it->tmp->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           it->t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        }
    }
    if (n_astc) {
        VkBufferImageCopy copies[BC_BATCH_MAX];
        uint32_t i = 0;
        while (i < n) {
            if (!b->items[i].astc) { i++; continue; }
            const VkBuffer ob = b->items[i].out_buf;
            struct nvn_gpu_tex_s *t = b->items[i].t;
            uint32_t cnt = 0;
            while (i < n && b->items[i].astc && b->items[i].out_buf == ob && b->items[i].t == t) {
                copies[cnt++] = (VkBufferImageCopy){
                    .bufferOffset = b->items[i].out_off + 16,
                    .imageOffset = b->items[i].off,
                    .imageExtent = b->items[i].ext,
                    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, b->items[i].level, b->items[i].layer, 1},
                };
                i++;
            }
            vkCmdCopyBufferToImage(c->cb, ob, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, cnt, copies);
        }
    }
    {
        VkImageMemoryBarrier to_gen[BC_BATCH_MAX];
        for (uint32_t u = 0; u < nu; u++) {
            struct nvn_gpu_tex_s *t = utex[u];
            struct cmd_lay *e = lay_get(c, t, 0);
            to_gen[u] = (VkImageMemoryBarrier){
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = t->image,
                .subresourceRange = {t->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS},
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            };
            if (e) e->cur = VK_IMAGE_LAYOUT_GENERAL;
            t->layout = VK_IMAGE_LAYOUT_GENERAL;
        }
        vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, NULL, 0, NULL, nu, to_gen);
    }
    es_reset(c);
    cmd_desc_invalidate(c, 2);
}

static void bc_batch_discard(struct nvn_gpu_cmd_s *c, int executed) {
    if (!c || !c->bc_batch) return;
    struct bc_batch *b = c->bc_batch;
    // 段被 abort / 未执行丢弃时，把批内尚未派发的片按旧路径语义记入 bc_time missing 账本
    if (!executed && g.bc_time_on && c->bcb_active && b->n) {
        pthread_mutex_lock(&g_bc_time_mu);
        const uint64_t now = now_ns();
        bc_time_log_window(now, 0);
        for (uint32_t i = 0; i < b->n; i++) {
            const struct bc_batch_item *it = &b->items[i];
            const uint32_t fmt = it->t->nvn_format;
            if (fmt < BC_TIME_FIRST_FMT || fmt >= BC_TIME_FIRST_FMT + BC_TIME_FORMATS) continue;
            if (!g_bc_time_start) g_bc_time_start = now;
            const uint64_t blocks = it->astc ? it->blocks : (uint64_t)it->tmp->rec.bw * it->tmp->rec.bh;
            bc_time_event(it->astc ? BC_TIME_ASTC : BC_TIME_RGBA, fmt, blocks, 0, 0);
        }
        pthread_mutex_unlock(&g_bc_time_mu);
    }
    free(b);
    c->bc_batch = NULL;
    c->bcb_active = 0;
    c->bcb_cmd_id = 0;
}

static int bc_batch_enqueue(struct nvn_gpu_cmd_s *c, struct nvn_gpu_tex_s *t, VkBuffer sb, uint64_t soff,
                            uint64_t bh, uint64_t packed_row, uint64_t shadow_dst, uint64_t sh_rp,
                            uint32_t level, uint32_t layer, VkOffset3D off, VkExtent3D ext, uint32_t z,
                            int astc, int whole_mip, int src_kind) {
    if (!c->bc_batch) {
        c->bc_batch = calloc(1, sizeof *c->bc_batch);
        if (!c->bc_batch) { set_sticky(c, NVN_GPU_E_OOM, "BC 批状态分配失败"); return 0; }
    }
    struct bc_batch *b = c->bc_batch;
    const uint64_t blocks = astc ? bh * (packed_row / 8) : 0;
    uint64_t astc_need = 0;
    if (astc) {
        if (!bc1_astc_can_encode(blocks)) {
            set_sticky(c, NVN_GPU_E_OOM, "BC1 ASTC 编码超出设备范围");
            return 0;
        }
        const uint32_t align = bc1_astc_alignment();
        const uint64_t raw = 16 + blocks * 16;
        astc_need = (raw + align - 1) & ~(uint64_t)(align - 1);
    }

    // 刷新条件：满批 / ASTC 批暂存超预算 / 同图区域重叠 / 读本批正写的影子 / 新图整链跨批拆开
    int need_flush = 0, overlap_flush = 0;
    if (b->n >= BC_BATCH_MAX) need_flush = 1;
    if (!need_flush && astc && b->n > 0 && b->astc_bytes + astc_need > BC_BATCH_ASTC_MAX) need_flush = 1;
    if (!need_flush && b->n > 0) {
        int seen_t = 0;
        for (uint32_t i = 0; i < b->n; i++) {
            if (b->items[i].t == t) seen_t = 1;
            if (src_kind == BC_SRC_GPU_BUF && b->items[i].t->bc_sbuf == sb) { need_flush = overlap_flush = 1; break; }
            if (bc_batch_item_overlaps(&b->items[i], t, level, layer, off, ext, z)) { need_flush = overlap_flush = 1; break; }
        }
        // 新图首片尽量整张留在同一批里，确保整图全覆盖上传跳过 vkCmdFillBuffer(0)
        if (!need_flush && !seen_t && t->bc_shadow_uninit) {
            const uint32_t total_slices = (t->target == NVN_TEXTURE_TARGET_3D ? t->depth : t->layers) * t->levels;
            if (total_slices <= BC_BATCH_MAX && b->n + total_slices > BC_BATCH_MAX) need_flush = 1;
        }
    }
    if (need_flush && c->bcb_active) {
        if (overlap_flush) __atomic_fetch_add(&g_bcb_stat[BCB_OVERLAP_FLUSH], 1, __ATOMIC_RELAXED);
        bc_batch_flush(c);
        if (!rc_is(c->sticky, NVN_GPU_OK)) return 0;
    }

    struct bc_temp *tmp = NULL;
    if (!astc) {
        char why[192] = {0};
        tmp = bc_pool_take(t, ext);
        if (!tmp) {
            tmp = bc_temp_image(t, ext);
            if (!tmp) { set_sticky(c, NVN_GPU_E_OOM, "BC 上传：临时图分配失败"); return 0; }
            if (nvn_vk_bcdec_prepare(g.bc, g.dev, tmp->image, t->nvn_format, ext.width, ext.height, 0, 0, &tmp->rec, why, sizeof why) != 0) {
                vkDestroyImage(g.d, tmp->image, NULL); bc_temp_mem_free(tmp); free(tmp);
                set_sticky(c, NVN_GPU_E_DEVICE, "BC 解码失败：%s", why); return 0;
            }
            tmp->k_fmt = (uint32_t)t->format; tmp->k_nvn = t->nvn_format; tmp->k_w = ext.width; tmp->k_h = ext.height;
            tmp->k_bytes = tmp->mem_len + tmp->rec.in_len;
        }
        tmp->next = c->bc_temps;
        c->bc_temps = tmp;
    }
    cmd_ref(c, t, REF_TEX);

    b->items[b->n++] = (struct bc_batch_item){
        .t = t, .sb = sb, .soff = soff, .bh = bh, .packed_row = packed_row,
        .shadow_dst = shadow_dst, .sh_rp = sh_rp, .level = level, .layer = layer,
        .off = off, .ext = ext, .z = z, .astc = (uint8_t)astc,
        .whole_mip = (uint8_t)whole_mip, .src_kind = (uint8_t)src_kind,
        .tmp = tmp, .blocks = blocks,
    };
    if (astc) { b->n_astc++; b->astc_bytes += astc_need; }
    else b->n_rgba++;
    if (src_kind == BC_SRC_GPU_BUF) b->has_gpu_src = 1;
    c->bcb_active = 1;
    __atomic_fetch_add(&g_bcb_stat[BCB_SLICES], 1, __ATOMIC_RELAXED);
    return 1;
}
