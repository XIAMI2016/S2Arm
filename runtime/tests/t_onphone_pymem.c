// ios/onphone_pymem.m 单测：本文件自己给出 PyMem_GetAllocator / PyMem_SetAllocator（钩子经 dlsym(RTLD_DEFAULT) 取到的就是这两个），
// 「原分配器」是带计数的 libc malloc，装钩子后逐条核：小块仍走原分配器、≥ 1 MB 走 mmap 且释放后足迹回落、
// realloc 跨两种分配器内容不丢、装钩子前原分配器给的指针照样能放、重复装返回 1、calloc 溢出返回 NULL。
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    void *ctx;
    void *(*malloc)(void *, size_t);
    void *(*calloc)(void *, size_t, size_t);
    void *(*realloc)(void *, void *, size_t);
    void (*free)(void *, void *);
} alloc_t;
int s2a_onphone_pymem_install(void);

static int n_malloc, n_calloc, n_realloc, n_free;
static void *o_malloc(void *c, size_t n) { (void)c; n_malloc++; return malloc(n); }
static void *o_calloc(void *c, size_t a, size_t b) { (void)c; n_calloc++; return calloc(a, b); }
static void *o_realloc(void *c, void *p, size_t n) { (void)c; n_realloc++; return realloc(p, n); }
static void o_free(void *c, void *p) { (void)c; n_free++; free(p); }
static alloc_t g_cur = {NULL, o_malloc, o_calloc, o_realloc, o_free};
__attribute__((visibility("default"), used)) void PyMem_GetAllocator(int d, alloc_t *a) { if (d == 0) *a = g_cur; }
__attribute__((visibility("default"), used)) void PyMem_SetAllocator(int d, alloc_t *a) { if (d == 0) g_cur = *a; }

static int fails;
#define CK(cond, ...) do { if (cond) { printf("✓ "); } else { printf("✗ "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)
static double fp_mb(void) {
    task_vm_info_data_t i; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n);
    return i.phys_footprint / 1048576.0;
}
#define M(p, n) g_cur.malloc(g_cur.ctx, n)
#define MB ((size_t)1 << 20)

int main(void) {
    void *pre = g_cur.malloc(g_cur.ctx, 3 * MB);   // 装钩子前原分配器给的大块
    memset(pre, 0x5A, 3 * MB);
    CK(s2a_onphone_pymem_install() == 0, "首次装上返回 0");
    CK(s2a_onphone_pymem_install() == 1, "重复装返回 1");
    CK(g_cur.malloc != o_malloc, "RAW 域分配器已换成钩子");

    int m0 = n_malloc, f0 = n_free;
    void *s = g_cur.malloc(g_cur.ctx, 1000);
    CK(s && n_malloc == m0 + 1, "1000 字节走原分配器（原 malloc 计数 +1）");
    g_cur.free(g_cur.ctx, s);
    CK(n_free == f0 + 1, "小块释放回原分配器（原 free 计数 +1）");

    m0 = n_malloc; f0 = n_free;
    double before = fp_mb();
    char *b = g_cur.malloc(g_cur.ctx, 64 * MB);
    memset(b, 1, 64 * MB);
    double touched = fp_mb();
    CK(b && n_malloc == m0, "64 MB 不走原分配器（原 malloc 计数不变）");
    CK(touched - before >= 60, "64 MB 写满后足迹涨 ≥ 60 MB（实测 +%.1f）", touched - before);
    g_cur.free(g_cur.ctx, b);
    double after = fp_mb();
    CK(n_free == f0, "64 MB 释放不经原分配器");
    CK(after - before <= 2, "释放后足迹回到写之前 ±2 MB 内（之前 %.1f、写满 %.1f、释放后 %.1f）", before, touched, after);

    unsigned char *z = g_cur.calloc(g_cur.ctx, 2, 2 * MB);
    int zero = 1; for (size_t i = 0; i < 4 * MB; i += 4093) zero &= z[i] == 0;
    CK(z && zero && n_calloc == 0, "calloc 4 MB 全零且不走原分配器");
    g_cur.free(g_cur.ctx, z);
    CK(g_cur.calloc(g_cur.ctx, SIZE_MAX / 2, 4) == NULL, "calloc 乘法溢出返回 NULL");

    // 原分配器的小块 realloc 到 2 MB：内容保留、旧块交回原分配器
    f0 = n_free;
    char *r = g_cur.malloc(g_cur.ctx, 100); memset(r, 0x33, 100);
    r = g_cur.realloc(g_cur.ctx, r, 2 * MB);
    int keep = 1; for (int i = 0; i < 100; i++) keep &= r[i] == 0x33;
    CK(r && keep && n_free == f0 + 1, "原分配器 100 字节 → realloc 2 MB：前 100 字节保留、旧块回原分配器");
    memset(r, 0x44, 2 * MB);
    char *r2 = g_cur.realloc(g_cur.ctx, r, 1536 * 1024);
    CK(r2 == r, "2 MB → 1.5 MB（缩不到一半）原块接着用");
    r2 = g_cur.realloc(g_cur.ctx, r2, 8 * MB);
    keep = 1; for (size_t i = 0; i < 1536 * 1024; i += 1021) keep &= r2[i] == 0x44;
    CK(r2 && keep, "1.5 MB → 8 MB 搬家：原 1.5 MB 内容保留");
    m0 = n_malloc;
    char *r3 = g_cur.realloc(g_cur.ctx, r2, 200);
    keep = 1; for (int i = 0; i < 200; i++) keep &= r3[i] == 0x44;
    CK(r3 && keep && n_malloc == m0 + 1, "8 MB → 200 字节：搬回原分配器、前 200 字节保留");
    g_cur.free(g_cur.ctx, r3);

    // 装钩子前原分配器给的 3 MB：realloc 与 free 都认得是原分配器的
    f0 = n_free;
    char *p2 = g_cur.realloc(g_cur.ctx, pre, 5 * MB);
    keep = 1; for (size_t i = 0; i < 3 * MB; i += 4099) keep &= p2[i] == 0x5A;
    CK(p2 && keep && n_free == f0 + 1, "装钩子前的 3 MB → realloc 5 MB：内容保留、旧块回原分配器");
    g_cur.free(g_cur.ctx, p2);
    void *pre2 = malloc(4 * MB); f0 = n_free;
    g_cur.free(g_cur.ctx, pre2);
    CK(n_free == f0 + 1, "原分配器的 4 MB 块释放交回原分配器");
    f0 = n_free; g_cur.free(g_cur.ctx, NULL);
    CK(n_free == f0 + 1, "free(NULL) 交原分配器");

    printf(fails ? "✗ t_onphone_pymem：%d 项不符\n" : "✓ t_onphone_pymem 全过\n", fails);
    return fails != 0;
}
