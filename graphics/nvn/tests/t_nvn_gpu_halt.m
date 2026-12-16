// GPU 挂死安全停（11-07 Switch2 线 84）：直接包含生产 nvn_mtl.m。
//   判据（期望值手写，不跑被测实现算）：
//   ① 判定：照 11-07 测试设备2 金刚 host_mid.log 第 731–749 行的错误结构造假错误（Metal 4 顶层 code 1、无描述，真实原因在 NSMultipleUnderlyingErrorsKey /
//      NSUnderlyingErrorKey 里）—— Hang 判挂死；InnocentVictim / SubmissionsIgnored 不判；Metal 3 旧队列 Timeout(2) / PageFault(3) 判、带牵连原因名的不判。
//      负对照：旧判法（只在 localizedDescription 里找 Hang / Timeout，host_adapt.m 原 s2a_gpu_timeout_check）对同一个 Hang 错误不命中 —— 这就是那局照常提交的原因。
//   ② 流程：先喂牵连错误 → 不停；放行的真提交计数 +1（负对照：证明计数在动）；再喂 Hang → 安全停一次、通知一次、通知里有提交序号与原文；再喂 Hang 不重复通知。
//   ③ 停后：旧队列真命令缓冲 cb_put / cb_run 都不交（状态仍 NotEnqueued、计数不涨、不阻塞）；m3_commit 不交；Metal 4 直交 rec_commit_upload 不交；
//      上屏 present_now 返回 0 且上屏计数不涨、present_enqueue 回票号 0；nvn_be_drain（进后台排空）立即返回、不交不等
//   ⓪ 帧 GPU 时间 1 秒门（gpu_tag_done）：照 11-09 M1 Pro 时之笛 S2 切回前台那一局，结束时间在现在之后的跨度（算出 6147890790964 ms）不判挂死、不计时间；
//      同一帧真实的 1.5 秒跨度（结束在现在）：过 1 秒门只记黄行、不停（11-13：一帧 1020 ms 就冻结玩家的局）
//   ⓪d GPU 卡住（连续 3 帧、每帧都过 3 秒才暂停，不是安全停）：连续 3 帧各 3.5 秒 → 第 3 帧暂停一次、不置安全停；点继续（mtl_gpu_stuck_resume）→ 解除、
//      提交照放行；再连续 3 帧各 3.5 秒 → 再暂停一次（判据复位了）。负对照：隔帧 3 帧各 3.5 秒不暂停；连续 5 帧各 2.5 秒不暂停（只算慢帧）；
//      同一帧过门后再来一份不重复计次
//   ⓪b #647（Mac mini M4 / macOS 27.2.1 Metal 4，23 局假安全停）：每帧 16 ms 提交一次、真跑 10 ms，回报的 GPU 开始时间却停在第 0 帧之前 0.1 秒不动
//      → 100 帧后旧算法的跨度 = 第 99 帧结束 − 停住的开始 ≈ 0.1 + 99×0.016 + 0.01 = 1.694 秒 > 1 秒（会停）；新判据按提交时刻截 → 每帧 10 ms、不停，
//      「开始早于提交」计数 = 100（期望按构造手算）
//   ⓪c 一帧 10 段同队列排队、回报的开始都是第一段开始那一刻（跨度层层包含）：跨度和 3.3 秒、独占 600 ms → 不停；
//      两段首尾相接各 0.6 秒 → 独占 1.2 秒 → 慢帧记一次（独占没把真活算少；不停）
//   ⑤ 截图的显存不足不停整局：照 11-23 iPad 那局的错误结构。判定：只有 OutOfMemory（Metal 4 嵌套 / Metal 3 错误码 8）算；同时带 Hang 的、单独的 Hang / 超时 / 牵连都不算。
//      流程走真实截图入口（grab_present + nvn_snap_grab）：截图命令缓冲报内存用满 → nvn_snap_grab 回 -1、不写文件、不安全停、不通知宿主；下一张截图照常取到、写出文件
//   ⑥ 负对照：截图命令缓冲报挂死 → 照旧安全停、通知宿主
//   ⑦ 快照读回显卡内容读不成（这里用安全停造出「命令缓冲没交」）：snap_dump_tex 记一次 g_fr_read_lost（nvn_snap_save_body 据此判这份快照没存成，不拿缺贴图的新快照盖旧的）；负对照：正常读回不记、存下 1 张
//      反证：去掉 grab_present 里显存不足那一支 → ⑤ 红（安全停）；nvn_snap_grab 不判空 → ⑤ 回 0、写空文件；fr_blit_planes 换回 cb_run && !cb.error → ⑦ 红
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)
#include "s2a_t_result.h"

static int bad, checks;
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) bad++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

static int g_notified; static char g_note[2048];
static void rec_notify(const char *why) { g_notified++; snprintf(g_note, sizeof g_note, "%s", why ? why : ""); }
static int g_stuck_n; static char g_stuck_note[512];
static void rec_stuck(const char *why) { g_stuck_n++; snprintf(g_stuck_note, sizeof g_stuck_note, "%s", why ? why : ""); }
// 一帧 GPU 时间线上首尾相接的一段：[e - d, e]，提交时刻在开始前 1 ms
static void frame_span(uint64_t fr, double e, double d) { gpu_tag_begin(fr); gpu_tag_done(fr, 0, e - d - 0.001, e - d, e); }
static int ns_near(uint64_t got, uint64_t want) { return (got > want ? got - want : want - got) <= 1000; }   // 纳秒读数 ±1 µs（见 ⓪b 注释）

// 照真机日志的错误结构：MTL4CommandQueueErrorDomain(code) → [NSMultipleUnderlyingErrorsKey: (MTL4 err with reason), NSUnderlyingErrorKey: same] → IOGPUCommandQueueErrorDomain(io)
static NSError *mtl4_err(long code, NSString *reason, long io) {
    NSError *iog = [NSError errorWithDomain:@"IOGPUCommandQueueErrorDomain" code:io userInfo:nil];
    NSError *inner = [NSError errorWithDomain:@"MTL4CommandQueueErrorDomain" code:code userInfo:@{NSLocalizedDescriptionKey: reason, NSUnderlyingErrorKey: iog}];
    return [NSError errorWithDomain:@"MTL4CommandQueueErrorDomain" code:1 userInfo:@{@"NSMultipleUnderlyingErrorsKey": @[inner], NSUnderlyingErrorKey: inner}];
}
static int legacy_judge(NSError *e) {   // 原 s2a_gpu_timeout_check 的判法：只看 localizedDescription
    const char *d = e.localizedDescription.UTF8String;
    return d && (strstr(d, "kIOGPUCommandBufferCallbackErrorTimeout") || strstr(d, "kIOGPUCommandBufferCallbackErrorHang"));
}

// 走真实入口取一张：另一条线程调 nvn_snap_grab（请求后等回调），这边像出图线程那样反复过 grab_present
static int grab_driven(id<MTLTexture> src, const char *path) {
    __block int rc = 99; dispatch_semaphore_t s = dispatch_semaphore_create(0); char *pp = strdup(path);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ rc = nvn_snap_grab(pp); dispatch_semaphore_signal(s); });
    int crop[4] = {0, 0, 64, 64};
    for (int i = 0; i < 6000; i++) { grab_present(src, crop, CGSizeMake(64, 64), 1); if (!dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_MSEC))) { free(pp); return rc; } }
    return 98;   // 超时：那条线程可能还在用 pp，不放
}
static long file_size(const char *p) { struct stat st; return stat(p, &st) ? -1 : (long)st.st_size; }
int main(void) {
    @autoreleasepool {
        char map[] = "/tmp/t_gpu_halt_map_XXXXXX"; int fd = mkstemp(map); if (fd < 0) return 2; close(fd); setenv("DM_NVN_SHMAP", map, 1);
        mtl_init();
        g_gpu_halt_notify = rec_notify; g_gpu_stuck_notify = rec_stuck;
        NSError *hang = mtl4_err(1, @"Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang)", 3);
        NSError *victim = mtl4_err(1, @"Discarded (victim of GPU error/recovery) (00000005:kIOGPUCommandBufferCallbackErrorInnocentVictim)", 5);
        NSError *ignored = mtl4_err(5, @"Ignored (for causing prior/excessive GPU errors) (00000004:kIOGPUCommandBufferCallbackErrorSubmissionsIgnored)", 4);
        NSError *m3_to = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorTimeout userInfo:nil];
        {   // ⑤ ⑥ ⑦ 放在最前面，这时设备干净、没停过
            NSError *o4 = mtl4_err(1, @"Insufficient Memory (00000008:kIOGPUCommandBufferCallbackErrorOutOfMemory)", 8);
            NSError *o3 = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorOutOfMemory userInfo:nil];
            NSError *mix = [NSError errorWithDomain:@"MTL4CommandQueueErrorDomain" code:1 userInfo:@{@"NSMultipleUnderlyingErrorsKey": @[o4, hang]}];
            NSError *real = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:8 userInfo:@{NSLocalizedDescriptionKey: @"Insufficient Memory (00000008:kIOGPUCommandBufferCallbackErrorOutOfMemory)", NSUnderlyingErrorKey: [NSError errorWithDomain:@"IOGPUCommandQueueErrorDomain" code:8 userInfo:nil]}];   // 11-23 iPad 那局的原文结构
            NSError *to_oom = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorTimeout userInfo:@{NSUnderlyingErrorKey: o4}];   // 外层错误码是超时、原因名是内存用满：以原因名为准
            NSError *ig_oom = [NSError errorWithDomain:@"MTL4CommandQueueErrorDomain" code:1 userInfo:@{@"NSMultipleUnderlyingErrorsKey": @[o4, ignored]}];
            VERIFY(gpu_err_only_oom(o4) && gpu_err_only_oom(o3) && gpu_err_only_oom(real) && gpu_err_only_oom(to_oom), "⑤ 只有内存用满：Metal 4 嵌套、Metal 3 错误码 8、真机原文结构、外层超时里层内存用满都算");
            VERIFY(!gpu_err_only_oom(ig_oom), "⑤ 内存用满同链带被拒收：不算（照旧安全停）");
            VERIFY(!gpu_err_only_oom(mix) && !gpu_err_only_oom(hang) && !gpu_err_only_oom(victim) && !gpu_err_only_oom(m3_to), "⑤ 带挂死的、单独挂死 / 牵连 / 超时都不算");
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
            id<MTLTexture> src = [g_dev newTextureWithDescriptor:td];
            char p[512]; snprintf(p, sizeof p, "%s/t_gpu_halt_shot.%d.png", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", getpid()); unlink(p);
            atomic_store(&g_test_shot_err, 1); int r1 = grab_driven(src, p); long z1 = file_size(p); int h1 = mtl_gpu_halted(), n1 = g_notified;
            VERIFY(r1 == -1 && z1 < 0, "⑤ 截图报内存用满：nvn_snap_grab 回 %d（期望 -1）、文件 %ld 字节（期望没有 = -1）", r1, z1);
            VERIFY(!h1 && !n1, "⑤ 截图报内存用满：安全停 %d、通知宿主 %d 次（期望 0、0）", h1, n1);
            atomic_store(&g_gpu_halt, 0); g_notified = 0; unlink(p);
            int r2 = grab_driven(src, p); long z2 = file_size(p);
            VERIFY(r2 == 0 && z2 > 0, "⑤ 下一张截图照常：回 %d（期望 0）、文件 %ld 字节（期望 > 0）", r2, z2); unlink(p);
            atomic_store(&g_test_shot_err, 2); (void)grab_driven(src, p); int h3 = mtl_gpu_halted(), n3 = g_notified;
            VERIFY(h3 && n3 == 1 && strstr(g_note, "screenshot"), "⑥ 负对照：截图报挂死 → 安全停 %d、通知 %d 次（期望 1、1）", h3, n3);
            unlink(p);
            FILE *tf = tmpfile(); uint64_t bytes = 0; g_fr_read_lost = 0;
            int r4 = snap_dump_tex(tf, 1, src, &bytes);   // 此刻还在 ⑥ 的安全停里：命令缓冲不交
            int lost = g_fr_read_lost;
            VERIFY(r4 == 0 && lost == 1, "⑦ 读回没读成：存 %d 张（期望 0）、记没读成 %d 次（期望 1）", r4, lost);
            atomic_store(&g_gpu_halt, 0); g_notified = 0; g_note[0] = 0; g_fr_read_lost = 0;
            int r5 = snap_dump_tex(tf, 2, src, &bytes);
            VERIFY(r5 == 1 && g_fr_read_lost == 0, "⑦ 负对照：正常读回存 %d 张（期望 1）、记没读成 %d 次（期望 0）", r5, g_fr_read_lost);
            NSError *rv = victim; g_fr_read_lost = 0;
            int c0 = fr_read_check(1, nil), l0 = g_fr_read_lost, c1 = fr_read_check(1, o3), l1 = g_fr_read_lost, c2 = fr_read_check(1, rv), l2 = g_fr_read_lost, c3 = fr_read_check(0, nil), l3 = g_fr_read_lost;
            VERIFY(c0 == 1 && l0 == 0 && !c1 && l1 == 1 && !c2 && l2 == 2 && !c3 && l3 == 3, "⑦ 读回结果：成功不记（%d）、内存用满记（%d）、被牵连记（%d）、没交记（%d）（期望 0、1、2、3）", l0, l1, l2, l3);
            uint64_t by0 = bytes; g_fr_read_lost = 1; g_fr_read_stop = 1;
            int r6 = snap_dump_tex(tf, 3, src, &bytes); g_fr_read_stop = 0;
            VERIFY(r6 == 0 && bytes == by0 && g_fr_read_lost == 1, "⑦ 这次存档已有没读成的：后面的贴图不再读回（存 %d 张、多写 %llu 字节，期望 0、0）", r6, (unsigned long long)(bytes - by0));
            g_fr_read_lost = 0; fclose(tf);
        }
        NSError *m3_pf = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorPageFault userInfo:nil];
        NSError *m3_victim = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorTimeout userInfo:@{NSUnderlyingErrorKey:
            [NSError errorWithDomain:@"IOGPUCommandQueueErrorDomain" code:5 userInfo:@{NSLocalizedDescriptionKey: @"Discarded (victim of GPU error/recovery) (00000005:kIOGPUCommandBufferCallbackErrorInnocentVictim)"}]}];

        // ⓪ 帧 GPU 时间 1 秒门：不可能的时间戳不判，真跨度照判
        double now = CACurrentMediaTime();
        gpu_tag_begin(23924); gpu_tag_done(23924, 0, now - 0.05, now - 0.04, now - 0.04 + 6147890790.964);
        VERIFY(!mtl_gpu_halted() && !g_notified && atomic_load(&g_gpu[23924 % GRING].ns) == 0, "结束在现在之后的跨度（6147890790964 ms）不判挂死、不计进本帧 GPU 时间");
        gpu_tag_begin(23925); now = CACurrentMediaTime(); gpu_tag_done(23925, 0, now - 1.6, now - 1.5, now);
        VERIFY(!mtl_gpu_halted() && !g_notified && !g_stuck_n && g_gpu_slow_n == 1, "单帧真实 1.5 秒跨度：慢帧记一次（%u）、不停、不暂停", g_gpu_slow_n);
        // ⓪d GPU 卡住：各用例在自己的时间线上（结束都在现在之前），先清队列最晚结束
        atomic_store(&g_gpu_qend[0], 0); double tb = CACurrentMediaTime() - 100.0;
        for (int i = 0; i < 3; i++) frame_span(24000 + i, tb + 3.6 * (i + 1), 3.5);
        VERIFY(g_stuck_n == 1 && mtl_gpu_stuck() && !mtl_gpu_halted() && !g_notified && strstr(g_stuck_note, "frame 24002 kept the GPU busy 3500 ms, 3 frames in a row over 3000 ms"),
               "连续 3 帧各 3.5 秒：第 3 帧暂停一次、不是安全停（%s）", g_stuck_note);
        frame_span(24002, tb + 11.0, 0.2);   // 同一帧过门后再来一份
        VERIFY(g_stuck_n == 1, "同一帧过门后再来一份不重复计次（暂停 %d 次）", g_stuck_n);
        uint64_t gc0 = atomic_load(&g_gpu_commits);
        mtl_gpu_stuck_resume();
        VERIFY(!mtl_gpu_stuck() && mtl_gpu_go() && atomic_load(&g_gpu_commits) == gc0 + 1, "点继续：解除暂停，提交照放行（放行 +%llu）", (unsigned long long)(atomic_load(&g_gpu_commits) - gc0));
        for (int i = 0; i < 3; i++) frame_span(24010 + i, tb + 12.0 + 3.6 * (i + 1), 3.5);
        VERIFY(g_stuck_n == 2 && mtl_gpu_stuck() && strstr(g_stuck_note, "frame 24012"), "继续之后又连续 3 帧各 3.5 秒：再暂停一次（共 %d 次，%s）", g_stuck_n, g_stuck_note);
        mtl_gpu_stuck_resume();
        for (int i = 0; i < 3; i++) frame_span(24100 + 2 * i, tb + 30.0 + 3.6 * (i + 1), 3.5);   // 隔帧：24100 / 24102 / 24104
        VERIFY(g_stuck_n == 2 && !mtl_gpu_stuck(), "负对照：隔帧 3 帧各 3.5 秒不暂停（共 %d 次）", g_stuck_n);
        unsigned slow0 = g_gpu_slow_n;
        for (int i = 0; i < 5; i++) frame_span(24200 + i, tb + 45.0 + 2.6 * (i + 1), 2.5);
        VERIFY(g_stuck_n == 2 && !mtl_gpu_stuck() && g_gpu_slow_n == slow0 + 5, "负对照：连续 5 帧各 2.5 秒不暂停，只记慢帧 %u 次", g_gpu_slow_n - slow0);
        VERIFY(!mtl_gpu_halted() && !g_notified, "以上计时判据从不置安全停");
        g_gpu_slow_n = 0;   // 复位

        // ⓪b #647 形态：开始时间停在过去，跨度一路拉长——不停；计数 100
        atomic_store(&g_gpu_qend[0], 0);   // 各用例自造时间线：先清本队列的最晚结束（真实运行时间单调向前）
        double base = CACurrentMediaTime() - 3.0, stale = base - 0.1; uint64_t e0 = mtl_gpu_start_early();
        for (int i = 0; i < 100; i++) { uint64_t fr = 30000 + i; double sub = base + i * 0.016; gpu_tag_begin(fr); gpu_tag_done(fr, 0, sub, stale, sub + 0.010); }
        VERIFY((base + 99 * 0.016 + 0.010) - stale > 1.0, "构造核对：旧算法第 99 帧跨度 %.3f 秒 > 1 秒（会误停）", (base + 99 * 0.016 + 0.010) - stale);
        VERIFY(!mtl_gpu_halted() && !g_notified, "#647 形态（开始停在过去、每帧真跑 10 ms）不判挂死");
        VERIFY(mtl_gpu_start_early() - e0 == 100, "「GPU 开始早于提交」计数 +100（实 %llu）", (unsigned long long)(mtl_gpu_start_early() - e0));
        // 纳秒读数允许 ±1 µs：时间戳是 double 秒，乘 1e9 截断成整数，开始 / 结束各丢不到 1 个时基单位；开机越久时基越大、纳秒位越粗
        //   （11-11 门禁机偶红「实 10.000 ms」：按同样的双精度运算模拟，开机 30 天以上每次约 22% 差 1 ns，400 天内最大差 4 ns）。要分的是 10 ms 对 1.694 秒 / 0，差几个数量级
        VERIFY(ns_near(atomic_load(&g_gpu[(30000 + 99) % GRING].ns), 10000000ull), "第 99 帧记 10 ms（实 %.6f ms，容差 ±1 µs）", atomic_load(&g_gpu[(30000 + 99) % GRING].ns) / 1e6);
        // ⓪c 一帧切成 10 段、同一队列按序执行各 60 ms，回报的开始都是第一段开始那一刻（跨度层层包含：0.06、0.12 … 0.6）：
        //    旧算法跨度和 = 0.06 × (1 + … + 10) = 3.3 秒（会误停）；独占时间 = 10 × 60 ms = 600 ms，不停
        atomic_store(&g_gpu_qend[0], 0); now = CACurrentMediaTime(); double t = now - 0.65;
        for (int i = 0; i < 10; i++) gpu_tag_begin(31000);
        for (int i = 0; i < 10; i++) gpu_tag_done(31000, 0, t - 0.001, t, t + 0.06 * (i + 1));
        VERIFY(!mtl_gpu_halted() && !g_notified && ns_near(atomic_load(&g_gpu[31000 % GRING].ns), 600000000ull), "一帧 10 段同队列排队（跨度和 3.3 秒、独占 %.3f ms，期望 600 ±0.001）不判挂死", atomic_load(&g_gpu[31000 % GRING].ns) / 1e6);
        // 真挂死形态（10-31 那种：一帧的活真跑了 1.2 秒）：两段首尾相接各 0.6 秒 → 独占 1.2 秒 → 照停
        atomic_store(&g_gpu_qend[0], 0); now = CACurrentMediaTime(); gpu_tag_begin(31001); gpu_tag_begin(31001);
        gpu_tag_done(31001, 0, now - 1.25, now - 1.2, now - 0.6); gpu_tag_done(31001, 0, now - 1.25, now - 0.6, now);
        VERIFY(!mtl_gpu_halted() && g_gpu_slow_n == 1, "首尾相接真跑满 1.2 秒：独占算对、慢帧记一次（%u；不停）", g_gpu_slow_n);
        atomic_store(&g_gpu_halt, 0); g_notified = 0; g_note[0] = 0; g_gpu_slow_n = 0;   // 复位，下面的流程从没停过的状态开始

        // ① 判定
        VERIFY(!legacy_judge(hang), "负对照：旧判法（只看 localizedDescription「%s」）对真机结构的 Hang 错误不命中", hang.localizedDescription.UTF8String);
        VERIFY(mtl_gpu_err_fatal(hang) == 1, "Metal 4 Hang（原因在 underlying 里）判本进程挂死");
        VERIFY(mtl_gpu_err_fatal(victim) == 0, "InnocentVictim 不判（被别人牵连）");
        VERIFY(mtl_gpu_err_fatal(ignored) == 0, "SubmissionsIgnored 不判（连带错误）");
        VERIFY(mtl_gpu_err_fatal(m3_to) == 1 && mtl_gpu_err_fatal(m3_pf) == 1, "Metal 3 旧队列 Timeout / PageFault 判挂死");
        VERIFY(mtl_gpu_err_fatal(m3_victim) == 0, "Metal 3 Timeout 但原因是 InnocentVictim：不判");
        // GPU 内存用满（#327 D-DNWG 真机原文：Insufficient Memory (00000008:kIOGPUCommandBufferCallbackErrorOutOfMemory)）：判停；Metal 3 只有错误码 8 同判；被牵连的不判
        NSError *oom = mtl4_err(8, @"Insufficient Memory (00000008:kIOGPUCommandBufferCallbackErrorOutOfMemory)", 8);
        NSError *m3_oom = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorOutOfMemory userInfo:nil];
        NSError *m3_oom_victim = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorOutOfMemory userInfo:@{NSUnderlyingErrorKey:
            [NSError errorWithDomain:@"IOGPUCommandQueueErrorDomain" code:5 userInfo:@{NSLocalizedDescriptionKey: @"Discarded (victim of GPU error/recovery) (00000005:kIOGPUCommandBufferCallbackErrorInnocentVictim)"}]}];
        VERIFY(mtl_gpu_err_fatal(oom) == 1, "GPU 内存用满（kIOGPUCommandBufferCallbackErrorOutOfMemory）判停（原先不判、继续交，整机卡死）");
        VERIFY(mtl_gpu_err_fatal(m3_oom) == 1 && mtl_gpu_err_fatal(m3_oom_victim) == 0, "Metal 3 错误码 8（内存不足）判停；原因是被牵连的不判");

        // ② 流程：牵连错误不停、计数在动
        uint64_t c0 = atomic_load(&g_gpu_commits);
        id<MTLCommandBuffer> ok = [g_q commandBuffer]; VERIFY(cb_put(ok) == 1, "安全停前 cb_put 放行");
        [ok waitUntilCompleted];
        VERIFY(atomic_load(&g_gpu_commits) == c0 + 1, "负对照：安全停前放行计数 +1（%llu → %llu）", (unsigned long long)c0, (unsigned long long)atomic_load(&g_gpu_commits));
        VERIFY(mtl_gpu_cb_error(victim, "main replay", 6703) == 0 && mtl_gpu_cb_error(ignored, "segment", 6716) == 0 && !mtl_gpu_halted() && !g_notified, "InnocentVictim / SubmissionsIgnored 不触发全停");
        VERIFY(mtl_gpu_cb_error(hang, "main replay", 6701) == 1 && mtl_gpu_halted(), "Hang → 安全停置位");
        VERIFY(g_notified == 1 && strstr(g_note, "6701") && strstr(g_note, "kIOGPUCommandBufferCallbackErrorHang") && strstr(g_note, "main replay"), "宿主侧通知一次，带提交序号、队列与第一条错误原文");
        VERIFY(mtl_gpu_cb_error(hang, "main replay", 6709) == 1 && g_notified == 1, "再来 Hang 不重复通知");

        // ③ 停后一切提交入口不交
        uint64_t c1 = atomic_load(&g_gpu_commits), r1 = atomic_load(&g_gpu_refused);
        id<MTLCommandBuffer> a = [g_q commandBuffer]; int pa = cb_put(a);
        id<MTLCommandBuffer> b = [g_q commandBuffer]; uint64_t t0 = now_ns(); int rb = cb_run(b); double ms = (now_ns() - t0) / 1e6;
        VERIFY(!pa && a.status == MTLCommandBufferStatusNotEnqueued, "cb_put 不交（状态 %ld，0 = 未入队）", (long)a.status);
        VERIFY(!rb && b.status == MTLCommandBufferStatusNotEnqueued && ms < 50, "cb_run 不交也不等（%.2f ms）", ms);
        id<MTLCommandBuffer> c = [g_q3 ?: g_q commandBuffer]; m3_commit(c, nil, nil, 0);
        VERIFY(c.status == MTLCommandBufferStatusNotEnqueued, "m3_commit 不交");
        if (!g_m3 && g_q4) { id cb4 = [g_dev newCommandBuffer]; rec_commit_upload(cb4, nil); VERIFY(1, "Metal 4 rec_commit_upload 安全停后返回（没交未开始的命令缓冲，交了会抛异常）"); }
        uint64_t pn = g_present_n;
        VERIFY(present_now(NULL, 1 / 60.0, 1, 1, NULL, nil, 0) == 0 && g_present_n == pn, "上屏 present_now 不交（上屏计数 %llu 不涨）", (unsigned long long)g_present_n);
        tex_t tx; memset(&tx, 0, sizeof tx);
        VERIFY(present_enqueue(&tx, 1 / 60.0, NULL, 0) == 0, "present_enqueue 回票号 0（游戏不等这一帧）");
        t0 = now_ns(); nvn_be_drain(); ms = (now_ns() - t0) / 1e6;
        VERIFY(ms < 50, "进后台排空 nvn_be_drain 立即返回（%.2f ms），不交不等", ms);
        VERIFY(atomic_load(&g_gpu_commits) == c1 && atomic_load(&g_gpu_refused) > r1, "安全停后放行计数不涨（%llu），拒交 %llu 次", (unsigned long long)atomic_load(&g_gpu_commits), (unsigned long long)(atomic_load(&g_gpu_refused) - r1));
        // ⑧ 收尾只走一次（D-BZQY / D-H6WA / D-9NNQ）：没交的命令缓冲释放时 Metal 照样调完成回调，先挂后交会收尾两遍
        {   __block int n8 = 0; int put8 = -1;
            @autoreleasepool { id<MTLCommandBuffer> x = [g_q3 ?: g_q commandBuffer]; put8 = cb_put_then(x, ^(id<MTLCommandBuffer> d) { (void)d; n8++; }); }
            usleep(200000); VERIFY(put8 == 0 && n8 == 0, "⑧ 安全停后 cb_put_then 不交：回 %d、完成回调 %d 次（期望 0、0，由调用方收尾）", put8, n8);
            MTLTextureDescriptor *d8 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
            d8.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; d8.storageMode = MTLStorageModePrivate;
            id<MTLTexture> s8 = [g_dev newTextureWithDescriptor:d8]; __block int g8 = 0, px8 = 0; int crop[4] = {0, 0, 64, 64};
            @autoreleasepool { mtl_grab_next_present(^(const uint8_t *px, size_t w, size_t h, size_t row) { (void)w; (void)h; (void)row; g8++; if (px) px8++; }); grab_present(s8, crop, CGSizeMake(64, 64), 1); }
            usleep(200000); VERIFY(g8 == 1 && px8 == 0, "⑧ 安全停后截图：请求方收到 %d 次、其中带画面 %d 次（期望 1、0）", g8, px8);
            atomic_store(&g_gpu_halt, 0); n8 = 0;
            @autoreleasepool { id<MTLCommandBuffer> x = [g_q3 ?: g_q commandBuffer]; put8 = cb_put_then(x, ^(id<MTLCommandBuffer> d) { (void)d; n8++; }); [x waitUntilCompleted]; }
            usleep(200000); VERIFY(put8 == 1 && n8 == 1, "⑧ 负对照：没停时 cb_put_then 回 %d、完成回调 %d 次（期望 1、1）", put8, n8);
            atomic_store(&g_gpu_halt, 1); }
        unlink(map);

        // ④ 内存用满安全停：驻留集当场清空（iOS 上是全机共用的 wired 内存，不等进程退出）。先放一个缓冲进去，期望手写：停之前 ≥1 个，停之后 0 个
        if (g_res) {
            atomic_store(&g_gpu_halt, 0); g_notified = 0; g_note[0] = 0;
            id<MTLBuffer> rb4 = [g_dev newBufferWithLength:1 << 20 options:MTLResourceStorageModeShared]; res_add(rb4); res_commit();
            NSUInteger before = g_res.allocationCount;
            VERIFY(mtl_gpu_cb_error(oom, "segment", 7001) == 1 && mtl_gpu_halted() && g_notified == 1 && strstr(g_note, "OutOfMemory"), "内存用满 → 安全停置位、宿主通知带原因");
            VERIFY(before >= 1 && g_res.allocationCount == 0, "内存用满安全停：驻留集从 %lu 个清到 %lu 个", (unsigned long)before, (unsigned long)g_res.allocationCount);
            // 负对照：Hang 停下的不清（还要留着现场取证，进程退出自然放掉）
            atomic_store(&g_gpu_halt, 0); g_notified = 0; res_add(rb4); res_commit(); NSUInteger b2 = g_res.allocationCount;
            VERIFY(mtl_gpu_cb_error(hang, "main replay", 7002) == 1 && b2 >= 1 && g_res.allocationCount == b2, "负对照：Hang 安全停不清驻留集（%lu 个不变）", (unsigned long)g_res.allocationCount);
        } else VERIFY(1, "④ 本机后端没有驻留集（Metal 3），跳过清空检查");
    }
    return S2A_T_RESULT("t_nvn_gpu_halt", bad);
}
