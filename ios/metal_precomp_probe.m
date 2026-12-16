// 手机上预编着色器探针（实验；起局参数 -S2AMetalPrecompProbe YES，阶段 -S2AMetalPrecompPhase <名>，缺省 pack）：开着就不起游戏，
//   在 <文档根>/metal_precomp/ 下量「出包时由 App 自己用 Metal 编、结果落盘、以后起局直接用」的几条路，回答哪条能做到起局零编译（至少前端零编译）。
// 输入（pack/onphone/metal_precomp_prep.py 出、推到 <文档根>/metal_precomp/）：manifest.tsv（R 顶点键 片元键 顶点输入 颜色输出 深度 顶点缓冲槽 / C 计算键）+ msl/<键>.metal。
// 每个源码前加一行「// s2a-mpp nonce <N>」：N 由 pack 随机取、写 out/nonce.txt，load_* 沿用（与出包时同源）；load_Scold 另取新 N（系统缓存一定不中 = 冷编基线）。
// 阶段（每个阶段一个进程，起一次跑一个；load_* 先把 out/ 整份拷到 out_moved/ 再从新路径读，顺带证「换路径 / 拷贝后能否加载」）：
//   pack      S 冷编（newLibraryWithSource → 函数（必需的函数常量填 0 特化）→ 管线）；A 源码按动态库类型编 → newDynamicLibrary → serializeToURL（out/A/<键>.metallib）；
//             B 把 S 的管线描述符加进 MTLBinaryArchive → serializeToURL（out/B/archive.metalar）；
//             C Metal 4：MTL4Compiler 挂 MTL4PipelineDataSetSerializer（CaptureBinaries）编库 + 建管线 → serializeAsArchiveAndFlushToURL（out/C/archive.mtl4a）
//   load_S    同 nonce 源码重编（不清系统缓存：看系统自带的着色器缓存跨进程能省多少）
//   load_Scold 新 nonce 源码冷编（基线）
//   load_A    newLibraryWithURL(A 文件) 拿入口 → 建管线；另量 newDynamicLibraryWithURL
//   load_B    源码编库 + 管线挂 B 归档、MTLPipelineOptionFailOnBinaryArchiveMiss（硬判据：建成 = 命中）；没中的去掉该选项重建一次分清是没中还是建不成
//   load_AB   A 文件取库 + B 归档硬判命中（两样都有 = 前后端都不编）
//   load_C    MTL4 编库 + MTL4Archive newRenderPipelineStateWithDescriptor（只从归档取，取不到即没中）
//   load_AC   A 文件取库 + C 归档
//   load_D / load_DB / load_DC   D = pack 时对 S 编出的可执行库调 _MTLLibrary 私有方法 serializeToURL:error:（头文件没有）落成 out/D/<键>.metallib，
//             读回用公开的 newLibraryWithURL；DB = D 库 + B 归档硬判命中（候选的「前后端都零编译」组合）
// 起局参数 -S2AMetalPrecompClearSysCache YES：阶段开始前删 <家目录>/Library/Caches 下所有 com.apple.metal* 目录（系统着色器缓存，苹果手机上在 App 容器里），排除系统缓存的干扰。
// 输出：probe_<阶段>.log（逐步汇总 + 首个报错原文）、results.tsv（阶段 路 键 步 毫秒 成否 报错，追加）、<阶段>.done。
// Mac 预检：clang -DS2A_MPP_STANDALONE -fobjc-arc ios/metal_precomp_probe.m -framework Metal -framework Foundation -o <程序>；<程序> <根目录> <阶段>（不开窗口）。
#include <TargetConditionals.h>
#if !TARGET_OS_TV   // Apple TV 不编：Metal 4 接口头文件只标了 macOS / iOS 可用
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/sysctl.h>
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE && !defined(S2A_MPP_STANDALONE)
#import <UIKit/UIKit.h>
#include <pthread.h>
#include "s2a_docs.h"
#endif

static NSString *g_root, *g_phase, *g_out;
static FILE *g_log, *g_res;
static double g_t0;
static id<MTLDevice> g_dev;
static NSString *g_nonce;
#if TARGET_OS_IPHONE && !defined(S2A_MPP_STANDALONE)
static UITextView *g_view;
#endif

static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6; }
static double fp_mb(void) {
    task_vm_info_data_t v; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&v, &n) == KERN_SUCCESS ? v.phys_footprint / 1048576.0 : 0;
}
static void plog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void plog(const char *fmt, ...) {
    char msg[4096]; va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    double t = (now_ms() - g_t0) / 1e3;
    if (g_log) { fprintf(g_log, "[+%8.2fs] %s\n", t, msg); fflush(g_log); }
    fprintf(stderr, "[+%8.2fs] %s\n", t, msg);
#if TARGET_OS_IPHONE && !defined(S2A_MPP_STANDALONE)
    NSString *line = [NSString stringWithFormat:@"+%.1fs %s", t, msg];
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!g_view) return;
        NSString *s = [g_view.text stringByAppendingFormat:@"%@\n", line];
        if (s.length > 6000) s = [s substringFromIndex:s.length - 6000];
        g_view.text = s; [g_view scrollRangeToVisible:NSMakeRange(s.length, 0)];
    });
#endif
}
static NSString *one_line(NSError *e) {
    if (!e) return @"";
    NSString *s = [NSString stringWithFormat:@"%@ %ld: %@", e.domain, (long)e.code, e.localizedDescription];
    s = [[s componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet] componentsJoinedByString:@" | "];
    return s.length > 600 ? [s substringToIndex:600] : s;
}

// ---- 逐步统计：路 / 步 → 次数、成功、总毫秒、最大、首个报错 ----
@interface MppStat : NSObject
@property NSUInteger n, ok; @property double sum, mx; @property NSMutableArray<NSNumber *> *v; @property NSString *err;
@end
@implementation MppStat
@end
static NSMutableDictionary<NSString *, MppStat *> *g_stats;
static NSMutableArray<NSString *> *g_order;
static void rec(NSString *path, NSString *key, NSString *step, double ms, BOOL ok, NSError *e) {
    NSString *k = [NSString stringWithFormat:@"%@/%@", path, step];
    MppStat *s = g_stats[k];
    if (!s) { s = [MppStat new]; s.v = [NSMutableArray array]; g_stats[k] = s; [g_order addObject:k]; }
    s.n++; if (ok) s.ok++; s.sum += ms; if (ms > s.mx) s.mx = ms; [s.v addObject:@(ms)];
    if (!ok && !s.err) { s.err = e ? one_line(e) : @"(无报错对象)"; plog("  🔴 %s 首个失败（键 %s）：%s", k.UTF8String, key.UTF8String, s.err.UTF8String); }
    if (g_res) { fprintf(g_res, "%s\t%s\t%s\t%s\t%.3f\t%d\t%s\n", g_phase.UTF8String, path.UTF8String, key.UTF8String, step.UTF8String, ms, ok, ok ? "" : (e ? one_line(e) : @"").UTF8String); }
}
static void stats_dump(void) {
    plog("==== 汇总（路/步：成功/次数、总毫秒、中位、最大）");
    for (NSString *k in g_order) {
        MppStat *s = g_stats[k];
        NSArray *v = [s.v sortedArrayUsingSelector:@selector(compare:)];
        double med = v.count ? [v[v.count / 2] doubleValue] : 0;
        plog("%-28s %4lu/%-4lu 总 %9.1f ms  中位 %7.2f  最大 %8.1f%s%s", k.UTF8String, (unsigned long)s.ok, (unsigned long)s.n, s.sum, med, s.mx,
             s.err ? "  首错：" : "", s.err ? s.err.UTF8String : "");
    }
}

// ---- 输入 ----
@interface MppPipe : NSObject
@property BOOL compute; @property NSString *vs, *ps, *vin, *colors; @property BOOL depth; @property NSUInteger vbuf;
@end
@implementation MppPipe
@end
static NSArray<MppPipe *> *g_pipes;
static NSArray<NSString *> *g_keys;    // 去重后的着色器键（按清单出现顺序）
static NSMutableDictionary<NSString *, NSString *> *g_src;

static BOOL load_inputs(void) {
    NSString *m = [NSString stringWithContentsOfFile:[g_root stringByAppendingPathComponent:@"manifest.tsv"] encoding:NSUTF8StringEncoding error:nil];
    if (!m) { plog("🔴 缺 manifest.tsv（%s）", g_root.UTF8String); return NO; }
    NSMutableArray *pipes = [NSMutableArray array]; NSMutableOrderedSet *keys = [NSMutableOrderedSet orderedSet];
    for (NSString *line in [m componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *f = [line componentsSeparatedByString:@"\t"];
        MppPipe *p = [MppPipe new];
        if ([f[0] isEqual:@"R"] && f.count >= 7) {
            p.vs = f[1]; p.ps = f[2]; p.vin = f[3]; p.colors = f[4]; p.depth = [f[5] isEqual:@"1"]; p.vbuf = (NSUInteger)f[6].integerValue;
            [keys addObject:p.vs]; [keys addObject:p.ps];
        } else if ([f[0] isEqual:@"C"] && f.count >= 2) { p.compute = YES; p.vs = f[1]; [keys addObject:p.vs]; }
        else continue;
        [pipes addObject:p];
    }
    g_pipes = pipes; g_keys = keys.array; g_src = [NSMutableDictionary dictionary];
    size_t bytes = 0;
    for (NSString *k in g_keys) {
        NSString *s = [NSString stringWithContentsOfFile:[NSString stringWithFormat:@"%@/msl/%@.metal", g_root, k] encoding:NSUTF8StringEncoding error:nil];
        if (!s) { plog("🔴 缺 msl/%s.metal", k.UTF8String); return NO; }
        g_src[k] = s; bytes += s.length;
    }
    plog("输入：管线 %lu 条（渲染 %lu、计算 %lu），着色器 %lu 个，源码 %.1f MB",
         (unsigned long)pipes.count, (unsigned long)[pipes filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"compute == NO"]].count,
         (unsigned long)[pipes filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"compute == YES"]].count, (unsigned long)g_keys.count, bytes / 1048576.0);
    return YES;
}
#define NONCE_C(n) [(n) stringByAppendingString:@"c"]
static NSString *src_of(NSString *k, NSString *nonce) { return [NSString stringWithFormat:@"// s2a-mpp nonce %@\n%@", nonce, g_src[k]]; }

// ---- 函数：必需的函数常量填 0 特化（可选常量不给 = 着色器里的缺省分支）----
static MTLFunctionConstantValues *required_constants(id<MTLFunction> fn, NSUInteger *count) {
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new]; NSUInteger n = 0; static const uint8_t zero[64] = {0};
    for (MTLFunctionConstant *c in fn.functionConstantsDictionary.allValues) if (c.required) { [cv setConstantValue:zero type:c.type atIndex:c.index]; n++; }
    if (count) *count = n; return cv;
}
static id<MTLFunction> mkfn(id<MTLLibrary> lib, NSError **err) {
    id<MTLFunction> fn = [lib newFunctionWithName:@"main0"];
    if (!fn) { if (err) *err = [NSError errorWithDomain:@"s2a-mpp" code:1 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"库里没有 main0（库类型 %ld，函数 %@）", (long)lib.type, lib.functionNames]}]; return nil; }
    // 只要函数用了函数常量（哪怕全是可选的）就得走 constantValues 特化，否则建管线时校验层拒：「Use newFunctionWithName:constantValues:」
    MTLFunctionConstantValues *cv = required_constants(fn, NULL);
    return fn.functionConstantsDictionary.count ? [lib newFunctionWithName:@"main0" constantValues:cv error:err] : fn;
}

// ---- 管线描述符 ----
static MTLVertexFormat vfmt(NSString *s, NSUInteger *size) {
    char t = [s characterAtIndex:0]; int n = [s characterAtIndex:1] - '0'; *size = 4 * (NSUInteger)n;
    static const MTLVertexFormat F[] = {MTLVertexFormatFloat, MTLVertexFormatFloat2, MTLVertexFormatFloat3, MTLVertexFormatFloat4};
    static const MTLVertexFormat U[] = {MTLVertexFormatUInt, MTLVertexFormatUInt2, MTLVertexFormatUInt3, MTLVertexFormatUInt4};
    static const MTLVertexFormat I[] = {MTLVertexFormatInt, MTLVertexFormatInt2, MTLVertexFormatInt3, MTLVertexFormatInt4};
    return (t == 'u' ? U : t == 'i' ? I : F)[n - 1];
}
static MTLVertexDescriptor *vdesc(MppPipe *p) {
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor]; NSUInteger off = 0;
    for (NSString *a in [p.vin componentsSeparatedByString:@","]) {
        if (!a.length) continue;
        NSArray *lf = [a componentsSeparatedByString:@":"]; NSUInteger loc = (NSUInteger)[lf[0] integerValue], sz = 0;
        vd.attributes[loc].format = vfmt(lf[1], &sz); vd.attributes[loc].offset = off; vd.attributes[loc].bufferIndex = p.vbuf; off += sz;
    }
    if (off) vd.layouts[p.vbuf].stride = (off + 15) & ~15ul;
    return vd;
}
static MTLPixelFormat cfmt(NSString *t) { return [t isEqual:@"u"] ? MTLPixelFormatRGBA16Uint : [t isEqual:@"i"] ? MTLPixelFormatRGBA16Sint : MTLPixelFormatRGBA16Float; }
static MTLRenderPipelineDescriptor *rdesc(MppPipe *p, id<MTLFunction> v, id<MTLFunction> f) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = v; d.fragmentFunction = f; d.vertexDescriptor = vdesc(p);
    for (NSString *c in [p.colors componentsSeparatedByString:@","]) {
        if (!c.length) continue;
        NSArray *nt = [c componentsSeparatedByString:@":"]; d.colorAttachments[(NSUInteger)[nt[0] integerValue]].pixelFormat = cfmt(nt[1]);
    }
    if (p.depth) d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    return d;
}

// ---- 一组库 → 管线（S / A 共用）----
typedef NSDictionary<NSString *, id<MTLLibrary>> LibMap;
static NSMutableDictionary<NSString *, id<MTLFunction>> *make_fns(NSString *path, LibMap *libs) {
    NSMutableDictionary *fns = [NSMutableDictionary dictionary];
    for (NSString *k in g_keys) {
        id<MTLLibrary> lib = libs[k]; if (!lib) continue;
        NSError *e = nil; double t = now_ms(); id<MTLFunction> fn = mkfn(lib, &e);
        rec(path, k, @"函数", now_ms() - t, fn != nil, e);
        if (fn) fns[k] = fn;
    }
    return fns;
}
// archive 非空：挂 binaryArchives；fail_on_miss：加 FailOnBinaryArchiveMiss，没中的去掉该选项再建一次（步名「管线_重建」）
static void make_pipes(NSString *path, NSDictionary<NSString *, id<MTLFunction>> *fns, id<MTLBinaryArchive> archive, BOOL fail_on_miss,
                       NSMutableArray *rdescs, NSMutableArray *cdescs) {
    NSUInteger hit = 0, miss = 0, tried = 0;
    for (MppPipe *p in g_pipes) {
        NSString *key = p.compute ? p.vs : [NSString stringWithFormat:@"%@+%@", p.vs, p.ps];
        id<MTLFunction> v = fns[p.vs], f = p.compute ? nil : fns[p.ps];
        if (!v || (!p.compute && !f)) { rec(path, key, @"管线", 0, NO, [NSError errorWithDomain:@"s2a-mpp" code:2 userInfo:@{NSLocalizedDescriptionKey: @"缺函数（上一步没建成）"}]); continue; }
        tried++;
        MTLPipelineOption opt = fail_on_miss ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
        NSError *e = nil; double t = now_ms(); id obj = nil; id desc = nil;
        if (p.compute) {
            MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new]; d.computeFunction = v; if (archive) d.binaryArchives = @[archive]; desc = d;
            obj = [g_dev newComputePipelineStateWithDescriptor:d options:opt reflection:nil error:&e];
        } else {
            MTLRenderPipelineDescriptor *d = rdesc(p, v, f); if (archive) d.binaryArchives = @[archive]; desc = d;
            obj = [g_dev newRenderPipelineStateWithDescriptor:d options:opt reflection:nil error:&e];
        }
        rec(path, key, @"管线", now_ms() - t, obj != nil, e);
        if (obj) { hit++; [(p.compute ? cdescs : rdescs) addObject:desc]; }
        else if (fail_on_miss) {
            miss++; e = nil; t = now_ms();
            if (p.compute) obj = [g_dev newComputePipelineStateWithDescriptor:desc options:MTLPipelineOptionNone reflection:nil error:&e];
            else obj = [g_dev newRenderPipelineStateWithDescriptor:desc options:MTLPipelineOptionNone reflection:nil error:&e];
            rec(path, key, @"管线_重建", now_ms() - t, obj != nil, e);
        }
    }
    if (fail_on_miss) plog("  %s 归档硬判：命中 %lu / 试建 %lu（没中 %lu，没中的已不带 FailOnBinaryArchiveMiss 重建）", path.UTF8String, (unsigned long)hit, (unsigned long)tried, (unsigned long)miss);
    MTLRenderPipelineDescriptor *neg = fail_on_miss ? [rdescs.firstObject copy] : nil;
    if (neg) {   // 负对照：同一条管线换颜色格式（归档里没有这份）带 FailOnBinaryArchiveMiss 必须建不成，否则「建成 = 命中」这个判据不成立
        neg.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *e = nil; id obj = [g_dev newRenderPipelineStateWithDescriptor:neg options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:&e];
        plog("  %s 负对照（换颜色格式、归档里没有）：%s %s", path.UTF8String, obj ? "🔴 居然建成了，判据作废" : "🟢 按预期建不成", one_line(e).UTF8String);
    }
}
static LibMap *libs_from_source(NSString *path, NSString *nonce) {
    NSMutableDictionary *libs = [NSMutableDictionary dictionary]; MTLCompileOptions *o = [MTLCompileOptions new];
    for (NSString *k in g_keys) {
        NSError *e = nil; double t = now_ms(); id<MTLLibrary> lib = [g_dev newLibraryWithSource:src_of(k, nonce) options:o error:&e];
        rec(path, k, @"源码编库", now_ms() - t, lib != nil, lib ? nil : e);
        if (lib) libs[k] = lib;
    }
    return libs;
}
// 从落盘的 metallib 读库（A = 动态库 serializeToURL 的产物；D = 可执行库私有 serializeToURL 的产物）。动态库型的库拿不到入口：
//   Mac 预检上对它调 newFunctionWithName 直接断言崩（validateMTLFunctionType: type is not a valid MTLFunctionType），所以这里记失败、不交给后面建函数
static LibMap *libs_from_dir(NSString *path, NSString *sub) {
    NSMutableDictionary *libs = [NSMutableDictionary dictionary]; BOOL told = NO;
    NSString *step = [NSString stringWithFormat:@"读%@库", sub];
    for (NSString *k in g_keys) {
        NSURL *u = [NSURL fileURLWithPath:[NSString stringWithFormat:@"%@/%@/%@.metallib", g_out, sub, k]];
        NSError *e = nil; double t = now_ms(); id<MTLLibrary> lib = [g_dev newLibraryWithURL:u error:&e];
        rec(path, k, step, now_ms() - t, lib != nil, e);
        if (lib && !told) { told = YES; plog("  %s 库样本（%s）：类型 %ld（0 可执行 / 1 动态），installName %s，函数 %s", sub.UTF8String, k.UTF8String, (long)lib.type,
                                            lib.installName.UTF8String ?: "无", [lib.functionNames componentsJoinedByString:@","].UTF8String); }
        if (lib && lib.type != MTLLibraryTypeExecutable) {
            rec(path, k, @"可执行型", 0, NO, [NSError errorWithDomain:@"s2a-mpp" code:3 userInfo:@{NSLocalizedDescriptionKey: @"读回的是动态库型，拿不到 vertex / fragment / kernel 入口（不调 newFunctionWithName，Mac 上会断言崩）"}]);
            continue;
        }
        if (lib) libs[k] = lib;
    }
    return libs;
}

// ---- Metal 4 ----
API_AVAILABLE(macos(26.0), ios(26.0)) static MTL4FunctionDescriptor *fdesc4(id<MTLLibrary> lib) {
    MTL4LibraryFunctionDescriptor *fd = [MTL4LibraryFunctionDescriptor new]; fd.name = @"main0"; fd.library = lib;
    id<MTLFunction> fn = [lib newFunctionWithName:@"main0"]; MTLFunctionConstantValues *cv = fn ? required_constants(fn, NULL) : nil;
    if (!fn.functionConstantsDictionary.count) return fd;
    MTL4SpecializedFunctionDescriptor *sd = [MTL4SpecializedFunctionDescriptor new]; sd.functionDescriptor = fd; sd.constantValues = cv; return sd;
}
API_AVAILABLE(macos(26.0), ios(26.0)) static MTL4PipelineDescriptor *pdesc4(MppPipe *p, LibMap *libs) {
    if (p.compute) { MTL4ComputePipelineDescriptor *d = [MTL4ComputePipelineDescriptor new]; d.computeFunctionDescriptor = fdesc4(libs[p.vs]); return d; }
    MTL4RenderPipelineDescriptor *d = [MTL4RenderPipelineDescriptor new];
    d.vertexFunctionDescriptor = fdesc4(libs[p.vs]); d.fragmentFunctionDescriptor = fdesc4(libs[p.ps]); d.vertexDescriptor = vdesc(p);
    for (NSString *c in [p.colors componentsSeparatedByString:@","]) {
        if (!c.length) continue;
        NSArray *nt = [c componentsSeparatedByString:@":"]; d.colorAttachments[(NSUInteger)[nt[0] integerValue]].pixelFormat = cfmt(nt[1]);
    }
    return d;   // MTL4 渲染管线描述符没有深度格式（附件格式在渲染时定）
}
API_AVAILABLE(macos(26.0), ios(26.0)) static LibMap *libs4_from_source(NSString *path, id<MTL4Compiler> cc, NSString *nonce) {
    NSMutableDictionary *libs = [NSMutableDictionary dictionary];
    for (NSString *k in g_keys) {
        MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new]; ld.source = src_of(k, nonce); ld.options = [MTLCompileOptions new]; ld.name = k;
        NSError *e = nil; double t = now_ms(); id<MTLLibrary> lib = [cc newLibraryWithDescriptor:ld error:&e];
        rec(path, k, @"MTL4编库", now_ms() - t, lib != nil, e);
        if (lib) libs[k] = lib;
    }
    return libs;
}
static BOOL pipe_ready(MppPipe *p, LibMap *libs) { return libs[p.vs] && (p.compute || libs[p.ps]); }
static NSString *pkey(MppPipe *p) { return p.compute ? p.vs : [NSString stringWithFormat:@"%@+%@", p.vs, p.ps]; }
API_AVAILABLE(macos(26.0), ios(26.0)) static void pipes4_from_archive(NSString *path, id<MTL4Archive> ar, id<MTL4Compiler> cc, LibMap *libs) {
    NSUInteger hit = 0, tried = 0;
    MTL4CompilerTaskOptions *to = [MTL4CompilerTaskOptions new]; to.lookupArchives = @[ar];
    for (MppPipe *p in g_pipes) {
        if (!pipe_ready(p, libs)) continue;
        tried++; MTL4PipelineDescriptor *d = pdesc4(p, libs);
        NSError *e = nil; double t = now_ms(); id obj = p.compute ? (id)[ar newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d error:&e]
                                                                  : (id)[ar newRenderPipelineStateWithDescriptor:d error:&e];
        rec(path, pkey(p), @"归档取管线", now_ms() - t, obj != nil, e);
        if (obj) { hit++; continue; }
        e = nil; t = now_ms();   // 没中：编译器带 lookupArchives 再建（看是建不成还是只是没中）
        obj = p.compute ? (id)[cc newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d compilerTaskOptions:to error:&e]
                        : (id)[cc newRenderPipelineStateWithDescriptor:d compilerTaskOptions:to error:&e];
        rec(path, pkey(p), @"编译器建管线_没中后", now_ms() - t, obj != nil, e);
    }
    plog("  %s MTL4 归档硬判：命中 %lu / 试取 %lu", path.UTF8String, (unsigned long)hit, (unsigned long)tried);
    for (MppPipe *p in g_pipes) {   // 负对照：第一条渲染管线换颜色格式（归档里没有这份）从归档取必须取不到
        if (p.compute || !pipe_ready(p, libs)) continue;
        MTL4RenderPipelineDescriptor *d = (MTL4RenderPipelineDescriptor *)pdesc4(p, libs); d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *e = nil; id obj = [ar newRenderPipelineStateWithDescriptor:d error:&e];
        plog("  %s 负对照（换颜色格式、归档里没有）：%s %s", path.UTF8String, obj ? "🔴 居然取到了，判据作废" : "🟢 按预期取不到", one_line(e).UTF8String);
        break;
    }
}

// ---- 文件辅助 ----
static unsigned long long du(NSString *p) {
    NSFileManager *fm = NSFileManager.defaultManager; BOOL dir = NO;
    if (![fm fileExistsAtPath:p isDirectory:&dir]) return 0;
    if (!dir) return [[fm attributesOfItemAtPath:p error:nil] fileSize];
    unsigned long long s = 0; NSDirectoryEnumerator *en = [fm enumeratorAtPath:p];
    for (NSString *f in en) { (void)f; s += en.fileAttributes.fileSize; }
    return s;
}
static void log_caches(const char *when) {   // 家目录 Library/Caches 一层各项大小：找系统着色器缓存落在哪（只在手机上看：Mac 上是用户自己的缓存夹，不列）
#if !TARGET_OS_IPHONE || defined(S2A_MPP_STANDALONE)
    (void)when; return;
#endif
    NSString *c = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches"];
    NSMutableArray *parts = [NSMutableArray array];
    for (NSString *n in [NSFileManager.defaultManager contentsOfDirectoryAtPath:c error:nil] ?: @[])
        [parts addObject:[NSString stringWithFormat:@"%@=%.2fMB", n, du([c stringByAppendingPathComponent:n]) / 1048576.0]];
    plog("[系统缓存 %s] %s：%s", when, c.UTF8String, parts.count ? [parts componentsJoinedByString:@" "].UTF8String : "（空）");
}
static void clear_sys_cache(void) {
    NSString *c = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches"]; NSFileManager *fm = NSFileManager.defaultManager;
    for (NSString *n in [fm contentsOfDirectoryAtPath:c error:nil] ?: @[])
        if ([n hasPrefix:@"com.apple.metal"]) {
            NSString *p = [c stringByAppendingPathComponent:n]; unsigned long long s = du(p); NSError *e = nil;
            BOOL ok = [fm removeItemAtPath:p error:&e];
            plog("清系统着色器缓存 %s（%.2f MB）：%s %s", p.UTF8String, s / 1048576.0, ok ? "已删" : "删不掉", ok ? "" : one_line(e).UTF8String);
        }
}

// ---- 阶段 ----
static void phase_pack(void) {
    NSFileManager *fm = NSFileManager.defaultManager;
    [fm removeItemAtPath:g_out error:nil];
    for (NSString *d in @[@"A", @"B", @"C", @"D"]) [fm createDirectoryAtPath:[g_out stringByAppendingPathComponent:d] withIntermediateDirectories:YES attributes:nil error:nil];
    g_nonce = [NSString stringWithFormat:@"%08x%08x", arc4random(), arc4random()];
    [g_nonce writeToFile:[g_out stringByAppendingPathComponent:@"nonce.txt"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
    plog("nonce %s", g_nonce.UTF8String);

    plog("▶ S 冷编（源码 → 库 → 函数 → 管线）");
    double t = now_ms(); LibMap *libs = libs_from_source(@"S", g_nonce);
    NSMutableArray *rd = [NSMutableArray array], *cd = [NSMutableArray array];
    make_pipes(@"S", make_fns(@"S", libs), nil, NO, rd, cd);
    plog("■ S 合计 %.1f ms；phys_footprint %.1f MB", now_ms() - t, fp_mb());

    plog("▶ D 可执行库落盘：S 编出的库调 _MTLLibrary 的私有 serializeToURL:error:（头文件里没有，respondsToSelector 判在不在）");
    t = now_ms(); BOOL told_d = NO;
    for (NSString *k in g_keys) {
        id lib = libs[k]; if (!lib) continue;
        if (!told_d) { told_d = YES; plog("  库实现类 %s，响应 serializeToURL:error: = %d", object_getClassName(lib), [lib respondsToSelector:@selector(serializeToURL:error:)]); }
        if (![lib respondsToSelector:@selector(serializeToURL:error:)]) { rec(@"D", k, @"落盘", 0, NO, nil); continue; }
        NSURL *u = [NSURL fileURLWithPath:[NSString stringWithFormat:@"%@/D/%@.metallib", g_out, k]];
        NSError *e = nil; double t1 = now_ms(); BOOL ok = ((BOOL (*)(id, SEL, NSURL *, NSError **))objc_msgSend)(lib, @selector(serializeToURL:error:), u, &e);
        rec(@"D", k, @"落盘", now_ms() - t1, ok, e);
    }
    plog("■ D 合计 %.1f ms，落盘 %.2f MB", now_ms() - t, du([g_out stringByAppendingPathComponent:@"D"]) / 1048576.0);

    plog("▶ A 动态库：源码按 MTLLibraryTypeDynamic 编 → newDynamicLibrary → serializeToURL");
    t = now_ms(); BOOL told = NO;
    for (NSString *k in g_keys) {
        NSString *dst = [NSString stringWithFormat:@"%@/A/%@.metallib", g_out, k];
        MTLCompileOptions *o = [MTLCompileOptions new]; o.libraryType = MTLLibraryTypeDynamic; o.installName = dst;
        NSError *e = nil; double t1 = now_ms(); id<MTLLibrary> lib = [g_dev newLibraryWithSource:src_of(k, g_nonce) options:o error:&e];
        rec(@"A", k, @"动态库型编库", now_ms() - t1, lib != nil, lib ? nil : e);
        if (!lib) continue;
        if (!told) { told = YES; plog("  动态库型库样本：类型 %ld，函数 %s", (long)lib.type, [lib.functionNames componentsJoinedByString:@","].UTF8String); }
        e = nil; t1 = now_ms(); id<MTLDynamicLibrary> dl = [g_dev newDynamicLibrary:lib error:&e];
        rec(@"A", k, @"newDynamicLibrary", now_ms() - t1, dl != nil, e);
        if (!dl) continue;
        e = nil; t1 = now_ms(); BOOL ok = [dl serializeToURL:[NSURL fileURLWithPath:dst] error:&e];
        rec(@"A", k, @"落盘", now_ms() - t1, ok, e);
    }
    { // 对照：可执行库能不能直接 newDynamicLibrary（只试第一个键，看报错原文）
        NSError *e = nil; id<MTLDynamicLibrary> dl = [g_dev newDynamicLibrary:libs[g_keys[0]] error:&e];
        plog("  对照：可执行型库 newDynamicLibrary → %s %s", dl ? "成" : "不成", one_line(e).UTF8String);
    }
    plog("■ A 合计 %.1f ms，落盘 %.2f MB", now_ms() - t, du([g_out stringByAppendingPathComponent:@"A"]) / 1048576.0);

    plog("▶ B MTLBinaryArchive：S 的管线描述符逐个加进归档 → serializeToURL");
    t = now_ms(); NSError *e = nil;
    id<MTLBinaryArchive> ar = [g_dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&e];
    if (!ar) plog("  🔴 建空归档失败：%s", one_line(e).UTF8String);
    else {
        NSUInteger i = 0;
        for (MTLRenderPipelineDescriptor *d in rd) { e = nil; double t1 = now_ms(); BOOL ok = [ar addRenderPipelineFunctionsWithDescriptor:d error:&e]; rec(@"B", @(i++).stringValue, @"加渲染管线", now_ms() - t1, ok, e); }
        for (MTLComputePipelineDescriptor *d in cd) { e = nil; double t1 = now_ms(); BOOL ok = [ar addComputePipelineFunctionsWithDescriptor:d error:&e]; rec(@"B", @(i++).stringValue, @"加计算管线", now_ms() - t1, ok, e); }
        NSString *dst = [g_out stringByAppendingPathComponent:@"B/archive.metalar"];
        e = nil; double t1 = now_ms(); BOOL ok = [ar serializeToURL:[NSURL fileURLWithPath:dst] error:&e];
        rec(@"B", @"-", @"落盘", now_ms() - t1, ok, e);
    }
    plog("■ B 合计 %.1f ms（不含 S 的编库），落盘 %.2f MB", now_ms() - t, du([g_out stringByAppendingPathComponent:@"B"]) / 1048576.0);

    if (@available(macOS 26.0, iOS 26.0, *)) {
    plog("▶ C Metal 4：MTL4Compiler 挂 MTL4PipelineDataSetSerializer（CaptureBinaries）编库 + 建管线 → serializeAsArchiveAndFlushToURL");
    t = now_ms();
    MTL4PipelineDataSetSerializerDescriptor *sdsc = [MTL4PipelineDataSetSerializerDescriptor new];
    sdsc.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;   // Mac 预检：再或上 CaptureDescriptors 时 serializeAsArchiveAndFlushToURL 回 NO 且不给报错对象
    id<MTL4PipelineDataSetSerializer> ser = [g_dev newPipelineDataSetSerializerWithDescriptor:sdsc];
    MTL4CompilerDescriptor *cdsc = [MTL4CompilerDescriptor new]; cdsc.pipelineDataSetSerializer = ser;
    e = nil; id<MTL4Compiler> cc = [g_dev newCompilerWithDescriptor:cdsc error:&e];
    if (!cc) plog("  🔴 建 MTL4Compiler 失败：%s", one_line(e).UTF8String);
    else {
        LibMap *l4 = libs4_from_source(@"C", cc, NONCE_C(g_nonce));   // C 用另一个 nonce：不吃 S 刚编过的进程内 / 系统缓存，出包耗时是真冷编
        for (MppPipe *p in g_pipes) {
            if (!pipe_ready(p, l4)) continue;
            MTL4PipelineDescriptor *d = pdesc4(p, l4);
            e = nil; double t1 = now_ms(); id obj = p.compute ? (id)[cc newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d compilerTaskOptions:nil error:&e]
                                                               : (id)[cc newRenderPipelineStateWithDescriptor:d compilerTaskOptions:nil error:&e];
            rec(@"C", pkey(p), @"MTL4建管线", now_ms() - t1, obj != nil, e);
        }
        NSString *dst = [g_out stringByAppendingPathComponent:@"C/archive.mtl4a"];
        e = nil; double t1 = now_ms(); BOOL ok = [ser serializeAsArchiveAndFlushToURL:[NSURL fileURLWithPath:dst] error:&e];
        rec(@"C", @"-", @"落盘", now_ms() - t1, ok, e);
    }
    } else plog("🟡 系统低于 26，没有 Metal 4，跳过 C");
    plog("■ C 合计 %.1f ms，落盘 %.2f MB", now_ms() - t, du([g_out stringByAppendingPathComponent:@"C"]) / 1048576.0);
}

static BOOL prepare_moved(void) {   // load_*：out/ 整份拷到 out_moved/ 后从新路径读
    NSFileManager *fm = NSFileManager.defaultManager; NSString *src = [g_root stringByAppendingPathComponent:@"out"];
    g_nonce = [NSString stringWithContentsOfFile:[src stringByAppendingPathComponent:@"nonce.txt"] encoding:NSUTF8StringEncoding error:nil];
    if (!g_nonce) { plog("🔴 没有 out/nonce.txt：先跑 pack"); return NO; }
    [fm removeItemAtPath:g_out error:nil];
    NSError *e = nil; double t = now_ms();
    if (![fm copyItemAtPath:src toPath:g_out error:&e]) { plog("🔴 拷 out → out_moved 失败：%s", one_line(e).UTF8String); return NO; }
    plog("out/ 拷到 out_moved/（%.2f MB，%.1f ms），以下全从 out_moved 读；nonce %s", du(g_out) / 1048576.0, now_ms() - t, g_nonce.UTF8String);
    return YES;
}

static void phase_load(NSString *ph) {
    if (!prepare_moved()) return;
    NSMutableArray *rd = [NSMutableArray array], *cd = [NSMutableArray array]; double t = now_ms();
    if ([ph isEqual:@"load_S"] || [ph isEqual:@"load_Scold"]) {
        NSString *nonce = [ph isEqual:@"load_S"] ? g_nonce : [NSString stringWithFormat:@"%08x%08x", arc4random(), arc4random()];
        NSString *path = [ph substringFromIndex:5];
        make_pipes(path, make_fns(path, libs_from_source(path, nonce)), nil, NO, rd, cd);
    } else if ([ph isEqual:@"load_A"] || [ph isEqual:@"load_D"]) {
        NSString *path = [ph substringFromIndex:5];
        LibMap *libs = libs_from_dir(path, path);
        make_pipes(path, make_fns(path, libs), nil, NO, rd, cd);
        if ([ph isEqual:@"load_A"]) for (NSString *k in g_keys) {   // 动态库读回（文件里有本机代码就不编）
            NSError *e = nil; double t1 = now_ms();
            id<MTLDynamicLibrary> dl = [g_dev newDynamicLibraryWithURL:[NSURL fileURLWithPath:[NSString stringWithFormat:@"%@/A/%@.metallib", g_out, k]] error:&e];
            rec(@"A", k, @"newDynamicLibraryWithURL", now_ms() - t1, dl != nil, e);
        }
    } else if ([ph isEqual:@"load_B"] || [ph isEqual:@"load_AB"] || [ph isEqual:@"load_DB"]) {
        NSString *path = [ph substringFromIndex:5];
        MTLBinaryArchiveDescriptor *ad = [MTLBinaryArchiveDescriptor new]; ad.url = [NSURL fileURLWithPath:[g_out stringByAppendingPathComponent:@"B/archive.metalar"]];
        NSError *e = nil; double t1 = now_ms(); id<MTLBinaryArchive> ar = [g_dev newBinaryArchiveWithDescriptor:ad error:&e];
        rec(path, @"-", @"读归档", now_ms() - t1, ar != nil, e);
        if (ar) {
            LibMap *libs = [ph isEqual:@"load_B"] ? libs_from_source(path, g_nonce) : libs_from_dir(path, [path substringToIndex:1]);
            make_pipes(path, make_fns(path, libs), ar, YES, rd, cd);
        }
    } else if ([ph isEqual:@"load_C"] || [ph isEqual:@"load_AC"] || [ph isEqual:@"load_DC"]) {
      if (@available(macOS 26.0, iOS 26.0, *)) {
        NSString *path = [ph substringFromIndex:5];
        NSError *e = nil; double t1 = now_ms(); id<MTL4Archive> ar = [g_dev newArchiveWithURL:[NSURL fileURLWithPath:[g_out stringByAppendingPathComponent:@"C/archive.mtl4a"]] error:&e];
        rec(path, @"-", @"读MTL4归档", now_ms() - t1, ar != nil, e);
        e = nil; id<MTL4Compiler> cc = [g_dev newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&e];
        if (ar && cc) pipes4_from_archive(path, ar, cc, [ph isEqual:@"load_C"] ? libs4_from_source(path, cc, NONCE_C(g_nonce)) : libs_from_dir(path, [ph isEqual:@"load_AC"] ? @"A" : @"D"));
        else if (!cc) plog("🔴 建 MTL4Compiler 失败：%s", one_line(e).UTF8String);
      } else plog("🟡 系统低于 26，没有 Metal 4");
    } else { plog("🔴 不认识的阶段 %s", ph.UTF8String); return; }
    plog("■ %s 合计 %.1f ms；phys_footprint %.1f MB", ph.UTF8String, now_ms() - t, fp_mb());
}

static void run_probe(BOOL clear) {
    g_stats = [NSMutableDictionary dictionary]; g_order = [NSMutableArray array];
    char model[64] = "?"; size_t ml = sizeof model; sysctlbyname("hw.machine", model, &ml, NULL, 0);
    NSDictionary *info = NSBundle.mainBundle.infoDictionary;
    g_dev = MTLCreateSystemDefaultDevice();
    plog("==== Metal 预编探针：阶段 %s；机型 %s，系统 %s，GPU %s；提交 %s；根 %s", g_phase.UTF8String, model, NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String,
         g_dev.name.UTF8String ?: "无", [info[@"S2ACommit"] ?: @"?" UTF8String], g_root.UTF8String);
    log_caches("阶段前");
    if (clear) clear_sys_cache();
    if (!g_dev) { plog("🔴 没有 Metal 设备"); return; }
    if (!load_inputs()) return;
    double t = now_ms();
    if ([g_phase isEqual:@"pack"]) { g_out = [g_root stringByAppendingPathComponent:@"out"]; phase_pack(); }
    else { g_out = [g_root stringByAppendingPathComponent:@"out_moved"]; phase_load(g_phase); }
    stats_dump();
    log_caches("阶段后");
    NSString *done = [NSString stringWithFormat:@"done phase=%@ total_ms=%.1f\n", g_phase, now_ms() - t];
    [done writeToFile:[g_root stringByAppendingPathComponent:[g_phase stringByAppendingString:@".done"]] atomically:YES encoding:NSUTF8StringEncoding error:nil];
    plog("🟢 阶段 %s 跑完（写 %s.done）", g_phase.UTF8String, g_phase.UTF8String);
}

static void open_logs(void) {
    NSFileManager *fm = NSFileManager.defaultManager; [fm createDirectoryAtPath:g_root withIntermediateDirectories:YES attributes:nil error:nil];
    [fm removeItemAtPath:[g_root stringByAppendingPathComponent:[g_phase stringByAppendingString:@".done"]] error:nil];
    g_log = fopen([g_root stringByAppendingPathComponent:[NSString stringWithFormat:@"probe_%@.log", g_phase]].fileSystemRepresentation, "w");
    NSString *rp = [g_root stringByAppendingPathComponent:@"results.tsv"]; BOOL fresh = ![fm fileExistsAtPath:rp];
    g_res = fopen(rp.fileSystemRepresentation, "a");
    if (g_res && fresh) fprintf(g_res, "阶段\t路\t键\t步\t毫秒\t成否\t报错\n");
    g_t0 = now_ms();
}

#if defined(S2A_MPP_STANDALONE)
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) { fprintf(stderr, "用法：%s <根目录> <pack|load_S|load_Scold|load_A|load_D|load_B|load_AB|load_DB|load_C|load_AC|load_DC> [clear]\n", argv[0]); return 2; }
        g_root = @(argv[1]); g_phase = @(argv[2]); open_logs();
        run_probe(argc > 3 && !strcmp(argv[3], "clear"));
    }
    return 0;
}
#elif TARGET_OS_IPHONE
@interface S2AMetalPrecompScene : UIResponder <UIWindowSceneDelegate>
@property (nonatomic, strong) UIWindow *window;
@end
@implementation S2AMetalPrecompScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)opts {
    (void)session; (void)opts;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    UIViewController *vc = [UIViewController new];
    UITextView *tv = [[UITextView alloc] initWithFrame:vc.view.bounds];
    tv.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight; tv.editable = NO;
    tv.font = [UIFont monospacedSystemFontOfSize:10 weight:UIFontWeightRegular]; tv.backgroundColor = UIColor.blackColor; tv.textColor = UIColor.greenColor;
    tv.text = @"Metal 预编探针\n";
    [vc.view addSubview:tv]; g_view = tv;
    self.window.rootViewController = vc; [self.window makeKeyAndVisible];
}
@end
@interface S2AMetalPrecompApp : UIResponder <UIApplicationDelegate>
@end
@implementation S2AMetalPrecompApp
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts {
    (void)opts;
#if !TARGET_OS_TV
    app.idleTimerDisabled = YES;
#endif
    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:nil
                                                usingBlock:^(NSNotification *n) { (void)n; plog("[生命周期] 🔴 进后台（本阶段读数作废，重跑）"); }];
    return YES;
}
- (UISceneConfiguration *)application:(UIApplication *)app configurationForConnectingSceneSession:(UISceneSession *)s options:(UISceneConnectionOptions *)o {
    (void)app; (void)o;
    UISceneConfiguration *c = [[UISceneConfiguration alloc] initWithName:@"MetalPrecompProbe" sessionRole:s.role];
    c.delegateClass = S2AMetalPrecompScene.class; return c;
}
@end
static BOOL g_clear;
static void *probe_main(void *arg) { (void)arg; @autoreleasepool { run_probe(g_clear); } return NULL; }

// host_main.c main 最前面调：没开探针回 0（照常起局）；开了就跑探针、占主线程跑界面，不返回
int s2a_metal_precomp_probe_run(void) {
    @autoreleasepool {
        NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
        if (![ud boolForKey:@"S2AMetalPrecompProbe"]) return 0;
        char docs[1024]; s2a_container_docs(docs, sizeof docs);
        g_root = [@(docs) stringByAppendingPathComponent:@"metal_precomp"];
        g_phase = [ud stringForKey:@"S2AMetalPrecompPhase"] ?: @"pack";
        g_clear = [ud boolForKey:@"S2AMetalPrecompClearSysCache"];
        open_logs();
        pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 16u << 20);
        if (pthread_create(&th, &at, probe_main, NULL) == 0) pthread_detach(th); else plog("🔴 探针线程起不来");
        pthread_attr_destroy(&at);
        char *argv[] = {"S2Arm", NULL};
        UIApplicationMain(1, argv, nil, NSStringFromClass(S2AMetalPrecompApp.class));
    }
    return 1;
}
#endif
#endif   // !TARGET_OS_TV
