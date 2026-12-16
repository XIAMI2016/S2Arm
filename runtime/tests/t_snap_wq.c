// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档写盘队列（runtime/src/snap_wq.h）与 snapshot.c「读完就放开游戏」的接线。
//   gmake native-test-snap_wq（要在仓库根目录跑：⑧ 读源码）。期望手写：
//   ① 同一串记录（数据长度 0、1、16383、16384、16385、8 MB − 24、8 MB、8 MB + 5、20 MB + 123）经队列写、末尾 8 字节结束标记：
//      期望文件 = 每条「地址 8 + 原长 8 + 存长 8 + 数据」按交来的顺序首尾相接再加 8 个零（测试里自己拼，不经被测代码）。直写、经缓存各写一份，都与期望逐字节相同；
//      写盘线程每段前睡 1 ms（盘慢）时顺序、内容也一样；不起写盘线程（当场写）也一样
//   ② 写盘线程在首段写入前等信号。50 段各 1 MB 全交完还在队列中（含在写的段）。放行后 wait_below(0) 回 0，
//      队列清空，累计写完 50 MB，文件长度 = 50 × (24 + 1 MB) + 8。
//   ③ 64 段各 1 MB，cap = 8 MB。每次等到不超过上限再交一段，第 9 段交完放行，峰值正好 9 MB。
//      对照组不等上限，交完全部 64 段再放行，峰值正好 64 MB。
//   ④ 写失败（直写的描述符换成只读的）：3 段各 9 MB（过一块缓冲就真写盘）→ wait_below(0) 回 -1、之后 put 回 -1、finish 回 -1，不卡住
//   ⑤ 20 段各 1 MB，确认第一段已取出、尚未写，再 cancel 并放行。等写完、收尾回 -1，只有第一段写进文件。
//   ⑥ 同 ⑤ 但改为置 stop，继续交一段也应回 -1。
//   ⑦ 看门狗报进度：3 段各 1 KB，写盘第一段前睡 300 ms、之后不睡。wait_below(0, tick)：头 200 ms 里 tick 0 次（写盘没前进不报），写完后 tick 1～3 次
//   ⑨ 空段与放弃：只交 1 段数据长 0 的（只有 24 字节记录头）、写盘先睡 100 ms：wait_below(0) 回来时这 24 字节已经交给写文件那一层（收尾后文件长度 24），等了 ≥ 90 ms；
//      队列空着、stop 已置 1 时 wait_below(cap) 回 -1
//   ⑧ 接线（读 snapshot.c）：dump_mem 里先 snap_wq_start、每批前 wait_below(cap)、数据经 snap_wq_put 且交出后 out[k] 置空、
//      g_dm_read_done 在「全部交完」之后、「等写完」（wait_below(…, 0, …)）之前调，finish 之后才写结束标记；
//      snap_read_done 里先问 s2a_snap_cs_moved 再 s2a_snap_thaw；snap_take_ 里清单前半（模块数那一行）在 dump_mem 之前写、「完整」在之后写，
//      存档途中完成的阻塞请求那一问在放开过的这次用放开前的结果，存完退出进程的模式不提前放开
//   负对照（改实现，各自应红；改坏的版本要先能编过才算数，跑的时候套 timeout、跑完删临时目录）：写盘线程从队尾取 → ①；不写记录头 → ①；wait_below 不等 → ③ 上限那条；
//     put 不看 err → ④ ⑥ 的「之后 put」；丢弃时照写（drop 恒 0）→ ⑤ ⑥ 写入次数和文件长度；tick 每次醒都调 → ⑦ 头 200 ms；snap_read_done 先放开再问 → ⑧
#include "../src/snap_wq.h"
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
static int g_fail, g_ok;
#define CK(c, ...) do { if (c) g_ok++; else { g_fail++; printf("  不符（第 %d 行）：", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static double now_s(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
static uint8_t *g_exp; static size_t g_en, g_ecap;
static void exp_put(const void *p, size_t n) { if (g_en + n > g_ecap) { g_ecap = (g_en + n) * 2 + 64; g_exp = realloc(g_exp, g_ecap); } memcpy(g_exp + g_en, p, n); g_en += n; }
static uint8_t *slurp(const char *p, size_t *n) { FILE *f = fopen(p, "rb"); if (!f) { *n = 0; return NULL; } fseeko(f, 0, SEEK_END); *n = (size_t)ftello(f); rewind(f); uint8_t *b = malloc(*n + 1); if (fread(b, 1, *n, f) != *n) *n = (size_t)-1; fclose(f); return b; }
static long long fsize(const char *p) { struct stat st; return stat(p, &st) ? -1 : (long long)st.st_size; }
static int g_delay_us; static void delay_fixed(size_t n) { (void)n; if (g_delay_us) usleep((useconds_t)g_delay_us); }
// 让写盘线程在第一段已经出队、尚未写入时停住。入队方独立推进，慢机器也能观察相同的积压。
// 只用已有的 delay 回调。g_attempts 由写盘线程独占，主线程在 finish（join）后读取。
static pthread_mutex_t gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cv = PTHREAD_COND_INITIALIZER;
static unsigned g_attempts;
static int held, arrived;
static void wait_first(size_t n) {
    (void)n;
    if (g_attempts++ != 0) return;
    pthread_mutex_lock(&gate_mu);
    arrived = 1;
    pthread_cond_signal(&gate_cv);
    while (held) pthread_cond_wait(&gate_cv, &gate_mu);
    pthread_mutex_unlock(&gate_mu);
}
static void hold_writer(snap_wq *q) {
    g_attempts = arrived = 0;
    held = 1;
    q->delay = wait_first;   // 首次 put 之前，写盘线程此时拿不到记录
}
static void release_writer(void) {
    pthread_mutex_lock(&gate_mu);
    held = 0;
    pthread_cond_signal(&gate_cv);
    pthread_mutex_unlock(&gate_mu);
}
static int writer_ready(void) {
    pthread_mutex_lock(&gate_mu);
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += 5;   // 线程没起来或写盘路径没走到时，报错而不挂住测试
    while (!arrived && !pthread_cond_timedwait(&gate_cv, &gate_mu, &limit)) {}
    int ready = arrived;
    pthread_mutex_unlock(&gate_mu);
    return ready;
}
static _Atomic int g_ticks, g_early; static void tick(void) { atomic_fetch_add(&g_ticks, 1); }
// 写盘线程上：第一段写之前先睡 200 ms、记下这时报过几次进度，再睡完剩下的（记在写盘线程自己身上，先于「等写完」返回，不靠定时器）
static int g_first_ms, g_seen; static void delay_first(size_t n) { (void)n; if (!g_seen++) { usleep(200000); atomic_store(&g_early, atomic_load(&g_ticks)); usleep((useconds_t)(g_first_ms - 200) * 1000); } }
static uint8_t *blob(size_t n, uint64_t *x) { uint8_t *d = malloc(n + 1); for (size_t k = 0; k < n; k++) { *x ^= *x << 13; *x ^= *x >> 7; *x ^= *x << 17; d[k] = (uint8_t)*x; } return d; }
// 一串记录经队列写成一份文件；expect = 顺手拼期望
static int run(const char *path, int direct, const size_t *sizes, int ns, int delay_us, int no_thread, int expect) {
    FILE *f = fopen(path, "wb"); if (!f) return -1; snap_dw w; snap_dw_begin(&w, f, direct); int e = 0; uint64_t x = 0x9E3779B97F4A7C15ull;
    snap_wq q; snap_wq_test_no_thread = no_thread; snap_wq_start(&q, &w, 64u << 20, NULL); snap_wq_test_no_thread = 0; g_delay_us = delay_us; q.delay = delay_fixed;
    for (int i = 0; i < ns; i++) {
        uint64_t a = 0x7240000000ull + (uint64_t)i * 0x4000, n = sizes[i] + 7, cl = sizes[i]; uint8_t *d = blob(sizes[i], &x);
        if (expect) { exp_put(&a, 8); exp_put(&n, 8); exp_put(&cl, 8); exp_put(d, sizes[i]); }
        e |= snap_wq_put(&q, a, n, cl, d) != 0;
    }
    e |= snap_wq_wait_below(&q, 0, NULL) != 0; e |= snap_wq_finish(&q) != 0;
    uint64_t z = 0; e |= snap_dw_put(&w, &z, 8) != 0; if (expect) exp_put(&z, 8);
    e |= snap_dw_end(&w) != 0; e |= fflush(f) || fsync(fileno(f)); e |= fclose(f) != 0;
    return e;
}
static void same(const char *path, const char *what) {
    size_t n; uint8_t *b = slurp(path, &n);
    CK(n == g_en, "%s：长度 期望 %zu → 实 %zu", what, g_en, n); CK(b && n == g_en && !memcmp(b, g_exp, g_en), "%s：内容与期望不同", what); free(b);
}
static int has(const char *hay, const char *needle) { return strstr(hay, needle) != NULL; }
static long at(const char *hay, const char *needle) { const char *p = strstr(hay, needle); return p ? (long)(p - hay) : -1; }
int main(void) {
    { struct rlimit rl = {256u << 20, 256u << 20}; setrlimit(RLIMIT_FSIZE, &rl); signal(SIGXFSZ, SIG_IGN); }   // 单个文件最多 256 MB（同 t_snap_dw：跑飞的写当场红）
    char dir[1024]; snprintf(dir, sizeof dir, "%s/s2a_snap_wq_XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp"); if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    char p[1200]; snprintf(p, sizeof p, "%s/a.bin", dir); const size_t MB = 1u << 20;
    // ①
    { const size_t each[] = {0, 1, 16383, 16384, 16385, (8u << 20) - 24, 8u << 20, (8u << 20) + 5, (20u << 20) + 123}; int ne = (int)(sizeof each / sizeof *each);
      g_en = 0; CK(run(p, 1, each, ne, 0, 0, 1) == 0, "① 直写经队列写失败"); same(p, "① 直写");
      CK(run(p, 0, each, ne, 0, 0, 0) == 0, "① 经缓存经队列写失败"); same(p, "① 经缓存");
      CK(run(p, 1, each, ne, 1000, 0, 0) == 0, "① 盘慢时写失败"); same(p, "① 盘慢（每段前睡 1 ms）");
      CK(run(p, 1, each, ne, 0, 1, 0) == 0, "① 不起写盘线程时写失败"); same(p, "① 不起写盘线程（当场写）"); }
    // ②
    { FILE *f = fopen(p, "wb"); snap_dw w; snap_dw_begin(&w, f, 1); snap_wq q; snap_wq_start(&q, &w, 64 * MB, NULL); hold_writer(&q); uint64_t x = 1; int e = 0;
      for (int i = 0; i < 50; i++) e |= snap_wq_put(&q, (uint64_t)i, MB, MB, blob(MB, &x)) != 0;
      size_t left = snap_wq_queued(&q); release_writer(); int r = snap_wq_wait_below(&q, 0, NULL); size_t left2 = snap_wq_queued(&q); uint64_t done = q.done_bytes;
      int fin = snap_wq_finish(&q); uint64_t z = 0; e |= snap_dw_put(&w, &z, 8) != 0; e |= snap_dw_end(&w) != 0; fclose(f);
      CK(!e && left == 50 * MB, "② 交完那一刻还等着的 期望 50 MB → 实 %zu MB", left >> 20);
      CK(r == 0 && fin == 0 && left2 == 0 && done == 50 * MB, "② 等写完 期望 回 0 / 0、等着 0、写完 50 MB → 实 %d / %d、%zu、%llu MB", r, fin, left2, (unsigned long long)(done >> 20));
      CK(fsize(p) == (long long)(50 * (24 + MB) + 8), "② 文件长度 期望 %zu → 实 %lld", 50 * (24 + MB) + 8, fsize(p)); }
    // ③
    for (int wait = 1; wait >= 0; wait--) {
      FILE *f = fopen(p, "wb"); snap_dw w; snap_dw_begin(&w, f, 1); snap_wq q; snap_wq_start(&q, &w, 8 * MB, NULL); hold_writer(&q); uint64_t x = 2; int e = 0;
      int over = 0;
      for (int i = 0; i < 64; i++) {
          if (wait) {
              e |= snap_wq_wait_below(&q, q.cap, NULL) != 0;
              over += snap_wq_queued(&q) > q.cap;
          }
          e |= snap_wq_put(&q, (uint64_t)i, MB, MB, blob(MB, &x)) != 0;
          if (i + 1 == (wait ? 9 : 64)) release_writer();
      }
      e |= snap_wq_wait_below(&q, 0, NULL) != 0; size_t peak = q.peak; e |= snap_wq_finish(&q) != 0; e |= snap_dw_end(&w) != 0; fclose(f);
      if (wait) CK(!over, "③ 等待返回后仍超过上限 %d 次", over);
      size_t want = (wait ? 9 : 64) * MB;
      CK(!e && peak == want, "③ %s峰值 期望 %zu MB → 实 %zu MB", wait ? "限流" : "不等", want / MB, peak / MB); }
    // ④
    { FILE *f = fopen(p, "wb"); snap_dw w; snap_dw_begin(&w, f, 1); int good = w.fd, ro = open(p, O_RDONLY); w.fd = ro;
      snap_wq q; snap_wq_start(&q, &w, 64 * MB, NULL); uint64_t x = 3; int r1 = 0;
      for (int i = 0; i < 3; i++) r1 |= snap_wq_put(&q, (uint64_t)i, 9 * MB, 9 * MB, blob(9 * MB, &x));
      int r2 = snap_wq_wait_below(&q, 0, NULL), r3 = snap_wq_put(&q, 9, MB, MB, blob(MB, &x)), r4 = snap_wq_finish(&q);
      w.fd = good; snap_dw_end(&w); fclose(f); close(ro);
      CK(r2 == -1 && r3 == -1 && r4 == -1, "④ 写失败后 等写完 / 再交 / 收尾 期望 -1 / -1 / -1 → 实 %d / %d / %d（头三段交时回 %d）", r2, r3, r4, r1); }
    // ⑤ ⑥
    for (int abandon = 0; abandon <= 1; abandon++) {
      FILE *f = fopen(p, "wb"); snap_dw w; snap_dw_begin(&w, f, 1); _Atomic int stop = 0;
      snap_wq q; snap_wq_start(&q, &w, 64 * MB, abandon ? &stop : NULL); hold_writer(&q);
      const char *what = abandon ? "⑥ 放弃" : "⑤ 作废";
      uint64_t x = 4 + abandon; int e = 0;
      for (int i = 0; i < 20; i++) e |= snap_wq_put(&q, (uint64_t)i, MB, MB, blob(MB, &x)) != 0;
      int ready = writer_ready();
      CK(!e && ready, "%s：20 段已交，第一段到达写入点，入队错误 %d、到达 %d", what, e, ready);
      if (abandon) atomic_store(&stop, 1); else snap_wq_cancel(&q);
      release_writer();
      int r1 = snap_wq_wait_below(&q, 0, NULL);
      int r2 = snap_wq_put(&q, 99, MB, MB, blob(MB, &x));
      int r3 = snap_wq_finish(&q);
      int end = snap_dw_end(&w); fclose(f);
      CK(r1 == -1 && r2 == -1 && r3 == -1, "%s：等写完 / 再交 / 收尾 期望 -1 / -1 / -1 → 实 %d / %d / %d", what, r1, r2, r3);
      CK(g_attempts == 1 && !end && fsize(p) == (long long)(24 + MB),
         "%s：期望只写已取出的 1 段共 %zu 字节 → 实 %u 段、%lld 字节", what, 24 + MB, g_attempts, fsize(p)); }
    // ⑦
    { FILE *f = fopen(p, "wb"); snap_dw w; snap_dw_begin(&w, f, 1); snap_wq q; snap_wq_start(&q, &w, 64 * MB, NULL); g_first_ms = 300; g_seen = 0; q.delay = delay_first; uint64_t x = 6;
      atomic_store(&g_ticks, 0); atomic_store(&g_early, -1); for (int i = 0; i < 3; i++) snap_wq_put(&q, (uint64_t)i, 1024, 1024, blob(1024, &x));
      int r = snap_wq_wait_below(&q, 0, tick); int total = atomic_load(&g_ticks), early = atomic_load(&g_early); snap_wq_finish(&q); snap_dw_end(&w); fclose(f);
      CK(r == 0 && early == 0, "⑦ 写盘没前进的头 200 ms 里报进度 期望 0 次 → 实 %d 次（等写完回 %d）", early, r);
      CK(total >= 1 && total <= 3, "⑦ 写完后报进度 期望 1～3 次 → 实 %d 次", total); }
    // ⑨
    { FILE *f = fopen(p, "wb"); snap_dw w; snap_dw_begin(&w, f, 1); snap_wq q; snap_wq_start(&q, &w, 64 * MB, NULL); g_delay_us = 100000; q.delay = delay_fixed;
      double t0 = now_s(); snap_wq_put(&q, 7, 16384, 0, malloc(1)); int r = snap_wq_wait_below(&q, 0, NULL); double dt = now_s() - t0; size_t pend = q.pending;
      int fin = snap_wq_finish(&q); snap_dw_end(&w); fclose(f);
      CK(r == 0 && fin == 0 && pend == 0 && dt >= 0.09 && fsize(p) == 24, "⑨ 只有记录头的空段：等写完 期望 回 0、没写完的段 0、等了 ≥ 90 ms、文件长 24 → 实 %d、%zu、%.0f ms、%lld", r, pend, dt * 1e3, fsize(p)); }
    { FILE *f = fopen(p, "wb"); snap_dw w; snap_dw_begin(&w, f, 1); _Atomic int stop = 1; snap_wq q; snap_wq_start(&q, &w, 64 * MB, &stop); q.delay = NULL;
      int r = snap_wq_wait_below(&q, q.cap, NULL), fin = snap_wq_finish(&q); snap_dw_end(&w); fclose(f);
      CK(r == -1 && fin == -1, "⑨ 队列空着、存档已被放弃：等 / 收尾 期望 -1 / -1 → 实 %d / %d", r, fin); }
    // ⑩ 盘快满时不提前放开：写完剩下的以后物理空闲不到 2 GB 不放开；查不到按够算；S2A_SNAP_THAW_LATE=0 一律放开（不看空间）
    { uint64_t G = 1ull << 30;
      int a = snap_thaw_space_ok(NULL, 1, 18 * G, G / 2), b = snap_thaw_space_ok(NULL, 1, 2 * G + G / 2, G / 2), c = snap_thaw_space_ok(NULL, 1, 2 * G + G / 2 - 1, G / 2), d = snap_thaw_space_ok(NULL, 1, G, 387ull << 20), z = snap_thaw_space_ok(NULL, 1, 0, 0);
      CK(a == 1 && b == 1 && c == 0 && d == 0 && z == 0, "⑩ 空闲 18 GB / 刚好够（还要写 + 2 GB）/ 差 1 字节 / 1 GB 还要写 387 MB / 0 期望 1 / 1 / 0 / 0 / 0 → 实 %d / %d / %d / %d / %d", a, b, c, d, z);
      int u = snap_thaw_space_ok(NULL, 0, 0, G), f0 = snap_thaw_space_ok("0", 1, 0, G), e1 = snap_thaw_space_ok("", 1, 0, G), l1 = snap_thaw_space_ok("1", 1, 0, G);
      CK(u == 1 && f0 == 1 && e1 == 0 && l1 == 0, "⑩ 查不到空闲按够算 / =0 不看空间 / 空串照常看 / =1 照常看（=1 在 snap_take_ 判）期望 1 / 1 / 0 / 0 → 实 %d / %d / %d / %d", u, f0, e1, l1); }
    // ⑧ 接线
    { size_t n; uint8_t *src = slurp("runtime/src/snapshot.c", &n); CK(src && n != (size_t)-1, "⑧ 读不到 runtime/src/snapshot.c（要在仓库根目录跑）");
      if (src) { src[n] = 0; const char *s = (const char *)src;
        const char *dm = strstr(s, "static int dump_mem("); const char *end = dm ? strstr(dm, "\n}\n") : NULL; CK(dm && end, "⑧ 找不到 dump_mem");
        if (dm && end) { size_t len = (size_t)(end - dm); char *b = malloc(len + 1); memcpy(b, dm, len); b[len] = 0;
          CK(has(b, "if (ol[k] && ol[k] < s.n) { uint8_t *sh = realloc(out[k], ol[k]); if (sh) out[k] = sh; }"), "⑧ dump_mem：压好的段没把缓冲缩到实际长度（队列里按段长占地址空间）");
          long a0 = at(b, "snap_wq_start(&wq, &dw, (size_t)qcap, &g_snap_abandoned)"), a1 = at(b, "snap_wq_wait_below(&wq, wq.cap, snap_progress_tick)"), a2 = at(b, "e |= snap_wq_put(&wq, s.a, s.n, cl, out[k]); out[k] = NULL;"),
               a3 = at(b, "if (!g_dm_wq.tight && g_dm_read_done()) e = 1; }"), a4 = at(b, "snap_wq_wait_below(&wq, 0, snap_progress_tick)"), a5 = at(b, "snap_wq_finish(&wq)"), a6 = at(b, "snap_dw_put(&dw, &z, 8)");
          CK(a0 >= 0 && a1 > a0 && a2 > a1, "⑧ dump_mem：起队列 → 每批前等到上限以下 → 数据交队列并置空 的顺序不对（%ld / %ld / %ld）", a0, a1, a2);
          CK(a3 > a2 && a4 > a3 && a5 > a4 && a6 > a5, "⑧ dump_mem：全部交完 → 放开游戏 → 等写完 → 收掉队列 → 结束标记 的顺序不对（%ld / %ld / %ld / %ld / %ld）", a2, a3, a4, a5, a6);
          CK(has(b, "if (!e && !atomic_load(&g_snap_abandoned) && g_dm_read_done)"), "⑧ dump_mem：出错 / 放弃的这次也调了放开");
          CK(has(b, "if (e) snap_wq_cancel(&wq);") && !has(b, "snap_dw_put(&dw, out[k]"), "⑧ dump_mem：出错没作废队列，或数据又直接写");
          long q0 = at(b, "g_dm_wq.left = snap_wq_queued(&wq);"), q1 = at(b, "int known = !fstatfs(fileno(f), &sf);"), q2 = at(b, "g_dm_wq.tight = !snap_thaw_space_ok(getenv(\"S2A_SNAP_THAW_LATE\"), known, g_dm_wq.free_b, g_dm_wq.left);");
          CK(q0 >= 0 && q1 > q0 && q2 > q1 && a3 > q2, "⑧ dump_mem：读完那一刻 取还要写的 → 查盘空闲 → 判空间紧 → 不紧才放开 的顺序不对（%ld / %ld / %ld / %ld）", q0, q1, q2, a3);
          free(b); }
        const char *rd = strstr(s, "static int snap_read_done(void) {"); const char *re = rd ? strstr(rd, "\n}\n") : NULL; CK(rd && re, "⑧ 找不到 snap_read_done");
        if (rd && re) { size_t len = (size_t)(re - rd); char *b = malloc(len + 1); memcpy(b, rd, len); b[len] = 0;
          long m = at(b, "g_early_mv = s2a_snap_cs_moved();"), t = at(b, "s2a_snap_thaw();");
          CK(m >= 0 && t > m, "⑧ snap_read_done：要先问阻塞请求、再放开（%ld / %ld）", m, t); free(b); }
        const char *tk = strstr(s, "static void snap_take_(const char *final_dir, int exit_after) {"); const char *te = tk ? strstr(tk, "\n}\n") : NULL; CK(tk && te, "⑧ 找不到 snap_take_");
        if (tk && te) { size_t len = (size_t)(te - tk); char *b = malloc(len + 1); memcpy(b, tk, len); b[len] = 0;
          long mod = at(b, "fprintf(f, \"模块数\\t%d\\n\", g_nmod);"), thr = at(b, "冻结到齐_us\\t%d\\n\", nthr"), dmp = at(b, "dump_mem(f, &raw, &comp, &nreg)"), fin = at(b, "man_done(fman, !e);");   // 「完整」标记由 man_done 写（12-11 新键）
          CK(mod >= 0 && thr > mod && dmp > thr && fin > dmp, "⑧ snap_take_：清单前半（模块、线程停法）要在读游戏内存之前写、「完整」在之后写（%ld / %ld / %ld / %ld）", mod, thr, dmp, fin);
          CK(has(b, "g_dm_read_done = exit_after || (tl && *tl == '1') ? NULL : snap_read_done;") && has(b, "g_dm_read_done = NULL;"), "⑧ snap_take_：没按「存完退出 / S2A_SNAP_THAW_LATE=1 不提前放开」设钩子，或用完没清");
          CK(has(b, "int mv = g_early_done ? g_early_mv : s2a_snap_cs_moved();"), "⑧ snap_take_：放开过的这次又在放开后问了阻塞请求");
          CK(has(b, "if (fman) fclose(fman);"), "⑧ snap_take_：看门狗放弃时清单文件没关");
          free(b); }
        CK(has(s, "#include \"snap_wq.h\""), "⑧ snapshot.c 没包含 snap_wq.h"); }
      free(src); }
    char cmd[1200]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir); if (system(cmd)) {}
    printf("%s t_snap_wq: %d checks, %d failed\n", g_fail ? "✗" : "✓", g_ok + g_fail, g_fail);
    return g_fail ? 1 : 0;
}
