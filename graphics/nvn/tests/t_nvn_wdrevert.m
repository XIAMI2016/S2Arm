// Direct widen: after a mid-game revert to 16:9 (fullscreen self-check s2a_widen_force_native -> screen switch to 1920x1080 -> widen_glue.inc wd_reaspect, core All -> Off),
//   taller storages and the sampling remap must go back to the game size.
//   12-06 title 01007960049A0000 on Duo (inner screen 1920x1350, k 1, ky 1.25): the self-check reverted to 16:9 during a cutscene; afterwards the picture moved up 90 rows per pass
//   and the subtitle showed three times. The old code restored neither:
//   (1) g_wd_uvx ("this draw uses 16:9 geometry", read by uvx_fill) kept the value of the last widened draw: with the core off wd_draw is no longer called, so the flag never
//       changes and uvx_fill keeps reading taller storages at their centre rows [90, 810);
//   (2) taller storages only got the game-size request and kept their capacity (tex_extent_grow never shrinks); with the core off viewports are no longer mapped,
//       so new content lands in rows [0, 720). Reads and writes differ by 90 rows.
//   Includes the production nvn_mtl.m: real Metal device and real widen core.
// Expected values by hand (independent of the implementation): screen 1920x1350, ky = 1350 / 1080 = 1.25, a 720-high target grows to 900 with content centred in rows
//   [90, 810) ((900 - 720) / 2 = 90 on each side). Storage rows [0, 90) blue, [90, 810) red, [810, 900) green, row 90 a 0x7f grey marker. After the revert:
//   1 core off (g_wd = 0); 2 remap flag cleared (g_wd_uvx = 0; set to 1 before, as if the last draw was a centred UI layer);
//   3 storage back to 1280x720; 4 new row 0 = old row 90 (marker), row 1 red, row 719 = old row 809 red (the centre 720 rows; the top 720 would give blue / green);
//   5 opening a pass on the target again (wd_widen_rts revert branch) does not grow it back to 900;
//   6 a two-level target: level 1 640x450 -> 640x360, level 1 row 0 = old row 45 ((450 - 360) / 2)
#include "../gfx/nvn/nvn_mtl.m"

static unsigned failures, checks;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL setup %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

static pool_t *g_pool_t;
static size_t g_next;
static void make_tex(tex_t *t, int w, int h, uint32_t levels) {
    memset(t, 0, sizeof *t); t->magic = MAGIC('T', 'E', 'X', 0); t->serial = nvn_new_serial();
    t->d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8, .samples = 1, .width = (uint32_t)w, .height = (uint32_t)h, .depth = 1, .levels = levels};
    t->pool = g_pool_t; t->off = g_next; t->mem = g_pool_t->mem + g_next; nvn_tex_layout(&t->d, &t->L); g_next += (t->L.size + 65535) & ~(size_t)65535;
    REQUIRE(g_next <= g_pool_t->size); nvn_be_tex_init(t); REQUIRE(tex_mtl(t));
}
static const uint32_t BLUE = 255u << 16 | 255u << 24, RED = 255u | 255u << 24, GREEN = 255u << 8 | 255u << 24, MARK = 0x7f7f7f7fu;
static void paint_rows(id<MTLTexture> t, NSUInteger lv, NSUInteger y0, NSUInteger y1, uint32_t v) {   // the test's own queue: rows [y0, y1) of level lv set to v
    NSUInteger w = MAX(t.width >> lv, 1u), rows = y1 - y0; id<MTLBuffer> b = [g_dev newBufferWithLength:w * 4 * rows options:MTLResourceStorageModeShared];
    for (NSUInteger i = 0; i < w * rows; i++) ((uint32_t *)b.contents)[i] = v;
    id<MTLCommandQueue> q = [g_dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:w * 4 sourceBytesPerImage:w * 4 * rows sourceSize:MTLSizeMake(w, rows, 1) toTexture:t destinationSlice:0 destinationLevel:lv destinationOrigin:MTLOriginMake(0, y0, 0)];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
}
static uint32_t px_at(id<MTLTexture> t, NSUInteger lv, NSUInteger x, NSUInteger y) {
    id<MTLBuffer> b = [g_dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> q = [g_dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:0 sourceLevel:lv sourceOrigin:MTLOriginMake(x, y, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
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

        static tex_t a, m;
        make_tex(&a, 1280, 720, 1); make_tex(&m, 1280, 720, 2);
        open_pass(&a); open_pass(&m);
        REQUIRE(tex_mtl(&a).height == 900 && tex_mtl(&m).height == 900);   // premise: both were made taller, as in the live game before the revert
        { nvn_be_sub_begin(); uint64_t f0 = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f0, 10000000000ull)); }   // let first-use fills land before the test's own writes
        id<MTLTexture> sa = tex_mtl(&a), sm = tex_mtl(&m);
        paint_rows(sa, 0, 0, 90, BLUE); paint_rows(sa, 0, 90, 810, RED); paint_rows(sa, 0, 810, 900, GREEN); paint_rows(sa, 0, 90, 91, MARK);
        paint_rows(sm, 1, 0, 450, BLUE); paint_rows(sm, 1, 45, 46, MARK);
        g_wd_uvx = 1;   // the last widened draw before the revert used 16:9 geometry (UI centred / kept)

        nvn_be_sub_begin(); wd_reaspect_to(1920, 1080);   // the self-check's revert: screen 1920x1080 (runtime/src/widen.c s2a_widen_force_native)
        uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());

        VERIFY(g_wd == 0, "① 核心关：g_wd = %d（期望 0）", g_wd);
        VERIFY(g_wd_uvx == 0, "② 16:9 采样换算标记清掉：g_wd_uvx = %d（期望 0；旧实现停在 1，退回后照旧读居中 [90, 810) 行）", g_wd_uvx);
        id<MTLTexture> na = tex_mtl(&a);
        VERIFY(na.width == 1280 && na.height == 720, "③ 存储回到游戏尺寸：%lux%lu（期望 1280x720；旧实现停在 1280x900）", (unsigned long)na.width, (unsigned long)na.height);
        { uint32_t p0 = px_at(na, 0, 0, 0), p1 = px_at(na, 0, 0, 1), pe = px_at(na, 0, 1279, 719);
          VERIFY(p0 == MARK && p1 == RED && pe == RED, "④ 取中间 720 行：(0, 0) = %08x（期望记号 %08x）、(0, 1) = %08x、(1279, 719) = %08x（期望红 %08x；顶上取法是蓝 / 绿）", p0, MARK, p1, pe, RED); }
        open_pass(&a);
        VERIFY(tex_mtl(&a).height == 720, "⑤ 退回后再开遍不再加高：存储高 %lu（期望 720）", (unsigned long)tex_mtl(&a).height);
        id<MTLTexture> nm = tex_mtl(&m);
        { uint32_t q0 = nm.mipmapLevelCount >= 2 ? px_at(nm, 1, 0, 0) : 0;
          VERIFY(nm.height == 720 && nm.mipmapLevelCount == 2 && q0 == MARK, "⑥ 两级目标：存储 %lux%lu、%lu 级，第 1 级 (0, 0) = %08x（期望 1280x720、2 级、记号 %08x = 原第 45 行）",
                 (unsigned long)nm.width, (unsigned long)nm.height, (unsigned long)nm.mipmapLevelCount, q0, MARK); }
        nvn_be_drain();
        printf("%s t_nvn_wdrevert：%u 项，%u 项失败（%s）\n", failures ? "✗" : "✓", checks, failures, g_m3 ? "Metal 3" : "Metal 4");
        return failures != 0;
    }
}
