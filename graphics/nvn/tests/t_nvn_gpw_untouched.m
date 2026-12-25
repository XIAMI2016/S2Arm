// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// GPU 写记账（nvn_mtl.m gpw_add 打哈希、gpw_stale 核对）不读游戏从没碰过的页。
// 背景（11-13 0400486024DEC000 Mac 读档进场景）：新建的渲染目标存储游戏没写过，记账时逐 GOB 读一遍算哈希，一帧读 154 / 320 MB，
//   几乎全是没碰过的页：每页缺页一次、都在提交线程上，读出来的零页还计进进程实占。
// 期望（按宿主内核行为与 Switch 语义手写，不由被测实现推出；不经 Metal）：
//   ① 新映射 64 MB 匿名内存（同客体新内存，没写过），整段记成 GPU 写过：前后进程实占增量 < 4 MB（账本自己每 256 KB 一块、4 KB 多，64 MB 约 1 MB），常驻 / 压缩页 0
//   ② 紧接着核对整段：仍全部陈旧（字节没变，Switch 上那段内存还是 GPU 写的），核对也不让页进常驻
//   ③ CPU 往第 40 MB + 5 字节写非 0：那个 GOB 变回最新，其余仍陈旧
//   ④ CPU 往另一页写 0（碰过、内容仍是记账时的 0）：那个 GOB 仍陈旧
//   ⑤ 记账前就写过内容的页照读：之后改其中一个字节，那个 GOB 变回最新
//   ⑥ 有写跟踪的内存（#3266 D-GQGC，Switch 上 CPU 后写的赢）：记账后 CPU 往第 3 页写 0（与记账时字节相同，按哈希核不出）：
//      落回可写的少整页（页是 nvn_dirty_page_size，同页别处写也算），判陈旧（回收 / 填充用）不变；
//      宿主自己往第 5 页首个 GOB 写回（gpw_host_write_begin / _end 包住）：只少那一个 GOB，同页其余仍可落回；
//      之后 CPU 再写第 5 页：第 5 页其余也不落
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)
#include <mach/mach.h>

static unsigned checks, failures;
int s2a_direct_fault(void *, int, void *);
extern void dm_guest_write_prepare(void *, size_t);
static void gpw_fault(int s, siginfo_t *si, void *uc) { if (s2a_direct_fault(si->si_addr, 1, uc)) return; signal(s, SIG_DFL); }
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "SETUP FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int good_ = !!(c); failures += !good_; printf("%s ", good_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
static int64_t footprint(void) { task_vm_info_data_t i; mach_msg_type_number_t c = TASK_VM_INFO_COUNT; REQUIRE(task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &c) == KERN_SUCCESS); return (int64_t)i.phys_footprint; }
static uint64_t touched(const void *p, size_t n) {
    size_t pg = (size_t)getpagesize(), np = (n + pg - 1) / pg; unsigned char *v = malloc(np); REQUIRE(v && !mincore((void *)p, n, (char *)v));
    uint64_t r = 0; for (size_t i = 0; i < np; i++) if (v[i] & (MINCORE_INCORE | MINCORE_PAGED_OUT)) r += pg; free(v); return r;
}
static void mark(uint8_t *p, uint64_t n) { pthread_mutex_lock(&g_gpw_mu); gpw_add(p, 0, n); pthread_mutex_unlock(&g_gpw_mu); }
static uint64_t stale_bytes(const uint8_t *p, uint64_t n) { uint64_t *runs = NULL, b = 0; gpw_stale(p, n, &runs, &b); free(runs); return b; }
extern int thread_selfcounts(int type, void *buf, size_t nbytes);
static uint64_t instructions(void) {
    uint64_t c[2]={0};
    if (thread_selfcounts(1, c, sizeof c)) return 0;
    return c[0];
}
// Per-GOB reference, independent of the production block and word layout.
// Each clear makes only currently marked GOBs current, even across boundaries.
static void clear_test(uint8_t *p) {
    enum { NGOB = 2048 };
    uint8_t set[NGOB]; memset(set, 1, sizeof set);
    uint64_t base = (uint64_t)(uintptr_t)p;
    mark(p, NGOB * 512);
    uint32_t seed = 5243;
    for (int i = 0; i < 350; i++) {
        seed = seed * 1664525u + 1013904223u;
        unsigned a = seed % (NGOB * 512 - 1);
        unsigned bytes = i % 9 ? (seed >> 14) % (NGOB * 512 - a) + 1 : 1;
        unsigned first = a / 512, end = (a + bytes + 511) / 512;
        if (i % 4 == 1) {
            mark(p + a, bytes);
            memset(set+first, 1, end-first);
        } else {
            unsigned removed = 0;
            for (unsigned j=first; j<end; j++) { removed += set[j]; set[j] = 0; }
            uint64_t gen = g_gpw_gen;
            gpw_clear(base + a, bytes);
            REQUIRE(g_gpw_gen == gen + removed);
        }
        uint64_t *runs = NULL, dirty = 0;
        int nr = gpw_stale(p, NGOB * 512, &runs, &dirty), row = 0;
        unsigned count = 0;
        for (int k=0; k<NGOB; k++) {
            if (row<nr && runs[2*row+1] <= (uint64_t)k * 512) row++;
            int hit = row<nr && runs[2*row] <= (uint64_t)k * 512;
            REQUIRE(hit == set[k]); count += set[k];
        }
        REQUIRE(dirty == count * 512ull);
        free(runs);
    }
    CHECK(1, "350 changes across block/word boundaries match the byte map");
}
static void check_bounds(uint8_t *p, size_t size) {
    uint64_t lo = 0, hi = 0;
    gpw_clear((uintptr_t)p, size);
    REQUIRE(!gpw_bounds(p, 0, &lo, &hi));
    REQUIRE(!gpw_bounds(p + 31, size - 31, &lo, &hi));
    // 三个不相邻的块。窗口两端位于 GOB 内，边界按查询范围截短。
    mark(p + 63*512, 512);
    mark(p + 510*512, 4*512);
    mark(p + 1025*512, 512);
    struct { size_t a, e, first, past; } cuts[] = {
        {0, 63*512, 0, 0}, {0, size, 63*512, 1026*512},
        {63*512+3, 64*512-9, 0, 500}, {64*512, 1025*512, 446*512, 450*512},
        {512*512-8, 512*512+13, 0, 21}, {514*512, 1025*512+10, 511*512, 511*512+10},
        {514*512, 1025*512, 0, 0}, {1026*512, size, 0, 0}
    };
    for (size_t i=0;i<sizeof cuts/sizeof cuts[0];i++) {
        int any = gpw_bounds(p + cuts[i].a, cuts[i].e - cuts[i].a, &lo, &hi);
        CHECK(any == !!cuts[i].past && (!any || (lo == cuts[i].first && hi == cuts[i].past)),
              "回写筛选 %zu：%d [%llu,%llu)，期望 %d [%zu,%zu)", i,any,(unsigned long long)lo,
              (unsigned long long)hi,!!cuts[i].past,cuts[i].first,cuts[i].past);
    }
    mark(p,size);
    uint64_t before=instructions();
    REQUIRE(gpw_bounds(p,size,&lo,&hi) && lo==0 && hi==size);
    uint64_t after = instructions();
    double per = before && after >= before ? (after-before)/(double)(size/512) : 0;
    if (per > 0) printf("筛选 %zu KiB，%.2f 条指令/GOB（只报数）\n", size>>10, per);
    // 内容核对留到真正使用时。CPU 写过的块不应被覆盖。
    p[73]^=1;
    uint64_t gen = g_gpw_gen;
    CHECK(gpw_bounds(p, size, &lo, &hi) && lo == 0 && hi == size && gen == g_gpw_gen,
          "预筛不能提前删掉 CPU 已写的首块，实际复制前仍需精查");
    CHECK(stale_bytes(p,size)==size-512, "后续精查保留 CPU 改过的 512 字节");
    gpw_clear((uintptr_t)p, size);
}

// 固定 512 字节路径与通用路径的结果须逐个偏移一致，包括仅最后一字节非零的情况。
static void check_gob_hash(void) {
    uint8_t data[512] = {0};
    unsigned diff = gob_bytes_hash(data) != gob_zero_hash();
    for (size_t i = 0; i < sizeof data; i++) {
        data[i] = 0x81;
        diff += gob_bytes_hash(data) != span_hash(data, sizeof data);
        data[i] = 0;
    }
    CHECK(!diff, "全零和 512 种单字节变化，固定长度与通用路径差异 %u", diff);
}

// 交错的 18 页有内容、19 页从未写过。两端各只取部分页，按相交范围逐块手算期望。
static void mixed_pages(uint8_t *p, size_t pg) {
    const size_t len = 37 * pg, first = pg - 9, end = len - 513;
    gpw_clear((uintptr_t)p, len);
    REQUIRE(!touched(p, len) && !(pg % 512));
    for (size_t i = pg; i < len; i += 2 * pg)
        for (size_t j = 0; j < pg; j++) p[i + j] = (uint8_t)((i + j) / 512 + 17 * j);
    uint64_t before = g_gob_untouched, lookups = g_gob_test_queries;
    mark(p + first, end - first);
    if (pg <= 64 * 512 && (64 * 512) % pg == 0)
        CHECK(g_gob_test_queries - lookups == 37, "交错页地址转换 %llu 次，期望 37", (unsigned long long)(g_gob_test_queries - lookups));
    unsigned bad = 0, zeros = 0;
    for (size_t i = 0; i < len; i += 512) {
        uint64_t g = ((uintptr_t)p + i) >> 9, key = g >> 9;
        const gpw_blk *b = nvn_hm_get(&g_gpw, &key);
        int hit = b && (b->bits[(g >> 6) & 7] >> (g & 63) & 1);
        int want = i < end && i + 512 > first;
        if (hit != want) bad++;
        if (!want || !hit) continue;
        uint8_t data[512] = {0};
        if (i / pg % 2) {
            for (size_t j = 0; j < sizeof data; j++) data[j] = (uint8_t)(i / 512 + 17 * (i % pg + j));
        } else zeros++;
        if (b->h[g & 511] != span_hash(data, sizeof data)) bad++;
    }
    CHECK(!bad && g_gob_untouched == before + zeros, "交错页跨边界逐块核对，差异 %u，未触碰 %llu 块（期望 %u）",
          bad, (unsigned long long)(g_gob_untouched - before), zeros);
    CHECK(touched(p, len) == 18 * pg, "只保留测试已写过的 18 页");
    size_t bytes = stale_bytes(p, len);
    p[pg] ^= 1; p[2 * pg - 1] ^= 2; p[3 * pg + 513] ^= 4;
    CHECK(stale_bytes(p, len) + 3 * 512 == bytes, "修改相邻页首尾和下一页内部只更新相应三块");
    gpw_clear((uintptr_t)p, len);
}
// 覆盖进入和离开写保护映射的页边界，相邻的客体页可对应不相邻的宿主地址。
static void pending_page_test(size_t pg) {
    const size_t len = pg * 6;
    uint8_t *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    REQUIRE(p != MAP_FAILED);
    for (size_t i = 0; i < len; i++) p[i] = (uint8_t)(i / 512 + 19 * i);
    nvn_dirty_add_range(p, len);
    REQUIRE(lazy_on());
    REQUIRE(nvn_dirty_lw_arm_wo(p + 2 * pg, pg, 10342));
    REQUIRE(nvn_dirty_lw_host(p + 2 * pg) && !nvn_dirty_lw_host(p + 3 * pg));
    const size_t first = pg - 11, past = len - 523;
    mark(p + first, past - first);
    unsigned bad = 0;
    for (size_t off = 0; off < len; off += 512) {
        uint64_t g = ((uintptr_t)p + off) >> 9, key = g >> 9;
        const gpw_blk *b = nvn_hm_get(&g_gpw, &key);
        int hit = b && ((b->bits[(g >> 6) & 7] >> (g & 63)) & 1);
        if (hit != (off < past && off + 512 > first)) bad++;
        if (hit && (b->h[g & 511] != span_hash(p + off, 512) || !b->st[g & 511])) bad++;
    }
    CHECK(!bad && nvn_dirty_lw_armed(10342), "跨页与受保护别名：逐块核对范围、内容和写戳，%u 处差异", bad);
    nvn_dirty_lw_release(10342);
    gpw_clear((uintptr_t)p, len);
    nvn_dirty_remove_range(p);
    REQUIRE(!munmap(p, len));
}

static void pending_notify_test(void) {
    const size_t n = 1u << 20;
    uint8_t *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    REQUIRE(p != MAP_FAILED);
    uintptr_t lo = (uintptr_t)p, hi = lo + n, hint = 0;
    mark(p, n);
    uint64_t before = g_gob_untouched;
    for (int i = 0; i < 135; ++i) REQUIRE(land_window_pending(lo, hi, &hint));
    uint64_t checked = g_gob_untouched - before;
    CHECK(checked == 135, "逐片通知 135 次：核对 %llu 个 GOB，期望 135", (unsigned long long)checked);
    gpw_clear(lo, n - 512);
    CHECK(land_window_pending(lo, hi, &hint) && hint == hi - 512, "首块已回写，重新找到末块");
    CHECK(!land_window_pending(lo, hi - 512, &hint), "缩小窗口后不能复用范围外的位置");
    REQUIRE(land_window_pending(lo, hi, &hint));
    mark(p, 512);
    CHECK(land_window_pending(lo, hi, &hint) && hint == hi - 512, "前方有新标记时仍优先复查有效的尾块");
    p[n - 1] = 9;
    CHECK(land_window_pending(lo, hi, &hint) && hint == lo, "前次命中块已变，重新找到位于它之前的新写入");
    p[n - 1] = 0;
    gpw_clear(lo, 512);
    CHECK(!land_window_pending(lo, hi, &hint), "已失效的候选块不能因字节还原而复活");
    mark(p, 512);
    CHECK(land_window_pending(lo + 7, lo + 11, &hint) && hint == lo + 7, "空过的范围再次写入，命中位置裁到窗口内");
    gpw_clear(lo, n);
    REQUIRE(!munmap(p, n));
}

static void pending_range_test(uint8_t *p, size_t n) {
    const uintptr_t lo = (uintptr_t)p;
    gpw_clear(lo, n);
    mark(p, n);
    CHECK(!gpw_any_stale(p + 7, 0), "未对齐的空范围不命中");
    uint64_t *empty = NULL, bytes = 1;
    CHECK(!gpw_stale(p + 7, 0, &empty, &bytes) && !empty && !bytes, "枚举空范围返回空表和零字节");
    free(empty);
    p[511] ^= 1;
    uint64_t gen = g_gpw_gen;
    CHECK(gpw_any_stale(p + 1, 512) && g_gpw_gen == gen + 1,
          "首块内容变化后继续找，命中第二块的首字节，失效记录只删一次");
    CHECK(!gpw_any_stale(p, 512), "不能用紧邻范围外的标记判定命中");
    CHECK(stale_bytes(p, n) == n - 512, "存在性检查后仍能枚举其余全部区间");
    gpw_clear(lo, n);
    mark(p, 512);
    p[0] ^= 1;
    CHECK(!gpw_any_stale(p + 511, 1), "单字节查询也须核对整个 512 字节块");
    p[0] ^= 1;
    CHECK(!gpw_any_stale(p, n), "恢复原字节不能复活已删标记");
    mark(p + n - 512, 512);
    CHECK(!gpw_any_stale(p, n - 512) && gpw_any_stale(p + 19, n - 512 - 18),
          "跨多块只看最后一个相交字节");
    gpw_clear(lo, n);
}

// A real write-only window with untouched pages. The first marked GOB is
// sufficient to keep the window armed, regardless of the rest of its size.
static void pending_window_test(void) {
    const size_t n = 1u << 20;
    uint8_t *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    REQUIRE(p != MAP_FAILED);
    pool_t pool = {.mem = p, .size = n};
    nvn_dirty_add_range(p, n);
    g_lazy_off = 0;
    REQUIRE(lazy_on());
    mark(p, n);
    REQUIRE(lazy_try((uintptr_t)&pool, p, 0, n, 0, 1));   // 窗口自带存储地址（main 1fe770677a 起 lazy_try 多传 mem）
    uint64_t before = g_gob_untouched;
    lazy_tick();
    uint64_t checked = g_gob_untouched - before;
    CHECK(nvn_dirty_lw_hit(p, n) && checked == 1,
          "写保护复查首块即命中：核对 %llu 个 GOB，期望 1", (unsigned long long)checked);
    gpw_clear((uintptr_t)p, n - 512);
    lazy_tick();
    CHECK(nvn_dirty_lw_hit(p, n), "仅剩尾块时仍须保留整段写保护");
    gpw_clear((uintptr_t)p + n - 512, 512);
    lazy_tick();
    CHECK(!nvn_dirty_lw_hit(p, n), "最后一块写回后摘掉写保护");
    lazy_tick();
    nvn_dirty_remove_range(p);
    REQUIRE(!munmap(p, n));
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        enum { N = 64 << 20, M = 1 << 20 };
        size_t pg = (size_t)getpagesize();
        uint8_t *a = mmap(NULL, N, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0), *b = mmap(NULL, M, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        REQUIRE(a != MAP_FAILED && b != MAP_FAILED && !((uintptr_t)a & 511));
        int64_t f0 = footprint(); mark(a, N); int64_t df = footprint() - f0;
        CHECK(df < (4 << 20), "① 记账未写的 64 MB：进程实占 +%lld KB（期望 < 4096 KB；逐 GOB 读会 +65536 KB 以上）", (long long)(df >> 10));
        CHECK(touched(a, N) == 0, "① 记账后常驻 / 压缩 %llu KB（期望 0）", (unsigned long long)(touched(a, N) >> 10));
        f0 = footprint(); uint64_t s = stale_bytes(a, N); df = footprint() - f0;
        CHECK(s == N, "② 核对整段：陈旧 %llu MB（期望 64 MB）", (unsigned long long)(s >> 20));
        CHECK(df < (1 << 20) && touched(a, N) == 0, "② 核对时进程实占 +%lld KB、常驻 %llu KB（期望 < 1024 KB、0）", (long long)(df >> 10), (unsigned long long)(touched(a, N) >> 10));
        a[(40u << 20) + 5] = 7;
        s = stale_bytes(a, N);
        CHECK(s == N - 512, "③ 第 40 MB + 5 字节写成非 0：陈旧 %llu 字节（期望 %u：只少那个 GOB）", (unsigned long long)s, N - 512);
        memset(a + 3 * pg + 1024, 0, 16);
        s = stale_bytes(a, N);
        CHECK(s == N - 512, "④ 第 3 页写 0（内容同记账时）：陈旧 %llu 字节（期望 %u：不变）", (unsigned long long)s, N - 512);
        for (size_t i = 0; i < M; i += 64) b[i] = (uint8_t)(i >> 6 | 1);
        mark(b, M);
        CHECK(stale_bytes(b, M) == M, "⑤ 写过内容的 1 MB 记账后核对：全部陈旧");
        b[2 * pg + 600] ^= 0x5A;
        s = stale_bytes(b, M);
        CHECK(s == M - 512, "⑤ 改第 2 页第 600 字节：陈旧 %llu 字节（期望 %u）", (unsigned long long)s, M - 512);
        mark(a, N);
        uint64_t gen = g_gpw_gen, before = instructions();
        gpw_clear((uint64_t)(uintptr_t)a + 1, N - 2);
        uint64_t after = instructions();
        double per = before && after >= before ? (double)(after - before) / (N / 512) : 0;
        CHECK(g_gpw_gen == gen + N / 512 && !stale_bytes(a,N), "64 MiB 非对齐清理逐位推进代数");
        if (per > 0) printf("清理 64 MiB，%.2f 条指令/GOB（只报数）\n", per);
        {   // ⑥
            struct sigaction sa = {0}; sa.sa_sigaction = gpw_fault; sa.sa_flags = SA_SIGINFO;
            sigaction(SIGBUS, &sa, NULL); sigaction(SIGSEGV, &sa, NULL);
            uint8_t *c = NULL; REQUIRE(!posix_memalign((void **)&c, 65536, M)); memset(c, 0, M);
            nvn_dirty_add_range(c, M);
            const size_t dp = nvn_dirty_page_size();
            mark(c, M);
            uint64_t *runs = NULL, land = 0; gpw_stale_land(c, M, &runs, &land); free(runs);
            CHECK(land == M && stale_bytes(c, M) == M, "⑥ 记账后没人写：落回可写 %llu、陈旧 %llu（期望都是 %u）", (unsigned long long)land, (unsigned long long)stale_bytes(c, M), M);
            memset(c + 3 * dp + 1024, 0, 16);
            runs = NULL; land = 0; gpw_stale_land(c, M, &runs, &land); free(runs);
            CHECK(land == M - dp && stale_bytes(c, M) == M, "⑥ CPU 往第 3 页写 0：落回可写 %llu（期望 %llu：少整页）、陈旧 %llu（期望 %u：不变）",
                  (unsigned long long)land, (unsigned long long)(M - dp), (unsigned long long)stale_bytes(c, M), M);
            uint8_t *h = c + 5 * dp;
            gpw_host_write_begin(h, 512); dm_guest_write_prepare(h, 512); memset(h, 0x11, 512);
            gpw_clear((uint64_t)(uintptr_t)h, 512); gpw_host_write_end(h, 512);
            runs = NULL; land = 0; gpw_stale_land(c, M, &runs, &land); free(runs);
            CHECK(land == M - dp - 512, "⑥ 宿主写回第 5 页首个 GOB：落回可写 %llu（期望 %llu：只少那一块）", (unsigned long long)land, (unsigned long long)(M - dp - 512));
            h[1024] = 0;
            runs = NULL; land = 0; gpw_stale_land(c, M, &runs, &land); free(runs);
            CHECK(land == M - 2 * dp, "⑥ 之后 CPU 写第 5 页：落回可写 %llu（期望 %llu）", (unsigned long long)land, (unsigned long long)(M - 2 * dp));
            gpw_clear((uint64_t)(uintptr_t)c, M); nvn_dirty_remove_range(c);
        }
        clear_test(b);
        check_bounds(b, M);
        pending_notify_test();
        pending_range_test(b, M);
        pending_window_test();
        check_gob_hash();
        mixed_pages(a + (8u << 20), pg);
        pending_page_test(pg);
        printf("%s t_nvn_gpw_untouched: %u checks %u failures\n", failures ? "✗" : "✓", checks, failures);
        return failures != 0;
    }
}
