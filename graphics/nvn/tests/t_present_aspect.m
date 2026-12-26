// 上屏拷贝只在画进画布那次套补丁画幅（#1169：自适应满屏 + SMAA 中 / 高左右留黑、画面挤窄）。含生产 nvn_mtl.m 源码（同 t_fi_link.m 写法）+ 真 Metal 设备。
//   补丁画幅从 runtime/src/cpatch.c 来：装一份画幅 2.0 的定画幅变体（同 t_cpatch.c ⑧ 写法），换到画幅 2.0 → s2a_cpatch_present_aspect() = 2.0。
//   期望按语义手写（源图 1920×1080 全白）：
//   ① 拷进 16:9 的中间图（抗锯齿 / 放大器的输入，screen = 0）：原样拷满，顶上第 10 行是白的。
//   ② 对照——中间图也套画幅（旧实现每次都套，screen = 1）：画幅 2.0 塞进 1920×1080 → 视口 1920×960、上下各 60 行黑，第 10 行是黑的；最后拉满时黑边留下 = 挤窄
//   ③ 画进 2160×1080 的画布（画幅 2.0，screen = 1）：铺满，最左一列是白的
#ifndef PRESENT_ASPECT_SOURCE
#define PRESENT_ASPECT_SOURCE "../gfx/nvn/nvn_mtl.m"
#endif
#include PRESENT_ASPECT_SOURCE
#include <sys/mman.h>

static unsigned checks, failures;
#define CHECK(c, ...) do { checks++; int ok=!!(c); failures+=!ok; printf("%s ",ok?"PASS":"FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while(0)
void s2a_cpatch_load(module_t *m, const char *dir); void s2a_cpatch_aspect(double A);
void s2a_cpatch_session_reset(void);
void s2a_cpatch_load_source(module_t *m, const void *bytes, size_t length);

static id<MTLTexture> tex(NSUInteger w, NSUInteger h) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; d.storageMode = MTLStorageModeShared;
    return [g_dev newTextureWithDescriptor:d];
}
static uint32_t px(id<MTLTexture> t, NSUInteger x, NSUInteger y) { uint32_t v = 0; [t getBytes:&v bytesPerRow:4 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0]; return v; }
static id<MTLTexture> run(id<MTLTexture> src, NSUInteger w, NSUInteger h, int screen) {
    id<MTLTexture> dst = tex(w, h); id<MTLCommandBuffer> cb = [g_q commandBuffer];
    if (!present_blit(cb, src, dst, NULL, NO, screen)) { fprintf(stderr, "上屏编码失败\n"); exit(2); }
    [cb commit]; [cb waitUntilCompleted];
    if (cb.error) { fprintf(stderr, "上屏提交失败：%s\n", cb.error.description.UTF8String); exit(2); }
    return dst;
}

// run 只走经典编码器。自适应画幅还要实测 Metal 4 的独立上屏实现。
static id<MTLTexture> screen_edges(id<MTLTexture> src, int w, int h) {
    if (g_m3) return run(src, w, h, 1);
    id<MTLTexture> dst = tex(w, h);
    res_add(src); res_add(dst);
    [g_present_alloc4[0] reset];
    id<MTL4CommandBuffer> cb = g_present_cb[0];
    [cb beginCommandBufferWithAllocator:g_present_alloc4[0]];
    int ok = present_blit_m4(cb, src, dst, NULL, g_present_uv[0], g_present_args, NO, 1);
    [cb endCommandBuffer];
    if (!ok) { fprintf(stderr, "Metal 4 上屏编码失败\n"); exit(2); }
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSError *error = nil;
    id options = fb_new();
    fb_add(options, ^(id<MTL4CommitFeedback> f) { error = f.error; dispatch_semaphore_signal(done); });
    res_commit();
    id<MTL4CommandBuffer> buffers[] = { cb };
    [g_q4 commit:buffers count:1 options:options];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) || error) {
        fprintf(stderr, "Metal 4 上屏失败：%s\n", error ? error.description.UTF8String : "超时"); exit(2);
    }
    res_remove(dst); res_remove(src);
    return dst;
}

// #2906 这里只验自适应模板选择与上屏保边。源图是游戏交给上屏层的结果，
// 四边色标全在也不能推出相机没裁景，视锥另在 widen_unit 里量。
static void adaptive_edges(module_t *m) {
    static const char table[] =
        "编号\t模块\t位\t类别\t段名\t许可\t来源\t数据写入\t缺省开\n"
        "wsauto:edges:w\tmain\t10\twidescreen\t宽\t\tw.pchtxt\t3100:00:01\t1\n"
        "wsauto:edges:n\tmain\t11\twidescreen\t窄\t\tn.pchtxt\t3100:00:02\t1\n";
    s2a_cpatch_session_reset();
    memset(m->base, 0, m->size);
    s2a_cpatch_load_source(m, table, sizeof table - 1);

    // 原图 160×90，四边各放 4 像素宽的色标。测第一行、最后一行和首尾列的中点。
    id<MTLTexture> src = tex(160, 90);
    uint32_t pixels[90][160];
    for (int y = 0; y < 90; y++) for (int x = 0; x < 160; x++)
        pixels[y][x] = x < 4 ? 0xffff0000 : x >= 156 ? 0xff00ff00 :
                       y < 4 ? 0xff0000ff : y >= 86 ? 0xffffff00 : 0xff000000;
    [src replaceRegion:MTLRegionMake2D(0, 0, 160, 90) mipmapLevel:0 withBytes:pixels bytesPerRow:sizeof pixels[0]];
    // 与投影用例同画幅，依次切换窄、宽、原生。最后一步应撤回模板。
    const int cases[][3] = {{480, 313, 2}, {630, 270, 1}, {480, 270, 0}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int w = cases[i][0], h = cases[i][1], expected = cases[i][2];
        s2a_cpatch_aspect((double)w / h);
        double a = s2a_cpatch_present_aspect();
        CHECK(m->base[0x3100] == expected && fabs(a - (expected ? (double)w / h : 0)) < 1e-6,
              "%dx%d 模板（0 关、1 宽、2 窄）期望 %d，实得 %u，上屏画幅 %.6f", w, h, expected, m->base[0x3100], a);
        id<MTLTexture> dst = screen_edges(src, w, h);
        uint32_t l = px(dst, 0, h / 2), r = px(dst, w - 1, h / 2), t = px(dst, w / 2, 0), b = px(dst, w / 2, h - 1);
        CHECK(l == 0xffff0000 && r == 0xff00ff00 && t == 0xff0000ff && b == 0xffffff00,
              "%dx%d 期望左红右绿上蓝下黄，实得 %08x %08x %08x %08x", w, h, l, r, t, b);
    }
    // 回到原画幅后，未扩展的 16:9 片源仍等比居中。480×270 在高屏上从第 21 行开始，
    // 在宽屏上从第 75 列开始。各取边界两侧相邻像素，避免只检查外沿黑色而漏掉内侧裁剪。
    id<MTLTexture> tall = screen_edges(src, 480, 313), wide = screen_edges(src, 630, 270);
    CHECK(!(px(tall, 240, 20) & 0xffffff) && px(tall, 240, 21) == 0xff0000ff &&
          px(tall, 240, 290) == 0xffffff00 && !(px(tall, 240, 291) & 0xffffff),
          "高屏未扩展片源：第 20/21 和 290/291 行应为黑/蓝、黄/黑");
    CHECK(!(px(wide, 74, 135) & 0xffffff) && px(wide, 75, 135) == 0xffff0000 &&
          px(wide, 554, 135) == 0xff00ff00 && !(px(wide, 555, 135) & 0xffffff),
          "宽屏未扩展片源：第 74/75 和 554/555 列应为黑/红、绿/黑");
    s2a_cpatch_session_reset();
}

int main(void) { @autoreleasepool {
    setenv("DM_PSO_MANIFEST","off",1); setenv("DM_PSO_ARCHIVE","0",1); unsetenv("S2A_CPATCH_ON");
    char dir[] = "/tmp/t_present_aspect.XXXXXX"; if (!mkdtemp(dir)) return 2;
    char p[256]; snprintf(p, sizeof p, "%s/cpatch.tsv", dir); FILE *f = fopen(p, "w");
    fprintf(f, "编号\t模块\t位\t类别\t段名\t许可\t来源\t数据写入\t缺省开\t目标帧率\t画幅\n");
    fprintf(f, "widescreen:V\tmain\t12\twidescreen\t2:1\t\tv.pchtxt\t3200:00:20\t0\t\t2.0000\n"); fclose(f);
    module_t m; memset(&m, 0, sizeof m); snprintf(m.name, sizeof m.name, "%s", "main");
    m.size = 0x8000; m.base = mmap(NULL, m.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0); m.key_page_off = 0x4000; m.key_page_size = 0x4000;
    s2a_cpatch_load(&m, dir); s2a_cpatch_aspect(2.0); unlink(p); rmdir(dir);
    if (fabs(s2a_cpatch_present_aspect() - 2.0) > 1e-6) { printf("SETUP FAIL 补丁画幅 %.4f（期望 2.0）\n", s2a_cpatch_present_aspect()); return 2; }
    mtl_init();
    id<MTLTexture> src = tex(1920, 1080); { size_t n = 1920 * 1080; uint32_t *w = malloc(n * 4); for (size_t i = 0; i < n; i++) w[i] = 0xFFFFFFFFu;
        [src replaceRegion:MTLRegionMake2D(0, 0, 1920, 1080) mipmapLevel:0 withBytes:w bytesPerRow:1920 * 4]; free(w); }
    uint32_t a = px(run(src, 1920, 1080, 0), 960, 10), b = px(run(src, 1920, 1080, 1), 960, 10), c = px(run(src, 2160, 1080, 1), 0, 540);
    CHECK((a & 0xFFFFFF) == 0xFFFFFF, "① 中间图不套补丁画幅：第 10 行 %08x（期望白）", a);
    CHECK((b & 0xFFFFFF) == 0, "② 对照：中间图套画幅 2.0（旧实现）→ 第 10 行 %08x（期望黑：上下各 60 行黑边）", b);
    CHECK((c & 0xFFFFFF) == 0xFFFFFF, "③ 画进 2:1 画布：最左一列 %08x（期望白，铺满）", c);
    {
        int ow = -1, oh = -1;
        nvn_be_present_out_size(&ow, &oh);
        CHECK(ow == 0 && oh == 0, "④a 上屏前 nvn_be_present_out_size 为 0x0（实得 %dx%d）", ow, oh);
        id<MTLTexture> p2k = tex(2560, 1440);
        uint64_t ser = mtl_ext_tex((__bridge void *)p2k);
        tex_t pt = { .magic = MAGIC('T', 'E', 'X', 0), .serial = ser };
        present_now(&pt, 0, 1, 1, (const int[4]){0, 0, 1920, 1080}, nil, 0);
        nvn_be_present_out_size(&ow, &oh);
        CHECK(ow == 1920 && oh == 1080, "④b 1920x1080 裁切上屏后 nvn_be_present_out_size = 1920x1080（实得 %dx%d）", ow, oh);
        present_now(&pt, 0, 2, 2, (const int[4]){0, 0, 2048, 1152}, nil, 0);
        nvn_be_present_out_size(&ow, &oh);
        CHECK(ow == 2048 && oh == 1152, "④c 2048x1152 裁切上屏后 nvn_be_present_out_size = 2048x1152（实得 %dx%d）", ow, oh);
        present_now(&pt, 0, 3, 3, NULL, nil, 0);
        nvn_be_present_out_size(&ow, &oh);
        CHECK(ow == 2560 && oh == 1440, "④d 无裁切上屏后 nvn_be_present_out_size = 2560x1440（实得 %dx%d）", ow, oh);
        adaptive_edges(&m);
        munmap(m.base, m.size);
        nvn_be_present_shutdown();
        nvn_be_present_out_size(&ow, &oh);
        CHECK(ow == 0 && oh == 0, "④e nvn_be_present_shutdown 后归零为 0x0（实得 %dx%d）", ow, oh);
    }
    printf("%s t_present_aspect：%u 项，%u 项不符\n", failures ? "✗" : "✓", checks, failures);
    return failures != 0;
} }
