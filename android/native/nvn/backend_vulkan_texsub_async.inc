// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

struct texsub_request { VkDeviceSize bytes; uint64_t generation; uint32_t type; };
static pthread_cond_t g_texsub_cv = PTHREAD_COND_INITIALIZER;
static _Atomic int g_texsub_accepting;
static struct {
    pthread_t thread;
    VkDevice device;
    struct texsub_request request;
    uint64_t generation;
    _Atomic int started;
    unsigned growing;
    int stop, queued, in_flight;
} g_texsub_worker;
static _Atomic int g_texsub_prof, g_texsub_reported;
static struct texsub_async_stats {
    _Atomic uint64_t ready_hit, miss, sync_grow, sync_grow_ns;
    _Atomic uint64_t async_alloc, async_alloc_ns, async_fail, async_drop, fg_wait_ns;
    _Atomic uint64_t slabs, peak_bytes;
} g_texsub_async;

static int tex_call_enter(void) {
    pthread_mutex_lock(&g_mu);
    const int ok = g_open && !g.closing;
    if (ok) g.tex_calls_active++;
    pthread_mutex_unlock(&g_mu);
    return ok;
}
static void tex_call_leave(void) {
    pthread_mutex_lock(&g_mu);
    g.tex_calls_active--;
    if (g.closing) pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

static int texsub_reserved_locked(void) { return g_texsub_worker.queued || g_texsub_worker.in_flight; }
static unsigned texsub_idle_locked(void) {
    unsigned idle = 0;
    for (int i = 0; i < g_texsub.alloc.block_n; i++)
        if (g_texsub.alloc.blocks[i].live && !g_texsub.slabs[i].live_allocs) idle++;
    return idle;
}
static void texsub_stats_slabs_locked(void) {
    atomic_store_explicit(&g_texsub_async.slabs, g_texsub.live_slabs, memory_order_relaxed);
    atomic_store_explicit(&g_texsub_async.peak_bytes, g_texsub.peak_slab_bytes, memory_order_relaxed);
}
static int texsub_publish_locked(VkDeviceMemory memory, VkDeviceSize bytes, uint32_t type, int spare) {
    const int block = s2a_sub_add_block(&g_texsub.alloc, type, bytes, 0);
    if (block < 0) return -1;
    g_texsub.slabs[block] = (struct tex_sub_slab){.mem = memory, .size = bytes, .type = type, .spare = spare};
    g_texsub.live_slabs++;
    g_texsub.slab_bytes += bytes;
    if (g_texsub.slab_bytes > g_texsub.peak_slab_bytes) g_texsub.peak_slab_bytes = g_texsub.slab_bytes;
    texsub_stats_slabs_locked();
    return block;
}
static VkDeviceMemory texsub_detach_locked(int block) {
    VkDeviceMemory evict = g_texsub.slabs[block].mem;
    g_texsub.slab_bytes -= g_texsub.slabs[block].size;
    g_texsub.live_slabs--;
    g_texsub.slab_freed++;
    g_texsub.slabs[block] = (struct tex_sub_slab){0};
    s2a_sub_remove_block(&g_texsub.alloc, block);
    texsub_stats_slabs_locked();
    return evict;
}

static int texsub_range_fits(uint64_t start, uint64_t limit, uint64_t align) {
    const uint64_t off = s2a_sub_align_up(start, align);
    return off >= start && off <= limit && TEX_SUB_MAX_ALLOC <= limit - off;
}
static void texsub_request_locked(uint32_t type, VkDeviceSize align) {
    if (!atomic_load_explicit(&g_texsub_accepting, memory_order_acquire) || texsub_reserved_locked() ||
        g_texsub.live_slabs + g_texsub_worker.growing >= S2A_SUB_MAX_BLOCKS)
        return;

    unsigned same_type = 0, idle = 0;
    for (int i = 0; i < g_texsub.alloc.block_n; i++) {
        const struct s2a_sub_block *b = &g_texsub.alloc.blocks[i];
        if (!b->live) continue;
        idle += !g_texsub.slabs[i].live_allocs;
        if (b->type != type) continue;
        same_type++;
        if (texsub_range_fits(b->used, b->size, align)) return;
    }
    if (idle >= TEX_SUB_IDLE_KEEP) return;
    for (int i = 0; i < g_texsub.alloc.free_n; i++) {
        const struct s2a_sub_range *r = &g_texsub.alloc.free_list[i];
        if (r->type == type && texsub_range_fits(r->off, r->off + r->size, align)) return;
    }
    g_texsub_worker.request = (struct texsub_request){
        .bytes = texsub_slab_size_for(same_type, TEX_SUB_MAX_ALLOC, align),
        .generation = g_texsub_worker.generation,
        .type = type,
    };
    g_texsub_worker.queued = 1;
    pthread_cond_signal(&g_texsub_cv);
}

static VkDeviceMemory texsub_make_slab(VkDevice device, VkDeviceSize bytes, uint32_t type) {
    const VkMemoryAllocateInfo info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = bytes, .memoryTypeIndex = type,
    };
    VkDeviceMemory memory = VK_NULL_HANDLE;
    return ma_alloc(device, &info, &memory, NVK_MA_TEX) == VK_SUCCESS ? memory : VK_NULL_HANDLE;   // 显存账：贴图子分配大块记 tex
}

static void *texsub_worker(void *unused) {
    (void)unused;
    pthread_mutex_lock(&g_texsub_mu);
    for (;;) {
        while (!g_texsub_worker.stop && !g_texsub_worker.queued)
            pthread_cond_wait(&g_texsub_cv, &g_texsub_mu);
        if (g_texsub_worker.stop) break;
        const struct texsub_request job = g_texsub_worker.request;
        const VkDevice device = g_texsub_worker.device;
        g_texsub_worker.queued = 0;
        g_texsub_worker.in_flight = 1;
        pthread_mutex_unlock(&g_texsub_mu);

        const int admitted = tex_call_enter();
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (admitted) {
            atomic_fetch_add_explicit(&g_texsub_async.async_alloc, 1, memory_order_relaxed);
            const uint64_t start = now_ns();
            memory = texsub_make_slab(device, job.bytes, job.type);
            atomic_fetch_add_explicit(&g_texsub_async.async_alloc_ns, now_ns() - start, memory_order_relaxed);
        }

        pthread_mutex_lock(&g_texsub_mu);
        if (memory) {
            g_texsub.vk_alloc_slab++;
            if (job.generation == g_texsub_worker.generation &&
                atomic_load_explicit(&g_texsub_accepting, memory_order_acquire) &&
                texsub_idle_locked() < TEX_SUB_IDLE_KEEP &&
                texsub_publish_locked(memory, job.bytes, job.type, 1) >= 0)
                memory = VK_NULL_HANDLE;
            else
                atomic_fetch_add_explicit(&g_texsub_async.async_drop, 1, memory_order_relaxed);
        } else if (admitted) {
            atomic_fetch_add_explicit(&g_texsub_async.async_fail, 1, memory_order_relaxed);
        }
        pthread_mutex_unlock(&g_texsub_mu);
        if (memory) vkFreeMemory(device, memory, NULL);

        pthread_mutex_lock(&g_texsub_mu);
        g_texsub_worker.in_flight = 0;
        pthread_mutex_unlock(&g_texsub_mu);
        if (admitted) tex_call_leave();
        pthread_mutex_lock(&g_texsub_mu);
    }
    pthread_mutex_unlock(&g_texsub_mu);
    return NULL;
}

static void texsub_open(VkDevice device) {
    g_texsub_async = (struct texsub_async_stats){0};
    atomic_store_explicit(&g_texsub_reported, 0, memory_order_relaxed);
    atomic_store_explicit(&g_texsub_prof, nvn_plat_flag("nvk_texsub_diag", 0) != 0, memory_order_relaxed);
    if (!texmem_on() || !texsub_on() || !nvn_plat_flag("nvk_texsub_async", 1)) return;
    g_texsub_worker.device = device;
    g_texsub_worker.generation++;
    g_texsub_worker.stop = 0;
    if (pthread_create(&g_texsub_worker.thread, NULL, texsub_worker, NULL)) return;
    atomic_store_explicit(&g_texsub_worker.started, 1, memory_order_relaxed);
    atomic_store_explicit(&g_texsub_accepting, 1, memory_order_release);
}
static void texsub_stop_worker(void) {
    if (!atomic_load_explicit(&g_texsub_worker.started, memory_order_relaxed)) return;
    pthread_mutex_lock(&g_texsub_mu);
    g_texsub_worker.stop = 1;
    g_texsub_worker.queued = 0;
    pthread_cond_signal(&g_texsub_cv);
    pthread_mutex_unlock(&g_texsub_mu);
    pthread_join(g_texsub_worker.thread, NULL);
}
static void texsub_report(const char *phase) {
#define TEX_SUB_STAT(field) ((unsigned long long)atomic_load_explicit(&g_texsub_async.field, memory_order_relaxed))
    const int prof = atomic_load_explicit(&g_texsub_prof, memory_order_relaxed);
    const unsigned long long async_fail = TEX_SUB_STAT(async_fail);
    if (!prof && !async_fail) return;
    if (atomic_exchange_explicit(&g_texsub_reported, 1, memory_order_relaxed)) return;

    char msg[440];
    snprintf(msg, sizeof msg,
             "%s async=%d ready_hit=%llu miss=%llu sync_grow=%llu sync_grow_ms=%.3f "
             "async_alloc=%llu async_alloc_ms=%.3f fg_wait_ms=%.3f slabs=%llu peak_mb=%.3f "
             "async_fail=%llu async_drop=%llu prof=%d",
             phase, atomic_load_explicit(&g_texsub_worker.started, memory_order_relaxed),
             TEX_SUB_STAT(ready_hit), TEX_SUB_STAT(miss), TEX_SUB_STAT(sync_grow),
             (double)TEX_SUB_STAT(sync_grow_ns) / 1e6, TEX_SUB_STAT(async_alloc),
             (double)TEX_SUB_STAT(async_alloc_ns) / 1e6, (double)TEX_SUB_STAT(fg_wait_ns) / 1e6,
             TEX_SUB_STAT(slabs), (double)TEX_SUB_STAT(peak_bytes) / (1ull << 20),
             async_fail, TEX_SUB_STAT(async_drop), prof);
    nvn_plat_log(NVN_PLAT_LOG_INFO, "texsub-async", msg);
#undef TEX_SUB_STAT
}
void nvn_gpu_vk_texsub_report_retained(void) { texsub_report("retained-stop"); }
