// 本机补随包计算管线（nvn_mtl.m bf_start / bf_run，12-12）：随包没有本机系统大版本的计算管线归档时（Windows / Linux 出的包在 iOS 27 上），
//   首帧之后在后台把映射表里全部计算着色器的管线编进本机归档，下一次首遇从本机归档取、不在提交线程现编。
// 夹具：映射表登记 4 支计算着色器 C1–C4 和 1 支顶点着色器；兜底目录有 C1–C3 的本机现编产物（C4 没有 = 加载不了）；没有预热清单（种子 / 本机清单都没有）；
//   随包没有管线目录。DM_PSO_USER = <根>/wire/G/pso_user.tsv（开局同一取法）。
// 期望（按约定手写，不由被测实现推出）：
//   ⓪ 要不要补：归档开、能写、随包 0 支 → 补；随包有 1 支 / 归档关 / 不能写 / DM_BUNDLE_FILL=0 → 不补
//   ⓪b 补的键 = 随包同键：par_ckey_pc("<键>_b") 与 par_ckey(着色器, 0) 相同
//   ① 要补的清单 = 映射表里阶段为 compute 的 4 支（库名带 _b，按键排序），不含顶点那支
//   ② 读完映射表（没有预热清单，走 warm_start 的无清单分支）就挂上、但首帧前不开工：300 ms 后真现编 0
//   ③ 首帧之后补完：真现编 3、跳过 1（C4 加载不了）、失败 0；本机归档里有 C1–C3 三支的键
//   ④ 下一次起局（子进程）：要补的只剩 C4；补的那一轮真现编 0；派发 C1 时从本机归档取（命中 1、真现编 0）
//   ⑤ 随包有本机系统大版本的计算管线（管线目录里有 1 个归档文件）：子进程起局不补（状态 3）、真现编 0
//   负对照：bf_wanted 不看随包条数（恒补）→ ⑤ 红；首帧前就开工 → ② 红；键不同于随包 → ⓪b、④ 红
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
static unsigned checks, fails;
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL setup %s:%d %s\n", __FILE__, __LINE__, #x); exit(2); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) fails++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

const char *s2a_dsh_xfp(void) { return "0123456789abcdef"; }   // 兜底目录 json 同指纹才算本机现编的（同 t_nvn_pso_prebuild）
static NSString *const C[4] = {@"c1c1c1c1c1c1c1c1", @"c2c2c2c2c2c2c2c2", @"c3c3c3c3c3c3c3c3", @"c4c4c4c4c4c4c4c4"};

static void env_for(NSString *root) {   // 开局同一组路径（宿主 direct_paths）
    setenv("DM_NVN_SHMAP", [root stringByAppendingPathComponent:@"shader_map.tsv"].fileSystemRepresentation, 1);
    setenv("DM_MSL_DIR", root.fileSystemRepresentation, 1);
    setenv("DM_MSL_FALLBACK", [root stringByAppendingPathComponent:@"fallback"].fileSystemRepresentation, 1);
    setenv("DM_PSO_USER", [root stringByAppendingPathComponent:@"wire/G/pso_user.tsv"].fileSystemRepresentation, 1);
    setenv("DM_PSO_PREPARE_MAX_MS", "0", 1); unsetenv("DM_PSO_MANIFEST"); unsetenv("DM_PSO_ARCHIVE"); unsetenv("DM_SAVE"); unsetenv("DM_BUNDLE_FILL");
}
static int wait_state(int want, int ms) { for (int i = 0; i < ms / 10 && atomic_load(&g_bf_state) != want; i++) usleep(10000); return atomic_load(&g_bf_state) == want; }
static int next_run(NSString *root, int mode) {   // 子进程：下一次起局。mode 0 = ④，1 = ⑤
    env_for(root);
    mtl_init(); shmap_load(); nvn_be_set_frame(1);
    if (mode == 1) {
        int ok = wait_state(3, 10000);
        printf("  子进程（随包有 1 支）：状态 %d、随包 %lu 支、真现编 %llu\n", atomic_load(&g_bf_state), (unsigned long)g_par_bhave.count, (unsigned long long)atomic_load(&g_par_compiled));
        return ok && g_par_bhave.count == 1 && atomic_load(&g_par_compiled) == 0 ? 0 : 1;
    }
    int ok = wait_state(2, 60000);
    uint64_t todo = atomic_load(&g_bf_todo), comp = atomic_load(&g_bf_compiled), c0 = atomic_load(&g_par_compiled), h0 = atomic_load(&g_par_hits);
    NvShader *cs = warm_shader([C[0] stringByAppendingString:@"_b"], 5); NSError *e = nil;
    id ps = cs && cs->fn ? par_compute(cs->fn, par_ckey(cs, 0), &e) : nil;
    uint64_t hit = atomic_load(&g_par_hits) - h0, compiled = atomic_load(&g_par_compiled) - c0;
    printf("  子进程：补完 %d、要补 %llu 支、补的那轮真现编 %llu；派发 C1：管线 %s、命中 %llu、真现编 %llu\n", ok, (unsigned long long)todo, (unsigned long long)comp, ps ? "有" : "无",
           (unsigned long long)hit, (unsigned long long)compiled);
    return ok && todo == 1 && comp == 0 && ps && hit == 1 && compiled == 0 ? 0 : 1;
}
static int spawn_child(const char *self, NSString *root, const char *mode) {
    char *argv[] = {(char *)self, "--next-run", (char *)root.fileSystemRepresentation, (char *)mode, NULL}; pid_t pid; int st = 0;
    if (posix_spawn(&pid, self, NULL, NULL, argv, environ)) return -1;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int main(int argc, char **argv) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0); alarm(240);
    if (argc == 4 && !strcmp(argv[1], "--next-run")) return next_run(@(argv[2]), atoi(argv[3]));
    char tmp[] = "/tmp/t_nvn_bundle_fill_XXXXXX"; REQUIRE(mkdtemp(tmp)); NSString *root = @(tmp);
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *fallback = [root stringByAppendingPathComponent:@"fallback"];
    REQUIRE([fm createDirectoryAtPath:fallback withIntermediateDirectories:YES attributes:nil error:nil]);
    REQUIRE([fm createDirectoryAtPath:[root stringByAppendingPathComponent:@"wire/G"] withIntermediateDirectories:YES attributes:nil error:nil]);
    REQUIRE([fm createDirectoryAtPath:[root stringByAppendingPathComponent:@"b-" DMSH_CHAIN] withIntermediateDirectories:YES attributes:nil error:nil]);
    NSMutableString *map = [NSMutableString stringWithString:@"original\t0\tvertex\t1111111111111111\n"];
    for (int i = 0; i < 4; i++) [map appendFormat:@"original\t0\tcompute\t%@\n", C[i]];
    REQUIRE([map writeToFile:[root stringByAppendingPathComponent:@"shader_map.tsv"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    for (int i = 0; i < 3; i++) {   // C1–C3：三支不同的核（写不同常数），C4 不放 = 加载不了
        NSString *src = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\nkernel void main0(device uint *o [[buffer(0)]], uint x [[thread_position_in_grid]]) { o[x] = %du + x; }\n", 100 * (i + 1)];
        REQUIRE([src writeToFile:[fallback stringByAppendingPathComponent:[C[i] stringByAppendingString:@"_b.metal"]] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
        NSDictionary *j = @{@"chain": @DMSH_CHAIN, @"xfp": @"0123456789abcdef", @"route": @"B", @"stage": @"cs", @"entry": @"main0", @"threadgroup_size": @[@32, @1, @1], @"bindings": @[]};
        REQUIRE([[NSJSONSerialization dataWithJSONObject:j options:0 error:nil] writeToFile:[fallback stringByAppendingPathComponent:[C[i] stringByAppendingString:@"_b.json"]] atomically:YES]);
    }
    env_for(root);

    VERIFY(bf_wanted(1, 0, 0, NULL) && !bf_wanted(1, 0, 1, NULL) && !bf_wanted(0, 0, 0, NULL) && !bf_wanted(1, 1, 0, NULL) && !bf_wanted(1, 0, 0, "0"),
           "⓪ 要不要补：归档开、能写、随包 0 支 → 补；随包 1 支 / 归档关 / 不能写 / DM_BUNDLE_FILL=0 → 不补");
    {   NvShader *s = [NvShader new]; strlcpy(s->key, "c1c1c1c1c1c1c1c1_b", sizeof s->key); s->stage = 5;
        NSString *a = par_ckey_pc(@"c1c1c1c1c1c1c1c1_b"), *b = par_ckey(s, 0);
        VERIFY(a && [a isEqualToString:b], "⓪b 补的键 %s = 随包 / 首遇的键 %s", a.UTF8String, b.UTF8String); }

    {   // ⓪c 吃紧的判法（12-14）：逐秒喂帧号。60 帧一秒 → 不紧；掉到 50 → 紧（低于九成 54）；回到 57 → 不紧；帧率正常但发热严重（2）→ 紧、偏热（1）→ 不紧；从没到过 10 帧 → 不判
        bf_rate r = {0}; const uint64_t S = 1000000000ull; bf_tight(&r, S, 0, 0);
        int a1 = bf_tight(&r, 2 * S, 60, 0), a2 = bf_tight(&r, 3 * S, 110, 0), a3 = bf_tight(&r, 4 * S, 167, 0), a4 = bf_tight(&r, 4 * S + 1, 167, 2), a5 = bf_tight(&r, 4 * S + 2, 167, 1);
        bf_rate q = {0}; bf_tight(&q, S, 0, 0); bf_tight(&q, 2 * S, 8, 0); int b1 = bf_tight(&q, 3 * S, 8, 0);
        VERIFY(!a1 && a2 && !a3 && a4 && !a5 && !b1, "⓪c 吃紧：60 帧 %d / 掉到 50 帧 %d / 57 帧 %d / 发热严重 %d / 偏热 %d / 没出过 10 帧 %d，期望 0 / 1 / 0 / 1 / 0 / 0", a1, a2, a3, a4, a5, b1); }

    mtl_init(); shmap_load();   // 读完映射表起开局预热：没有预热清单，走无清单分支（挂上补随包）
    par_open_dir();
    NSArray<NSString *> *todo = bf_todo_of(g_shmap, g_par_have ?: [NSSet set]);
    NSArray<NSString *> *want = @[@"c1c1c1c1c1c1c1c1_b", @"c2c2c2c2c2c2c2c2_b", @"c3c3c3c3c3c3c3c3_b", @"c4c4c4c4c4c4c4c4_b"];
    VERIFY([todo isEqualToArray:want], "① 要补的清单 %s，期望映射表里 4 支计算着色器（按键排序、不含顶点那支）", [todo componentsJoinedByString:@","].UTF8String);

    usleep(300000);
    VERIFY(atomic_load(&g_bf_state) == 1 && atomic_load(&g_bf_compiled) == 0 && atomic_load(&g_par_compiled) == 0,
           "② 读完映射表已挂上（状态 %d，期望 1）、首帧前不开工：300 ms 后补的真现编 %llu、全进程真现编 %llu，期望 0 / 0",
           atomic_load(&g_bf_state), (unsigned long long)atomic_load(&g_bf_compiled), (unsigned long long)atomic_load(&g_par_compiled));

    nvn_be_set_frame(1);
    int done = wait_state(2, 60000);
    int have3 = 1; for (int i = 0; i < 3; i++) have3 &= [g_par_have containsObject:par_ckey_pc([C[i] stringByAppendingString:@"_b"])];
    VERIFY(done && atomic_load(&g_bf_compiled) == 3 && atomic_load(&g_bf_skip) == 1 && atomic_load(&g_bf_fail) == 0 && have3,
           "③ 首帧之后补完 %d：真现编 %llu、跳过 %llu、失败 %llu，本机归档里有 C1–C3 的键 %d；期望 1 / 3 / 1 / 0 / 1", done,
           (unsigned long long)atomic_load(&g_bf_compiled), (unsigned long long)atomic_load(&g_bf_skip), (unsigned long long)atomic_load(&g_bf_fail), have3);

    VERIFY(spawn_child(argv[0], root, "0") == 0, "④ 下一次起局：要补的只剩 C4、补的那轮真现编 0；派发 C1 从本机归档取（命中 1、真现编 0）");

    NSString *pk = [root stringByAppendingPathComponent:@"pipelines"];   // 随包的管线目录（par_bundle_dir 退回 pipelines/）：放 1 个计算管线归档文件
    REQUIRE([fm createDirectoryAtPath:pk withIntermediateDirectories:YES attributes:nil error:nil]);
    REQUIRE([[NSData dataWithBytes:"x" length:1] writeToFile:[pk stringByAppendingPathComponent:@"c0000000000000000000000000000000000000000.metalarchive"] atomically:YES]);
    VERIFY(spawn_child(argv[0], root, "1") == 0, "⑤ 随包有本机系统大版本的计算管线：起局不补（状态 3）、真现编 0");

    printf("%s t_nvn_bundle_fill：%u 项，%u 项失败\n", fails ? "✗" : "✓", checks, fails);
    [fm removeItemAtPath:root error:nil];
    return fails ? 1 : 0;
} }
