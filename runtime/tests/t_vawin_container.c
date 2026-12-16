// t_vawin_container：多款容器构造期窗口需求（vawin.c s2a_window_container_need，启动器线 11-07）——宿主自己对 <App>/Games/ 下每一款按单款同一个 need_dir 算、取最大，
//   不再读组装期写的窗口表。链生产同一份 svc_mem.c / loader.c / layout.c / programs.c（Mac 口径：非 FAR 补丁区长度取 <名>.patched.bin），另链 imgpack.c 测 iOS 用的只读偏移表。
//   期望全部按 runtime/src/layout.c 公式手算（与 tests/test_ship_ext.py ContainerTest 同一组夹具），不取被测输出：
//     模块 main：PATCH_OFF 0xC000 ≥ 0 → 跨度 = 圆整 16K(patched.bin 0xD000) = 0x10000 → 按 2 MB 取整 = 2 MB
//     A：类型 3、SystemResourceSize 0（堆模式）→ 32 GB + 2 MB = 32770 MB
//     B：类型 3、SystemResourceSize 0x1000（VAMM）→ 别名 63 GB + 2 MB + 栈 2 GB + 堆（应用池 0xCD500000 按 2 MB 向下 = 3284 MB）+ 共享余量 96 MB + 模块 2 MB = 69944 MB
//     D：同 B 但 ACID +0x300 处是 "ACID"（Switch 2，应用池 9 GiB = 9216 MB）→ 64512 + 2 + 2048 + 9216 + 96 + 2 = 75876 MB
//     C：类型 1（36 位）
//   ① 单款（子进程，构造函数按 argv[1] 走 need_dir）：A → 32770 MB、B → 69944 MB（单款口径不变）
//   ② 容器 {A, B} → 69944 MB；{A} → 32770 MB
//   ③ 容器 {B, D} → 75876 MB，算完应用池放回 0xCD500000；之后容器 {B} 仍 69944 MB（D 的 9 GiB 池没带进别款）
//   ④ 容器 {A, C}（类型 3 与 1 混装）→ 0，日志「地址空间类型不一致……构造期按占位占」；空 Games/ → 0，红行「下没有游戏」；某款缺 main.npdm → 0
//   ⑤ 只读偏移表 s2a_imgpack_index：embed.py 出的包里 main 的 x1 块长 0x4000（[0xC000, 0x10000)，同 test_ship_ext EmbedExtTest 手算）；包不在 → S2A_IMG_ENOFILE
#include "../src/native.h"
#include "../src/imgpack.h"
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
extern char **environ;
uint64_t s2a_window_container_need(const char *bundle, const char *home);   // vawin.c
static char g_home[1300];   // 传给被测函数的 HOME（程序包根在它下面）：缺省是临时目录里的空家目录，不碰本机真实的 ~/Library
static int bad;
static int g_gc_reapply;   // GC 档位重选（gclimit.c）的桩：vawin.c 按名取（dlsym），这里计每次占下窗口后调了几次
__attribute__((visibility("default"), used)) void s2a_gc_limit_reapply(void) { g_gc_reapply++; }
static void ck(int ok, const char *what) { printf("%s %s\n", ok ? "✓" : "✗", what); if (!ok) bad++; }
static void put(const char *path, const void *b, size_t n) { FILE *f = fopen(path, "wb"); if (!f) { perror(path); exit(1); } fwrite(b, 1, n, f); fclose(f); }
// 一款：<dir>/main.npdm（类型 / 系统资源 / 是否 Switch 2）+ main 模块（fixups 表头 + patched.bin 0xD000 字节）
static void game(const char *dir, int as_type, uint32_t sysres, int ounce) {
    mkdir(dir, 0755); char p[1200];
    uint8_t m[0x500] = {0}; memcpy(m, "META", 4); m[0x0C] = (uint8_t)(as_type << 1);
    memcpy(m + 0x14, &sysres, 4); uint32_t stk = 0x100000, aci = 0x80, acid = ounce ? 0x100 : 0; memcpy(m + 0x1C, &stk, 4); memcpy(m + 0x70, &aci, 4); memcpy(m + 0x78, &acid, 4);
    memcpy(m + 0x80, "ACI0", 4); if (ounce) memcpy(m + 0x100 + 0x300, "ACID", 4);
    snprintf(p, sizeof p, "%s/main.npdm", dir); put(p, m, sizeof m);
    static uint8_t blob[0xD000]; for (size_t i = 0; i < sizeof blob; i++) blob[i] = (uint8_t)(i * 7);
    snprintf(p, sizeof p, "%s/main.patched.bin", dir); put(p, blob, sizeof blob);
    const char *fx = "# TEXT_END 0x5000\n# PATCH_OFF 0xc000\n# KEY_PAGE_OFF 0x8000\n# KEY_PAGE_SIZE 0x4000\n";
    snprintf(p, sizeof p, "%s/main.fixups.tsv", dir); put(p, fx, strlen(fx));
}
static void bundle(const char *b, const char *const *gids, const int *kind, int n) {   // kind：0 = A、1 = B、2 = C、3 = D、4 = 缺 main.npdm
    char p[1200]; mkdir(b, 0755); snprintf(p, sizeof p, "%s/Games", b); mkdir(p, 0755);
    for (int i = 0; i < n; i++) {
        snprintf(p, sizeof p, "%s/Games/%s", b, gids[i]);
        if (kind[i] == 0) game(p, 3, 0, 0); else if (kind[i] == 1) game(p, 3, 0x1000, 0); else if (kind[i] == 2) game(p, 1, 0, 0); else if (kind[i] == 3) game(p, 3, 0x1000, 1);
        else { game(p, 3, 0, 0); char q[1300]; snprintf(q, sizeof q, "%s/main.npdm", p); unlink(q); }
    }
}
static char g_log[16384];
static uint64_t ctr(const char *b, const char *tmp) {   // 调被测函数，期间 stderr（LOG）进文件，读回 g_log
    char lp[1200]; snprintf(lp, sizeof lp, "%s/ctr.log", tmp);
    fflush(stderr); int keep = dup(2), fd = open(lp, O_WRONLY | O_CREAT | O_TRUNC, 0644); dup2(fd, 2); close(fd);
    uint64_t r = s2a_window_container_need(b, g_home);
    fflush(stderr); dup2(keep, 2); close(keep);
    FILE *f = fopen(lp, "r"); size_t k = f ? fread(g_log, 1, sizeof g_log - 1, f) : 0; if (f) fclose(f); g_log[k] = 0;
    return r >> 20;
}
static unsigned long long single(const char *self, const char *dir) {   // 子进程：构造函数按 argv[1] = dir 算（单款路径），回 s2a_window_need 的跨度（MB）
    char out[1200]; snprintf(out, sizeof out, "%s/need.txt", dir);
    posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    char *av[] = {(char *)self, (char *)dir, "child", NULL}; pid_t p; int st = -1;
    if (posix_spawn(&p, self, &fa, NULL, av, environ) || waitpid(p, &st, 0) != p) st = -1;
    posix_spawn_file_actions_destroy(&fa);
    FILE *f = fopen(out, "r"); unsigned long long v = 0; if (!f || fscanf(f, "%llu", &v) != 1) v = 0; if (f) fclose(f);
    return v;
}
// ⑥ 解包专用局（S2A_PACK_APPLY_ONLY=1）构造期不占窗口（解包局用不到客体内存；11-07「匿名窗口拖慢解包」的归因已证否，见 vawin.c）：子进程带 / 不带这个变量各起一次，
//   读 s2a_window_ok 与窗口长度。期望：带 → 0 / 0；不带（对照）→ 窗口照占（1、长度 > 0）
static int g_child_gc;   // 子进程里 GC 档位重选被调的次数
static int winok(const char *self, const char *dir, int apply_only, unsigned long long *size_mb) {
    char out[1200]; snprintf(out, sizeof out, "%s/winok.txt", dir);
    posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    if (apply_only) setenv("S2A_PACK_APPLY_ONLY", "1", 1); else unsetenv("S2A_PACK_APPLY_ONLY");
    char *av[] = {(char *)self, (char *)dir, "winok", NULL}; pid_t p; int st = -1;
    if (posix_spawn(&p, self, &fa, NULL, av, environ) || waitpid(p, &st, 0) != p) st = -1;
    posix_spawn_file_actions_destroy(&fa); unsetenv("S2A_PACK_APPLY_ONLY");
    FILE *f = fopen(out, "r"); int ok = -1; *size_mb = 0; g_child_gc = -1; if (!f || fscanf(f, "%d %llu %d", &ok, size_mb, &g_child_gc) != 3) ok = -1; if (f) fclose(f);
    return ok;
}
int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[2], "winok")) { uint64_t base, size; s2a_window_get(&base, &size); printf("%d %llu %d\n", s2a_window_ok(), (unsigned long long)(size >> 20), g_gc_reapply); return 0; }
    if (argc == 3 && !strcmp(argv[2], "late")) { dup2(1, 2); int s2a_window_reserve_late(void); s2a_window_reserve_late(); return 0; }   // ⑩ 子进程：stderr（LOG）并进 stdout
    if (argc == 3 && !strcmp(argv[2], "child")) { uint64_t nd, fit; s2a_window_need(&nd, &fit); printf("%llu\n", (unsigned long long)(nd >> 20)); return 0; }
    unsetenv("S2A_WIN_NEED_MB"); unsetenv("S2A_VAWIN_NORESERVE"); unsetenv("S2A_VA_CAP_MB"); unsetenv("S2A_VA_IOS26");
    char tmp[] = "/tmp/t_vawin_container.XXXXXX"; if (!mkdtemp(tmp)) { printf("✗ mkdtemp\n"); return 1; }
    char b[1200], p[1300];
    snprintf(g_home, sizeof g_home, "%s/nohome", tmp); mkdir(g_home, 0755);
    const char *A = "0100000000010000", *B = "0100000000020000", *C = "0100000000030000", *D = "0100000000040000";
    // ① 单款
    snprintf(b, sizeof b, "%s/s", tmp); bundle(b, (const char *[]){A, B}, (const int[]){0, 1}, 2);
    snprintf(p, sizeof p, "%s/Games/%s", b, A); unsigned long long sa = single(argv[0], p);
    snprintf(p, sizeof p, "%s/Games/%s", b, B); unsigned long long sb = single(argv[0], p);
    printf("  单款 A %llu MB、B %llu MB\n", sa, sb);
    ck(sa == 32770 && sb == 69944, "① 单款（构造函数按模块目录）：A 32770 MB、B 69944 MB，口径不变");
    // ⑥
    { unsigned long long sz_on = 0, sz_off = 0; snprintf(p, sizeof p, "%s/Games/%s", b, A);
      int on = winok(argv[0], p, 1, &sz_on), off = winok(argv[0], p, 0, &sz_off);
      printf("  解包专用局 窗口 %d / %llu MB；对照 %d / %llu MB\n", on, sz_on, off, sz_off);
      int gc_off = g_child_gc;
      ck(on == 0 && sz_on == 0 && off == 1 && sz_off > 0, "⑥ 解包专用局（S2A_PACK_APPLY_ONLY=1）构造期不占窗口；不带时照占（对照）");
      // ⑨ 占下窗口后按占完的低区重选 GC 档位（诊断#f1e327：多款容器起宿主前补占窗口，档位仍是按整块空洞选的 10 GB 总上限档，.NET 初始化失败）：
      //   补占 / 重占（s2a_window_reserve_late）与构造期走同一个占窗口函数，这里核那个函数占成功后调了 1 次重选
      ck(gc_off == 1, "⑨ 占下窗口后调一次 GC 档位重选（补占 / 重占走同一处）"); }
    // ⑩ 起宿主前低区全列（诊断#a1d15f：游戏库阶段吃掉的低区，崩溃时与「C# 初始化后」的全列都拆不出）：子进程按单款 A 起（构造期占窗口），
    //   调 s2a_window_reserve_late。期望：打出「低区全列 [起宿主前]」开头行与「完」行（文件映射合计只在有 ≥1 MB 文件块时才打，不作判据）
    { snprintf(p, sizeof p, "%s/Games/%s", b, A); char out[1300]; snprintf(out, sizeof out, "%s/late.txt", tmp);
      posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa); posix_spawn_file_actions_addopen(&fa, 1, out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
      char *av[] = {argv[0], p, "late", NULL}; pid_t pid; int st = -1;
      if (posix_spawn(&pid, argv[0], &fa, NULL, av, environ) || waitpid(pid, &st, 0) != pid) st = -1;
      posix_spawn_file_actions_destroy(&fa);
      static char lg[1 << 20]; FILE *f = fopen(out, "r"); size_t k = f ? fread(lg, 1, sizeof lg - 1, f) : 0; if (f) fclose(f); lg[k] = 0;
      const char *h = strstr(lg, "低区全列 [起宿主前]："), *e = strstr(lg, "低区全列 [起宿主前] 完：");
      ck(WIFEXITED(st) && WEXITSTATUS(st) == 0, "⑩ 子进程正常退出");
      ck(h && e && h < e, "⑩ 起宿主前打低区全列（开头行与「完」行都在）"); }
    // ②
    uint64_t pool0 = s2a_app_pool(), r;
    snprintf(b, sizeof b, "%s/ab", tmp); bundle(b, (const char *[]){A, B}, (const int[]){0, 1}, 2);
    r = ctr(b, tmp); printf("  容器 {A, B} %llu MB\n", (unsigned long long)r);
    ck(r == 69944 && strstr(g_log, "2 款取最大 69944 MB"), "② 容器 {A, B}：取最大 69944 MB");
    snprintf(b, sizeof b, "%s/a", tmp); bundle(b, (const char *[]){A}, (const int[]){0}, 1);
    ck(ctr(b, tmp) == 32770, "② 容器 {A}：32770 MB");
    // ③
    snprintf(b, sizeof b, "%s/bd", tmp); bundle(b, (const char *[]){B, D}, (const int[]){1, 3}, 2);
    r = ctr(b, tmp); printf("  容器 {B, D} %llu MB，算完应用池 %#llx（算前 %#llx）\n", (unsigned long long)r, (unsigned long long)s2a_app_pool(), (unsigned long long)pool0);
    ck(r == 75876, "③ 容器 {B, D（Switch 2）}：75876 MB");
    ck(pool0 == 0xCD500000ull && s2a_app_pool() == pool0, "③ 算完应用池放回 0xCD500000（D 的 9 GiB 不留下）");
    { uint64_t s2a_window_container_pool(void); ck(s2a_window_container_pool() == 9216ull << 20, "③ 文件后备按包内最大的池判：{B, D} 记 9 GiB（#103）"); }
    snprintf(b, sizeof b, "%s/b", tmp); bundle(b, (const char *[]){B}, (const int[]){1}, 1);
    ck(ctr(b, tmp) == 69944, "③ 之后容器 {B}：仍 69944 MB");
    // ④
    snprintf(b, sizeof b, "%s/ac", tmp); bundle(b, (const char *[]){A, C}, (const int[]){0, 2}, 2);
    r = ctr(b, tmp);
    ck(r == 0 && strstr(g_log, "地址空间类型不一致") && strstr(g_log, "类型 3") && strstr(g_log, "类型 1") && strstr(g_log, "构造期按占位占") && !strstr(g_log, "【红】"),
       "④ 容器 {A 类型 3, C 类型 1}：0、日志「地址空间类型不一致」列出两款类型、说按占位占（不再是红行「不占窗口」）");
    if (bad) printf("  日志：%s\n", g_log);
    // ⑦ 学到的跨度在各款自己的文档根下（选游戏后 S2A_DOCS = Documents/games/<游戏号>，心跳写在那里）：构造期（S2A_DOCS 没设）要能读到。
    //   11-13 0400486024DEC000：原先按 Documents/wire/... 读、永远读不到，多款容器窗口下方一直只留 3 GB。期望按写进去的值手写
    { uint64_t s2a_window_span_learned(void); char home[1300], f[1500], *oh = getenv("HOME") ? strdup(getenv("HOME")) : NULL; unsetenv("S2A_DOCS");
      snprintf(home, sizeof home, "%s/home", tmp); mkdir(home, 0755); setenv("HOME", home, 1); snprintf(g_home, sizeof g_home, "%s", home);
      snprintf(f, sizeof f, "%s/Documents", home); mkdir(f, 0755); snprintf(f, sizeof f, "%s/Documents/games", home); mkdir(f, 0755);
      snprintf(f, sizeof f, "%s/Documents/games/%s", home, B); mkdir(f, 0755); snprintf(f, sizeof f, "%s/Documents/games/%s/wire", home, B); mkdir(f, 0755);
      snprintf(f, sizeof f, "%s/Documents/games/%s/wire/%s", home, B, B); mkdir(f, 0755);
      snprintf(f, sizeof f, "%s/Documents/games/%s/wire/%s/span_peak2", home, B, B); put(f, "18446744073\n", 12);
      snprintf(b, sizeof b, "%s/b", tmp); ctr(b, tmp);
      ck(s2a_window_span_learned() == 18446744073ull, "⑦ 容器 {B}：读到 Documents/games/B/wire/B/span_peak2 里的跨度 18446744073");
      snprintf(b, sizeof b, "%s/ab", tmp); ctr(b, tmp);
      { uint64_t s2a_span_seed(uint64_t); uint64_t sa = s2a_span_seed(strtoull(A, NULL, 16)), want = sa ? (sa > 18446744073ull ? sa : 18446744073ull) : 0;
        ck(s2a_window_span_learned() == want, "⑦ 容器 {A, B}：A 本机没记录 → 有种子表值就按它与 B 的 18446744073 取大，没有就整容器跨度不知道 = 0（11-21 前拿 A 的布局需求 32770 MB 顶）"); }
      snprintf(f, sizeof f, "%s/Documents/wire", home); mkdir(f, 0755); snprintf(f, sizeof f, "%s/Documents/wire/%s", home, A); mkdir(f, 0755);
      snprintf(f, sizeof f, "%s/Documents/wire/%s/span_peak2", home, A); put(f, "549755813887\n", 13);   // 512 GB：比种子表任何一款都大（829a4d0f9 起占位号 A 进了种子表，31296 MB），取大后只能是它 = 旧位置确实被读到
      ctr(b, tmp);
      ck(s2a_window_span_learned() == 549755813887ull, "⑦ A 只有旧位置（单款包时代）的记录 549755813887 也认：{A, B} 取最大 549755813887（与种子表内容无关）");
      if (oh) { setenv("HOME", oh, 1); free(oh); } snprintf(g_home, sizeof g_home, "%s/nohome", tmp); }
    // ⑧ 通用壳：程序只在程序包里（<家目录>/Library/Application Support/S2Arm/games/<号>/program/：catalogue.json + Games/<号>/ + 镜像包），App 包里没有这款。
    //   构造期要把它算进来，且同一款两边都有时取程序包那份（与起局 s2a_launch_ctx_resolve_game 同一取法）。期望按 ① 的手算：D 75876、B 69944、A 32770
    { char h8[1300], pg[1600], f[1800]; snprintf(h8, sizeof h8, "%s/h8", tmp); mkdir(h8, 0755);
      snprintf(f, sizeof f, "%s/Documents", h8); mkdir(f, 0755);
      const char *segs[] = {"Library", "Library/Application Support", "Library/Application Support/S2Arm", "Library/Application Support/S2Arm/games"};
      for (int i = 0; i < 4; i++) { snprintf(f, sizeof f, "%s/%s", h8, segs[i]); mkdir(f, 0755); }
      const char *pg_ids[2] = {D, B}; const int pg_kind[2] = {3, 0};   // 程序包：D（Switch 2 型）、B（但按 A 型出：验「两边都有取程序包」）
      for (int i = 0; i < 2; i++) {
          snprintf(pg, sizeof pg, "%s/Library/Application Support/S2Arm/games/%s", h8, pg_ids[i]); mkdir(pg, 0755);
          snprintf(pg, sizeof pg, "%s/Library/Application Support/S2Arm/games/%s/program", h8, pg_ids[i]); mkdir(pg, 0755);
          snprintf(f, sizeof f, "%s/Games", pg); mkdir(f, 0755);
          snprintf(f, sizeof f, "%s/Games/%s", pg, pg_ids[i]);
          if (pg_kind[i] == 3) game(f, 3, 0x1000, 1); else game(f, 3, 0, 0);
          snprintf(f, sizeof f, "%s/S2AImages-%s.dylib", pg, pg_ids[i]); put(f, "x", 1);
          char cj[400]; snprintf(cj, sizeof cj, "{\"title_id\":\"%s\",\"host_abi\":1,\"image\":\"S2AImages-%s.dylib\"}\n", pg_ids[i], pg_ids[i]);
          snprintf(f, sizeof f, "%s/catalogue.json", pg); put(f, cj, strlen(cj)); }
      snprintf(g_home, sizeof g_home, "%s", h8);
      snprintf(b, sizeof b, "%s/a", tmp); r = ctr(b, tmp);   // App 包只有 A；程序包有 D、B(A 型)
      printf("  容器 App{A} + 程序包{D, B} %llu MB\n", (unsigned long long)r);
      ck(r == 75876 && strstr(g_log, "3 款取最大 75876 MB") && strstr(g_log, D), "⑧ 只在程序包里的款构造期也算：App{A} + 程序包{D, B} → 3 款取最大 75876 MB");
      snprintf(b, sizeof b, "%s/b", tmp); r = ctr(b, tmp);   // App 包 B（69944）+ 程序包 B（按 A 型 32770）+ 程序包 D
      ck(r == 75876 && strstr(g_log, "2 款取最大"), "⑧ 同一款 App 包和程序包都有只算一次（{B, D} 2 款）");
      { char gb[1600]; snprintf(gb, sizeof gb, "%s/Library/Application Support/S2Arm/games/%s/program/catalogue.json", h8, D); unlink(gb); }   // 去掉 D 的程序包 → 只剩 B
      r = ctr(b, tmp); char want[200]; snprintf(want, sizeof want, "多款容器 %s 要 32770 MB", B);
      ck(r == 32770 && strstr(g_log, want), "⑧ 两边都有时取程序包那份：App 包里 B 是 69944 MB 型，程序包里 B 是 32770 MB 型 → 32770");
      snprintf(b, sizeof b, "%s/nogames", tmp); mkdir(b, 0755); r = ctr(b, tmp);
      ck(r == 32770 && !strstr(g_log, "读不了"), "⑧ App 包里没有 Games/ 目录（程序全挪出 App）也不报红，按程序包里的 B 算 32770 MB");
      snprintf(g_home, sizeof g_home, "%s/nohome", tmp); }
    snprintf(b, sizeof b, "%s/empty", tmp); bundle(b, NULL, NULL, 0);
    ck(ctr(b, tmp) == 0 && strstr(g_log, "下没有游戏"), "④ 空 Games/：0、红行「下没有游戏」");
    snprintf(b, sizeof b, "%s/miss", tmp); bundle(b, (const char *[]){A, B}, (const int[]){0, 4}, 2);
    // 通用壳（11-17）：程序没推到这台的款（App 包里没有 main.npdm、也没有程序包）构造期跳过、不拖累别的款：{A, B 缺 main.npdm} → 按 A 32770 MB；
    //   全部款都没程序 → 0、红行「下没有游戏」。改前：整个容器 0、红行「读不到 main.npdm」
    ck(ctr(b, tmp) == 32770 && strstr(g_log, "程序不在这台") && strstr(g_log, "1 款取最大 32770 MB"), "④ 某款缺 main.npdm（程序没推到）：跳过它，按其余款 32770 MB，黄行「程序不在这台」");
    snprintf(b, sizeof b, "%s/missall", tmp); bundle(b, (const char *[]){B}, (const int[]){4}, 1);
    ck(ctr(b, tmp) == 0 && strstr(g_log, "下没有游戏"), "④ 唯一一款也缺 main.npdm：0、红行「下没有游戏」");
    // ⑩ 空容器的占位窗口（#1903 D-D2YQ：导入后第一局起宿主前才补占，地址空间已碎，窗口 31744 MB、远端缺页 4488 万次）。期望手写：
    //   占位需求 = 76 GiB（比最大的标准布局 D 75876 MB 还大 → 走「按需：占最大一块」）；有游戏 / 有别的错（非空）时不占位
    { uint64_t s2a_window_need_or_placeholder(uint64_t, int); int s2a_window_late_keep(uint64_t, int, uint64_t, uint64_t);
      ck(s2a_window_need_or_placeholder(0, 1) == 76ull << 30 && (76ull << 30) > (75876ull << 20), "⑩ 空容器占位需求 76 GiB，比最大的标准布局 75876 MB 大");
      ck(s2a_window_need_or_placeholder(0, 0) == 0 && s2a_window_need_or_placeholder(69944ull << 20, 1) == 69944ull << 20, "⑩ 有错（非空）回 0、有需求照原值，不占位");
      // 起宿主前核占位窗口：真实需求 0 → 留着；36 位款（类型 1）→ 重占；类型 3、按本款宿主该留的 ≥ 现在留的 → 留着；该留的更少（小内存 iPad 本可多给窗口）→ 重占
      ck(s2a_window_late_keep(0, -1, 3ull << 30, 3ull << 30) == 1, "⑩ 起宿主前仍没有可算的款：占位窗口留着");
      ck(s2a_window_late_keep(69944ull << 20, 1, 3ull << 30, 3ull << 30) == 0, "⑩ 导入的是 36 位款：放掉重占");
      ck(s2a_window_late_keep(69944ull << 20, 3, 3ull << 30, 3ull << 30) == 1, "⑩ 类型 3、宿主该留的与现在留的一样：留着");
      ck(s2a_window_late_keep(69944ull << 20, 3, 3ull << 30, 9ull << 30) == 0, "⑩ 类型 3、宿主该留的比现在多：放掉重占（12-15 前判留着）");
      // 12-15 一款 Switch 2 大型 3D 游戏（池 9 GiB）iPhone 实机多款容器：容器里有一款没学到跨度，构造期整容器按不知道、宿主段留下限 6144 MB；
      //   选中这款后按本款学到的跨度 13254 MB、应用池 9216 MB 该留 46080 MB。期望手算：窗口 = ceil(13254 × 1.25 + 2048, 1 GiB) = 19 GiB，
      //   2^39 以下最大一块 64 GiB − 19 GiB = 45 GiB = 46080 MB；按池 64 − ceil(9 GiB + 512 MB) = 54 GiB 比它大，取 45 GiB。留 6144 ≠ 46080 → 重占
      { uint64_t s2a_window_host_below_for_pool(uint64_t, uint64_t, uint64_t);
        uint64_t real = s2a_window_host_below_for_pool(64ull << 30, 13254ull << 20, 9ull << 30);
        char m[160]; snprintf(m, sizeof m, "⑩ 这款按本款学到的跨度 + 应用池该留 46080 MB：实 %llu MB", (unsigned long long)(real >> 20)); ck(real == 46080ull << 20, m);
        ck(s2a_window_late_keep(32830ull << 20, 3, 6144ull << 20, real) == 0, "⑩ 多款容器占位留 6144 MB、这款该留 46080 MB：放掉重占"); }
      ck(s2a_window_late_keep(3285ull << 20, 3, 3ull << 30, 2ull << 30) == 0, "⑩ 按本款应用池宿主该少留（小内存 iPad 窗口本可更大）：放掉重占"); }
    // ⑫ 非空容器构造期也占位（映射重叠 D-6ZMK 等：容器里原有小款、后导入大款）。按 iPhone 实机钩子局读数建模，空洞 [0x7000000000, 0x8000000000) 64 GB、
    //   小款 A 32770 MB、大款 B 69944 MB，界面期 GC 一次保留 10 GB、落空洞里窗口外地址最低放得下的地方（实机落点紧贴构造期窗口末）。
    //   占不占位由生产 s2a_window_ctr_placeholder 定，起宿主前留不留由生产 s2a_window_late_keep 定；其余按 vawin_reserve 两条路：
    //   占位（按需）窗口 = [空洞起点 + 宿主段, 空洞顶)；不占位（放得下）= [空洞起点, + 跨度 + 尾部 2 GB)；重占成乙 = 剩下最大一段、窗口顶到那段顶。
    //   判：起宿主前别名区伸出段 [窗口末, + B) 与那 10 GB 不交叠。负对照：占位判定改回只认空容器 → 交叠、判红
    { int s2a_window_ctr_placeholder(int, int, uint64_t, int, int); int s2a_window_late_keep(uint64_t, int, uint64_t, uint64_t); uint64_t s2a_window_host_below_for_pool(uint64_t, uint64_t, uint64_t);
      const uint64_t G = 1ull << 30, H0 = 0x7000000000ull, H1 = 0x8000000000ull, sA = 32770ull << 20, sB = 69944ull << 20, ui = 10 * G, TL = 2 * G;
      ck(s2a_window_ctr_placeholder(1, 1, 0, -1, 0) == 1 && s2a_window_ctr_placeholder(1, 0, sA, 1, 0) == 0 && s2a_window_ctr_placeholder(0, 0, sA, 3, 0) == 0 && s2a_window_ctr_placeholder(1, 0, 0, 3, 0) == 0,
         "⑫ 空容器照旧占位；36 位款、单款、算不出需求不占位");
      // 36 位与 39 位混装（vawin.c CTR_AST_MIXED = -2，构造期需求 0）：占位；读不到 NPDM 的坏款（-1）照旧不占。负对照：判据不认混装 → 第一项红
      ck(s2a_window_ctr_placeholder(1, 0, 0, -2, 0) == 1 && s2a_window_ctr_placeholder(1, 0, 0, -1, 0) == 0, "⑫ 混装容器（类型 3 + 类型 1）构造期占位；读不到 NPDM 照旧不占");
      { uint64_t bl = s2a_window_host_below_for_pool(H1 - H0, 0, 0);
        ck(s2a_window_late_keep(sB, 3, bl, bl) == 1 && s2a_window_late_keep(sB, 1, bl, bl) == 0, "⑫ 混装容器起宿主前：选 39 位款占位窗口留着，选 36 位款放掉当场按那款重占"); }
      // 起宿主前放掉重占（late = 1）：不论哪种容器都不再占位，按选中的款真实需求占。负对照：去掉 late 判 → 这项红
      ck(s2a_window_ctr_placeholder(1, 0, sA, 3, 1) == 0 && s2a_window_ctr_placeholder(1, 1, 0, -1, 1) == 0 && s2a_window_ctr_placeholder(1, 0, 0, -2, 1) == 0,
         "⑫ 起宿主前重占不再占位（全 39 位 / 空容器 / 混装）");
      // 恢复局（D-XJC2 等 5 份）：按快照原址占的窗口 32834 MB 正是本款整个标准布局；需求按真实值时不围窗口之上，按占位 76 GiB 时把窗口之上 29.6 GB 全围掉
      { int s2a_window_prefence_range(uint64_t, uint64_t, uint64_t, uint64_t, int, uint64_t *, uint64_t *); uint64_t lo, hi;
        const uint64_t wb = 0x70c0000000ull, ws = 32834ull << 20;
        ck(s2a_window_prefence_range(wb, ws, ws, H1, 0, &lo, &hi) == 0 && s2a_window_prefence_range(wb, ws, 76ull << 30, H1, 0, &lo, &hi) == 1 && lo == wb + ws && hi == H1,
           "⑫ 恢复局窗口整块放得下：按真实需求不围窗口之上；按占位需求会把窗口末到 2^39 整段（约 28.9 GB）围掉（D-XJC2 的错）"); }
      int ph = s2a_window_ctr_placeholder(1, 0, sA, 3, 0);
      uint64_t fit = H1 - H0, below = s2a_window_host_below_for_pool(fit, 0, 0), w0 = ph ? H0 + below : H0, w1 = ph ? H1 : H0 + sA + TL;
      uint64_t u0 = w0 - H0 >= ui ? H0 : H1 - w1 >= ui ? w1 : 0;   // 界面期 10 GB：窗口外地址最低放得下的一段（都放不下 = 落空洞外）
      uint64_t e;
      if (ph && s2a_window_late_keep(sB, 3, below, below)) e = w1;   // 起宿主前占位窗口留着
      else { uint64_t a1 = u0 ? u0 : H1, b0 = u0 ? u0 + ui : H1; e = a1 - H0 >= H1 - b0 ? a1 : H1; }   // 放掉、在剩下最大一段里重占，窗口顶到那段顶
      int clash = u0 && e < H1 && e < u0 + ui && u0 < e + sB;
      char m[300]; snprintf(m, sizeof m, "⑫ 非空容器后导入大款：起宿主前伸出段与界面期 10 GB 保留不交叠（占位 %d、宿主段 %llu MB、10 GB 落在 %#llx、重占后窗口末 %#llx）",
                             ph, (unsigned long long)(below >> 20), (unsigned long long)u0, (unsigned long long)e);
      ck(ph == 1 && !clash, m); }
    // ⑪ 「地址空间不够」弹不弹（#1903：静态认出 63 GB，实际跨度 42–43 GB，窗口 54272 MB，每次都弹）：学到的跨度在窗口内不弹；没学到 / 超出照旧弹
    { int s2a_addr_note_needed(uint64_t, uint64_t);
      ck(s2a_addr_note_needed(43322ull << 20, 54272ull << 20) == 0, "⑪ 学到 43322 MB、窗口 54272 MB：不弹");
      ck(s2a_addr_note_needed(0, 54272ull << 20) == 0, "⑪ 跨度不知道（本机没记录、种子表也没有）：不弹（11-21 前弹，错怪设备）");
      ck(s2a_addr_note_needed(60000ull << 20, 54272ull << 20) == 1, "⑪ 已知跨度 60000 MB 超出窗口 54272 MB：弹");
      ck(s2a_addr_note_needed(54272ull << 20, 54272ull << 20) == 0, "⑪ 学到的正好等于窗口：不弹（碰到的最高地址没出窗口）"); }
    // ⑤ 只读偏移表（iOS 上 s2a_loader_span_images 用它取各款 x1 块长）
    snprintf(b, sizeof b, "%s/img", tmp); mkdir(b, 0755); game(b, 3, 0, 0);
    snprintf(p, sizeof p, "python3 ios/embed.py '%s' '%s/S2AImages.dylib' main >/dev/null", b, b);
    int er = system(p);
    s2a_imgpack *pk = NULL; uint64_t off = 0, len = 0; char why[300] = "";
    snprintf(p, sizeof p, "%s/S2AImages.dylib", b);
    int rc = er ? -1 : s2a_imgpack_index(p, &pk, why, sizeof why);
    ck(rc == 0 && pk && s2a_imgpack_find(pk, "main", S2A_IMG_X1, &off, &len) && len == 0x4000, "⑤ s2a_imgpack_index：main 的 x1 块长 0x4000");
    if (rc) printf("  embed.py 返回 %d，index 返回 %d：%s\n", er, rc, why);
    s2a_imgpack_free(pk);
    snprintf(p, sizeof p, "%s/none.dylib", b);
    ck(s2a_imgpack_index(p, &pk, why, sizeof why) == S2A_IMG_ENOFILE && !pk, "⑤ 包不在：S2A_IMG_ENOFILE");
    snprintf(p, sizeof p, "rm -rf '%s'", tmp); if (system(p)) {}
    printf("%s t_vawin_container：%d 处不符\n", bad ? "✗" : "✓", bad);
    return bad != 0;
}
