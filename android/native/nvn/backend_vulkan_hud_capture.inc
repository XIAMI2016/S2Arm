// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// 上屏画面小块回读（HUD 区块，#2625 接手）：只给触屏布局声明了 behavior.hud 的游戏用（TouchPadView 调
//   NativeBridge.configureHudCapture 打开）；没声明的游戏从不打开，上屏路径只多一次原子读（g_hud_enabled_fast == 0
//   就在 hud_capture_record 第一行返回 0）：不录任何命令、不多拷贝、不多屏障，命令缓冲与改前逐条相同。
//   打开时：在 nvn_gpu_present() 同一命令缓冲内，每隔 stride_frames 帧将源帧中的 K 个归一化区块（最多 10 个）
//   通过单次 vkCmdBlitImage 缩放到小条带图（K*tile_px × tile_px），再 vkCmdCopyImageToBuffer 到
//   3 槽 HOST_VISIBLE 暂存环；挂现有呈现段 seg->fence，由 worker 线程异步完成拷贝并递增 g_hud.snap_seq。
//   呈现线程不等（无 vkQueueWaitIdle）。宿主日志：开 / 关各一行「hud capture: on|off」，首份回读一行「hud capture: first snapshot」。
#include <math.h>

enum {
    HUD_CAP_MAX_SLOTS = 10,
    HUD_CAP_RING = 3,
    HUD_CAP_MIN_TILE = 16,
    HUD_CAP_MAX_TILE = 128,
};

struct hud_cap_ring_slot {
    VkImage image;
    VkDeviceMemory image_mem;
    VkBuffer buffer;
    VkDeviceMemory buffer_mem;
    VkMemoryPropertyFlags buffer_mem_flags;
    void *mapped;
    VkDeviceSize bytes;
    VkFormat format;
    uint32_t count;
    uint32_t tile_px;
    uint64_t cfg_gen;
    int in_flight;
};

static pthread_mutex_t g_hud_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_hud_enabled_fast;   // 原子快路径标志，关闭时 present 零加锁
static struct {
    int enabled;
    uint32_t count;
    uint32_t tile_px;
    uint32_t stride_frames;
    float uv[HUD_CAP_MAX_SLOTS * 4];
    uint64_t cfg_gen;
    uint64_t frame_tick;
    uint32_t next_slot;
    struct hud_cap_ring_slot ring[HUD_CAP_RING];
    VkPhysicalDevice srgb_dst_phys;
    int srgb_dst_ok;
    uint8_t *snap_buf[2];
    size_t snap_cap[2];
    int snap_front;
    size_t snap_bytes;
    uint64_t snap_seq;
    uint64_t cfg_seq0;   // snap_seq when the current configuration started (first-snapshot log)
} g_hud;

static void hud_cap_destroy_slot(struct hud_cap_ring_slot *sl) {
    if (!sl) return;
    if (g.d) {
        if (sl->mapped && sl->buffer_mem) vkUnmapMemory(g.d, sl->buffer_mem);
        if (sl->buffer) vkDestroyBuffer(g.d, sl->buffer, NULL);
        if (sl->buffer_mem) vkFreeMemory(g.d, sl->buffer_mem, NULL);
        if (sl->image) vkDestroyImage(g.d, sl->image, NULL);
        if (sl->image_mem) vkFreeMemory(g.d, sl->image_mem, NULL);
    }
    memset(sl, 0, sizeof *sl);
}

static int hud_cap_ensure_slot(struct hud_cap_ring_slot *sl, uint32_t count, uint32_t tile_px, VkFormat fmt) {
    const uint32_t w = count * tile_px;
    const uint32_t h = tile_px;
    const VkDeviceSize bytes = (VkDeviceSize)w * (VkDeviceSize)h * 4u;
    if (sl->image && sl->buffer && sl->mapped && sl->count == count && sl->tile_px == tile_px && sl->format == fmt && sl->bytes == bytes) {
        return 1;
    }
    hud_cap_destroy_slot(sl);
    if (!g.d || !g.dev) return 0;

    VkImageCreateInfo ici;
    memset(&ici, 0, sizeof ici);
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = (VkExtent3D){w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g.d, &ici, NULL, &sl->image) != VK_SUCCESS) {
        hud_cap_destroy_slot(sl);
        return 0;
    }
    VkMemoryRequirements ireq;
    vkGetImageMemoryRequirements(g.d, sl->image, &ireq);
    uint32_t itype = s2a_vk_memory_type(g.dev, ireq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL);
    if (itype == UINT32_MAX) itype = s2a_vk_memory_type(g.dev, ireq.memoryTypeBits, 0, NULL);
    VkMemoryAllocateInfo iai;
    memset(&iai, 0, sizeof iai);
    iai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    iai.allocationSize = ireq.size;
    iai.memoryTypeIndex = itype;
    if (itype == UINT32_MAX || ma_alloc(g.d, &iai, &sl->image_mem, NVK_MA_WSI) != VK_SUCCESS ||
        vkBindImageMemory(g.d, sl->image, sl->image_mem, 0) != VK_SUCCESS) {
        hud_cap_destroy_slot(sl);
        return 0;
    }

    VkBufferCreateInfo bci;
    memset(&bci, 0, sizeof bci);
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(g.d, &bci, NULL, &sl->buffer) != VK_SUCCESS) {
        hud_cap_destroy_slot(sl);
        return 0;
    }
    VkMemoryRequirements breq;
    vkGetBufferMemoryRequirements(g.d, sl->buffer, &breq);
    VkMemoryPropertyFlags bflags = 0;
    uint32_t btype = s2a_vk_memory_type(g.dev, breq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &bflags);
    if (btype == UINT32_MAX) {
        btype = s2a_vk_memory_type(g.dev, breq.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &bflags);
    }
    if (btype == UINT32_MAX) {
        btype = s2a_vk_memory_type(g.dev, breq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &bflags);
    }
    VkMemoryAllocateInfo bai;
    memset(&bai, 0, sizeof bai);
    bai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    bai.allocationSize = breq.size;
    bai.memoryTypeIndex = btype;
    if (btype == UINT32_MAX || ma_alloc(g.d, &bai, &sl->buffer_mem, NVK_MA_WSI) != VK_SUCCESS ||
        vkBindBufferMemory(g.d, sl->buffer, sl->buffer_mem, 0) != VK_SUCCESS ||
        vkMapMemory(g.d, sl->buffer_mem, 0, bytes, 0, &sl->mapped) != VK_SUCCESS) {
        hud_cap_destroy_slot(sl);
        return 0;
    }
    sl->buffer_mem_flags = bflags;
    sl->bytes = bytes;
    sl->format = fmt;
    sl->count = count;
    sl->tile_px = tile_px;
    return 1;
}

static VkFormat hud_cap_pick_format(const struct nvn_gpu_tex_s *st) {
    nvn_fmt_info info;
    const int src_srgb = (nvn_fmt_info_of(st->nvn_format, &info) && info.srgb) ||
                         st->format == VK_FORMAT_R8G8B8A8_SRGB ||
                         st->format == VK_FORMAT_B8G8R8A8_SRGB ||
                         st->format == VK_FORMAT_R16G16B16A16_SFLOAT;
    if (src_srgb) {
        if (g_hud.srgb_dst_phys != g.phys) {
            VkFormatProperties dfp;
            vkGetPhysicalDeviceFormatProperties(g.phys, VK_FORMAT_R8G8B8A8_SRGB, &dfp);
            const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
            g_hud.srgb_dst_ok = (dfp.optimalTilingFeatures & need) == need;
            g_hud.srgb_dst_phys = g.phys;
        }
        if (g_hud.srgb_dst_ok) return VK_FORMAT_R8G8B8A8_SRGB;
    }
    return VK_FORMAT_R8G8B8A8_UNORM;
}

static uint8_t hud_capture_record(struct nvn_gpu_cmd_s *c, struct nvn_gpu_surface_s *s,
                                  struct nvn_gpu_tex_s *st, const nvn_gpu_present_desc *d,
                                  const VkFormatProperties *fp, int keep_src_transfer_src) {
    if (!__atomic_load_n(&g_hud_enabled_fast, __ATOMIC_RELAXED)) return 0;
    if (!c || !s || !st || !d || !d->src || g.device_lost || !g.d) return 0;

    struct easu_rects rect;
    if (!wsi_blit_rects(d->src, s->logical_extent, d->crop, d->dst, &rect)) return 0;
    if (rect.sw <= 0 || rect.sh <= 0) return 0;

    uint32_t count = 0, tile_px = 0;
    uint64_t cfg_gen = 0;
    float uv[HUD_CAP_MAX_SLOTS * 4];
    int picked = -1;

    pthread_mutex_lock(&g_hud_mu);
    if (!g_hud.enabled || g_hud.count == 0) {
        pthread_mutex_unlock(&g_hud_mu);
        return 0;
    }
    const uint64_t tick = g_hud.frame_tick++;
    if (g_hud.stride_frames > 1 && (tick % g_hud.stride_frames) != 0) {
        pthread_mutex_unlock(&g_hud_mu);
        return 0;
    }
    for (uint32_t k = 0; k < HUD_CAP_RING; k++) {
        uint32_t idx = (g_hud.next_slot + k) % HUD_CAP_RING;
        if (!g_hud.ring[idx].in_flight) {
            picked = (int)idx;
            g_hud.next_slot = (idx + 1u) % HUD_CAP_RING;
            g_hud.ring[idx].in_flight = 1;
            g_hud.ring[idx].cfg_gen = g_hud.cfg_gen;
            break;
        }
    }
    if (picked < 0) {
        pthread_mutex_unlock(&g_hud_mu);
        return 0;
    }
    count = g_hud.count;
    tile_px = g_hud.tile_px;
    cfg_gen = g_hud.cfg_gen;
    memcpy(uv, g_hud.uv, sizeof(float) * 4u * count);
    pthread_mutex_unlock(&g_hud_mu);

    struct hud_cap_ring_slot *sl = &g_hud.ring[picked];
    const VkFormat dst_fmt = hud_cap_pick_format(st);
    if (!hud_cap_ensure_slot(sl, count, tile_px, dst_fmt)) {
        pthread_mutex_lock(&g_hud_mu);
        sl->in_flight = 0;
        pthread_mutex_unlock(&g_hud_mu);
        return 0;
    }
    sl->cfg_gen = cfg_gen;

    VkImageBlit blits[HUD_CAP_MAX_SLOTS];
    memset(blits, 0, sizeof blits);
    const int32_t min_x = rect.sx, max_x = rect.sx + rect.sw;
    const int32_t min_y = rect.sy, max_y = rect.sy + rect.sh;
    for (uint32_t i = 0; i < count; i++) {
        const float u0 = uv[i * 4u + 0u];
        const float v0 = uv[i * 4u + 1u];
        const float u1 = uv[i * 4u + 2u];
        const float v1 = uv[i * 4u + 3u];
        int32_t sx0 = rect.sx + (int32_t)lroundf(u0 * (float)rect.sw);
        int32_t sx1 = rect.sx + (int32_t)lroundf(u1 * (float)rect.sw);
        if (sx0 < min_x) sx0 = min_x;
        if (sx0 > max_x - 1) sx0 = max_x - 1;
        if (sx1 <= sx0) sx1 = sx0 + 1;
        if (sx1 > max_x) sx1 = max_x;

        int32_t sy0, sy1;
        if (d->flip_y) {
            // flip_y 时源图底边对应视觉顶部 (v=0)，顶边对应视觉底部 (v=1)；令 sy0 > sy1 让硬件 blit 自动正置输出
            sy0 = max_y - (int32_t)lroundf(v0 * (float)rect.sh);
            sy1 = max_y - (int32_t)lroundf(v1 * (float)rect.sh);
            if (sy0 > max_y) sy0 = max_y;
            if (sy0 < min_y + 1) sy0 = min_y + 1;
            if (sy1 >= sy0) sy1 = sy0 - 1;
            if (sy1 < min_y) sy1 = min_y;
        } else {
            sy0 = rect.sy + (int32_t)lroundf(v0 * (float)rect.sh);
            sy1 = rect.sy + (int32_t)lroundf(v1 * (float)rect.sh);
            if (sy0 < min_y) sy0 = min_y;
            if (sy0 > max_y - 1) sy0 = max_y - 1;
            if (sy1 <= sy0) sy1 = sy0 + 1;
            if (sy1 > max_y) sy1 = max_y;
        }

        blits[i].srcSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, d->src->base_level, d->src->base_layer, 1};
        blits[i].srcOffsets[0] = (VkOffset3D){sx0, sy0, 0};
        blits[i].srcOffsets[1] = (VkOffset3D){sx1, sy1, 1};
        blits[i].dstSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blits[i].dstOffsets[0] = (VkOffset3D){(int32_t)(i * tile_px), 0, 0};
        blits[i].dstOffsets[1] = (VkOffset3D){(int32_t)((i + 1u) * tile_px), (int32_t)tile_px, 1};
    }

    cmd_ref(c, d->src, REF_VIEW);
    if (!keep_src_transfer_src) image_barrier(c, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    wsi_swap_barrier(c->cb, sl->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     0, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkFilter filt = (fp->optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
                              ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    vkCmdBlitImage(c->cb, st->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   sl->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, blits, filt);
    wsi_swap_barrier(c->cb, sl->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy region;
    memset(&region, 0, sizeof region);
    region.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = (VkExtent3D){count * tile_px, tile_px, 1};
    vkCmdCopyImageToBuffer(c->cb, sl->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sl->buffer, 1, &region);
    VkBufferMemoryBarrier bmb;
    memset(&bmb, 0, sizeof bmb);
    bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bmb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bmb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    bmb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bmb.buffer = sl->buffer;
    bmb.offset = 0;
    bmb.size = sl->bytes;
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, NULL, 1, &bmb, 0, NULL);
    if (!keep_src_transfer_src) image_barrier(c, st, VK_IMAGE_LAYOUT_GENERAL);
    return (uint8_t)(picked + 1);
}

static void hud_capture_abort(uint8_t slot_1based) {
    if (!slot_1based || slot_1based > HUD_CAP_RING) return;
    pthread_mutex_lock(&g_hud_mu);
    g_hud.ring[slot_1based - 1u].in_flight = 0;
    pthread_mutex_unlock(&g_hud_mu);
}

static void hud_capture_complete(uint8_t slot_1based, int failed) {
    if (!slot_1based || slot_1based > HUD_CAP_RING) return;
    struct hud_cap_ring_slot *sl = &g_hud.ring[slot_1based - 1u];
    if (!failed && sl->mapped && sl->bytes > 0) {
        if (!(sl->buffer_mem_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) && g.d && sl->buffer_mem) {
            VkMappedMemoryRange rng;
            memset(&rng, 0, sizeof rng);
            rng.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
            rng.memory = sl->buffer_mem;
            rng.offset = 0;
            rng.size = VK_WHOLE_SIZE;
            vkInvalidateMappedMemoryRanges(g.d, 1, &rng);
        }
        const size_t nbytes = (size_t)sl->bytes;
        uint8_t *dst = NULL;
        int back = 0;
        uint64_t slot_gen = sl->cfg_gen;
        pthread_mutex_lock(&g_hud_mu);
        if (g_hud.enabled && slot_gen == g_hud.cfg_gen) {
            back = 1 - g_hud.snap_front;
            if (g_hud.snap_cap[back] < nbytes) {
                uint8_t *nb = realloc(g_hud.snap_buf[back], nbytes);
                if (nb) {
                    g_hud.snap_buf[back] = nb;
                    g_hud.snap_cap[back] = nbytes;
                }
            }
            if (g_hud.snap_buf[back] && g_hud.snap_cap[back] >= nbytes) dst = g_hud.snap_buf[back];
        }
        pthread_mutex_unlock(&g_hud_mu);
        if (dst) {
            // 锁外完成 ~147 KB 像素拷贝并强制 Alpha=0xFF，仅在翻页指针时短持 g_hud_mu
            const uint32_t *src32 = (const uint32_t *)sl->mapped;
            uint32_t *dst32 = (uint32_t *)dst;
            const size_t npix = nbytes / 4u;
            for (size_t i = 0; i < npix; i++) dst32[i] = src32[i] | 0xFF000000u;
        }
        pthread_mutex_lock(&g_hud_mu);
        int first = 0;
        if (dst && g_hud.enabled && slot_gen == g_hud.cfg_gen) {
            g_hud.snap_front = back;
            g_hud.snap_bytes = nbytes;
            first = g_hud.snap_seq == g_hud.cfg_seq0;
            g_hud.snap_seq++;
        }
        sl->in_flight = 0;
        pthread_mutex_unlock(&g_hud_mu);
        if (first) {
            char b[96]; snprintf(b, sizeof b, "hud capture: first snapshot bytes=%zu", nbytes);
            nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
        }
        return;
    }
    pthread_mutex_lock(&g_hud_mu);
    sl->in_flight = 0;
    pthread_mutex_unlock(&g_hud_mu);
}

static void hud_capture_close(void) {
    // nvn_gpu_close 此时已 join worker 且无在途 present 段，销毁 3 槽 Vulkan 显存对象安全无竞争
    pthread_mutex_lock(&g_hud_mu);
    for (uint32_t i = 0; i < HUD_CAP_RING; i++) {
        hud_cap_destroy_slot(&g_hud.ring[i]);
    }
    g_hud.srgb_dst_phys = VK_NULL_HANDLE;
    g_hud.srgb_dst_ok = 0;
    g_hud.snap_bytes = 0;
    pthread_mutex_unlock(&g_hud_mu);
}

__attribute__((visibility("default")))
void s2a_nvk_hud_configure(int enabled, const float *uv4, int count, int tile_px, int stride_frames) {
    pthread_mutex_lock(&g_hud_mu);
    if (!enabled || !uv4 || count <= 0) {
        const int was = g_hud.enabled;
        g_hud.enabled = 0;
        g_hud.count = 0;
        g_hud.snap_bytes = 0;
        g_hud.cfg_gen++;
        __atomic_store_n(&g_hud_enabled_fast, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_hud_mu);
        if (was) nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", "hud capture: off");
        return;
    }
    if (count > HUD_CAP_MAX_SLOTS) count = HUD_CAP_MAX_SLOTS;
    if (tile_px < HUD_CAP_MIN_TILE) tile_px = HUD_CAP_MIN_TILE;
    if (tile_px > HUD_CAP_MAX_TILE) tile_px = HUD_CAP_MAX_TILE;
    if (stride_frames < 1) stride_frames = 1;
    if (stride_frames > 60) stride_frames = 60;

    float clamped[HUD_CAP_MAX_SLOTS * 4];
    for (int i = 0; i < count; i++) {
        float u0 = uv4[i * 4 + 0], v0 = uv4[i * 4 + 1], u1 = uv4[i * 4 + 2], v1 = uv4[i * 4 + 3];
        if (!(u0 >= 0.0f && u0 <= 1.0f)) u0 = 0.0f;
        if (!(v0 >= 0.0f && v0 <= 1.0f)) v0 = 0.0f;
        if (!(u1 >= 0.0f && u1 <= 1.0f)) u1 = 1.0f;
        if (!(v1 >= 0.0f && v1 <= 1.0f)) v1 = 1.0f;
        if (u1 <= u0) { float t = u0; u0 = u1; u1 = t; if (u1 <= u0) u1 = fminf(1.0f, u0 + 0.01f); }
        if (v1 <= v0) { float t = v0; v0 = v1; v1 = t; if (v1 <= v0) v1 = fminf(1.0f, v0 + 0.01f); }
        clamped[i * 4 + 0] = u0;
        clamped[i * 4 + 1] = v0;
        clamped[i * 4 + 2] = u1;
        clamped[i * 4 + 3] = v1;
    }

    const int changed = !g_hud.enabled || g_hud.count != (uint32_t)count ||
                        g_hud.tile_px != (uint32_t)tile_px ||
                        memcmp(g_hud.uv, clamped, sizeof(float) * 4u * (size_t)count) != 0;
    g_hud.enabled = 1;
    g_hud.count = (uint32_t)count;
    g_hud.tile_px = (uint32_t)tile_px;
    g_hud.stride_frames = (uint32_t)stride_frames;
    if (changed) {
        memcpy(g_hud.uv, clamped, sizeof(float) * 4u * (size_t)count);
        g_hud.cfg_gen++;
        g_hud.cfg_seq0 = g_hud.snap_seq;
        g_hud.snap_bytes = 0;
        g_hud.frame_tick = 0;
    }
    __atomic_store_n(&g_hud_enabled_fast, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_hud_mu);
    if (changed) {
        char b[96]; snprintf(b, sizeof b, "hud capture: on count=%d tile=%d stride=%d", count, tile_px, stride_frames);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
    }
}

__attribute__((visibility("default")))
uint64_t s2a_nvk_hud_poll(uint64_t last_seq, uint8_t *dst_rgba, size_t dst_cap) {
    if (!dst_rgba || dst_cap == 0) return last_seq;
    pthread_mutex_lock(&g_hud_mu);
    const uint64_t seq = g_hud.snap_seq;
    uint8_t *front = g_hud.snap_buf[g_hud.snap_front];
    if (seq == last_seq || !g_hud.enabled || g_hud.snap_bytes == 0 || !front || dst_cap < g_hud.snap_bytes) {
        pthread_mutex_unlock(&g_hud_mu);
        return last_seq;
    }
    memcpy(dst_rgba, front, g_hud.snap_bytes);
    pthread_mutex_unlock(&g_hud_mu);
    return seq;
}
