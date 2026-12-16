// 计算派发绑定常量缓冲时走 GPU 拷贝路（cbuf_pad_alloc gpu_src）：拷贝编进共用编码器，派发要排在拷贝之后（#2347）。
// 现场：一款平台动作游戏的计算着色器按常量缓冲 3 的 {x, w} 决定每条线程循环几圈。那段常量缓冲在本次提交里还有排着的 GPU 写，
//   宿主按命令顺序在 GPU 上把它拷进暂存块；Metal 4 的 dispatch 是 dispatch_enc（屏障）→ encode_args（这里编拷贝）→ 派发，
//   拷贝与派发之间没有屏障，同一编码器里 Metal 4 不排先后，派发读到暂存块里的旧数据（约 11 亿圈），GPU 挂住、整台 Mac 卡死。
// 夹具：核 cb_reader 把常量缓冲 3 的头 16 字节原样写到存储缓冲 0；绑定只给 16 字节、反射说读 256 字节（cb_ext）→ 补零副本；
//   gw_put 把那段内存记成「GPU 还有写没落地」→ 副本走 GPU 拷贝。
//   ① GPU 读到的就是常量缓冲的内容（拷贝落地后才派发）
//   ② Metal 4 共用编码器：派发前因绑定期间的拷贝补了 1 道屏障（g_disp_copy_bar 1），且这次派发前后的屏障数比只有 dispatch_enc 那道多一道
//   ③ Metal 3：拷贝结束共用编码器、派发重来，不走 ② 的屏障（g_disp_copy_bar 0），结果同样对
//   负对照：去掉 nvn_mtl.m dispatch 里「绑定期间编了拷贝就补屏障」那段 → Metal 4 ① ② 都不过（11-29 M1 Pro 实测：派发读到暂存块旧数据）
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)
#include <sys/wait.h>

enum { POOL_SIZE = 65536, CB_OFFSET = 4096, OUT_OFFSET = 8192, ROUNDS = 16 };
static unsigned failures, checks;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL setup %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) failures++; \
    printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

static NSString *const source = @"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct Cb { uint4 v[16]; };\n"
"struct Args { constant Cb *cb [[id(0)]]; device uint4 *out [[id(1)]]; };\n"
"kernel void cb_reader(constant Args &a [[buffer(0)]], uint t [[thread_position_in_grid]]) { if (t == 0) a.out[0] = a.cb->v[0]; }\n";

static NvShader *fixture(id<MTLLibrary> library) {
    NvShader *shader = [NvShader new]; shader->stage = 5;
    shader->fn = [library newFunctionWithName:@"cb_reader"]; REQUIRE(shader->fn);
    shader->ae = [shader->fn newArgumentEncoderWithBufferIndex:0]; REQUIRE(shader->ae);
    shader->arg_len = shader->ae.encodedLength; REQUIRE(shader->arg_len >= 16 && !(shader->arg_len % sizeof(uint64_t)));
    NSDictionary *reflection = @{ @"route": @"B", @"threadgroup_size": @[@1, @1, @1], @"bindings": @[
        @{ @"kind": @"cbuf", @"reg": @3, @"arg_id": @0 },
        @{ @"kind": @"sbuf", @"reg": @0, @"arg_id": @1, @"rw": @YES } ] };
    char error[512]; REQUIRE(!nvn_refl_from_json(reflection, &shader->rf, error, sizeof error));
    shader->cb_ext[3] = 256;   // 读的范围比绑定长：要补零副本（cbuf_pad_alloc）
    return shader;
}

static int child(int metal3) {
    alarm(60);
    mtl_init();
    REQUIRE(g_m3 == metal3 && !dispatch_own());
    NSError *error = nil;
    MTLCompileOptions *options = [MTLCompileOptions new]; options.languageVersion = MTLLanguageVersion2_3;
    id<MTLLibrary> library = [g_dev newLibraryWithSource:source options:options error:&error];
    if (!library) fprintf(stderr, "MSL compile: %s\n", error.localizedDescription.UTF8String);
    REQUIRE(library);
    NvShader *shader = fixture(library);
    prog_t program; memset(&program, 0, sizeof program); program.magic = MAGIC('P', 'R', 'O', 'G'); program.serial = nvn_new_serial();
    NvProg *p = [NvProg new]; p->sh[5] = shader; serial_put(program.serial, p);
    uint8_t *mem = NULL; REQUIRE(!posix_memalign((void **)&mem, 16384, POOL_SIZE)); memset(mem, 0, POOL_SIZE);
    nvn_be_pool_add(mem, POOL_SIZE);
    uint64_t cb = (uint64_t)(uintptr_t)(mem + CB_OFFSET), out = (uint64_t)(uintptr_t)(mem + OUT_OFFSET);
    unsigned wrong = 0, extra_bar = 0; uint64_t bar0 = g_disp_copy_bar;
    for (unsigned r = 0; r < ROUNDS; r++) {
        const uint32_t want[4] = {0x1000u + r, 0x2000u + r, 0x3000u + r, 0x4000u + r};
        memcpy(mem + CB_OFFSET, want, 16); memset(mem + OUT_OFFSET, 0xa5, 16);
        nvn_be_sub_begin();
        gw_put(cb, cb + 16, g_fence + 100, g_done);   // 这段还有 GPU 写没落地（同 t_nvn_ubo_bounds Case 9）：副本按命令顺序在 GPU 上拷
        S.cprog = &program;
        S.ubo[5][3] = (p_bind_buf){.addr = cb, .size = 16};
        S.ssbo[5][0] = (p_bind_buf){.addr = out, .size = 16};
        uint64_t made = g_cb_pad_made, b0 = g_blit_barriers, c0 = g_disp_copy_bar;
        p_dispatch command = {.x = 1, .y = 1, .z = 1}; dispatch(&command);
        if (g_cb_pad_made < made + 1) { fprintf(stderr, "FAIL setup: no padded copy (made %llu)\n", (unsigned long long)(g_cb_pad_made - made)); exit(1); }   // 夹具确实走到了补零副本（Metal 3 的派发重来可能再做一份）
        if (r == 0) printf("  Metal %d: padded copies made by the first dispatch %llu\n", metal3 ? 3 : 4, (unsigned long long)(g_cb_pad_made - made));
        extra_bar += (unsigned)(g_disp_copy_bar - c0) == 1 && g_blit_barriers - b0 >= 2;
        uint64_t fence = nvn_be_sub_commit();
        REQUIRE(nvn_be_wait(fence, 10000000000ull)); REQUIRE(!mtl_last_commit_error());
        if (memcmp(mem + OUT_OFFSET, want, 16)) { const uint32_t *g = (const uint32_t *)(mem + OUT_OFFSET);
            if (!wrong) printf("  round %u: GPU read %08x %08x %08x %08x, want %08x %08x %08x %08x\n", r, g[0], g[1], g[2], g[3], want[0], want[1], want[2], want[3]);
            wrong++; }
    }
    VERIFY(!wrong, "① Metal %d: GPU-copied uniform buffer read by the dispatch, %u of %u rounds wrong", metal3 ? 3 : 4, wrong, ROUNDS);
    if (!metal3) VERIFY(extra_bar == ROUNDS, "② Metal 4 shared encoder: a barrier between the binding's copy and the dispatch in %u of %u rounds", extra_bar, ROUNDS);
    else VERIFY(g_disp_copy_bar == bar0, "③ Metal 3: the copy ends the shared encoder (dispatch retried), no extra barrier (%llu)", (unsigned long long)(g_disp_copy_bar - bar0));
    nvn_be_drain();
    printf("%s Metal %d: %u checks, %u failures\n", failures ? "FAIL" : "PASS", metal3 ? 3 : 4, checks, failures);
    return failures != 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 3 && !strcmp(argv[1], "--child")) return child(atoi(argv[2]));
        REQUIRE(argc == 1);
        unsigned bad = 0;
        for (int metal3 = 0; metal3 < 2; metal3++) {
            fflush(NULL); pid_t pid = fork(); REQUIRE(pid >= 0);
            if (!pid) {
                if (metal3) setenv("NXGAL_BE", "mtl3", 1); else unsetenv("NXGAL_BE");
                setenv("DM_NVN_DISPATCH_OWN", "0", 1); setenv("DM_NVN_ENC_THREAD", "0", 1); setenv("DM_PRESENT_LINK", "0", 1);
                execl(argv[0], argv[0], "--child", metal3 ? "1" : "0", (char *)NULL); _exit(127);
            }
            int status = 0; pid_t waited; do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
            REQUIRE(waited == pid);
            int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            printf("%s process Metal %d (status=%d)\n", ok ? "PASS" : "FAIL", metal3 ? 3 : 4, status);
            bad += !ok;
        }
        if (bad) printf("✗ t_nvn_dispatch_cbcopy：Metal 4 / 3 两路里 %u 路不过\n", bad);
        else printf("✓ t_nvn_dispatch_cbcopy：Metal 4 / 3 两路全过（派发绑定时 GPU 拷贝的常量缓冲，派发排在拷贝之后）\n");
        return bad != 0;
    }
}
