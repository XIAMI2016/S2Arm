// t_vs_pull.py 的 GPU 一侧（照上游参考实现（MIT）t_pull 的思路）：拉取式顶点输入（S2A.Dsh DshPull 的 Prelude：dm_vlayout / dm_fetch）读出的 32 位寄存器字
//   与 Metal 顶点描述抓取逐位相同。宿主的格式映射 vfmt / vconv_i2f 由 t_vs_pull.py 从 graphics/nvn/gfx/nvn/nvn_mtl.m 原样摘出，编译时 -include 进来（同宿主一份，不另抄表）。
//   ① 每个 vfmt 认得的 NVN 格式：同一份顶点数据，拉取版 vs 顶点描述（输入按格式类别取 float4 / uint4 / int4）；整数读成浮点的格式（vconv_i2f，Metal 没有这种抓取）
//      期望 = 同布局整数格式的 Metal 抓取、CPU 逐分量转浮点（缺的分量 0, 0, 0, 1.0）。8 位格式另在 2 字节偏移、1 字节格式另在跨距 1 各跑一遍；半精度 / 单精度特殊值、10:10:10:2 端值
//   ② 跨距 0（Metal 常量步进）与除数 1 / 2 / 3（逐实例步进）配起始实例 5：每个实例读到的元素与 Metal 的一致
//   ③ 基址不是 4 的倍数（契约：宿主把基址低 2 位并进属性偏移，布局块里的基址 4 对齐）：读出与「把元素拷到对齐处再用 Metal 抓取」的一致
//   ④ 端到端：同一支小顶点着色器的原样（[[stage_in]] + 顶点描述）与变体（布局块，槽 16），三种类型的输入、属性号 0 / 5 / 20、一个逐实例流，着色器写出的输入逐字相同
//      （原样 main0 对变体 main0_d 深度位 0、原样 main0_z 对 main0_d 深度位 1）
//   ⑤ 深度入口合一（给了后两个参数才跑）：同一支顶点着色器（VsDepth 形状：main0 每个 return 前 GL 深度变换、main0_z 原样）、同一组 24 个透视三角形，
//      画进 64×64 的 RGBA8 + Depth32Float（深度测试 Less），原样 main0 对拉取 main0_d 深度位 0、原样 main0_z 对拉取 main0_d 深度位 1：颜色字节与深度位逐像素相同；
//      期望来自原样入口的实际输出。另核两种深度位画出的深度确有不同（深度位真起作用），以及 Metal 侧 sizeof(dm_vlayout) = 392、depth_zero 在 384（与宿主 pull_layout 同）
//   打印「FMT <格式号>…」（vfmt 认得的全部格式）与各项 CHECK 行，末行「t_vs_pull_run: N checks, M failed」。
//   用法：t_vs_pull_run <prelude.metal> <原样.metal> <变体.metal> [<深度原样.metal> <深度变体.metal>]
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks, failed;
#define EXPECT(name, want, got) do { uint64_t w_ = (uint64_t)(want), g_ = (uint64_t)(got); checks++; if (w_ != g_) { fprintf(stderr, "%s: expected %llu, got %llu\n", name, (unsigned long long)w_, (unsigned long long)g_); failed++; } } while (0)

typedef struct { uint64_t base; uint32_t stride, divisor; } dm_vstream_c;
typedef struct { dm_vstream_c s[16]; uint32_t attr[32]; uint32_t depth_zero; } dm_vlayout_c;   // Prelude 的 dm_vlayout（契约：16 × 16 字节流 + 32 个属性状态字 + 深度位 + 4 字节填充 = 392 字节）
_Static_assert(sizeof(dm_vlayout_c) == 392, "dm_vlayout");
static uint32_t attr_word(uint32_t fmt, uint32_t off, uint32_t st) { return fmt | off << 8 | st << 27; }   // NVN 属性状态字：格式 8 位 | 偏移 19 位 | 流号 5 位

static id<MTLDevice> dev; static id<MTLCommandQueue> q; static id<MTLTexture> rt; static id<MTLLibrary> lib;
static NSString *k_test = @"\n"
"vertex void lay_size(device uint4 *out [[buffer(1)]], constant uint &mode [[buffer(2)]]) { out[0] = uint4(sizeof(dm_vlayout), __builtin_offsetof(dm_vlayout, depth_zero), alignof(dm_vlayout), 0); }\n"
"vertex void pull_test(constant dm_vlayout &L [[buffer(16)]], device uint4 *out [[buffer(1)]], constant uint &mode [[buffer(2)]], uint vid [[vertex_id]], uint iid [[instance_id]], uint bi [[base_instance]]) { out[mode ? iid : vid] = dm_fetch(L, 0, vid, iid, bi); }\n"
"struct vinf { float4 a [[attribute(0)]]; }; struct vinu { uint4 a [[attribute(0)]]; }; struct vini { int4 a [[attribute(0)]]; };\n"
"vertex void vd_f(vinf in [[stage_in]], device uint4 *out [[buffer(1)]], constant uint &mode [[buffer(2)]], uint vid [[vertex_id]], uint iid [[instance_id]]) { out[mode ? iid : vid] = as_type<uint4>(in.a); }\n"
"vertex void vd_u(vinu in [[stage_in]], device uint4 *out [[buffer(1)]], constant uint &mode [[buffer(2)]], uint vid [[vertex_id]], uint iid [[instance_id]]) { out[mode ? iid : vid] = in.a; }\n"
"vertex void vd_i(vini in [[stage_in]], device uint4 *out [[buffer(1)]], constant uint &mode [[buffer(2)]], uint vid [[vertex_id]], uint iid [[instance_id]]) { out[mode ? iid : vid] = as_type<uint4>(in.a); }\n";

static MTLCompileOptions *opts(void) {   // 同出包的编法（-fmetal-math-mode=relaxed -fpreserve-invariance），宿主设备现编也是这一套（nvn_mtl.m dm_msl_opts）
    MTLCompileOptions *o = [MTLCompileOptions new]; o.preserveInvariance = YES; o.mathMode = MTLMathModeRelaxed; return o;
}
static id<MTLRenderPipelineState> rp(id<MTLLibrary> l, NSString *fn, MTLVertexDescriptor *vd, BOOL raster) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new]; d.vertexFunction = [l newFunctionWithName:fn]; d.rasterizationEnabled = raster; d.vertexDescriptor = vd;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (raster) { id<MTLFunction> f = [l newFunctionWithName:@"t_frag"]; d.fragmentFunction = f; }
    if (!d.vertexFunction) { fprintf(stderr, "no function %s\n", fn.UTF8String); exit(1); }
    NSError *e = nil; id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    if (!ps) { fprintf(stderr, "pipeline %s: %s\n", fn.UTF8String, e.localizedDescription.UTF8String); exit(1); }
    return ps;
}
// bufs: (缓冲, 槽) 对；lay：布局块（槽 16），它引用的顶点缓冲另以 useResource 声明
static void run(id<MTLRenderPipelineState> ps, id<MTLBuffer> vb, int vd_slot, id<MTLBuffer> vb2, int vd_slot2, id<MTLBuffer> lay, id<MTLBuffer> out, uint32_t mode, int nvert, int ninst, int binst) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor new]; p.colorAttachments[0].texture = rt; p.colorAttachments[0].loadAction = MTLLoadActionDontCare; p.colorAttachments[0].storeAction = MTLStoreActionDontCare;
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:ps];
    if (vd_slot >= 0) [e setVertexBuffer:vb offset:0 atIndex:(NSUInteger)vd_slot];
    if (vb2 && vd_slot2 >= 0) [e setVertexBuffer:vb2 offset:0 atIndex:(NSUInteger)vd_slot2];
    if (lay) { [e setVertexBuffer:lay offset:0 atIndex:16]; [e useResource:vb usage:MTLResourceUsageRead stages:MTLRenderStageVertex]; if (vb2) [e useResource:vb2 usage:MTLResourceUsageRead stages:MTLRenderStageVertex]; }
    [e setVertexBuffer:out offset:0 atIndex:1]; [e setVertexBytes:&mode length:4 atIndex:2];
    [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:(NSUInteger)nvert instanceCount:(NSUInteger)ninst baseInstance:(NSUInteger)binst];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
    EXPECT("command buffer without error", 0, cb.error != nil);
}
static int int_class(MTLVertexFormat f) {   // 1 无符号、2 有符号整数输入；0 浮点
    switch (f) {
        case MTLVertexFormatUChar: case MTLVertexFormatUChar2: case MTLVertexFormatUChar3: case MTLVertexFormatUChar4: case MTLVertexFormatUShort: case MTLVertexFormatUShort2:
        case MTLVertexFormatUShort3: case MTLVertexFormatUShort4: case MTLVertexFormatUInt: case MTLVertexFormatUInt2: case MTLVertexFormatUInt3: case MTLVertexFormatUInt4: return 1;
        case MTLVertexFormatChar: case MTLVertexFormatChar2: case MTLVertexFormatChar3: case MTLVertexFormatChar4: case MTLVertexFormatShort: case MTLVertexFormatShort2:
        case MTLVertexFormatShort3: case MTLVertexFormatShort4: case MTLVertexFormatInt: case MTLVertexFormatInt2: case MTLVertexFormatInt3: case MTLVertexFormatInt4: return 2;
        default: return 0;
    }
}
static int elem_size(MTLVertexFormat f) {   // Metal 格式一个元素的字节数（手写，按 Metal 格式定义）
    switch (f) {
        case MTLVertexFormatUCharNormalized: case MTLVertexFormatCharNormalized: case MTLVertexFormatUChar: case MTLVertexFormatChar: return 1;
        case MTLVertexFormatHalf: case MTLVertexFormatUShortNormalized: case MTLVertexFormatShortNormalized: case MTLVertexFormatUShort: case MTLVertexFormatShort:
        case MTLVertexFormatUChar2Normalized: case MTLVertexFormatChar2Normalized: case MTLVertexFormatUChar2: case MTLVertexFormatChar2: return 2;
        case MTLVertexFormatUChar3Normalized: case MTLVertexFormatChar3Normalized: case MTLVertexFormatUChar3: case MTLVertexFormatChar3: return 3;
        case MTLVertexFormatHalf3: case MTLVertexFormatUShort3Normalized: case MTLVertexFormatShort3Normalized: case MTLVertexFormatUShort3: case MTLVertexFormatShort3: return 6;
        case MTLVertexFormatHalf4: case MTLVertexFormatUShort4Normalized: case MTLVertexFormatShort4Normalized: case MTLVertexFormatUShort4: case MTLVertexFormatShort4:
        case MTLVertexFormatFloat2: case MTLVertexFormatUInt2: case MTLVertexFormatInt2: return 8;
        case MTLVertexFormatFloat3: case MTLVertexFormatUInt3: case MTLVertexFormatInt3: return 12;
        case MTLVertexFormatFloat4: case MTLVertexFormatUInt4: case MTLVertexFormatInt4: return 16;
        default: return 4;   // Float / UInt / Int / 4×8 位 / 2×16 位 / 10:10:10:2 / RG11B10F / BGRA8
    }
}
static int one_byte_comp(MTLVertexFormat f) {   // 8 位分量的格式（可放在任意地址）
    switch (f) {
        case MTLVertexFormatUCharNormalized: case MTLVertexFormatCharNormalized: case MTLVertexFormatUChar: case MTLVertexFormatChar: case MTLVertexFormatUChar2Normalized:
        case MTLVertexFormatChar2Normalized: case MTLVertexFormatUChar2: case MTLVertexFormatChar2: case MTLVertexFormatUChar3Normalized: case MTLVertexFormatChar3Normalized:
        case MTLVertexFormatUChar3: case MTLVertexFormatChar3: case MTLVertexFormatUChar4Normalized: case MTLVertexFormatChar4Normalized: case MTLVertexFormatUChar4:
        case MTLVertexFormatChar4: case MTLVertexFormatUChar4Normalized_BGRA: return 1;
        default: return 0;
    }
}
static int is_half(MTLVertexFormat f) { return f == MTLVertexFormatHalf || f == MTLVertexFormatHalf2 || f == MTLVertexFormatHalf3 || f == MTLVertexFormatHalf4; }
static int is_float(MTLVertexFormat f) { return f == MTLVertexFormatFloat || f == MTLVertexFormatFloat2 || f == MTLVertexFormatFloat3 || f == MTLVertexFormatFloat4; }

// #2433：给 DEP 入口的仿射变换做逆变换，让参考线段落在已知屏幕像素。两条水平线之间插入重启索引。
// 期望只依赖两个矩形的覆盖和输入颜色；若把重启索引当普通顶点，两条线中间会出现多余像素。
static int wide_lines(id<MTLLibrary> library) {
    enum { W = 128, H = 128, STEP = 32 };
    struct {
        dm_vlayout_c layout;
        uint64_t indices;
        uint32_t bytes, first;
        int32_t base;
        uint32_t count, strip, restart, cut;
        float width, scale[2];
        uint32_t limit[16];
    } w = {0};
    _Static_assert(sizeof w == 504, "wide vertex layout");
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:@"main0_wl"];
    d.fragmentFunction = [library newFunctionWithName:@"t_dfrag"];
    if (!d.vertexFunction || !d.fragmentFunction) return 0;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NSError *err = nil;
    id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!ps) { fprintf(stderr, "wide pipeline: %s\n", err.localizedDescription.UTF8String); return 0; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    id<MTLBuffer> vb = [dev newBufferWithLength:6 * STEP options:MTLResourceStorageModeShared];
    id<MTLBuffer> ib = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    if (!vb || !ib || !target) return 0;
    float *v = vb.contents;
    // 每段从 x=16 到 x=112，第一条在中间加入共线点。坐标原点在左上。
    const int x[] = {16,64,112,16,64,112};
    for (int i = 0; i < 6; i++) {
        float u = x[i] / 64.0f - 1.0f, z = i < 3 ? 0.5f : -0.5f;
        float det = 0.875f * 0.9375f + 0.0625f * 0.03125f;
        v[i*8] = (0.9375f * u - 0.0625f * z) / det;
        v[i*8+1] = (0.03125f * u + 0.875f * z) / det;
        v[i*8+2] = 0.4f; v[i*8+3] = 1;
        v[i*8+4] = 0.0f; v[i*8+5] = 1.0f; v[i*8+6] = 0.0f; v[i*8+7] = 200.0f/255.0f;
    }
    w.layout.s[0].base = vb.gpuAddress; w.layout.s[0].stride = STEP;
    w.layout.attr[0] = attr_word(0x2E,0,0); w.layout.attr[1] = attr_word(0x2E,16,0);
    w.limit[0] = 6 * STEP; w.scale[0] = W/2; w.scale[1] = H/2;
    const float widths[] = {4.5f,7.27425f,4,8,4.5f};
    for (int j = 0; j < 5; j++) {
        int bytes = (int[]){2,4,1,0,4}[j];
        w.width = widths[j]; w.count = j == 4 ? 10 : bytes ? 7 : 2;
        w.bytes = bytes; w.indices = bytes ? ib.gpuAddress : 0;
        w.first = j == 3 ? 1 : 0; w.strip = bytes != 0; w.restart = bytes != 0; w.cut = 37;
        w.base = bytes ? -1 : 0;
        uint32_t indices[] = {1,2,3,37,4,5,6};
        uint32_t repeated[] = {37,1,2,3,37,37,4,5,6,37};
        for (unsigned i = 0; i < w.count; i++)
            memcpy((uint8_t *)ib.contents + i * bytes, (j == 4 ? repeated : indices) + i, bytes);
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
        [en setRenderPipelineState:ps];
        [en useResource:vb usage:MTLResourceUsageRead]; [en useResource:ib usage:MTLResourceUsageRead];
        [en setVertexBytes:&w length:sizeof w atIndex:16];
        [en drawPrimitives:w.strip ? MTLPrimitiveTypeTriangleStrip : MTLPrimitiveTypeTriangle
                vertexStart:0 vertexCount:w.strip ? 2 * w.count : 6];
        [en endEncoding]; [cb commit]; [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return 0;
        uint8_t rgba[H][W][4];
        [target getBytes:rgba bytesPerRow:4*W fromRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0];
        int diff = 0, covered = 0;
        for (int y = 0; y < H; y++) for (int xx = 0; xx < W; xx++) {
            int want = xx >= (bytes ? 16 : 64) && xx < 112 &&
                (fabsf(y + 0.5f - 32) < w.width/2 || (bytes && fabsf(y + 0.5f - 96) < w.width/2));
            uint8_t *p = rgba[y][xx];
            if (p[1]) covered++;
            if (p[0] || p[1] != (want ? 255 : 0) || p[2] || p[3] != (want ? 200 : 0)) diff++;
        }
        printf("CHECK wide width=%g indexBytes=%d covered=%d mismatch=%d\n", w.width, bytes, covered, diff);
        EXPECT("wide lines: coverage, restart and color", 0, diff);
    }
    return 1;
}

int main(int argc, char **argv) { @autoreleasepool {
    if (argc < 4) { fprintf(stderr, "usage: t_vs_pull_run <prelude.metal> <original.metal> <variant.metal>\n"); return 2; }
    dev = MTLCreateSystemDefaultDevice(); q = [dev newCommandQueue]; NSError *err = nil;
    NSString *fetch = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&err];
    if (!fetch) { fprintf(stderr, "%s: %s\n", argv[1], err.localizedDescription.UTF8String); return 1; }
    lib = [dev newLibraryWithSource:[NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n%@\n%@", fetch, k_test] options:opts() error:&err];
    if (!lib) { fprintf(stderr, "%s\n", err.localizedDescription.UTF8String); return 1; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO]; td.usage = MTLTextureUsageRenderTarget; rt = [dev newTextureWithDescriptor:td];
    enum { NV = 512 };
    id<MTLBuffer> out = [dev newBufferWithLength:NV * 16 options:MTLResourceStorageModeShared], lay = [dev newBufferWithLength:sizeof(dm_vlayout_c) options:MTLResourceStorageModeShared];
    id<MTLRenderPipelineState> pull = rp(lib, @"pull_test", nil, NO);
    {   // 布局块的 Metal 侧大小与深度位偏移 = 宿主 pull_layout（nvn_hybrid.inc：392 / 384）
        memset(out.contents, 0, 16); run(rp(lib, @"lay_size", nil, NO), nil, -1, nil, -1, nil, out, 0, 1, 1, 0); uint32_t *s = out.contents;
        EXPECT("Metal sizeof(dm_vlayout)", 392, s[0]); EXPECT("Metal offsetof(dm_vlayout, depth_zero)", 384, s[1]); EXPECT("host dm_vlayout_c size", sizeof(dm_vlayout_c), s[0]);
        printf("CHECK layout size %u, depth_zero at %u, align %u\n", s[0], s[1], s[2]);
    }
    srand(12345);
    // ① 逐格式
    int nfmt = 0, nvd = 0, ni2f = 0;
    printf("FMT");
    for (int f = 1; f < 256; f++) {
        MTLVertexFormat mf = vfmt(f);
        if (mf == MTLVertexFormatInvalid) continue;
        printf(" %d", f); nfmt++;
        int ib, is, in = vconv_i2f(f, &ib, &is);
        int es = elem_size(mf), ic = int_class(mf), k8 = one_byte_comp(mf);
        for (int pass = 0; pass < (k8 ? 3 : 1); pass++) {   // 8 位格式：4 字节对齐、2 字节偏移、（1 字节的）跨距 1
            int stride = ((es + 3) & ~3) + 4, off = 4;
            if (pass == 1) off = 2;
            if (pass == 2) { if (es != 1) continue; stride = 1; off = 0; }
            id<MTLBuffer> vb = [dev newBufferWithLength:(NSUInteger)(NV * stride + 64) options:MTLResourceStorageModeShared];
            uint8_t *p = vb.contents; for (int i = 0; i < NV * stride + 64; i++) p[i] = (uint8_t)rand();
            for (int v = 0; v < NV && stride > 1; v++) {   // 端值
                uint8_t *e = p + v * stride + off;
                if (k8) for (int c = 0; c < es; c++) e[c] = (uint8_t)(v + 37 * c);   // 每个分量走遍 0–255（含 -128）
                if (is_half(mf) && v < 16) {
                    static const uint16_t H[16] = { 0x0000, 0x8000, 0x0001, 0x03ff, 0x0400, 0x7bff, 0x7c00, 0xfc00, 0x7e00, 0x7d01, 0xfe00, 0x3c00, 0xbc00, 0x8001, 0x7fff, 0xffff };
                    for (int c = 0; c < es / 2; c++) memcpy(e + 2 * c, &H[(v + c) & 15], 2); }
                if (is_float(mf) && v < 8) {
                    static const uint32_t F[8] = { 0x7fc12345, 0x7f800001, 0x00000001, 0x80000000, 0x7f800000, 0xff800000, 0x807fffff, 0x3f800000 };
                    for (int c = 0; c < es / 4; c++) memcpy(e + 4 * c, &F[(v + c) & 7], 4); }
                if ((mf == MTLVertexFormatInt1010102Normalized || mf == MTLVertexFormatUInt1010102Normalized) && v < 4) {
                    uint32_t w = v == 0 ? 0x80000000u | 0x200u | (0x200u << 10) | (0x200u << 20) : v == 1 ? 0x40000000u | 0x1ffu : v == 2 ? 0xc0000000u : 0x3fffffffu; memcpy(e, &w, 4); }
            }
            dm_vlayout_c L; memset(&L, 0, sizeof L); L.s[0].base = vb.gpuAddress; L.s[0].stride = (uint32_t)stride; L.attr[0] = attr_word((uint32_t)f, (uint32_t)off, 0); memcpy(lay.contents, &L, sizeof L);
            static uint32_t got[NV][4], want[NV][4];
            memset(out.contents, 0xcd, NV * 16); run(pull, vb, -1, nil, -1, lay, out, 0, NV, 1, 0); memcpy(got, out.contents, sizeof got);
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor]; vd.attributes[0].format = mf; vd.attributes[0].offset = (NSUInteger)off; vd.attributes[0].bufferIndex = 20;
            vd.layouts[20].stride = (NSUInteger)stride; vd.layouts[20].stepFunction = MTLVertexStepFunctionPerVertex;
            memset(out.contents, 0xcd, NV * 16); run(rp(lib, ic == 1 ? @"vd_u" : ic == 2 ? @"vd_i" : @"vd_f", vd, NO), vb, 20, nil, -1, nil, out, 0, NV, 1, 0); memcpy(want, out.contents, sizeof want); nvd++;
            if (in) {   // 整数读成浮点：Metal 抓到的整数逐分量转浮点（有符号按 int），缺的分量 0, 0, 0, 1.0
                ni2f++;
                for (int v = 0; v < NV; v++) for (int c = 0; c < 4; c++) {
                    float x = c < in ? (is ? (float)(int32_t)want[v][c] : (float)want[v][c]) : c == 3 ? 1.0f : 0.0f;
                    memcpy(&want[v][c], &x, 4);
                }
            }
            int bad = 0, ex = 0;
            for (int v = 0; v < NV; v++) for (int c = 0; c < 4; c++) if (got[v][c] != want[v][c]) { bad++; if (ex++ < 3) fprintf(stderr, "  format %#x stride %d offset %d vertex %d component %d: pulled %08x, Metal fetch%s %08x\n", f, stride, off, v, c, got[v][c], in ? " + float conversion" : "", want[v][c]); }
            char name[128]; snprintf(name, sizeof name, "format %#x (stride %d, offset %d): words differing", f, stride, off);
            EXPECT(name, 0, bad);
        }
    }
    printf("\nCHECK formats %d, Metal fetch comparisons %d, of them integer-as-float %d\n", nfmt, nvd, ni2f);
    // ② 跨距 0 与除数（起始实例 5、7 个实例）
    {
        id<MTLBuffer> vb = [dev newBufferWithLength:64 * 16 options:MTLResourceStorageModeShared];
        float *fp = vb.contents; for (int i = 0; i < 64 * 4; i++) fp[i] = (float)i;
        int nstep = 0;
        for (int t = 0; t < 4; t++) {
            int divisor = t, zero = t == 0, binst = 5, ninst = 7;
            dm_vlayout_c L; memset(&L, 0, sizeof L); L.s[0].base = vb.gpuAddress; L.s[0].stride = zero ? 0 : 16; L.s[0].divisor = (uint32_t)divisor; L.attr[0] = attr_word(0x2E, 0, 0); memcpy(lay.contents, &L, sizeof L);
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor]; vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].bufferIndex = 20;
            vd.layouts[20].stride = zero ? 4 : 16; vd.layouts[20].stepFunction = zero ? MTLVertexStepFunctionConstant : MTLVertexStepFunctionPerInstance; vd.layouts[20].stepRate = zero ? 0 : (NSUInteger)divisor;
            uint32_t a[16][4], b[16][4];
            memset(out.contents, 0, NV * 16); run(rp(lib, @"vd_f", vd, NO), vb, 20, nil, -1, nil, out, 1, 1, ninst, binst); memcpy(a, out.contents, sizeof a);
            memset(out.contents, 0, NV * 16); run(pull, vb, -1, nil, -1, lay, out, 1, 1, ninst, binst); memcpy(b, out.contents, sizeof b);
            for (int i = binst; i < binst + ninst; i++) {
                char name[96]; snprintf(name, sizeof name, "%s, base instance 5: element instance %d reads", zero ? "stride 0" : divisor == 1 ? "divisor 1" : divisor == 2 ? "divisor 2" : "divisor 3", i);
                EXPECT(name, a[i][0], b[i][0]); nstep++;
                // 手写真值：跨距 0 读元素 0；除数 d 读元素 5 + (i − 5) / d（元素 k 的 x = 4k）
                uint32_t want_elem = zero ? 0 : 5 + (uint32_t)(i - 5) / (uint32_t)divisor; float wx = (float)(4 * want_elem); uint32_t wb; memcpy(&wb, &wx, 4);
                snprintf(name, sizeof name, "%s: instance %d reads element %u", zero ? "stride 0" : "divisor", i, want_elem);
                EXPECT(name, wb, b[i][0]);
            }
        }
        printf("CHECK step %d\n", nstep);
    }
    // ③ 基址不是 4 的倍数：低 2 位并进属性偏移（契约），对「元素拷到对齐处再用 Metal 抓取」
    {
        enum { ST = 24, NE = 32 };
        id<MTLBuffer> mem = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared]; uint8_t *mp = mem.contents; for (int i = 0; i < 4096; i++) mp[i] = (uint8_t)rand();
        id<MTLBuffer> ref = [dev newBufferWithLength:NE * 16 options:MTLResourceStorageModeShared];
        int fmts[5] = { 0x29, 0x69, 0x25, 0x0F, 0x01 };   // RGBA16F、RGB10A2 snorm、RGBA8 unorm、RG8UI、R8 unorm
        int nmis = 0;
        for (int mis = 1; mis < 4; mis++) {
            int offs[5] = { mis & 1, 12 - mis, 13, 17, 3 };   // 元素地址 = 基址 + mis + 偏移：偶数、4 的倍数、奇数、奇数、任意（分量保持 Metal 抓取要的对齐）
            uint64_t addr = mem.gpuAddress + 64 + (uint64_t)mis;   // 游戏给的流基址，不是 4 的倍数
            for (int a = 0; a < 5; a++) {
                MTLVertexFormat mf = vfmt(fmts[a]); int es = elem_size(mf), ic = int_class(mf);
                dm_vlayout_c L; memset(&L, 0, sizeof L); L.s[2].base = addr & ~3ull; L.s[2].stride = ST; L.attr[0] = attr_word((uint32_t)fmts[a], (uint32_t)offs[a] + (uint32_t)(addr & 3), 2);
                memcpy(lay.contents, &L, sizeof L);
                uint32_t got[NE][4], want[NE][4];
                memset(out.contents, 0, NV * 16); run(pull, mem, -1, nil, -1, lay, out, 0, NE, 1, 0); memcpy(got, out.contents, sizeof got);
                for (int v = 0; v < NE; v++) memcpy((uint8_t *)ref.contents + v * 16, mp + 64 + mis + v * ST + offs[a], (size_t)es);
                MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor]; vd.attributes[0].format = mf; vd.attributes[0].bufferIndex = 20; vd.layouts[20].stride = 16;
                memset(out.contents, 0, NV * 16); run(rp(lib, ic == 1 ? @"vd_u" : ic == 2 ? @"vd_i" : @"vd_f", vd, NO), ref, 20, nil, -1, nil, out, 0, NE, 1, 0); memcpy(want, out.contents, sizeof want);
                char name[128]; snprintf(name, sizeof name, "base +%d, format %#x at offset %d: words as Metal's fetch of an aligned copy", mis, fmts[a], offs[a]);
                EXPECT(name, 0, (uint64_t)(memcmp(got, want, sizeof got) != 0)); nmis++;
            }
        }
        printf("CHECK unaligned %d\n", nmis);
    }
    // ④ 端到端：原样（[[stage_in]] + 顶点描述）vs 变体（布局块）
    {
        NSString *orig = [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:&err], *var = [NSString stringWithContentsOfFile:@(argv[3]) encoding:NSUTF8StringEncoding error:&err];
        NSString *frag = @"\nfragment float4 t_frag() { return float4(1.0); }\n";
        id<MTLLibrary> lo = [dev newLibraryWithSource:[orig stringByAppendingString:frag] options:opts() error:&err];
        if (!lo) { fprintf(stderr, "original: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLLibrary> lv = [dev newLibraryWithSource:[var stringByAppendingString:frag] options:opts() error:&err];
        if (!lv) { fprintf(stderr, "variant: %s\n", err.localizedDescription.UTF8String); return 1; }
        NSArray *names = [lv.functionNames sortedArrayUsingSelector:@selector(compare:)];
        printf("CHECK variant functions %s\n", [names componentsJoinedByString:@","].UTF8String);
        enum { N = 6, NI = 4, BI = 3, S0 = 20, S1 = 8 };
        id<MTLBuffer> v0 = [dev newBufferWithLength:N * S0 + 64 options:MTLResourceStorageModeShared], v1 = [dev newBufferWithLength:8 * S1 + 64 options:MTLResourceStorageModeShared];
        uint8_t *p0 = v0.contents, *p1 = v1.contents; for (int i = 0; i < N * S0 + 64; i++) p0[i] = (uint8_t)rand(); for (int i = 0; i < 8 * S1 + 64; i++) p1[i] = (uint8_t)rand();
        // 属性 0：RGBA8 unorm（流 0 偏移 0）→ float4；属性 5：RG8UI（流 0 偏移 6）→ uint4；属性 20：RGBA16 sint（流 1 偏移 0，逐实例除数 2）→ int4
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = vfmt(0x25); vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 21;
        vd.attributes[5].format = vfmt(0x0F); vd.attributes[5].offset = 6; vd.attributes[5].bufferIndex = 21;
        vd.attributes[20].format = vfmt(0x2D); vd.attributes[20].offset = 0; vd.attributes[20].bufferIndex = 22;
        vd.layouts[21].stride = S0; vd.layouts[21].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[22].stride = S1; vd.layouts[22].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[22].stepRate = 2;
        dm_vlayout_c L; memset(&L, 0, sizeof L);
        L.s[0].base = v0.gpuAddress; L.s[0].stride = S0; L.s[1].base = v1.gpuAddress; L.s[1].stride = S1; L.s[1].divisor = 2;
        L.attr[0] = attr_word(0x25, 0, 0); L.attr[5] = attr_word(0x0F, 6, 0); L.attr[20] = attr_word(0x2D, 0, 1); memcpy(lay.contents, &L, sizeof L);
        for (int z = 0; z < 2; z++) {
            NSString *fn = z ? @"main0_z" : @"main0";
            uint32_t a[NI * N * 3][4], b[NI * N * 3][4];
            L.depth_zero = (uint32_t)z; memcpy(lay.contents, &L, sizeof L);   // 原样 main0 / main0_z 对拉取 main0_d 深度位 0 / 1
            memset(out.contents, 0xcd, NV * 16); run(rp(lo, fn, vd, YES), v0, 21, v1, 22, nil, out, 0, N, NI, BI); memcpy(a, out.contents, sizeof a);
            memset(out.contents, 0xab, NV * 16); run(rp(lv, @"main0_d", nil, YES), v0, -1, v1, -1, lay, out, 0, N, NI, BI); memcpy(b, out.contents, sizeof b);
            int bad = 0; for (int i = 0; i < NI * N * 3; i++) for (int c = 0; c < 4; c++) if (a[i][c] != b[i][c]) { if (bad++ < 3) fprintf(stderr, "  %s word %d.%d: stage_in %08x, pulled %08x\n", fn.UTF8String, i, c, a[i][c], b[i][c]); }
            int unwritten = 0; for (int i = 0; i < NI * N * 3; i++) if (a[i][0] == 0xcdcdcdcdu && a[i][1] == 0xcdcdcdcdu) unwritten++;
            char name[96]; snprintf(name, sizeof name, "end to end %s: inputs written by the shader differ", fn.UTF8String); EXPECT(name, 0, bad);
            snprintf(name, sizeof name, "end to end %s: every vertex of every instance wrote its inputs", fn.UTF8String); EXPECT(name, 0, unwritten);
            printf("CHECK e2e %s %d words, %d differ\n", fn.UTF8String, NI * N * 3 * 4, bad);
        }
    }
    // ⑤ 深度入口合一：颜色与深度逐像素
    if (argc >= 6) {
        NSString *dorig = [NSString stringWithContentsOfFile:@(argv[4]) encoding:NSUTF8StringEncoding error:&err], *dvar = [NSString stringWithContentsOfFile:@(argv[5]) encoding:NSUTF8StringEncoding error:&err];
        NSString *frag = @"\nstruct t_fin { float4 c [[user(locn0)]]; };\nfragment float4 t_dfrag(t_fin i [[stage_in]]) { return i.c; }\n";
        id<MTLLibrary> lo = [dev newLibraryWithSource:[dorig stringByAppendingString:frag] options:opts() error:&err];
        if (!lo) { fprintf(stderr, "depth original: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLLibrary> lv = [dev newLibraryWithSource:[dvar stringByAppendingString:frag] options:opts() error:&err];
        if (!lv) { fprintf(stderr, "depth variant: %s\n", err.localizedDescription.UTF8String); return 1; }
        if (!wide_lines(lv)) { fprintf(stderr, "wide vertex stage unavailable or draw failed\n"); return 1; }
        printf("CHECK depth variant functions %s\n", [[lv.functionNames sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@","].UTF8String);
        enum { W = 64, NT = 24, NVX = NT * 3, ST = 32 };
        id<MTLBuffer> vb = [dev newBufferWithLength:NVX * ST options:MTLResourceStorageModeShared]; float *fp = vb.contents;
        srand(777);
        for (int v = 0; v < NVX; v++) {   // 位置 (x, y, z, w)：w 0.5–2（透视）、x / y ±1.2w（含出画面被裁的）、z 0.05w–0.95w（两种约定都在深度范围内）；颜色 0–1
            float w = 0.5f + 1.5f * (float)rand() / RAND_MAX, *e = fp + v * 8;
            e[0] = (2.4f * (float)rand() / RAND_MAX - 1.2f) * w; e[1] = (2.4f * (float)rand() / RAND_MAX - 1.2f) * w; e[2] = (0.05f + 0.9f * (float)rand() / RAND_MAX) * w; e[3] = w;
            for (int c = 4; c < 8; c++) e[c] = (float)rand() / RAND_MAX;
        }
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 21;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 21;
        vd.layouts[21].stride = ST; vd.layouts[21].stepFunction = MTLVertexStepFunctionPerVertex;
        dm_vlayout_c L; memset(&L, 0, sizeof L); L.s[0].base = vb.gpuAddress; L.s[0].stride = ST; L.attr[0] = attr_word(0x2E, 0, 0); L.attr[1] = attr_word(0x2E, 16, 0);   // 0x2E：RGBA32F
        MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:W mipmapped:NO]; cd.usage = MTLTextureUsageRenderTarget; cd.storageMode = MTLStorageModePrivate;
        MTLTextureDescriptor *zd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:W mipmapped:NO]; zd.usage = MTLTextureUsageRenderTarget; zd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ct = [dev newTextureWithDescriptor:cd], zt = [dev newTextureWithDescriptor:zd];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES; id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLBuffer> rb = [dev newBufferWithLength:W * W * 8 options:MTLResourceStorageModeShared];   // 前半颜色 RGBA8、后半深度 float
        static uint32_t img[4][2][W * W];   // [原样 main0, 拉取 bit0, 原样 main0_z, 拉取 bit1][颜色 / 深度]
        for (int r = 0; r < 4; r++) {
            int pulled = r & 1, dz = r >> 1;
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = [(pulled ? lv : lo) newFunctionWithName:pulled ? @"main0_d" : dz ? @"main0_z" : @"main0"]; d.fragmentFunction = [(pulled ? lv : lo) newFunctionWithName:@"t_dfrag"];
            if (!d.vertexFunction || !d.fragmentFunction) { fprintf(stderr, "depth run %d: function missing\n", r); return 1; }
            d.vertexDescriptor = pulled ? nil : vd; d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:d error:&err];
            if (!ps) { fprintf(stderr, "depth pipeline %d: %s\n", r, err.localizedDescription.UTF8String); return 1; }
            L.depth_zero = (uint32_t)dz; memcpy(lay.contents, &L, sizeof L);
            MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor new];
            p.colorAttachments[0].texture = ct; p.colorAttachments[0].loadAction = MTLLoadActionClear; p.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0); p.colorAttachments[0].storeAction = MTLStoreActionStore;
            p.depthAttachment.texture = zt; p.depthAttachment.loadAction = MTLLoadActionClear; p.depthAttachment.clearDepth = 1.0; p.depthAttachment.storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
            [e setRenderPipelineState:ps]; [e setDepthStencilState:dss];
            if (pulled) { [e setVertexBuffer:lay offset:0 atIndex:16]; [e useResource:vb usage:MTLResourceUsageRead stages:MTLRenderStageVertex]; } else [e setVertexBuffer:vb offset:0 atIndex:21];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:NVX];
            [e endEncoding];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromTexture:ct sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, W, 1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * W * 4];
            [b copyFromTexture:zt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, W, 1) toBuffer:rb destinationOffset:W * W * 4 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * W * 4];
            [b endEncoding]; [cb commit]; [cb waitUntilCompleted];
            EXPECT("depth run: command buffer without error", 0, cb.error != nil);
            memcpy(img[r][0], rb.contents, W * W * 4); memcpy(img[r][1], (uint8_t *)rb.contents + W * W * 4, W * W * 4);
        }
        const uint32_t one = 0x3f800000u;   // 清屏深度 1.0
        for (int dz = 0; dz < 2; dz++) {
            uint32_t *ca = img[2 * dz][0], *za = img[2 * dz][1], *cbp = img[2 * dz + 1][0], *zb = img[2 * dz + 1][1]; int cdiff = 0, zdiff = 0, cov = 0;
            for (int i = 0; i < W * W; i++) { cov += za[i] != one; if (ca[i] != cbp[i]) { if (cdiff++ < 3) fprintf(stderr, "  depth bit %d pixel %d: color %08x stage_in, %08x pulled\n", dz, i, ca[i], cbp[i]); }
                if (za[i] != zb[i]) { if (zdiff++ < 3) fprintf(stderr, "  depth bit %d pixel %d: depth %08x stage_in, %08x pulled\n", dz, i, za[i], zb[i]); } }
            char name[128];
            snprintf(name, sizeof name, "depth: main0_d bit %d vs %s, color pixels differing", dz, dz ? "main0_z" : "main0"); EXPECT(name, 0, cdiff);
            snprintf(name, sizeof name, "depth: main0_d bit %d vs %s, depth pixels differing", dz, dz ? "main0_z" : "main0"); EXPECT(name, 0, zdiff);
            snprintf(name, sizeof name, "depth: bit %d draws cover pixels", dz); EXPECT(name, 1, cov > W * W / 4);
            printf("CHECK depth main0_d bit %d vs %s: %d pixels, %d covered, color differ %d, depth differ %d\n", dz, dz ? "main0_z" : "main0", W * W, cov, cdiff, zdiff);
        }
        int bitfx = 0; for (int i = 0; i < W * W; i++) bitfx += img[1][1][i] != img[3][1][i];
        EXPECT("depth: bit 0 and bit 1 give different depths", 1, bitfx > 0);
        printf("CHECK depth bit 0 vs bit 1: %d depth pixels differ\n", bitfx);
    }
    printf("t_vs_pull_run: %d checks, %d failed\n", checks, failed);
    return failed != 0;
} }
