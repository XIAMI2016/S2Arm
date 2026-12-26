// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 只编后端显存账，句柄由宿主构造，不需要设备或 Vulkan 装载器。
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "nvn.h"
#include "nvn_backend.h"
#include "nvn_fmt_info.h"
#include "nvn_fmt_expand.h"
#include "nvn_plat.h"
#include "nvn_vk_memacct.h"

static char logs[4096];
void nvn_plat_log(int level, const char *cls, const char *text) {
    (void)level; (void)cls;
    size_t n = strlen(logs);
    snprintf(logs + n, sizeof logs - n, "%s\n", text);
}
static uint64_t texmem_bytes_now(void) { return 0; }
static unsigned frees;
VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai,
                                                const VkAllocationCallbacks *a, VkDeviceMemory *m) {
    (void)d; (void)a;
    if (!ai->allocationSize) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    *m = (VkDeviceMemory)(uintptr_t)17;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL vkFreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    (void)d; (void)m; (void)a;
    frees++;
}
static void dq_raw_free_memory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    vkFreeMemory(d, m, a);
}
#include "backend_vulkan_memacct.inc"
void nvn_be_tex_counters(uint64_t *init, uint64_t *rel) { *init = *rel = 0; }

static int checks, fails;
#define CHECK(expr) do { checks++; if (!(expr)) { fprintf(stderr, "FAIL line %d: %s\n%s", __LINE__, #expr, logs); fails++; } } while (0)
static void dump(void) {
    logs[0] = 0;
    g_mt_dump_pending = 1; g_mt_dump_ns = 0;
    ma_tex_dump_maybe();
}
int main(void) {
    const uint64_t mb = 1ull << 20;
    VkDeviceMemory heap = VK_NULL_HANDLE;
    VkMemoryAllocateInfo ai = {.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize=256 * mb};
    CHECK(ma_alloc(NULL, &ai, &heap, NVK_MA_SPARSE) == VK_SUCCESS);
    CHECK(strstr(logs, "cat=sparse ") && strstr(logs, " sparse=256.0MiB/1"));
    CHECK(g_ma_total == 256 * mb);
    mt_key k = {.vkfmt=VK_FORMAT_R8_UNORM, .nvnfmt=NVN_FORMAT_R8, .w=1024, .h=1024, .d=2, .levels=1, .samples=1,
                .usage=NVN_GPU_TEX_VIEW_FMT | NVN_GPU_TEX_RENDER};
    k.reason = mt_reason(0, k.usage);
    uint32_t dense = ma_tex_add(&k, 2 * mb, 2 * mb, 2 * mb, k.vkfmt);
    k.w = k.h = 16384;
    k.flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT;
    uint64_t nominal = mt_theo_bytes(k.nvnfmt, k.vkfmt, 0, k.w, k.h, 1, k.d, k.levels, k.samples);
    CHECK(nominal == 512 * mb);
    uint32_t a = ma_tex_add(&k, nominal, nominal, nominal, k.vkfmt);
    dump();
    CHECK(strstr(logs, "live=2 2.0MiB"));
    CHECK(strstr(logs, "flags 0[] gpu-rt req=2.00MiB theo=2.00MiB\n"));
    CHECK(strstr(logs, "sparse nominal=512.00MiB bound=0.00MiB"));
    CHECK(g_ma_live[NVK_MA_SPARSE] == 1 && g_ma_cur[NVK_MA_SPARSE] == 256 * mb);
    k.d = 4;
    uint32_t b = ma_tex_add(&k, 1024 * mb, 1024 * mb, 1024 * mb, k.vkfmt);
    ma_sparse_page shared = {0}, own = {0};
    const uint64_t page = 65536;
    CHECK(ma_tex_sparse_page(a, &shared, page, 1));
    CHECK(ma_tex_sparse_page(b, &shared, page, 1));
    CHECK(ma_tex_sparse_page(b, &own, page, 1));
    CHECK(!ma_tex_sparse_page(dense, &shared, page, 1) && !ma_tex_sparse_page(a, &shared, 4096, 1));
    CHECK(g_mt_sparse_bound == 2 * page && g_ma_total == 256 * mb);
    dump();
    CHECK(strstr(logs, "live=3 2.1MiB") && strstr(logs, "sparse nominal=512.00MiB bound=0.06MiB") &&
          strstr(logs, "sparse nominal=1024.00MiB bound=0.12MiB"));
    CHECK(ma_tex_sparse_page(a, &shared, page, 0) && g_mt_sparse_bound == 2 * page);
    ma_tex_dangle(a, 512 * mb);
    ma_tex_del(a, 512 * mb, 1);
    CHECK(!g_mt[a].nominal && !g_mt_dangling_bytes && g_mt[b].bytes == 2 * page);
    CHECK(ma_tex_sparse_page(b, &shared, page, 0) && g_mt_sparse_bound == page);
    CHECK(ma_tex_sparse_page(b, &own, page, 0) && !g_mt_sparse_bound);
    CHECK(!ma_tex_sparse_page(b, &own, page, 0));
    // 页堆按自己的 sp_page.bound 计首绑 / 末解，走 ma_sparse_delta：须和 ma_tex_sparse_page 记进同一本账（桶内已绑 + 全局稀疏合计），多解不下溢。
    ma_sparse_delta(b, (int64_t)page);
    CHECK(g_mt[b].bytes == page && g_mt_sparse_bound == page);
    ma_sparse_delta(b, -(int64_t)page);
    CHECK(!g_mt[b].bytes && !g_mt_sparse_bound);
    ma_sparse_delta(b, -(int64_t)page);
    CHECK(!g_mt[b].bytes && !g_mt_sparse_bound);
    ma_tex_del(b, 1024 * mb, 0);
    dump();
    CHECK(!strstr(logs, "sparse nominal=") && strstr(logs, "live=1 2.0MiB"));
    ma_tex_del(dense, 2 * mb, 0);
    vkFreeMemory(NULL, heap, NULL);
    CHECK(!g_ma_total && !g_ma_n && frees == 1);
    // 放弃段绕过普通释放包装，同一物理句柄复用后也应出账一次。
    CHECK(ma_alloc(NULL, &ai, &heap, NVK_MA_SPARSE) == VK_SUCCESS);
    dq_raw_free_memory(NULL, heap, NULL);
    CHECK(!g_ma_total && !g_ma_n && frees == 2);
    ai.allocationSize = 0;
    CHECK(ma_alloc(NULL, &ai, &heap, NVK_MA_SPARSE) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    CHECK(!g_ma_total && !g_ma_n && g_ma_fails == 1 && strstr(logs, "cat=sparse rc="));
    printf("t_memacct: %d checks, %d failures\n", checks, fails);
    return !!fails;
}
