// SPDX-License-Identifier: Apache-2.0
// 只由 rp_draw.c 包含。NVN_RB_GMEM 只读回放沿用 GlobalToStorage 的二分查表和冷热协议。
// 表、访问位、命中的数据在同一个 SSBO 内。差值指向表内偏移，绝不把 CPU 地址当 GPU 指针。
// 共享缓冲按提交轮换，栅栏完成前既不读反馈也不改写。所有状态只在提交线程触碰。
#pragma once

enum {
    GM_ENTRIES = 1 << 13, GM_WORDS = 8, GM_TABLE = GM_ENTRIES * GM_WORDS * 4,
    GM_HEADER = GM_TABLE + GM_ENTRIES / 8, GM_LIMIT = 32 << 20, GM_SLOTS = 4
};
struct gm_piece {
    struct rp_pool_range r;
    uint32_t offset;
    uint8_t unarmed;
    uint64_t seen;
};
struct gm_slot {
    nvn_gpu_buf buf;
    uint64_t capacity, used, fence, sub, epoch, dirty, cpu_gen, buf_gen, mapping;
    int count, unarmed;
    struct gm_piece *pieces;
};
static struct gm_slot gm_slots[GM_SLOTS], *gm_current;
static struct gm_piece *gm_history;
static int gm_count;
static uint64_t gm_serial;

static void gm_reset(void) {
    for (int i = 0; i < GM_SLOTS; i++) {
        if (gm_slots[i].buf) nvn_gpu_buf_release(gm_slots[i].buf, NULL, NULL);
        free(gm_slots[i].pieces);
    }
    memset(gm_slots, 0, sizeof gm_slots);
    free(gm_history); gm_history = NULL; gm_count = 0; gm_current = NULL; gm_serial = 0;
}

static int gm_order(const void *a, const void *b) {
    const struct rp_pool_range *x = a, *y = b;
    if (x->guest != y->guest) return x->guest < y->guest ? -1 : 1;
    return x->bytes == y->bytes ? 0 : (x->bytes > y->bytes ? -1 : 1);
}
static int gm_same(const struct rp_pool_range *a, const struct rp_pool_range *b) {
    return a->guest == b->guest && a->cpu == b->cpu && a->bytes == b->bytes;
}

// 按实际地址复用热度，不跨池复用数据。大池切开，避免一次标量读取拖进数百 MiB。
// 向量读取最宽 16 字节，只能在自然边界切分；表放不下就增大粒度重算，禁止截断。
static int gm_plan(struct gm_slot *s, struct rp_pool_range *p, int n, uint64_t limit) {
    qsort(p, (size_t)n, sizeof *p, gm_order);
    for (uint64_t step = 64u << 10; step <= GM_LIMIT; step *= 2) {
        int j = 0, k = 0;
        uint64_t end = 0, used = GM_HEADER;
        for (int i = 0; i < n && j < GM_ENTRIES; i++) {
            uint64_t a = p[i].guest, hi = a + p[i].bytes;
            if (!a || hi < a || (a | p[i].cpu | hi) & 15u) return 0;
            if (a < end) a = end;
            while (a < hi && j < GM_ENTRIES) {
                uint64_t size = hi - a < step ? hi - a : step;
                if (++j == GM_ENTRIES) break;
                struct gm_piece *v = &s->pieces[j];
                *v = (struct gm_piece){.r = {a, p[i].cpu + (a-p[i].guest), size}};
                while (k < gm_count && gm_history[k+1].r.guest < a) k++;
                if (k < gm_count && gm_same(&gm_history[k+1].r, &v->r)) v->seen = gm_history[k+1].seen;
                // 只带着色器实际访问过的块，避免预读无关池或空洞。超过预算不能交一张假装完整的表。
                if (v->seen && gm_serial-v->seen <= 12) {
                    v->offset = (uint32_t)used;
                    used += size;
                }
                a += size;
            }
            end = a;
        }
        if (j < GM_ENTRIES) {
            if (used > limit || used > GM_LIMIT) return 0;
            s->count = j; s->used = used;
            return 1;
        }
    }
    return 0;
}

static void gm_table(struct gm_slot *s, uint32_t *table) {
    memset(table, 0, GM_HEADER);
    table[4] = GM_TABLE;
    for (int i = 1; i < GM_ENTRIES; i++) {
        uint32_t *b = table + i * GM_WORDS;
        if (i > s->count) { b[0] = b[1] = UINT32_MAX; continue; }
        const struct gm_piece *v = &s->pieces[i];
        uint64_t start = v->r.guest, end = start + v->r.bytes;
        // 冷条目 end=start，差值字段存真实末端。热条目的差值要按无符号 64 位回绕。
        uint64_t stop = v->offset ? end : start, delta = v->offset ? v->offset - start : end;
        memcpy(b, &start, 8); memcpy(b+2, &stop, 8); memcpy(b+4, &delta, 8);
        b[7] = (uint32_t)i;   // 位号加一，0 保留给无效条目。提示为 0 强制走精确二分。
    }
}

// 只消费已完成提交的位图。旧表是不可变快照；同一地址重建池时也只能命中热度，内容总要重新同步。
static struct gm_slot *gm_take(void) {
    struct gm_slot *free_slot = NULL;
    for (int i = 0; i < GM_SLOTS; i++) {
        struct gm_slot *s = &gm_slots[i];
        if (s->fence && !rp_fence_done(s->fence)) continue;
        if (!free_slot) free_slot = s;
        if (!s->fence) continue;
        const uint8_t *bits = nvn_gpu_buf_cpu(s->buf) + GM_TABLE;
        int k = 0;
        for (int j = 1; j <= s->count; j++) {
            if (!(bits[(j-1)/8] & (1u << ((j-1)%8)))) continue;
            while (k < gm_count && gm_history[k+1].r.guest < s->pieces[j].r.guest) k++;
            if (k < gm_count && gm_same(&gm_history[k+1].r, &s->pieces[j].r)) gm_history[k+1].seen = gm_serial;
        }
        s->fence = 0;
    }
    return free_slot;
}

static const char *gm_sync(nvn_gpu_cmd c, struct gm_slot *s, int first) {
    uint64_t dirty = nvn_dirty_now(), mapping = nvn_dirty_mapping_generation();
    uint64_t gen = rp_buf_epoch(), cpu_gen = rp_cpu_write_gen;
    if (!first && !s->unarmed && dirty == s->dirty && mapping == s->mapping && gen == s->buf_gen &&
        cpu_gen == s->cpu_gen && !nvn_dirty_tracking_unreliable()) return NULL;
    int unarmed = 0;
    for (int j = 1; j <= s->count; j++) {
        struct gm_piece *v = &s->pieces[j];
        if (!v->offset) continue;
        uint64_t a = v->r.cpu, size = v->r.bytes;
        if (!rp_pool_find(a, size, NULL, NULL)) return "pool_map_range_retired";
        const void *src = (const void *)(uintptr_t)a;
        // 有未落地的 GPU 写时，从原镜像按命令顺序拷；否则只读这一片，不为裸读取另建整池镜像。
        if (rp_buf_gpu_pending(a, size)) {
            if (!first && !v->unarmed && gen == s->buf_gen && cpu_gen == s->cpu_gen && mapping == s->mapping &&
                !nvn_dirty_since(src, size, s->dirty)) continue;
            nvn_gpu_buf buf; uint64_t off;
            rp_pass_flush(c);
            if (!rp_buf_resolve(c, a, size, &buf, &off) || (off & 3)) return "pool_map_gpu_unresolved";
            nvn_gpu_copy_buf(c, buf, off, s->buf, v->offset, size);
            v->unarmed = 0;   // 镜像的登记和回写会推进 rp_buf_epoch，落地后再从 CPU 取数。
        } else if (first || v->unarmed || mapping != s->mapping || cpu_gen != s->cpu_gen ||
                   gen != s->buf_gen || nvn_dirty_since(src, size, s->dirty)) {
            // 只有重新保护过的页才保证后续写入推进脏页代号。未跟踪、并发解保护或缺少钩子时，
            // 下一笔仍需取新快照，不能因为全局代号没变就复用这一片。
            v->unarmed = !nvn_dirty_protect_armed || !nvn_dirty_protect_armed(src, (size_t)size);
            unarmed |= v->unarmed;
            if (first) {
                if (!rp_cpu_peek(src, nvn_gpu_buf_cpu(s->buf)+v->offset, size)) return "pool_map_cpu_unreadable";
                continue;
            }
            // 同一提交内已经有命令在读它，不能再直写。先安全取快照，再录有序更新。
            void *tmp = malloc((size_t)size);
            if (!tmp || !rp_cpu_peek(src, tmp, size)) { free(tmp); return "pool_map_cpu_unreadable"; }
            rp_pass_flush(c);
            nvn_gpu_buf_write(c, s->buf, v->offset, tmp, size);
            free(tmp);
        }
    }
    s->unarmed = unarmed; s->dirty = dirty; s->mapping = mapping; s->buf_gen = gen; s->cpu_gen = cpu_gen;
    return NULL;
}

static const char *gm_prepare(nvn_gpu_cmd c, unsigned st) {
    const nvn_gpu_caps *caps = caps_cached();
    if (!(caps->storage_stages & (1u << st))) return "pool_map_stage_atomics_unsupported";
    // 回放核心的部分夹具只链绘制模块。没有提交完成、脏页或池快照钩子时，不能使用裸池表。
    if (!rp_pool_mirror_epoch || !rp_pool_ranges || !rp_sub_fence || !rp_fence_done || !nvn_dirty_since)
        return "pool_map_optional_hooks_missing";
    uint64_t sub = rp_sub_serial(), epoch = rp_pool_mirror_epoch(NULL, 0);
    if (gm_current && gm_current->sub == sub && gm_current->epoch == epoch)
        return gm_sync(c, gm_current, 0);

    gm_current = NULL;
    gm_serial++;
    struct gm_slot *s = gm_take();
    if (!s) return "pool_map_in_flight";
    if (!s->pieces) s->pieces = calloc(GM_ENTRIES, sizeof *s->pieces);
    if (!gm_history) gm_history = calloc(GM_ENTRIES, sizeof *gm_history);
    struct rp_pool_range *ranges = malloc(GM_ENTRIES * sizeof *ranges);
    if (!ranges || !s->pieces || !gm_history) { free(ranges); return "pool_map_alloc"; }
    int n = rp_pool_ranges(ranges, GM_ENTRIES-1, &s->epoch);
    int ok = n >= 0 && gm_plan(s, ranges, n, caps->max_ssbo_range);
    free(ranges);
    if (!ok) return n < 0 ? "pool_map_snapshot" : "pool_map_size_or_alignment";
    if (s->capacity < s->used) {
        if (s->buf) nvn_gpu_buf_release(s->buf, NULL, NULL);
        s->buf = NULL; s->capacity = 0;
        nvn_gpu_err err = {0};
        if (!nvn_gpu_ok(nvn_gpu_buf_create(s->used, NVN_GPU_MEM_SHARED, NULL, &s->buf, &err))) return "pool_map_gpu_alloc";
        s->capacity = s->used;
    }
    uint8_t *cpu = nvn_gpu_buf_cpu(s->buf);
    if (!cpu) return "pool_map_not_shared";
    gm_table(s, (uint32_t *)cpu);
    // 即使中途失败，之前已录的有序拷贝也可能引用本缓冲，必须等它们的栅栏。
    s->sub = sub; s->fence = rp_sub_fence();
    const char *why = gm_sync(c, s, 1);
    if (why) return why;
    if (s->epoch != rp_pool_mirror_epoch(NULL, 0)) return "pool_map_range_retired";
    memcpy(gm_history+1, s->pieces+1, (size_t)s->count * sizeof *s->pieces);
    gm_count = s->count; gm_current = s;
    return NULL;
}
