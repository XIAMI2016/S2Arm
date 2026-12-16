// 管线归档批量写回（pso_archive.h par_write_batch，11-06 马车8 卡预热：一条一个文件写回 ~95 ms/条，一局写不完、退出即丢、每次启动从零编）。
//   直接包含生产 nvn_mtl.m，在真 Metal 设备上编 70 条不同的计算管线（先编一遍 = 预热），一次放进待写队列再同步跑写回。期望（按 PAR_BATCH=32 手算）：
//   ① 写出 3 个批文件（32 + 32 + 6）、batches.tsv 70 行、每行指向在的文件；② 70 个键都能经 par_archive_for 取到归档，只准命中归档地建管线（FailOnBinaryArchiveMiss）70/70 成；
//   ③ 写成计数 +70、写失败 0。反证（构建规则另编 -DPAR_BATCH=1）：批文件 70 个，① 不符
#include "../gfx/nvn/nvn_mtl.m"
static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL setup %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
// ⑯ 的假归档：照 Metal 失败分支的两种坏法——不判空就写 *error（给 nil 即崩）、交回的指针是失效的（谁 retain 谁崩），返回 NO
static void **g_fake_slot;
@interface FakeArchive : NSObject @end
@implementation FakeArchive
- (BOOL)serializeToURL:(NSURL *)url error:(void **)e { (void)url; g_fake_slot = e; *e = (void *)0x10; return NO; }
@end
int main(void) { @autoreleasepool {
    g_dev = MTLCreateSystemDefaultDevice(); REQUIRE(g_dev);
    char tmpl[] = "/tmp/t_pso_batch.XXXXXX"; REQUIRE(mkdtemp(tmpl));
    g_par_dir = @(tmpl); g_par_have = [NSMutableSet set]; g_par_open = [NSMutableDictionary dictionary]; g_par_bmap = [NSMutableDictionary dictionary]; g_par_on = 1;
    enum { N = 70 }; NSMutableArray *descs = [NSMutableArray array], *keys = [NSMutableArray array];
    for (int i = 0; i < N; i++) {
        NSString *src = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void k(device float *b [[buffer(0)]], uint i [[thread_position_in_grid]]) { b[i] = b[i] * %d.0 + %d.0; }", i + 2, i];
        NSError *e = nil; id<MTLLibrary> lib = [g_dev newLibraryWithSource:src options:nil error:&e]; REQUIRE(lib);
        MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new]; d.computeFunction = [lib newFunctionWithName:@"k"];
        REQUIRE([g_dev newComputePipelineStateWithDescriptor:d options:0 reflection:nil error:&e]);   // 预热先编一遍
        [descs addObject:d]; [keys addObject:[NSString stringWithFormat:@"t-batch-%02d", i]];
    }
    uint64_t w0 = atomic_load(&g_par_written), f0 = atomic_load(&g_par_write_failed);
    pthread_mutex_lock(&g_par_mu); g_par_todo = [NSMutableArray array]; for (int i = 0; i < N; i++) [g_par_todo addObject:@[keys[i], descs[i]]]; g_par_writer = 1; pthread_mutex_unlock(&g_par_mu);
    par_writer();
    NSArray *names = [NSFileManager.defaultManager contentsOfDirectoryAtPath:g_par_dir error:nil];
    NSUInteger files = [names filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF BEGINSWITH 'batch-' AND SELF ENDSWITH '.metalarchive'"]].count;
    NSString *idx = [NSString stringWithContentsOfFile:[g_par_dir stringByAppendingPathComponent:@"batches.tsv"] encoding:NSUTF8StringEncoding error:nil];
    NSUInteger lines = 0, dangling = 0;
    for (NSString *ln in [idx componentsSeparatedByString:@"\n"]) { NSArray *c = [ln componentsSeparatedByString:@"\t"]; if (c.count != 2) continue; lines++;
        if (![NSFileManager.defaultManager fileExistsAtPath:[g_par_dir stringByAppendingPathComponent:c[1]]]) dangling++; }
    VERIFY(files == 3 && lines == N && dangling == 0, "① 批文件 %lu 个（期望 3）、索引 %lu 行（期望 70）、指向不存在文件 %lu 行（期望 0）", (unsigned long)files, (unsigned long)lines, (unsigned long)dangling);
    int got = 0;
    for (int i = 0; i < N; i++) { id<MTLBinaryArchive> a = par_archive_for(keys[i]); if (!a) continue;
        MTLComputePipelineDescriptor *d = [descs[i] copy]; d.binaryArchives = @[a]; NSError *e = nil;
        if ([g_dev newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:&e]) got++; }
    VERIFY(got == N, "② 只准命中归档地建管线 %d/%d", got, N);
    VERIFY(atomic_load(&g_par_written) - w0 == N && atomic_load(&g_par_write_failed) == f0, "③ 写成 +%llu（期望 70）、写失败 +%llu（期望 0）",
           (unsigned long long)(atomic_load(&g_par_written) - w0), (unsigned long long)(atomic_load(&g_par_write_failed) - f0));
    {   // ③b Metal 不收进归档的管线不算写盘失败（12-05：iPhone 上片元写深度、没有深度附件的管线归档拒收，原先报成红行「写不进这一批」）：
        //   片元写深度、颜色 R32Float、没有深度附件的渲染管线（运行时照样建得出），交写回。期望：写失败 +0；不进归档 + 写成 = 1（Metal 收不收由本机定，两条路都打出来）
        NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\nstruct V { float4 p [[position]]; };\nstruct F { float c [[color(0)]]; float d [[depth(any)]]; };\n"
                        "vertex V vs(uint i [[vertex_id]]) { V o; o.p = float4(float(i & 1), float(i >> 1), 0, 1); return o; }\n"
                        "fragment F fs(V in [[stage_in]]) { F o; o.c = in.p.x; o.d = 0.5; return o; }";
        NSError *e = nil; id<MTLLibrary> lib = [g_dev newLibraryWithSource:src options:nil error:&e]; REQUIRE(lib);
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new]; rd.vertexFunction = [lib newFunctionWithName:@"vs"]; rd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;   // 深度附件不设（Invalid）
        id rps = [g_dev newRenderPipelineStateWithDescriptor:rd error:&e];
        uint64_t wf = atomic_load(&g_par_write_failed), rf = atomic_load(&g_par_refused), ww = atomic_load(&g_par_written);
        par_write_batch(@[@[@"t-depth-noatt", rd]]);
        uint64_t dwf = atomic_load(&g_par_write_failed) - wf, drf = atomic_load(&g_par_refused) - rf, dww = atomic_load(&g_par_written) - ww;
        VERIFY(dwf == 0 && drf + dww == 1, "③b 片元写深度、没有深度附件（运行时建得出：%s）：写失败 +%llu（期望 0）、不进归档 +%llu、写成 +%llu（两者合计期望 1）",
               rps ? "是" : "否", (unsigned long long)dwf, (unsigned long long)drf, (unsigned long long)dww);
    }
    // 11-23：写归档不再留 .writing；「不再写」只认版本先验与崩溃处理器的真崩记录（⑬ ⑭）。老版本留下的标记（被划掉 / 内存超限 / 挂起被杀都会留）起局删掉、照常写
    NSString *wflag = [g_par_dir stringByAppendingPathComponent:PAR_WRITING];
    char t3[] = "/tmp/t_pso_dead3.XXXXXX"; REQUIRE(mkdtemp(t3));   // 老版本的全机标记放临时目录（par_dead_cleanup 按目录删，不碰本机真实的 Application Support）
    VERIFY(![NSFileManager.defaultManager fileExistsAtPath:wflag], "④ 写完 70 条：归档目录里没有 .writing 标记（新版不留）");
    // ⑤ 反证（原判据）：老版本写到一半被杀留下的标记（带版本行，原先据此从此不写）→ 起局删掉、照常写
    REQUIRE(([@"s2a-pso-writing 2 pid=1 batch-x\n" writeToFile:wflag atomically:NO encoding:NSUTF8StringEncoding error:nil]));
    par_check_dead_write();
    VERIFY(g_par_nowrite == 0 && ![NSFileManager.defaultManager fileExistsAtPath:wflag], "⑤ 老版本被杀留下的 .writing（没有真崩记录）：标记删掉、照常写（nowrite=%d，应 0）", g_par_nowrite);
    REQUIRE([@"batch-x" writeToFile:wflag atomically:NO encoding:NSUTF8StringEncoding error:nil]);   // 更老的无版本行标记
    par_check_dead_write();
    VERIFY(g_par_nowrite == 0 && ![NSFileManager.defaultManager fileExistsAtPath:wflag], "⑦ 更老的无版本行标记：同样删掉、照常写（nowrite=%d）", g_par_nowrite);
    // ⑥ #756 根修（11-23）：全机「写归档时真崩」标记不再停写——老版本留下的标记起局删掉、照常写；序列化失败不读 Metal 交回的 error（那个指针是坏的），只计数、这一批不写
    { char sd[1100]; snprintf(sd, sizeof sd, "%s/S2Arm", t3); mkdir(sd, 0755); snprintf(sd, sizeof sd, "%s/S2Arm/pso_archive_dead.txt", t3);
      REQUIRE(([@"Version 26.0 (Build 23A330)\n" writeToFile:@(sd) atomically:NO encoding:NSUTF8StringEncoding error:nil]));
      int del = par_dead_cleanup(@(t3)); par_check_dead_write();
      VERIFY(del == 1 && access(sd, F_OK) != 0 && g_par_nowrite == 0, "⑥a 老版本的全机真崩标记：起局删掉（删了 %d、还在 %d）、照常写（nowrite=%d，应 0）", del, access(sd, F_OK) == 0, g_par_nowrite); }
    { NSString *saved = g_par_dir; g_par_dir = [NSString stringWithFormat:@"%s/no-such-dir/pipelines", t3];   // 写不进的目录：序列化必失败
      uint64_t sf0 = atomic_load(&g_par_ser_failed), w2 = atomic_load(&g_par_written);
      par_write_batch(@[@[@"t-ser-fail", descs[3]]]);
      pthread_mutex_lock(&g_par_mu); BOOL had = [g_par_have containsObject:@"t-ser-fail"]; pthread_mutex_unlock(&g_par_mu);
      g_par_dir = saved;
      VERIFY(atomic_load(&g_par_ser_failed) == sf0 + 1 && atomic_load(&g_par_written) == w2 && !had,
             "⑥b 序列化失败（目录写不进）：不崩、没写成计数 +%llu（应 1）、写成 +%llu（应 0）、键没记成已写（%d，应 0）",
             (unsigned long long)(atomic_load(&g_par_ser_failed) - sf0), (unsigned long long)(atomic_load(&g_par_written) - w2), had); }
    // ⑥d 序列化失败不动已有归档（11-30 D-SKTJ）：归档目录只读时写一批 → 失败；已写的批文件与索引逐字节不变、没有残留 .tmp；目录恢复可写后同一批照写成、按键取得回
    { NSMutableDictionary *was = [NSMutableDictionary dictionary]; NSFileManager *fm = NSFileManager.defaultManager;
      for (NSString *n in [fm contentsOfDirectoryAtPath:g_par_dir error:nil]) was[n] = [NSData dataWithContentsOfFile:[g_par_dir stringByAppendingPathComponent:n]];
      uint64_t sf0 = atomic_load(&g_par_ser_failed), w3 = atomic_load(&g_par_written); REQUIRE(!chmod(g_par_dir.fileSystemRepresentation, 0555));
      par_write_batch(@[@[@"t-ser-ro", descs[4]]]);
      REQUIRE(!chmod(g_par_dir.fileSystemRepresentation, 0755));
      NSArray *now = [fm contentsOfDirectoryAtPath:g_par_dir error:nil]; int same = now.count == was.count;
      for (NSString *n in now) same &= [was[n] isEqualToData:[NSData dataWithContentsOfFile:[g_par_dir stringByAppendingPathComponent:n]]];
      VERIFY(was.count == 4 && same && atomic_load(&g_par_ser_failed) == sf0 + 1 && atomic_load(&g_par_written) == w3,
             "⑥d 序列化失败：已有 %lu 个文件（应 4：3 批 + 索引）逐字节不变 %d（应 1）、失败计数 +%llu（应 1）、写成 +%llu（应 0）", (unsigned long)was.count, same,
             (unsigned long long)(atomic_load(&g_par_ser_failed) - sf0), (unsigned long long)(atomic_load(&g_par_written) - w3));
      par_write_batch(@[@[@"t-ser-ro", descs[4]]]);
      VERIFY(atomic_load(&g_par_written) == w3 + 1 && par_archive_for(@"t-ser-ro"), "⑥d 下次照写：写成 +%llu（应 1）、按键取得回", (unsigned long long)(atomic_load(&g_par_written) - w3)); }
    g_par_nowrite = 1;   // 版本先验命中时（⑬）：par_note 不进待写队列
    pthread_mutex_lock(&g_par_mu); NSUInteger before = g_par_todo.count; pthread_mutex_unlock(&g_par_mu);
    par_note(@"t-after-dead-write", descs[0]);
    pthread_mutex_lock(&g_par_mu); NSUInteger after = g_par_todo.count; pthread_mutex_unlock(&g_par_mu);
    VERIFY(after == before, "⑥c 不写时 par_note 不进待写队列（%lu → %lu）", (unsigned long)before, (unsigned long)after);
    g_par_nowrite = 0; atomic_store(&g_par_closing, 0);
    // ⑳ 补编的先写（12-14）：预热记 3 条、补编记 2 条，交错着记。期望队列顺序 = 补编 2 条（按记的先后）在前、预热 3 条在后；限时写盘给足时间 → 剩 0、5 条都进归档
    { pthread_mutex_lock(&g_par_mu); REQUIRE(!g_par_todo.count); g_par_writer = 1; pthread_mutex_unlock(&g_par_mu);   // 当作写手在跑：par_note 不另起
      NSArray *in = @[@"t-w0", @"t-f0", @"t-w1", @"t-f1", @"t-w2"], *want = @[@"t-f0", @"t-f1", @"t-w0", @"t-w1", @"t-w2"]; NSMutableArray *got = [NSMutableArray array];
      for (NSUInteger i = 0; i < in.count; i++) { par_write_in_place = [in[i] hasPrefix:@"t-f"] ? 2 : 1; par_note(in[i], descs[10 + i]); } par_write_in_place = 0;
      pthread_mutex_lock(&g_par_mu); for (NSArray *it in g_par_todo) [got addObject:it[0]]; g_par_writer = 0; pthread_mutex_unlock(&g_par_mu);
      VERIFY([got isEqualToArray:want], "⑳a 待写顺序 %s，期望 %s", [got componentsJoinedByString:@","].UTF8String, [want componentsJoinedByString:@","].UTF8String);
      long left = par_flush_for(60000, "unit test"); int in5 = 0; for (NSString *k in in) in5 += [g_par_have containsObject:k];
      VERIFY(left == 0 && in5 == 5 && g_par_fill_n == 0, "⑳b 限时写盘时间够：剩 %ld（期望 0）、进归档 %d（期望 5）、补编计数归 %lu（期望 0）", left, in5, (unsigned long)g_par_fill_n); }
    // ㉑ 写盘卡住（占住写锁）→ 到点就返回，不陪它等：上限 200 ms，期望 200–1500 ms 之间回来、这一条没进归档；放开后它照常写完
    { pthread_mutex_lock(&g_par_mu); g_par_writer = 1; pthread_mutex_unlock(&g_par_mu); par_note(@"t-stuck", descs[15]); pthread_mutex_lock(&g_par_mu); g_par_writer = 0; pthread_mutex_unlock(&g_par_mu);
      pthread_mutex_lock(&g_par_wmu); uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); par_flush_for(200, "unit test, stuck"); double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
      pthread_mutex_lock(&g_par_mu); int had = [g_par_have containsObject:@"t-stuck"]; pthread_mutex_unlock(&g_par_mu); pthread_mutex_unlock(&g_par_wmu);
      int fin = 0; for (int i = 0; i < 1000 && !fin; i++) { usleep(10000); pthread_mutex_lock(&g_par_mu); fin = [g_par_have containsObject:@"t-stuck"]; pthread_mutex_unlock(&g_par_mu); }
      VERIFY(ms >= 190 && ms < 1500 && !had && fin, "㉑ 写盘卡住：%.0f ms 后返回（期望 200–1500）、当时没进归档 %d（期望 1）、放开后写完 %d（期望 1）", ms, !had, fin); }
    // ㉒ 剩的时间连一条都写不完 → 不取（不起写到一半的批）；每条 50 ms、剩 120 ms → 取 2 条
    { pthread_mutex_lock(&g_par_mu); for (int i = 0; i < 5; i++) [g_par_todo addObject:@[[NSString stringWithFormat:@"t-fit%d", i], descs[20 + i]]]; pthread_mutex_unlock(&g_par_mu);
      uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); atomic_store(&g_par_item_ns, 1000000000000ull); NSArray *none = par_take(now + 10000000000ull);
      atomic_store(&g_par_item_ns, 50000000000ull); NSArray *two = par_take(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 120000000000ull);
      VERIFY(!none && two.count == 2, "㉒ 一条都写不完取 %lu（期望 0）；够两条半取 %lu（期望 2）", (unsigned long)none.count, (unsigned long)two.count);
      pthread_mutex_lock(&g_par_mu); [g_par_todo removeAllObjects]; pthread_mutex_unlock(&g_par_mu); atomic_store(&g_par_item_ns, 0); }
    // ⑧ 正常收局（#618 / 12-14）：已记下的 2 条先写完再走（时间给足）、不留标记，下一局照常写
    pthread_mutex_lock(&g_par_mu); g_par_writer = 1; pthread_mutex_unlock(&g_par_mu); par_note(@"t-exit0", descs[16]); par_note(@"t-exit1", descs[17]); pthread_mutex_lock(&g_par_mu); g_par_writer = 0; pthread_mutex_unlock(&g_par_mu);
    g_par_exit_ms = 60000;
    s2a_pso_archive_exit();
    VERIFY([g_par_have containsObject:@"t-exit0"] && [g_par_have containsObject:@"t-exit1"], "⑧0 收局前把记下的写完：2 条都进归档");
    VERIFY(![NSFileManager.defaultManager fileExistsAtPath:wflag], "⑧ 写到一半正常收局：没有标记");
    par_check_dead_write();
    VERIFY(g_par_nowrite == 0, "⑨ 下一局起局：照常写（nowrite=%d）", g_par_nowrite);
    // 收局之后写线程再起一批（与收局赛跑输了的那一侧）：不写、不进队列
    uint64_t w1 = atomic_load(&g_par_written);
    par_write_batch(@[@[@"t-after-exit", descs[1]]]);
    VERIFY(![NSFileManager.defaultManager fileExistsAtPath:wflag] && atomic_load(&g_par_written) == w1, "⑩ 收局后起的一批：不留标记、不写（写成 +%llu）", (unsigned long long)(atomic_load(&g_par_written) - w1));
    pthread_mutex_lock(&g_par_mu); before = g_par_todo.count; pthread_mutex_unlock(&g_par_mu);
    par_note(@"t-after-exit-note", descs[2]);
    pthread_mutex_lock(&g_par_mu); after = g_par_todo.count; pthread_mutex_unlock(&g_par_mu);
    VERIFY(after == before, "⑪ 收局后 par_note 不进待写队列（%lu → %lu）", (unsigned long)before, (unsigned long)after);
    { char cmd[256]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", t3); system(cmd); }
    [NSFileManager.defaultManager removeItemAtPath:g_par_dir error:nil];
    // ⑬ #756 版本先验（期望按玩家诊断定的区间手写）：iOS 18.0–18.3 不写；18.4、17.7、26.0 与非 iOS 的 18.2 照写
    VERIFY(par_os_gate(1, 18, 0) && par_os_gate(1, 18, 3) && !par_os_gate(1, 18, 4) && !par_os_gate(1, 17, 7) && !par_os_gate(1, 26, 0) && !par_os_gate(0, 18, 2),
           "⑬ 版本先验：iOS 18.0 / 18.3 不写，18.4 / 17.7 / 26.0 / 非 iOS 18.2 照写");
    // ⑬b macOS 同代（D-K7DM 15.2、D-TWC9 15.3.1、D-694R 15.3 每局崩在 airntSerializeToURL）：15.0 / 15.2 / 15.3 不写；15.4、15.6、14.7、26.0、27.3 照写；iOS 15.2 照写
    VERIFY(par_os_gate(0, 15, 0) && par_os_gate(0, 15, 2) && par_os_gate(0, 15, 3) && !par_os_gate(0, 15, 4) && !par_os_gate(0, 15, 6) && !par_os_gate(0, 14, 7)
           && !par_os_gate(0, 26, 0) && !par_os_gate(0, 27, 3) && !par_os_gate(1, 15, 2),
           "⑬b 版本先验：macOS 15.0 / 15.2 / 15.3 不写，15.4 / 15.6 / 14.7 / 26.0 / 27.3 与 iOS 15.2 照写");
    // ⑭ 不再有「全机学习」：只剩版本先验（⑬）决定不写；非 18.0–18.3 的系统一律照写
    VERIFY(!par_gate_or_learned(1, 26, 0) && !par_gate_or_learned(1, 27, 2) && !par_gate_or_learned(0, 15, 7) && par_gate_or_learned(1, 18, 2) && par_gate_or_learned(0, 15, 3),
           "⑭ 只有版本先验：iOS 26.0 / 27.2、macOS 15.7 照写，iOS 18.2、macOS 15.3 不写");
    // ⑮ 写归档崩溃现场（D-SKTJ：崩在 Metal serializeToURL 里）：一批的内容与目标路径状态先写进静态缓冲，崩溃处理器只在「正在序列化、且崩的就是写盘线程」时原样写出。
    //   期望按规则手写：两条计算管线 → 首行「2 条（渲染 0、网格 0、计算 2」、各一行「计算 」；目录在且可写、临时文件不在
    { char buf[3072], cd[] = "/tmp/t_pso_crumb.XXXXXX"; REQUIRE(mkdtemp(cd)); NSString *cdir = @(cd), *tmp = [cdir stringByAppendingPathComponent:@"t-crumb.metalarchive.tmp"];
      size_t n = par_crumb_fill(buf, sizeof buf, @"t-crumb.metalarchive", @[@[@"aaaaaaaaaaaaaaaa", descs[0]], @[@"bbbbbbbbbbbbbbbb", descs[1]]], cdir, tmp);
      NSString *t = [[NSString alloc] initWithBytes:buf length:n encoding:NSUTF8StringEncoding];
      NSUInteger lines = [t componentsSeparatedByString:@"\n"].count - 1, comp = [t componentsSeparatedByString:@" 计算 "].count - 1;
      VERIFY(t && [t containsString:@"2 条（渲染 0、网格 0、计算 2"] && comp == 2 && [t containsString:@"目录在可写"] && [t containsString:@"临时文件不在"] && lines == 4,
             "⑮a 一批的现场：%lu 行（期望 4）、计算行 %lu（期望 2）、目录在可写、临时文件不在", (unsigned long)lines, (unsigned long)comp);
      int fd[2]; REQUIRE(!pipe(fd)); fcntl(fd[0], F_SETFL, O_NONBLOCK);
      memcpy(g_par_crumb, buf, n); atomic_store(&g_par_crumb_n, n); g_par_ser_thr = pthread_self(); atomic_store(&g_par_in_ser, 1);
      s2a_par_crash_dump(fd[1]); char rb[4096]; ssize_t r1 = read(fd[0], rb, sizeof rb);
      __block ssize_t r2 = -2; dispatch_semaphore_t done = dispatch_semaphore_create(0); int rfd = fd[0], wfd = fd[1];   // 别的线程崩（写盘线程恰好在写）：不写
      dispatch_async(dispatch_get_global_queue(0, 0), ^{ s2a_par_crash_dump(wfd); char x[16]; r2 = read(rfd, x, sizeof x); dispatch_semaphore_signal(done); });
      dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
      atomic_store(&g_par_in_ser, 0); s2a_par_crash_dump(fd[1]); char y[16]; ssize_t r3 = read(fd[0], y, sizeof y);   // 不在序列化里：不写
      close(fd[0]); close(fd[1]);
      static const char head[] = "[s2a] 【红】 崩在 Metal 的管线归档序列化里（serializeToURL），正在写的这一批：\n";
      VERIFY(r1 == (ssize_t)(sizeof head - 1 + n) && !memcmp(rb, head, sizeof head - 1) && !memcmp(rb + sizeof head - 1, buf, n) && r2 < 0 && r3 < 0,
             "⑮b 崩溃转储：写盘线程在序列化时写出 %zd 字节（期望 %zu：首行 + 这一批逐字节）；别的线程 %zd、不在序列化里 %zd（期望都没有可读）", r1, sizeof head - 1 + n, r2, r3);
      rmdir(cd); }
    // ⑯ D-SKTJ / D-A2PJ：序列化失败时 Metal 不判空就碰 *error → 必须给真槽位；交回的指针失效 → 不能 retain / 读。期望：不崩、返回 NO、槽位非空
    { BOOL r; @autoreleasepool { r = par_serialize((id<MTLBinaryArchive>)[FakeArchive new], @"/tmp/t-fake.metalarchive"); }
      VERIFY(!r && g_fake_slot, "⑯ 序列化失败：error 给了真槽位（%d，应 1）、失效指针没人碰、返回 %d（应 0）", g_fake_slot != NULL, r); }
    // ⑰ 写归档只删自己的临时目录（11-30）：有包名的 Mac 宿主只看自己包名下的；写的期间别的程序在共用目录新建的必须留着，自己目录里新出现的删掉、之前就在的留着。
    //   没有包名的照旧看共用目录；容器里（iPhone）两处都是自己的
    { char gt[] = "/tmp/t_ga.XXXXXX"; REQUIRE(mkdtemp(gt)); NSString *base = [@(gt) stringByResolvingSymlinksInPath]; NSFileManager *fm = NSFileManager.defaultManager;
      NSString *own = [base stringByAppendingPathComponent:@"t.app/com.apple.gpuarchiver"], *sh = [base stringByAppendingPathComponent:@"com.apple.gpuarchiver"];
      NSArray *app = par_ga_dirs_of(@[base], @"t.app", 0), *bare = par_ga_dirs_of(@[base], nil, 0), *ios = par_ga_dirs_of(@[base], @"t.app", 1);
      VERIFY(app.count == 1 && [app[0][@"path"] hasSuffix:@"/t.app/com.apple.gpuarchiver"] && bare.count == 1 && ![bare[0][@"path"] containsString:@"t.app"] && ios.count == 2,
             "⑰a 看哪些目录：有包名的 Mac %lu 处（应 1，包名下）、没有包名 %lu 处（应 1，共用）、容器里 %lu 处（应 2）", (unsigned long)app.count, (unsigned long)bare.count, (unsigned long)ios.count);
      NSArray *was = par_ga_dirs(); g_par_ga_dirs = app;
      for (NSString *d in @[own, sh]) REQUIRE([fm createDirectoryAtPath:[d stringByAppendingPathComponent:@"gpuarchiver-old"] withIntermediateDirectories:YES attributes:nil error:nil]);
      NSSet *before = par_ga_list(0);
      for (NSString *d in @[own, sh]) REQUIRE([fm createDirectoryAtPath:[d stringByAppendingPathComponent:@"gpuarchiver-new"] withIntermediateDirectories:YES attributes:nil error:nil]);
      par_ga_remove_new(before); g_par_ga_dirs = was;
      int o1 = [fm fileExistsAtPath:[own stringByAppendingPathComponent:@"gpuarchiver-old"]], o2 = [fm fileExistsAtPath:[own stringByAppendingPathComponent:@"gpuarchiver-new"]],
          s1 = [fm fileExistsAtPath:[sh stringByAppendingPathComponent:@"gpuarchiver-old"]], s2 = [fm fileExistsAtPath:[sh stringByAppendingPathComponent:@"gpuarchiver-new"]];
      VERIFY(o1 && !o2 && s1 && s2, "⑰b 自己目录：原有的留 %d（应 1）、新出现的留 %d（应 0）；共用目录：原有的留 %d、旁路进程新建的留 %d（应 1、1）", o1, o2, s1, s2);
      [fm removeItemAtPath:base error:nil]; }
    if (failures) { printf("✗ t_nvn_pso_batch：%u 项里 %u 项不符\n", checks, failures); return 1; }
    printf("✓ t_nvn_pso_batch：%u 项全过（70 条管线写成 3 个批文件，按键全部取回；老版本的 .writing 与全机真崩标记都删掉、照常写；序列化失败不读 error、只计数；正常收局不留标记）\n", checks); return 0;
} }
