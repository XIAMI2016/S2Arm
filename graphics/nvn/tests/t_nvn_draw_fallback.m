// 单处绘制兜底（10-26 维护者：不再整局切通用）：直接包含生产 nvn_mtl.m。期望按规则手写，不由被测实现推出：
//   ① GPU 报错隔离：提交前新建的程序对是嫌疑；非无辜受害的报错 → 嫌疑全部隔离、quar_has 命中、写进 gpu_quarantine.tsv；新进程读文件同样命中（以后的局也跳过）
//      嫌疑超过 QUAR_MAX（16）对 → 一个也不隔离；隔离之后新建的不受影响
//   ② 编译服务失败（XPC 连接中断 / 超时）判为暂时性，管线本身的错（线程组内存超限）不算
//   ③ GPU 内存用满（错误码 8 / 描述 OutOfMemory）不隔离；④ 旧版（没有版本头）的隔离文件读时作废重学
//   ⑤ GPU 挂死 / 超时且出事前约 10 秒本进程大量写盘（≥ 1 GB）或缺页读入（≥ 10000 次）→ 不隔离（D-9R4S：3 GB / 10 s 写回下挂死，5 对无辜绘制被记住）；
//      挂死但没在写回、或不是挂死的错误、或没有 ≥ 1 秒前的基准 → 照旧隔离。⑥ v2 文件（写回挂死也记过）读时作废重学
//   ⑦ 系统不许后台提交（最里层每一条都是它，按错误域 + 码）→ 不隔离、文件不写；同时带着挂死 / 只有描述文字像 → 照旧隔离。⑧ v3 文件（后台拒绝也记过）读时作废重学
//   ⑨ 挂死一次只在本局跳过，另一局再挂、两次提交里都有的才记成每局跳过；一局只算一次；v4 名单升级后作废（D-9NNQ）
//   反证：改前的 nvn_mtl.m 没有 quar_* / pso_err_transient，本单测编不过；去掉 quar_blameless 那行 → ③ 红；去掉版本头判断 → ④ 红；去掉挂死写回豁免 → ⑤a/⑤d/⑤f 红；去掉 gpu_err_background 那行 → ⑦ 红；版本头改回 v3 → ⑧ 红
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)
#include <sys/wait.h>

static unsigned failures, checks;
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
static NvShader *sh(const char *key) { NvShader *s = [NvShader new]; strlcpy(s->key, key, sizeof s->key); return s; }
// ⑤ 写盘 / 缺页读入的替身（生产是 runtime/src/energy.c，这里按用例给累计值）
static uint64_t t_w, t_p;
static int fake_disk_io(uint64_t *rd, uint64_t *wr, uint64_t *pageins) { *rd = 0; *wr = t_w; *pageins = t_p; return 0; }
// 一个用例：基准样本 ago 秒前（写 w0 / 缺页 p0），出事时累计到 w1 / p1；新建一对、按 err 报错，回「那一对被隔离没有」
static int case5(const char *k, double ago, uint64_t w0, uint64_t p0, uint64_t w1, uint64_t p1, NSError *err) {
    g_quar_disk_io = fake_disk_io;
    char vk[24], fk[24]; snprintf(vk, sizeof vk, "%.15s5_b", k); snprintf(fk, sizeof fk, "%.15s6_b", k);
    NvShader *v = sh(vk), *f = sh(fk); quar_built(v, f); NSArray *s = quar_take();
    g_qio_n = 0; if (ago > 0) quar_io_note(now_ns() - (uint64_t)(ago * 1e9), w0, p0);
    t_w = w1; t_p = p1; quar_fault(NULL, s, err); return quar_has(v, f);
}

int main(void) {
    @autoreleasepool {
        char dir[] = "/tmp/t_drawfb_XXXXXX"; if (!mkdtemp(dir)) return 2;
        char user[300]; snprintf(user, sizeof user, "%s/pso_user.tsv", dir); setenv("DM_PSO_USER", user, 1);
        NvShader *va = sh("aaaaaaaaaaaaaaaa_b"), *fa = sh("bbbbbbbbbbbbbbbb_b"), *vb = sh("cccccccccccccccc_b"), *fb = sh("dddddddddddddddd_b");
        quar_built(va, fa); NSArray *sus = quar_take();
        VERIFY(sus.count == 1 && !quar_has(va, fa), "① 提交前新建 1 对，报错前不隔离");
        quar_fault(NULL, sus, [NSError errorWithDomain:@"t" code:1 userInfo:nil]);
        VERIFY(quar_has(va, fa) && !quar_has(vb, fb), "① 报错后那一对隔离、别的不受影响");
        quar_built(vb, fb); VERIFY(quar_take().count == 1 && !quar_has(vb, fb), "① 隔离之后新建的不受影响，下一个提交照常收嫌疑");
        NSMutableArray *many = [NSMutableArray array]; for (int i = 0; i < 17; i++) [many addObject:[NSString stringWithFormat:@"%016x_b\t%016x_b", i, i]];
        quar_fault(NULL, many, nil);
        VERIFY(![g_quar containsObject:many[0]], "① 嫌疑 17 对（> 16）：一个也不隔离");
        NSString *f = [NSString stringWithContentsOfFile:[@(dir) stringByAppendingPathComponent:@"gpu_quarantine.tsv"] encoding:NSUTF8StringEncoding error:nil];
        VERIFY([f isEqualToString:@QUAR_HEAD "\naaaaaaaaaaaaaaaa\tbbbbbbbbbbbbbbbb\n"], "① 写进 gpu_quarantine.tsv（版本头 + 那一对，实得「%s」）", f.UTF8String);
        pid_t c = fork();
        if (c == 0) { g_quar = nil; g_quar_n = 0; _exit(quar_has(va, fa) && !quar_has(vb, fb) ? 0 : 1); }
        int st = 0; waitpid(c, &st, 0);
        VERIFY(WIFEXITED(st) && !WEXITSTATUS(st), "① 新进程读文件：那一对一开局就跳过");
        // ③ GPU 内存用满不怪程序（#327 空之轨迹：显存满那次提交新建的程序对被隔离、以后每局开局就跳过 → 一进游戏就黑、开头 logo 残缺）：
        //   Metal 3 错误码 8 / Metal 4 描述里的 OutOfMemory → 不隔离；④ 旧版文件（没有版本头）→ 读的时候整份作废、隔离表空、文件删掉
        { NvShader *vc = sh("eeeeeeeeeeeeeeee_b"), *fc = sh("ffffffffffffffff_b"); quar_built(vc, fc); NSArray *s3 = quar_take();
          quar_fault(NULL, s3, [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorOutOfMemory userInfo:nil]);
          VERIFY(!quar_has(vc, fc), "③ Metal 3 显存不足（错误码 8）：不隔离");
          quar_fault(NULL, s3, [NSError errorWithDomain:@"MTL4CommandQueueErrorDomain" code:1 userInfo:@{NSLocalizedDescriptionKey: @"Insufficient Memory (00000008:kIOGPUCommandBufferCallbackErrorOutOfMemory)"}]);
          VERIFY(!quar_has(vc, fc), "③ Metal 4 显存不足（描述里 OutOfMemory）：不隔离"); }
        { NSString *qp = [@(dir) stringByAppendingPathComponent:@"gpu_quarantine.tsv"];
          [@"1111111111111111\t2222222222222222\n" writeToFile:qp atomically:YES encoding:NSUTF8StringEncoding error:nil];
          pid_t c4 = fork();
          if (c4 == 0) { g_quar = nil; g_quar_n = 0; NvShader *v1 = sh("1111111111111111_b"), *f1 = sh("2222222222222222_b");
              int hit = quar_has(v1, f1); _exit(!hit && g_quar_n == 0 && ![NSFileManager.defaultManager fileExistsAtPath:qp] ? 0 : 1); }
          int s4 = 0; waitpid(c4, &s4, 0);
          VERIFY(WIFEXITED(s4) && !WEXITSTATUS(s4), "④ 旧版隔离文件（没有版本头）：作废重学、开局不跳过、文件删掉"); }
        {   // ⑤ 挂死 + 写回 / 分页：期望按 D-9R4S 读数与门槛手写（1 GB = 1024 MB / 10 s；缺页 10000 次 / 10 s；窗口比 10 秒长按 10 秒折算）
            NSError *hang = [NSError errorWithDomain:@"MTL4CommandQueueErrorDomain" code:1 userInfo:@{NSLocalizedDescriptionKey: @"Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang)"}];
            NSError *other = [NSError errorWithDomain:@"MTL4CommandQueueErrorDomain" code:1 userInfo:@{NSLocalizedDescriptionKey: @"Invalid Resource (00000009:kIOGPUCommandBufferCallbackErrorInvalidResource)"}];
            NSError *to3 = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorTimeout userInfo:nil];
            uint64_t MB = 1u << 20;
            VERIFY(!case5("aaaa", 11, 100 * MB, 0, 3100 * MB, 0, hang), "⑤a 挂死、前 11 秒写 3000 MB（折 10 秒约 2727 MB ≥ 1024）：不隔离");
            VERIFY(case5("bbbb", 11, 100 * MB, 0, 110 * MB, 0, hang), "⑤b 挂死、前 11 秒只写 10 MB、无缺页：照旧隔离（程序自己挂的）");
            VERIFY(case5("cccc", 11, 100 * MB, 0, 3100 * MB, 0, other), "⑤c 不是挂死（无效资源）、写回再大：照旧隔离");
            VERIFY(!case5("dddd", 11, 0, 1000, 0, 31000, hang), "⑤d 挂死、前 11 秒缺页读入 30000 次（折约 27273 ≥ 10000）：不隔离");
            VERIFY(case5("eeee", 0.5, 100 * MB, 0, 3100 * MB, 0, hang), "⑤e 挂死、基准不到 1 秒：判不了，照旧隔离");
            VERIFY(!case5("ffff", 11, 100 * MB, 0, 3100 * MB, 0, to3), "⑤f Metal 3 超时（MTLCommandBufferErrorTimeout）+ 写 3000 MB：不隔离");
            VERIFY(case5("gggg", 30, 0, 0, 2000 * MB, 0, hang), "⑤g 挂死、基准 30 秒前、写 2000 MB（折 10 秒约 667 MB < 1024）：照旧隔离（旧样本不夸大）");
            t_w = t_p = 0;
        }
        {   // ⑥ v2 文件（写回挂死也记过，分不清）：读时作废重学
            NSString *qp = [@(dir) stringByAppendingPathComponent:@"gpu_quarantine.tsv"];
            [@"# gpu_quarantine v2: program pairs whose first commit faulted (not GPU memory exhaustion)\n3333333333333333\t4444444444444444\n" writeToFile:qp atomically:YES encoding:NSUTF8StringEncoding error:nil];
            pid_t c6 = fork();
            if (c6 == 0) { g_quar = nil; g_quar_n = 0; int hit = quar_has(sh("3333333333333333_b"), sh("4444444444444444_b"));
                _exit(!hit && g_quar_n == 0 && ![NSFileManager.defaultManager fileExistsAtPath:qp] ? 0 : 1); }
            int s6 = 0; waitpid(c6, &s6, 0);
            VERIFY(WIFEXITED(s6) && !WEXITSTATUS(s6), "⑥ v2 隔离文件：作废重学、开局不跳过、文件删掉");
        }
        g_quar = nil; g_quar_n = 0;   // 另起一局：一局只记一次挂死，⑤ 已经挂过
        {   // ⑦ 后台拒绝：错误结构照 D-B2XY 诊断原文（外层 MTL4 码 1 → 里层 MTL4 码 2，同一条挂在两个键上 → 最里层 IOGPU 码 6）
            NSError *(^iog)(long) = ^(long c) { return [NSError errorWithDomain:@"IOGPUCommandQueueErrorDomain" code:c userInfo:nil]; };
            NSError *(^in4)(long, NSString *, NSError *) = ^(long c, NSString *d, NSError *u) { return [NSError errorWithDomain:@"MTL4CommandQueueErrorDomain" code:c userInfo:u ? @{NSLocalizedDescriptionKey: d, NSUnderlyingErrorKey: u} : @{NSLocalizedDescriptionKey: d}]; };
            NSError *(^top)(NSArray *) = ^(NSArray *a) { return [NSError errorWithDomain:@"MTL4CommandQueueErrorDomain" code:1 userInfo:@{@"NSMultipleUnderlyingErrorsKey": a, NSUnderlyingErrorKey: a[0]}]; };
            NSString *bgd = @"Insufficient Permission (to submit GPU work from background) (00000006:kIOGPUCommandBufferCallbackErrorBackgroundExecutionNotPermitted)", *hgd = @"Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang)";
            NSError *bg = in4(2, bgd, iog(6)), *hg = in4(1, hgd, iog(3));
            NSString *qp = [@(dir) stringByAppendingPathComponent:@"gpu_quarantine.tsv"], *(^file)(void) = ^{ return [NSString stringWithContentsOfFile:qp encoding:NSUTF8StringEncoding error:nil]; };
            NSString *before = file();
            VERIFY(!case5("h1h1", 0, 0, 0, 0, 0, top(@[bg])), "⑦a 后台拒绝（三层，同原文）：不隔离");
            NSString *after = file();
            VERIFY(case5("h2h2", 0, 0, 0, 0, 0, top(@[in4(2, bgd, nil)])), "⑦b 只有 MTL4 码 2、没有 IOGPU 那层（原文里没见过）：照旧隔离");
            VERIFY(before == after || [before isEqualToString:after], "⑦c 后台拒绝：隔离文件一个字没变");
            VERIFY(case5("h3h3", 0, 0, 0, 0, 0, top(@[hg])), "⑦d 真挂死（同样三层）：照旧隔离");
            VERIFY(case5("h4h4", 0, 0, 0, 0, 0, top(@[bg, hg])), "⑦e 后台拒绝和挂死混在一起：照旧隔离");
            VERIFY(case5("h5h5", 0, 0, 0, 0, 0, in4(1, bgd, nil)), "⑦f 只有描述文字像、码不是：照旧隔离（不按文字判）");
            VERIFY(case5("h6h6", 0, 0, 0, 0, 0, in4(2, bgd, iog(3))), "⑦g 最里层是别的码：照旧隔离");
            NSError *(^in3)(long, NSError *) = ^(long c, NSError *u) { return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:c userInfo:u ? @{NSLocalizedDescriptionKey: bgd, NSUnderlyingErrorKey: u} : @{NSLocalizedDescriptionKey: bgd}]; };
            VERIFY(!case5("h7h7", 0, 0, 0, 0, 0, in3(7, iog(6))), "⑦i Metal 3 后台拒绝（码 7 → IOGPU 6，同原文）：不隔离");
            VERIFY(case5("h8h8", 0, 0, 0, 0, 0, in3(7, nil)), "⑦j Metal 3 只有码 7、没有 IOGPU 那层（原文里没见过）：照旧隔离");
            VERIFY(case5("haha", 0, 0, 0, 0, 0, top(@[in4(2, @"Caused GPU Address Fault Error (0000000b:kIOGPUCommandBufferCallbackErrorPageFault)", iog(11))])), "⑦l GPU 缺页（MTL4 也是码 2、里层 IOGPU 11，同原文）：照旧隔离");
            VERIFY(case5("hbhb", 0, 0, 0, 0, 0, in4(6, bgd, nil)), "⑦m 码是 6 但域不是 IOGPU：照旧隔离");
            VERIFY(case5("h9h9", 0, 0, 0, 0, 0, in3(1, nil)), "⑦k Metal 3 别的码、描述文字像：照旧隔离");
            VERIFY([file() containsString:@"h3h3"] && ![file() containsString:@"h1h1"], "⑦h 文件里有真挂死那一对、没有后台拒绝那一对");
        }
        {   // ⑧ v3 文件（后台拒绝也记过，分不清）：读时作废重学
            NSString *qp = [@(dir) stringByAppendingPathComponent:@"gpu_quarantine.tsv"];
            [@"# gpu_quarantine v3: program pairs whose first commit faulted (not GPU memory exhaustion, not a hang under heavy write-back / paging)\n5555555555555555\t6666666666666666\n" writeToFile:qp atomically:YES encoding:NSUTF8StringEncoding error:nil];
            pid_t c8 = fork();
            if (c8 == 0) { g_quar = nil; g_quar_n = 0; int hit = quar_has(sh("5555555555555555_b"), sh("6666666666666666_b"));
                _exit(!hit && g_quar_n == 0 && ![NSFileManager.defaultManager fileExistsAtPath:qp] ? 0 : 1); }
            int s8 = 0; waitpid(c8, &s8, 0);
            VERIFY(WIFEXITED(s8) && !WEXITSTATUS(s8), "⑧ v3 隔离文件：作废重学、开局不跳过、文件删掉");
        }
        {   // ⑨ 挂死一次不定罪（D-9NNQ）：期望按规则手写。一局 = 一个 fork 出的子进程，只靠文件传到下一局
            NSString *qp = [@(dir) stringByAppendingPathComponent:@"gpu_quarantine.tsv"]; [NSFileManager.defaultManager removeItemAtPath:qp error:nil];
            NSError *hang = [NSError errorWithDomain:@"MTL4CommandQueueErrorDomain" code:1 userInfo:@{NSLocalizedDescriptionKey: @"Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang)"}];
            NSError *fault = [NSError errorWithDomain:@"MTL4CommandQueueErrorDomain" code:2 userInfo:@{NSLocalizedDescriptionKey: @"Caused GPU Address Fault Error (0000000b:kIOGPUCommandBufferCallbackErrorPageFault)"}];
            NSString *(^P)(int) = ^(int i) { return [NSString stringWithFormat:@"%016x\t%016x", 0x100 + i, 0x200 + i]; };   // 第 i 对
            int (^skip)(int) = ^(int i) { return quar_has(sh([NSString stringWithFormat:@"%016x_b", 0x100 + i].UTF8String), sh([NSString stringWithFormat:@"%016x_b", 0x200 + i].UTF8String)); };
            int (^skipped)(void) = ^{ int n = 0; for (int i = 0; i < 10; i++) if (skip(i)) n |= 1 << i; return n; };   // 哪几对被跳过（位图）
            int (^run)(int (^)(void)) = ^(int (^body)(void)) { pid_t c = fork(); if (!c) { g_quar = nil; g_quar_n = 0; g_quar_disk_io = NULL; _exit(body()); } int st = 0; waitpid(c, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 255; };
            [[@"# gpu_quarantine v4: program pairs whose first commit faulted (not GPU memory exhaustion, not a hang under heavy write-back / paging, not refused in the background)\n"
                stringByAppendingString:[@[P(0), P(1), P(2), P(3), P(4)] componentsJoinedByString:@"\n"]] writeToFile:qp atomically:YES encoding:NSUTF8StringEncoding error:nil];
            int r = run(^{ return skipped(); }); VERIFY(r == 0 && ![NSFileManager.defaultManager fileExistsAtPath:qp], "⑨a 旧版（v4）名单 5 对：升级后一对都不跳、文件删掉（跳过位图 %#x）", r);
            r = run(^{ skipped(); quar_fault(NULL, @[P(0), P(1), P(2), P(3), P(4)], hang); quar_fault(NULL, @[P(0), P(5)], hang); return skipped(); });
            VERIFY(r == 0x3f, "⑨b 第一局挂死：5 对本局跳过；同一局又报一次挂死，那次的嫌疑也只在本局跳过（位图 %#x，期望 0x3f）", r);
            r = run(^{ return skipped(); }); VERIFY(r == 0, "⑨c 下一局：全画——挂过一次不跳，同一局里报两次也只算一次（位图 %#x）", r);
            NSString *t1 = [NSString stringWithContentsOfFile:qp encoding:NSUTF8StringEncoding error:nil], *w1 = [NSString stringWithFormat:@"%s\nhang\t%@\nhang\t%@\nhang\t%@\nhang\t%@\nhang\t%@\n", QUAR_HEAD, P(0), P(1), P(2), P(3), P(4)];
            VERIFY([t1 isEqualToString:w1], "⑨c 文件里只有这 5 对、都记成挂过一次（实得「%s」）", t1.UTF8String);
            // 第二局挂死：新建的是 6、7；画到的（在飞表）是 3、8，另有一支计算 4（不是顶点 / 片元对）→ 交集只有 3
            r = run(^{ qf_set *q = malloc(sizeof *q + 3 * sizeof q->e[0]); q->n = 3; q->e[0] = (qf_ent){0x103, 0x203, 0}; q->e[1] = (qf_ent){0x108, 0x208, 0}; q->e[2] = (qf_ent){0x104, 0x204, 5};
                skipped(); quar_fault(q, @[P(6), P(7)], hang); return skipped() == (1 << 3 | 1 << 6 | 1 << 7) ? 1 : 0; });
            VERIFY(r == 1, "⑨d 第二局挂死：跳过交集那 1 对，这次新嫌疑 2 对只在本局跳过");
            r = run(^{ return skipped(); }); VERIFY(r == 1 << 3, "⑨e 再下一局：只跳两次都有的那 1 对（位图 %#x，期望 0x8）", r);
            r = run(^{ skipped(); quar_fault(NULL, @[P(0)], fault); return 0; }); r = run(^{ return skipped(); });
            VERIFY(r == (1 << 3 | 1), "⑨f 缺页（不是挂死）：一次就记成每局跳过（位图 %#x，期望 0x9）", r);
            NSString *t2 = [NSString stringWithContentsOfFile:qp encoding:NSUTF8StringEncoding error:nil];
            VERIFY(![t2 containsString:[@"hang\t" stringByAppendingString:P(0)]] && ![t2 containsString:[@"hang\t" stringByAppendingString:P(3)]] && [t2 containsString:[@"hang\t" stringByAppendingString:P(1)]], "⑨f 定了的不再留「挂过一次」，没定的还留着");
        }
        NSError *(^E)(NSString *) = ^(NSString *d) { return [NSError errorWithDomain:@"t" code:1 userInfo:@{NSLocalizedDescriptionKey: d}]; };
        VERIFY(pso_err_transient(E(@"Compilation failed due to an interrupted connection: XPC_ERROR_CONNECTION_INTERRUPTED. This error occurred after multiple retries.")), "② 巫师3 那条（XPC 连接中断）判暂时性");
        VERIFY(!pso_err_transient(E(@"Threadgroup memory size (36880) exceeds the maximum threadgroup memory allowed (32768)")) && !pso_err_transient(nil), "② 管线本身的错 / 无错误不算暂时性");
        char cmd[400]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir); system(cmd);
    }
    if (failures) { printf("✗ t_nvn_draw_fallback：%u / %u 项不过\n", failures, checks); return 1; }
    printf("✓ t_nvn_draw_fallback：%u 项全过（GPU 报错隔离与记住、编译服务失败判暂时性）\n", checks);
    return 0;
}
