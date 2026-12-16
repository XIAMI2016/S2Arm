// 即时存档映射对账（runtime/src/snapregions.h，D-CC27）：bash -c 'make native-test-snap_regions'
// 假窗口：保留 8 页、全不可访问（同宿主地址窗口的保留块），再按「存档那一刻」打开第 2–3 页读写、第 5 页只读。期望按这个布局手写：
//   ① 扫描得 2 块：[2, 4) rw-、[5, 6) r--（第 2、3 页两次 mprotect 分成两个映射项，同权限要并成一块）
//   ② 原样对账：0 段不可读（对照）
//   ③ 模拟恢复漏开：第 2–3 页设回不可访问 → 1 段 [2, 4)、2 页、快照时 rw- 现在 ---；第 5 页照旧可读，不算
//   ④ 查地址：第 3 页中间 → [2, 4) 那块；第 1 页、第 4 页 → 不在表里
//   ⑤ 恢复漏开后读那一页会被信号杀（负对照：说明 ③ 报的就是 D-CC27 那种会崩的块；第 2–3 页打开后一直没写过 = 快照只存非零页、存不进去的那一类）
//   ⑥ 按表重开（snap_regions_reopen）：第 2–3 页回到 rw-、读第 2 页不崩、值是 0；再对账 0 段
//   ⑦ 反例（写跟踪管着的页单独一类）：第 5 页快照时 r--，恢复后 ---、跟踪说它在管 → 重开跳过 1 页，第 5 页仍 ---、读它照样被信号杀
//   ⑧ 空洞：第 2 页整页解除映射再重开 → 补成零页、rw-、读到 0
#include "../src/snapregions.h"
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
static uint64_t g_tracked;   // ⑦：假装写跟踪管着的页
static int tracked(uint64_t p) { return p == g_tracked; }
static void ck(const char *what, int ok) { printf("%s %s\n", ok ? "通" : "不通", what); bad |= !ok; }

int main(void) {
    const uint64_t pg = (uint64_t)getpagesize();
    uint8_t *w = mmap(NULL, 8 * pg, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (w == MAP_FAILED) { printf("不通 保留假窗口\n"); return 1; }
    const uint64_t b = (uint64_t)(uintptr_t)w;
    mprotect(w + 2 * pg, pg, PROT_READ | PROT_WRITE); mprotect(w + 3 * pg, pg, PROT_READ | PROT_WRITE);
    mprotect(w + 5 * pg, pg, PROT_READ);

    snap_region *t = NULL; int n = snap_regions_scan(b, 8 * pg, &t);
    printf("  扫描 %d 块：", n); for (int i = 0; i < n && i < 4; i++) { char p[4]; snap_prot_str(t[i].prot, p); printf(" [%llu, %llu) %s", (unsigned long long)((t[i].lo - b) / pg), (unsigned long long)((t[i].hi - b) / pg), p); } printf("\n");
    ck("① 扫描得 [2, 4) rw- 与 [5, 6) r-- 两块", n == 2 && t[0].lo == b + 2 * pg && t[0].hi == b + 4 * pg && t[0].prot == (VM_PROT_READ | VM_PROT_WRITE)
        && t[1].lo == b + 5 * pg && t[1].hi == b + 6 * pg && t[1].prot == VM_PROT_READ);

    snap_region m[4]; uint64_t bytes = 0; int k = snap_regions_diff(t, n, m, 4, &bytes);
    ck("② 原样对账 0 段不可读（对照）", k == 0 && bytes == 0);

    mprotect(w + 2 * pg, 2 * pg, PROT_NONE);
    k = snap_regions_diff(t, n, m, 4, &bytes);
    printf("  恢复漏开后对账 %d 段 %llu 页\n", k, (unsigned long long)(bytes / pg));
    ck("③ 漏开的 [2, 4) 报 1 段 2 页、快照时 rw- 现在 ---", k == 1 && bytes == 2 * pg && m[0].lo == b + 2 * pg && m[0].hi == b + 4 * pg
        && m[0].prot == (VM_PROT_READ | VM_PROT_WRITE) && m[0].max == 0);

    const snap_region *f = snap_regions_find(t, n, b + 3 * pg + 5);
    ck("④ 第 3 页中间在 [2, 4) 那块；第 1、4 页不在表里", f == &t[0] && !snap_regions_find(t, n, b + pg) && !snap_regions_find(t, n, b + 4 * pg));

    pid_t c = fork();
    if (c == 0) { volatile uint8_t v = w[2 * pg]; (void)v; _exit(0); }
    int st = 0; waitpid(c, &st, 0);
    ck("⑤ 读漏开的那一页被信号杀（负对照）", WIFSIGNALED(st));

    uint64_t sk = 0, fl = 0, n6 = snap_regions_reopen(t, n, pg, NULL, &sk, &fl);
    snap_region *t6 = NULL; int n6s = snap_regions_scan(b, 8 * pg, &t6);
    pid_t c6 = fork();
    if (c6 == 0) { volatile uint8_t v = w[2 * pg]; _exit(v == 0 ? 0 : 3); }
    int st6 = 0; waitpid(c6, &st6, 0);
    k = snap_regions_diff(t, n, m, 4, &bytes);
    ck("⑥ 按表重开 2 页：第 2–3 页回 rw-、读第 2 页不崩且为 0、再对账 0 段", n6 == 2 && sk == 0 && fl == 0 && n6s == 2 && t6[0].lo == b + 2 * pg && t6[0].hi == b + 4 * pg
        && t6[0].prot == (VM_PROT_READ | VM_PROT_WRITE) && WIFEXITED(st6) && WEXITSTATUS(st6) == 0 && k == 0);
    free(t6);

    mprotect(w + 5 * pg, pg, PROT_NONE); g_tracked = b + 5 * pg;
    uint64_t n7 = snap_regions_reopen(t, n, pg, tracked, &sk, &fl);
    pid_t c7 = fork();
    if (c7 == 0) { volatile uint8_t v = w[5 * pg]; (void)v; _exit(0); }
    int st7 = 0; waitpid(c7, &st7, 0);
    ck("⑦ 反例：写跟踪管着的第 5 页跳过 1 页、仍不可访问（读被信号杀）", n7 == 0 && sk == 1 && fl == 0 && WIFSIGNALED(st7));
    mprotect(w + 5 * pg, pg, PROT_READ); g_tracked = 0;

    munmap(w + 2 * pg, pg);
    uint64_t n8 = snap_regions_reopen(t, n, pg, NULL, &sk, &fl);
    ck("⑧ 空洞补零页：重开 1 页、第 2 页可读且为 0", n8 == 1 && fl == 0 && w[2 * pg] == 0);

    free(t); munmap(w, 8 * pg);
    printf(bad ? "🔴 t_snap_regions 有不通\n" : "✓ t_snap_regions 全通\n");
    return bad;
}
