// 上屏画面签名（闲时省电「画面静止」那一条，android/native/idle_pace.c；#3035）。backend_vulkan.c 包含，只在上屏线程（nvn_gpu_present）用。
//   只有 s2a_idle_sig_wanted() 说要时才录（= 已经没有输入 5 秒），游玩时一笔不多录。
//   录法：上屏段开头把源图（上屏视图那一级那一层）逐级对半缩进一张 RGBA8 小 mip 链（线性过滤，对半时 = 2×2 平均，
//     每个源像素都进了均值），最后一级（≤ 64×64）拷进主机可见缓冲；呈现段的栅栏被完成线程等到（g.wsi_done 追上它的序号）后
//     在下一次上屏开头读回、散列，按上屏顺序交给 s2a_idle_note_sig。一个 8×8 的小光标变了，最后一级里对应格子要变 1/4 以上，签名必变。
//   签不了（源是整数 / 深度格式、不能线性缩放、多重采样已在上面拦掉）报 ok=0，闲时按「变了」算，不会误降。
int s2a_idle_sig_wanted(void) __attribute__((weak));
void s2a_idle_note_sig(uint64_t sig, int ok) __attribute__((weak));

enum { ISIG_SLOTS = 3, ISIG_MAX = 64, ISIG_BYTES = ISIG_MAX * ISIG_MAX * 4 };
struct isig_slot { VkBuffer buf; VkDeviceMemory mem; void *map; uint64_t seq; uint32_t w, h; int pending; };
static struct {
    VkImage img; VkDeviceMemory mem; uint32_t w, h, levels;   // 链第 0 级尺寸（源的一半）与级数
    struct isig_slot s[ISIG_SLOTS];
    uint64_t recorded, reported;   // 诊断：录了几帧、交了几帧
} g_isig;

static int isig_slot_open(struct isig_slot *sl) {
    if (sl->buf) return 1;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = ISIG_BYTES, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vkCreateBuffer(g.d, &bi, NULL, &sl->buf) != VK_SUCCESS) { sl->buf = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(g.d, sl->buf, &req);
    uint32_t type = s2a_vk_memory_type(g.dev, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, NULL);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
    if (type == UINT32_MAX || ma_alloc(g.d, &ai, &sl->mem, NVK_MA_OTHER) != VK_SUCCESS ||
        vkBindBufferMemory(g.d, sl->buf, sl->mem, 0) != VK_SUCCESS || vkMapMemory(g.d, sl->mem, 0, ISIG_BYTES, 0, &sl->map) != VK_SUCCESS) {
        vkDestroyBuffer(g.d, sl->buf, NULL); if (sl->mem) vkFreeMemory(g.d, sl->mem, NULL);
        memset(sl, 0, sizeof *sl); return 0;
    }
    return 1;
}

static void isig_chain_close(void) {
    if (g_isig.img) vkDestroyImage(g.d, g_isig.img, NULL);
    if (g_isig.mem) vkFreeMemory(g.d, g_isig.mem, NULL);
    g_isig.img = VK_NULL_HANDLE; g_isig.mem = VK_NULL_HANDLE; g_isig.w = g_isig.h = g_isig.levels = 0;
}

// 会话收尾（backend 关闭、段都完成之后）
static void idle_sig_close(void) {
    isig_chain_close();
    for (int i = 0; i < ISIG_SLOTS; i++) {
        struct isig_slot *sl = &g_isig.s[i];
        if (sl->buf) vkDestroyBuffer(g.d, sl->buf, NULL);
        if (sl->mem) vkFreeMemory(g.d, sl->mem, NULL);   // 释放即解除映射
    }
    memset(&g_isig, 0, sizeof g_isig);
}

static int isig_any_pending(void) {
    for (int i = 0; i < ISIG_SLOTS; i++) if (g_isig.s[i].pending) return 1;
    return 0;
}

// 源 w×h → 链第 0 级 ceil(w/2)×ceil(h/2)，一直对半到两边都 ≤ 64
static int isig_chain_for(uint32_t w, uint32_t h) {
    uint32_t w0 = (w + 1) / 2, h0 = (h + 1) / 2, levels = 1;
    for (uint32_t x = w0, y = h0; x > ISIG_MAX || y > ISIG_MAX; levels++) { x = (x + 1) / 2; y = (y + 1) / 2; }
    if (g_isig.img && g_isig.w == w0 && g_isig.h == h0) return 1;
    if (isig_any_pending()) return 0;   // 旧链可能还在在途的呈现段里用：这帧不录，等它们都完成
    isig_chain_close();
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {w0, h0, 1}, .mipLevels = levels, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    if (vkCreateImage(g.d, &ci, NULL, &g_isig.img) != VK_SUCCESS) { g_isig.img = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements req; vkGetImageMemoryRequirements(g.d, g_isig.img, &req);
    uint32_t type = s2a_vk_memory_type(g.dev, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL);
    if (type == UINT32_MAX) type = s2a_vk_memory_type(g.dev, req.memoryTypeBits, 0, NULL);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
    if (type == UINT32_MAX || ma_alloc(g.d, &ai, &g_isig.mem, NVK_MA_OTHER) != VK_SUCCESS || vkBindImageMemory(g.d, g_isig.img, g_isig.mem, 0) != VK_SUCCESS) {
        isig_chain_close(); return 0;
    }
    g_isig.w = w0; g_isig.h = h0; g_isig.levels = levels;
    return 1;
}

// 上屏开头：已完成的签名按序号顺序读回、散列、交出
static void idle_sig_collect(void) {
    if (!s2a_idle_note_sig) return;
    pthread_mutex_lock(&g_mu); const uint64_t done = g.wsi_done; pthread_mutex_unlock(&g_mu);
    for (;;) {
        struct isig_slot *best = NULL;
        for (int i = 0; i < ISIG_SLOTS; i++) {
            struct isig_slot *sl = &g_isig.s[i];
            if (sl->pending && sl->seq && sl->seq <= done && (!best || sl->seq < best->seq)) best = sl;
        }
        if (!best) return;
        uint64_t h = 1469598103934665603ULL;   // FNV-1a 64，连尺寸一起散列
        const uint32_t dim[2] = {best->w, best->h};
        for (size_t i = 0; i < sizeof dim; i++) { h ^= ((const uint8_t *)dim)[i]; h *= 1099511628211ULL; }
        const uint8_t *p = best->map; const size_t n = (size_t)best->w * best->h * 4;
        for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
        best->pending = 0; best->seq = 0;
        g_isig.reported++;
        s2a_idle_note_sig(h, 1);
    }
}

static void isig_level_barrier(VkCommandBuffer cb, uint32_t level, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da) {
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = sa, .dstAccessMask = da,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = g_isig.img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, level == UINT32_MAX ? VK_REMAINING_MIP_LEVELS : 1, 0, 1}};
    if (level == UINT32_MAX) b.subresourceRange.baseMipLevel = 0;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

// 在呈现段 c 开头录一帧签名；返回占用的槽（提交成功后由调用方填序号），不录 / 录不了返回 NULL（录不了已报 ok=0）
static struct isig_slot *idle_sig_record(struct nvn_gpu_cmd_s *c, const nvn_gpu_present_desc *d, const VkFormatProperties *fp) {
    if (!s2a_idle_sig_wanted || !s2a_idle_note_sig || !s2a_idle_sig_wanted()) return NULL;
    struct nvn_gpu_view_s *v = d->src; struct nvn_gpu_tex_s *st = v->tex;
    nvn_fmt_info fi;
    const int can = st->aspect == VK_IMAGE_ASPECT_COLOR_BIT && st->target != NVN_TEXTURE_TARGET_3D &&
        (fp->optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) &&
        nvn_fmt_info_of(st->nvn_format, &fi) && fi.kind != NVN_FMT_UINT && fi.kind != NVN_FMT_SINT;
    if (!can) { s2a_idle_note_sig(0, 0); return NULL; }
    struct isig_slot *sl = NULL;
    for (int i = 0; i < ISIG_SLOTS && !sl; i++) if (!g_isig.s[i].pending) sl = &g_isig.s[i];
    if (!sl) return NULL;   // 三帧都还在途：这帧不录（不算变也不算不变）
    uint32_t w = st->w >> v->base_level, h = st->h >> v->base_level;
    if (!w) w = 1;
    if (!h) h = 1;
    if (!isig_slot_open(sl) || !isig_chain_for(w, h)) return NULL;
    VkCommandBuffer cb = c->cb;
    image_barrier(c, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    // 整条链丢内容转写；上一帧的拷贝读 / 缩放读按提交顺序先于本屏障
    isig_level_barrier(cb, UINT32_MAX, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    uint32_t sw = w, sh = h, dw = g_isig.w, dh = g_isig.h;
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, v->base_level, v->base_layer, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}};
    bl.srcOffsets[1] = (VkOffset3D){(int32_t)sw, (int32_t)sh, 1}; bl.dstOffsets[1] = (VkOffset3D){(int32_t)dw, (int32_t)dh, 1};
    vkCmdBlitImage(cb, st->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_isig.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
    for (uint32_t l = 1; l < g_isig.levels; l++) {
        isig_level_barrier(cb, l - 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        sw = dw; sh = dh; dw = (dw + 1) / 2; dh = (dh + 1) / 2;
        VkImageBlit b2 = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l - 1, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1}};
        b2.srcOffsets[1] = (VkOffset3D){(int32_t)sw, (int32_t)sh, 1}; b2.dstOffsets[1] = (VkOffset3D){(int32_t)dw, (int32_t)dh, 1};
        vkCmdBlitImage(cb, g_isig.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_isig.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b2, VK_FILTER_LINEAR);
    }
    const uint32_t last = g_isig.levels - 1;
    isig_level_barrier(cb, last, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy rg = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, last, 0, 1}, .imageExtent = {dw, dh, 1}};
    vkCmdCopyImageToBuffer(cb, g_isig.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sl->buf, 1, &rg);
    VkBufferMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = sl->buf, .size = VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &hb, 0, NULL);
    image_barrier(c, st, VK_IMAGE_LAYOUT_GENERAL);   // 源图回常驻布局，下面各合成路径照原样从 GENERAL 起
    sl->w = dw; sl->h = dh; sl->seq = 0; sl->pending = 1;
    g_isig.recorded++;
    return sl;
}
