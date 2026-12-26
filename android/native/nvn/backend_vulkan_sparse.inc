// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// VkImageCreateInfo 由普通建图器组装；预检和建图使用相同的格式、用途、标志和视图列表。
static nvn_gpu_rc sp_probe(const nvn_gpu_tex_desc *d, const VkImageCreateInfo *ci, struct sp_shape *shape, nvn_gpu_err *err) {
    uint32_t tile[4];
    nvn_texdesc desc = d->d;
    desc.flags |= NVN_TEXTURE_FLAGS_SPARSE;
    desc.depth = ci->arrayLayers;
    desc.levels = ci->mipLevels;
    nvn_tex_sparse_layout(&desc, tile);
    if (!tile[0] || !tile[1] || !tile[2] || tile[3] != 1)
        return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：NVN 格式 %#x 无二维分页级", desc.format);
    VkImageFormatProperties ip;
    if (vkGetPhysicalDeviceImageFormatProperties(g.phys, ci->format, ci->imageType, ci->tiling, ci->usage,
                                                ci->flags, &ip) != VK_SUCCESS ||
        ci->extent.width > ip.maxExtent.width || ci->extent.height > ip.maxExtent.height ||
        ci->mipLevels > ip.maxMipLevels || ci->arrayLayers > ip.maxArrayLayers || !(ip.sampleCounts & ci->samples))
        return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：格式 %d 用途 %#x 标志 %#x 或尺寸不支持", ci->format, ci->usage, ci->flags);
    VkSparseImageFormatProperties fp[2];
    uint32_t n = 2;
    vkGetPhysicalDeviceSparseImageFormatProperties(g.phys, ci->format, ci->imageType, ci->samples, ci->usage, ci->tiling, &n, fp);
    int found = 0;
    for (uint32_t i = 0; i < n; i++) {
        VkExtent3D e = fp[i].imageGranularity;
        if (fp[i].aspectMask == VK_IMAGE_ASPECT_COLOR_BIT && e.width == tile[1] && e.height == tile[2] && e.depth == tile[3])
            found = 1;
    }
    if (!found) return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：格式 %d 用途 %#x 与 NVN %ux%u 页不符", ci->format, ci->usage, tile[1], tile[2]);

    VkDeviceImageMemoryRequirements query = {.sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = ci};
    VkMemoryRequirements2 mr = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
    g.dev->sparse_memory_req(g.d, &query, &mr);
    VkMemoryRequirements m = mr.memoryRequirements;
    if (m.alignment != SP_PAGE)
        return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：对齐 %llu，要求 64 KiB", (unsigned long long)m.alignment);
    if (!m.size || m.size > ip.maxResourceSize)
        return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：大小 %llu 不在 (0, maxResourceSize=%llu] 内",
                    (unsigned long long)m.size, (unsigned long long)ip.maxResourceSize);
    const uint64_t limit = g.dev->properties.limits.sparseAddressSpaceSize;
    pthread_mutex_lock(&sp_mu);
    int fits = sp.address <= limit && m.size <= limit - sp.address;
    pthread_mutex_unlock(&sp_mu);
    if (!fits) return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：超过 sparseAddressSpaceSize（%llu）", (unsigned long long)limit);
    for (uint32_t i = 0; i < g.dev->memory.memoryTypeCount; i++)
        if (g.dev->memory.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT | VK_MEMORY_PROPERTY_PROTECTED_BIT))
            m.memoryTypeBits &= ~(1u << i);
    shape->type = s2a_vk_memory_type(g.dev, m.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL);
    if (shape->type == UINT32_MAX) shape->type = s2a_vk_memory_type(g.dev, m.memoryTypeBits, 0, NULL);
    if (shape->type == UINT32_MAX) return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：无可分配内存类型");

    g.dev->sparse_image_req(g.d, &query, &shape->count, NULL);
    if (!shape->count || shape->count > 2) return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：不支持的面数 %u", shape->count);
    VkSparseImageMemoryRequirements2 req[2] = {{.sType = VK_STRUCTURE_TYPE_SPARSE_IMAGE_MEMORY_REQUIREMENTS_2},
                                               {.sType = VK_STRUCTURE_TYPE_SPARSE_IMAGE_MEMORY_REQUIREMENTS_2}};
    g.dev->sparse_image_req(g.d, &query, &shape->count, req);
    nvn_gpu_sparse_info *info = &shape->info;
    *info = (nvn_gpu_sparse_info){.tile_w = tile[1], .tile_h = tile[2], .tile_d = tile[3], .paged_levels = tile[0],
        .aliased = !!(ci->flags & VK_IMAGE_CREATE_SPARSE_ALIASED_BIT), .address_bytes = m.size};
    VkImageAspectFlags seen = 0;
    for (uint32_t i = 0; i < shape->count; i++) {
        VkSparseImageMemoryRequirements r = req[i].memoryRequirements;
        shape->req[i] = r;
        VkImageAspectFlags aspect = r.formatProperties.aspectMask;
        const uint32_t layers = (r.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) ? 1 : ci->arrayLayers;
        if ((seen & aspect) || (aspect != VK_IMAGE_ASPECT_COLOR_BIT && aspect != VK_IMAGE_ASPECT_METADATA_BIT))
            return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：不支持的面 %#x", aspect);
        seen |= aspect;
        if (r.imageMipTailSize && (r.imageMipTailSize % SP_PAGE || r.imageMipTailOffset % SP_PAGE || r.imageMipTailOffset > m.size ||
            r.imageMipTailSize > m.size - r.imageMipTailOffset ||
            (layers > 1 && (r.imageMipTailStride % SP_PAGE || r.imageMipTailStride < r.imageMipTailSize ||
             r.imageMipTailStride > (m.size - r.imageMipTailOffset - r.imageMipTailSize) / (layers - 1)))))
            return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：尾部范围或对齐非法");
        if (aspect == VK_IMAGE_ASPECT_METADATA_BIT) {
            info->metadata_bytes = r.imageMipTailSize * layers;
            if (!info->metadata_bytes) return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：元数据大小为零");
        } else {
            VkExtent3D e = r.formatProperties.imageGranularity;
            if (e.width != tile[1] || e.height != tile[2] || e.depth != 1)
                return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：建图标志改变页形状");
            info->miptail_first_lod = r.imageMipTailFirstLod < ci->mipLevels ? r.imageMipTailFirstLod : ci->mipLevels;
            info->tail_bytes = r.imageMipTailSize * layers;
            if (info->miptail_first_lod < ci->mipLevels && !info->tail_bytes)
                return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：缺少常驻尾部");
        }
    }
    if (!(seen & VK_IMAGE_ASPECT_COLOR_BIT)) return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：缺少颜色面");
    return rc(NVN_GPU_OK);
}

static void sp_destroy(struct sp_image *im) {
    if (!im) return;
    pthread_mutex_lock(&sp_mu);
    sp.address -= im->info.address_bytes;
    for (uint32_t i = 0; i < im->ntail; i++)
        if (im->tails[i]->bound) ma_sparse_delta(im->bucket, -SP_PAGE);
    sp_free_image(im);
    pthread_mutex_unlock(&sp_mu);
    free(im);
}
static nvn_gpu_rc sp_create(nvn_gpu_tex t, const VkImageCreateInfo *ci, const struct sp_shape *shape, nvn_gpu_err *err) {
    struct sp_image *im = calloc(1, sizeof *im);
    if (!im) return fail(err, NVN_GPU_E_OOM, "稀疏页表分配失败");
    im->info = shape->info;
    im->format = t->nvn_format;
    im->type = shape->type;
    im->w = t->w; im->h = t->h; im->layers = t->layers;
    const uint64_t limit = g.dev->properties.limits.sparseAddressSpaceSize;
    pthread_mutex_lock(&sp_mu);
    if (sp.address > limit || im->info.address_bytes > limit - sp.address) {
        pthread_mutex_unlock(&sp_mu);
        free(im);
        return fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：并发建图超过 sparseAddressSpaceSize");
    }
    sp.address += im->info.address_bytes;
    pthread_mutex_unlock(&sp_mu);
    VkResult result = vkCreateImage(g.d, ci, NULL, &im->image);
    if (result != VK_SUCCESS) {
        sp_destroy(im);
        int code = result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY ? NVN_GPU_E_OOM :
                   result == VK_ERROR_FORMAT_NOT_SUPPORTED ? NVN_GPU_E_UNSUPPORTED : NVN_GPU_E_DEVICE;
        return fail(err, code, "稀疏：vkCreateImage 失败 %d，格式 %d 用途 %#x 标志 %#x", result, ci->format, ci->usage, ci->flags);
    }
    // 用已创建图的要求复核无图查询。任何不一致都不能继续绑定预检算出的地址。
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g.d, im->image, &mr);
    uint32_t n = 0;
    VkSparseImageMemoryRequirements req[2] = {0};
    vkGetImageSparseMemoryRequirements(g.d, im->image, &n, NULL);
    if (n == shape->count) vkGetImageSparseMemoryRequirements(g.d, im->image, &n, req);
    int valid = mr.alignment == SP_PAGE && mr.size == im->info.address_bytes && (mr.memoryTypeBits & (1u << im->type)) && n == shape->count;
    // 按面匹配，不能假定 METADATA 固定排在颜色面之后。
    for (uint32_t i = 0; valid && i < n; i++) {
        const VkSparseImageMemoryRequirements *s = &shape->req[i], *r = NULL;
        for (uint32_t j = 0; j < n; j++)
            if (req[j].formatProperties.aspectMask == s->formatProperties.aspectMask) r = &req[j];
        valid = r && r->formatProperties.flags == s->formatProperties.flags && r->imageMipTailSize == s->imageMipTailSize &&
            (!r->imageMipTailSize || (r->imageMipTailOffset == s->imageMipTailOffset &&
            ((r->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) || r->imageMipTailStride == s->imageMipTailStride)));
        if (valid && s->formatProperties.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT) {
            VkExtent3D e = r->formatProperties.imageGranularity;
            valid = e.width == im->info.tile_w && e.height == im->info.tile_h && e.depth == im->info.tile_d &&
                    r->imageMipTailFirstLod == s->imageMipTailFirstLod;
        }
    }
    pthread_mutex_lock(&sp_mu);
    int ok = valid && sp_slots(im) && sp_tails(im, shape);
    pthread_mutex_unlock(&sp_mu);
    if (!ok) {
        vkDestroyImage(g.d, im->image, NULL);
        sp_destroy(im);
        return valid ? fail(err, NVN_GPU_E_OOM, "稀疏：页表或常驻尾部分配失败") :
                       fail(err, NVN_GPU_E_UNSUPPORTED, "稀疏：建图要求与预检不符");
    }
    t->sparse = im;
    t->image = im->image;
    t->mem_type = im->type;
    return rc(NVN_GPU_OK);
}

nvn_gpu_rc nvn_gpu_tex_sparse_update(nvn_gpu_cmd c, nvn_gpu_tex t, nvn_gpu_sparse_tile *tiles, uint32_t n) {
    if (!c || !t || !t->sparse || (n && !tiles)) return rc(NVN_GPU_E_ARG);
    if (!c->recording || c->in_pass) return rc(NVN_GPU_E_ORDER);
    if (!rc_is(c->sticky, NVN_GPU_OK) || !n) return c->sticky;
    cmd_ref(c, t, REF_TEX);
    if (!rc_is(c->sticky, NVN_GPU_OK)) return c->sticky;
    struct sp_batch **b = &c->segment.sparse;
    struct sp_batch *batch = *b ? *b : calloc(1, sizeof *batch);
    if (!batch) return rc(NVN_GPU_E_OOM);
    pthread_mutex_lock(&sp_mu);
    int result = sp_stage(batch, t->sparse, tiles, n);
    pthread_mutex_unlock(&sp_mu);
    if (result == NVN_GPU_OK) *b = batch;
    else if (!*b) free(batch);
    return rc(result);
}

// 仅普通段取走稀疏待转图。即使没有尾部，也须在绑定复用页之前完成初始布局转换。
static int sp_prepare(nvn_gpu_cmd c) {
    struct sp_batch *b = c->segment.sparse;
    uint32_t no = 0, ni = 0;
    int init_sparse = 0;
    for (uint32_t i = 0; i < c->n_newimg; i++) {
        struct sp_image *im = c->newimg[i]->sparse;
        if (im) { init_sparse = 1; if (im->ntail) no++; }
    }
    if (!b && !no) return 1;
    if (!b) {
        b = c->segment.sparse = calloc(1, sizeof *b);
        if (!b) return 0;
    }
    for (struct sp_group *p = b->groups; p; p = p->next) if (p->n) ni++;
    if (!ni && !no) {
        pthread_mutex_lock(&sp_mu);
        sp_discard(b);
        pthread_mutex_unlock(&sp_mu);
        free(b);
        c->segment.sparse = NULL;
        return 1;
    }
    b->split_init = init_sparse && ni;
    // 旧图的空洞也可能正被前段采样。第一次映射没有旧页可据以判冲突，
    // 用与换页相同的队列依赖等前段读完；有布局转换时已由该提交发信号。
    if (ni && !b->split_init) b->replace = 1;
    if (ni && !(b->images = calloc(ni, sizeof *b->images))) return 0;
    if (no && !(b->opaque = calloc(no, sizeof *b->opaque))) return 0;
    for (uint32_t i = 0; i < c->n_newimg; i++) {
        struct sp_image *im = c->newimg[i]->sparse;
        if (im && im->ntail)
            b->opaque[b->no++] = (VkSparseImageOpaqueMemoryBindInfo){im->image, im->ntail, im->opaque};
    }
    for (struct sp_group *p = b->groups; p; p = p->next)
        if (p->n) b->images[b->ni++] = (VkSparseImageMemoryBindInfo){p->im->image, p->n, p->binds};
    pthread_mutex_lock(&sp_mu);
    sp_publish(b);
    pthread_mutex_unlock(&sp_mu);
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateSemaphore(g.d, &si, NULL, &b->ready) != VK_SUCCESS ||
        vkCreateFence(g.d, &fi, NULL, &b->bind_done) != VK_SUCCESS) return 0;
    if (b->split_init && no &&
        (vkCreateSemaphore(g.d, &si, NULL, &b->tail_ready) != VK_SUCCESS ||
         vkCreateFence(g.d, &fi, NULL, &b->tail_done) != VK_SUCCESS)) return 0;
    if ((b->replace || b->split_init) && (vkCreateSemaphore(g.d, &si, NULL, &b->before) != VK_SUCCESS ||
                       vkCreateFence(g.d, &fi, NULL, &b->before_done) != VK_SUCCESS)) return 0;
    return 1;
}

static VkResult sp_finish(nvn_gpu_cmd c, int executed, uint64_t wait_ns) {
    struct sp_batch *b = c->segment.sparse;
    if (!b) return VK_SUCCESS;
    // 主提交失败也可能存在已提交的前缀。停机标志不能证明 GPU 已完成；
    // 未确认时保留整段（包括命令池、图和页），交给 close 按剩余时限再收。
    if (!executed && (b->sent_bind || b->sent_before || b->sent_tail)) {
        VkFence last = b->sent_bind ? b->bind_done : b->sent_before ? b->before_done : b->tail_done;
        if (g.device_lost || g.stop) wait_ns = 0;
        VkResult r = vkWaitForFences(g.d, 1, &last, VK_TRUE, wait_ns < VK_WAIT_SLICE_NS ? wait_ns : VK_WAIT_SLICE_NS);
        if (r == VK_ERROR_DEVICE_LOST) g.device_lost = 1;
        else if (r != VK_SUCCESS) return r;
    }
    c->segment.sparse = NULL;
    c->init_submitted = b->split_init && b->sent_before;
    // 这些对象仅本段可见，退休后走 raw，避免完成线程清空后续段的 DQ。
    if (b->tail_ready) dq_raw_destroy_semaphore(g.d, b->tail_ready);
    if (b->tail_done) dq_raw_destroy_fence(g.d, b->tail_done);
    if (b->before) dq_raw_destroy_semaphore(g.d, b->before);
    if (b->ready) dq_raw_destroy_semaphore(g.d, b->ready);
    if (b->before_done) dq_raw_destroy_fence(g.d, b->before_done);
    if (b->bind_done) dq_raw_destroy_fence(g.d, b->bind_done);
    pthread_mutex_lock(&sp_mu);
    if ((b->sent_tail || b->sent_bind) && b->no) {
        for (uint32_t i = 0; i < c->n_newimg; i++) {
            struct sp_image *im = c->newimg[i]->sparse;
            if (im) for (uint32_t j = 0; j < im->ntail; j++) sp_bound(im->tails[j], im->bucket);
        }
    }
    sp_discard(b);
    pthread_mutex_unlock(&sp_mu);
    free(b->images);
    free(b->opaque);
    free(b);
    return VK_SUCCESS;
}
