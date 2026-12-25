// Direct widen: the once-per-frame seed of a widened snapshot target (widen_glue.inc wd_draw_ gate wd_pb_same_canvas, nvn_mtl.m wd_preblit_draw) with internal resolution on.
//   12-23 Frostpunk (0100B1C0249B4000) Duo save, day 16, Vert+ 1920x1350 with S2A_RES_SCALE=1.5: a black band over the top HUD (rows 73-90 of 900). The HUD overlay
//   (fs cf9d66ba3e69eac8, mode Hor) samples the swapchain target above game row 0; the snapshot copies onto the swapchain (fs aded208fba332668, centred) fill only rows [90, 810),
//   and the seed meant to fill the rest compared storage sizes: the swapchain storage is scaled (1920x1350) and the snapshot source 976 is not (1280x900), so it never ran.
//   Includes the production nvn_mtl.m: real Metal device and real widen core.
// Expected values by hand: screen 1920x1350, ky 1.25, both targets 1280x720 -> canvas 1280x900. Target A's storage is scaled by 1.5: 1920x1350, canvas 1280x900.
//   Source B (1280x900 unscaled): rows [0, 90) green, [90, 900) red. Target A painted blue, then seeded in an open pass:
//   1 the gate sees the same canvas (storages 1920x1350 / 1280x900 differ; the old storage check said no);
//   2 A physical (960, 120) = canvas (640, 80) -> green (a 1:1 storage read takes B row 120 = red);
//   3 A physical (960, 140) = canvas (640, 93) -> red; 4 A physical (1900, 1340) = canvas (1266, 893) -> red (a 1:1 read is past B's 1280x900 storage).
#include "../gfx/nvn/nvn_mtl.m"

static unsigned failures, checks;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL setup %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

static pool_t *g_pool_t;
static size_t g_next;
static void make_tex(tex_t *t, int w, int h) {
    memset(t, 0, sizeof *t); t->magic = MAGIC('T', 'E', 'X', 0); t->serial = nvn_new_serial();
    t->d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8, .samples = 1, .width = (uint32_t)w, .height = (uint32_t)h, .depth = 1, .levels = 1};
    t->pool = g_pool_t; t->off = g_next; t->mem = g_pool_t->mem + g_next; nvn_tex_layout(&t->d, &t->L); g_next += (t->L.size + 65535) & ~(size_t)65535;
    REQUIRE(g_next <= g_pool_t->size); nvn_be_tex_init(t); REQUIRE(tex_mtl(t));
}
static const uint32_t BLUE = 255u << 16 | 255u << 24, RED = 255u | 255u << 24, GREEN = 255u << 8 | 255u << 24;
static void paint_rows(id<MTLTexture> t, NSUInteger y0, NSUInteger y1, uint32_t v) {   // the test's own queue: rows [y0, y1) set to v
    NSUInteger w = t.width, rows = y1 - y0; id<MTLBuffer> b = [g_dev newBufferWithLength:w * 4 * rows options:MTLResourceStorageModeShared];
    for (NSUInteger i = 0; i < w * rows; i++) ((uint32_t *)b.contents)[i] = v;
    id<MTLCommandQueue> q = [g_dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:w * 4 sourceBytesPerImage:w * 4 * rows sourceSize:MTLSizeMake(w, rows, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, y0, 0)];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
}
static uint32_t px_at(id<MTLTexture> t, NSUInteger x, NSUInteger y) {
    id<MTLBuffer> b = [g_dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> q = [g_dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(x, y, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
    return *(uint32_t *)b.contents;
}
static void open_pass(tex_t *t) {   // the production path that widens a target as its pass opens (rp_begin_ex_ -> wd_widen_rts)
    nvn_be_sub_begin(); memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = t; R.has_rt = 1; wd_widen_rts(); rp_end();
    uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0); alarm(60);
        mtl_init(); printf("DEVICE %s backend=Metal%d\n", g_dev.name.UTF8String, g_m3 ? 3 : 4);
        uint8_t *memory = NULL; size_t sz = 64 << 20; REQUIRE(!posix_memalign((void **)&memory, 65536, sz)); memset(memory, 0, sz);
        g_pool_t = calloc(1, sizeof *g_pool_t); REQUIRE(g_pool_t);
        *g_pool_t = (pool_t){.magic = MAGIC('P', 'O', 'O', 'L'), .flags = NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_GPU_CACHED, .mem = memory, .size = sz};
        nvn_be_pool_add(memory, sz);
        g_wd = s2a_widen_init(1920, 1350, S2A_WIDEN_FULL); REQUIRE(g_wd == S2A_WIDEN_ALL && fabsf(s2a_widen_ky() - 1.25f) < 1e-4f);   // Duo inner screen, whole widen

        static tex_t a, b;
        make_tex(&a, 1280, 720); make_tex(&b, 1280, 720);
        open_pass(&a); open_pass(&b);
        REQUIRE(tex_mtl(&a).height == 900 && tex_mtl(&b).height == 900);   // premise: both made taller (canvas 1280x900)
        g_rs = 1.5;   // internal resolution on (S2A_RES_SCALE=1.5), after both storages exist: B stays unscaled like the snapshot source 976
        { id<MTLTexture> o = tex_mtl(&a);   // target A's storage at internal resolution 1.5, as the swapchain under S2A_RES_SCALE=1.5
          MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:o.pixelFormat width:1920 height:1350 mipmapped:NO];
          d.usage = o.usage | MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; d.storageMode = o.storageMode;
          id<MTLTexture> w = [g_dev newTextureWithDescriptor:d]; REQUIRE(w); res_add(w);
          rs_set_info(w, RS_SCALED, 1280, 900, 1.5); tex_swap_storage(o, w); }
        id<MTLTexture> sa = tex_mtl(&a), sb = tex_mtl(&b);
        REQUIRE(sa.width == 1920 && sa.height == 1350 && rs_cw(sa) == 1280 && rs_ch(sa) == 900 && sb.width == 1280 && sb.height == 900 && rs_ch(sb) == 900);

        VERIFY(wd_pb_same_canvas(sa, sb), "① 同画布判定：目标存储 %lux%lu（画布 %lux%lu）、源存储 %lux%lu → 判同画布（期望是；按存储比判否、上方加高区从不预拷）",
               (unsigned long)sa.width, (unsigned long)sa.height, (unsigned long)rs_cw(sa), (unsigned long)rs_ch(sa), (unsigned long)sb.width, (unsigned long)sb.height);

        paint_rows(sb, 0, 90, GREEN); paint_rows(sb, 90, 900, RED); paint_rows(sa, 0, 1350, BLUE);
        nvn_be_sub_begin(); memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = &a; R.has_rt = 1;
        id en = rp_begin(); REQUIRE(en); wd_preblit_draw(en, sb); rp_end();
        uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
        sa = tex_mtl(&a); REQUIRE(sa.width == 1920 && sa.height == 1350);
        { uint32_t p = px_at(sa, 960, 120);
          VERIFY(p == GREEN, "② 目标物理 (960, 120) = 画布 (640, 80)：%08x（期望绿 %08x，源上方加高区；1:1 读存储取到源第 120 行 = 红）", p, GREEN); }
        { uint32_t p = px_at(sa, 960, 140);
          VERIFY(p == RED, "③ 目标物理 (960, 140) = 画布 (640, 93)：%08x（期望红 %08x）", p, RED); }
        { uint32_t p = px_at(sa, 1900, 1340);
          VERIFY(p == RED, "④ 目标物理 (1900, 1340) = 画布 (1266, 893)：%08x（期望红 %08x；1:1 读越出源 1280x900 存储）", p, RED); }

        printf("%s t_nvn_wdpreblit：%u 项，%u 项失败（%s）\n", failures ? "✗" : "✓", checks, failures, g_m3 ? "Metal 3" : "Metal 4");
    }
    return failures != 0;
}
