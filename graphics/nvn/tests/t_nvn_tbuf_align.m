// 缓冲纹理按 2D 行读（wrapped 1D fetch → tbuf_as_2d）时池内偏移不满足线性贴图对齐：11-09 #309 火焰纹章 风花雪月，iPhone 17 Pro Max 光照逐帧亮暗交替。
//   玩家日志「texture buffer (texture ID 315, 512 elements of format 0x2e at pool offset 89890080) has no 2D-row form … the slot reads 0」：89890080 % 64 = 32，
//   iPhone 线性贴图要 64 字节对齐（Mac 16），原先回 nil、这一槽读 0。现在取同一段字节的对齐副本（帧暂存）建视图。
// 期望（按上面的语义手写，与被测实现无关）：对齐按 iPhone 抬到 64（DM_NVN_LINEAR_ALIGN=64）
//   ① 偏移 0x10020（差 32 不对齐）的 512 个 R32F 元素：返回非空视图；视图的缓冲偏移是 64 的倍数（不是池缓冲上的 0x10020）
//   ② 提交完成后视图背后的字节 = 源数据逐元素（第 i 个 = 1000 + i）
//   ③ 对照：偏移 0x20000（对齐）的同样纹理照旧原地建视图（视图的缓冲就是池缓冲、偏移 0x20000）
// 反证（修前）：同一单测编改前的 nvn_mtl.m → ① 返回 nil（「has no 2D-row form … the slot reads 0」）
// ④ #309 复发（v0.2.2 仍闪）：同样不对齐、但 4 MiB（1,052,640 个 R32UI）且本次提交里由 GPU 拷贝写入（游戏的计算遍写光照列表即如此）。期望（按语义手写）：
//   tba_copy 在 GPU 上拷 1 次；视图不在池缓冲上、缓冲偏移是 64 的倍数；提交后视图背后的字节 = GPU 写进去的源数据（第 i 个 = 7000000 + i）
//   反证：同一用例编修前源码（tba_copy 桩成「不拷」）→ CPU 副本（ubp_get）因 > 64 KiB / GPU 写过拒绝，视图为 nil
// ⑤ #798：按纹素缓冲（1D）读、池内偏移不对齐。Metal 在不对齐偏移上建的纹素缓冲视图从「向下取整到对齐」处读（M5 Max 实测 R32F 偏移 4 / 8 / 12 整体错后 1 / 2 / 3 个元素），
//   某款游戏每帧新建的粒子数据（261,370 个 R32F）落在 ≡ 8 (mod 16) 的偏移上的那些帧，粒子四边形被拉长。期望（按语义手写）：偏移 0x30008 的 261,370 个 R32F（第 i 个 = 3000 + i）
//   tba_copy(…, -1) 在 GPU 上拷 1 次；绑定得到的视图不在池缓冲上、缓冲偏移是 64 的倍数、宽 261,370；GPU 核按下标 i 从视图读到的正是 3000 + i（全部元素）
//   反证：同一用例编修前源码 → tba_copy 对 1D 不拷（made 0）、绑定拿到的是池缓冲上的原地视图，GPU 读出整体错后 2 个元素
// ⑥ #798 偏移表（着色器有前导项时，tbl_view）：偏移 0x50008 的 4096 个 R32F，**本次提交里由 GPU 拷贝写入**（第 i 个 = 5000 + i；CPU 看见的是旧字节）。期望（按语义手写）：
//   视图在池缓冲上（不拷贝）、缓冲偏移 = 0x50008 向下取整到 64 = 0x50000、宽 4096 + 2；前导数 2；GPU 核按着色器的挪法读 read(i + 前导) = 5000 + i（全部元素），
//   get_width() − 前导 = 4096。反证：前导按 0 读（着色器没挪）→ 第 0 个读到取整前的字节
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)

static unsigned checks, fails;
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL setup %s:%d %s\n", __FILE__, __LINE__, #x); exit(2); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) fails++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
enum { MEM = 16 << 20, N = 512, BIG = 1052640, Q = 4096 };   // BIG：#309 复发现场的元素数（R32UI，4,210,560 字节）
static uint8_t *memory; static pool_t *pool;

static void buffer_texture(tex_t *t, int id, size_t off) {
    float *v = (float *)(memory + off); for (int i = 0; i < N; i++) v[i] = 1000.0f + (float)i;
    memset(t, 0, sizeof *t); t->magic = MAGIC('T', 'E', 'X', 0); t->serial = nvn_new_serial();
    t->d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_BUFFER, .format = NVN_FORMAT_R32F, .width = N, .height = 1, .depth = 1, .levels = 1};
    t->pool = pool; t->off = off; t->mem = pool->mem + off; nvn_tex_layout(&t->d, &t->L); nvn_be_tex_init(t);
    nvn_be_reg_tex(id, t, NULL);
}

// ⑧ All 16 R32F starting positions in a 64-byte alignment unit. The last
// texel always ends at the pool boundary. Check both ways of reading on the GPU.
static void check_pool_end(id<MTLComputePipelineState> cp) {
    enum { POS = 16, STRIDE = Q + 64 };
    static tex_t tex[POS];
    id<MTLTexture> views[2 * POS];
    uint32_t leads[2 * POS] = {0};
    const size_t start = MEM - Q * sizeof(float);
    for (int i = 0; i < Q; i++) ((float *)(memory + start))[i] = 20000.0f + i;
    nvn_be_sub_begin();
    uint64_t copies = g_tba_copies, bytes = g_tba_bytes;
    int wrong = 0;
    for (uint32_t k = 0; k < POS; k++) {
        int tid = 20 + (int)k;
        tex_t *x = &tex[k];
        x->magic = MAGIC('T', 'E', 'X', 0); x->serial = nvn_new_serial();
        x->d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_BUFFER, .format = NVN_FORMAT_R32F, .width = Q - k, .height = 1, .depth = 1, .levels = 1};
        x->pool = pool; x->off = start + k * sizeof(float); x->mem = memory + x->off;
        nvn_tex_layout(&x->d, &x->L); nvn_be_tex_init(x); nvn_be_reg_tex(tid, x, NULL);
        id<MTLTexture> v = tex_mtl(x); REQUIRE(v);
        if (k == 1) {
            rmu_lock();
            id<MTLTexture> up = tex_upgrade(x, v, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, MTLPixelFormatR32Float);
            rmu_unlock();
            VERIFY(up != v && up.buffer == v.buffer && tbuf_origin(up) == start + 4, "⑧ 升级后仍指向相同的逻辑首元素");
            v = up;
        }
        uint64_t rid = 0;
        views[k] = tbl_view(tid, v, &leads[k], &rid);
        wrong += tbuf_origin(v) != start + 4 * k || v.bufferOffset != start || v.width != Q - k ||
                 leads[k] != k || views[k].width != Q || views[k].bufferOffset != start;
        wrong += tba_copy(tid, -1) != (k != 0);
        wrong += tba_copy(tid, -1) != 0;   // retry must hit the copy already in the arena
        views[POS + k] = tbuf_bind_aligned(tid, v, &rid);
        REQUIRE(views[k] && views[POS + k]);
    }
    if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
    uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
    VERIFY(!wrong && g_tba_copies - copies == 15 && g_tba_bytes - bytes == 245280,
           "⑧ 池末 16 个起点，错 %d，拷贝 %llu 次、%llu 字节（期望 0、15、245280）", wrong,
           (unsigned long long)(g_tba_copies - copies), (unsigned long long)(g_tba_bytes - bytes));
    id<MTLBuffer> out = [g_dev newBufferWithLength:2 * POS * STRIDE * sizeof(float) options:MTLResourceStorageModeShared];
    REQUIRE(out);
    id<MTLCommandBuffer> cb = [[g_dev newCommandQueue] commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder]; [ce setComputePipelineState:cp];
    for (int j = 0; j < 2 * POS; j++) {
        [ce setTexture:views[j] atIndex:0]; [ce setBuffer:out offset:j * STRIDE * sizeof(float) atIndex:0];
        [ce setBytes:&leads[j] length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(Q - j % POS, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    }
    [ce endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
    int bad[2] = {0};
    for (int j = 0; j < 2 * POS; j++) {
        const float *r = (const float *)out.contents + j * STRIDE;
        int k = j % POS;
        bad[j / POS] += r[Q] != (float)(Q - k);
        for (int i = 0; i < Q - k; i++) bad[j / POS] += r[i] != 20000.0f + k + i;
    }
    VERIFY(!bad[0] && !bad[1], "⑧ GPU 读到池末，前导 / 副本各 65416 个值和 16 个宽度，不符 %d / %d", bad[0], bad[1]);
}

int main(void) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setenv("DM_NVN_LINEAR_ALIGN", "64", 1);   // iPhone 的线性贴图对齐
    mtl_init();
    REQUIRE(!posix_memalign((void **)&memory, 65536, MEM)); memset(memory, 0, MEM);
    pool = calloc(1, sizeof *pool); REQUIRE(pool);
    *pool = (pool_t){.magic = MAGIC('P', 'O', 'O', 'L'), .flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED, .mem = memory, .size = MEM};
    nvn_be_pool_add(memory, MEM);
    static tex_t a, b;
    buffer_texture(&a, 7, 0x10020); buffer_texture(&b, 8, 0x20000);
    REQUIRE(linear_align(MTLPixelFormatR32Float) == 64);
    nvn_be_sub_begin();
    id<MTLTexture> ta = tex_mtl(&a), tb = tex_mtl(&b); REQUIRE(ta && tb);
    REQUIRE(ta.textureType == MTLTextureTypeTextureBuffer && ta.bufferOffset == 0x10000 && tbuf_origin(ta) == 0x10020);
    uint64_t ra = 0, rb = 0;
    id<MTLTexture> va = tbuf_as_2d(7, ta, 0, &ra), vb = tbuf_as_2d(8, tb, 0, &rb);
    VERIFY(va != nil && va.buffer != nil && va.bufferOffset % 64 == 0 && va.buffer != ta.buffer,
           "① 不对齐偏移 0x10020：视图 %s、缓冲偏移 %lu（期望 64 的倍数、不是池缓冲）", va ? "非空" : "空", (unsigned long)va.bufferOffset);
    VERIFY(vb != nil && vb.buffer == tb.buffer && vb.bufferOffset == 0x20000, "③ 对齐偏移 0x20000：原地视图（缓冲偏移 %lu，期望 131072、池缓冲本身）", (unsigned long)vb.bufferOffset);
    uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
    int bad = -1;
    if (va) { const float *got = (const float *)((const uint8_t *)va.buffer.contents + va.bufferOffset); for (int i = 0; i < N; i++) if (got[i] != 1000.0f + (float)i) { bad = i; break; } }
    VERIFY(va && bad < 0, "② 副本逐元素 = 源数据（%d 个；第一处不符 %d）", N, bad);
    {   // ④ 4 MiB、GPU 写入
        const size_t src = 0x800000, dst = 0x10020, len = (size_t)BIG * 4;
        uint32_t *sv = (uint32_t *)(memory + src); for (uint32_t i = 0; i < BIG; i++) sv[i] = 7000000u + i;
        memset(memory + dst, 0xcd, len);   // CPU 看见的是旧字节：只有 GPU 拷贝之后才是对的
        static tex_t g; memset(&g, 0, sizeof g); g.magic = MAGIC('T', 'E', 'X', 0); g.serial = nvn_new_serial();
        g.d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_BUFFER, .format = NVN_FORMAT_R32UI, .width = BIG, .height = 1, .depth = 1, .levels = 1};
        g.pool = pool; g.off = dst; g.mem = pool->mem + dst; nvn_tex_layout(&g.d, &g.L); nvn_be_tex_init(&g); nvn_be_reg_tex(9, &g, NULL);
        nvn_be_sub_begin();
        mtl_sub_copy((uint64_t)(uintptr_t)(memory + src), (uint64_t)(uintptr_t)(memory + dst), len);   // 本次提交里的 GPU 写入
        id<MTLTexture> tg = tex_mtl(&g); REQUIRE(tg && tg.textureType == MTLTextureTypeTextureBuffer && tg.bufferOffset % 64 == 0 && tbuf_origin(tg) == dst);
        uint64_t c0 = g_tba_copies; int made = tba_copy(9, 0); if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
        uint64_t rg = 0; id<MTLTexture> vg = tbuf_as_2d(9, tg, 0, &rg);
        VERIFY(made == 1 && g_tba_copies - c0 == 1, "④ 4 MiB、GPU 写入的不对齐缓冲纹理：GPU 上拷 1 次（made %d，拷贝 %llu 次）", made, (unsigned long long)(g_tba_copies - c0));
        VERIFY(vg != nil && vg.buffer != tg.buffer && vg.bufferOffset % 64 == 0, "④ 视图%s、不在池缓冲上、缓冲偏移 %lu 是 64 的倍数", vg ? "非空" : "为空", vg ? (unsigned long)vg.bufferOffset : 0ul);
        uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
        long bad = -1; uint32_t got0 = 0;
        if (vg) { const uint32_t *gv = (const uint32_t *)((const uint8_t *)vg.buffer.contents + vg.bufferOffset); got0 = gv[0]; for (uint32_t i = 0; i < BIG; i++) if (gv[i] != 7000000u + i) { bad = i; break; } }
        VERIFY(vg && bad < 0, "④ 副本逐元素 = GPU 写入的源数据（%u 个；第一处不符 %ld，第 0 个 %u）", BIG, bad, got0);
    }
    {   // ⑤ #798：按 1D 读、不对齐
        enum { P = 261370 }; const size_t off = 0x30008;
        float *pv = (float *)(memory + off); for (int i = 0; i < P; i++) pv[i] = 3000.0f + (float)i;
        static tex_t q; memset(&q, 0, sizeof q); q.magic = MAGIC('T', 'E', 'X', 0); q.serial = nvn_new_serial();
        q.d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_BUFFER, .format = NVN_FORMAT_R32F, .width = P, .height = 1, .depth = 1, .levels = 1};
        q.pool = pool; q.off = off; q.mem = pool->mem + off; nvn_tex_layout(&q.d, &q.L); nvn_be_tex_init(&q); nvn_be_reg_tex(10, &q, NULL);
        nvn_be_sub_begin();
        id<MTLTexture> tq = tex_mtl(&q); REQUIRE(tq && tq.textureType == MTLTextureTypeTextureBuffer && tq.bufferOffset % 64 == 0 && tbuf_origin(tq) == off);
        uint64_t c0 = g_tba_copies; int made = tba_copy(10, -1); if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
        uint64_t rq = 0; id<MTLTexture> vq = tbuf_bind_aligned(10, tq, &rq);
        VERIFY(made == 1 && g_tba_copies - c0 == 1, "⑤ 1D 读、偏移 0x30008 的 261,370 个 R32F：GPU 上拷 1 次（made %d，拷贝 %llu 次）", made, (unsigned long long)(g_tba_copies - c0));
        VERIFY(vq && vq != tq && vq.buffer != tq.buffer && vq.bufferOffset % 64 == 0 && vq.width == P && vq.textureType == MTLTextureTypeTextureBuffer,
               "⑤ 绑定的视图%s、不在池缓冲上、缓冲偏移 %lu 是 64 的倍数、宽 %lu（期望 %d）", vq ? "非空" : "为空", vq ? (unsigned long)vq.bufferOffset : 0ul, vq ? (unsigned long)vq.width : 0ul, P);
        id<MTLLibrary> lib = [g_dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void k(texture_buffer<float> t [[texture(0)]], device float *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { if (i < t.get_width()) o[i] = t.read(i).x; }\n" options:nil error:NULL];
        id<MTLComputePipelineState> cp = lib ? [g_dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:NULL] : nil; REQUIRE(cp);
        id<MTLBuffer> out = [g_dev newBufferWithLength:(size_t)P * 4 options:MTLResourceStorageModeShared]; memset(out.contents, 0xff, (size_t)P * 4);
        uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());   // 拷贝做完，副本里是源数据
        id<MTLCommandBuffer> cb = [[g_dev newCommandQueue] commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:(vq ? vq : tq) atIndex:0]; [ce setBuffer:out offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(P, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        const float *r = (const float *)out.contents; long bad = -1; for (int i = 0; i < P; i++) if (r[i] != 3000.0f + (float)i) { bad = i; break; }
        VERIFY(vq && bad < 0, "⑤ GPU 按下标从视图读 = 源数据（%d 个；第一处不符 %ld：读到 %g，期望 %g）", P, bad, bad >= 0 ? r[bad] : 0.0, bad >= 0 ? 3000.0 + bad : 0.0);
    }
    {   // ⑥ #798 偏移表：前导视图原地读、看得见同提交的 GPU 写
        const size_t src = 0x900000, off = 0x50008;
        uint32_t *sv = (uint32_t *)(memory + src); for (uint32_t i = 0; i < Q; i++) { float f = 5000.0f + (float)i; memcpy(&sv[i], &f, 4); }
        memset(memory + off - 8, 0xcd, (size_t)Q * 4 + 16);   // CPU 看见的旧字节（含取整前那 8 字节）
        static tex_t w; memset(&w, 0, sizeof w); w.magic = MAGIC('T', 'E', 'X', 0); w.serial = nvn_new_serial();
        w.d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_BUFFER, .format = NVN_FORMAT_R32F, .width = Q, .height = 1, .depth = 1, .levels = 1};
        w.pool = pool; w.off = off; w.mem = pool->mem + off; nvn_tex_layout(&w.d, &w.L); nvn_be_tex_init(&w); nvn_be_reg_tex(11, &w, NULL);
        nvn_be_sub_begin();
        mtl_sub_copy((uint64_t)(uintptr_t)(memory + src), (uint64_t)(uintptr_t)(memory + off), (size_t)Q * 4);   // 本次提交里的 GPU 写入
        id<MTLTexture> tw = tex_mtl(&w); REQUIRE(tw && tw.textureType == MTLTextureTypeTextureBuffer);
        uint32_t ld = 0; uint64_t rw = 0; id<MTLTexture> vw = tbl_view(11, tw, &ld, &rw);
        VERIFY(vw && vw.buffer == tw.buffer && vw.bufferOffset == 0x50000 && vw.width == Q + 2 && ld == 2,
               "⑥ 前导视图在池缓冲上（不拷贝）、缓冲偏移 %lu（期望 327680）、宽 %lu（期望 %d）、前导 %u（期望 2）", vw ? (unsigned long)vw.bufferOffset : 0ul, vw ? (unsigned long)vw.width : 0ul, Q + 2, ld);
        // 相邻两处绑定落在同一条对齐边界上，缓存和前导计数都必须区分实际起点。
        static tex_t other;
        other = w; other.serial = nvn_new_serial(); other.off += 4; other.mem = pool->mem + other.off;
        nvn_be_tex_init(&other); nvn_be_reg_tex(12, &other, NULL);
        id<MTLTexture> to = tex_mtl(&other); REQUIRE(to);
        uint32_t lo = 0, again = 0; uint64_t ro = 0, ra = 0;
        id<MTLTexture> vo = tbl_view(12, to, &lo, &ro);
        id<MTLTexture> va2 = tbl_view(11, tw, &again, &ra);
        VERIFY(tw.bufferOffset == 0x50000 && to.bufferOffset == tw.bufferOffset && tw.width == Q && to.width == Q &&
               tbuf_origin(tw) == off && tbuf_origin(to) == off + 4, "⑦ 对齐建图，保留各自的逻辑偏移和元素数");
        VERIFY(lo == 3 && vo.width == Q + 3 && vo.bufferOffset == 0x50000 && again == 2 && va2 == vw && ra == rw && ro != rw,
               "⑦ 同一对齐起点的两张图使用各自前导，切回第一张仍命中原视图");
        uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
        id<MTLLibrary> lib = [g_dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void k(texture_buffer<float> t [[texture(0)]], device float *o [[buffer(0)]], constant uint &lead [[buffer(1)]], uint i [[thread_position_in_grid]]) { if (i == 0) o[4096] = float(t.get_width() - lead); o[i] = t.read(i + lead).x; }\n" options:nil error:NULL];
        id<MTLComputePipelineState> cp = lib ? [g_dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:NULL] : nil; REQUIRE(cp);
        float bad0 = 0; long bad = -1, badz = -1;
        for (int pass = 0; pass < 2; pass++) {   // 0：按前导挪；1：反证，前导按 0
            id<MTLBuffer> out = [g_dev newBufferWithLength:(Q + 1) * 4 options:MTLResourceStorageModeShared]; uint32_t l = pass ? 0 : ld;
            id<MTLCommandBuffer> cb = [[g_dev newCommandQueue] commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cp]; [ce setTexture:vw atIndex:0]; [ce setBuffer:out offset:0 atIndex:0]; [ce setBytes:&l length:4 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(Q, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            const float *r = (const float *)out.contents;
            if (!pass) { for (int i = 0; i < Q; i++) if (r[i] != 5000.0f + (float)i) { bad = i; bad0 = r[i]; break; } VERIFY(bad < 0 && r[Q] == (float)Q, "⑥ GPU 按前导读 = GPU 写进去的源数据（%d 个；第一处不符 %ld 读到 %g）、宽度 − 前导 = %g（期望 %d）", Q, bad, bad0, r[Q], Q); }
            else { badz = r[0] == 5000.0f ? -1 : 0; VERIFY(badz == 0, "⑥ 反证：前导按 0 读，第 0 个读到 %g（期望不是 5000：取整前的字节）", r[0]); }
        }
        check_pool_end(cp);
    }
    printf("%s t_nvn_tbuf_align：%u 项，%u 项失败（不对齐池偏移的缓冲纹理：2D 行 / 1D 读对齐副本、偏移表前导视图，#309 / #798）\n", fails ? "✗" : "✓", checks, fails);
    return fails != 0;
} }
