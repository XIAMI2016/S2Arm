// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Step 2D8-C2 宿主单测：真实 nvn_dirty.c + 真实 rp_buf.c 联合验证冷池自适应前瞻保护窗与三类 mp 分账
//   1) 冷池指数扩窗（64 块逐块触发）：mprotect 次数从 64 压到 <=10（期望 7 次，-89%），每次严格块对齐、全页 PG_PROT；
//   2) nvk_dirty_rearm_win=0（max_chunks=0）关闸基线精确 64 次；
//   3) 遇既有 PG_PROT 屏障 / 池尾 / 小池 (<4 块) / 共享别名池（aliases>0）精确截断不越界不扩窗；
//   4) 触发 MP_FAULT 后解防粒度严格保持 1 chunk，且立停该池扩窗（后续 20 块精确 20 次 mprotect，零 SIGSEGV 风暴）；
//   5) 触发 MP_PROACTIVE（prep_write）同样保持 1 chunk 解防并立停扩窗；
//   6) 与真实 rp_buf.c resolve_log 联合：预布防仅置 PG_PROT 绝不清 m->stale，后续 draw 零 mprotect 仍完整拷贝字节，
//      预布防区遭游戏写入仍正常触发 MP_FAULT 记脏并在下次 draw 同步新字节；
//   7) 三类 mp 分账 nvn_dirty_mp_breakdown_stats（rearm/fault/proact）精确匹配 nvn_dirty_mp_stats。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1   // 本文件之后包含 rp_buf.c（rp_cpu_peek.h 用 process_vm_readv）：须在第一个系统头之前定义
#endif
#include "nvn_dirty.h"
#include "rp_exec.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

// ---- 供真实 nvn_dirty.c 使用的宿主钩子 ----
static int (*g_dirty_fault_hook)(void *, int, void *);
static void (*g_dirty_prep_hook)(void *, size_t);
void dm_fault_hook_register(int (*fn)(void *addr, int is_write, void *uc)) { g_dirty_fault_hook = fn; }
void dm_guest_write_prep_register(void (*fn)(void *addr, size_t len)) { g_dirty_prep_hook = fn; }
void dm_log(const char *fmt, ...) { (void)fmt; }
extern int (*nvn_dirty_mp_hook)(void *addr, size_t len, int prot);
extern void nvn_dirty_reset_session(void);

// ---- 供 rp_buf.c 使用的最小后端/回放替身 ----
struct nvn_gpu_buf_s {
    uint8_t *mem;
    uint64_t size;
};

static uint64_t g_sub_ser = 1;
static uint8_t *g_cur_pool_mem = NULL;
static uint64_t g_cur_pool_size = 0;

int nvn_plat_flag(const char *name, int def) {
    if (!strcmp(name, "nvk_buf_dirtylog")) return 1;
    if (!strcmp(name, "nvk_mirror_no_direct")) return 0;
    if (!strcmp(name, "nvk_land_merge")) return 1;
    if (!strcmp(name, "nvk_land_noresync")) return 1;
    if (!strcmp(name, "nvk_res_tm")) return 0;
    if (!strcmp(name, "nvk_gwp_seq")) return 1;
    return def;
}
void nvn_plat_log(int level, const char *cls, const char *text) { (void)level; (void)cls; (void)text; }
uint64_t nvn_unimpl(const char *cat, const char *what, const void *p) { (void)cat; (void)what; (void)p; return 0; }
int rp_pool_find(uint64_t a, uint64_t n, const uint8_t **mem, uint64_t *size) {
    if (!g_cur_pool_mem || a < (uint64_t)(uintptr_t)g_cur_pool_mem) return 0;
    const uint64_t off = a - (uint64_t)(uintptr_t)g_cur_pool_mem;
    if (off > g_cur_pool_size || n > g_cur_pool_size - off) return 0;
    if (mem) *mem = g_cur_pool_mem;
    if (size) *size = g_cur_pool_size;
    return 1;
}
uint64_t rp_sub_serial(void) { return g_sub_ser; }
uint64_t rp_sub_fence(void) { return g_sub_ser; }
int rp_fence_done(uint64_t f) { (void)f; return 1; }
nvn_gpu_cmd rp_xfer_cmd(uint64_t *last_sub) { (void)last_sub; return NULL; }
void rp_perf_add(int id, uint64_t v) { (void)id; (void)v; }
int rp_hot_own(void) { return 1; }
int rp_clear_buf_consume(uint64_t a, uint64_t n) { (void)a; (void)n; return 0; }

void nvn_gpu_caps_get(nvn_gpu_caps *out) { memset(out, 0, sizeof *out); }   // rp_buf.c mirror_make 建镜像失败时读上限报原因（#3009 起该路径可达）
nvn_gpu_rc nvn_gpu_buf_create(uint64_t bytes, int mem, const void *init, nvn_gpu_buf *out, nvn_gpu_err *err) {
    (void)mem; (void)err;
    struct nvn_gpu_buf_s *b = calloc(1, sizeof *b);
    b->mem = calloc(1, (size_t)bytes);
    b->size = bytes;
    if (init) memcpy(b->mem, init, (size_t)bytes);
    *out = b;
    return (nvn_gpu_rc){NVN_GPU_OK};
}
void nvn_gpu_buf_release(nvn_gpu_buf b, nvn_gpu_retired_fn retired, void *user) {
    if (retired) retired(user);
    if (!b) return;
    free(b->mem);
    free(b);
}
uint8_t *nvn_gpu_buf_cpu(nvn_gpu_buf b) { return b ? b->mem : NULL; }
void nvn_gpu_buf_write(nvn_gpu_cmd c, nvn_gpu_buf b, uint64_t off, const void *src, uint64_t bytes) {
    (void)c;
    if (b && src && off + bytes <= b->size) memcpy(b->mem + off, src, (size_t)bytes);
}
void nvn_gpu_copy_buf(nvn_gpu_cmd c, nvn_gpu_buf src, uint64_t soff, nvn_gpu_buf dst, uint64_t doff, uint64_t bytes) {   // 池表拷贝（rp_buf.c buf_resolve）：本夹具不用池表，走不到；照宿主内存拷
    (void)c;
    if (src && dst && soff + bytes <= src->size && doff + bytes <= dst->size) memcpy(dst->mem + doff, src->mem + soff, (size_t)bytes);
}

#include "rp_buf.c"

// ---- 断言与 mprotect 记录钩子 ----
static unsigned g_pass = 0, g_fail = 0;
static void check(int cond, const char *msg) {
    if (cond) g_pass++;
    else { g_fail++; fprintf(stderr, "✗ FAIL: %s\n", msg); }
}

typedef struct {
    uintptr_t addr;
    size_t len;
    int prot;
} mp_rec;
enum { MP_REC_MAX = 512 };
static mp_rec g_mp_rec[MP_REC_MAX];
static unsigned g_mp_rec_n = 0;

static int rec_mp_hook(void *addr, size_t len, int prot) {
    if (g_mp_rec_n < MP_REC_MAX) {
        g_mp_rec[g_mp_rec_n++] = (mp_rec){ (uintptr_t)addr, len, prot };
    }
    return 0;
}
static void rec_mp_reset(void) { g_mp_rec_n = 0; }
static unsigned rec_mp_count(int prot) {
    unsigned n = 0;
    for (unsigned i = 0; i < g_mp_rec_n; i++) if (g_mp_rec[i].prot == prot) n++;
    return n;
}

// 池起点对齐到 64 页：保护块按绝对地址网格对齐（nvn_dirty.c chunk_first_page），用例按「池起点 = 块 0 起点」数 mprotect（mmap 只保证页对齐）
#define POOL_ALIGN_PAGES 64u
static uint8_t *alloc_pool(size_t bytes) {
    const size_t al = POOL_ALIGN_PAGES * (size_t)getpagesize();
    void *p = mmap(NULL, bytes + al, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return NULL;
    uint8_t *a = (uint8_t *)(((uintptr_t)p + al - 1) & ~(uintptr_t)(al - 1));
    if (a > (uint8_t *)p) munmap(p, (size_t)(a - (uint8_t *)p));   // 前后余量还回去，free_pool 照旧按 (p, bytes) 收
    if ((uint8_t *)p + bytes + al > a + bytes) munmap(a + bytes, (size_t)((uint8_t *)p + bytes + al - (a + bytes)));
    return a;
}
static void free_pool(uint8_t *p, size_t bytes) {
    if (p) munmap(p, bytes);
}

static void reset_dirty(uint32_t chunk_pages, uint32_t max_chunks) {
    rp_buf_reset();
    nvn_dirty_reset_session();
    nvn_dirty_mp_hook = rec_mp_hook;
    nvn_dirty_set_chunk_pages(chunk_pages);
    nvn_dirty_set_rearm_max_chunks(max_chunks);
    (void)nvn_dirty_log_configure(1);
    rec_mp_reset();
}

// 1. 冷池指数扩窗（64 块逐块触发）vs 2. 关闸对照
static void test_cold_exponential_and_off(void) {
    const size_t pg = nvn_dirty_page_size();
    const uint32_t cp = 4u;
    const size_t nchunks = 64;
    const size_t total = nchunks * cp * pg;
    uint8_t *pool = alloc_pool(total);
    check(pool != NULL, "case1: mmap pool");

    // 1A: 开启扩窗（上限 32 chunks）
    reset_dirty(cp, 32u);
    nvn_dirty_add_range(pool, total);
    const void *span = nvn_dirty_span(pool, total);
    check(span != NULL, "case1: span registered");
    int all_ok = 1;
    for (size_t c = 0; c < nchunks; c++) {
        if (!nvn_dirty_protect_armed(pool + c * cp * pg, pg)) all_ok = 0;
    }
    check(all_ok, "case1: 全部 64 次 protect_armed 返回 1");
    const unsigned ro_on = rec_mp_count(PROT_READ);
    // 期望：1 + 2 + 4 + 8 + 16 + 32 + 1 = 64 块 -> 仅 7 次 mprotect（较 64 次暴降 89.1%）
    check(ro_on <= 10u && ro_on == 7u, "case1: 冷池 64 块指数扩窗 mprotect 次数从 64 压到 7（-89%）");
    int aligned_ok = 1;
    for (unsigned i = 0; i < g_mp_rec_n; i++) {
        if (g_mp_rec[i].prot != PROT_READ) continue;
        uintptr_t off = g_mp_rec[i].addr - (uintptr_t)pool;
        if ((off % (cp * pg)) != 0 || (g_mp_rec[i].len % (cp * pg)) != 0) aligned_ok = 0;
        if (g_mp_rec[i].addr + g_mp_rec[i].len > (uintptr_t)pool + total) aligned_ok = 0;
    }
    check(aligned_ok, "case1: 每次扩窗 mprotect 严格按 chunk 对齐且不越界");
    int all_pages_armed = 1;
    for (size_t k = 0; k < nchunks * cp; k++) {
        if (!nvn_dirty_page_armed(span, pool + k * pg)) { all_pages_armed = 0; break; }
    }
    check(all_pages_armed, "case1: 全池 256 页均处于 PG_PROT");
    nvn_dirty_remove_range(pool);

    // 1B: 关闭扩窗（max_chunks=0）精确 64 次
    reset_dirty(cp, 0u);
    nvn_dirty_add_range(pool, total);
    for (size_t c = 0; c < nchunks; c++) {
        (void)nvn_dirty_protect_armed(pool + c * cp * pg, pg);
    }
    const unsigned ro_off = rec_mp_count(PROT_READ);
    check(ro_off == 64u, "case2: max_chunks=0 关闸基线精确 64 次 mprotect");
    nvn_dirty_remove_range(pool);

    free_pool(pool, total);
}

// 3. 遇 PG_PROT 屏障、池尾、小池 (<4 chunk)、共享别名池截断
static void test_boundaries_and_guards(void) {
    const size_t pg = nvn_dirty_page_size();
    const uint32_t cp = 4u;
    const size_t nchunks = 16;
    const size_t total = nchunks * cp * pg;
    uint8_t *pool = alloc_pool(total);
    check(pool != NULL, "case3: mmap pool");

    // 3a: chunk 4 预先保护，连续触发 chunk 0, 1, 2 时不得跨越 chunk 4（chunk 5 仍保持未保护）
    reset_dirty(cp, 32u);
    nvn_dirty_add_range(pool, total);
    const void *span = nvn_dirty_span(pool, total);
    check(nvn_dirty_protect_armed(pool + 4 * cp * pg, pg) == 1, "case3a: 预锁 chunk 4");
    rec_mp_reset();
    // 依次触 0, 1, 2：触 0 时远跳试探 2 chunks (0..1)，触 2 时窗扩到 4 chunks 试图覆盖 2..5，但 chunk 4 已 PG_PROT 必须停在 chunk 3 末尾
    check(nvn_dirty_protect_armed(pool + 0 * cp * pg, pg) == 1, "case3a: protect chunk 0");
    check(nvn_dirty_protect_armed(pool + 2 * cp * pg, pg) == 1, "case3a: protect chunk 2");
    check(nvn_dirty_page_armed(span, pool + 3 * cp * pg) == 1, "case3a: chunk 3 被合批预布防");
    check(nvn_dirty_page_armed(span, pool + 5 * cp * pg) == 0, "case3a: 遇 chunk 4 PG_PROT 屏障后停扩，未越过保护 chunk 5");
    int no_cross_c4 = 1;
    uintptr_t c4_start = (uintptr_t)(pool + 4 * cp * pg);
    for (unsigned i = 0; i < g_mp_rec_n; i++) {
        if (g_mp_rec[i].prot == PROT_READ && g_mp_rec[i].addr < c4_start && g_mp_rec[i].addr + g_mp_rec[i].len > c4_start)
            no_cross_c4 = 0;
    }
    check(no_cross_c4, "case3a: 扩窗 mprotect 不重复覆盖既有 PG_PROT chunk 4");

    // 3b: 池尾截断（chunk 14, 15 不越过 pool + total）
    rec_mp_reset();
    check(nvn_dirty_protect_armed(pool + 14 * cp * pg, pg) == 1, "case3b: protect chunk 14");
    check(nvn_dirty_page_armed(span, pool + 15 * cp * pg) == 1, "case3b: chunk 15 随池尾对齐合批");
    int tail_in_bounds = 1;
    for (unsigned i = 0; i < g_mp_rec_n; i++) {
        if (g_mp_rec[i].addr + g_mp_rec[i].len > (uintptr_t)pool + total) tail_in_bounds = 0;
    }
    check(tail_in_bounds, "case3b: 池尾截断不越界");
    nvn_dirty_remove_range(pool);

    // 3c: 小池（3 chunks < 4 chunks）不扩窗
    const size_t small_sz = 3 * cp * pg;
    uint8_t *small = alloc_pool(small_sz);
    reset_dirty(cp, 32u);
    nvn_dirty_add_range(small, small_sz);
    for (size_t c = 0; c < 3; c++) (void)nvn_dirty_protect_armed(small + c * cp * pg, pg);
    check(rec_mp_count(PROT_READ) == 3u, "case3c: 小池 (<4 chunks) 不扩窗，精确 3 次");
    nvn_dirty_remove_range(small);
    free_pool(small, small_sz);

    // 3d: 别名池（aliases > 0）禁止扩窗
    reset_dirty(cp, 32u);
    nvn_dirty_add_range(pool, total);
    nvn_dirty_add_range(pool, cp * pg);   // 制造重叠别名
    rec_mp_reset();
    for (size_t c = 2; c < 10; c++) (void)nvn_dirty_protect_armed(pool + c * cp * pg, pg);
    check(rec_mp_count(PROT_READ) == 8u, "case3d: 别名池 (aliases>0) 禁止扩窗，8 块精确 8 次");
    nvn_dirty_remove_range(pool);
    nvn_dirty_remove_range(pool);

    free_pool(pool, total);
}

// 4. MP_FAULT 瞬时退避 + 解防粒度严格维持 1 chunk + 5. MP_PROACTIVE 同样退避
static void test_fault_and_proactive_backoff(void) {
    const size_t pg = nvn_dirty_page_size();
    const uint32_t cp = 4u;
    const size_t nchunks = 40;
    const size_t total = nchunks * cp * pg;
    uint8_t *pool = alloc_pool(total);
    check(pool != NULL, "case4: mmap pool");

    // 4: MP_FAULT 退避
    reset_dirty(cp, 32u);
    nvn_dirty_add_range(pool, total);
    check(g_dirty_fault_hook != NULL, "case4: fault hook registered");
    (void)nvn_dirty_protect_armed(pool + 0 * cp * pg, pg);   // win=1 -> chunk 0
    (void)nvn_dirty_protect_armed(pool + 1 * cp * pg, pg);   // win=2 -> chunks 1..2
    (void)nvn_dirty_protect_armed(pool + 3 * cp * pg, pg);   // win=4 -> chunks 3..6
    const void *span = nvn_dirty_span(pool, total);
    check(nvn_dirty_page_armed(span, pool + 5 * cp * pg) == 1, "case4: 缺页前已冷扩到 chunk 5");

    // 模拟游戏线程写 chunk 4 -> 触发真实 on_fault
    rec_mp_reset();
    int handled = g_dirty_fault_hook(pool + 4 * cp * pg, 1, NULL);
    check(handled == 1, "case4: MP_FAULT 正常处理");
    check(rec_mp_count(PROT_READ | PROT_WRITE) == 1u, "case4: MP_FAULT 仅发 1 次解防 mprotect");
    size_t unprot_len = 0;
    for (unsigned i = 0; i < g_mp_rec_n; i++)
        if (g_mp_rec[i].prot == (PROT_READ | PROT_WRITE)) unprot_len = g_mp_rec[i].len;
    check(unprot_len == cp * pg, "case4: MP_FAULT 解防粒度严格保持 1 chunk（未随扩窗放大）");
    check(nvn_dirty_page_armed(span, pool + 4 * cp * pg) == 0, "case4: chunk 4 已解防");
    check(nvn_dirty_page_armed(span, pool + 5 * cp * pg) == 1, "case4: 邻块 chunk 5 保持受保护");

    // 4A: 缺页打中前瞻预布防区（chunk 4 ∈ [3..6]）：冷却门槛翻倍 4→8，前 8 块必须精确 8 次 mprotect（零扩窗），且 bad_hits +1
    nvn_dirty_mp_breakdown bd_hit = {0};
    nvn_dirty_mp_breakdown_stats(&bd_hit);
    check(bd_hit.widen_bad_hits >= 1, "case4: 缺页打中前瞻区记 widen_bad_hits>=1");
    rec_mp_reset();
    for (size_t c = 10; c < 18; c++) {
        (void)nvn_dirty_protect_armed(pool + c * cp * pg, pg);
    }
    check(rec_mp_count(PROT_READ) == 8u, "case4: MP_FAULT 打中前瞻区后冷却翻倍至 8，前 8 块精确 8 次 mprotect（零扩窗）");

    // 4B: 活跃写池每 3 块缺页一次（每次写上一块已保护页，永远跨不过冷却门槛）：12 块精确 12 次 mprotect，零 SIGSEGV 风暴
    rec_mp_reset();
    for (size_t c = 18; c < 30; c++) {
        if ((c - 18) % 3 == 0) check(g_dirty_fault_hook(pool + (c - 1) * cp * pg, 1, NULL) == 1, "case4: 活跃写池周期缺页");
        (void)nvn_dirty_protect_armed(pool + c * cp * pg, pg);
    }
    check(rec_mp_count(PROT_READ) == 12u, "case4: 活跃写池高频缺页持续重置冷却，12 块精确 12 次 mprotect");
    nvn_dirty_remove_range(pool);

    // 4C: 真实 252 MiB 静态资源池模型（加载期 MP_FAULT/MP_PROACTIVE 写过非前瞻区，进景后静默连续 64 块冷布防）：
    //     不再因加载期写过而永久锁死——经过 4 块冷却期后自动恢复冷扩（64 块压至 <=11 次，较基线 -82%+）
    const size_t ncold = 72;
    const size_t total_cold = ncold * cp * pg;
    uint8_t *pool_cold = alloc_pool(total_cold);
    check(pool_cold != NULL, "case4c: mmap pool_cold");
    reset_dirty(cp, 32u);
    nvn_dirty_add_range(pool_cold, total_cold);
    // 加载期：首触 chunk 0（win=1 无前瞻区）并触发 MP_FAULT + MP_PROACTIVE
    (void)nvn_dirty_protect_armed(pool_cold + 0 * cp * pg, pg);
    check(g_dirty_fault_hook(pool_cold + 0 * cp * pg, 1, NULL) == 1, "case4c: 加载期 MP_FAULT");
    (void)nvn_dirty_protect_armed(pool_cold + 1 * cp * pg, pg);
    g_dirty_prep_hook(pool_cold + 1 * cp * pg, pg);
    rec_mp_reset();
    for (size_t c = 4; c < 68; c++) {
        (void)nvn_dirty_protect_armed(pool_cold + c * cp * pg, pg);
    }
    const unsigned ro_recover = rec_mp_count(PROT_READ);
    // 期望：4 块冷却（c=4,5,6,7 各 1 块）+ 2 + 4 + 8 + 16 + 30 = 64 块 -> 仅 9 次 mprotect（原永久锁死为 64 次！）
    check(ro_recover <= 11u && ro_recover == 9u, "case4c: 加载期写过的冷池冷却 4 块后恢复指数扩窗（64 块压到 9 次，-86%）");
    nvn_dirty_remove_range(pool_cold);
    free_pool(pool_cold, total_cold);

    // 5: MP_PROACTIVE (prep_write) 同样 1 chunk 解防并立即退避（打中 chunk 1..2 前瞻区时冷却翻倍至 8）
    reset_dirty(cp, 32u);
    nvn_dirty_add_range(pool, total);
    check(g_dirty_prep_hook != NULL, "case5: prep_write hook registered");
    (void)nvn_dirty_protect_armed(pool + 0 * cp * pg, pg);   // chunk 0
    (void)nvn_dirty_protect_armed(pool + 1 * cp * pg, pg);   // chunks 1..2 (chunk 2 is lookahead)
    rec_mp_reset();
    g_dirty_prep_hook(pool + 2 * cp * pg, pg);
    check(rec_mp_count(PROT_READ | PROT_WRITE) == 1u, "case5: MP_PROACTIVE 仅解防 1 次");
    size_t pro_len = 0;
    for (unsigned i = 0; i < g_mp_rec_n; i++)
        if (g_mp_rec[i].prot == (PROT_READ | PROT_WRITE)) pro_len = g_mp_rec[i].len;
    check(pro_len == cp * pg, "case5: MP_PROACTIVE 解防粒度严格保持 1 chunk");
    rec_mp_reset();
    for (size_t c = 10; c < 18; c++) {
        (void)nvn_dirty_protect_armed(pool + c * cp * pg, pg);
    }
    check(rec_mp_count(PROT_READ) == 8u, "case5: MP_PROACTIVE 打中前瞻区后冷却翻倍至 8，后续 8 块精确 8 次 mprotect");
    nvn_dirty_remove_range(pool);

    free_pool(pool, total);
}

// 6. 与真实 rp_buf.c resolve_log 联合：预布防不清 m->stale、后续 draw 完整拷贝且零 mprotect、后续写仍正常触发 fault 记脏
static void test_rp_buf_stale_and_write_equiv(void) {
    const size_t pg = nvn_dirty_page_size();
    const uint32_t cp = 4u;
    const size_t nchunks = 16;
    const size_t total = nchunks * cp * pg;
    uint8_t *pool = alloc_pool(total);
    check(pool != NULL, "case6: mmap pool");
    for (size_t c = 0; c < nchunks; c++) {
        memset(pool + c * cp * pg, (int)(0x30 + c), cp * pg);
    }

    reset_dirty(cp, 32u);
    nvn_dirty_add_range(pool, total);
    g_cur_pool_mem = pool;
    g_cur_pool_size = total;
    g_sub_ser = 10;

    nvn_gpu_buf b0 = NULL, b1 = NULL, b2 = NULL, b3 = NULL;
    uint64_t off0 = 0, off1 = 0, off2 = 0, off3 = 0;
    // Draw 1: 绑定 chunk 0 的第 0 页（win=1 -> 保 chunk 0）
    check(rp_buf_resolve(NULL, (uint64_t)(uintptr_t)(pool + 0 * cp * pg), pg, &b0, &off0) == 1, "case6: resolve chunk 0");
    // Draw 2: 绑定 chunk 1 的第 0 页（win=2 -> 保 chunk 1..2）
    check(rp_buf_resolve(NULL, (uint64_t)(uintptr_t)(pool + 1 * cp * pg), pg, &b1, &off1) == 1, "case6: resolve chunk 1");
    // Draw 3: 绑定 chunk 3 的第 0 页（win=4 -> 保 chunk 3..6）
    check(rp_buf_resolve(NULL, (uint64_t)(uintptr_t)(pool + 3 * cp * pg), pg, &b3, &off3) == 1, "case6: resolve chunk 3");

    // 核对：chunk 2 与 chunk 4 已 PG_PROT，但 m->stale 必须仍然为 1，且镜像里 chunk 2 还是 0（尚未同步）
    const void *span = nvn_dirty_span(pool, total);
    check(nvn_dirty_page_armed(span, pool + 2 * cp * pg) == 1, "case6: chunk 2 已被前瞻预布防 PG_PROT");
    check(nvn_dirty_page_armed(span, pool + 4 * cp * pg) == 1, "case6: chunk 4 已被前瞻预布防 PG_PROT");
    struct shadow *s = shadow_get(pool, total);
    check(s != NULL && s->m[0].path == MP_LOG, "case6: 镜像走 MP_LOG 路径");
    const uint64_t p_c2 = 2u * cp;
    check(((s->m[0].stale[p_c2 >> 6] >> (p_c2 & 63)) & 1ull) == 1ull, "case6: 预布防绝不清 m->stale（chunk 2 仍标旧）");
    check(b0->mem[2 * cp * pg] == 0, "case6: 同步前镜像 chunk 2 尚未写入");

    // 现在 Draw 4 绑定 chunk 2：应 0 次新 mprotect，且把 chunk 2 字节完整同步到镜像！
    rec_mp_reset();
    g_sub_ser = 11;
    check(rp_buf_resolve(NULL, (uint64_t)(uintptr_t)(pool + 2 * cp * pg), pg, &b2, &off2) == 1, "case6: resolve chunk 2");
    check(rec_mp_count(PROT_READ) == 0u, "case6: 命中预布防 chunk 2 需 0 次 mprotect");
    check(b2->mem[2 * cp * pg] == (uint8_t)(0x30 + 2), "case6: 预布防区 chunk 2 字节完整拷贝到镜像（零漏传）");

    // 现在游戏改写预布防区 chunk 4（先触发 fault 解防，再写新字节 0xA5）：下次 draw 必须同步新字节！
    check(g_dirty_fault_hook(pool + 4 * cp * pg, 1, NULL) == 1, "case6: 预布防区 chunk 4 写入正常触发 fault");
    memset(pool + 4 * cp * pg, 0xA5, pg);
    g_sub_ser = 12;
    nvn_gpu_buf b4 = NULL; uint64_t off4 = 0;
    check(rp_buf_resolve(NULL, (uint64_t)(uintptr_t)(pool + 4 * cp * pg), pg, &b4, &off4) == 1, "case6: resolve chunk 4 after write");
    check(b4->mem[4 * cp * pg] == 0xA5, "case6: 预布防区被游戏改写后同步到新字节 0xA5");

    rp_buf_reset();
    nvn_dirty_remove_range(pool);
    g_cur_pool_mem = NULL; g_cur_pool_size = 0;
    free_pool(pool, total);
}

// 7. 三类 mp 分账 nvn_dirty_mp_breakdown_stats 与 nvn_dirty_mp_stats 精确对平
static void test_mp_breakdown_stats(void) {
    const size_t pg = nvn_dirty_page_size();
    const uint32_t cp = 4u;
    const size_t total = 8 * cp * pg;
    uint8_t *pool = alloc_pool(total);
    check(pool != NULL, "case7: mmap pool");

    reset_dirty(cp, 0u);
    nvn_dirty_add_range(pool, total);

    uint64_t c0 = 0, p0 = 0, t0 = 0;
    nvn_dirty_mp_breakdown b0 = {0}, b1 = {0};
    nvn_dirty_mp_stats(&c0, &p0, &t0);
    nvn_dirty_mp_breakdown_stats(&b0);

    // 2 次 MP_REARM (2 * 4 页) + 1 次 MP_FAULT (4 页) + 1 次 MP_PROACTIVE (4 页)
    (void)nvn_dirty_protect_armed(pool + 0 * cp * pg, pg);
    (void)nvn_dirty_protect_armed(pool + 1 * cp * pg, pg);
    check(g_dirty_fault_hook(pool + 0 * cp * pg, 1, NULL) == 1, "case7: trigger fault");
    g_dirty_prep_hook(pool + 1 * cp * pg, pg);

    uint64_t c1 = 0, p1 = 0, t1 = 0;
    nvn_dirty_mp_stats(&c1, &p1, &t1);
    nvn_dirty_mp_breakdown_stats(&b1);

    const uint64_t d_rearm_c = b1.rearm_calls - b0.rearm_calls;
    const uint64_t d_rearm_p = b1.rearm_pages - b0.rearm_pages;
    const uint64_t d_fault_c = b1.fault_calls - b0.fault_calls;
    const uint64_t d_fault_p = b1.fault_pages - b0.fault_pages;
    const uint64_t d_pro_c   = b1.proact_calls - b0.proact_calls;
    const uint64_t d_pro_p   = b1.proact_pages - b0.proact_pages;
    check(d_rearm_c == 2 && d_rearm_p == 2 * cp, "case7: breakdown rearm 计数/页数精确");
    check(d_fault_c == 1 && d_fault_p == cp, "case7: breakdown fault 计数/页数精确");
    check(d_pro_c == 1 && d_pro_p == cp, "case7: breakdown proact 计数/页数精确");
    check(d_rearm_c + d_fault_c + d_pro_c == (c1 - c0), "case7: 三类次数之和精确等于总 mp_calls");
    check(d_rearm_p + d_fault_p + d_pro_p == (p1 - p0), "case7: 三类页数之和精确等于总 mp_pages");

    nvn_dirty_remove_range(pool);
    free_pool(pool, total);
}

int main(void) {
    test_cold_exponential_and_off();
    test_boundaries_and_guards();
    test_fault_and_proactive_backoff();
    test_rp_buf_stale_and_write_equiv();
    test_mp_breakdown_stats();
    printf("%s t_dirty_rearm_win：%u 项绿、%u 项红\n", g_fail ? "✗" : "✓", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
