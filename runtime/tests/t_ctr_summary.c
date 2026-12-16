// 容器摘要（runtime/src/ctr_summary.h）单测。期望值按建的文件手算：
//   Documents/a.bin 100 B（直接在类根下 → 归 Documents）、Documents/x/y/z/w/deep.bin 3 MB（第 5 层 → 归 Documents/x/y/z）、
//   Library/Caches/c1/big.bin 2 MB + Library/Caches/c1/s.bin 1 MB（归 Library/Caches/c1，共 3 MB）、
//   Library/Application Support/S2Arm/games/G1/p.bin 4 MB（第 4 层 → 归 Library/Application Support/S2Arm/games/G1）、tmp/t.bin 0 B、
//   Library/Preferences/p.plist 5 MB（不在四类里，不计）；符号链接 Documents/link → Library/Caches/c1/big.bin 记一个文件、0 字节以链接本身大小计
#include "../src/ctr_summary.h"
#include <unistd.h>

static int fails;
static void ck(int ok, const char *m) { printf("%s %s\n", ok ? "✓" : "✗", m); fails += !ok; }
static void mk(const char *home, const char *rel, size_t n) {
    char p[1024], c[1200]; snprintf(p, sizeof p, "%s/%s", home, rel);
    snprintf(c, sizeof c, "mkdir -p \"$(dirname '%s')\"", p); if (system(c)) exit(99);
    FILE *f = fopen(p, "wb"); if (!f) exit(99); for (size_t i = 0; i < n; i++) fputc('x', f); fclose(f);
}
int main(void) {
    char home[] = "/tmp/ctrsumXXXXXX"; if (!mkdtemp(home)) return 99;
    const size_t MB = 1048576;
    mk(home, "Documents/a.bin", 100); mk(home, "Documents/x/y/z/w/deep.bin", 3 * MB);
    mk(home, "Library/Caches/c1/big.bin", 2 * MB); mk(home, "Library/Caches/c1/s.bin", 1 * MB);
    mk(home, "Library/Application Support/S2Arm/games/G1/p.bin", 4 * MB); mk(home, "tmp/t.bin", 0);
    mk(home, "Library/Preferences/p.plist", 5 * MB);
    char l[1200], t[1200]; snprintf(l, sizeof l, "%s/Documents/link", home); snprintf(t, sizeof t, "%s/Library/Caches/c1/big.bin", home);
    if (symlink(t, l)) return 99;
    struct stat ls; lstat(l, &ls);
    s2a_ctr_sum s; ck(!s2a_ctr_summarize(home, &s), "走完");
    ck(s.files[0] == 3 && s.bytes[0] == 100 + 3 * MB + (uint64_t)ls.st_size, "Documents：3 个（含链接）、100 B + 3 MB + 链接本身");
    ck(s.files[1] == 1 && s.bytes[1] == 4 * MB, "Application Support：1 个 4 MB");
    ck(s.files[2] == 2 && s.bytes[2] == 3 * MB, "Caches：2 个 3 MB");
    ck(s.files[3] == 1 && s.bytes[3] == 0, "tmp：1 个 0 B");
    ck(s.ntop == 5, "前 5 个目录");
    ck(!strcmp(s.top[0].path, "Library/Application Support/S2Arm/games/G1") && s.top[0].bytes == 4 * MB, "第 1：Application Support/S2Arm/games/G1 4 MB");
    ck(!strcmp(s.top[1].path, "Documents/x/y/z") && s.top[1].bytes == 3 * MB, "第 2：Documents/x/y/z 3 MB（同字节按路径排）");
    ck(!strcmp(s.top[2].path, "Library/Caches/c1") && s.top[2].bytes == 3 * MB, "第 3：Library/Caches/c1 3 MB");
    ck(!strcmp(s.top[3].path, "Documents") && s.top[3].bytes == 100 + (uint64_t)ls.st_size, "第 4：Documents 根下的文件");
    ck(!strcmp(s.top[4].path, "tmp") && s.top[4].bytes == 0, "第 5：tmp 0 B");
    char line[1600]; s2a_ctr_line(&s, line, sizeof line); printf("  %s\n", line);
    ck(strstr(line, "Library/Caches 2 个 3.0 MB；") && strstr(line, "最大的目录 Library/Application Support/S2Arm/games/G1 4.0 MB，Documents/x/y/z 3.0 MB"), "一行文字");
    s2a_ctr_sum e; char nohome[1100]; snprintf(nohome, sizeof nohome, "%s/none", home);
    ck(!s2a_ctr_summarize(nohome, &e) && !e.files[0] && !e.ntop, "四类根都不在：全 0、不报错");
    char c[1100]; snprintf(c, sizeof c, "rm -rf '%s'", home); if (system(c)) printf("  （清理失败）\n");
    printf("%s t_ctr_summary（%d 处不符）\n", fails ? "✗" : "✓", fails);
    return fails != 0;
}
