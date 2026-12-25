// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

// 普通 SHARED 缓冲的显存池。缓冲对象各有 VkBuffer，只有同类型的
// HOST_VISIBLE|HOST_COHERENT 后备显存与映射共用。纹理与回读各走原来的池。
#define BUF_SUB_MAX_BYTES (4ull << 20)
#define BUF_SUB_MAX_ALIGN (1ull << 20)
enum { BUF_SUB_IDLE_KEEP = 2 };

static pthread_mutex_t g_bufsub_mu = PTHREAD_MUTEX_INITIALIZER;
static struct s2a_sub_allocator g_bufsub;
static struct bufsub_slab {
    VkDeviceMemory memory;
    uint8_t *mapped;
    unsigned live;
} g_bufsub_slabs[S2A_SUB_MAX_BLOCKS];

static void bufsub_drop_slab(VkDevice d, struct bufsub_slab slab) {
    if (!slab.memory) return;
    vkUnmapMemory(d, slab.memory);
    vkFreeMemory(d, slab.memory, NULL);
}

// 持 g_bufsub_mu。只有 Vulkan 提供的 req.size 和 req.alignment 用于分配。
static int bufsub_grow_locked(VkDevice d, const VkMemoryRequirements *req, uint32_t type,
                              unsigned same_type) {
    VkDeviceSize size = (same_type < 2 ? 8ull : same_type < 8 ? 16ull : 32ull) << 20;
    if (size < req->size) size = req->size;
    const int block = s2a_sub_add_block(&g_bufsub, type, size, 0);
    if (block < 0) return -1;
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = size, .memoryTypeIndex = type,
    };
    struct bufsub_slab slab = {0};
    if (ma_alloc(d, &ai, &slab.memory, NVK_MA_FRONT_BUF) != VK_SUCCESS) goto fail;   // 显存账：子分配大块只服务 nvn_gpu_buf_create 的小共享缓冲
    void *mapped = NULL;
    if (vkMapMemory(d, slab.memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
        vkFreeMemory(d, slab.memory, NULL);
        goto fail;
    }
    slab.mapped = mapped;
    g_bufsub_slabs[block] = slab;
    return block;
fail:
    s2a_sub_remove_block(&g_bufsub, block);
    return -1;
}

static int bufsub_take(VkDevice d, struct nvn_gpu_buf_s *b, const VkMemoryRequirements *req, uint32_t type) {
    if (!req->size || req->size > (32ull << 20) || req->alignment > BUF_SUB_MAX_ALIGN) return 0;
    pthread_mutex_lock(&g_bufsub_mu);
    unsigned same_type = 0;
    uint64_t off = 0;
    int block;
    for (block = 0; block < g_bufsub.block_n; block++) {
        const struct s2a_sub_block *s = &g_bufsub.blocks[block];
        if (!s->live || s->type != type) continue;
        same_type++;
        if (s2a_sub_alloc_in(&g_bufsub, block, req->size, req->alignment, &off) == 0) break;
    }
    if (block == g_bufsub.block_n) {
        block = bufsub_grow_locked(d, req, type, same_type);
        if (block >= 0) {
            // A fresh block sized above can always fit this first allocation.
            off = 0;
            g_bufsub.blocks[block].used = req->size;
        }
    }
    if (block >= 0) {
        struct bufsub_slab *slab = &g_bufsub_slabs[block];
        slab->live++;
        b->memory = slab->memory;
        b->mapped = slab->mapped + off;
        b->sub_block1 = (uint16_t)(block + 1);
        b->sub_off = off;
        b->sub_len = req->size;
    }
    pthread_mutex_unlock(&g_bufsub_mu);
    return block >= 0;
}

// 调用方已销毁 VkBuffer。若有 GPU 引用，退休线程等完才走到这里。
static void bufsub_put(VkDevice d, const struct nvn_gpu_buf_s *b) {
    const int block = (int)b->sub_block1 - 1;
    struct bufsub_slab drop = {0};
    pthread_mutex_lock(&g_bufsub_mu);
    struct bufsub_slab *slab = &g_bufsub_slabs[block];
    if (--slab->live == 0) {
        s2a_sub_reset_block(&g_bufsub, block);
        unsigned idle = 0;
        for (int i = 0; i < g_bufsub.block_n; i++)
            if (g_bufsub.blocks[i].live && !g_bufsub_slabs[i].live) idle++;
        if (idle > BUF_SUB_IDLE_KEEP) {
            drop = *slab;
            *slab = (struct bufsub_slab){0};
            s2a_sub_remove_block(&g_bufsub, block);
        }
    } else {
        s2a_sub_free(&g_bufsub, block, b->sub_off, b->sub_len);
    }
    pthread_mutex_unlock(&g_bufsub_mu);
    bufsub_drop_slab(d, drop);
}

// 已封缓冲创建、收完退休队列并销毁全部仍活着的缓冲。
static void bufsub_close(VkDevice d) {
    for (int i = 0; i < g_bufsub.block_n; i++) {
        assert(!g_bufsub_slabs[i].live);
        bufsub_drop_slab(d, g_bufsub_slabs[i]);
        g_bufsub_slabs[i] = (struct bufsub_slab){0};
    }
    s2a_sub_init(&g_bufsub);
}

static void buffer_destroy_storage(VkDevice d, struct nvn_gpu_buf_s *b) {
    for (int i = 0; i < 2; i++) if (b->texel_alias[i]) vkDestroyBuffer(d, b->texel_alias[i], NULL);   // 纹素别名（texel_alias_locked）先于显存释放
    if (b->buffer) vkDestroyBuffer(d, b->buffer, NULL);
    if (b->sub_block1) {
        bufsub_put(d, b);
    } else {
        if (b->mapped) vkUnmapMemory(d, b->memory);
        if (b->memory) vkFreeMemory(d, b->memory, NULL);
    }
}
