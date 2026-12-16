// GC 上限自适应四档（runtime/src/gclimit.c）。期望按设计手算：总上限要低区最大一块 ≥ 10240 + 5120 MB，分堆 ≥ 2688 + 5120 MB（大两档给宿主留 5 GB，11-16 D-A9PE），按需档（384 / 256 / 64 MB）≥ 870 + 1024 MB，否则不设；
//   外部已设任何一个 GC 上限变量就不改。实测来源：Mac 动森 不设 / 总 2 GB / 分堆三档 C# 初始化后低区最大一块 30392 / 20152 / 27708 MB；巫师3 真机 1251 MB
#include "../src/native.h"
int s2a_gc_limit_scaled(uint64_t largest, uint64_t *soh, uint64_t *loh, uint64_t *poh);   // gclimit.c 缩放档（只单测用，不进 native.h：那是抽取阶段键）
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t g_largest;
void s2a_low_holes(uint64_t *total, uint64_t *largest) { *total = g_largest + (100ull << 20); *largest = g_largest; }
static uint64_t g_later;   // 快照落点护栏放掉后的最大一块（0 = 没有护栏，同 g_largest）
void s2a_low_holes_unguarded(uint64_t *largest) { *largest = g_later > g_largest ? g_later : g_largest; }

// 出包选档（12-08）：初始化回调里看到的那组变量
static int g_init_calls; static char g_init_total[32], g_init_soh[32], g_init_loh[32], g_init_poh[32], g_init_cons[32];
static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("✗ "); printf(__VA_ARGS__); printf("\n"); bad++; } } while (0)
static const char *const vars[] = {"DOTNET_GCHeapHardLimit", "DOTNET_GCHeapHardLimitPercent", "DOTNET_GCHeapHardLimitSOH", "DOTNET_GCHeapHardLimitLOH", "DOTNET_GCHeapHardLimitPOH"};
static void clear(void) { for (unsigned i = 0; i < 5; i++) unsetenv(vars[i]); }
static const char *ev(const char *n) { const char *v = getenv(n); return v ? v : "-"; }
static void init_probe(void) {
    g_init_calls++;
    snprintf(g_init_total, sizeof g_init_total, "%s", ev("DOTNET_GCHeapHardLimit"));
    snprintf(g_init_soh, sizeof g_init_soh, "%s", ev("DOTNET_GCHeapHardLimitSOH"));
    snprintf(g_init_loh, sizeof g_init_loh, "%s", ev("DOTNET_GCHeapHardLimitLOH"));
    snprintf(g_init_poh, sizeof g_init_poh, "%s", ev("DOTNET_GCHeapHardLimitPOH"));
    snprintf(g_init_cons, sizeof g_init_cons, "%s", ev("DOTNET_GCConserveMemory"));
}
void s2a_gc_limit_for_pack_reset(void);   // gclimit.c 只单测用：运行时初始化不可逆，生产里没有复位

int main(void) {
    const uint64_t MBy = 1ull << 20;
    struct { uint64_t mb; int want; const char *why; } p[] = {
        {30392, 1, "Mac 动森不设上限时的最大一块"}, {15360, 1, "总上限边界 10240 + 5120"}, {15359, 2, "差 1 MB 落分堆"},
        {11264, 2, "D-A9PE iPhone16,2 C# 初始化前最大一块（旧判据选总档、宿主只剩 2 GB）"},
        {7808, 2, "分堆边界 2688 + 5120"}, {7807, 3, "差 1 MB 落按需档"}, {3712, 3, "旧分堆边界 2688 + 1024 现落按需"}, {3072, 3, "异度3 / 时之笛真机低区最大一块"},
        {1894, 3, "按需边界 870 + 1024"}, {1893, 0, "差 1 MB 不设"}, {1251, 0, "巫师3 真机低区最大一块"}, {0, 0, "低区没有空洞"}};
    for (unsigned i = 0; i < sizeof p / sizeof *p; i++) {
        int got = s2a_gc_limit_pick(p[i].mb * MBy, p[i].mb * MBy);
        CHECK(got == p[i].want, "pick(%llu MB，%s)：应 %d，实 %d", (unsigned long long)p[i].mb, p[i].why, p[i].want, got);
    }
    // 两个数（12-04 D-8NEJ 组）：开局保留要放得进此刻最大一块，余量按护栏放掉后的算。期望按四档门槛手算
    struct { uint64_t now, later; int want; const char *why; } q[] = {
        {1407, 6144, 3, "D-8NEJ iPad13,4：护栏占 6144 MB 时 1407，870 放得下、放掉后 6144 ≥ 1894 → 按需（原判不设）"},
        {1316, 6144, 3, "D-52EP iPhone18,1：1316 / 6144 → 按需"},
        {869, 6144, 0, "此刻最大一块放不下开局保留 870 → 不设"},
        {870, 1893, 0, "放得下 870，但放掉后 1893 < 1894 → 不设"},
        {870, 1894, 3, "870 / 1894 两条边界都刚好 → 按需"},
        {2688, 7808, 2, "分堆两条边界都刚好 → 分堆"},
        {2687, 30000, 3, "放不下分堆保留 2688 → 按需"},
        {10240, 15360, 1, "总上限两条边界都刚好 → 总"},
        {10239, 30000, 2, "放不下总上限保留 10240 → 分堆"},
        {3072, 0, 3, "later 小于 now 按 now 算（异度3 3072）→ 按需"}};
    for (unsigned i = 0; i < sizeof q / sizeof *q; i++) {
        int got = s2a_gc_limit_pick(q[i].now * MBy, q[i].later * MBy);
        CHECK(got == q[i].want, "pick(此刻 %llu / 放掉后 %llu MB，%s)：应 %d，实 %d", (unsigned long long)q[i].now, (unsigned long long)q[i].later, q[i].why, q[i].want, got);
    }
    clear(); g_largest = 1407 * MBy; g_later = 6144 * MBy; s2a_gc_limit_apply(); g_later = 0;
    CHECK(!strcmp(ev("DOTNET_GCHeapHardLimitSOH"), "18000000") && !strcmp(ev("DOTNET_GCHeapHardLimitLOH"), "10000000"),
          "D-8NEJ 读数 1407 / 6144 MB 走 apply：应设按需档 SOH 18000000 / LOH 10000000，实 SOH %s / LOH %s", ev("DOTNET_GCHeapHardLimitSOH"), ev("DOTNET_GCHeapHardLimitLOH"));
    clear(); g_largest = 30392 * MBy; s2a_gc_limit_apply();
    CHECK(!strcmp(ev("DOTNET_GCHeapHardLimit"), "80000000") && !strcmp(ev("DOTNET_GCHeapHardLimitSOH"), "-"),
          "总上限档：应只设 DOTNET_GCHeapHardLimit=80000000，实 总 %s / SOH %s", ev("DOTNET_GCHeapHardLimit"), ev("DOTNET_GCHeapHardLimitSOH"));
    clear(); g_largest = 9000 * MBy; s2a_gc_limit_apply();
    CHECK(!strcmp(ev("DOTNET_GCHeapHardLimit"), "-") && !strcmp(ev("DOTNET_GCHeapHardLimitSOH"), "60000000")
          && !strcmp(ev("DOTNET_GCHeapHardLimitLOH"), "20000000") && !strcmp(ev("DOTNET_GCHeapHardLimitPOH"), "8000000"),
          "分堆档：应设 SOH 60000000 / LOH 20000000 / POH 8000000、不设总上限，实 总 %s / SOH %s / LOH %s / POH %s",
          ev("DOTNET_GCHeapHardLimit"), ev("DOTNET_GCHeapHardLimitSOH"), ev("DOTNET_GCHeapHardLimitLOH"), ev("DOTNET_GCHeapHardLimitPOH"));
    clear(); g_largest = 3072 * MBy; s2a_gc_limit_apply();
    CHECK(!strcmp(ev("DOTNET_GCHeapHardLimit"), "-") && !strcmp(ev("DOTNET_GCHeapHardLimitSOH"), "18000000")
          && !strcmp(ev("DOTNET_GCHeapHardLimitLOH"), "10000000") && !strcmp(ev("DOTNET_GCHeapHardLimitPOH"), "4000000"),
          "按需档（异度3 3072 MB）：应设 SOH 18000000 / LOH 10000000 / POH 4000000（384 / 256 / 64 MB）、不设总上限，实 总 %s / SOH %s / LOH %s / POH %s",
          ev("DOTNET_GCHeapHardLimit"), ev("DOTNET_GCHeapHardLimitSOH"), ev("DOTNET_GCHeapHardLimitLOH"), ev("DOTNET_GCHeapHardLimitPOH"));
    clear(); g_largest = 1251 * MBy; s2a_gc_limit_apply();
    int none = 1; for (unsigned i = 0; i < 5; i++) none &= !getenv(vars[i]);
    CHECK(none, "不设档（巫师3 1251 MB）：五个 GC 上限变量都不应设");
    clear(); setenv("DOTNET_GCHeapHardLimit", "0", 1); g_largest = 30392 * MBy; s2a_gc_limit_apply();
    CHECK(!strcmp(ev("DOTNET_GCHeapHardLimit"), "0") && !strcmp(ev("DOTNET_GCHeapHardLimitSOH"), "-"), "外部已设 DOTNET_GCHeapHardLimit=0：应照用不改，实 总 %s / SOH %s",
          ev("DOTNET_GCHeapHardLimit"), ev("DOTNET_GCHeapHardLimitSOH"));
    // 重选（窗口当场放宽后低区变小，v0.3.4）：自己选的总上限档 → 按 3072 MB 重选成按需档；外部指定的不动
    { void s2a_gc_limit_reapply(void);
      clear(); g_largest = 60416 * MBy; s2a_gc_limit_apply(); g_largest = 3072 * MBy; s2a_gc_limit_reapply();
      CHECK(!strcmp(ev("DOTNET_GCHeapHardLimit"), "-") && !strcmp(ev("DOTNET_GCHeapHardLimitSOH"), "18000000"), "重选：60416 MB 选的总上限档，低区缩到 3072 MB 后应改按需档，实 总 %s / SOH %s",
            ev("DOTNET_GCHeapHardLimit"), ev("DOTNET_GCHeapHardLimitSOH"));
      clear(); setenv("DOTNET_GCHeapHardLimit", "0", 1); g_largest = 60416 * MBy; s2a_gc_limit_apply(); g_largest = 3072 * MBy; s2a_gc_limit_reapply();
      CHECK(!strcmp(ev("DOTNET_GCHeapHardLimit"), "0") && !strcmp(ev("DOTNET_GCHeapHardLimitSOH"), "-"), "重选：外部指定的不动，实 总 %s / SOH %s", ev("DOTNET_GCHeapHardLimit"), ev("DOTNET_GCHeapHardLimitSOH")); }
    // 出包选档（12-08）：同一套档位，宿主余量按 k_spare = 1024 MB。期望按门槛手算：总 10240 + 1024 = 11264，分堆 2688 + 1024 = 3712，按需 870 + 1024 = 1894
    extern int s2a_gc_limit_pick_pack(uint64_t now, uint64_t later);
    struct { uint64_t now, later; int want; const char *why; } r[] = {
        {6144, 6144, 2, "一款大型 3D 游戏 真机 iPhone18,2 低区最大一块 6144 MB：出包选分堆（游戏局 6144 < 2688 + 5120 落按需）"},
        {6144, 0, 2, "同上、没有护栏（later 小于 now 按 now 算）"},
        {10240, 11264, 1, "总上限两条边界都刚好（10240 + 1024）"}, {10240, 11263, 2, "差 1 MB 落分堆"},
        {2688, 3712, 2, "分堆两条边界都刚好（2688 + 1024）"}, {2688, 3711, 3, "差 1 MB 落按需"},
        {2687, 30000, 3, "放不下分堆保留 2688 → 按需"}, {870, 1894, 3, "按需两条边界都刚好"},
        {869, 6144, 0, "放不下按需保留 870 → 不设"}, {1251, 1251, 0, "一款大型游戏真机 1251 MB → 不设"}, {0, 0, 0, "低区没有空洞"}};
    for (unsigned i = 0; i < sizeof r / sizeof *r; i++) {
        int got = s2a_gc_limit_pick_pack(r[i].now * MBy, r[i].later * MBy);
        CHECK(got == r[i].want, "pick_pack(此刻 %llu / 放掉后 %llu MB，%s)：应 %d，实 %d", (unsigned long long)r[i].now, (unsigned long long)r[i].later, r[i].why, r[i].want, got);
    }
    // 出包选档 + 变量保存 / 还原：6144 MB → 游戏局按需（18000000 / 10000000 / 4000000）→ 出包初始化期间是出包比例的分堆（SOH 1024 / LOH 1024 / POH 128 MB = 40000000 / 40000000 / 8000000，
    //   12-09：出包大对象堆吃紧、SOH 空着，三堆合计同游戏局分堆 2176 MB）→ 返回后还原成按需；
    //   第二次调不再换（那份运行时的初始化已发生过），回调不再被调
    { extern void s2a_gc_limit_for_pack(void (*)(void));
      clear(); g_largest = 6144 * MBy; g_later = 0; s2a_gc_limit_apply();
      CHECK(!strcmp(ev("DOTNET_GCHeapHardLimitSOH"), "18000000"), "游戏局 6144 MB：应先选按需档 SOH 18000000，实 %s", ev("DOTNET_GCHeapHardLimitSOH"));
      g_init_calls = 0; s2a_gc_limit_for_pack(init_probe);
      CHECK(g_init_calls == 1, "出包选档：初始化回调应被调一次，实 %d", g_init_calls);
      CHECK(!strcmp(g_init_soh, "40000000") && !strcmp(g_init_loh, "40000000") && !strcmp(g_init_poh, "8000000") && !strcmp(g_init_total, "-"),
            "出包选档：初始化时看到的应是出包比例分堆 40000000 / 40000000 / 8000000、不设总上限，实 总 %s / SOH %s / LOH %s / POH %s",
            g_init_total, g_init_soh, g_init_loh, g_init_poh);
      CHECK(!strcmp(ev("DOTNET_GCHeapHardLimitSOH"), "18000000") && !strcmp(ev("DOTNET_GCHeapHardLimitLOH"), "10000000")
            && !strcmp(ev("DOTNET_GCHeapHardLimitPOH"), "4000000") && !strcmp(ev("DOTNET_GCHeapHardLimit"), "-"),
            "出包选档后应还原成游戏局的按需档，实 总 %s / SOH %s / LOH %s / POH %s",
            ev("DOTNET_GCHeapHardLimit"), ev("DOTNET_GCHeapHardLimitSOH"), ev("DOTNET_GCHeapHardLimitLOH"), ev("DOTNET_GCHeapHardLimitPOH"));
      CHECK(!strcmp(g_init_cons, "5") && !strcmp(ev("DOTNET_GCConserveMemory"), "-"),
            "出包初始化时应带 DOTNET_GCConserveMemory=5、返回后不留（游戏局运行时不受影响），实 初始化时 %s / 返回后 %s", g_init_cons, ev("DOTNET_GCConserveMemory"));
      s2a_gc_limit_for_pack(init_probe);
      CHECK(g_init_calls == 1, "第二次调：运行时已初始化，回调不应再被调，实 %d", g_init_calls); }
    // 原先一个变量都没有：出包设的那组在返回后要全部不存在
    { clear(); g_largest = 6144 * MBy; g_later = 0; s2a_gc_limit_for_pack_reset();
      g_init_calls = 0; s2a_gc_limit_for_pack(init_probe);
      int none = 1; for (unsigned i = 0; i < 5; i++) none &= !getenv(vars[i]);
      CHECK(g_init_calls == 1 && !strcmp(g_init_soh, "40000000") && none, "原先没设变量：初始化时 SOH 应 40000000、返回后五个变量都不存在（实 SOH %s，%s）",
            g_init_soh, none ? "都不存在" : "有残留"); }
    // 外部已指定：照用不改（不换成出包那组），照常让运行时初始化
    { clear(); setenv("DOTNET_GCHeapHardLimit", "0", 1); g_largest = 6144 * MBy; g_later = 0; s2a_gc_limit_apply(); s2a_gc_limit_for_pack_reset();
      g_init_calls = 0; s2a_gc_limit_for_pack(init_probe);
      CHECK(g_init_calls == 1 && !strcmp(g_init_total, "0") && !strcmp(g_init_soh, "-") && !strcmp(ev("DOTNET_GCHeapHardLimit"), "0") && !strcmp(ev("DOTNET_GCHeapHardLimitSOH"), "-"),
            "外部已设 DOTNET_GCHeapHardLimit=0：出包应照用不改，实 初始化时 总 %s / SOH %s，返回后 总 %s / SOH %s",
            g_init_total, g_init_soh, ev("DOTNET_GCHeapHardLimit"), ev("DOTNET_GCHeapHardLimitSOH")); }
    // 外部已设 DOTNET_GCConserveMemory：照用不改，返回后仍是外部那个值
    { clear(); setenv("DOTNET_GCConserveMemory", "0", 1); g_largest = 6144 * MBy; g_later = 0; s2a_gc_limit_for_pack_reset();
      g_init_calls = 0; s2a_gc_limit_for_pack(init_probe);
      CHECK(!strcmp(g_init_cons, "0") && !strcmp(ev("DOTNET_GCConserveMemory"), "0"), "外部已设 GCConserveMemory=0：应照用、返回后仍 0，实 初始化时 %s / 返回后 %s",
            g_init_cons, ev("DOTNET_GCConserveMemory"));
      unsetenv("DOTNET_GCConserveMemory"); }
    s2a_gc_limit_for_pack_reset();
    clear();
    printf("%s t_gclimit：%d 处不符（四档门槛 12 例、两数判据 10 例、各档设变量、外部指定不改、出包余量 11 例、出包选档与变量还原 4 组）\n", bad ? "✗" : "✓", bad);
    return bad != 0;
}
