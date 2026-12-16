// 加载页节拍（nvn_mtl.m warm_prepare ↔ 前端 s2a_front_warm_tick，10-30 与真机 / 原生线对齐）：直接包含生产 nvn_mtl.m，前端替身在 warmtick_front_stub.c。
// 清单 = N 条键不在映射表里的着色器行（每条立刻跳过并计完成，1 个工作线程，N 取大让等待循环转好几圈）。期望按约定手写：
//   A 前端第 2 次周期调用返回 1：warm_prepare 返回 0（剩下的转后台），转后台原因 = 玩家；开始那次参数 (0, N)；后台编完后 (N, N) 正好一次
//   B 前端一直返回 0：全部编完才进（12-12 起 warm_prepare 返回 0、原因 NONE，补查工人收工后 notify 里 warm_finish；旧口径返回 1 同样认），(N, N) 正好一次（再调一次也不重发）
//   E 有前端时上限不放行（11-22 #502：编译还在往前走就等，等不等由玩家定）：DM_PSO_PREPARE_MAX_MS=100、前端一直返回 0 → 原因从不是上限：全部编完返回 1，
//     或只剩最后在编的一行时 TAIL 放行（同 B）；(N, N) 一次
//   E2 没有前端（替身回 -1，同弱定义：Mac、单测）上限照旧：DM_PSO_PREPARE_MAX_MS=100 → warm_prepare 返回 0、原因 = 上限、返回那一刻还没全部编完，
//     剩下的由后台工人接着编（后台编的行数 > 0），编完 (N, N) 一次（按事件判，不按墙钟）
//   G 清单全部领走、只剩在编的（11-06 异度3：首帧等满 15 s、剩 26 行）：1 个工人、最后一行一直编到 warm_prepare 返回、前端一直返回 0 → warm_prepare 不等那行编完就返回 0（返回时 (N, N) 还没发）、
//     原因 = TAIL、通知前端放行恰好一次；那一行编完后 (N, N) 一次。B 前端一直返回 0 时原先只能「全部编完才返回 1」，现在最后一行在编时放行（TAIL）同样合规
//   H 之后的启动（11-27：首装一次性 loading、之后不卡）：前端开等第一拍就回 1（loadprog.c GO_LATER）→ warm_prepare 返回 0、原因 LATER、返回时前端只被问过 1 次
//     （不进 50 ms 等待循环）、放行时还没全部编完，剩下的后台编完、(N, N) 一次。反证：nvn_mtl.m 不认开等那一拍（原先 front = tick >= 0）→ 原因玩家、问过多次，红
//   U 没有首帧标记（12-12）：标记机制开着（不设 DM_PSO_MARK_FRAMES）、清单一条标记都没有、前端一直返回 0 → warm_prepare 返回 0、原因 NOMARK、只问过前端 1 次（不进等待循环）、
//     放行时还没编完、通知前端放行恰好一次、后台编完 (N, N) 一次。其余各项（A / B / E / E2 / G / G4 / H）设 DM_PSO_MARK_FRAMES=0 测标记机制关时的原口径
//   S 预建范围（12-12，pb_scope）：清单 1000 行、带标记 7 行 → 建前 7 行；没有标记 → 建前 512 行；没有标记、清单 300 行 → 300 行全建
//   F 缺省开：没设 DM_PSO_PREPARE → prepare_on() = 1；DM_PSO_PREPARE=0 → 0
//   C 首帧前宣告（warm_announce，mtl_init 末尾调；10-30 真机线怪猎冷启：首帧回调 0.96 s 先于懒载入的预热，加载页早收）：着色器表旁 pso_manifest.tsv 3 行 + 1 行注释，
//     DM_PSO_PREPARE=1 → 前端恰好收到一次 (0, 3)；D 反证：DM_PSO_MANIFEST=off → 一次都不报
//   P 首帧前不查拉取基础（12-10 真机：每行 43 ms 的随包拉取基础查询把首帧前等待撞满 12 秒）：每一种放行里，补查（WARM_PRE_R）没有一次发生在放行前（g_warm_front = 1 时）；
//   M 首帧标记（12-10）：清单最前 1000 行带上一局首帧的标记（g_warm_mk = 1000，N 取大），前端一直返回 0 → 那 1000 行领走就放行：warm_prepare 返回 0、原因 MARK、
//     放行时还没全部编完、通知前端放行恰好一次、剩下的后台编完 (N, N) 一次。反证：nvn_mtl.m 不认标记 → 要等全部编完（同 B），红
//   O 首帧标记的读写与排序：6 行 R 行、每行一把种子键（第 0–5 号，顶点键「<16 位>_b」），标记 {1, 4, 9}（9 不在清单）→ 新顺序 1 4 0 2 3 5、带标记 2 行；
//     空标记 → 原数组、0 行；一行带两把键、只中一把也算带标记。写读回：这 3 把键经提交线程那一步（ffrec_step 2）写成 DM_PSO_USER 里的 3 行 F 行，
//     F 行带第一次用到的帧号、按帧号先后写；DM_PSO_MARK_FRAMES=5 时 warm_parse 只读回帧号 ≤5 的 2 把、F 行不算清单行数（0 行）；
//     记录窗口 FFREC_FRAMES：前一帧还在记（状态 1）、末帧转待写（状态 2）
//     首帧前确有行在跑（g_warm_front = 1 时跑过的行 > 0）；转后台的（A / E2 / G / H）补查条数 ≥ 首帧前跑过的行，首帧前全部做完的（B / E）补查整张清单 N 条
static void t_hold_task(id t);
#define WARM_PREPARE_TASK t_hold_task
static void t_pre_rec(id t);
#define WARM_PRE_R t_pre_rec
// 只统计目标文件的显式刷新，不代替系统 I/O。写入结果在文件未关闭时另开读句柄核对。
#include <stdio.h>
static FILE *observed;
static unsigned flushes;
static int observe_flush(FILE *file) {
    if (file && file == observed) flushes++;
    return fflush(file);
}
#define fflush observe_flush
#include "../gfx/nvn/nvn_mtl.m"
#undef fflush
// G：清单最后一行在工人手里停住（模拟一条编得久的管线）。原先固定停 2 秒：负载高时 warm_prepare 自己拖过 2 秒，那行先编完、放行原因不是 TAIL 就假红。
//   现在停到 warm_prepare 返回（g_t_back）为止，兜底 30 秒（实现错等那行时到点也放，下面按「放行时还没编完」判红）
static NSArray *g_t_tasks; static int g_t_hold; static _Atomic int g_t_back;
static _Atomic long g_t_front_runs, g_t_pre, g_t_pre_bad;
static void t_pre_rec(id t) { (void)t; atomic_fetch_add(&g_t_pre, 1); if (atomic_load(&g_warm_front)) atomic_fetch_add(&g_t_pre_bad, 1); }
static void t_hold_task(id t) { if (atomic_load(&g_warm_front)) atomic_fetch_add(&g_t_front_runs, 1); if (g_t_hold && t == g_t_tasks.lastObject) for (int i = 0; i < 30000 && !atomic_load(&g_t_back); i++) usleep(1000); warm_task(t); }
#include <sys/wait.h>
extern _Atomic long g_tick_released, g_tick_calls, g_tick_first_done, g_tick_first_total, g_tick_full; extern long g_tick_enter_at, g_tick_total; extern int g_tick_absent, g_tick_first_ret;
enum { N = 300000 };
static NSArray<WarmTask *> *tasks(void) {
    NSMutableArray *a = [NSMutableArray arrayWithCapacity:N];
    for (int i = 0; i < N; i++) { WarmTask *t = [WarmTask new]; t->kind = 0; t->stage = 1; t->key = [NSString stringWithFormat:@"%016x_b", i]; [a addObject:t]; }
    return a;
}
static int run(int enter_at) {   // in a child: 0 = everything as expected
    g_tick_enter_at = enter_at; g_tick_total = N;
    NSArray *ts = tasks(); g_t_tasks = ts; uint64_t t0 = bp_now();
    int all = warm_prepare(ts, N); uint64_t back = bp_now() - t0; long full_at_back = atomic_load(&g_tick_full); long calls_at_back = atomic_load(&g_tick_calls);   // 放行那一刻是否已全部编完（事件判据，不靠墙钟）
    atomic_store(&g_t_back, 1);   // G：放开停住的最后一行
    if (all) warm_finish();
    for (int i = 0; i < 3000 && atomic_load(&g_tick_full) == 0; i++) usleep(10000);   // A: the rest finishes in the background, then warm_finish
    warm_finish();   // a second call must not send (N, N) again
    // 首帧前全部做完：12-12 起 warm_prepare 返回 0、放行原因 NONE，收尾（warm_finish 放库）交给补查工人组收工后的 notify（补查期间不放库，
    //   原先返回 1 由调用方当场 warm_finish，补查工人拿到被清成 nil 的拉取入口建管线中止）。返回 1 的旧口径同样认
    int done_all = all == 1 || atomic_load(&g_wp_why) == WARM_WHY_NONE;
    long fr = atomic_load(&g_t_front_runs), want = done_all ? N : fr;   // P：首帧前全部做完补整张清单；转后台的补首帧前领走的行（≥ 首帧前跑过的）
    for (int i = 0; i < 3000 && atomic_load(&g_t_pre) < want; i++) usleep(10000);
    long pre = atomic_load(&g_t_pre), bad = atomic_load(&g_t_pre_bad);
    printf("  P：首帧前跑过 %ld 行、放行后补查 %ld 条（期望 %s %ld）、放行前补查 %ld 次\n", fr, pre, all ? "=" : "≥", want, bad);
    int pok = bad == 0 && (fr > 0 || g_tick_first_ret == 1 || atomic_load(&g_wp_why) == WARM_WHY_NOMARK) && (done_all ? pre == N : pre >= fr);
    long calls = atomic_load(&g_tick_calls), full = atomic_load(&g_tick_full);
    printf("  enter_at=%d：返回 %d、原因 %d、调用 %ld 次、开始 (%ld, %ld)、(N, N) %ld 次、用时 %.2f s\n", enter_at, all, atomic_load(&g_wp_why), calls,
           atomic_load(&g_tick_first_done), atomic_load(&g_tick_first_total), full, (bp_now() - t0) / 1e9);
    int ok = atomic_load(&g_tick_first_done) == 0 && atomic_load(&g_tick_first_total) == N && full == 1;
    if (enter_at) ok = ok && all == 0 && atomic_load(&g_wp_why) == WARM_WHY_FRONT && calls >= 3;   // 前端放行（11-28 起与「玩家点了」分开记）
    else if (g_tick_first_ret == 1) { printf("  之后的启动：返回 %d、原因 %d、返回时问过前端 %ld 次、%.0f ms 后放行、放行时 (N, N) %ld 次\n", all, atomic_load(&g_wp_why), calls_at_back, back / 1e6, full_at_back);
        ok = ok && all == 0 && atomic_load(&g_wp_why) == WARM_WHY_LATER && calls_at_back == 1 && full_at_back == 0; }
    else if (getenv("T_WARM_NOMARK")) { printf("  没有首帧标记：返回 %d、原因 %d、返回时问过前端 %ld 次、%.0f ms 后放行、放行时 (N, N) %ld 次、通知前端 %ld 次\n", all, atomic_load(&g_wp_why), calls_at_back, back / 1e6, full_at_back, atomic_load(&g_tick_released));
        ok = ok && all == 0 && atomic_load(&g_wp_why) == WARM_WHY_NOMARK && calls_at_back == 1 && full_at_back == 0 && atomic_load(&g_tick_released) == 1; }
    else if (getenv("T_WARM_CAP") && g_tick_absent) { printf("  没有前端、上限：返回 %d、原因 %d、%.0f ms 后放行、后台接着编 %ld 行\n", all, atomic_load(&g_wp_why), back / 1e6, atomic_load(&g_warm_bg_after_cap));
        ok = ok && all == 0 && atomic_load(&g_wp_why) == WARM_WHY_LIMIT && full_at_back == 0 && atomic_load(&g_warm_bg_after_cap) > 0; }   // 到点放行 = 原因上限 + 放行时还没编完 + 后台接着编（11-09 原「< 250 ms」负载重时偶发红）
    else if (getenv("T_WARM_CAP")) { printf("  有前端、上限 100 ms：返回 %d、原因 %d、%.0f ms 后返回\n", all, atomic_load(&g_wp_why), back / 1e6);
        ok = ok && atomic_load(&g_wp_why) != WARM_WHY_LIMIT && (done_all || atomic_load(&g_wp_why) == WARM_WHY_TAIL); }
    else if (g_warm_mk) { printf("  首帧标记放行：返回 %d、原因 %d、%.0f ms 后放行、放行时 (N, N) %ld 次、通知前端 %ld 次\n", all, atomic_load(&g_wp_why), back / 1e6, full_at_back, atomic_load(&g_tick_released));
        ok = ok && all == 0 && atomic_load(&g_wp_why) == WARM_WHY_MARK && full_at_back == 0 && atomic_load(&g_tick_released) == 1; }
    else if (g_t_hold) { printf("  领完放行：返回 %d、原因 %d、%.0f ms 后放行、通知前端 %ld 次\n", all, atomic_load(&g_wp_why), back / 1e6, atomic_load(&g_tick_released));
        ok = ok && all == 0 && atomic_load(&g_wp_why) == WARM_WHY_TAIL && full_at_back == 0 && atomic_load(&g_tick_released) == 1; }   // 不等最后那行 = 原因 TAIL + 放行时那行还没编完（11-09 原「< 1 s」负载重时偶发红）
    else ok = ok && (done_all || atomic_load(&g_wp_why) == WARM_WHY_TAIL);
    if (!pok) printf("  ✗ P 不符\n");
    return !(ok && pok);
}
static int announce(int off) {   // in a child: C / D
    char dir[] = "/tmp/t_warmann_XXXXXX"; if (!mkdtemp(dir)) return 2;
    char p[300]; snprintf(p, sizeof p, "%s/shader_map.tsv", dir); FILE *f = fopen(p, "w"); if (!f) return 2; fclose(f); setenv("DM_NVN_SHMAP", p, 1);
    snprintf(p, sizeof p, "%s/pso_manifest.tsv", dir); f = fopen(p, "w"); if (!f) return 2;
    fputs("# seed\nS\t0000000000000001_b\t1\nS\t0000000000000002_b\t4\nC\t0000000000000003_b\n", f); fclose(f);
    setenv("DM_PSO_PREPARE", "1", 1); unsetenv("DM_PSO_USER"); unsetenv("DM_SAVE");
    if (off) setenv("DM_PSO_MANIFEST", "off", 1); else unsetenv("DM_PSO_MANIFEST");
    warm_announce();
    long calls = atomic_load(&g_tick_calls);
    printf("  宣告 %s：调用 %ld 次、首次 (%ld, %ld)\n", off ? "清单关" : "清单 3 行", calls, atomic_load(&g_tick_first_done), atomic_load(&g_tick_first_total));
    return off ? calls != 0 : !(calls == 1 && atomic_load(&g_tick_first_done) == 0 && atomic_load(&g_tick_first_total) == 3);
}
static int child_ann(int off) { fflush(stdout); pid_t p = fork(); if (!p) _exit(announce(off)); int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
static int child_cap(int absent) { fflush(stdout); pid_t p = fork(); if (!p) { g_tick_absent = absent; setenv("DM_PSO_PREPARE_MAX_MS", "100", 1); setenv("T_WARM_CAP", "1", 1); _exit(run(0)); } int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
static int child_default(const char *v) { fflush(stdout); pid_t p = fork(); if (!p) { if (v) setenv("DM_PSO_PREPARE", v, 1); else unsetenv("DM_PSO_PREPARE"); _exit(prepare_on() != (v ? 0 : 1)); } int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
static int child_tail(void) { fflush(stdout); pid_t p = fork(); if (!p) { g_t_hold = 1; _exit(run(0)); } int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
static int child_tail4(void) { fflush(stdout); pid_t p = fork(); if (!p) { g_t_hold = 1; setenv("DM_PSO_PREPARE_THREADS", "4", 1); _exit(run(0)); } int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
static int child_mark(void) { fflush(stdout); pid_t p = fork(); if (!p) { g_warm_mk = 1000; _exit(run(0)); } int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
static NSData *t_sk(int i) { pso_skey sk; memset(&sk, 0, sizeof sk); snprintf(sk.vs, sizeof sk.vs, "%016x_b", i); snprintf(sk.fs, sizeof sk.fs, "%016x_b", 100 + i); return [NSData dataWithBytes:&sk length:sizeof sk]; }
static int t_front_order(void) {   // O：在子进程里跑（DM_PSO_USER 与 pso_user 文件句柄是进程级的）
    NSMutableArray<WarmTask *> *ts = [NSMutableArray array];
    for (int i = 0; i < 6; i++) { WarmTask *t = [WarmTask new]; t->kind = 1; t->rs = [NSMutableArray arrayWithObject:t_sk(i)]; if (i == 3) [t->rs addObject:t_sk(7)]; [ts addObject:t]; }
    NSSet *marks = [NSSet setWithObjects:t_sk(1), t_sk(4), t_sk(9), nil]; long mk = -1;
    NSArray<WarmTask *> *o = warm_front_order(ts, marks, &mk); NSMutableString *ord = [NSMutableString string]; for (WarmTask *t in o) [ord appendFormat:@"%lu ", (unsigned long)[ts indexOfObjectIdenticalTo:t]];
    int bad = !(mk == 2 && [ord isEqualToString:@"1 4 0 2 3 5 "]);
    long mk7 = -1; NSArray *o7 = warm_front_order(ts, [NSSet setWithObject:t_sk(7)], &mk7); bad |= !(mk7 == 1 && o7[0] == ts[3]);   // 一行两把键、只中第二把
    long mk0 = -1; NSArray *o0 = warm_front_order(ts, [NSSet set], &mk0); bad |= !(mk0 == 0 && o0 == ts);
    char up[] = "/tmp/t_warmtick_user_XXXXXX"; int fd = mkstemp(up); if (fd < 0) return 2; close(fd); setenv("DM_PSO_USER", up, 1);
    atomic_store(&g_ffrec_st, 1); ffrec_frame(1); ffrec_frame(FFREC_FRAMES - 1); int st4 = atomic_load(&g_ffrec_st); ffrec_frame(FFREC_FRAMES); int st5 = atomic_load(&g_ffrec_st);
    // 首帧 0 可登记，相同内容换地址不重记，表扩容后原值仍在。
    for (int j = 0; j < 128; j++) ffrec_note(t_sk(j).bytes, (uint64_t)j);
    for (int j = 0; j < 128; j++) {
        NSData *key = t_sk(j); ffrec_note(key.bytes, (uint64_t)j + 500);
        bad |= (uintptr_t)nvn_hm_get(&g_ffrec, key.bytes) != (uintptr_t)j + 1;
    }
    bad |= g_ffrec.n != 128;
    ffrec_clear();
    ffrec_note(t_sk(1).bytes, 15); ffrec_note(t_sk(9).bytes, 6);
    ffrec_note(t_sk(1).bytes, 2); ffrec_note(t_sk(4).bytes, 5); ffrec_note(t_sk(1).bytes, 9);
    ffrec_step(2, NULL, nil, nil);
    bad |= g_ffrec.n != 0 || g_ffrec.slots != NULL;
    setenv("DM_PSO_MARK_FRAMES", "5", 1);
    NSString *txt = [NSString stringWithContentsOfFile:@(up) encoding:NSUTF8StringEncoding error:nil]; long fl = 0; NSMutableString *fr = [NSMutableString string];
    for (NSString *l in [txt componentsSeparatedByString:@"\n"]) if ([l hasPrefix:@"F\t"]) { fl++; NSArray *c = [l componentsSeparatedByString:@"\t"]; [fr appendFormat:@"%@ ", c.count == 3 ? c[2] : @"?"]; }
    long pl = -1; NSSet *back = nil; NSArray *pt = warm_parse_marks(@[@(up)], &pl, &back); unlink(up);
    NSSet *want = [NSSet setWithObjects:t_sk(1), t_sk(4), nil];
    bad |= !(fl == 3 && [fr isEqualToString:@"2 5 6 "] && [back isEqualToSet:want] && pl == 0 && pt.count == 0 && atomic_load(&g_ffrec_st) == 0 && st4 == 1 && st5 == 2);
    printf("  O：顺序「%s」（期望「1 4 0 2 3 5 」）、带标记 %ld 行（期望 2）；两把键中一把 %ld 行（期望 1）；空标记 %ld 行；写出 F 行 %ld（期望 3）、帧号「%s」（期望「2 5 6 」按先后）；N=5 读回 %lu 把（期望帧号 ≤5 的 2 把：%d）、清单行数 %ld（期望 0）；记录窗口 %d 帧：前一帧状态 %d（期望 1）、末帧 %d（期望 2）\n",
           ord.UTF8String, mk, mk7, mk0, fl, fr.UTF8String, (unsigned long)back.count, [back isEqualToSet:want], pl, FFREC_FRAMES, st4, st5);
    return bad;
}
// 同一个键在不同局可能有不同首用帧。用两个只有末字节不同的完整键，直接拼出期望的十六进制。
static int test_mark_batch(void) {
    char path[] = "/tmp/t_mark_batch_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return 2;
    close(fd);
    setenv("DM_PSO_USER", path, 1);
    pso_skey a = {0}, b = {0};
    ((uint8_t *)&a)[sizeof a - 1] = 0xab;
    ((uint8_t *)&b)[sizeof b - 1] = 0xcd;
    NSString *zeros = [@"" stringByPaddingToLength:2 * sizeof a - 2 withString:@"0" startingAtIndex:0];
    NSString *x = [zeros stringByAppendingString:@"ab"], *y = [zeros stringByAppendingString:@"cd"];
    NSString *original = [NSString stringWithFormat:@"# seed\nX\tother\nF\t%@\t0\nF\t%@\t0\nF\t%@\t063\nF\t%@\t63\nF\t%@\t64\textra\n",
                          x, x, x, x.uppercaseString, y];
    if (![original writeToFile:@(path) atomically:NO encoding:NSUTF8StringEncoding error:nil]) { unlink(path); return 2; }
    observed = pso_user_file();
    if (!observed || setvbuf(observed, NULL, _IOFBF, 16384)) { unlink(path); return 2; }
    // 刻意倒序，首用帧跨越同一位图的字边界。
    ffrec_note(&b, 64); ffrec_note(&a, 63);
    ffrec_commit();
    NSString *want = [original stringByAppendingFormat:@"F\t%@\t63\nF\t%@\t64\n", x, y];
    int first = [[NSData dataWithContentsOfFile:@(path)] isEqualToData:[want dataUsingEncoding:NSUTF8StringEncoding]];
    unsigned a1 = flushes;
    ffrec_note(&a, 0); ffrec_note(&b, 64);
    ffrec_commit();
    unsigned a2 = flushes - a1;
    ffrec_note(&a, 1800); ffrec_note(&b, 63);
    ffrec_commit();
    want = [want stringByAppendingFormat:@"F\t%@\t63\nF\t%@\t1800\n", y, x];
    unsigned a3 = flushes - a1 - a2;
    int second = [[NSData dataWithContentsOfFile:@(path)] isEqualToData:[want dataUsingEncoding:NSUTF8StringEncoding]];
    pso_user_record("C\tnew\n");
    want = [want stringByAppendingString:@"C\tnew\n"];
    int normal = [[NSData dataWithContentsOfFile:@(path)] isEqualToData:[want dataUsingEncoding:NSUTF8StringEncoding]];
    unsigned a4 = flushes - a1 - a2 - a3;
    observed = NULL;
    unlink(path);
    int bad = !first || !second || !normal || a1 != 1 || a2 || a3 != 1 || a4 != 1;
    printf("%s 首用标记：新批 / 全重复 / 换帧 / 普通行刷新 %u/%u/%u/%u（期望 1/0/1/1），关文件前逐字节一致 %d/%d/%d（期望 1/1/1）\n",
           bad ? "FAIL" : "PASS", a1, a2, a3, a4, first, second, normal);
    return bad;
}
static int child_batch(void) {
    fflush(stdout);
    pid_t p = fork();
    if (p < 0) return 2;
    if (!p) _exit(test_mark_batch());
    int st;
    if (waitpid(p, &st, 0) != p) return 2;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}
static int child_o(void) { fflush(stdout); pid_t p = fork(); if (!p) _exit(t_front_order()); int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
static int child_nomark(void) { fflush(stdout); pid_t p = fork(); if (!p) { unsetenv("DM_PSO_MARK_FRAMES"); setenv("T_WARM_NOMARK", "1", 1); _exit(run(0)); } int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
static int t_pb_scope(void) {
    NSMutableArray *a = [NSMutableArray array]; for (int i = 0; i < 1000; i++) [a addObject:[WarmTask new]];
    NSArray *m7 = pb_scope(a, 7), *p = pb_scope(a, 0), *s3 = pb_scope([a subarrayWithRange:NSMakeRange(0, 300)], 0);
    int ok = m7.count == 7 && m7[0] == a[0] && m7[6] == a[6] && p.count == 512 && p[511] == a[511] && s3.count == 300;
    printf("  S：带标记 7 行 → %lu（期望 7）；没有标记 → %lu（期望 512）；300 行没有标记 → %lu（期望 300）\n", (unsigned long)m7.count, (unsigned long)p.count, (unsigned long)s3.count);
    return !ok;
}
static int child_later(void) { fflush(stdout); pid_t p = fork(); if (!p) { g_tick_first_ret = 1; _exit(run(0)); } int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
static int child(int enter_at) { fflush(stdout); pid_t p = fork(); if (!p) _exit(run(enter_at)); int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0); alarm(120);
        char map[] = "/tmp/t_warmtick_XXXXXX"; int fd = mkstemp(map); if (fd < 0) return 2; close(fd); setenv("DM_NVN_SHMAP", map, 1);   // empty shader map: every key is skipped at once
        setenv("DM_PSO_PREPARE_THREADS", "1", 1);
        setenv("DM_PSO_MARK_FRAMES", "0", 1);   // 原口径各项：标记机制关（U 在子进程里去掉它）
        int a = child(2), b = child(0), e = child_cap(0), e2 = child_cap(1), g = child_tail(), g4 = child_tail4(), m = child_mark(), h = child_later(), u = child_nomark(), sc = t_pb_scope(), f = child_default(NULL) | child_default("0"); unlink(map);
        int c = child_ann(0), d = child_ann(1), o = child_o();
        o |= child_batch();
        printf("%s A 前端第 2 次周期调用返回 1 → 转后台、原因玩家、开始 (0, N)、后台编完 (N, N) 一次\n", a ? "✗" : "✓");
        printf("%s B 前端一直返回 0 → 全部编完再进（或只剩最后在编的一行时 TAIL 放行）、(N, N) 一次\n", b ? "✗" : "✓");
        printf("%s C 首帧前宣告：清单 3 行（另 1 行注释）→ 前端恰好一次 (0, 3)\n", c ? "✗" : "✓");
        printf("%s D 反证：DM_PSO_MANIFEST=off → 不宣告\n", d ? "✗" : "✓");
        printf("%s E 有前端、上限 100 ms、前端一直不放行 → 上限不放行（全部编完或 TAIL）、(N, N) 一次\n", e ? "✗" : "✓");
        printf("%s E2 没有前端、上限 100 ms → 到点放行、原因上限、剩下转后台编完\n", e2 ? "✗" : "✓");
        printf("%s F 缺省开（不设 DM_PSO_PREPARE → 开，=0 → 关）\n", f ? "✗" : "✓");
        printf("%s G 清单全部领走、最后一行编不完 → 不等它放行、原因 TAIL、通知前端一次、编完 (N, N) 一次\n", g ? "✗" : "✓");
        printf("%s G4 同 G、4 个工人（领空的工人把领行计数推过 N，12-10 真机放行后补查越界崩溃）→ 同 G 且补查不越界\n", g4 ? "✗" : "✓");
        printf("%s M 首帧标记：最前 1000 行带标记、前端一直返回 0 → 那些行领走就放行、原因 MARK、放行时没编完、通知前端一次、(N, N) 一次\n", m ? "✗" : "✓");
        printf("%s O 首帧标记读写与排序：带标记的按原序排最前、两把键中一把也算、空标记原样、写读回同一组\n", o ? "✗" : "✓");
        printf("%s H 之后的启动：前端开等第一拍放行 → 不进等待循环、原因 LATER、放行时还没编完、后台编完 (N, N) 一次\n", h ? "✗" : "✓");
        printf("%s U 没有首帧标记：不进等待循环、原因 NOMARK、放行时还没编完、通知前端一次、后台编完 (N, N) 一次\n", u ? "✗" : "✓");
        printf("%s S 预建范围：带标记建标记行、没有标记建前 512 行\n", sc ? "✗" : "✓");
        printf("%s t_nvn_warmtick：14 项，%d 项失败\n", a || b || c || d || e || e2 || f || g || g4 || m || o || h || u || sc ? "✗" : "✓", !!a + !!b + !!c + !!d + !!e + !!e2 + !!f + !!g + !!g4 + !!m + !!o + !!h + !!u + !!sc);
        return a || b || c || d || e || e2 || f || g || g4 || m || o || h || u || sc;
    }
}
