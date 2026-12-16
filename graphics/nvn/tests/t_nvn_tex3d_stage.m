// #674 的 3D 桥接（tex3d_prepare）覆盖每个图形阶段：着色器声明 3D 的贴图槽里绑着 2D 贴图时，绘制前拷一份 3D 副本（一层），
//   tex_fit 把它交给着色器，读到的是这张贴图自己的纹素，不是零贴图。原先只看片元着色器（pr->sh[1]、S.tex[1]），
//   顶点着色器的 3D 槽照旧读 0（一款游戏战斗画面的顶点着色器 6d820d025855ac1f：8 / 9 号槽声明 3D、绑 8x8 RGBA8 2D）。
// 期望按规则手写，不由被测实现推出：2D 贴图第 (x, y) 个纹素 = (x * 16 + y + 1, 0x40 + x, 0x80 + y, 0xff)；
//   ① 顶点阶段 8 号槽：贴图号 3 有 3D 副本（t3、深 1、同格式同宽高），副本逐纹素等于上面的值
//   ② 片元阶段（原有路径）2 号槽：贴图号 4 同样有副本、逐纹素相等
//   ③ 反证：顶点阶段声明 2D 的槽（不是 3D）绑 2D 贴图：贴图号 5 不建副本
//   ⑤ 同一张贴图（贴图号 3）再被别的着色器当 2D 数组读（tex_fit 建类型视图）：3D 副本仍在、tex_fit 仍交出它（#2685：两者原先共用一个槽，
//     换视图就把副本扔了，下一笔 3D 读重建副本、插拷贝断渲染通道，一个地图页每帧约 1800 次）。12-07 在改前的树上加这一项跑过：⑤ 不过
// 旧代码 ① 红（只看片元），② ③ 绿。需要 GPU：真 MTLTexture，副本用独立的拷贝命令读回
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)

static unsigned failures, checks;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL setup %s:%d: %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

enum { W = 8, H = 8 };
static void texel(unsigned x, unsigned y, uint8_t px[4]) { px[0] = (uint8_t)(x * 16 + y + 1); px[1] = (uint8_t)(0x40 + x); px[2] = (uint8_t)(0x80 + y); px[3] = 0xff; }
static id<MTLTexture> make_2d(void) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [g_dev newTextureWithDescriptor:td]; REQUIRE(t);
    uint8_t px[W * H * 4]; for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) texel(x, y, px + (y * W + x) * 4);
    [t replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:W * 4];
    return t;
}
static void reg(int tid, id<MTLTexture> t) {   // 贴图号表的快路径（tex_fast_rid）认得的最小登记：有视图、本代、不是 CPU 写的
    treg_t *r = &g_treg[tid]; r->ok = 1; r->view = (void *)CFBridgingRetain(t); r->view_ser = g_ser_gen; r->view_pkg = 0; r->view_rid = t.gpuResourceID._impl;
}
static NvShader *shader_with(int reg_no, MTLTextureType dtt) {
    NvShader *s = [NvShader new]; s->rf.nb = 1; s->rf.b = calloc(1, sizeof *s->rf.b); REQUIRE(s->rf.b); s->rf.b[0].kind = NVN_RB_TEX; s->rf.b[0].reg = (uint16_t)reg_no; s->rf.b[0].dtt = (uint8_t)dtt; return s;
}

// A cached absence is just as important as a hit. Exercise the cold and hot
// lookups, then change a single stage of the same program, including slot 65.
static void check_preparation(void) {
    NvProg *pr = [NvProg new];
    NvShader *plain = shader_with(0, MTLTextureType2D);
    pr->sh[0] = plain;
    VERIFY(draw_prep(pr) == 0 && plain->fb_tex && draw_prep(pr) == 0, "ordinary 2D binding needs no prepass");
    pr->sh[4] = shader_with(0, MTLTextureType3D);
    NvShader *mixed = [NvShader new];
    mixed->rf.nb = 66;
    mixed->rf.b = calloc(66, sizeof(*mixed->rf.b)); REQUIRE(mixed->rf.b);
    mixed->rf.b[63] = (nvn_rbind){.kind = NVN_RB_TBUFU};
    mixed->rf.b[64] = (nvn_rbind){.kind = NVN_RB_GMEM};
    mixed->rf.b[65] = (nvn_rbind){.kind = NVN_RB_TEXP, .dtt = MTLTextureTypeTextureBuffer, .tbl = 1};
    pr->sh[1] = mixed;
    VERIFY(draw_prep(pr) == (PREP_TEX3D | PREP_TBUF | PREP_POOL_TBUF | PREP_GMEM), "all graphics stages, including the reflection tail");
    pr->sh[4] = nil;
    pr->sh[1] = plain;
    pr->sh[5] = mixed;
    VERIFY(draw_prep(pr) == 0 && shader_prep(pr->sh[5]) == (PREP_TBUF | PREP_POOL_TBUF | PREP_GMEM), "compute and graphics requirements stay separate");
    const struct { nvn_rbind binding; unsigned want; } cases[] = {
        {{.kind = NVN_RB_TEXD, .dtt = MTLTextureTypeTextureBuffer}, PREP_TBUF},
        {{.kind = NVN_RB_TBUF}, PREP_TBUF},
        {{.kind = NVN_RB_TEX, .dtt = MTLTextureType2D, .f1d = 2}, PREP_TBUF},
        {{.kind = NVN_RB_TEX, .dtt = MTLTextureTypeTextureBuffer}, PREP_TBUF},
        {{.kind = NVN_RB_TEX, .dtt = MTLTextureType2D, .f1d = 1, .tbl = 1}, 0},
        {{.kind = NVN_RB_TBUFU, .tbl = 1}, 0},
        {{.kind = NVN_RB_TEXP, .dtt = MTLTextureTypeTextureBuffer, .rw = 1}, 0},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        NvShader *s = shader_with(0, MTLTextureType2D);
        s->rf.b[0] = cases[i].binding;
        VERIFY(shader_prep(s) == cases[i].want, "texture preparation case %u", i);
    }
}
// 副本（私有存储）读回：独立队列拷进共享缓冲，不经被测代码
static int copy_matches(id<MTLTexture> c) {
    id<MTLBuffer> b = [g_dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared]; REQUIRE(b); memset(b.contents, 0xa5, b.length);
    id<MTLCommandQueue> q = [g_dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromTexture:c sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
    const uint8_t *p = b.contents; int bad = 0;
    for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) { uint8_t w[4]; texel(x, y, w); bad += memcmp(p + (y * W + x) * 4, w, 4) != 0; }
    return bad == 0;
}
static id<MTLTexture> alt_of(int tid) { treg_t *r = &g_treg[tid]; return r->t3 ? (__bridge id<MTLTexture>)r->t3 : nil; }

int main(void) {
    @autoreleasepool {
        mtl_init();
        check_preparation();
        g_treg = calloc(8, sizeof *g_treg); g_ntreg = 8;
        id<MTLTexture> t3 = make_2d(), t4 = make_2d(), t5 = make_2d();
        reg(3, t3); reg(4, t4); reg(5, t5);
        S.tex[0][8] = 3; S.tex[1][2] = 4; S.tex[0][1] = 5;
        NvProg *pr = [NvProg new];
        pr->sh[0] = [NvShader new]; pr->sh[0]->rf.nb = 2; pr->sh[0]->rf.b = calloc(2, sizeof *pr->sh[0]->rf.b); REQUIRE(pr->sh[0]->rf.b);   // 反射的绑定表按条数分配（nvn_refl.h）
        pr->sh[0]->rf.b[0].kind = NVN_RB_TEX; pr->sh[0]->rf.b[0].reg = 8; pr->sh[0]->rf.b[0].dtt = (uint8_t)MTLTextureType3D;
        pr->sh[0]->rf.b[1].kind = NVN_RB_TEX; pr->sh[0]->rf.b[1].reg = 1; pr->sh[0]->rf.b[1].dtt = (uint8_t)MTLTextureType2D;
        pr->sh[1] = shader_with(2, MTLTextureType3D);
        nvn_be_sub_begin();
        tex3d_prepare(pr);
        uint64_t fence = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(fence, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
        id<MTLTexture> a = alt_of(3), b = alt_of(4), c = alt_of(5);
        VERIFY(a && a.textureType == MTLTextureType3D && a.depth == 1 && a.width == W && a.height == H && a.pixelFormat == MTLPixelFormatRGBA8Unorm && copy_matches(a),
               "① 顶点阶段 3D 槽（8 号）绑 2D：建了 3D 副本 %s、类型 %lu（期望 7）、深 %lu（期望 1）、逐纹素相等",
               a ? "是" : "否", a ? (unsigned long)a.textureType : 0ul, a ? (unsigned long)a.depth : 0ul);
        VERIFY(b && b.textureType == MTLTextureType3D && b.depth == 1 && copy_matches(b), "② 片元阶段 3D 槽（2 号）绑 2D：建了 3D 副本 %s、逐纹素相等", b ? "是" : "否");
        VERIFY(!c, "③ 反证：顶点阶段声明 2D 的槽绑 2D：不建副本（%s）", c ? "建了" : "没建");
        id<MTLTexture> fit = nil; uint64_t rid = 0;
        os_unfair_lock_lock(&g_rmu); fit = tex_fit(3, t3, MTLTextureType3D, NVN_DPF_FLOAT, &rid); os_unfair_lock_unlock(&g_rmu);
        VERIFY(fit && fit == a && rid == a.gpuResourceID._impl, "④ tex_fit 给顶点阶段的 3D 槽交出这份副本（%s）", fit && fit == a ? "是" : "否");
        id<MTLTexture> arr = nil, fit2 = nil; uint64_t rid2 = 0;
        os_unfair_lock_lock(&g_rmu); arr = tex_fit(3, t3, MTLTextureType2DArray, NVN_DPF_FLOAT, &rid2); fit2 = tex_fit(3, t3, MTLTextureType3D, NVN_DPF_FLOAT, &rid2); os_unfair_lock_unlock(&g_rmu);
        VERIFY(arr && arr.textureType == MTLTextureType2DArray && alt_of(3) == a && fit2 == a,
               "⑤ 同一张贴图再当 2D 数组读（建了视图 %s）：3D 副本仍在 %s、tex_fit 仍交出它 %s", arr ? "是" : "否", alt_of(3) == a ? "是" : "否", fit2 == a ? "是" : "否");
    }
    if (failures) { printf("✗ t_nvn_tex3d_stage：%u / %u 项不过\n", failures, checks); return 1; }
    printf("✓ t_nvn_tex3d_stage：%u 项全过（3D 桥接覆盖顶点与片元阶段）\n", checks);
    return 0;
}
