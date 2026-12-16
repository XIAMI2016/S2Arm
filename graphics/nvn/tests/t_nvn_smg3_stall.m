// 斯普拉遁3 停帧两件（10-26）：直接包含生产 nvn_mtl.m。期望按规则手写，不由被测实现推出：
//   ① tex_fit：着色器声明立方体数组、贴图是单个立方体 → 一个立方体的立方体数组视图（类型 CubeArray、arrayLength 1），同 Ryujinx GetTargetTexture；
//      3D 贴图进立方体槽 → nil（调用方绑声明类型的零贴图，不再照原样绑）
//   ② 首遇一律不跳（12-12）：pso_pend_take 只等这一条，不论目标状态（原先可丢的绘制单条 150 ms / 每帧 100 ms 截断即跳）；后台 400 ms 后才编完 → 等到编完、拿到那份管线、不标超时
//   ⑤ 已删的首遇跳过不复活：没有颜色 / 深度目标、着色器不写存储（原先最该跳的那种）也等到编完
//   ⑥ 唯一上限是卡死阀（DM_NVN_PSO_UNSAFE_WAIT_MS）：上限 300 ms、管线一直不编完 → 约 300 ms 返回、标超时、卡死阀计数 +1、记 stuck；⑥b 等满过一次的管线之后立即返回，编完后照常取到
//   「立即返回」按生产计数判，不按墙钟（原判 < 20 ms：负载高时被抢占就假红）：g_pp_wait_n = pso_pend_take 进入等编完的次数，立即返回的不涨。
//     「约 300 ms」「≥ 350 ms」是产品承诺的时限，照旧量墙钟
//   反证：改前的 nvn_mtl.m pso_pend_take 有第三个参数 may_skip（本单测编不过）；把 may_skip = 1 那条路（150 ms 截断）接回 → ② 红（约 150 ms 返回、没拿到）
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)

static unsigned failures, checks;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL setup %s:%d: %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

int main(void) {
    @autoreleasepool {
        mtl_init();
        g_treg = calloc(4, sizeof *g_treg); g_ntreg = 4;
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        id<MTLTexture> cube = [g_dev newTextureWithDescriptor:cd]; REQUIRE(cube);
        uint64_t rid = 0; id<MTLTexture> v = tex_fit(1, cube, MTLTextureTypeCubeArray, NVN_DPF_FLOAT, &rid);
        VERIFY(v && v.textureType == MTLTextureTypeCubeArray && v.arrayLength == 1 && v.mipmapLevelCount == cube.mipmapLevelCount && rid,
               "① 立方体读作立方体数组：一个立方体的立方体数组视图（实得 类型 %lu、%lu 个立方体、%lu 级）", (unsigned long)v.textureType, (unsigned long)v.arrayLength, (unsigned long)v.mipmapLevelCount);
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new]; d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm; d3.width = d3.height = d3.depth = 4;
        id<MTLTexture> t3 = [g_dev newTextureWithDescriptor:d3]; REQUIRE(t3);
        VERIFY(!tex_fit(2, t3, MTLTextureTypeCube, NVN_DPF_FLOAT, &rid), "① 3D 进立方体槽：没有视图（调用方绑零贴图）");
        VERIFY(!tex_fit(2, t3, MTLTextureType2D, NVN_DPF_FLOAT, &rid), "① 3D 进 2D 槽（动森 48 小时内 9 次）：没有视图，同 Ryujinx 不绑（调用方绑零贴图）");

        // ③ 多重采样声明（PR #490）：反射认出 texture2d_ms / _ms_array；多重采样贴图进自己的槽类型相同、不当不符；哑贴图能建出（私有、4 采样）
        nvn_refl rf; char err[200] = "";
        NSDictionary *j = @{ @"route": @"B", @"bindings": @[ @{ @"kind": @"tex", @"reg": @1, @"arg_id": @0, @"msl_name": @"fp_t0", @"msl_type": @"texture2d_ms<float>" },
                                                          @{ @"kind": @"tex", @"reg": @2, @"arg_id": @1, @"msl_name": @"fp_t1", @"msl_type": @"texture2d_ms_array<uint>" } ] };
        REQUIRE(!nvn_refl_from_json(j, &rf, err, sizeof err));
        VERIFY(rf.b[0].dtt == MTLTextureType2DMultisample && rf.b[1].dtt == MTLTextureType2DMultisampleArray && rf.b[1].dpf == NVN_DPF_UINT,
               "③ 反射：texture2d_ms → 2DMS、texture2d_ms_array<uint> → 2DMSArray + uint（实得 %d %d）", rf.b[0].dtt, rf.b[1].dtt);
        id<MTLTexture> zm = dummy_tex(MTLTextureType2DMultisample, NVN_DPF_FLOAT), za = dummy_tex(MTLTextureType2DMultisampleArray, NVN_DPF_UINT), z1 = dummy_tex(MTLTextureType1D, NVN_DPF_UINT);
        VERIFY(zm.textureType == MTLTextureType2DMultisample && za.textureType == MTLTextureType2DMultisampleArray && z1.textureType == MTLTextureType1D && za != z1,
               "③ 多重采样哑贴图建得出，2DMSArray（类型 8）不再与 1D 共用一格");
        id<MTLTexture> zc = tex_fit(1, [g_dev newTextureWithDescriptor:[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO]], MTLTextureTypeCube, NVN_DPF_UINT, &rid);
        VERIFY(zc && zc.textureType == MTLTextureTypeCube && zc.pixelFormat == MTLPixelFormatRGBA32Uint, "③ 2D 进 uint 立方体槽：零立方体按声明的 uint 类（PR #490，原先恒 float）");

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        id<MTLLibrary> lib = [g_dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nvertex float4 v(uint i [[vertex_id]]) { return float4(0,0,0,1); }\nfragment float4 f() { return float4(1); }\n" options:nil error:nil]; REQUIRE(lib);
        pd.vertexFunction = [lib newFunctionWithName:@"v"]; pd.fragmentFunction = [lib newFunctionWithName:@"f"]; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> real = [g_dev newRenderPipelineStateWithDescriptor:pd error:nil]; REQUIRE(real);

        // ② 首遇只等这一条：后台 400 ms 后才编完（> 原单条上限 150 ms、> 原每帧预算 100 ms）→ 等待 ≥ 350 ms、拿到 real、不标超时、表项释放
        pso_key k; memset(&k, 0x5a, sizeof k);
        pthread_mutex_lock(&g_pp_mu); g_pp[0].k = k; g_pp[0].ps = nil; g_pp[0].done = 0; g_pp[0].stuck = 0; g_pp[0].used = 1; pthread_mutex_unlock(&g_pp_mu);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 400 * (int64_t)NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            pthread_mutex_lock(&g_pp_mu); g_pp[0].ps = real; g_pp[0].done = 1; pthread_cond_broadcast(&g_pp_cv); pthread_mutex_unlock(&g_pp_mu); });
        int late = 0; uint64_t t0 = bp_now(); id ps = pso_pend_take(&k, &late); double ms = (bp_now() - t0) / 1e6;
        VERIFY(ps == real && !late && ms >= 350 && !g_pp[0].used, "② 首遇等到编完拿到管线、不跳（实得 %.0f ms、超时 %d、拿到 %d）", ms, late, ps == real);

        // ⑤ 原先最该跳的那种（没有颜色 / 深度目标、着色器不写存储：skip_safe 为真）走生产取管线 pso_get_：后台每条编译先睡 400 ms（g_pp_test_delay_us，
        //    > 原每帧预算 100 ms）→ pso_get_ 等到编完拿到管线、不置跳过标记（改前：first_skip_ok 等满本帧 100 ms 预算后返回 nil 跳过）
        atomic_fetch_add(&g_cur_frame, 1);
        REQUIRE(R.rt.n == 0 && !R.rt.depth && skip_safe(NULL, NULL));
        {
            NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\nstruct VO { float4 p [[position]]; float4 a [[user(locn0)]]; };\n"
                "vertex VO v5(uint i [[vertex_id]]) { VO o; o.p = float4(float(i & 1), float(i >> 1), 0, 1); o.a = float4(1); return o; }\n"
                "struct F0 { float4 a [[user(locn0)]]; };\nfragment float4 f5(F0 i [[stage_in]]) { return i.a * 0.25; }\n";
            id<MTLLibrary> l5 = [g_dev newLibraryWithSource:src options:nil error:nil]; REQUIRE(l5);
            NvShader *vs = [NvShader new]; vs->stage = 0; vs->fn = [l5 newFunctionWithName:@"v5"]; strlcpy(vs->key, "5555aaaa5555aaaa_b", sizeof vs->key); vs->rf.has_user = 1; vs->rf.user_out = 1u;
            NvShader *fs = [NvShader new]; fs->stage = 1; fs->fn = [l5 newFunctionWithName:@"f5"]; strlcpy(fs->key, "5555bbbb5555bbbb_b", sizeof fs->key); fs->rf.has_user = 2; fs->rf.user_in = 1u;
            REQUIRE(vs->fn && fs->fn);
            NvProg *pr = [NvProg new]; pr->sh[0] = vs; pr->sh[1] = fs;
            memset(&g_pass, 0, sizeof g_pass); g_pass.cfmt[0] = (uint32_t)MTLPixelFormatRGBA8Unorm; g_pass.samples = 1;
            S.prog = NULL; g_exec_next = NULL; g_sub_serial++;
            g_pp_test_delay_us = 400000; g_first_skipped = 0; uint64_t to0 = g_pp_timeouts;
            t0 = bp_now(); id got = pso_get_(pr, nil); ms = (bp_now() - t0) / 1e6;
            g_pp_test_delay_us = 0;
            VERIFY(got && !g_first_skipped && g_pp_timeouts == to0 && ms >= 350, "⑤ 可丢目标上的首遇（生产 pso_get_）：等到编完拿到管线、不跳（实得 %.0f ms、拿到 %d、跳过标记 %d）", ms, got != nil, g_first_skipped);
        }

        // ⑥ 卡死阀（DM_NVN_PSO_UNSAFE_WAIT_MS，缺省 10000）：上限 300 ms、管线一直不编完 → 约 300 ms 返回、标超时、卡死阀计数 +1、记 stuck，调用方跳过并报红
        setenv("DM_NVN_PSO_UNSAFE_WAIT_MS", "300", 1); g_pso_unsafe_ms = -1; atomic_fetch_add(&g_cur_frame, 1);
        pso_key k5; memset(&k5, 0x55, sizeof k5);
        pthread_mutex_lock(&g_pp_mu); g_pp[4].k = k5; g_pp[4].ps = nil; g_pp[4].done = 0; g_pp[4].stuck = 0; g_pp[4].used = 1; pthread_mutex_unlock(&g_pp_mu);
        uint64_t to0 = g_pp_timeouts; late = 0; t0 = bp_now(); ps = pso_pend_take(&k5, &late); ms = (bp_now() - t0) / 1e6;
        VERIFY(!ps && late == 1 && g_pp[4].stuck && g_pp_timeouts == to0 + 1 && ms >= 280 && ms < 1500, "⑥ 等满卡死阀 300 ms 仍没编完：返回、标超时、记 stuck、计数 +%llu（实得 %.0f ms）", (unsigned long long)(g_pp_timeouts - to0), ms);
        // ⑥b 同一管线等满过卡死阀（编译服务卡在它上面）：之后立即返回、不再各等 300 ms（10-27：同一管线连等 3 次 10 秒 = 31 秒停帧）；编完后照常取到
        uint64_t pw0 = g_pp_wait_n; late = 0; t0 = bp_now(); ps = pso_pend_take(&k5, &late); ms = (bp_now() - t0) / 1e6;
        VERIFY(!ps && late == 1 && g_pp_wait_n == pw0 && g_pp_timeouts == to0 + 1, "⑥b 等满过卡死阀的管线：再来立即返回（进入等待 %llu 次，期望 0；用时 %.1f ms 仅供参考）、标超时（类 %d）、计数不再涨", (unsigned long long)(g_pp_wait_n - pw0), ms, late);
        pthread_mutex_lock(&g_pp_mu); g_pp[4].ps = real; g_pp[4].done = 1; pthread_cond_broadcast(&g_pp_cv); pthread_mutex_unlock(&g_pp_mu);
        late = 0; ps = pso_pend_take(&k5, &late);
        VERIFY(ps == real && !late, "⑥b 编完后取到那份管线");
    }
    if (failures) { printf("✗ t_nvn_smg3_stall：%u / %u 项不过\n", failures, checks); return 1; }
    printf("✓ t_nvn_smg3_stall：%u 项全过（立方体→立方体数组视图、首遇只等这一条不跳、卡死阀封顶）\n", checks);
    return 0;
}
