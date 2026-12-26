// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 后端私有。持 sp_mu；锁序 g_mu → sp_mu → 显存账。释放走 raw，绝不在页锁下 drain DQ。
#pragma once
#include <stdatomic.h>

enum { SP_PAGE = 65536, SP_PAGES = 512, SP_KEYS = 4096, SP_MAX_BLOCKS = 64 }; // 默认硬上限 2 GiB（含热块）
struct sp_page {
    struct sp_block *block;
    struct sp_page *next;
    struct sp_batch *creator;  // 还没封口的段；其它段不能拿它当作已经初始化过的页
    uint64_t key, image_id;
    uint32_t slot, format, refs, bound, bucket, staged;
    int keep, aliased;
};
struct sp_block {
    struct sp_block *next;
    VkDeviceMemory memory;
    uint32_t type, used;
    uint64_t bits[SP_PAGES / 64];
    struct sp_page pages[SP_PAGES];
};
static pthread_mutex_t sp_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    VkDevice device;
    struct sp_block *head[VK_MAX_MEMORY_TYPES], *hot[VK_MAX_MEMORY_TYPES];
    struct sp_page *keys[SP_KEYS];
    uint64_t address, rejected, conflicts, next_image_id;
    uint32_t blocks, live, max_blocks;
} sp;

static VkDeviceSize sp_offset(const struct sp_page *p) {
    return (VkDeviceSize)(p - p->block->pages) * SP_PAGE;
}
static void sp_free_block(struct sp_block *b) {
    struct sp_block **link = &sp.head[b->type];
    while (*link != b) link = &(*link)->next;
    *link = b->next;
    if (sp.hot[b->type] == b) sp.hot[b->type] = NULL;
    dq_raw_free_memory(sp.device, b->memory, NULL);
    sp.blocks--;
    free(b);
}
static void sp_reset(void) {
    for (unsigned i = 0; i < VK_MAX_MEMORY_TYPES; i++)
        while (sp.head[i]) sp_free_block(sp.head[i]);
    memset(&sp, 0, sizeof sp);
}
// 供回放查询的可选计数器。只有页真正回到空闲表才推进；发布解绑、销毁客体对象都可能早于退休。
static _Atomic uint64_t sp_returns;
uint64_t nvn_gpu_sparse_return_gen(void);
uint64_t nvn_gpu_sparse_return_gen(void) { return atomic_load_explicit(&sp_returns, memory_order_relaxed); }

static struct sp_page *sp_try_alloc(uint32_t type, int *exhausted) {
    struct sp_block *b = sp.head[type];
    while (b && b->used == SP_PAGES) b = b->next;
    if (!b) {
        const uint32_t limit = sp.max_blocks ? sp.max_blocks : SP_MAX_BLOCKS;
        if (sp.blocks >= limit) {
            for (unsigned i = 0; i < VK_MAX_MEMORY_TYPES; i++)
                if (sp.hot[i]) { sp_free_block(sp.hot[i]); break; }
        }
        if (sp.blocks >= limit) {
            *exhausted = 1;
            sp.rejected++;
            VKLOG("【红】稀疏物理预算耗尽：%u 块，拒绑累计 %llu", limit, (unsigned long long)sp.rejected);
            return NULL;
        }
        b = calloc(1, sizeof *b);
        if (!b) return NULL;
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = SP_PAGE * SP_PAGES, .memoryTypeIndex = type};
        VkResult rc = ma_alloc(sp.device, &ai, &b->memory, NVK_MA_SPARSE);
        if (rc != VK_SUCCESS) {
            *exhausted = rc == VK_ERROR_OUT_OF_DEVICE_MEMORY || rc == VK_ERROR_OUT_OF_HOST_MEMORY;
            free(b);
            sp.rejected++;
            VKLOG("【红】稀疏堆分配失败，类型 %u，拒绑累计 %llu", type, (unsigned long long)sp.rejected);
            return NULL;
        }
        sp.blocks++;
        b->type = type;
        b->next = sp.head[type];
        sp.head[type] = b;
    }
    if (!b->used) sp.hot[type] = NULL;
    unsigned word = 0;
    while (b->bits[word] == UINT64_MAX) word++;
    unsigned bit = (unsigned)__builtin_ctzll(~b->bits[word]);
    b->bits[word] |= UINT64_C(1) << bit;
    b->used++;
    sp.live++;
    struct sp_page *p = &b->pages[word * 64 + bit];
    *p = (struct sp_page){.block = b, .refs = 1};
    return p;
}
static struct sp_page *sp_alloc(uint32_t type) {
    int exhausted = 0;
    return sp_try_alloc(type, &exhausted);
}
static struct sp_page **sp_bucket(uint64_t key, uint32_t format) {
    return &sp.keys[((key >> 16) ^ (key >> 32) ^ format) % SP_KEYS];
}
static void sp_forget(struct sp_page *p) {
    struct sp_page **link = sp_bucket(p->key, p->format);
    while (*link != p) link = &(*link)->next;
    *link = p->next;
    p->key = 0;
    p->keep = 0;
}
static void sp_free_page(struct sp_page *p) {
    if (p->key) sp_forget(p);
    struct sp_block *b = p->block;
    unsigned i = (unsigned)(p - b->pages);
    b->bits[i / 64] &= ~(UINT64_C(1) << (i % 64));
    sp.live--;
    atomic_fetch_add_explicit(&sp_returns, 1, memory_order_relaxed);
    if (!--b->used) {
        if (sp.hot[b->type]) sp_free_block(b);
        else sp.hot[b->type] = b;
    }
}
static void sp_unref(struct sp_page *p) {
    if (p && !--p->refs && !p->keep) sp_free_page(p);
}
void nvn_gpu_sparse_phys_drop(uint64_t lo, uint64_t hi) {
    pthread_mutex_lock(&sp_mu);
    for (unsigned i = 0; i < SP_KEYS; i++) {
        struct sp_page *next;
        for (struct sp_page *p = sp.keys[i]; p; p = next) {
            next = p->next;
            if (p->key >= lo && p->key < hi) {
                sp_forget(p);
                if (!p->refs) sp_free_page(p);
            }
        }
    }
    pthread_mutex_unlock(&sp_mu);
}

// 页表只存索引与页引用，不为未驻留区域分显存。每段每图一个组，每个虚拟页最多一条 bind。
struct sp_slot {
    struct sp_page *page, *bound; // 提交顺序的期望值、按 fence 退休顺序确认的实际值
    uint32_t pending, winner, in_flight;
};
struct sp_image {
    VkImage image;
    uint64_t id;
    uint32_t w, h, layers, format, type;
    nvn_gpu_sparse_info info;
    uint32_t base[32], cols[32], stride;
    struct sp_slot *slots;
    struct sp_group *recording;
    VkSparseMemoryBind *opaque;
    struct sp_page **tails;
    uint32_t ntail, bucket;
};
struct sp_change {
    struct sp_slot *slot;
    struct sp_page *page;
    int keep;
};
struct sp_group {
    struct sp_group *next;
    struct sp_image *im;
    struct sp_batch *owner;
    uint32_t n, cap;
    struct sp_change *changes;
    VkSparseImageMemoryBind *binds;
};
struct sp_batch {
    struct sp_group *groups;
    int replace, published;
    VkSparseImageMemoryBindInfo *images;
    VkSparseImageOpaqueMemoryBindInfo *opaque;
    uint32_t ni, no;
    VkSemaphore tail_ready, before, ready;
    VkFence tail_done, before_done, bind_done;
    int split_init, sent_tail, sent_before, sent_bind, bind_failed;
};
static uint32_t sp_mip(uint32_t size, uint32_t level) {
    return (size >> level) ? size >> level : 1;
}
static int sp_slots(struct sp_image *im) {
    // VkImage 句柄和宿主地址都能重用；留存页可能比创建它的图活得久。
    im->id = ++sp.next_image_id;
    uint64_t sum = 0;
    for (uint32_t l = 0; l < im->info.miptail_first_lod; l++) {
        im->base[l] = (uint32_t)sum;
        im->cols[l] = 1 + (sp_mip(im->w, l) - 1) / im->info.tile_w;
        sum += (uint64_t)im->cols[l] * (1 + (sp_mip(im->h, l) - 1) / im->info.tile_h);
        if (sum > UINT32_MAX / im->layers) return 0;
    }
    im->stride = (uint32_t)sum;
    if (sum) im->slots = calloc(sum * im->layers, sizeof *im->slots);
    return !sum || im->slots != NULL;
}
static struct sp_slot *sp_lookup(struct sp_image *im, const nvn_gpu_sparse_tile *t) {
    uint32_t l = t->level;
    if (l >= im->info.miptail_first_lod || t->layer >= im->layers || t->tile_x >= im->cols[l] ||
        t->tile_y > (sp_mip(im->h, l) - 1) / im->info.tile_h) return NULL;
    return &im->slots[t->layer * im->stride + im->base[l] + t->tile_y * im->cols[l] + t->tile_x];
}
static VkSparseImageMemoryBind sp_bind(const struct sp_image *im, const nvn_gpu_sparse_tile *t, struct sp_page *p) {
    uint32_t x = t->tile_x * im->info.tile_w, y = t->tile_y * im->info.tile_h;
    uint32_t w = sp_mip(im->w, t->level) - x, h = sp_mip(im->h, t->level) - y;
    return (VkSparseImageMemoryBind){
        .subresource = {VK_IMAGE_ASPECT_COLOR_BIT, t->level, t->layer},
        .offset = {(int32_t)x, (int32_t)y, 0},
        .extent = {w < im->info.tile_w ? w : im->info.tile_w, h < im->info.tile_h ? h : im->info.tile_h, 1},
        .memory = p ? p->block->memory : VK_NULL_HANDLE, .memoryOffset = p ? sp_offset(p) : 0};
}
static int sp_reserve(struct sp_batch *batch, struct sp_image *im, struct sp_slot *slot, struct sp_page *prev,
                      nvn_gpu_sparse_tile *t, struct sp_page **out) {
    if (t->flags & NVN_GPU_SPARSE_UNMAP) return NVN_GPU_OK;
    const uint64_t key = t->share_key;
    struct sp_page **bucket = sp_bucket(key, im->format);
    if (key) {
        for (struct sp_page *p = *bucket; p; p = p->next) {
            if (p->key != key || p->format != im->format || p->block->type != im->type) continue;
            if (p->creator && p->creator != batch) return NVN_GPU_E_ORDER;
            // 非别名设备只能重取已完全退休的留存页，或同一个虚拟页的原绑定。
            if (p != prev && p->refs && !(p->aliased && im->info.aliased)) {
                if (p->keep || (t->flags & NVN_GPU_SPARSE_KEEP)) {
                    sp.conflicts++;
                    VKLOG("【红】稀疏 GPU 写页多处映射，设备不支持共享，累计 %llu", (unsigned long long)sp.conflicts);
                }
                continue;
            }
            // 无别名保证时可重取空闲物理页，但只有原图原格的内容仍有效。
            int same = p->image_id == im->id && p->slot == (uint32_t)(slot - im->slots);
            t->flags |= (p == prev || same || (p->aliased && im->info.aliased)) ?
                NVN_GPU_SPARSE_REUSED : NVN_GPU_SPARSE_NEW;
            p->creator = batch;
            p->staged++;
            p->refs++;
            *out = p;
            return NVN_GPU_OK;
        }
    }
    int exhausted = 0;
    struct sp_page *p = sp_try_alloc(im->type, &exhausted);
    if (!p) {
        if ((t->flags & NVN_GPU_SPARSE_OPTIONAL) && exhausted) {
            t->flags |= NVN_GPU_SPARSE_DEFERRED;
            return NVN_GPU_OK;
        }
        return NVN_GPU_E_OOM;
    }
    if (key) {
        // 无别名设备同键新分配一页后，仍在途的旧页内容已过时，必须从键表摘除，防止后续换回原格时误判 REUSED。
        for (struct sp_page *o = *bucket, *n; o; o = n) {
            n = o->next;
            if (o->key == key && o->format == im->format && o->block->type == im->type) {
                sp_forget(o);
                if (!o->refs) sp_free_page(o);
            }
        }
        p->creator = batch;
        p->staged = 1;
        p->key = key;
        p->format = im->format;
        p->aliased = im->info.aliased;
        p->next = *bucket;
        *bucket = p;
    }
    *out = p;
    t->flags |= NVN_GPU_SPARSE_NEW;
    return NVN_GPU_OK;
}
// 同一键在一段内可有多个胜者，撤回一次预留不能提前解开另一处的录制占用。
static void sp_unstage(struct sp_page *p) {
    if (p && p->staged && !--p->staged) p->creator = NULL;
}
static void sp_free_group(struct sp_group *group) {
    free(group->binds);
    free(group->changes);
    free(group);
}
// 两阶段：同一次调用先收齐末项并预留全部页，失败只撤本次预留，不改变段内先前成功的调用。
static int sp_stage(struct sp_batch *batch, struct sp_image *im, nvn_gpu_sparse_tile *tiles, uint32_t n) {
    struct sp_group *group = im->recording;
    if (group && group->owner != batch) return NVN_GPU_E_ORDER;
    if (!n) return NVN_GPU_OK;
    if (group && n > UINT32_MAX - group->n) return NVN_GPU_E_ARG;
    int result = NVN_GPU_E_OOM;
    if (!group) {
        group = calloc(1, sizeof *group);
        if (!group) return NVN_GPU_E_OOM;
        group->im = im;
        group->owner = batch;
    }
    if (group->n + n > group->cap) {
        uint32_t cap = group->n + n;
        struct sp_change *changes = realloc(group->changes, sizeof *changes * cap);
        if (!changes) goto done;
        group->changes = changes;
        VkSparseImageMemoryBind *binds = realloc(group->binds, sizeof *binds * cap);
        if (!binds) goto done;
        group->binds = binds;
        group->cap = cap;
    }
    struct sp_change *plan = calloc(n, sizeof *plan);
    if (!plan) goto done;
    result = NVN_GPU_OK;
    for (uint32_t i = 0; i < n; i++) {
        nvn_gpu_sparse_tile *t = &tiles[i];
        t->flags &= ~(NVN_GPU_SPARSE_NEW | NVN_GPU_SPARSE_REUSED | NVN_GPU_SPARSE_DEFERRED);
        struct sp_slot *slot = sp_lookup(im, t);
        if (!slot || (t->flags & ~(NVN_GPU_SPARSE_UNMAP | NVN_GPU_SPARSE_KEEP | NVN_GPU_SPARSE_OPTIONAL)) ||
            ((t->flags & NVN_GPU_SPARSE_OPTIONAL) && (t->share_key || t->flags != NVN_GPU_SPARSE_OPTIONAL)) ||
            ((t->flags & NVN_GPU_SPARSE_KEEP) && !t->share_key)) { result = NVN_GPU_E_ARG; break; }
        plan[i].slot = slot;
        slot->winner = i;
    }
    // 必须初始化的尾级先拿页。独占新格可按调用方请求延后，不能把缺页当作解绑提交。
    int full = 0;
    for (int optional = 0; optional < 2; optional++) for (uint32_t i = 0; result == NVN_GPU_OK && i < n; i++) {
        struct sp_slot *slot = plan[i].slot;
        if (slot->winner != i || !!(tiles[i].flags & NVN_GPU_SPARSE_OPTIONAL) != optional) continue;
        struct sp_page *prev = slot->pending ? group->changes[slot->pending - 1].page : slot->page;
        if (optional && prev) { result = NVN_GPU_E_ARG; break; }
        if (optional && full) tiles[i].flags |= NVN_GPU_SPARSE_DEFERRED;
        else result = sp_reserve(batch, im, slot, prev, &tiles[i], &plan[i].page);
        if (tiles[i].flags & NVN_GPU_SPARSE_DEFERRED) full = 1;
        plan[i].keep = !!(tiles[i].flags & NVN_GPU_SPARSE_KEEP);
    }
    for (uint32_t i = 0; i < n; i++) {
        if (result != NVN_GPU_OK) {
            sp_unstage(plan[i].page);
            sp_unref(plan[i].page);
            tiles[i].flags &= ~(NVN_GPU_SPARSE_NEW | NVN_GPU_SPARSE_REUSED | NVN_GPU_SPARSE_DEFERRED);
            continue;
        }
        struct sp_slot *slot = plan[i].slot;
        if (slot->winner != i) continue;
        tiles[i].flags &= ~NVN_GPU_SPARSE_OPTIONAL;
        if (tiles[i].flags & NVN_GPU_SPARSE_DEFERRED) continue;
        // 前段可能刚把新图转到 GENERAL，尚未退休。复用页也要等该段。
        struct sp_page *p = plan[i].page;
        if (p && (tiles[i].flags & NVN_GPU_SPARSE_REUSED) && (p->keep || p->refs > p->staged))
            batch->replace = 1;
        if (slot->pending) {
            struct sp_page *old = group->changes[slot->pending - 1].page;
            sp_unstage(old);
            sp_unref(old);
        } else slot->pending = ++group->n;
        group->changes[slot->pending - 1] = plan[i];
        group->binds[slot->pending - 1] = sp_bind(im, &tiles[i], plan[i].page);
    }
    free(plan);
done:
    if (!im->recording) {
        if (result == NVN_GPU_OK && group->n) {
            group->next = batch->groups;
            im->recording = batch->groups = group;
        } else sp_free_group(group);
    }
    return result;
}
// 提交锁决定段序。新页引用转到图，旧页引用转到本段，直到本段的 fence 退休才释放。
static void sp_publish(struct sp_batch *batch) {
    for (struct sp_group *group = batch->groups; group; group = group->next) {
        for (uint32_t i = 0; i < group->n; i++) {
            struct sp_change *ch = &group->changes[i];
            struct sp_page *old = ch->slot->page, *p = ch->page;
            // 前段可能已发布 NULL，但解除还在途。再绑同一位置仍须等 S0。
            if (old || !p || ch->slot->in_flight) batch->replace = 1;
            ch->slot->in_flight++;
            sp_unstage(p);
            ch->slot->page = p;
            ch->slot->pending = 0;
        }
        group->im->recording = NULL;
    }
    batch->published = 1;
}
// 退休线程按队列顺序确认。失败的绑定不改变驱动实际引用；成功的绑定即便后续 Submit 失败也须接管新页。
static void sp_bound(struct sp_page *p, uint32_t bucket) {
    if (p && !p->bound++) {
        p->bucket = bucket;
        ma_sparse_delta(bucket, SP_PAGE);
    }
}
static void sp_unbound(struct sp_page *p) {
    if (p && !--p->bound) ma_sparse_delta(p->bucket, -SP_PAGE);
    sp_unref(p);
}
static void sp_discard(struct sp_batch *batch) {
    while (batch->groups) {
        struct sp_group *group = batch->groups;
        batch->groups = group->next;
        if (!batch->published) group->im->recording = NULL;
        for (uint32_t i = 0; i < group->n; i++) {
            struct sp_change *ch = &group->changes[i];
            if (batch->published) ch->slot->in_flight--;
            if (batch->sent_bind) {
                // 未提交成功的写页不能成为可复用内容。物理池已 drop 则 key 为零，不能复活。
                if (ch->page && ch->page->key) {
                    if (ch->keep) ch->page->keep = 1;
                    ch->page->image_id = group->im->id;
                    ch->page->slot = (uint32_t)(ch->slot - group->im->slots);
                }
                sp_bound(ch->page, group->im->bucket);
                sp_unbound(ch->slot->bound);
                ch->slot->bound = ch->page;
            } else {
                if (!batch->published) {
                    sp_unstage(ch->page);
                    ch->slot->pending = 0;
                } else ch->slot->page = ch->slot->bound;
                sp_unref(ch->page);
            }
        }
        sp_free_group(group);
    }
}

// 仅支持单颜色面 + 可选元数据面。尾部的每个对齐块都走独占分配，不进入共享键表。
struct sp_shape {
    nvn_gpu_sparse_info info;
    VkSparseImageMemoryRequirements req[2];
    uint32_t count, type;
};
static int sp_tails(struct sp_image *im, const struct sp_shape *shape) {
    uint64_t count = 0;
    for (uint32_t i = 0; i < shape->count; i++) {
        const VkSparseImageMemoryRequirements *r = &shape->req[i];
        if (r->imageMipTailSize)
            count += (1 + (r->imageMipTailSize - 1) / SP_PAGE) *
                     ((r->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) ? 1 : im->layers);
    }
    if (!count) return 1;
    if (count > SP_MAX_BLOCKS * SP_PAGES) {
        sp.rejected += count;
        VKLOG("【红】稀疏尾部超过物理预算：%llu 页", (unsigned long long)count);
        return 0;
    }
    im->opaque = calloc(count, sizeof *im->opaque);
    im->tails = calloc(count, sizeof *im->tails);
    if (!im->opaque || !im->tails) return 0;
    for (uint32_t i = 0; i < shape->count; i++) {
        const VkSparseImageMemoryRequirements *r = &shape->req[i];
        uint32_t layers = (r->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) ? 1 : im->layers;
        for (uint32_t layer = 0; layer < layers; layer++) {
            VkDeviceSize base = r->imageMipTailOffset + layer * r->imageMipTailStride;
            for (VkDeviceSize off = 0; off < r->imageMipTailSize; off += SP_PAGE) {
                struct sp_page *p = sp_alloc(im->type);
                if (!p) return 0;
                VkDeviceSize rest = r->imageMipTailSize - off;
                im->tails[im->ntail] = p;
                im->opaque[im->ntail++] = (VkSparseMemoryBind){
                    .resourceOffset = base + off, .size = rest < SP_PAGE ? rest : SP_PAGE,
                    .memory = p->block->memory, .memoryOffset = sp_offset(p),
                    .flags = (r->formatProperties.aspectMask & VK_IMAGE_ASPECT_METADATA_BIT) ?
                        VK_SPARSE_MEMORY_BIND_METADATA_BIT : 0};
            }
        }
    }
    return 1;
}
static void sp_free_image(struct sp_image *im) {
    if (im->slots)
        for (uint32_t i = 0; i < im->layers * im->stride; i++) sp_unbound(im->slots[i].bound);
    for (uint32_t i = 0; i < im->ntail; i++) sp_unref(im->tails[i]);
    free(im->slots);
    free(im->opaque);
    free(im->tails);
}

// Vulkan 规范 Command Buffers §vkQueueSubmit：二进制 semaphore signal 的第一同步范围包括本批
// 和同队列 submission order 更早的全部命令。空 Submit 的 S0 因而也覆盖前段在飞读写。
// Sparse Resources §vkQueueBindSparse：同队列本身不保证绑定与命令的执行顺序，须显式等 S0/S1。
// 同步路径已 drain 并检查录制错误；异步路径在 DQ 线程执行。这里只走 raw，不取锁、不 drain。
static VkResult sp_submit(void *ctx, VkQueue q, const VkSubmitInfo *commands, VkFence done) {
    struct sp_batch *b = ctx;
    if (!b || (!b->ni && !b->no)) return dq_raw_queue_submit(q, 1, commands, done);
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = *commands;
    VkResult r;
    // UNDEFINED → GENERAL 允许丢弃内容。初始化时只绑定常驻区，普通页放在转换完成后绑定。
    // 单独的信号链也覆盖上一段仍在飞的读写，不依赖同队列上稀疏绑定的执行次序。
    if (b->split_init && b->no) {
        VkBindSparseInfo tail = {.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
            .imageOpaqueBindCount = b->no, .pImageOpaqueBinds = b->opaque,
            .signalSemaphoreCount = 1, .pSignalSemaphores = &b->tail_ready};
        r = dq_raw_queue_bind_sparse(q, &tail, b->tail_done);
        if (r != VK_SUCCESS) goto bind_failed;
        b->sent_tail = 1;
    }
    if (b->replace || b->split_init) {
        VkSubmitInfo marker = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .signalSemaphoreCount = 1, .pSignalSemaphores = &b->before};
        if (b->split_init) {
            marker.commandBufferCount = 1;
            marker.pCommandBuffers = submit.pCommandBuffers++;
            submit.commandBufferCount--;
            if (b->sent_tail) {
                marker.waitSemaphoreCount = 1;
                marker.pWaitSemaphores = &b->tail_ready;
                marker.pWaitDstStageMask = &stage;
            }
        }
        r = dq_raw_queue_submit(q, 1, &marker, b->before_done);
        if (r != VK_SUCCESS) return r;
        b->sent_before = 1;
    }
    VkBindSparseInfo bind = {.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
        .waitSemaphoreCount = b->sent_before, .pWaitSemaphores = b->sent_before ? &b->before : NULL,
        .imageBindCount = b->ni, .pImageBinds = b->images,
        .imageOpaqueBindCount = b->split_init ? 0 : b->no, .pImageOpaqueBinds = b->split_init ? NULL : b->opaque,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &b->ready};
    r = dq_raw_queue_bind_sparse(q, &bind, b->bind_done);
    if (r != VK_SUCCESS) goto bind_failed;
    b->sent_bind = 1;
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &b->ready;
    submit.pWaitDstStageMask = &stage;
    return dq_raw_queue_submit(q, 1, &submit, done);
bind_failed:
    b->bind_failed = 1;
    VKLOG("【红】vkQueueBindSparse 失败（VkResult %d），本段不提交", (int)r);
    return r;
}
