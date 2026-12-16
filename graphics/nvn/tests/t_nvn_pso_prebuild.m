// 出包末尾预建开局管线（nvn_mtl.m nvn_pso_prebuild，iOS 手机出包段 12，12-10）：这一款开局的前半段提前跑，编出的管线写进开局用的本机归档。
// 夹具：映射表只有一个无关键；兜底目录有一支本机指纹的顶点着色器 F_b（两个入口：plain = GL 深度模式、zero = near=0，同 t_nvn_warm_fb）；
//   映射表旁的随包种子 pso_manifest.tsv 一行 R（顶点 F_b、无片元、无附件）；DM_PSO_USER = <根>/wire/G/pso_user.tsv（开局同一取法）。
// 期望（按约定手写，不由被测实现推出）：
//   ① 预建回 0；清单 1 行；两种深度模式各一条管线：真现编 2、写进归档 2
//   ② 归档目录 = DM_PSO_USER 旁的 pipelines/，里面的 identity.json 与开局开归档时算的身份（par_identity，同一台设备）逐字节相同
//   ⑥ 预建完进程里不留管线对象：交接队列、拉取基础都空，不算进管线额度（D-8JM3 常驻爆内存）——开局常驻同不预建
//      额度压到 1、表里已有 1 条常驻（开局预热第一行就停线）：预建不判这道线——① 照样写进 2、停线 0 次、地址额度里的「没认领」0（维护者复审 12-10）
//   ③ 同进程之后：预热不再起（不在跑、加载页没有要等的：mtl_warm_wait 回 0），再预建一次回 2（图形层已起过，什么都不动）
//   ④ 下一次起局（另起子进程，照开局：设深度模式 → 读映射表 → 起预热），near=0：归档命中 1、真现编 0；⑤ GL 模式同样命中 1、真现编 0
//      （预建只建一种模式时，另一种这里真现编 1 → 红；归档身份或目录与开局不同时整档作废 / 找不到 → 命中 0 → 红）；子进程还要归档里两种各一条
//   ① 的两遍之间预建等写手写完：两种模式一定分两批写。归档键不带深度模式时第二批被当重复丢掉 → 写进 1、⑤ GL 不命中 → 红（负对照：par_rkey 换回旧键）
//   ⑦ 交替开局 near=0 → GL → near=0：第三局仍命中（GL 那局没有拿 near=0 的条目去查、没命中就 drop）
//   ⑧ 同一顶点着色器两种入口的同一状态：新键不同、旧键相同
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
static unsigned checks, fails;
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL setup %s:%d %s\n", __FILE__, __LINE__, #x); exit(2); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) fails++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

const char *s2a_dsh_xfp(void) { return "0123456789abcdef"; }   // 本测扮演链了 S2A.Aot 的 App：兜底目录 json 同指纹才算本机现编的（同 t_nvn_warm_fb）
static NSString *const vertex_source = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 p [[position]]; };\n"
    "float4 pos(uint i) { const float2 p[3] = {float2(-1,-1), float2(3,-1), float2(-1,3)}; return float4(p[i], 0, 1); }\n"
    "vertex V plain(uint i [[vertex_id]]) { return {pos(i)}; }\n"
    "vertex V zero(uint i [[vertex_id]]) { V v = {pos(i)}; v.p.z = 0.5; return v; }\n";
static NSString *const F = @"f0f0f0f0f0f0f0f0";

static void env_for(NSString *root) {   // 开局同一组路径（宿主 direct_paths：库目录 / 映射表 / 兜底目录 / 本机清单）
    setenv("DM_NVN_SHMAP", [root stringByAppendingPathComponent:@"shader_map.tsv"].fileSystemRepresentation, 1);
    setenv("DM_MSL_DIR", root.fileSystemRepresentation, 1);
    setenv("DM_MSL_FALLBACK", [root stringByAppendingPathComponent:@"fallback"].fileSystemRepresentation, 1);
    setenv("DM_PSO_USER", [root stringByAppendingPathComponent:@"wire/G/pso_user.tsv"].fileSystemRepresentation, 1);
    setenv("DM_PSO_PREPARE_MAX_MS", "0", 1); unsetenv("DM_PSO_MANIFEST"); unsetenv("DM_PSO_ARCHIVE"); unsetenv("DM_SAVE");
}
static int next_run(NSString *root, int dz) {   // 子进程：下一次起局。0 = 命中 1、真现编 0
    env_for(root);
    mtl_init(); nvn_be_set_depth_zero(dz); shmap_load();
    for (int i = 0; i < 3000 && atomic_load(&g_warm_running); i++) usleep(10000);
    printf("  子进程 depth_zero=%d：归档命中 %llu、真现编 %llu、归档里 %lu 条\n", dz, (unsigned long long)atomic_load(&g_par_hits),
           (unsigned long long)atomic_load(&g_par_compiled), (unsigned long)g_par_have.count);
    return atomic_load(&g_par_hits) == 1 && atomic_load(&g_par_compiled) == 0 && g_par_have.count == 2 ? 0 : 1;   // 归档里两种模式各一条：没有被另一种模式的开局 drop
}
static int spawn_child(const char *self, NSString *root, const char *dz) {
    char *argv[] = {(char *)self, "--next-run", (char *)root.fileSystemRepresentation, (char *)dz, NULL}; pid_t pid; int st = 0;
    if (posix_spawn(&pid, self, NULL, NULL, argv, environ)) return -1;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int main(int argc, char **argv) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 4 && !strcmp(argv[1], "--next-run")) return next_run(@(argv[2]), atoi(argv[3]));
    char tmp[] = "/tmp/t_nvn_pso_prebuild_XXXXXX"; REQUIRE(mkdtemp(tmp)); NSString *root = @(tmp);
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *fallback = [root stringByAppendingPathComponent:@"fallback"];
    REQUIRE([fm createDirectoryAtPath:fallback withIntermediateDirectories:YES attributes:nil error:nil]);
    REQUIRE([fm createDirectoryAtPath:[root stringByAppendingPathComponent:@"wire/G"] withIntermediateDirectories:YES attributes:nil error:nil]);
    REQUIRE([fm createDirectoryAtPath:[root stringByAppendingPathComponent:@"b-" DMSH_CHAIN] withIntermediateDirectories:YES attributes:nil error:nil]);
    REQUIRE([@"original\t0\tvertex\t1111111111111111\n" writeToFile:[root stringByAppendingPathComponent:@"shader_map.tsv"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    REQUIRE([vertex_source writeToFile:[fallback stringByAppendingPathComponent:[F stringByAppendingString:@"_b.metal"]] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    NSDictionary *j = @{@"chain": @DMSH_CHAIN, @"xfp": @"0123456789abcdef", @"route": @"B", @"stage": @"vs", @"bindings": @[], @"entry": @"plain", @"entry_z": @"zero"};
    REQUIRE([[NSJSONSerialization dataWithJSONObject:j options:0 error:nil] writeToFile:[fallback stringByAppendingPathComponent:[F stringByAppendingString:@"_b.json"]] atomically:YES]);
    pso_skey sk; memset(&sk, 0, sizeof sk); snprintf(sk.vs, sizeof sk.vs, "%s_b", F.UTF8String);
    char hx[sizeof sk * 2 + 1]; pso_skey_hex(&sk, hx);
    NSString *seed = [NSString stringWithFormat:@"# seed\nR\t%s\n", hx];
    REQUIRE([seed writeToFile:[root stringByAppendingPathComponent:@"pso_manifest.tsv"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    env_for(root);
    // 管线额度压到 1、表里已有 1 条常驻（同长局后段）：开局预热到这道线就停；出包预建不判这道线，照样两种模式都建（① 写进 2），停线计数不动（⑥）
    setenv("DM_PSO_BUDGET", "1", 1); atomic_store(&g_pb_live_pub, 1); uint64_t stop0 = atomic_load(&g_pb_warm_stopped);

    long lines = -1; uint64_t compiled = 0, written = 0;
    int rc = nvn_pso_prebuild(&lines, &compiled, &written);
    VERIFY(rc == 0 && lines == 1 && compiled == 2 && written == 2, "① 预建 回 %d、清单 %ld 行、真现编 %llu、写进归档 %llu，期望 0 / 1 / 2 / 2", rc, lines, (unsigned long long)compiled, (unsigned long long)written);

    NSString *pdir = [root stringByAppendingPathComponent:@"wire/G/pipelines"];
    NSData *stamp = [NSData dataWithContentsOfFile:[pdir stringByAppendingPathComponent:@"identity.json"]];
    NSData *want = [NSJSONSerialization dataWithJSONObject:par_identity(g_dev) options:NSJSONWritingSortedKeys error:nil];
    VERIFY([g_par_dir isEqualToString:pdir] && stamp && [stamp isEqualToData:want], "② 归档目录 %s（期望 %s），identity.json 与开局身份%s", g_par_dir.UTF8String, pdir.UTF8String, [stamp isEqualToData:want] ? "相同" : "不同");

    unsetenv("DM_PSO_BUDGET"); atomic_store(&g_pb_live_pub, 0);   // 子进程（下一次起局）不压额度
    os_unfair_lock_lock(&g_warm_lock); unsigned long held = (unsigned long)g_warm_items.count; os_unfair_lock_unlock(&g_warm_lock);
    uint64_t stopped = atomic_load(&g_pb_warm_stopped) - stop0;
    VERIFY(held == 0 && g_pbase.n == 0 && atomic_load(&g_warm_rps) == 0 && atomic_load(&g_pb_unclaimed) == 0 && stopped == 0,
           "⑥ 预建只写归档、不留对象、不判预热线：交接队列 %lu、拉取基础 %u、算作建了没认领的管线 %llu、地址额度里的没认领 %llu、预热停线 %llu 次，期望 0 / 0 / 0 / 0 / 0"
           "（改前两种深度各 1 条留在队列；额度 1、已有 1 条常驻时开局预热第一行就停）",
           held, g_pbase.n, (unsigned long long)atomic_load(&g_warm_rps), (unsigned long long)atomic_load(&g_pb_unclaimed), (unsigned long long)stopped);
    uint64_t c_before = atomic_load(&g_par_compiled);
    shmap_load(); nvn_be_set_depth_zero(1);   // 同进程接着开局：读映射表（已读过）、游戏设深度模式
    long lines2 = 0; uint64_t c2 = 0, w2 = 0; int rc2 = nvn_pso_prebuild(&lines2, &c2, &w2);
    int waited = mtl_warm_wait(1000);
    VERIFY(!atomic_load(&g_warm_running) && waited == 0 && rc2 == 2 && atomic_load(&g_par_compiled) == c_before,
           "③ 同进程之后：预热在跑 %d、加载页等了 %d ms、再预建回 %d、多编 %llu，期望 0 / 0 / 2 / 0", atomic_load(&g_warm_running), waited, rc2, (unsigned long long)(atomic_load(&g_par_compiled) - c_before));

    VERIFY(spawn_child(argv[0], root, "1") == 0, "④ 下一次起局 near=0：归档命中、不现编");
    VERIFY(spawn_child(argv[0], root, "0") == 0, "⑤ 下一次起局 GL：归档命中、不现编");
    VERIFY(spawn_child(argv[0], root, "1") == 0, "⑦ 两种模式交替开局（near=0 → GL → near=0）：第三局仍命中、不现编，归档里两种各一条（GL 那局没 drop near=0 的条目）");
    {   // ⑧ 键带深度模式：同一顶点着色器两种入口的同一状态，键不同；旧键（只按 pso_skey）两者相同——这就是分批写第二批被去重丢掉、换模式开局 drop 的原因
        NvShader *a = [NvShader new], *b = [NvShader new]; strlcpy(a->key, "f0f0f0f0f0f0f0f0_b", sizeof a->key); strlcpy(b->key, a->key, sizeof b->key);
        a->stage = b->stage = 0; a->load_depth_zero = 1; b->load_depth_zero = 0;
        pso_key k; memset(&k, 0, sizeof k);
        NSString *ka = par_rkey(&k, a, nil, 0, nil), *kb = par_rkey(&k, b, nil, 0, nil);
        pso_skey sa, sb; pso_skey_from(&k, a, nil, 0, NULL, &sa); pso_skey_from(&k, b, nil, 0, NULL, &sb);
        VERIFY(ka && kb && ![ka isEqualToString:kb] && [par_hash(&sa, sizeof sa) isEqualToString:par_hash(&sb, sizeof sb)],
               "⑧ 归档键 near=0 %s / GL %s 不同；旧键（只按 pso_skey）两者相同", ka.UTF8String, kb.UTF8String);
    }

    printf("%s t_nvn_pso_prebuild：%u 项，%u 项失败\n", fails ? "✗" : "✓", checks, fails);
    [fm removeItemAtPath:root error:nil];
    return fails ? 1 : 0;
} }
