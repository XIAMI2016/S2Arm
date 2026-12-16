// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 手机出包编排层（0.8.0；接口与段表见 ios/onphone_pack.h，界面 ios/onphone_pack_ui.m）。由探针 ios/onphone_probe.m 的分段流水改成正式入口：
//   一单一个工作目录 <工作目录>/job/（job.json 续跑标记、ctx.json Python 段之间的上下文、out/ 产物、lib/ 待装进游戏库的布局、progress.tsv 进度文件）。
//   跑一单 = 一个编排线程按段表顺序跑；Python 段把请求交给常驻的 Python 线程（pack/onphone/phone_pack.py 在 Py_BytesMain 里循环等活），等它回结果。
//   检查点：段开始前；Python 段内每次进程内跑脚本 / 调原生库前（inproc.CHECK → s2a_onphone_pack_py_check）；原生段自己调 io->check()。
//     暂停 = 检查点上阻塞（条件变量），继续 = 唤醒；取消 = 检查点返回 1，段返回后删掉工作目录。正在调的原生库（解包 / 改写某模块）不能中途打断，
//     暂停 / 取消在它返回后的第一个检查点生效（界面显示「正在暂停…」）。
//   续跑：每段跑完写 job.json（已完成的段、游戏号 / 名、原件书签、已用时间）。App 被杀再进来从第一个没完成的段重跑——每段都从段开头重做（各段幂等：
//     解包先删 extract.tmp、改写先重新播种产物根、签名 / 装库按清单里实际指向的版本目录做），段内做了一半的不续。
//   后台（界面层调 s2a_onphone_pack_set_background / bg_expired，ios/onphone_pack_ui.m 写清每段的预期）：各段在系统给的后台时间里照跑，时间快到时停在下一个检查点
//     （不丢进度，已完成的段都已落盘）；只有声明了要 GPU 的那一步（段 7 末尾的首查预热，s2a_onphone_pack_py_gpu）在后台停在检查点等回前台。
//   不设门：内存只采样记录（每 0.25 秒 phys_footprint / os_proc_available_memory，峰值进日志）和告警提示，不拦。
#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <os/proc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "onphone_pack.h"
#include "native.h"          // LOG、s2a_gc_limit_apply
#include "s2a_docs.h"        // s2a_container_docs、s2a_pack_root
#include "s2a_launch_ctx.h"  // s2a_program_games_root
#include "nx_pack_gc.h"      // s2a_nx_pack_gc_init：出包库的 .NET 运行时单独选 GC 档（ios/nx_pack_gc.m）
#include "cloud_seed.h"      // s2a_cloud_seed_fetch
#include "onphone_pack_shader.h"  // s2a_onphone_pipelines_bg_run
#include "onphone_verdict.h"  // s2a_opp_verdict / s2a_opp_degrade_note：段结论行与降级黄条（判断只在那一处）
#import "s2a_l10n.h"

int s2a_program_resign_if_needed(const char *home, const char *game_data, const char *gid, char *module_dir, char *images, size_t n, char *why, size_t why_n);   // ios/program_resign.m
void s2a_shell_refresh(void) __attribute__((weak_import));   // 游戏库界面（S2ArmShellBridge）：重读游戏清单

enum { K_PY, K_C };
// prior_s：各段先验秒数（总进度按时间算，12-09：原先按固定权重，段 7 占 30/103，前 6 段两分钟走完显示 61%，段 7 还要二十几分钟）。
//   数取一款大型 3D 游戏实测：段 1–6 合计约 2 分钟；段 7 有了着色器数就按「数 × S7_PER_KEY_S」，有了实时速度就按速度
static const struct { const char *key, *py; double prior_s; int kind, gpu; } ST[S2A_OPP_COUNT] = {
    [S2A_OPP_IDENTIFY]       = {"onphonePack.stage.identify", "identify", 1, K_PY, 0},
    [S2A_OPP_SAVEID]         = {"onphonePack.stage.saveId", "saveid", 5, K_PY, 0},
    [S2A_OPP_UNPACK]         = {"onphonePack.stage.unpack", "unpack", 30, K_PY, 0},
    [S2A_OPP_REWRITE]        = {"onphonePack.stage.rewrite", "rewrite", 50, K_PY, 0},
    [S2A_OPP_PROFILE]        = {"onphonePack.stage.profile", "profile", 3, K_PY, 0},
    [S2A_OPP_SHADER_EXTRACT] = {"onphonePack.stage.shaderExtract", "shaderextract", 20, K_PY, 0},   // ctypes 调 s2a_nx_unpack 库的 s2a_nx_extract_main（pack/onphone/driver.py shader_extract，Mac 审计跑同一个函数）
    [S2A_OPP_SHADER_BUILD]   = {"onphonePack.stage.shaderBuild", "shaderbuild", 1800, K_PY, 0},   // 段级不要 GPU：翻译 / 编库是编译服务的 CPU 活，后台照跑（12-11 真机：继续处理任务下后台编了 5.5 分钟、约 0.7 核）；只有首查预热那一步由 Python 声明要 GPU（s2a_onphone_pack_py_gpu）   // 编排在嵌入 Python 里（pack/onphone/shader_build.py），Metal 侧经 ctypes 调 onphone_pack_shader.m；要 GPU，进后台停在检查点
    [S2A_OPP_KIT]            = {"onphonePack.stage.kit", "kit", 1, K_PY, 0},
    [S2A_OPP_PACKAGE]        = {"onphonePack.stage.package", "package", 5, K_PY, 0},
    [S2A_OPP_SIGN]           = {"onphonePack.stage.sign", NULL, 5, K_C, 0},
    [S2A_OPP_INSTALL]        = {"onphonePack.stage.install", NULL, 15, K_C, 0},
    [S2A_OPP_PREBUILD]       = {"onphonePack.stage.prebuild", NULL, 20, K_C, 1},   // 建管线用 Metal：后台不跑（同段 7）
};

const char *s2a_onphone_pack_stage_key(int s) { return s >= 0 && s < S2A_OPP_COUNT ? ST[s].key : ""; }
NSString *s2a_onphone_pack_stage_name(int s) {   // 键逐个写成字面量（tests/ios_l10n_test.py ② 按字面量核键齐全），与 ST[].key 同序
    switch (s) {
        case S2A_OPP_IDENTIFY: return S2AL(@"onphonePack.stage.identify");
        case S2A_OPP_SAVEID: return S2AL(@"onphonePack.stage.saveId");
        case S2A_OPP_UNPACK: return S2AL(@"onphonePack.stage.unpack");
        case S2A_OPP_REWRITE: return S2AL(@"onphonePack.stage.rewrite");
        case S2A_OPP_PROFILE: return S2AL(@"onphonePack.stage.profile");
        case S2A_OPP_SHADER_EXTRACT: return S2AL(@"onphonePack.stage.shaderExtract");
        case S2A_OPP_SHADER_BUILD: return S2AL(@"onphonePack.stage.shaderBuild");
        case S2A_OPP_KIT: return S2AL(@"onphonePack.stage.kit");
        case S2A_OPP_PACKAGE: return S2AL(@"onphonePack.stage.package");
        case S2A_OPP_SIGN: return S2AL(@"onphonePack.stage.sign");
        case S2A_OPP_INSTALL: return S2AL(@"onphonePack.stage.install");
        case S2A_OPP_PREBUILD: return S2AL(@"onphonePack.stage.prebuild");
        default: return @"";
    }
}
int s2a_onphone_pack_stage_needs_gpu(int s) { return s >= 0 && s < S2A_OPP_COUNT && ST[s].gpu; }

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;   // 暂停 / 取消 / Python 请求与结果，一个条件变量全用（量小，广播即可）
static struct {
    int active;                       // 编排线程活着
    int state, stage, status[S2A_OPP_COUNT];
    double stage_frac, sub_lo, sub_hi; int frac_override;
    int sub_gpu;   // 当前分步要 GPU（Python 经 s2a_onphone_pack_py_gpu 声明；段开始时清零）
    int pause_why, cancel, background, mem_warned;
    double elapsed_acc, run_t0, stage_acc, stage_t0;   // 只算在跑的时间：run_t0 / stage_t0 = 这一段连续在跑的起点，0 = 没在计
    uint64_t fp, av, peak;
    char gid[20], name[256], version[64], src_name[256], why[1024], note[512];
    char more[2048];                // 附加提示（见 onphone_pack.h）；续跑标记里存着
    int no_shaders;
    char degrade[512];                // 段 7 走空库的具名原因（phone_pack.py shaderbuild 交回的 degrade，取自报错原文首行）；续跑标记里存着
    char work[1024], job[1100], keys[1024];
    char run_id[40];                  // 本单号：开始出包时新给、续跑沿用（存进 job.json），写进终态文件 pack.state
    NSArray<NSDictionary *> *srcs;    // 玩家选的原件（本体 / 升级档 / DLC 可以分几个文件）：每个 {src 路径, bookmark 书签 base64}
    s2a_opp_cb cb; void *ctx;
    double last_notify;
    long s7_keys;                     // 段 7 着色器数（进度文件「直连库·翻译与收尾」的总数）：段 7 先验 = 数 × S7_PER_KEY_S
    char s7_ph[64]; double s7_ph_t0;  // 段 7 当前分步名与它开始时的在跑时钟（暂停不计）
    struct { double t, f; } s7_h[256]; int s7_hn;   // 本分步近 300 秒的（在跑时钟, 完成比），算速度用
    double s7_rem;                    // 段 7 还要多少秒（s2a_opp_s7_rem；< 0 = 没有，退回整段算法）
    double total_shown;               // 显示过的总进度（只增不减）
} G;
// Python 线程（一个进程只起一次，常驻）
static int g_py_state;                // 0 没起 / 1 在等活或在跑 / -1 退出了（解释器自检失败或崩了）
static char *g_py_req, *g_py_res; static int g_py_has_res, g_py_rc;
static char g_progress_path[1200]; static off_t g_progress_off;
static FILE *g_log;

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static uint64_t footprint(void) {
    task_vm_info_data_t v; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&v, &n) == KERN_SUCCESS ? v.phys_footprint : 0;
}
static void plog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void plog(const char *fmt, ...) {   // 本单日志 <工作目录>/pack.log（上一单的留 .prev），同时进宿主日志
    char msg[2048]; va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    LOG("手机出包：%s", msg);
    if (!g_log) return;
    time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm); char ts[32]; strftime(ts, sizeof ts, "%F %T", &tm);
    fprintf(g_log, "[%s] %s\n", ts, msg); fflush(g_log);
}

// ---- 计时与快照（g_mu 内） ----
static void clock_run_locked(int on) {
    double t = now_s();
    if (on && !G.run_t0) { G.run_t0 = t; G.stage_t0 = t; }
    if (!on && G.run_t0) { G.elapsed_acc += t - G.run_t0; G.stage_acc += t - G.stage_t0; G.run_t0 = G.stage_t0 = 0; }
}
static const double S7_PER_KEY_S = 0.11;   // 段 7 每支着色器先验秒数（12-11 实机冷局一款大型 3D 游戏 20733 支 2299 秒 ≈ 0.11；原先 0.07 取自 Mac 判官 4 路）
static double run_clock_locked(void) { return G.elapsed_acc + (G.run_t0 ? now_s() - G.run_t0 : 0); }   // 本单在跑时钟（暂停不计）
static void s7_reset_locked(void) { G.s7_ph[0] = 0; G.s7_ph_t0 = 0; G.s7_hn = 0; G.s7_rem = -1; }
static void snap_locked(s2a_opp_snapshot *o) {
    memset(o, 0, sizeof *o);
    o->state = G.state; o->stage = G.stage; memcpy(o->status, G.status, sizeof o->status);
    o->stage_frac = G.stage_frac < 0 ? 0 : G.stage_frac > 1 ? 1 : G.stage_frac;
    double t = now_s();
    o->elapsed_s = G.elapsed_acc + (G.run_t0 ? t - G.run_t0 : 0);
    o->stage_elapsed_s = G.stage_acc + (G.stage_t0 ? t - G.stage_t0 : 0);
    // 总进度按时间：已用 / (已用 + 预计还要)。预计还要 = 当前段按实时速度推 + 后面各段先验（ios/onphone_verdict.m s2a_opp_eta）；只增不减（估计变大时不倒退）
    double prior[S2A_OPP_COUNT]; int done[S2A_OPP_COUNT];
    for (int i = 0; i < S2A_OPP_COUNT; i++) {
        prior[i] = ST[i].prior_s; done[i] = G.status[i] == S2A_OPP_ST_DONE || G.status[i] == S2A_OPP_ST_SKIPPED;
    }
    if (G.s7_keys > 0) prior[S2A_OPP_SHADER_BUILD] = G.s7_keys * S7_PER_KEY_S;
    int run = G.status[G.stage] == S2A_OPP_ST_RUNNING;
    o->eta_s = s2a_opp_total_eta(S2A_OPP_COUNT, prior, done, G.stage, run, o->stage_frac, o->stage_elapsed_s, S2A_OPP_SHADER_BUILD, G.s7_rem, &o->eta_rated);   // 规则见 onphone_verdict.h
    double tf = G.state == S2A_OPP_DONE ? 1 : o->elapsed_s + o->eta_s > 0 ? o->elapsed_s / (o->elapsed_s + o->eta_s) : 0;
    if (tf > G.total_shown) G.total_shown = tf;
    o->total_frac = G.total_shown;
    o->pause_why = G.pause_why; o->background = G.background; o->mem_warned = G.mem_warned;
    o->footprint = G.fp; o->avail = G.av; o->peak = G.peak;
    snprintf(o->gid, sizeof o->gid, "%s", G.gid); snprintf(o->name, sizeof o->name, "%s", G.name); snprintf(o->version, sizeof o->version, "%s", G.version);
    snprintf(o->src_name, sizeof o->src_name, "%s", G.src_name); snprintf(o->why, sizeof o->why, "%s", G.why); snprintf(o->note, sizeof o->note, "%s", G.note); snprintf(o->more, sizeof o->more, "%s", G.more); o->no_shaders = G.no_shaders;
    s2a_opp_degrade_note(S2AL(@"onphonePack.note.noPrecompile").UTF8String, G.degrade, o->degrade, sizeof o->degrade);
}
void s2a_onphone_pack_snapshot(s2a_opp_snapshot *o) { pthread_mutex_lock(&g_mu); snap_locked(o); pthread_mutex_unlock(&g_mu); }
static void notify_locked(int force) {   // 回调到主线程；进度类最多每秒 4 次，状态变化（force）立即
    double t = now_s();
    if (!G.cb || (!force && t - G.last_notify < 0.25)) return;
    G.last_notify = t;
    s2a_opp_snapshot *s = malloc(sizeof *s); if (!s) return; snap_locked(s);
    s2a_opp_cb cb = G.cb; void *ctx = G.ctx;
    dispatch_async(dispatch_get_main_queue(), ^{ cb(s, ctx); free(s); });
}

// ---- 终态文件 pack.state（脚本只认这个判出完没有，格式见 onphone_verdict.h s2a_opp_state_json） ----
static void write_state_locked(const char *state) {
    char line[512];
    if (!G.work[0] || s2a_opp_state_json(G.run_id, state, G.gid, G.stage + 1, line, sizeof line) < 0) { plog("【红】终态文件写不出（单号「%s」，状态 %s）", G.run_id, state); return; }
    NSString *p = [@(G.work) stringByAppendingPathComponent:@"pack.state"];
    if (![[NSData dataWithBytes:line length:strlen(line)] writeToFile:p atomically:YES]) plog("【红】终态文件写不进 %s（状态 %s）", p.UTF8String, state);
}

// ---- 续跑标记 job.json ----
static NSString *job_path(void) { return [@(G.job) stringByAppendingPathComponent:@"job.json"]; }
static void save_job_locked(void) {
    NSMutableArray *st = [NSMutableArray array];
    for (int i = 0; i < S2A_OPP_COUNT; i++) st[i] = @(G.status[i] == S2A_OPP_ST_RUNNING ? S2A_OPP_ST_TODO : G.status[i]);
    double el = G.elapsed_acc + (G.run_t0 ? now_s() - G.run_t0 : 0);
    NSDictionary *d = @{@"v": @1, @"srcs": G.srcs ?: @[], @"status": st,
                        @"gid": @(G.gid), @"name": @(G.name), @"version": @(G.version), @"src_name": @(G.src_name), @"elapsed": @(el),
                        @"failed": @(G.state == S2A_OPP_FAILED), @"why": @(G.why), @"note": @(G.note), @"more": @(G.more), @"no_shaders": @(G.no_shaders), @"degrade": @(G.degrade), @"stage": @(G.stage), @"run_id": @(G.run_id)};
    NSData *j = [NSJSONSerialization dataWithJSONObject:d options:NSJSONWritingPrettyPrinted error:nil];
    if (![j writeToFile:job_path() atomically:YES]) plog("【黄】续跑标记写不进 %s（App 被杀后要从头来）", job_path().UTF8String);
}
static NSDictionary *load_job(NSString *job) {
    NSData *d = [NSData dataWithContentsOfFile:[job stringByAppendingPathComponent:@"job.json"]];
    id o = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
    return [o isKindOfClass:NSDictionary.class] ? o : nil;
}
static NSString *str_of(id v) { return [v isKindOfClass:NSString.class] ? v : @""; }
static void apply_job_locked(NSDictionary *d) {
    G.srcs = [d[@"srcs"] isKindOfClass:NSArray.class] ? d[@"srcs"] : @[@{@"src": str_of(d[@"src"]), @"bookmark": str_of(d[@"bookmark"])}];   // 后一种 = 更新 App 前没跑完的活（那时只能选一个文件）
    snprintf(G.gid, sizeof G.gid, "%s", str_of(d[@"gid"]).UTF8String); snprintf(G.name, sizeof G.name, "%s", str_of(d[@"name"]).UTF8String);
    snprintf(G.version, sizeof G.version, "%s", str_of(d[@"version"]).UTF8String); snprintf(G.src_name, sizeof G.src_name, "%s", str_of(d[@"src_name"]).UTF8String);
    snprintf(G.why, sizeof G.why, "%s", str_of(d[@"why"]).UTF8String); snprintf(G.note, sizeof G.note, "%s", str_of(d[@"note"]).UTF8String);
    snprintf(G.degrade, sizeof G.degrade, "%s", str_of(d[@"degrade"]).UTF8String); snprintf(G.more, sizeof G.more, "%s", str_of(d[@"more"]).UTF8String); G.no_shaders = [d[@"no_shaders"] boolValue];
    snprintf(G.run_id, sizeof G.run_id, "%s", str_of(d[@"run_id"]).UTF8String);
    NSArray *st = [d[@"status"] isKindOfClass:NSArray.class] ? d[@"status"] : @[];
    for (int i = 0; i < S2A_OPP_COUNT; i++) { int v = (int)st.count == S2A_OPP_COUNT ? [st[i] intValue] : 0; G.status[i] = v == S2A_OPP_ST_DONE || v == S2A_OPP_ST_SKIPPED ? v : S2A_OPP_ST_TODO; }   // 段数与存档不同（段表改过）：存的段号对不上，全部从头跑
    G.stage = [d[@"stage"] intValue]; G.elapsed_acc = [d[@"elapsed"] doubleValue];
    G.state = [d[@"failed"] boolValue] ? S2A_OPP_FAILED : S2A_OPP_SAVED;
    if (G.state == S2A_OPP_FAILED && G.stage >= 0 && G.stage < S2A_OPP_COUNT) G.status[G.stage] = S2A_OPP_ST_FAILED;
}

// ---- 检查点 ----
static int stage_gpu_locked(int s) { return ST[s].gpu || (s == G.stage && G.sub_gpu); }   // 段级标志或当前分步声明了要 GPU（g_mu 内）
static int gate_locked(int gpu) {   // → 1 = 取消
    for (;;) {
        if (G.cancel) return 1;
        G.pause_why = (G.pause_why & ~S2A_OPP_PAUSE_BG_GPU) | (gpu && G.background ? S2A_OPP_PAUSE_BG_GPU : 0);
        if (!G.pause_why) break;
        if (G.state != S2A_OPP_PAUSED) {
            G.state = S2A_OPP_PAUSED; clock_run_locked(0); save_job_locked();
            plog("停在检查点（段「%s」，原因位 %d：1 玩家暂停 / 2 后台时间到 / 4 后台不能用 GPU）；此刻 phys_footprint %.1f MB", ST[G.stage].key, G.pause_why, footprint() / 1048576.0);
            notify_locked(1);
        }
        pthread_cond_wait(&g_cv, &g_mu);
    }
    if (G.state == S2A_OPP_PAUSED || G.state == S2A_OPP_PAUSING) {
        if (G.state == S2A_OPP_PAUSED) plog("继续（段「%s」）", ST[G.stage].key);
        G.state = S2A_OPP_RUNNING; clock_run_locked(1); notify_locked(1);
    }
    return 0;
}
int s2a_onphone_pack_py_check(void) { pthread_mutex_lock(&g_mu); int r = gate_locked(stage_gpu_locked(G.stage)); pthread_mutex_unlock(&g_mu); return r; }
void s2a_onphone_pack_py_gpu(int on) {   // Python 声明接下来这一步要不要 GPU（iPhone 后台不能往 GPU 交活）；声明「要」之后由调用方过一次检查点（在后台就停着等回前台）
    pthread_mutex_lock(&g_mu);
    if (G.sub_gpu != !!on) { G.sub_gpu = !!on; plog("  · 这一步%s GPU（段「%s」）", on ? "要" : "不再要", ST[G.stage].key); }
    pthread_mutex_unlock(&g_mu);
}
void s2a_onphone_pack_pause(void) {
    pthread_mutex_lock(&g_mu);
    if (G.active && !G.cancel) { G.pause_why |= S2A_OPP_PAUSE_USER; if (G.state == S2A_OPP_RUNNING) G.state = S2A_OPP_PAUSING; plog("玩家点了暂停"); notify_locked(1); }
    pthread_mutex_unlock(&g_mu);
}
void s2a_onphone_pack_continue(void) {
    pthread_mutex_lock(&g_mu);
    G.pause_why &= ~(S2A_OPP_PAUSE_USER | S2A_OPP_PAUSE_BG_EXPIRED);
    if (G.state == S2A_OPP_PAUSING && !(G.pause_why & ~S2A_OPP_PAUSE_BG_GPU)) G.state = S2A_OPP_RUNNING;
    pthread_cond_broadcast(&g_cv); notify_locked(1);
    pthread_mutex_unlock(&g_mu);
}
void s2a_onphone_pack_set_background(int bg) {
    pthread_mutex_lock(&g_mu);
    if (G.background != !!bg) { G.background = !!bg; if (G.active) plog("App %s（当前段「%s」%s）", bg ? "进后台" : "回前台", ST[G.stage].key, stage_gpu_locked(G.stage) && bg ? "要 GPU，停在检查点等回前台" : ""); }
    pthread_cond_broadcast(&g_cv); notify_locked(1);
    pthread_mutex_unlock(&g_mu);
}
void s2a_onphone_pack_bg_expired(int e) {
    pthread_mutex_lock(&g_mu);
    if (e) { if (G.active) { G.pause_why |= S2A_OPP_PAUSE_BG_EXPIRED; if (G.state == S2A_OPP_RUNNING) G.state = S2A_OPP_PAUSING; save_job_locked(); plog("后台时间快到：停在下一个检查点（已完成的段已落盘）"); } }
    else {
        G.pause_why &= ~S2A_OPP_PAUSE_BG_EXPIRED;
        if (G.state == S2A_OPP_PAUSING && !(G.pause_why & ~S2A_OPP_PAUSE_BG_GPU)) G.state = S2A_OPP_RUNNING;   // 回前台、没有别的暂停原因：同「继续」，不再显示正在暂停
    }
    pthread_cond_broadcast(&g_cv); notify_locked(1);
    pthread_mutex_unlock(&g_mu);
}
void s2a_onphone_pack_mem_warning(void) {
    pthread_mutex_lock(&g_mu);
    if (G.active) { G.mem_warned = 1; plog("【黄】收到内存告警（只记录、不拦）：段「%s」phys_footprint %.1f MB，可用 %.1f MB", ST[G.stage].key, footprint() / 1048576.0, os_proc_available_memory() / 1048576.0); notify_locked(1); }
    pthread_mutex_unlock(&g_mu);
}
int s2a_onphone_pack_active(void) { pthread_mutex_lock(&g_mu); int a = G.active; pthread_mutex_unlock(&g_mu); return a; }

// ---- 进度：段内分步 + 进度文件（tools/progress.py / progress.sh / nx_unpack 同一协议：时刻\t阶段\t已完成\t总数） ----
void s2a_onphone_pack_py_sub(const char *label, double lo, double hi) {
    struct stat st; off_t off = !stat(g_progress_path, &st) ? st.st_size : 0;
    pthread_mutex_lock(&g_mu);
    G.sub_lo = lo; G.sub_hi = hi; G.frac_override = 0; G.stage_frac = lo; g_progress_off = off;
    plog("  · %s（段内 %.0f%%–%.0f%%）", label ? label : "?", lo * 100, hi * 100);
    notify_locked(0); pthread_mutex_unlock(&g_mu);
}
void s2a_onphone_pack_py_frac(double f) {
    pthread_mutex_lock(&g_mu);
    G.frac_override = 1; G.stage_frac = G.sub_lo + (G.sub_hi - G.sub_lo) * (f < 0 ? 0 : f > 1 ? 1 : f);
    notify_locked(0); pthread_mutex_unlock(&g_mu);
}
static void native_progress(double f) { pthread_mutex_lock(&g_mu); G.stage_frac = f < 0 ? 0 : f > 1 ? 1 : f; notify_locked(0); pthread_mutex_unlock(&g_mu); }
static void tail_progress(void) {   // 读进度文件里这一分步开始后的新行。段 7：只认出库计数器（按时间占比折段内比例，s2a_opp_s7_frac）；别的段取最后一整行
    pthread_mutex_lock(&g_mu); off_t off = g_progress_off; int ov = G.frac_override, s7 = G.stage == S2A_OPP_SHADER_BUILD; pthread_mutex_unlock(&g_mu);
    if (ov || !g_progress_path[0]) return;
    FILE *f = fopen(g_progress_path, "r"); if (!f) return;
    char buf[65536]; long done = -1, total = 0, keys = 0; double f7 = -1; off_t end = off; char ph[64] = ""; double phf = -1;
    if (!fseeko(f, off, SEEK_SET)) {
        size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0;
        char *p = buf, *nl;
        while ((nl = strchr(p, '\n'))) {
            *nl = 0; end += nl - p + 1;
            char *c[4] = {0}; int k = 0; for (char *q = p; k < 4 && q; k++) { c[k] = q; q = strchr(q, '\t'); if (q) *q++ = 0; }
            if (k == 4) {
                long d = strtol(c[2], NULL, 10), tt = strtol(c[3], NULL, 10);
                if (s7) { double x = s2a_opp_s7_frac(c[1], d, tt, &keys); if (x >= 0) f7 = x; if (tt > 0) { snprintf(ph, sizeof ph, "%s", c[1]); phf = (double)(d < 0 ? 0 : d > tt ? tt : d) / tt; } }
                else { done = d; total = tt; }
            }
            p = nl + 1;
        }
    }
    fclose(f);
    pthread_mutex_lock(&g_mu);
    if (g_progress_off == off) g_progress_off = end;   // 期间开了新分步就不动
    if (g_progress_off == end && !G.frac_override) {
        if (keys > 0) G.s7_keys = keys;
        if (s7 && f7 >= 0) G.stage_frac = G.sub_lo + (G.sub_hi - G.sub_lo) * f7;
        if (s7 && ph[0] && phf >= 0) {   // 段 7 分步速度：分步换了就从头记；只留近 300 秒
            double rc = run_clock_locked();
            if (strcmp(ph, G.s7_ph)) { snprintf(G.s7_ph, sizeof G.s7_ph, "%s", ph); G.s7_ph_t0 = rc; G.s7_hn = 0; }
            int k = 0; for (int i = 0; i < G.s7_hn; i++) if (rc - G.s7_h[i].t <= 300) G.s7_h[k++] = G.s7_h[i];
            G.s7_hn = k; if (G.s7_hn == (int)(sizeof G.s7_h / sizeof G.s7_h[0])) { memmove(G.s7_h, G.s7_h + 1, sizeof G.s7_h - sizeof G.s7_h[0]); G.s7_hn--; }
            G.s7_h[G.s7_hn].t = rc; G.s7_h[G.s7_hn].f = phf; G.s7_hn++;
            double dt = rc - G.s7_h[0].t, df = phf - G.s7_h[0].f, rate = dt >= 30 && df > 0 ? df / dt : 0;
            G.s7_rem = s2a_opp_s7_rem(G.s7_ph, phf, rate, G.s7_keys, rc - G.s7_ph_t0);
        }
        else if (!s7 && done >= 0 && total > 0) G.stage_frac = G.sub_lo + (G.sub_hi - G.sub_lo) * (double)(done > total ? total : done) / total;
    }
    pthread_mutex_unlock(&g_mu);
}
static void *sampler(void *a) {
    (void)a;
    for (;;) {
        usleep(250000);
        pthread_mutex_lock(&g_mu); int act = G.active; pthread_mutex_unlock(&g_mu);
        if (!act) return NULL;
        tail_progress();
        static unsigned tick; if (++tick % 120 == 0) { pthread_mutex_lock(&g_mu); if (G.active && G.state == S2A_OPP_RUNNING) save_job_locked(); pthread_mutex_unlock(&g_mu); }   // 每 30 秒落一次已用时间（12-11 xres：段 7 中途被杀，续跑「已用」从 19:52 掉成 2:32）
        uint64_t fp = footprint(), av = os_proc_available_memory();
        pthread_mutex_lock(&g_mu); G.fp = fp; G.av = av; if (fp > G.peak) G.peak = fp; notify_locked(0); pthread_mutex_unlock(&g_mu);
    }
}

// ---- Python 段 ----
const char *s2a_onphone_pack_py_wait(void) {
    static char *cur;
    pthread_mutex_lock(&g_mu);
    while (!g_py_req) pthread_cond_wait(&g_cv, &g_mu);
    free(cur); cur = g_py_req; g_py_req = NULL;
    pthread_mutex_unlock(&g_mu);
    return cur;   // 下次调用前有效（ctypes c_char_p 当场拷走）
}
void s2a_onphone_pack_py_done(int rc, const char *json) {
    pthread_mutex_lock(&g_mu);
    free(g_py_res); g_py_res = strdup(json ? json : "{}"); g_py_rc = rc; g_py_has_res = 1;
    pthread_cond_broadcast(&g_cv); pthread_mutex_unlock(&g_mu);
}
static char **g_py_argv; static int g_py_argc;
static int (*g_py_main)(int, char **);
static void *py_thread(void *a) {
    (void)a;
    int rc = g_py_main(g_py_argc, g_py_argv);   // 正常不返回（phone_pack.py 常驻等活）；返回 = 自检失败（3）或解释器出事
    pthread_mutex_lock(&g_mu); g_py_state = -1; pthread_cond_broadcast(&g_cv); pthread_mutex_unlock(&g_mu);
    LOG("【红】手机出包：Python 线程退出了，Py_BytesMain 返回 %d（日志 py.log）", rc);
    return NULL;
}
static int spawn16(pthread_t *th, void *(*fn)(void *), void *arg) {   // 16 MB 栈（同 CPython 在苹果平台给线程的栈；缺省 pthread 只有 512 KB），用户发起档
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 16u << 20); pthread_attr_set_qos_class_np(&at, QOS_CLASS_USER_INITIATED, 0);
    int rc = pthread_create(th, &at, fn, arg); pthread_attr_destroy(&at); return rc;
}
typedef int (*dsh_compile_t)(const char *, int, const void *, size_t, const void *, size_t, const char *);
static int ensure_python(char *why, size_t wn) {   // 编排线程调，g_mu 外
    pthread_mutex_lock(&g_mu); int st = g_py_state; pthread_mutex_unlock(&g_mu);
    if (st == 1) return 0;
    if (st < 0) { snprintf(why, wn, "%s", S2AL(@"onphonePack.fail.python").UTF8String); return -1; }
    NSString *bundle = NSBundle.mainBundle.bundlePath; NSFileManager *fm = NSFileManager.defaultManager;
    // 两份 .NET 运行时同进程（探针 12-07 实测可共存）：先按宿主同样设 GC 环境、把宿主那份拉起来（给空代码调一次 s2a_dsh_compile，非 0 是预期），
    //   之后 Python 里 ctypes 加载 nx_unpack 的第二份运行时读同一组环境
    setenv("DOTNET_GCSegmentSize", "2000000", 0); s2a_gc_limit_apply();
    dsh_compile_t dsh = (dsh_compile_t)dlsym(RTLD_DEFAULT, "s2a_dsh_compile");
    if (dsh) {
        NSString *od = [@(G.job) stringByAppendingPathComponent:@"dsh_tmp"]; [fm createDirectoryAtPath:od withIntermediateDirectories:YES attributes:nil error:nil];
        unsigned char code[16] = {0}, ctl[16] = {0}; double t = now_s();
        int r = dsh("0000000000000000", 0, code, sizeof code, ctl, sizeof ctl, od.fileSystemRepresentation);
        plog("宿主 .NET 运行时已起（s2a_dsh_compile 空代码返回 %d，%.2f 秒）", r, now_s() - t); [fm removeItemAtPath:od error:nil];
    } else plog("【黄】宿主里没有 s2a_dsh_compile：照常往下（nx_unpack 的运行时单独起）");
    NSString *py = [bundle stringByAppendingPathComponent:@"Frameworks/Python.framework/Python"];
    void *h = dlopen(py.fileSystemRepresentation, RTLD_NOW | RTLD_GLOBAL);
    g_py_main = h ? (int (*)(int, char **))dlsym(h, "Py_BytesMain") : NULL;
    if (!g_py_main) {
        plog("【红】Python.framework 加载不了：%s（这份 App 没带手机出包组件？）", dlerror() ?: "?");
        pthread_mutex_lock(&g_mu); g_py_state = -1; pthread_mutex_unlock(&g_mu);
        snprintf(why, wn, "%s", S2AL(@"onphonePack.fail.python").UTF8String); return -1;
    }
    NSString *home = [bundle stringByAppendingPathComponent:@"onphone/python"], *pm = [bundle stringByAppendingPathComponent:@"onphone/s2a_py/pack/onphone/phone_pack.py"];
    NSString *pylog = [@(G.work) stringByAppendingPathComponent:@"py.log"], *prev = [pylog stringByAppendingString:@".prev"];
    [fm removeItemAtPath:prev error:nil]; [fm moveItemAtPath:pylog toPath:prev error:nil];
    setenv("PYTHONHOME", home.fileSystemRepresentation, 1); unsetenv("PYTHONPATH");
    setenv("PYTHONDONTWRITEBYTECODE", "1", 1); setenv("PYTHONUTF8", "1", 1); setenv("PYTHONUNBUFFERED", "1", 1); setenv("PYTHONNOUSERSITE", "1", 1);
    char exe[1024]; uint32_t n = sizeof exe; if (_NSGetExecutablePath(exe, &n)) snprintf(exe, sizeof exe, "%s/S2Arm", bundle.fileSystemRepresentation);   // 同探针：sys.executable 落在 App 包根
    NSArray<NSString *> *args = @[@(exe), @"-u", pm, @"--log", pylog,
                                 @"--nxu-lib", [bundle stringByAppendingPathComponent:@"Frameworks/s2a_nx_unpack.framework/s2a_nx_unpack"],
                                 @"--rw-lib", [bundle stringByAppendingPathComponent:@"Frameworks/s2a_rewrite.framework/s2a_rewrite"]];
    g_py_argc = (int)args.count; g_py_argv = calloc(args.count + 1, sizeof *g_py_argv);
    for (NSUInteger i = 0; i < args.count; i++) g_py_argv[i] = strdup(args[i].fileSystemRepresentation);
    pthread_mutex_lock(&g_mu); g_py_state = 1; pthread_mutex_unlock(&g_mu);
    pthread_t th;
    if (spawn16(&th, py_thread, NULL)) { pthread_mutex_lock(&g_mu); g_py_state = -1; pthread_mutex_unlock(&g_mu); snprintf(why, wn, "%s", S2AL(@"onphonePack.fail.python").UTF8String); return -1; }
    pthread_detach(th);
    plog("Python 线程已起：入口 %s，日志 %s", pm.UTF8String, pylog.UTF8String);
    return 0;
}
// 一个 Python 段：→ 0 成功 / 1 失败（why）/ 2 取消；res = 结果 JSON
static int run_py_stage(int s, NSDictionary **res, char *why, size_t wn) {
    if (ensure_python(why, wn)) return 1;
    NSString *job = @(G.job), *bundle = NSBundle.mainBundle.bundlePath;
    NSDictionary *req = @{@"stage": @(ST[s].py), @"job": job, @"srcs": [G.srcs valueForKey:@"src"], @"keys": @(G.keys), @"progress": @(g_progress_path),
                          @"shell": [job stringByAppendingPathComponent:@"shell"], @"engine": [job stringByAppendingPathComponent:@"engine.json"],
                          @"bundle": bundle};
    NSData *j = [NSJSONSerialization dataWithJSONObject:req options:0 error:nil];
    pthread_mutex_lock(&g_mu);
    g_py_has_res = 0; free(g_py_req); g_py_req = strndup(j.bytes, j.length);
    pthread_cond_broadcast(&g_cv);
    while (!g_py_has_res && g_py_state == 1) pthread_cond_wait(&g_cv, &g_mu);
    int rc = g_py_has_res ? g_py_rc : 1; char *out = g_py_res; g_py_res = NULL; int dead = !g_py_has_res;
    pthread_mutex_unlock(&g_mu);
    if (dead) { snprintf(why, wn, "%s", S2AL(@"onphonePack.fail.python").UTF8String); return 1; }
    NSDictionary *d = out ? [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytesNoCopy:out length:strlen(out) freeWhenDone:YES] options:0 error:nil] : nil;
    if (![d isKindOfClass:NSDictionary.class]) d = @{};
    if (res) *res = d;
    if (rc == 1) snprintf(why, wn, "%s", str_of(d[@"why"]).UTF8String);
    return rc == 0 ? 0 : rc == 2 ? 2 : 1;
}

// ---- 签名 / 装进游戏库（C 段） ----
// C 段的结论（同 Python 段交回的 verdict，格式见 ios/onphone_verdict.h）：段内调一次，编排线程在段结束时交给 s2a_opp_verdict 出结论行
static char g_cverdict[1024];
static void cverdict(const char *name, long n, const char *zero_why, const char *detail) {   // zero_why + detail = 为什么是 0（detail 是报错原文，可 NULL）
    NSDictionary *v = @{@"items": @[@[@(name), @(n)]], @"flags": @[], @"zero_why": [@(zero_why ?: "") stringByAppendingString:@(detail ?: "")]};
    NSData *j = [NSJSONSerialization dataWithJSONObject:v options:0 error:nil];
    snprintf(g_cverdict, sizeof g_cverdict, "%.*s", (int)j.length, (const char *)j.bytes);
}
static NSDictionary *read_json(NSString *p) { NSData *d = [NSData dataWithContentsOfFile:p]; id o = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil; return [o isKindOfClass:NSDictionary.class] ? o : nil; }
static BOOL write_json(NSString *p, NSDictionary *o) {
    NSData *d = [NSJSONSerialization dataWithJSONObject:o options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:nil];
    NSString *t = [p stringByAppendingFormat:@".%d.tmp", (int)getpid()];
    return d && [d writeToFile:t atomically:NO] && !rename(t.fileSystemRepresentation, p.fileSystemRepresentation);
}
static NSString *lib_dir(void) { return [[@(G.job) stringByAppendingPathComponent:@"lib"] stringByAppendingPathComponent:@(G.gid)]; }
// 签名：未签名程序包 out/package → lib/<号>/program/v-<sha 前 16>-onphone/ + catalogue.json（同 .s2arm 导入的布局），再用 program_resign 按手机上的签名身份签（同起局重签）
static int stage_sign(char *why, size_t wn) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *prog = [lib_dir() stringByAppendingPathComponent:@"program"], *pkg = [@(G.job) stringByAppendingPathComponent:@"out/package"];
    NSString *catp = [prog stringByAppendingPathComponent:@"catalogue.json"];
    if ([fm fileExistsAtPath:pkg]) {
        NSDictionary *cat = read_json([pkg stringByAppendingPathComponent:@"catalogue.unsigned.json"]);
        NSString *sha = str_of(cat[@"image_sha256"]);
        if (!cat || sha.length < 16) { snprintf(why, wn, S2AL(@"onphonePack.fail.detail").UTF8String, "catalogue.unsigned.json"); plog("【红】签名：程序包清单读不出（%s）", pkg.UTF8String); return 1; }
        NSString *vdir = [NSString stringWithFormat:@"v-%@-onphone", [sha substringToIndex:16]], *dst = [prog stringByAppendingPathComponent:vdir];
        [fm createDirectoryAtPath:prog withIntermediateDirectories:YES attributes:nil error:nil]; [fm removeItemAtPath:dst error:nil];
        NSError *e = nil;
        if (![fm moveItemAtPath:pkg toPath:dst error:&e]) { snprintf(why, wn, "%s", e.localizedDescription.UTF8String); return 1; }
        [fm removeItemAtPath:[dst stringByAppendingPathComponent:@"catalogue.unsigned.json"] error:nil];
        NSMutableDictionary *nc = [cat mutableCopy]; nc[@"dir"] = vdir;
        if (!write_json(catp, nc)) { snprintf(why, wn, S2AL(@"onphonePack.fail.detail").UTF8String, catp.lastPathComponent.UTF8String); return 1; }
    }
    NSDictionary *cat = read_json(catp); NSString *dir = str_of(cat[@"dir"]);
    if (!dir.length) { snprintf(why, wn, S2AL(@"onphonePack.fail.detail").UTF8String, "program/catalogue.json"); plog("【红】签名：%s 没有 dir", catp.UTF8String); return 1; }
    native_progress(0.3);
    NSString *vd = [prog stringByAppendingPathComponent:dir];
    char mod[2048], img[2048], w[512] = "";
    snprintf(mod, sizeof mod, "%s/Games/%s", vd.fileSystemRepresentation, G.gid); snprintf(img, sizeof img, "%s/S2AImages-%s.dylib", vd.fileSystemRepresentation, G.gid);
    NSString *data = [lib_dir() stringByAppendingPathComponent:@"资源包"];   // program_resign 只用它的上一级找 program/
    int r = s2a_program_resign_if_needed(getenv("HOME"), data.fileSystemRepresentation, G.gid, mod, img, sizeof mod, w, sizeof w);
    NSString *cur = [@(getenv("HOME") ?: "") stringByAppendingPathComponent:@"Library/Application Support/S2Arm/identity/current.json"];
    pthread_mutex_lock(&g_mu);
    if (r > 0) cverdict("签好的程序库", 1, "", NULL);
    else if (r < 0) cverdict("签好的程序库", 0, "签名没签成：", w);
    else cverdict("签好的程序库", 0, [fm fileExistsAtPath:cur] ? "program_resign 判不用签" : "手机上还没有签名证书（开始游戏时自动签）", NULL);
    if (r > 0) { G.note[0] = 0; plog("签名：已用手机上的签名证书签好（%s）", img); }
    else if (r < 0) { snprintf(G.note, sizeof G.note, S2AL(@"onphonePack.note.signFailed").UTF8String, w); plog("【黄】签名没签成（不拦，照常装进游戏库，开始游戏时会再签一次）：%s", w); }
    else if (![fm fileExistsAtPath:cur]) { snprintf(G.note, sizeof G.note, "%s", S2AL(@"onphonePack.note.noCert").UTF8String); plog("签名：手机上还没有签名证书（不拦，照常装进游戏库；导入证书后开始游戏时自动签）"); }
    else plog("签名：program_resign 判不用签");
    pthread_mutex_unlock(&g_mu);
    return 0;
}
// 资源包清单：散文件资源包（不是 game.img），index_sha256 = 各文件「相对路径\t大小」排序后的 sha256（只为快判 .applied 对得上；内容不逐字节算）
static int write_manifest(NSString *root, char *why, size_t wn) {
    NSFileManager *fm = NSFileManager.defaultManager; NSMutableArray *rows = [NSMutableArray array];
    NSDirectoryEnumerator *en = [fm enumeratorAtPath:root];
    for (NSString *rel in en) {
        if ([rel.lastPathComponent hasPrefix:@"."] || [rel isEqualToString:@"manifest.json"]) continue;
        NSDictionary *a = en.fileAttributes; if (![a.fileType isEqual:NSFileTypeRegular]) continue;
        [rows addObject:[NSString stringWithFormat:@"%@\t%llu", rel, a.fileSize]];
    }
    [rows sortUsingSelector:@selector(compare:)];
    NSData *all = [[rows componentsJoinedByString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
    uint8_t h[CC_SHA256_DIGEST_LENGTH]; CC_SHA256(all.bytes, (CC_LONG)all.length, h);
    NSMutableString *sha = [NSMutableString string]; for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) [sha appendFormat:@"%02x", h[i]];
    NSDictionary *m = @{@"index_sha256": sha, @"source": @"onphone", @"title_id": @(G.gid), @"files": @(rows.count)};
    if (!write_json([root stringByAppendingPathComponent:@"manifest.json"], m) ||
        ![[sha stringByAppendingString:@"\n"] writeToFile:[root stringByAppendingPathComponent:@".applied"] atomically:YES encoding:NSUTF8StringEncoding error:nil]) {
        snprintf(why, wn, S2AL(@"onphonePack.fail.detail").UTF8String, "manifest.json"); return 1;
    }
    plog("装库：资源包清单 %lu 个文件，index_sha256 %s", (unsigned long)rows.count, sha.UTF8String);
    return 0;
}
// ---- 装完后台编基础管线 ----
// 段 7 把逐对基础管线的清单与源码留在 <资源包>/shaders/direct/pipelines.ios<版本>/.bg/，这里在后台串行队列上逐款调
//   s2a_onphone_pipelines_bg_run（ios/onphone_pack_shader.m：已有输出跳过、可续、种子里的对先编）。
//   出包在跑时让路（s2a_onphone_pack_active 当 yield）：停下、清单留着；出包一结束（出好 / 失败 / 取消，runner 末尾 bg_after_pack）再起，
//   出好的那款排最前，其余款接着编——不在装库段里起（那时出包还算在跑，起了也当场让路；旧做法会让上一轮对着被换掉的旧资源包空转）。
//   游戏库出现时（App 每次起来）对所有款再扫一遍——被杀、玩着游戏退出的接着编，编完的没有清单、当场返回
void s2a_pipelines_bg_kick(const char *first_gid) {
#if TARGET_OS_TV
    (void)first_gid;   // tvOS 不编 onphone_pack_shader.m（没有段 7 着色器出库，不会留下 .bg 清单）
#else
    static dispatch_queue_t q; static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("s2a.pipelines.bg", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0)); });
    char docs[1024]; s2a_container_docs(docs, sizeof docs);
    NSString *D = @(docs), *one = first_gid ? @(first_gid) : nil;
    dispatch_async(q, ^{ @autoreleasepool {
        NSFileManager *fm = NSFileManager.defaultManager;
        NSString *games = [D stringByAppendingPathComponent:@"games"];
        NSMutableArray<NSString *> *order = [NSMutableArray arrayWithArray:[fm contentsOfDirectoryAtPath:games error:nil] ?: @[]];
        if (one) { [order removeObject:one]; [order insertObject:one atIndex:0]; }
        for (NSString *g in order) {
            if (g.length != 16) continue;
            char gd[1300], data[2200]; snprintf(gd, sizeof gd, "%s/%s", games.UTF8String, g.UTF8String);
            if (s2a_pack_root(data, sizeof data, gd) <= 0) continue;
            NSString *direct = [@(data) stringByAppendingPathComponent:@"shaders/direct"];
            NSString *seed = [NSString stringWithFormat:@"%s/wire/%@", gd, g];
            for (NSString *n in [fm contentsOfDirectoryAtPath:direct error:nil]) {
                if (![n hasPrefix:@"pipelines"]) continue;
                NSString *pd = [direct stringByAppendingPathComponent:n];
                if (![fm fileExistsAtPath:[pd stringByAppendingPathComponent:@".bg/plan.tsv"]]) continue;
                LOG("装完后台编基础管线：%s 开始（%s）", g.UTF8String, n.UTF8String);
                char sm[1600]; int rc = 5;
                for (int k = 0; k < 2 && rc == 5; k++) {   // 5 = 包换了：上一份作废，对换上来的这一份马上起一轮（它的清单在就编）
                    rc = s2a_onphone_pipelines_bg_run(pd.fileSystemRepresentation, seed.fileSystemRepresentation, s2a_onphone_pack_active, sm, sizeof sm);
                    LOG("装完后台编基础管线：%s 退出 %d：%s", g.UTF8String, rc, sm);
                }
                if (rc == 4) return;   // 让路给出包：余下各款也不起，出包结束后整轮再来
            }
        }
    } });
#endif
}

static void more_locked(NSString *t) {   // 加一条附加提示
    size_t n = strlen(G.more); snprintf(G.more + n, sizeof G.more - n, "%s%s", n ? "\n\n" : "", t.UTF8String); plog("【黄】提示：%s", t.UTF8String);
}
static NSString *installed_version(void) {   // 游戏库里这一款现在的版本；没装过为空
    char groot[1500]; if (s2a_program_games_root(groot, sizeof groot, getenv("HOME"))) return @"";
    return str_of(read_json([NSString stringWithFormat:@"%s/%s/program/catalogue.json", groot, G.gid])[@"display_version"]);
}
extern char *s2a_shell_save_request(const char *json) __attribute__((weak_import));   // ios/save_transfer.m：存档服务
static NSDictionary *save_request(NSDictionary *base, NSDictionary *op) {
    NSMutableDictionary *q = [base mutableCopy]; [q addEntriesFromDictionary:op];
    NSData *j = [NSJSONSerialization dataWithJSONObject:q options:0 error:nil]; NSString *js = [[NSString alloc] initWithData:j encoding:NSUTF8StringEncoding];
    char *raw = s2a_shell_save_request ? s2a_shell_save_request(js.UTF8String) : NULL; if (!raw) return nil;
    id r = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytesNoCopy:raw length:strlen(raw) freeWhenDone:YES] options:0 error:nil];
    return [r isKindOfClass:NSDictionary.class] ? r : nil;
}
// 覆盖安装前把这一款现在的存档备份成 .s2asave（存档管理「选择备份并检查…」能直接导回）。装库本身不碰存档，这份防的是新包读写坏旧存档。
//   放 games/<号>/SaveBackup，不放 SaveData：那里的备份包会被当成玩家拷进来的、主动问要不要导入（#2216）。只留最近 3 份。备不成照常装，提示里说明
static void save_backup(const char *game_docs) {
    NSString *t = nil; char *real = realpath(game_docs, NULL); if (!real) return;   // 服务层拒收含链接的路径（/var 是链接）
    NSString *gd = @(real); free(real);
    NSString *data = [gd stringByAppendingPathComponent:@"S2A/ryujinx"], *dir = [gd stringByAppendingPathComponent:@"SaveBackup"];
    NSFileManager *fm = NSFileManager.defaultManager;
    if (![fm fileExistsAtPath:[data stringByAppendingPathComponent:@"bis/user/save"]]) return;
    NSDictionary *game = read_json([@(G.job) stringByAppendingPathComponent:@"out/save-identity.json"]);
    NSDictionary *base = @{@"game": game ?: @{}, @"dataRoot": data, @"workRoot": [gd stringByAppendingPathComponent:@"S2A/save-transfer"], @"language": s2a_l10n_zh() ? @"zh-Hans" : @"en"};
    NSDictionary *st = save_request(base, @{@"operation": @"status"});
    if ([st[@"ok"] boolValue] && ![st[@"result"][@"hasSave"] boolValue]) { plog("存档备份：这一款还没有存档"); return; }
    NSDateFormatter *f = [NSDateFormatter new]; f.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"]; f.dateFormat = @"yyyyMMdd-HHmmss";
    NSString *name = [NSString stringWithFormat:@"%@.s2asave", [f stringFromDate:NSDate.date]];
    [fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    NSDictionary *r = [st[@"ok"] boolValue] ? save_request(base, @{@"operation": @"export", @"path": [dir stringByAppendingPathComponent:name]}) : st;
    if ([r[@"ok"] boolValue]) {
        NSArray *old = [[[fm contentsOfDirectoryAtPath:dir error:nil] filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF ENDSWITH '.s2asave'"]] sortedArrayUsingSelector:@selector(compare:)];
        for (NSUInteger i = 0; i + 3 < old.count; i++) [fm removeItemAtPath:[dir stringByAppendingPathComponent:old[i]] error:nil];
        plog("存档备份：%s/%s（%d 个文件）", dir.UTF8String, name.UTF8String, [r[@"result"][@"fileCount"] intValue]);
        t = [NSString stringWithFormat:S2AL(@"onphonePack.note.saveBackup"), [NSString stringWithFormat:@"games/%s/SaveBackup/%@", G.gid, name]];
    } else {
        NSString *m = str_of(r[@"error"][@"message"]); plog("【红】存档备份没做成（%s：%s），照常装", str_of(r[@"error"][@"code"]).UTF8String, m.UTF8String);
        t = [NSString stringWithFormat:S2AL(@"onphonePack.note.saveBackupFailed"), m.length ? m : @"?"];
    }
    pthread_mutex_lock(&g_mu); more_locked(t); pthread_mutex_unlock(&g_mu);
}
static int stage_install(char *why, size_t wn) {
    long parts = 0;   // 装进游戏库的包（资源包 / 程序包）
    NSFileManager *fm = NSFileManager.defaultManager; const char *home = getenv("HOME");
    char groot[1500], docs[1024], gd[1300], data[2200];
    s2a_container_docs(docs, sizeof docs); snprintf(gd, sizeof gd, "%s/games/%s", docs, G.gid);
    if (s2a_program_games_root(groot, sizeof groot, home) || s2a_pack_root(data, sizeof data, gd) <= 0) { snprintf(why, wn, S2AL(@"onphonePack.fail.detail").UTF8String, "games root"); return 1; }
    NSString *dstData = @(data), *dstProg = [[@(groot) stringByAppendingPathComponent:@(G.gid)] stringByAppendingPathComponent:@"program"];
    NSString *srcRoot = [@(G.job) stringByAppendingPathComponent:@"out/root"], *srcProg = [lib_dir() stringByAppendingPathComponent:@"program"];
    NSString *staged = [lib_dir() stringByAppendingPathComponent:@"资源包"], *trash = [@(G.job) stringByAppendingPathComponent:@"trash"];
    [fm createDirectoryAtPath:trash withIntermediateDirectories:YES attributes:nil error:nil];
    if (installed_version().length) save_backup(gd);
    NSError *e = nil;
    // ① 资源包：产物根 → lib/<号>/资源包（写清单与 .applied）→ 换下游戏库里的旧资源包（旧的进 trash，最后删）
    if ([fm fileExistsAtPath:srcRoot]) { [fm removeItemAtPath:staged error:nil]; if (![fm moveItemAtPath:srcRoot toPath:staged error:&e]) goto fail; }
    if ([fm fileExistsAtPath:staged]) {
        if (write_manifest(staged, why, wn)) return 1;
        native_progress(0.4);
        [fm createDirectoryAtPath:dstData.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
        if ([fm fileExistsAtPath:dstData] && ![fm moveItemAtPath:dstData toPath:[trash stringByAppendingPathComponent:@"data"] error:&e]) goto fail;
        if (![fm moveItemAtPath:staged toPath:dstData error:&e]) goto fail;
        plog("装库：资源包 → %s", data); parts++;
    }
    native_progress(0.6);
    // ② 程序包：各版本目录挪进游戏库的 program/，最后换上 catalogue.json（游戏库按它认这一款，放最后 = 前面任何一步失败都还是装之前的样子）
    if ([fm fileExistsAtPath:srcProg]) {
        [fm createDirectoryAtPath:dstProg withIntermediateDirectories:YES attributes:nil error:nil];
        for (NSString *n in [fm contentsOfDirectoryAtPath:srcProg error:nil]) {
            if ([n isEqualToString:@"catalogue.json"]) continue;
            NSString *d = [dstProg stringByAppendingPathComponent:n];
            if ([fm fileExistsAtPath:d]) [fm moveItemAtPath:d toPath:[trash stringByAppendingPathComponent:[@"prog-" stringByAppendingString:n]] error:nil];
            if (![fm moveItemAtPath:[srcProg stringByAppendingPathComponent:n] toPath:d error:&e]) goto fail;
        }
        NSString *cs = [srcProg stringByAppendingPathComponent:@"catalogue.json"], *cd = [dstProg stringByAppendingPathComponent:@"catalogue.json"];
        if ([fm fileExistsAtPath:cs] && rename(cs.fileSystemRepresentation, cd.fileSystemRepresentation)) { snprintf(why, wn, "%s", strerror(errno)); return 1; }
        plog("装库：程序包 → %s", dstProg.UTF8String); parts++;
    }
    native_progress(0.9);
    [fm removeItemAtPath:trash error:nil];
    dispatch_async(dispatch_get_main_queue(), ^{ if (s2a_shell_refresh) s2a_shell_refresh(); });
    cverdict("装进游戏库的包", parts, "产物里既没有资源包也没有程序包", NULL);
    return 0;
fail:
    snprintf(why, wn, "%s", e.localizedDescription.UTF8String ?: "?"); plog("【红】装库失败：%s", e.description.UTF8String); return 1;
}

// ---- 云端管线种子提前取（12-12） ----
// 段 7 的跑局知识快照按本机 wire/<号>/ 下的 pso_user.tsv、pso_cloud.tsv 出种子表 R 行（pack/onphone/phone_pack.py phone_pso_sources），随包 pso_manifest.tsv
//   就是开局的预热清单（graphics/nvn/gfx/nvn/nvn_mtl.m warm_paths）。原先云端种子到装库（段 11）才取、且 games/<号> 不在就不取（ios/cloud_seed.m）：
//   第一次在手机上出的款段 7 读不到云端种子，预热清单只剩本机记录（新款 = 没有），开局首遇全现编。
//   改为认出程序号后（段 2 前）建好 wire 目录就取（后台，与段 2–6 并行），段 7 开始前等它收尾；等不到（慢网 / 断网）照常出，只记一行
static void cloud_seed_early(int s) {
    if (s != S2A_OPP_SAVEID && s != S2A_OPP_SHADER_BUILD) return;
    char docs[1024]; s2a_container_docs(docs, sizeof docs);
    NSString *w = [NSString stringWithFormat:@"%s/games/%s/wire/%s", docs, G.gid, G.gid], *t = [w stringByAppendingPathComponent:@"pso_cloud.tsv"];
    [NSFileManager.defaultManager createDirectoryAtPath:w withIntermediateDirectories:YES attributes:nil error:nil];
    // 段 2：总是按 ETag 比对取一次（已有表且下载站没变 = 304）；段 7：表还没有才再取（续跑跳过了段 2，或段 2 那次没取到）
    if (s == S2A_OPP_SAVEID || ![NSFileManager.defaultManager fileExistsAtPath:t]) s2a_cloud_seed_fetch(docs, G.gid, 0);
    if (s != S2A_OPP_SHADER_BUILD) return;
    double t0 = now_s(); int r = s2a_cloud_seed_wait(G.gid, 60);
    plog("云端管线种子：段 7 前等了 %.1f 秒%s，%s", now_s() - t0, r ? "（到 60 秒还在取，不再等）" : "",
         [NSFileManager.defaultManager fileExistsAtPath:t] ? "本机有 pso_cloud.tsv，进种子表" : "本机没有 pso_cloud.tsv（没取到），种子表只用本机记录");
}

// ---- 预建开局管线（段 12，12-10） ----
// 这一款开局的前半段提前到出包末尾跑：按开局同一套取法定路径（启动上下文按款解析 → S2A_GAME_DATA / S2A_DOCS，宿主 direct_paths 同一份逻辑 → 着色器库 /
//   映射表 / DM_PSO_USER），图形层照开局建设备、读映射表、开本机归档（wire/<号>/pipelines，身份同开局），按种子两种深度模式各建一遍写进归档
//   （graphics/nvn/gfx/nvn/nvn_mtl.m nvn_pso_prebuild）。本进程从此就是这一款的（今天本来一进程一款：app.m library_play_go），
//   同进程接着点开始直接用；点别款走已有的「重开 App」。建不成不拦出包（游戏已装好，只是首局照旧现编），原因进日志与段结论
void s2a_direct_paths_ahead(uint64_t pid) __attribute__((weak_import));                              // graphics/nvn/host_adapt.m
int nvn_pso_prebuild(long *lines, uint64_t *compiled, uint64_t *written) __attribute__((weak_import));   // graphics/nvn/gfx/nvn/nvn_mtl.m
int s2a_app_bind_game(const char *gid);   // ios/app.m：本进程绑定这一款；已绑别款 / 已开过局回非 0
static int stage_prebuild(char *why, size_t wn) {
    (void)why; (void)wn;
    if (!s2a_direct_paths_ahead || !nvn_pso_prebuild) { cverdict("写进归档的开局管线", 0, "这个宿主没有直连图形层", NULL); return 0; }
    s2a_launch_ctx c; char w[600] = "";
    if (s2a_launch_ctx_resolve_game(&c, s2a_launch_ctx_bundle_dir(), getenv("HOME"), G.gid, w, sizeof w)) {
        plog("【黄】预建开局管线：按款解析启动上下文失败（%s），不预建，首局开局时照旧建", w); cverdict("写进归档的开局管线", 0, "启动上下文解析失败：", w); return 0; }
    if (s2a_app_bind_game(G.gid)) {
        plog("预建开局管线：本进程已开过局或已为别的游戏预建（一进程一款），这一款不预建，开局时照旧建"); cverdict("写进归档的开局管线", 0, "本进程已绑定别的游戏", NULL); return 0; }
    setenv("S2A_GAME_DATA", c.game_data, 1); setenv("S2A_DOCS", c.docs, 1);   // 同开局 launchctx.c export_env；选游戏时按同一上下文再写一遍，值相同
    native_progress(0.05);
    s2a_direct_paths_ahead(strtoull(G.gid, NULL, 16));   // 程序号 = 游戏号（单程序款；多程序合集根程序同号，切程序时宿主照旧换路径）
    long lines = 0; uint64_t compiled = 0, written = 0;
    int rc = nvn_pso_prebuild(&lines, &compiled, &written);
    native_progress(1);
    if (rc) { plog("【黄】预建开局管线没做成（退出 %d，原因见上面图形层的行），首局开局时照旧建", rc); cverdict("写进归档的开局管线", 0, "图形层预建失败，见 host.log", NULL); return 0; }
    plog("预建开局管线：清单 %ld 行 × 两种深度模式，预建 %llu 条，写入归档 %llu 条（%s）", lines, (unsigned long long)compiled, (unsigned long long)written, getenv("DM_PSO_USER") ?: "?");
    cverdict("写进归档的开局管线", (long)written, lines ? "清单里的管线归档里都已有（之前建过）" : "这一款没有预热清单（种子 / 本机清单都没有）", NULL);
    return 0;
}

// ---- 编排线程 ----

// 出包结束（出好 / 失败 / 取消，G.active 已清）：起装完后台编。出好的那款排最前（段 7 留下的逐对清单，种子里的对先编；没编到的运行时用基础版本顶上），
//   其余款（出包时让路停下的）接着编
static void bg_after_pack(const char *gid) { s2a_pipelines_bg_kick(gid && strlen(gid) == 16 ? gid : NULL); }
// 删工作目录前留下本单的子步日志（<工作目录>/logs.last，上一单的挪成 logs.prev）：段 7 出库的路数、各计数器用时只在 job 里的
//   shader_build.log / 出库 build.log / progress.tsv（12-09 第 10 局冷态段 7 3214 秒，出好后 job 整个删掉，拆不了账）。只拷 .log 与 progress.tsv，按相对路径放
static void keep_job_logs(NSString *job) {
    NSFileManager *fm = NSFileManager.defaultManager; NSString *work = job.stringByDeletingLastPathComponent;
    NSString *last = [work stringByAppendingPathComponent:@"logs.last"], *prev = [work stringByAppendingPathComponent:@"logs.prev"];
    [fm removeItemAtPath:prev error:nil]; [fm moveItemAtPath:last toPath:prev error:nil];
    NSDirectoryEnumerator *en = [fm enumeratorAtPath:job]; NSString *rel; int n = 0;
    while ((rel = en.nextObject)) {
        if (![rel.pathExtension isEqualToString:@"log"] && ![rel.lastPathComponent isEqualToString:@"progress.tsv"]) continue;
        NSString *src = [job stringByAppendingPathComponent:rel], *dst = [last stringByAppendingPathComponent:rel]; BOOL dir = NO;
        if (![fm fileExistsAtPath:src isDirectory:&dir] || dir) continue;
        [fm createDirectoryAtPath:dst.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
        if ([fm copyItemAtPath:src toPath:dst error:nil]) n++;
    }
    plog("子步日志 %d 份留在 %s（上一单的在 logs.prev）", n, last.UTF8String);
}

static void *runner(void *a) {
    (void)a;
    s2a_nx_pack_gc_init();   // 出包库的 .NET 运行时按出包余量选 GC 档：放在任何一段之前（解包段的 Python 经 ctypes 先用到同一个库，放到抽取段就晚了；只第一次生效）
    @autoreleasepool {
        NSMutableArray<NSURL *> *scoped = [NSMutableArray array]; NSMutableArray *srcs = [NSMutableArray array];
        pthread_mutex_lock(&g_mu);
        for (NSDictionary *f in G.srcs) {   // 逐个按书签取回访问权（路径可能变了：App 重装后容器换了位置）
            NSString *path = str_of(f[@"src"]); NSData *bm = [[NSData alloc] initWithBase64EncodedString:str_of(f[@"bookmark"]) options:0];
            if (bm.length) {
                BOOL stale = NO; NSError *e = nil;
                NSURL *u = [NSURL URLByResolvingBookmarkData:bm options:0 relativeToURL:nil bookmarkDataIsStale:&stale error:&e];
                if (u && [u startAccessingSecurityScopedResource]) { [scoped addObject:u]; path = u.path; }
                plog("原件书签：%s%s", u ? u.path.UTF8String : e.localizedDescription.UTF8String, stale ? "（书签已旧，照常用）" : "");
            }
            [srcs addObject:@{@"src": path, @"bookmark": str_of(f[@"bookmark"])}];
        }
        G.srcs = srcs;
        for (int s = 0; s < S2A_OPP_COUNT; s++) {
            if (G.status[s] == S2A_OPP_ST_DONE || G.status[s] == S2A_OPP_ST_SKIPPED) continue;
            G.stage = s;
            if (gate_locked(stage_gpu_locked(s))) goto cancelled;
            G.status[s] = S2A_OPP_ST_RUNNING; G.stage_frac = 0; G.sub_lo = 0; G.sub_hi = 1; G.frac_override = 0; G.sub_gpu = 0; s7_reset_locked(); G.stage_acc = 0; G.stage_t0 = G.run_t0 ? now_s() : 0;
            plog("▶ 段 %d「%s」开始：phys_footprint %.1f MB，可用 %.1f MB", s + 1, ST[s].key, footprint() / 1048576.0, os_proc_available_memory() / 1048576.0);
            notify_locked(1);
            pthread_mutex_unlock(&g_mu);
            char why[1024] = ""; int rc; NSDictionary *res = nil; double t0 = now_s(); uint64_t pk0 = footprint();
            g_cverdict[0] = 0;
            if (s == S2A_OPP_SHADER_BUILD) { pthread_mutex_lock(&g_mu); G.degrade[0] = 0; pthread_mutex_unlock(&g_mu); }   // 段 7 重跑：降级原因按这一次的结果重算
            cloud_seed_early(s);
            if (ST[s].kind == K_PY) rc = run_py_stage(s, &res, why, sizeof why);
            else rc = s == S2A_OPP_SIGN ? stage_sign(why, sizeof why) : s == S2A_OPP_INSTALL ? stage_install(why, sizeof why) : stage_prebuild(why, sizeof why);
            pthread_mutex_lock(&g_mu);
            if (G.cancel || rc == 2) goto cancelled;
            if (s == S2A_OPP_IDENTIFY && !rc) {
                snprintf(G.gid, sizeof G.gid, "%s", str_of(res[@"gid"]).UTF8String); snprintf(G.name, sizeof G.name, "%s", str_of(res[@"name"]).UTF8String);
                snprintf(G.version, sizeof G.version, "%s", str_of(res[@"version"]).UTF8String);
                NSArray *un = [res[@"unused"] isKindOfClass:NSArray.class] ? res[@"unused"] : @[];   // 一起选进来、但不是这款游戏的文件：照常出，点名说清
                if (un.count) more_locked([NSString stringWithFormat:S2AL(@"onphonePack.note.unused"), [un componentsJoinedByString:@"\n"]]);
                NSString *have = installed_version();   // 只提示不拦：常见于只选了本体、忘了更新文件
                if (have.length && G.version[0] && [have compare:@(G.version) options:NSNumericSearch] == NSOrderedDescending)
                    more_locked([NSString stringWithFormat:S2AL(@"onphonePack.note.older"), have, @(G.version)]);
                if (strlen(G.gid) != 16) { rc = 1; snprintf(why, sizeof why, S2AL(@"onphonePack.fail.detail").UTF8String, "title id"); }
            }
            plog("■ 段 %d「%s」%s：%.2f 秒，段前 %.1f MB、此刻 %.1f MB，峰值（全单）%.1f MB%s%s", s + 1, ST[s].key, rc ? "失败" : "完成",
                 now_s() - t0, pk0 / 1048576.0, footprint() / 1048576.0, G.peak / 1048576.0, why[0] ? "；" : "", why);
            if (rc) {
                G.status[s] = S2A_OPP_ST_FAILED; G.state = S2A_OPP_FAILED; clock_run_locked(0);
                snprintf(G.why, sizeof G.why, S2AL(@"onphonePack.fail.stage").UTF8String, s2a_onphone_pack_stage_name(s).UTF8String, why[0] ? why : "?");
                save_job_locked(); write_state_locked("fail"); notify_locked(1); G.active = 0; G.cb = NULL;
                // 失败单的子步日志也留一份到 logs.last（12-12：原先只有出好 / 取消才留，失败单的作业目录被「放弃」或下一单开新单删掉后，
                //   出库报错原文跟着没了，诊断包里只有「退出码 1」）。作业目录照旧不删（续跑要用）
                { NSString *j = @(G.job); pthread_mutex_unlock(&g_mu); keep_job_logs(j); }
                for (NSURL *u in scoped) [u stopAccessingSecurityScopedResource];
                bg_after_pack(NULL);
                return NULL;
            } else G.status[s] = S2A_OPP_ST_DONE;
            {   // 段结论行（零产出 = 【黄】具名行；判断只在 s2a_opp_verdict）
                id v = ST[s].kind == K_PY ? res[@"verdict"] : nil; NSData *vj = [v isKindOfClass:NSDictionary.class] ? [NSJSONSerialization dataWithJSONObject:v options:0 error:nil] : nil;
                NSString *vs = ST[s].kind == K_PY ? (vj ? [[NSString alloc] initWithData:vj encoding:NSUTF8StringEncoding] : @"") : @(g_cverdict);
                char line[1536]; s2a_opp_verdict(ST[s].key, vs.UTF8String, line, sizeof line); plog("%s", line);
            }
            if ([res[@"no_shaders"] boolValue] && !G.no_shaders) { G.no_shaders = 1; plog("【黄】这款的着色器在手机上没法提前准备（段「%s」得出），已提示建议用电脑出", ST[s].key); }
            if (s == S2A_OPP_SHADER_BUILD) {   // 降级要响：段 7 走了空库 / 运行时现编库，具名原因进快照（完成页黄条）与日志
                snprintf(G.degrade, sizeof G.degrade, "%s", str_of(res[@"degrade"]).UTF8String);
                if (G.degrade[0]) plog("【黄】本次没有预编，首次游玩会卡顿，原因：%s", G.degrade);
            }
            G.stage_frac = 1; save_job_locked(); notify_locked(1);
        }
        G.state = S2A_OPP_DONE; clock_run_locked(0);
        plog("🟢 出好了：%s（%s），用时 %.0f 秒，全单 phys_footprint 峰值 %.1f MB%s%s", G.name, G.gid, G.elapsed_acc, G.peak / 1048576.0, G.note[0] ? "；" : "", G.note);
        { NSString *j = @(G.job); pthread_mutex_unlock(&g_mu); keep_job_logs(j); [NSFileManager.defaultManager removeItemAtPath:j error:nil]; pthread_mutex_lock(&g_mu); }
        char done_gid[sizeof G.gid]; snprintf(done_gid, sizeof done_gid, "%s", G.gid);
        write_state_locked("ok");
        notify_locked(1); G.active = 0; G.cb = NULL; pthread_mutex_unlock(&g_mu);
        for (NSURL *u in scoped) [u stopAccessingSecurityScopedResource];
        bg_after_pack(done_gid);
        return NULL;
    cancelled:
        G.state = S2A_OPP_CANCELLING; notify_locked(1);
        { NSString *j = @(G.job); pthread_mutex_unlock(&g_mu); keep_job_logs(j); [NSFileManager.defaultManager removeItemAtPath:j error:nil]; pthread_mutex_lock(&g_mu); }
        G.state = S2A_OPP_CANCELLED; clock_run_locked(0); plog("已取消：工作目录已删（段「%s」）", ST[G.stage].key); write_state_locked("cancelled");
        for (int i = 0; i < S2A_OPP_COUNT; i++) if (G.status[i] == S2A_OPP_ST_RUNNING) G.status[i] = S2A_OPP_ST_TODO;   // 没做完的段不再显示进行中
        notify_locked(1); G.active = 0; G.cb = NULL; pthread_mutex_unlock(&g_mu);
        for (NSURL *u in scoped) [u stopAccessingSecurityScopedResource];
        bg_after_pack(NULL);
        return NULL;
    }
}

static void open_log(const char *work, int fresh) {
    NSString *p = [@(work) stringByAppendingPathComponent:@"pack.log"];
    if (fresh) { NSString *q = [p stringByAppendingString:@".prev"]; [NSFileManager.defaultManager removeItemAtPath:q error:nil]; [NSFileManager.defaultManager moveItemAtPath:p toPath:q error:nil]; }
    if (g_log) fclose(g_log);
    g_log = fopen(p.fileSystemRepresentation, "a");
}
// 本单的壳描述与引擎信息（ship_ext.py program 要 --shell 的随包表、driver 要 engine.json）：从 App 自己取，phone_pack.py 换掉壳清单校验（见那边说明）
static int prepare_job_files(void) {
    NSFileManager *fm = NSFileManager.defaultManager; NSString *job = @(G.job), *bundle = NSBundle.mainBundle.bundlePath;
    NSString *sr = [job stringByAppendingPathComponent:@"shell/root"]; [fm createDirectoryAtPath:sr withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *tb = [sr stringByAppendingPathComponent:@"S2AShell.tables"]; [fm removeItemAtPath:tb error:nil];
    if (![fm copyItemAtPath:[bundle stringByAppendingPathComponent:@"S2AShell.tables"] toPath:tb error:nil]) plog("【红】App 包里没有 S2AShell.tables（随包表清单）：程序包段会失败，这个 App 要用 pack/ship_ext.py container 重新组装");
    NSDictionary *info = NSBundle.mainBundle.infoDictionary; NSString *commit = str_of(info[@"S2ACommit"]);
    NSDictionary *eng = @{@"displayVersion": str_of(info[@"CFBundleShortVersionString"]), @"commit": commit,
                          @"shellId": str_of(info[@"S2AShellId"]).length ? info[@"S2AShellId"] : (commit.length >= 16 ? [commit substringToIndex:16] : @"onphone")};
    return write_json([job stringByAppendingPathComponent:@"engine.json"], eng) ? 0 : -1;
}
static int launch_locked(const char *work, const char *keys, s2a_opp_cb cb, void *ctx) {
    snprintf(G.work, sizeof G.work, "%s", work); snprintf(G.job, sizeof G.job, "%s/job", work); snprintf(G.keys, sizeof G.keys, "%s", keys ? keys : "");
    snprintf(g_progress_path, sizeof g_progress_path, "%s/progress.tsv", G.job);
    G.cb = cb; G.ctx = ctx; G.cancel = 0; G.pause_why = 0; G.mem_warned = 0; G.peak = 0; G.why[0] = 0; G.state = S2A_OPP_RUNNING; G.active = 1;
    for (int i = 0; i < S2A_OPP_COUNT; i++) if (G.status[i] == S2A_OPP_ST_FAILED) G.status[i] = S2A_OPP_ST_TODO;
    [NSFileManager.defaultManager createDirectoryAtPath:@(G.job) withIntermediateDirectories:YES attributes:nil error:nil];
    prepare_job_files(); save_job_locked(); clock_run_locked(1);
    char model[64] = "?"; size_t ml = sizeof model; sysctlbyname("hw.machine", model, &ml, NULL, 0);
    if (!G.run_id[0]) snprintf(G.run_id, sizeof G.run_id, "%08x%08x", (unsigned)time(NULL), arc4random());   // 老续跑标记里没有单号：这次补一个
    plog("==== 开始（单号 %s）：原件 %s，机型 %s，物理内存 %.0f MB，phys_footprint %.1f MB，可用 %.1f MB；Python 段见 py.log", G.run_id,
         [[G.srcs valueForKey:@"src"] componentsJoinedByString:@" ｜ "].UTF8String, model,
         NSProcessInfo.processInfo.physicalMemory / 1048576.0, footprint() / 1048576.0, os_proc_available_memory() / 1048576.0);
    write_state_locked("running");
    pthread_t th;
    if (spawn16(&th, runner, NULL)) { G.active = 0; G.state = S2A_OPP_FAILED; write_state_locked("fail"); return -1; }
    pthread_detach(th);
    if (!pthread_create(&th, NULL, sampler, NULL)) pthread_detach(th);
    notify_locked(1);
    return 0;
}
int s2a_onphone_pack_start(NSArray<NSDictionary *> *srcs, const char *work, const char *keys, s2a_opp_cb cb, void *ctx) {
    if (!srcs.count || !work || !*work) return -2;
    @autoreleasepool {
        pthread_mutex_lock(&g_mu);
        NSString *job = [@(work) stringByAppendingPathComponent:@"job"];
        if (G.active || load_job(job)) { pthread_mutex_unlock(&g_mu); return -1; }
        [NSFileManager.defaultManager removeItemAtPath:job error:nil];   // 没有续跑标记的残留（上一单写了一半）
        memset(G.status, 0, sizeof G.status); G.stage = 0; G.elapsed_acc = 0; G.s7_keys = 0; G.total_shown = 0; G.gid[0] = G.name[0] = G.version[0] = G.note[0] = G.more[0] = G.degrade[0] = 0; G.no_shaders = 0;
        snprintf(G.run_id, sizeof G.run_id, "%08x%08x", (unsigned)time(NULL), arc4random());   // 新单新号（续跑沿用 job.json 里的）
        G.srcs = srcs; NSString *first = str_of(srcs[0][@"src"]).lastPathComponent;   // 认出游戏名之前界面上先显示文件名
        snprintf(G.src_name, sizeof G.src_name, "%s", (srcs.count > 1 ? [NSString stringWithFormat:S2AL(@"onphonePack.src.many"), first, (int)srcs.count] : first).UTF8String);
        [NSFileManager.defaultManager createDirectoryAtPath:@(work) withIntermediateDirectories:YES attributes:nil error:nil];
        open_log(work, 1);
        int r = launch_locked(work, keys, cb, ctx);
        pthread_mutex_unlock(&g_mu);
        return r;
    }
}
int s2a_onphone_pack_saved(const char *work, s2a_opp_snapshot *out) {
    @autoreleasepool {
        pthread_mutex_lock(&g_mu);
        if (G.active) { snap_locked(out); pthread_mutex_unlock(&g_mu); return 1; }
        NSDictionary *d = load_job([@(work) stringByAppendingPathComponent:@"job"]);
        if (d) { snprintf(G.work, sizeof G.work, "%s", work); snprintf(G.job, sizeof G.job, "%s/job", work); apply_job_locked(d); snap_locked(out); }
        pthread_mutex_unlock(&g_mu);
        return d != nil;
    }
}
int s2a_onphone_pack_resume(const char *work, const char *keys, s2a_opp_cb cb, void *ctx) {
    @autoreleasepool {
        pthread_mutex_lock(&g_mu);
        NSDictionary *d = G.active ? nil : load_job([@(work) stringByAppendingPathComponent:@"job"]);
        if (!d) { pthread_mutex_unlock(&g_mu); return -1; }
        apply_job_locked(d); G.note[0] = 0;
        open_log(work, 0);
        int s = 0; while (s < S2A_OPP_COUNT - 1 && (G.status[s] == S2A_OPP_ST_DONE || G.status[s] == S2A_OPP_ST_SKIPPED)) s++;
        G.s7_keys = 0; G.total_shown = 0;   // 续跑：段 7 重新出库、着色器数重新从进度文件取；总进度按这次的估计重新起（不沿用上一单显示过的）
        plog("==== 续跑：从段「%s」起（已用 %.0f 秒）", ST[s].key, G.elapsed_acc);
        int r = launch_locked(work, keys, cb, ctx);
        pthread_mutex_unlock(&g_mu);
        return r;
    }
}
void s2a_onphone_pack_cancel(void) {
    pthread_mutex_lock(&g_mu);
    if (G.active) { G.cancel = 1; G.state = S2A_OPP_CANCELLING; plog("玩家点了取消：停在下一个检查点后清理"); pthread_cond_broadcast(&g_cv); notify_locked(1); pthread_mutex_unlock(&g_mu); return; }
    NSString *job = G.job[0] ? @(G.job) : nil;
    G.state = S2A_OPP_CANCELLED;
    for (int i = 0; i < S2A_OPP_COUNT; i++) if (G.status[i] == S2A_OPP_ST_RUNNING) G.status[i] = S2A_OPP_ST_TODO;
    if (!g_log && G.work[0]) open_log(G.work, 0);   // 冷启动后放弃上次的活：本次进程还没开过本单日志，接着写 pack.log
    if (G.run_id[0]) write_state_locked("cancelled");   // 放弃的是有单号的那单：终态落 cancelled
    pthread_mutex_unlock(&g_mu);
    if (job) { [NSFileManager.defaultManager removeItemAtPath:job error:nil]; plog("放弃上次的活：工作目录已删"); }
}
