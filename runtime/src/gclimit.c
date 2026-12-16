// GC 上限自适应（10-26）：开局先量低区最大一块，再决定给 .NET GC 设哪档上限（S2A_Init 之前设环境变量，GC 初始化时读）。
// 为什么要上限：本宿主的 NativeAOT GC 是 segments 版（没有 regions），运行中长新段会扩卡表；只读（frozen）段只要与 GC 地址范围部分重叠
//   就被标「在范围内」，下一次扩表 copy_brick_card_range 以它的起点算 brick_of(start) = (size_t)(start − lowest_address) / 4096 无符号下溢
//   → +2^53 地址 → 信号 11（普查只只大冒险；dotnet/runtime release/10.0 gc.cpp）。有上限时 GC 开局按上限一次留够、不再长新段，扩表这条路不走。
// 为什么要自适应：上限要一整块连续低区（Mac 动森实测：总上限 2 GB 一次保留 10,240 MB，分堆 1.5 GB / 512 MB / 128 MB 保留约 2,688 MB），
//   别名区 63 GB 的款（巫师3）低区最大一块只剩约 1.2 GB，硬设总上限 .NET 运行时直接初始化失败（10-26 巫师3 冒烟）。
// 四档：放得下总上限 → 2 GB；放得下分堆 → SOH 1.5 GB / LOH 512 MB / POH 128 MB；分堆也放不下 → 按需档 SOH 384 / LOH 256 / POH 64 MB；
//   按需档也放不下 → 不设（退回原行为，打【黄】）。
// 按需档（11-07 卡顿线）：原先这里直接不设，GC 运行中长新段只能落 0x1_0000_0000–0x1_8000_0000 那段低区（10-24 坑记录），局中那段被文件映射 / malloc / Metal
//   占满后长段失败 → 托管 OOM：异度3 测试设备2 局中第一次跑 C# 翻译器，4 支缺库键现编全 OOM（GC 堆才 33 MB、系统余 6.4 GB、那段只剩 45 MB），随后 Vp9 解码线程连带崩。
//   同包外部给 SOH 256 / LOH 128 / POH 32 → OOM 0、崩 0、67 支现编全成，C# 初始化后低区合计只少 358 MB（fua_gcl/out_1107091403）。
//   上限按需要定、不按空闲地址放大（11-06 缩放档按最大一块缩出 1472 MB、保留约 2.8 GB，时之笛 Duo 低区见底 malloc 崩，已回退）：
//   近 4 天 1288 局 46 款直连模式托管堆峰值最大 SOH 170 / LOH 177 / POH 28 MB（异度3 带上限局 LOH 101 已贴近 128），取约 1.5–2.3 倍余量。
//   余量 1 GB：宿主线程栈与 Metal ≤256 MB 缓冲也从低区最大一块取。外部已设任何一个 GC 上限变量就照用，不改
#include "native.h"
#include <stdlib.h>

#define MB (1ull << 20)
enum { GC_LIMIT_NONE, GC_LIMIT_TOTAL, GC_LIMIT_HEAPS, GC_LIMIT_NEED };
// 余量（11-16 改）：大两档另要给宿主留 5 GB。总上限档开局一次保留 10 GB、分堆档 2.7 GB，原先只留 1 GB：窗口按学到的跨度收窄后
//   iPhone 低区放得下总上限，GC 一口吃掉 10 GB，宿主只剩 2 GB，Switch 2 款局中 malloc / 线程栈碰底（D-A9PE iPhone16,2：
//   C# 初始化前低区 12565 MB → 后 2025 MB，第 130 秒视频解码 malloc 陷阱）。玩家诊断 iOS 2255 局宿主低区峰值 p99 3502 / 最大 4873 MB；
//   总上限档 830 局里 87 局开局只剩 < 4 GB、19 局耗到底。托管堆峰值（SOH 170 / LOH 177 / POH 28 MB）三档都够，大档省下的地址给宿主。
//   按需档只保留 870 MB，仍按 1 GB 余量（再往下就是不设上限、扩表缺陷没挡住）。
static const uint64_t k_total_reserve = 10240 * MB, k_heaps_reserve = 2688 * MB, k_spare = 1024 * MB, k_host_big = 5120 * MB;
// 按需档保留量上界：按分堆档实测保留 / 上限比 2688 / 2176 折 704 MB 上限 ≈ 870 MB（异度3 416 MB 上限实测只占 358 MB，比值更小，这里取保守）
static const uint64_t k_need_reserve = 870 * MB;

// 两个数（12-04 D-8NEJ 组）：now = 此刻低区最大一块，later = 快照落点护栏放掉后的最大一块（vawin.c s2a_low_holes_unguarded；没有护栏时 = now）。
//   C# 运行时最早在游戏库阶段就起（上一份存档提示调服务层 S2A_SaveTransfer），GC 那时读上限、一次保留，之后的重选（s2a_gc_limit_reapply）不再生效；
//   那时护栏还占着宿主段里最大的一块。所以开局保留要放得进 now，给宿主的余量按护栏放掉后的 later 算。原先只看 now：小窗口机护栏占 6144 MB 时
//   now 1.3–1.4 GB < 按需档要的 1894 MB，落「不设」，GC 运行中在低区长新段，播视频时托管 OOM（0.6.13 近 4 天首选不设 41 局中 12 局，有上限 1103 局 0 局）
// 档位门槛本身不变，只有「给宿主留多少」跟着用途走：游戏局 k_host_big（局里有游戏在跑，宿主线程栈与 Metal 大缓冲都要地），
//   出包 k_spare（出包时没有游戏在跑，同按需档的余量）。同进程两份 .NET 运行时（引擎宿主、出包库）各自首次初始化时读同一组变量，
//   所以出包那份要在自己初始化时用出包的余量另选一次（s2a_gc_limit_for_pack）。
static int pick_with(uint64_t now, uint64_t later, uint64_t host_reserve) {
    if (later < now) later = now;
    if (now >= k_total_reserve && later >= k_total_reserve + host_reserve) return GC_LIMIT_TOTAL;
    if (now >= k_heaps_reserve && later >= k_heaps_reserve + host_reserve) return GC_LIMIT_HEAPS;
    if (now >= k_need_reserve && later >= k_need_reserve + k_spare) return GC_LIMIT_NEED;
    return GC_LIMIT_NONE;
}
int s2a_gc_limit_pick(uint64_t now, uint64_t later) { return pick_with(now, later, k_host_big); }
int s2a_gc_limit_pick_pack(uint64_t now, uint64_t later) { return pick_with(now, later, k_spare); }

static const char *const vars[] = {"DOTNET_GCHeapHardLimit", "DOTNET_GCHeapHardLimitPercent", "DOTNET_GCHeapHardLimitSOH",
                                   "DOTNET_GCHeapHardLimitLOH", "DOTNET_GCHeapHardLimitPOH"};
static int g_own;   // 变量是本函数按低区设的（不是外部指定）：低区变了可以重选（s2a_gc_limit_reapply）
// 按档位设变量并打日志：tag 区分游戏局 / 出包，host_reserve 只改「放得下」那句话的门槛与日志里的门槛数（档位本身同 pick_with）
static void apply_tier(int tier, uint64_t total, uint64_t largest, const char *tag, uint64_t host_reserve, int pack) {
    switch (tier) {
    case GC_LIMIT_TOTAL:
        setenv("DOTNET_GCHeapHardLimit", "80000000", 1);   // DOTNET_ 数值按十六进制
        LOG("%s总 2048 MB（低区最大一块 %llu MB ≥ %llu MB；开局一次保留约 %llu MB）", tag,
            (unsigned long long)(largest / MB), (unsigned long long)((k_total_reserve + host_reserve) / MB), (unsigned long long)(k_total_reserve / MB));
        break;
    case GC_LIMIT_HEAPS:
        // 比例按用途分（12-09）：游戏局托管堆峰值 SOH 170 / LOH 177 MB（上面文件头），给 SOH 1536 / LOH 512；
        //   出包（出包库那份运行时）反过来：直连库翻译每键 MB 级大数组、编批库每批大源码全进大对象堆，Mac 判官一款大型 3D 游戏在 SOH 1536 / LOH 512 下
        //   大对象堆全程顶 511 MB、2 代只用 135 MB，编批库拼批源码时 OOM（托管堆总量 648 / 2176 MB）。出包改 SOH 1024 / LOH 1024，三堆合计同为 2176 MB
        if (pack) {
            setenv("DOTNET_GCHeapHardLimitSOH", "40000000", 1); setenv("DOTNET_GCHeapHardLimitLOH", "40000000", 1); setenv("DOTNET_GCHeapHardLimitPOH", "8000000", 1);
            LOG("%s分堆 SOH 1024 / LOH 1024 / POH 128 MB（出包比例；低区最大一块 %llu MB，放不下总上限要的 %llu MB；开局一次保留约 %llu MB）", tag,
                (unsigned long long)(largest / MB), (unsigned long long)((k_total_reserve + host_reserve) / MB), (unsigned long long)(k_heaps_reserve / MB));
            break;
        }
        setenv("DOTNET_GCHeapHardLimitSOH", "60000000", 1); setenv("DOTNET_GCHeapHardLimitLOH", "20000000", 1); setenv("DOTNET_GCHeapHardLimitPOH", "8000000", 1);
        LOG("%s分堆 SOH 1536 / LOH 512 / POH 128 MB（低区最大一块 %llu MB，放不下总上限要的 %llu MB；开局一次保留约 %llu MB）", tag,
            (unsigned long long)(largest / MB), (unsigned long long)((k_total_reserve + host_reserve) / MB), (unsigned long long)(k_heaps_reserve / MB));
        break;
    case GC_LIMIT_NEED:
        setenv("DOTNET_GCHeapHardLimitSOH", "18000000", 1); setenv("DOTNET_GCHeapHardLimitLOH", "10000000", 1); setenv("DOTNET_GCHeapHardLimitPOH", "4000000", 1);
        LOG("%s按需 SOH 384 / LOH 256 / POH 64 MB（低区最大一块 %llu MB，放不下分堆要的 %llu MB；开局一次保留至多约 %llu MB，GC 不再运行中长新段）", tag,
            (unsigned long long)(largest / MB), (unsigned long long)((k_heaps_reserve + host_reserve) / MB), (unsigned long long)(k_need_reserve / MB));
        break;
    default:
        LOG("【黄】%s不设（低区最大一块 %llu MB、合计 %llu MB，放不下按需上限要的 %llu MB）——退回不设上限，GC 运行中扩表的那个缺陷没挡住", tag,
            (unsigned long long)(largest / MB), (unsigned long long)(total / MB), (unsigned long long)((k_need_reserve + k_spare) / MB));
    }
}
void s2a_gc_limit_apply(void) {
    for (unsigned i = 0; i < sizeof vars / sizeof *vars; i++)
        if (getenv(vars[i])) { g_own = 0; LOG("GC 上限：外部指定（%s=%s），照用", vars[i], getenv(vars[i])); return; }
    uint64_t total = 0, largest = 0; s2a_low_holes(&total, &largest); uint64_t now = largest; s2a_low_holes_unguarded(&largest);   // largest：护栏放掉后（日志按它说）
    g_own = 1;
    if (largest > now) LOG("GC 上限：快照落点护栏此刻占着低区，最大一块只有 %llu MB（开局保留按它放）；护栏起宿主前放掉，下面按放掉后的 %llu MB 选档",
                           (unsigned long long)(now / MB), (unsigned long long)(largest / MB));
    apply_tier(pick_with(now, largest, k_host_big), total, largest, "GC 上限：", k_host_big, 0);
}
// 出包（12-08）：出包库那份 .NET 运行时单独选档。出包时没有游戏在跑，5 GB 宿主余量不适用，按 1 GB 余量（k_spare）选；
//   同一套档位，不新增档。要点：① 同进程两份运行时（引擎宿主、出包库）读同一组变量，所以只在这份运行时初始化前后临时改，改完还原；
//   ② 外部已指定任何一个变量就照用不改（同 s2a_gc_limit_apply 的口径）；③ nx_init 必须是「让出包库初始化」的那次调用（dlopen 也在里面，
//   有的运行时在镜像装载时就初始化）；④ 只第一次生效，之后运行时已初始化，变量再改也不读。
static int g_pack_done;
// 出包库运行时初始化（12-09）：另带 DOTNET_GCConserveMemory=5（大对象堆碎片超过约 5% 时 2 代 GC 顺手压缩它；大对象堆默认不压缩）。
//   Mac 判官一款大型 3D 游戏：直连库翻译段每键 MB 级大数组进大对象堆，段末大对象堆 499 MB 里碎片 480；带上后段末 56 MB、碎片 29。
//   外部已设就照用；初始化后还原（同进程游戏局那份运行时不受影响）
static void pack_init(void (*nx_init)(void)) {
    if (!nx_init) { LOG("【红】出包 GC 上限：没有出包库的初始化入口，运行时将按这组变量起"); return; }
    const char *cv = getenv("DOTNET_GCConserveMemory"); char *old = cv ? strdup(cv) : NULL;
    if (!old) setenv("DOTNET_GCConserveMemory", "5", 1);
    nx_init();
    if (old) free(old); else unsetenv("DOTNET_GCConserveMemory");
}
void s2a_gc_limit_for_pack(void (*nx_init)(void)) {
    if (g_pack_done) { LOG("出包 GC 上限：出包库运行时已初始化，沿用（不再重选）"); return; }
    // 只有不是本模块自己设的才算外部指定：游戏局那组就是 s2a_gc_limit_apply 设的（g_own），出包要按出包余量重选
    for (unsigned i = 0; g_own == 0 && i < sizeof vars / sizeof *vars; i++)
        if (getenv(vars[i])) {
            LOG("出包 GC 上限：外部指定（%s=%s），照用不改", vars[i], getenv(vars[i]));
            pack_init(nx_init);
            g_pack_done = 1; return;
        }
    char *old[sizeof vars / sizeof *vars] = {0};
    for (unsigned i = 0; i < sizeof vars / sizeof *vars; i++) { const char *v = getenv(vars[i]); if (v) old[i] = strdup(v); unsetenv(vars[i]); }
    int own = g_own; g_own = 0;   // 这组变量是出包临时的，低区重选（s2a_gc_limit_reapply）不参与
    uint64_t total = 0, largest = 0; s2a_low_holes(&total, &largest); uint64_t now = largest; s2a_low_holes_unguarded(&largest);
    LOG("出包 GC 上限：出包时没有游戏在跑，宿主余量按 %llu MB 算（游戏局 %llu MB）；低区最大一块 %llu MB、护栏放掉后 %llu MB",
        (unsigned long long)(k_spare / MB), (unsigned long long)(k_host_big / MB), (unsigned long long)(now / MB), (unsigned long long)(largest / MB));
    apply_tier(pick_with(now, largest, k_spare), total, largest, "出包 GC 上限：", k_spare, 1);
    pack_init(nx_init);
    g_pack_done = 1; g_own = own;
    for (unsigned i = 0; i < sizeof vars / sizeof *vars; i++) { if (old[i]) { setenv(vars[i], old[i], 1); free(old[i]); } else unsetenv(vars[i]); }
    LOG("出包 GC 上限：出包库已在这组变量下初始化，变量已还原（游戏局那份运行时不受影响）");
}
void s2a_gc_limit_for_pack_reset(void) { g_pack_done = 0; }   // 只单测用（运行时初始化不可逆，生产里没有复位）：不进 native.h
// 低区在 GC 初始化前变小时重选（vawin.c s2a_window_span_widen，v0.3.4）：窗口按学到的跨度收窄时下方空着几十 GB，这里选了总上限档（开局一次保留 10 GB），
//   布局放不下、窗口当场放宽后下方只剩 3 GiB，GC 初始化保留不到 → .NET 运行时初始化失败（iPhone 实机实测）。只重选本函数自己设的；外部指定的照用
void s2a_gc_limit_reapply(void) {
    if (!g_own) return;
    for (unsigned i = 0; i < sizeof vars / sizeof *vars; i++) unsetenv(vars[i]);
    g_own = 0; s2a_gc_limit_apply();
}
