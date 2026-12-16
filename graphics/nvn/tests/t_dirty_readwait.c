// 回写读时等（graphics/nvn/gfx/nvn/nvn_dirty.c nvn_dirty_rw_*）单测：真的 PROT_NONE、真的缺页，期望值手算，不由被测实现推出。
// 场景：跨帧重叠放行时，GPU 还没落地的线性回写目标所在页先加读保护；游戏代码读到那页 → 在缺页里等那次提交落地再重执行，
//   读到的是落地后的值；宿主代码（完成回调写事件 / 解码线程）碰到只解除、不等；等过上限报红后继续等——宁可慢，不静默读到旧值。
#include "../gfx/nvn/nvn_dirty.h"
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static int (*g_hook)(void *, int, void *);
void dm_fault_hook_register(int (*fn)(void *addr, int is_write, void *uc)) { g_hook = fn; }
static void (*g_prep)(void *, size_t);
void dm_guest_write_prep_register(void (*fn)(void *addr, size_t len)) { g_prep = fn; }
void dm_log(const char *fmt, ...) { (void)fmt; }

static int g_guest = 1;   // 1 = 缺页算游戏代码（要等），0 = 宿主代码（只解除）
struct module; struct module *module_of(const void *p) { (void)p; return g_guest ? (struct module *)1 : 0; }

static volatile int g_done;
static int done_stub(uint64_t f) { (void)f; return __atomic_load_n(&g_done, __ATOMIC_ACQUIRE); }

static volatile int g_is_write;
static void on_sig(int s, siginfo_t *si, void *uc) { if (g_hook && g_hook(si->si_addr, g_is_write, uc)) return; signal(s, SIG_DFL); }

static int fails;
#define CK(c, ...) do { if (!(c)) { fails++; printf("✗ "); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static uint64_t now_us(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000; }

// 同一个文件映射两次：a 交给写跟踪（会被 PROT_NONE），b 当「GPU 写」的通道（写 b 不碰 a 的页保护，物理页是同一份）
static uint8_t *g_a, *g_b;
static int map_twice(size_t n) {
    char path[] = "/tmp/t_dirty_readwait_XXXXXX";
    int fd = mkstemp(path); if (fd < 0) return 0; unlink(path);
    if (ftruncate(fd, (off_t)n)) { close(fd); return 0; }
    g_a = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    g_b = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return g_a && g_a != MAP_FAILED && g_b && g_b != MAP_FAILED;
}
struct thr_arg { long delay_us; uint8_t *b; size_t off; uint8_t val; };
static void *land_after(void *p) {   // 「GPU 落地」：延迟写 b（另一份映射），然后发布完成序号
    struct thr_arg *a = p;
    struct timespec ts = {a->delay_us / 1000000, (a->delay_us % 1000000) * 1000};
    nanosleep(&ts, NULL);
    a->b[a->off] = a->val;
    __atomic_store_n(&g_done, 1, __ATOMIC_RELEASE);
    return NULL;
}
static uint64_t st(int i) { uint64_t v[NVN_DIRTY_RW_ST_N]; nvn_dirty_rw_stats(v); return v[i]; }

int main(void) {
    struct sigaction sa = {0}; sa.sa_sigaction = on_sig; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, NULL); sigaction(SIGSEGV, &sa, NULL);
    const size_t pg = (size_t)getpagesize(), n = 8 * pg;
    CK(map_twice(n), "两次映射同一文件（GPU 写通道）");
    if (fails) return 1;
    nvn_dirty_add_range(g_a, n);
    nvn_dirty_rw_enable(done_stub);
    // ① 游戏代码读到还没落地的回写目标：缺页里等到落地，读到落地后的值（改前：页没被保护，直接读到旧值 0）
    __atomic_store_n(&g_done, 0, __ATOMIC_RELEASE);
    g_guest = 1; g_is_write = 0;
    CK(nvn_dirty_rw_arm(g_a + 64, 64, 7) == 1, "武装 64 字节（跟踪范围内）");
    { pthread_t th; struct thr_arg a = {20000, g_b, 64, 0xAB}; pthread_create(&th, NULL, land_after, &a);
      const uint64_t t0 = now_us(); volatile uint8_t v = g_a[64]; const uint64_t us = now_us() - t0;
      pthread_join(th, NULL);
      CK(v == 0xAB, "游戏读到落地后的值（实得 %#x）", (unsigned)v);
      CK(us >= 15000, "等到落地才重执行（等了 %llu 微秒，期望 ≥ 15000）", (unsigned long long)us);
      CK(st(NVN_DIRTY_RW_ARM) == 1 && st(NVN_DIRTY_RW_WAIT_N) == 1 && st(NVN_DIRTY_RW_TIMEOUT) == 0, "读数：武装 1、真等 1、超时 0"); }
    // ② 宿主代码（完成回调写事件等）碰到被武装的页：只解除、不等，写入照常落地（读到的是当前值，GPU 还没落地就是旧值）
    __atomic_store_n(&g_done, 0, __ATOMIC_RELEASE);
    g_guest = 0;
    CK(nvn_dirty_rw_arm(g_a + 128, 64, 9) == 1, "再武装 64 字节");
    { const uint64_t w0 = st(NVN_DIRTY_RW_WAIT_N); volatile uint8_t v = g_a[128];
      CK(v == 0x00, "宿主读到的是当前值（没等，实得 %#x）", (unsigned)v);
      CK(st(NVN_DIRTY_RW_HOST) == 1 && st(NVN_DIRTY_RW_WAIT_N) == w0, "读数：宿主只解除 1 次、真等不增");
      g_b[128] = 0x5A; }   // 解除后宿主写入照常落地
    // ③ 等过上限（100 毫秒）：报红、继续等，落地后重执行读到新值——不静默读旧值
    __atomic_store_n(&g_done, 0, __ATOMIC_RELEASE);
    g_guest = 1;
    CK(nvn_dirty_rw_arm(g_a + 192, 64, 11) == 1, "武装第三块");
    { const uint64_t to0 = st(NVN_DIRTY_RW_TIMEOUT);
      pthread_t th; struct thr_arg a = {200000, g_b, 192, 0xC3}; pthread_create(&th, NULL, land_after, &a);
      const uint64_t t0 = now_us(); volatile uint8_t v = g_a[192]; const uint64_t us = now_us() - t0;
      pthread_join(th, NULL);
      CK(v == 0xC3, "超时之后仍然读到落地后的值（实得 %#x）", (unsigned)v);
      CK(us >= 150000, "一直等到落地（等了 %llu 微秒，期望 ≥ 150000）", (unsigned long long)us);
      CK(st(NVN_DIRTY_RW_TIMEOUT) == to0 + 1, "超时读数 +1（报红并继续等）"); }
    // ④ 不在跟踪范围：武装失败（调用方据此改成放行前等那一笔）
    { uint8_t *o = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
      CK(nvn_dirty_rw_arm(o, 64, 13) == 0, "没登记的内存：武装返回 0"); munmap(o, pg); }
    // ⑤ 这次提交落地：land(fence) 解除它的陷阱，页恢复可读写
    __atomic_store_n(&g_done, 0, __ATOMIC_RELEASE);
    CK(nvn_dirty_rw_arm(g_a, 64, 15) == 1, "武装第四块");
    nvn_dirty_rw_land(15);
    g_a[0] = 0x77;
    CK(g_a[0] == 0x77, "落地解除后写入不缺页");
    // ⑥ 宿主写前通知（prep_write）：先解除陷阱，写入不等
    __atomic_store_n(&g_done, 0, __ATOMIC_RELEASE);
    CK(nvn_dirty_rw_arm(g_a + 256, 64, 17) == 1, "武装第五块");
    if (g_prep) g_prep(g_a + 256, 64);
    g_a[256] = 0x99;
    CK(g_a[256] == 0x99, "宿主写前解除后写入不等、落地");
    if (fails) { printf("✗ t_dirty_readwait：%d 处不符\n", fails); return 1; }
    printf("✓ t_dirty_readwait：4 类路径全符（游戏代码缺页里等落地读到新值；宿主只解除；超时报红继续等；落地 / 宿主写前解除）\n");
    return 0;
}
