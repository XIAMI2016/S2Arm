// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// App 内 Metal 着色器出库与管线归档（P2-a）：D 路库字节 + C 路 Metal 4 管线归档 + D 失效兜底。
// 供 Python 编排（pack/onphone/shader_build.py，手机出包 S2A_OPP_SHADER_BUILD 段）经 ctypes 调。
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// D 路能力探测（出包前调一次）：
//   探测 _MTLLibrary 是否响应私有 serializeToURL:error:；
//   probe_out 非 NULL 时向该路径写一个零字节探针文件（确认落盘权限）。
//   返回 1 = D 路可用；0 = 不可用（触发兜底）。
int s2a_dsh_check(const char *probe_out);

// Metal 编译回调（由 NativeAOT dsh 经 s2a_dsh_set_metal_cb 注册后调）：
//   接收一段 MSL 源（msl / msl_len），编译并把库字节以私有 serializeToURL:error: 写到
//   out_path（路径由调用方提供，容量 out_cap 字节）；写完后当场 newLibraryWithData 读回抽验。
//   返回 0 = 成功；1 = 编译失败（err 填报错原文，UTF-8，≤ err_cap 字节含 NUL）；
//          2 = D 路序列化不支持或读回失败（触发兜底，同上填 err）。
typedef int (*s2a_metal_compile_cb)(const char *msl, size_t msl_len,
                                    const char *out_path, size_t out_cap,
                                    char *err, size_t err_cap);
void s2a_dsh_set_metal_cb(s2a_metal_compile_cb cb);

// 源码存件目录（管线段用）：dir 非 NULL 时，dsh 每返回一份 iOS 库（新编、缓存命中、批成员索引取用都算），
//   就把这份库的 MSL 源写成 dir/<sha256(库字节)>.metal（已有不重写；graphics/tools/direct/dsh/batch/Build.cs 的 Metal.KeepSrc）。
//   按库字节内容寻址：片元按批编（库名是批名，各键的 _b 只是别名）、共用库的变体、缓存命中都不经编译回调或不带键名，
//   管线段（pack/onphone/shader_build.py build_pipelines）从库容器读出库段字节、算 sha256 取同一份源码——
//   与随包库同源，设备按「库段 fn_prefix + entry」查归档才查得中。
//   为什么要源码：Metal 4 建管线只能从源码来（MTL4LibraryDescriptor 没有从库字节载入的路）。NULL = 关掉。
//   本函数只记目录；dsh 在每次出库开头经 s2a_onphone_shader_capture_dir 取（dlsym 全局符号，pack/onphone/nx_unpack_lib/DshApi.cs）。
void s2a_onphone_shader_capture_msl(const char *dir);
// 上面设的目录（没设 = NULL）
const char *s2a_onphone_shader_capture_dir(void);

// 具名兜底日志 onphonePack.shader.dFallback 的一行（触发点 / 键数 / 首个报错原文，设计页 §4）
void s2a_onphone_shader_dfallback(const char *trigger, size_t keys, const char *first_err);

// 基础管线归档（供 Python 编排 ctypes 调）：
//   按 base_pipelines.py 同一描述（拉取顶点 pull_entry + 片元、8 附件 Unspec、
//   无顶点描述、采样 1、alpha 关、拓扑未指定），App 内建 MTL4PipelineDescriptor →
//   MTL4Compiler(CaptureBinaries) 建管线 → serializeAsArchiveAndFlushToURL。
//   lzfse 压缩（libcompression，与 Mac 同库同流）写到 out_path（.mtl4archive.lzfse）。
//
//   vs_msl / fs_msl：MSL 源（已由 dsh 翻译好的文本）。
//   vs_key / fs_key：16 字节大写十六进制着色器键（用于 hybrid_pkg_name 文件名计算）。
//   pull_entry：拉取入口名（"main0_d" 或 "main0"）。
//   fs_entry：片元入口名（翻译器加过前缀的公开名，如 "s<键>_main0"；判同法：_b.json 里 entry 前加 fn_prefix）。
//   out_dir：输出目录（文件名由此函数按 hybrid_pkg_name 规则计算）。
//   out_name_buf / out_name_cap：写出的文件名（不含目录，含 .lzfse 后缀）。
//   片元库按 fs_msl 的 sha256 单槽缓存（同一段批库源码连着几对只编一次）：调用方按片元源码排序后逐对调，
//   全部调完调 s2a_onphone_build_base_pipeline_end 放掉缓存的库。调用须串行。
//   返回 0 = 成功；非 0 = 失败（err 填原因）。
int s2a_onphone_build_base_pipeline(
    const char *vs_key, const char *fs_key,
    const char *vs_msl, size_t vs_msl_len,
    const char *fs_msl, size_t fs_msl_len,
    const char *pull_entry, const char *fs_entry,
    const char *out_dir,
    char *out_name_buf, size_t out_name_cap,
    char *err, size_t err_cap);

// 放掉基础管线的片元库缓存
void s2a_onphone_build_base_pipeline_end(void);

// 预热对归档（首查预热，s2a_warm）：内置固定 MSL，同一 C 路序列化。
// out_dir：写 s2a_warm.metallib + s2a_warm.mtl4archive.lzfse。
// 返回 0 = 成功；非 0 = 失败（err 填原因）。
int s2a_onphone_build_warm_pair(const char *out_dir, char *err, size_t err_cap);

// 装完后台编基础管线（实现处注释详述）：pdir = 装进游戏库的 pipelines.ios<版本>，seed_dir = <各款文档>/wire/<程序号>（可 NULL）。
//   按 pdir/.bg/plan.tsv 逐对编（按片元源码分单元、多路并行，每路一个编译器；S2A_BG_LANES 可指定路数），已有输出跳过（可续）；走完一遍写 pdir/bg_stats.json、删 .bg/。summary 收一行结论。
//   yield（可 NULL）：每对编之前问一次，非 0 = 让路（有一单出包在跑：出包要整机，且会换掉正在编的这款资源包），停下、不写 bg_stats、.bg/ 留着下次接着编。
//   认包按目录本身：开跑时记下 pdir 的身份，每对编之前核一次；路径上换成了另一份（装库 / 推送 / 重装 / 更新）就停、返回 5，不写 bg_stats、不动新包的 .bg/。
//   返回 0 = 走完；1 = 没有清单（已编完或这款不需要）；2 = 清单读不出 / 目录打不开；3 = 已有一份在跑；4 = 让路停下；5 = 包换了。调用须在后台线程
int s2a_onphone_pipelines_bg_run(const char *pdir, const char *seed_dir, int (*yield)(void), char *summary, size_t cap);

// 编译路数控制器的宿主探针（Metal.PhoneLanes 经 dlsym 取）：out[0] App 余量 MB、out[1] 整机可用 MB，返回 0；本机核数
int s2a_onphone_mem_probe(long long out[2]);
int s2a_onphone_cpu_cores(void);

#ifdef __cplusplus
}
#endif
