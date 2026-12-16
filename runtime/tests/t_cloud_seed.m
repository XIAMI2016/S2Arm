// 云端管线种子（ios/cloud_seed.m）单测：下载站 g/<号>.pso.tsv.gz → pso_cloud.tsv。下载站换成本地目录（S2A_PATCH_BASE=file://…），不联网。期望按规则手写：
//   ① 流式解压：表头 + 「# etag: …」+ 原文原样、缺行尾补换行；etag 空 / 含换行不写那一行；截断的包、不是 gzip 的包 → -1 且不留输出
//   ② 取到写进 <docs>/games/<号>/wire/<号>/pso_cloud.tsv ③ 表已在、开局（force 0）也比对：内容变了换掉、相同不改写；导入（force 1）重取
//   ④ 不是多款容器里的款（games/<号> 不在）不取 ⑤ 解不开的包：已有的表留着 ⑥ ETag 记在表头第二行、读回原样
//   ⑦ 压缩后 5 MB 的包照收（原先上限 4 MB，11-29 0400486024DEC000 5.1 MB 整包被拒）⑧ 本地下载站没有这款（取不到）：已有表留着
//   ⑪ s2a_cloud_seed_wait：收尾前等不到、等到时表已换好
#import <Foundation/Foundation.h>
#include <zlib.h>
#include <unistd.h>
#include "cloud_seed.h"

#define CHECK(...) do { if (!(__VA_ARGS__)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); exit(1); } } while (0)

static NSData *gz(NSData *raw) {
    z_stream z; memset(&z, 0, sizeof z); CHECK(deflateInit2(&z, 6, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    NSMutableData *o = [NSMutableData dataWithLength:raw.length + raw.length / 100 + 1024];
    z.next_in = (Bytef *)raw.bytes; z.avail_in = (uInt)raw.length; z.next_out = o.mutableBytes; z.avail_out = (uInt)o.length;
    CHECK(deflate(&z, Z_FINISH) == Z_STREAM_END); o.length = z.total_out; deflateEnd(&z); return o;
}
static NSData *u8(NSString *s) { return [s dataUsingEncoding:NSUTF8StringEncoding]; }
static NSString *rd(NSString *p) { return [NSString stringWithContentsOfFile:p encoding:NSUTF8StringEncoding error:nil]; }
static NSString *wait_file(NSString *p, NSString *unlike) {   // 后台取：等文件出现（或内容变了），至多 10 秒
    for (int i = 0; i < 200; i++) { NSString *s = rd(p); if (s && ![s isEqual:unlike]) return s; usleep(50000); }
    return nil;
}

int main(void) { @autoreleasepool {
    NSString *G = @"0100A3501946E000";
    NSString *body = @"# source: repo=https://example.invalid/x commit=abc\nC\td50c4ec744149865_b\nR\t3138\nS\tab12cd34ef567890_b\t1";   // 末行没有行尾换行
    NSString *head = [NSString stringWithFormat:@"# Cloud pipeline seed for %@ (download site g/%@.pso.tsv.gz; rows as in pso_user.tsv)\n", G, G];
    NSString *want = [NSString stringWithFormat:@"%@%@\n", head, body];
    NSData *pack = gz(u8(body));

    NSString *root = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"t_cloud_seed_%d", getpid()]];
    NSFileManager *fm = NSFileManager.defaultManager; [fm removeItemAtPath:root error:nil];
    NSString *site = [root stringByAppendingPathComponent:@"site"], *docs = [root stringByAppendingPathComponent:@"Documents"];
    CHECK([fm createDirectoryAtPath:[site stringByAppendingPathComponent:@"g"] withIntermediateDirectories:YES attributes:nil error:nil]);

    // ① 纯函数：流式解压
    NSString *gp = [root stringByAppendingPathComponent:@"in.gz"], *op = [root stringByAppendingPathComponent:@"out.tsv"]; long long n = -1;
    CHECK([pack writeToFile:gp atomically:YES]);
    CHECK(s2a_cloud_seed_inflate(gp.UTF8String, op.UTF8String, G.UTF8String, "\"abc-1\"", &n) == 0 && n == (long long)u8(body).length);
    NSString *we = [NSString stringWithFormat:@"%@# etag: \"abc-1\"\n%@\n", head, body];
    CHECK([rd(op) isEqual:we]);
    CHECK(s2a_cloud_seed_inflate(gp.UTF8String, op.UTF8String, G.UTF8String, NULL, &n) == 0 && [rd(op) isEqual:want]);
    CHECK(s2a_cloud_seed_inflate(gp.UTF8String, op.UTF8String, G.UTF8String, "x\ny", &n) == 0 && [rd(op) isEqual:want]);
    CHECK([[pack subdataWithRange:NSMakeRange(0, pack.length - 6)] writeToFile:gp atomically:YES]);   // 截断
    CHECK(s2a_cloud_seed_inflate(gp.UTF8String, op.UTF8String, G.UTF8String, NULL, &n) == -1 && ![fm fileExistsAtPath:op]);
    CHECK([u8(@"not gzip at all, not gzip") writeToFile:gp atomically:YES]);
    CHECK(s2a_cloud_seed_inflate(gp.UTF8String, op.UTF8String, G.UTF8String, NULL, &n) == -1 && ![fm fileExistsAtPath:op]);

    // ⑥ ETag 读回原样；没记过的表 / 空读回 nil
    CHECK([s2a_cloud_seed_etag(u8(we)) isEqual:@"\"abc-1\""] && !s2a_cloud_seed_etag(u8(want)) && !s2a_cloud_seed_etag(nil));

    NSString *site_g = [NSString stringWithFormat:@"%@/g/%@.pso.tsv.gz", site, G];
    CHECK([pack writeToFile:site_g atomically:YES]);
    setenv("S2A_PATCH_BASE", [NSURL fileURLWithPath:site].absoluteString.UTF8String, 1);
    NSString *seed = [NSString stringWithFormat:@"%@/games/%@/wire/%@/pso_cloud.tsv", docs, G, G];

    // ④ games/<号> 不在：不取
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 1); usleep(500000);
    CHECK(![fm fileExistsAtPath:seed]);

    // ② 多款容器里的款：取到写进 wire/<号>/pso_cloud.tsv（程序号小写传入也落到大写目录）
    CHECK([fm createDirectoryAtPath:[NSString stringWithFormat:@"%@/games/%@", docs, G] withIntermediateDirectories:YES attributes:nil error:nil]);
    s2a_cloud_seed_fetch(docs.UTF8String, G.lowercaseString.UTF8String, 0);
    CHECK([wait_file(seed, nil) isEqual:want]);

    // ③ 表已在、开局（force 0）也比对：本地目录当下载站没有 ETag → 整份取、内容不同就换掉；内容相同不改写（修改时刻不变）；导入（force 1）重取
    CHECK([@"# local\n" writeToFile:seed atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 0);
    CHECK([wait_file(seed, @"# local\n") isEqual:want]);
    NSDate *m0 = [fm attributesOfItemAtPath:seed error:nil].fileModificationDate; usleep(1100000);
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 0); usleep(800000);
    CHECK([[fm attributesOfItemAtPath:seed error:nil].fileModificationDate isEqual:m0]);
    CHECK([@"# local\n" writeToFile:seed atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 1);
    CHECK([wait_file(seed, @"# local\n") isEqual:want]);

    // ⑦ 压缩后 5 MB 的包照收：5 MB 随机字节的十六进制当一行（压缩约一半）→ 原文 10 MB 以上、包大于 5 MB；表 = 表头 + 原文
    NSMutableData *rnd = [NSMutableData dataWithLength:(5u << 20) + (1u << 18)]; arc4random_buf(rnd.mutableBytes, rnd.length);
    NSMutableString *big = [NSMutableString stringWithCapacity:rnd.length * 2 + 16]; [big appendString:@"S\t"];
    const uint8_t *rb = rnd.bytes; for (NSUInteger i = 0; i < rnd.length; i++) [big appendFormat:@"%02x", rb[i]];
    [big appendString:@"\n"];
    NSData *bigz = gz(u8(big)); CHECK(bigz.length > (5u << 20));
    CHECK([bigz writeToFile:site_g atomically:YES]);
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 1);
    NSString *bs = wait_file(seed, want);
    CHECK(bs && [bs isEqual:[head stringByAppendingString:big]]);

    // ⑤ 包坏了：已有的表留着
    CHECK([u8(@"broken") writeToFile:site_g atomically:YES]);
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 1); usleep(800000);
    CHECK([rd(seed) isEqual:bs]);

    // ⑧ 下载站没有这款：本地目录取不到文件（file:// 报错，不是 404）→ 已有表留着（真下载站 404 记空表由真机局核）
    CHECK([fm removeItemAtPath:site_g error:nil]);
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 1); usleep(800000);
    CHECK([rd(seed) isEqual:bs]);

    // ⑨ 同一款连发两次取（起局时「开这一款」与「游戏库出现」各取一次，D-467Y / D-782R 写不进）：第二次跳过（只取一份）；表 = 新包；wire 目录不留 .part 残文件
    NSString *body2 = @"S\tcafe0000beef1111_b\t1\n";
    CHECK([gz(u8(body2)) writeToFile:site_g atomically:YES]);
    int sk0 = s2a_cloud_seed_skipped();
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 1); s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 1);
    CHECK(s2a_cloud_seed_skipped() == sk0 + 1);
    CHECK([wait_file(seed, bs) isEqual:[head stringByAppendingString:body2]]);
    usleep(300000);
    NSArray *left = [[fm contentsOfDirectoryAtPath:seed.stringByDeletingLastPathComponent error:nil] filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF CONTAINS '.part'"]];
    CHECK(left.count == 0);
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 1); usleep(800000);   // 上一份取完已移出集合：再取不算跳过
    CHECK(s2a_cloud_seed_skipped() == sk0 + 1);

    // ⑩ 新表一可见就不算在取（12-07 门禁时红时绿：原先改名后还要写日志、调预热回调才移出集合，看到新表马上再取会被当重复跳过）：
    //   改名后人为拖 1.5 秒再收尾，看到新表立刻改本机表再取（开局比对）→ 必须照取、换回下载站那份，不算跳过
    NSString *body3 = @"S\tfeed2222face3333_b\t1\n", *want3 = [head stringByAppendingString:body3];
    CHECK([gz(u8(body3)) writeToFile:site_g atomically:YES]);
    setenv("S2A_CLOUD_SEED_TEST_LAG_MS", "1500", 1);
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 1);
    unsetenv("S2A_CLOUD_SEED_TEST_LAG_MS");
    CHECK([wait_file(seed, [head stringByAppendingString:body2]) isEqual:want3]);
    int sk1 = s2a_cloud_seed_skipped();
    CHECK([@"# local\n" writeToFile:seed atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 0);
    CHECK(s2a_cloud_seed_skipped() == sk1);
    CHECK([wait_file(seed, @"# local\n") isEqual:want3]);
    usleep(1600000);   // 等拖着的那份收尾，免得删目录时它还在写日志

    // ⑪ 等收尾（s2a_cloud_seed_wait，手机出包段 7 读种子前用）：改名后人为拖 1.5 秒再收尾 → 0.2 秒内等不到（1）；等到（0）时表必须已是新包（不再轮询文件）；
    //   没有在取的立即 0（程序号大小写不分）；程序号不对 -1
    NSString *body4 = @"S\t0123456789abcdef_b\t1\n", *want4 = [head stringByAppendingString:body4];
    CHECK([gz(u8(body4)) writeToFile:site_g atomically:YES]);
    setenv("S2A_CLOUD_SEED_TEST_LAG_MS", "1500", 1);
    s2a_cloud_seed_fetch(docs.UTF8String, G.UTF8String, 1);
    unsetenv("S2A_CLOUD_SEED_TEST_LAG_MS");
    CHECK(s2a_cloud_seed_wait(G.UTF8String, 0.2) == 1);
    CHECK(s2a_cloud_seed_wait(G.lowercaseString.UTF8String, 10) == 0);
    CHECK([rd(seed) isEqual:want4]);
    CHECK(s2a_cloud_seed_wait(G.UTF8String, 0) == 0 && s2a_cloud_seed_wait("0100", 1) == -1);

    [fm removeItemAtPath:root error:nil];
    printf("✓ t_cloud_seed：流式解压（etag 行、补行尾、截断 / 非 gzip 不留输出）、写进各款 wire 目录、开局比对 / 导入重取、相同不改写、5 MB 包照收、单款不取、坏包不覆盖、新表可见即可再取、等收尾即见新表（联网 304 / 404 由真下载站实测）\n");
    return 0;
} }
