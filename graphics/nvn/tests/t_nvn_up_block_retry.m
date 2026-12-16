// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// D-BFH9（12-03，iPad 8 GB 档 + 2 倍内部分辨率，低区空洞最大一块剩 75–330 MB）：去混排上传的 32 MB 暂存块 newBuffer 返回 nil，原先直接 MDIE → abort。
//   现在 up_block_new：放掉闲置块、等在途上传批完成后原尺寸再试 → 再按本次所需试 → 仍不行返回 nil（调用方本张改走 CPU 上传）。
// 期望（手写）：① 第一次建不出 → 重试成功、拿到 32 MB 块、重试计数 +1 ② 前两次都建不出、本次只要 1 MB → 按 1 MB 建成
//   ③ 三次都建不出 → 返回 nil、不崩、失败计数 +1。反证：编改前的 nvn_mtl.m（两处 MDIE），① 进程 abort，走不到汇总行
// D-5Q49（12-09）：去混排参数块（64 KB）同一类，并进同一个兜底：④ 第一次建不出 → 重试建成 ⑤ 本批参数块用满、换块两次都建不出 →
//   返回空、当前块与偏移原样不动（本批已切出的格子不被覆盖），之后能建了照常换新块。反证：编改前的 nvn_mtl.m，⑤ 进程 abort
static int g_block_fail;   // >0 时暂存块的下几次分配给 nil
#define UP_BUF_NEW(n, opt) (g_block_fail > 0 ? (g_block_fail--, (id<MTLBuffer>)nil) : [g_dev newBufferWithLength:(n) options:(opt)])
#include "../gfx/nvn/nvn_mtl.m"
#include "../gfx/nvn/nvn_protos.h"

extern void *h_nvnBootstrapLoader(const char *name);
static NVNdevice device; static NVNqueue queue;
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL setup %s:%d %s\n", __FILE__, __LINE__, #x); exit(2); } } while (0)
static unsigned checks, fails;
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) fails++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

int main(void) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    NVNdeviceBuilder db; ((NVNT_nvnDeviceBuilderSetDefaults)h_nvnBootstrapLoader("nvnDeviceBuilderSetDefaults"))(&db);
    REQUIRE(((NVNT_nvnDeviceInitialize)h_nvnBootstrapLoader("nvnDeviceInitialize"))(&device, &db));
    NVNqueueBuilder qb; ((NVNT_nvnQueueBuilderSetDefaults)h_nvnBootstrapLoader("nvnQueueBuilderSetDefaults"))(&qb); ((NVNT_nvnQueueBuilderSetDevice)h_nvnBootstrapLoader("nvnQueueBuilderSetDevice"))(&qb, &device);
    REQUIRE(((NVNT_nvnQueueInitialize)h_nvnBootstrapLoader("nvnQueueInitialize"))(&queue, &qb));
    mtl_init();
    {   // ① 换块那支（本批首块之后再要整块）：第一次建不出 → 重试成功
        up_begin(); size_t off; uint64_t r0 = g_up_block_retry_ok;
        id<MTLBuffer> a = up_alloc(UP_SLOT_BLOCK, &off);   // 用掉槽块
        g_block_fail = 1; id<MTLBuffer> b = up_alloc(UP_BLOCK_SIZE / 2, &off);
        VERIFY(a && b && b.length == UP_BLOCK_SIZE && g_up_block_retry_ok == r0 + 1 && g_block_fail == 0, "① 第一次建不出：重试后拿到 %#lx 字节的块、重试计数 +%llu",
               (unsigned long)b.length, (unsigned long long)(g_up_block_retry_ok - r0));
        up_flush(); up_wait_zero(&g_up_pending);
    }
    {   // ② 前两次都建不出、本次只要 1 MB → 按所需建成（直接测 up_block_new：不经块池 / 槽块，失败次数只给它用）
        g_block_fail = 2; id<MTLBuffer> b = up_block_new(UP_BLOCK_SIZE, 1u << 20);
        VERIFY(b && b.length == (1u << 20) && g_block_fail == 0, "② 原尺寸两次都建不出：按本次所需建成 %#lx 字节", (unsigned long)(b ? b.length : 0));
    }
    {   // ③ 三次都建不出 → nil、不崩
        uint64_t f0 = g_up_block_fail; g_block_fail = 3; id<MTLBuffer> b = up_block_new(UP_BLOCK_SIZE, 1u << 20);
        VERIFY(!b && g_up_block_fail == f0 + 1 && g_block_fail == 0, "③ 三次都建不出：返回空（调用方改走 CPU）、不崩、失败计数 +%llu", (unsigned long long)(g_up_block_fail - f0));
        g_block_fail = 0;
    }
    {   // ④ 参数块：本批首次取格、槽里还没有块，第一次建不出 → 重试建成
        up_begin(); g_up_pblock = nil; g_up_slot_pblk[g_up_cur_slot] = nil; uint64_t r0 = g_up_block_retry_ok;
        g_block_fail = 1; size_t off = 99; id<MTLBuffer> p = up_param_alloc(&off);
        VERIFY(p && p.length == (64u << 10) && off == 0 && g_up_block_retry_ok == r0 + 1 && g_block_fail == 0, "④ 参数块第一次建不出：重试建成 %#lx 字节、偏移 %zu、重试计数 +%llu",
               (unsigned long)(p ? p.length : 0), off, (unsigned long long)(g_up_block_retry_ok - r0));
        // ⑤ 用满后换块：两次都建不出 → 空、当前块与偏移不动；之后能建了 → 新块、偏移 0
        g_up_pblock_off = p.length; uint64_t f0 = g_up_block_fail; g_block_fail = 2; size_t o2 = 99; id<MTLBuffer> q = up_param_alloc(&o2);
        VERIFY(!q && g_up_pblock == p && g_up_pblock_off == p.length && g_up_block_fail == f0 + 1 && g_block_fail == 0,
               "⑤ 参数块换块建不出：返回空、当前块不动、偏移仍 %#zx、失败计数 +%llu", g_up_pblock_off, (unsigned long long)(g_up_block_fail - f0));
        size_t o3 = 99; id<MTLBuffer> n = up_param_alloc(&o3);
        VERIFY(n && n != p && o3 == 0, "⑤ 之后能建了：换上新参数块、偏移 %zu", o3);
        g_block_fail = 0; up_flush(); up_wait_zero(&g_up_pending);
    }
    printf("%s t_nvn_up_block_retry：%u 项，%u 项失败\n", fails ? "✗" : "✓", checks, fails);
    return fails ? 1 : 0;
} }
