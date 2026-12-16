// 即时存档清单「完整」标记（runtime/src/snapshot.c man_done / snap_complete，12-11）：0.8.0 起快照贴图改 LZ4，0.7.x 解不开、读了会画面花 / 黑。
// 新快照把完整标记写成新键，旧版只认旧键「完整」、看不到新键 = 没有可用快照；本版两键都认。期望按设计手写：
//   ① 新写的清单：旧版判法（照 0.7.4 s2a_snap_exists 手写：清单里「完整」= 1）判不出；本版 snap_complete 判得出
//   ② 旧版写的清单（「完整\t1」）：本版照读
//   ③ 新写但存档中途失败（man_done(f, 0)）：两边都判不出
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "snap_done_ext.c"

static int fails;
#define CHECK(c, ...) do { int _ok = (c); printf("%s ", _ok ? "  ✓" : "  ✗"); printf(__VA_ARGS__); printf("\n"); if (!_ok) fails++; } while (0)

static void write_manifest(const char *dir, const char *head, int done_new, int ok) {
    char p[2048]; snprintf(p, sizeof p, "%s/manifest.tsv", dir); FILE *f = fopen(p, "w");
    fputs(head, f);
    if (done_new) man_done(f, ok); else fprintf(f, "完整\t%d\n", ok);
    fclose(f);
}
static int old_exists(const char *dir) {   // 0.7.4 s2a_snap_exists 的判法（手写，不调被测实现）：清单在、且「完整」= 1
    char p[2048], line[1024]; snprintf(p, sizeof p, "%s/manifest.tsv", dir); FILE *f = fopen(p, "r"); if (!f) return 0;
    int ok = 0; while (fgets(line, sizeof line, f)) if (!strncmp(line, "完整\t", strlen("完整\t"))) { ok = !strcmp(line + strlen("完整\t"), "1\n"); break; }
    fclose(f); return ok;
}

int main(void) {
    char tmpl[] = "/tmp/t_snap_done.XXXXXX"; char *d = mkdtemp(tmpl); if (!d) { perror("mkdtemp"); return 1; }
    const char *head = "构建号\tv0.8.0-test\n程序号\t0100000000010000\n内存段\t3\n";
    write_manifest(d, head, 1, 1);
    CHECK(!old_exists(d), "① 新写的清单：旧版判法判不出（看不到新键 = 没有可用快照，不读、不花）");
    CHECK(snap_complete(d), "① 新写的清单：本版判得出");
    write_manifest(d, head, 0, 1);
    CHECK(old_exists(d) && snap_complete(d), "② 旧版写的清单（「完整\\t1」）：旧版判得出、本版照读");
    write_manifest(d, head, 1, 0);
    CHECK(!old_exists(d) && !snap_complete(d), "③ 新写、存档中途失败（标记 0）：两边都判不出");
    char p[2048]; snprintf(p, sizeof p, "%s/manifest.tsv", d); unlink(p); rmdir(d);
    printf("%s t_snap_done：%d 处不符\n", fails ? "✗" : "✓", fails);
    return fails ? 1 : 0;
}
