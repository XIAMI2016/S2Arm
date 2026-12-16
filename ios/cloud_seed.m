// 云端管线种子（11-25）：手机直导 .s2arm 的款不经电脑出包，包里的预热种子表是导出那一刻的（常为只有表头的空表），首局场景里的管线全在提交线程现编、卡顿。
//   电脑出包时会把云端这款的管线种子并进随包种子表（pack/jobs/patches.py seed_sources → pack/stage_direct_seed.sh）；手机直导没有这一步，这里补上：
//   导入这一款 / 开局时，按程序号取下载站 g/<程序号>.pso.tsv.gz（这款全部管线种子拼成的一份 pso_user.tsv 格式文本，gzip；tools/patch_pack.py 出），
//   下载到盘、边解压边写成 <各款文档>/wire/<程序号>/pso_cloud.tsv（与本机清单 pso_user.tsv 同目录、同行格式），宿主预热时作第二张清单读
//   （graphics/nvn/gfx/nvn/nvn_mtl.m warm_paths；别的版本的键、旧结构的行、格式不合法的行由 warm_parse 按本包库滤掉，第 1 代键经 key_alias.tsv 换代）。
//   不经内存整份解开（11-29）：原先取统一包 g/<程序号>.json.gz 整份解开再解析，0400486024DEC000 5.1 MB 的包解开 119 MB、起局时峰值 432 MB，
//   现在下载任务直接落盘、zlib 按 256 KB 一块解压写出，峰值与包大小无关。
//   云端这款没有种子（404）：写一张只有表头的表。导入时总是重取（新导入的包可能换了版本）。
//   开局 / 游戏库出现（force 0）本机已有表也要问一次（D-HA7S：下载站删掉的坏管线行原先永远到不了已有表的手机）：表里记着上次的 ETag
//   （第二行「# etag: …」），带 If-None-Match 问，没变（304）什么都不做；变了才取，内容与本机不同才换掉并交给直连层另起一批预热。
//   联网失败 / 解不开：什么都不写（已有的表留着），只记日志，开局照常、不等它。
#import <Foundation/Foundation.h>
#include <zlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include "cloud_seed.h"
#include <dlfcn.h>
#include <os/lock.h>
#include <errno.h>
#include <string.h>

#ifndef S2A_UNIT_TEST
#include "../runtime/src/native.h"
#else
#define LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif

static NSString *const kBase = @"https://dl.s2arm.com/patches/v2";   // 同 pack/jobs/patches.py BASE
// 防异常的安全阀（同 pack/jobs/patches.py MAX_BYTES）：压缩后 64 MB、解开后 1 GB。原先 4 MB，11-29 0400486024DEC000 5.1 MB、0100F2C0115B6000 4.7 MB 的包整包被拒
static const off_t kMaxBytes = 64 << 20, kMaxRaw = (off_t)1 << 30;

// 表里记的 ETag：第二行「# etag: <原样>」（s2a_cloud_seed_with_etag 写）。没有 = nil
NSString *s2a_cloud_seed_etag(NSData *tsv) {
    NSString *t = tsv ? [[NSString alloc] initWithData:[tsv subdataWithRange:NSMakeRange(0, MIN(tsv.length, (NSUInteger)4096))] encoding:NSUTF8StringEncoding] : nil;
    NSArray<NSString *> *ls = [t componentsSeparatedByString:@"\n"];
    if (ls.count < 3 || ![ls[1] hasPrefix:@"# etag: "]) return nil;
    NSString *e = [ls[1] substringFromIndex:8]; return e.length ? e : nil;
}
static int write_all(int fd, const void *p, size_t n) {
    for (const char *c = p; n; ) { ssize_t w = write(fd, c, n); if (w <= 0) return -1; c += w; n -= (size_t)w; }
    return 0;
}

int s2a_cloud_seed_inflate(const char *gz_path, const char *out_path, const char *gid, const char *etag, long long *bytes) {
    *bytes = 0;
    int in = open(gz_path, O_RDONLY); if (in < 0) return -1;
    struct stat st; if (fstat(in, &st) || st.st_size > kMaxBytes) { close(in); return -1; }
    int out = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (out < 0) { close(in); return -1; }
    char head[512]; int hn = snprintf(head, sizeof head, "# Cloud pipeline seed for %s (download site g/%s.pso.tsv.gz; rows as in pso_user.tsv)\n", gid, gid);
    int rc = write_all(out, head, (size_t)hn);
    if (!rc && etag && *etag && !strpbrk(etag, "\r\n")) { hn = snprintf(head, sizeof head, "# etag: %s\n", etag); rc = hn > 0 && (size_t)hn < sizeof head ? write_all(out, head, (size_t)hn) : 0; }
    z_stream z; memset(&z, 0, sizeof z);
    if (!rc && inflateInit2(&z, 16 + MAX_WBITS) != Z_OK) rc = -1;
    enum { CH = 256 << 10 };
    unsigned char *ib = malloc(CH), *ob = malloc(CH); int zr = Z_OK; long long raw = 0; unsigned char last = '\n';
    if (!ib || !ob) rc = -1;
    while (!rc && zr != Z_STREAM_END) {
        ssize_t n = read(in, ib, CH); if (n <= 0) { rc = -1; break; }   // 没读到流尾就没了 = 截断
        z.next_in = ib; z.avail_in = (uInt)n;
        while (!rc && z.avail_in && zr != Z_STREAM_END) {
            z.next_out = ob; z.avail_out = CH;
            zr = inflate(&z, Z_NO_FLUSH);
            if (zr != Z_OK && zr != Z_STREAM_END) { rc = -1; break; }
            size_t got = CH - z.avail_out;
            if (got) { raw += (long long)got; last = ob[got - 1]; if (raw > kMaxRaw || write_all(out, ob, got)) rc = -1; }
        }
    }
    if (!rc && last != '\n') rc = write_all(out, "\n", 1);   // 缺行尾补换行
    inflateEnd(&z); free(ib); free(ob); close(in);
    if (close(out)) rc = -1;
    if (rc) unlink(out_path); else *bytes = raw;
    return rc;
}

// 两个文件内容是否相同（映射着比，不读进常驻内存）
static int same_file(const char *a, const char *b) {
    int fa = open(a, O_RDONLY), fb = open(b, O_RDONLY), same = 0; struct stat sa, sb;
    if (fa >= 0 && fb >= 0 && !fstat(fa, &sa) && !fstat(fb, &sb) && sa.st_size == sb.st_size) {
        if (!sa.st_size) same = 1;
        else {
            void *pa = mmap(NULL, (size_t)sa.st_size, PROT_READ, MAP_PRIVATE, fa, 0), *pb = mmap(NULL, (size_t)sb.st_size, PROT_READ, MAP_PRIVATE, fb, 0);
            if (pa != MAP_FAILED && pb != MAP_FAILED) same = !memcmp(pa, pb, (size_t)sa.st_size);
            if (pa != MAP_FAILED) munmap(pa, (size_t)sa.st_size);
            if (pb != MAP_FAILED) munmap(pb, (size_t)sb.st_size);
        }
    }
    if (fa >= 0) close(fa);
    if (fb >= 0) close(fb);
    return same;
}

// 各款文档 = <容器 Documents>/games/<程序号>（pack_apply.c 同拼法），宿主 wire/<程序号> 按 %016llX 大写（graphics/nvn/host_adapt.m）
static NSString *seed_path(const char *docs, NSString *g) {
    return [NSString stringWithFormat:@"%s/games/%@/wire/%@/pso_cloud.tsv", docs, g, g];
}

// 同一款同时只取一份（D-467Y / D-782R「收 N 字节 【红】写不进」：起局时「开这一款」与「游戏库出现、按需补取」两处各取一次，
//   两份下载共用一个 .part、先完成的改名挪走了它，后完成的改名失败）。已有一份在取就跳过；回调无论从哪条路返回都移出集合
static NSMutableSet<NSString *> *g_inflight; static os_unfair_lock g_inflight_lk = OS_UNFAIR_LOCK_INIT; static int g_skipped;
static int inflight_take(NSString *g) {
    os_unfair_lock_lock(&g_inflight_lk);
    if (!g_inflight) g_inflight = [NSMutableSet set];
    int got = ![g_inflight containsObject:g]; if (got) [g_inflight addObject:g]; else g_skipped++;
    os_unfair_lock_unlock(&g_inflight_lk); return got;
}
static void inflight_drop(NSString *g) { os_unfair_lock_lock(&g_inflight_lk); [g_inflight removeObject:g]; os_unfair_lock_unlock(&g_inflight_lk); }
// 「这一份收尾了」另记一份（s2a_cloud_seed_wait 认它）：g_inflight 在改名前就移出（上面说的「表一可见就不算在取」），等的人要的是改名之后——
//   回调最外层 @finally 才移出，移出时表要么已换好、要么这次不换（304 / 404 同表 / 没取到 / 解不开）
static NSCountedSet<NSString *> *g_pending;
static void pending_add(NSString *g) { os_unfair_lock_lock(&g_inflight_lk); if (!g_pending) g_pending = [NSCountedSet set]; [g_pending addObject:g]; os_unfair_lock_unlock(&g_inflight_lk); }
static void pending_drop(NSString *g) { os_unfair_lock_lock(&g_inflight_lk); [g_pending removeObject:g]; os_unfair_lock_unlock(&g_inflight_lk); }
int s2a_cloud_seed_wait(const char *gid, double timeout_s) {
    if (!gid || strlen(gid) != 16) return -1;
    NSString *g = @(gid).uppercaseString; NSDate *end = [NSDate dateWithTimeIntervalSinceNow:timeout_s];
    for (;;) {
        os_unfair_lock_lock(&g_inflight_lk); BOOL busy = [g_pending countForObject:g] > 0; os_unfair_lock_unlock(&g_inflight_lk);
        if (!busy) return 0;
        if (end.timeIntervalSinceNow <= 0) return 1;
        usleep(50000);
    }
}
int s2a_cloud_seed_skipped(void) { os_unfair_lock_lock(&g_inflight_lk); int n = g_skipped; os_unfair_lock_unlock(&g_inflight_lk); return n; }   // 单测：跳过的次数

void s2a_cloud_seed_fetch(const char *docs, const char *gid, int force) {
    if (!docs || !*docs || !gid || strlen(gid) != 16) return;
    NSString *g = @(gid).uppercaseString, *path = seed_path(docs, g);
    BOOL dir = NO;   // 只给多款容器里的款（<Documents>/games/<程序号> 在）：单款 App 由电脑出包，种子已随包，宿主也不读这个位置
    if (![NSFileManager.defaultManager fileExistsAtPath:[NSString stringWithFormat:@"%s/games/%@", docs, g] isDirectory:&dir] || !dir) return;
    NSString *etag = nil;
    if (!force) { NSFileHandle *h = [NSFileHandle fileHandleForReadingAtPath:path]; etag = s2a_cloud_seed_etag([h readDataUpToLength:4096 error:nil]); [h closeFile]; }   // 只读表头
    BOOL had = [NSFileManager.defaultManager fileExistsAtPath:path];
    const char *b = getenv("S2A_PATCH_BASE");   // 同 pack/jobs/patches.py：换来源（单测指本地目录 file://）
    NSString *base = b && *b ? @(b) : kBase;
    NSURL *url = [NSURL URLWithString:[NSString stringWithFormat:@"%@/g/%@.pso.tsv.gz", base, g]];
    if (!url) return;
    if (!inflight_take(g)) { LOG("云端管线种子：%s 已有一份在取，这次不重复取", g.UTF8String); return; }
    pending_add(g);
    NSURLSessionConfiguration *cfg = NSURLSessionConfiguration.ephemeralSessionConfiguration;
    cfg.timeoutIntervalForRequest = 10; cfg.timeoutIntervalForResource = 120;   // 包到几 MB：慢网下完要几十秒
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;   // 比对只认下载站：不用本机 HTTP 缓存
    NSURLSession *s = [NSURLSession sessionWithConfiguration:cfg];
    NSMutableURLRequest *rq = [NSMutableURLRequest requestWithURL:url];
    if (etag) [rq setValue:etag forHTTPHeaderField:@"If-None-Match"];
    NSString *gs = g;
#ifdef S2A_UNIT_TEST
    const char *lagv = getenv("S2A_CLOUD_SEED_TEST_LAG_MS"); int lag = lagv ? atoi(lagv) : 0;   // 单测：改名后拖一会儿再收尾，钉「表一可见就不算在取」
#endif
    [[s downloadTaskWithRequest:rq completionHandler:^(NSURL *loc, NSURLResponse *resp, NSError *e) {   // 直接落盘：包不进内存
      @try {
        NSHTTPURLResponse *hr = [resp isKindOfClass:NSHTTPURLResponse.class] ? (NSHTTPURLResponse *)resp : nil;
        NSInteger st = hr ? hr.statusCode : (loc ? 200 : 0);
        if (st == 304) { LOG("云端管线种子：%s 下载站没变（ETag 同本机），不重取", gs.UTF8String); return; }
        [NSFileManager.defaultManager createDirectoryAtPath:path.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
        NSString *tmp = [path stringByAppendingFormat:@".part.%d.%u", getpid(), arc4random()];   // 每次取一个名字（同款两份下载不再写同一个临时文件）
        if (st == 404) {   // 下载站没有这款的种子（原先有、后来撤掉的，本机那张也换成空表）
            NSData *none = [[NSString stringWithFormat:@"# Cloud pipeline seed for %@: the download site has none\n", gs] dataUsingEncoding:NSUTF8StringEncoding];
            if (![none writeToFile:tmp atomically:NO]) { LOG("【红】云端管线种子：%s 空表写不进", gs.UTF8String); return; }
            if (had && same_file(tmp.fileSystemRepresentation, path.fileSystemRepresentation)) { unlink(tmp.fileSystemRepresentation); return; }
            inflight_drop(gs);   // 先移出「在取」再改名：表一可见就不算在取（见下方 200 分支的说明）
            BOOL ok = !rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation);
            LOG("云端管线种子：%s 下载站没有（HTTP %ld）%s", gs.UTF8String, (long)st, ok ? "，记下空表" : "；【红】记录写不进");
            return;
        }
        if (e || st != 200 || !loc) { LOG("云端管线种子：%s 没取到（%s），开局照常，首遇的管线现编", gs.UTF8String, e ? e.localizedDescription.UTF8String : [NSString stringWithFormat:@"HTTP %ld", (long)st].UTF8String); return; }
        long long n = 0;
        NSString *et = [hr valueForHTTPHeaderField:@"ETag"];
        if (s2a_cloud_seed_inflate(loc.fileSystemRepresentation, tmp.fileSystemRepresentation, gs.UTF8String, et.UTF8String, &n)) {
            LOG("【黄】云端管线种子：%s 的包解不开或超过上限（压缩后 %lld MB / 解开后 %lld MB），不收", gs.UTF8String, (long long)(kMaxBytes >> 20), (long long)(kMaxRaw >> 20)); return;
        }
        if (had && same_file(tmp.fileSystemRepresentation, path.fileSystemRepresentation)) { unlink(tmp.fileSystemRepresentation); LOG("云端管线种子：%s 内容同本机，不改写", gs.UTF8String); return; }
        // 先移出「在取」再改名（12-07 门禁时红时绿：原先改名后还要写日志、调预热回调才在 @finally 移出，
        //   这段窗口里看到新表就再取的人会被当成「已有一份在取」跳过）。临时文件名每次唯一，改名后再有一份并发取也只是原子地再换一次
        inflight_drop(gs);
        BOOL ok = !rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation);   // 改名：宿主读到的要么是整张旧表、要么是整张新表
        int er = ok ? 0 : errno; if (!ok) unlink(tmp.fileSystemRepresentation);
#ifdef S2A_UNIT_TEST
        if (lag) usleep((useconds_t)lag * 1000);
#endif
        LOG("云端管线种子：%s 收 %lld 字节 %s %s%s%s%s", gs.UTF8String, n, ok ? "→" : "【红】写不进", path.UTF8String, had ? "（替换本机旧表：下载站有更新）" : "",
            ok ? "" : "：", ok ? "" : strerror(er));
        // 本局已在跑时种子才到（首装：起局后十几秒）：交给直连层另起一批后台预热（graphics/nvn nvn_mtl.m s2a_warm_cloud_arrived；没链直连层 / 本局没起 = 不做，下次起局清单自然带上）
        if (ok) { void (*arrived)(const char *) = (void (*)(const char *))dlsym(RTLD_DEFAULT, "s2a_warm_cloud_arrived"); if (arrived) arrived(path.fileSystemRepresentation); }
      } @finally { inflight_drop(gs); pending_drop(gs); }
    }] resume];
    [s finishTasksAndInvalidate];
}
