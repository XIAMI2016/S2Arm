// 提交线程解析程序（prog_get）时着色器加载：每个加载只等它自己，唯一上限是卡死阀（12-12 起不再按每帧等待预算截断、截断即跳）。
//   直接包含生产 nvn_mtl.m；着色器构建换成打桩版（g_shader_build_fn）：卡在信号量上，最多 30 s，测完放行。期望按规则手写：
//   卡死阀 DM_NVN_PSO_UNSAFE_WAIT_MS=300（缺省 10000，单测压短）。
//   ① 第一次解析：卡住的构建等满卡死阀约 300 ms 才返回，程序标「后台还在加载」（pend），用它的绘制跳过（卡死阀，跳过计数 +1）；
//   ② 同一帧第二个卡住的程序：不再有每帧预算，它也独立等约 300 ms（改前：预算已用完、不等直接跳）；
//   ③ 同一帧再解析 ① 的程序：直接拿回那份待定的，不再等、不重建；前瞻（prog_peek）当它没加载；
//   ④ 放行后下一帧：解析出完整程序、不再待定；每个着色器只构建一次（后台那次的结果进缓存，不在提交线程重编）；
//   ⑤ 构建约 150 ms 就好（< 卡死阀）：等到它、程序完整、不待定、绘制不跳（改前：每帧预算 100 ms 先到 → 待定跳过）。
//   ③ 的基数在 ①② 两个后台构建都开始之后取（构建开始前固定睡 150 ms，模拟负载下调度慢；12-11 偶发红定因）。
//   反证：shader_load_submit 里 bound 恒为 -1（退回 12-09 前：提交线程上当场构建、无上限等）→ ① 等满 30 s 红；接回每帧预算 → ② ⑤ 红
//   （S2Arm 12-08 iPhone 实机冷缓存空库局：真绘制首遇的着色器在提交线程上现编 MSL，第 303 帧一笔等了约 30 s，看门狗报停）
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)

static unsigned failures, checks;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL setup %s:%d: %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

static NSString *const source = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct F0 { float4 a [[user(locn0)]]; };\n"
"fragment float4 fa(F0 i [[stage_in]]) { return i.a; }\n";

static id<MTLLibrary> g_lib;
static dispatch_semaphore_t g_gate;
static _Atomic int g_stub_builds;
// 后台构建开始前先睡这么久（模拟负载下调度慢）：② 的构建是后台异步起的，prog_get(&p2) 返回时它可能还没开始计数。
//   12-11 门禁机高负载下偶发红「③ 没有新构建（1 → 2）」：③ 取基数 b0 时 ② 的构建还没开始，③ 期间它才计上——不是 ③ 又建了一份。
//   这里固定注入 150 ms、③ 之后再等 300 ms，让这个先后每次都出现（负对照：去掉下面「等两个构建都开始」那段，③ 必红）
static useconds_t g_build_start_delay_us = 150000;
static int g_build_fast;   // ⑤：不卡，开始前那 150 ms 睡完就建好
static NvShader *hung_build(NSString *pc, int stage, int layer, int depth_zero) {   // 卡住的构建：等放行，最多 30 s
    (void)layer; (void)depth_zero;
    usleep(g_build_start_delay_us);
    atomic_fetch_add(&g_stub_builds, 1);
    if (!g_build_fast) dispatch_semaphore_wait(g_gate, dispatch_time(DISPATCH_TIME_NOW, 30 * (int64_t)NSEC_PER_SEC));
    NvShader *s = [NvShader new]; s->stage = stage; s->gs_loc = s->lay_loc = -1; s->fn = [g_lib newFunctionWithName:@"fa"]; strlcpy(s->key, pc.UTF8String, sizeof s->key);
    return s;
}
static double ms_since(uint64_t t0) { return (double)(bp_now() - t0) / 1e6; }
static void prog_make(prog_t *p, uint8_t *ctl, uint8_t fill, uint64_t serial) {   // 单阶段程序：控制段内容不同 → 键不同；键登记成片元
    memset(p, 0, sizeof *p); memset(ctl, fill, 0x880); p->magic = MAGIC('P', 'R', 'O', 'G'); p->nstage = 1; p->sd[0].control = ctl; p->serial = serial;
    uint8_t md[8]; prog_key(p, 0, md); char hx[17]; for (int b = 0; b < 8; b++) snprintf(hx + 2 * b, 3, "%02x", md[b]);
    shmap_load(); if (!g_shmap) g_shmap = [NSMutableDictionary dictionary];
    g_shmap[@(hx)] = @"pixel";
}

int main(void) {
    @autoreleasepool {
        char map[] = "/tmp/t_shader_bound_map_XXXXXX"; int fd = mkstemp(map); REQUIRE(fd >= 0); close(fd); setenv("DM_NVN_SHMAP", map, 1);
        setenv("DM_NVN_PSO_UNSAFE_WAIT_MS", "300", 1); g_pso_unsafe_ms = -1;
        mtl_init();
        NSError *e = nil; g_lib = [g_dev newLibraryWithSource:source options:nil error:&e]; REQUIRE(g_lib);
        g_gate = dispatch_semaphore_create(0); g_shader_build_fn = hung_build;
        static uint8_t c1[0x880], c2[0x880], c3[0x880]; static prog_t p1, p2, p3;
        prog_make(&p1, c1, 0x11, 0x5b0001ull); prog_make(&p2, c2, 0x22, 0x5b0002ull); prog_make(&p3, c3, 0x33, 0x5b0003ull);
        atomic_fetch_add(&g_cur_frame, 1);

        uint64_t t0 = bp_now(); __unsafe_unretained NvProg *r1 = prog_get(&p1); double w1 = ms_since(t0);
        VERIFY(w1 >= 280.0 && w1 <= 800.0, "① 构建卡住：等满卡死阀才返回（%.1f ms，期望约 300：≥ 280、≤ 300 + 余量 500）", w1);
        VERIFY(r1 && r1->pend && !r1->sh[1], "① 程序标后台还在加载（pend %d、片元 %s，期望 1、空）", r1 ? r1->pend : -1, r1 && r1->sh[1] ? "有" : "空");
        uint64_t sk0 = g_sh_pend_skips;
        VERIFY(prog_pend_skip(r1, "draw") && g_sh_pend_skips == sk0 + 1, "① 用它的绘制跳过（跳过计数 +%llu，期望 1）", (unsigned long long)(g_sh_pend_skips - sk0));

        t0 = bp_now(); __unsafe_unretained NvProg *r2 = prog_get(&p2); double w2 = ms_since(t0);
        VERIFY(w2 >= 280.0 && w2 <= 800.0 && r2 && r2->pend, "② 同一帧第二个卡住的程序：没有每帧预算，也独立等满卡死阀（%.1f ms，期望约 300；pend %d）", w2, r2 ? r2->pend : -1);

        // ①② 的两个构建都是后台起的、开始时刻由调度定：等它们都开始计数（至多 5 s）再取基数，③ 只比「这之后有没有新构建」
        for (int i = 0; i < 500 && atomic_load(&g_stub_builds) < 2; i++) usleep(10000);
        REQUIRE(atomic_load(&g_stub_builds) == 2);
        int b0 = atomic_load(&g_stub_builds);
        t0 = bp_now(); __unsafe_unretained NvProg *r1b = prog_get(&p1); double w3 = ms_since(t0);
        usleep(300000);   // 再等 300 ms：③ 若误起了新构建、开始得晚（构建开始前固定睡 150 ms），也在这之前计上
        VERIFY(r1b == r1 && w3 <= 20.0 && atomic_load(&g_stub_builds) == b0, "③ 同一帧再解析：拿回同一份待定程序（%s），%.1f ms，没有新构建（%d → %d）",
               r1b == r1 ? "同一份" : "另建了一份", w3, b0, atomic_load(&g_stub_builds));
        VERIFY(prog_peek(&p1) == nil, "③ 前瞻把待定程序当没加载（prog_peek 期望 nil）");

        dispatch_semaphore_signal(g_gate); dispatch_semaphore_signal(g_gate);
        for (int i = 0; i < 500 && atomic_load(&g_shader_build_live); i++) usleep(10000);
        REQUIRE(!atomic_load(&g_shader_build_live));
        atomic_fetch_add(&g_cur_frame, 1);
        __unsafe_unretained NvProg *r1c = prog_get(&p1), *r2c = prog_get(&p2);
        VERIFY(r1c && !r1c->pend && r1c->sh[1] && r1c->sh[1]->fn && r2c && !r2c->pend && r2c->sh[1],
               "④ 放行后下一帧：两个程序都解析完整（pend %d / %d，片元 %s / %s）", r1c ? r1c->pend : -1, r2c ? r2c->pend : -1,
               r1c && r1c->sh[1] ? "有" : "空", r2c && r2c->sh[1] ? "有" : "空");
        VERIFY(atomic_load(&g_stub_builds) == 2, "④ 每个着色器只构建一次（后台那次进缓存；共 %d 次，期望 2）", atomic_load(&g_stub_builds));
        VERIFY(!prog_pend_skip(r1c, "draw"), "④ 解析完整后绘制不再跳过");

        // ⑤ 再来一个构建约 150 ms 就好的程序（长于改前的每帧预算 100 ms）：等到它，不待定、不跳
        g_build_fast = 1; uint64_t sk1 = g_sh_pend_skips, pn1 = g_sh_pend_n;
        t0 = bp_now(); __unsafe_unretained NvProg *r3 = prog_get(&p3); double w5 = ms_since(t0);
        VERIFY(r3 && !r3->pend && r3->sh[1] && r3->sh[1]->fn && g_sh_pend_n == pn1 && w5 >= 120.0, "⑤ 构建 150 ms 内就好：等到它、程序完整（pend %d、片元 %s、等了 %.1f ms，期望 ≥ 120）",
               r3 ? r3->pend : -1, r3 && r3->sh[1] ? "有" : "空", w5);
        VERIFY(!prog_pend_skip(r3, "draw") && g_sh_pend_skips == sk1, "⑤ 用它的绘制不跳（跳过计数 +%llu，期望 0）", (unsigned long long)(g_sh_pend_skips - sk1));
        unlink(map);
    }
    if (failures) { printf("✗ t_nvn_shader_bound：%u 项里 %u 项不符\n", checks, failures); return 1; }   // 原生门禁按「✓ t_ / ✗ t_」逐组判
    printf("✓ t_nvn_shader_bound：%u 项全过（每个加载只等它自己、卡死阀封顶才跳、后台建好下一帧取用）\n", checks); return 0;
}
