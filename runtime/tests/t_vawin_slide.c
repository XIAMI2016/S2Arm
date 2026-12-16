// t_vawin_slide：选定游戏后收窄、这一款有远端段时窗口上移（12-14 D-2DTA：从尾部收出来的 26 GB 一直空占，宿主地址用光）。
//   摆法同 t_vawin_trimfar：本款跨度 30 GB，窗口 = 30 + 2 = 32 GB。期望手写：
//   ① 上移到 10 GB：窗口 = 原底 + 22 GB、大小 10 GB、顶不变；② 放出来的下半段宿主能用：带提示 mmap 到原底拿到原底；③ 窗口自己仍占着：提示映射到新底拿不到；
//   ④ 不是整 GB 的大小（9.5 GB）：底往下取整，窗口 10 GB，不小于要的；⑤ 窗口里已有放开的映射：不动，大小不变；⑥ 要得比现在还大：不动。
//   反证：s2a_window_slide_top 不 munmap → ② 红；去掉 window_untouched → ⑤ 红
#include "../src/native.h"
#include <sys/mman.h>
#define G (1ull << 30)
int s2a_window_slide_top(uint64_t);
__attribute__((constructor(100))) static void need(void) { setenv("S2A_WIN_NEED_MB", "30720", 1); setenv("S2A_IPHONE_VA", "0", 1); }
int main(void) {
    int bad = 0; uint64_t b, n, b2, n2; s2a_window_get(&b, &n);
    if (!s2a_window_ok() || n != 32 * G) { printf("✗ 窗口应占 32 GB，得 ok=%d %llu MB\n", s2a_window_ok(), (unsigned long long)(n >> 20)); return 1; }
    if (s2a_window_slide_top(33 * G)) { printf("✗ ⑥ 要得更大不该移\n"); bad++; }
    if (mprotect((void *)(b + 25 * G), 1u << 20, PROT_READ | PROT_WRITE)) { printf("✗ mprotect\n"); return 1; }
    int r = s2a_window_slide_top(10 * G); s2a_window_get(&b2, &n2);
    if (r || b2 != b || n2 != n) { printf("✗ ⑤ 窗口里已有放开的映射，不该移：回 %d %#llx +%llu MB\n", r, (unsigned long long)b2, (unsigned long long)(n2 >> 20)); bad++; }
    mprotect((void *)(b + 25 * G), 1u << 20, PROT_NONE);
    r = s2a_window_slide_top(19 * G / 2); s2a_window_get(&b2, &n2);
    if (!r || b2 != b + 22 * G || n2 != 10 * G) { printf("✗ ①④ 应移到原底 + 22 GB、10 GB：回 %d，得 +%llu MB、%llu MB\n", r, (unsigned long long)((b2 - b) >> 20), (unsigned long long)(n2 >> 20)); bad++; }
    void *m = mmap((void *)b, 1u << 20, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m != (void *)b) { printf("✗ ② 下半段应还给宿主，提示映射却落在 %p\n", m); bad++; }
    if (m != MAP_FAILED) munmap(m, 1u << 20);
    m = mmap((void *)(b + 22 * G), 1u << 20, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == (void *)(b + 22 * G)) { printf("✗ ③ 窗口自己应仍占着\n"); bad++; }
    if (m != MAP_FAILED) munmap(m, 1u << 20);
    printf("%s t_vawin_slide：6 条，%d 处不符\n", bad ? "✗" : "✓", bad); return bad != 0;
}
