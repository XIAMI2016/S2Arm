#pragma once

// 在模块装载和 C# 初始化前读取当前 App 的画面偏好。
void s2a_ios_load_graphics_settings(void);
// 诊断局（#438）：设置里 S2ADiagRunNext 开着 → 设逐通道读数的环境变量（读数写 <本款文档根>/diagrun/），并把开关关掉（只管这一局）
#ifdef __OBJC__   // 本头也被纯 C 的 runtime/src/host_main.c 引用；NSUserDefaults 只有 Objective-C 看得到
@class NSUserDefaults;
void s2a_ios_apply_diag_run(NSUserDefaults *defaults);
#endif
// 包内能力清单 s2a_caps.tsv 里某项能力（fps60 / widen）的值：1 / 0；没有清单或没有这行 = -1（设置页据此如实显示开关、起局据此认 60 帧手动开）
int s2a_ios_caps_value(const char *cap);
#ifdef __OBJC__
// 60 帧此刻实际开没开（设置页 / 社区补丁页开关如实显示用，与起局同一口径：玩家选过照选的，没选过 = 包里清单原因是否速度已验证）；
//   s2a_ios_set_fps60：玩家拨开关（写 S2AFps60 + S2AFps60Manual，起局只认后者算「开」）
BOOL s2a_ios_fps60_on(void);
BOOL s2a_ios_metalfx_blocked(NSString *gid);   // 画质提升：这款没走直连（清单 direct 0）→ 锐利放大用不了
BOOL s2a_ios_hdr_upscale_bypassed(void);       // HDR 开关联动（PR3d）：S2A_HDR=auto/on（启动环境）→ 抗锯齿 / 缩放滤镜 / 补帧对 HDR 窗口旁路（8 位感知缩放不适配 PQ 码值，产品限制；SDR 窗口照常）
BOOL s2a_ios_fi_on(void);       // 补帧开关（这款；没设过 = 开）
void s2a_ios_set_fi(BOOL on);
void s2a_ios_set_fps60(BOOL on);
@class NSString;
// 同上，指定哪一款（游戏库里还没进游戏的款；nil = 正在跑的这款 / 单款壳）
BOOL s2a_ios_fps60_on_for(NSString *gid);
void s2a_ios_set_fps60_for(NSString *gid, BOOL on);
// S4「SDR 转 HDR」（#625 第二阶段 PR-B；按款存 S2AHdrSdrMap，评审终稿：只放游戏库每款设置页）：此刻开没开；
//   拨开关写按款（起局 s2a_ios_apply_graphics_settings 只落 S2A_HDR_SDR_MAP——不联动 S2A_HDR，PQ 层载体由引擎侧
//   层视角开关 nvn2_hdr_layer_sw 补，vi 照玩家 S2A_HDR 口径回答）；没拨过 = 关（缺省关，字节级回现状）
BOOL s2a_ios_hdr_sdr_map_on(void);
void s2a_ios_set_hdr_sdr_map(BOOL on);
BOOL s2a_ios_hdr_sdr_map_on_for(NSString *gid);
void s2a_ios_set_hdr_sdr_map_for(NSString *gid, BOOL on);
// 满屏（自适应）此刻生效没有：*on = 实际开关；返回 1 = 包内清单判这款满屏坏、改不动（如实显示关、置灰），0 = 可改
int s2a_ios_fullscreen_state(NSString *gid, BOOL *on);
void s2a_ios_set_fullscreen(NSString *gid, BOOL on);
@class S2AFullscreenPlan;
S2AFullscreenPlan *s2a_ios_fullscreen_plan(NSString *gid);
// 玩家可选 off / generic / community。旧调用方的 auto 仍按本款补丁解析。关闭保留原方式。
BOOL s2a_ios_set_fullscreen_mode(NSString *gid, NSString *mode);
// 某款的随行目录（能力清单 / 补丁表所在）；nil 或正在跑的这款 = 启动上下文的
NSString *s2a_ios_game_dir(NSString *gid);
NSUserDefaults *s2a_ios_settings_defaults_for(NSString *gid);
#endif
// 串行会话启动阶段使用：旧客体停止后，撤销本模块注入的值并读取新偏好。
// 启动时显式给出的环境值始终优先；后来已改为不同内容的值不撤销。
// Returns 0 on success, -1 on failure; the caller must leave the session stopped.
int s2a_ios_reload_graphics_settings(void);

#ifdef __OBJC__
@class NSUserDefaults;
@class NSDictionary;
@class NSArray;
// 当前这款游戏的设置（11-11 维护者：画面设置不许串到别的游戏）。多款容器选了游戏（S2A_LAUNCH_GAME_ID）时，画面类的键
//   （s2a_ios_per_game_keys）读先看 S2AGame.<游戏号>、这款没设过再看 App 级——App 级就是「所有游戏的默认」，老玩家原有的设置
//   原样留在那里当默认、不迁不丢；写和删只动这一款。其余键原样走 App 级。单款壳 / 还没选游戏 = App 级本身。
//   起局读取、游戏内设置页、撑不住就问玩家、社区补丁都用它，不再直接用 standardUserDefaults 读写画面键。
NSUserDefaults *s2a_ios_settings_defaults(void);
NSArray *s2a_ios_per_game_keys(void);
// 本款那一层和 App 级分开拿（改键页「设为所有游戏的默认」，#1987）：分层对象读本款没有时会回落 App 级，看不出「这款自己存过没有」。
//   多款容器选了游戏：*game = S2AGame.<游戏号>（与 s2a_ios_settings_defaults 写的是同一个对象）、*app = App 级；单款壳 / 没选游戏：*game = App 级、*app = nil
void s2a_ios_settings_layers(NSUserDefaults *__strong *game, NSUserDefaults *__strong *app);
// 游戏语言（定义表 launchers/shared/game_settings.v1.json 的 language，11-13）：按款存（per_game_keys），值是宿主枚举名；没存 / "system" = 跟随系统
//   （服务层读本 App 首选语言）。起局时 s2a_ios_apply_graphics_settings 落成 S2A_SYSTEM_LANGUAGE。列表与定义表 options 同序（pack/jobs/tests/test_community.py test_game_language_ios_same_as_table 核）
#define S2AGameLanguageKey @"S2AGameLanguage"
NSArray<NSString *> *s2a_ios_game_languages(void);
// 这款支持的游戏语言（资源包 ctl/control.nacp 支持语言标志，位序 = 宿主 TitleLanguage 枚举名）；读不到 / 标志为 0 / 合成件（显示版本「?」）→ 空（不知道）
NSArray<NSString *> *s2a_ios_game_supported_languages(void);
NSArray<NSString *> *s2a_ios_game_supported_languages_in(NSString *dir);   // 同上，读给定资源包目录（游戏库里还没进游戏的那款，game_options.m）
// 一种游戏语言给玩家看的名字（"system" / 空 = 「跟随系统」）：游戏内设置页、游戏库每款设置页同一份
NSString *s2a_ios_game_language_label(NSString *value);
// 选的游戏语言（没选 = 系统语言）这款不支持时的一句说明（「这款不支持 X，起局用 Y。」），支持或不知道 → nil
NSString *s2a_ios_game_language_note(void);
NSString *s2a_ios_game_language_note_with(NSUserDefaults *defaults, NSArray<NSString *> *supported);   // 同上，给定这款的偏好与支持表
// Discrete values compatible with Settings.bundle and normalized in-app values.
NSArray<NSDictionary *> *s2a_ios_graphics_options(void);
NSDictionary *s2a_ios_graphics_snapshot(NSUserDefaults *defaults);
// 逐款测过的缺省（11-27，launchers/shared/game_defaults.v1.tsv）：本款这一项（定义表 id）的逐款值，没有 → nil；gid 空 = 正在跑 / 当前这款
NSString *s2a_ios_game_default(NSString *gid, NSString *item);
// 这一项（iOS 存的键）玩家没选过、显示的是本款逐款缺省：设置页在说明前标「本款推荐」
BOOL s2a_ios_game_default_shown(NSUserDefaults *defaults, NSString *key);
// 设置页「完成」时比进页快照与当前快照（缺口扫描族 2）：掌机 / 主机运行中直接切、不算重启项。
//   返回 -1 = 底座没变，0 / 1 = 要切成掌机 / 主机；*restart = 除底座外还有要重启才生效的画面设置变了
NSInteger s2a_ios_settings_docked_change(NSDictionary *entry, NSDictionary *now, BOOL *restart);
void s2a_ios_apply_graphics_settings(NSUserDefaults *defaults);
// App 级联机偏好；默认不改环境，指定模式只在下次完整启动时读取。
void s2a_ios_apply_ldn_settings(NSUserDefaults *defaults);
// 浮层两个开关（S2ADevHUD / MetalHUDForceEnabled）的偏好先落成环境变量：要在 app.m 建视图、hud.m 挂浮层之前调一次，
// 否则 s2a_hud_on() 会把还没设的 S2A_HUD 缓存成 0（#153）；host_run 里 s2a_ios_apply_graphics_settings 会再调一次兜底。
// 启动环境显式给的优先；开关语义仍是「下次启动生效」。
void s2a_ios_apply_overlay_settings(NSUserDefaults *defaults);
// 当前渲染倍率（S2A_RES_SCALE，0.25–4；没设或越界退回设置值，再退回 1）。每次现读，不缓存：进程内重启后环境变量会被重写（审计 P1-9）
float s2a_ios_res_scale(NSUserDefaults *defaults);
void s2a_ios_reapply_graphics_settings(NSUserDefaults *defaults);
// 把包内 Info.plist 的画面模式 / 直连库版本 / 出包时间发布成设置页「关于本包」的只读文本（#377 F09）
void s2a_ios_publish_bundle_info(NSDictionary *info, NSUserDefaults *defaults);
@class NSString;
// 本地玩家（#623）：游戏库顶部选的「谁在玩」。没建过玩家回 nil（旧行为）；否则 @{uid, name, folder}：
//   uid 空串 = 第一个玩家（升级前那份进度），否则 32 位小写十六进制；name 可空（第一个玩家没改过名）；folder = 本款文档根下这个玩家的存档位置文件夹名
NSDictionary<NSString *, NSString *> *s2a_ios_local_player(NSUserDefaults *defaults);
#endif
