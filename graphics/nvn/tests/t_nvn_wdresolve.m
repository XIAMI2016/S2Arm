// 直连宽屏：放宽过的多重采样渲染目标解析（Downsample）到游戏同尺寸的单样本贴图（widen_glue.inc wd_widen_resolve_dst，10-30 直连缺陷表 Fit Boxing / 哆啦A梦牧场物语 / 植物大战僵尸：
//   「Downsample case not implemented: 1564x720 2 samples → 1280x720 1 sample」，同几款满屏判据「某列起明显变暗」）。直接包含生产 nvn_mtl.m，真 Metal 设备 + 真宽屏核心。
// 期望手算（与被测实现无关）：屏宽 2346、整套放宽，k = 2346 / 1920，720 高目标放宽宽 = 1280 × k = 1564（同 t_nvn_wdusage）。
//   源 = 1280x720 2 样本 RGBA8 渲染目标，按开遍的生产路径放宽（wd_widen_rts）到 1564，再用测试自己的渲染遍整张清成红 (255, 0, 0, 255)。
//   ① 解析后目标存储宽 1564、高 720（随源放宽）；② 目标 (100, 360)、(1500, 360)（放宽外延里）、(1563, 719) 都 = 红：整张解析了，外延也有内容
//   ③ 反证：源没放宽（宽屏关）时目标不动、仍 1280 宽，解析照旧整张（(100, 360) = 红）——这条改动只在源放宽时起作用
// 窄屏加高的源拷进没加高的贴图（11-02 丝之歌 Duo 外屏重影：主场景每帧整张拷进一张 1024×576 普通贴图，再被全屏叠回场景；拷贝区域只换 x 不换 y，
//   只拷了加高存储上面 576 行 → 叠回去的那份放大约 Ky 倍、上下错开）。期望手算：屏 1920×1318，1080 高额外行 2·round(540·(16/9 ÷ 1920/1318 − 1)) = 238，
//   576 高 → 576 + 2·round(576 × 238 / 1080 / 2) = 702。源存储 [0, 351) 行红、[351, 702) 行绿，整张（游戏坐标 1024×576）拷进 1024×576 的单样本贴图：
//   ④ 同尺寸同矩形拷贝，目的随源加高到 1024×702（同 ⑪ 横向：目的随源放宽；11-05 前只看宽、加高的源不带目的，目的停在 576、按比例压缩拷）；
//   ⑤ 一比一拷：(100, 250) = 红、(100, 330) = 红、(100, 400) = 绿（分界 351）
// 窄屏加高的多重采样目标解析（11-05 哆啦A梦牧场 Duo 标题：两样本 54 加高后解析进 55，55 没登记、上屏居中原尺寸盖在中间，上下条带露出拉满的场景、两条接缝）：
//   屏 1920×1318，720 高 → 720 + 2·round(720 × 238 / 1080 / 2) = 720 + 2·79 = 878。源 1280x720 两样本随开遍加高到 1280x878、整张清红：
//   ⑭ 解析后目标存储 1280x878（随源加高；改前停在 720）；(100, 870) = 红（加高出的下沿也有内容）
// 窄屏加高目标上的带剪刀清屏（审计 P1-79：原先只换算 x）：同 ④ 的 1024x576 → 702 加高目标，游戏坐标 [288, 576) 行按核心高 ÷ 游戏高换算：
//   ⑧ 288 × 702 / 576 = 351、576 × 702 / 576 = 702（起点向下、终点向上取整，整除无余数）；没加高的目标（另建一张没用过的 1024x576 普通贴图）原样 [288, 576)
// 放宽目标第 1 级的贴图区域清除（11-02 马力欧派对泛光 mip 链：每级按游戏尺寸清、按游戏视口画，放宽出来的右侧条带一直是旧显存，合成时采成彩色方块）：
//   1280x720 两级的渲染目标放宽到 1564，存储第 1 级 782x360；游戏清第 1 级整张 640x360：⑨ 存储第 1 级 (780, 100) 也被清成绿（改前只清到 640 列，仍是红）；
//   ⑩ 第 1 级带剪刀的 x [320, 640) 按第 0 级换算：640 · 1564 / 1280 = 782、1280 · 1564 / 1280 = 1564，各除 2 → [391, 782)
// 贴图区域清除报核心（11-02 马里奥和索尼克东京2020 局内左侧 9% 黑：半尺寸特效层每帧用贴图清除清成 (0, 0, 0, 1)，没报核心，首笔粒子按「两侧无内容」把 [0, 88) 清成 0，
//   合成时场景乘它的 alpha 变黑）：⑫ 同一帧两张 800x450 → 977 放宽目标，首笔半透明子视口；整宽贴图清除过的不交两侧条带、没清过的照旧交（手算：条带 = (977 − 800) / 2 = 88 起）；
//   ⑫' 清除早于存储放宽：放宽时按同一清除把新存储整张清满（右条带 970 列也是清除值，不是零），第一笔不交条带
// 贴图清除是 GPU 写（11-02 马里奥索尼克选手名单页：特效层本帧只被清、没画，合回场景那笔被当成 CPU 供的 16:9 图起原比例页、两侧 [0, 178) 清黑）：
//   ⑬ 放宽目标上铺满画布采样一张没放宽的 1600x900 贴图——没清过的对照起原比例页（画法 4），贴图清除过的不起
// 缩放解析（11-02 数码宝贝物语 时空异客：「Downsample case not implemented: 2346x1080 4 samples → 1564x720 1 samples」，关满屏时是 1920x1080 → 1280x720，同样尺寸不同）：
//   游戏把掌机 1280x720 画在 1920x1080 多重采样目标的一角，解析的是那一角（Mac 快测 dg_qt2：按整张缩放时整帧落在左下 2/3、其余黑）：源 x < 960 红、其余绿，第 720 行起蓝（角外）。
//   ⑥ 关满屏：目标 1280x720 取源左上 1280x720：(700, 360) = 红（整张缩放时 700 列取源 1050 列 = 绿）、(1100, 360) = 绿、(1279, 719) = 绿（不是蓝：取的是上面 720 行）
//   ⑦ 开满屏（屏宽 2346）：源放宽到 2346、x < 1173 红；目标随源放宽到 1564，取源左上 1564x720：(900, 360) = 红（整张缩放时 = 绿）、(1300, 360) = 绿、(1563, 719) = 绿
// 同尺寸同矩形的普通拷贝（11-02 马里奥和索尼克东京2020：放宽的 1920x1080 画布每帧拷进没放宽的交换链）：源 1920x1080 渲染目标放宽到 2346、x < 1173 红其余绿（第 720 行起蓝），
//   拷左上 1280x720 到同尺寸普通贴图：⑪ 目的随源放宽到 2346；(900, 360) = 红、(1300, 360) = 绿（源放宽一角 [0, 1564) 原样拷；按各自存储换算成压缩拷贝时 1300 列取源 1588 列外 = 不是绿）
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)

static unsigned failures, checks;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL setup %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

static pool_t *g_pool_t;
static uint32_t g_levels = 1;   // make_tex 建的级数（⑨ 用两级）
static uint32_t g_fmt = NVN_FORMAT_RGBA8;   // make_tex 建的格式（⑯ 目标用 BGRA8）
static size_t g_next;
static void make_tex(tex_t *t, int w, int h, int samples) {
    memset(t, 0, sizeof *t); t->magic = MAGIC('T', 'E', 'X', 0); t->serial = nvn_new_serial();
    t->d = (nvn_texdesc){.target = samples > 1 ? NVN_TEXTURE_TARGET_2D_MULTISAMPLE : NVN_TEXTURE_TARGET_2D, .format = g_fmt, .samples = samples,
                         .width = (uint32_t)w, .height = (uint32_t)h, .depth = 1, .levels = g_levels};
    t->pool = g_pool_t; t->off = g_next; t->mem = g_pool_t->mem + g_next; nvn_tex_layout(&t->d, &t->L); g_next += (t->L.size + 65535) & ~(size_t)65535;
    REQUIRE(g_next <= g_pool_t->size); nvn_be_tex_init(t); REQUIRE(tex_mtl(t));
}
static void clear_red_lv(id<MTLTexture> t, NSUInteger lv);
static void clear_red(id<MTLTexture> t) { clear_red_lv(t, 0); }
static void clear_red_lv(id<MTLTexture> t, NSUInteger lv) {   // the test's own queue and pass: every sample of the (widened) storage's level lv red
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t; rp.colorAttachments[0].level = lv; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
    id<MTLCommandQueue> q = [g_dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
}
static uint32_t px_at_lv(id<MTLTexture> t, NSUInteger lv, NSUInteger x, NSUInteger y);
static uint32_t px_at(id<MTLTexture> t, NSUInteger x, NSUInteger y) { return px_at_lv(t, 0, x, y); }
static uint32_t px_at_lv(id<MTLTexture> t, NSUInteger lv, NSUInteger x, NSUInteger y) {
    id<MTLBuffer> b = [g_dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> q = [g_dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:0 sourceLevel:lv sourceOrigin:MTLOriginMake(x, y, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
    return *(uint32_t *)b.contents;
}
static const uint32_t RED = 255u | 255u << 24;   // RGBA8 little endian: R in the low byte

static id<MTLTexture> resolve(int widen) {   // → the destination's storage after one Downsample of a red source
    static tex_t src, dst;
    make_tex(&src, 1280, 720, 2); make_tex(&dst, 1280, 720, 1);
    nvn_be_sub_begin();
    if (widen) { memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = &src; R.has_rt = 1; wd_widen_rts(); rp_end(); }   // the production path that widens a target as its pass opens
    uint64_t f0 = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f0, 10000000000ull));
    if (widen) REQUIRE(tex_mtl(&src).width == 1564);
    clear_red(tex_mtl(&src));
    nvn_be_sub_begin();
    p_copy_t2t c; memset(&c, 0, sizeof c); c.src = &src; c.dst = &dst; c.flags = DM_COPY_RESOLVE;
    c.sr = (NVNcopyRegion){.width = 1280, .height = 720, .depth = 1}; c.dr = c.sr;
    copy_t2t(&c);
    uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
    return tex_mtl(&dst);
}

static tex_t g_tall_src, g_tall_dst;   // ⑧ reads their clear mapping after ④
static id<MTLTexture> tall_copy(void) {   // → the destination's storage after one plain copy of a tall source (top half red, bottom half green)
    make_tex(&g_tall_src, 1024, 576, 1); make_tex(&g_tall_dst, 1024, 576, 1);
    nvn_be_sub_begin();
    memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = &g_tall_src; R.has_rt = 1; wd_widen_rts(); rp_end();
    uint64_t f0 = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f0, 10000000000ull));
    id<MTLTexture> s = tex_mtl(&g_tall_src); REQUIRE(s.width == 1024 && s.height == 702);
    clear_red(s);
    NSUInteger rows = 702 - 351; id<MTLBuffer> g = [g_dev newBufferWithLength:1024 * 4 * rows options:MTLResourceStorageModeShared];
    for (NSUInteger i = 0; i < 1024 * rows; i++) ((uint32_t *)g.contents)[i] = 255u << 8 | 255u << 24;
    id<MTLCommandQueue> q = [g_dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromBuffer:g sourceOffset:0 sourceBytesPerRow:1024 * 4 sourceBytesPerImage:1024 * 4 * rows sourceSize:MTLSizeMake(1024, rows, 1) toTexture:s destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 351, 0)];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
    nvn_be_sub_begin();
    p_copy_t2t c; memset(&c, 0, sizeof c); c.src = &g_tall_src; c.dst = &g_tall_dst;
    c.sr = (NVNcopyRegion){.width = 1024, .height = 576, .depth = 1}; c.dr = c.sr;
    copy_t2t(&c);
    uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
    return tex_mtl(&g_tall_dst);
}
static const uint32_t GREEN = 255u << 8 | 255u << 24;

static void fill_split(id<MTLTexture> t, float split, float rows) {   // the test's own pass: rows from y = rows down blue; above them left of x = split red, the rest green
    // 这里既给 4 样本的解析源填色，也给单样本的拷贝源填色，二者不能共用一条渲染管线。
    static id<MTLRenderPipelineState> ps;
    static MTLPixelFormat fmt;
    static NSUInteger samples;
    if (!ps || fmt != t.pixelFormat || samples != t.sampleCount) {
        NSError *e = nil; id<MTLLibrary> lib = [g_dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nstruct V { float4 p [[position]]; };\n"
            "vertex V vs(uint id [[vertex_id]]) { float2 uv = float2((id << 1) & 2, id & 2); V o; o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n"
            "fragment float4 fs(V in [[stage_in]], constant float2 &sp [[buffer(0)]]) { return in.p.y >= sp.y ? float4(0, 0, 1, 1) : in.p.x < sp.x ? float4(1, 0, 0, 1) : float4(0, 1, 0, 1); }\n" options:nil error:&e];
        REQUIRE(lib);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new]; pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        fmt = t.pixelFormat; samples = t.sampleCount;
        pd.colorAttachments[0].pixelFormat = fmt; pd.rasterSampleCount = samples; ps = [g_dev newRenderPipelineStateWithDescriptor:pd error:&e]; REQUIRE(ps);
    }
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionDontCare; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandQueue> q = [g_dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
    [en setRenderPipelineState:ps]; float sp[2] = {split, rows}; [en setFragmentBytes:sp length:sizeof sp atIndex:0]; [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [en endEncoding];
    [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
}
static int g_sr_x;   // ⑮：源矩形起点 x（游戏坐标）
static id<MTLTexture> resolve_scaled(int widen) {   // → the destination's storage after one Downsample of a 1920x1080 4-sample split source into a 1280x720 texture
    static tex_t src[3], dst[3]; int k = g_sr_x ? 2 : widen;   // ⑮ 用第三组（不放宽）
    make_tex(&src[k], 1920, 1080, 4); make_tex(&dst[k], 1280, 720, 1);
    nvn_be_sub_begin();
    if (widen) { memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = &src[k]; R.has_rt = 1; wd_widen_rts(); rp_end(); }
    uint64_t f0 = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f0, 10000000000ull));
    id<MTLTexture> s = tex_mtl(&src[k]); REQUIRE(s.width == (widen ? 2346 : 1920));
    fill_split(s, s.width / 2.0f, 720.0f);
    nvn_be_sub_begin();
    p_copy_t2t c; memset(&c, 0, sizeof c); c.src = &src[k]; c.dst = &dst[k]; c.flags = DM_COPY_RESOLVE;
    c.sr = (NVNcopyRegion){.xoffset = g_sr_x, .width = 1920 - g_sr_x, .height = 1080, .depth = 1}; c.dr = (NVNcopyRegion){.width = 1280, .height = 720, .depth = 1};
    copy_t2t(&c);
    uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
    return tex_mtl(&dst[k]);
}

// 延后领取暂存区：同值跳过、无改写不前进，当前块放不下时换块仍交出正确值。
static void widen_slots(void) {
    NvShader *s = [NvShader new];
    s->rf.nb = 68;
    s->rf.b = calloc(68, sizeof *s->rf.b); REQUIRE(s->rf.b);
    for (unsigned i = 0; i < 68; i++) s->rf.b[i].kind = NVN_RB_SAMP;
    s->rf.b[0] = (nvn_rbind){.kind=NVN_RB_CBUF, .reg=0};
    s->rf.b[1].kind = NVN_RB_TEX;
    s->rf.b[63].kind = NVN_RB_TEXU;
    s->rf.b[64].kind = NVN_RB_TEX;
    s->rf.b[66] = (nvn_rbind){.kind=NVN_RB_CBUF, .reg=15};
    wd_index_bindings(s);
    VERIFY(s->wd_indexed && s->wd_tex_slots == ((1ull << 1) | (1ull << 63)) && s->wd_cbuf == 0x8001,
           "画幅采样保留 64 项前缀内的声明，常量槽覆盖前缀之后");
    int skipped = 0;
    g_wd_gpu[4][15] = 123; g_wd_had[4] = 1; g_args_dirty[4] = 0;
    VERIFY(!wd_emit_stage(4, 0, 1, &skipped) && !g_wd_gpu[4][15] && g_args_dirty[4], "阶段停用时撤销上次地址");
    g_args_dirty[4] = 0;
    VERIFY(!wd_emit_stage(4, 0, 1, &skipped) && !g_args_dirty[4] && !skipped, "连续停用不重复重编");
}
static void constant_output(void) {
    g_wd = s2a_widen_init(2346, 1080, S2A_WIDEN_GAME);
    REQUIRE(g_wd == S2A_WIDEN_UI);
    s2a_widen_texture(2, 1568, 720, 1, S2A_WIDEN_USE_RT);
    s2a_widen_targets(2, 0);
    static _Alignas(256) float u[192];
    const float proj[] = {1.3579951f,0,0,0, 0,2.4142136f,0,0, 0,0,-1.0002f,-0.20002f, 0,0,-1,0};
    memcpy(u, proj, sizeof proj);
    s2a_widen_tex tex = {7,1024,1024,1,0};
    s2a_widen_draw_in in = {.vp_w = 1568, .vp_h = 720, .target_scale = 1, .flags = S2A_WIDEN_DRAW_COLOR, .tex = &tex, .ntex = 1};
    in.shader[0] = s2a_widen_shader(0, "0:0,1,2,3", 0);
    s2a_widen_draw_out out;
    nvn_be_sub_begin();
    g_wd_bound[0] = 1; g_wd_viewm[0] = 0;
    g_wd_b[0][0].ptr = (uintptr_t)u; g_wd_b[0][0].len = sizeof u;
    s2a_widen_cbuf_bind(0, 0, u, sizeof u);
    s2a_widen_emit_info info;
    memset(&info, 0xff, sizeof info);
    REQUIRE(s2a_widen_draw_info(&in, &out, &info) == S2A_WIDEN_HOR);
    VERIFY(!(info.no_hit[0] & 1) && info.gen == s2a_widen_state_gen() && info.frag_scale_y == s2a_widen_frag_scale_y(),
           "⑲ 有投影的槽仍需出数，画法、片元倍率和状态版本来自同一笔");
    __unsafe_unretained id<MTLBuffer> buf;
    size_t pad = arena_alloc_u(256, &buf); memset(g_cur_arena->cpu + pad, 0x5a, 256);
    size_t head = g_cur_arena->used; uint64_t first = g_cur_arena->gpu + head;
    int skipped = 0;
    memset(g_wd_scr, 0xa5, sizeof u);
    REQUIRE(wd_emit_stage(0, 1, 0, &skipped));
    float *p = (float *)(g_cur_arena->cpu + head);
    VERIFY(g_wd_gpu[0][0] == first && fabsf(p[0] - proj[0] * 1920 / 2346) < 1e-5f && !memcmp(p + 1, u + 1, sizeof u - 4) &&
           u[0] == proj[0] && g_cur_arena->used == head + sizeof u && g_cur_arena->cpu[pad + 255] == 0x5a,
           "⑲ 改写的投影直接绑定至预期地址，原常量和前一笔保持不变");
    VERIFY(g_wd_scr[0] == 0xa5 && g_wd_scr[sizeof u - 1] == 0xa5, "⑲ 块尾有空间时不经过二次拷贝");
    head = g_cur_arena->used; uint64_t seg = g_arena_seg;
    REQUIRE(wd_emit_stage(0, 2, 0, &skipped));   // 强制再算，但字节相同
    VERIFY(g_wd_gpu[0][0] == first && g_cur_arena->used == head && g_arena_seg == seg,
           "⑲ 同值复用原地址，不消耗暂存区或切段预算");
    u[100] = 42;
    s2a_widen_cbuf_bind(0, 0, u, sizeof u);
    s2a_widen_draw(&in, &out);
    NvArena *prev = g_cur_arena;
    REQUIRE(prev->len >= head + 256);
    prev->used = prev->len - 256;
    memset(prev->cpu + prev->used, 0x67, 256);
    REQUIRE(wd_emit_stage(0, 3, 0, &skipped));
    float *next = (float *)g_wd_last[0][0].data;
    VERIFY(prev != g_cur_arena && g_wd_gpu[0][0] == g_cur_arena->gpu && p[100] == 0 && next[100] == 42 &&
           next[0] == p[0] && prev->cpu[prev->used] == 0x67 && !skipped, "⑲ 旧块放不下时换块，原块尾不写，前一笔可继续读");
    memset(u, 0, sizeof u);
    s2a_widen_cbuf_bind(0, 0, u, sizeof u);
    s2a_widen_draw_info(&in, &out, &info);
    VERIFY((info.no_hit[0] & 1) && !(info.no_hit[1] & 1) && info.gen == s2a_widen_state_gen(), "⑲ 只排除这一阶段已证明无命中的槽");
    head = g_cur_arena->used; seg = g_arena_seg;
    int64_t old_gen = g_wd_last[0][0].gen;
    g_args_dirty[0] = 0;
    VERIFY(!wd_emit_slots(0, info.gen, ~info.no_hit[0], &skipped) && g_args_dirty[0] && !g_wd_gpu[0][0] &&
           !g_wd_had[0] && g_wd_last[0][0].gen == old_gen, "⑲ 只清掉上笔地址，不进出数入口，不覆盖上次实际出数的版本");
    g_args_dirty[0] = 0;
    VERIFY(!wd_emit_slots(0, info.gen, ~info.no_hit[0], &skipped) && !g_args_dirty[0], "⑲ 连续空地址不重编参数表");
    VERIFY(!wd_emit_stage(0, 4, 0, &skipped) && !g_wd_gpu[0][0] && g_cur_arena->used == head && g_arena_seg == seg,
           "⑲ 这笔不需改写时不消耗暂存区");
    uint64_t fence = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(fence, 10000000000ull));
}
// A 2346-pixel surface centered on 1920 has a 213-pixel inset. The split
// is intentionally off center so resampling gives a different answer.
static void horizontal_readback(const tex_t *src) {
    id<MTLTexture> image = tex_mtl(src);
    NVNcopyRegion full = {0, 0, 0, 1920, 1080, 1}, part = {0, 0, 0, 1920, 1079, 1};
    VERIFY(wd_buffer_inset(src, image, 0, 0, 1, &full) == 213, "横向整张读回，左侧跨过 213 列");
    VERIFY(!wd_buffer_inset(src, image, 0, 0, 1, &part), "横向部分读回保留原有的坐标换算");
    fill_split(image, 1365.0f, 1080.0f);
    const unsigned stride = 1920 * 4 + 256;
    REQUIRE(g_next + stride * 1080 <= g_pool_t->size);
    uint8_t *out = g_pool_t->mem + g_next;
    g_next += (stride * 1080 + 65535) & ~(size_t)65535;
    memset(out, 0xcc, stride * 1080);
    p_copy_b2t c = {0}; c.tex = src; c.r = full; c.row_stride = stride; c.src = (uintptr_t)out;
    nvn_be_sub_begin(); copy_t2b(&c);
    uint64_t fence = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(fence, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
    unsigned errors = 0, beyond = 0;
    for (unsigned y = 0; y < 1080; y++) {
        const uint32_t *row = (const uint32_t *)(out + stride * y);
        for (unsigned x = 0; x < 1920; x++) errors += row[x] != (x < 1152 ? RED : GREEN);
        for (unsigned x = 1920; x < stride / 4; x++) beyond += row[x] != 0xccccccccu;
    }
    VERIFY(!errors && !beyond, "横向逐列读回保留非居中色界，错色 %u，行尾越界 %u", errors, beyond);
}

// Independently check guest-visible coordinates. The source has 702 rows:
// 351 red, then 351 green. A 576-row read must start at physical row 63.
// The transition is between guest rows 287 and 288, even for a subrectangle.
// A partial copy is also a negative control for resampling the entire surface.
static void inset_readback(void) {
    tex_t probe=g_tall_src;
    id<MTLTexture> image=tex_mtl(&g_tall_src);
    NVNcopyRegion area={0,0,0,1024,576,1};
    VERIFY(wd_buffer_inset(&probe,image,0,0,1,&area)==63,"已加高颜色纹理的读回原点");
    VERIFY(!wd_buffer_inset(&probe,image,1,0,1,&area) && !wd_buffer_inset(&probe,image,0,1,1,&area) &&
           !wd_buffer_inset(&probe,image,0,0,2,&area),"非首层及多层读回不改坐标");
    area.yoffset=1;
    VERIFY(!wd_buffer_inset(&probe,image,0,0,1,&area),"越过原范围的读回不移动");
    area.yoffset=0;
    probe.d.samples=4;
    VERIFY(!wd_buffer_inset(&probe,image,0,0,1,&area),"多采样附件不按普通图片处理");
    probe.d.samples=1; probe.serial=nvn_new_serial();
    VERIFY(!wd_buffer_inset(&probe,image,0,0,1,&area),"只有尺寸差但无加高记录的来源不改");
    probe=g_tall_src;probe.d.height=702;
    VERIFY(!wd_buffer_inset(&probe,image,0,0,1,&area),"无新增行时原点不动");
    const unsigned stride=1024*4+256;
    uint8_t *out=g_pool_t->mem+g_next;
    REQUIRE(g_next+stride*576<=g_pool_t->size);
    g_next+=((stride*576+65535)&~(size_t)65535);
    for (int mode=0;mode<2;mode++) {
        p_copy_b2t c={0}; c.tex=&g_tall_src; c.src=(uintptr_t)out;
        c.r=mode?(NVNcopyRegion){17,286,0,64,4,1}:(NVNcopyRegion){0,0,0,1024,576,1};
        c.row_stride=stride;
        memset(out,0xcc,stride*c.r.height);
        nvn_be_sub_begin();copy_t2b(&c);
        uint64_t f=nvn_be_sub_commit();REQUIRE(nvn_be_wait(f,10000000000ull)); REQUIRE(!mtl_last_commit_error());
        unsigned errors=0, beyond=0;
        for (int row=0;row<c.r.height;++row) {
            uint32_t *p=(uint32_t *)(out+row*stride);
            for (int x=0;x<c.r.width;++x) errors+=p[x]!=(row+c.r.yoffset<288?RED:GREEN);
            for (unsigned x=(unsigned)c.r.width;x<stride/4;++x) beyond+=p[x]!=0xccccccccu;
        }
        VERIFY(!errors,"原比例读回 %s，中央色界不符像素 %u",mode?"子矩形":"整图",errors);
        VERIFY(!beyond,"原比例读回，行尾改变 %u",beyond);
    }
}
int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0); alarm(60);
        mtl_init(); printf("DEVICE %s backend=Metal%d\n", g_dev.name.UTF8String, g_m3 ? 3 : 4);
        uint8_t *memory = NULL; size_t sz = 256 << 20; REQUIRE(!posix_memalign((void **)&memory, 65536, sz)); memset(memory, 0, sz);
        g_pool_t = calloc(1, sizeof *g_pool_t); REQUIRE(g_pool_t);
        *g_pool_t = (pool_t){.magic = MAGIC('P', 'O', 'O', 'L'), .flags = NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_GPU_CACHED, .mem = memory, .size = sz};
        nvn_be_pool_add(memory, sz);

        id<MTLTexture> d0 = resolve(0);   // ③ first: the widen core is still off
        VERIFY(d0.width == 1280 && px_at(d0, 100, 360) == RED, "③ 反证：源没放宽 → 目标仍 %lu 宽（期望 1280），(100, 360) = %08x（期望 %08x）", (unsigned long)d0.width, px_at(d0, 100, 360), RED);

        id<MTLTexture> n0 = resolve_scaled(0);
        { uint32_t a = px_at(n0, 700, 360), b = px_at(n0, 1100, 360), e = px_at(n0, 1279, 719);
          VERIFY(n0.width == 1280 && a == RED && b == GREEN && e == GREEN, "⑥ 关满屏 1920x1080 4 样本 → 1280x720 取左上一角：宽 %lu（期望 1280），(700, 360) = %08x（期望红 %08x）、(1100, 360) = %08x、(1279, 719) = %08x（期望绿 %08x；整张缩放时 700 列取源 1050 列 = 绿）",
                 (unsigned long)n0.width, a, RED, b, e, GREEN); }

        g_sr_x = 640; id<MTLTexture> n1 = resolve_scaled(0); g_sr_x = 0;
        { uint32_t a = px_at(n1, 100, 360), b = px_at(n1, 400, 360);
          VERIFY(n1.width == 1280 && a == RED && b == GREEN, "⑮ 源矩形从 x 640 起的缩放解析（审计 P1-88）：(100, 360) 取源 740 列 = %08x（期望红）、(400, 360) 取源 1040 列 = %08x（期望绿；原点写死 0 时取源 400 列 = 红）", a, b); }
        g_wd = s2a_widen_init(2346, 1080, S2A_WIDEN_FULL); REQUIRE(g_wd == S2A_WIDEN_ALL);
        id<MTLTexture> w0 = resolve_scaled(1);
        { uint32_t a = w0.width > 1563 ? px_at(w0, 900, 360) : 0, b = w0.width > 1563 ? px_at(w0, 1300, 360) : 0, e = w0.width > 1563 ? px_at(w0, 1563, 719) : 0;
          VERIFY(w0.width == 1564 && a == RED && b == GREEN && e == GREEN, "⑦ 开满屏取左上一角：目标宽 %lu（期望随源放宽到 1564），(900, 360) = %08x（期望红）、(1300, 360) = %08x、(1563, 719) = %08x（期望绿：分界 1173）",
                 (unsigned long)w0.width, a, b, e); }
        {   // ⑪ 同尺寸同矩形的普通拷贝：目的随源放宽
            static tex_t cs, cd; make_tex(&cs, 1920, 1080, 1); make_tex(&cd, 1920, 1080, 1);
            nvn_be_sub_begin(); memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = &cs; R.has_rt = 1; wd_widen_rts(); rp_end();
            uint64_t f0 = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f0, 10000000000ull));
            id<MTLTexture> s = tex_mtl(&cs); REQUIRE(s.width == 2346); fill_split(s, s.width / 2.0f, 720.0f);
            nvn_be_sub_begin();
            p_copy_t2t c; memset(&c, 0, sizeof c); c.src = &cs; c.dst = &cd; c.sr = (NVNcopyRegion){.width = 1280, .height = 720, .depth = 1}; c.dr = c.sr;
            copy_t2t(&c);
            uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
            id<MTLTexture> t = tex_mtl(&cd); uint32_t a = t.width > 1300 ? px_at(t, 900, 360) : 0, b = t.width > 1300 ? px_at(t, 1300, 360) : 0;
            VERIFY(t.width == 2346 && a == RED && b == GREEN, "⑪ 同尺寸同矩形拷贝：目的存储宽 %lu（期望随源放宽到 2346），(900, 360) = %08x（期望红）、(1300, 360) = %08x（期望绿）", (unsigned long)t.width, a, b);
            horizontal_readback(&cs);
        }
        id<MTLTexture> d = resolve(1);
        VERIFY(d.width == 1564 && d.height == 720, "① 源放宽到 1564：解析后目标存储 %lux%lu（期望 1564x720）", (unsigned long)d.width, (unsigned long)d.height);
        static const unsigned P[3][2] = {{100, 360}, {1500, 360}, {1563, 719}};
        for (int i = 0; i < 3; i++) {
            uint32_t got = d.width > P[i][0] && d.height > P[i][1] ? px_at(d, P[i][0], P[i][1]) : 0;
            VERIFY(got == RED, "② 目标 (%u, %u) = %08x（期望 %08x：整张解析了%s）", P[i][0], P[i][1], got, RED, P[i][0] >= 1280 ? "，放宽外延也有内容" : "");
        }

        {   // ⑨ ⑩ 放宽目标第 1 级的清除
            static tex_t m; g_levels = 2; make_tex(&m, 1280, 720, 1); g_levels = 1;
            nvn_be_sub_begin();
            memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = &m; R.has_rt = 1; wd_widen_rts(); rp_end();
            uint64_t f0 = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f0, 10000000000ull));
            id<MTLTexture> mt = tex_mtl(&m); REQUIRE(mt.width == 1564 && mt.mipmapLevelCount >= 2);
            clear_red_lv(mt, 1);
            nvn_be_sub_begin();
            p_clear_tex c; memset(&c, 0, sizeof c); c.tex = &m; c.has_view = 1; c.view.set_levels = 1; c.view.base_level = 1; c.view.nlevels = 1;
            c.r = (NVNcopyRegion){.width = 640, .height = 360, .depth = 1}; c.mask = 0xf; c.c.f[1] = 1; c.c.f[3] = 1;
            clear_tex(&c);
            uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
            mt = tex_mtl(&m); uint32_t a = px_at_lv(mt, 1, 100, 100), b = px_at_lv(mt, 1, 780, 100);
            VERIFY(a == GREEN && b == GREEN, "⑨ 清放宽目标第 1 级整张（游戏 640x360）：存储第 1 级 (100, 100) = %08x、(780, 100) = %08x（期望都是 %08x 绿；改前 780 列仍红）", a, b, GREEN);
            long x0 = 320, x1 = 640; wd_clear_x(&m, 1, &x0, &x1);
            VERIFY(x0 == 391 && x1 == 782, "⑩ 第 1 级 x [320, 640) → [%ld, %ld)（期望 [391, 782)）", x0, x1);
        }
        {   // ⑫ 贴图整宽清除算「两侧本帧有内容」：清过的目标第一笔（半透明、子视口）不交两侧条带；没清过的对照照旧交
            static tex_t q[3]; int sides[3];
            for (int i = 0; i < 3; i++) {   // 0 没清过；1 放宽后整宽清；2 放宽前整宽清（放宽时再清一遍新存储）
                make_tex(&q[i], 800, 450, 1);
                p_clear_tex c; memset(&c, 0, sizeof c); c.tex = &q[i]; c.r = (NVNcopyRegion){.width = 800, .height = 450, .depth = 1}; c.mask = 0xf; c.c.f[3] = 1;
                nvn_be_sub_begin(); if (i == 2) clear_tex(&c);
                memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = &q[i]; R.has_rt = 1; wd_widen_rts(); rp_end();
                if (i == 1) clear_tex(&c);
                uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(tex_mtl(&q[i]).width == 977);
                s2a_widen_targets((uint32_t)q[i].serial, 0); REQUIRE(s2a_widen_viewport(0, 560, 315, 1.0f));
                s2a_widen_draw_in in; memset(&in, 0, sizeof in); in.vp_w = 560; in.vp_h = 315; in.target_scale = 1; in.flags = S2A_WIDEN_DRAW_COLOR | S2A_WIDEN_DRAW_WRITES;
                s2a_widen_draw_out out; memset(&out, 0, sizeof out); s2a_widen_draw(&in, &out); sides[i] = (out.flags & S2A_WIDEN_OUT_PAGE_SIDES) != 0;
            }
            VERIFY(sides[0] && !sides[1], "⑫ 800x450 放宽目标本帧第一笔（半透明、视口 560x315）：没清过的交两侧条带 %d（期望 1，对照）、贴图整宽清过的 %d（期望 0；改前 1，左 88 列被清成 0）", sides[0], sides[1]);
            uint32_t l2 = px_at(tex_mtl(&q[2]), 10, 100), r2 = px_at(tex_mtl(&q[2]), 970, 100);
            VERIFY(!sides[2] && l2 == 0xff000000u && r2 == 0xff000000u, "⑫' 存储放宽前整宽清成 (0,0,0,1)：放宽后 (10, 100) = %08x、(970, 100) = %08x（期望都是 ff000000：放宽时按同一清除再清满；只拷旧存储时 970 列 = 0），第一笔交两侧条带 %d（期望 0）", l2, r2, sides[2]);
        }
        {   // ⑬ 只被贴图清除过、没放宽的 1600x900 贴图不是 CPU 供图：放宽目标上铺满画布采样它的那笔不起原比例页；没清过的对照照旧起页
            static tex_t tg[2], src[2]; int mode[2];   // 各用各的目标：同一目标上前一笔起了页，后一笔沿用（PageActive）
            for (int i = 0; i < 2; i++) {
                make_tex(&tg[i], 1600, 900, 1);
                nvn_be_sub_begin(); memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = &tg[i]; R.has_rt = 1; wd_widen_rts(); rp_end();
                uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(tex_mtl(&tg[i]).width == 1955);
                make_tex(&src[i], 1600, 900, 1);
                if (i) { p_clear_tex c; memset(&c, 0, sizeof c); c.tex = &src[i]; c.r = (NVNcopyRegion){.width = 1600, .height = 900, .depth = 1}; c.mask = 0xf; c.c.f[3] = 1;
                         nvn_be_sub_begin(); clear_tex(&c); f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(tex_mtl(&src[i]).width == 1600); }
                s2a_widen_targets((uint32_t)tg[i].serial, 0); REQUIRE(s2a_widen_viewport(0, 1600, 900, 1.0f));
                s2a_widen_tex tx = {(uint32_t)src[i].serial, 1600, 900, 1.0f, 0};
                s2a_widen_draw_in in; memset(&in, 0, sizeof in); in.vp_w = 1600; in.vp_h = 900; in.target_scale = 1; in.flags = S2A_WIDEN_DRAW_COLOR | S2A_WIDEN_DRAW_WRITES; in.tex = &tx; in.ntex = 1;
                s2a_widen_draw_out out; memset(&out, 0, sizeof out); mode[i] = s2a_widen_draw(&in, &out);
            }
            VERIFY(mode[0] == S2A_WIDEN_PAGE && mode[1] != S2A_WIDEN_PAGE, "⑬ 放宽目标上铺满画布采样没放宽的 1600x900 贴图：没清过的画法 %d（期望 %d 原比例页，对照）、贴图清除过的 %d（期望不是 %d；改前也起页、两侧清黑）", mode[0], S2A_WIDEN_PAGE, mode[1], S2A_WIDEN_PAGE);
        }
        g_wd = s2a_widen_init(1920, 1318, S2A_WIDEN_FULL); REQUIRE(g_wd == S2A_WIDEN_ALL);
        id<MTLTexture> t = tall_copy();
        VERIFY(t.width == 1024 && t.height == 702, "④ 窄屏加高的源（1024x702）整张拷进同尺寸普通贴图：目的存储 %lux%lu（期望随源加高到 1024x702）", (unsigned long)t.width, (unsigned long)t.height);
        uint32_t a = px_at(t, 100, 250), b = t.height > 330 ? px_at(t, 100, 330) : 0, b2 = t.height > 400 ? px_at(t, 100, 400) : 0;
        VERIFY(a == RED && b == RED && b2 == GREEN, "⑤ 一比一拷：(100, 250) = %08x、(100, 330) = %08x（期望都是 %08x 红）、(100, 400) = %08x（期望 %08x 绿：分界 351）", a, b, RED, b2, GREEN);
        {   // ⑭ 窄屏加高的两样本目标解析进同尺寸单样本贴图
            static tex_t ts, td; make_tex(&ts, 1280, 720, 2); make_tex(&td, 1280, 720, 1);
            nvn_be_sub_begin(); memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = &ts; R.has_rt = 1; wd_widen_rts(); rp_end();
            uint64_t f0 = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f0, 10000000000ull));
            REQUIRE(tex_mtl(&ts).width == 1280 && tex_mtl(&ts).height == 878);   // 前提：源随开遍加高
            clear_red(tex_mtl(&ts));
            nvn_be_sub_begin();
            p_copy_t2t c; memset(&c, 0, sizeof c); c.src = &ts; c.dst = &td; c.flags = DM_COPY_RESOLVE; c.sr = (NVNcopyRegion){.width = 1280, .height = 720, .depth = 1}; c.dr = c.sr;
            copy_t2t(&c);
            uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
            id<MTLTexture> dt = tex_mtl(&td); uint32_t e = dt.height > 870 ? px_at(dt, 100, 870) : 0;
            VERIFY(dt.width == 1280 && dt.height == 878 && e == RED, "⑭ 加高的两样本目标解析：目标存储 %lux%lu（期望随源加高到 1280x878），(100, 870) = %08x（期望 %08x 红）", (unsigned long)dt.width, (unsigned long)dt.height, e, RED);
        }
        { static tex_t plain; make_tex(&plain, 1024, 576, 1);   // 没当过目标、没被拷进过的普通贴图（④ 的目的现在随源加高了，不能再当对照）
          long y0 = 288, y1 = 576; wd_clear_y(&g_tall_src, &y0, &y1); long z0 = 288, z1 = 576; wd_clear_y(&plain, &z0, &z1);
          VERIFY(y0 == 351 && y1 == 702 && z0 == 288 && z1 == 576, "⑧ 带剪刀清屏的行按加高换算：加高目标 [288, 576) → [%ld, %ld)（期望 [351, 702)）、没加高的 → [%ld, %ld)（期望原样）", y0, y1, z0, z1); }
        {   // ⑯ 单样本 RGBA8 → 同尺寸单样本 BGRA8 的 Downsample（#751：游戏最后一遍把 1280x720 RGBA8 画面「解析」进上屏用的 BGRA8 贴图；改前报未实现、整步跳过，黑屏有声）
            //   期望手算：源整张红 (255, 0, 0, 255)；目标按 BGRA 字节序存，小端读一个像素 = B | G << 8 | R << 16 | A << 24 = ffff0000（改前目标没被写，读 0）
            static tex_t s1, d1; g_fmt = NVN_FORMAT_RGBA8; make_tex(&s1, 1280, 720, 1); g_fmt = NVN_FORMAT_BGRA8; make_tex(&d1, 1280, 720, 1); g_fmt = NVN_FORMAT_RGBA8;
            REQUIRE(tex_mtl(&s1).pixelFormat == MTLPixelFormatRGBA8Unorm && tex_mtl(&d1).pixelFormat == MTLPixelFormatBGRA8Unorm);   // 前提：就是 #751 日志里的 70 → 80
            //   上一句是两张贴图的首次使用：初始内容（按池存储填，这里全 0）由后端排进下一次提交。编码线程开着（11-16 1c1c20d0a 起 Mac 缺省开）时它延后到
            //   编码线程上做，下面 clear_red 用的是测试自己的队列、不在这条时间线上，先清的红会被随后的初始填充盖回 0（读出 00000000，看着像 #751 回归）。
            //   先空提交一次等它跑完，再从外部写源图；游戏的写入都经后端、排在同一条时间线上，不会这样
            { nvn_be_sub_begin(); uint64_t f0 = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f0, 10000000000ull)); }
            clear_red(tex_mtl(&s1));
            nvn_be_sub_begin();
            p_copy_t2t c; memset(&c, 0, sizeof c); c.src = &s1; c.dst = &d1; c.flags = DM_COPY_RESOLVE; c.sr = (NVNcopyRegion){.width = 1280, .height = 720, .depth = 1}; c.dr = c.sr;
            copy_t2t(&c);
            uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
            uint32_t a = px_at(tex_mtl(&d1), 0, 0), b = px_at(tex_mtl(&d1), 1279, 719);
            VERIFY(a == 0xffff0000u && b == 0xffff0000u, "⑯ 单样本 RGBA8 → BGRA8 同尺寸 Downsample：(0, 0) = %08x、(1279, 719) = %08x（期望都是 ffff0000：BGRA 存的红；改前 0，整步跳过）", a, b);
        }
        {   // ⑯b 同 ⑯ 的同尺寸转格式 Downsample，但源图的红经后端写（设目标 + 清色两条命令走 nvn_be_exec，同游戏的写入），同一次提交里紧接着 Downsample，
            //   不加空提交：两张贴图的首次使用（初始内容填充）、清色、Downsample 全在后端一条时间线上，编码线程开 / 关都得是红（#751 的生产路径；⑯ 那次读 0 只因测试用自己的队列清色）。
            //   期望手算同 ⑯：源整张红 (1, 0, 0, 1)，目标 BGRA 小端读一个像素 = ffff0000
            static tex_t s2, d2; g_fmt = NVN_FORMAT_RGBA8; make_tex(&s2, 1280, 720, 1); g_fmt = NVN_FORMAT_BGRA8; make_tex(&d2, 1280, 720, 1); g_fmt = NVN_FORMAT_RGBA8;
            p_set_rt rt; memset(&rt, 0, sizeof rt); rt.n = 1; rt.color[0] = &s2;
            static uint8_t ops[1024]; size_t on = 0; uint32_t rn = (uint32_t)set_rt_size(&rt); REQUIRE(rn + 3 * sizeof(op_hdr) + sizeof(p_clear_color) <= sizeof ops);
            { op_hdr h = {OP_SET_RT, (uint32_t)(sizeof h + rn)}; memcpy(ops + on, &h, sizeof h); on += sizeof h; set_rt_put(ops + on, &rt); on += rn; }
            { const p_clear_color cc = {.index = 0, .mask = 0xf, .rgba = {1, 0, 0, 1}}; op_hdr h = {OP_CLEAR_COLOR, (uint32_t)(sizeof h + sizeof cc)}; memcpy(ops + on, &h, sizeof h); on += sizeof h; memcpy(ops + on, &cc, sizeof cc); on += sizeof cc; }
            { op_hdr h = {OP_END, sizeof h}; memcpy(ops + on, &h, sizeof h); on += sizeof h; }
            nvn_be_sub_begin();
            nvn_be_exec(ops); rp_end();
            p_copy_t2t c; memset(&c, 0, sizeof c); c.src = &s2; c.dst = &d2; c.flags = DM_COPY_RESOLVE; c.sr = (NVNcopyRegion){.width = 1280, .height = 720, .depth = 1}; c.dr = c.sr;
            copy_t2t(&c);
            uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
            REQUIRE(tex_mtl(&s2).pixelFormat == MTLPixelFormatRGBA8Unorm && tex_mtl(&d2).pixelFormat == MTLPixelFormatBGRA8Unorm);
            uint32_t a = px_at(tex_mtl(&d2), 0, 0), b = px_at(tex_mtl(&d2), 1279, 719);
            VERIFY(a == 0xffff0000u && b == 0xffff0000u, "⑯b 源图经后端清红、同一次提交里同尺寸 RGBA8 → BGRA8 Downsample（编码线程%s）：(0, 0) = %08x、(1279, 719) = %08x（期望都是 ffff0000）", rec_on() ? "开" : "关", a, b);
        }
        {   // ⑰ 窄屏加高下（k = 1、ky > 1，如 16:10）：片元采样与加高渲染目标共享存储（g_alias）的另一个未登记序号时，
            //   按存储加高补登记成渲染目标（widen_glue.inc wd_draw_），不得当成 CPU 供图起 16:9 原比例页并上下清黑（0100A3501946E000 实局黑条成因）
            static tex_t rt_src, alias_src, dst;
            make_tex(&rt_src, 1280, 720, 1); make_tex(&dst, 1280, 720, 1);
            nvn_be_sub_begin(); memset(&R.rt, 0, sizeof R.rt); R.rt.n = 2; R.rt.color[0] = &rt_src; R.rt.color[1] = &dst; R.has_rt = 1; wd_widen_rts(); rp_end();
            uint64_t f0 = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f0, 10000000000ull));
            REQUIRE(tex_mtl(&rt_src).width == 1280 && tex_mtl(&rt_src).height == 878);
            REQUIRE(tex_mtl(&dst).width == 1280 && tex_mtl(&dst).height == 878);
            alias_src = rt_src; alias_src.serial = nvn_new_serial();
            nvn_be_tex_init(&alias_src); REQUIRE(tex_mtl(&alias_src) == tex_mtl(&rt_src));
            nvn_be_reg_tex(1, &alias_src, NULL);
            memset(&S, 0, sizeof S); S.tex[1][0] = 1; S.has_vp = 1; S.vp[0][2] = 1280; S.vp[0][3] = 720; S.chmask.mask = 0xf;
            memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = &dst; R.has_rt = 1;
            NvShader *fs = [NvShader new]; fs->rf.nb = 1; fs->rf.b = calloc(1, sizeof *fs->rf.b); REQUIRE(fs->rf.b);
            fs->rf.b[0] = (nvn_rbind){.kind = NVN_RB_TEX, .reg = 0}; snprintf(fs->key, sizeof fs->key, "t_alias_tall");
            NvProg *pr = [NvProg new]; pr->sh[1] = fs;
            uint64_t rereg0 = g_wd_new_by_src[3];
            wd_draw(pr);
            VERIFY(g_wd_mode != S2A_WIDEN_PAGE && !g_wd_row_on && g_wd_new_by_src[3] > rereg0,
                   "⑰ 加高屏采样共享存储的未登记贴图：画法 %d（非原比例页 %d）、上下清黑条 %d（期望 0）、采样补登记 %llu → %llu（改前只比宽、误起原比例页清黑）",
                   g_wd_mode, S2A_WIDEN_PAGE, g_wd_row_on, (unsigned long long)rereg0, (unsigned long long)g_wd_new_by_src[3]);
            S.tex[1][0] = 0; nvn_be_reg_tex(1, NULL, NULL); memset(&R.rt, 0, sizeof R.rt); R.has_rt = 0; memset(&S, 0, sizeof S);
        }
        {   // ⑱ 窄屏加高下（k = 1、ky > 1）：计算派发按加高后 Y 组数写满存储图像时，须同横向补组一样调 s2a_widen_gpu_wrote（widen_glue.inc wd_dispatch）
            static tex_t cs_img;
            make_tex(&cs_img, 800, 450, 1);
            nvn_be_reg_tex(2, &cs_img, NULL);
            memset(&S, 0, sizeof S); S.img[5][0] = 2;
            NvShader *cs = [NvShader new]; cs->rf.nb = 1; cs->rf.b = calloc(1, sizeof *cs->rf.b); REQUIRE(cs->rf.b);
            cs->rf.b[0] = (nvn_rbind){.kind = NVN_RB_IMG, .reg = 0}; snprintf(cs->key, sizeof cs->key, "t_cs_tall");
            uint32_t gx = 100, gy = 57;
            nvn_be_sub_begin();
            wd_dispatch(cs, &gx, &gy, 0);
            rp_end();
            uint64_t f0 = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f0, 10000000000ull));
            REQUIRE(gy > 57 && tex_mtl(&cs_img).width == 800 && tex_mtl(&cs_img).height > 450);
            s2a_widen_targets((uint32_t)cs_img.serial, 0); REQUIRE(s2a_widen_viewport(0, 560, 315, 1.0f));
            s2a_widen_draw_in in; memset(&in, 0, sizeof in); in.vp_w = 560; in.vp_h = 315; in.target_scale = 1; in.flags = S2A_WIDEN_DRAW_COLOR | S2A_WIDEN_DRAW_WRITES;
            s2a_widen_draw_out out; memset(&out, 0, sizeof out); s2a_widen_draw(&in, &out);
            VERIFY((out.flags & S2A_WIDEN_OUT_PAGE_SIDES) == 0,
                   "⑱ 加高屏计算派发扩 Y 组写满存储图像后：首笔子视口交条带标志 %d（期望 0：已调 gpu_wrote 记两侧确定；改前只看横向 nx / width）",
                   (out.flags & S2A_WIDEN_OUT_PAGE_SIDES) != 0);
            S.img[5][0] = 0; nvn_be_reg_tex(2, NULL, NULL); memset(&S, 0, sizeof S);
        }
        {   // 原比例目标走早退，不能继续沿用上一张叠加层的外扩采样或清边请求。
            NvProg *pr = [NvProg new];
            memset(&S, 0, sizeof S); R.has_rt = 0; S.has_vp = 1; S.vp[0][2] = 320; S.vp[0][3] = 240;
            g_wd_c0 = g_wd_d0 = ~0ull;
            g_wd_uvx = 1; g_wd_uvext = 1.25f; g_wd_rs_gpu = 0;
            g_wd_side_on = g_wd_row_on = 1;
            memset(g_wd_had, 0, sizeof g_wd_had);
            g_args_dirty[1] = 0;
            uint64_t core = g_wd_core;
            wd_draw(pr);
            REQUIRE(g_wd_core == core && g_wd_mode == S2A_WIDEN_KEEP);
            VERIFY(g_wd_uvext == 0 && g_args_dirty[1], "⑳ 原比例目标取消前一笔外扩，片元参数必须重建");
            VERIFY(!g_wd_side_on && !g_wd_row_on, "⑳ 原比例目标不清前一笔的条带");
            g_args_dirty[1] = 0;
            wd_draw(pr);
            VERIFY(!g_args_dirty[1], "⑳ 连续两笔原比例绘制不重复重建参数");
        }
        inset_readback(); widen_slots(); constant_output();
        nvn_be_drain();
        printf("%s t_nvn_wdresolve：%u 项，%u 项失败（%s）\n", failures ? "✗" : "✓", checks, failures, g_m3 ? "Metal 3" : "Metal 4");
        return failures != 0;
    }
}
