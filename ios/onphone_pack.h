// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 手机出包（0.8.0）：玩家在 iPhone 上选原件 → 出成游戏库里可玩的一款。编排层（ios/onphone_pack.m），界面在 ios/onphone_pack_ui.m。
//   段表固定十段（下面 S2A_OPP_*），按顺序跑；Python 段经嵌入的 CPython（pack/onphone/phone_pack.py，一个进程只起一次、常驻等活）跑，
//   原生段在本进程直接调。每段报段内比例，总比例按段权重折算。
//   控制：暂停（停在下一个检查点：段边界，或段内 Python 每次进程内跑脚本 / 调原生库前、原生段自己调 check 时）/ 继续 / 取消（停在检查点后删掉临时目录）。
//   续跑：每段跑完把「已完成的段」写进 <工作目录>/job/job.json；App 被杀后再进来，s2a_onphone_pack_saved 能读出上次的活，
//   s2a_onphone_pack_resume 从第一个没完成的段接着跑（原件经安全作用域书签重新取得访问权）。
//   不设任何门：慢、内存紧都只记录和提示（快照里的 footprint / avail、mem_warned），不拦。
// 线程：除注明外都可在任意线程调；回调一律在主线程。
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {   // 段号（顺序即执行顺序）
    S2A_OPP_IDENTIFY = 0,   // 认游戏：nx_unpack --inspect + pack/source_pick.py（Python）
    S2A_OPP_SAVEID,         // 存档身份：pack/save_identity.py --inspect（Python）
    S2A_OPP_UNPACK,         // 解包：nx_unpack 完整解包（Python 调原生库）
    S2A_OPP_REWRITE,        // 改写：播种 + 逐款表 / 宽屏扫描 / 各模块改写 / 能力清单（Python）
    S2A_OPP_PROFILE,        // 推导临时档：pack/direct_profile_stage.py（Python，同 Mac 编排 pack/orch/stages.py _direct_profile）
    S2A_OPP_SHADER_EXTRACT, // 着色器抽取（Python 经 ctypes 调 s2a_nx_unpack 库的 s2a_nx_extract_main；配置档取上一段选中的）
    S2A_OPP_SHADER_BUILD,   // 着色器出库与预编（Python：pack/onphone/shader_build.py；要 GPU：在后台时暂停等回前台）
    S2A_OPP_KIT,            // 程序件：存档身份核进产物根 + 取件（Python）
    S2A_OPP_PACKAGE,        // 程序包：ship_ext.py program + meta / 未签名清单（Python）
    S2A_OPP_SIGN,           // 签名：用手机上的签名证书签程序库（ios/program_resign.m；没证书只提示，不拦）
    S2A_OPP_INSTALL,        // 装进游戏库：程序包与资源包改名就位、写清单，刷新游戏库
    S2A_OPP_PREBUILD,       // 预建开局管线：这一款开局的前半段提前跑，按种子把首装开局那一段的管线建进本机归档（graphics/nvn nvn_pso_prebuild）
    S2A_OPP_COUNT
};

enum {   // 段状态
    S2A_OPP_ST_TODO = 0, S2A_OPP_ST_RUNNING, S2A_OPP_ST_DONE, S2A_OPP_ST_SKIPPED /* 未接入 */, S2A_OPP_ST_FAILED
};
enum {   // 整体状态
    S2A_OPP_IDLE = 0,       // 没有活
    S2A_OPP_RUNNING,
    S2A_OPP_PAUSING,        // 玩家点了暂停，正等当前步骤走到检查点
    S2A_OPP_PAUSED,         // 停在检查点（玩家暂停 / 后台时间到 / 后台不能用 GPU 的段在等回前台）
    S2A_OPP_CANCELLING,
    S2A_OPP_DONE,           // 装进游戏库了
    S2A_OPP_FAILED,         // why 是真实原因；工作目录留着，可重试（从失败的段接着跑）或放弃
    S2A_OPP_CANCELLED,
    S2A_OPP_SAVED           // 上次没跑完的活（App 被杀 / 重开），等玩家点继续
};
enum {   // 暂停的来由（位）
    S2A_OPP_PAUSE_USER = 1, S2A_OPP_PAUSE_BG_EXPIRED = 2, S2A_OPP_PAUSE_BG_GPU = 4
};

typedef struct {
    int state, stage;                       // stage = 当前（或最后跑的）段号
    int status[S2A_OPP_COUNT];              // 每段状态
    double stage_frac, total_frac;          // 0–1
    double elapsed_s;                       // 已用时间（只算在跑的时间，续跑累加；暂停不计）
    double stage_elapsed_s;
    int pause_why;                          // S2A_OPP_PAUSE_* 位
    int background;                         // App 在后台
    int mem_warned;                         // 跑的过程中收到过内存告警（只提示）
    uint64_t footprint, avail, peak;        // phys_footprint / os_proc_available_memory / 峰值（字节）
    char gid[20], name[256], version[64];   // 认出游戏后才有
    char src_name[256];                     // 原件文件名
    char why[1024];                         // 失败原因（给玩家看的一句话，已按界面语言；细节进日志）
    char note[512];                         // 完成后的提示（例如还没有签名证书），没有为空
    double eta_s; int eta_rated;            // 预计还要多少秒（ios/onphone_verdict.h s2a_opp_eta）；eta_rated = 1 按当前段实时速度推的，0 = 还在估（先验）
    char more[2048];                      // 附加提示，每条一段（整句已按界面语言）：有文件不是这款的、会换成更旧的版本、存档备份在哪；没有为空
    int no_shaders;                         // 已经知道这款在手机上没法提前准备着色器（段 5 / 6 得出，出包还在跑时就提示）
    char degrade[1024];                     // 降级黄条（段 7 出了空库 / 运行时现编库：整句已按界面语言，含具名原因）；正常出库为空
} s2a_opp_snapshot;

typedef void (*s2a_opp_cb)(const s2a_opp_snapshot *s, void *ctx);

// 开始一单（同时只有一单）：src = 原件路径；bookmark = 原件的安全作用域书签（续跑时重新取访问权；可 NULL），work_dir = 工作目录（同卷，建议
//   Library/Application Support/S2Arm/onphone_pack）；keys = prod.keys 路径。cb 在主线程回调（状态变化即回，进度最多每秒 4 次）。
//   返回 0 已开始；-1 已有一单在跑或上次的活没处理（先继续或放弃）；-2 参数不对
#ifdef __OBJC__   // srcs：玩家选的文件（本体 / 升级档 / DLC 可以分几个），每个 {src 路径, bookmark 书签 base64}
int s2a_onphone_pack_start(NSArray<NSDictionary *> *srcs, const char *work_dir, const char *keys, s2a_opp_cb cb, void *ctx);
#endif
// 读出上次没跑完的活（App 重开后调一次）：有 → 1，快照填好（state = S2A_OPP_SAVED 或 FAILED）；没有 → 0
int s2a_onphone_pack_saved(const char *work_dir, s2a_opp_snapshot *out);
// 接着跑上次的活 / 失败后重试（从第一个没完成的段起）：0 已开始；-1 没有可续的活或正在跑
int s2a_onphone_pack_resume(const char *work_dir, const char *keys, s2a_opp_cb cb, void *ctx);
void s2a_onphone_pack_pause(void);
void s2a_onphone_pack_continue(void);
void s2a_onphone_pack_cancel(void);     // 跑着的：停在检查点后清理；没在跑的（上次留下的 / 失败的）：当场清理
void s2a_onphone_pack_set_background(int bg);   // 界面层按前后台调；后台时 GPU 段停在检查点等回前台
void s2a_onphone_pack_bg_expired(int expired);   // 后台时间快到：1 = 停在下一个检查点（不丢进度），0 = 解除
void s2a_onphone_pack_mem_warning(void);
void s2a_onphone_pack_snapshot(s2a_opp_snapshot *out);
const char *s2a_onphone_pack_stage_key(int stage);   // 段名的本地化键（S2AL；日志里认段用）
#ifdef __OBJC__
@class NSString;
NSString *s2a_onphone_pack_stage_name(int stage);    // 段名（已按界面语言）
#endif
int s2a_onphone_pack_stage_needs_gpu(int stage);
void s2a_pipelines_bg_kick(const char *first_gid);   // 装完后台编基础管线：游戏库里所有款（有没编完的清单才编），first_gid 这一款排最前（可 NULL）；出包在跑时让路；后台串行队列，立即返回
int s2a_onphone_pack_active(void);   // 有一单在跑（含暂停中）

// Python 段（pack/onphone/phone_pack.py 经 ctypes 调；不给别处用）
const char *s2a_onphone_pack_py_wait(void);                 // 阻塞到有活：返回请求 JSON；退出时 NULL
void s2a_onphone_pack_py_done(int rc, const char *json);    // rc 0 成功 / 1 失败 / 2 取消；json = {"why":…,"gid":…,…}
int s2a_onphone_pack_py_check(void);                        // 检查点：暂停时阻塞；取消返回 1
void s2a_onphone_pack_py_gpu(int on);                      // 声明当前分步要不要 GPU（只有段 7 的首查预热要）；要时随后过一次检查点
void s2a_onphone_pack_py_sub(const char *label, double lo, double hi);   // 段内分步：段内比例区间 [lo, hi]，区间内按进度文件（tools/progress.py 协议）推进
void s2a_onphone_pack_py_frac(double f);                    // 当前分步内的比例（0–1），盖过进度文件
int s2a_onphone_pymem_install(void);                        // Python RAW 域 ≥ 1 MB 走 mmap、释放即还（ios/onphone_pymem.m）：0 装上 / 1 已装 / -1 没有 Python

#ifdef __cplusplus
}
#endif
