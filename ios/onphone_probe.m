// 手机出包探针（实验，pack/onphone；起局参数 -S2AOnPhonePackProbe YES，NSUserDefaults 参数域，同 -S2ADiagRunNext 的读法）：开着就不起游戏，
//   改为在 <文档根>/onphone_probe/ 下把一款游戏从原件跑到未签名程序包，量四件事：各段 phys_footprint 峰值、各段耗时、
//   nx_unpack 自带的 .NET 运行时能否与宿主静态链的那份（服务层 S2A.Aot，含 s2a_dsh_compile）同进程共存、整段在前台能否跑完。
// 段（按顺序，前一段失败后面照跑能跑的）：
//   1 宿主 .NET 初始化：同 host_main.c 设 GC 环境（DOTNET_GCSegmentSize + s2a_gc_limit_apply），调一次宿主的 s2a_dsh_compile（给空代码，只为把宿主运行时拉起来）
//   2 加载 nx_unpack：dlopen App 包里 Frameworks/s2a_nx_unpack.framework（第二份 NativeAOT 运行时）
//   3 认游戏：s2a_nx_unpack_main(<keys> --inspect <原件>)，从清单取 baseId
//   4 解包：同 pack/onphone/driver.py 的参数 <keys> <输出> --aoc-index --title-id=<号> <原件>
//   5 改写：dlopen Frameworks/s2a_rewrite.framework，exefs 下 main / sdk / subsdkN 各一个线程并发调 s2a_rewrite_cli（宽屏表用 Mac 上 driver 产出的预置 preset/widen_sites.tsv）
//   6 Python 流水：dlopen Frameworks/Python.framework，Py_BytesMain 跑 App 包里 onphone/s2a_py/pack/onphone/phone_main.py → driver.py 全流水
//     （认游戏 → 存档身份 → 解包 → 播种 → 改写含宽屏扫描 → 能力清单 → 程序件 → 程序包），driver 每段经 s2a_onphone_probe_mark 报分段
// 每段前后各采一次、段内每秒采一次 phys_footprint（task_info TASK_VM_INFO）与 os_proc_available_memory：段汇总进 probe.log，逐秒读数进 samples.tsv。
// 产物逐文件记大小与 sha256，并与 Mac 上 driver 的产物（ref/sha256.tsv）比对。跑完写 probe.done（最后一行汇总）。界面只显示日志末尾几行，常亮不锁屏。
// 输入（推到文档根 onphone_probe/）：src/<原件 .nsz|.nsp|.xci|.xcz>、prod.keys、preset/widen_sites.tsv、ref/sha256.tsv、shell/manifest.json + shell/root/S2AShell.tables、engine.json。
#import <UIKit/UIKit.h>
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>   // _NSGetExecutablePath
#include <os/proc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include "s2a_docs.h"   // s2a_container_docs：容器文档根
#include "native.h"     // s2a_gc_limit_apply

#define MB(x) ((double)(x) / 1048576.0)

static NSString *g_dir;        // <文档根>/onphone_probe
static FILE *g_log, *g_samp;
static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static double g_t0;
static _Atomic uint64_t g_peak_all, g_peak_seg, g_peak_sub;
static char g_seg[96], g_sub[96];
static double g_seg_t, g_sub_t; static uint64_t g_seg_fp0, g_sub_fp0;
static NSMutableArray<NSString *> *g_summary;   // 段汇总表（结尾再打一遍）
static UITextView *g_view;

static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec / 1e9; }
static uint64_t footprint(void) {
    task_vm_info_data_t v; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&v, &n) == KERN_SUCCESS ? v.phys_footprint : 0;
}
static void peak_up(_Atomic uint64_t *p, uint64_t v) { uint64_t o = atomic_load(p); while (v > o && !atomic_compare_exchange_weak(p, &o, v)) {} }
static void sample_now(const char *why) {
    uint64_t fp = footprint(); size_t av = os_proc_available_memory();
    peak_up(&g_peak_all, fp); peak_up(&g_peak_seg, fp); peak_up(&g_peak_sub, fp);
    if (g_samp) { fprintf(g_samp, "%.2f\t%s\t%s\t%.1f\t%.1f\t%s\n", now_s() - g_t0, g_seg, g_sub, MB(fp), MB(av), why); fflush(g_samp); }
}

static void plog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void plog(const char *fmt, ...) {
    char msg[2048]; va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm); char ts[32]; strftime(ts, sizeof ts, "%H:%M:%S", &tm);
    pthread_mutex_lock(&g_lk);
    if (g_log) { fprintf(g_log, "[%s +%8.2fs] %s\n", ts, now_s() - g_t0, msg); fflush(g_log); }
    pthread_mutex_unlock(&g_lk);
    NSString *line = [NSString stringWithFormat:@"+%.1fs %s", now_s() - g_t0, msg];
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!g_view) return;
        NSString *s = [g_view.text stringByAppendingFormat:@"%@\n", line];
        if (s.length > 6000) s = [s substringFromIndex:s.length - 6000];
        g_view.text = s; [g_view scrollRangeToVisible:NSMakeRange(s.length, 0)];
    });
}

// ---- 段 / 分段 ----
static void seg_begin(const char *name) {
    pthread_mutex_lock(&g_lk); snprintf(g_seg, sizeof g_seg, "%s", name); g_sub[0] = 0; g_seg_t = now_s(); g_seg_fp0 = footprint(); atomic_store(&g_peak_seg, g_seg_fp0); pthread_mutex_unlock(&g_lk);
    sample_now("段前");
    plog("▶ 段「%s」开始：phys_footprint %.1f MB，os_proc_available_memory %.1f MB", name, MB(g_seg_fp0), MB(os_proc_available_memory()));
}
static void sub_end_locked_free(void);
static void seg_end(int rc, const char *note) {
    sub_end_locked_free();
    sample_now("段后");
    double dt = now_s() - g_seg_t; uint64_t fp = footprint(), pk = atomic_load(&g_peak_seg);
    plog("■ 段「%s」结束：耗时 %.2f 秒，退出码 %d，段峰值 %.1f MB（段前 %.1f、段后 %.1f MB），可用 %.1f MB%s%s", g_seg, dt, rc, MB(pk), MB(g_seg_fp0), MB(fp),
         MB(os_proc_available_memory()), note ? "；" : "", note ? note : "");
    [g_summary addObject:[NSString stringWithFormat:@"%s\t%.2f 秒\t峰值 %.1f MB\t段前 %.1f / 段后 %.1f MB\t退出码 %d", g_seg, dt, MB(pk), MB(g_seg_fp0), MB(fp), rc]];
    pthread_mutex_lock(&g_lk); g_seg[0] = 0; pthread_mutex_unlock(&g_lk);
}
static void sub_end_locked_free(void) {
    pthread_mutex_lock(&g_lk);
    if (!g_sub[0]) { pthread_mutex_unlock(&g_lk); return; }
    char name[96]; snprintf(name, sizeof name, "%s", g_sub); double dt = now_s() - g_sub_t; uint64_t fp0 = g_sub_fp0;
    pthread_mutex_unlock(&g_lk);
    sample_now("分段后");
    uint64_t pk = atomic_load(&g_peak_sub), fp = footprint();
    plog("  · 分段「%s」结束：%.2f 秒，峰值 %.1f MB（前 %.1f、后 %.1f MB）", name, dt, MB(pk), MB(fp0), MB(fp));
    [g_summary addObject:[NSString stringWithFormat:@"  · %s\t%.2f 秒\t峰值 %.1f MB\t前 %.1f / 后 %.1f MB", name, dt, MB(pk), MB(fp0), MB(fp)]];
    pthread_mutex_lock(&g_lk); g_sub[0] = 0; pthread_mutex_unlock(&g_lk);
}
// Python 流水的分段标记（pack/onphone/inproc.py mark → ctypes.CDLL(None).s2a_onphone_probe_mark）：结束上一分段、开始这一分段
__attribute__((visibility("default"), used)) void s2a_onphone_probe_mark(const char *name) {
    sub_end_locked_free();
    pthread_mutex_lock(&g_lk); snprintf(g_sub, sizeof g_sub, "%s", name ? name : "?"); g_sub_t = now_s(); g_sub_fp0 = footprint(); atomic_store(&g_peak_sub, g_sub_fp0); pthread_mutex_unlock(&g_lk);
    sample_now("分段前");
    plog("  · 分段「%s」开始：%.1f MB", name ? name : "?", MB(g_sub_fp0));
}
static void *sampler(void *arg) { (void)arg; for (;;) { sleep(1); sample_now("每秒"); } return NULL; }

// ---- 文件与比对 ----
static int sha256_file(NSString *path, char hex[65], unsigned long long *size) {
    FILE *f = fopen(path.fileSystemRepresentation, "rb"); if (!f) return -1;
    CC_SHA256_CTX c; CC_SHA256_Init(&c); static unsigned char buf[1 << 20]; size_t n; unsigned long long tot = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) { CC_SHA256_Update(&c, buf, (CC_LONG)n); tot += n; }
    fclose(f); unsigned char d[32]; CC_SHA256_Final(d, &c);
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
    *size = tot; return 0;
}
static NSDictionary<NSString *, NSString *> *g_ref;   // 相对路径 → "大小\tsha256"
static void load_ref(void) {
    NSString *t = [NSString stringWithContentsOfFile:[g_dir stringByAppendingPathComponent:@"ref/sha256.tsv"] encoding:NSUTF8StringEncoding error:nil];
    NSMutableDictionary *m = [NSMutableDictionary dictionary];
    for (NSString *l in [t componentsSeparatedByString:@"\n"]) { NSArray *c = [l componentsSeparatedByString:@"\t"]; if (c.count == 3) m[c[0]] = [NSString stringWithFormat:@"%@\t%@", c[1], c[2]]; }
    g_ref = m;
    plog("参照（Mac 上 driver 的产物）：ref/sha256.tsv %lu 个文件%s", (unsigned long)m.count, m.count ? "" : "（没有：只记大小与 sha256，不比对）");
}
// dir 下每个文件记「<前缀><相对路径> 大小 sha256 = 与参照相同 / 不同 / 参照没有」；all_ref = 再把参照里该前缀下手机缺的列出来。→ 不同 + 缺的个数
static int compare_dir(NSString *dir, NSString *prefix, BOOL all_ref) {
    NSFileManager *fm = NSFileManager.defaultManager; NSMutableSet *seen = [NSMutableSet set];
    int same = 0, diff = 0, noref = 0, miss = 0;
    NSArray *items = [[fm subpathsOfDirectoryAtPath:dir error:nil] sortedArrayUsingSelector:@selector(compare:)];
    for (NSString *rel in items) {
        NSString *p = [dir stringByAppendingPathComponent:rel]; BOOL isdir = NO;
        if (![fm fileExistsAtPath:p isDirectory:&isdir] || isdir) continue;
        NSString *key = [prefix stringByAppendingString:rel]; [seen addObject:key];
        char hex[65]; unsigned long long sz = 0;
        if (sha256_file(p, hex, &sz)) { plog("  文件 %s：读不了", key.UTF8String); diff++; continue; }
        NSString *ref = g_ref[key], *mine = [NSString stringWithFormat:@"%llu\t%s", sz, hex];
        const char *verdict = !ref ? "参照没有" : [ref isEqualToString:mine] ? "与 Mac 相同" : "与 Mac 不同";
        if (!ref) noref++; else if ([ref isEqualToString:mine]) same++; else diff++;
        plog("  文件 %s\t%llu 字节\tsha256 %s\t%s%s%s", key.UTF8String, sz, hex, verdict, ref && ![ref isEqualToString:mine] ? "（Mac：" : "",
             ref && ![ref isEqualToString:mine] ? [[ref stringByAppendingString:@"）"] UTF8String] : "");
    }
    if (all_ref)
        for (NSString *k in [g_ref.allKeys sortedArrayUsingSelector:@selector(compare:)])
            if ([k hasPrefix:prefix] && ![seen containsObject:k]) { plog("  文件 %s：Mac 有、手机没有", k.UTF8String); miss++; }
    plog("比对 %s：相同 %d、不同 %d、参照没有 %d、手机缺 %d（共 %lu 个文件）", prefix.UTF8String, same, diff, noref, miss, (unsigned long)seen.count);
    return diff + miss;
}

// ---- 原生两段 ----
typedef int (*nxu_main_t)(int, const char **, const char *, const char *);
typedef int (*rw_cli_t)(int, const char **, const char *);
typedef int (*dsh_compile_t)(const char *, int, const void *, size_t, const void *, size_t, const char *);
static rw_cli_t g_rw;
struct rwjob { char nso[1024], out[1024], mod[32], widen[1024], log[1024]; int rc; double dt; };
static void *rw_thread(void *a) {
    struct rwjob *j = a; double t = now_s();
    const char *argv[] = {"s2a-rewrite", j->nso, j->out, j->mod, j->widen};
    j->rc = g_rw(5, argv, j->log); j->dt = now_s() - t; return NULL;
}
static int spawn16(pthread_t *th, void *(*fn)(void *), void *arg) {   // 16 MB 栈（同 CPython 在苹果平台给线程的栈；GCD / 缺省 pthread 只有 512 KB）
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 16u << 20);
    int rc = pthread_create(th, &at, fn, arg); pthread_attr_destroy(&at); return rc;
}
static NSString *tail_of(NSString *path) {
    NSString *t = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil] ?: @"";
    NSArray *ls = [[t stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet] componentsSeparatedByString:@"\n"];
    return ls.lastObject ?: @"";
}

static void run_probe(void) {
    NSFileManager *fm = NSFileManager.defaultManager; NSString *bundle = NSBundle.mainBundle.bundlePath;
    NSString *keys = [g_dir stringByAppendingPathComponent:@"prod.keys"], *srcdir = [g_dir stringByAppendingPathComponent:@"src"];
    NSString *nat = [g_dir stringByAppendingPathComponent:@"native"], *py_out = [g_dir stringByAppendingPathComponent:@"py_out"];
    NSString *nxu_path = [bundle stringByAppendingPathComponent:@"Frameworks/s2a_nx_unpack.framework/s2a_nx_unpack"];
    NSString *rw_path = [bundle stringByAppendingPathComponent:@"Frameworks/s2a_rewrite.framework/s2a_rewrite"];
    NSString *py_path = [bundle stringByAppendingPathComponent:@"Frameworks/Python.framework/Python"];
    NSString *src = nil;
    for (NSString *n in [[fm contentsOfDirectoryAtPath:srcdir error:nil] sortedArrayUsingSelector:@selector(compare:)])
        if ([@[@"nsz", @"nsp", @"xci", @"xcz"] containsObject:n.pathExtension.lowercaseString]) { src = [srcdir stringByAppendingPathComponent:n]; break; }
    plog("输入：原件 %s，密钥 %s（%s）", src ? src.UTF8String : "（src/ 下没有 .nsz / .nsp / .xci / .xcz）", keys.UTF8String, [fm fileExistsAtPath:keys] ? "在" : "不在");
    load_ref();
    int fails = 0;

    // 1 宿主 .NET 初始化
    seg_begin("宿主 .NET 初始化（s2a_dsh_compile）");
    setenv("DOTNET_GCSegmentSize", "2000000", 0); s2a_gc_limit_apply();
    { static const char *const v[] = {"DOTNET_GCSegmentSize", "DOTNET_GCHeapHardLimit", "DOTNET_GCHeapHardLimitSOH", "DOTNET_GCHeapHardLimitLOH", "DOTNET_GCHeapHardLimitPOH"};
      for (unsigned i = 0; i < sizeof v / sizeof *v; i++) if (getenv(v[i])) plog("  环境 %s=%s（两份 .NET 运行时都读这些）", v[i], getenv(v[i])); }
    dsh_compile_t dsh = (dsh_compile_t)dlsym(RTLD_DEFAULT, "s2a_dsh_compile");
    int rc_dsh = -1;
    if (!dsh) { plog("🔴 宿主里找不到 s2a_dsh_compile（%s）：这份壳没带服务层？共存测试缺前提", dlerror()); fails++; }
    else {
        NSString *od = [g_dir stringByAppendingPathComponent:@"dsh_tmp"]; [fm createDirectoryAtPath:od withIntermediateDirectories:YES attributes:nil error:nil];
        unsigned char code[16] = {0}, ctl[16] = {0};
        rc_dsh = dsh("0000000000000000", 0, code, sizeof code, ctl, sizeof ctl, od.fileSystemRepresentation);
        plog("  s2a_dsh_compile 返回 %d（给的是空代码：非 0 是预期，证明宿主运行时已起来、托管异常能抛能接；进程还在）", rc_dsh);
    }
    seg_end(rc_dsh, NULL);

    // 2 加载 nx_unpack
    seg_begin("加载 nx_unpack（第二份 .NET 运行时）");
    void *hn = dlopen(nxu_path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
    nxu_main_t nxu = hn ? (nxu_main_t)dlsym(hn, "s2a_nx_unpack_main") : NULL;
    if (!nxu) { plog("🔴 dlopen / dlsym 失败：%s", dlerror()); fails++; }
    seg_end(nxu ? 0 : -1, NULL);

    // 3 认游戏 + 4 解包
    NSString *tid = [NSUserDefaults.standardUserDefaults stringForKey:@"S2AOnPhoneProbeTid"];
    if (nxu && src) {
        seg_begin("认游戏（nx_unpack --inspect）");
        [fm createDirectoryAtPath:nat withIntermediateDirectories:YES attributes:nil error:nil];
        NSString *ij = [nat stringByAppendingPathComponent:@"inspect.json"], *ie = [nat stringByAppendingPathComponent:@"inspect.err"];
        const char *a1[] = {keys.fileSystemRepresentation, "--inspect", src.fileSystemRepresentation};
        int rc = nxu(3, a1, ij.fileSystemRepresentation, ie.fileSystemRepresentation);
        if (!tid.length) {
            NSData *d = [NSData dataWithContentsOfFile:ij]; id j = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
            NSArray *pk = [j isKindOfClass:NSDictionary.class] ? j[@"packages"] : nil;
            for (NSDictionary *p in pk) if ([p[@"type"] isEqual:@"base"]) { tid = p[@"baseId"]; break; }
            if (!tid.length && pk.count) tid = pk[0][@"baseId"];
        }
        plog("  inspect 退出码 %d，程序号 %s；%s", rc, tid.length ? tid.UTF8String : "（取不到）", tail_of(ie).UTF8String);
        if (rc || !tid.length) fails++;
        seg_end(rc, NULL);
    }
    if (nxu && src && tid.length) {
        seg_begin("解包（nx_unpack）");
        NSString *xt = [nat stringByAppendingPathComponent:@"extract.tmp"], *x = [nat stringByAppendingPathComponent:@"extract"], *ul = [nat stringByAppendingPathComponent:@"unpack.log"];
        [fm removeItemAtPath:xt error:nil]; [fm removeItemAtPath:x error:nil];
        NSString *tidarg = [@"--title-id=" stringByAppendingString:tid];
        const char *a2[] = {keys.fileSystemRepresentation, xt.fileSystemRepresentation, "--aoc-index", tidarg.UTF8String, src.fileSystemRepresentation};
        int rc = nxu(5, a2, ul.fileSystemRepresentation, ul.fileSystemRepresentation);
        if (!rc) [fm moveItemAtPath:xt toPath:x error:nil];
        plog("  解包退出码 %d：%s", rc, tail_of(ul).UTF8String);
        if (rc) fails++;
        seg_end(rc, NULL);
        if (!rc) fails += compare_dir(x, @"extract/", NO);
    }

    // 5 改写
    NSString *exefs = [nat stringByAppendingPathComponent:@"extract/exefs"], *widen = [g_dir stringByAppendingPathComponent:@"preset/widen_sites.tsv"];
    if ([fm fileExistsAtPath:exefs]) {
        seg_begin("改写（s2a_rewrite_cli，按模块并发）");
        void *hr = dlopen(rw_path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
        g_rw = hr ? (rw_cli_t)dlsym(hr, "s2a_rewrite_cli") : NULL;
        const char *(*ver)(void) = hr ? (const char *(*)(void))dlsym(hr, "s2a_rewrite_version") : NULL;
        int rc_all = 0;
        if (!g_rw) { plog("🔴 改写库 dlopen / dlsym 失败：%s", dlerror()); rc_all = -1; seg_end(rc_all, NULL); }
        else {
            plog("  改写库：%s；宽屏表（预置，Mac 上 driver 的宽屏扫描产物）%s %s", ver ? ver() : "?", widen.UTF8String, [fm fileExistsAtPath:widen] ? "在" : "不在");
            NSString *out = [nat stringByAppendingPathComponent:@"root"]; [fm removeItemAtPath:out error:nil]; [fm createDirectoryAtPath:out withIntermediateDirectories:YES attributes:nil error:nil];
            setenv("S2A_REWRITE_SPIN", "1", 1);   // 同 driver.py；本款没有帧率 / 修复表
            static const char *const unset[] = {"S2A_FPS_TSV", "S2A_FIX_TSV", "S2A_CODE_PATCH", "S2A_CODE_BUILD", "S2A_CPATCH_TSV"};
            for (unsigned i = 0; i < sizeof unset / sizeof *unset; i++) unsetenv(unset[i]);
            NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:@"^(main|sdk|subsdk[0-9])$" options:0 error:nil];
            NSMutableArray<NSString *> *mods = [NSMutableArray array];
            for (NSString *n in [[fm contentsOfDirectoryAtPath:exefs error:nil] sortedArrayUsingSelector:@selector(compare:)])
                if ([re numberOfMatchesInString:n options:0 range:NSMakeRange(0, n.length)]) [mods addObject:n];
            struct rwjob *jobs = calloc(mods.count, sizeof *jobs); pthread_t *th = calloc(mods.count, sizeof *th); int *started = calloc(mods.count, sizeof *started);
            for (NSUInteger i = 0; i < mods.count; i++) {
                struct rwjob *j = &jobs[i];
                snprintf(j->nso, sizeof j->nso, "%s", [exefs stringByAppendingPathComponent:mods[i]].fileSystemRepresentation);
                snprintf(j->out, sizeof j->out, "%s", out.fileSystemRepresentation); snprintf(j->mod, sizeof j->mod, "%s", mods[i].UTF8String);
                snprintf(j->widen, sizeof j->widen, "%s", widen.fileSystemRepresentation);
                snprintf(j->log, sizeof j->log, "%s", [out stringByAppendingPathComponent:[mods[i] stringByAppendingString:@".rewrite.log"]].fileSystemRepresentation);
                started[i] = spawn16(&th[i], rw_thread, j) == 0;
                if (!started[i]) j->rc = -2;
            }
            for (NSUInteger i = 0; i < mods.count; i++) {
                if (started[i]) pthread_join(th[i], NULL);
                int ok3 = jobs[i].rc == 3 && [fm fileExistsAtPath:[out stringByAppendingFormat:@"/%s.patched.bin", jobs[i].mod]];   // 同 driver：3 = 有降级但产物在
                plog("  模块 %s：退出码 %d，%.2f 秒%s", jobs[i].mod, jobs[i].rc, jobs[i].dt, ok3 ? "（降级，产物在，同 driver 判过）" : "");
                if (jobs[i].rc && !ok3) rc_all = jobs[i].rc;
            }
            free(jobs); free(th); free(started);
            seg_end(rc_all, NULL);
            if (!rc_all) {   // 改写日志带时刻 / 路径，不比；其余逐文件比 Mac 产物根里同名文件
                NSString *cmp = [nat stringByAppendingPathComponent:@"root_cmp"]; [fm removeItemAtPath:cmp error:nil]; [fm createDirectoryAtPath:cmp withIntermediateDirectories:YES attributes:nil error:nil];
                for (NSString *n in [fm contentsOfDirectoryAtPath:out error:nil]) if (![n hasSuffix:@".rewrite.log"]) [fm linkItemAtPath:[out stringByAppendingPathComponent:n] toPath:[cmp stringByAppendingPathComponent:n] error:nil];
                fails += compare_dir(cmp, @"root/", NO);
            }
        }
        if (rc_all) fails++;
    }

    // 6 Python 流水
    if ([fm fileExistsAtPath:py_path] && src) {
        seg_begin("Python 流水（嵌入 CPython 跑 driver.py 全流水）");
        void *hp = dlopen(py_path.fileSystemRepresentation, RTLD_NOW | RTLD_GLOBAL);
        int (*bytes_main)(int, char **) = hp ? (int (*)(int, char **))dlsym(hp, "Py_BytesMain") : NULL;
        int rc = -1;
        if (!bytes_main) { plog("🔴 Python.framework dlopen / dlsym 失败：%s", dlerror()); }
        else {
            NSString *home = [bundle stringByAppendingPathComponent:@"onphone/python"], *pm = [bundle stringByAppendingPathComponent:@"onphone/s2a_py/pack/onphone/phone_main.py"];
            NSString *pylog = [g_dir stringByAppendingPathComponent:@"py.log"];
            [fm removeItemAtPath:py_out error:nil]; [fm removeItemAtPath:pylog error:nil];
            setenv("PYTHONHOME", home.fileSystemRepresentation, 1); unsetenv("PYTHONPATH");
            setenv("PYTHONDONTWRITEBYTECODE", "1", 1); setenv("PYTHONUTF8", "1", 1); setenv("PYTHONUNBUFFERED", "1", 1); setenv("PYTHONNOUSERSITE", "1", 1);
            // argv[0] 给主程序绝对路径：sys.executable 落在 App 包根，标准库扩展模块的 .fwork 按它的目录找 Frameworks（importlib AppleFrameworkLoader）
            char exe[1024]; uint32_t n = sizeof exe; if (_NSGetExecutablePath(exe, &n)) snprintf(exe, sizeof exe, "%s/S2Arm", bundle.fileSystemRepresentation);
            NSArray<NSString *> *args = @[@(exe), @"-u", pm, @"--log", pylog, @"--", srcdir, @"--out", py_out, @"--shell", [g_dir stringByAppendingPathComponent:@"shell"],
                                         @"--nxu-lib", nxu_path, @"--rw-lib", rw_path, @"--keys", keys, @"--engine-json", [g_dir stringByAppendingPathComponent:@"engine.json"]];
            char **argv = calloc(args.count + 1, sizeof *argv);
            for (NSUInteger i = 0; i < args.count; i++) argv[i] = strdup(args[i].fileSystemRepresentation);
            plog("  PYTHONHOME=%s；入口 %s；日志 %s", home.UTF8String, pm.UTF8String, pylog.UTF8String);
            rc = bytes_main((int)args.count, argv);
            plog("  Py_BytesMain 返回 %d（0 = driver 跑到程序包；3 = 解释器自检失败）；py.log 末行：%s", rc, tail_of(pylog).UTF8String);
        }
        seg_end(rc, NULL);
        if (rc) fails++;
        for (NSString *p in @[@"extract", @"root", @"kit", @"package"]) {
            NSString *d = [py_out stringByAppendingPathComponent:p];
            if ([fm fileExistsAtPath:d]) fails += compare_dir(d, [p stringByAppendingString:@"/"], YES);
        }
        plog("（root/seed.txt 记的是时刻与源路径，与 Mac 不同是预期）");
    } else plog("🟡 跳过 Python 流水：%s", src ? "App 包里没有 Frameworks/Python.framework" : "没有原件");

    plog("==== 汇总（段 / 耗时 / 峰值）：全程峰值 %.1f MB，此刻可用 %.1f MB", MB(atomic_load(&g_peak_all)), MB(os_proc_available_memory()));
    for (NSString *l in g_summary) plog("%s", l.UTF8String);
    NSString *done = [NSString stringWithFormat:@"done fails=%d peak_mb=%.1f total_s=%.2f\n", fails, MB(atomic_load(&g_peak_all)), now_s() - g_t0];
    [done writeToFile:[g_dir stringByAppendingPathComponent:@"probe.done"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
    plog("%s 探针完成：不一致 / 失败计数 %d（写 probe.done）", fails ? "🔴" : "🟢", fails);
}

static void *probe_main(void *arg) {
    (void)arg;
    @autoreleasepool { run_probe(); }
    return NULL;
}

// ---- 只显示日志的界面（不进游戏库 / 游戏的场景代理） ----
@interface S2AOnPhoneProbeScene : UIResponder <UIWindowSceneDelegate>
@property (nonatomic, strong) UIWindow *window;
@end
@implementation S2AOnPhoneProbeScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)opts {
    (void)session; (void)opts;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    UIViewController *vc = [UIViewController new];
    UITextView *tv = [[UITextView alloc] initWithFrame:vc.view.bounds];
    tv.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
#if !TARGET_OS_TV
    tv.editable = NO;   // tvOS 的 UITextView 没有 editable（本来就不可编辑）
#endif
    tv.font = [UIFont monospacedSystemFontOfSize:10 weight:UIFontWeightRegular]; tv.backgroundColor = UIColor.blackColor; tv.textColor = UIColor.greenColor;
    tv.text = @"手机出包探针\n";
    [vc.view addSubview:tv]; g_view = tv;
    self.window.rootViewController = vc; [self.window makeKeyAndVisible];
}
@end
@interface S2AOnPhoneProbeApp : UIResponder <UIApplicationDelegate>
@end
@implementation S2AOnPhoneProbeApp
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts {
    (void)opts;
#if !TARGET_OS_TV
    app.idleTimerDisabled = YES;   // 跑的过程中不自动锁屏（锁屏 = 进后台，测不了「前台能否跑完」）
#endif
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    [nc addObserverForName:UIApplicationWillResignActiveNotification object:nil queue:nil usingBlock:^(NSNotification *n) { (void)n; plog("[生命周期] 失去焦点"); }];
    [nc addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:nil usingBlock:^(NSNotification *n) { (void)n; plog("[生命周期] 🔴 进后台（前台跑完的判据破了）"); }];
    [nc addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:nil usingBlock:^(NSNotification *n) { (void)n; plog("[生命周期] 回前台"); }];
    [nc addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:nil usingBlock:^(NSNotification *n) { (void)n; plog("[生命周期] 获得焦点"); }];
    [nc addObserverForName:UIApplicationDidReceiveMemoryWarningNotification object:nil queue:nil usingBlock:^(NSNotification *n) { (void)n;
        plog("[内存] 🟡 收到内存告警：phys_footprint %.1f MB，可用 %.1f MB", MB(footprint()), MB(os_proc_available_memory())); }];
    return YES;
}
- (UISceneConfiguration *)application:(UIApplication *)app configurationForConnectingSceneSession:(UISceneSession *)s options:(UISceneConnectionOptions *)o {
    (void)app; (void)o;
    UISceneConfiguration *c = [[UISceneConfiguration alloc] initWithName:@"OnPhoneProbe" sessionRole:s.role];
    c.delegateClass = S2AOnPhoneProbeScene.class;   // 盖过 Info.plist 里指向游戏场景代理（app.m S2ASceneDelegate）的缺省配置
    return c;
}
@end

// host_main.c main 最前面调：没开探针回 0（照常起局）；开了就跑探针、占主线程跑界面，不返回
int s2a_onphone_probe_run(void) {
    @autoreleasepool {
        if (![NSUserDefaults.standardUserDefaults boolForKey:@"S2AOnPhonePackProbe"]) return 0;
        char docs[1024]; s2a_container_docs(docs, sizeof docs);
        g_dir = [@(docs) stringByAppendingPathComponent:@"onphone_probe"];
        NSFileManager *fm = NSFileManager.defaultManager; [fm createDirectoryAtPath:g_dir withIntermediateDirectories:YES attributes:nil error:nil];
        for (NSString *n in @[@"probe.log", @"samples.tsv"]) {   // 上一次的留一份 .prev
            NSString *p = [g_dir stringByAppendingPathComponent:n], *q = [p stringByAppendingString:@".prev"];
            if ([fm fileExistsAtPath:p]) { [fm removeItemAtPath:q error:nil]; [fm moveItemAtPath:p toPath:q error:nil]; }
        }
        [fm removeItemAtPath:[g_dir stringByAppendingPathComponent:@"probe.done"] error:nil];
        g_log = fopen([g_dir stringByAppendingPathComponent:@"probe.log"].fileSystemRepresentation, "w");
        g_samp = fopen([g_dir stringByAppendingPathComponent:@"samples.tsv"].fileSystemRepresentation, "w");
        if (g_samp) { fprintf(g_samp, "秒\t段\t分段\tphys_footprint_MB\tavailable_MB\t时机\n"); fflush(g_samp); }
        g_t0 = now_s(); g_summary = [NSMutableArray array];
        char model[64] = "?"; size_t ml = sizeof model; sysctlbyname("hw.machine", model, &ml, NULL, 0);
        NSDictionary *info = NSBundle.mainBundle.infoDictionary;
        plog("==== 手机出包探针开始：机型 %s，系统 %s，物理内存 %.0f MB，核数 %lu；壳号 %s、提交 %s", model, UIDevice.currentDevice.systemVersion.UTF8String,
             MB(NSProcessInfo.processInfo.physicalMemory), (unsigned long)NSProcessInfo.processInfo.activeProcessorCount,
             [info[@"S2AShellId"] ?: @"无" UTF8String], [info[@"S2ACommit"] ?: @"?" UTF8String]);
        plog("起点：phys_footprint %.1f MB，os_proc_available_memory %.1f MB；目录 %s", MB(footprint()), MB(os_proc_available_memory()), g_dir.UTF8String);
        pthread_t th;
        if (spawn16(&th, sampler, NULL) == 0) pthread_detach(th);
        if (spawn16(&th, probe_main, NULL) == 0) pthread_detach(th); else plog("🔴 探针线程起不来");
        char *argv[] = {"S2Arm", NULL};
        UIApplicationMain(1, argv, nil, NSStringFromClass(S2AOnPhoneProbeApp.class));
    }
    return 1;
}
