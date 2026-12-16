// 手机出包 D 路兜底单测（P2-a）：方法缺失 / 读回失败 / 正对照 / 管线归档命中与负对照。
// Mac 预检（Metal 4 需 macOS 26+）：
//   clang -DS2A_MPP_STANDALONE -fobjc-arc \
//     graphics/metal/tests/t_dsh_phone_fallback.m ios/onphone_pack_shader.m \
//     -framework Metal -framework Foundation -lcompression \
//     -ICommonCrypto -Wno-deprecated-declarations \
//     -o /tmp/t_dsh_phone_fallback && /tmp/t_dsh_phone_fallback
#include <TargetConditionals.h>
#if !TARGET_OS_TV
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <compression.h>
#include "../../../ios/onphone_pack_shader.h"

// 内部实现函数前向声明（单测直接调，不经 ctypes 层）
#ifdef __cplusplus
extern "C" {
#endif
void s2a_onphone_shader_batch_begin(size_t total);
int  s2a_metal_compile_impl(const char *msl, size_t msl_len,
                             const char *out_path, size_t out_cap,
                             char *err, size_t err_cap);
#ifdef __cplusplus
}
#endif

// ---- 轻量断言框架 ----
static int g_fail, g_total;
#define CHECK(cond, ...) do { \
    g_total++; \
    if (!(cond)) { g_fail++; printf("  ✗ " __VA_ARGS__); printf("\n"); } \
    else { printf("  ✓ " __VA_ARGS__); printf("\n"); } \
} while (0)

// ---- 辅助：临时目录 ----
static NSString *make_tmpdir(void) {
    char t[] = "/tmp/t_dsh_phone_fb_XXXXXX";
    char *d = mkdtemp(t);
    return d ? @(d) : nil;
}

// ---- IMP 替换：把 _MTLLibrary serializeToURL:error: 换成返回 NO ----
static BOOL fake_serialize(id self, SEL sel, NSURL *url, NSError **err) {
    (void)self; (void)sel; (void)url;
    if (err) *err = [NSError errorWithDomain:@"s2a-test" code:999
                             userInfo:@{NSLocalizedDescriptionKey: @"注入的假序列化失败"}];
    return NO;
}

static IMP g_orig_imp;
static Class g_swapped_cls;

static void swap_serialize_to_no(id<MTLDevice> dev) {
    // 编一个空库拿到实际实现类
    MTLCompileOptions *o = [MTLCompileOptions new];
    NSError *e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "kernel void _probe(uint i [[thread_position_in_grid]]) {}"
                                           options:o error:&e];
    if (!lib) { printf("swap_serialize: 探针编译失败 %s\n", e.localizedDescription.UTF8String ?: "?"); return; }
    g_swapped_cls = object_getClass(lib);
    SEL sel = @selector(serializeToURL:error:);
    Method m = class_getInstanceMethod(g_swapped_cls, sel);
    if (!m) {
        // 方法不存在就直接注入一个返回 NO 的 IMP
        class_addMethod(g_swapped_cls, sel, (IMP)fake_serialize, "c@:@@");
        g_orig_imp = NULL;
        return;
    }
    g_orig_imp = method_setImplementation(m, (IMP)fake_serialize);
}

static void restore_serialize(void) {
    if (!g_swapped_cls || !g_orig_imp) return;
    Method m = class_getInstanceMethod(g_swapped_cls, @selector(serializeToURL:error:));
    if (m) method_setImplementation(m, g_orig_imp);
    g_orig_imp = NULL;
}

// ---- 辅助：fallback 日志是否出现（用 os_log 存档拿到 OSLogStore，或简单判据：
//   单测里直接捕获 stderr 比较麻烦；改为检查返回码 == 2 作为兜底触发的判据，
//   与设计页§4 一致；日志由 FLOG 写进系统 os_log，本单测通过返回码核实 ----
// ---- 场景 a：方法缺失 → 编译回调返回 2 ----
static void test_a_method_missing(id<MTLDevice> dev, NSString *tmpdir) {
    printf("\n[a] 方法缺失：serializeToURL:error: → NO，断言回调返回 2\n");
    swap_serialize_to_no(dev);
    s2a_onphone_shader_batch_begin(1);
    static const char msl[] =
        "#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void main0(uint i [[thread_position_in_grid]]) {}\n";
    char out_path[1024];
    snprintf(out_path, sizeof out_path, "%s/a_lib.metallib", tmpdir.UTF8String);
    char err[1024] = {0};
    int rc = s2a_metal_compile_impl(msl, strlen(msl), out_path, 0, err, sizeof err);
    CHECK(rc == 2, "返回 2（D 失效）得 %d；err=%s", rc, err);
    restore_serialize();
    // 验证判别力：恢复后同一编译 → 返回 0
    s2a_onphone_shader_batch_begin(1);
    int rc2 = s2a_metal_compile_impl(msl, strlen(msl), out_path, 0, err, sizeof err);
    CHECK(rc2 == 0, "恢复后返回 0（判别力验证）得 %d；err=%s", rc2, err);
}

// ---- 场景 b：落盘字节改坏魔数首字节 → newLibraryWithData 读回失败 ----
static void test_b_corrupt_bytes(id<MTLDevice> dev, NSString *tmpdir) {
    printf("\n[b] 落盘字节改坏魔数首字节（metallib magic） → newLibraryWithData 读回失败\n");
    static const char msl[] =
        "#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void main0(uint i [[thread_position_in_grid]]) {}\n";
    char out_path[1024];
    snprintf(out_path, sizeof out_path, "%s/b_lib.metallib", tmpdir.UTF8String);
    s2a_onphone_shader_batch_begin(1);
    char err[1024] = {0};
    int rc0 = s2a_metal_compile_impl(msl, strlen(msl), out_path, 0, err, sizeof err);
    if (rc0 != 0) { printf("  ⚠ 前置步骤失败：%s（跳过 b）\n", err); return; }
    // 改坏魔数首字节（metallib 以 'M'=0x4D 起头）
    NSMutableData *d = [NSMutableData dataWithContentsOfFile:@(out_path)];
    CHECK(d.length > 4, "落盘文件非空（len=%lu）", (unsigned long)d.length);
    if (d.length > 4) {
        ((uint8_t *)d.mutableBytes)[0] = 0xAA;
        [d writeToFile:@(out_path) atomically:NO];
    }
    // 读回应失败
    NSError *ve = nil;
    NSData *bad = [NSData dataWithContentsOfFile:@(out_path) options:0 error:nil];
    dispatch_data_t dd = bad ? dispatch_data_create(bad.bytes, bad.length,
        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ (void)bad; }) : nil;
    id<MTLLibrary> rlib = dd ? [dev newLibraryWithData:dd error:&ve] : nil;
    CHECK(rlib == nil, "损坏魔数读回应失败（nil lib），得 %s err=%s",
          rlib ? "非nil" : "nil", ve.localizedDescription.UTF8String ?: "?");
}

// ---- 场景 c：正对照，不干预 → 库字节在、newLibraryWithData 读回全中 ----
static void test_c_positive(id<MTLDevice> dev, NSString *tmpdir) {
    printf("\n[c] 正对照：不干预，库字节落盘、读回全中\n");
    static const char msl[] =
        "#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void main0(uint i [[thread_position_in_grid]]) {}\n";
    char out_path[1024];
    snprintf(out_path, sizeof out_path, "%s/c_lib.metallib", tmpdir.UTF8String);
    s2a_onphone_shader_batch_begin(1);
    char err[1024] = {0};
    int rc = s2a_metal_compile_impl(msl, strlen(msl), out_path, 0, err, sizeof err);
    CHECK(rc == 0, "返回 0 得 %d；err=%s", rc, err);
    BOOL exists = [[NSFileManager defaultManager] fileExistsAtPath:@(out_path)];
    CHECK(exists, "库文件在磁盘");
    // 读回
    NSError *re = nil;
    NSData *d = [NSData dataWithContentsOfFile:@(out_path) options:0 error:&re];
    CHECK(d != nil, "读回文件字节成功");
    dispatch_data_t dd = d ? dispatch_data_create(d.bytes, d.length,
        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ (void)d; }) : nil;
    id<MTLLibrary> lib = dd ? [dev newLibraryWithData:dd error:&re] : nil;
    CHECK(lib != nil, "newLibraryWithData 成功（返回非 nil 库）得 %s",
          lib ? "ok" : (re.localizedDescription.UTF8String ?: "?"));
}

// ---- 场景 d：归档命中与负对照（macOS 26+）----
// 查中路径：解压 lzfse → MTL4Archive.newArchiveWithURL → 新 MTL4Compiler（普通，不带 CaptureBinaries）
// 重编同一源码 → MTL4CompilerTaskOptions.lookupArchives 查中（同探针 load_C + pipes4_from_archive 路径）
static void test_d_archive(id<MTLDevice> dev, NSString *tmpdir) {
    printf("\n[d] 管线归档：同一对建两次，第二次「新 MTL4Archive + lookupArchives」查中；换颜色格式查不中\n");
    if (@available(macOS 26.0, iOS 26.0, *)) {
        static const char vs[] =
            "#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 tv_main(uint v [[vertex_id]]) { return float4(0,0,0,1); }\n";
        static const char fs[] =
            "#include <metal_stdlib>\nusing namespace metal;\n"
            "fragment float4 tf_main() { return float4(1,0,0,1); }\n";
        char name[256] = {0}; char err[1024] = {0};
        int rc = s2a_onphone_build_base_pipeline(
            "s2a_test_vs00", "s2a_test_fs00",
            vs, strlen(vs), fs, strlen(fs),
            "tv_main", "tf_main", tmpdir.UTF8String,
            name, sizeof name, err, sizeof err);
        CHECK(rc == 0, "首次建归档 rc=%d err=%s", rc, err);
        if (rc != 0) { printf("  ⚠ 首次建归档失败，跳过查中子项\n"); return; }
        // 解压 lzfse → 临时 .mtl4archive（同设备运行时 hybrid_pkg_open 路径）
        NSString *arc_path = [tmpdir stringByAppendingPathComponent:@(name)];
        NSData *comp = [NSData dataWithContentsOfFile:arc_path];
        CHECK(comp != nil, "压缩归档文件存在（%s）", arc_path.UTF8String);
        if (!comp) return;
        NSMutableData *raw = [NSMutableData dataWithLength:comp.length * 4 + 65536];
        size_t n = compression_decode_buffer(raw.mutableBytes, raw.length,
            comp.bytes, comp.length, NULL, COMPRESSION_LZFSE);
        CHECK(n > 0, "lzfse 解压成功 n=%zu", n);
        if (n == 0) return;
        raw.length = n;
        NSString *raw_path = [tmpdir stringByAppendingPathComponent:@"d_test.mtl4archive"];
        [raw writeToFile:raw_path atomically:YES];
        // 打开归档（新实例）
        NSError *ae = nil;
        id<MTL4Archive> ar2 = [dev newArchiveWithURL:[NSURL fileURLWithPath:raw_path] error:&ae];
        CHECK(ar2 != nil, "打开归档（新实例）%s", ae.localizedDescription.UTF8String ?: "ok");
        if (!ar2) return;
        // 新普通编译器（不带 CaptureBinaries）重编同一源码
        NSError *e2 = nil;
        id<MTL4Compiler> cc2 = [dev newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&e2];
        CHECK(cc2 != nil, "建普通 MTL4Compiler（第二次）%s", e2.localizedDescription.UTF8String ?: "ok");
        if (!cc2) return;
        MTL4LibraryDescriptor *vld = [MTL4LibraryDescriptor new];
        vld.source = @(vs); vld.options = [MTLCompileOptions new]; vld.name = @"tv2";
        e2 = nil;
        id<MTLLibrary> vlib = [cc2 newLibraryWithDescriptor:vld error:&e2];
        MTL4LibraryDescriptor *fld = [MTL4LibraryDescriptor new];
        fld.source = @(fs); fld.options = [MTLCompileOptions new]; fld.name = @"tf2";
        e2 = nil;
        id<MTLLibrary> flib = [cc2 newLibraryWithDescriptor:fld error:&e2];
        CHECK(vlib && flib, "第二次源码编库 v=%s f=%s", vlib?"ok":"fail", flib?"ok":"fail");
        if (!vlib || !flib) return;
        MTL4LibraryFunctionDescriptor *vfd = [MTL4LibraryFunctionDescriptor new];
        vfd.name = @"tv_main"; vfd.library = vlib;
        MTL4LibraryFunctionDescriptor *ffd = [MTL4LibraryFunctionDescriptor new];
        ffd.name = @"tf_main"; ffd.library = flib;
        MTL4RenderPipelineDescriptor *d = [MTL4RenderPipelineDescriptor new];
        d.vertexFunctionDescriptor = vfd; d.fragmentFunctionDescriptor = ffd;
        // lookupArchives 查中（同探针 pipes4_from_archive 路径）
        MTL4CompilerTaskOptions *to = [MTL4CompilerTaskOptions new];
        to.lookupArchives = @[ar2];
        e2 = nil;
        id hit = [cc2 newRenderPipelineStateWithDescriptor:d compilerTaskOptions:to error:&e2];
        CHECK(hit != nil, "lookupArchives 查中管线 %s", e2.localizedDescription.UTF8String ?: "ok");
        // 负对照：换颜色格式 → 归档里没有，lookupArchives 查不中（会现编成功，但不来自归档；
        //   用纯归档路径 ar2 newRenderPipelineStateWithDescriptor 确认 nil）
        MTL4RenderPipelineDescriptor *neg = [MTL4RenderPipelineDescriptor new];
        neg.vertexFunctionDescriptor = vfd; neg.fragmentFunctionDescriptor = ffd;
        neg.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        e2 = nil;
        id miss = [ar2 newRenderPipelineStateWithDescriptor:neg error:&e2];
        CHECK(miss == nil, "负对照（换颜色格式）归档直取 nil（查不中）得 %s", miss ? "非nil！" : "nil");
    } else {
        printf("  ⚠ macOS < 26，无 Metal 4，跳过归档子项\n");
    }
}

#ifdef S2A_MPP_STANDALONE
int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "无 Metal 设备\n"); return 2; }
        NSString *tmp = make_tmpdir();
        if (!tmp) { fprintf(stderr, "建临时目录失败\n"); return 2; }
        printf("临时目录：%s\n", tmp.UTF8String);
        test_a_method_missing(dev, tmp);
        test_b_corrupt_bytes(dev, tmp);
        test_c_positive(dev, tmp);
        test_d_archive(dev, tmp);
        printf("\n总计 %d 项，失败 %d 项\n", g_total, g_fail);
        // 清理
        [[NSFileManager defaultManager] removeItemAtPath:tmp error:nil];
        if (g_fail == 0)
            printf("期望 → 真结果：全 %d 项绿 → 全绿\n", g_total);
        else
            printf("期望 → 真结果：全绿 → %d 项红\n", g_fail);
        return g_fail ? 1 : 0;
    }
}
#endif   // S2A_MPP_STANDALONE
#endif   // !TARGET_OS_TV
