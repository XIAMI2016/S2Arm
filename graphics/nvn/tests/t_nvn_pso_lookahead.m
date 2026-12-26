// 首遇管线并行预编（pso_predict_rest）与后台表满时的回收（pso_pend_kick）：直接包含生产 nvn_mtl.m 调 pso_get_，着色器是现编的真 Metal 函数。期望按规则手写，不由被测实现推出：
//   ① 一次提交里第一次缺管线：先把本提交后面的绘制要的管线踢到后台（并行编），再等手头这条 → 手头这条拿到时，后面那条 B 已在后台表里（排着或编完）；
//   ② 同一提交里画到 B：从后台取（拿到计数 +1），不在提交线程现建；同一提交第二次缺管线不再往前看（踢出计数只 +1 = B 自己那次已在表里，不重复踢）；
//   ③ 后台表满、其中有编完没人取的 → 腾出一格给新踢的（回收计数 +1）；全在编 → 拒（新管线不进表，调用方照旧现建），回收计数不变；
//   ④ 后台已有 8 条在编 → 往前看照样踢（12-12 起不再有「在编满 8 条不踢」：首遇一律等之后，没踢出去的要到画到才踢、一条接一条等）：踢出计数 +2、后面那笔状态非 0。
//   ⑦（12-12）最坏从「相加」压成「取最大」：一次提交里 N = 12 条同时未就绪的首遇、每条后台编译耗时 T = 300 ms（g_pp_test_delay_us 模拟）→ 第一次缺管线把后面 11 条
//      全踢进后台并行编，逐笔取完 12 条的总等待 ≈ T（手算：12 条同时开编、都在 T 后编完），判据 < 2T = 600 ms；每笔都拿到管线、不跳（跳过标记 0、卡死阀计数不涨）。
//      反证（手算）：按改前「后台在编满 8 条不再踢」，第 9–12 条要到画到才踢、各等一个 T → 总等待 ≈ T + 4T = 1500 ms，红
//      归类（诊断 fuw_note）：第 1 笔是首遇自己投的 → (a)；后面 11 笔是前瞻投的 → (b)（取时编完了也记 (b)）
//   ⑧ 后台表满且全在编：新首遇投不进后台、提交线程上同步建 → 归 (c)
//   反证（11-02 实跑）：pso_get_vs 换回改前顺序（手头这条先等、取到就返回，往前看从没跑；马力欧派对普查 11-02 整局 0 行「parallel precompile」、第 30722 帧 61 条串行 1796 ms）
//   → ① 两项红（B 状态 0、踢出 1 条），② ③ 照过；③ 的反证按代码：改前表满一律拒，新管线不进表
//   ⑤（审计 #1565 P1-101）往前看解析后面换画布的贴图只取格式 / 采样数：图像对象（IMAGE）落在没写权限的共享贴图上时，前瞻不升级（升级经 blit() 结束手头开着的渲染遍，
//   并把升级拷贝提前到这一遍剩下的绘制之前），后面那条管线照样按 RGBA8 踢出；真正解析这个对象时才升级一次。
//   反证：前瞻换回 tex_mtl → ⑤ 前两项红（前瞻里升级 +1、对象已登记）
//   ⑨ 后面换画布的目标还没有宿主贴图，存储上又有 GPU 画过、没落回的内容（010074F013262000，v0.8.3 几何分道里中止）：前瞻不建、不登记、不落回、不开上传批，后面那条照样按
//   目标的格式 / 采样数踢出；几何分道开着时（分道 2）同样走完。对照：真正解析这个目标时落回一次（场景确实会触发落回）。反证：前瞻换回 tex_mtl → ⑨ 的不落回、不登记和对照判红（第一轮已把内容落回，分道那一轮不再中止）
//   ⑩ 逐种格式：前瞻按描述给的格式 / 采样数 / 类型 = 真正解析时建出的那张。反证：tex_peek 丢掉采样数 → ⑩ 红（写死格式的话 ⑨ 先红）
//   ⑥（12-08）往前看重放绑程序只用已加载的程序：没加载的不解析（不在提交线程上加载、现编）、不为它新建合成槽；已加载的照样往前踢。
//   反证：bind_stages 去掉 g_la_bind 分支（前瞻也走 prog_get）→ ⑥ 前两项红
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)

static unsigned failures, checks;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL setup %s:%d: %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
static int timing_on(void) { const char *e = getenv("S2A_TEST_TIMING"); return e && *e == '1'; }   // 墙钟上沿只在计时档判（S2A_TEST_TIMING=1，runtime/tests/mk/nvn_timing.mk 组；主组只判事件 / 计数）

static NSString *const source = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct VO { float4 p [[position]]; float4 a [[user(locn0)]]; };\n"
"vertex VO v0(uint i [[vertex_id]]) { VO o; o.p = float4(float(i & 1), float(i >> 1), 0, 1); o.a = float4(1); return o; }\n"
"struct F0 { float4 a [[user(locn0)]]; };\n"
"fragment float4 fa(F0 i [[stage_in]]) { return i.a; }\n"
"fragment float4 fb(F0 i [[stage_in]]) { return i.a.wzyx * 0.5; }\n";

// 管线缓存 g_pso 的键是着色器对象地址（生产里着色器对象常驻，预热放库也留骨架）。用例里的局部着色器出作用域就被释放，
//   后建的着色器可能分到同一地址、撞上旧管线键（macOS 27.2.1 上 ⑥ 的 7777 落在 ③ 的 3333 原址，前瞻判「已有管线」不踢，12-11）：
//   夹具按生产口径留住本局建的每个着色器
static NSMutableArray *g_keep_sh;
static NvShader *shader(id<MTLLibrary> lib, NSString *fn, const char *key, int stage) {
    NvShader *s = [NvShader new]; if (!g_keep_sh) g_keep_sh = [NSMutableArray new]; [g_keep_sh addObject:s]; s->stage = stage; s->fn = [lib newFunctionWithName:fn]; REQUIRE(s->fn); strlcpy(s->key, key, sizeof s->key);
    s->rf.has_user = stage == 0 ? 1 : 2; if (stage == 0) s->rf.user_out = 1u; else s->rf.user_in = 1u;
    return s;
}

// 回放和前瞻共用新键，预热读回外部键。两边都必须排除未读的顶点和普通遍禁用的混合；
// 整数附件不混合，合并遍则按另给的映射读逻辑槽，不裁剪混合状态。
static void check_key_inputs(void) {
    static typeof(S) saved; memcpy(&saved, &S, sizeof S);
    NvShader *vs = [NvShader new], *fs = [NvShader new];
    vs->rf.nv = 2; vs->rf.v[0].nvn = 2; vs->rf.v[1].nvn = 5;
    fs->rf.color_known = 1; fs->rf.color_mask = 0xd;
    uint32_t cf[8] = { MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatR32Uint, MTLPixelFormatRGBA16Float };
    S.nattr = 6; S.attr[2].stream = 3; S.attr[5].stream = 3; S.attr[1].stream = 4;
    S.stream[3].stride = 32; S.stream[4].stride = 48;
    S.color.blend_en = 0x17; S.chmask.mask = 0xfffff;
    for (int i = 0; i < 8; i++) { S.blend[i].target = i; S.blend[i].src_rgb = 2; S.blend[i].adv_normdst = 1; }
    for (int merged = 0; merged < 2; merged++) {
        pso_key a, b;
        pso_key_fill(&a, vs, fs, cf, 0, 0, 1, merged);
        VERIFY(a.attr[1].stream == 0 && a.stream[4].stride == 0 && a.attr[2].stream == 3 &&
               a.attr[5].stream == 3 && a.stream[3].stride == 32, "新键保留共用的流，去掉未读属性和流（合并 %d）", merged);
        VERIFY(a.blend_en == (merged ? 0x17 : 1) && a.chmask == (merged ? 0xfffff : 0xff0f) &&
               a.blend[0].src_rgb == 2 && a.blend[0].adv_normdst == 0 &&
               a.blend[1].src_rgb == (merged ? 2 : 0) && a.blend[2].src_rgb == (merged ? 2 : 0) &&
               a.blend[3].src_rgb == (merged ? 2 : 0) && a.blend[4].target == (merged ? 4 : 0),
               "未写附件、整数附件、关闭混合和无附件的槽（合并 %d）", merged);
        b = a; b.attr[1] = S.attr[1]; b.stream[4] = S.stream[4];
        b.chmask = S.chmask.mask; b.blend_en = S.color.blend_en;
        for (int i = 0; i < 8; i++) { b.blend[i] = S.blend[i]; b.blend[i].adv_normdst = 0; }
        pso_key_norm(&b, vs, fs, merged);
        VERIFY(!memcmp(&a, &b, sizeof a), "外部记录归一后与新键逐字节相同（合并 %d）", merged);
    }
    memcpy(&S, &saved, sizeof S);
}

int main(void) {
    @autoreleasepool {
        char user[] = "/tmp/t_pso_lookahead_XXXXXX"; int fd = mkstemp(user); REQUIRE(fd >= 0); close(fd); setenv("DM_PSO_USER", user, 1);
        char map[] = "/tmp/t_pso_lookahead_map_XXXXXX"; fd = mkstemp(map); REQUIRE(fd >= 0); close(fd); setenv("DM_NVN_SHMAP", map, 1);
        mtl_init();
        check_key_inputs();
        NSError *e = nil; id<MTLLibrary> lib = [g_dev newLibraryWithSource:source options:nil error:&e]; REQUIRE(lib);
        NvShader *vs = shader(lib, @"v0", "aaaaaaaaaaaaaaaa_b", 0), *fa = shader(lib, @"fa", "cccccccccccccccc_b", 1), *fb = shader(lib, @"fb", "dddddddddddddddd_b", 1);
        memset(&g_pass, 0, sizeof g_pass); g_pass.cfmt[0] = (uint32_t)MTLPixelFormatRGBA8Unorm; g_pass.samples = 1;
        NvProg *pa = [NvProg new]; pa->sh[0] = vs; pa->sh[1] = fa;
        NvProg *pb = [NvProg new]; pb->sh[0] = vs; pb->sh[1] = fb;

        // 本提交余下的命令：一笔绘制（程序 = pb，经序号表取）、然后结束
        static prog_t gp_b; gp_b.serial = 0x7700beefull; serial_put(gp_b.serial, pb); S.prog = &gp_b;
        static uint8_t cmds[256]; op_hdr h = {OP_DRAW, (uint32_t)(sizeof h + sizeof(p_draw))}; memcpy(cmds, &h, sizeof h);
        op_hdr end = {OP_END, (uint32_t)sizeof end}; REQUIRE(h.size + sizeof end <= sizeof cmds); memcpy(cmds + h.size, &end, sizeof end);
        g_exec_next = cmds; g_nrest = 0; g_hoist_n = 0;
        pso_key kb; pso_key_fill(&kb, vs, fb, g_pass.cfmt, 0, 0, 1, 0);

        g_sub_serial++;   // 新的一次提交
        uint64_t kick0 = g_pp_kicked, take0 = g_pp_taken;
        id ps = pso_get_(pa, nil);
        int st_b = pso_pend_state(&kb);
        VERIFY(ps && st_b != 0, "① 第一次缺管线拿到 A 时，后面那笔绘制的 B 已在后台表里（状态 %d：1 在编 / 2 编完；0 = 没往前看）", st_b);
        VERIFY(g_pp_kicked - kick0 == 2, "① 踢出 2 条：手头的 A + 往前看到的 B（实得 %llu）", (unsigned long long)(g_pp_kicked - kick0));

        S.prog = NULL; g_exec_next = NULL;   // 画到 B 那笔：往前已无命令
        uint64_t n0 = g_bp_pso_n; ps = pso_get_(pb, nil);
        VERIFY(ps && g_pp_taken - take0 == 2 && g_bp_pso_n == n0 + 1, "② B 从后台取（拿到计数 A、B 共 +%llu），建管线计数 +%llu（计的是这次取用的等待，不是现建）",
               (unsigned long long)(g_pp_taken - take0), (unsigned long long)(g_bp_pso_n - n0));
        VERIFY(g_pp_kicked - kick0 == 2, "② 同一提交第二次缺管线不再往前看、B 不重复踢（踢出计数仍 2，实得 %llu）", (unsigned long long)(g_pp_kicked - kick0));

        // ④ 后台已有 8 条在编：往前看照样踢，后面那笔不留到它自己画时再踢
        pthread_mutex_lock(&g_pp_mu);
        for (int i = 0; i < 8; i++) { int s_ = PSO_PEND_MAX - 1 - i; memset(&g_pp[s_].k, 0, sizeof g_pp[s_].k); memcpy(&g_pp[s_].k, &s_, sizeof s_); g_pp[s_].ps = nil; g_pp[s_].done = 0; g_pp[s_].stuck = 0; g_pp[s_].used = 1; }
        pthread_mutex_unlock(&g_pp_mu);
        NvShader *fx = shader(lib, @"fa", "1111111111111111_b", 1), *fy = shader(lib, @"fb", "2222222222222222_b", 1);
        NvProg *px = [NvProg new]; px->sh[0] = vs; px->sh[1] = fx; NvProg *py = [NvProg new]; py->sh[0] = vs; py->sh[1] = fy;
        static prog_t gp_y; gp_y.serial = 0x7700cafeull; serial_put(gp_y.serial, py); S.prog = &gp_y; g_exec_next = cmds;
        pso_key ky; pso_key_fill(&ky, vs, fy, g_pass.cfmt, 0, 0, 1, 0);
        g_sub_serial++; kick0 = g_pp_kicked; ps = pso_get_(px, nil);
        VERIFY(ps && pso_pend_state(&ky) != 0 && g_pp_kicked - kick0 == 2, "④ 已有 8 条在编：手头这条 + 后面那笔都踢（踢出 %llu，期望 2）、后面那笔状态 %d（期望非 0）", (unsigned long long)(g_pp_kicked - kick0), pso_pend_state(&ky));
        S.prog = NULL; g_exec_next = NULL;
        pthread_mutex_lock(&g_pp_mu); for (int i = 0; i < PSO_PEND_MAX; i++) g_pp[i].used = 0; pthread_mutex_unlock(&g_pp_mu);

        // ③ 表满：全是编完没人取的 → 回收一格
        pthread_mutex_lock(&g_pp_mu);
        for (int i = 0; i < PSO_PEND_MAX; i++) { memset(&g_pp[i].k, 0, sizeof g_pp[i].k); memcpy(&g_pp[i].k, &i, sizeof i); g_pp[i].ps = nil; g_pp[i].done = 1; g_pp[i].stuck = 0; g_pp[i].used = 1; }
        pthread_mutex_unlock(&g_pp_mu);
        NvShader *fc = shader(lib, @"fb", "eeeeeeeeeeeeeeee_b", 1); pso_key kc; pso_key_fill(&kc, vs, fc, g_pass.cfmt, 0, 0, 1, 0);
        uint64_t d0 = g_pp_dropped; pso_pend_kick(&kc, vs, fc);
        VERIFY(pso_pend_state(&kc) != 0 && g_pp_dropped == d0 + 1, "③ 表满、都编完没人取：腾出一格给新管线（回收 +%llu，新管线状态 %d）", (unsigned long long)(g_pp_dropped - d0), pso_pend_state(&kc));
        { int t = 0; id got = pso_pend_take(&kc, &t); VERIFY(got && !t, "③ 新管线编完能取到"); }
        pthread_mutex_lock(&g_pp_mu); for (int i = 0; i < PSO_PEND_MAX; i++) { g_pp[i].done = 0; g_pp[i].used = 1; } pthread_mutex_unlock(&g_pp_mu);
        NvShader *fd2 = shader(lib, @"fa", "ffffffffffffffff_b", 1); pso_key kd; pso_key_fill(&kd, vs, fd2, g_pass.cfmt, 0, 0, 1, 0);
        d0 = g_pp_dropped; pso_pend_kick(&kd, vs, fd2);
        VERIFY(pso_pend_state(&kd) == 0 && g_pp_dropped == d0, "③ 表满、全在编：拒（新管线不进表，调用方现建），不回收在编的");
        pthread_mutex_lock(&g_pp_mu); for (int i = 0; i < PSO_PEND_MAX; i++) g_pp[i].used = 0; pthread_mutex_unlock(&g_pp_mu);

        {   // ⑤ 前瞻不升级共享贴图
            static uint8_t *mem; REQUIRE(!posix_memalign((void **)&mem, 65536, 1 << 20)); memset(mem, 0, 1 << 20);
            static pool_t pool; pool = (pool_t){.magic = MAGIC('P', 'O', 'O', 'L'), .flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED, .mem = mem, .size = 1 << 20};
            nvn_be_pool_add(mem, 1 << 20);
            nvn_texdesc d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8, .width = 16, .height = 16, .depth = 1, .levels = 1};
            static tex_t t0, t1;   // 同一存储：t0 普通贴图（建出共享贴图，无写权限），t1 同描述 + IMAGE（别名键去掉 IMAGE，解析到同一张共享贴图）
            memset(&t0, 0, sizeof t0); t0.magic = MAGIC('T', 'E', 'X', 0); t0.serial = nvn_new_serial(); t0.d = d; t0.pool = &pool; t0.off = 0; t0.mem = mem; nvn_tex_layout(&t0.d, &t0.L); nvn_be_tex_init(&t0);
            t1 = t0; t1.serial = nvn_new_serial(); t1.d.flags |= NVN_TEXTURE_FLAGS_IMAGE; nvn_be_tex_init(&t1);
            nvn_be_sub_begin();
            id<MTLTexture> sh0 = tex_mtl(&t0); REQUIRE(sh0 && !(sh0.usage & MTLTextureUsageShaderWrite) && sh0.pixelFormat == MTLPixelFormatRGBA8Unorm);
            // 本提交余下的命令：换画布到 t1 → 一笔绘制（程序 pz）→ 结束
            static p_set_rt rt; memset(&rt, 0, sizeof rt); rt.n = 1; rt.color[0] = &t1;
            static uint8_t c5[1024]; size_t pl = set_rt_size(&rt); op_hdr hs = {OP_SET_RT, (uint32_t)(sizeof hs + pl)}; REQUIRE(hs.size + h.size + sizeof end <= sizeof c5);
            memcpy(c5, &hs, sizeof hs); set_rt_put(c5 + sizeof hs, &rt); memcpy(c5 + hs.size, &h, sizeof h); memcpy(c5 + hs.size + h.size, &end, sizeof end);
            NvShader *fw = shader(lib, @"fa", "3333333333333333_b", 1), *fz = shader(lib, @"fb", "4444444444444444_b", 1);
            NvProg *pw = [NvProg new]; pw->sh[0] = vs; pw->sh[1] = fw; NvProg *pz = [NvProg new]; pz->sh[0] = vs; pz->sh[1] = fz;
            static prog_t gp_z; gp_z.serial = 0x7700f00dull; serial_put(gp_z.serial, pz); S.prog = &gp_z; g_exec_next = c5; R.has_rt = 0;
            uint32_t cf5[8] = {(uint32_t)MTLPixelFormatRGBA8Unorm}; pso_key kz; pso_key_fill(&kz, vs, fz, cf5, 0, 0, 1, 0);
            uint64_t up0 = g_pfv_upgrades;
            ps = pso_get_(pw, nil);
            VERIFY(ps && g_pfv_upgrades == up0, "⑤ 前瞻解析换画布的图像对象：不升级共享贴图（升级 +%llu，期望 0）", (unsigned long long)(g_pfv_upgrades - up0));
            VERIFY(tex_get(t1.serial) == nil, "⑤ 前瞻不替图像对象登记贴图（留给真正换画布时解析）");
            VERIFY(pso_pend_state(&kz) != 0, "⑤ 后面那笔的管线照样按 RGBA8 画布踢到后台（状态 %d）", pso_pend_state(&kz));
            S.prog = NULL; g_exec_next = NULL;
            id<MTLTexture> t1m = tex_mtl(&t1);
            VERIFY(t1m && (t1m.usage & MTLTextureUsageShaderWrite) && g_pfv_upgrades == up0 + 1, "⑤ 真正解析图像对象时才升级（写权限 %d，升级 +%llu，期望 1）",
                   t1m ? !!(t1m.usage & MTLTextureUsageShaderWrite) : -1, (unsigned long long)(g_pfv_upgrades - up0));
            uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
            pthread_mutex_lock(&g_pp_mu); for (int i = 0; i < PSO_PEND_MAX; i++) g_pp[i].used = 0; pthread_mutex_unlock(&g_pp_mu);
        }

        {   // ⑨ 前瞻遇到还没有宿主贴图的目标：只看格式，不建、不填、不落回
            static uint8_t *mem; REQUIRE(!posix_memalign((void **)&mem, 65536, 1 << 20)); memset(mem, 0, 1 << 20);
            static pool_t pool; pool = (pool_t){.magic = MAGIC('P', 'O', 'O', 'L'), .flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED, .mem = mem, .size = 1 << 20};
            nvn_be_pool_add(mem, 1 << 20);
            static tex_t A, B[2], Z;   // A：先被 GPU 画过；B：同一存储、另一种格式，两轮各一个；Z：深度目标
            #define MK9(T, F, W, H, OFF) do { memset(&(T), 0, sizeof(T)); (T).magic = MAGIC('T', 'E', 'X', 0); (T).serial = nvn_new_serial(); \
                (T).d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D, .format = (F), .width = (W), .height = (H), .depth = 1, .levels = 1}; (T).pool = &pool; (T).off = (OFF); (T).mem = mem + (OFF); \
                nvn_tex_layout(&(T).d, &(T).L); nvn_be_tex_init(&(T)); } while (0)
            MK9(A, NVN_FORMAT_RGBA8, 64, 64, 0); MK9(Z, NVN_FORMAT_DEPTH32F, 64, 64, 512 << 10);
            nvn_be_sub_begin(); REQUIRE(tex_mtl(&A)); gpw_mark(&A, 0, 0, 1, 0, 0, 0, 0); { uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); }
            nvn_be_sub_begin();
            for (int lane = 0; lane < 2; lane++) {
                tex_t *T = &B[lane]; MK9(*T, lane ? NVN_FORMAT_RG16F : NVN_FORMAT_R32F, 64, 64, 0); MTLPixelFormat want = lane ? MTLPixelFormatRG16Float : MTLPixelFormatR32Float;
                static p_set_rt rt; memset(&rt, 0, sizeof rt); rt.n = 1; rt.color[0] = T; rt.depth = &Z;
                static uint8_t c9[1024]; size_t pl = set_rt_size(&rt); op_hdr hs = {OP_SET_RT, (uint32_t)(sizeof hs + pl)}; REQUIRE(hs.size + h.size + sizeof end <= sizeof c9);
                memcpy(c9, &hs, sizeof hs); set_rt_put(c9 + sizeof hs, &rt); memcpy(c9 + hs.size, &h, sizeof h); memcpy(c9 + hs.size + h.size, &end, sizeof end);
                NvShader *fw = shader(lib, @"fa", lane ? "9999999999999991_b" : "9999999999999990_b", 1), *fz = shader(lib, @"fb", lane ? "9999999999999993_b" : "9999999999999992_b", 1);
                NvProg *pw = [NvProg new]; pw->sh[0] = vs; pw->sh[1] = fw; NvProg *pz = [NvProg new]; pz->sh[0] = vs; pz->sh[1] = fz;
                static prog_t gp_9[2]; gp_9[lane].serial = 0x7700f009ull + (uint64_t)lane; serial_put(gp_9[lane].serial, pz); S.prog = &gp_9[lane]; g_exec_next = c9; R.has_rt = 0;
                uint32_t cf9[8] = {(uint32_t)want}; pso_key kz; pso_key_fill(&kz, vs, fz, cf9, (uint32_t)MTLPixelFormatDepth32Float, 0, 1, 0);
                uint64_t land0 = g_land_calls; uint32_t na0 = g_alias.n; int up0 = g_up_cb != nil; g_sub_serial++;
                int rl = g_rlane, ga = g_gr.active; if (lane) { g_gr.active = 1; g_rlane = 2; }
                ps = pso_get_(pw, nil);
                g_rlane = rl; g_gr.active = ga;
                VERIFY(ps && g_land_calls == land0 && (g_up_cb != nil) == up0, "⑨ %s前瞻：不落回（+%llu，期望 0）、不开上传批（%d，期望 %d）", lane ? "几何分道里" : "", (unsigned long long)(g_land_calls - land0), g_up_cb != nil, up0);
                VERIFY(tex_get(T->serial) == nil && tex_get(Z.serial) == nil && g_alias.n == na0, "⑨ 不建、不登记目标贴图（共享表 %u，期望 %u）", g_alias.n, na0);
                VERIFY(pso_pend_state(&kz) != 0, "⑨ 后面那笔的管线照样按目标格式 %lu + 深度踢到后台（状态 %d，期望非 0）", (unsigned long)want, pso_pend_state(&kz));
                S.prog = NULL; g_exec_next = NULL;
            }
            uint64_t land0 = g_land_calls; id<MTLTexture> bm = tex_mtl(&B[0]);
            VERIFY(bm && bm.pixelFormat == MTLPixelFormatR32Float && g_land_calls == land0 + 1, "⑨ 对照：真正解析时才落回（+%llu，期望 1）", (unsigned long long)(g_land_calls - land0));
            uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
            pthread_mutex_lock(&g_pp_mu); for (int i = 0; i < PSO_PEND_MAX; i++) g_pp[i].used = 0; pthread_mutex_unlock(&g_pp_mu);
            #undef MK9
        }

        {   // ⑩ 前瞻按描述给的格式 / 采样数 / 类型，逐种格式与真正解析时建出的贴图一致（不一致 = 预编的管线键对不上，白编、画到时照样等）。
            //   期望值取自真正解析（tex_mtl）建出的那张，不取自 tex_peek 走的描述路。覆盖全部格式编号 × 普通 / 4 采样；两边都建不出的不算
            int same = 0, diff = 0, none = 0, ms = 0, depth = 0, srgb = 0; char bad[400] = "";
            static uint8_t *mem; REQUIRE(!posix_memalign((void **)&mem, 65536, 4 << 20)); memset(mem, 0, 4 << 20);
            static pool_t pool; pool = (pool_t){.magic = MAGIC('P', 'O', 'O', 'L'), .flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED, .mem = mem, .size = 4 << 20}; nvn_be_pool_add(mem, 4 << 20);
            nvn_be_sub_begin(); static tex_t TT[2][NVN_FORMAT_BGRA8_SRGB + 1];
            for (int m = 0; m < 2; m++) for (int f = 1; f <= NVN_FORMAT_BGRA8_SRGB; f++) @autoreleasepool { tex_t *T = &TT[m][f]; T->magic = MAGIC('T', 'E', 'X', 0); T->serial = nvn_new_serial();
                T->d = (nvn_texdesc){.target = m ? NVN_TEXTURE_TARGET_2D_MULTISAMPLE : NVN_TEXTURE_TARGET_2D, .format = f, .width = 64, .height = 64, .depth = 1, .levels = 1, .samples = m ? 4 : 0}; T->pool = &pool; T->mem = mem;
                nvn_tex_layout(&T->d, &T->L); if (!T->L.size || T->L.size > 4 << 20) { none++; continue; } nvn_be_tex_init(T);
                { MTLTextureDescriptor *d = tex_desc_fit(T, 0, rs_fit_tex(T)); if (!d || (m && mtl_fmt_block(d.pixelFormat))) { none++; continue; } }   // 块压缩格式没有多采样目标
                id<MTLTexture> pk = tex_peek(T); int reg = tex_get(T->serial) != nil; uint32_t pf = (uint32_t)pk.pixelFormat, sc = (uint32_t)pk.sampleCount, ty = (uint32_t)pk.textureType; int had = pk != nil;
                id<MTLTexture> real = tex_mtl(T); if (!real && !had) { none++; continue; }
                int ok = real && had && !reg && pf == real.pixelFormat && sc == real.sampleCount && ty == real.textureType;
                if (ok) { same++; ms += sc > 1; depth += real.pixelFormat >= MTLPixelFormatDepth16Unorm && real.pixelFormat <= MTLPixelFormatX24_Stencil8; srgb += (f == NVN_FORMAT_BGRA8_SRGB || f == NVN_FORMAT_BGRX8_SRGB || f == NVN_FORMAT_BPTC_UNORM_SRGB || f == NVN_FORMAT_RGBA8_SRGB || f == NVN_FORMAT_RGBA_DXT1_SRGB || f == NVN_FORMAT_RGBA_DXT3_SRGB || f == NVN_FORMAT_RGBA_DXT5_SRGB || f == NVN_FORMAT_RGBX8_SRGB || f == NVN_FORMAT_RGB_DXT1_SRGB); }
                else { diff++; size_t n = strlen(bad); snprintf(bad + n, sizeof bad - n, " %d%s：%u/%u/%u 真 %lu/%lu/%lu", f, m ? "(4x)" : "", pf, sc, ty, (unsigned long)real.pixelFormat, (unsigned long)real.sampleCount, (unsigned long)real.textureType); } }
            uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull));
            VERIFY(!diff && same > 60 && ms > 10 && depth >= 4 && srgb > 4, "⑩ 前瞻给的格式 / 采样数 / 类型与真正建出的一致：一致 %d（其中多采样 %d、深度 %d、sRGB %d），不一致 %d（期望 0），两边都建不出 %d%s", same, ms, depth, srgb, diff, none, bad);
        }

        {   // ⑥ 前瞻重放绑程序：没加载的程序不解析（不在提交线程上加载 / 现编）、不为它新建合成槽；已加载的照样往前踢
            static uint8_t zc[0x880]; static prog_t gu; memset(&gu, 0, sizeof gu); gu.magic = MAGIC('P', 'R', 'O', 'G'); gu.nstage = 1; gu.sd[0].control = zc; gu.serial = 0x7700dead01ull;
            NvProg *pv = [NvProg new]; pv->sh[0] = vs; pv->smask = 1; static prog_t gv; memset(&gv, 0, sizeof gv); gv.magic = MAGIC('P', 'R', 'O', 'G'); gv.serial = 0x7700dead02ull; serial_put(gv.serial, pv);
            NvShader *fl = shader(lib, @"fb", "7777777777777777_b", 1); NvProg *pl = [NvProg new]; pl->sh[0] = vs; pl->sh[1] = fl;
            static prog_t gl; memset(&gl, 0, sizeof gl); gl.magic = MAGIC('P', 'R', 'O', 'G'); gl.serial = 0x7700dead03ull; serial_put(gl.serial, pl);
            static uint8_t c6[512]; size_t o6 = 0;
            #define PUT_BIND(pp, stg) do { op_hdr hb = {OP_BIND_PROGRAM, (uint32_t)(sizeof hb + sizeof(p_bind_program_id))}; p_bind_program_id bi = {(pp), (pp)->serial, (stg), 0}; \
                memcpy(c6 + o6, &hb, sizeof hb); memcpy(c6 + o6 + sizeof hb, &bi, sizeof bi); o6 += hb.size; } while (0)
            PUT_BIND(&gu, 0x1f); memcpy(c6 + o6, &h, sizeof h); o6 += h.size;                          // 绑没加载的整程序 → 画
            PUT_BIND(&gv, 0x1); PUT_BIND(&gu, 0x2); memcpy(c6 + o6, &h, sizeof h); o6 += h.size;     // 按阶段绑：顶点已加载、片元没加载 → 要合成 → 画
            PUT_BIND(&gl, 0x1f); memcpy(c6 + o6, &h, sizeof h); o6 += h.size;                          // 绑已加载的整程序 → 画
            #undef PUT_BIND
            REQUIRE(o6 + sizeof end <= sizeof c6); memcpy(c6 + o6, &end, sizeof end);
            NvShader *f6 = shader(lib, @"fa", "8888888888888888_b", 1); NvProg *p6 = [NvProg new]; p6->sh[0] = vs; p6->sh[1] = f6;
            pso_key kl; pso_key_fill(&kl, vs, fl, g_pass.cfmt, 0, 0, 1, 0);
            int ncp0 = g_bind_cache.ncp, nx0 = g_bind_cache.next;
            S.prog = NULL; g_exec_next = c6; R.has_rt = 0; g_sub_serial++;
            ps = pso_get_(p6, nil);
            VERIFY(ps && serial_get(gu.serial) == nil, "⑥ 前瞻绑没加载的程序：不解析它（序号表里仍没有，期望 nil）");
            VERIFY(g_bind_cache.ncp == ncp0 && g_bind_cache.next == nx0, "⑥ 前瞻遇到没加载的阶段：不新建合成槽（环 %d→%d、轮转 %d→%d，期望不变）", ncp0, g_bind_cache.ncp, nx0, g_bind_cache.next);
            VERIFY(pso_pend_state(&kl) != 0, "⑥ 同一前瞻里已加载的程序照样往前踢（状态 %d，期望非 0）", pso_pend_state(&kl));
            S.prog = NULL; g_exec_next = NULL;
            pthread_mutex_lock(&g_pp_mu); for (int i = 0; i < PSO_PEND_MAX; i++) g_pp[i].used = 0; pthread_mutex_unlock(&g_pp_mu);
        }

        {   // ⑦ N 条同时未就绪的首遇：并行编，总等待接近最慢那一条（不是 N 条相加）
            enum { N = 12 }; const unsigned T_US = 300000; const double T_MS = T_US / 1000.0;
            NSMutableString *src = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal;\nstruct F0 { float4 a [[user(locn0)]]; };\n"];
            for (int i = 0; i < N; i++) [src appendFormat:@"fragment float4 f7_%d(F0 i [[stage_in]]) { return i.a * %d.0; }\n", i, i + 2];
            id<MTLLibrary> l7 = [g_dev newLibraryWithSource:src options:nil error:&e]; REQUIRE(l7);
            NvProg *p7[N]; static prog_t g7[N]; pso_key k7[N];
            for (int i = 0; i < N; i++) {
                char key[24]; snprintf(key, sizeof key, "7%015x_b", i + 1);
                NvShader *f = shader(l7, [NSString stringWithFormat:@"f7_%d", i], key, 1);
                p7[i] = [NvProg new]; p7[i]->sh[0] = vs; p7[i]->sh[1] = f;
                memset(&g7[i], 0, sizeof g7[i]); g7[i].magic = MAGIC('P', 'R', 'O', 'G'); g7[i].serial = 0x7700770000ull + (uint64_t)i; serial_put(g7[i].serial, p7[i]);
                pso_key_fill(&k7[i], vs, f, g_pass.cfmt, 0, 0, 1, 0);
            }
            // 本提交：绑 1 号程序 → 画 → 绑 2 号 → 画 → … → 绑 N-1 号 → 画 → 结束（0 号是手头那笔，由下面直接取）
            static uint8_t c7[16384]; size_t o7 = 0, after[N]; after[0] = 0;
            for (int i = 1; i < N; i++) {
                op_hdr hb = {OP_BIND_PROGRAM, (uint32_t)(sizeof hb + sizeof(p_bind_program_id))}; p_bind_program_id bi = {&g7[i], g7[i].serial, 0x1f, 0};
                REQUIRE(o7 + hb.size + h.size + sizeof end <= sizeof c7);
                memcpy(c7 + o7, &hb, sizeof hb); memcpy(c7 + o7 + sizeof hb, &bi, sizeof bi); o7 += hb.size;
                memcpy(c7 + o7, &h, sizeof h); o7 += h.size; after[i] = o7;
            }
            memcpy(c7 + o7, &end, sizeof end);
            pthread_mutex_lock(&g_pp_mu); for (int i = 0; i < PSO_PEND_MAX; i++) g_pp[i].used = 0; pthread_mutex_unlock(&g_pp_mu);
            S.prog = NULL; R.has_rt = 0; g_sub_serial++; g_pp_test_delay_us = T_US;
            uint64_t to0 = g_pp_timeouts; int got = 0, skipped = 0; double each[N]; int cls[N];
            uint64_t t0 = bp_now();
            for (int i = 0; i < N; i++) {   // 提交线程逐笔走：第 i 笔取管线时，回放游标停在它之后
                g_exec_next = i + 1 < N ? c7 + after[i] : NULL; g_first_skipped = 0; g_fuw_last = -1;
                uint64_t ti = bp_now(); id pi = pso_get_(p7[i], nil); each[i] = (bp_now() - ti) / 1e6; cls[i] = g_fuw_last;
                got += pi != nil; skipped += g_first_skipped;
                if (i == 0) { int queued = 0; for (int j = 1; j < N; j++) queued += pso_pend_state(&k7[j]) != 0 || hm_get_id(&g_pso, &k7[j]) != nil;
                    VERIFY(queued == N - 1, "⑦ 第一次缺管线后，本提交后面 %d 条都已在后台（实得 %d 条）", N - 1, queued); }
            }
            double total = (bp_now() - t0) / 1e6;
            g_pp_test_delay_us = 0; S.prog = NULL; g_exec_next = NULL;
            printf("⑦ 读数：N = %d，T = %.0f ms，总等待 %.0f ms（第 1 笔 %.0f ms，其余最长 %.0f ms）\n", N, T_MS, total, each[0],
                   ({ double m = 0; for (int i = 1; i < N; i++) if (each[i] > m) m = each[i]; m; }));
            VERIFY(got == N && skipped == 0 && g_pp_timeouts == to0, "⑦ %d 笔都拿到管线、不跳（拿到 %d、跳过 %d、卡死阀 +%llu）", N, got, skipped, (unsigned long long)(g_pp_timeouts - to0));
            { int nb = 0; for (int i = 1; i < N; i++) nb += cls[i] == FUW_LATE;
              VERIFY(cls[0] == FUW_MISS && nb == N - 1, "⑦ 归类：第 1 笔 (a) 前瞻没预测到（实得 %s）、后面 %d 笔都是 (b) 前瞻投的（实得 %d 笔）", cls[0] >= 0 ? g_fuw_tag[cls[0]] : "无", N - 1, nb); }
            VERIFY(total >= T_MS * 0.9 && (!timing_on() || total < 2 * T_MS), "⑦ 总等待 %.0f ms：接近单条 T = %.0f ms、< 2T = %.0f ms（N 条相加会是 %.0f ms）", total, T_MS, 2 * T_MS, N * T_MS);
            pthread_mutex_lock(&g_pp_mu); for (int i = 0; i < PSO_PEND_MAX; i++) g_pp[i].used = 0; pthread_mutex_unlock(&g_pp_mu);
        }

        {   // ⑧ 归类 (c)：后台表满、全在编（回收不了）→ 新首遇投不进后台，在提交线程上同步建，记 (c)；拿到管线、不跳
            pthread_mutex_lock(&g_pp_mu);
            for (int i = 0; i < PSO_PEND_MAX; i++) { memset(&g_pp[i].k, 0, sizeof g_pp[i].k); memcpy(&g_pp[i].k, &i, sizeof i); g_pp[i].ps = nil; g_pp[i].done = 0; g_pp[i].stuck = 0; g_pp[i].used = 1; }
            pthread_mutex_unlock(&g_pp_mu);
            NvShader *f8 = shader(lib, @"fb", "8888000088880000_b", 1); NvProg *p8 = [NvProg new]; p8->sh[0] = vs; p8->sh[1] = f8;
            pso_key k8; pso_key_fill(&k8, vs, f8, g_pass.cfmt, 0, 0, 1, 0);
            S.prog = NULL; g_exec_next = NULL; g_sub_serial++; g_fuw_last = -1; g_first_skipped = 0;
            id got8 = pso_get_(p8, nil);
            VERIFY(got8 && !g_first_skipped && pso_pend_state(&k8) == 0 && g_fuw_last == FUW_FULL, "⑧ 后台表满：同步建、拿到管线、不进表，归 (c)（实得 %s）", g_fuw_last >= 0 ? g_fuw_tag[g_fuw_last] : "无");
            pthread_mutex_lock(&g_pp_mu); for (int i = 0; i < PSO_PEND_MAX; i++) g_pp[i].used = 0; pthread_mutex_unlock(&g_pp_mu);
            fuw_report(atomic_load(&g_cur_frame));   // 只为日志里看得到两行汇总的样子（不判）
        }

        unlink(user); unlink(map);
    }
    if (failures) { printf("✗ t_nvn_pso_lookahead：%u 项里 %u 项不符\n", checks, failures); return 1; }   // 原生门禁按「✓ t_ / ✗ t_」逐组判
    printf("✓ t_nvn_pso_lookahead：%u 项全过（第一次缺管线先往前看、后面的从后台取；在编 8 条照样往前踢；表满回收编完没人取的；前瞻不升级共享贴图、不建还没有的目标；N 条首遇并行、总等待 < 2T）\n", checks); return 0;
}
