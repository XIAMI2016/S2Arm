// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 持资源锁。客体映射和写代号由前端持有。这里只记每张宿主图上一次已经录入的内容，
// 每级按宿主页形状排成网格，即使某一端已进入常驻尾部也保留独立的拷贝所有权。
#pragma weak nvn_gpu_sparse_phys_drop
#pragma weak nvn_gpu_tex_sparse_info
#pragma weak nvn_gpu_tex_sparse_update
#pragma weak rp_pass_end
#pragma weak rp_pass_is_open
int nvn_sparse_mapped(const void *, uint64_t, uint64_t) __attribute__((weak));
uint64_t nvn_sparse_map_bits(const void *, uint64_t, uint64_t, uint8_t *) __attribute__((weak));
uint64_t nvn_sparse_backing(const void *, uint64_t) __attribute__((weak));

int rp_pool_find(uint64_t, uint64_t, const uint8_t **, uint64_t *);
// 可选的页堆归还计数。无此计数的后端仍按映射代号重试。
uint64_t nvn_gpu_sparse_return_gen(void) __attribute__((weak));
static uint64_t sp_return_gen(void) { return nvn_gpu_sparse_return_gen ? nvn_gpu_sparse_return_gen() : 0; }

enum { SP_PAGE_BYTES = 65536, SP_SUBPAGE = 4096, SP_MAX_LOD = 32 };
enum sp_pending { SP_DONE, SP_DELAYED, SP_RECHECK };
enum sp_content { SP_UNMAPPED, SP_MAPPED_CLEAN, SP_DIRTY_CPU, SP_GPU_WRITTEN };
// 同一物理段挪到格内另一个偏移也算换页。记录裁剪后的精确范围，避免把相邻尾级误判成别名。
struct sp_span {
    uint64_t phys;
    uint32_t off, size;
    struct sp_tile *tile;
    struct sp_span *peer;
};
struct sp_tile {
    uint8_t state, mapped, nspan;
    uint64_t phys, stamp, cpu_hash;
    struct sp_span *span;
};
struct sp_level {
    uint64_t off;
    uint32_t w, h, nx, ny, first, row, rows;
    unsigned th;
};
struct rp_sparse {
    struct rp_sparse *next;
    struct rp_tex *owner;
    struct sp_level lv[SP_MAX_LOD];
    uint32_t tw, th, bw, bh, bpb, guest_tail, host_tail, levels, count, stride;
    uint64_t pool_id, gen, map_gen, stamp, resident;
    uint64_t oom_gen, oom_returns;
    uint32_t cursor;
    enum sp_pending pending;
    int invalid, oom, pool_gone;
    struct sp_tile tile[];
};
static struct rp_sparse *g_sparse_live;
// 普通分页上传共用一次提交的额度。只有成功录入的字节计费，预检、收遍重做和失败的绑定不扣。
static uint64_t g_sp_sub, g_sp_spent;
static nvn_hmap g_sparse_rt = {.klen = sizeof(uint64_t)};
// 仅诊断同一客体物理页的多处映射，绝不把这个键交给后端复用页。
static nvn_hmap g_sparse_phys = {.klen = sizeof(uint64_t)};
static void sp_unlink(struct sp_tile *e) {
    for (unsigned i = 0; i < e->nspan; i++) {
        struct sp_span *r = &e->span[i];
        uint64_t key = r->phys / SP_PAGE_BYTES;
        struct sp_span *head = nvn_hm_get(&g_sparse_phys, &key);
        if (head == r) {
            if (r->peer) nvn_hm_put(&g_sparse_phys, &key, r->peer);
            else nvn_hm_del(&g_sparse_phys, &key);
        } else {
            while (head && head->peer != r) head = head->peer;
            if (head) head->peer = r->peer;
        }
    }
    free(e->span);
    e->span = NULL; e->nspan = 0; e->phys = 0;
}
static int sp_alias(const struct sp_tile *e, int written_only) {
    for (unsigned i = 0; i < e->nspan; i++) {
        const struct sp_span *r = &e->span[i];
        // 每段至多 64 KiB，起点可能在前一个桶。
        const uint64_t first = r->phys / SP_PAGE_BYTES, last = (r->phys + r->size - 1) / SP_PAGE_BYTES;
        for (uint64_t key = first ? first-1 : 0; key <= last; key++) {
            for (struct sp_span *a = nvn_hm_get(&g_sparse_phys, &key); a; a = a->peer) {
                struct sp_tile *p = a->tile;
                if (p == e || a->phys >= r->phys + r->size || r->phys >= a->phys + a->size) continue;
                if (!written_only || p->state == SP_GPU_WRITTEN) return 1;
            }
        }
    }
    return 0;
}
static void sp_track(struct sp_tile *e, struct sp_span *span, unsigned n, const tex_t *t) {
    e->span = span; e->nspan = n; e->phys = n ? span[0].phys : 0;
    if (sp_alias(e, 1)) nvn_unimpl("sparse", "gpu_write_alias", t);
    for (unsigned i = 0; i < n; i++) {
        uint64_t key = span[i].phys / SP_PAGE_BYTES;
        span[i].tile = e;
        span[i].peer = nvn_hm_get(&g_sparse_phys, &key);
        nvn_hm_put(&g_sparse_phys, &key, &span[i]);
    }
}
// 物理池重建可能沿用原地址，且新池没有上一次 CPU 写的代号。宿主页仍在，留待下次同步重传或解绑。
void rp_sparse_phys_drop(uint64_t lo, uint64_t hi) {
    res_mu_lock();
    for (struct rp_sparse *s = g_sparse_live; s; s = s->next) {
        for (uint32_t j = 0; j < s->count; j++) {
            struct sp_tile *e = &s->tile[j];
            for (unsigned i = 0; i < e->nspan; i++) {
                const struct sp_span *r = &e->span[i];
                if (r->phys >= hi || r->phys + r->size <= lo) continue;
                sp_unlink(e);
                e->state = SP_DIRTY_CPU; e->stamp = 0;
                s->invalid = 1; s->pending = SP_RECHECK;
                break;
            }
        }
    }
    res_unlock();
    if (nvn_gpu_sparse_phys_drop) nvn_gpu_sparse_phys_drop(lo, hi);
}
static void sp_release(struct rp_sparse *s) {
    if (!s) return;
    struct rp_sparse **p = &g_sparse_live;
    while (*p != s) p = &(*p)->next;
    *p = s->next;
    for (uint32_t i = 0; i < s->count; i++) sp_unlink(&s->tile[i]);
    free(s);
}

static nvn_gpu_tex_desc sp_desc(const tex_t *t) {
    return (nvn_gpu_tex_desc){.d=t->d, .swz=t->set_swz && t->swz != SWZ_IDENTITY ? t->swz : 0,
        .usage=NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_VIEW_FMT | NVN_GPU_TEX_CPU_UPLOAD | NVN_GPU_TEX_SPARSE};
}
// 1 可用，0 不支持，-1 暂时取不到。查询也会分配贴图结构，不能把 OOM 写进超限负缓存。
static int sp_probe(const tex_t *t, struct rp_sparse *s) {
    if (!t->mem || !t->pool || !(t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) ||
        // 小型未压缩图可先采样再当附件，同址对象须共用原有稠密存储。
        (!fmt_compressed(t->d.format) && t->L.size <= SPARSE_TEX_MAX) ||
        !(t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) || g_rtls.attach_intent || g_rtls.res_frec_gpu ||
        (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET |
                       NVN_TEXTURE_FLAGS_VIDEO_DECODE | NVN_TEXTURE_FLAGS_IMAGE |
                       NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_DISPLAY)) ||
        (t->d.target != NVN_TEXTURE_TARGET_2D && t->d.target != NVN_TEXTURE_TARGET_2D_ARRAY) ||
        t->d.samples > 1 || fmt_depth(t->d.format) || !t->d.levels || t->d.levels > SP_MAX_LOD ||
        !t->L.size || !t->L.layers || t->L.size % t->L.layers || t->L.align != SP_PAGE_BYTES || (t->L.layer_size % SP_PAGE_BYTES) ||
        t->L.size / t->L.layers != t->L.layer_size || t->L.size > UINT64_MAX - (uintptr_t)t->mem ||
        !nvn_gpu_tex_sparse_info || !nvn_gpu_tex_sparse_update || !nvn_sparse_pool_gen ||
        !nvn_sparse_mapped || !nvn_sparse_runs || !nvn_sparse_since || !nvn_sparse_protect || !nvn_sparse_copy) return 0;
    if (nvn_hm_get(&g_sparse_rt, &t->serial)) return 0;
    nvn_gpu_caps caps;
    nvn_gpu_caps_get(&caps);
    if (!(caps.caps & NVN_GPU_CAP_SPARSE_TEX)) return 0;
    uint64_t gen, id;
    nvn_sparse_pool_gen(t->pool, &gen, &id);
    if (!id) { nvn_unimpl("sparse", "pool_gone", t); g_rtls.sparse_epoch++; return -1; }
    nvn_gpu_tex_desc desc = sp_desc(t);
    nvn_gpu_sparse_info info = {0};
    nvn_gpu_rc result = nvn_gpu_tex_sparse_info(&desc, &info);
    if (!nvn_gpu_ok(result)) {
        if (result.code == NVN_GPU_E_UNSUPPORTED || result.code == NVN_GPU_E_ARG) return 0;
        nvn_unimpl("sparse", "probe_failed", t);
        g_rtls.sparse_retry++;
        return -1;
    }
    uint32_t tl[4];
    nvn_tex_sparse_layout(&t->d, tl);
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!tl[0] || info.paged_levels != tl[0] || info.tile_w != tl[1] || info.tile_h != tl[2] ||
        info.tile_d != 1 || info.miptail_first_lod > t->d.levels || bpb <= 0 || bw <= 0 || bh <= 0 ||
        (tl[1] / bw) * (tl[2] / bh) * bpb != SP_PAGE_BYTES) return 0;
    memset(s, 0, sizeof *s);
    s->tw = tl[1]; s->th = tl[2]; s->bw = bw; s->bh = bh; s->bpb = bpb;
    s->levels = t->d.levels; s->guest_tail = tl[0]; s->host_tail = info.miptail_first_lod;
    s->resident = info.tail_bytes + info.metadata_bytes;
    s->stride = 0;
    for (uint32_t l = 0; l < s->levels; l++) {
        struct sp_level *p = &s->lv[l];
        p->w = t->d.width >> l; if (!p->w) p->w = 1;
        p->h = t->d.height >> l; if (!p->h) p->h = 1;
        p->nx = 1 + (p->w - 1) / s->tw; p->ny = 1 + (p->h - 1) / s->th;
        p->first = s->stride;
        if (p->nx > (UINT32_MAX - s->stride) / p->ny) return 0;
        s->stride += p->nx * p->ny;
        p->off = nvn_tex_level_offset(&t->d, l);
        unsigned td;
        nvn_tex_level_tiles(&t->d, l, &p->th, &td);
        if (td || p->th > 5 || (8u << p->th) > s->th / bh) return 0;
        const uint32_t block_rows = 8u << p->th;
        p->row = nvn_tex_level_gobs(&t->d, l) * 64;
        p->rows = (((p->h + bh - 1) / bh + block_rows - 1) / block_rows) * block_rows;
        const uint64_t end = nvn_tex_level_offset(&t->d, l+1);
        if ((uint64_t)p->row < ((uint64_t)p->w + bw - 1) / bw * bpb ||
            !p->rows || p->off > end || end > t->L.layer_size || end - p->off != (uint64_t)p->row * p->rows) return 0;
        if (l < s->guest_tail && (p->off % SP_PAGE_BYTES || block_rows != s->th / bh ||
            p->row != p->nx * (s->tw / bw) * bpb || p->rows != p->ny * (s->th / bh))) return 0;
    }
    if (s->stride > UINT32_MAX / t->L.layers) return 0;
    s->count = s->stride * t->L.layers;
    return 1;
}
static int sp_init(struct rp_tex *x, const struct rp_sparse *shape) {
    struct rp_sparse *s = calloc(1, sizeof *s + (size_t)shape->count * sizeof *s->tile);
    if (!s) return 0;
    *s = *shape;
    s->owner = x; x->tiles = s;
    s->next = g_sparse_live; g_sparse_live = s;
    return 1;
}

// 客体分页级的一格恰好一页。尾部至少有一维不满整页，按该级实际块高和补齐的行宽取连续子段。
// 每段单独从偏移零解排布，避免把尾部副本指针减去数 GiB 的层偏移。
struct sp_region {
    uint64_t addr;
    uint32_t size, row, rows;
    NVNcopyRegion rect;
};
static struct sp_region sp_region_of(const struct rp_sparse *s, const tex_t *t,
                                     uint32_t l, uint32_t z, uint32_t x, uint32_t y) {
    const struct sp_level *p = &s->lv[l];
    const uint32_t x0 = x*s->tw, y0 = y*s->th, w = p->w-x0, h = p->h-y0;
    const uint32_t pitch = s->tw / s->bw * s->bpb, rows = s->th / s->bh;
    const uint32_t row = p->row - x*pitch < pitch ? p->row - x*pitch : pitch;
    const uint32_t nr = p->rows - y*rows < rows ? p->rows - y*rows : rows;
    uint64_t off = (uint64_t)z*t->L.layer_size + p->off + (uint64_t)y*rows*p->row + (uint64_t)x*pitch*nr;
    return (struct sp_region){(uintptr_t)t->mem + off, row*nr, row, nr,
        {(int)x0, (int)y0, 0, (int)(w < s->tw ? w : s->tw), (int)(h < s->th ? h : s->th), 1}};
}

// Finalize 可先于虚拟页表清理。只读已核对过活池的段，部分映射的尾级其余字节补零。
static void sp_read(const tex_t *t, const struct sp_tile *e, const struct sp_region *r, uint8_t *tmp, int protect) {
    if (e->nspan != 1 || e->span[0].size != r->size) memset(tmp, 0, r->size);
    for (unsigned i = 0; i < e->nspan; ++i) {
        const struct sp_span *a = &e->span[i];
        if (protect) nvn_sparse_protect(t->pool, r->addr + a->off, a->size);
        nvn_sparse_copy(t->pool, tmp + a->off, r->addr + a->off, a->size);
    }
}

static int sp_upload(struct rp_sparse *s, nvn_gpu_cmd c, const tex_t *t, struct sp_tile *e,
                     const struct sp_region *r, unsigned l, unsigned z, uint8_t *tmp) {
    uint8_t *linear = tmp + SP_PAGE_BYTES;
    const uint32_t pitch = ((r->rect.width + s->bw - 1) / s->bw) * s->bpb;
    const uint32_t bytes = pitch * ((r->rect.height + s->bh - 1) / s->bh);
    if (!pitch || !bytes || bytes > r->size || r->size > SP_PAGE_BYTES) return 0;
    if (e->mapped) {
        sp_read(t, e, r, tmp, 1);
        nvn_texdesc part = {.target=NVN_TEXTURE_TARGET_2D, .format=t->d.format, .depth=1, .levels=1,
            .width=r->row / s->bpb * s->bw, .height=r->rows * s->bh, .pkg_layout=(int)s->lv[l].th + 1};
        if (nvn_deswizzle_rect(&part, 0, 0, tmp, 0, 0, pitch, bytes/pitch, linear, pitch)) return 0;
    } else memset(linear, 0, bytes);
    nvn_gpu_tex_upload(c, s->owner->g, l, z, &r->rect, linear, pitch, bytes);
    if (nvn_gpu_cmd_record_ok && !nvn_gpu_cmd_record_ok(c)) return 0;
    up_bytes_add(bytes);
    e->state = e->mapped ? SP_MAPPED_CLEAN : SP_UNMAPPED;
    return 1;
}

// 拷贝可能只覆盖一格的一角。预算不足以容纳整图时，先初始化本次触及的格，
// 否则拷贝后的 GPU 所有权会把同一格内尚未传过的字节一起冻结。
struct sp_focus { uint32_t level, base; const NVNcopyRegion *r; int write; };
static int sp_overlaps(const struct sp_focus *f, uint32_t l, uint32_t z, const NVNcopyRegion *tile) {
    const NVNcopyRegion *r = f->r;
    int64_t first = (int64_t)f->base + r->zoffset;
    return f->level == l && z >= first && z < first + (r->depth > 0 ? r->depth : 1) &&
        (int64_t)r->xoffset + r->width > tile->xoffset && (int64_t)tile->xoffset + tile->width > r->xoffset &&
        (int64_t)r->yoffset + r->height > tile->yoffset && (int64_t)tile->yoffset + tile->height > r->yoffset;
}
// 普通页通常只有一段。尾级按 4 KiB 页取身份，洞也占格内偏移，不能只比较合并后的物理地址列表。
static int sp_backing(const tex_t *t, const struct sp_region *r, struct sp_span *span) {
    if (r->size == SP_PAGE_BYTES && nvn_sparse_backing) {
        uint64_t phys = nvn_sparse_backing(t->pool, r->addr);
        if (phys && rp_pool_find(phys, r->size, NULL, NULL)) { span[0] = (struct sp_span){.phys=phys, .size=r->size}; return 1; }
    }
    int n = 0;
    for (uint32_t off = 0; off < r->size;) {
        const uint32_t skip = (r->addr + off) % SP_SUBPAGE;
        uint32_t size = SP_SUBPAGE - skip;
        if (size > r->size - off) size = r->size - off;
        uint64_t run[1][2];
        int k = nvn_sparse_runs(t->pool, r->addr + off, size, run, 1);
        if (k < 0) return -1;
        if (k && rp_pool_find(run[0][0] + skip, size, NULL, NULL)) {
            uint64_t phys = run[0][0] + skip;
            if (n && span[n-1].phys + span[n-1].size == phys && span[n-1].off + span[n-1].size == off)
                span[n-1].size += size;
            else span[n++] = (struct sp_span){.phys=phys, .off=off, .size=size};
        }
        off += size;
    }
    return n;
}
static int sp_same_spans(const struct sp_tile *e, const struct sp_span *span, int n) {
    if (n != e->nspan) return 0;
    for (int i = 0; i < n; i++)
        if (span[i].phys != e->span[i].phys || span[i].off != e->span[i].off || span[i].size != e->span[i].size) return 0;
    return 1;
}

// 部分映射时不能用整格补零修复空洞写，那会一起抹掉同格的有效 GPU 数据。
// 每个 GOB（64 字节 × 8 块行）完全落在一个 4 KiB 页内。只检查本次写矩形相交的 GOB。
static int sp_write_covered(const struct rp_sparse *s, const struct sp_focus *f) {
    if (!f || !f->write || f->level < s->guest_tail || f->level >= s->levels) return 1;
    const NVNcopyRegion *r = f->r;
    const struct sp_level *p = &s->lv[f->level];
    const uint32_t x0 = (uint32_t)r->xoffset / s->bw * s->bpb, y0 = (uint32_t)r->yoffset / s->bh;
    const uint32_t x1 = (((uint32_t)r->xoffset + r->width + s->bw-1) / s->bw) * s->bpb;
    const uint32_t y1 = ((uint32_t)r->yoffset + r->height + s->bh-1) / s->bh;
    const uint32_t pitch = s->tw / s->bw * s->bpb, rows = s->th / s->bh;
    const uint64_t first = (uint64_t)f->base + r->zoffset, end = first + (r->depth > 0 ? r->depth : 1);
    for (uint64_t z = first; z < end && z < s->owner->src.L.layers; z++)
        for (uint32_t y = y0/8*8; y < y1 && y < p->rows; y += 8)
            for (uint32_t x = x0/64*64; x < x1 && x < p->row; x += 64) {
                const struct sp_tile *e = &s->tile[z*s->stride+p->first+y/rows*p->nx+x/pitch];
                if (!e->mapped) continue;   // 整格空洞写后补零
                const struct sp_region a = sp_region_of(s, &s->owner->src, f->level, z, x/pitch, y/rows);
                const uint64_t off = nvn_bl_offset(x%pitch, y%rows, 0, a.row, a.rows, p->th, 0);
                unsigned i = 0;
                while (i < e->nspan && off >= e->span[i].off + e->span[i].size) i++;
                if (i == e->nspan || off < e->span[i].off) return 0;
            }
    return 1;
}

struct sp_plan {
    struct sp_span *span;
    uint8_t replace, nspan, mapped, upload, checked, overwrite, deferred;
};
// 分页级必须整格有后备。尾级允许部分映射，失效的段与空洞等价。
static int sp_snapshot(const struct rp_sparse *s, const tex_t *t, const struct sp_region *r,
                       uint32_t l, const uint8_t *bits, struct sp_span *span) {
    const uint64_t page = (r->addr - (uintptr_t)t->mem) / SP_PAGE_BYTES;
    if (l < s->guest_tail && !(bits ? (bits[page/8] >> (page%8)) & 1 : nvn_sparse_mapped(t->pool, r->addr, r->size))) return 0;
    int n = sp_backing(t, r, span);
    if (l < s->guest_tail && n > 0) {
        uint32_t covered = 0;
        for (int i = 0; i < n; i++) covered += span[i].size;
        if (covered != r->size) return 0;
    }
    return n;
}
// 日志绕回时不能把同池其他区域的映射误报成冲突；按计划的格身份逐段复核。
static int sp_plan_changed(const struct rp_sparse *s, const tex_t *t, const struct sp_plan *plan, uint64_t seq) {
    if (nvn_sparse_log_hit && nvn_sparse_log_seq &&
        !nvn_sparse_log_hit(t->pool, &seq, (uintptr_t)t->mem, t->L.size)) return 0;
    for (uint32_t z = 0; z < t->L.layers; z++) for (uint32_t l = 0; l < s->levels; l++) {
        const struct sp_level *p = &s->lv[l];
        for (uint32_t j = 0; j < p->nx*p->ny; j++) {
            const uint32_t idx = z*s->stride + p->first + j;
            const struct sp_plan *q = &plan[idx];
            const struct sp_region r = sp_region_of(s, t, l, z, j%p->nx, j/p->nx);
            struct sp_span span[SP_PAGE_BYTES / SP_SUBPAGE + 1];
            int n = sp_snapshot(s, t, &r, l, NULL, span);
            const struct sp_tile expected = {.nspan=q->nspan, .span=q->replace ? q->span : s->tile[idx].span};
            if (!sp_same_spans(&expected, span, n)) return 1;
        }
    }
    return 0;
}
enum { SP_SYNC_FAILED, SP_SYNC_OK, SP_END_PASS, SP_RETRY, SP_POOL_GONE };
static int sp_pool_gone(struct rp_sparse *s, const tex_t *t) {
    nvn_unimpl("sparse", "pool_gone", t);
    s->pool_gone = 1;
    return SP_POOL_GONE;
}
// 先按预算决定本次可见的格，再把绑定一次交给后端。后端失败时丢弃整份计划，旧身份和所有权不动。
// map_gen 只标识已查过的页表，gen 则要等所有格都处理完再发布。
static int sp_sync_once(struct rp_sparse *s, const tex_t *t, nvn_gpu_cmd c, const struct sp_focus *focus) {
    if (s->pool_gone) return SP_POOL_GONE;
    uint64_t gen, id;
    nvn_sparse_pool_gen(t->pool, &gen, &id);
    if (!id) return sp_pool_gone(s, t);
    const uint64_t stamp = nvn_dirty_now();
    const int unreliable = nvn_dirty_tracking_unreliable();
    const int check = stamp != s->stamp || unreliable || s->pending == SP_RECHECK;
    // 预留前取值。若在预留失败与发布锁存之间退休，下一次解析仍看得见新归还的页。
    const uint64_t returned = sp_return_gen();
    const int wake = s->oom && s->oom_returns != returned;
    if (id == s->pool_id && !s->invalid && gen == s->map_gen && !check && !s->pending && !wake) return SP_SYNC_OK;
    // 先取日志游标再取代号；二者间发生的映射必须参与本次计划。
    const uint64_t seq = nvn_sparse_log_seq ? nvn_sparse_log_seq(t->pool) : 0;
    nvn_sparse_pool_gen(t->pool, &gen, &id);
    if (!id) return sp_pool_gone(s, t);
    const int reset = id != s->pool_id, remap = reset || s->invalid || gen != s->map_gen;
    int heap_full = s->oom && !remap && !wake && s->oom_gen == gen;

    uint64_t budget = 256ull << 20;
#ifdef S2A_TEST_SPARSE_CORE
    extern uint64_t rp_test_sparse_budget;
    budget = rp_test_sparse_budget;
#endif
    const uint64_t sub = rp_sub_serial();
    if (sub != g_sp_sub) { g_sp_sub = sub; g_sp_spent = 0; }
    budget = budget > g_sp_spent ? budget - g_sp_spent : 0;
    if (!focus && !remap && !check && !budget) return SP_SYNC_OK;
    if (s->count <= budget / SP_PAGE_BYTES) focus = NULL;
    uint32_t resume = s->count;
    uint8_t *bits = NULL, *tmp = NULL;
    nvn_gpu_sparse_tile *ops = NULL;
    uint32_t n = 0;
    enum sp_pending pending = SP_DONE;
    int uploaded = 0, has_upload = 0, ok = SP_SYNC_FAILED;
    struct sp_plan *plan = calloc(s->count, sizeof *plan);
    if (!plan) goto oom;
    if (remap && nvn_sparse_map_bits && !((uintptr_t)t->mem % SP_PAGE_BYTES)) {
        bits = malloc((size_t)((t->L.size / SP_PAGE_BYTES + 7) / 8));
        if (!bits) goto oom;
        nvn_sparse_map_bits(t->pool, (uintptr_t)t->mem, t->L.size, bits);
    }
    // 按层内线性索引环扫。持续重写低号格时，高号格也能在随后提交分到额度。
    for (uint32_t step = 0, idx = s->cursor, l = 0; step < s->count; step++, idx++) {
        if (idx == s->count) idx = 0;
        const uint32_t z = idx / s->stride, rel = idx % s->stride;
        if (!rel) l = 0;
        while (l+1 < s->levels && rel >= s->lv[l+1].first) l++;
        const struct sp_level *p = &s->lv[l];
        const int resident = l >= s->host_tail || l >= s->guest_tail;
        const uint32_t j = rel - p->first, x = j%p->nx, y = j/p->nx;
        struct sp_tile *e = &s->tile[idx];
        struct sp_plan *q = &plan[idx];
        struct sp_region r = sp_region_of(s, t, l, z, x, y);
        if (remap) {
            struct sp_span span[SP_PAGE_BYTES / SP_SUBPAGE + 1];
            int k = sp_snapshot(s, t, &r, l, bits, span);
            if (k < 0) { ok = SP_RETRY; goto done; }
            q->nspan = k;
            q->replace = !sp_same_spans(e, span, k);
            if (q->replace && k) {
                q->span = malloc((size_t)k * sizeof *span);
                if (!q->span) goto oom;
                memcpy(q->span, span, (size_t)k * sizeof *span);
            }
        } else q->nspan = e->nspan;
        const uint64_t phys = q->replace ? (q->nspan ? q->span[0].phys : 0) : e->phys;
        q->mapped = phys != 0;
        // 本代未拿到页的格仍保留物理快照，不因无关 CPU 写反复触发绑定。
        if (heap_full && !resident && !e->mapped) { q->mapped = 0; continue; }
        const uint64_t since = phys && phys == e->phys ? UINT64_MAX : s->gen;
        int dirty = reset || q->replace || e->mapped != q->mapped || e->state == SP_DIRTY_CPU ||
            ((remap || check) && e->mapped && nvn_sparse_since(t->pool, r.addr, r.size, since, e->stamp));
        // Android 256 KiB 分块下，相邻 +64 / +192 KiB 写也命中；跟踪不可靠时每次都命中。
        // 页表身份不变时，只有客体字节真变过才能覆盖 GPU 拷贝。先保护再取样，之后的写下次仍可见。
        if (dirty && !reset && !q->replace && e->state == SP_GPU_WRITTEN) {
            if (!tmp && !(tmp = malloc(2 * SP_PAGE_BYTES))) goto oom;
            sp_read(t, e, &r, tmp, !unreliable);
            dirty = gland_hash(tmp, r.size) != e->cpu_hash;
            q->checked = !dirty;
            q->overwrite = dirty;
        }
        if (dirty && (resident || q->mapped)) {
            // 两端任一已进尾部的格都必须初始化，包括空洞；它们不占普通页的分批预算。
            const int targeted = focus && sp_overlaps(focus, l, z, &r.rect);
            // 普通采样分批上传。拷贝指令只录一次，哪怕额度已用尽也须初始化相交格，保留部分写之外的内容。
            if (!resident && (focus ? !targeted : r.size > budget)) {
                // 绑定在段首生效，撤掉已驻留页还会破坏本段先前的绘制。新格保持未绑。
                q->mapped = e->mapped;
                q->deferred = 1; pending = SP_DELAYED;
                if (!focus && resume == s->count) resume = idx;
            } else {
                if (!resident && !focus) budget -= r.size;
                q->upload = has_upload = 1;
                if (!tmp && !(tmp = malloc(2 * SP_PAGE_BYTES))) goto oom;
            }
        }
        if (l >= s->host_tail || (l < s->guest_tail ? e->mapped == q->mapped : s->pool_id != 0)) continue;
        if (!ops && !(ops = calloc(s->count, sizeof *ops))) goto oom;
        ops[n++] = (nvn_gpu_sparse_tile){.level=l, .layer=z, .tile_x=x, .tile_y=y,
            .flags=resident ? 0 : q->mapped ? NVN_GPU_SPARSE_OPTIONAL : NVN_GPU_SPARSE_UNMAP};
    }
    if ((n || has_upload) && rp_pass_is_open && rp_pass_is_open()) { ok = SP_END_PASS; goto done; }
    uint64_t current_gen, current_id;
    nvn_sparse_pool_gen(t->pool, &current_gen, &current_id);
    if (current_id != id || (current_gen != gen && sp_plan_changed(s, t, plan, seq))) {
        ok = SP_RETRY;
        goto done;
    }
    if (n) {
        nvn_gpu_rc result = nvn_gpu_tex_sparse_update(c, s->owner->g, ops, n);
        if (!nvn_gpu_ok(result)) {
            nvn_unimpl("sparse", result.code == NVN_GPU_E_OOM ? "bind_oom" : "bind_failed", t);
            goto done;
        }
        // share_key 为零，独占映射必须拿到新页，不能清掉带既有内容的复用页。
        for (uint32_t i = 0; i < n; ++i) {
            const nvn_gpu_sparse_tile *op = &ops[i];
            if (op->flags == NVN_GPU_SPARSE_DEFERRED && op->level < s->guest_tail) {
                const struct sp_level *p = &s->lv[op->level];
                struct sp_plan *q = &plan[op->layer*s->stride + p->first + op->tile_y*p->nx + op->tile_x];
                q->mapped = q->upload = 0;
                if (!heap_full) nvn_unimpl("sparse", "bind_oom", t);
                heap_full = 1;
            } else if ((op->flags & ~NVN_GPU_SPARSE_OPTIONAL) != NVN_GPU_SPARSE_NEW && op->flags != NVN_GPU_SPARSE_UNMAP) {
                nvn_unimpl("sparse", "unexpected_page", t);
                goto done;
            }
        }
        for (uint32_t i = 0; i < n; ++i) {
            if (ops[i].flags == NVN_GPU_SPARSE_DEFERRED) continue;
            if (ops[i].flags == NVN_GPU_SPARSE_UNMAP) s->resident -= SP_PAGE_BYTES;
            else s->resident += SP_PAGE_BYTES;
        }
    }
    // 先撤下所有旧段，避免交换两格映射时拿一新一旧两个快照误报别名。
    for (uint32_t i = 0; i < s->count; i++) if (plan[i].replace) sp_unlink(&s->tile[i]);
    ok = SP_SYNC_OK;
    for (uint32_t z = 0; z < t->L.layers; z++) for (uint32_t l = 0; l < s->levels; l++) {
        const struct sp_level *p = &s->lv[l];
        for (uint32_t j = 0; j < p->nx*p->ny; j++) {
            const uint32_t idx = z*s->stride+p->first+j;
            struct sp_tile *e = &s->tile[idx];
            struct sp_plan *q = &plan[idx];
            if (q->replace) { sp_track(e, q->span, q->nspan, t); q->span = NULL; }
            e->mapped = q->mapped;
            if (q->checked) e->stamp = stamp;
            if (!q->upload) {
                if (!e->mapped) e->state = SP_UNMAPPED;
                else if (q->deferred) {
                    if (q->overwrite) nvn_unimpl_count_only("sparse", "gpu_tile_cpu_overwrite");
                    e->state = SP_DIRTY_CPU;
                }
                continue;
            }
            struct sp_region r = sp_region_of(s, t, l, z, j%p->nx, j/p->nx);
            if (!ok || !sp_upload(s, c, t, e, &r, l, z, tmp)) {
                if (ok) nvn_unimpl("sparse", "tile_upload", t);
                // 录制失败时同一后备上的 GPU 内容仍有效，下次按旧写代号复核。
                if (!q->overwrite) e->state = SP_DIRTY_CPU;
                pending = SP_RECHECK; ok = SP_SYNC_FAILED;
            } else {
                if (q->overwrite) nvn_unimpl_count_only("sparse", "gpu_tile_cpu_overwrite");
                e->stamp = stamp; uploaded = 1;
                if (l < s->host_tail && l < s->guest_tail) g_sp_spent += r.size;
            }
        }
    }
    if (!focus) s->cursor = resume < s->count ? resume : 0;
    if (uploaded) { g_uploads++; g_rtls.uploads++; }
    s->pool_id = id; s->map_gen = gen; s->stamp = stamp; s->pending = pending; s->invalid = 0;
    s->oom = heap_full; s->oom_gen = heap_full ? gen : 0; s->oom_returns = returned;
    if (!pending && !heap_full) s->gen = gen;
    goto done;
oom:
    nvn_unimpl("sparse", "sync_allocation", t);
done:
    if (plan) for (uint32_t i = 0; i < s->count; i++) free(plan[i].span);
    free(plan); free(bits); free(ops); free(tmp);
    return ok;
}

static int sp_sync(struct rp_sparse *s, const tex_t *t, nvn_gpu_cmd c, const struct sp_focus *focus) {
    for (int i = 0; i < 3; ++i) {
        int rc = sp_sync_once(s, t, c, focus);
        if (rc != SP_RETRY) return rc;
    }
    nvn_unimpl("sparse", "backing_changed", t);
    return SP_SYNC_FAILED;
}

// pass-end 抓帧会按序号取后端图，不能持资源锁收通道。丢弃旧计划，在新锁区内重新读页表、写代号和存储身份。
static struct rp_tex *sp_resolve_locked(struct rp_tex *x, const tex_t *t, nvn_gpu_cmd c,
                                        const struct sp_focus *focus, int reg) {
    int result = sp_sync(x->tiles, t, c, focus);
    if (result == SP_END_PASS && rp_pass_end) {
        const uint64_t serial = t->serial, uid = x->uid;
        const nvn_gpu_tex g = x->g;
        const int has_v = reg >= 0 && g_treg[reg].has_v;
        view_t v = {0};
        if (has_v) v = g_treg[reg].v;
        res_unlock();
        rp_pass_end(c);
        res_mu_lock();
        x = nvn_hm_get(&g_by_serial, &serial);
        if (!x || x->uid != uid || x->g != g || !x->tiles || !x->users || x->src.serial != serial ||
            t->serial != serial || x->mem != t->mem || x->src.pool != t->pool ||
            (reg >= 0 && (reg >= g_ntreg || (g_tpool_n && reg >= g_tpool_n) || !g_treg[reg].ok ||
                g_treg[reg].t.serial != serial || g_treg[reg].t.pool != t->pool || g_treg[reg].t.mem != t->mem ||
                g_treg[reg].has_v != has_v ||
                (has_v && memcmp(&g_treg[reg].v, &v, sizeof v))))) {
            nvn_unimpl("sparse", "changed_during_pass_end", NULL);
            return NULL;
        }
        result = sp_sync(x->tiles, t, c, focus);
    }
    if (result == SP_END_PASS) nvn_unimpl("sparse", "pass_still_open", t);
    if (result == SP_POOL_GONE) g_rtls.sparse_epoch++;
    if (result != SP_SYNC_OK) return NULL;
    // 采样允许暂留空洞；明确要拷贝的源/目标不能把预算拒绝的有效页当空洞。
    struct rp_sparse *s = x->tiles;
    if (focus && s->oom && focus->level < s->levels) {
        const struct sp_level *p = &s->lv[focus->level];
        for (uint32_t z = 0; z < t->L.layers; z++) for (uint32_t j = 0; j < p->nx*p->ny; j++) {
            const struct sp_tile *e = &s->tile[z*s->stride + p->first + j];
            if (!e->nspan || e->mapped) continue;
            struct sp_region r = sp_region_of(s, t, focus->level, z, j%p->nx, j/p->nx);
            if (sp_overlaps(focus, focus->level, z, &r.rect)) return NULL;
        }
    }
    if (!sp_write_covered(x->tiles, focus)) {
        nvn_unimpl("sparse", "partial_tail_write", t);
        return NULL;
    }
    return x;
}

// 区域的层号 = 视图起始层 + zoffset。空洞没有可写内容，宿主尾里的空洞写后仍要补零。
void rp_tex_copy_written(nvn_gpu_cmd c, const tex_t *t, uint32_t level, uint32_t base, const NVNcopyRegion *r) {
    res_mu_lock();
    struct rp_tex *x = nvn_hm_get(&g_by_serial, &t->serial);
    struct rp_sparse *s = x ? x->tiles : NULL;
    if (!s) mark_gpu_written_locked(t, g_nlinear_wb || linear_wb_on());
    else if (nvn_gpu_cmd_record_ok && !nvn_gpu_cmd_record_ok(c)) nvn_unimpl("sparse", "copy_failed", t);
    else if (level < s->levels && r->xoffset >= 0 && r->yoffset >= 0 && r->zoffset >= 0 && r->width > 0 && r->height > 0) {
        const struct sp_level *p = &s->lv[level];
        uint64_t first = (uint64_t)base + r->zoffset, end = first + (r->depth > 0 ? r->depth : 1);
        for (uint64_t z = first; z < end && z < t->L.layers; z++)
            for (uint32_t y = r->yoffset / s->th; y < p->ny && y*s->th < (uint32_t)r->yoffset+r->height; y++)
                for (uint32_t i = r->xoffset / s->tw; i < p->nx && i*s->tw < (uint32_t)r->xoffset+r->width; i++) {
                    struct sp_tile *e = &s->tile[z*s->stride+p->first+y*p->nx+i];
                    if (!e->mapped) {
                        if (level >= s->host_tail || level >= s->guest_tail) { e->state = SP_DIRTY_CPU; s->pending = SP_RECHECK; }
                        continue;
                    }
                    if (!e->nspan) continue;   // 放锁录制期间物理池已注销，留待重查，不能再读旧页表。
                    if (e->state != SP_GPU_WRITTEN) {
                        // 仅在 GPU 接管时建立客体基线。资源锁保护同一块暂存区，纯采样页无需散列。
                        static uint8_t guest[SP_PAGE_BYTES];
                        const struct sp_region region = sp_region_of(s, t, level, z, i, y);
                        sp_read(t, e, &region, guest, !nvn_dirty_tracking_unreliable());
                        e->cpu_hash = gland_hash(guest, region.size);
                    }
                    if (sp_alias(e, 0))
                        nvn_unimpl("sparse", "gpu_write_alias", t);
                    e->state = SP_GPU_WRITTEN;
                }
    }
    res_unlock();
}
