// 直连宽屏运行中换屏后渲染目标 / 拷贝目的按新请求精确适配（widen_glue.inc wd_reaspect_to、nvn_mtl.m tex_resize；D-Z5RG #3241 / #2953 ② iPhone 方向「自动」转屏后 3D 花屏、
//   转回去也不恢复）。生产 nvn_mtl.m（声明视图共用对象）+ 真 Metal 设备 + 真宽屏核心，换屏走生产 wd_reaspect_to（生产 wd_reaspect 在屏幕代数变了时调它）。
// 期望手算（与被测实现无关）：
//   竖屏 1920×1814（iPhone 竖屏分屏的游戏区，日志「屏幕宽 / 高 1920×1814」）：k 1、加高 1080 → 1814，额外 734 行；720 高目标 → 720 + 2·round(720 × 734 / 1080 / 2) = 720 + 2·245 = 1210
//   横屏 2346×1080：k = 2346 / 1920，1280 宽 → 1564（同 t_nvn_wdusage），高 720 不加
//   16:9 1920×1080：回游戏尺寸 1280×720
// 序列（同玩家日志 logs/0003：竖屏开局 → 转横屏 → 转回竖屏）：
//   ① 竖屏开遍：目标 A（1280×720）存储 1280×1210；测试把整张存储填绿（竖屏这一帧）
//   ② 转横屏开遍：A 存储 1564×720（核心只按 1564×720 画、映射视口；改前只增容量 → 1564×1210，底下 490 行是竖屏旧画面）
//   ③ 横屏这一帧：测试把 A 的 [0, 1564) × [0, 720) 填红（核心画的区域）。A 整张拷进同尺寸普通贴图 D（游戏坐标 1280×720 整张，生产 copy_t2t）：
//      D 存储 1564×720，(800, 100)、(800, 700) 都 = 红——拷的只有这一帧（改前按各自存储换算，源 1210 行压进 720 行，第 700 行取到源第 1176 行 = 竖屏的绿）
//   ④ 转回竖屏开遍：A 存储 1280×1210（改前 1564×1210：多 284 列旧横屏画面）；测试填红后再整张拷进 D：⑤ D 存储 1280×1210、(1270, 1200) = 红
//   ⑥ 换到 16:9 开遍：A 存储 1280×720（改前留 1280×1210）
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)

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
static const uint32_t RED = 255u | 255u << 24, GREEN = 255u << 8 | 255u << 24;   // RGBA8 little endian: R in the low byte
static void fill(id<MTLTexture> t, NSUInteger w, NSUInteger h, uint32_t px) {   // the test's own blit: [0, w) × [0, h) of the storage = px
    id<MTLBuffer> g = [g_dev newBufferWithLength:w * 4 * h options:MTLResourceStorageModeShared];
    for (NSUInteger i = 0; i < w * h; i++) ((uint32_t *)g.contents)[i] = px;
    id<MTLCommandQueue> q = [g_dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromBuffer:g sourceOffset:0 sourceBytesPerRow:w * 4 sourceBytesPerImage:w * 4 * h sourceSize:MTLSizeMake(w, h, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
}
static uint32_t px_at(id<MTLTexture> t, NSUInteger x, NSUInteger y) {
    if (x >= t.width || y >= t.height) return 0;
    id<MTLBuffer> b = [g_dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> q = [g_dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(x, y, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
    return *(uint32_t *)b.contents;
}
static id<MTLTexture> open_pass(tex_t *t) {   // the production path that sizes a target as its pass opens
    nvn_be_sub_begin(); memset(&R.rt, 0, sizeof R.rt); R.rt.n = 1; R.rt.color[0] = t; R.has_rt = 1; wd_widen_rts(); rp_end();
    uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
    return tex_mtl(t);
}
static id<MTLTexture> copy_whole(tex_t *s, tex_t *d) {   // the game copies the whole 1280×720 (game coordinates) of s into d: production copy_t2t
    nvn_be_sub_begin();
    p_copy_t2t c; memset(&c, 0, sizeof c); c.src = s; c.dst = d;
    c.sr = (NVNcopyRegion){.width = (int)s->d.width, .height = (int)s->d.height, .depth = 1}; c.dr = c.sr;
    copy_t2t(&c);
    uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
    return tex_mtl(d);
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0); alarm(60);
        mtl_init(); printf("DEVICE %s backend=Metal%d\n", g_dev.name.UTF8String, g_m3 ? 3 : 4);
        uint8_t *memory = NULL; size_t sz = 64 << 20; REQUIRE(!posix_memalign((void **)&memory, 65536, sz)); memset(memory, 0, sz);
        g_pool_t = calloc(1, sizeof *g_pool_t); REQUIRE(g_pool_t);
        *g_pool_t = (pool_t){.magic = MAGIC('P', 'O', 'O', 'L'), .flags = NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_GPU_CACHED, .mem = memory, .size = sz};
        nvn_be_pool_add(memory, sz);
        tex_t a, d; make_tex(&a, 1280, 720); make_tex(&d, 1280, 720);

        g_wd = s2a_widen_init(1920, 1814, S2A_WIDEN_FULL); REQUIRE(g_wd == S2A_WIDEN_ALL);
        id<MTLTexture> m = open_pass(&a);
        VERIFY(m.width == 1280 && m.height == 1210, "① 竖屏 1920×1814 开遍：A 存储 %lux%lu（期望 1280x1210）", (unsigned long)m.width, (unsigned long)m.height);
        fill(m, m.width, m.height, GREEN);

        wd_reaspect_to(2346, 1080); m = open_pass(&a);
        VERIFY(m.width == 1564 && m.height == 720, "② 转横屏 2346×1080 开遍：A 存储 %lux%lu（期望 1564x720；只增容量时 1564x1210）", (unsigned long)m.width, (unsigned long)m.height);
        fill(m, 1564, 720, RED);
        id<MTLTexture> dm = copy_whole(&a, &d);
        { uint32_t p0 = px_at(dm, 800, 100), p1 = px_at(dm, 800, 700);
          VERIFY(dm.width == 1564 && dm.height == 720 && p0 == RED && p1 == RED, "③ 横屏整张拷进 D：存储 %lux%lu（期望 1564x720），(800, 100) = %08x、(800, 700) = %08x（期望都红 %08x：没有竖屏旧行）",
                 (unsigned long)dm.width, (unsigned long)dm.height, p0, p1, RED); }

        wd_reaspect_to(1920, 1814); m = open_pass(&a);
        VERIFY(m.width == 1280 && m.height == 1210, "④ 转回竖屏开遍：A 存储 %lux%lu（期望 1280x1210；只增容量时 1564x1210）", (unsigned long)m.width, (unsigned long)m.height);
        fill(m, m.width, m.height, RED);
        dm = copy_whole(&a, &d);
        { uint32_t p = px_at(dm, 1270, 1200);
          VERIFY(dm.width == 1280 && dm.height == 1210 && p == RED, "⑤ 竖屏整张拷进 D：存储 %lux%lu（期望 1280x1210），(1270, 1200) = %08x（期望红）", (unsigned long)dm.width, (unsigned long)dm.height, p); }

        wd_reaspect_to(1920, 1080); m = open_pass(&a);
        VERIFY(m.width == 1280 && m.height == 720, "⑥ 换到 16:9 开遍：A 存储 %lux%lu（期望 1280x720）", (unsigned long)m.width, (unsigned long)m.height);

        printf("%s t_nvn_wdreaspect：%u 项，%u 项失败（%s）\n", failures ? "✗" : "✓", checks, failures, g_m3 ? "Metal 3" : "Metal 4");
    }
    return failures != 0;
}
