// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

static nvn_gpu_rc bc1_new_storage(struct nvn_gpu_tex_s *old, int opaque, nvn_gpu_tex *tex, nvn_gpu_err *err) {
    nvn_gpu_tex_desc desc = {
        .d = old->original_desc, .usage = old->original_usage & ~NVN_GPU_TEX_BC1_OPAQUE, .swz = old->swz,
    };
    if (opaque) desc.usage |= NVN_GPU_TEX_BC1_OPAQUE;
    return nvn_gpu_tex_create(&desc, tex, err);
}

static int bc1_snapshot_eligible(const struct nvn_gpu_tex_s *t) {
    if (!t->bc_decoded || (t->nvn_format != NVN_FORMAT_RGBA_DXT1 && t->nvn_format != NVN_FORMAT_RGBA_DXT1_SRGB) ||
        t->target == NVN_TEXTURE_TARGET_3D || t->samples != 1) return 0;
    return g.bc_time_on || bc1_astc_supported(&g.dev->core_features);
}

// 前四个 16 字节片在 GOB 内的 x 偏移与行无关；后续 GOB 沿 x 每次跨一整个块。
static int bc1_snapshot_move(const nvn_texdesc *desc, uint32_t level, uint32_t layer, const uint8_t *src,
                             uint8_t *dst, uint64_t pitch, uint64_t plane, int *opaque) {
    uint32_t row, rows, slices, bpb;
    uint64_t base;
    unsigned h, d;
    if (nvn_deswizzle_geom(desc, level, layer, &row, &rows, &slices, &base, &h, &d, &bpb) ||
        bpb != 8 || slices != 1 || row != pitch || (uint64_t)row * rows != plane)
        return 0;
    uint32_t stride = nvn_tex_level_gobs(desc, level) * 64u;
    if (stride < row) stride = row;
    const uint64_t gob_stride = nvn_bl_offset(64, 0, 0, stride, rows, h, d);
    uint64_t piece[4];
    for (uint32_t i = 0; i < 4; i++)
        piece[i] = nvn_bl_offset(i * 16, 0, 0, stride, rows, h, d);

    for (uint32_t y = 0; y < rows; y++) {
        uint64_t gob = base + nvn_bl_offset(0, y, 0, stride, rows, h, d);
        uint8_t *out = dst + (size_t)y * row;
        for (uint32_t x = 0; x < row; gob += gob_stride) {
            const uint32_t end = row - x < 64 ? row : x + 64;
            for (uint32_t i = 0; x < end; i++, x += 16) {
                const uint8_t *in = src + gob + piece[i];
                const int full = end - x >= 16;
                if (!*opaque) {
                    if (full) memcpy(out + x, in, 16);
                    else memcpy(out + x, in, 8);
                    continue;
                }
                uint32_t block[4];
                if (full) memcpy(block, in, 16);
                else memcpy(block, in, 8);
                *opaque = bc1_astc_block_opaque(block[0], block[1]) &&
                          (!full || bc1_astc_block_opaque(block[2], block[3]));
                // 判定和快照写入消费同一份局部字节。
                if (full) memcpy(out + x, block, 16);
                else memcpy(out + x, block, 8);
            }
        }
    }
    return 1;
}

struct bc1_snapshot_level { uint64_t offset, row, plane; };

struct bc1_snapshot_plan {
    struct bc1_snapshot_level level[32];
    uint8_t *bytes;
    uint64_t total;
    int opaque;
};

// 判定透明度和录制上传共用同一份各级各层的解排快照。
static int bc1_snapshot_prepare(const struct nvn_gpu_tex_s *t, const void *src, uint64_t size,
                                uint64_t serial, struct bc1_snapshot_plan *plan) {
    if (!nvn_tex_layout || !nvn_deswizzle) return 0;
    nvn_texlayout layout;
    nvn_tex_layout(&t->original_desc, &layout);
    if (layout.size != size || !layout.size || t->levels > 32) return 0;

    uint64_t total = 0;
    for (uint32_t l = 0; l < t->levels; l++) {
        uint64_t offset, row, plane, bytes;
        uint32_t layers;
        if (!bc_shadow_layout(t, 8, l, &offset, &row, &plane, &layers, &bytes) ||
            layers != t->layers || bytes > SIZE_MAX) return 0;
        plan->level[l] = (struct bc1_snapshot_level){offset, row, plane};
        total = bytes;
    }
    uint8_t *snapshot = malloc((size_t)total);
    if (!snapshot) return 0;
    int opaque = 1;
    const int fused = g.bc1_fused_alpha && nvn_deswizzle_geom && nvn_bl_offset && nvn_tex_level_gobs &&
        !(t->original_desc.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE));
    for (uint32_t l = 0; l < t->levels; l++) {
        const struct bc1_snapshot_level s = plan->level[l];
        for (uint32_t layer = 0; layer < t->layers; layer++) {
            uint8_t *data = snapshot + s.offset + (uint64_t)layer * s.plane;
            if (opaque && fused && bc1_snapshot_move(&t->original_desc, l, layer, src, data, s.row, s.plane, &opaque))
                continue;
            if (nvn_deswizzle(&t->original_desc, l, layer, src, data, (size_t)s.row)) {
                free(snapshot);
                return 0;
            }
            if (opaque) opaque = bc1_astc_opaque(data, s.plane);
        }
    }
    if (g.bc_time_on) {
        char line[160];
        snprintf(line, sizeof line, "snapshot serial=%llu format=%#x alpha=%s blocks=%llu",
                 (unsigned long long)serial, t->nvn_format, opaque ? "opaque" : "punch_through",
                 (unsigned long long)(total / 8));
        nvn_plat_log(NVN_PLAT_LOG_INFO, "bc-upload", line);
    }
    plan->bytes = snapshot;
    plan->total = total;
    plan->opaque = opaque;
    return 1;
}

static void bc1_snapshot_record(nvn_gpu_cmd c, nvn_gpu_tex target, const struct bc1_snapshot_plan *plan,
                                int opaque, int reuse_plain) {
    if (reuse_plain) {   // 复用已经解排的完整快照，沿用普通上传与前置传输的顺序
        if (c->wb_active) xfer_batch_flush(c);
        if (c->desw_n) desw_batch_flush(c);
        if (c->tb_active) tex_batch_flush(c);
    }
    for (uint32_t l = 0; l < target->levels && rc_is(c->sticky, NVN_GPU_OK); l++) {
        const struct bc1_snapshot_level s = plan->level[l];
        for (uint32_t layer = 0; layer < target->layers && rc_is(c->sticky, NVN_GPU_OK); layer++)
            bc_upload_impl(c, target, l, layer, NULL, plan->bytes + s.offset + (uint64_t)layer * s.plane,
                           s.row, s.plane, opaque);
    }
}

// 已有 backing 的快照契约：异格式换底要交回新句柄，回放负责失效旧视图。
int nvn_gpu_tex_bc1_snapshot(nvn_gpu_cmd c, nvn_gpu_tex t, const void *src, uint64_t size,
                             uint64_t serial, nvn_gpu_tex *replacement, uint64_t *plain_bytes) {
    *replacement = NULL;
    *plain_bytes = 0;
    if (!c || !t || !src || c->in_pass || !bc1_snapshot_eligible(t)) return 0;
    struct bc1_snapshot_plan plan;
    if (!bc1_snapshot_prepare(t, src, size, serial, &plan)) return 0;
    const int opaque = plan.opaque && bc1_astc_supported(&g.dev->core_features);
    const int reuse_plain = !opaque && !bc1_astc_image(t);
    if (!rc_is(c->sticky, NVN_GPU_OK)) {
        free(plan.bytes);
        return -1;
    }
    nvn_gpu_tex target = t;
    if (opaque != bc1_astc_image(t)) {
        nvn_gpu_err err = {0};
        if (!rc_is(bc1_new_storage(t, opaque, &target, &err), NVN_GPU_OK)) {
            free(plan.bytes);
            if (!bc1_astc_image(t)) return 0;
            set_sticky(c, err.rc.code, "BC1 恢复 RGBA8 失败：%s", err.why);
            return -1;
        }
        if (opaque && !bc1_astc_image(target)) {
            nvn_gpu_tex_release(target);
            free(plan.bytes);
            return 0;
        }
    }
    bc1_snapshot_record(c, target, &plan, opaque, reuse_plain);
    free(plan.bytes);
    if (!rc_is(c->sticky, NVN_GPU_OK)) {
        if (target != t) nvn_gpu_tex_release(target);
        return -1;
    }
    if (target != t) *replacement = target;
    if (reuse_plain) *plain_bytes = plan.total;
    return 1;
}

static int bc1_snapshot_extent(const nvn_gpu_tex_desc *d, struct nvn_gpu_tex_s *shape) {
    if ((d->d.format != NVN_FORMAT_RGBA_DXT1 && d->d.format != NVN_FORMAT_RGBA_DXT1_SRGB) ||
        !(g.dev->bc_decode_mask & (1u << (d->d.format - NVN_FORMAT_RGB_DXT1))) ||
        !d->d.width || !d->d.height || d->d.levels > 32 || d->d.samples > 1 ||
        d->d.width > g.dev->properties.limits.maxImageDimension2D ||
        d->d.height > g.dev->properties.limits.maxImageDimension2D ||
        d->host_w || d->host_h || !(d->usage & NVN_GPU_TEX_SAMPLED) ||
        (d->usage & (NVN_GPU_TEX_RENDER | NVN_GPU_TEX_STORAGE | NVN_GPU_TEX_BC1_OPAQUE)) ||
        (d->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE)))
        return 0;
    uint32_t layers = 1;
    switch (d->d.target) {
    case NVN_TEXTURE_TARGET_2D: break;
    case NVN_TEXTURE_TARGET_2D_ARRAY:
        layers = d->d.depth > 0 ? (uint32_t)d->d.depth : 1;
        break;
    case NVN_TEXTURE_TARGET_CUBEMAP: layers = 6; break;
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY:
        if (d->d.depth <= 0 || d->d.depth % 6 || !g.dev->core_features.imageCubeArray) return 0;
        layers = (uint32_t)d->d.depth;
        break;
    default: return 0;
    }
    if (layers > g.dev->properties.limits.maxImageArrayLayers) return 0;
    *shape = (struct nvn_gpu_tex_s){
        .w = d->d.width, .h = d->d.height, .levels = d->d.levels ? (uint32_t)d->d.levels : 1,
        .layers = layers, .depth = d->d.depth ? (uint32_t)d->d.depth : 1, .target = d->d.target,
        .samples = 1, .nvn_format = d->d.format, .original_desc = d->d, .bc_decoded = 1,
    };
    return 1;
}

static nvn_gpu_rc bc1_snapshot_create_exact(const nvn_gpu_tex_desc *d, int opaque, nvn_gpu_tex *out, nvn_gpu_err *err) {
    nvn_gpu_tex_desc desc = *d;
    if (opaque) desc.usage |= NVN_GPU_TEX_BC1_OPAQUE;
    int selected_astc = 0;
    if (!tex_call_enter()) return fail(err, NVN_GPU_E_STOPPED, "会话正在关闭 / 未打开");   // 同 nvn_gpu_tex_create：建图与会话关闭互斥
    nvn_gpu_rc rc = tex_create_impl(&desc, out, err, &selected_astc);
    tex_call_leave();
    // Vulkan 拒绝 ASTC 或分配失败。此时还未录任何上传；失败候选已由建图器释放。
    if (selected_astc && (rc_is(rc, NVN_GPU_E_OOM) || rc_is(rc, NVN_GPU_E_UNSUPPORTED)))
        rc = nvn_gpu_tex_create(d, out, err);
    if (rc_is(rc, NVN_GPU_OK)) *err = (nvn_gpu_err){0};
    return rc;
}

int nvn_gpu_tex_create_bc1_snapshot(nvn_gpu_cmd c, const nvn_gpu_tex_desc *d, const void *src, uint64_t size,
                                    uint64_t serial, nvn_gpu_tex *out, uint64_t *plain_bytes, nvn_gpu_err *err) {
    *out = NULL;
    *plain_bytes = 0;
    *err = (nvn_gpu_err){0};
    if (!c || c->in_pass || !d || !src) return 0;
    if (!rc_is(c->sticky, NVN_GPU_OK)) {
        fail(err, c->sticky.code, "%s", c->why);
        return -1;
    }
    struct nvn_gpu_tex_s shape;
    if (!bc1_astc_supported(&g.dev->core_features) || !bc1_snapshot_extent(d, &shape)) return 0;
    struct bc1_snapshot_plan plan;
    if (!bc1_snapshot_prepare(&shape, src, size, serial, &plan)) return 0;

    nvn_gpu_tex target = NULL;
    int result = -1;
    if (!rc_is(c->sticky, NVN_GPU_OK)) {
        fail(err, c->sticky.code, "%s", c->why);
    } else if (rc_is(bc1_snapshot_create_exact(d, plan.opaque, &target, err), NVN_GPU_OK)) {
        const int plain = !bc1_astc_image(target);
        // 压缩影子初始化也会进 DQ，即使后面的上传录制失败也由段持有。
        cmd_ref(c, target, REF_TEX);
        if (rc_is(c->sticky, NVN_GPU_OK)) bc1_snapshot_record(c, target, &plan, !plain, plain);
        if (rc_is(c->sticky, NVN_GPU_OK)) {
            *out = target;
            if (plain) *plain_bytes = plan.total;
            result = 1;
        } else {
            fail(err, c->sticky.code, "%s", c->why);
            nvn_gpu_tex_release(target);
        }
    }
    free(plan.bytes);
    return result;
}

// 只依据原始压缩影子重建，原图此前的解码或 ASTC 误差不会进入副本。
int nvn_gpu_tex_bc1_unwrap(nvn_gpu_cmd ch, nvn_gpu_tex tex, nvn_gpu_tex *replacement) {
    struct nvn_gpu_cmd_s *c = ch;
    struct nvn_gpu_tex_s *t = tex;
    *replacement = NULL;
    if (!t || !bc1_astc_image(t)) return 0;
    if (!c || !rc_is(c->sticky, NVN_GPU_OK)) return -1;
    if (c->in_pass || !t->bc_sbuf) {
        set_sticky(c, NVN_GPU_E_ORDER, "BC1 恢复 RGBA8 缺少已录制的压缩影子或仍在通道内");
        return -1;
    }
    nvn_gpu_tex target = NULL;
    nvn_gpu_err err = {0};
    if (!rc_is(bc1_new_storage(t, 0, &target, &err), NVN_GPU_OK)) {
        set_sticky(c, err.rc.code, "BC1 恢复 RGBA8 失败：%s", err.why);
        return -1;
    }
    cmd_ref(c, t, REF_TEX);
    if (bc_decoder_ready(c)) for (uint32_t l = 0; l < t->levels && rc_is(c->sticky, NVN_GPU_OK); l++) {
        const uint32_t w = t->w >> l ? t->w >> l : 1;
        const uint32_t h = t->h >> l ? t->h >> l : 1;
        uint64_t offset, row, plane, total;
        uint32_t layers;
        if (!bc_shadow_layout(t, 8, l, &offset, &row, &plane, &layers, &total)) {
            set_sticky(c, NVN_GPU_E_ARG, "BC1 恢复 RGBA8：压缩影子布局越界");
            break;
        }
        if (!bc_shadow_ensure_ex(c, target, total, g.bc_batch_on)) break;
        for (uint32_t layer = 0; layer < layers && rc_is(c->sticky, NVN_GPU_OK); layer++) {
            const uint64_t at = offset + (uint64_t)layer * plane;
            bc_record_slice_ex(c, target, t->bc_sbuf, t->bc_soff + at, ((uint64_t)h + 3) / 4, row, at, row,
                               l, layer, (VkOffset3D){0}, (VkExtent3D){w, h, 1}, 0, BC_SRC_GPU_BUF);
        }
    }
    if (!rc_is(c->sticky, NVN_GPU_OK)) {
        nvn_gpu_tex_release(target);
        return -1;
    }
    *replacement = target;
    return 1;
}
