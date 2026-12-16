// SPDX-License-Identifier: Apache-2.0
// 活动命令段持有这些 image；日志按提交成功的顺序兑现。abort / failed 不发布。
static void late_depth_record(struct nvn_gpu_cmd_s *c, struct nvn_gpu_tex_s *t, uint32_t level, uint32_t levels,
                              uint32_t layer, uint32_t layers, int replaced) {
    if (!(t->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || t->target == NVN_TEXTURE_TARGET_3D ||
        !levels || level >= t->levels || levels > t->levels - level ||
        !layers || layer >= t->layers || layers > t->layers - layer)
        return;
    if (replaced && !atomic_load_explicit(&t->late_depth_bits, memory_order_acquire)) {
        const size_t n = ((size_t)t->levels * t->layers + 63) / 64;
        _Atomic uint64_t *bits = calloc(n, sizeof *bits);
        if (!bits) { set_sticky(c, NVN_GPU_E_OOM, "深度替换子资源表分配失败"); return; }
        for (size_t i = 0; i < n; i++) atomic_init(&bits[i], 0);
        _Atomic uint64_t *expected = NULL;
        if (!atomic_compare_exchange_strong(&t->late_depth_bits, &expected, bits)) free(bits);
    }
    const struct late_depth_change e = {t, level, levels, layer, layers, replaced};
    if (c->late_depth_count) {
        const struct late_depth_change *last = &c->late_depth_changes[c->late_depth_count - 1];
        if (last->tex == t && last->level == level && last->levels == levels &&
            last->layer == layer && last->layers == layers && last->replaced == replaced) return;
    }
    if (c->late_depth_count == c->late_depth_cap) {
        const size_t cap = c->late_depth_cap ? c->late_depth_cap * 2 : 16;
        struct late_depth_change *next = realloc(c->late_depth_changes, cap * sizeof *next);
        if (!next) { set_sticky(c, NVN_GPU_E_OOM, "深度替换命令日志分配失败"); return; }
        c->late_depth_changes = next;
        c->late_depth_cap = cap;
    }
    c->late_depth_changes[c->late_depth_count++] = e;
}

static void late_depth_publish(const struct nvn_gpu_cmd_s *c) {
    for (size_t i = 0; i < c->late_depth_count; i++) {
        const struct late_depth_change *e = &c->late_depth_changes[i];
        _Atomic uint64_t *bits = atomic_load_explicit(&e->tex->late_depth_bits, memory_order_acquire);
        if (!bits) continue;
        for (uint32_t l = e->level; l < e->level + e->levels; l++) {
            for (uint32_t a = e->layer; a < e->layer + e->layers; a++) {
                const size_t bit = (size_t)l * e->tex->layers + a;
                const uint64_t mask = UINT64_C(1) << (bit & 63);
                if (e->replaced) atomic_fetch_or_explicit(&bits[bit / 64], mask, memory_order_release);
                else atomic_fetch_and_explicit(&bits[bit / 64], ~mask, memory_order_release);
            }
        }
    }
}

static int late_depth_replaced(const struct nvn_gpu_cmd_s *c, const struct nvn_gpu_view_s *v, uint32_t layers) {
    const struct nvn_gpu_tex_s *t = v->tex;
    const _Atomic uint64_t *bits = atomic_load_explicit(&t->late_depth_bits, memory_order_acquire);
    if (!bits || v->base_layer >= t->layers || layers > t->layers - v->base_layer) return 0;
    for (uint32_t a = v->base_layer; a < v->base_layer + layers; a++) {
        const struct late_depth_change *recent = NULL;
        for (size_t i = c->late_depth_count; i > 0;) {
            const struct late_depth_change *e = &c->late_depth_changes[--i];
            if (e->tex == t && v->base_level >= e->level && v->base_level - e->level < e->levels &&
                a >= e->layer && a - e->layer < e->layers) { recent = e; break; }
        }
        if (recent) {
            if (recent->replaced) return 1;
        } else {
            const size_t bit = (size_t)v->base_level * t->layers + a;
            if (atomic_load_explicit(&bits[bit / 64], memory_order_acquire) & (UINT64_C(1) << (bit & 63)))
                return 1;
        }
    }
    return 0;
}

static void late_depth_clear_pass(struct nvn_gpu_cmd_s *c, nvn_gpu_view v, uint32_t layers, VkRect2D area) {
    if (!v || area.offset.x || area.offset.y) return;
    const uint32_t mw = v->tex->w >> v->base_level, mh = v->tex->h >> v->base_level;
    if (area.extent.width == (mw ? mw : 1) && area.extent.height == (mh ? mh : 1))
        late_depth_record(c, v->tex, v->base_level, 1, v->base_layer, layers ? layers : 1, 0);
}

int nvn_vk_depth_latez_needed(nvn_gpu_cmd ch, nvn_gpu_shader fs, const ds_st *ds, const poly_st *poly, unsigned unsupported) {
    const struct nvn_gpu_cmd_s *c = ch;
    if (!c || !c->in_pass || !c->late_depth_load || !c->pass_desc.depth.view || !ds->dt || ds->dw ||
        ds->df < NVN_DEPTH_FUNC_NEVER || ds->df >= NVN_DEPTH_FUNC_ALWAYS ||
        !late_depth_replaced(c, c->pass_desc.depth.view, c->pass_layers)) return 0;
    if (unsupported || c->pass_samples != 1 || ds->st || (poly->offset_en & (1u << poly->mode))) {
        if (g.late_depth_diag) {
            unsigned mask = unsupported;
            if (c->pass_samples != 1) mask |= NVN_GPU_LATEZ_SKIP_SAMPLES;
            if (ds->st) mask |= NVN_GPU_LATEZ_SKIP_STENCIL;
            if (poly->offset_en & (1u << poly->mode)) mask |= NVN_GPU_LATEZ_SKIP_POLY_OFFSET;
            atomic_fetch_add_explicit(&g.late_depth_skip_state, 1, memory_order_relaxed);
            atomic_fetch_or_explicit(&g.late_depth_skip_state_mask, mask, memory_order_relaxed);
        }
        return 0;
    }
    if (!fs || !fs->late_depth_safe) {
        if (g.late_depth_diag) {
            atomic_fetch_add_explicit(&g.late_depth_skip_fs, 1, memory_order_relaxed);
            if (fs) atomic_fetch_or_explicit(&g.late_depth_skip_facts, fs->late_depth_facts, memory_order_relaxed);
        }
        return 0;
    }
    return 1;
}

static void late_depth_draw(struct nvn_gpu_cmd_s *c, struct nvn_gpu_pipe_s *p) {
    struct nvn_gpu_shader_s *fs = p->key.st[NVN_GPU_SH_FS].sh;
    const nvn_gpu_view v = c->pass_desc.depth.view;
    if (v && p->key.ds.dt && p->key.ds.dw && !p->key.rast_discard && fs &&
        (fs->late_depth_facts & NVK_FS_WRITES_DEPTH)) {
        late_depth_record(c, v->tex, v->base_level, 1, v->base_layer, c->pass_layers, 1);
        if (g.late_depth_diag) atomic_fetch_add_explicit(&g.late_depth_writers, 1, memory_order_relaxed);
    }
    if (g.late_depth_diag && p->key.late_depth) {
        atomic_fetch_add_explicit(&g.late_depth_draws, 1, memory_order_relaxed);
        const uint64_t frame = atomic_load_explicit(&g.late_depth_frame, memory_order_relaxed);
        if (atomic_load_explicit(&p->late_depth_frame, memory_order_relaxed) != frame &&
            atomic_exchange_explicit(&p->late_depth_frame, frame, memory_order_relaxed) != frame)
            atomic_fetch_add_explicit(&g.late_depth_pipes, 1, memory_order_relaxed);
    }
}

static void late_depth_present(void) {
    if (!g.late_depth_diag) return;
    const unsigned writers = atomic_exchange_explicit(&g.late_depth_writers, 0, memory_order_relaxed);
    const unsigned draws = atomic_exchange_explicit(&g.late_depth_draws, 0, memory_order_relaxed);
    const unsigned pipes = atomic_exchange_explicit(&g.late_depth_pipes, 0, memory_order_relaxed);
    const unsigned shader = atomic_exchange_explicit(&g.late_depth_skip_fs, 0, memory_order_relaxed);
    const unsigned state = atomic_exchange_explicit(&g.late_depth_skip_state, 0, memory_order_relaxed);
    const unsigned facts = atomic_exchange_explicit(&g.late_depth_skip_facts, 0, memory_order_relaxed);
    const unsigned state_mask = atomic_exchange_explicit(&g.late_depth_skip_state_mask, 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&g.late_depth_frame, 1, memory_order_relaxed);
    if (writers || draws || shader || state) {
        char line[192];
        snprintf(line, sizeof line,
                 "writes_depth=%u draws=%u psos=%u skip_shader=%u shader_facts=0x%x skip_state=%u skip_state_mask=0x%x",
                 writers, draws, pipes, shader, facts, state, state_mask);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "depth-replaced", line);
    }
}
