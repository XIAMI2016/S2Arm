// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 大块纹理上传暂存池 + 宿主纹理上传窄屏障与多区域 vkCmdCopyBufferToImage 合并
// 开关：debug.s2a.nvk_tex_upload_pool（缺省 1，nvn_gpu_open 锁存；0 = 100% 退回原路径）。
// 动机（通用 Vulkan 1.1，无任何设备/游戏特化）：
//   1) 原 seg_give_stg 只留 VK_ARENA_MIN(256KB) 标准块，所有 >256KB 的纹理/BC/解排上传每段新建
//      vkCreateBuffer+vkAllocateMemory+vkMapMemory 并在段末立刻销毁，引发高频驱动分配与缺页。
//      这里按 2 的幂桶（512KB..16MB，总空闲上限 32MB、LRU 淘汰）复用大块暂存缓冲，会话收尾随 g.bufs 统一销毁。
//   2) nvn_gpu_tex_upload 从宿主 memcpy 写入的新鲜暂存片拷贝到贴图，原先走 source_ready=0 逐 mip/层插
//      full_barrier(ALL_COMMANDS) + GENERAL↔TRANSFER_DST 往返屏障 + 单区域 vkCmdCopyBufferToImage。
//      Vulkan 1.1 中提交前宿主写对设备隐式可见，无需 full_barrier；同目标贴图连续不相交子区保持
//      TRANSFER_DST_OPTIMAL 并合入单条多区域 vkCmdCopyBufferToImage（上限 64 段），重叠子区插窄
//      TRANSFER_WRITE→TRANSFER_WRITE 图像 WAW 屏障，任何其它录制原语或段末前刷新并恢复 GENERAL。

enum {
    TEX_STG_MIN = 512u << 10,       // 512 KiB（> VK_ARENA_MIN = 256 KiB）
    TEX_STG_MAX = 16u << 20,        // 16 MiB 单块上限
    TEX_STG_SLOTS = 32,             // 空闲池最大块数
};
static uint64_t g_tex_stg_high = 32ull << 20;   // 空闲池高水位（按 VkMemoryHeap 容量分档，tex_stg_spec 改）
static uint64_t g_tex_stg_idle = 16ull << 20;   // 空闲 5s 后 trim 到的低水位
static uint64_t g_tex_stg_pre  = 0;             // 会话开启预触字节数（nvk_stg_pretouch）
static uint64_t g_tex_stg_last_ns;              // 最近一次取/还暂存块的时刻
static int g_tex_stg_used;                      // 本局已经取过暂存块：预触块在首次上传前不裁剪
typedef void (*nvn_vk_dbg_stg_evict_hook_fn)(void *user);
static _Atomic(nvn_vk_dbg_stg_evict_hook_fn) g_dbg_stg_evict_hook;
static _Atomic(void *) g_dbg_stg_evict_hook_user;
void nvn_vk_dbg_set_stg_evict_hook(nvn_vk_dbg_stg_evict_hook_fn fn, void *user) {
    atomic_store_explicit(&g_dbg_stg_evict_hook_user, user, memory_order_release);
    atomic_store_explicit(&g_dbg_stg_evict_hook, fn, memory_order_release);
}

enum {
    TP_UPLOADS = 0,     // 宿主 tex_upload 拷贝次数
    TP_FULL_BAR,        // 宿主 tex_upload 触发的 full_barrier 次数（开池后应为 0）
    TP_IMG_BAR,         // 宿主 tex_upload 触发的图像屏障次数
    TP_COPY_CMD,        // 实际录制的 vkCmdCopyBufferToImage 条数
    TP_WAW,             // 同图重叠子区触发的窄 WAW 屏障次数
    TP_STG_HIT,         // 大块（>256KB）暂存池命中次数
    TP_STG_MISS,        // 大块（>256KB）暂存池未命中（新建驱动缓冲）次数
    TP_STG_EVICT,       // 达上限 LRU 淘汰的大块暂存数
    TP_N
};
static uint64_t g_tp_stat[TP_N];
static struct nvn_gpu_buf_s *g_tex_stg[TEX_STG_SLOTS];   // 持 g_seg_mu；[0] 最久未用，尾部最新归还
static uint32_t g_tex_nstg;
static uint64_t g_tex_stg_bytes;

static uint64_t tex_stg_round_cap(uint64_t cap) {
    if (!g.tex_upload_pool || cap <= VK_ARENA_MIN || cap > TEX_STG_MAX) return cap;
    return TEX_STG_MAX;   // >256KB 的统一 16MB 块：块内由 arena bump，消除精确桶碎裂
}

static int tex_stg_is_bucket(uint64_t bytes) { return bytes == TEX_STG_MAX; }
static int stg_cached_policy(void) { static int v = -1; if (v < 0) v = nvn_plat_flag("nvk_stage_cached", 1) != 0; return v; }
int nvn_gpu_memory_budget(uint64_t *usage, uint64_t *budget);
static void tex_stg_evict_one_locked(struct nvn_gpu_buf_s **out);
static void tex_stg_trim_locked(void);
static void tex_stg_prewarm(void);

static void tex_stg_spec(const struct s2a_vk_device *dev) {
    uint64_t local = 0;
    if (dev) for (uint32_t i = 0; i < dev->memory.memoryHeapCount; i++)
        if ((dev->memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && dev->memory.memoryHeaps[i].size > local)
            local = dev->memory.memoryHeaps[i].size;   // 主堆（不是所有 device-local 堆之和）
    const uint64_t gib = 1ull << 30;
    if (local < 8 * gib) { g_tex_stg_high = 192ull << 20; g_tex_stg_pre = 64ull << 20; g_tex_stg_idle = 32ull << 20; }
    else if (local < 12 * gib) { g_tex_stg_high = 256ull << 20; g_tex_stg_pre = 128ull << 20; g_tex_stg_idle = 64ull << 20; }
    else { g_tex_stg_high = 384ull << 20; g_tex_stg_pre = 192ull << 20; g_tex_stg_idle = 64ull << 20; }
    if (!nvn_plat_flag("nvk_stg_pretouch", 1)) g_tex_stg_pre = 0;
    { char m[224]; size_t o = 0;
      o += (size_t)snprintf(m + o, sizeof m - o, "暂存池档位：device-local 堆");
      if (dev) for (uint32_t i = 0; i < dev->memory.memoryHeapCount && o + 32 < sizeof m; i++)
          if (dev->memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
              o += (size_t)snprintf(m + o, sizeof m - o, " #%u=%llu MB", i, (unsigned long long)(dev->memory.memoryHeaps[i].size >> 20));
      snprintf(m + o, sizeof m - o, "（取最大 %llu MB → 高 %llu / 预 %llu / 低 %llu MB）", (unsigned long long)(local >> 20),
               (unsigned long long)(g_tex_stg_high >> 20), (unsigned long long)(g_tex_stg_pre >> 20), (unsigned long long)(g_tex_stg_idle >> 20));
      nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", m); }
}
static void tex_stg_open(void) {
    for (int i = 0; i < TP_N; i++) __atomic_store_n(&g_tp_stat[i], 0, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_seg_mu);
    g_tex_nstg = 0;
    g_tex_stg_bytes = 0;
    g_tex_stg_last_ns = now_ns();
    g_tex_stg_used = 0;
    pthread_mutex_unlock(&g_seg_mu);
}

static void tex_stg_note_miss(void) {
    __atomic_fetch_add(&g_tp_stat[TP_STG_MISS], 1, __ATOMIC_RELAXED);
}

static void tex_stg_drain_locked(void) {
    // 缓冲均挂在 g.bufs 链上，由 nvn_gpu_close 统一销毁（与 g_seg_stg 同口径）
    g_tex_nstg = 0;
    g_tex_stg_bytes = 0;
}

static struct nvn_gpu_buf_s *tex_stg_take(uint64_t bytes) {
    struct nvn_gpu_buf_s *b = NULL;
    pthread_mutex_lock(&g_seg_mu);
    tex_stg_trim_locked();
    g_tex_stg_used = 1;   // 首次取块先吃预触，之后再允许空闲裁剪
    // 从尾部（最近归还、TLB/缓存更热）找同块大小
    for (uint32_t i = g_tex_nstg; i > 0; i--) {
        if (g_tex_stg[i - 1]->bytes == bytes) {
            b = g_tex_stg[i - 1];
            memmove(&g_tex_stg[i - 1], &g_tex_stg[i], (size_t)(g_tex_nstg - i) * sizeof *g_tex_stg);
            g_tex_nstg--;
            g_tex_stg_bytes -= bytes;
            break;
        }
    }
    if (b) g_tex_stg_last_ns = now_ns();
    pthread_mutex_unlock(&g_seg_mu);
    __atomic_fetch_add(&g_tp_stat[b ? TP_STG_HIT : TP_STG_MISS], 1, __ATOMIC_RELAXED);
    return b;
}

static void tex_stg_evict_one_locked(struct nvn_gpu_buf_s **out) {
    if (!g_tex_nstg) return;
    struct nvn_gpu_buf_s *old = g_tex_stg[0];
    memmove(&g_tex_stg[0], &g_tex_stg[1], (size_t)(g_tex_nstg - 1) * sizeof *g_tex_stg);
    g_tex_nstg--;
    g_tex_stg_bytes -= old->bytes;
    *out = old;
}
static void tex_stg_trim_locked(void) {
    if (!g_tex_stg_used) return;   // 预触是给首次贴图爆传的：第一次取块之前不裁，否则 5s 空闲就把预触块放掉了
    if (g_seg_closed || g_tex_stg_bytes <= g_tex_stg_idle || !g_tex_stg_last_ns) return;
    if (now_ns() - g_tex_stg_last_ns < 5000000000ull) return;
    struct nvn_gpu_buf_s *evict[TEX_STG_SLOTS]; uint32_t nevict = 0;
    while (g_tex_nstg > 0 && g_tex_stg_bytes > g_tex_stg_idle && nevict < TEX_STG_SLOTS) tex_stg_evict_one_locked(&evict[nevict++]);
    if (!nevict) return;
    pthread_mutex_unlock(&g_seg_mu);
    uint64_t freed = 0;
    for (uint32_t i = 0; i < nevict; i++) {
        struct nvn_gpu_buf_s *e = evict[i];
        freed += e->bytes;
        pthread_mutex_lock(&g_mu); unlink_buf_locked(&g, e); pthread_mutex_unlock(&g_mu);
        if (e->mapped) vkUnmapMemory(g.d, e->memory);
        if (e->buffer) vkDestroyBuffer(g.d, e->buffer, NULL);
        if (e->memory) vkFreeMemory(g.d, e->memory, NULL);
        free(e);
        __atomic_fetch_add(&g_tp_stat[TP_STG_EVICT], 1, __ATOMIC_RELAXED);
    }
    if (freed) {
        char m[160];
        snprintf(m, sizeof m, "暂存空闲裁剪：释放 %u 块 %llu MB（高水位 %llu MB / 低水位 %llu MB）",
                 nevict, (unsigned long long)(freed >> 20), (unsigned long long)(g_tex_stg_high >> 20), (unsigned long long)(g_tex_stg_idle >> 20));
        nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", m);
    }
    pthread_mutex_lock(&g_seg_mu);
}
void tex_stg_tick(void) {
    static uint64_t next;   // 多线程只用来降频，竞争无害；原子读写免 TSan 报数据竞争
    const uint64_t now = now_ns();
    if (now < __atomic_load_n(&next, __ATOMIC_RELAXED)) return;
    __atomic_store_n(&next, now + 1000000000ull, __ATOMIC_RELAXED);   // 每秒最多看一次；真正 trim 仍要 5s 空闲
    pthread_mutex_lock(&g_seg_mu);
    tex_stg_trim_locked();
    pthread_mutex_unlock(&g_seg_mu);
}
static int tex_stg_give(struct nvn_gpu_buf_s *b) {
    if (!g.tex_upload_pool || !b || !b->mapped || !seg_reuse_on() || !tex_stg_is_bucket(b->bytes)) return 0;
    struct nvn_gpu_buf_s *evict[TEX_STG_SLOTS];
    uint32_t nevict = 0;
    int kept = 0;
    pthread_mutex_lock(&g_seg_mu);
    if (!g_seg_closed && b->bytes <= g_tex_stg_high) {
        while (g_tex_nstg > 0 && (g_tex_nstg >= TEX_STG_SLOTS || g_tex_stg_bytes + b->bytes > g_tex_stg_high)) {
            struct nvn_gpu_buf_s *old = NULL; tex_stg_evict_one_locked(&old); if (old) evict[nevict++] = old;
        }
        g_tex_stg[g_tex_nstg++] = b;
        g_tex_stg_bytes += b->bytes;
        g_tex_stg_last_ns = now_ns();
        kept = 1;
    }
    pthread_mutex_unlock(&g_seg_mu);
    if (nevict) {
        nvn_vk_dbg_stg_evict_hook_fn hook = atomic_load_explicit(&g_dbg_stg_evict_hook, memory_order_acquire);
        if (hook) hook(atomic_load_explicit(&g_dbg_stg_evict_hook_user, memory_order_acquire));
    }
    for (uint32_t i = 0; i < nevict; i++) {
        struct nvn_gpu_buf_s *e = evict[i];
        pthread_mutex_lock(&g_mu);
        unlink_buf_locked(&g, e);
        pthread_mutex_unlock(&g_mu);
        if (e->mapped) vkUnmapMemory(g.d, e->memory);
        if (e->buffer) vkDestroyBuffer(g.d, e->buffer, NULL);
        if (e->memory) vkFreeMemory(g.d, e->memory, NULL);
        free(e);
        __atomic_fetch_add(&g_tp_stat[TP_STG_EVICT], 1, __ATOMIC_RELAXED);
    }
    return kept;
}

// 会话开启预触：只按堆分档的字节数分配 16MB 块，逐页写 1 字节触发物理页映射（不 memset 全块）。
// VK_EXT_memory_budget 可用且剩余 < 预触量×3 时缩减/跳过；任何分配失败只停预触，不报错、不崩。
static void tex_stg_prewarm(void) {
    if (!g.tex_upload_pool || !g_open || !g_tex_stg_pre || !seg_reuse_on()) return;
    uint64_t want = g_tex_stg_pre;
    uint64_t use = 0, bud = 0;
    if (nvn_gpu_memory_budget(&use, &bud) && bud > use) {
        const uint64_t avail = bud - use;
        if (avail < want * 3) want = (avail / 3) & ~(TEX_STG_MAX - 1);
    }
    uint64_t made_n = 0;
    for (uint64_t made = 0; made + TEX_STG_MAX <= want; made += TEX_STG_MAX) {
        nvn_gpu_err e = {0};
        nvn_gpu_buf b = NULL;
        if (!nvn_gpu_ok(buf_create_impl(TEX_STG_MAX, NVN_GPU_MEM_SHARED, NULL, stg_cached_policy(), NVK_MA_STAGING, &b, &e)) || !b || !b->mapped) {
            if (b) nvn_gpu_buf_release(b, NULL, NULL);
            break;
        }
        volatile uint8_t *p = b->mapped;
        for (uint64_t o = 0; o < b->bytes; o += 4096) p[o] = 0;   // 每页一次写：触发物理页映射，不搬整块
        if (!tex_stg_give(b)) { nvn_gpu_buf_release(b, NULL, NULL); break; }
        made_n++;
    }
    { char m[160];
      snprintf(m, sizeof m, "暂存预触：计划 %llu MB，实际 %llu 块 %llu MB（堆分档 高 %llu / 预 %llu / 低 %llu MB）",
               (unsigned long long)(g_tex_stg_pre >> 20), (unsigned long long)made_n, (unsigned long long)((made_n * TEX_STG_MAX) >> 20),
               (unsigned long long)(g_tex_stg_high >> 20), (unsigned long long)(g_tex_stg_pre >> 20), (unsigned long long)(g_tex_stg_idle >> 20));
      nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", m); }
}

// 只给宿主 vk 夹具：临时改高/低水位（0 = 不改），以及把最近使用时刻推老后立即 trim。
void nvn_vk_dbg_stg_cap(uint64_t high, uint64_t idle) {
    if (high) g_tex_stg_high = high;
    if (idle) g_tex_stg_idle = idle;
}
void nvn_vk_dbg_stg_trim(void) {
    pthread_mutex_lock(&g_seg_mu);
    g_tex_stg_last_ns = now_ns() - 6000000000ull;
    tex_stg_trim_locked();
    pthread_mutex_unlock(&g_seg_mu);
}
uint64_t nvn_vk_dbg_stg_bytes(void) {
    pthread_mutex_lock(&g_seg_mu); uint64_t v = g_tex_stg_bytes; pthread_mutex_unlock(&g_seg_mu); return v;
}
void nvn_vk_dbg_stg_spec(uint64_t out[3]) {
    if (!out) return;
    out[0] = g_tex_stg_high; out[1] = g_tex_stg_idle; out[2] = g_tex_stg_pre;
}

static int tex_batch_overlaps(const struct nvn_gpu_cmd_s *c, uint32_t aspect, uint32_t level, uint32_t layer,
                              VkOffset3D o, VkExtent3D e) {
    const int32_t x0 = o.x, y0 = o.y, z0 = o.z;
    const int32_t x1 = o.x + (int32_t)e.width;
    const int32_t y1 = o.y + (int32_t)e.height;
    const int32_t z1 = o.z + (int32_t)e.depth;
    for (uint32_t i = 0; i < c->tb_nranges; i++) {
        if ((c->tb_ranges[i].aspect & aspect) &&
            c->tb_ranges[i].level == level &&
            c->tb_ranges[i].layer == layer &&
            x0 < c->tb_ranges[i].x1 && c->tb_ranges[i].x0 < x1 &&
            y0 < c->tb_ranges[i].y1 && c->tb_ranges[i].y0 < y1 &&
            z0 < c->tb_ranges[i].z1 && c->tb_ranges[i].z0 < z1)
            return 1;
    }
    return 0;
}

static void tex_batch_emit_copies(struct nvn_gpu_cmd_s *c) {
    if (!c->tb_n || !c->tb_dst) return;
    vkCmdCopyBufferToImage(c->cb, c->tb_src, c->tb_dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, c->tb_n, c->tb_reg);
    pd_stamp(c, c->tb_dst);
    __atomic_fetch_add(&g_tp_stat[TP_COPY_CMD], 1, __ATOMIC_RELAXED);
    c->tb_n = 0;
    c->tb_src = VK_NULL_HANDLE;
}

static void tex_batch_waw_barrier(struct nvn_gpu_cmd_s *c, struct nvn_gpu_tex_s *t) {
    VkImageMemoryBarrier ib;
    memset(&ib, 0, sizeof ib);
    ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = t->image;
    ib.subresourceRange = (VkImageSubresourceRange){t->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &ib);
    __atomic_fetch_add(&g_tp_stat[TP_IMG_BAR], 1, __ATOMIC_RELAXED);
}

static void tex_batch_flush(struct nvn_gpu_cmd_s *c) {
    if (!c->tb_active) return;
    if (c->open_att_n) open_att_flush(c, PO_STAT_FLUSH_OTHER);
    struct nvn_gpu_tex_s *dst = c->tb_dst;
    tex_batch_emit_copies(c);
    // 先清 tb_active 再调 image_barrier，防止 image_barrier_from 递归调用 tex_batch_flush
    c->tb_active = 0;
    c->tb_dst = NULL;
    c->tb_nranges = 0;
    if (dst) {
        image_barrier(c, dst, VK_IMAGE_LAYOUT_GENERAL);
        __atomic_fetch_add(&g_tp_stat[TP_IMG_BAR], 1, __ATOMIC_RELAXED);
    }
}

// 解排批次已持有目标贴图，普通上传由 tex_batch_record 补取。两条路径都要持有源缓冲。
static void tex_batch_record_kept_tex(struct nvn_gpu_cmd_s *c, struct nvn_gpu_buf_s *b, struct nvn_gpu_tex_s *t,
                                      const VkBufferImageCopy *bc) {
    __atomic_fetch_add(&g_tp_stat[TP_UPLOADS], 1, __ATOMIC_RELAXED);
    if (c->tb_active && c->tb_dst != t) tex_batch_flush(c);
    const uint32_t aspect = (uint32_t)bc->imageSubresource.aspectMask;
    const uint32_t level = bc->imageSubresource.mipLevel;
    const uint32_t layer = bc->imageSubresource.baseArrayLayer;
    if (!c->tb_active) {
        if (lay_cur(c, t) == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            tex_batch_waw_barrier(c, t);
        } else {
            image_barrier(c, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            __atomic_fetch_add(&g_tp_stat[TP_IMG_BAR], 1, __ATOMIC_RELAXED);
        }
        c->tb_active = 1;
        c->tb_dst = t;
    } else {
        int need_waw = 0;
        if (tex_batch_overlaps(c, aspect, level, layer, bc->imageOffset, bc->imageExtent)) need_waw = 1;
        if (need_waw || c->tb_nranges >= TB_RANGE_MAX) {
            tex_batch_emit_copies(c);
            tex_batch_waw_barrier(c, t);
            if (need_waw) __atomic_fetch_add(&g_tp_stat[TP_WAW], 1, __ATOMIC_RELAXED);
            c->tb_nranges = 0;
        }
    }
    if (c->tb_n > 0 && (c->tb_src != b->buffer || c->tb_n >= TB_REG_MAX))
        tex_batch_emit_copies(c);
    if (!c->tb_n) c->tb_src = b->buffer;
    c->tb_reg[c->tb_n++] = *bc;
    c->tb_ranges[c->tb_nranges].aspect = aspect;
    c->tb_ranges[c->tb_nranges].level = level;
    c->tb_ranges[c->tb_nranges].layer = layer;
    c->tb_ranges[c->tb_nranges].x0 = bc->imageOffset.x;
    c->tb_ranges[c->tb_nranges].y0 = bc->imageOffset.y;
    c->tb_ranges[c->tb_nranges].z0 = bc->imageOffset.z;
    c->tb_ranges[c->tb_nranges].x1 = bc->imageOffset.x + (int32_t)bc->imageExtent.width;
    c->tb_ranges[c->tb_nranges].y1 = bc->imageOffset.y + (int32_t)bc->imageExtent.height;
    c->tb_ranges[c->tb_nranges].z1 = bc->imageOffset.z + (int32_t)bc->imageExtent.depth;
    c->tb_nranges++;
    cmd_ref(c, b, REF_BUF);
}

static void tex_batch_record(struct nvn_gpu_cmd_s *c, struct nvn_gpu_buf_s *b, struct nvn_gpu_tex_s *t,
                             const VkBufferImageCopy *bc) {
    tex_batch_record_kept_tex(c, b, t, bc);
    cmd_ref(c, t, REF_TEX);
}

// 只读诊断出口（大块纹理暂存池 + 宿主上传合并，debug.s2a.nvk_tex_upload_pool）
void nvn_vk_dbg_tex_pool_stat(uint64_t out[8], int reset);
void nvn_vk_dbg_tex_pool_stat(uint64_t out[8], int reset) {
    for (int i = 0; i < TP_N; i++) {
        uint64_t v = reset ? __atomic_exchange_n(&g_tp_stat[i], 0, __ATOMIC_RELAXED)
                           : __atomic_load_n(&g_tp_stat[i], __ATOMIC_RELAXED);
        if (out) out[i] = v;
    }
}
