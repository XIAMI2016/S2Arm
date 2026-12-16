// 贴图登记表按序号反查（nvn_mtl.m g_treg_ser / treg_sweep_gone / alias_dead_views）：被删贴图的编号视图只按它的序号找，不再整表扫。
// 背景：11-07 E1 真机，时之笛约 33,000 个编号，每次提交（只要上次以来删过贴图）整表扫一遍，占提交 CPU 11%（约 2.5 ms/帧）、金刚 39%。
// 期望（按改前的语义手写，不由被测实现推出）：
//   ① 清扫后被丢视图的编号集合 = 改前全表扫的答案：已登记（ok）且有视图、序号在删除列表里的编号；其余编号的视图指针原样不动。
//      覆盖：同一贴图登记在多个编号、编号改登记成别的贴图（旧序号删了不碰它）、编号被区间注销后再登记、删除列表里有没人登记的序号、重复序号
//   ② 删除清扫只访问可能持有缓存的编号，重复序号只走一遍。覆写失效仍访问完整登记链。
//   ③ 被覆写放掉的贴图（alias_dead_views）同样按序号找：丢视图的集合 = 全表扫答案，看的编号数与表大小无关
//   负对照 neg：登记后临时换为空的反查表（模拟登记时没挂链），①③ 必须红——证明本测真的在查反查表
// 跑法：t_nvn_treg_sweep（正常，全绿退出 0）| t_nvn_treg_sweep neg（负对照，必须出现 FAIL，出现则退出 0）
// 缺省用普通对象占位。t_nvn_treg_sweep metal 另走真实 Metal 视图的创建、读回、清扫、重建与会话重启。
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)
#include "s2a_t_result.h"

static unsigned checks, failures; static int g_neg, legacy;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "SETUP FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int good_ = !!(c); failures += !good_; printf("%s ", good_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

static void *obj(treg_t *r) { return treg_retain_view(r, [NSObject new]); }
static tex_t mk(uint64_t ser) { tex_t t; memset(&t, 0, sizeof t); t.magic = MAGIC('T', 'E', 'X', 0); t.serial = ser; t.d.width = t.d.height = 4; return t; }
static int has_views(const treg_t *r) { return r->view || r->alt || r->ar || r->im || r->t3; }
static int in(uint64_t s, const uint64_t *set, int n) { for (int k = 0; k < n; k++) if (set[k] == s) return 1; return 0; }

// 表大小 n 的一局：返回本局清扫看的编号数（②）
static uint64_t run(int n, int alias) {
    enum { SER0 = 1000000 };
    // 清干净上一局：区间注销全部（也走一遍解链），再从空表开始
    if (g_ntreg) nvn_be_unreg_tex_range(0, g_ntreg);
    os_unfair_lock_lock(&g_rmu); REQUIRE(g_neg || !g_treg_ser.n); os_unfair_lock_unlock(&g_rmu);
    uint64_t S_shared = SER0 + 900000, X = SER0 + 900001, Y = SER0 + 900002, Z = SER0 + 900003, W = SER0 + 900004, NOBODY = SER0 + 900005;
    for (int i = 1; i < n; i++) { tex_t t = mk(SER0 + (uint64_t)i); nvn_be_reg_tex(i, &t, NULL); }
    tex_t ts = mk(S_shared), tx = mk(X), ty = mk(Y), tz = mk(Z), tw = mk(W);
    nvn_be_reg_tex(10, &ts, NULL); nvn_be_reg_tex(20, &ts, NULL); nvn_be_reg_tex(n - 1, &ts, NULL);   // 同一贴图登记在三个编号（含表尾）
    nvn_be_reg_tex(40, &tx, NULL); nvn_be_reg_tex(41, &tx, NULL); nvn_be_reg_tex(40, &ty, NULL);       // 40 改登记成 Y：删 X 只碰 41
    nvn_be_reg_tex(50, &tz, NULL); nvn_be_unreg_tex_range(50, 1); nvn_be_reg_tex(50, &tw, NULL);        // 50 注销后再登记成 W：删 Z 不碰它
    nvn_be_reg_tex(60, &tz, NULL); nvn_be_reg_tex(60, &tz, NULL);                                        // 同样内容重复登记：链上只一份
    // 视图：每 7 个编号一个，外加所有特殊编号（四种视图字段都覆盖到）
    os_unfair_lock_lock(&g_rmu);
    for (int i = 1; i < n; i++) if (!(i % 7) || i == 10 || i == 20 || i == n - 1 || i == 40 || i == 41 || i == 50 || i == 60 || i == 77) {
        treg_t *r = &g_treg[i];
        switch (i % 4) { case 0: r->view = obj(r); break; case 1: r->alt = obj(r); break; case 2: r->ar = obj(r); break; default: r->im = obj(r); r->view = obj(r); }
    }
    nvn_hmap original = g_treg_ser;
    if (g_neg) nvn_hm_init(&g_treg_ser, 8);   // 负对照：反查表丢了（删除 / 登记时没记）
    // 被删序号：共享的、ID 77 的、X、Z、没人登记的、再重复一次 77 的
    uint64_t gone[] = {S_shared, SER0 + 77, X, Z, NOBODY, SER0 + 77}; int ng = (int)(sizeof gone / sizeof *gone);
    // 期望：改前全表扫的答案（测试自己扫，不用被测的反查表）
    void **before = calloc((size_t)n * 4, sizeof *before); uint8_t *want = calloc((size_t)n, 1); uint64_t want_n = 0, owners = 0; REQUIRE(before && want);
    for (int i = 0; i < n; i++) { treg_t *r = &g_treg[i]; before[4 * i] = r->view; before[4 * i + 1] = r->alt; before[4 * i + 2] = r->ar; before[4 * i + 3] = r->im;
        if (r->ok && in(r->t.serial, gone, ng)) { owners++; if (has_views(r)) { want[i] = 1; want_n++; } } }
    os_unfair_lock_unlock(&g_rmu);
    uint64_t w0 = g_treg_ser_walk;
    if (!alias) { for (int k = 0; k < ng; k++) mtl_vc_drop(gone[k]); treg_sweep_gone(); }   // 删除时记进待处理，提交开头清扫
    else { pthread_mutex_lock(&g_smu); for (int k = 0; k < ng; k++) { if (g_alias_dead_n == g_alias_dead_cap) { g_alias_dead_cap = g_alias_dead_cap ? 2 * g_alias_dead_cap : 64; g_alias_dead_ser = realloc(g_alias_dead_ser, g_alias_dead_cap * sizeof *g_alias_dead_ser); REQUIRE(g_alias_dead_ser); }
                                                             g_alias_dead_ser[g_alias_dead_n++] = gone[k]; } pthread_mutex_unlock(&g_smu);
           alias_dead_views(); }
    uint64_t walked = g_treg_ser_walk - w0;
    os_unfair_lock_lock(&g_rmu);
    if (g_neg) g_treg_ser = original;
    uint64_t dropped = 0, wrong_drop = 0, kept_wrong = 0;
    for (int i = 0; i < n; i++) { treg_t *r = &g_treg[i];
        int same = r->view == before[4 * i] && r->alt == before[4 * i + 1] && r->ar == before[4 * i + 2] && r->im == before[4 * i + 3];
        if (want[i]) { if (has_views(r)) kept_wrong++; else dropped++; }
        else if (!same) wrong_drop++; }
    int sh_ok = !has_views(&g_treg[10]) && !has_views(&g_treg[20]) && !has_views(&g_treg[n - 1]) && !has_views(&g_treg[41]) && has_views(&g_treg[40]) && has_views(&g_treg[50]) && !has_views(&g_treg[60]);
    os_unfair_lock_unlock(&g_rmu);
    const char *what = alias ? "③ 覆写放掉" : "① 删除清扫";
    CHECK(dropped == want_n && !kept_wrong && !wrong_drop && sh_ok, "%s 表 %d：丢视图 %llu 个（期望 %llu = 全表扫答案）、该丢没丢 %llu、不该丢丢了 %llu、特殊编号（共享三处 / 改登记 / 注销再登记 / 重复登记）%s",
          what, n, (unsigned long long)dropped, (unsigned long long)want_n, (unsigned long long)kept_wrong, (unsigned long long)wrong_drop, sh_ok ? "对" : "错");
    uint64_t expected = (alias || legacy) ? owners + 1 : want_n;   // 77 重复，覆写要再标脏一次；删除清扫不再有缓存标记
    CHECK(walked == expected, "%s 表 %d：看了 %llu 个编号（期望 %llu）", what, n,
          (unsigned long long)walked, (unsigned long long)expected);
    free(before); free(want);
    return walked;
}

// A large descriptor ring is allowed to register the same serial repeatedly without ever fetching a view.
static void sparse_sweep(void) {
    tex_t t = mk(81001);
    for (int i = 0; i < 8192; i++) nvn_be_reg_tex(i, &t, NULL);
    uint64_t before = g_treg_ser_walk;
    mtl_vc_drop(t.serial); treg_sweep_gone();
    CHECK(g_treg_ser_walk == before + (legacy ? 8192 : 0), "8192 registrations without a view: visited %llu IDs, expected %d",
          (unsigned long long)(g_treg_ser_walk - before), legacy ? 8192 : 0);
    os_unfair_lock_lock(&g_rmu);
    g_treg[0].view = obj(&g_treg[0]);
    g_treg[0].alt = obj(&g_treg[0]);
    g_treg[31].im = obj(&g_treg[31]);
    g_treg[7000].ar = obj(&g_treg[7000]);
    g_treg[8191].t3 = obj(&g_treg[8191]);
    os_unfair_lock_unlock(&g_rmu);
    nvn_be_unreg_tex_range(31, 1);   // unlink a middle node
    tex_t another = mk(81002);
    nvn_be_reg_tex(65537, &another, NULL);   // grow the table with views still alive
    REQUIRE(g_ntreg > 65537 && g_treg[65537].ok);
    before = g_treg_ser_walk;
    mtl_vc_drop(t.serial); mtl_vc_drop(t.serial); treg_sweep_gone();
    CHECK(g_treg_ser_walk == before + (legacy ? 2 * 8191 : 3) && !has_views(&g_treg[0]) && !has_views(&g_treg[7000]) &&
          !has_views(&g_treg[8191]), "sparse duplicate sweep, ID zero, middle unlink and 3D copy: visited %llu IDs",
          (unsigned long long)(g_treg_ser_walk - before));
    nvn_be_unreg_tex_range(0, g_ntreg);

    pool_t pool = {0};
    t.pool = another.pool = &pool;
    t.d.target = another.d.target = 10;
    nvn_be_reg_tex(12, &t, NULL);
    os_unfair_lock_lock(&g_rmu);
    void *v = g_treg[12].view = obj(&g_treg[12]);
    os_unfair_lock_unlock(&g_rmu);
    nvn_be_reg_tex(12, &another, NULL);
    mtl_vc_drop(t.serial); treg_sweep_gone();
    CHECK(g_treg[12].view == v, "same buffer view survives the old serial");
    mtl_vc_drop(another.serial); treg_sweep_gone();
    CHECK(!has_views(&g_treg[12]), "view follows buffer to its new serial");
    os_unfair_lock_lock(&g_rmu);
    g_treg[12].im = obj(&g_treg[12]);
    os_unfair_lock_unlock(&g_rmu);
    treg_drop_pool_views(&pool);
    CHECK(!has_views(&g_treg[12]) && g_treg[12].gone, "pool finalization releases views of a cached ID");
    pool_t replacement = {0};
    t.pool = &replacement;
    nvn_be_reg_tex(12, &t, NULL);
    rmu_lock();
    void *fresh = g_treg[12].view = obj(&g_treg[12]);
    rmu_unlock();
    treg_drop_pool_views(&pool);
    mtl_vc_drop(another.serial); treg_sweep_gone();
    CHECK(g_treg[12].view == fresh && !g_treg[12].gone, "old pool and old serial leave the replacement ID alone");
    treg_drop_pool_views(&replacement);
    CHECK(!has_views(&g_treg[12]) && g_treg[12].gone, "replacement pool drops its own view");
    nvn_be_unreg_tex_range(12, 1);
}

// Exercise both ends and the middle of the chain, including re-registering an ID between
// finalization and sweep. The reference tracks only registrations and retained views.
static void mixed_lifetime(void) {
    enum { IDS = 503, SERIALS = 17, STEPS = 50000 };
    int owner[IDS] = {0}, held[IDS] = {0};
    uint32_t seed = 0x6ad091;
    int bad = 0, sweeps = 0;
    for (int i = 0; i < STEPS && !bad; i++) {
        seed = seed * 1664525u + 1013904223u;
        int k = (int)(seed % IDS), ser = 1 + (int)((seed >> 10) % SERIALS);
        switch (seed >> 29) {
            case 0:
                nvn_be_unreg_tex_range(k, 1);
                owner[k] = held[k] = 0;
                break;
            case 1: case 2: case 3: {
                tex_t t = mk(ser);
                nvn_be_reg_tex(k, &t, NULL);
                if (owner[k] != ser) held[k] = 0;
                owner[k] = ser;
                break;
            }
            case 4: case 5: case 6:
                if (owner[k] && !held[k]) {
                    rmu_lock(); g_treg[k].view = obj(&g_treg[k]); rmu_unlock();
                    held[k] = 1;
                }
                break;
            default:
                mtl_vc_drop(ser);
                if (seed & 16) {
                    tex_t t = mk(ser + SERIALS);
                    nvn_be_reg_tex(k, &t, NULL);
                    // Re-registering an identical descriptor retains its existing view.
                    if (owner[k] != (int)t.serial) held[k] = 0;
                    owner[k] = (int)t.serial;
                }
                treg_sweep_gone();
                sweeps++;
                for (int j = 0; j < IDS; j++) {
                    if (owner[j] == ser) held[j] = 0;
                    const treg_t *r = &g_treg[j];
                    if (has_views(r) != held[j] || r->ok != !!owner[j] || (r->ok && r->t.serial != (uint64_t)owner[j])) {
                        fprintf(stderr, "sweep %d: ID %d registered with %d, expected held=%d\n", ser, j, owner[j], held[j]);
                        bad = i + 1; break;
                    }
                }
        }
    }
    CHECK(!bad, "mixed registration, ID reuse and view lookup: %d operations, %d sweeps x %d IDs, first mismatch %d",
          STEPS, sweeps, IDS, bad);
    nvn_be_unreg_tex_range(0, g_ntreg);
    CHECK(g_treg_ser.n == 0, "unregistering the mixed table removes every serial");
}

static void test_cached_restart(void) {
    tex_t t = mk(82001);
    nvn_be_reg_tex(300, &t, NULL);
    __weak id prior;
    @autoreleasepool {
        rmu_lock();
        g_treg[300].view = obj(&g_treg[300]);
        prior = (__bridge id)g_treg[300].view;
        rmu_unlock();
    }
    mtl_vc_drop(t.serial);
    REQUIRE(nvn_be_shutdown_session() == 0);
    CHECK(!g_ntreg && !g_gone_n && !g_treg_ser.n && !prior,
          "shutdown drops queued serials, registered views and the serial index");
    nvn_be_begin_session();
    nvn_be_reg_tex(0, &t, NULL);
    rmu_lock(); g_treg[0].ar = obj(&g_treg[0]); rmu_unlock();
    treg_sweep_gone();
    CHECK(g_treg[0].ar != NULL, "an earlier session's queued finalization leaves the rebuilt ID zero alone");
    mtl_vc_drop(t.serial); treg_sweep_gone();
    CHECK(!has_views(&g_treg[0]), "finalization in the new session cleans its rebuilt ID zero");
}

// Optional Metal mode uses the real view installation paths. Each ID owns exactly one type of cached view.
static void test_metal_view_setters(void) {
    mtl_init(); REQUIRE(g_dev);
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:4 height:4 mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> texture = [g_dev newTextureWithDescriptor:d]; REQUIRE(texture);
    uint8_t input[16] = {3,1,4,1,5,9,2,6,5,3,5,8,9,7,9,3};
    [texture replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 withBytes:input bytesPerRow:4];
    id<MTLTexture> swizzled = [texture newTextureViewWithPixelFormat:texture.pixelFormat textureType:MTLTextureType2D
        levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
        swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed,MTLTextureSwizzleZero,MTLTextureSwizzleZero,MTLTextureSwizzleOne)];
    REQUIRE(swizzled);
    tex_t t = mk(83001); t.d.target = NVN_TEXTURE_TARGET_2D; t.d.format = NVN_FORMAT_R8; t.d.levels = t.d.depth = 1;
    tex_put(t.serial, texture);
    for (int id_ = 1; id_ <= 5; id_++) nvn_be_reg_tex(id_, &t, NULL);
    for (int pass = 1; pass <= 2; pass++) {
        uint64_t rid = 0;
        rmu_lock();
        id<MTLTexture> base = tex_by_id(1);
        id<MTLTexture> alt = tex_fit(2, texture, MTLTextureType2DArray, NVN_DPF_FLOAT, &rid);
        id<MTLTexture> alpha = tex_alpha_red(3, swizzled, &rid);
        id<MTLTexture> image = img_fit(4, texture, NVN_DPF_UINT, &rid);
        rmu_unlock();
        REQUIRE(base && alt && alpha && image);
        CHECK(g_treg[1].view == (__bridge void *)base && g_treg[2].alt == (__bridge void *)alt &&
              g_treg[3].ar == (__bridge void *)alpha && g_treg[4].im == (__bridge void *)image,
              "Metal pass %d caches four views through their respective resolvers", pass);
        uint8_t output[16];
        [image getBytes:output bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0];
        CHECK(!memcmp(input, output, sizeof input), "Metal pass %d reads all 16 original texels through its integer image view", pass);
        uint64_t before = g_treg_ser_walk;
        mtl_vc_drop(t.serial); treg_sweep_gone();
        CHECK(g_treg_ser_walk - before == (legacy ? 5 : 4) && !has_views(&g_treg[1]) && !has_views(&g_treg[2]) &&
              !has_views(&g_treg[3]) && !has_views(&g_treg[4]), "Metal pass %d sweeps every resolved ID, visited %llu IDs",
              pass, (unsigned long long)(g_treg_ser_walk - before));
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0); alarm(120);
        g_neg = argc > 1 && !strcmp(argv[1], "neg");
        const char *flag = getenv("DM_NVN_TREG_CACHED_IDS");
        legacy = flag && !strcmp(flag, "0");
        if (argc > 1 && !strcmp(argv[1], "metal")) {
            test_metal_view_setters();
            test_cached_restart();
            return S2A_T_RESULT("t_nvn_treg_sweep metal", failures);
        }
        if (!g_neg) { sparse_sweep(); mixed_lifetime(); }
        for (int alias = 0; alias < 2; alias++) {
            uint64_t small = run(1000, alias), big = run(40000, alias);
            CHECK(small == big && small > 0 && small < 16, "%s 每次看的编号数与表大小无关：表 1,000 → %llu、表 40,000 → %llu", alias ? "③" : "②",
                  (unsigned long long)small, (unsigned long long)big);
        }
        if (g_neg) { printf(failures ? "✓ t_nvn_treg_sweep neg：反查表清空后 %u/%u 项红 → 负对照成立\n" : "✗ t_nvn_treg_sweep neg：反查表清空后仍全绿，本测没有查到反查表\n", failures, checks); return failures ? 0 : 1; }
        return S2A_T_RESULT("t_nvn_treg_sweep", failures);
    }
}
