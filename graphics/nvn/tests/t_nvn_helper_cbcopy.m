// 自带编码器的绘制（细分 ① 捕获 / ④ 主遍、光栅丢弃时只为写存储跑的顶点）绑定参数时要 GPU 拷贝短常量缓冲（cbuf_pad_alloc gpu_src）：
//   拷贝经 blit() 开共用计算编码器，后面的绘制就录到了计算编码器上。0.6.11 玩家崩溃（未捕获 NSInvalidArgumentException，
//   -[AGX…ComputeContext_mtlnext drawIndexedPrimitives… / drawPrimitives…]，编码线程）三种绘制调用各对应下面一例：
//   sx  = 光栅丢弃、非索引（drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:）   sxi = 同上、带索引（drawIndexedPrimitives:indexCount:…:instanceCount:…）
//   tv  = 细分 ① 捕获遍，顶点着色器的常量缓冲要拷   tf = 细分 ④ 主遍，片元的常量缓冲要拷（drawIndexedPrimitives:indexType:…:indirectBuffer:）
//   th = 细分 ② hull 核（自己的计算编码器）   xf = 变换反馈捕获。几何捕获 / 几何核（geo_draw）同一改法，这里没有覆盖
// 夹具同 t_nvn_dispatch_cbcopy：绑定只给 16 字节、反射说读 256 字节（cb_ext）→ 补零副本；gw_put 把那段记成「还有 GPU 写没落地」→ 副本走 GPU 拷贝。
// 期望手写：sx / sxi / tv / xf 顶点把常量缓冲头 16 字节原样写进存储缓冲 → 读回等于写进去的；tf 片元取常量缓冲当颜色（全 1）、th hull 取它当曲面因子（1）→ 8×8 上 28 个白像素（同 t_nvn_tess_dom ⑦）。每例各在子进程里跑，编码线程关 / 开两路
// 负对照：改前代码，编码线程开的 sx / sxi / tv / tf / xf 进程崩（上面那种异常）
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)
#include <sys/wait.h>
enum { POOL = 65536, CB = 4096, OUT = 8192, IX = 16384 };
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL setup %s:%d: %s\n", __FILE__, __LINE__, #c); exit(3); } } while (0)
static NSString *const source = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct Cb { float4 v[16]; };\n"
"struct AV { constant Cb *cb [[id(0)]]; device float4 *out [[id(1)]]; };\n"
"struct AF { constant Cb *cb [[id(0)]]; };\n"
"vertex void v_sx(uint i [[vertex_id]], constant AV &a [[buffer(0)]]) { a.out[i] = a.cb->v[0]; }\n"
"vertex void v_cap(uint i [[vertex_id]]) { }\n"
"kernel void h_iso(device half *tl [[buffer(23)]], constant uint2 &pp [[buffer(24)]], uint g [[thread_position_in_grid]]) { if (g < pp.y) for (uint k = 0; k < 4; k++) tl[g * 4 + k] = half(0); }\n"
"struct DO { float4 p [[position]]; };\n"
"vertex DO d0(uint i [[vertex_id]], const device float4 *pts [[buffer(25)]]) { DO o; float2 uv = pts[i].xy; o.p = float4(uv * 1.9 - 1.0, 0, 1); return o; }\n"
"fragment float4 f_cb(constant AF &a [[buffer(0)]]) { return a.cb->v[0]; }\n"
"vertex void v_tf(uint i [[vertex_id]], constant AF &a [[buffer(0)]], device float4 *tf [[buffer(TFS)]]) { tf[i] = a.cb->v[0]; }\n"
"kernel void h_cb(constant AF &a [[buffer(0)]], device half *tl [[buffer(23)]], constant uint2 &pp [[buffer(24)]], uint g [[thread_position_in_grid]]) { if (g < pp.y) for (uint k = 0; k < 4; k++) tl[g * 4 + k] = half(a.cb->v[0].x); }\n"
"fragment float4 f_one() { return float4(1); }\n";
static id<MTLLibrary> lib;
static NvShader *shader(NSString *fn, const char *key, int stage, NSArray *bindings) {
    NvShader *s = [NvShader new]; s->stage = stage; s->fn = [lib newFunctionWithName:fn]; REQUIRE(s->fn); strlcpy(s->key, key, sizeof s->key); s->ventry = @"main0"; s->rf.pos_attr = -1;
    if (bindings) {
        s->ae = [s->fn newArgumentEncoderWithBufferIndex:0]; REQUIRE(s->ae); s->arg_len = s->ae.encodedLength; REQUIRE(s->arg_len);
        char err[512]; REQUIRE(!nvn_refl_from_json(@{@"route": @"B", @"bindings": bindings}, &s->rf, err, sizeof err)); s->cb_ext[3] = 256;
    }
    return s;
}
static int child(const char *mode) {
    alarm(60); setenv("DM_PRESENT_LINK", "0", 1); mtl_init(); g_msl_dir = @(getenv("T_TESS_DOM_LIB"));
    NSError *e = nil; lib = [g_dev newLibraryWithSource:[source stringByReplacingOccurrencesOfString:@"TFS" withString:@(TF_SLOT).stringValue] options:nil error:&e]; if (!lib) fprintf(stderr, "%s\n", e.localizedDescription.UTF8String); REQUIRE(lib);
    uint8_t *mem = NULL; REQUIRE(!posix_memalign((void **)&mem, 16384, POOL)); memset(mem, 0, POOL); nvn_be_pool_add(mem, POOL);
    uint64_t cb = (uint64_t)(uintptr_t)(mem + CB), out = (uint64_t)(uintptr_t)(mem + OUT);
    int sx = !strncmp(mode, "sx", 2), tf = !strcmp(mode, "tf"), tv = !strcmp(mode, "tv"), th = !strcmp(mode, "th"), xf = !strcmp(mode, "xf"); REQUIRE(sx || tf || tv || th || xf);
    NSArray *vb = @[@{@"kind": @"cbuf", @"reg": @3, @"arg_id": @0}, @{@"kind": @"sbuf", @"reg": @0, @"arg_id": @1, @"rw": @YES}], *fb = @[@{@"kind": @"cbuf", @"reg": @3, @"arg_id": @0}];
    NvShader *vs = shader(tf || th ? @"v_cap" : xf ? @"v_tf" : @"v_sx", "aaaaaaaaaaaaaaaa_b", 0, tf || th ? nil : xf ? fb : vb); if (xf) { vs->tf_fn = vs->fn; vs->tf_stride[0] = 16; } vs->geo_fn = vs->fn;
    NvProg *pr = [NvProg new]; pr->sh[0] = vs;
    static const float want[4] = {1, 1, 1, 1}; memcpy(mem + CB, want, 16); memset(mem + OUT, 0xA5, 64);
    tex_t rt; memset(&rt, 0, sizeof rt);
    if (!sx && !xf) {
        pr->sh[1] = tf ? shader(@"f_cb", "ffffffffffffffff_b", 1, fb) : shader(@"f_one", "ffffffffffffffff_b", 1, nil);
        NvShader *h = th ? shader(@"h_cb", "5555555555555555_b", 3, fb) : shader(@"h_iso", "4444444444444444_b", 3, nil); h->tess_ocp = 1; h->pkg_lib = 1;   // 库来自包的库目录（同生产 shader_load 的 dir == g_msl_dir）：其余域核按包载入，不走设备现编外壳的兜底目录（D-KZH5）
        h->tess_variants = @{@"isolines": @{@"library": @"4444444444444444_b", @"flags": @0u, @"output_control_points": @1u}, @"triangles": @{@"library": th ? @"5555555555555555_b" : @"4444444444444444_b_t1", @"flags": @0u, @"output_control_points": @1u}};
        pr->sh[3] = h; pr->sh[4] = shader(@"d0", "dddddddddddddddd_b", 4, nil); pr->tess_dom = 1; REQUIRE(tess_init());
        rt.magic = MAGIC('T', 'E', 'X', 0); rt.serial = nvn_new_serial(); rt.d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8, .width = 8, .height = 8, .depth = 1, .levels = 1};
        nvn_tex_layout(&rt.d, &rt.L); nvn_be_tex_init(&rt); REQUIRE(tex_mtl(&rt));
    }
    nvn_be_set_frame(1); nvn_be_sub_begin(); state_reset();
    gw_put(cb, cb + 16, g_fence + 100, g_done);   // 这段还有 GPU 写没落地：副本按命令顺序在 GPU 上拷（同 t_nvn_dispatch_cbcopy）
    S.ubo[tf ? 1 : th ? 3 : 0][3] = (p_bind_buf){.addr = cb, .size = 16}; S.ssbo[0][0] = (p_bind_buf){.addr = out, .size = 64};
    uint64_t made = g_cb_pad_made;
    if (sx) {
        if (!strcmp(mode, "sxi")) { uint16_t *ix = (uint16_t *)(mem + IX); for (int i = 0; i < 4; i++) ix[i] = (uint16_t)i; p_draw_idx di = {.itype = 1, .count = 4, .instances = 1, .ibuf = (uint64_t)(uintptr_t)ix}; REQUIRE(sx_draw(pr, NULL, &di) == 1); }
        else { p_draw dw = {.count = 4, .instances = 1}; REQUIRE(sx_draw(pr, &dw, NULL) == 1); }
    } else if (xf) {
        S.tf_on = 1; S.rast_discard = 1; S.tf[0] = (p_tf_bind){.index = 0, .addr = out, .size = 64}; p_draw dw = {.count = 4, .instances = 1}; tf_draw(pr, &dw, NULL);
    } else {
        const struct { op_hdr set; p_set_rt_c rt; const tex_t *color0; uint8_t snap[sizeof(tex_t)]; op_hdr clear; p_clear_color color; op_hdr end; } c = {
            .set = {OP_SET_RT, sizeof(op_hdr) + sizeof(p_set_rt_c) + 8 + sizeof(tex_t)}, .rt = {.n = 1, .cmask = 1}, .color0 = &rt,
            .clear = {OP_CLEAR_COLOR, sizeof(op_hdr) + sizeof(p_clear_color)}, .color = {.index = 0, .mask = 15, .rgba = {0, 0, 0, 1}}, .end = {OP_END, sizeof(op_hdr)} };
        nvn_be_exec((const uint8_t *)&c);
        S.ubo[tf ? 1 : th ? 3 : 0][3] = (p_bind_buf){.addr = cb, .size = 16}; S.ssbo[0][0] = (p_bind_buf){.addr = out, .size = 64};
        S.patch_size = 3; p_draw dw = {.count = 3, .instances = 1}; tess_draw(pr, &dw, NULL); rp_flush();
    }
    if (g_cb_pad_made == made) { fprintf(stderr, "FAIL setup: no padded copy\n"); return 3; }
    uint64_t fence = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(fence, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
    int bad = 0, n = sx || xf ? 4 : tv ? 3 : 0;
    for (int i = 0; i < n; i++) bad += memcmp(mem + OUT + 16 * i, want, 16) != 0;
    if (!sx && !xf) {
        id<MTLTexture> image = tex_mtl(&rt); id<MTLBuffer> rb = [g_dev newBufferWithLength:256 options:MTLResourceStorageModeShared]; id<MTLCommandBuffer> q = q_cb(); id<MTLBlitCommandEncoder> b = [q blitCommandEncoder];
        [b copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
        [b endEncoding]; [q commit]; [q waitUntilCompleted]; int white = 0; const uint8_t *px = rb.contents;
        for (int i = 0; i < 64; i++) white += px[4 * i] == 255 && px[4 * i + 1] == 255 && px[4 * i + 2] == 255;
        printf("  %s: %d white pixels, want 28\n", mode, white); bad += white != 28;
    }
    if (n) printf("  %s: %d of %d vertices wrote what the uniform buffer holds\n", mode, n - (sx || xf ? bad : 0), n);
    return bad ? 1 : 0;
}
int main(int argc, char **argv) { @autoreleasepool {
    if (argc == 3 && !strcmp(argv[1], "--child")) return child(argv[2]);
    static const char *const modes[] = {"sx", "sxi", "tv", "tf", "th", "xf"}; unsigned bad = 0;
    for (int th = 0; th < 2; th++) for (int m = 0; m < 6; m++) {
        fflush(NULL); pid_t pid = fork(); REQUIRE(pid >= 0);
        if (!pid) { setenv("DM_NVN_ENC_THREAD", th ? "1" : "0", 1); execl(argv[0], argv[0], "--child", modes[m], (char *)NULL); _exit(127); }
        int st = 0; pid_t w; do { w = waitpid(pid, &st, 0); } while (w < 0 && errno == EINTR);
        int ok = w == pid && WIFEXITED(st) && !WEXITSTATUS(st); bad += !ok;
        printf("%s %s 编码线程 %d（%s %d）\n", ok ? "PASS" : "FAIL", modes[m], th, WIFSIGNALED(st) ? "信号" : "退出码", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
    }
    if (bad) printf("✗ t_nvn_helper_cbcopy：12 项里 %u 项不符\n", bad); else printf("✓ t_nvn_helper_cbcopy：12 项全过（自带编码器的绘制绑定时要拷的常量缓冲先拷，绘制留在自己的编码器上）\n");
    return bad != 0;
} }
