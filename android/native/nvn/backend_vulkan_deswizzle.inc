// Vulkan 1.1 GPU block-linear decode. The source layout is common NVN layout;
// the shader writes a linear buffer, which is copied to the image afterwards.
static void deswizzle_close(void) {
    if (g_deswizzle_count || g_deswizzle_fallbacks) {
        char line[300]; snprintf(line, sizeof line, "GPU 解排：次数=%llu 源字节=%llu 回退=%llu（管线=%llu BC=%llu 格式展开=%llu 深度=%llu 设备上限=%llu）",
            (unsigned long long)g_deswizzle_count, (unsigned long long)g_deswizzle_bytes, (unsigned long long)g_deswizzle_fallbacks,
            (unsigned long long)g_deswizzle_reasons[0], (unsigned long long)g_deswizzle_reasons[1], (unsigned long long)g_deswizzle_reasons[2],
            (unsigned long long)g_deswizzle_reasons[3], (unsigned long long)g_deswizzle_reasons[4]); nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", line);
    }
    if (g_deswizzle.pipe) vkDestroyPipeline(g.d, g_deswizzle.pipe, NULL);
    if (g_deswizzle.module) vkDestroyShaderModule(g.d, g_deswizzle.module, NULL);
    if (g_deswizzle.layout) vkDestroyPipelineLayout(g.d, g_deswizzle.layout, NULL);
    if (g_deswizzle.dsl) vkDestroyDescriptorSetLayout(g.d, g_deswizzle.dsl, NULL);
    memset(&g_deswizzle, 0, sizeof g_deswizzle);
}
static int deswizzle_open(void) {
    if (!nvn_deswizzle_geom || !nvn_deswizzle || !nvn_tex_layout || !nvn_tex_level_offset || !nvn_tex_level_gobs || !&nvn_gob_switch2) return 0;
    VkDescriptorSetLayoutBinding b[2] = {
        { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
    };
    VkDescriptorSetLayoutCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b };
    if (vkCreateDescriptorSetLayout(g.d, &di, NULL, &g_deswizzle.dsl) != VK_SUCCESS) goto bad;
    VkPushConstantRange pr = { .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = 32 };
    VkPipelineLayoutCreateInfo li = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &g_deswizzle.dsl,
                                      .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
    if (vkCreatePipelineLayout(g.d, &li, NULL, &g_deswizzle.layout) != VK_SUCCESS) goto bad;
    VkShaderModuleCreateInfo mi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof nvk_deswizzle_spv, .pCode = nvk_deswizzle_spv };
    if (vkCreateShaderModule(g.d, &mi, NULL, &g_deswizzle.module) != VK_SUCCESS) goto bad;
    VkComputePipelineCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = g_deswizzle.module, .pName = "main" }, .layout = g_deswizzle.layout };
    if (plc_create_aux_compute(&pi, &g_deswizzle.pipe) != VK_SUCCESS) goto bad;
    g_deswizzle.bc_upload = nvn_plat_flag("nvk_bc_gpu_desw", 1) != 0;
    g_deswizzle.batch_on = nvn_plat_flag("nvk_desw_batch", 1) != 0;
    int min_kb = nvn_plat_flag("nvk_desw_min_kb", 16);
    if (min_kb < 0) min_kb = 0;
    if (min_kb > 64) min_kb = 64;
    g_deswizzle.min_bytes = g_deswizzle.batch_on ? (uint64_t)min_kb * 1024u : 0;
    return 1;
bad:
    deswizzle_close(); return 0;
}
uint64_t nvn_gpu_vk_test_deswizzle_count(void) { return __atomic_load_n(&g_deswizzle_count, __ATOMIC_RELAXED); }
uint64_t nvn_gpu_vk_test_deswizzle_fallback_count(void) { return __atomic_load_n(&g_deswizzle_fallbacks, __ATOMIC_RELAXED); }
void nvn_vk_dbg_desw_stat(uint64_t out[8], int reset);
void nvn_vk_dbg_desw_stat(uint64_t out[8], int reset) {
    for (int i = 0; i < 8; i++) {
        uint64_t v = reset ? __atomic_exchange_n(&g_desw_stat[i], 0, __ATOMIC_RELAXED)
                           : __atomic_load_n(&g_desw_stat[i], __ATOMIC_RELAXED);
        if (out) out[i] = v;
    }
}

static void desw_scratch_retire(struct nvn_gpu_cmd_s *c) {
    struct desw_scratch *head = c->desw_scratch;
    c->desw_scratch = NULL;
    c->desw_scratch_used = 0;
    if (!head) return;
    struct desw_scratch *discard = head->next;
    pthread_mutex_lock(&g_mu);
    if (!g.closing && !g.closed && head->buf->bytes <= DESW_BATCH_BYTES &&
        (!g.desw_scratch_spare || g.desw_scratch_spare->buf->bytes < head->buf->bytes)) {
        if (g.desw_scratch_spare) {
            g.desw_scratch_spare->next = discard;
            discard = g.desw_scratch_spare;
        }
        head->next = NULL;
        g.desw_scratch_spare = head;
    } else {
        head->next = discard;
        discard = head;
    }
    pthread_mutex_unlock(&g_mu);
    while (discard) {
        struct desw_scratch *next = discard->next;
        nvn_gpu_buf_release(discard->buf, NULL, NULL);
        free(discard);
        discard = next;
    }
}

static struct desw_scratch *desw_scratch_take(struct nvn_gpu_cmd_s *c, uint64_t bytes) {
    pthread_mutex_lock(&g_mu);
    struct desw_scratch *slot = g.desw_scratch_spare;
    if (slot && slot->buf->bytes >= bytes) g.desw_scratch_spare = NULL;
    else slot = NULL;
    pthread_mutex_unlock(&g_mu);
    if (!slot) {
        slot = malloc(sizeof *slot);
        if (!slot) return NULL;
        uint64_t cap = bytes;
        if (bytes <= DESW_BATCH_BYTES) {
            cap = 512u << 10;
            while (cap < bytes && cap < DESW_BATCH_BYTES) cap *= 2;
            if (cap < bytes) cap = bytes;
        }
        nvn_gpu_err err = {0};
        if (!rc_is(buf_create_impl(cap, NVN_GPU_MEM_DEVICE, NULL, BUF_COHERENT, NVK_MA_OTHER, &slot->buf, &err), NVN_GPU_OK)) {
            free(slot);
            return NULL;
        }
    }
    slot->next = c->desw_scratch;
    c->desw_scratch = slot;
    c->desw_scratch_used = 0;
    return slot;
}

static void desw_batch_flush(struct nvn_gpu_cmd_s *c) {
    const uint32_t n = c->desw_n;
    if (!n) return;
    c->desw_n = 0;
    c->desw_bytes = 0;
    if (!rc_is(c->sticky, NVN_GPU_OK)) return;
    if (c->wb_active) xfer_batch_flush(c);

    struct desw_batch_item *items = c->desw_items;
    uint64_t total_out = 0;
    uint32_t max_align = 4;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t al = items[i].align;
        if (al > max_align) max_align = al;
        total_out = (total_out + al - 1u) & ~(uint64_t)(al - 1u);
        items[i].out_off = total_out;
        total_out += items[i].padded;
    }

    struct nvn_gpu_buf_s *out_buf = NULL;
    uint64_t out_base = 0;
    int reuse = 0, used_scratch = 0;
    if (c->desw_scratch && c->desw_scratch->buf->bytes >= total_out) {
        out_buf = c->desw_scratch->buf;
        reuse = c->desw_scratch_used;
        used_scratch = 1;
    } else {
        struct desw_scratch *slot = desw_scratch_take(c, total_out);
        if (slot) {
            out_buf = slot->buf;
            reuse = 0;
            used_scratch = 1;
        } else {
            nvn_gpu_slice fallback_out = {0};
            nvn_gpu_err e = {0};
            if (!rc_is(nvn_gpu_arena_alloc(c, total_out, max_align, &fallback_out, &e), NVN_GPU_OK)) {
                set_sticky(c, NVN_GPU_E_OOM, "GPU 批解排输出暂存分配失败：%s", e.why);
                return;
            }
            out_buf = fallback_out.buf;
            out_base = fallback_out.off;
        }
    }

    // 若前一批次经 tex_batch_record 挂起的拷图仍在缓冲队列中，须先发拷图再插复用屏障，避免下一波计算覆盖未拷完的输出块。
    if (c->tb_active && c->tb_n) tex_batch_emit_copies(c);

    VkDescriptorBufferInfo bi[DESW_BATCH_MAX * 2];
    VkWriteDescriptorSet wr[DESW_BATCH_MAX * 2];
    for (uint32_t i = 0; i < n; i++) {
        bi[2 * i]     = (VkDescriptorBufferInfo){ items[i].input.buf->buffer, items[i].input.off, items[i].src_padded };
        bi[2 * i + 1] = (VkDescriptorBufferInfo){ out_buf->buffer, out_base + items[i].out_off, items[i].padded };
        wr[2 * i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = items[i].set, .dstBinding = 0,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[2 * i],
        };
        wr[2 * i + 1] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = items[i].set, .dstBinding = 1,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[2 * i + 1],
        };
    }
    vkUpdateDescriptorSets(g.d, 2 * n, wr, 0, NULL);

    VkMemoryBarrier h2c = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT };
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &h2c, 0, NULL, 0, NULL);
    if (reuse) {
        VkBufferMemoryBarrier batch_reuse_barrier = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = out_buf->buffer, .offset = out_base, .size = total_out,
        };
        vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 1, &batch_reuse_barrier, 0, NULL);
        __atomic_add_fetch(&g_desw_stat[3], 1, __ATOMIC_RELAXED);
    }

    // Wave 1: 并行发射本批全部非 BC GPU 解排派发（互不重叠偏移，0 道逐片复用屏障）
    vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_deswizzle.pipe);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t params[8] = {
            items[i].row, items[i].rows, items[i].slices, items[i].h, items[i].d,
            items[i].gobs, (uint32_t)nvn_gob_switch2, (uint32_t)items[i].linear
        };
        vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_deswizzle.layout, 0, 1, &items[i].set, 0, NULL);
        vkCmdPushConstants(c->cb, g_deswizzle.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof params, params);
        vkCmdDispatch(c->cb, items[i].groups, 1, 1);
    }

    // Wave 2: 单道 COMPUTE -> TRANSFER 屏障后统一经 copy_buf_tex_impl 复接 tex_batch_record 合并拷图
    VkBufferMemoryBarrier c2x = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = out_buf->buffer, .offset = out_base, .size = total_out,
    };
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &c2x, 0, NULL);
    es_reset(c); cmd_desc_invalidate(c, 3);
    if (used_scratch) c->desw_scratch_used = 1;
    __atomic_add_fetch(&g_desw_stat[2], 1, __ATOMIC_RELAXED);

    for (uint32_t i = 0; i < n && rc_is(c->sticky, NVN_GPU_OK); i++) {
        copy_buf_tex_impl(c, out_buf, out_base + items[i].out_off, items[i].row, items[i].linear,
                          items[i].tex, items[i].level, items[i].layer, &items[i].region,
                          COPY_FACE_DEFAULT, COPY_SRC_DESWIZZLE_BATCH);
    }
}
// 校验 / 暂存失败不回 sticky（不粘滞整条命令缓冲）：报 rc 交回放层走 CPU 上传，本行日志带原因
static nvn_gpu_rc dwz_fail(int code, const char *why) {
    char b[192]; snprintf(b, sizeof b, "GPU 解排本张未传，回放层走 CPU：%s", why); nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b);
    return (nvn_gpu_rc){ .code = code };
}
static nvn_gpu_rc deswizzle_fallback(struct nvn_gpu_cmd_s *c, struct nvn_gpu_tex_s *t, uint32_t level, uint32_t layer,
                                     const void *src, uint32_t row, uint32_t rows, uint32_t slices, unsigned reason, const char *why) {
    __atomic_add_fetch(&g_deswizzle_fallbacks, 1, __ATOMIC_RELAXED);
    uint64_t count = __atomic_add_fetch(&g_deswizzle_reasons[reason], 1, __ATOMIC_RELAXED);
    if (count == 1) { char b[192]; snprintf(b, sizeof b, "GPU 解排回退 CPU：%s", why); nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", b); }
    uint64_t bytes = (uint64_t)row * rows * slices;
    if (!bytes || bytes > SIZE_MAX) return dwz_fail(NVN_GPU_E_ARG, "解排回退尺寸非法");
    uint8_t *linear = malloc((size_t)bytes);
    if (!linear) return dwz_fail(NVN_GPU_E_OOM, "解排回退分配失败");
    NVNcopyRegion region = {0, 0, 0, (int)(t->w >> level ? t->w >> level : 1), (int)(t->h >> level ? t->h >> level : 1), (int)slices};
    int rc = NVN_GPU_OK;
    if (nvn_deswizzle(&t->original_desc, level, layer, src, linear, row)) rc = NVN_GPU_E_ARG;
    else nvn_gpu_tex_upload(c, t, level, layer, &region, linear, row, bytes);
    free(linear);
    return rc != NVN_GPU_OK ? dwz_fail(rc, "解排回退失败") : (nvn_gpu_rc){ .code = NVN_GPU_OK };
}
struct bc_deswizzle_layout {
    VkOffset3D off;
    VkExtent3D extent;
    uint64_t shadow_offset, shadow_total;
};

static int bc_deswizzle_layout(struct nvn_gpu_tex_s *t, uint32_t level, uint32_t layer,
                              uint32_t row, uint32_t rows, uint32_t slices, uint64_t linear,
                              struct bc_deswizzle_layout *bc) {
    if (!g_deswizzle.bc_upload || t->samples != 1 || slices != 1 || t->layers != 1 || layer ||
        t->target != NVN_TEXTURE_TARGET_2D || t->original_desc.target != NVN_TEXTURE_TARGET_2D ||
        (t->original_desc.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE)))
        return 0;
    switch (t->nvn_format) {
    case NVN_FORMAT_RGB_DXT1:
    case NVN_FORMAT_RGBA_DXT1:
    case NVN_FORMAT_RGB_DXT1_SRGB:
    case NVN_FORMAT_RGBA_DXT1_SRGB:
        return 0;
    }
    if (bc1_astc_image(t)) return 0;

    int bb;
    uint64_t bw, bh, stride, shadow_row, shadow_slice;
    uint32_t shadow_slices;
    return bc_src_check(NULL, t, level, layer, NULL, row, linear, &bc->off, &bc->extent, &bb, &bw, &bh, &stride) &&
           bc->extent.depth == 1 && bw * (uint32_t)bb == row && bh == rows && stride == linear &&
           bc_shadow_layout(t, (uint32_t)bb, level, &bc->shadow_offset, &shadow_row, &shadow_slice, &shadow_slices, &bc->shadow_total) &&
           shadow_row == row && shadow_slice == linear && shadow_slices == 1;
}

nvn_gpu_rc nvn_gpu_tex_upload_blocklinear(nvn_gpu_cmd ch, nvn_gpu_tex th, uint32_t level, uint32_t layer, const nvn_texlayout *L,
                                          const void *src, uint64_t bytes) {
    struct nvn_gpu_cmd_s *c = ch; struct nvn_gpu_tex_s *t = th;
    if (!c) return (nvn_gpu_rc){ .code = NVN_GPU_E_ARG };
    if (!rc_is(c->sticky, NVN_GPU_OK)) return c->sticky;
    if (c->in_pass) { set_sticky(c, NVN_GPU_E_ORDER, "GPU 解排在通道内"); return (nvn_gpu_rc){ .code = NVN_GPU_E_ORDER }; }
    if (!t || !src || !L || bytes < L->size || !L->size || !nvn_deswizzle_geom || !nvn_deswizzle || !nvn_tex_layout || !nvn_tex_level_offset || !nvn_tex_level_gobs)
        return dwz_fail(NVN_GPU_E_ARG, "GPU 解排参数或布局来源无效");
    nvn_texlayout expected; nvn_tex_layout(&t->original_desc, &expected);
    if (L->size != expected.size || L->layer_size != expected.layer_size || L->align != expected.align || L->layers != expected.layers ||
        L->bpb != expected.bpb || L->tileH != expected.tileH || L->tileD != expected.tileD)
        return dwz_fail(NVN_GPU_E_ARG, "GPU 解排布局不匹配贴图描述");
    uint32_t row, rows, slices, bpb; uint64_t base; unsigned h, d;
    if (level >= 32 || nvn_deswizzle_geom(&t->original_desc, level, layer, &row, &rows, &slices, &base, &h, &d, &bpb) || !row || !rows || !slices || !bpb)
        return dwz_fail(NVN_GPU_E_ARG, "GPU 解排子资源几何非法");
    uint64_t lay_base;
    if (__builtin_mul_overflow((uint64_t)layer, L->layer_size, &lay_base)) return dwz_fail(NVN_GPU_E_ARG, "GPU 解排层偏移溢出");
    uint64_t end_offset = level + 1 < t->levels ? nvn_tex_level_offset(&t->original_desc, level + 1) : L->layer_size;
    uint64_t next;
    if (__builtin_add_overflow(lay_base, end_offset, &next)) return dwz_fail(NVN_GPU_E_ARG, "GPU 解排末尾溢出");
    if (base > next || next > L->size || next > bytes) return dwz_fail(NVN_GPU_E_ARG, "GPU 解排源子资源越界");
    uint64_t raw = next - base, linear;
    if (__builtin_mul_overflow((uint64_t)row, (uint64_t)rows, &linear) || __builtin_mul_overflow(linear, (uint64_t)slices, &linear) || linear > SIZE_MAX - 3 || raw > SIZE_MAX - 3)
        return dwz_fail(NVN_GPU_E_ARG, "GPU 解排字节范围溢出");
    uint64_t padded = (linear + 3u) & ~3ull;
    uint64_t src_padded = (raw + 3u) & ~3ull;
    uint64_t groups = ((linear + 3u) / 4u + 63u) / 64u;
    uint32_t gobs = nvn_tex_level_gobs(&t->original_desc, level);
    if (gobs < ((uint64_t)row + 63u) / 64u) gobs = (row + 63u) / 64u;
    struct bc_deswizzle_layout bc;
    const char *why = NULL; unsigned fallback = 0;
    if (!g_deswizzle.pipe) { fallback = 0; why = "pipeline_unavailable"; }
    else if (t->bc_decoded && !bc_deswizzle_layout(t, level, layer, row, rows, slices, linear, &bc)) {
        fallback = 1; why = "bc_decode";
    }
    else if (nvn_fmt_expand_target(t->nvn_format, NULL, NULL)) { fallback = 2; why = "format_expand"; }
    else if (nvn_vk_format_substituted(t->nvn_format) || t->aspect != VK_IMAGE_ASPECT_COLOR_BIT) { fallback = 3; why = "depth_stencil"; }
    else if (!raw || h > 15 || d > 15 || h + d > 22 || !gobs || !linear || linear > UINT32_MAX - 3u ||
        src_padded > UINT32_MAX || src_padded > g.dev->properties.limits.maxStorageBufferRange || padded > g.dev->properties.limits.maxStorageBufferRange ||
        groups > g.dev->properties.limits.maxComputeWorkGroupCount[0] ||
        g.dev->properties.limits.minStorageBufferOffsetAlignment > UINT32_MAX) { fallback = 4; why = "device_limits"; }
    if (why) return deswizzle_fallback(c, t, level, layer, src, row, rows, slices, fallback, why);
    // 非 BC 小片（默认 <= 16 KiB）：栈上 CPU 解排直进 COPY_SRC_HOST_UPLOAD -> tex_batch_record，消除数千次微小 compute dispatch 与串行屏障。
    if (!t->bc_decoded && g_deswizzle.batch_on && linear <= g_deswizzle.min_bytes) {
        uint8_t stack_buf[DESW_CPU_STACK_MAX];
        uint8_t *dst = linear <= sizeof stack_buf ? stack_buf : malloc((size_t)linear);
        if (!dst) return dwz_fail(NVN_GPU_E_OOM, "小片解排分配失败");
        NVNcopyRegion region = {0, 0, 0, (int)(t->w >> level ? t->w >> level : 1), (int)(t->h >> level ? t->h >> level : 1), (int)slices};
        int drc = nvn_deswizzle(&t->original_desc, level, layer, src, dst, row);
        if (!drc) nvn_gpu_tex_upload(c, t, level, layer, &region, dst, row, linear);
        if (dst != stack_buf) free(dst);
        if (drc) return dwz_fail(NVN_GPU_E_ARG, "小片解排失败");
        if (rc_is(c->sticky, NVN_GPU_OK)) __atomic_add_fetch(&g_desw_stat[0], 1, __ATOMIC_RELAXED);
        return c->sticky;
    }
    uint32_t align = (uint32_t)g.dev->properties.limits.minStorageBufferOffsetAlignment; if (align < 4) align = 4;
    if (bpb > align && !(bpb & (bpb - 1))) align = bpb;
    // 非 BC 大片：进 2-Phase 批录队列，在段内以非重叠设备本地暂存偏移并行派发并复接 tex_batch_record 合并拷图。
    if (!t->bc_decoded && g_deswizzle.batch_on) {
        const uint64_t next_bytes = ((c->desw_bytes + align - 1u) & ~(uint64_t)(align - 1u)) + padded;
        if (c->desw_n >= DESW_BATCH_MAX || (c->desw_n > 0 && next_bytes > DESW_BATCH_BYTES))
            desw_batch_flush(c);
        if (!rc_is(c->sticky, NVN_GPU_OK)) return c->sticky;
        nvn_gpu_slice input;
        nvn_gpu_err e = {0};
        if (!rc_is(nvn_gpu_arena_alloc(c, src_padded, align, &input, &e), NVN_GPU_OK))
            return dwz_fail(e.rc.code, e.why);
        VkDescriptorSet set;
        if (!alloc_sets(c, &g_deswizzle.dsl, 1, &set, NULL, 0, 0))
            return dwz_fail(NVN_GPU_E_OOM, "GPU 解排描述符集分配失败");
        if (!c->desw_items) {
            c->desw_items = calloc(DESW_BATCH_MAX, sizeof *c->desw_items);
            if (!c->desw_items) return dwz_fail(NVN_GPU_E_OOM, "GPU 解排批队列分配失败");
        }
        memcpy(input.cpu, (const uint8_t *)src + base, (size_t)raw);
        if (src_padded > raw) memset(input.cpu + raw, 0, (size_t)(src_padded - raw));
        cmd_ref(c, t, REF_TEX);
        if (!rc_is(c->sticky, NVN_GPU_OK)) return c->sticky;
        struct desw_batch_item *it = &c->desw_items[c->desw_n++];
        it->tex = t;
        it->input = input;
        it->src_padded = src_padded;
        it->linear = linear;
        it->padded = padded;
        it->out_off = 0;
        it->level = level;
        it->layer = layer;
        it->row = row;
        it->rows = rows;
        it->slices = slices;
        it->gobs = gobs;
        it->groups = (uint32_t)groups;
        it->align = align;
        it->h = h;
        it->d = d;
        it->region = (NVNcopyRegion){0, 0, 0, (int)(t->w >> level ? t->w >> level : 1), (int)(t->h >> level ? t->h >> level : 1), (int)slices};
        it->set = set;
        c->desw_bytes = ((c->desw_bytes + align - 1u) & ~(uint64_t)(align - 1u)) + padded;
        __atomic_add_fetch(&g_deswizzle_count, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_deswizzle_bytes, raw, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_desw_stat[1], 1, __ATOMIC_RELAXED);
        if (padded >= DESW_BATCH_BYTES || c->desw_n >= DESW_BATCH_MAX) desw_batch_flush(c);
        return c->sticky;
    }
    if (c->desw_n) desw_batch_flush(c);
    nvn_gpu_slice input;
    nvn_gpu_err e = {0};
    if (!rc_is(nvn_gpu_arena_alloc(c, src_padded, align, &input, &e), NVN_GPU_OK))
        return dwz_fail(e.rc.code, e.why);
    const int reuse = c->deswizzle_scratch_bytes >= padded && !(c->deswizzle_scratch.off & (align - 1u));
    if (!reuse) {
        nvn_gpu_slice scratch;
        if (!rc_is(nvn_gpu_arena_alloc(c, padded, align, &scratch, &e), NVN_GPU_OK))
            return dwz_fail(e.rc.code, e.why);
        c->deswizzle_scratch = scratch;
        c->deswizzle_scratch_bytes = padded;
    }
    const nvn_gpu_slice output = c->deswizzle_scratch;
    memcpy(input.cpu, (const uint8_t *)src + base, (size_t)raw);
    if (src_padded > raw) memset(input.cpu + raw, 0, (size_t)(src_padded - raw));
    VkDescriptorSet set;
    if (!alloc_sets(c, &g_deswizzle.dsl, 1, &set, NULL, 0, 0)) return dwz_fail(NVN_GPU_E_OOM, "GPU 解排描述符集分配失败");
    if (t->bc_decoded) {
        if (c->wb_active) xfer_batch_flush(c);
        if (c->tb_active) tex_batch_flush(c);
        cmd_ref(c, t, REF_TEX);
        if (!rc_is(c->sticky, NVN_GPU_OK) || !bc_decoder_ready(c) || !bc_shadow_ensure(c, t, bc.shadow_total))
            return c->sticky;
    }
    VkDescriptorBufferInfo bi[2] = { { input.buf->buffer, input.off, src_padded }, { output.buf->buffer, output.off, padded } };
    VkWriteDescriptorSet wr[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[1] },
    };
    vkUpdateDescriptorSets(g.d, 2, wr, 0, NULL);
    VkBufferMemoryBarrier barrier = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = input.buf->buffer, .offset = input.off, .size = src_padded };
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 1, &barrier, 0, NULL);
    if (reuse) {
        // 重写暂存前，等待上一笔计算写和所有传输读（BC 的压缩影子、解码输入图）。
        VkBufferMemoryBarrier reuse_barrier = barrier;
        reuse_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        reuse_barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        reuse_barrier.buffer = output.buf->buffer;
        reuse_barrier.offset = output.off;
        reuse_barrier.size = padded;
        vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 1, &reuse_barrier, 0, NULL);
    }
    uint32_t params[8] = { row, rows, slices, h, d, gobs, (uint32_t)nvn_gob_switch2, (uint32_t)linear };
    if (c->open_att_n) open_att_flush(c, PO_STAT_FLUSH_OTHER);
    vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_deswizzle.pipe);
    vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_deswizzle.layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(c->cb, g_deswizzle.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof params, params);
    vkCmdDispatch(c->cb, (uint32_t)groups, 1, 1);
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.buffer = output.buf->buffer; barrier.offset = output.off; barrier.size = padded;
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &barrier, 0, NULL);
    es_reset(c); cmd_desc_invalidate(c, 3);
    if (t->bc_decoded) {
        // 两处传输直接读本段 GPU 写出的紧排块，共用已有的压缩回读与解码路径。
        bc_record_slice(c, t, output.buf->buffer, output.off, rows, row,
                        bc.shadow_offset, row, level, layer, bc.off, bc.extent, 0);
    } else {
        NVNcopyRegion region = {0, 0, 0, (int)(t->w >> level ? t->w >> level : 1), (int)(t->h >> level ? t->h >> level : 1), (int)slices};
        copy_buf_tex_impl(c, output.buf, output.off, row, linear, t, level, layer, &region, COPY_FACE_DEFAULT, COPY_SRC_DESWIZZLE);
    }
    if (rc_is(c->sticky, NVN_GPU_OK)) { __atomic_add_fetch(&g_deswizzle_count, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&g_deswizzle_bytes, raw, __ATOMIC_RELAXED); }
    return c->sticky;
}
