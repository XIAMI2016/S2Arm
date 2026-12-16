// 导出诊断包（用户体验线 10-23，明天内测用；包格式由测试出包线定，schema 1）：
//   入口：① 系统「设置 → 本 App」里的开关「打开 App 时导出诊断包」（App 打开 / 回前台时看到开着就导出，并把开关关回去）；
//         ② 游戏画面上四指长按 1.5 秒 → 菜单「导出诊断包」；③ 没进游戏的提示页（缺资源 / 导入失败）上的按钮；
//         ④ 上次会话在前台没正常收尾（崩溃 / 卡死被杀 / 内存超限被杀）或 MetricKit 报了崩溃 / 卡顿 → 这次启动问一句「把上次的诊断发给我们？」。
//   包：S2Arm-诊断-<月日>-<时分>.zip（英文界面 S2Arm-diag-…；同一分钟再导出加 -2），压缩后 ≤ 30 MB：
//       manifest.json、logs/host.log + logs/host-<起局时刻>.log（本局 + 机上归档的最近 9 局；单份超 8 MB 只留头 2 MB + 尾 6 MB）、
//       logs/frames.tsv、logs/threads.txt、logs/unpack.log（有就放）、metrickit/*.json（MetricKit 崩溃 / 卡顿诊断原样 JSON）、
//       shaders/*（现编着色器的输入：编到一半进程没了留下的 .inflight.*、翻译器报错留下的 .fail.*、编了 5 秒还没完的管线的 .slow.metal 源，有就放）、
//       diagrun/*.png（诊断局的出图与颜色目标，总量 ≤ 20 MB）、pso/<程序号>.tsv（本机管线记录，只有着色器键，总量 ≤ 8 MB）。
//   脱敏：App 数据目录 / 安装目录换成 <APP> / <BUNDLE>，设备名、UDID 去掉；存档（bis/user/save）、资源包、密钥都不放。
//   交出（11-13 起）：入口②③④是「上传给开发者」——传到 diag.s2arm.com，玩家拿到短码、只复制短码；上传失败退回系统分享面板（AirDrop / 存到文件 / 微信）。
//         入口①仍直接弹分享面板。包同时留在 Documents/diag/（只留最近 3 个，Mac 前端「拉回诊断」能拉到）。
#include <dlfcn.h>
#import <UIKit/UIKit.h>
#include "s2a_docs.h"   // s2a_container_docs：容器文档根（Apple TV 在 Library/Caches/S2Arm）
#import "s2a_l10n.h"
#import <MetricKit/MetricKit.h>
#import <Metal/Metal.h>
#if !TARGET_OS_TV   // 电视没有蜂窝网络
#import <CoreTelephony/CTCellularData.h>   // 上传断网时认「无线数据」授权被拒（国行 iPhone）
#endif
#import "vpad.h"
#import "app_settings.h"
#include <sys/sysctl.h>
#include "native.h"
#include "diagredact.h"
NSUserDefaults *s2a_ios_settings_defaults(void);   // settings.m：诊断局开关 S2ADiagRunNext 与设置页同一份存储
#include "s2a_unattended.h"
#include "s2a_pad.h"   // s2a_pad_plus_press：手柄长按「+」开菜单
#include "s2a_launch_ctx.h"
#include "s2a_sesdiag.h"
#include "diag_upload.h"   // 上传给开发者：结果判断（纯 C，单测 t_diag_upload）

// 弱链接[lab]：s2a_foreign_scan（runtime/src/pack_apply.c 容器里属主不是 App 的条目清点；输入工作台不链原生核，取不到就不写这一项）
unsigned s2a_foreign_scan(const char *home, uint64_t *bytes, char *line, size_t n) __attribute__((weak_import));
static NSDictionary *container_foreign(void) {
    if (!s2a_foreign_scan) return nil;
    uint64_t bytes = 0; char line[1600] = ""; unsigned n = s2a_foreign_scan(NSHomeDirectory().fileSystemRepresentation, &bytes, line, sizeof line);
    return @{@"count": @(n), @"bytes": @(bytes), @"summary": @(line)};
}
static NSString *docs(void) { return ({ char _d[1024]; s2a_container_docs(_d, sizeof _d); @(_d); }); }
// 资源包根：启动上下文给了本款资源包就读它（上下文文件 / 多款容器选了游戏：v0.3.0 起在 Library 下，s2a_docs.h s2a_pack_root）；
//   单款兼容照旧 Documents/资源包（不随 S2A_GAME_DATA，同改造前）
//   多款容器还没选游戏（游戏库里导出：多半是上一局崩了 App 重开）：按上次在库里选的款（app.m library_play 记的 S2ALastGameId）解析本款资源包，
//   诊断包对得上那一局的游戏（#795：原先落到不存在的 Documents/资源包，程序号 / 主程序构建号 / 包指纹全空）
static NSString *last_container_game_root(void) {
    if (!s2a_launch_ctx_container()) return nil;
    NSString *gid = [NSUserDefaults.standardUserDefaults stringForKey:@"S2ALastGameId"]; if (!gid.length) return nil;
    const char *home = getenv("HOME"); s2a_launch_ctx c; char why[256];
    if (s2a_launch_ctx_resolve_game(&c, s2a_launch_ctx_bundle_dir(), home && *home ? home : ".", gid.UTF8String, why, sizeof why)) { LOG("诊断包：上次的游戏 %s 解析不了（%s），游戏信息留空", gid.UTF8String, why); return nil; }
    return @(c.game_data);
}
static NSString *pack_root(void) {
    const s2a_launch_ctx *lc = s2a_launch_ctx_get();
    if (lc && (lc->source == S2A_LCTX_FILE || lc->source == S2A_LCTX_CONTAINER)) return @(lc->game_data);
    return last_container_game_root() ?: [docs() stringByAppendingPathComponent:@"资源包"];
}
static NSString *const kOpenToggle = @"S2ADiagExportOnOpen";   // Settings.bundle 里的开关
static UIViewController *g_vc;
static BOOL g_prompted, g_exporting;
static void ask_after_crash(NSString *why);   // 等宿主提示页收起再问「把上次的诊断发给我们？」（见下）
// 「故障报修」里玩家写的一句「发生了什么」（选填）：随这一份包写进 manifest.json 顶层 note（收件服务存进元数据、取件写进定位卡「玩家说」），传完清掉
static NSString *g_report_note;
static __weak UIAlertController *g_promptAlert;   // 「把上次的诊断发给我们？」正显示着时指向它：导出要先把它关掉再弹分享面板，不叠在一起

// ---------- 单次会话日志的摘要（manifest.sessions 一项；只在导出诊断包的后台线程算）----------
// 11-07 起只读头 1 MB + 尾 3 MB、按字节找（runtime/src/sesdiag.c s2a_log_summary）：原先整份读成 NSString 逐行折叠查找，挂死后刷满红行的上一局日志在主线程上卡几秒（测试设备2 看门狗复位）
static NSDictionary *session_summary(NSString *path, NSString *name, BOOL current) {
    NSDictionary *at = [NSFileManager.defaultManager attributesOfItemAtPath:path error:nil]; if (!at) return nil;
    s2a_log_sum m; if (s2a_log_summary(path.fileSystemRepresentation, S2A_SUM_HEAD, S2A_SUM_TAIL, &m)) return nil;
    // 收尾判法（测试出包线 schema 1）：「优雅退出完成」= exit；有 CRASH 行 = crash；本次正在跑 = running；都没有 = unknown（入库脚本再按 MetricKit 细分 killed / hang）
    NSString *end = current ? @"running" : m.end == S2A_SUM_END_EXIT ? @"exit" : m.end == S2A_SUM_END_CRASH ? @"crash" : @"unknown";
    NSISO8601DateFormatter *iso = [NSISO8601DateFormatter new]; iso.timeZone = NSTimeZone.localTimeZone;
    NSMutableDictionary *d = [@{@"log": [@"logs/" stringByAppendingString:name], @"end": end, @"mark": @(m.mark != 0),
                                @"started": at[NSFileCreationDate] ? [iso stringFromDate:at[NSFileCreationDate]] : NSNull.null} mutableCopy];
    d[@"frames"] = m.frames >= 0 ? @(m.frames) : NSNull.null; d[@"thermal_max"] = m.thermal >= 0 ? @(m.thermal) : NSNull.null; d[@"footprint_peak_mb"] = m.peak_mb >= 0 ? @(m.peak_mb) : NSNull.null;
    if (m.truncated) d[@"summary_scope"] = @"head+tail";   // 超过 4 MB 的日志只摘头尾（中间的心跳 / 热状态不计）
    if (m.game[0]) d[@"game"] = @((const char *)m.game);   // 这局跑的游戏号（#2334：多款的往局日志混在一个包里，文件名只有时刻）
    return d;
}

// ---------- 脱敏：App 数据目录 / 安装目录、设备名、UDID ----------
static NSString *redact(NSString *s) {
    NSMutableString *m = [s mutableCopy];
    NSString *dev = UIDevice.currentDevice.name;
    if (dev.length > 0 && ![dev isEqualToString:UIDevice.currentDevice.model])
        [m replaceOccurrencesOfString:dev withString:@"<设备名>" options:0 range:NSMakeRange(0, m.length)];
    char *clean = s2a_diag_redact(m.UTF8String);
    if (!clean) { LOG("【红】诊断脱敏失败，拒绝写出原文"); return nil; }
    NSString *result = [[NSString alloc] initWithUTF8String:clean]; free(clean);
    return result;
}

// ---------- 设备与游戏信息 ----------
static NSString *hw_model(void) { char b[64] = {0}; size_t n = sizeof b; sysctlbyname("hw.machine", b, &n, NULL, 0); return @(b); }
static NSString *gpu_family(void) {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    for (int f = 10; f >= 1; f--) if ([dev supportsFamily:(MTLGPUFamily)(MTLGPUFamilyApple1 + f - 1)]) return [NSString stringWithFormat:@"apple%d", f];
    return @"";
}
// 程序号：资源包 exefs/main.npdm 的 ACI0 段（npdm 0x70 处 u32 = ACI0 偏移，ACI0 +0x10 处 u64 = 程序号）
static NSString *title_id(void) {
    NSData *d = [NSData dataWithContentsOfFile:[pack_root() stringByAppendingPathComponent:@"exefs/main.npdm"]]; if (d.length < 0x80) return @"";
    const uint8_t *p = d.bytes; uint32_t aci = *(const uint32_t *)(p + 0x70);
    if (aci + 0x18 > d.length || memcmp(p + aci, "ACI0", 4)) return @"";
    return [NSString stringWithFormat:@"%016llX", *(const unsigned long long *)(p + aci + 0x10)];
}
// 弱链接[lab]：s2a_main_build_id（runtime/src/loader.c 主程序构建号；输入工作台不链原生核，取不到按没有）
const char *s2a_main_build_id(void) __attribute__((weak_import));
// 主程序构建号：起局后取装载器读到的（loader.c）；还没起局（启动即导出 / 上次崩了这次刚开）就从资源包 exefs/main 的 NSO 头 0x40 起 16 字节读
static NSString *main_build_id(void) {
    const char *b = s2a_main_build_id ? s2a_main_build_id() : NULL; if (b && *b) return @(b);
    NSFileHandle *h = [NSFileHandle fileHandleForReadingAtPath:[pack_root() stringByAppendingPathComponent:@"exefs/main"]]; if (!h) return @"";
    [h seekToFileOffset:0x40]; NSData *d = [h readDataOfLength:16]; [h closeFile];
    if (d.length < 16) return @"";
    NSMutableString *s = [NSMutableString string]; const uint8_t *p = d.bytes; for (int i = 0; i < 16; i++) [s appendFormat:@"%02X", p[i]];
    return s;
}
static NSString *pack_fp(void) {
    NSData *d = [NSData dataWithContentsOfFile:[pack_root() stringByAppendingPathComponent:@"manifest.json"]]; if (!d) return @"";
    NSString *h = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil][@"index_sha256"];
    return [h isKindOfClass:NSString.class] ? [h substringToIndex:MIN(16u, h.length)] : @"";
}
// 着色器归档目标：单款包 Info.plist 有（ipa_tail.py 写）；多款容器的壳里没有按款的值，按本款资源包 shaders/gal_pso.<架构>.<系统>.<片>.bin 算（同 ipa_tail.py pso_target）
static NSString *pso_target(void) {
    NSString *t = [NSBundle.mainBundle objectForInfoDictionaryKey:@"S2APsoTarget"]; if (t.length) return t;
    NSMutableSet *ts = [NSMutableSet set];
    for (NSString *f in [NSFileManager.defaultManager contentsOfDirectoryAtPath:[pack_root() stringByAppendingPathComponent:@"shaders"] error:nil] ?: @[]) {
        if (![f hasPrefix:@"gal_pso."] || ![f hasSuffix:@".bin"]) continue;
        NSString *m = [f substringWithRange:NSMakeRange(8, f.length - 8 - 4)]; NSRange dot = [m rangeOfString:@"." options:NSBackwardsSearch];
        [ts addObject:dot.location == NSNotFound ? m : [m substringToIndex:dot.location]];
    }
    return [[ts.allObjects sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@","];
}
static NSString *game_name(void) {   // 款名：包名 io.s2arm.<款> 的最后一段；别的包名用显示名
    NSString *b = NSBundle.mainBundle.bundleIdentifier ?: @"";
    if ([b hasPrefix:@"io.s2arm."]) return [b substringFromIndex:@"io.s2arm.".length];
    return [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleDisplayName"] ?: [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleName"] ?: @"s2arm";
}

#include "diagcollect.h"   // s2a_diag_collect：收成员（只用 Foundation，Mac 上有契约单测 tests/diag_contract_test.sh）
#include "diagzip.h"   // write_zip：诊断包 zip（只用 Foundation + zlib，Mac 上有单测 tests/diagzip_test.sh）
static NSString *tester_id(void) {   // 随机短号：同一台机器每次一样，不含任何个人信息
    NSString *t = [NSUserDefaults.standardUserDefaults stringForKey:@"S2ATesterId"];
    if (!t.length) { t = [[NSUUID UUID].UUIDString substringToIndex:6]; [NSUserDefaults.standardUserDefaults setObject:t forKey:@"S2ATesterId"]; }
    return t;
}

// 宿主自身的构建提交号（runtime/build.mk 写进 Info.plist 的 S2ACommit）：直连安全网的包身份之一（dguard.c）。取不到 = ""
const char *s2a_ios_host_commit(void) {
    static char c[48]; static dispatch_once_t once;
    dispatch_once(&once, ^{ NSString *s = [NSBundle.mainBundle objectForInfoDictionaryKey:@"S2ACommit"];
        snprintf(c, sizeof c, "%s", [s isKindOfClass:NSString.class] && ![s containsString:@" "] ? s.UTF8String : ""); });
    return c;
}

// ---------- 打包 ----------
// cap：每份日志上限（字节）；slim：去掉 frames.tsv / threads.txt / 最早那次会话（超 30 MB 时退一档）
static NSURL *build_zip(NSUInteger cap, BOOL slim, NSString **err) {
    NSFileManager *fm = NSFileManager.defaultManager; NSString *D = docs();
    NSString *commit = [NSBundle.mainBundle objectForInfoDictionaryKey:@"S2ACommit"] ?: @"";
    // 文件名只写「S2Arm-诊断-月日-时分」（英文界面 S2Arm-diag-…）：机型、系统、提交号、包名、游戏都在包里的 manifest.json，
    //   不往文件名里塞（11-11 维护者：长名不专业）；同一分钟再导出加 -2、-3
    NSDateFormatter *df = [NSDateFormatter new]; df.dateFormat = @"MMdd-HHmm"; df.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    NSString *outDir = [D stringByAppendingPathComponent:@"diag"]; [fm createDirectoryAtPath:outDir withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *base = [NSString stringWithFormat:@"S2Arm-%@-%@", S2AL(@"diag.fileWord"), [df stringFromDate:NSDate.date]], *name = base;
    for (int k = 2; [fm fileExistsAtPath:[[outDir stringByAppendingPathComponent:name] stringByAppendingPathExtension:@"zip"]]; k++) name = [NSString stringWithFormat:@"%@-%d", base, k];
    NSString *W = [NSTemporaryDirectory() stringByAppendingPathComponent:name];
    [fm removeItemAtPath:W error:nil];
    [fm createDirectoryAtPath:[W stringByAppendingPathComponent:@"logs"] withIntermediateDirectories:YES attributes:nil error:nil];
    NSMutableArray *files = [NSMutableArray array], *sessions = [NSMutableArray array];
    int crash = 0, hang = 0, exits = 0;
    // 收成员：ios/diagcollect.m（只依赖 Foundation，Mac 上有诊断收件契约单测 tests/diag_contract_test.sh）；脱敏要读设备名（UIKit）、会话摘要走 sesdiag，以 block 给进去
    BOOL copyFailed = !s2a_diag_collect(D, W, cap, slim, ^NSString *(NSString *s) { return redact(s); },
                                        ^NSDictionary *(NSString *path, NSString *name, BOOL current) { return session_summary(path, name, current); },
                                        files, sessions, &crash, &hang, &exits);
    // 出问题那款的资源包索引（本局的游戏；还没选游戏时是上次在库里选的那款，同 pack_root）：每份至多 8 MB（10 万文件的款约 9 MB，超了截头尾）
    if (!copyFailed) copyFailed = !s2a_diag_collect_index(pack_root(), title_id(), W, 8u << 20, ^NSString *(NSString *s) { return redact(s); }, files);
    if (copyFailed) {
        [fm removeItemAtPath:W error:nil];
        if (err) *err = S2AL(@"diag.error.redact");
        return nil;
    }
    NSString *bundle = redact(NSBundle.mainBundle.bundleIdentifier ?: @"");
    if (!bundle) {
        [fm removeItemAtPath:W error:nil];
        if (err) *err = S2AL(@"diag.error.bundleName");
        return nil;
    }
    NSISO8601DateFormatter *iso = [NSISO8601DateFormatter new]; iso.timeZone = NSTimeZone.localTimeZone;
    NSDictionary *manifest = @{
        @"schema": @1, @"exported_at": [iso stringFromDate:NSDate.date],
        @"tester": @{@"id": tester_id(), @"group": @"", @"note": @""},
        @"note": g_report_note ?: @"",
        @"app": @{@"bundle": bundle, @"version": [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"", @"commit": commit,
                  // 包号：单款包 S2ABuildID；多款容器的壳没有按款包号，记壳号 S2AShellId（同 s2a_catalogue.json shell_id）
                  @"build_id": [NSBundle.mainBundle objectForInfoDictionaryKey:@"S2ABuildID"] ?: [NSBundle.mainBundle objectForInfoDictionaryKey:@"S2AShellId"] ?: @"",
                  // 界面版本字（设置页 / 游戏库顶部显示的 v0.3.0 / v0.2.6-dev+ba0ef07，电脑组装时写 Info.plist 的 S2ADisplayVersion）：玩家截图与诊断包对得上
                  @"display_version": [NSBundle.mainBundle objectForInfoDictionaryKey:@"S2ADisplayVersion"] ?: @"",
                  // 包里着色器归档的目标「架构.系统」（ipa.sh 写 Info.plist 的 S2APsoTarget，如 applegpu_g18p.ios27，多份逗号连）：和 device.gpu_family / ios 对照，一眼看出整份不命中
                  @"pso_target": pso_target()},
        @"game": @{@"name": game_name(), @"title_id": title_id(), @"build_id": main_build_id(), @"pack_fp": pack_fp()},
        @"device": @{@"model": hw_model(), @"ios": UIDevice.currentDevice.systemVersion, @"ram_mb": @(NSProcessInfo.processInfo.physicalMemory >> 20),
                     @"gpu_family": gpu_family(), @"low_power": @(NSProcessInfo.processInfo.lowPowerModeEnabled)},
        @"settings": @{@"language": NSLocale.preferredLanguages.firstObject ?: @""},
        // 容器里属主不是 App 的条目（#569：App 改不了删不掉、只有卸载能清；pack_apply.c s2a_foreign_scan）：个数、文件实占、最早那条的路径 / 时间 / 属主——定是哪种安装方式或迁移造成的
        @"container_foreign": container_foreign() ?: (id)NSNull.null,
        @"sessions": sessions, @"metrickit": @{@"crash": @(crash), @"hang": @(hang), @"exit": @(exits)}, @"files": files };
    [[NSJSONSerialization dataWithJSONObject:manifest options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:nil]
        writeToFile:[W stringByAppendingPathComponent:@"manifest.json"] atomically:NO];
    // 自己写 zip（write_zip）：manifest.json、logs/ 在根上（schema 1），文件名带 UTF-8 标记
    NSString *destPath = [[outDir stringByAppendingPathComponent:name] stringByAppendingPathExtension:@"zip"];
    NSURL *zip = write_zip(W, destPath) ? [NSURL fileURLWithPath:destPath] : nil;
    [fm removeItemAtPath:W error:nil];
    if (!zip && err) *err = S2AL(@"diag.error.zip");
    // Documents/diag 只留最近 3 个：按修改时间排（短名按字面排不准：同一分钟的 -2 排在前面、换了界面语言前缀不同、跨年 01 排在 12 前面）
    NSArray *old = [[[fm contentsOfDirectoryAtPath:outDir error:nil] filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF ENDSWITH '.zip'"]] sortedArrayUsingComparator:^NSComparisonResult(NSString *a, NSString *b) {
        NSDate *ta = [fm attributesOfItemAtPath:[outDir stringByAppendingPathComponent:a] error:nil].fileModificationDate ?: NSDate.distantPast;
        NSDate *tb = [fm attributesOfItemAtPath:[outDir stringByAppendingPathComponent:b] error:nil].fileModificationDate ?: NSDate.distantPast;
        return [ta compare:tb]; }];
    for (NSUInteger i = 0; old.count > 3 && i < old.count - 3; i++) [fm removeItemAtPath:[outDir stringByAppendingPathComponent:old[i]] error:nil];
    return zip;
}

// 打包 / 上传在后台线程做，不卡画面；进行中为真（设置页据此停用「完成」）
BOOL s2a_diag_is_exporting(void) { return g_exporting; }
// 弹分享面板的地方：游戏里用游戏界面（g_vc）；多款容器还停在游戏库时 g_vc 为空——原先直接返回，快捷菜单「导出诊断包」
//   在库里点了什么也不发生（11-11 宿主梳理）。这时取前台窗口的根控制器（游戏库）
static UIViewController *diag_host(void) {
    if (g_vc) return g_vc;
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if (![scene isKindOfClass:UIWindowScene.class] || scene.activationState == UISceneActivationStateBackground) continue;
        for (UIWindow *w in ((UIWindowScene *)scene).windows) if (w.isKeyWindow && w.rootViewController) return w.rootViewController;
        for (UIWindow *w in ((UIWindowScene *)scene).windows) if (w.rootViewController) return w.rootViewController;
    }
    return nil;
}
// 后台打包（主线程调，done 回主线程）：≤ 30 MB，先按每份 8 MB；超了退到 4 MB + 精简，再超退到 1 MB
static void build_async(void (^done)(NSURL *zip, NSString *err)) {
    g_exporting = YES;
    [NSNotificationCenter.defaultCenter postNotificationName:@"S2ADiagExportChanged" object:nil];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        // 打包前记一份游戏线程表（同崩溃现场那份 s2a_thread_dump：各线程停在哪个系统调用 / 等什么地址 / 客体回溯）。游戏照跑：表只拿全局锁、逐条短暂停住在跑的线程读寄存器。
        //   #2130：卡在加载界面、画面照常出、游戏线程空着——出帧不停，停住现场（开发设施）也不起，玩家包里原先拿不到任何线程状态
        { void (*td)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "s2a_thread_dump"); if (td) { LOG("诊断包：打包前的游戏线程表（游戏照跑）："); td(); } }
        NSString *err = nil; NSURL *zip = nil; unsigned long long sz = 0;
        struct { NSUInteger cap; BOOL slim; } tiers[] = {{8u << 20, NO}, {4u << 20, YES}, {1u << 20, YES}};
        for (int i = 0; i < 3; i++) {
            zip = build_zip(tiers[i].cap, tiers[i].slim, &err); if (!zip) break;
            sz = [[NSFileManager.defaultManager attributesOfItemAtPath:zip.path error:nil] fileSize];
            if (sz <= (30ull << 20)) break;
        }
        LOG("诊断包：%s %s（%.1f MB）", zip ? "已生成" : "失败", zip ? zip.lastPathComponent.UTF8String : (err ?: @"").UTF8String, sz / 1048576.0);
        dispatch_async(dispatch_get_main_queue(), ^{ done(zip, err); });
    });
}
static void busy_done(void) { g_exporting = NO; [NSNotificationCenter.defaultCenter postNotificationName:@"S2ADiagExportChanged" object:nil]; }
static UIViewController *top_of(UIViewController *host) {
    UIViewController *top = host; while (top.presentedViewController) top = top.presentedViewController;
    if ([top isKindOfClass:UINavigationController.class]) top = ((UINavigationController *)top).topViewController;
    return top;
}
// 询问弹窗（「把上次的诊断发给我们？」）还开着就先关掉，关完再弹下一个（导出 / 上传就是对它的回答）
static void present_over(UIViewController *host, UIViewController *vc) {
    void (^show)(void) = ^{ UIViewController *top = host; while (top.presentedViewController) top = top.presentedViewController; [top presentViewController:vc animated:YES completion:nil]; };
    UIAlertController *q = g_promptAlert;
    if (q.presentingViewController) [q dismissViewControllerAnimated:YES completion:show]; else show();
}
static void build_failed(UIViewController *host, NSString *err) {
    UIAlertController *a = [UIAlertController alertControllerWithTitle:S2AL(@"diag.error.title") message:err preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"common.gotIt") style:UIAlertActionStyleCancel handler:nil]]; [top_of(host) presentViewController:a animated:YES completion:nil];
}
static void share_zip(UIViewController *host, NSURL *zip) {
#if TARGET_OS_TV   // 电视没有分享面板：包留在文档根 diag/，电脑端启动器「从 Apple TV 拉诊断」取回再上传
    (void)host; LOG("诊断包：已导出 %s（电视上没有分享面板，用电脑端启动器拉取）", zip.path.UTF8String);
#else
    UIActivityViewController *av = [[UIActivityViewController alloc] initWithActivityItems:@[zip] applicationActivities:nil];
    av.popoverPresentationController.sourceView = host.view;   // iPad 要锚点
    av.popoverPresentationController.sourceRect = CGRectMake(CGRectGetMidX(host.view.bounds), CGRectGetMidY(host.view.bounds), 1, 1);
    present_over(host, av);
#endif
}
// 导出并弹系统分享面板（主线程调）：上传失败时的退路，和系统设置里「打开 App 时导出诊断包」开关
void s2a_diag_export(void) {
    UIViewController *host = diag_host();
    if (g_exporting || !host) return;
    LOG("诊断包：开始导出");
    build_async(^(NSURL *zip, NSString *err) { busy_done(); if (!zip) build_failed(host, err); else share_zip(host, zip); });
}

// ---------- 上传给开发者（诊断一键上传，11-13）：传完给玩家一个短码，玩家只要把码贴到帖子里 ----------
//   服务端 diag.s2arm.com（只用这个域名，*.workers.dev 国内不通）收件后 7 天自动删；不合规的包服务端直接拒收不落盘。
//   失败（没网、服务不可达、包被拒、限频）一律说清原因并退回「导出诊断包」，玩家照旧能手动发
// 预填好诊断码的 GitHub 新帖页（格式见 diag_upload.h；各值按 URL 查询值编码：只留字母数字和 -._~）
static NSURL *issue_url(NSString *code) {
    NSMutableCharacterSet *ok = [NSMutableCharacterSet alphanumericCharacterSet]; [ok addCharactersInString:@"-._~"];
    NSString *(^enc)(NSString *) = ^(NSString *v) { return [v stringByAddingPercentEncodingWithAllowedCharacters:ok] ?: @""; };
    NSString *ver = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"];
    NSString *plat = @(s2a_diag_issue_platform(UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPad));
    NSMutableString *u = [NSMutableString stringWithFormat:@"%s?template=%@&logs=%@", S2A_DIAG_ISSUE_NEW, enc(@S2A_DIAG_ISSUE_TEMPLATE), enc(code)];
    if (ver.length) [u appendFormat:@"&version=%@", enc(ver)];   // 拿不到版本就省掉
    [u appendFormat:@"&platform=%@&title=%@", enc(plat), enc(@S2A_DIAG_ISSUE_TITLE)];
    return [NSURL URLWithString:u];
}
// 总时限（11-13 玩家卡在「正在上传…」）：原先 timeoutInterval = 120 只管两次收发之间多久没动静，网慢 / 代理半通时可以一直挂着，失败还再试一次，没有总上限。
//   现在从第一次开始算 90 秒（两次尝试合计），每次尝试的资源时限 = 剩下的时间，到点按失败处理；进行中的那次可被「取消」停掉（settings 那一行）
#define DIAG_UPLOAD_TOTAL_S 90.0
static NSURLSessionTask *g_upload_task;   // 正在传的那次（主线程读写）；取消时 cancel 它
static BOOL g_upload_cancelled;
BOOL s2a_diag_is_uploading(void) { return g_upload_task != nil; }
void s2a_diag_cancel_upload(void) {   // 主线程调：停掉正在传的那次，结果按「已取消」给（不再重试）
    if (!g_upload_task) return;
    g_upload_cancelled = YES; LOG("诊断包：玩家取消上传"); [g_upload_task cancel];
}
static void post_zip(NSURL *zip, int attempt, CFAbsoluteTime started, void (^done)(NSString *code, NSString *fail)) {
    double left = DIAG_UPLOAD_TOTAL_S - (CFAbsoluteTimeGetCurrent() - started);
    if (left < 1) { LOG("【红】诊断包：上传超过 %.0f 秒总时限，按失败处理", DIAG_UPLOAD_TOTAL_S);
        dispatch_async(dispatch_get_main_queue(), ^{ g_upload_task = nil; done(nil, [NSString stringWithFormat:S2AL(@"diag.upload.fail.timeout"), (int)DIAG_UPLOAD_TOTAL_S]); }); return; }
    NSURLSessionConfiguration *cfg = NSURLSessionConfiguration.ephemeralSessionConfiguration;
    cfg.timeoutIntervalForRequest = MIN(30.0, left); cfg.timeoutIntervalForResource = left;
    NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg];
    NSMutableURLRequest *rq = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://diag.s2arm.com/v1/upload"]];
    rq.HTTPMethod = @"POST";
    [rq setValue:@"application/zip" forHTTPHeaderField:@"Content-Type"];
    [rq setValue:[@"ios/" stringByAppendingString:[NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"0"] forHTTPHeaderField:@"X-S2Arm-Client"];
    NSURLSessionUploadTask *task = [session uploadTaskWithRequest:rq fromFile:zip completionHandler:^(NSData *data, NSURLResponse *resp, NSError *e) {
        [session finishTasksAndInvalidate];
        if (g_upload_cancelled || [e.domain isEqualToString:NSURLErrorDomain] && e.code == NSURLErrorCancelled) {
            dispatch_async(dispatch_get_main_queue(), ^{ g_upload_task = nil; done(nil, S2AL(@"diag.upload.cancelled")); }); return; }
        if ([e.domain isEqualToString:NSURLErrorDomain] && e.code == NSURLErrorTimedOut && CFAbsoluteTimeGetCurrent() - started >= DIAG_UPLOAD_TOTAL_S - 1) {
            LOG("【红】诊断包：上传超过 %.0f 秒总时限（%s），按失败处理", DIAG_UPLOAD_TOTAL_S, e.localizedDescription.UTF8String);
            dispatch_async(dispatch_get_main_queue(), ^{ g_upload_task = nil; done(nil, [NSString stringWithFormat:S2AL(@"diag.upload.fail.timeout"), (int)DIAG_UPLOAD_TOTAL_S]); }); return; }
        int status = [resp isKindOfClass:NSHTTPURLResponse.class] ? (int)((NSHTTPURLResponse *)resp).statusCode : 0;
        id j = data.length ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
        NSDictionary *d = [j isKindOfClass:NSDictionary.class] ? j : nil;
        NSString *code = [d[@"code"] isKindOfClass:NSString.class] ? d[@"code"] : nil, *why = [d[@"error"] isKindOfClass:NSString.class] ? d[@"error"] : @"";
        s2a_up_verdict v = s2a_diag_up_verdict(status, e != nil, attempt, code.UTF8String);
        if (v == S2A_UP_OK) {
            LOG("诊断包：已上传，短码 %s（第 %d 次），发帖页 %s", code.UTF8String, attempt + 1, issue_url(code).absoluteString.UTF8String);
            dispatch_async(dispatch_get_main_queue(), ^{ g_upload_task = nil; done(code, nil); }); return;
        }
        if (v == S2A_UP_RETRY) {
            LOG("诊断包：上传第 %d 次没成（HTTP %d %s），2 秒后再试一次", attempt + 1, status, e ? e.localizedDescription.UTF8String : "");
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ post_zip(zip, attempt + 1, started, done); }); return;
        }
        // 给玩家的原因：服务端 message 是中文一句、可直接给玩家看（中文界面用它），英文界面按错误种类给本地一句
        NSString *msg = [d[@"message"] isKindOfClass:NSString.class] ? d[@"message"] : nil, *fail;
#if TARGET_OS_TV
        if (0) fail = nil;   // 电视没有「无线数据」授权这一说
#else
        static CTCellularData *cell; static dispatch_once_t once; dispatch_once(&once, ^{ cell = [CTCellularData new]; });
        if (e && s2a_diag_net_denied((int)e.code, (int)cell.restrictedState)) fail = S2AL(@"diag.upload.fail.denied");
#endif
        else if (e) fail = [NSString stringWithFormat:S2AL(@"diag.upload.fail.network"), e.localizedDescription];
        else if (status == 429) fail = S2AL(@"diag.upload.fail.busy");
        else if (status == 400 || status == 413) fail = s2a_l10n_zh() && msg.length ? msg : [NSString stringWithFormat:S2AL(@"diag.upload.fail.rejected"), why];
        else fail = [NSString stringWithFormat:S2AL(@"diag.upload.fail.server"), status];
        LOG("【红】诊断包：上传失败（HTTP %d %s %s%s%s），退回导出", status, why.UTF8String, e ? e.localizedDescription.UTF8String : "",
            msg.length ? " 服务端：" : "", msg.length ? msg.UTF8String : "");   // 服务端 message 带被拒的文件名（400 forbidden_file，D-CJSN）：原先只记错误码，查不出是哪个文件
        dispatch_async(dispatch_get_main_queue(), ^{ g_upload_task = nil; done(nil, fail); });
    }];
    dispatch_async(dispatch_get_main_queue(), ^{ if (!g_upload_cancelled) { g_upload_task = task; [NSNotificationCenter.defaultCenter postNotificationName:@"S2ADiagExportChanged" object:nil]; [task resume]; } else { [task cancel]; } });
}
// 传一份已打好的包并给结果（主线程调）：成功显示短码 +「复制短码」；失败说原因，给「再试一次」和「导出诊断包」两条路
//   （国行 iPhone 第一次联网时系统先弹「允许使用无线数据」，弹着时请求一律报断网——玩家点了允许，再试一次就能传）
static void upload_zip(UIViewController *host, NSURL *zip) {
    if (g_exporting) return;
    g_exporting = YES; g_upload_cancelled = NO; [NSNotificationCenter.defaultCenter postNotificationName:@"S2ADiagExportChanged" object:nil];
    post_zip(zip, 0, CFAbsoluteTimeGetCurrent(), ^(NSString *code, NSString *fail) {
        busy_done();
        UIAlertController *a;
        if (code) {
            a = [UIAlertController alertControllerWithTitle:S2AL(@"diag.upload.done.title") message:[NSString stringWithFormat:S2AL(@"diag.upload.done.message"), code, @S2A_DIAG_REPO] preferredStyle:UIAlertControllerStyleAlert];
            UIAlertAction *post = [UIAlertAction actionWithTitle:S2AL(@"diag.upload.post") style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { (void)x;
                LOG("诊断包：打开 GitHub 发帖页（短码 %s）", code.UTF8String); [UIApplication.sharedApplication openURL:issue_url(code) options:@{} completionHandler:nil]; }];
            [a addAction:post]; a.preferredAction = post;   // 主按钮
#if !TARGET_OS_TV   // 电视没有剪贴板：短码照样显示在提示里
            [a addAction:[UIAlertAction actionWithTitle:S2AL(@"diag.upload.copy") style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { (void)x; UIPasteboard.generalPasteboard.string = code; LOG("诊断包：短码已复制"); }]];
#endif
            // 诊断局（#438）从设置页挪到这里（11-14 重做）：报完问题顺手问一句，下一局多记一些再传一次；已开着就不问
            if (![s2a_ios_settings_defaults() boolForKey:@"S2ADiagRunNext"])
                [a addAction:[UIAlertAction actionWithTitle:S2AL(@"diag.upload.runNext") style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { (void)x;
                    [s2a_ios_settings_defaults() setBool:YES forKey:@"S2ADiagRunNext"]; LOG("诊断包：玩家选了下一局开诊断局"); }]];
            [a addAction:[UIAlertAction actionWithTitle:S2AL(@"common.gotIt") style:UIAlertActionStyleCancel handler:nil]];
        } else {
            a = [UIAlertController alertControllerWithTitle:S2AL(@"diag.upload.fail.title") message:fail preferredStyle:UIAlertControllerStyleAlert];
            [a addAction:[UIAlertAction actionWithTitle:S2AL(@"diag.upload.retry") style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { (void)x; upload_zip(host, zip); }]];
            [a addAction:[UIAlertAction actionWithTitle:S2AL(@"diag.export") style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { (void)x; share_zip(host, zip); }]];
            [a addAction:[UIAlertAction actionWithTitle:S2AL(@"common.gotIt") style:UIAlertActionStyleCancel handler:nil]];
        }
        present_over(host, a);
    });
}
static void upload_now(void) {
    UIViewController *host = diag_host();
    if (g_exporting || !host) return;
    LOG("诊断包：开始打包上传");
    build_async(^(NSURL *zip, NSString *err) { g_report_note = nil; busy_done(); if (!zip) build_failed(host, err); else upload_zip(host, zip); });
}
// 「故障报修」（11-13 维护者定：各页面的小齿轮菜单最下面；游戏库在设置页最下面）：说清会传什么，给一个可不填的文本框写「发生了什么」，
//   点「上传」照现有流程打包上传、给短码。不填也能传，不做任何必填校验
void s2a_diag_report(void) {
    UIViewController *host = diag_host();
    if (g_exporting || !host) return;
    UIAlertController *a = [UIAlertController alertControllerWithTitle:S2AL(@"diag.report.title") message:S2AL(@"diag.report.message") preferredStyle:UIAlertControllerStyleAlert];
    // 故障描述必填（11-19 维护者定：写清哪款游戏、做了什么、看到了什么，才能快速定位）：空着时「上传」点不了，输入一个字就亮
    __block id watch = nil;
    [a addTextFieldWithConfigurationHandler:^(UITextField *f) { f.placeholder = S2AL(@"diag.report.placeholder"); f.clearButtonMode = UITextFieldViewModeWhileEditing; f.accessibilityIdentifier = @"diag.report.note"; }];
    __weak UIAlertController *wa = a;
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"common.cancel") style:UIAlertActionStyleCancel handler:^(__unused UIAlertAction *x) { [NSNotificationCenter.defaultCenter removeObserver:watch]; }]];
    UIAlertAction *go = [UIAlertAction actionWithTitle:S2AL(@"diag.upload.go") style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { (void)x;
        [NSNotificationCenter.defaultCenter removeObserver:watch];
        NSString *t = [wa.textFields.firstObject.text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        g_report_note = t.length ? t : nil;
        LOG("诊断包：故障报修（玩家写了说明，%lu 字）", (unsigned long)t.length);
        upload_now(); }];
    go.enabled = NO;
    [a addAction:go];
    __weak UIAlertAction *wg = go;
    watch = [NSNotificationCenter.defaultCenter addObserverForName:UITextFieldTextDidChangeNotification object:a.textFields.firstObject queue:NSOperationQueue.mainQueue
        usingBlock:^(NSNotification *n) { wg.enabled = [((UITextField *)n.object).text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].length > 0; }];
    present_over(host, a);
}
void s2a_shell_report_problem(void) { s2a_diag_report(); }   // 游戏库设置页「故障报修」（shell/Sources/S2ArmShellBridge/include/s2a_shell.h，壳里有空的弱定义）
// 页面左上角的「故障报修」按钮（加载页 / 提示页 / 帮助页；游戏中用虚拟按键里齿轮旁那颗、游戏库用库设置里的）：点一下直接报修。
//   原先是一颗齿轮、菜单里只有「故障报修」一项，玩家认不出它能报修（11-23 维护者：卡在加载页「这个页面咋没有故障报修按钮」）；
//   改成与游戏内同一颗按钮（11-19 定：从齿轮菜单里拿出来），图标同 vpad.m _reportBtn
void s2a_report_gear_attach(UIView *page) {
    if (!page) return;
    UIButton *g = [UIButton buttonWithType:UIButtonTypeSystem]; g.accessibilityIdentifier = @"page.report"; g.accessibilityLabel = S2AL(@"diag.report.title");
    [g setImage:[UIImage systemImageNamed:@"exclamationmark.bubble.fill"] forState:UIControlStateNormal]; g.tintColor = UIColor.whiteColor;
    g.backgroundColor = [UIColor colorWithWhite:0 alpha:0.45]; g.layer.cornerRadius = 18; g.alpha = 0.9; g.translatesAutoresizingMaskIntoConstraints = NO;
#if TARGET_OS_TV   // 电视没有触摸抬起：遥控器确认键发的是 primaryActionTriggered（#1758 模拟器实测：只挂 TouchUpInside 时焦点在它上面按确认不触发）
    [g addAction:[UIAction actionWithHandler:^(__unused UIAction *x) { s2a_diag_report(); }] forControlEvents:UIControlEventPrimaryActionTriggered];
#else
    [g addAction:[UIAction actionWithHandler:^(__unused UIAction *x) { s2a_diag_report(); }] forControlEvents:UIControlEventTouchUpInside];
#endif
    [page addSubview:g];
    [NSLayoutConstraint activateConstraints:@[[g.widthAnchor constraintEqualToConstant:36], [g.heightAnchor constraintEqualToConstant:36],
        [g.leadingAnchor constraintEqualToAnchor:page.safeAreaLayoutGuide.leadingAnchor constant:12], [g.topAnchor constraintEqualToAnchor:page.safeAreaLayoutGuide.topAnchor constant:12]]];
}
// ---------- MetricKit：崩溃 / 卡顿诊断与退出原因计数（系统在下次启动或之后交来）原样存 Documents/metrickit/ ----------
// 每类各留最近 20 份（按文件名后缀分：-exit.json 一类，崩溃 / 卡顿 / 其它诊断一类），退出计数不挤掉崩溃现场
#if !TARGET_OS_TV   // tvOS 有 MetricKit 框架但这些类不可用（SDK 标 unavailable）：电视上只靠我们自己的崩溃处理与「本局在跑」标记
static void mk_trim(NSString *dir, BOOL exits) {
    NSMutableArray *mine = [NSMutableArray array];
    for (NSString *f in [[NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil] sortedArrayUsingSelector:@selector(compare:)])
        if ([f hasSuffix:@".json"] && [f hasSuffix:@"-exit.json"] == exits) [mine addObject:f];
    for (NSUInteger i = 0; mine.count > 20 && i < mine.count - 20; i++) [NSFileManager.defaultManager removeItemAtPath:[dir stringByAppendingPathComponent:mine[i]] error:nil];
}
static NSString *mk_dir(void) {
    NSString *dir = [docs() stringByAppendingPathComponent:@"metrickit"];
    [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    return dir;
}
@interface S2ADiagMK : NSObject <MXMetricManagerSubscriber>
@end
@implementation S2ADiagMK
- (void)didReceiveDiagnosticPayloads:(NSArray<MXDiagnosticPayload *> *)payloads {
    NSString *dir = mk_dir();
    NSDateFormatter *df = [NSDateFormatter new]; df.dateFormat = @"yyyyMMdd-HHmmss";
    int bad = 0;
    for (MXDiagnosticPayload *p in payloads) {
        NSString *kind = p.crashDiagnostics.count ? @"crash" : p.hangDiagnostics.count ? @"hang" : @"other";
        // 文件名按载荷自己的起止时刻：启动时补读的历史载荷（pastDiagnosticPayloads）与当时交来的是同一份，覆盖不重复；
        //   只有这次新落下的才算「上次崩了」去问玩家（补读的旧载荷每次启动都会再交一遍，不能每次都问）
        NSString *path = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%@-%@-%@.json",
            [df stringFromDate:p.timeStampBegin ?: NSDate.date], [df stringFromDate:p.timeStampEnd ?: NSDate.date], kind]];
        if (![NSFileManager.defaultManager fileExistsAtPath:path]) bad += (int)(p.crashDiagnostics.count + p.hangDiagnostics.count);
        [p.JSONRepresentation writeToFile:path atomically:YES];
    }
    mk_trim(dir, NO);
    LOG("诊断包：MetricKit 交来 %lu 份诊断（新的崩溃 / 卡顿 %d）", (unsigned long)payloads.count, bad);
    if (bad) dispatch_async(dispatch_get_main_queue(), ^{ ask_after_crash(S2AL(@"diag.prompt.crash")); });
}
// 退出原因计数（系统约每天交一次：前台 / 后台各类退出的累计次数）：被看门狗杀、超内存上限被杀不产生崩溃诊断，只在这里看得见——0 崩率要它
- (void)didReceiveMetricPayloads:(NSArray<MXMetricPayload *> *)payloads {
    NSString *dir = mk_dir();
    NSDateFormatter *df = [NSDateFormatter new]; df.dateFormat = @"yyyyMMdd-HHmmss";
    for (MXMetricPayload *p in payloads) {
        MXAppExitMetric *x = p.applicationExitMetrics; if (!x) continue;
        [p.JSONRepresentation writeToFile:[dir stringByAppendingPathComponent:[NSString stringWithFormat:@"%@-%@-exit.json",
            [df stringFromDate:p.timeStampBegin ?: NSDate.date], [df stringFromDate:p.timeStampEnd ?: NSDate.date]]] atomically:YES];
        MXForegroundExitData *f = x.foregroundExitData; MXBackgroundExitData *b = x.backgroundExitData;
        NSUInteger fbad = f.cumulativeAbnormalExitCount + f.cumulativeMemoryResourceLimitExitCount + f.cumulativeBadAccessExitCount + f.cumulativeIllegalInstructionExitCount + f.cumulativeAppWatchdogExitCount;
        LOG("%s诊断包：MetricKit 退出计数（%s 起）：前台 正常 %lu / 异常 %lu / 超内存上限 %lu / 坏访问 %lu / 非法指令 %lu / 看门狗 %lu；后台 正常 %lu / 超内存上限 %lu / 内存压力 %lu / 看门狗 %lu / 坏访问 %lu",
            fbad ? "【红】" : "", [df stringFromDate:p.timeStampBegin ?: NSDate.date].UTF8String,
            (unsigned long)f.cumulativeNormalAppExitCount, (unsigned long)f.cumulativeAbnormalExitCount, (unsigned long)f.cumulativeMemoryResourceLimitExitCount,
            (unsigned long)f.cumulativeBadAccessExitCount, (unsigned long)f.cumulativeIllegalInstructionExitCount, (unsigned long)f.cumulativeAppWatchdogExitCount,
            (unsigned long)b.cumulativeNormalAppExitCount, (unsigned long)b.cumulativeMemoryResourceLimitExitCount, (unsigned long)b.cumulativeMemoryPressureExitCount,
            (unsigned long)b.cumulativeAppWatchdogExitCount, (unsigned long)b.cumulativeBadAccessExitCount);
    }
    mk_trim(dir, YES);
}
@end
static S2ADiagMK *g_mk;
#endif

// 崩溃恢复关掉了什么（金手指 / 补丁 / 60 帧的名字，app.m 游戏库容器或本文件单款壳记）：上次死在前台时和诊断询问并成一个提示说，不另弹横幅（11-13 维护者：两个弹层叠在一起）
static NSString *g_crash_off;
// 弱链接[lab]：s2a_dprompt_notice（dprompt.m 提供的提示条；输入工作台不编 dprompt.m，取不到就不提示）
void s2a_dprompt_notice(NSString *title, NSString *body, double delay, double seconds) __attribute__((weak_import));
// 弱链接[lab]：s2a_iml_lost
int s2a_iml_lost(void) __attribute__((weak_import));
// 弱链接[lab]：s2a_iml_third_party（ios/iml_text.m；输入工作台不编它，取不到按通用措辞）
int s2a_iml_third_party(void) __attribute__((weak_import));   // ios/iml_text.m：第三方 / 通配描述文件重签 → .thirdParty 措辞（输入工作台工程没链它：照旧通用措辞）
static int iml_third(void) { return s2a_iml_third_party && s2a_iml_third_party(); }   // iml_probe.m：这次安装确定丢了「提高内存上限」权限
// 弱链接[lab]：s2a_iml_claim
// 弱链接[lab]：s2a_ios_note_up
int s2a_iml_claim(void) __attribute__((weak_import));  // iml_probe.m：这次打开还没别处说过「丢了权限」→ 取到 1 由这里说（每次打开只说一处）
int s2a_ios_note_up(void) __attribute__((weak_import)); // app.m：宿主提示页（自检「仍要启动」那页等）正显示着
// 上次没正常退出、这次要问诊断（进游戏画面 s2a_diag_attach 时定，问过 / 不问了就清）：游戏里的「丢了权限」提示条让给这次询问说，免得提示条和询问框同时在屏幕上（iml_probe.m）
static BOOL g_will_ask;
int s2a_diag_will_ask(void) { return g_will_ask; }
// 「把上次的诊断发给我们？」正显示着（app.m 出提示页前看：等它收起再出，不叠在一起）
int s2a_diag_asking(void) { return g_promptAlert.presentingViewController != nil; }
void s2a_diag_note_crash_off(NSString *names) { g_crash_off = [names copy]; }
// 不弹询问时（已问过 / 自动化局 / 正在导出），关掉了什么仍要告诉玩家：退回只有「知道了」的提示条
static void crash_off_notice_only(void) {
    if (!g_crash_off || !s2a_dprompt_notice) return;
    s2a_dprompt_notice(S2AL(@"crash.off.title"), [NSString stringWithFormat:S2AL(@"crash.off.body"), g_crash_off], 0, 8); g_crash_off = nil;
}
// 问一句「把上次的诊断发给我们？」（每次启动最多问一次）；崩溃恢复刚关掉东西时，同一个提示先说关掉了什么。
//   iml：这次安装丢了「提高内存上限」权限、这次打开还没别处说过时，由这个询问说（原因换成 diag.prompt.imlLost；先说关掉了什么的那种在末尾补上怎么重装）
static void prompt(NSString *why, BOOL iml) {
    g_will_ask = NO;
    // 已经在导出（或分享面板开着）就不问了：玩家正在发，问了只会和分享面板叠在一起
    if (g_prompted || !g_vc) { crash_off_notice_only(); return; } g_prompted = YES;
    // 自动化 / 开发工具起的局（s2a_unattended.h）不问：日志由工具拉回，弹窗只会挡住整局
    if (s2a_unattended()) { LOG("诊断：%s；自动化局不问「把上次的诊断发给我们？」", why.UTF8String); crash_off_notice_only(); return; }
#if TARGET_OS_TV
    if (g_exporting) { crash_off_notice_only(); return; }
#else
    if (g_exporting || [g_vc.presentedViewController isKindOfClass:UIActivityViewController.class]) { crash_off_notice_only(); return; }
#endif
    NSString *off = g_crash_off; g_crash_off = nil;
    BOOL say_iml = iml && s2a_iml_claim && s2a_iml_claim();
    if (say_iml && !off) why = iml_third() ? S2AL(@"diag.prompt.imlLost.thirdParty") : S2AL(@"diag.prompt.imlLost");
    NSString *msg = off ? [NSString stringWithFormat:S2AL(@"crash.off.prompt"), off] : [NSString stringWithFormat:S2AL(@"diag.prompt.message"), why];
    if (say_iml && off) msg = [msg stringByAppendingFormat:@"\n\n%@", (iml_third() ? S2AL(@"iml.lost.body.thirdParty") : S2AL(@"iml.lost.body"))];
    UIAlertController *a = [UIAlertController alertControllerWithTitle:off ? S2AL(@"crash.off.title") : S2AL(@"diag.prompt.title")
        message:msg preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"diag.prompt.no") style:UIAlertActionStyleCancel handler:nil]];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"diag.prompt.send") style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { (void)x; upload_now(); }]];
    UIViewController *top = g_vc; while (top.presentedViewController) top = top.presentedViewController;
    g_promptAlert = a; [top presentViewController:a animated:YES completion:nil];
}
void s2a_diag_prompt(NSString *why) { prompt(why, NO); }
// 上次死在前台 / 系统报了崩溃：宿主提示页（自检「仍要启动」那页）正开着就等它收起再问（11-16：两者叠字），每秒看一次；那页一直不收（起不了局的提示页自带「发送诊断」）就不问
static void ask_after_crash(NSString *why) {
    if (s2a_ios_note_up && s2a_ios_note_up()) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ ask_after_crash(why); }); return; }
    prompt(why, YES);
}

// 设置页开关开着 → 导出并把开关关回去
static void check_toggle(void) {
    NSUserDefaults *u = NSUserDefaults.standardUserDefaults;
    static BOOL env_done;   // 真机验证用：devicectl 起局带 S2A_DIAG_EXPORT_NOW=1 → 启动就导出一次（包落 Documents/diag/，执行器拉回核对），不用人点
    if (!env_done) { env_done = YES; const char *e = getenv("S2A_DIAG_EXPORT_NOW"); if (e && *e == '1') { s2a_diag_export(); return; }
        // 同理 S2A_DIAG_UPLOAD_NOW=1 → 启动就上传一次（不弹确认，短码 / 失败原因进 host.log，执行器拉回核对）
        e = getenv("S2A_DIAG_UPLOAD_NOW"); if (e && *e == '1') { upload_now(); return; } }
    if (![u boolForKey:kOpenToggle]) return;
    [u setBool:NO forKey:kOpenToggle]; s2a_diag_export();
}

// App 启动时调（didFinishLaunching）：订阅 MetricKit
void s2a_diag_boot(void) {
#if !TARGET_OS_TV
    g_mk = [S2ADiagMK new]; [MXMetricManager.sharedManager addSubscriber:g_mk];
    // 订阅之前交过、App 没接住的（上次在订阅前就崩了 / 被杀了）：启动时补读一次，文件名按载荷时刻，重复的覆盖
    { NSArray *pd = MXMetricManager.sharedManager.pastDiagnosticPayloads, *pm = MXMetricManager.sharedManager.pastPayloads;
      if (pd.count) [g_mk didReceiveDiagnosticPayloads:pd]; if (pm.count) [g_mk didReceiveMetricPayloads:pm]; }
#endif
    // 设置页显示包号（Settings.bundle 的只读项读 UserDefaults 的 S2ABuildID；值来自 Info.plist，ipa.sh 写）
    NSString *bid = [NSBundle.mainBundle objectForInfoDictionaryKey:@"S2ABuildID"];
    [NSUserDefaults.standardUserDefaults setObject:bid.length ? bid : S2AL(@"about.unknown") forKey:@"S2ABuildID"];
    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) { (void)n;
        [NSUserDefaults.standardUserDefaults synchronize]; check_toggle(); }];
}

// 窗口建好后调：挂四指长按、看设置开关、判上次会话要不要问
@interface S2ADiagGesture : NSObject
@end
@implementation S2ADiagGesture
+ (void)fire:(UILongPressGestureRecognizer *)g {
    if (g.state != UIGestureRecognizerStateBegan) return;
    void s2a_diag_open_menu(void); s2a_diag_open_menu();
}
@end
// 快捷菜单唯一入口：四指长按与手柄长按「+」/ Home（ios/controller.m menu_hold_check）都走这里；主线程调
void s2a_diag_open_menu(void) {
    // Reuse this one hidden entry, including on iPad. Never stack a second menu
    // on a layout sheet, file picker, diagnostic prompt or sharing panel.
    if (!g_vc || g_vc.presentedViewController || g_exporting) return;
    s2a_settings_present(g_vc);
}
// 手柄长按「+」：1.5 秒后仍按着同一下（s2a_pad_plus_press 序号没变）才开菜单，同四指长按时长；
//   「+」照常送给游戏（多数游戏是暂停），菜单打开时游戏输入停住
void s2a_diag_menu_hold(uint64_t press) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        if (s2a_pad_plus_press() == press) s2a_diag_open_menu();
    });
}
// 上局死在前台、当时开着金手指 / 社区补丁（ios/game_options.m s2a_ios_crash_suspects，v0.4.1 起只取最可疑的一层）：自动关掉、横幅告诉玩家（11-13 维护者改定：不问）。
//   多款容器在游戏库点开始时已处理（app.m crash_auto_off，社区补丁要在装载前关），这里只剩单款壳：金手指关了马上生效（服务层每秒重载），补丁下次启动生效。
//   关掉了什么不另弹横幅，交给紧接着的诊断询问一并说（s2a_diag_prompt）
NSArray<NSDictionary *> *s2a_ios_crash_suspects(void);
void s2a_ios_crash_turn_off(NSArray<NSDictionary *> *items);
static void crash_auto_off(void) {
    NSArray<NSDictionary *> *items = s2a_ios_crash_suspects();
    if (!items.count) return;
    s2a_ios_crash_turn_off(items);
    NSString *names = [[items valueForKey:@"name"] componentsJoinedByString:S2AL(@"common.listSeparator")];
    LOG("崩溃恢复：上一局开着 %s 时死在前台，已关掉（玩家可在设置里再开）", names.UTF8String);
    s2a_diag_note_crash_off(names);   // 紧接着的诊断询问一并说
}
void s2a_diag_attach(UIViewController *vc) {
    g_vc = vc;
    // 四指长按 1.5 秒（原生层线 10-23：三指会误触——两拇指压摇杆 + 再按住一个键正好三指；四指玩游戏时不会出现）。
    //   不吃游戏 / 虚拟手柄的触摸：cancelsTouchesInView / delaysTouchesBegan / delaysTouchesEnded 都关（delaysTouchesEnded 缺省 YES，会压住虚拟键「松开」）
#if !TARGET_OS_TV   // 电视没有触屏：菜单走手柄长按 +（controller.m）
    UILongPressGestureRecognizer *lp = [[UILongPressGestureRecognizer alloc] initWithTarget:S2ADiagGesture.class action:@selector(fire:)];
    lp.numberOfTouchesRequired = 4; lp.minimumPressDuration = 1.5; lp.cancelsTouchesInView = NO; lp.delaysTouchesBegan = NO; lp.delaysTouchesEnded = NO;
    [vc.view addGestureRecognizer:lp];
#endif
    // 测试开关（真机自动化打不出四指长按 / 手柄长按 +，集中回归 E6）：S2A_OPEN_SETTINGS=<秒> 起局后这么久直接开设置页（同菜单入口，已开着别的界面就不开）。
    //   两处来源：执行器起局时给的环境变量；主屏长按「设置」快捷操作冷启动时 app.m home_shortcut 进程内设的 2 秒
    { const char *e = getenv("S2A_OPEN_SETTINGS"); double sec = e ? atof(e) : 0;
      if (sec > 0) { LOG("设置页：测试开关 S2A_OPEN_SETTINGS=%s，%.0f 秒后直接打开", e, sec);
          dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(sec * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ LOG("设置页：测试开关到点，打开"); s2a_diag_open_menu(); }); } }
    // 上次会话是不是死在前台：只读会话标记（runtime/src/sesdiag.c，几字节），不读日志（11-07：主线程整份读上一局日志卡几秒，见 session_summary）。
    //   标记在这里先读后写：读到的是上一局留下的，然后标成本局「前台」；进后台 / 回前台由 app.m 改写，优雅退出（lifecycle.c）删掉
    { uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); int prev = s2a_sesmark_prev(docs().fileSystemRepresentation); s2a_sesmark_set(docs().fileSystemRepresentation, S2A_SESMARK_FG);
      LOG("诊断包：上次会话标记 %s（主线程 %.2f ms，不读日志）→ %s", prev == S2A_SESMARK_FG ? "前台未收尾" : prev == S2A_SESMARK_BG ? "后台" : prev == S2A_SESMARK_ABORT ? "游戏中止" : "无（正常收尾）", (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6, prev == S2A_SESMARK_FG ? "提示导出" : "不提示");
      g_will_ask = (prev == S2A_SESMARK_FG || prev == S2A_SESMARK_ABORT) && !getenv("S2A_OPEN_SETTINGS") && !s2a_unattended();   // 游戏中止也问发诊断（不关设置：crash_auto_off 只认 fg）   // 同步定：游戏里提示条（iml_probe.m，起局 3 秒后）到点时要看
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        check_toggle();
        // 真机自动化（S2A_OPEN_SETTINGS 测试开关在）每局都是被强杀收尾的，上次异常退出的提示会挡住要截的设置页：只在这时不问（玩家给不了这个环境变量）
        if (prev == S2A_SESMARK_FG) crash_auto_off();
        { void s2a_ios_crash_session_begin_single(int); s2a_ios_crash_session_begin_single(prev != S2A_SESMARK_FG); }   // 单款壳：关完再记这局开着的（v0.4.1，game_options.m）
        // 这次安装丢了「提高内存上限」权限（iml_probe.m，确定丢了才算）：上次异常退出多半是内存不够，原因那句直接说清、给出怎么重装（11-16 维护者「要，做提示」）；
        //   iml_probe.m 不在输入工作台工程里（ios/lab/project.yml）：弱引用，没链进来就按普通「没有正常退出」问
        if (g_will_ask) ask_after_crash(S2AL(@"diag.prompt.abnormalExit"));
      }); }
}
// 进后台 / 回前台（app.m 生命周期通知，主线程）：改写会话标记，在后台被划掉 / 被系统回收不算异常
void s2a_diag_session_fg(int fg) { s2a_sesmark_set(docs().fileSystemRepresentation, fg ? S2A_SESMARK_FG : S2A_SESMARK_BG); }
