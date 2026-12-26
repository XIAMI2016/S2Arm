// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// #674 可编程混合走真实宿主（nvn_mtl.m pso_pb_eff / fs_pb_fn / pso_desc / enc_r_slot27）：片元源码照 SPIRV-Cross 格式写、经 gal_color_round_pb_msl 改写（同出包 / 机上现编），
//   浮点附件开混合的绘制由宿主特化开关常量、关掉固定混合、往 27 号槽绑混合状态。期望手写（Maxwell：混合里 0 × 任何数 = 0，graphics/nvn/tests/maxwell_blend_ref.py）：
//   ① #674 原状态：源 (NaN,NaN,NaN,0) 以 SRC_ALPHA / ONE_MINUS_SRC_ALPHA（A：ZERO / ONE_MINUS_SRC_ALPHA）混进 (0,0,0,1) → (0,0,0,1)；正常半透明照常
//   ② 目标是 NaN（清 NaN 窄修救不了的一路）：源 alpha 1、ONE_MINUS_SRC_ALPHA → 目标项 0 × NaN = 0，结果就是源；固定混合是 NaN
//   ③ 同一次绘制两个重叠三角形依次混合：(1,1,1,.5) 两遍 SRC_ALPHA / ONE_MINUS_SRC_ALPHA（RGB 与 A 同）混进 (0,0,0,0) → (.75,.75,.75,.375)
//   ④ 第二源（SRC1_ALPHA，输出 1 的 alpha = 0）清掉源 NaN；⑤ 混合常量色 (0,1,0,1) 的 CONSTANT_COLOR 只清 R / B
//   ⑥ 老库的着色器（没有开关常量）照旧固定混合、记一次退回
//   ⑪ D-94H2 附件 0 第二源混合 + 别的颜色附件（Metal 的双源只许一个附件、建管线校验中止进程）：附件 0 改在片元里混合；老库片元做不了时换掉第二源系数、记账，都不崩
//   ⑦ 着色器照生产加载（sh_fn_constants：带函数常量的函数换成不设值的特化）：特化后的函数读不出常量表（Metal 行为），开关仍认得出（加载时先读）；
//      ①–⑥ 都用这样加载的着色器跑（11-24 真机：特化后再读，开关一律读成 0，可编程混合整套没生效）
//   ⑧ NVN 高级混合（nvnBlendStateSetAdvancedMode，NV_blend_equation_advanced Rev 10）：包里的片元不带高级混合，首遇时宿主取兜底目录里它的 <键>_b.metal
//      （本测放一份：k_frag 的可编程混合版，同机上翻译）出这一种模式的变体（nvn_advblend.inc advb_upgrade / advb_build；S2A_ADVB_SYNC=1 在提交线程上出）。
//      全部 46 种模式（ZERO … HSL_LUMINOSITY，含 PINLIGHT、HSL 四种）各画一笔，外加 DISJOINT / CONJOINT 重叠与预乘源；期望由独立参照 graphics/nvn/tests/nv_blend_advanced_ref.py
//      （逐行照规范原文转写，不依赖被测实现）算出、写在表里。另核：出了 46 个变体、OVERLAY 的变体文件只带它自己的公式
//   ⑨ 出不了变体（兜底目录里没有这个片元的源码）：按游戏同时设的普通因子画（ONE / ZERO → 源原样），记一次失败
//   ⑩ #2253 成批合编出的库：混合状态常量 s2a_pbr<n>_c / s2a_pba<n>_c 留在键的命名空间里（0.7.0 合编没提到全局，库里名字成了 n<键>::s2a_pbr0_c），开关行在全局、
//      入口改名 s<键>_main0（同 Unity.cs Src）。宿主按编号认、按编号设：认出两个输出的状态常量，预乘源 ONE / ONE_MINUS_SRC_ALPHA 混进 (.5,.5,.5,1) 照常
//      （按名字设时常量没设上，方程 0 / 系数 0，画成 (0,0,0,0)：#2253 标题页精灵整块黑）
#ifndef NVN_PBLEND_SOURCE
#define NVN_PBLEND_SOURCE "../gfx/nvn/nvn_mtl.m"
#endif
#include NVN_PBLEND_SOURCE
#include "gal_colorround.h"

static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr,"SETUP FAIL %s:%d %s\n",__FILE__,__LINE__,#c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int ok=!!(c); failures+=!ok; printf("%s ",ok?"PASS":"FAIL"); printf(__VA_ARGS__); putchar('\n'); } while (0)

#define HEAD "#include <metal_stdlib>\n#include <simd/simd.h>\n\nusing namespace metal;\n\n"
// 像素 0 / 1 各出一种源；输出 1 是第二源（附件 1 不存在时不落地）
static const char *k_frag = HEAD
"struct main0_out\n{\n    float4 out_var_SV_Target0 [[color(0)]];\n    float4 out_var_SV_Target1 [[color(1)]];\n};\n\n"
"fragment main0_out main0(float4 gl_FragCoord [[position]], constant float4* src [[buffer(0)]])\n{\n"
"    main0_out out = {};\n    out.out_var_SV_Target0 = src[2u * uint(gl_FragCoord.x)];\n    out.out_var_SV_Target1 = src[2u * uint(gl_FragCoord.x) + 1u];\n    return out;\n}\n\n";
static NSString *const k_vert = @"#include <metal_stdlib>\nusing namespace metal;\n"
"vertex float4 triangle(uint i [[vertex_id]]) { const float2 p[3]={float2(-1,-1),float2(3,-1),float2(-1,3)}; return float4(p[i % 3u],0,1); }\n";
// 老库：同样的输出，没有开关常量（翻译器加开关之前出的库）
static NSString *const k_old = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct O { float4 c [[color(0)]]; };\n"
"fragment O old_main(float4 pos [[position]], constant float4* src [[buffer(0)]], constant uint &mask [[buffer(27)]]) { O o; o.c = src[2u * uint(pos.x)]; return o; }\n";

static NvShader *shader(id<MTLLibrary> lib, NSString *name, int stage) {
    NvShader *s=[NvShader new]; s->stage=stage; s->fn=[lib newFunctionWithName:name]; s->plib=lib; REQUIRE(s->fn);
    REQUIRE(sh_fn_constants(s, lib, name, nil, stage, name));   // 同 shader_build：有函数常量就换成不设值的特化
    strlcpy(s->key,stage?"cccccccccccccccc_b":"dddddddddddddddd_b",sizeof s->key);
    s->rf.pos_attr=-1; s->rf.has_user=stage?2:1;
    if(stage) { s->rf.color_known=1; s->rf.color_mask=3; }
    return s;
}
static void texture(tex_t *t, pool_t *pool, size_t off, int format) {
    memset(t,0,sizeof *t); t->magic=MAGIC('T','E','X',0); t->serial=nvn_new_serial();
    t->d=(nvn_texdesc){.target=NVN_TEXTURE_TARGET_2D,.format=format,.flags=NVN_TEXTURE_FLAGS_IMAGE,.width=8,.height=1,.depth=1,.levels=1};
    t->pool=pool; t->off=off; t->mem=pool->mem+off; nvn_tex_layout(&t->d,&t->L); nvn_be_tex_init(t); REQUIRE(tex_mtl(t));
}
static void read4(tex_t *t, float *out, unsigned n) {
    id<MTLBuffer> b=[g_dev newBufferWithLength:256 options:MTLResourceStorageModeShared]; REQUIRE(b);
    id<MTLCommandQueue> q=[g_dev newCommandQueue]; id<MTLCommandBuffer> cb=[q commandBuffer];
    id<MTLBlitCommandEncoder> e=[cb blitCommandEncoder];
    [e copyFromTexture:tex_mtl(t) sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(n,1,1)
        toBuffer:b destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status==MTLCommandBufferStatusCompleted);
    memcpy(out, b.contents, n*16);
}
static void read_u8(tex_t *t, uint8_t out[4]) {   // 8×1 RGBA8 的像素 0
    id<MTLBuffer> b=[g_dev newBufferWithLength:256 options:MTLResourceStorageModeShared]; REQUIRE(b);
    id<MTLCommandQueue> q=[g_dev newCommandQueue]; id<MTLCommandBuffer> cb=[q commandBuffer]; id<MTLBlitCommandEncoder> e=[cb blitCommandEncoder];
    [e copyFromTexture:tex_mtl(t) sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(1,1,1) toBuffer:b destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status==MTLCommandBufferStatusCompleted); memcpy(out, b.contents, 4);
}
static int same(float x, float y) { return (isnan(x) && isnan(y)) || x == y; }
static int same4(const float *g, const float *w) { for (int i=0;i<4;i++) if (!same(g[i],w[i])) return 0; return 1; }
static void finish(void) { uint64_t f=nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f,10000000000ull)); REQUIRE(!mtl_last_commit_error()); }
static id<MTLBuffer> g_src; static size_t g_src_at;
static void draw_px(const float *srcs, unsigned n, unsigned count) {   // 源（每像素两个 float4：输出 0、输出 1）；count = 3 一个三角形，6 两个重叠。每笔用缓冲里自己的一段（同一次提交里不互相覆盖）
    memcpy((uint8_t *)g_src.contents + g_src_at, srcs, n*32);
    R.has_sc=1; R.sc=(p_scissor){.x=0,.y=0,.w=n,.h=1}; g_pso_dirty=1;
    tab_addr(g_ft, g_src.gpuAddress + g_src_at, 0); g_src_at += 256;
    const p_draw d={.prim=NVN_DRAW_PRIMITIVE_TRIANGLES,.count=count,.instances=1}; draw(&d,NULL);
}
static void blend(uint32_t eq, uint32_t sr, uint32_t dr, uint32_t ea, uint32_t sa, uint32_t da) {
    S.color.blend_en = 1;
    S.blend[0] = (blend_st){.target=0, .src_rgb=sr, .dst_rgb=dr, .src_a=sa, .dst_a=da, .eq_rgb=eq, .eq_a=ea};
}

// 27 号槽为整段只读常量。只在同一段里复用，切换位图模式后仍须把地址绑回来。
static void slot_reuse(void) {
    uint32_t b[8][2][4] = {0}; b[7][1][3] = 5;
    nvn_be_sub_begin(); state_reset();
    memset(S.blend_color, 0, sizeof S.blend_color);
    uint64_t start = g_arena_seg;
    enc_r_slot27(nil, 17, 128, b);
    REQUIRE(g_cur_arena && g_cur_arena->used >= 512);
    size_t off = g_cur_arena->used - 512;
    const s2a_pblend_t *first = (const void *)(g_cur_arena->cpu + off);
    uint64_t gpu = g_cur_arena->gpu + off;
    CHECK(g_arena_seg == start + 512 && first->mask == 17 && first->f[7][1][3] == 5, "⑫ 首次写入 288 字节，按 256 对齐");
    enc_r_slot27(nil, 17, 128, b);
    CHECK(g_arena_seg == start + 512, "⑫ 连续相同参数只占一份");
    enc_r_slot27(nil, 17, 0, b);
    CHECK(g_half_mask_sent == 17, "⑫ 不混合时恢复位图");
    enc_r_slot27(nil, 17, 128, b);
    CHECK(g_half_mask_sent == -1 && g_arena_seg == start + 512 &&
          (g_m3 || g_ft_addr[NVN_HALF_SLOT] == gpu), "⑫ 再开时重新绑定已有状态");
    S.blend_color[3] = -0.0f;
    enc_r_slot27(nil, 17, 128, b);
    CHECK(g_arena_seg == start + 1024 && !signbit(first->k[3]), "⑫ 常量色按位比较，保留旧状态");
    b[7][1][3] = 3;
    enc_r_slot27(nil, 17, 128, b);
    CHECK(g_arena_seg == start + 1536 && first->f[7][1][3] == 5, "⑫ 最后一个分量变化也须换副本");
    enc_r_slot27(nil, 16, 128, b);
    CHECK(g_arena_seg == start + 2048 && first->mask == 17, "⑫ 位图变化另存");
    s2a_pblend_t want = { .mask = 16 }; want.k[3] = -0.0f; want.f[7][1][3] = 3;
    CHECK(!memcmp(g_cur_arena->cpu + g_cur_arena->used - 512, &want, sizeof want), "⑫ 新副本全部 288 字节与预期一致");
    render_addresses_reset();
    enc_r_slot27(nil, 16, 128, b);
    CHECK(g_arena_seg == start + 2048 && (g_m3 || (g_ft_valid & (1u << NVN_HALF_SLOT))),
          "⑫ 换编码器可复用数据，仍须重新设置片元地址");
    // 模拟切段后块地址恰好相同，只有代数不同。
    g_arena_gen++;
    enc_r_slot27(nil, 16, 128, b);
    CHECK(g_arena_seg == start + 2560, "⑫ 即使地址相同也不能跨代复用");
    finish();
    nvn_be_sub_begin();
    start = g_arena_seg;
    S.blend_color[3] = -0.0f;
    enc_r_slot27(nil, 16, 128, b);
    CHECK(g_arena_seg == start + 512, "⑫ 新提交不能沿用已回收的地址");
    finish();
}

int main(void) { @autoreleasepool {
    char map[]="/tmp/t_pblend_map_XXXXXX",user[]="/tmp/t_pblend_user_XXXXXX";
    int fd=mkstemp(map); REQUIRE(fd>=0); close(fd); fd=mkstemp(user); REQUIRE(fd>=0); close(fd);
    setenv("S2A_ADVB_SYNC","1",1);   // ⑧：首遇在提交线程上出高级混合变体（缺省后台出、这一笔先跳过）
    setenv("DM_NVN_SHMAP",map,1); setenv("DM_PSO_USER",user,1); setenv("DM_PSO_ARCHIVE","0",1);
    setenv("DM_NVN_TBDR","0",1); mtl_init(); printf("BACKEND Metal%d\n",g_m3?3:4);
    const op_hdr empty={OP_END,sizeof(op_hdr)}; nvn_be_exec((const uint8_t *)&empty);
    slot_reuse();
    char why[256]; char *msl = gal_color_round_pb_msl(k_frag, "main0", why); REQUIRE(msl);
    NSError *error=nil; MTLCompileOptions *co=[MTLCompileOptions new]; co.mathMode=MTLMathModeRelaxed; co.preserveInvariance=YES;
    id<MTLLibrary> flib=[g_dev newLibraryWithSource:@(msl) options:co error:&error]; if(!flib) fprintf(stderr,"MSL %s\n",error.localizedDescription.UTF8String); REQUIRE(flib);
    id<MTLLibrary> vlib=[g_dev newLibraryWithSource:k_vert options:co error:&error]; REQUIRE(vlib);
    id<MTLLibrary> olib=[g_dev newLibraryWithSource:k_old options:co error:&error]; REQUIRE(olib);
    NvProg *program=[NvProg new]; program->sh[0]=shader(vlib,@"triangle",0); program->sh[1]=shader(flib,@"main0",1);
    { NvShader *f=program->sh[1];
      CHECK(f->fn.functionConstantsDictionary.count==0 && fs_pb_avail(f)==3, "⑦ 照生产加载：特化后的函数常量表 %lu 项（Metal 读不出，应 0）、认出的开关 %#x（两个浮点输出，应 0x3）",
            (unsigned long)f->fn.functionConstantsDictionary.count, fs_pb_avail(f)); }
    NvShader *writer=shader(olib,@"old_main",1); writer->rf.color_mask=1; strlcpy(writer->key,"eeeeeeeeeeeeeeee_b",sizeof writer->key);   // 写目标值用：不开混合，照原样写源
    prog_t p={.magic=MAGIC('P','R','O','G'),.serial=nvn_new_serial()}; serial_put(p.serial,program);
    uint8_t *memory=NULL; REQUIRE(!posix_memalign((void **)&memory,65536,1<<20)); memset(memory,0,1<<20);
    pool_t *pool=calloc(1,sizeof *pool); REQUIRE(pool); *pool=(pool_t){.magic=MAGIC('P','O','O','L'),
        .flags=NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS|NVN_MEMORY_POOL_FLAGS_GPU_CACHED,.mem=memory,.size=1<<20}; nvn_be_pool_add(memory,1<<20);
    g_src=[g_dev newBufferWithLength:4096 options:MTLResourceStorageModeShared]; REQUIRE(g_src); res_add(g_src);
    tex_t t32; texture(&t32,pool,0,NVN_FORMAT_RGBA32F);
    const float QNAN = NAN;
    float got[8*4];
    // 目标值先由一笔不开混合的绘制写进去（这张贴图由客体内存池支撑，CPU 直接改 Metal 贴图会被宿主按池内容同步盖掉），再画被测的一笔
    #define RUN(dst_, srcs_, npx_, verts_) do { float pre_[8*8] = {0}; for (unsigned x_ = 0; x_ < (npx_); x_++) memcpy(pre_ + 8*x_, (dst_) + 4*x_, 16); \
        g_src_at = 0; nvn_be_sub_begin(); state_reset(); S.prog=&p; rp_flush(); memset(&R.rt,0,sizeof R.rt); \
        R.rt.n=1; R.rt.color[0]=&t32; R.has_rt=1; args_dirty_all(); S.color.blend_en=0; NvShader *keep_=program->sh[1]; program->sh[1]=writer; \
        draw_px(pre_, npx_, 3); program->sh[1]=keep_; setup(); draw_px(srcs_, npx_, verts_); finish(); read4(&t32, got, npx_); } while (0)
    #define setup() blend(NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_SRC_ALPHA, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA, NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ZERO, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA)
    { const float dst[] = {0,0,0,1, 0,0,0,1}, src[] = {QNAN,QNAN,QNAN,0, 0,0,0,0, 1,.5f,.25f,.5f, 0,0,0,0};
      RUN(dst, src, 2, 3);
      const float w0[] = {0,0,0,1}, w1[] = {.5f,.25f,.125f,.5f};
      CHECK(same4(got, w0), "① #674 原状态：(NaN,NaN,NaN,0) 混进 (0,0,0,1) 得 (0,0,0,1)，真结果 (%g,%g,%g,%g)", got[0],got[1],got[2],got[3]);
      CHECK(same4(got+4, w1), "① 正常半透明照常：真结果 (%g,%g,%g,%g)", got[4],got[5],got[6],got[7]); }
    #undef setup
    #define setup() blend(NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA, NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA)
    { const float dst[] = {QNAN,QNAN,QNAN,QNAN}, src[] = {1,2,3,1, 0,0,0,0};
      RUN(dst, src, 1, 3);
      const float w[] = {1,2,3,1};
      CHECK(same4(got, w), "② 目标 NaN、源 alpha 1：目标项 0 × NaN = 0，得源 (1,2,3,1)，真结果 (%g,%g,%g,%g)", got[0],got[1],got[2],got[3]); }
    #undef setup
    #define setup() blend(NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_SRC_ALPHA, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA, NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_SRC_ALPHA, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA)
    { const float dst[] = {0,0,0,0}, src[] = {1,1,1,.5f, 0,0,0,0};
      RUN(dst, src, 1, 6);
      const float w[] = {.75f,.75f,.75f,.375f};   // RGB：1×.5 + 0 = .5 → 1×.5 + .5×.5 = .75；A：.5×.5 + 0 = .25 → .5×.5 + .25×.5 = .375
      CHECK(same4(got, w), "③ 一次绘制两个重叠三角形依次混合：得 (.75,.75,.75,.375)，真结果 (%g,%g,%g,%g)", got[0],got[1],got[2],got[3]); }
    #undef setup
    {   // ⑩ 照 0.7.0 合编的样子拼库：开关行留全局，其余（含混合状态常量）进 namespace n<键>，入口改名
        NSString *m = @(msl), *body = [m substringFromIndex:[m rangeOfString:@"using namespace metal;\n"].location + 23];
        NSMutableString *glob = [NSMutableString stringWithString:@HEAD], *ns = [NSMutableString string];
        for (NSString *l in [body componentsSeparatedByString:@"\n"]) [([l hasPrefix:@"constant bool s2a_pb"] ? glob : ns) appendFormat:@"%@\n", l];
        NSString *src = [NSString stringWithFormat:@"%@namespace nk2253 {\n%@\n}\n", glob,
            [ns stringByReplacingOccurrencesOfString:@"fragment main0_out main0(" withString:@"fragment main0_out main0 [[host_name(\"sk2253_main0\")]](" ]];
        REQUIRE([src containsString:@"namespace nk2253 {"] && [ns containsString:@"constant uint s2a_pbr0_c"]);
        id<MTLLibrary> nlib=[g_dev newLibraryWithSource:src options:co error:&error]; if(!nlib) fprintf(stderr,"MSL %s\n",error.localizedDescription.UTF8String); REQUIRE(nlib);
        id<MTLFunction> raw=[nlib newFunctionWithName:@"sk2253_main0"]; REQUIRE(raw);
        int nsnamed = raw.functionConstantsDictionary[@"nk2253::s2a_pbr0_c"] != nil && raw.functionConstantsDictionary[@"s2a_pbr0_c"] == nil;
        NvShader *nf=shader(nlib,@"sk2253_main0",1); strlcpy(nf->key,"ffffffffffffffff_b",sizeof nf->key);
        static NvShader *keep_nf; keep_nf=nf; (void)keep_nf;   // 活到测完：管线缓存按着色器对象地址作键，放掉后 ⑥ 新建的着色器可能落在同一地址、撞上这里建的管线
        CHECK(nsnamed && fs_pb_avail(nf)==3 && nf->pb_stav==3, "⑩ 合编库：状态常量名带命名空间（%d），开关 %#x、按编号认出的状态常量 %#x（应都 0x3）", nsnamed, fs_pb_avail(nf), nf->pb_stav);
        #define setup() blend(NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA, NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA)
        NvShader *keep=program->sh[1]; program->sh[1]=nf;
        { const float dst[] = {.5f,.5f,.5f,1}, src2[] = {.25f,.5f,.75f,.5f, 0,0,0,0};
          RUN(dst, src2, 1, 3);
          const float w[] = {.5f,.75f,1,1};   // RGB：源 + .5 × (1 − .5)；A：.5 + 1 × .5
          CHECK(same4(got, w), "⑩ 合编库的预乘源 ONE / ONE_MINUS_SRC_ALPHA：得 (.5,.75,1,1)，真结果 (%g,%g,%g,%g)（按名字设时 (0,0,0,0)）", got[0],got[1],got[2],got[3]); }
        program->sh[1]=keep;
        #undef setup
    }
    #define setup() blend(NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_SRC1_ALPHA, NVN_BLEND_FUNC_ONE, NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO)
    { const float dst[] = {.25f,.25f,.25f,.25f}, src[] = {QNAN,QNAN,QNAN,1, 0,0,0,0};
      RUN(dst, src, 1, 3);
      const float w[] = {.25f,.25f,.25f,1};
      CHECK(same4(got, w), "④ 第二源 SRC1_ALPHA = 0 清掉源 NaN：得 (.25,.25,.25,1)，真结果 (%g,%g,%g,%g)", got[0],got[1],got[2],got[3]); }
    #undef setup
    #define setup() do { blend(NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_CONSTANT_COLOR, NVN_BLEND_FUNC_ZERO, NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO); \
        S.blend_color[0]=0; S.blend_color[1]=1; S.blend_color[2]=0; S.blend_color[3]=1; } while (0)
    { const float dst[] = {0,0,0,0}, src[] = {QNAN,2,QNAN,1, 0,0,0,0};
      RUN(dst, src, 1, 3);
      const float w[] = {0,2,0,1};
      CHECK(same4(got, w), "⑤ 混合常量色 (0,1,0,1) 的 CONSTANT_COLOR 只清 R / B：得 (0,2,0,1)，真结果 (%g,%g,%g,%g)", got[0],got[1],got[2],got[3]); }
    #undef setup
    // ⑪ D-94H2：附件 0 第二源混合 + 还有附件 1（RGBA8，不在 #674 的浮点格式里）：Metal 的双源不许多附件、建管线校验直接中止进程。期望手写：
    //   SRC1_COLOR / ZERO（A：ONE / ZERO），源 (1,1,1,1)、输出 1 = (1,0,1,1)，目标 0 → 附件 0 = (255,0,255,255)
    #define DUAL_MRT(tag_) do { g_src_at = 0; nvn_be_sub_begin(); state_reset(); S.prog=&p; rp_flush(); memset(&R.rt,0,sizeof R.rt); \
        R.rt.n=2; R.rt.color[0]=&ta_##tag_; R.rt.color[1]=&tb_##tag_; R.has_rt=1; args_dirty_all(); \
        blend(NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_SRC1_COLOR, NVN_BLEND_FUNC_ZERO, NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO); \
        const float s_[] = {1,1,1,1, 1,0,1,1}; draw_px(s_, 1, 3); finish(); read_u8(&ta_##tag_, px_); } while (0)
    { tex_t ta_a, tb_a; texture(&ta_a,pool,0x10000,NVN_FORMAT_RGBA8); texture(&tb_a,pool,0x20000,NVN_FORMAT_RGBA8); uint8_t px_[4];
      uint64_t sub0 = atomic_load(&g_dual_mrt_sub);
      DUAL_MRT(a);
      CHECK(px_[0]==255 && px_[1]==0 && px_[2]==255 && px_[3]==255 && atomic_load(&g_dual_mrt_sub)==sub0,
            "⑪ 双源 + 两个附件：附件 0 改在片元里混合、不崩，得 (255,0,255,255)、没走兜底换系数（真结果 (%u,%u,%u,%u)，兜底 %llu → %llu）",
            px_[0],px_[1],px_[2],px_[3], (unsigned long long)sub0, (unsigned long long)atomic_load(&g_dual_mrt_sub)); }
    program->sh[1]=shader(olib,@"old_main",1); program->sh[1]->rf.color_mask=1;
    uint64_t fb0 = atomic_load(&g_pb_fallback);
    #define setup() blend(NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA, NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA)
    { const float dst[] = {QNAN,QNAN,QNAN,QNAN}, src[] = {1,2,3,1, 0,0,0,0};
      RUN(dst, src, 1, 3);
      CHECK(isnan(got[0]) && isnan(got[1]) && isnan(got[2]), "⑥ 老库着色器：照旧固定混合（IEEE，目标 NaN 传下来），真结果 (%g,%g,%g,%g)", got[0],got[1],got[2],got[3]);
      CHECK(atomic_load(&g_pb_fallback) == fb0 + 1, "⑥ 退回固定混合记一次（%llu → %llu）", (unsigned long long)fb0, (unsigned long long)atomic_load(&g_pb_fallback)); }
    #undef setup
    // ⑪ 兜底：片元做不了可编程混合（老库，没有开关常量）时第二源系数换成第一源的：不崩、记账；SRC_COLOR × 源 (1,1,1,1) → (255,255,255,255)
    { tex_t ta_b, tb_b; texture(&ta_b,pool,0x30000,NVN_FORMAT_RGBA8); texture(&tb_b,pool,0x40000,NVN_FORMAT_RGBA8); uint8_t px_[4];
      uint64_t sub0 = atomic_load(&g_dual_mrt_sub);
      DUAL_MRT(b);
      CHECK(atomic_load(&g_dual_mrt_sub)==sub0+1 && px_[0]==255 && px_[1]==255 && px_[2]==255 && px_[3]==255,
            "⑪ 老库片元 + 双源 + 两个附件：换第二源系数、不崩，兜底记一次（%llu → %llu），得 (255,255,255,255)（真结果 (%u,%u,%u,%u)）",
            (unsigned long long)sub0, (unsigned long long)atomic_load(&g_dual_mrt_sub), px_[0],px_[1],px_[2],px_[3]); }
    #undef DUAL_MRT
    // ⑧ NVN 高级混合：每种模式一笔，src 非预乘（预乘源的几行另给），dst 预乘；普通因子设成 ONE / ZERO（同 0100DCA0064A6000 的人数页），只有走高级混合才不等于源
    { char fbdir[] = "/tmp/t_pblend_ab_XXXXXX"; REQUIRE(mkdtemp(fbdir)); setenv("DM_MSL_FALLBACK", fbdir, 1);
      { char bp[256]; snprintf(bp, sizeof bp, "%s/dddddddddddddddd_b.metal", fbdir); FILE *bf = fopen(bp, "w"); REQUIRE(bf); fputs(msl, bf); fclose(bf); }
      NvShader *afs = shader(flib, @"main0", 1); strlcpy(afs->key, "dddddddddddddddd_b", sizeof afs->key);
      static const struct { uint32_t m, ov, pre; float s[4], w[4]; const char *name; } k_adv[] = {
        {0x05, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.0f, 0.0f, 0.0f, 0.0f}, "ZERO"},
        {0x06, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.4f, 0.1f, 0.3f, 0.5f}, "SRC"},
        {0x07, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.3f, 0.6f, 0.15f, 0.75f}, "DST"},
        {0x08, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.55f, 0.4f, 0.375f, 0.875f}, "SRC_OVER"},
        {0x09, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.4f, 0.625f, 0.225f, 0.875f}, "DST_OVER"},
        {0x0a, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.3f, 0.075f, 0.225f, 0.375f}, "SRC_IN"},
        {0x0b, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.15f, 0.3f, 0.075f, 0.375f}, "DST_IN"},
        {0x0c, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.1f, 0.025f, 0.075f, 0.125f}, "SRC_OUT"},
        {0x0d, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.15f, 0.3f, 0.075f, 0.375f}, "DST_OUT"},
        {0x0e, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.45f, 0.375f, 0.3f, 0.75f}, "SRC_ATOP"},
        {0x0f, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.25f, 0.325f, 0.15f, 0.5f}, "DST_ATOP"},
        {0x10, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.25f, 0.325f, 0.15f, 0.5f}, "XOR"},
        {0x11, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.7f, 0.7f, 0.45f, 1.25f}, "PLUS"},
        {0x12, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.7f, 0.7f, 0.45f, 1.0f}, "PLUS_CLAMPED"},
        {0x13, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.7f, 0.7f, 0.45f, 1.0f}, "PLUS_CLAMPED_ALPHA"},
        {0x14, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.45f, 0.45f, 0.2f, 1.0f}, "PLUS_DARKER"},
        {0x15, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.37f, 0.385f, 0.195f, 0.875f}, "MULTIPLY"},
        {0x16, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.58f, 0.64f, 0.405f, 0.875f}, "SCREEN"},
        {0x17, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.49f, 0.58f, 0.24f, 0.875f}, "OVERLAY"},
        {0x18, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.4f, 0.4f, 0.225f, 0.875f}, "DARKEN"},
        {0x19, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.55f, 0.625f, 0.375f, 0.875f}, "LIGHTEN"},
        {0x1a, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.625f, 0.7f, 0.3375f, 0.875f}, "COLORDODGE"},
        {0x1b, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.34375f, 0.325f, 0.15f, 0.875f}, "COLORBURN"},
        {0x1c, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.535f, 0.445f, 0.285f, 0.875f}, "HARDLIGHT"},
        {0x1d, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.452302495f, 0.589f, 0.2436f, 0.875f}, "SOFTLIGHT"},
        {0x1e, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.4f, 0.55f, 0.3f, 0.875f}, "DIFFERENCE"},
        {0x1f, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {-0.1f, 0.5f, -0.15f, 0.25f}, "MINUS"},
        {0x20, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.0f, 0.5f, 0.0f, 0.25f}, "MINUS_CLAMPED"},
        {0x21, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.46f, 0.58f, 0.36f, 0.875f}, "EXCLUSION"},
        {0x22, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.3525f, 0.3075f, 0.3525f, 0.75f}, "CONTRAST"},
        {0x23, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.375f, 0.375f, 0.375f, 0.75f}, "INVERT"},
        {0x24, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.33f, 0.315f, 0.255f, 0.75f}, "INVERT_RGB"},
        {0x25, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.5f, 0.5f, 0.5f, 0.875f}, "INVERT_OVG"},
        {0x26, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.625f, 0.7f, 0.45f, 0.875f}, "LINEARDODGE"},
        {0x27, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.325f, 0.325f, 0.15f, 0.875f}, "LINEARBURN"},
        {0x28, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.625f, 0.5125f, 0.24375f, 0.875f}, "VIVIDLIGHT"},
        {0x29, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.625f, 0.4f, 0.3f, 0.875f}, "LINEARLIGHT"},
        {0x2a, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.475f, 0.475f, 0.225f, 0.875f}, "PINLIGHT"},
        {0x2b, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.625f, 0.7f, 0.15f, 0.875f}, "HARDMIX"},
        {0x2c, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.4f, 0.6f, 0.15f, 0.75f}, "RED"},
        {0x2d, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.3f, 0.1f, 0.15f, 0.75f}, "GREEN"},
        {0x2e, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.3f, 0.6f, 0.3f, 0.75f}, "BLUE"},
        {0x2f, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.62125f, 0.47125f, 0.44625f, 0.875f}, "HSL_HUE"},
        {0x30, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.4f, 0.625f, 0.225f, 0.875f}, "HSL_SATURATION"},
        {0x31, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.62125f, 0.47125f, 0.44625f, 0.875f}, "HSL_COLOR"},
        {0x32, 0, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.32875f, 0.55375f, 0.15375f, 0.875f}, "HSL_LUMINOSITY"},
        {0x17, 1, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.56f, 0.62f, 0.31f, 1.0f}, "OVERLAY disjoint"},
        {0x17, 2, 0, {0.8f, 0.2f, 0.6f, 0.5f}, {0.42f, 0.54f, 0.17f, 0.75f}, "OVERLAY conjoint"},
        {0x17, 0, 1, {0.4f, 0.1f, 0.3f, 0.5f}, {0.49f, 0.58f, 0.24f, 0.875f}, "OVERLAY premultiplied src"},
        {0x2f, 0, 1, {0.4f, 0.1f, 0.3f, 0.5f}, {0.62125f, 0.47125f, 0.44625f, 0.875f}, "HSL_HUE premultiplied src"},
        {0x11, 0, 1, {0.4f, 0.1f, 0.3f, 0.5f}, {0.7f, 0.7f, 0.45f, 1.25f}, "PLUS premultiplied src"},
        {0x16, 0, 0, {0.0f, 0.0f, 0.0f, 0.0f}, {0.3f, 0.6f, 0.15f, 0.75f}, "SCREEN transparent black src keeps dst"},
      };
      const float dst[] = {0.3f, 0.6f, 0.15f, 0.75f};
      NvShader *keep_fs = program->sh[1]; program->sh[1] = afs;
      unsigned bad = 0; uint64_t made0 = atomic_load(&g_advb_made);
      for (size_t t = 0; t < sizeof k_adv / sizeof k_adv[0]; t++) {
          const float src[] = {k_adv[t].s[0], k_adv[t].s[1], k_adv[t].s[2], k_adv[t].s[3], 0, 0, 0, 0};
          #define setup() do { blend(NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO, NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO); \
              S.blend[0].adv_mode = k_adv[t].m; S.blend[0].adv_overlap = k_adv[t].ov; S.blend[0].adv_premul = k_adv[t].pre; } while (0)
          RUN(dst, src, 1, 3);
          #undef setup
          int near = 1; for (int c = 0; c < 4; c++) near &= fabsf(got[c] - k_adv[t].w[c]) <= 1e-4f + 1e-4f * fabsf(k_adv[t].w[c]);
          if (!near) bad++;
          CHECK(near, "⑧ 高级混合 %s（模式 %#x 重叠 %u 预乘源 %u）：期望 (%g,%g,%g,%g)，真结果 (%g,%g,%g,%g)", k_adv[t].name, k_adv[t].m, k_adv[t].ov, k_adv[t].pre,
                k_adv[t].w[0], k_adv[t].w[1], k_adv[t].w[2], k_adv[t].w[3], got[0], got[1], got[2], got[3]);
      }
      printf("⑧ 高级混合 %zu 笔，不符 %u 笔\n", sizeof k_adv / sizeof k_adv[0], bad);
      CHECK(atomic_load(&g_advb_made) == made0 + 46, "⑧ 出了 46 个变体（每种模式一个，同一模式不同重叠 / 预乘共用）：%llu", (unsigned long long)(atomic_load(&g_advb_made) - made0));
      { char vp[256]; snprintf(vp, sizeof vp, "%s/dddddddddddddddd_ab17.metal", fbdir);
        NSString *v = [NSString stringWithContentsOfFile:@(vp) encoding:NSUTF8StringEncoding error:nil];
        CHECK(v && [v containsString:@"s2a_adv_f"] && ![v containsString:@"s2a_adv_x4"] && ![v containsString:@"s2a_adv_setlum"] && [v containsString:@"(rgb_c >> 24) == 23u"],
              "⑧ OVERLAY 的变体文件只带它自己的公式（有 s2a_adv_f、没有 X.4 / HSL 的、只认模式 0x17）"); }
      S.blend[0].adv_mode = 0; S.blend[0].adv_overlap = 0; S.blend[0].adv_premul = 0;
      program->sh[1] = keep_fs;
    // ⑨ 出不了变体（兜底目录里没有这个片元的源码）：OVERLAY 也只按普通因子 ONE / ZERO 画 → 源原样，记一次失败
      NvShader *nofs = shader(flib, @"main0", 1); strlcpy(nofs->key, "eeeeeeeeeeeeeeee_b", sizeof nofs->key);
      program->sh[1] = nofs;
      uint64_t f0 = atomic_load(&g_advb_failed);
      const float src9[] = {0.8f, 0.2f, 0.6f, 0.5f, 0, 0, 0, 0};
      #define setup() do { blend(NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO, NVN_BLEND_EQUATION_ADD, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO); \
          S.blend[0].adv_mode = 0x17; } while (0)
      RUN(dst, src9, 1, 3);
      #undef setup
      const float w9[] = {0.8f, 0.2f, 0.6f, 0.5f};
      CHECK(same4(got, w9) && atomic_load(&g_advb_failed) == f0 + 1, "⑨ 出不了变体的片元遇到 OVERLAY：按普通因子画出源 (%g,%g,%g,%g)，失败记账 %llu → %llu",
            got[0], got[1], got[2], got[3], (unsigned long long)f0, (unsigned long long)atomic_load(&g_advb_failed));
      S.blend[0].adv_mode = 0; program->sh[1] = keep_fs;
      [NSFileManager.defaultManager removeItemAtPath:@(fbdir) error:nil]; }
    free(msl); unlink(map); unlink(user);
} printf("%s t_nvn_pblend: %u checks, %u failures\n",failures?"✗":"✓",checks,failures); return failures?1:0; }
