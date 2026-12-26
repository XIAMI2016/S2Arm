// S2Arm: the pipeline archive (after MacNativeGames totk_pipeline_archive.h, MIT). A pipeline's GPU code, once compiled on this device, is kept in a Metal binary archive beside
// pso_user.tsv (pipelines/<key>.metalarchive, or batch-*.metalarchive files indexed by batches.tsv, see par_write_archive) and later builds take it from there instead of compiling: the system's own shader cache is cleared by reboots and OS updates, and
// the prepare step (warm_prepare) rebuilt every listed pipeline from scratch after one. Measured there (M4, 2026-10-21): one file per pipeline, because a file holding many costs
// memory about quadratic in their number and Metal searches every archive handed to a pipeline; a one-pipeline file opens in 0.08 ms (about 35 KB) and gives its pipeline in
// 0.04 ms. iPhone 14: prewarm 95-122 s → 5.9 s, pipeline time in long frames 1,452 → 102 ms.
// A build first asks only its own file (MTLPipelineOptionFailOnBinaryArchiveMiss); a miss compiles the pipeline straight into an in-memory batch archive and takes it from there
// (par_compile_kept, 12-17: one compile per pipeline, no separate writer); a full batch is serialized by the thread that filled it, one write at a time (g_par_wmu: the build folder
// a write leaves is told apart from others' by appearing during it; a busy lock lets the batch fill on, so the prewarm's workers are not held behind it — 10-26 one file per
// pipeline written in place: 2.0 s → 48.9 s). A pipeline first compiled in play is in pso_user.tsv, and the next start's prewarm builds it into the archive.
// The key only finds the file: Metal checks the functions and state, so a wrong file is a miss, never a wrong pipeline. A file that misses (another package's libraries under the
// same key) is removed and written again. Valid for one OS version, GPU and translation chain (pipelines/identity.json; otherwise the folder is removed).
// Every archive written leaves a build folder (com.apple.gpuarchiver/gpuarchiver-*, about 380 KB) that Metal never removes: par_write removes the one its own write made, and the
// app's own leftovers are removed at start. DM_PSO_ARCHIVE=0 turns it off. Included by nvn_mtl.m after MLOG, g_dev and pso_user_path.
#pragma once
#import <Metal/Metal.h>
#include <CommonCrypto/CommonDigest.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#include <sys/mount.h>
#include "par_ident.h"   // PAR_SCHEMA：归档格式号（与运行时 warm_done 判首次共用一处，见该文件）
#include <sys/stat.h>
#include "dmsh_chain.h"

static pthread_mutex_t g_par_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableSet<NSString *> *g_par_have;                              // keys with a file
static NSMutableDictionary<NSString *, NSString *> *g_par_bmap;          // key → batch file name (pipelines/batches.tsv; 11-06, see par_write_archive)
static NSMutableDictionary<NSString *, id<MTLBinaryArchive>> *g_par_open; // opened (kept: Metal keeps their memory anyway)
static NSString *g_par_dir, *g_par_bdir;                                // g_par_bdir: the package's read-only archives (shaders/direct/pipelines, made at pack time)
static NSMutableSet<NSString *> *g_par_bhave;                             // keys with a package file
static int g_par_on;
// #756（iPad Pro M1、iOS 18.3.1：每次起局预热后，后台写管线归档时在 Metal 里 objc_retain 崩，之后每次打开都闪退）：写归档只是「下次起得快」的优化，
//   写不成不影响玩。哪台设备哪个系统版本不再写，只认两条（下面 ①②）：iOS 18.0–18.3 版本先验；崩溃处理器在崩溃线程正写归档时记下的全机标记。
//   原先另有一条「每批写之前在归档目录留 .writing、写完删掉，起局见到它就不再写」：进程死在写里就算——可被划掉、内存超限被杀、挂起时被系统杀
//   （0xdead10cc）也都死在写里、也留下它（11-23 诊断库 2194 份里 338 份报「the last run died while writing it」），这些设备从此每次起局重编全部管线。
//   它分不清真崩和被杀，真崩已由崩溃处理器记全机标记，这条去掉：不再留标记；老版本留下的标记起局时删掉、照常写（par_check_dead_write）
static int g_par_nowrite;
static _Atomic int g_par_ending;    // 收局写盘中：补编停手、不再记新的，已记下的限时写完（s2a_pso_archive_exit），之后才置 g_par_closing
static _Atomic int g_par_closing;   // 进程在收局：不再起新的一批写（s2a_pso_archive_exit）
static pthread_mutex_t g_par_mkmu = PTHREAD_MUTEX_INITIALIZER;   // 起一批写与收局互斥：收局置位之后不再起新的一批
#define PAR_WRITING @".writing"   // 老版本（11-23 之前）写归档时留的标记文件名：只认来删
// 起一批写之前问：已在收局返回 0、不写（#618：收局 _exit 时写线程正写在 Metal 里也无妨，丢一批下次再写）
static int par_may_write(void) {
    pthread_mutex_lock(&g_par_mkmu);
    int go = !atomic_load(&g_par_closing);
    pthread_mutex_unlock(&g_par_mkmu);
    return go;
}
// #756 进阶（11-16）：每款各自的 .writing 标记要每款先崩一次才学会，且用户划掉 / 内存杀也会留下它（玩家诊断 27.x 上 3214 局里 143 局），不能直接全机共享。另加两道：
//   ① 版本先验：iOS 18.0–18.3.x 不写。依据玩家诊断：崩溃线程栈在归档写入器里的 7 局全在 18.1.1 / 18.3.2，18.2 / 18.3.2 有 18 局「上次死在写里」、0 局写成；18.4、18.7.x 共 13 局写成、0 崩
//   ② 原有的「全机学习」（崩溃线程正在写归档时由崩溃处理器记系统版本串进 Application Support/S2Arm/pso_archive_dead.txt，起局读到就整机不写）去掉（11-23 维护者：要根修）：
//      唯一留下崩溃现场的那次（iPhone18,2 iOS 26.0、0.6.7，写进 1852 条后崩）对上符号 = serializeToURL:error: 失败返回后，ARC 立刻 retain 它写回的 NSError
//      时总线错——Metal 在序列化失败路径上交回的 error 指针是失效的（返回那一刻就坏，不是我们自动释放池排空后才读）。根修：写归档的几个调用不取 error（见 par_write_batch），
//      失败只看返回值；全机标记不再记、不再读，老版本留下的标记起局删掉（这台机从此照常写）。全机标记涉及 macOS 15.1 / 15.3、iOS 26.0 / 27.2 / 27.2.1 共 6 个构建，不是某一版独有
static char g_par_os_key[192];
//   ③ macOS 15.0–15.3 不写（11-27，诊断 D-K7DM / D-TWC9 / D-694R）：与 iOS 18.0–18.3 同一代系统，崩在同一处——serializeToURL → airntSerializeToURL →
//      materializeAirNTFromOnlineForSlice 里 objc_retain / objc_msgSend / dispatch_retain 失效对象（Metal 自己的缺陷，不经我们读 error，上面的根修管不到）。
//      诊断库 Mac 按系统版本：15.2 / 15.3 共 3 份（M1 Max / M3 / M4，三款游戏）每局都崩、0 份写成；15.6 写成 8 份、15.7 39 份、0 崩。15.4 / 15.5 没有样本，
//      按 iOS 18.4 已修的同代版本放行；15.1 有 1 份写成，但旧全机标记里记过 15.1 真崩，同代一并不写
static int par_os_gate(int ios, long major, long minor) { return (ios && major == 18 && minor < 4) || (!ios && major == 15 && minor < 4); }
static int par_dead_cleanup(NSString *as_dir) {   // 老版本的全机标记删掉；删了回 1（单测直接调，传临时目录）
    NSString *dead = [[as_dir stringByAppendingPathComponent:@"S2Arm"] stringByAppendingPathComponent:@"pso_archive_dead.txt"];
    if (unlink(dead.fileSystemRepresentation) != 0) return 0;
    MLOG("【黄】 pipeline archive: removed the device-wide \"crashed inside the archive writer\" marker from an older build: the crash was reading the error Metal returns from a failed serialize, which this build no longer reads; writing again (#756)");
    return 1;
}
static void par_global_init(void) {
    NSString *osk = NSProcessInfo.processInfo.operatingSystemVersionString ?: @""; snprintf(g_par_os_key, sizeof g_par_os_key, "%s", osk.UTF8String);
    NSURL *as = [NSFileManager.defaultManager URLsForDirectory:NSApplicationSupportDirectory inDomains:NSUserDomainMask].firstObject;
    if (as) par_dead_cleanup(as.path);
}
// ① 命中返回 1（并打一行原因）。单测直接调
static int par_gate_or_learned(int ios, long major, long minor) {
    if (par_os_gate(ios, major, minor)) { MLOG("【黄】 pipeline archive: %s %ld.%ld: Metal's archive writer crashes on iOS 18.0–18.3 / macOS 15.0–15.3 (#756, player diagnoses): reading it as usual, writing nothing", ios ? "iOS" : "macOS", major, minor); return 1; }
    return 0;
}
static void par_check_dead_write(void) {   // 起局（打开归档目录时）调：版本先验或崩溃处理器记过真崩 → 这个系统版本不再写；老版本的 .writing 标记删掉
    { NSOperatingSystemVersion v = NSProcessInfo.processInfo.operatingSystemVersion;
      if (par_gate_or_learned(TARGET_OS_IPHONE, (long)v.majorVersion, (long)v.minorVersion)) { g_par_nowrite = 1; return; } }
    // 老版本留下的 .writing（进程死在写里就留：被划掉 / 内存超限 / 挂起被杀都算，分不清真崩）：没有崩溃处理器的真崩记录佐证（上面全机标记没命中），删掉、照常写。
    //   被它停写过的设备由此自己恢复，不用玩家做什么
    NSString *path = [g_par_dir stringByAppendingPathComponent:PAR_WRITING];
    if (unlink(path.fileSystemRepresentation) == 0)
        MLOG("【黄】 pipeline archive: removed a .writing marker from an older build (left by any death while writing: a swipe, a memory kill, a suspension kill — not proof of a crash in Metal): writing again; a real crash in the writer is recorded by the crash handler (#756)");
}
static _Atomic int g_par_inflight;   // 此刻在 Metal 编译服务里真编的管线条数（本层三处真编 + 混合管线的拉取基础）：查随包拉取基础时取样，看「查」的墙钟在等多深的队列（12-10）
#define PAR_INFLIGHT(expr) ({ atomic_fetch_add_explicit(&g_par_inflight, 1, memory_order_relaxed); __auto_type _r = (expr); atomic_fetch_sub_explicit(&g_par_inflight, 1, memory_order_relaxed); _r; })
static _Atomic uint64_t g_par_compiled;   // 真现编的管线条数（不从随包 / 本机归档取；归档关着也计）：加载页剩余时间按它的速率估（loadprog.c）
static const char *g_par_harvest;                                        // S2A_PSO_HARVEST: the folder the harvest writes into (nvn_pso_harvest); writes at once instead of noting
static _Atomic uint64_t g_par_hits, g_par_misses, g_par_written, g_par_write_failed, g_par_stale, g_par_ga_removed;
static _Atomic int g_par_refused_logs;   // Metal 不收进归档的管线列了几次（par_compile_kept，前 2 次）
static _Atomic uint64_t g_par_refused;   // Metal 不收进归档的管线条数（不算写盘失败）
static _Atomic uint64_t g_par_ser_failed;   // 序列化没成的批（Metal 返回失败；它的 error 不读，见 par_write_archive）
static _Atomic uint64_t g_par_ser_retry_ok;   // 第一次序列化失败、同一份归档重试一次写成的批（12-17 iPhone 实机 每局 4 批失败，每批 32 条下一局重编）
// 拒收分类（12-17 iPhone 实机：一局拒收 1584 条，远多于注释里「每局 2 条」，样例里有带深度附件的也被拒）：缺省不读 Metal 加管线的 error（同 #756 的失效指针风险，读法见 par_why_on），
//   按描述符特征分桶计数，收局与预热结束各打一行，判是哪一类。0 渲染 1 网格 2 计算 3 渲染带深度附件 4 渲染带模板附件 5 渲染有函数常量 6 渲染多重采样 7 渲染没有片元 8 批归档建不出（不是拒收）
static _Atomic uint64_t g_par_ref_cls[9];
static NSMutableDictionary<NSString *, NSNumber *> *g_par_kept;   // 装在内存批里、还没落盘的键（口径见 par_from_kept 上方），g_par_mu
static NSMutableDictionary<NSString *, id> *g_par_kept_ps;        // 同上这些键编进批时建出的管线对象，落盘（写成或没写成）后连同 g_par_kept 一起去掉，g_par_mu
static __thread int par_write_in_place;                                  // the prewarm's threads: what they compile is noted for writing (par_flush_bg)

static _Atomic uint64_t g_par_stamp_dropped;     // 只读计数（单测 t_nvn_pso_identity ⑥⑨）：意外整目录删（没有戳 / 戳读坏，打红）删掉的归档条数
static _Atomic uint64_t g_par_identity_rebuilt;  // 只读计数（单测 t_nvn_pso_identity ⑧）：身份某字段变了（os / chain / schema / gpu，普通行）一次性重编的条数
// schema 2（12-10）：键带深度模式（nvn_mtl.m par_rkey / par_mkey）；按旧键写的归档整份作废重编，不留旧键条目
static NSDictionary *par_identity(id<MTLDevice> dev) {
    return @{@"schema": @PAR_SCHEMA, @"chain": @DMSH_CHAIN, @"gpu": dev.name ?: @"?", @"os": NSProcessInfo.processInfo.operatingSystemVersionString ?: @"?"};
}
static NSString *par_hash(const void *bytes, size_t n) {
    uint8_t d[CC_SHA256_DIGEST_LENGTH]; CC_SHA256(bytes, (CC_LONG)n, d);
    NSMutableString *s = [NSMutableString stringWithCapacity:40];
    for (int i = 0; i < 20; i++) [s appendFormat:@"%02x", d[i]];   // 160 bits name a file
    return s;
}
static NSString *par_file(NSString *key) { return [g_par_dir stringByAppendingFormat:@"/%@.metalarchive", key]; }
// Metal's archive build folders: com.apple.gpuarchiver under confstr's user cache folder and the Caches folder, each with and without the bundle id (iPhone: Library/Caches/<bundle
// id>/com.apple.gpuarchiver; confstr gives no path there). Folders under the bundle id are this app's own; the others are shared, and par_write removes only folders that appeared
// while it wrote (one write at a time, g_par_wmu)
// Mac，有包名的进程只看自己包名下的（11-30）：共用的 com.apple.gpuarchiver 是同一用户所有没有包名的进程在用（实测：同一程序不带 / 带 Info.plist，目录分别出现在共用处 / 包名下），
//   别的程序正好在我们写的期间建的目录会被当成自己的删掉、它那份归档写失败。锁文件也在包名下，不同包名的宿主互不等，更不能碰同一个目录
//   （一局换了包名的宿主写归档时，另一个没有包名的宿主序列化失败）。没有包名的宿主（开发用）照旧看共用目录，同类之间靠 par_ga_lock 串行。iPhone / Apple TV 都在自己容器里，照旧两处都看
static pthread_mutex_t g_par_wmu = PTHREAD_MUTEX_INITIALIZER;
static NSArray<NSDictionary *> *g_par_ga_dirs;   // @{path, own}
static NSArray<NSDictionary *> *par_ga_dirs_of(NSArray<NSString *> *bases, NSString *bundle, int container) {   // container: every folder under the bases is this app's (iPhone / iPad / Apple TV)
    NSMutableArray *out = [NSMutableArray array]; NSMutableSet *seen = [NSMutableSet set];
    for (NSString *base in bases) for (int own = bundle.length ? 1 : 0; own >= (bundle.length && !container); own--) {
        NSString *dir = [(own ? [base stringByAppendingPathComponent:bundle] : base) stringByAppendingPathComponent:@"com.apple.gpuarchiver"];
        dir = dir.stringByResolvingSymlinksInPath.stringByStandardizingPath;
        if (![seen containsObject:dir]) { [seen addObject:dir]; [out addObject:@{@"path": dir, @"own": @(own)}]; }
    }
    return out;
}
static NSArray<NSDictionary *> *par_ga_dirs(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (g_par_ga_dirs) return;   // 单测给的
        NSMutableArray *bases = [NSMutableArray array];
        char b[PATH_MAX]; if (confstr(_CS_DARWIN_USER_CACHE_DIR, b, sizeof b)) [bases addObject:@(b)];
        NSString *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
        if (caches) [bases addObject:caches];
        g_par_ga_dirs = par_ga_dirs_of(bases, NSBundle.mainBundle.bundleIdentifier, TARGET_OS_IPHONE);
    });
    return g_par_ga_dirs;
}
// readdir, not NSFileManager: a bare Mac binary shares one folder with every other program (10-26 this Mac: 20,929 entries, 13 GB), and listing it twice per write through
//   NSFileManager made each write about a second (mhrise: 53 of 415 written in a minute)
#include <dirent.h>
static NSSet<NSString *> *par_ga_list(int own_only) {
    NSMutableSet *s = [NSMutableSet set];
    for (NSDictionary *d in par_ga_dirs()) {
        if (own_only && ![d[@"own"] boolValue]) continue;
        DIR *dp = opendir([d[@"path"] fileSystemRepresentation]); if (!dp) continue;
        struct dirent *e; NSString *base = d[@"path"];
        while ((e = readdir(dp))) if (!strncmp(e->d_name, "gpuarchiver-", 12)) [s addObject:[base stringByAppendingFormat:@"/%s", e->d_name]];
        closedir(dp);
    }
    return s;
}
// 跨进程锁：同一用户的裸二进制宿主共用一个 com.apple.gpuarchiver 目录（见上）。同时开几局（普查本机并行）时，A 写存档的「前后两次列目录」之间 B 正在建的
//   gpuarchiver-* 也算成 A 新建的被删掉，B 的序列化找不到自己的临时目录（11-01 普查 93 款里 12 款报 cannot remove、6 款报 cannot write …
//   Failed to generate machO: cannot pack / cannot read …/C//…），存档没写成、下一局重编。写存档整段（列目录、建、序列化、再列、删）在这把锁里串行，
//   前后两次列目录之间多出的只会是本进程的。锁文件放在第一个 gpuarchiver 目录的上一级（同一用户的宿主看到同一路径）；打不开锁照旧只用进程内锁
//   iPhone / iPad / Apple TV 不拿这把文件锁：App 容器里只有本进程一个宿主（没有别的进程会碰同一个 gpuarchiver 目录），进程内的 g_par_wmu 已经串行；
//   而存档写手在后台低优先级跑、一批可写几秒，切到后台时系统发现挂起的 App 还拿着文件锁就直接杀掉（RunningBoard 0xdead10cc，诊断 D-7NAV 11-23 iPhone19,2：
//   符号化后第 156 号线程正停在 par_write_batch → serializeToURL，锁就是这一把），玩家看到的是「切出去回来游戏没了」
//   编即进批（12-17）起，建归档（第一次加成时 Metal 建目录）不在写盘里、在编译线程上：建这一步也要拿这把锁（par_ga_hold），
//   否则别的进程写批的「前后两次列目录」之间本进程新建的目录照样被删（12-18 门禁 Mac 并发跑单测：两个进程同时跑 t_nvn_pso_batch 10 局 9 局红，
//   ⑳ 少一条进归档、㉓b 满批没落盘，日志「Metal could not serialize a batch」）。
//   flock 锁的是打开的文件、不是线程：同进程两个线程各 flock 一次，第二次立即成功，先放的那个会把整个进程的锁放掉——所以进程内计数，
//   第一个拿的真正 flock、最后一个放的真正放；同进程的线程之间不互等（进程内由 g_par_gamu / g_par_wmu 管）。加锁顺序：这把锁在前，g_par_gamu 在后
#include <sys/file.h>
static pthread_mutex_t g_par_xmu = PTHREAD_MUTEX_INITIALIZER;
static int g_par_xn;   // 本进程持有这把跨进程锁的次数，g_par_xmu
static _Atomic uint64_t g_par_xlk_n, g_par_xlk_wait_ns, g_par_xlk_wait_max_ns;   // 真正去 flock 的次数、等锁总时长与最长一次（收局行报；等的是别的进程）
static int par_ga_lock(void) {
#if TARGET_OS_IPHONE
    return -1;
#else
    static int fd = -2;
    pthread_mutex_lock(&g_par_xmu);
    if (fd == -2) { NSArray *d = par_ga_dirs(); fd = -1;
        if (d.count) { NSString *lp = [[d[0][@"path"] stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"s2a-gpuarchiver.lock"]; fd = open(lp.fileSystemRepresentation, O_CREAT | O_RDWR | O_CLOEXEC, 0644); }
        if (fd < 0) MLOG("pipeline archive: no cross-process lock for Metal's build folder (open failed): concurrent hosts may remove each other's folders"); }
    if (fd >= 0 && g_par_xn++ == 0) {   // 持 g_par_xmu 等：本进程别的线程这时也只能等它拿到
        const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        while (flock(fd, LOCK_EX) != 0 && errno == EINTR) {}
        const uint64_t w = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0; atomic_fetch_add(&g_par_xlk_n, 1); atomic_fetch_add(&g_par_xlk_wait_ns, w);
        uint64_t m = atomic_load(&g_par_xlk_wait_max_ns); while (w > m && !atomic_compare_exchange_weak(&g_par_xlk_wait_max_ns, &m, w)) {}
    }
    pthread_mutex_unlock(&g_par_xmu);
    return fd;
#endif
}
static void par_ga_unlock(int fd) {
    if (fd < 0) return;
    pthread_mutex_lock(&g_par_xmu); if (--g_par_xn == 0) flock(fd, LOCK_UN); pthread_mutex_unlock(&g_par_xmu);
}
// 删不掉的（12-17 iPhone 实机：写完当场删，每局约 4 个报「没有访问许可」，下一局起局清旧目录时都删得掉——是 Metal 的编译服务那一刻还占着）：
//   记下，下一次写完、预热结束、收局各再删一次；收局还删不掉的留给下一局起局清（par_ga_cleanup 同一批），只记数、不报红。g_par_wmu 保护
static NSMutableSet<NSString *> *g_par_ga_later;
static _Atomic uint64_t g_par_ga_late_ok, g_par_ga_late_left;
static int par_ga_rm(NSString *path, int *posix) {
    NSError *e = nil;
    if ([NSFileManager.defaultManager removeItemAtPath:path error:&e]) return 1;
    NSError *u = e.userInfo[NSUnderlyingErrorKey]; *posix = [u.domain isEqualToString:NSPOSIXErrorDomain] ? (int)u.code : -(int)e.code;
    return 0;
}
static void par_ga_retry_later(void) {   // 持 g_par_wmu
    if (!g_par_ga_later.count) return;
    for (NSString *path in [g_par_ga_later allObjects]) { int px = 0;
        if (par_ga_rm(path, &px) || ![NSFileManager.defaultManager fileExistsAtPath:path]) { [g_par_ga_later removeObject:path]; atomic_fetch_add(&g_par_ga_removed, 1); atomic_fetch_add(&g_par_ga_late_ok, 1); } }
    atomic_store(&g_par_ga_late_left, g_par_ga_later.count);
}
// 活着的归档名下的 Metal 工作目录（12-17 iPhone 实机定因：一局拒收 3732 / 1760 条全是 AGXMetalG18P:3「cannot open …/gpuarchiver-xxxx/PersistentState:
//   No such file or directory」，序列化失败 94 / 72 批同因）：每份归档（编即进批的 16 份内存批、按文件打开读的）各有一个 gpuarchiver-* 工作目录。
//   原先写一批时把「写前写后两次列目录之间新出现的」全当成这次写留下的删掉，可 16 份内存批是并发新建的，别的线程这段时间建的批的目录也被删了，
//   那一批之后再加管线 / 序列化都找不到自己的目录。现在建归档（内存批连同第一次加管线）在 g_par_gamu 里前后列目录，新出现的记到这份归档名下；
//   （12-17 Mac 实测：目录在第一次加管线时才建、之后不再建；删掉它，下一次加就报同一句；按文件打开读的不建）
//   写完一批只删这一批名下的 + 期间新出现、不在任何活着的归档名下的。写前那次列目录也在 g_par_gamu 里取（par_ga_snap），所以别的线程正在建的归档
//   要么还没出目录、要么已登记，不会被算进来
static pthread_mutex_t g_par_gamu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSNumber *, NSSet<NSString *> *> *g_par_ga_own;   // 归档对象地址 → 名下目录，g_par_gamu
static NSMutableSet<NSString *> *g_par_ga_live;                              // 上面全部的并集，g_par_gamu
// 开始建：持跨进程锁（par_ga_lock，别的进程此时不在写批的列目录窗口里）+ g_par_gamu 到 par_ga_own_end
static NSSet<NSString *> *par_ga_hold(int *lk) { *lk = par_ga_lock(); pthread_mutex_lock(&g_par_gamu); return par_ga_list(0); }
static NSUInteger par_ga_own_end(id a, NSSet<NSString *> *before, int lk) {   // par_ga_hold 之后：before 以来新出现的目录记到 a 名下，放两把锁；返回新记的个数
    NSUInteger n = 0;
    if (a) { NSMutableSet<NSString *> *m = [par_ga_list(0) mutableCopy]; [m minusSet:before];
        if (m.count) { if (!g_par_ga_own) { g_par_ga_own = [NSMutableDictionary dictionary]; g_par_ga_live = [NSMutableSet set]; }
            NSNumber *k = @((uintptr_t)(__bridge void *)a); NSMutableSet *o = [g_par_ga_own[k] mutableCopy] ?: [NSMutableSet set];
            [o unionSet:m]; g_par_ga_own[k] = o; [g_par_ga_live unionSet:m]; } n = m.count; }
    pthread_mutex_unlock(&g_par_gamu); par_ga_unlock(lk);
    return n;
}
static NSSet<NSString *> *par_ga_snap(void) { pthread_mutex_lock(&g_par_gamu); NSSet *s = par_ga_list(0); pthread_mutex_unlock(&g_par_gamu); return s; }
static uint64_t par_ga_owned_n(void) { pthread_mutex_lock(&g_par_gamu); uint64_t n = g_par_ga_live.count; pthread_mutex_unlock(&g_par_gamu); return n; }
// 写完：删 a 名下的（a 这份已写完、不再用）+ before 以来新出现、不在任何活着的归档名下的。持 g_par_wmu；before 由 par_ga_snap 取
static void par_ga_remove_new(NSSet<NSString *> *before, id a) {
    par_ga_retry_later();
    pthread_mutex_lock(&g_par_gamu);
    NSMutableSet<NSString *> *made = [par_ga_list(0) mutableCopy]; [made minusSet:before];
    if (a) { NSNumber *k = @((uintptr_t)(__bridge void *)a); NSSet *o = g_par_ga_own[k];
             if (o) { [made unionSet:o]; [g_par_ga_own removeObjectForKey:k]; [g_par_ga_live minusSet:o]; } }
    if (g_par_ga_live) [made minusSet:g_par_ga_live];
    pthread_mutex_unlock(&g_par_gamu);
    for (NSString *path in made) { int px = 0;
        if (par_ga_rm(path, &px)) { atomic_fetch_add(&g_par_ga_removed, 1); continue; }
        if (!g_par_ga_later) g_par_ga_later = [NSMutableSet set];
        [g_par_ga_later addObject:path]; atomic_store(&g_par_ga_late_left, g_par_ga_later.count);
        static _Atomic int said; if (atomic_fetch_add(&said, 1) < 2) MLOG("pipeline archive: Metal's build folder %s not removable yet (errno %d): removed again after the next write / the prewarm / the run end", path.UTF8String, px);
    }
}
// Once: the folder of this OS version, GPU and chain, and the keys it has files for
// 随包管线的目录（12-02）：出包按「GPU 架构 × 系统大版本」各出一份，放 pipelines.<ios|macos><大版本>/——Metal 归档一个文件里同一架构只能装一个系统大版本，
//   而 iOS 27 设备不认 26 目标的归档（测试 iPhone（iPhone18,2）实测：deployment target for architecture applegpu_g18p），同一玩家手上 26、27 两台都得各有一份。
//   有本机系统大版本那一份就用它；没有（老包只有单个 pipelines/、或这个版本没出）用 pipelines/
static NSString *par_bundle_dir(NSString *base, NSString *os, long major) {
    NSString *v = [base stringByAppendingPathComponent:[NSString stringWithFormat:@"pipelines.%@%ld", os, major]];
    BOOL dir = NO;
    return [NSFileManager.defaultManager fileExistsAtPath:v isDirectory:&dir] && dir ? v : [base stringByAppendingPathComponent:@"pipelines"];
}
static void par_open_dir(void) {
    static dispatch_once_t once;
    // 身份（par_identity）要 GPU 名：设备没建好就开，身份里 GPU 写成「?」，和存着的不符 → 整个归档删掉、再写一份「?」，
    //   下一局设备在时又判「变了」再删一次（0.6.10 iOS：快照恢复局在 mtl_init 之前就建着色器、起预热，恢复局与其后的普通局交替清空归档、
    //   每次全部重编，玩家看到「每次都要优化画面」）。设备没建好时这一刻按没有归档走，不算身份、不写、不删；设备建好后的下一次调用才真正打开
    if (!g_dev || !g_dev.name.length) {   // 设备在、名字还读不出来同样按没准备好：不写「?」进身份
        static _Atomic int said;
        if (!atomic_exchange(&said, 1)) MLOG("pipeline archive: no Metal device yet, opened once the device exists (its identity needs the GPU name)");
        return;
    }
    dispatch_once(&once, ^{
        const char *ev = getenv("DM_PSO_ARCHIVE"); if (ev && !strcmp(ev, "0")) { MLOG("DM_PSO_ARCHIVE=0: no pipeline archive, every pipeline compiles"); return; }
        // The package's archives (pack time, shader line 10-26: one file per pipeline under the same key, made for the target GPU): looked up first, never removed or rewritten
        g_par_bhave = [NSMutableSet set];
        if (g_shmap_path && !g_par_harvest) {
            g_par_bdir = par_bundle_dir(g_shmap_path.stringByDeletingLastPathComponent, TARGET_OS_IPHONE ? @"ios" : @"macos",
                                        (long)NSProcessInfo.processInfo.operatingSystemVersion.majorVersion);
            for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:g_par_bdir error:nil] ?: @[]) if ([name hasSuffix:@".metalarchive"]) [g_par_bhave addObject:name.stringByDeletingPathExtension];
            if (g_par_bhave.count) MLOG("pipeline archive in the package %s: %lu pipelines", g_par_bdir.UTF8String, (unsigned long)g_par_bhave.count);
        }
        NSString *user = g_par_harvest ? nil : pso_user_path(); if (!user && !g_par_harvest) return;   // no save directory (unit tests): nowhere to keep it
        g_par_dir = g_par_harvest ? @(g_par_harvest) : [user.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"pipelines"];
        NSFileManager *fm = NSFileManager.defaultManager;
        NSSet<NSString *> *stale = par_ga_list(1);   // 当场列（本局还没建归档）、后台删：后台再列会把本局刚建的批的工作目录也删掉（12-17 拒收定因同类）
        dispatch_async(s2a_qos_global(S2A_QOS_IO_BG), ^{   // the app's own build folders left by earlier runs (a crash in a write)
            pthread_mutex_lock(&g_par_wmu); NSUInteger n = 0;
            for (NSString *path in stale) if ([NSFileManager.defaultManager removeItemAtPath:path error:nil]) n++;
            pthread_mutex_unlock(&g_par_wmu);
            if (n) MLOG("pipeline archive: removed %lu build folders Metal left behind in earlier runs", (unsigned long)n);
        });
        NSString *stamp_path = [g_par_dir stringByAppendingPathComponent:@"identity.json"];
        // 收割（g_par_harvest）写的是出包的随包目录 shaders/direct/pipelines/：里面已有出包阶段 cs_pipelines.py 用 metal-tt 按目标 GPU 架构离线编的计算管线（多架构胖文件，
        //   不属于哪一台设备），本机身份不适用——不比、不删、不写戳（12-10：原先没有 identity.json 就当身份不符整目录删，收割把出包编的 756 条计算管线清空）
        if (g_par_harvest) {
            NSUInteger had = 0; for (NSString *name in [fm contentsOfDirectoryAtPath:g_par_dir error:nil] ?: @[]) if ([name hasSuffix:@".metalarchive"]) had++;
            MLOG("pipeline harvest into the package folder %s: %lu archives already there (made at packing time), kept", g_par_dir.UTF8String, (unsigned long)had);
        } else {
        NSData *sd = [NSData dataWithContentsOfFile:stamp_path];
        NSDictionary *stamp = sd ? [NSJSONSerialization JSONObjectWithData:sd options:0 error:nil] : nil;
        NSDictionary *now = par_identity(g_dev);
        // 旧版本（a5e0576ba 之前）设备没建好时写下的「gpu: ?」只表示当时没读到名字：归档目录在这台设备的 App 容器里，GPU 不会变——认成本机 GPU、改写戳，不整档删
        //   （12-02 玩家诊断：0.6.11–0.6.13 共 7 次「gpu "?" → "Apple …"」把整份归档删掉重编）
        if ([stamp isKindOfClass:NSDictionary.class] && [stamp[@"gpu"] isEqual:@"?"]) {
            NSMutableDictionary *m = [stamp mutableCopy]; m[@"gpu"] = now[@"gpu"]; stamp = m;
            MLOG("pipeline archive: the stored identity had no GPU name (written before the device existed by an older build): taken as this device's %s, kept", [now[@"gpu"] UTF8String]);
        }
        if (![stamp isEqual:now] && [fm fileExistsAtPath:g_par_dir]) {
            // 有戳、能读：系统升级（os）、App 更新（chain）、归档格式升级（schema）、换手机 / 备份恢复（gpu）都是预期的一次性重编，打普通行写明哪个字段变了；
            //   没有戳、戳读坏才是意外（写坏了或被外部动过），打【红】（12-10 维护者：升级后每张诊断卡都会有的行打红，分诊会当缺陷查）
            NSString *reason = sd ? @"identity.json unreadable" : @"no identity.json (folder not written by this layer, or by a build before identities)";
            int expected = [stamp isKindOfClass:NSDictionary.class];
            if (expected) {   // which entries differ, old → new: an archive dropped again on the next run with nothing visibly changed needs the values to place it
                NSMutableString *diff = [NSMutableString string]; NSMutableSet *keys = [NSMutableSet setWithArray:now.allKeys]; [keys addObjectsFromArray:[stamp isKindOfClass:NSDictionary.class] ? stamp.allKeys : @[]];
                for (NSString *k in [keys.allObjects sortedArrayUsingSelector:@selector(compare:)]) {
                    id o = [stamp isKindOfClass:NSDictionary.class] ? stamp[k] : nil, n = now[k];
                    if (!(o == n || [o isEqual:n])) [diff appendFormat:@"%s%@ \"%@\" → \"%@\"", diff.length ? "; " : "", k, o ?: @"(none)", n ?: @"(none)"];
                }
                reason = diff;
            }
            NSUInteger n = 0; for (NSString *name in [fm contentsOfDirectoryAtPath:g_par_dir error:nil] ?: @[]) if ([name hasSuffix:@".metalarchive"]) n++;
            if (expected) {
                atomic_fetch_add(&g_par_identity_rebuilt, n);
                MLOG("pipeline archive %s: the OS version, translation chain, archive format or GPU changed (%s): %lu archives built again once", g_par_dir.UTF8String, reason.UTF8String, (unsigned long)n);
            } else {
                atomic_fetch_add(&g_par_stamp_dropped, n);
                MLOG("【红】 pipeline archive %s: %lu archives removed, built again: %s", g_par_dir.UTF8String, (unsigned long)n, reason.UTF8String);
            }
            [fm removeItemAtPath:g_par_dir error:nil];
        }
        [fm createDirectoryAtPath:g_par_dir withIntermediateDirectories:YES attributes:nil error:nil];
        [[NSJSONSerialization dataWithJSONObject:now options:NSJSONWritingSortedKeys error:nil] writeToFile:stamp_path atomically:YES];
        }
        g_par_have = [NSMutableSet set]; g_par_open = [NSMutableDictionary dictionary]; uint64_t bytes = 0;
        for (NSString *name in [fm contentsOfDirectoryAtPath:g_par_dir error:nil] ?: @[]) if ([name hasSuffix:@".metalarchive"] && ![name hasPrefix:@"batch-"]) {
            [g_par_have addObject:name.stringByDeletingPathExtension];
            bytes += [[fm attributesOfItemAtPath:[g_par_dir stringByAppendingPathComponent:name] error:nil] fileSize];
        }
        // Batch files (par_write_archive): batches.tsv holds key → file, later lines win (a key written again after a miss); a line whose file is gone is skipped
        g_par_bmap = [NSMutableDictionary dictionary]; NSUInteger nb = 0;
        NSString *idx = [NSString stringWithContentsOfFile:[g_par_dir stringByAppendingPathComponent:@"batches.tsv"] encoding:NSUTF8StringEncoding error:nil];
        NSMutableSet *bfiles = [NSMutableSet set];
        for (NSString *ln in [idx componentsSeparatedByString:@"\n"]) {
            NSArray *c = [ln componentsSeparatedByString:@"\t"]; if (c.count != 2 || ![c[1] hasPrefix:@"batch-"]) continue;
            if (![bfiles containsObject:c[1]]) { if (![fm fileExistsAtPath:[g_par_dir stringByAppendingPathComponent:c[1]]]) continue; [bfiles addObject:c[1]]; }
            g_par_bmap[c[0]] = c[1]; [g_par_have addObject:c[0]];
        }
        for (NSString *f in bfiles) { bytes += [[fm attributesOfItemAtPath:[g_par_dir stringByAppendingPathComponent:f] error:nil] fileSize]; nb++; }
        par_global_init();
        par_check_dead_write();
        g_par_on = 1;
        MLOG("pipeline archive %s: %lu pipelines (%lu in %lu batch files, the rest one file each; %.1f MB), opened when used", g_par_dir.UTF8String, (unsigned long)g_par_have.count,
             (unsigned long)g_par_bmap.count, (unsigned long)nb, bytes / 1048576.0);
    });
}
static id<MTLBinaryArchive> par_bundle_for(NSString *key) {   // the package's file for this key, or nil (kept open like the device's)
    par_open_dir();
    if (!key) return nil;
    pthread_mutex_lock(&g_par_mu);
    // Shader loading and pipeline lookup can both reach this set. Failed opens also remove keys.
    if (![g_par_bhave containsObject:key]) { pthread_mutex_unlock(&g_par_mu); return nil; }
    NSString *k = [@"b/" stringByAppendingString:key];
    id<MTLBinaryArchive> a = g_par_open[k];
    if (!a) {
        MTLBinaryArchiveDescriptor *d = [MTLBinaryArchiveDescriptor new]; d.url = [NSURL fileURLWithPath:[g_par_bdir stringByAppendingFormat:@"/%@.metalarchive", key]];
        a = [g_dev newBinaryArchiveWithDescriptor:d error:nil];   // 按文件打开读的不建工作目录（12-17 Mac 实测：打开、从它取管线都不建），不用登记
        if (a) g_par_open[k] = a; else [g_par_bhave removeObject:key];
    }
    pthread_mutex_unlock(&g_par_mu);
    return a;
}
static id<MTLBinaryArchive> par_archive_for(NSString *key) {
    par_open_dir();
    if (!g_par_on || !key) return nil;
    pthread_mutex_lock(&g_par_mu);
    id<MTLBinaryArchive> a = g_par_open[key];
    NSString *bf = a ? nil : g_par_bmap[key];
    if (bf) {   // in a batch file: one open archive per file, shared by its keys
        NSString *fk = [@"f/" stringByAppendingString:bf]; a = g_par_open[fk];
        if (!a) { MTLBinaryArchiveDescriptor *d = [MTLBinaryArchiveDescriptor new]; d.url = [NSURL fileURLWithPath:[g_par_dir stringByAppendingPathComponent:bf]];
                  a = [g_dev newBinaryArchiveWithDescriptor:d error:nil]; if (a) g_par_open[fk] = a; }
        if (a) g_par_open[key] = a; else { [g_par_bmap removeObjectForKey:key]; [g_par_have removeObject:key]; }
    } else if (!a && [g_par_have containsObject:key]) {
        MTLBinaryArchiveDescriptor *d = [MTLBinaryArchiveDescriptor new]; d.url = [NSURL fileURLWithPath:par_file(key)];
        NSError *e = nil; a = [g_dev newBinaryArchiveWithDescriptor:d error:&e];
        if (a) g_par_open[key] = a;
        else { [g_par_have removeObject:key]; [NSFileManager.defaultManager removeItemAtPath:par_file(key) error:nil]; }
    }
    pthread_mutex_unlock(&g_par_mu);
    return a;
}
static BOOL par_has_key(NSString *key) {
    par_open_dir();
    if (!g_par_on || !key) return NO;
    pthread_mutex_lock(&g_par_mu);
    BOOL have = (g_par_bhave && [g_par_bhave containsObject:key]) || (g_par_have && [g_par_have containsObject:key]);
    pthread_mutex_unlock(&g_par_mu);
    return have;
}
static void par_drop(NSString *key) {   // its file did not give the pipeline (another package's libraries under the same key): written again by the next write
    pthread_mutex_lock(&g_par_mu); [g_par_open removeObjectForKey:key]; [g_par_have removeObject:key];
    BOOL batched = g_par_bmap[key] != nil; [g_par_bmap removeObjectForKey:key]; pthread_mutex_unlock(&g_par_mu);
    if (!batched) [NSFileManager.defaultManager removeItemAtPath:par_file(key) error:nil];   // a batch file holds others' pipelines: kept, the key is written again into a new one
    atomic_fetch_add(&g_par_stale, 1);
}
// One pipeline as its own file (a temporary name, then renamed)
// 写盘只经这里：error 给一个真槽位，但永不读、不让 ARC 碰（void **，不是 NSError *__autoreleasing *）。两头各有一个 Metal 缺陷，都实证过：
//   · 给 nil（11-23 – 11-30 的写法）：失败分支里 airntSerializeToURL 不判空就读 *error（macOS 27.0 反汇编 +0x1a4：ldr x0, [x19]），读 0x0 当场崩
//     ——诊断 D-SKTJ / D-A2PJ 等 11 份；Mac 实机复现：编译服务被系统结束（XPC_ERROR_CONNECTION_INTERRUPTED）那一批序列化失败，3 局 3 崩；
//   · 给会被 ARC 写回 retain 的 NSError *（11-23 以前，#756）：老系统交回的指针返回那一刻已失效，retain 即总线错。
//   失败只看返回值
static BOOL par_serialize(id<MTLBinaryArchive> a, NSString *path) {
    void *unread = NULL;
    BOOL (*ser)(id, SEL, NSURL *, void **) = (void *)[(NSObject *)a methodForSelector:@selector(serializeToURL:error:)];
    return ser(a, @selector(serializeToURL:error:), [NSURL fileURLWithPath:path], &unread);
}
static void par_write(NSString *key, id desc) {
    pthread_mutex_lock(&g_par_mu); BOOL have = [g_par_have containsObject:key]; pthread_mutex_unlock(&g_par_mu);
    if (have) return;
    NSError *e = nil; BOOL ok;
    NSString *path = par_file(key), *temp = [path stringByAppendingString:@".tmp"];
    pthread_mutex_lock(&g_par_wmu); int lk = par_ga_lock();   // 跨进程串行（见 par_ga_lock）
    NSSet<NSString *> *before = par_ga_snap();
    @autoreleasepool {
        id<MTLBinaryArchive> a = [g_dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&e];
        // 加管线 / 序列化不取 error（见 par_write_archive：Metal 失败路径交回的 error 是失效指针，读它就崩）
        ok = a && ([desc isKindOfClass:MTLRenderPipelineDescriptor.class] ? [a addRenderPipelineFunctionsWithDescriptor:desc error:nil]
                                                                          : [desc isKindOfClass:MTLMeshRenderPipelineDescriptor.class] ? [a addMeshRenderPipelineFunctionsWithDescriptor:desc error:nil]
                                                                          : [a addComputePipelineFunctionsWithDescriptor:desc error:nil]);
        if (ok && !par_serialize(a, temp)) { ok = NO; atomic_fetch_add(&g_par_ser_failed, 1); }
        if (ok) ok = rename(temp.fileSystemRepresentation, path.fileSystemRepresentation) == 0;
    }
    par_ga_remove_new(before, nil);   // 这里建的那份不登记，写完即删
    par_ga_unlock(lk); pthread_mutex_unlock(&g_par_wmu);
    if (!ok) { unlink(temp.fileSystemRepresentation);
               if (atomic_fetch_add(&g_par_write_failed, 1) < 4) MLOG("【红】 pipeline archive: cannot write %s: %s", path.UTF8String, e ? e.localizedDescription.UTF8String : "adding / serializing failed (Metal's error not read) or rename failed"); return; }
    pthread_mutex_lock(&g_par_mu); [g_par_have addObject:key]; pthread_mutex_unlock(&g_par_mu);
    atomic_fetch_add(&g_par_written, 1);
}
// Written as they are compiled, not after the prewarm: 11-02 on an iPhone 17 Pro (thermal state serious) the first frame waited 64 s for 12,741 of 17,630 lines and the rest
//   52 s more in play; writes after it never finished before the app went to the background, so every start found 0 in the archive and compiled all 17,630 again
// Up to PAR_BATCH pipelines into one file (11-06 a large 3D game on an iPhone, prewarm list 19,077 lines: one file per pipeline wrote about 95 ms each — the
//   lock, two listings of Metal's build folders, a serialization and a 380 KB build folder per pipeline — so a run wrote 446 of 5,830 in 42.6 s, the rest were lost at exit and every
//   start compiled almost everything again behind the 15 s first-frame cap). Measured on this Mac (fresh pipelines): one per file 9.9–10.9 ms each, 32 per file 2.6–4.1 ms each;
//   opening a 32-pipeline file 1.24 ms (0.04 ms a pipeline, a one-pipeline file 0.22 ms), 64 already 4.3 ms and 200 34 ms (the cost that grows with the count, see the top)
#ifndef PAR_BATCH
#define PAR_BATCH 32   // 单测反证编 -DPAR_BATCH=1
#endif
// 写归档崩溃现场（D-SKTJ 等：iOS 26.6–27.2 上崩在 Metal 的 serializeToURL 里，pc 在系统库内读 0x0；不经我们读 error，与 #756 的 11-23 根修不是同一处）：
//   写每一批之前把这批是什么、写到哪先写进静态缓冲（g_par_crumb），serializeToURL 期间置 g_par_in_ser；崩溃处理器（runtime/src/crash.c）
//   见到在序列化里就把缓冲原样写进日志（s2a_par_crash_dump：只用 write，信号处理里可调）。只记、不改行为：这一批照写，失败照旧只看返回值。
//   error 仍不取：11-23 唯一的真崩就是读 Metal 失败路径写回的 error，取回来等于把那处崩溃放回去
static char g_par_crumb[3072]; static _Atomic size_t g_par_crumb_n; static _Atomic int g_par_in_ser; static pthread_t g_par_ser_thr;   // g_par_ser_thr：正在序列化的线程（只认崩的就是它：别的线程崩时写盘线程恰好在写，不把这批当嫌疑）
static const char *par_fn_name(id<MTLFunction> f) { return f ? (f.name.UTF8String ?: "?") : "-"; }
static int par_fn_fc(id<MTLFunction> f) { return f && f.functionConstantsDictionary.count; }   // 声明了函数常量（特化版）
// 把一批的描述写进 out（一行一条，至多 12 条，再加合计与目标路径状态）→ 写了多少字节。纯格式化，单测直接调
static size_t par_crumb_fill(char *out, size_t cap, NSString *name, NSArray<NSArray *> *todo, NSString *dir, NSString *temp) {
    size_t o = 0; unsigned nr = 0, nm = 0, nc = 0, nfc = 0;
    #define PCF(...) do { int w_ = snprintf(out + o, o < cap ? cap - o : 0, __VA_ARGS__); if (w_ > 0) o += (size_t)w_; if (o >= cap) o = cap ? cap - 1 : 0; } while (0)
    for (NSArray *it in todo) { id d = it[1];
        if ([d isKindOfClass:MTLRenderPipelineDescriptor.class]) { MTLRenderPipelineDescriptor *r = d; nr++; nfc += par_fn_fc(r.vertexFunction) || par_fn_fc(r.fragmentFunction); }
        else if ([d isKindOfClass:MTLMeshRenderPipelineDescriptor.class]) { MTLMeshRenderPipelineDescriptor *m = d; nm++; nfc += par_fn_fc(m.objectFunction) || par_fn_fc(m.meshFunction) || par_fn_fc(m.fragmentFunction); }
        else { MTLComputePipelineDescriptor *c = d; nc++; nfc += par_fn_fc(c.computeFunction); } }
    PCF("[s2a]   管线归档这一批（serializeToURL）：批 %s，%lu 条（渲染 %u、网格 %u、计算 %u，其中带函数常量 %u）\n",
        name.UTF8String ?: "?", (unsigned long)todo.count, nr, nm, nc, nfc);
    unsigned k = 0;
    for (NSArray *it in todo) { if (k++ >= 12) break; NSString *key = it[0]; id d = it[1]; const char *ks = key.UTF8String ?: "?";
        if ([d isKindOfClass:MTLRenderPipelineDescriptor.class]) { MTLRenderPipelineDescriptor *r = d;
            PCF("[s2a]   %u 渲染 %.16s 顶点 %s%s 片元 %s%s 颜色0 %lu 深度 %lu 采样 %lu\n", k, ks, par_fn_name(r.vertexFunction), par_fn_fc(r.vertexFunction) ? "(常量)" : "",
                par_fn_name(r.fragmentFunction), par_fn_fc(r.fragmentFunction) ? "(常量)" : "", (unsigned long)r.colorAttachments[0].pixelFormat, (unsigned long)r.depthAttachmentPixelFormat, (unsigned long)r.rasterSampleCount); }
        else if ([d isKindOfClass:MTLMeshRenderPipelineDescriptor.class]) { MTLMeshRenderPipelineDescriptor *m = d;
            PCF("[s2a]   %u 网格 %.16s 任务 %s 网格 %s 片元 %s\n", k, ks, par_fn_name(m.objectFunction), par_fn_name(m.meshFunction), par_fn_name(m.fragmentFunction)); }
        else { MTLComputePipelineDescriptor *c = d; PCF("[s2a]   %u 计算 %.16s %s%s\n", k, ks, par_fn_name(c.computeFunction), par_fn_fc(c.computeFunction) ? "(常量)" : ""); } }
    struct stat st; int de = !stat(dir.fileSystemRepresentation, &st) && S_ISDIR(st.st_mode), dw = de && !access(dir.fileSystemRepresentation, W_OK);
    long long ts = stat(temp.fileSystemRepresentation, &st) ? -1 : (long long)st.st_size;
    struct statfs fs; long long fr = statfs(dir.fileSystemRepresentation, &fs) ? -1 : (long long)((uint64_t)fs.f_bavail * fs.f_bsize >> 20);
    PCF("[s2a]   写到 %s：目录%s%s，临时文件%s%lld 字节，盘剩 %lld MB\n", temp.lastPathComponent.UTF8String ?: "?", de ? "在" : "不在", dw ? "可写" : "不可写", ts < 0 ? "不在 " : "已在 ", ts < 0 ? 0 : ts, fr);
    #undef PCF
    return o;
}
// 崩溃处理器调（runtime/src/crash.c，dlsym 取一次）：崩溃时正在 serializeToURL 里才写；只用 write
void s2a_par_crash_dump(int fd);
__attribute__((visibility("default"), used)) void s2a_par_crash_dump(int fd) {
    if (!atomic_load(&g_par_in_ser) || !pthread_equal(g_par_ser_thr, pthread_self())) return;
    static const char head[] = "[s2a] 【红】 崩在 Metal 的管线归档序列化里（serializeToURL），正在写的这一批：\n";
    size_t n = atomic_load(&g_par_crumb_n); if (n > sizeof g_par_crumb) n = sizeof g_par_crumb;
    ssize_t w = write(fd, head, sizeof head - 1); w = write(fd, g_par_crumb, n); (void)w;
}
// 一批已装进内存归档的管线落盘：只序列化、改名、追加索引（装进去那一下就是这条管线唯一的一次编译，见 par_compile_kept）。调用方持 g_par_wmu
// 每批一行（长帧要能直接对写批判因果）：格式同卡顿打点行「[卡顿·写手] 帧 N 线程 T t=开始–结束 ms 耗时 X ms：…」，
//   帧号 = frames.tsv 的帧号（s2a_ft_frame，上屏计数减 8；只链 libnvn 的单测里弱定义给 0），时刻 now_ns 同其它打点；写完时的帧号也带上。一局最多 600 行
__attribute__((weak)) unsigned long long s2a_ft_frame(void) { return 0; }
static _Atomic long g_par_pending;   // 装进内存批、还没落盘的条数
static void par_write_archive_(id<MTLBinaryArchive> a, NSArray<NSArray *> *items);
static void par_write_archive(id<MTLBinaryArchive> a, NSArray<NSArray *> *items) {
    if (!items.count) return;
    static _Atomic int nlog; const uint64_t t0 = now_ns(), f0 = s2a_ft_frame(), w0 = atomic_load(&g_par_written);
    par_write_archive_(a, items);
    const uint64_t t1 = now_ns();
    if (atomic_fetch_add(&nlog, 1) < 600) { char th[32] = ""; pthread_getname_np(pthread_self(), th, sizeof th);
        MLOG("[卡顿·写手] 帧 %llu 线程 %s t=%.3f–%.3f ms 耗时 %.1f ms：一批 %lu 条（写进 %llu），写完在帧 %llu，内存批里还有 %ld 条", f0, th[0] ? th : "-", t0 / 1e6, t1 / 1e6, (t1 - t0) / 1e6,
             (unsigned long)items.count, (unsigned long long)(atomic_load(&g_par_written) - w0), s2a_ft_frame(), atomic_load(&g_par_pending)); }
}
static void par_write_archive_(id<MTLBinaryArchive> a, NSArray<NSArray *> *items) {
    NSString *name = [NSString stringWithFormat:@"batch-%llx-%d.metalarchive", (unsigned long long)clock_gettime_nsec_np(CLOCK_REALTIME), getpid()];
    NSString *path = [g_par_dir stringByAppendingPathComponent:name], *temp = [path stringByAppendingString:@".tmp"];
    NSMutableArray<NSString *> *keys = [NSMutableArray array]; for (NSArray *it in items) [keys addObject:it[0]];
    BOOL ok = NO;
    int lk = par_ga_lock();
    NSSet<NSString *> *before = par_ga_snap();
    // #618：已在收局就不写（par_may_write）
    if (!par_may_write()) { par_ga_unlock(lk); return; }
    @autoreleasepool {
        // 序列化的 error 给槽位不读（par_serialize；11-23 #756 根修）：唯一留下现场的那次真崩 = serializeToURL:error: 失败返回后 ARC retain 写回的 NSError 时总线错——
        //   Metal 在失败路径交回的 error 指针返回那一刻就已失效，读它（哪怕只是 ARC 的写回 retain）就崩。失败只看返回值、计数（g_par_ser_failed）
        atomic_store(&g_par_crumb_n, par_crumb_fill(g_par_crumb, sizeof g_par_crumb, name, items, g_par_dir, temp)); g_par_ser_thr = pthread_self(); atomic_store(&g_par_in_ser, 1);
        BOOL ser = par_serialize(a, temp);
        if (!ser) { unlink(temp.fileSystemRepresentation); ser = par_serialize(a, temp); if (ser) atomic_fetch_add(&g_par_ser_retry_ok, 1); }   // 同一份归档重试一次（失败也计 g_par_ser_failed）
        atomic_store(&g_par_in_ser, 0);
        if (!ser) { if (atomic_fetch_add(&g_par_ser_failed, 1) < 4) MLOG("【红】 pipeline archive: Metal could not serialize a batch (the batch, as the crash handler would print it):\n%.*s", (int)atomic_load(&g_par_crumb_n), g_par_crumb); }
        else ok = rename(temp.fileSystemRepresentation, path.fileSystemRepresentation) == 0;
    }
    par_ga_remove_new(before, a);
    if (ok) {   // the index after the file: a line always names a file that is there
        NSMutableString *lines = [NSMutableString string]; for (NSString *k in keys) [lines appendFormat:@"%@\t%@\n", k, name];
        FILE *f = fopen([g_par_dir stringByAppendingPathComponent:@"batches.tsv"].fileSystemRepresentation, "a");
        ok = f && fputs(lines.UTF8String, f) >= 0; if (f) ok = (fclose(f) == 0) && ok;
    }
    par_ga_unlock(lk);
    pthread_mutex_lock(&g_par_mu); for (NSString *k in keys) { [g_par_kept removeObjectForKey:k]; [g_par_kept_ps removeObjectForKey:k]; } pthread_mutex_unlock(&g_par_mu);   // 写成：下面记进索引；没写成：下一局再编
    if (!ok) { unlink(temp.fileSystemRepresentation);
               if (atomic_fetch_add(&g_par_write_failed, 1) < 4) MLOG("【红】 pipeline archive: cannot write the batch %s (%lu pipelines): serializing failed (Metal's error not read), or rename / index failed (serializations failed so far %llu)",
                                                                     name.UTF8String, (unsigned long)keys.count, (unsigned long long)atomic_load(&g_par_ser_failed)); return; }
    pthread_mutex_lock(&g_par_mu); for (NSString *k in keys) { g_par_bmap[k] = name; [g_par_have addObject:k]; } pthread_mutex_unlock(&g_par_mu);
    atomic_fetch_add(&g_par_written, keys.count);
}
// ---------- 编即进批（12-17 根修）----------
// 原先预热编完一条只「记下」，另有一个实用档（utility）写手把记下的再编一遍装进归档、序列化：iPhone 一局记下 1644 / 1803 / 2263 条，局中写进 32 / 0 / 238 条，
//   收局 800 ms 补写不完的丢掉，下一局后台再编（12-17 同一路线三局：每局后台重编上千条，开局预热永远补不齐）。写手是一个会被饿住的单独实体，且每条编两次。
// 现在：没命中的管线直接编进一批的内存归档（addXxxPipelineFunctionsWithDescriptor 就是这条唯一的一次编译），再只准命中地从这份归档取（载入，不再编；
//   Mac 12-17 实测从未序列化的内存归档取得到）。一批满 PAR_BATCH 条就由装满它的线程当场序列化落盘；写盘锁正忙就先接着装，攒到两批的量再等锁。
//   最老一条装进去满 PAR_SEAL_MS 还没满的批也落盘（定时器兜底），进后台 / 收局 / 预热结束全部落盘。被杀最多丢「还没满一批、且不到 PAR_SEAL_MS」的那些。
//   批是一个池，不绑线程：编译线程取一份没人在用的装，装完放回（同一份归档同一时刻只有一个线程碰）。Metal 不收进归档的（片元写深度、没有深度附件）照旧直接编
#ifndef PAR_SEAL_MS
#define PAR_SEAL_MS 3000
#endif
enum { PAR_POOL = 16 };
typedef struct { pthread_mutex_t mu; __strong id<MTLBinaryArchive> a; __strong NSMutableArray<NSArray *> *items; uint64_t gen; int ga_ok; } ParBatch;   // ga_ok：a 的工作目录已登记（par_compile_kept）
static ParBatch g_par_pool[PAR_POOL];
static _Atomic uint64_t g_par_kept_miss;   // 装进批了、却从这批取不出来（不该有）：照旧直接编
// 装在内存批里、还没落盘的键 → 批在池里的下标与装进时的代号（(gen << 5) | 下标，g_par_mu）。12-17 iPhone 实机：键只在落盘后才查得到，同键在落盘前再来就再编一份，
//   一局计写 6056 条、下一局只剩 4169 个不同键。现在同键先从那一批取（载入，不编）；批已被取走在写（代号变了）的用编进批时建出的那个管线对象（g_par_kept_ps），
//   不等写完、不再编（12-18 iPhone 实机第四轮：原先照旧编，冷局 228 次整条现编，正落在卡顿最集中的段）；连对象也没有的才照旧编，计「晚了」
static _Atomic uint64_t g_par_kept_hits, g_par_kept_late, g_par_kept_reuse;
static uint64_t g_par_w_t0, g_par_w_n0;
static void par_pool_init(void) { static dispatch_once_t once; dispatch_once(&once, ^{ for (int i = 0; i < PAR_POOL; i++) pthread_mutex_init(&g_par_pool[i].mu, NULL); }); }
// 取出这一批（持 b->mu 时调）：换上空批，返回要写的条目与归档
// 取出了、还没写完的批数（g_par_flight_mu）：par_seal_all 要等它们写完才算「全部落盘」。取出到写完之间这批既不在池里、也不在归档里——
//   12-23 门禁定因：补随包时一批装进第一条起 PAR_SEAL_MS 的定时落盘在负载高时先把它取走、在后台优先级上慢慢写，补编线程的 par_seal_all 见池空就返回，
//   报「补完」时三支的键还一支都没进归档
static pthread_mutex_t g_par_flight_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_par_flight_cv = PTHREAD_COND_INITIALIZER;
static long g_par_flight;
static NSArray<NSArray *> *par_batch_take(ParBatch *b, id<MTLBinaryArchive> *a) {
    NSArray *items = b->items; *a = b->a; b->a = nil; b->items = nil; b->gen++; b->ga_ok = 0;
    if (items.count) { atomic_fetch_sub(&g_par_pending, (long)items.count); pthread_mutex_lock(&g_par_flight_mu); g_par_flight++; pthread_mutex_unlock(&g_par_flight_mu); }
    return items;
}
// 写 par_batch_take 取出的那一批（取出的每一批都要经这里写，计数才归零）
static void par_batch_write(id<MTLBinaryArchive> a, NSArray<NSArray *> *items, int wait) {   // 不持 b->mu 调；wait = 0 时调用方已持 g_par_wmu
    if (!items.count) { if (!wait) pthread_mutex_unlock(&g_par_wmu); return; }
    if (wait) pthread_mutex_lock(&g_par_wmu);
    par_write_archive(a, items);
    pthread_mutex_unlock(&g_par_wmu);
    pthread_mutex_lock(&g_par_flight_mu); g_par_flight--; pthread_cond_broadcast(&g_par_flight_cv); pthread_mutex_unlock(&g_par_flight_mu);
}
// 这一批若还是 gen 那一批、有条目，落盘（定时器与非预热线程装满时用，在后台队列上）
static void par_batch_seal_gen(ParBatch *b, uint64_t gen) {
    pthread_mutex_lock(&b->mu);
    id<MTLBinaryArchive> a = nil; NSArray *items = b->gen == gen && b->items.count ? par_batch_take(b, &a) : nil;
    pthread_mutex_unlock(&b->mu);
    par_batch_write(a, items, 1);
}
static ParBatch *par_batch_get(void) {
    par_pool_init();
    unsigned s = (unsigned)pthread_mach_thread_np(pthread_self());
    for (int i = 0; i < PAR_POOL; i++) { ParBatch *b = &g_par_pool[(s + i) % PAR_POOL]; if (!pthread_mutex_trylock(&b->mu)) return b; }
    ParBatch *b = &g_par_pool[s % PAR_POOL]; pthread_mutex_lock(&b->mu); return b;
}
// e 非空才取 Metal 的错误（只在诊断开关 DM_PSO_REFUSE_WHY=1 下给，见 par_why_on）：#756 那次是序列化失败交回的 error 指针失效、读即崩；
//   加管线这条路有没有同样的坑没证过，所以缺省不取、玩家机上不取，验收局开开关读拒收原因
static BOOL par_add_to_e(id<MTLBinaryArchive> a, id d, NSError **e) {
    return [d isKindOfClass:MTLRenderPipelineDescriptor.class] ? [a addRenderPipelineFunctionsWithDescriptor:d error:e]
         : [d isKindOfClass:MTLMeshRenderPipelineDescriptor.class] ? [a addMeshRenderPipelineFunctionsWithDescriptor:d error:e]
         : [a addComputePipelineFunctionsWithDescriptor:d error:e];
}
// 拒收原因（DM_PSO_REFUSE_WHY=1，12-17 定因用）：按「类别 | 错误域:码」计数，前 16 条带 Metal 的原话；收局 / 预热结束连同分桶一起打（par_kept_line）
static int par_why_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_PSO_REFUSE_WHY"); v = e && !strcmp(e, "1"); } return v; }
static NSMutableDictionary<NSString *, NSNumber *> *g_par_why;   // g_par_mu
static _Atomic int g_par_why_said;
static void par_why_note(id d, NSError *err) {
    const char *cls = [d isKindOfClass:MTLMeshRenderPipelineDescriptor.class] ? "mesh" : [d isKindOfClass:MTLComputePipelineDescriptor.class] ? "compute"
                    : ((MTLRenderPipelineDescriptor *)d).depthAttachmentPixelFormat != MTLPixelFormatInvalid ? "render+depth" : "render";
    NSString *k = [NSString stringWithFormat:@"%s | %@:%ld", cls, err ? err.domain : @"(no error)", err ? (long)err.code : 0L];
    pthread_mutex_lock(&g_par_mu); if (!g_par_why) g_par_why = [NSMutableDictionary dictionary]; g_par_why[k] = @(g_par_why[k].unsignedLongLongValue + 1); pthread_mutex_unlock(&g_par_mu);
    if (atomic_fetch_add(&g_par_why_said, 1) < 16) MLOG("pipeline archive refused (%s): %.300s", k.UTF8String, err ? err.localizedDescription.UTF8String : "Metal gave no error");
}
// a = nil：照旧编（error 交给调用方）；a 给了：只准从 a 取（不命中返回 nil）
static id par_build_with(id d, id<MTLBinaryArchive> a, NSError **e) {
    MTLPipelineOption o = a ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone; id ps;
    if (a) [d setBinaryArchives:@[a]];
    if ([d isKindOfClass:MTLRenderPipelineDescriptor.class]) ps = a ? [g_dev newRenderPipelineStateWithDescriptor:d options:o reflection:nil error:nil] : [g_dev newRenderPipelineStateWithDescriptor:d error:e];
    else if ([d isKindOfClass:MTLMeshRenderPipelineDescriptor.class]) ps = [g_dev newRenderPipelineStateWithMeshDescriptor:d options:o reflection:nil error:a ? nil : e];
    else ps = [g_dev newComputePipelineStateWithDescriptor:d options:o reflection:nil error:a ? nil : e];
    if (a) [d setBinaryArchives:nil];
    return ps;
}
// 同键还在内存批里没落盘：持那一批的锁从它取（只准命中，载入不编）。批已被取走写盘（代号变了）返回 nil，调用方照旧编
static id par_from_kept(NSString *key, id d) {
    if (!key || !g_par_on) return nil;
    pthread_mutex_lock(&g_par_mu); NSNumber *v = g_par_kept[key]; pthread_mutex_unlock(&g_par_mu);
    if (!v) return nil;
    const uint64_t x = v.unsignedLongLongValue; ParBatch *b = &g_par_pool[x & 31];
    pthread_mutex_lock(&b->mu);
    id ps = b->gen == x >> 5 && b->a ? par_build_with(d, b->a, NULL) : nil;
    pthread_mutex_unlock(&b->mu);
    if (ps) { atomic_fetch_add(&g_par_kept_hits, 1); return ps; }
    pthread_mutex_lock(&g_par_mu); ps = g_par_kept_ps[key]; pthread_mutex_unlock(&g_par_mu);   // 那一批在写：管线状态对象建好即不可变、可跨线程共用，直接给同一个
    atomic_fetch_add(ps ? &g_par_kept_reuse : &g_par_kept_late, 1);
    return ps;
}
static void par_refused_note(id d, int noarch) {
    if (noarch) { atomic_fetch_add(&g_par_ref_cls[8], 1); return; }
    if ([d isKindOfClass:MTLRenderPipelineDescriptor.class]) { MTLRenderPipelineDescriptor *r = d; atomic_fetch_add(&g_par_ref_cls[0], 1);
        if (r.depthAttachmentPixelFormat != MTLPixelFormatInvalid) atomic_fetch_add(&g_par_ref_cls[3], 1);
        if (r.stencilAttachmentPixelFormat != MTLPixelFormatInvalid) atomic_fetch_add(&g_par_ref_cls[4], 1);
        if (par_fn_fc(r.vertexFunction) || par_fn_fc(r.fragmentFunction)) atomic_fetch_add(&g_par_ref_cls[5], 1);
        if (r.rasterSampleCount > 1) atomic_fetch_add(&g_par_ref_cls[6], 1);
        if (!r.fragmentFunction) atomic_fetch_add(&g_par_ref_cls[7], 1); }
    else atomic_fetch_add(&g_par_ref_cls[[d isKindOfClass:MTLMeshRenderPipelineDescriptor.class] ? 1 : 2], 1);
}
static void par_kept_line(const char *why) {
    if (!pthread_mutex_trylock(&g_par_wmu)) { par_ga_retry_later(); pthread_mutex_unlock(&g_par_wmu); }   // 写完当场删不掉的 Metal 临时目录再删一次；写锁被占（写卡住）就不等，收局不能陪它
    uint64_t c[9]; for (int i = 0; i < 9; i++) c[i] = atomic_load(&g_par_ref_cls[i]);
    MLOG("pipeline archive at the %s: %llu taken from a batch not yet written (same key again), %llu came while their batch was being written (%llu used the pipeline built into it, %llu compiled again); "
         "refused by Metal: render %llu (with depth %llu, stencil %llu, function constants %llu, multisample %llu, no fragment %llu), mesh %llu, compute %llu; no batch archive %llu; "
         "serializations failed %llu, %llu of them written on the retry; Metal build folders removed late %llu, still left %llu (removed at the next start)", why,
         (unsigned long long)atomic_load(&g_par_kept_hits), (unsigned long long)(atomic_load(&g_par_kept_reuse) + atomic_load(&g_par_kept_late)),
         (unsigned long long)atomic_load(&g_par_kept_reuse), (unsigned long long)atomic_load(&g_par_kept_late),
         (unsigned long long)c[0], (unsigned long long)c[3], (unsigned long long)c[4], (unsigned long long)c[5], (unsigned long long)c[6], (unsigned long long)c[7],
         (unsigned long long)c[1], (unsigned long long)c[2], (unsigned long long)c[8],
         (unsigned long long)atomic_load(&g_par_ser_failed), (unsigned long long)atomic_load(&g_par_ser_retry_ok),
         (unsigned long long)atomic_load(&g_par_ga_late_ok), (unsigned long long)atomic_load(&g_par_ga_late_left));
#if !TARGET_OS_IPHONE
    MLOG("pipeline archive at the %s: cross-process lock for Metal's build folders taken %llu times, waited %.1f ms in all, %.1f ms at most", why,
         (unsigned long long)atomic_load(&g_par_xlk_n), atomic_load(&g_par_xlk_wait_ns) / 1e6, atomic_load(&g_par_xlk_wait_max_ns) / 1e6);
#endif
    pthread_mutex_lock(&g_par_mu); NSDictionary<NSString *, NSNumber *> *w = [g_par_why copy]; pthread_mutex_unlock(&g_par_mu);
    for (NSString *k in [w keysSortedByValueUsingComparator:^NSComparisonResult(NSNumber *x, NSNumber *y) { return [y compare:x]; }])
        MLOG("pipeline archive refused at the %s: %llu × %s", why, w[k].unsignedLongLongValue, k.UTF8String);
}
// 没命中的一条：编进一批、从批里取，归档关着 / 不写 / 收局中照旧直接编
static id par_compile_kept(NSString *key, id d, NSError **e) {
    if (!key || !g_par_on || g_par_harvest || g_par_nowrite || atomic_load(&g_par_ending) || atomic_load(&g_par_closing)) return PAR_INFLIGHT(par_build_with(d, nil, e));
    ParBatch *b = par_batch_get(); id ps = nil; BOOL added = NO, first = NO; uint64_t gen; NSArray *full = nil; id<MTLBinaryArchive> fa = nil; int own = 0;
    NSError *why = nil; const int rw = par_why_on(); BOOL tried = NO;
    if (!b->a || !b->ga_ok) {   // 这一批的工作目录还没登记（新建，或之前加的都被拒、Metal 还没建目录）：这次加管线在 g_par_gamu 里，新出现的目录记到这一批名下。
        //   Metal 在第一次「加成」时才建目录（被拒的不建）：只在新建时登记不够——12-18 iPhone 实机第三轮一批第一条被拒、下一条加成时建的目录没人登记，
        //   被同时写盘的另一批当成「新出现、没人要」删了，这一批之后 53 条全拒
        int glk; NSSet *gb = par_ga_hold(&glk);
        if (!b->a) b->a = [g_dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:nil];
        if (b->a) { added = PAR_INFLIGHT(par_add_to_e(b->a, d, rw ? &why : NULL)); tried = YES; }
        if (par_ga_own_end(b->a, gb, glk)) b->ga_ok = 1;
    }
    if (b->a && !tried) added = PAR_INFLIGHT(par_add_to_e(b->a, d, rw ? &why : NULL));   // 这一条唯一的一次编译
    if (added) ps = par_build_with(d, b->a, NULL);           // 从这一批取：载入，不编
    if (ps) { if (!b->items) b->items = [NSMutableArray array]; first = !b->items.count; [b->items addObject:@[key, d]]; atomic_fetch_add(&g_par_pending, 1);
              pthread_mutex_lock(&g_par_mu); if (!g_par_kept) g_par_kept = [NSMutableDictionary dictionary];
              g_par_kept[key] = @((b->gen << 5) | (uint64_t)(b - g_par_pool));
              if (!g_par_kept_ps) g_par_kept_ps = [NSMutableDictionary dictionary]; g_par_kept_ps[key] = ps; pthread_mutex_unlock(&g_par_mu); }   // 落盘前同键再来从这一批取（par_from_kept）
    NSUInteger n = b->items.count; gen = b->gen;
    // 满一批：预热 / 补编线程（par_write_in_place）就地落盘；写盘锁正忙先接着装，攒到两批再等。别的线程（提交线程的网格管线）交后台队列，不在出图路上写盘
    if (n >= PAR_BATCH && par_write_in_place) {
        if (!pthread_mutex_trylock(&g_par_wmu)) own = 1;
        if (own || n >= 2 * PAR_BATCH) full = par_batch_take(b, &fa);
    }
    if (!g_par_w_t0 && ps) { pthread_mutex_lock(&g_par_mu); if (!g_par_w_t0) { g_par_w_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); g_par_w_n0 = atomic_load(&g_par_written); } pthread_mutex_unlock(&g_par_mu); }
    pthread_mutex_unlock(&b->mu);
    if (full) par_batch_write(fa, full, !own);
    else if (n >= PAR_BATCH && !par_write_in_place) dispatch_async(s2a_qos_global(S2A_QOS_IO_BG), ^{ par_batch_seal_gen(b, gen); });
    if (first && !full) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)PAR_SEAL_MS * 1000000), s2a_qos_global(S2A_QOS_IO_BG), ^{ par_batch_seal_gen(b, gen); });
    if (ps) return ps;
    if (added) { if (atomic_fetch_add(&g_par_kept_miss, 1) < 2) MLOG("【红】 pipeline archive: pipeline %s was added to the batch but did not come out of it: compiled directly", key.UTF8String); }
    ps = PAR_INFLIGHT(par_build_with(d, nil, e));
    // Metal 不收进归档的管线（12-05 D-G632 复测局，iPhone 每局 2 条）：片元写深度、管线没有深度附件——Switch 上合法，运行时照样建得出、画得对，只是归档按规则不收，
    //   这几条每局在后台预热里再编（提交线程首遇现建 0 条）。不是写盘缺陷：不报红、不计写盘失败，前 2 次列出是哪条（同崩溃现场格式）
    if (ps && !added) {
        atomic_fetch_add(&g_par_refused, 1);
        par_refused_note(d, !b->a);   // 拒收按特征分桶（建不出批归档的另记，不算拒收的一类）
        if (rw && b->a) par_why_note(d, why);
        if (atomic_fetch_add(&g_par_refused_logs, 1) < 8) { char buf[3072]; size_t bn = par_crumb_fill(buf, sizeof buf, @"-", @[@[key, d]], g_par_dir, @"-");
            MLOG("pipeline archive: Metal does not archive this pipeline (e.g. a fragment shader that writes depth with no depth attachment): it is built again in each run's prewarm:\n%.*s", (int)bn, buf); }
    }
    return ps;
}
// 全部批落盘（含别的线程已取走、还在写的）。deadline = 0 不限时；限时的按最近每条写盘耗时（g_par_item_ns）跳过剩下时间写不完的批，等在写的也只等到点
static _Atomic uint64_t g_par_item_ns;
static void par_seal_all(uint64_t deadline) {
    par_pool_init();
    for (int i = 0; i < PAR_POOL; i++) @autoreleasepool {
        ParBatch *b = &g_par_pool[i];
        pthread_mutex_lock(&b->mu);
        NSUInteger n = b->items.count; uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), per = atomic_load(&g_par_item_ns);
        int fits = !deadline || (now < deadline && (!per || n * per <= deadline - now));
        id<MTLBinaryArchive> a = nil; NSArray *items = n && fits ? par_batch_take(b, &a) : nil;
        pthread_mutex_unlock(&b->mu);
        if (!items) continue;
        uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); par_batch_write(a, items, 1);
        atomic_store(&g_par_item_ns, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / items.count);
    }
    // 别的线程（定时落盘、装满它的线程）已取走、还在写的批也写完才返回；限时的到点就走
    pthread_mutex_lock(&g_par_flight_mu);
    while (g_par_flight) {
        if (!deadline) { pthread_cond_wait(&g_par_flight_cv, &g_par_flight_mu); continue; }
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); if (now >= deadline) break;
        struct timespec rel = {(time_t)((deadline - now) / 1000000000ull), (long)((deadline - now) % 1000000000ull)};
        pthread_cond_timedwait_relative_np(&g_par_flight_cv, &g_par_flight_mu, &rel);
    }
    pthread_mutex_unlock(&g_par_flight_mu);
}
// #618：进程正常收局（runtime/src/lifecycle.c s2a_host_shutdown 一开头经 dlsym 调，两个 _exit(0) 出口之前）：不再起新的一批写。
//   还在内存批里的先限时落盘（PAR_EXIT_MS；收局兜底 1.5 s、其余收尾实测 0.1 s 上下），到点就走，剩下的下一局再来；不留任何标记，下一局照常写
enum { PAR_EXIT_MS = 800, PAR_BG_MS = 3000 };
static int g_par_exit_ms = PAR_EXIT_MS;   // 单测改短
static long par_left(void) { return atomic_load(&g_par_pending); }
// 至多 ms 毫秒把内存批落盘，返回还剩几条。写在前台优先级的另一个线程上做，到点不等它：
//   写到一半的那批随进程结束，索引在批文件写好之后才追加，下一局读不到半份
static long par_flush_for(int ms, const char *why) {
    long n0 = g_par_on ? par_left() : 0; uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), dl = t0 + (uint64_t)ms * 1000000;
    if (!n0) return 0;
    uint64_t w0 = atomic_load(&g_par_written); dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ par_seal_all(dl); dispatch_semaphore_signal(sem); });
    long late = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * 1000000)), left = par_left();
    MLOG("pipeline archive: writing what was kept in memory, at the %s: %ld waiting, %llu written, %ld left for the next run, %.0f ms (limit %d ms%s)", why, n0,
         (unsigned long long)(atomic_load(&g_par_written) - w0), left, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6, ms, late ? ", reached" : "");
    return left;
}
// 进后台（ios/app.m，图形停好之后、系统给的后台时间之内）：系统随时可能收走进程，先把记下的写了；不停写、回前台照常
void s2a_pso_archive_background(void);
__attribute__((visibility("default"), used)) void s2a_pso_archive_background(void) { par_flush_for(PAR_BG_MS, "switch to the background"); }
void s2a_pso_archive_exit(void);
void s2a_pso_archive_exit(void) {
    atomic_store(&g_par_ending, 1);
    par_flush_for(g_par_exit_ms, "run end");
    par_kept_line("run end");
    par_footprint_mark("run end");   // 收局常驻（同首帧那行一起判预建没往上加）
    pthread_mutex_lock(&g_par_mkmu);
    atomic_store(&g_par_closing, 1);
    pthread_mutex_unlock(&g_par_mkmu);
}
// After the prewarm: every batch still in memory written (on the prewarm's own thread, in the background), and how far the writes are
static void par_flush_bg(void) {
    if (!g_par_on) return;
    par_seal_all(0);
    pthread_mutex_lock(&g_par_mu); uint64_t t0 = g_par_w_t0, n0 = g_par_w_n0; pthread_mutex_unlock(&g_par_mu);
    if (!t0) return;
    MLOG("pipeline archive: %llu pipelines compiled into the archive in %.1f s since the first miss, %ld still in memory (Metal build folders removed so far %llu)",
         (unsigned long long)(atomic_load(&g_par_written) - n0), (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e9, par_left(), (unsigned long long)atomic_load(&g_par_ga_removed));
    par_kept_line("prewarm end");
}
static _Atomic uint64_t g_par_dedup, g_par_dedup_ns;   // 等了别人在编的同一条：次数、总等待
// 只读计数（单测按事件判、不量墙钟，t_nvn_pso_inflight）：进入「等别人在编的同键」的次数；编完时慢编译定时器还没到的次数。不改行为
static _Atomic uint64_t g_par_wait_enter, g_par_slow_fast;
static void pb_footprint_line(uint64_t built, uint64_t hit, uint64_t compiled);   // nvn_pso_budget.inc：每 256 条一行常驻条数与占用（D-EH7W）
// 首帧 / 收局各强制打一行常驻（每满 256 条那行在建得少的局里可能一行都没有，判不了首帧常驻）
static void par_footprint_mark(const char *why) {
    uint64_t h = atomic_load(&g_par_hits), m = atomic_load(&g_par_misses);
    MLOG("pipeline footprint at the %s:", why); pb_footprint_line(h + m, h, m);
}
static void par_count(int hit) {
    uint64_t h = hit ? atomic_fetch_add(&g_par_hits, 1) + 1 : atomic_load(&g_par_hits), m = hit ? atomic_load(&g_par_misses) : atomic_fetch_add(&g_par_misses, 1) + 1;
    if (!((h + m) & 255)) pb_footprint_line(h + m, h, m);
    if (!((h + m) & (h + m - 1)) && h + m >= 256) MLOG("pipeline archive: %llu builds, %llu from the archive, %llu compiled; %llu written this run, %llu not archivable (Metal refused), %llu stale files rewritten; %llu waited for the same key another thread was building (%.1f ms in all)",
                                                      (unsigned long long)(h + m), (unsigned long long)h, (unsigned long long)m, (unsigned long long)atomic_load(&g_par_written), (unsigned long long)atomic_load(&g_par_refused), (unsigned long long)atomic_load(&g_par_stale),
                                                      (unsigned long long)atomic_load(&g_par_dedup), atomic_load(&g_par_dedup_ns) / 1e6);
}
// 在途去重（11-05 能耗线）：同一归档键同时只编一次。预热工人（warm_task，utility QoS）、提交线程（pso_get_ 首遇）、并行预编都经 par_render / par_compute；
//   原先各编各的：提交线程急用的那条若正被预热工人编着，它自己再编一遍，两份一起排编译服务（Switch2 线时之笛读数：与提交线程重复建同一条；
//   斯普拉遁3 c1104_r2 第 232 帧单条首用等待 36.7 s）。现在后到的等先到的那份、把自己的 QoS 借给它（同 flight_wait_locked），拿同一个管线对象（Metal 管线对象线程安全）；
//   先到的失败（nil）时后到的自己再编一次，取它自己的错误信息
@interface ParFlight : NSObject { @public dispatch_group_t done; id result; pthread_t builder; _Atomic int gave_up; } @end
@implementation ParFlight @end
static NSMutableDictionary<NSString *, ParFlight *> *g_par_flights;
// 调用方等不及先走了（par_compute_wait 超时）、之后才编完的管线：下一次同键请求直接取走（#884）
static NSMutableDictionary<NSString *, id> *g_par_late;
static os_unfair_lock g_par_fl_lock = OS_UNFAIR_LOCK_INIT;
// 进：有人在编同一键 → 等它编完返回 1、*out = 它的结果；否则登记本线程为编者、*mine = 本次的在途记录，返回 0。
//   wait_ns < 0 = 一直等（原行为）；≥ 0 = 至多等这么久：等不到（或这一键早有人等超时过）返回 1、*out = nil、*gave_up = 1，在途记录留着、编者照常编完（#884）
static int par_fl_enter_wait(NSString *key, id *out, ParFlight **mine, int64_t wait_ns, int *gave_up) {
    *mine = nil; *out = nil; if (gave_up) *gave_up = 0;
    if (!key) return 0;
    os_unfair_lock_lock(&g_par_fl_lock);
    id late = g_par_late[key];
    if (late) { [g_par_late removeObjectForKey:key]; os_unfair_lock_unlock(&g_par_fl_lock); *out = late; return 1; }
    ParFlight *f = g_par_flights[key];
    if (f) {
        if (wait_ns >= 0 && atomic_load(&f->gave_up)) { os_unfair_lock_unlock(&g_par_fl_lock); if (gave_up) *gave_up = 1; return 1; }   // 已有人等超时：不再每次都等满
        pthread_override_t ov = f->builder && !pthread_equal(f->builder, pthread_self()) ? pthread_override_qos_class_start_np(f->builder, qos_class_self(), 0) : NULL;
        os_unfair_lock_unlock(&g_par_fl_lock);
        struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0); atomic_fetch_add(&g_par_wait_enter, 1);
        long w = dispatch_group_wait(f->done, wait_ns < 0 ? DISPATCH_TIME_FOREVER : dispatch_time(DISPATCH_TIME_NOW, wait_ns));
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (ov) pthread_override_qos_class_end_np(ov);
        atomic_fetch_add(&g_par_dedup, 1); atomic_fetch_add(&g_par_dedup_ns, (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec)));
        if (w) { atomic_store(&f->gave_up, 1); if (gave_up) *gave_up = 1; return 1; }
        *out = f->result; return 1;
    }
    f = [ParFlight new]; f->done = dispatch_group_create(); dispatch_group_enter(f->done); f->builder = pthread_self();
    if (!g_par_flights) g_par_flights = [NSMutableDictionary dictionary];
    g_par_flights[key] = f; *mine = f;
    os_unfair_lock_unlock(&g_par_fl_lock);
    return 0;
}
static int par_fl_enter(NSString *key, id *out, ParFlight **mine) { return par_fl_enter_wait(key, out, mine, -1, NULL); }
static void par_fl_leave(NSString *key, ParFlight *mine, id result) {   // 编者编完：登记结果、摘掉在途、放行等它的；有人等超时先走了的，结果留给下一次同键请求
    if (!mine) return;
    os_unfair_lock_lock(&g_par_fl_lock); mine->result = result; [g_par_flights removeObjectForKey:key];
    if (result && atomic_load(&mine->gave_up)) { if (!g_par_late) g_par_late = [NSMutableDictionary dictionary]; g_par_late[key] = result; }
    os_unfair_lock_unlock(&g_par_fl_lock);
    dispatch_group_leave(mine->done);
}
static id<MTLRenderPipelineState> par_render_(MTLRenderPipelineDescriptor *d, NSString *key, NSError **e);
static id<MTLComputePipelineState> par_compute_(id<MTLFunction> fn, NSString *key, NSError **e);
// A pipeline build that is still running after PAR_SLOW_MS says so, with its archive key, its functions (s<MSL digest>_<entry>: the package maps the digest to the shader key) and the building thread (11-05 Switch 2 Ocarina of Time, test device 2: the submit
//   thread stood inside a compute pipeline build for over 30 s on the first gameplay frame, and nothing in the log named the shader, because a build is logged only when it
//   returns). The note fires from a timer while the build still runs; a build that took longer than PAR_SLOW_MS also logs its time when it returns, and whether it built or failed (11-05: a compile the system killed at its 150 MB limit returned nil after 8.4 s and read as built). Nothing else changes.
enum { PAR_SLOW_MS = 5000 };
static int g_par_slow_ms = PAR_SLOW_MS;   // 单测改短
// #065090：慢编译那一行带上 MSL 摘要（谁的源、行数、哈希、main0 体多长、大计算核拆分 DshOutline 拆没拆，见 msl_note），回落翻译的还把源文件留一份
//   <键>.slow.metal 在兜底目录（诊断包随 .inflight / .fail 一起带走，ios/diag.m）：发版后同类停帧还在，就能当场判拆分是没覆盖到还是拆了也慢。
//   调用方在本线程建管线前设 t_par_msl_note / t_par_msl_src（par_slow_begin 同步拷走），建完清空
static __thread const char *t_par_msl_note, *t_par_msl_src;
enum { PAR_SLOW_KEEP_MAX = 4 };   // 一局至多留几份源
static void par_slow_keep_src(const char *src) {
    static _Atomic int n;
    size_t L = strlen(src); if (L < 7 || strcmp(src + L - 6, ".metal") || atomic_fetch_add(&n, 1) >= PAR_SLOW_KEEP_MAX) return;
    NSString *s = @(src), *d = [[s stringByDeletingPathExtension] stringByAppendingString:@".slow.metal"];
    [NSFileManager.defaultManager removeItemAtPath:d error:nil];
    NSError *e = nil; BOOL ok = [NSFileManager.defaultManager copyItemAtPath:s toPath:d error:&e];
    MLOG("%s MSL source %s kept as %s for the diagnostic package%s%s", ok ? "slow pipeline:" : "【红】 slow pipeline:", s.lastPathComponent.UTF8String, d.lastPathComponent.UTF8String, ok ? "" : ": ", ok ? "" : e.localizedDescription.UTF8String);
}
typedef struct { _Atomic int done; char key[96]; char kind[8]; char thread[32]; char fns[160]; char note[224]; char src[1024]; uint64_t t0; } ParSlow;
static ParSlow *par_slow_begin(NSString *key, const char *kind, NSString *fns) {
    ParSlow *w = calloc(1, sizeof *w); if (!w) return NULL;
    snprintf(w->key, sizeof w->key, "%s", key ? key.UTF8String : "-"); snprintf(w->kind, sizeof w->kind, "%s", kind); snprintf(w->fns, sizeof w->fns, "%s", fns ? fns.UTF8String : "-");
    snprintf(w->note, sizeof w->note, "%s", t_par_msl_note ? t_par_msl_note : "unknown"); snprintf(w->src, sizeof w->src, "%s", t_par_msl_src ? t_par_msl_src : "");
    pthread_getname_np(pthread_self(), w->thread, sizeof w->thread); w->t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    atomic_store(&w->done, 0);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)g_par_slow_ms * 1000000), s2a_qos_global(S2A_QOS_IO_BG), ^{
        if (atomic_exchange(&w->done, 2) == 1) { free(w); return; }   // the build returned first: its end freed nothing and left the memory to this block
        MLOG("【红】 %s pipeline %s (functions %s) still compiling after %d ms on thread %s; MSL: %s", w->kind, w->key, w->fns, g_par_slow_ms, w->thread[0] ? w->thread : "?", w->note);
        if (w->src[0]) par_slow_keep_src(w->src);   // 编完先返回就不进这里：只留真慢的
    });
    return w;
}
static void par_slow_end(ParSlow *w, int ok) {
    if (!w) return;
    double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - w->t0) / 1e6;
    if (ms >= g_par_slow_ms) MLOG("%s%s pipeline %s (functions %s) %s after %.0f ms on thread %s", ok ? "" : "【红】 ", w->kind, w->key, w->fns, ok ? "built" : "FAILED", ms, w->thread[0] ? w->thread : "?");
    if (atomic_exchange(&w->done, 1) == 2) free(w);   // the timer already ran: the memory is the end's to free
    else atomic_fetch_add(&g_par_slow_fast, 1);
}
// Build a render pipeline through the archive. key = par_rkey(...), nil = not archived (built as before)
static id<MTLRenderPipelineState> par_render(MTLRenderPipelineDescriptor *d, NSString *key, NSError **e) {
    id got; ParFlight *mine;
    if (par_fl_enter(key, &got, &mine) && got) return got;
    ParSlow *sw = par_slow_begin(key, "render", [NSString stringWithFormat:@"%@ %@", d.vertexFunction.name ?: @"-", d.fragmentFunction.name ?: @"-"]);
    id<MTLRenderPipelineState> ps = par_render_(d, key, e);
    par_slow_end(sw, ps != nil);
    par_fl_leave(key, mine, ps);
    return ps;
}
static id<MTLRenderPipelineState> par_mesh_(MTLMeshRenderPipelineDescriptor *m, NSString *key, NSError **e) {
    id<MTLBinaryArchive> b = par_bundle_for(key);
    if (b) {
        m.binaryArchives = @[b];
        id<MTLRenderPipelineState> ps = [g_dev newRenderPipelineStateWithMeshDescriptor:m options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:nil];
        m.binaryArchives = nil;
        if (ps) { par_count(1); return ps; }
    }
    id<MTLBinaryArchive> a = par_archive_for(key);
    if (a) {
        m.binaryArchives = @[a];
        id<MTLRenderPipelineState> ps = [g_dev newRenderPipelineStateWithMeshDescriptor:m options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:nil];
        m.binaryArchives = nil;
        if (ps) { par_count(1); return ps; }
        par_drop(key);
    }
    { id kp = par_from_kept(key, m); if (kp) { par_count(1); return kp; } }   // 同键还在内存批里没落盘：从那一批取，不再编第二遍
    if (key && g_par_on) par_count(0);
    atomic_fetch_add(&g_par_compiled, 1);   // 真编也计（同 par_render_ / par_compute_）：原先漏了，时之笛首装前缀全是 task / mesh 管线时报「0 really compiled」、③ 先建基础的门槛（≥ 32）永远不到
    if (key && g_par_on && !g_par_harvest) return par_compile_kept(key, m, e);   // 网格管线不论哪个线程都进归档（满一批时非预热线程交后台队列落盘）
    id<MTLRenderPipelineState> ps = PAR_INFLIGHT([g_dev newRenderPipelineStateWithMeshDescriptor:m options:MTLPipelineOptionNone reflection:nil error:e]);
    if (ps && key && g_par_on && g_par_harvest) par_write(key, m);
    return ps;
}
// Build a task / mesh pipeline through the archive. key = par_mkey(...), nil = not archived.
static id<MTLRenderPipelineState> par_mesh(MTLMeshRenderPipelineDescriptor *m, NSString *key, NSError **e) {
    id got; ParFlight *mine;
    if (par_fl_enter(key, &got, &mine) && got) return got;
    ParSlow *sw = par_slow_begin(key, "mesh", [NSString stringWithFormat:@"%@ %@ %@", m.objectFunction.name ?: @"-", m.meshFunction.name ?: @"-", m.fragmentFunction.name ?: @"-"]);
    id<MTLRenderPipelineState> ps = par_mesh_(m, key, e);
    par_slow_end(sw, ps != nil);
    par_fl_leave(key, mine, ps);
    return ps;
}
// 重译抢跑（par_compute_wait）：调用方在本线程设 t_par_race（只用一次、取走即清）；块在后台跑、返回替代管线或 nil（做不了）
typedef id<MTLComputePipelineState> (^ParRace)(void);
static __thread __unsafe_unretained ParRace t_par_race;   // 调用方的强引用撑着这次调用
static int64_t g_par_race_wait_ns = 60ll * 1000000000;   // 抢跑在途时的等待上限（单测改短）
static _Atomic uint64_t g_par_race_n, g_par_race_won, g_par_race_lost;   // 起了几次抢跑、抢跑先好、原管线先好
@interface ParWait : NSObject { @public dispatch_semaphore_t sem; int odone, rstate; id<MTLComputePipelineState> ores, rres; NSError *oerr; } @end   // rstate：0 没起 / 1 在跑 / 2 好了 / 3 做不了 / 4 已处理
@implementation ParWait @end
// 建计算管线的实现（单测换成不返回 / 晚返回的桩，#884）
static id<MTLComputePipelineState> (*g_par_compute_impl)(id<MTLFunction>, NSString *, NSError **) = par_compute_;
// 至多等 wait_ns 建一条计算管线（< 0 = 一直等，原行为）。#884：Metal 编译服务对一条计算管线现编一直不返回，提交线程跟着卡死、开场剧情固定定格。
//   有界时在后台队列编、调用方等到上限就返回 nil 且 *gave_up = 1（调用方跳过这一次、不记失败）；后台照常编完，结果登记给下一次同键请求（g_par_late）。
//   同键已经有人等超时过：后到的不再等满、直接 *gave_up = 1
static id<MTLComputePipelineState> par_compute_wait(id<MTLFunction> fn, NSString *key, NSError **e, int64_t wait_ns, int *gave_up) {
    if (gave_up) *gave_up = 0;
    if (!fn) return nil;
    // 在途键：有界时没有归档键也要登记在途（函数对象地址），否则卡住的编译每次派发都再起一份、越堆越多；交给 Metal 的归档键照旧是 key
    NSString *fk = key ?: (wait_ns >= 0 ? [NSString stringWithFormat:@"fn:%p", (__bridge void *)fn] : nil);
    id got; ParFlight *mine; int gu = 0;
    if (par_fl_enter_wait(fk, &got, &mine, wait_ns, &gu)) {
        if (got) return got;
        if (gu) { if (gave_up) *gave_up = 1; return nil; }
    }
    ParSlow *sw = par_slow_begin(key ? key : fn.name, "compute", fn.name);
    if (wait_ns < 0) {
        id<MTLComputePipelineState> ps = g_par_compute_impl(fn, key, e);
        par_slow_end(sw, ps != nil);
        par_fl_leave(fk, mine, ps);
        return ps;
    }
    // 重译抢跑（v0.4.1，#065090）：调用方给了 t_par_race（出包库是旧翻译器出的计算着色器）→ 编满 g_par_slow_ms 还没完就在后台起一份重译管线，谁先好用谁，执行的就是这一次派发
    //   （跳过这一次救不回来：诊断 D-EVQ3 卡住那支 20.5 秒后自己编出，之后 18 秒游戏仍不出帧——它在等被跳过那次派发的结果）。抢跑在途时上限放宽到 g_par_race_wait_ns，
    //   抢跑做不了（返回 nil）上限回到 wait_ns；两边都没好到上限才跳过（#884 的老行为）
    ParWait *w = [ParWait new]; w->sem = dispatch_semaphore_create(0);
    ParFlight *m2 = mine; NSString *k2 = key, *fk2 = fk; id<MTLFunction> f2 = fn;
    dispatch_async(dispatch_get_global_queue(qos_class_self(), 0), ^{
        NSError *ee = nil; id<MTLComputePipelineState> r = g_par_compute_impl(f2, k2, &ee);
        par_slow_end(sw, r != nil);
        w->ores = r; w->oerr = ee;
        par_fl_leave(fk2, m2, r);
        __atomic_store_n(&w->odone, 1, __ATOMIC_RELEASE); dispatch_semaphore_signal(w->sem);
    });
    ParRace race = t_par_race;
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); int64_t cap = wait_ns, race_at = race ? (int64_t)g_par_slow_ms * 1000000 : -1;
    for (;;) {
        int64_t el = (int64_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0), until = race_at >= 0 && race_at < cap ? race_at : cap;
        long to = until > el ? dispatch_semaphore_wait(w->sem, dispatch_time(DISPATCH_TIME_NOW, until - el)) : 1;
        if (__atomic_load_n(&w->odone, __ATOMIC_ACQUIRE)) {
            if (__atomic_load_n(&w->rstate, __ATOMIC_ACQUIRE) == 1) atomic_fetch_add(&g_par_race_lost, 1);
            if (e) *e = w->oerr;
            return w->ores;
        }
        int rs = __atomic_load_n(&w->rstate, __ATOMIC_ACQUIRE);
        if (rs == 2) {   // 原管线还在编：在途记录照「等超时过」处理，同键后到的有界请求不再等满（结果仍登记给下一次，g_par_late）
            if (m2) { os_unfair_lock_lock(&g_par_fl_lock); if (!m2->result) atomic_store(&m2->gave_up, 1); os_unfair_lock_unlock(&g_par_fl_lock); }
            atomic_fetch_add(&g_par_race_won, 1); return w->rres;
        }
        if (rs == 3) { __atomic_store_n(&w->rstate, 4, __ATOMIC_RELEASE); cap = wait_ns; continue; }   // 抢跑做不了：回到原上限（已过就立刻跳过）
        if (!to) continue;   // 被信号叫醒但两边都没出结果（抢跑失败的那次已在上面处理）
        el = (int64_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
        if (race_at >= 0 && el >= race_at) {
            race_at = -1; __atomic_store_n(&w->rstate, 1, __ATOMIC_RELEASE); cap = wait_ns > g_par_race_wait_ns ? wait_ns : g_par_race_wait_ns; atomic_fetch_add(&g_par_race_n, 1);
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool {
                id<MTLComputePipelineState> r = race(); w->rres = r;
                __atomic_store_n(&w->rstate, r ? 2 : 3, __ATOMIC_RELEASE); dispatch_semaphore_signal(w->sem);
            } });
            continue;
        }
        if (el < cap) continue;
        if (m2) { os_unfair_lock_lock(&g_par_fl_lock); if (!m2->result) atomic_store(&m2->gave_up, 1); os_unfair_lock_unlock(&g_par_fl_lock); }
        if (gave_up) *gave_up = 1;
        return nil;
    }
}
static id<MTLComputePipelineState> par_compute(id<MTLFunction> fn, NSString *key, NSError **e) { return par_compute_wait(fn, key, e, -1, NULL); }
static id<MTLRenderPipelineState> par_render_(MTLRenderPipelineDescriptor *d, NSString *key, NSError **e) {
    id<MTLBinaryArchive> b = par_bundle_for(key);
    if (b) {   // a miss (another OS / GPU than the package was made for) is no error: the device's archive and the compiler follow
        d.binaryArchives = @[b];
        id<MTLRenderPipelineState> ps = [g_dev newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:nil];
        d.binaryArchives = nil;
        if (ps) { par_count(1); return ps; }
    }
    id<MTLBinaryArchive> a = par_archive_for(key);
    if (a) {
        d.binaryArchives = @[a];
        id<MTLRenderPipelineState> ps = [g_dev newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:nil];
        d.binaryArchives = nil;
        if (ps) { par_count(1); return ps; }
        par_drop(key);
    }
    { id kp = par_from_kept(key, d); if (kp) { par_count(1); return kp; } }   // 同键还在内存批里没落盘：从那一批取，不再编第二遍
    if (key && g_par_on) par_count(0);
    atomic_fetch_add(&g_par_compiled, 1);
    if (key && g_par_on && par_write_in_place && !g_par_harvest) return par_compile_kept(key, d, e);
    id<MTLRenderPipelineState> ps = PAR_INFLIGHT([g_dev newRenderPipelineStateWithDescriptor:d error:e]);
    if (ps && key && g_par_on && par_write_in_place && g_par_harvest) par_write(key, d);
    return ps;
}
static id<MTLComputePipelineState> par_compute_(id<MTLFunction> fn, NSString *key, NSError **e) {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new]; d.computeFunction = fn;
    id<MTLBinaryArchive> b = par_bundle_for(key);
    if (b) {
        d.binaryArchives = @[b];
        id<MTLComputePipelineState> ps = [g_dev newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:nil];
        d.binaryArchives = nil;
        if (ps) { par_count(1); return ps; }
    }
    id<MTLBinaryArchive> a = par_archive_for(key);
    if (a) {
        d.binaryArchives = @[a];
        id<MTLComputePipelineState> ps = [g_dev newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:nil];
        d.binaryArchives = nil;
        if (ps) { par_count(1); return ps; }
        par_drop(key);
    }
    { id kp = par_from_kept(key, d); if (kp) { par_count(1); return kp; } }   // 同键还在内存批里没落盘：从那一批取，不再编第二遍
    if (key && g_par_on) par_count(0);
    atomic_fetch_add(&g_par_compiled, 1);
    if (key && g_par_on && par_write_in_place && !g_par_harvest) return par_compile_kept(key, d, e);
    id<MTLComputePipelineState> ps = PAR_INFLIGHT([g_dev newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:e]);
    if (ps && key && g_par_on && par_write_in_place && g_par_harvest) par_write(key, d);
    return ps;
}
