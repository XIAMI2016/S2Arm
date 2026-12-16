// 判据 b 的 Mac 对拍驱动：把 macos 版 libs2a_nx_unpack.dylib 的直连出库入口当命令行 dsh_batch 用（DSH_BATCH_CMD 指向本程序），
// Metal 编译接 Mac 上的同族实现（ios/onphone_pack_shader.m 的 s2a_metal_compile_impl：newLibraryWithSource + 私有 serializeToURL:error:）。
//   S2A_DSH_LIB   必填：libs2a_nx_unpack.dylib 路径（build_native.sh nxunpack macos 的产物）
//   S2A_DSH_LOG / S2A_DSH_ERR  本次出库的标准输出 / 标准错误（不设则写本进程控制台）
// 支持 dsh_batch 的两个子命令：
//   build …         → s2a_dsh_build_main（参数原样，含首词 build）
//   --metal-probe … → 用回调编一支最小着色器（同 Metal.ProbeOnly 的用意：编译路径用不了就当场报，不翻译一个半小时）
// 其余子命令（--xfp 等）→ 退 2：本驱动只用于出库对拍，翻译器指纹由调用方按 dsh_batch.py 同一算法算好经 DSH_BATCH_FP 传进去。
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "onphone_pack_shader.h"

// onphone_pack_shader.h 没有这条（.m 里定义了它，供宿主零改动接上 D 路）；本驱动自己声明一下
extern s2a_metal_compile_cb s2a_onphone_shader_compile_cb_get(void);

typedef int (*s2a_build_main_fn)(int argc, const char **argv, const char *log_path, const char *err_path);
typedef void (*s2a_set_cb_fn)(s2a_metal_compile_cb cb);

static const char *kProbeMsl =
    "#include <metal_stdlib>\nusing namespace metal;\nkernel void s2a_probe(device uint *o [[buffer(0)]]) { o[0] = 1u; }\n";

int main(int argc, char **argv) {
    const char *lib = getenv("S2A_DSH_LIB");
    if (!lib || !*lib) { fprintf(stderr, "[RED] S2A_DSH_LIB 没设：给出 libs2a_nx_unpack.dylib 的路径\n"); return 2; }
    void *h = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "[RED] dlopen %s 失败：%s\n", lib, dlerror()); return 2; }
    s2a_build_main_fn build = (s2a_build_main_fn)dlsym(h, "s2a_dsh_build_main");
    s2a_set_cb_fn setcb = (s2a_set_cb_fn)dlsym(h, "s2a_dsh_lib_set_metal_cb");
    if (!build || !setcb) { fprintf(stderr, "[RED] %s 里没有 s2a_dsh_build_main / s2a_dsh_lib_set_metal_cb\n", lib); return 2; }
    setcb(s2a_onphone_shader_compile_cb_get());
    if (argc < 2) { fprintf(stderr, "用法：%s build … | --metal-probe [--no-mac] [--no-ios]\n", argv[0]); return 2; }
    if (!strcmp(argv[1], "--metal-probe")) {
        char out[PATH_MAX], err[512] = {0};
        const char *td = getenv("TMPDIR");
        snprintf(out, sizeof out, "%s/s2a_probe_%d.metallib", td && *td ? td : "/tmp", (int)getpid());
        int rc = s2a_onphone_shader_compile_cb_get()(kProbeMsl, strlen(kProbeMsl), out, sizeof out, err, sizeof err);
        unlink(out);
        if (rc == 0) { printf("metal probe ok\n"); return 0; }
        printf("[RED] Metal 编译工具没能运行（phone D 路，退出码 %d）：%s；先修好 App 的 Metal 再出包；没开始翻译编译\n", rc, err);
        return 1;
    }
    if (strcmp(argv[1], "build") != 0) {
        fprintf(stderr, "[RED] 本驱动只接 build / --metal-probe（收到 %s）；翻译器指纹走 DSH_BATCH_FP\n", argv[1]);
        return 2;
    }
    return build(argc - 1, (const char **)(argv + 1), getenv("S2A_DSH_LOG"), getenv("S2A_DSH_ERR"));
}
