// 启动上下文（LaunchContext，11-07 启动器线：iOS「一个 App 装多款游戏」的宿主侧第一刀）：一进程一款，起局前冻结「这一局是哪款、各个根在哪」。
//   来源二选一：
//   ① 上下文文件：环境变量 S2A_LAUNCH_CTX=<文件>（iOS 从桌面点开带不了环境，可写进 Documents/env.txt，构造期 99 就生效）。
//      文件每行「键<TAB>值」，# 起注释；值是绝对路径，或 @bundle/<相对>（可执行文件所在目录 = App 包）、@home/<相对>（$HOME），S2A_LAUNCH_CTX 本身同样可用这两个前缀。
//      键：version（必填，只认 1）、game_id（必填，[A-Za-z0-9._-]）、build_id、images（必填，镜像包）、module_dir（必填，随行表 + main.npdm 所在）、
//      caps_dir（缺省 = module_dir）、game_data（必填，资源包根）、docs（必填，本款文档根）、ryu_data（缺省 = <docs>/S2A/ryujinx）。
//      不认的键 = 报错（版本化，不静默吞）。host.log 本刀仍是进程级（os.c 构造期 100 就打开 $HOME/Documents/host.log），文件里不收 log_dir。
//      冻结时把 S2A_GAME_DATA / S2A_DOCS / S2A_RYU_DATA / S2A_LAUNCH_GAME_ID 写进进程环境（覆盖），C# 服务层（Exports.cs / NxColdStart.cs）与
//      原生各读者照旧按这三个变量取根——冻结在 iOS 构造期（vawin.c 101）/ main 开头，早于 S2A_Init。
//   ② 没有 S2A_LAUNCH_CTX：兼容解析器按现行单款规则填同一个结构，且不写任何环境变量（现行单款包行为完全不变）：
//      模块目录 / 能力清单目录 = 可执行文件目录，镜像包 = <可执行文件目录>/Frameworks/S2AImages.dylib，
//      资源包根 = S2A_GAME_DATA（非空）否则 $HOME/Documents/资源包，文档根 = S2A_DOCS（非空）否则 $HOME/Documents，
//      Ryujinx 数据根 = S2A_RYU_DATA（非空）否则 $HOME/Documents/S2A/ryujinx，日志目录 = $HOME/Documents。
//   ③ 多款容器（11-07 P2 单款启动门，共用布局约定 v1）：App 包根（可执行文件目录）有 s2a_catalogue.json 且有 Games/ 目录、且没设 S2A_LAUNCH_CTX
//      （显式上下文文件优先，自动化局照用 ①）。构造期不冻结：玩家还没选游戏，s2a_launch_ctx_get() 在选之前回 NULL（error 说「还没选游戏」），
//      所以任何在 Play 之前读游戏相关值的读者都拿不到、不会读到别款或全局缺省；s2a_launch_ctx_select(gid) 按布局构造、校验、冻结、写环境：
//      模块目录 = 能力清单目录 = <App>/Games/<gid>，镜像包 = <App>/Frameworks/S2AImages-<gid>.dylib，文档根 = $HOME/Documents/games/<gid>，
//      资源包根 = <文档根>/资源包，Ryujinx 数据根 = <文档根>/S2A/ryujinx，host.log 目录仍是进程级 $HOME/Documents。
//      地址窗口在构造期由宿主对 Games/ 下每一款按单款同一套算法算需求、取最大占（vawin.c s2a_window_container_need；各款地址空间类型不一致 = 报红不占），
//      包里没有窗口表；envfile.c 构造期只读进程级 Documents/env.txt，
//      本款 <文档根>/env.txt 在 host_run 开头补读（s2a_launch_ctx_game_env_dir）。
//   Mac 宿主的模块目录仍取命令行 argv[1]（module_dir / images 只给 iOS 装载用）；文档 / 资源 / 数据根两端同一口径。
#ifndef S2A_LAUNCH_CTX_H
#define S2A_LAUNCH_CTX_H
#include <stddef.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "../../graphics/nvn/gfx/nvn/dmsh_chain.h"   // DMSH_CHAIN：本宿主认的直连着色器库翻译链版本（s2a_direct_chain_stale）

enum { S2A_LCTX_COMPAT = 0, S2A_LCTX_FILE = 1, S2A_LCTX_CONTAINER = 2 };
#define S2A_LCTX_PATH 1024
typedef struct s2a_launch_ctx {
    int source;                       // S2A_LCTX_COMPAT / S2A_LCTX_FILE
    int from_program;                 // 多款容器：1 = 这款程序从资源包旁的程序包 program/ 取（通用壳，11-16），0 = App 包内
    char ctx_path[S2A_LCTX_PATH];     // 上下文文件（兼容 = 空）
    char game_id[128], build_id[128]; // 兼容 = 空（单款包不需要）
    char bundle_dir[S2A_LCTX_PATH];   // 可执行文件目录（iOS = App 包）
    char images[S2A_LCTX_PATH];       // 外置镜像包（loader.c ext_pack）
    char module_dir[S2A_LCTX_PATH];   // 随行表 / main.npdm / programs（host_main.c、vawin.c）
    char caps_dir[S2A_LCTX_PATH];     // 能力清单 s2a_caps.tsv 所在（ios/settings.m）
    char game_data[S2A_LCTX_PATH];    // 资源包根（S2A_GAME_DATA）
    char ryu_data[S2A_LCTX_PATH];     // Ryujinx 数据根（S2A_RYU_DATA，存档在这下面）
    char docs[S2A_LCTX_PATH];         // 文档根（S2A_DOCS：wire / 补丁 / 档位梯子 / threads.txt / env.txt …）
    char log_dir[S2A_LCTX_PATH];      // host.log 所在（本刀进程级 = $HOME/Documents）
} s2a_launch_ctx;

// 纯解析（不碰进程环境之外的状态、不写环境）：exe_dir / home 由调用方给，ctx_path 为 NULL 或空 = 兼容解析。成功回 0；失败回 -1，why 写原因
int s2a_launch_ctx_resolve(s2a_launch_ctx *c, const char *exe_dir, const char *home, const char *ctx_path, char *why, size_t why_n);
// 多款容器（③）的纯解析：bundle_dir = App 包根，home = $HOME；校验 gid 字符（[A-Za-z0-9._-]、不以 . 开头）、gid 在 <包根>/s2a_catalogue.json 的 title_id 里、
//   Games/<gid>/ 是目录、Frameworks/S2AImages-<gid>.dylib 是文件。成功回 0（source = S2A_LCTX_CONTAINER）；失败回 -1，why 写原因，结构清空
int s2a_launch_ctx_resolve_game(s2a_launch_ctx *c, const char *bundle_dir, const char *home, const char *gid, char *why, size_t why_n);
// 包根是不是多款容器布局（有 s2a_catalogue.json 且有 Games/ 目录）
int s2a_launch_ctx_is_container_dir(const char *bundle_dir);
// 独立 App（一 App 一游戏）：包根清单只有一款、且它的程序库在 App 包里（Frameworks/S2AImages-<号>.dylib + Games/<号>/）→ 1，gid 写这款；否则 0。纯函数
int s2a_launch_ctx_single_game(const char *bundle_dir, char *gid, size_t gid_n);
// 本进程是不是多款容器模式（③：容器布局且没设 S2A_LAUNCH_CTX）；只看包根与环境，不冻结、不读任何一款的文件，构造期可调
int s2a_launch_ctx_container(void);
// App 包根（可执行文件目录），不冻结；取不到为空串
const char *s2a_launch_ctx_bundle_dir(void);
// 多款容器选游戏（主线程，界面 Play 后、起宿主前）：按 ③ 构造本款上下文、校验、建本款文档根、冻结、写 S2A_GAME_DATA / S2A_DOCS / S2A_RYU_DATA / S2A_LAUNCH_GAME_ID。
//   成功回 NULL，之后 s2a_launch_ctx_get() 回本款；失败回原因（不冻结，可换一款再选）。不是容器模式 / 本进程已选过 = 拒绝（一进程一款：请关掉 App 重新打开）
const char *s2a_launch_ctx_select(const char *gid);
// 上一次 s2a_launch_ctx_select 被拒的类别（给玩家看的话按它选，原文只进日志）：
//   APP_INCOMPLETE = 这款在 App 里不完整（不在清单、随行目录 / 镜像包不在）→ 在电脑上重新装到 iPhone；STORAGE = 建不了本款文档目录（多半存储满）；OTHER = 其余
//   NEEDS_UPDATE = 这款程序是按别的宿主约定号出的（s2a_host_abi_check 对不上，诊断码 ios_host_abi_mismatch）→ 在电脑上按新版更新这款
//   NEEDS_RESIGN = 这款程序包签名对不上本机这份 App（注册签名 / 库校验失败、或程序库和清单 image_sha256 不符）→ 在电脑上重新签名推回去
enum { S2A_SELECT_OTHER = 0, S2A_SELECT_APP_INCOMPLETE = 1, S2A_SELECT_STORAGE = 2, S2A_SELECT_NEEDS_UPDATE = 3, S2A_SELECT_NEEDS_RESIGN = 4 };
int s2a_launch_ctx_select_kind(void);
// 宿主约定号核对（11-16，runtime/include/s2a_host_abi.h S2A_HOST_ABI）：这款产物上记的号——程序包自带的清单 program_catalogue
//   （程序挪出 App 后随程序走的 program/catalogue.json：{schema, title_id, host_abi, chain, rewriter_id, image, image_sha256}）优先；
//   它不在（NULL 或文件不存在）退回 App 包根清单 app_catalogue（s2a_catalogue.json）里这款的条目；都没记 host_abi = 本字段之前出的包，按 1。
//   → 0 对得上；1 对不上（*have 写产物上的号，记成非数字时写 -1）；-1 读不了或程序清单不是这一款（why 写原因）。纯函数，不碰进程状态
int s2a_host_abi_check(const char *program_catalogue, const char *app_catalogue, const char *gid, int *have, char *why, size_t why_n);
// 本款程序包清单的位置：<资源包根的上一级>/program/catalogue.json（资源包根见 s2a_docs.h s2a_pack_root）；程序挪出 App 之前不存在
int s2a_program_catalogue_path(char *out, size_t n, const char *game_data);
// 出包版本 / 运行版本两行（12-03：起局日志第一屏对照，诊断卡头读它；private-tools ops/diag_card.py）。program_catalogue = 本款程序包清单
//   （s2a_program_catalogue_path；NULL / 不在 = 程序在 App 包里），清单里这款的 packed_by_version / packed_by_build 由电脑出包时写（pack/jobs/core.py packed_by）；
//   run_ver / run_build = 本 App 的版本字（S2ADisplayVersion）与提交号（S2ACommit，取前 9 位）。packed / run 各写一行（不带换行）。纯函数，只读清单
void s2a_version_lines(const char *program_catalogue, const char *gid, const char *run_ver, const char *run_build,
                       char *packed, size_t pn, char *run, size_t rn);
// 「更新这款」换过着色器库的包（<资源包根 game_data>/shaders/direct/updated_by.json，pack/jobs/sgrade_bf.py _install_lib 写）：写「着色器库版本：…」一行、回 1；
//   没换过（文件不在 = 库和程序同一次出的）、读不了或不是这一款 → 0、out 为空串
int s2a_lib_version_line(const char *game_data, const char *gid, char *out, size_t n);
// 本款程序包（<程序包根>/<游戏号>/program/）：有清单 → 写随行目录与镜像包路径（各 S2A_LCTX_PATH 字节）、回 1；没有程序包 → 0；清单读不了 / 没这款 / 缺件 → -1。
//   s2a_launch_ctx_resolve_game 同一套取法；多款容器构造期算地址窗口时（vawin.c s2a_window_container_need）逐款调
int s2a_program_game_paths(const char *home, const char *gid, char *module_dir, char *images, char *why, size_t why_n);
// 各款程序包 / 资源包所在的根（<容器>/Library/Application Support/S2Arm/games，备用位置在就取它，同 s2a_pack_root）：构造期列出只在程序包里、App 包里没有的游戏
int s2a_program_games_root(char *out, size_t n, const char *home);
// 程序包版本目录清理（App 启动时调）：删没被清单 dir 指着、且最新文件超过 1 小时没写入的 program/v-* 与推断了留下的 catalogue.json.*.tmp。返回删掉的条目数
#include <time.h>
int s2a_program_gc(const char *home, time_t now);
// 程序包款随行目录快照（选中游戏时调）：克隆到 <HOME>/tmp/s2a-mod-<号>-<pid>，成功写 out（S2A_LCTX_PATH 字节）回 0
int s2a_program_snapshot(const char *home, const char *gid, const char *module_dir, char *out);
// 游戏库画卡片时预判（主线程，多款容器）：本进程 App 包里这款的程序约定号对不上本宿主，或资源包里的直连着色器库只有别的翻译链版本
//   （s2a_direct_chain_stale）→ 1（卡片标「需要在电脑上更新」；链号不符不阻断，进局首遇现编）；对得上 / 不是容器 /
//   核不了（路径太长、清单读不了：交给点开时 s2a_launch_ctx_select 的完整校验报）→ 0。只读文件，不冻结、不改任何状态
int s2a_launch_ctx_game_needs_update(const char *gid);
int s2a_launch_ctx_game_direct_stale(const char *gid);   // 直连库只有别链版本 → 1（可玩，库里说一句）
// 资源包根 game_data 下的直连着色器库只有别的翻译链版本：shaders/direct/ 里有 b-<别的链>/、没有 b-<DMSH_CHAIN>/ → 1，别的链号写进 other；
//   有本链的库、没有 NVN 库（Vulkan vk/ / OpenGL gl/ 款或没带库）、目录读不了 → 0。宿主读不了别链的库（gfxmode.c），游戏库据此标要更新。
//   写成头文件内联：gfxmode.c 也在 Linux 出包宿主（android/builder/prebuilt_host.sh）里编，那里不链 launchctx.c（Darwin 专用头）
static inline int s2a_direct_chain_stale(const char *game_data, char *other, size_t n) {
    if (other && n) other[0] = 0;
    if (!game_data || !*game_data) return 0;
    char p[S2A_LCTX_PATH + 64]; struct stat st;
    snprintf(p, sizeof p, "%s/shaders/direct/b-%s", game_data, DMSH_CHAIN);
    if (!stat(p, &st) && S_ISDIR(st.st_mode)) return 0;
    snprintf(p, sizeof p, "%s/shaders/direct", game_data);
    DIR *d = opendir(p); if (!d) return 0;
    int stale = 0; struct dirent *e;
    while ((e = readdir(d))) if (!strncmp(e->d_name, "b-", 2) && strcmp(e->d_name + 2, DMSH_CHAIN)) { stale = 1; if (other && n) snprintf(other, n, "%s", e->d_name + 2); break; }
    closedir(d);
    return stale;
}
// 进程内冻结一次（线程安全）：可执行文件目录取 _NSGetExecutablePath，home 取 $HOME（没有 = "."），文件取 S2A_LAUNCH_CTX。
//   文件来源时把四个根写进进程环境。失败回 NULL，原因见 s2a_launch_ctx_error()（宿主 main 开头据此停）。
//   多款容器模式：s2a_launch_ctx_select 成功之前一律回 NULL（error =「还没选游戏」），之后回本款
const s2a_launch_ctx *s2a_launch_ctx_get(void);
const char *s2a_launch_ctx_error(void);
// 一进程一款（照 NX2Apple dm_shell_start_game 的 started++）：第一次回 NULL，之后回拒绝原因。进程内同款重启（session.c s2a_host_rebuild）不经过这里
const char *s2a_launch_ctx_begin(void);
// 每款 env.txt 的目录：文件 / 容器来源且本款文档根 ≠ proc_docs（envfile.c 构造期读的进程文档根）时回本款 docs，host_run 开头据此补读 <docs>/env.txt
//   （s2a_envfile_apply，只补缺）；兼容来源 / 同一目录回 NULL（构造期已读过，不重复）
const char *s2a_launch_ctx_game_env_dir(const char *proc_docs);
// 构造期读 env.txt 用的进程级文档目录（envfile.c 定义；放这里不放 native.h：native.h 在出包 extract 阶段键里，改它 = 冷改动）
const char *s2a_envfile_process_docs(void);
// 诊断码（#1449）：<docs>/diag_once.txt 读一次即作废（先改名 diag_once.used），只收 DM_ 开头的诊断开关 → 生效条数（envfile.c）
int s2a_envfile_apply_once(const char *docs);

#endif
