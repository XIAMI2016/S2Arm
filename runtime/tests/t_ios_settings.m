#import <Foundation/Foundation.h>
#import "../../ios/settings.h"
#import "../../ios/cpatch_model.h"
#include "../include/caps.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
static void check(BOOL ok, NSString *what) {
    checks++;
    if (!ok) { failures++; fprintf(stderr, "✗ %s\n", what.UTF8String); }
}
static const char *variables[] = {"S2A_RES_SCALE", "S2A_ANTI_ALIASING", "S2A_SCALING_FILTER", "S2A_FPS"};
static NSString *const keys[] = {@"S2AResolutionScale", @"S2AAntiAliasing", @"S2AScalingFilter", @"S2AFrameRateLimit"};
static void clear_environment(void) {
    for (size_t i = 0; i < 4; i++) unsetenv(variables[i]);
    unsetenv("S2A_WIDESCREEN"); unsetenv("S2A_FPS60"); unsetenv("S2A_CPATCH_ON"); unsetenv("S2A_DOCKED"); unsetenv("MTL_HUD_ENABLED");
    unsetenv("S2A_AUDIO_DEVICE"); unsetenv("S2A_AUDIO_VS_SPEAKERS"); unsetenv("S2A_AUDIO_VS_HEADPHONES");   // 输出设备类型 + 两个虚拟环绕开关（#189 后续，5.1 虚拟环绕第二片）
    unsetenv("S2A_BRIGHTNESS");   // 游戏内亮度（#1699）
}

static int reload_checks(BOOL explicit) {
    NSString *suite = [@"local.s2arm.settings-reload." stringByAppendingString:NSUUID.UUID.UUIDString];
    NSUserDefaults *defaults = [[NSUserDefaults alloc] initWithSuiteName:suite];
    [defaults setObject:@"1.5" forKey:keys[0]];
    [defaults setObject:@"Fxaa" forKey:keys[1]];
    [defaults setObject:@"Nearest" forKey:keys[2]];
    [defaults setObject:@"60" forKey:keys[3]];
    [defaults setBool:YES forKey:@"S2ADockedMode"];
    [defaults setBool:NO forKey:@"S2AWidescreen"];
    [defaults setBool:NO forKey:@"S2AFps60"];
    [defaults setBool:YES forKey:@"S2ADevHUD"];
    [defaults setObject:@[@"first"] forKey:@"S2ACommunityPatches"];
    s2a_ios_apply_graphics_settings(defaults);
    check(getenv("S2A_WIDESCREEN") && !strcmp(getenv("S2A_WIDESCREEN"), "0") &&
          getenv("S2A_FPS60") && !strcmp(getenv("S2A_FPS60"), "0") &&
          getenv("S2A_HUD") && !strcmp(getenv("S2A_HUD"), "1") &&
          getenv("S2A_CPATCH_ON") && !strcmp(getenv("S2A_CPATCH_ON"), "first"), @"首局实际导出关闭项、HUD和社区补丁");
    [defaults setObject:@"2" forKey:keys[0]];
    [defaults setObject:@"SmaaHigh" forKey:keys[1]];
    [defaults setObject:@"Bilinear" forKey:keys[2]];
    [defaults setObject:@"120" forKey:keys[3]];
    [defaults setBool:NO forKey:@"S2ADockedMode"];
    [defaults setBool:YES forKey:@"S2AWidescreen"];
    [defaults setBool:YES forKey:@"S2AFps60"];
    [defaults setBool:NO forKey:@"S2ADevHUD"];
    [defaults removeObjectForKey:@"S2ACommunityPatches"];
    s2a_ios_reapply_graphics_settings(defaults);
    const char *expected[] = {explicit ? "1.5" : "2", explicit ? "Fxaa" : "SmaaHigh",
                              explicit ? "Nearest" : "Bilinear", explicit ? "60" : "120"};
    for (size_t i = 0; i < 4; i++)
        check(getenv(variables[i]) && !strcmp(getenv(variables[i]), expected[i]), @"新会话应用偏好，或保留同值的显式启动环境");
    check(getenv("S2A_DOCKED") && !strcmp(getenv("S2A_DOCKED"), explicit ? "1" : "0"), @"重读主机档保留环境来源");
    for (NSString *name in @[@"S2A_WIDESCREEN", @"S2A_FPS60", @"S2A_HUD", @"S2A_CPATCH_ON"]) {
        const char *value = getenv(name.UTF8String);
        NSString *expected = [name isEqual:@"S2A_HUD"] ? @"1" : [name isEqual:@"S2A_CPATCH_ON"] ? @"first" : @"0";
        check(explicit ? value && !strcmp(value, expected.UTF8String) : value == NULL, @"回到默认时撤销自身注入值，显式启动环境不撤销");
    }
    check([[defaults objectForKey:keys[0]] isEqual:@"2"] && ![defaults boolForKey:@"S2ADockedMode"], @"环境覆盖不改写新保存的偏好");
    setenv("S2A_FPS", "30", 1);
    [defaults setObject:@"0" forKey:keys[3]];
    s2a_ios_reapply_graphics_settings(defaults);
    check(getenv("S2A_FPS") && !strcmp(getenv("S2A_FPS"), "30"), @"重启前其他模块改写的环境保持优先");
    s2a_ios_reapply_graphics_settings(defaults);
    check(getenv("S2A_FPS") && !strcmp(getenv("S2A_FPS"), "30"), @"重复重读不重新取得其他模块的环境所有权");
    [defaults removePersistentDomainForName:suite];
    printf("%s t_ios_settings_reload_%s：%d 项检查，%d 项失败\n", failures ? "✗" : "✓", explicit ? "explicit" : "owned", checks, failures);
    return failures ? 1 : 0;
}

static void run_reload_processes(const char *executable, const char *plist) {
    NSDictionary *launch = @{@"S2A_RES_SCALE": @"1.5", @"S2A_ANTI_ALIASING": @"Fxaa", @"S2A_SCALING_FILTER": @"Nearest",
        @"S2A_FPS": @"60", @"S2A_DOCKED": @"1", @"S2A_WIDESCREEN": @"0", @"S2A_FPS60": @"0", @"S2A_HUD": @"1", @"S2A_CPATCH_ON": @"first"};
    for (NSString *mode in @[@"--reload-owned", @"--reload-explicit"]) {
        NSTask *task = [NSTask new]; task.executableURL = [NSURL fileURLWithPath:@(executable)];
        task.arguments = @[@(plist), mode];
        NSMutableDictionary *environment = [NSProcessInfo.processInfo.environment mutableCopy];
        [environment removeObjectsForKeys:launch.allKeys];
        if ([mode isEqual:@"--reload-explicit"]) [environment addEntriesFromDictionary:launch];
        task.environment = environment;
        NSError *error = nil;
        BOOL started = [task launchAndReturnError:&error];
        check(started, [@"实际偏好子进程启动：" stringByAppendingString:error.localizedDescription ?: mode]);
        if (started) { [task waitUntilExit]; check(task.terminationReason == NSTaskTerminationReasonExit && task.terminationStatus == 0, @"新进程真实启动环境与多会话偏好重读通过"); }
    }
}

// 游戏库里还没进游戏的那款的随行目录（#2457）：通用壳的程序包装在 <资源根>/games/<号>/program/<版本目录>/Games/<号>。期望手写：
//   ① 造一份程序包（catalogue.json dir = v-t2457、image 在、随行目录在）→ s2a_ios_game_dir 回这个随行目录
//   ② 没有程序包的另一款 → 回落老布局 <App 包>/Games/<号>
//   反证：换回只认老布局的旧实现，① 回的是 <App 包>/Games/<号>
int s2a_program_games_root(char *out, size_t n, const char *home);   // runtime/src/launchctx.c
static int game_dir_cases(void) {
    int bad = 0; char tmpl[] = "/tmp/t_ios_gamedir_XXXXXX"; if (!mkdtemp(tmpl)) return 1;
    const char *old = getenv("HOME"); NSString *oldHome = old ? @(old) : nil; setenv("HOME", tmpl, 1);
    char root[1024]; if (s2a_program_games_root(root, sizeof root, tmpl)) { printf("✗ 程序包根算不出\n"); return 1; }
    NSString *gid = @"0100F43008C44000", *prog = [[@(root) stringByAppendingPathComponent:gid] stringByAppendingPathComponent:@"program"];
    NSString *mod = [prog stringByAppendingPathComponent:@"v-t2457/Games/0100F43008C44000"];
    [NSFileManager.defaultManager createDirectoryAtPath:mod withIntermediateDirectories:YES attributes:nil error:nil];
    [@"gfx:x\tmain\t0\tgfx\tDisable DOF\t\t-\t\t0\n" writeToFile:[mod stringByAppendingPathComponent:@"cpatch.tsv"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
    [@"X" writeToFile:[prog stringByAppendingPathComponent:@"v-t2457/S2AImages-0100F43008C44000.dylib"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
    [@"{\"dir\": \"v-t2457\", \"title_id\": \"0100F43008C44000\", \"image\": \"S2AImages-0100F43008C44000.dylib\"}" writeToFile:[prog stringByAppendingPathComponent:@"catalogue.json"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
    NSString *got = s2a_ios_game_dir(gid);
    if (![got isEqualToString:mod]) { bad++; printf("✗ ① 程序包装的款：期望 %s → 真结果 %s\n", mod.UTF8String, got.UTF8String); }
    else printf("✓ ① 程序包装的款：随行目录 = program/v-t2457/Games/<号>（补丁表在：%s）\n", [NSFileManager.defaultManager fileExistsAtPath:[got stringByAppendingPathComponent:@"cpatch.tsv"]] ? "是" : "否");
    NSString *want2 = [[NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"Games"] stringByAppendingPathComponent:@"0100ABCD00000001"];
    NSString *got2 = s2a_ios_game_dir(@"0100ABCD00000001");
    if (![got2 isEqualToString:want2]) { bad++; printf("✗ ② 没有程序包：期望 %s → 真结果 %s\n", want2.UTF8String, got2.UTF8String); }
    else printf("✓ ② 没有程序包：回落 <App 包>/Games/<号>\n");
    if (oldHome) setenv("HOME", oldHome.UTF8String, 1); else unsetenv("HOME");
    [NSFileManager.defaultManager removeItemAtPath:@(tmpl) error:nil];
    return bad;
}
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 3 && (!strcmp(argv[2], "--reload-owned") || !strcmp(argv[2], "--reload-explicit")))
            return reload_checks(!strcmp(argv[2], "--reload-explicit"));
        if (argc != 2) return 2;
        {
            NSString *suite = [@"local.s2arm.ldn." stringByAppendingString:NSUUID.UUID.UUIDString];
            NSUserDefaults *d = [[NSUserDefaults alloc] initWithSuiteName:suite];
            const char *ldn[] = {"S2A_LDN_SERVER", "S2A_LDN_RELAY", "S2A_LDN_LISTEN"};
            for (int i = 0; i < 3; i++) unsetenv(ldn[i]);
            s2a_ios_apply_ldn_settings(d);
            check(!getenv(ldn[0]) && !getenv(ldn[1]) && !getenv(ldn[2]), @"联机默认不写环境，保留现有自动发现");
            [d setObject:@"manual" forKey:@"S2ALdnMode"];
            [d setBool:YES forKey:@"S2ALdnHost"];
            s2a_ios_apply_ldn_settings(d);
            check(getenv(ldn[0]) && !strcmp(getenv(ldn[0]), "127.0.0.1") &&
                  getenv(ldn[1]) && !strcmp(getenv(ldn[1]), "1") &&
                  getenv(ldn[2]) && !strcmp(getenv(ldn[2]), "0.0.0.0"), @"本机托管：回环连接，全部网卡监听");
            for (int i = 0; i < 3; i++) unsetenv(ldn[i]);
            [d setBool:NO forKey:@"S2ALdnHost"];
            [d setObject:@" 100.64.0.2 \n" forKey:@"S2ALdnAddress"];
            s2a_ios_apply_ldn_settings(d);
            check(getenv(ldn[0]) && !strcmp(getenv(ldn[0]), "100.64.0.2") &&
                  getenv(ldn[1]) && !strcmp(getenv(ldn[1]), "0") && !getenv(ldn[2]), @"指定IP裁空白且不托管");
            setenv(ldn[0], "203.0.113.8", 1);
            s2a_ios_apply_ldn_settings(d);
            check(!strcmp(getenv(ldn[0]), "203.0.113.8"), @"显式启动服务器优先");
            for (int i = 0; i < 3; i++) unsetenv(ldn[i]);
            [d setObject:@"manual" forKey:@"S2ALdnMode"];
            [d setObject:@"" forKey:@"S2ALdnAddress"];
            s2a_ios_apply_ldn_settings(d);
            check(getenv(ldn[0]) && !strcmp(getenv(ldn[0]), "0.0.0.0") &&
                  getenv(ldn[1]) && !strcmp(getenv(ldn[1]), "0"), @"空地址不自动发现、不托管、不拦起局");
            for (int i = 0; i < 3; i++) unsetenv(ldn[i]);
            [d setObject:@"auto" forKey:@"S2ALdnMode"];
            s2a_ios_apply_ldn_settings(d);
            check(!getenv(ldn[0]) && !getenv(ldn[1]) && !getenv(ldn[2]), @"切回自动后忽略保存的手动地址");
            [d removePersistentDomainForName:suite];
        }
        {   // 游戏内亮度：按款偏好 S2ABrightness（0–1，字符串）→ 起局导出 S2A_BRIGHTNESS；没选过 = 跟随系统不导出；显式启动环境优先。
            //   期望手算，不依赖被测实现：存 0.85 就该是 0.85；存无效值应清除并回退不导出。
            NSString *suite = [@"local.s2arm.settings-brightness." stringByAppendingString:NSUUID.UUID.UUIDString];
            NSUserDefaults *d = [[NSUserDefaults alloc] initWithSuiteName:suite];
            clear_environment(); [d removeObjectForKey:@"S2ABrightness"];
            s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_BRIGHTNESS") == NULL, @"没选过亮度 → 不导出 S2A_BRIGHTNESS（跟随系统，不改现有行为）");
            [d setObject:@"0.85" forKey:@"S2ABrightness"]; s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_BRIGHTNESS") && !strcmp(getenv("S2A_BRIGHTNESS"), "0.85"), @"存 0.85 → 导出 S2A_BRIGHTNESS=0.85");
            [d setObject:@"0.4" forKey:@"S2ABrightness"]; setenv("S2A_BRIGHTNESS", "0.7", 1); s2a_ios_apply_graphics_settings(d);
            check(!strcmp(getenv("S2A_BRIGHTNESS"), "0.7"), @"显式 S2A_BRIGHTNESS=0.7 优先于偏好 0.4");
            [d setObject:@"不合法" forKey:@"S2ABrightness"]; clear_environment(); s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_BRIGHTNESS") == NULL && [d objectForKey:@"S2ABrightness"] == nil, @"无效亮度值 → 清除保存值、不导出");
            [d setObject:@"system" forKey:@"S2ABrightness"]; s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_BRIGHTNESS") == NULL && [[d objectForKey:@"S2ABrightness"] isEqual:@"system"], @"跟随系统档 → 不导出、保留选择");
            clear_environment(); [d removePersistentDomainForName:suite];
        }
        {   // 开着社区宽屏 / 自适应满屏补丁（11-12）：S2Arm 满屏让开（S2A_WIDESCREEN=0）；只开别类补丁不动；显式给了 S2A_WIDESCREEN 的照它
            NSString *suite = [@"local.s2arm.settings-cpws." stringByAppendingString:NSUUID.UUID.UUIDString];
            NSUserDefaults *d = [[NSUserDefaults alloc] initWithSuiteName:suite];
            clear_environment(); [d setObject:@[@"gfx:a", @"wsauto:fam"] forKey:@"S2ACommunityPatches"]; s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_WIDESCREEN") && !strcmp(getenv("S2A_WIDESCREEN"), "0"), @"开着自适应满屏 → S2A_WIDESCREEN=0");
            s2a_ios_reapply_graphics_settings(d); clear_environment(); [d setObject:@[@"gfx:a"] forKey:@"S2ACommunityPatches"]; s2a_ios_apply_graphics_settings(d);
            check(!getenv("S2A_WIDESCREEN"), @"只开画面类补丁 → 不动 S2A_WIDESCREEN");
            s2a_ios_reapply_graphics_settings(d); clear_environment(); setenv("S2A_WIDESCREEN", "1", 1); [d setObject:@[@"widescreen:x"] forKey:@"S2ACommunityPatches"]; s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_WIDESCREEN") && !strcmp(getenv("S2A_WIDESCREEN"), "1"), @"显式 S2A_WIDESCREEN=1 照它");
            clear_environment(); [d removePersistentDomainForName:suite];
        }
        {   // Metal 性能浮层系统键（11-13 维护者实机：iPadOS 27.2 的 Metal 读 MetalForceHudEnabled）：开关开 → 写系统键；关 → 删；本来就对的不动
            void s2a_ios_apply_overlay_settings(NSUserDefaults *); NSString *suite = [NSString stringWithFormat:@"t_ios_settings.hud.%d", getpid()];
            NSUserDefaults *d = [[NSUserDefaults alloc] initWithSuiteName:suite];
            [d setBool:YES forKey:@"MetalHUDForceEnabled"]; s2a_ios_apply_overlay_settings(d);
            check([d boolForKey:@"MetalForceHudEnabled"], @"Metal 浮层：开关开 → 系统键 MetalForceHudEnabled 写上");
            [d setBool:NO forKey:@"MetalHUDForceEnabled"]; s2a_ios_apply_overlay_settings(d);
            check([d objectForKey:@"MetalForceHudEnabled"] == nil, @"Metal 浮层：开关关 → 系统键删掉");
            [d removePersistentDomainForName:suite]; unsetenv("MTL_HUD_ENABLED");
            // #1148：系统键来自删不掉的域（这里用注册缺省模拟 LiveContainer 下的情形）、开关关着时，任何偏好变更都不许「删 → 通知 → 再删」无限递归撑爆栈
            NSUserDefaults *std = NSUserDefaults.standardUserDefaults; BOOL was = [std boolForKey:@"MetalHUDForceEnabled"];
            [std setBool:NO forKey:@"MetalHUDForceEnabled"]; [std registerDefaults:@{@"MetalForceHudEnabled": @YES}];
            [std setInteger:1 forKey:@"t_ios_settings.hud.poke"];   // 发一次变更通知；没有重入闸这里就栈溢出崩掉
            check([std objectForKey:@"MetalForceHudEnabled"] != nil, @"Metal 浮层：系统键删不掉（注册缺省）时变更通知不递归、进程还活着");
            [std removeObjectForKey:@"t_ios_settings.hud.poke"]; [std setBool:was forKey:@"MetalHUDForceEnabled"]; [std registerDefaults:@{@"MetalForceHudEnabled": @NO}];
        }
        {   // 开发设施开关（settings.m s2a_dev_plist_from，os.c s2a_dev_on 按名字取）：有键回 1，"0" 开头为关；没有键 / 非字符串 / 空串回 0（= 没有这个键）
            int s2a_dev_plist_from(NSDictionary *info, int *on); int on = -1;
            check(s2a_dev_plist_from(@{@"S2ADevFacilities": @"0"}, &on) == 1 && on == 0, @"开发设施：玩家包 Info.plist 写 \"0\" → 有键、关");
            on = -1; check(s2a_dev_plist_from(@{@"S2ADevFacilities": @"1"}, &on) == 1 && on == 1, @"开发设施：写 \"1\" → 有键、开");
            on = -1; check(s2a_dev_plist_from(@{}, &on) == 0 && on == -1, @"开发设施：没有键 → 回 0、不动 on（开发包缺省开）");
            on = -1; check(s2a_dev_plist_from(@{@"S2ADevFacilities": @""}, &on) == 0, @"开发设施：空串当没有键");
            on = -1; check(s2a_dev_plist_from(@{@"S2ADevFacilities": @0}, &on) == 0, @"开发设施：非字符串当没有键");
        }
        run_reload_processes(argv[0], argv[1]);
        NSError *error = nil;
        NSData *data = [NSData dataWithContentsOfFile:@(argv[1]) options:0 error:&error];
        if (!data) { fprintf(stderr, "%s\n", error.localizedDescription.UTF8String); return 2; }
        NSDictionary *plist = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:&error];
        if (!plist) { fprintf(stderr, "%s\n", error.localizedDescription.UTF8String); return 2; }
        NSMutableDictionary *specs = [NSMutableDictionary new];
        NSDictionary *group = nil;
        NSUInteger groupItems = 0; BOOL gfxGroup = NO;   // 画面组（含画面设置键）：说明对应且仅对应一个设置项；别的组（如诊断）只要求不空
        NSDictionary *footers = @{   // Root.plist 原文是英文，中文在 zh-Hans.lproj/Root.strings（#316，两边一一对应由 tests/ios_l10n_test.sh 核）
            @"S2AResolutionScale": @"Scales relative to the game’s current render size",
            @"S2AAntiAliasing": @"Reduces jagged edges in the final game picture",
            @"S2AScalingFilter": @"Used to scale the game picture to the screen",
            @"S2AFrameRateLimit": @"Sets a frame rate cap for the game picture",
        };
        for (NSDictionary *spec in plist[@"PreferenceSpecifiers"]) {
            if ([spec[@"Type"] isEqual:@"PSGroupSpecifier"]) {
                if (group && group[@"Title"]) check(gfxGroup ? groupItems == 1 : groupItems >= 1, gfxGroup ? @"画面组说明对应且仅对应一个设置项" : @"非画面组不为空");   // 没标题的组是顶部说明（11-14），本来就没有设置项
                group = spec;
                groupItems = 0; gfxGroup = NO;
            } else {
                groupItems++;
                if (spec[@"Key"] && footers[spec[@"Key"]]) gfxGroup = YES;
                if ([spec[@"Type"] isEqual:@"PSMultiValueSpecifier"] && footers[spec[@"Key"]]) {
                    specs[spec[@"Key"]] = spec;
                    check([group[@"FooterText"] hasPrefix:footers[spec[@"Key"]]], [spec[@"Key"] stringByAppendingString:@" 的组说明对应当前选项"]);
                    if ([spec[@"Key"] isEqual:keys[0]]) {
                        check([group[@"Title"] isEqual:@"Graphics (Restart the Game to Apply)"], @"画面首组标题提示重开游戏");
                    }
                }
            }
        }
        check(gfxGroup ? groupItems == 1 : groupItems >= 1, @"最后一组包含设置项，没有空组");
        check(specs.count == 4, @"系统设置包含四个画面选项");
        // 满屏 / 60 帧开关只在 App 内设置页（11-02 维护者：系统设置里的开关是静态的，缺省显示开、包里关了也照样显示开，按了不生效，误导玩家）
        BOOL stray = NO; for (NSDictionary *spec in plist[@"PreferenceSpecifiers"]) if ([spec[@"Key"] isEqual:@"S2AFps60"] || [spec[@"Key"] isEqual:@"S2AWidescreen"]) stray = YES;
        check(!stray, @"系统设置里没有满屏 / 60 帧开关（只在 App 内设置页）");

        NSString *suiteA = [@"local.s2arm.settings-test." stringByAppendingString:NSUUID.UUID.UUIDString];
        NSString *suiteB = [suiteA stringByAppendingString:@".other-app"];
        NSUserDefaults *a = [[NSUserDefaults alloc] initWithSuiteName:suiteA];
        NSUserDefaults *b = [[NSUserDefaults alloc] initWithSuiteName:suiteB];
        [a removePersistentDomainForName:suiteA];
        [b removePersistentDomainForName:suiteB];

        clear_environment();
        s2a_ios_apply_graphics_settings(a);
        for (NSDictionary *option in s2a_ios_graphics_options()) {
            check([option[@"values"] isEqual:specs[option[@"key"]][@"Values"]], @"应用内分档值与系统设置保存值兼容");
            check([option[@"initial"] isEqual:specs[option[@"key"]][@"DefaultValue"]], @"应用内默认值与系统设置一致");
        }
        for (size_t i = 0; i < 4; i++) {
            NSDictionary *spec = specs[keys[i]];
            check(!getenv(variables[i]), [keys[i] stringByAppendingString:@" 首次启动没选过：不写进环境（宿主未设时的缺省 = 菜单默认值，11-27 逐款缺省）"]);
            check([spec[@"Values"] count] == [spec[@"Titles"] count], [keys[i] stringByAppendingString:@" 的显示项与保存值数量一致"]);
            check([spec[@"Values"] containsObject:spec[@"DefaultValue"]], [keys[i] stringByAppendingString:@" 的默认值是有效选项"]);
            for (NSString *value in spec[@"Values"]) {
                [a setObject:value forKey:keys[i]];
                check([a synchronize], @"偏好写入成功");
                clear_environment();
                NSUserDefaults *reopened = [[NSUserDefaults alloc] initWithSuiteName:suiteA];
                s2a_ios_apply_graphics_settings(reopened);
                check([value isEqual:@(getenv(variables[i]))], [NSString stringWithFormat:@"%@=%@ 保存后重新读取并传给渲染器", keys[i], value]);
                check([[reopened objectForKey:keys[i]] isEqual:value], [keys[i] stringByAppendingString:@" 的合法保存值保持不变"]);
            }
            [a removeObjectForKey:keys[i]];
        }

        [a setObject:@"2" forKey:keys[0]];
        [a setObject:@"SmaaHigh" forKey:keys[1]];
        [a setObject:@"Nearest" forKey:keys[2]];
        [a setObject:@"120" forKey:keys[3]];
        [a setBool:YES forKey:@"S2ANS2ProAdapterEnabled"];
        clear_environment();
        s2a_ios_apply_graphics_settings(a);
        check(!strcmp(getenv(variables[0]), "2") && !strcmp(getenv(variables[1]), "SmaaHigh") && !strcmp(getenv(variables[2]), "Nearest") && !strcmp(getenv(variables[3]), "120"), @"四个自定义设置同时生效");
        check([a boolForKey:@"S2ANS2ProAdapterEnabled"], @"读取画面设置保留现有手柄偏好");
        clear_environment();
        s2a_ios_apply_graphics_settings(b);
        check(!getenv(variables[0]) && !getenv(variables[1]) && !getenv(variables[2]) && !getenv(variables[3]), @"另一 App 没选过：四项都不写进环境（按缺省）");

        clear_environment();
        setenv(variables[0], "0.75", 1);
        setenv(variables[1], "SmaaHigh", 1);
        setenv(variables[2], "Bilinear", 1);
        setenv(variables[3], "30", 1);
        s2a_ios_apply_graphics_settings(a);
        check(!strcmp(getenv(variables[0]), "0.75") && !strcmp(getenv(variables[1]), "SmaaHigh") && !strcmp(getenv(variables[2]), "Bilinear") && !strcmp(getenv(variables[3]), "30"), @"起局工具的显式环境优先于保存的偏好");
        for (size_t i = 0; i < 4; i++) [a setObject:@"obsolete" forKey:keys[i]];
        s2a_ios_apply_graphics_settings(a);
        check(!strcmp(getenv(variables[0]), "0.75") && !strcmp(getenv(variables[1]), "SmaaHigh") && !strcmp(getenv(variables[2]), "Bilinear") && !strcmp(getenv(variables[3]), "30"), @"显式环境优先于失效的保存偏好");
        for (size_t i = 0; i < 4; i++) {
            check([[a objectForKey:keys[i]] isEqual:@"obsolete"], [keys[i] stringByAppendingString:@" 被显式环境覆盖时不读取或改写保存值"]);
            [a removeObjectForKey:keys[i]];
        }

        for (size_t i = 0; i < 4; i++) {
            for (id invalid in @[@"obsolete", @2]) {
                clear_environment();
                [a setObject:invalid forKey:keys[i]];
                s2a_ios_apply_graphics_settings(a);
                check(!getenv(variables[i]), [NSString stringWithFormat:@"%@ 的非法保存值 %@ 按没选过：不写进环境", keys[i], invalid]);
                check([a objectForKey:keys[i]] == nil, [keys[i] stringByAppendingString:@" 的非法保存值已清除"]);
                check([a synchronize], @"清除后的偏好写入成功");
                clear_environment();
                NSUserDefaults *reopened = [[NSUserDefaults alloc] initWithSuiteName:suiteA];
                s2a_ios_apply_graphics_settings(reopened);
                check(!getenv(variables[i]) && [reopened objectForKey:keys[i]] == nil, [keys[i] stringByAppendingString:@" 再次启动仍按没选过且无失效保存值"]);
            }
        }


        // Switch 主机档与图形运行模式分别设置；偏好只在下次进程启动时导出。
        {
            NSString *key = @"S2ADockedMode";
            NSDictionary *docked = nil; NSUInteger count = 0;
            for (NSDictionary *spec in plist[@"PreferenceSpecifiers"])
                if ([spec[@"Key"] isEqual:key]) { docked = spec; count++; }
            check(count == 1 && [docked[@"Type"] isEqual:@"PSToggleSwitchSpecifier"] && [docked[@"Title"] isEqual:@"Docked Mode"] && [docked[@"DefaultValue"] isEqual:@NO], @"主机模式设置只有一个开关且默认关闭");
            check([s2a_ios_graphics_snapshot(a)[key] isEqual:@NO], @"应用内首次读取为掌机档");
            clear_environment();
            s2a_ios_apply_graphics_settings(a);
            check(!getenv("S2A_DOCKED"), @"首次启动没选过档位：不写 S2A_DOCKED（交宿主按逐款缺省 / 缺省掌机，11-27）");
            [a setBool:YES forKey:key];
            check([a synchronize], @"主机模式偏好写入成功");
            check([s2a_ios_graphics_snapshot(a)[key] isEqual:@YES], @"应用内读取已保存的主机档");
            check(!getenv("S2A_DOCKED"), @"修改偏好不改变当前进程的档位");
            clear_environment();
            NSUserDefaults *reopened = [[NSUserDefaults alloc] initWithSuiteName:suiteA];
            s2a_ios_apply_graphics_settings(reopened);
            check(getenv("S2A_DOCKED") && !strcmp(getenv("S2A_DOCKED"), "1"), @"重开后导出已保存的主机档 S2A_DOCKED=1");
            clear_environment();
            s2a_ios_apply_graphics_settings(b);
            check(!getenv("S2A_DOCKED") && [s2a_ios_graphics_snapshot(b)[key] isEqual:@NO], @"另一 App 没选过：不写 S2A_DOCKED、界面仍显示掌机");
            setenv("S2A_DOCKED", "0", 1);
            s2a_ios_apply_graphics_settings(a);
            check(!strcmp(getenv("S2A_DOCKED"), "0") && [a boolForKey:key], @"显式掌机环境优先且保留主机偏好");
            [a setBool:NO forKey:key];
            setenv("S2A_DOCKED", "1", 1);
            s2a_ios_apply_graphics_settings(a);
            check(!strcmp(getenv("S2A_DOCKED"), "1") && ![a boolForKey:key], @"显式主机环境优先且保留掌机偏好");
            check([a synchronize], @"掌机模式偏好写入成功");
            clear_environment();
            reopened = [[NSUserDefaults alloc] initWithSuiteName:suiteA];
            s2a_ios_apply_graphics_settings(reopened);
            check(getenv("S2A_DOCKED") && !strcmp(getenv("S2A_DOCKED"), "0") && [s2a_ios_graphics_snapshot(reopened)[key] isEqual:@NO], @"关掉主机模式后重开导出掌机档");
            [a removeObjectForKey:key];
        }
        {   // 11-27 逐款缺省的根：玩家一项都没选过时，画面五项（渲染倍率 / 抗锯齿 / 画质提升 / 帧率上限 / 档位）与帧率档一个都不写进环境，
            //   交宿主按「逐款缺省 → 定义表缺省」定（runtime/src/gdefaults.c s2a_game_defaults_apply 未设才写）；选过的（含选回全局缺省值）照写。
            //   期望手写；用改前的 settings.m 跑，前一项不通过（原先没选过也写 1 / None / Bilinear / 0 / 0）
            NSString *suite = [@"local.s2arm.settings-unchosen." stringByAppendingString:NSUUID.UUID.UUIDString];
            NSUserDefaults *u = [[NSUserDefaults alloc] initWithSuiteName:suite];
            clear_environment(); unsetenv("S2A_FPS_PICK");
            s2a_ios_apply_graphics_settings(u);
            const char *names[] = {"S2A_RES_SCALE", "S2A_ANTI_ALIASING", "S2A_SCALING_FILTER", "S2A_FPS", "S2A_DOCKED", "S2A_FPS_PICK"};
            int none = 1; for (size_t i = 0; i < 6; i++) if (getenv(names[i])) { none = 0; fprintf(stderr, "  没选过却写了 %s=%s\n", names[i], getenv(names[i])); }
            check(none, @"没选过：画面五项与帧率档一个都不写进环境");
            [u setObject:@"1" forKey:@"S2AResolutionScale"]; [u setObject:@"Bilinear" forKey:@"S2AScalingFilter"]; [u setBool:NO forKey:@"S2ADockedMode"]; [u setInteger:0 forKey:@"S2AFpsPick"];
            clear_environment(); unsetenv("S2A_FPS_PICK");
            s2a_ios_apply_graphics_settings(u);
            check(getenv("S2A_RES_SCALE") && !strcmp(getenv("S2A_RES_SCALE"), "1") && getenv("S2A_SCALING_FILTER") && !strcmp(getenv("S2A_SCALING_FILTER"), "Bilinear")
                  && getenv("S2A_DOCKED") && !strcmp(getenv("S2A_DOCKED"), "0") && getenv("S2A_FPS_PICK") && !strcmp(getenv("S2A_FPS_PICK"), "0") && !getenv("S2A_FPS"),
                  @"选回全局缺省值也照写（1× / 标准 / 掌机 / 自动），没选的帧率上限仍不写");
            clear_environment(); unsetenv("S2A_FPS_PICK");
            [[NSUserDefaults standardUserDefaults] removePersistentDomainForName:suite];
        }

        // 开发浮层开关：缺省关 = 不设 S2A_HUD；打开 = S2A_HUD=1；启动环境显式给的优先
        {
            clear_environment(); unsetenv("S2A_HUD"); [a removeObjectForKey:@"S2ADevHUD"];
            NSDictionary *hud = nil; for (NSDictionary *spec in plist[@"PreferenceSpecifiers"]) if ([spec[@"Key"] isEqual:@"S2ADevHUD"]) hud = spec;
            check(hud == nil, @"开发浮层开关不在系统设置页（11-14 起只在 App 内设置的「诊断」组；系统设置只留 App 打不开时要用的）");
            s2a_ios_apply_graphics_settings(a); check(getenv("S2A_HUD") == NULL, @"开发浮层开关关着：不设 S2A_HUD");
            [a setBool:YES forKey:@"S2ADevHUD"]; clear_environment();
            s2a_ios_apply_graphics_settings(a); check(getenv("S2A_HUD") && !strcmp(getenv("S2A_HUD"), "1"), @"开发浮层开关打开：S2A_HUD=1");
            setenv("S2A_HUD", "0", 1); clear_environment();
            s2a_ios_apply_graphics_settings(a); check(!strcmp(getenv("S2A_HUD"), "0"), @"显式 S2A_HUD=0 优先于开关");
            unsetenv("S2A_HUD"); [a removeObjectForKey:@"S2ADevHUD"];
        }

        // 输出设备类型 + 两个虚拟环绕开关（#189 后续，5.1 虚拟环绕第二片）：按游戏存的 S2AAudioDevice / S2AAudioVsSpeakers /
        //   S2AAudioVsHeadphones（游戏库每款设置页经 ios/game_options.m 写）→ S2A_AUDIO_*（compat/tree 的 Apple 后端读）。
        //   没选过不设（= auto 按设备真实声道判，5.1 直通缺省不变）；开关只转拨过的（开 1 / 关 0，各存各的、只在对应显式
        //   类型下生效——驱动侧判）；启动环境显式给的优先；非法值不转。起局语义按新进程走，每步先清环境
        {
            [a removeObjectForKey:@"S2AAudioDevice"]; [a removeObjectForKey:@"S2AAudioVsSpeakers"]; [a removeObjectForKey:@"S2AAudioVsHeadphones"];
            clear_environment();
            s2a_ios_apply_graphics_settings(a);
            check(getenv("S2A_AUDIO_DEVICE") == NULL && getenv("S2A_AUDIO_VS_SPEAKERS") == NULL && getenv("S2A_AUDIO_VS_HEADPHONES") == NULL,
                  @"没选过、没拨过：不设任何 S2A_AUDIO_*（= auto 按设备真实声道判，5.1 直通缺省不变）");
            [a setObject:@"builtin" forKey:@"S2AAudioDevice"];
            clear_environment();
            s2a_ios_apply_graphics_settings(a);
            check(getenv("S2A_AUDIO_DEVICE") && !strcmp(getenv("S2A_AUDIO_DEVICE"), "builtin"), @"选了内置扬声器：S2A_AUDIO_DEVICE=builtin");
            [a setObject:@"bogus" forKey:@"S2AAudioDevice"];
            clear_environment();
            s2a_ios_apply_graphics_settings(a);
            check(getenv("S2A_AUDIO_DEVICE") == NULL, @"非法值不转（游戏库侧已拒收，这里再拦一道）");
            [a setObject:@"headphones" forKey:@"S2AAudioDevice"];
            clear_environment();
            s2a_ios_apply_graphics_settings(a);
            check(getenv("S2A_AUDIO_DEVICE") && !strcmp(getenv("S2A_AUDIO_DEVICE"), "headphones"), @"选了耳机：S2A_AUDIO_DEVICE=headphones");
            setenv("S2A_AUDIO_DEVICE", "external", 1);
            s2a_ios_apply_graphics_settings(a);
            check(!strcmp(getenv("S2A_AUDIO_DEVICE"), "external"), @"启动环境显式给的优先于按游戏存的值");
            [a setBool:YES forKey:@"S2AAudioVsSpeakers"]; [a setBool:NO forKey:@"S2AAudioVsHeadphones"];
            clear_environment();
            s2a_ios_apply_graphics_settings(a);
            check(getenv("S2A_AUDIO_VS_SPEAKERS") && !strcmp(getenv("S2A_AUDIO_VS_SPEAKERS"), "1") &&
                  getenv("S2A_AUDIO_VS_HEADPHONES") && !strcmp(getenv("S2A_AUDIO_VS_HEADPHONES"), "0"),
                  @"拨过的开关照拨的值转（开 1 / 关 0，各存各的）");
            setenv("S2A_AUDIO_VS_HEADPHONES", "1", 1);
            s2a_ios_apply_graphics_settings(a);
            check(!strcmp(getenv("S2A_AUDIO_VS_HEADPHONES"), "1"), @"显式 S2A_AUDIO_VS_HEADPHONES=1 优先于按游戏存的值");
            [a removeObjectForKey:@"S2AAudioDevice"]; [a removeObjectForKey:@"S2AAudioVsSpeakers"]; [a removeObjectForKey:@"S2AAudioVsHeadphones"];
        }

        // 缺口扫描族 2：设置页「完成」时掌机 / 主机运行中直接切（返回要切的值，交 s2a_console_mode_set），不算重启项；别的画面设置变了照旧要重启
        {
            BOOL restart = YES;
            NSInteger d = s2a_ios_settings_docked_change(@{@"S2ADockedMode": @NO, @"S2AWidescreen": @YES}, @{@"S2ADockedMode": @YES, @"S2AWidescreen": @YES}, &restart);
            check(d == 1 && !restart, @"只切主机：运行中切成 1、不提示重启");
            d = s2a_ios_settings_docked_change(@{@"S2ADockedMode": @YES}, @{@"S2ADockedMode": @NO}, &restart);
            check(d == 0 && !restart, @"只切掌机：运行中切成 0、不提示重启");
            d = s2a_ios_settings_docked_change(@{@"S2ADockedMode": @NO, @"S2AWidescreen": @YES}, @{@"S2ADockedMode": @NO, @"S2AWidescreen": @NO}, &restart);
            check(d == -1 && restart, @"底座没变、宽屏变了：不切、提示重启");
            d = s2a_ios_settings_docked_change(@{@"S2ADockedMode": @NO, @"S2AFps60": @YES}, @{@"S2ADockedMode": @YES, @"S2AFps60": @NO}, &restart);
            check(d == 1 && restart, @"底座和 60 帧都变：切成 1、仍提示重启");
            NSDictionary *before = s2a_ios_graphics_snapshot(a);
            [a setBool:![a boolForKey:@"S2ADockedMode"] forKey:@"S2ADockedMode"];
            d = s2a_ios_settings_docked_change(before, s2a_ios_graphics_snapshot(a), &restart);
            check(d == ([a boolForKey:@"S2ADockedMode"] ? 1 : 0) && !restart, @"真实快照：设置页翻底座开关后判出要切的值");
            [a removeObjectForKey:@"S2ADockedMode"];
        }

        // Metal 直接读取官方 UserDefaults 键；与 S2Arm 浮层偏好独立。
        {
            NSString *key = @"MetalHUDForceEnabled";
            NSDictionary *metal = nil;
            for (NSDictionary *spec in plist[@"PreferenceSpecifiers"])
                if ([spec[@"Key"] isEqual:key]) metal = spec;
            check(metal == nil && ![a objectForKey:key], @"Metal HUD 不在系统设置页（11-14 起只在 App 内「诊断」组），没设过 = 缺省关");
            [a setBool:YES forKey:key];
            check([a synchronize], @"Metal HUD 偏好写入成功");
            NSUserDefaults *reopened = [[NSUserDefaults alloc] initWithSuiteName:suiteA];
            check([reopened boolForKey:key] && ![reopened boolForKey:@"S2ADevHUD"], @"重开后 Metal HUD 保存值与 S2Arm 浮层独立");
            check(![b boolForKey:key], @"另一 App 不继承 Metal HUD 偏好");
            // 审计 P2-21：开关要真的变成 MTL_HUD_ENABLED（关着不设、开着设 1、启动环境显式给的优先）
            unsetenv("MTL_HUD_ENABLED"); [a setBool:NO forKey:key];
            s2a_ios_apply_graphics_settings(a); check(getenv("MTL_HUD_ENABLED") == NULL, @"Metal HUD 开关关着：不设 MTL_HUD_ENABLED");
            [a setBool:YES forKey:key];
            s2a_ios_apply_graphics_settings(a); check(getenv("MTL_HUD_ENABLED") && !strcmp(getenv("MTL_HUD_ENABLED"), "1"), @"Metal HUD 开关打开：MTL_HUD_ENABLED=1");
            setenv("MTL_HUD_ENABLED", "0", 1);
            s2a_ios_apply_graphics_settings(a); check(!strcmp(getenv("MTL_HUD_ENABLED"), "0"), @"显式 MTL_HUD_ENABLED=0 优先于开关");
            unsetenv("MTL_HUD_ENABLED");
            [a removeObjectForKey:key];
        }

        // 关于本包（#377 F09）：Info.plist → 设置页只读文本；缺字段 / 非 direct（旧的通用包）不许猜成「直连」
        {
            NSDictionary *cases = @{
                @"直连成功": @{@"S2AGraphicsMode": @"direct", @"S2ADirectLibVersion": @"b-0a7dae3c1e7b",
                              @"S2APackTime": @"2026-10-25T15:40:00Z", @"S2ABuildID": @"abc123"},
                @"旧通用包": @{@"S2AGraphicsMode": @"generic", @"S2AGraphicsModeReason": @"推导配置失败：没有可用配置档",
                                @"S2APackTime": @"2026-10-25T15:41:00Z"},
                @"缺字段": @{},
            };
            for (NSString *name in cases) {
                NSUserDefaults *suite = [[NSUserDefaults alloc] initWithSuiteName:[suiteA stringByAppendingString:name]];
                s2a_ios_publish_bundle_info(cases[name], suite);
                NSString *mode = [suite objectForKey:@"S2AGraphicsModeText"];
                if ([name isEqual:@"直连成功"]) {
                    check([mode isEqual:[NSBundle.mainBundle localizedStringForKey:@"about.mode.direct" value:nil table:@"S2ArmHost"]], @"直连局显示当前语言的直连说明");
                    check([[suite objectForKey:@"S2ADirectLibVersionText"] isEqual:@"b-0a7dae3c1e7b"], @"直连库版本照原样显示");
                    check([[suite objectForKey:@"S2ABuildIDText"] isEqual:@"abc123"], @"包号照原样显示");
                } else {
                    check([mode isEqual:[NSBundle.mainBundle localizedStringForKey:@"about.mode.unrecorded" value:nil table:@"S2ArmHost"]], [name stringByAppendingString:@"：画面模式不是 direct 时显示未知，不许当直连"]);
                    check([[suite objectForKey:@"S2ADirectLibVersionText"] isEqual:[NSBundle.mainBundle localizedStringForKey:@"about.directLib.none" value:nil table:@"S2ArmHost"]], [name stringByAppendingString:@"：缺直连库版本时说明这一包没带"]);
                }
                check([[suite objectForKey:@"S2APackTimeText"] length] > 0, [name stringByAppendingString:@" 出包时间总有值（缺则未知）"]);
            }
            NSUInteger aboutRows = 0;
            for (NSDictionary *spec in plist[@"PreferenceSpecifiers"])
                if ([spec[@"Type"] isEqual:@"PSTitleValueSpecifier"] && [spec[@"Key"] hasSuffix:@"Text"]) aboutRows++;
            check(aboutRows == 4, @"设置页有四个只读行（画面模式 / 直连库版本 / 出包时间 / 包号）");
        }

        // 包内能力清单接线（10-28 全能力出包）：起局时清单从 App 包顶层读（模块此刻还没装载，不能按模块目录取）。
        //   命令行程序的 NSBundle.mainBundle 是可执行文件所在目录：在那里放一份 widen 1 / fps60 1 的清单，走真实入口。
        //   ⓐ 用户没动过设置 → 清单生效：S2A_WIDEN_CAPS=1、S2A_FPS60=1；判定局专用的 S2A_WIDEN_VERIFIED 不碰
        //   ⓑ 用户在设置里关了 60 帧与宽屏（审计 #854 F-caps-beats-settings）→ 设置赢：S2A_FPS60=0、S2A_WIDESCREEN=0（widen.c 设置关先于清单判）
        {
            NSString *caps = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"s2a_caps.tsv"];
            check([@"widen\t1\t# 单测\nfps60\t1\t# 默认开：来源 社区帧率补丁，逻辑速度同局 A/B 绿（ρ 1.00、q 1.00，2026-11-20）\n" writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil], @"能力清单写进包目录");   // 11-11：原因是速度已验证的来源（11-14 起我方帧率表不算，用社区帧率补丁），清单才替玩家开
            NSUserDefaults *std = NSUserDefaults.standardUserDefaults;
            for (int k = 0; k < 2; k++) {
                [std removeObjectForKey:@"S2AFps60"]; [std removeObjectForKey:@"S2AWidescreen"];
                if (k) { [std setBool:NO forKey:@"S2AFps60"]; [std setBool:NO forKey:@"S2AWidescreen"]; }
                clear_environment(); unsetenv("S2A_WIDEN_VERIFIED"); unsetenv("S2A_WIDEN_CAPS");
                s2a_ios_load_graphics_settings();
                const char *w = getenv("S2A_WIDEN_CAPS"), *f = getenv("S2A_FPS60"), *ws = getenv("S2A_WIDESCREEN"), *v = getenv("S2A_WIDEN_VERIFIED");
                NSString *(^val)(const char *) = ^(const char *e) { return e ? @(e) : @"未设"; };
                NSString *got = [NSString stringWithFormat:@"S2A_WIDEN_CAPS=%@ S2A_FPS60=%@ S2A_WIDESCREEN=%@ S2A_WIDEN_VERIFIED=%@", val(w), val(f), val(ws), val(v)];
                NSString *want = k ? @"S2A_WIDEN_CAPS=1 S2A_FPS60=0 S2A_WIDESCREEN=0 S2A_WIDEN_VERIFIED=未设" : @"S2A_WIDEN_CAPS=1 S2A_FPS60=1 S2A_WIDESCREEN=未设 S2A_WIDEN_VERIFIED=未设";
                check([got isEqual:want], [NSString stringWithFormat:@"起局入口%@：期望 %@ → 真结果 %@", k ? @"（设置关了 60 帧与宽屏）" : @"（没动过设置）", want, got]);
            }
            [std removeObjectForKey:@"S2AFps60"]; [std removeObjectForKey:@"S2AWidescreen"];
            [NSFileManager.defaultManager removeItemAtPath:caps error:nil]; unsetenv("S2A_WIDEN_CAPS"); clear_environment();
        }

        // 60 帧强信号关的款（11-02 维护者定：设置里玩家可手动开；全引擎默认开后清单 fps60 0 只剩强信号）：清单 fps60 0，期望手写——
        //   ⓒ 玩家没动过 → 清单生效 S2A_FPS60=0、不是放开来源；ⓓ 设置页手动开（S2AFps60Manual）→ S2A_FPS60=1、是放开来源（图形层读时判），不写 DM_PRESENT_INTERVAL（审计 P1-80）；
        //   ⓔ 只存着老的 S2AFps60 = YES（关过又开过，没看过提示）→ 不算手动开，仍 0
        //   11-14 撤我方 60 帧（caps.c s2a_caps_own 缺省 0）：ⓓ 手动开也不再是放开来源——没有社区帧率补丁的款我方不放开出图间隔（设置页也不出这一行）
        {
            NSString *caps = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"s2a_caps.tsv"];
            check([@"fps60\t0\t# 强信号：静态无来源\n" writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil], @"未验证清单写进包目录");
            check(s2a_ios_caps_value("fps60") == 0, @"读到清单 fps60 0");
            NSUserDefaults *std = NSUserDefaults.standardUserDefaults;
            NSString *names[] = {@"没动过", @"手动开", @"只存着老的 S2AFps60=YES"}, *wants[] = {@"S2A_FPS60=未设 间隔=未设 来源=0", @"S2A_FPS60=1 间隔=未设 来源=0", @"S2A_FPS60=未设 间隔=未设 来源=0"};   // 11-11：清单不再写 S2A_FPS60（没设 = 原帧率）
            for (int k = 0; k < 3; k++) {
                [std removeObjectForKey:@"S2AFps60"]; [std removeObjectForKey:@"S2AFps60Manual"];
                if (k == 1) { [std setBool:YES forKey:@"S2AFps60Manual"]; [std setBool:YES forKey:@"S2AFps60"]; }
                if (k == 2) [std setBool:YES forKey:@"S2AFps60"];
                clear_environment(); unsetenv("DM_PRESENT_INTERVAL");
                s2a_ios_load_graphics_settings();
                const char *f = getenv("S2A_FPS60"), *i = getenv("DM_PRESENT_INTERVAL");
                NSString *got = [NSString stringWithFormat:@"S2A_FPS60=%@ 间隔=%@ 来源=%d", f ? @(f) : @"未设", i ? @(i) : @"未设", s2a_fps60_display_source()];
                check([got isEqual:wants[k]], [NSString stringWithFormat:@"60 帧强信号关的款（%@）：期望 %@ → 真结果 %@", names[k], wants[k], got]);
            }
            [std removeObjectForKey:@"S2AFps60"]; [std removeObjectForKey:@"S2AFps60Manual"];
            [NSFileManager.defaultManager removeItemAtPath:caps error:nil]; clear_environment(); unsetenv("DM_PRESENT_INTERVAL");
            check(s2a_ios_caps_value("fps60") == -1, @"没有清单读到 -1");
        }
        // 60 帧开关如实显示（11-13：清单写 1 但来源没验证速度时，开关原先缺省显示开、起局却按原帧率，玩家以为开了）。期望按 settings.m 口径手写：
        //   ① 清单原因「社区帧率补丁 + 逻辑速度同局 A/B 绿」、没选过 → 显示开（11-23 #2120 起：只写补丁的老清单不再默认开，caps.c s2a_caps_fps60_verified）；①b 原因「引擎通用」、没选过 → 显示关；② 原因「fps.tsv」（速度已验证）、没选过 → 显示开；
        //   ③ 社区来源、玩家拨开（s2a_ios_set_fps60）→ 显示开、起局 S2A_FPS60=1；④ 再拨关 → 显示关、起局 S2A_FPS60=0
        {
            NSString *caps = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"s2a_caps.tsv"];
            NSUserDefaults *std = NSUserDefaults.standardUserDefaults;
            NSString *(^val)(void) = ^{ const char *e = getenv("S2A_FPS60"); return e ? @(e) : @"未设"; };
            [@"fps60\t1\t# 默认开：来源 社区帧率补丁，逻辑速度同局 A/B 绿（ρ 1.00、q 1.00，2026-11-20）\n" writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil];
            [std removeObjectForKey:@"S2AFps60"]; [std removeObjectForKey:@"S2AFps60Manual"];
            check(s2a_ios_fps60_on(), @"60 帧显示①社区帧率补丁 + 同局 A/B 绿没选过（11-23 #2120：A/B 绿才默认开）：期望开");
            [@"fps60\t1\t# 默认开：来源 引擎通用第一层（Unity / UE4 放开交换间隔）\n" writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil];
            check(!s2a_ios_fps60_on(), @"60 帧显示①b 引擎通用来源没选过（速度没验证）：期望关");
            [@"fps60\t1\t# 默认开：来源 社区帧率补丁\n" writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil];
            check(!s2a_ios_fps60_on(), @"60 帧显示①c 只写「社区帧率补丁」的老清单没选过（11-23 #2120：只字节命中不算速度验过）：期望关");
            [@"fps60\t1\t# 默认开：来源 社区帧率补丁，逻辑速度同局 A/B 绿（ρ 1.00、q 1.00，2026-11-20）\n" writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil];
            check(s2a_ios_fps60_on(), @"60 帧显示②速度已验证来源没选过：期望开");
            [@"fps60\t1\t# 默认开：来源 社区帧率补丁，逻辑速度同局 A/B 绿（ρ 1.00、q 1.00，2026-11-20）\n" writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil];
            s2a_ios_set_fps60(YES); clear_environment(); s2a_ios_load_graphics_settings();
            check(s2a_ios_fps60_on() && [val() isEqual:@"1"], [@"60 帧显示③玩家拨开：期望 显示开、S2A_FPS60=1 → 真结果 " stringByAppendingString:val()]);
            s2a_ios_set_fps60(NO); clear_environment(); s2a_ios_load_graphics_settings();
            check(!s2a_ios_fps60_on() && [val() isEqual:@"0"], [@"60 帧显示④再拨关：期望 显示关、S2A_FPS60=0 → 真结果 " stringByAppendingString:val()]);
            [std removeObjectForKey:@"S2AFps60"]; [std removeObjectForKey:@"S2AFps60Manual"];
            [NSFileManager.defaultManager removeItemAtPath:caps error:nil]; clear_environment();
        }
        // 审计 P1-80：清单 fps60_display 1 只记来源、不写进程环境（原先 setenv DM_PRESENT_INTERVAL=display 压过 60 帧开关，关了再进程内重启照样 60）
        {
            NSString *caps = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"s2a_caps.tsv"];
            check([@"fps60\t1\t# 单测\nfps60_display\t1\t# 单测\n" writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil], @"fps60_display 清单写进包目录");
            NSUserDefaults *std = NSUserDefaults.standardUserDefaults; [std removeObjectForKey:@"S2AFps60"]; [std removeObjectForKey:@"S2AFps60Manual"];
            clear_environment(); unsetenv("DM_PRESENT_INTERVAL");
            s2a_ios_load_graphics_settings();
            const char *i = getenv("DM_PRESENT_INTERVAL");
            NSString *got = [NSString stringWithFormat:@"间隔=%@ 来源=%d", i ? @(i) : @"未设", s2a_fps60_display_source()];
            check([got isEqual:@"间隔=未设 来源=0"], [NSString stringWithFormat:@"清单 fps60_display 1（11-11 起不算放开来源，玩家开才放开）：期望 间隔=未设 来源=0 → 真结果 %@", got]);
            [NSFileManager.defaultManager removeItemAtPath:caps error:nil]; clear_environment();
        }

        // 审计 P1-80：立刻重启（s2a_ios_reload_graphics_settings，真实入口）要撤掉清单自己写的 S2A_FPS60。清单 fps60 1，期望手写：
        //   起局没动过设置 → 1；设置里关 60 帧后立刻重启 → 0；再打开（删掉 S2AFps60）后立刻重启 → 1；别的模块改写成别的值后重启 → 保留那个值
        //   旧实现第 2 项红（重读只撤设置页登记的名字，清单写的 1 留着，设置那条「未设才写」写不进）
        {
            NSString *caps = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"s2a_caps.tsv"];
            check([@"fps60\t1\t# 默认开：来源 社区帧率补丁，逻辑速度同局 A/B 绿（ρ 1.00、q 1.00，2026-11-20）\n" writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil], @"fps60 1 清单写进包目录");   // 11-11：验证过的来源清单才写 1，立刻重启才有东西可撤
            NSUserDefaults *std = NSUserDefaults.standardUserDefaults; [std removeObjectForKey:@"S2AFps60"]; [std removeObjectForKey:@"S2AFps60Manual"];
            // 先清空设置页的登记表（进程级，前面 ⓓ 登记过 S2A_FPS60=1）：否则旧实现②会因为登记表里恰好是 1 被撤掉而碰巧过
            NSString *empty = [@"local.s2arm.settings-p180." stringByAppendingString:NSUUID.UUID.UUIDString];
            s2a_ios_reapply_graphics_settings([[NSUserDefaults alloc] initWithSuiteName:empty]); [[NSUserDefaults new] removePersistentDomainForName:empty];
            clear_environment(); unsetenv("DM_PRESENT_INTERVAL");
            NSString *(^val)(void) = ^{ const char *e = getenv("S2A_FPS60"); return e ? @(e) : @"未设"; };
            s2a_ios_load_graphics_settings();
            check([val() isEqual:@"1"], [@"立刻重启①起局没动过设置：期望 1 → 真结果 " stringByAppendingString:val()]);
            [std setBool:NO forKey:@"S2AFps60"];
            check(s2a_ios_reload_graphics_settings() == 0, @"立刻重启②重读成功");
            check([val() isEqual:@"0"], [@"立刻重启②设置里关 60 帧：期望 0 → 真结果 " stringByAppendingString:val()]);
            [std removeObjectForKey:@"S2AFps60"];
            check(s2a_ios_reload_graphics_settings() == 0, @"立刻重启③重读成功");
            check([val() isEqual:@"1"], [@"立刻重启③再打开：期望 1 → 真结果 " stringByAppendingString:val()]);
            setenv("S2A_FPS60", "7", 1);
            check(s2a_ios_reload_graphics_settings() == 0, @"立刻重启④重读成功");
            check([val() isEqual:@"7"], [@"立刻重启④别的模块改写过的值保留：期望 7 → 真结果 " stringByAppendingString:val()]);
            [std removeObjectForKey:@"S2AFps60"];
            [NSFileManager.defaultManager removeItemAtPath:caps error:nil]; clear_environment(); unsetenv("DM_PRESENT_INTERVAL");
        }

        // 审计 P1-9：渲染倍率每次现读。进程内重启重写 S2A_RES_SCALE 后，下一次读到新值（旧实现：函数内静态缓存，一直是第一次读到的 2）
        clear_environment();
        setenv("S2A_RES_SCALE", "2", 1); check(s2a_ios_res_scale(a) == 2.0f, @"渲染倍率：环境变量 2");
        setenv("S2A_RES_SCALE", "1", 1); check(s2a_ios_res_scale(a) == 1.0f, @"渲染倍率：进程内重启改成 1 后读到 1");
        setenv("S2A_RES_SCALE", "9", 1); [a setObject:@"0.75" forKey:@"S2AResolutionScale"]; check(s2a_ios_res_scale(a) == 0.75f, @"渲染倍率：环境变量越界退回设置值 0.75");
        unsetenv("S2A_RES_SCALE"); [a setObject:@"7" forKey:@"S2AResolutionScale"]; check(s2a_ios_res_scale(a) == 1.0f, @"渲染倍率：都越界退回 1");
        [a removeObjectForKey:@"S2AResolutionScale"];

        // 诊断局（#438）：开关开着 → 设定好的四个变量（帧号 3600 / 7200，读数写本款文档根 diagrun/），开关当场关掉，第二次起局不再开；
        //   启动环境显式给的优先。期望值按规格手写
        {   const char *dv[] = {"DM_NVN_PASSDUMP", "DM_NVN_TEXDUMP", "DM_NVN_TEXSNAP", "DM_NVN_SHOT"};
            for (int i = 0; i < 4; i++) unsetenv(dv[i]);
            NSString *docs = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
            NSString *dir = [docs stringByAppendingPathComponent:@"diagrun"];
            [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
            [@"old" writeToFile:[dir stringByAppendingPathComponent:@"shot_1.png"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
            setenv("S2A_DOCS", docs.fileSystemRepresentation, 1);
            s2a_ios_apply_diag_run(a);
            check(getenv("DM_NVN_PASSDUMP") == NULL, @"诊断局：开关没开不设探针");
            [a setBool:YES forKey:@"S2ADiagRunNext"]; setenv("DM_NVN_TEXSNAP", "5", 1);
            s2a_ios_apply_diag_run(a);
            NSString *want_td = [NSString stringWithFormat:@"3600,7200:%@/td_%%d.png", dir], *want_shot = [NSString stringWithFormat:@"3600,7200:%@/shot_%%d.png", dir];
            check(getenv("DM_NVN_PASSDUMP") && !strcmp(getenv("DM_NVN_PASSDUMP"), "3600-3601"), @"诊断局：逐通道记录 3600-3601");
            check(getenv("DM_NVN_TEXDUMP") && [@(getenv("DM_NVN_TEXDUMP")) isEqual:want_td], @"诊断局：颜色目标 3600,7200 写 diagrun/td_%d.png");
            check(getenv("DM_NVN_SHOT") && [@(getenv("DM_NVN_SHOT")) isEqual:want_shot], @"诊断局：出图 3600,7200 写 diagrun/shot_%d.png");
            check(getenv("DM_NVN_TEXSNAP") && !strcmp(getenv("DM_NVN_TEXSNAP"), "5"), @"诊断局：启动环境显式给的优先");
            check(![a boolForKey:@"S2ADiagRunNext"], @"诊断局：开关用一次就关（只管这一局）");
            check(![NSFileManager.defaultManager fileExistsAtPath:[dir stringByAppendingPathComponent:@"shot_1.png"]] && [NSFileManager.defaultManager fileExistsAtPath:dir],
                  @"诊断局：上一次的图清掉、diagrun 目录在");
            for (int i = 0; i < 4; i++) unsetenv(dv[i]);
            s2a_ios_apply_diag_run(a);
            check(getenv("DM_NVN_PASSDUMP") == NULL, @"诊断局：第二次起局不再开");
            unsetenv("S2A_DOCS"); [NSFileManager.defaultManager removeItemAtPath:docs error:nil];
        }
        // 本地玩家（#623）：游戏库写的玩家表（shell LocalPlayers.swift 的格式）→ 起局环境与这个玩家的存档位置，走真实入口 s2a_ios_load_graphics_settings。期望手写：
        //   ⓐ 没建过玩家 → 不给玩家、SaveData（旧行为）；ⓑ 当前是第一个玩家 → first、SaveData、没改过名不给名字；ⓒ 当前是 Hong → 她的用户号、SaveData-Hong、名字；
        //   ⓓ 当前 uid 不在表里 → 第一个玩家；ⓔ 文件夹名想跳出本款文档根（../x）→ 按用户号起名；ⓕ 启动环境显式给的玩家优先
        {   NSUserDefaults *std = NSUserDefaults.standardUserDefaults;
            NSString *docs = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
            setenv("S2A_DOCS", docs.fileSystemRepresentation, 1);
            NSString *hong = @"d7a43a96495d0a594e615dd88587b6bf";
            NSArray *table = @[@{@"uid": @"", @"name": @"", @"folder": @"SaveData"}, @{@"uid": hong, @"name": @"Hong", @"folder": @"SaveData-Hong"}];
            NSArray *escape = @[@{@"uid": @"", @"name": @"Ming", @"folder": @"SaveData"}, @{@"uid": hong, @"name": @"Hong", @"folder": @"../x"}];
            struct { NSString *what; NSArray *list; NSString *current; const char *preset; NSString *want; } cases[] = {
                {@"ⓐ 没建过玩家", nil, nil, NULL, @"玩家=未设 名字=未设 存档位置=SaveData"},
                {@"ⓑ 第一个玩家", table, @"", NULL, @"玩家=first 名字=未设 存档位置=SaveData"},
                {@"ⓒ 第二个玩家", table, hong, NULL, [NSString stringWithFormat:@"玩家=%@ 名字=Hong 存档位置=SaveData-Hong", hong]},
                {@"ⓓ 当前不在表里", table, @"ffffffffffffffffffffffffffffffff", NULL, @"玩家=first 名字=未设 存档位置=SaveData"},
                {@"ⓔ 文件夹名跳出文档根", escape, hong, NULL, [NSString stringWithFormat:@"玩家=%@ 名字=Hong 存档位置=SaveData-%@", hong, hong]},
                {@"ⓔ' 改过名的第一个玩家", escape, @"", NULL, @"玩家=first 名字=Ming 存档位置=SaveData"},
                {@"ⓕ 启动环境显式给的优先（整个不套游戏库的）", table, hong, "first", @"玩家=first 名字=未设 存档位置=SaveData"},
            };
            for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
                unsetenv("S2A_SAVE_FOLDER"); unsetenv("S2A_PLAYER_USER"); unsetenv("S2A_PLAYER_NAME");
                if (cases[k].preset) setenv("S2A_PLAYER_USER", cases[k].preset, 1);
                if (cases[k].list) [std setObject:cases[k].list forKey:@"S2ALocalPlayers"]; else [std removeObjectForKey:@"S2ALocalPlayers"];
                if (cases[k].current) [std setObject:cases[k].current forKey:@"S2ALocalPlayer"]; else [std removeObjectForKey:@"S2ALocalPlayer"];
                s2a_ios_load_graphics_settings();
                const char *u = getenv("S2A_PLAYER_USER"), *n = getenv("S2A_PLAYER_NAME"), *f = getenv("S2A_SAVE_FOLDER");
                NSString *folder = f ? @(f) : @"未设";
                if ([folder hasPrefix:[docs stringByAppendingString:@"/"]]) folder = [folder substringFromIndex:docs.length + 1];
                NSString *got = [NSString stringWithFormat:@"玩家=%@ 名字=%@ 存档位置=%@", u ? @(u) : @"未设", n ? @(n) : @"未设", folder];
                check([got isEqual:cases[k].want], [NSString stringWithFormat:@"本地玩家%@：期望 %@ → 真结果 %@", cases[k].what, cases[k].want, got]);
            }
            [std removeObjectForKey:@"S2ALocalPlayers"]; [std removeObjectForKey:@"S2ALocalPlayer"];
            unsetenv("S2A_SAVE_FOLDER"); unsetenv("S2A_PLAYER_USER"); unsetenv("S2A_PLAYER_NAME"); unsetenv("S2A_DOCS");
            clear_environment();
        }
        // 画面设置按游戏存（11-11）：多款容器选了游戏后 s2a_ios_settings_defaults 是分层的——画面键读「这款 → 所有游戏的默认（App 级）」、
        //   写只写这款；非画面键原样走 App 级；没有游戏号就是 App 级本身。一次性迁移清掉 App 级里自动写下的「宽屏关 + 问过」与原生 60 帧记号，
        //   玩家自己选的留作默认。期望按这条规则手写
        {   clear_environment(); unsetenv("S2A_LAUNCH_GAME_ID");
            NSUserDefaults *app = NSUserDefaults.standardUserDefaults;
            check(s2a_ios_settings_defaults() == app, @"按游戏：没有游戏号就是 App 级本身（单款壳行为不变）");
            NSString *gid = [@"01000000000" stringByAppendingString:[NSUUID.UUID.UUIDString substringToIndex:5]];
            NSUserDefaults *game = [[NSUserDefaults alloc] initWithSuiteName:[@"S2AGame." stringByAppendingString:gid]];
            for (NSString *k in s2a_ios_per_game_keys()) [app removeObjectForKey:k];
            [app removeObjectForKey:@"S2APerGameMigrated1111"];
            [app setBool:NO forKey:@"S2AWidescreen"]; [app setBool:YES forKey:@"S2AWidescreenAsked"];   // 某一款自动退回写下的
            [app setBool:YES forKey:@"S2AFpsNative60"];
            [app setObject:@"2" forKey:@"S2AResolutionScale"];                                          // 玩家自己选的
            [app setBool:NO forKey:@"S2AFps60"];                                                         // 玩家自己关的（没有问过记号）
            setenv("S2A_LAUNCH_GAME_ID", gid.UTF8String, 1);
            NSUserDefaults *d = s2a_ios_settings_defaults();
            s2a_ios_apply_graphics_settings(d);
            check(![app objectForKey:@"S2AWidescreen"] && ![app objectForKey:@"S2AWidescreenAsked"] && ![app objectForKey:@"S2AFpsNative60"] && [app boolForKey:@"S2APerGameMigrated1111"],
                  @"按游戏：迁移清掉 App 级里自动写下的宽屏关 + 问过、原生 60 帧记号");
            check(getenv("S2A_WIDESCREEN") == NULL, @"按游戏：自动退回的宽屏关不再串到别的游戏");
            check(getenv("S2A_RES_SCALE") && !strcmp(getenv("S2A_RES_SCALE"), "2"), @"按游戏：玩家自己选的分辨率留作所有游戏的默认");
            check(getenv("S2A_FPS60") && !strcmp(getenv("S2A_FPS60"), "0"), @"按游戏：这款没设 60 帧 → 用所有游戏的默认（关）");
            clear_environment(); [game setBool:YES forKey:@"S2AFps60"];
            s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_FPS60") && !strcmp(getenv("S2A_FPS60"), "1"), @"按游戏：这款开 60 帧压过所有游戏的默认（关）——原先压不过；新约定下明确开写 1（宿主只把 1 当开）");
            [d setBool:NO forKey:@"S2AWidescreen"];
            check([game objectForKey:@"S2AWidescreen"] && ![game boolForKey:@"S2AWidescreen"] && ![app objectForKey:@"S2AWidescreen"], @"按游戏：设置页写宽屏只写这款，App 级不变");
            [d setBool:YES forKey:@"S2ADevHUD"];
            check([app boolForKey:@"S2ADevHUD"] && ![game objectForKey:@"S2ADevHUD"], @"按游戏：非画面键（开发浮层）照旧写 App 级");
            check([[d stringForKey:@"S2AResolutionScale"] isEqual:@"2"] && [d boolForKey:@"S2AFps60"], @"按游戏：读这款有的、没有回落默认");
            for (NSString *k in s2a_ios_per_game_keys()) [app removeObjectForKey:k];
            [app removeObjectForKey:@"S2ADevHUD"]; [app removeObjectForKey:@"S2APerGameMigrated1111"];
            [game removePersistentDomainForName:[@"S2AGame." stringByAppendingString:gid]];
            unsetenv("S2A_LAUNCH_GAME_ID"); clear_environment();
        }
        // S4「SDR 转 HDR」（#625 第二阶段 PR-B；评审终稿：不联动 S2A_HDR——PQ 层载体由引擎侧层视角开关补
        //   （nvn2_hdr_layer_sw，S4 开而玩家未设 ⇒ 层按 auto 进/持 PQ），设置面只落 S2A_HDR_SDR_MAP）：
        //   按款键 S2AHdrSdrMap（s2a_ios_per_game_keys）只转玩家明确拨过的（开 1 / 关 0，没拨过不设——缺省关，字节级回现状）；
        //   读写族按款（s2a_ios_hdr_sdr_map_on_for / s2a_ios_set_hdr_sdr_map_for，游戏库每款设置页行同款）；
        //   S2A_HDR 不被本翻译设置或覆盖（玩家显式给的照旧）。期望按规则手写
        {   clear_environment(); unsetenv("S2A_LAUNCH_GAME_ID"); unsetenv("S2A_HDR"); unsetenv("S2A_HDR_SDR_MAP");
            NSUserDefaults *app = NSUserDefaults.standardUserDefaults;
            [app removeObjectForKey:@"S2AHdrSdrMap"];
            NSString *gid = [@"01000000000" stringByAppendingString:[NSUUID.UUID.UUIDString substringToIndex:5]];
            NSUserDefaults *game = [[NSUserDefaults alloc] initWithSuiteName:[@"S2AGame." stringByAppendingString:gid]];
            NSString *gid2 = [@"01000000001" stringByAppendingString:[NSUUID.UUID.UUIDString substringToIndex:5]];
            NSUserDefaults *game2 = [[NSUserDefaults alloc] initWithSuiteName:[@"S2AGame." stringByAppendingString:gid2]];
            [game removePersistentDomainForName:[@"S2AGame." stringByAppendingString:gid]];
            [game2 removePersistentDomainForName:[@"S2AGame." stringByAppendingString:gid2]];
            setenv("S2A_LAUNCH_GAME_ID", gid.UTF8String, 1);
            NSUserDefaults *d = s2a_ios_settings_defaults();
            s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_HDR_SDR_MAP") == NULL && getenv("S2A_HDR") == NULL,
                  @"S4 没拨过：不设 S2A_HDR_SDR_MAP、不碰 S2A_HDR（缺省关，字节级回现状）");
            [d setBool:YES forKey:@"S2AHdrSdrMap"];   // 按款写只写这款（游戏库每款设置页行同款）
            clear_environment(); unsetenv("S2A_HDR"); unsetenv("S2A_HDR_SDR_MAP");
            s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_HDR_SDR_MAP") && !strcmp(getenv("S2A_HDR_SDR_MAP"), "1") && getenv("S2A_HDR") == NULL,
                  @"S4 开：S2A_HDR_SDR_MAP=1，S2A_HDR 不被设置（终稿不联动——层载体由引擎层视角开关补，vi 照玩家 off 口径回答）");
            check([game boolForKey:@"S2AHdrSdrMap"] && ![app boolForKey:@"S2AHdrSdrMap"],
                  @"S4 按款写只写这款（S2AGame.<游戏号> 层，App 级不串）");
            check(s2a_ios_hdr_sdr_map_on_for(gid) && !s2a_ios_hdr_sdr_map_on_for(gid2),
                  @"S4 读写族按款：这款开、另一款没拨过（按款隔离）");
            [d setBool:NO forKey:@"S2AHdrSdrMap"];
            clear_environment(); unsetenv("S2A_HDR"); unsetenv("S2A_HDR_SDR_MAP");
            s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_HDR_SDR_MAP") && !strcmp(getenv("S2A_HDR_SDR_MAP"), "0") && getenv("S2A_HDR") == NULL,
                  @"S4 关：S2A_HDR_SDR_MAP=0、不碰 S2A_HDR");
            [d setBool:YES forKey:@"S2AHdrSdrMap"];
            clear_environment(); unsetenv("S2A_HDR_SDR_MAP"); setenv("S2A_HDR", "off", 1);
            s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_HDR") && !strcmp(getenv("S2A_HDR"), "off") &&
                  getenv("S2A_HDR_SDR_MAP") && !strcmp(getenv("S2A_HDR_SDR_MAP"), "1"),
                  @"显式 S2A_HDR=off 原样保留（翻译不碰 S2A_HDR）；这款 S4 选择照转");
            setenv("S2A_HDR", "auto", 1);
            s2a_ios_apply_graphics_settings(d);
            check(getenv("S2A_HDR") && !strcmp(getenv("S2A_HDR"), "auto") &&
                  getenv("S2A_HDR_SDR_MAP") && !strcmp(getenv("S2A_HDR_SDR_MAP"), "1"),
                  @"显式 S2A_HDR=auto 原样保留（以玩家为准）；这款 S4 选择照转");
            unsetenv("S2A_HDR");
            setenv("S2A_HDR_SDR_MAP", "1", 1); [d setBool:NO forKey:@"S2AHdrSdrMap"];
            s2a_ios_apply_graphics_settings(d);
            check(!strcmp(getenv("S2A_HDR_SDR_MAP"), "1") && getenv("S2A_HDR") == NULL,
                  @"显式启动环境 S2A_HDR_SDR_MAP=1 优先于这款的选择（关）；S2A_HDR 仍不被碰");
            unsetenv("S2A_HDR_SDR_MAP"); unsetenv("S2A_HDR");
            setenv("S2A_LAUNCH_GAME_ID", gid2.UTF8String, 1);   // 另一款：没拨过不受这款影响
            NSUserDefaults *d2 = s2a_ios_settings_defaults();
            s2a_ios_apply_graphics_settings(d2);
            check(getenv("S2A_HDR_SDR_MAP") == NULL && getenv("S2A_HDR") == NULL,
                  @"S4 按款隔离：另一款没拨过不受这款影响");
            s2a_ios_set_hdr_sdr_map_for(gid2, YES);   // 写族按款（游戏库每款设置页行同款写法）
            check(s2a_ios_hdr_sdr_map_on_for(gid2) && [game2 boolForKey:@"S2AHdrSdrMap"] && ![app boolForKey:@"S2AHdrSdrMap"],
                  @"S4 写族按款写这款（S2AGame.<另一款> 层）");
            s2a_ios_set_hdr_sdr_map(NO);   // 无款号读写族（当前款写法）：定义经本单测链进（无款号形态只有工作台编链才链得到——R3 实测定义缺失只有 ios_lab_link_test 抓到，本套件补上）
            check(!s2a_ios_hdr_sdr_map_on() && ![game2 boolForKey:@"S2AHdrSdrMap"], @"S4 无款号读写族：关当前款（S2A_LAUNCH_GAME_ID=另一款）");
            s2a_ios_set_hdr_sdr_map(YES);
            check(s2a_ios_hdr_sdr_map_on(), @"S4 无款号读写族：重新开当前款");
            [game removePersistentDomainForName:[@"S2AGame." stringByAppendingString:gid]];
            [game2 removePersistentDomainForName:[@"S2AGame." stringByAppendingString:gid2]];
            [app removeObjectForKey:@"S2AHdrSdrMap"];
            unsetenv("S2A_LAUNCH_GAME_ID"); unsetenv("S2A_HDR"); unsetenv("S2A_HDR_SDR_MAP"); clear_environment();
        }
        // 满屏（11-13 合并「宽屏」与「宽屏强制启用」；自适应满屏补丁跟开关）：期望按规则手写——
        //   没选过：清单 widen 1 / 验证名单 / 表里缺省开的 wsauto: 补丁 → 开，否则关；明确开 = 没验证过也铺满；清单原因「强信号」= 改不动
        {
            NSString *bundle = NSBundle.mainBundle.bundlePath, *gdir = [bundle stringByAppendingPathComponent:@"Games/G9"];
            [NSFileManager.defaultManager createDirectoryAtPath:gdir withIntermediateDirectories:YES attributes:nil error:nil];
            NSUserDefaults *g9 = [[NSUserDefaults alloc] initWithSuiteName:@"S2AGame.G9"]; [g9 removePersistentDomainForName:@"S2AGame.G9"];
            NSString *plain = @"widen\t0\t# 发布缺省关\n", *strong = @"widen\t0\t# 强信号：宽屏画面坏\n";
            NSString *tsv = @"编号\t模块\t位\t类别\t段名\t许可\t来源\t数据写入\t缺省开\nwsauto:fam:w\tmain\t0\tultrawide\tAuto aspect\t\tsrc\t\t1\nwsauto:fam:n\tmain\t0\tultrawide\tAuto aspect\t\tsrc\t\t1\ngfx:dof\tmain\t1\tother-gfx\tDisable DOF\t\tsrc\t\t0\n";
            BOOL on = YES; int r;
            [plain writeToFile:[gdir stringByAppendingPathComponent:@"s2a_caps.tsv"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
            r = s2a_ios_fullscreen_state(@"G9", &on); check(r == 0 && !on, @"满屏（库里的款）：清单发布缺省关、没选过 → 关、可改");
            s2a_ios_set_fullscreen(@"G9", YES); r = s2a_ios_fullscreen_state(@"G9", &on);
            check(r == 0 && on && [g9 boolForKey:@"S2AWidescreen"], @"满屏：明确开 → 开（写这款的 S2AWidescreen）");
            [strong writeToFile:[gdir stringByAppendingPathComponent:@"s2a_caps.tsv"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
            r = s2a_ios_fullscreen_state(@"G9", &on); check(r == 1 && !on, @"满屏：清单原因强信号 → 改不动、显示关");
            // #2205：清单 widen 1、包里带 widen_verified.tsv（已验证名单）、没选过 → 关：我方通用满屏缺省不开（11-15「手动打开满屏走通用方案」），
            //   起局也不设 S2A_WIDEN_VERIFIED（下面起局段 k 3），显示必须和起局一致（原先这里显示开、实际 16:9）
            [@"widen\t1\t# 默认开：widen_verified.tsv\n" writeToFile:[gdir stringByAppendingPathComponent:@"s2a_caps.tsv"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
            [@"x\n" writeToFile:[gdir stringByAppendingPathComponent:@"widen_verified.tsv"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
            [g9 removeObjectForKey:@"S2AWidescreen"];
            r = s2a_ios_fullscreen_state(@"G9", &on); check(r == 0 && !on, @"满屏：清单 widen 1 + 已验证名单、没选过 → 关（同起局，#2205）");
            [NSFileManager.defaultManager removeItemAtPath:[gdir stringByAppendingPathComponent:@"widen_verified.tsv"] error:nil];
            [plain writeToFile:[gdir stringByAppendingPathComponent:@"s2a_caps.tsv"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
            [tsv writeToFile:[gdir stringByAppendingPathComponent:@"cpatch.tsv"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
            [g9 removeObjectForKey:@"S2AWidescreen"];
            r = s2a_ios_fullscreen_state(@"G9", &on); check(r == 0 && on, @"满屏：有表里缺省开的自适应满屏补丁、没选过 → 开");
            check([s2a_ios_fullscreen_plan(@"G9").selection isEqual:@"community"] &&
                  ![g9 objectForKey:S2AFullscreenModeKey] && ![g9 objectForKey:@"S2AWidescreen"],
                  @"未选过的游戏按包内能力显示社区，读设置不固化偏好");
            [g9 setObject:@"auto" forKey:S2AFullscreenModeKey];
            [g9 setBool:YES forKey:@"S2AWidescreen"];
            NSString *table = [gdir stringByAppendingPathComponent:@"cpatch.tsv"];
            [NSFileManager.defaultManager removeItemAtPath:table error:nil];
            check([s2a_ios_fullscreen_plan(@"G9").selection isEqual:@"generic"] &&
                  [[g9 stringForKey:S2AFullscreenModeKey] isEqual:@"auto"], @"已开启的旧自动记录无模板时显示通用");
            [tsv writeToFile:table atomically:YES encoding:NSUTF8StringEncoding error:nil];
            check([s2a_ios_fullscreen_plan(@"G9").selection isEqual:@"community"] &&
                  [[g9 stringForKey:S2AFullscreenModeKey] isEqual:@"auto"], @"补丁入包后旧自动记录再次匹配");
            check(s2a_ios_set_fullscreen_mode(@"G9", @"community"), @"明确选择当前匹配的社区方式");
            [NSFileManager.defaultManager removeItemAtPath:table error:nil];
            check([s2a_ios_fullscreen_plan(@"G9").selection isEqual:@"off"] &&
                  [[g9 stringForKey:S2AFullscreenModeKey] isEqual:@"community"], @"明确选社区后缺模板，显示关闭且保留社区偏好");
            [tsv writeToFile:table atomically:YES encoding:NSUTF8StringEncoding error:nil];
            [g9 removeObjectForKey:S2AFullscreenModeKey];
            s2a_ios_set_fullscreen(@"G9", NO); r = s2a_ios_fullscreen_state(@"G9", &on);
            check(!on && [s2a_ios_fullscreen_plan(@"G9").route isEqual:@"off"] &&
                  ![s2a_ios_fullscreen_plan(@"G9").patchList containsString:@"wsauto:"], @"关满屏不应用画幅补丁");
            s2a_ios_set_fullscreen(@"G9", YES);
            check([s2a_ios_fullscreen_plan(@"G9").patchID isEqual:@"wsauto:fam"], @"旧设置自动采用包内自适应补丁");
            NSArray *prefs = @[@"wsauto:fam", @"gfx:dof", @"other:test"];
            [g9 setObject:prefs forKey:S2ACPatchDefaultsKey];
            check(s2a_ios_set_fullscreen_mode(@"G9", @"generic"), @"可单独选择通用满屏");
            S2AFullscreenPlan *p9 = s2a_ios_fullscreen_plan(@"G9");
            check([p9.route isEqual:@"generic"] && [p9.patchList isEqual:@"gfx:dof,other:test"], @"通用仅过滤画幅，保留其余编号");
            check([[p9.methods valueForKey:@"value"] isEqual:@[@"off", @"generic", @"community"]], @"满屏只列关闭、通用、社区");
            check(s2a_ios_set_fullscreen_mode(@"G9", @"off") &&
                  [s2a_ios_fullscreen_plan(@"G9").route isEqual:@"off"] &&
                  [[g9 stringForKey:S2AFullscreenModeKey] isEqual:@"generic"] &&
                  [s2a_ios_fullscreen_plan(@"G9").selection isEqual:@"off"] && ![g9 boolForKey:@"S2AWidescreen"], @"关闭只清满屏启用位，不抹掉本款保存的方式");
            check(!s2a_ios_set_fullscreen_mode(@"G9", @"invalid") && ![g9 boolForKey:@"S2AWidescreen"], @"非法选项不能从关闭切到满屏");
            check(s2a_ios_set_fullscreen_mode(@"G9", @"generic") && [g9 boolForKey:@"S2AWidescreen"] &&
                  [s2a_ios_fullscreen_plan(@"G9").route isEqual:@"generic"], @"从关闭直接选回上次使用的通用方式");
            check(s2a_ios_set_fullscreen_mode(@"G9", @"off") && s2a_ios_set_fullscreen_mode(@"G9", @"auto") &&
                  [s2a_ios_fullscreen_plan(@"G9").route isEqual:@"community"], @"旧调用方仍可交回自动判断，有自适应模板走社区");
            check(s2a_ios_set_fullscreen_mode(@"G9", @"off") && s2a_ios_set_fullscreen_mode(@"G9", @"community") &&
                  [s2a_ios_fullscreen_plan(@"G9").route isEqual:@"community"], @"从关闭直接选社区");
            check(s2a_ios_set_fullscreen_mode(@"G9", @"generic"), @"按游戏切回通用");

            s2a_ios_set_fullscreen(@"G9", NO); s2a_ios_set_fullscreen(@"G9", YES);
            check([s2a_ios_fullscreen_plan(@"G9").mode isEqual:@"generic"] && [[g9 arrayForKey:S2ACPatchDefaultsKey] isEqual:prefs], @"总开关不抹掉方式与社区偏好");
            check([s2a_ios_fullscreen_plan(@"G8").mode isEqual:@"auto"] && !s2a_ios_set_fullscreen_mode(@"G8", @"community"), @"不串款，无包拒选社区");
            check(!s2a_ios_set_fullscreen_mode(@"G9", @"foo") && s2a_ios_set_fullscreen_mode(@"G9", @"community"), @"拒绝未知方式，可切回社区");
            check([s2a_ios_fullscreen_plan(@"G9").route isEqual:@"community"] && [[g9 arrayForKey:S2ACPatchDefaultsKey] isEqual:prefs], @"切回社区不破坏偏好");
            [g9 removePersistentDomainForName:@"S2AGame.G9"];
            [NSFileManager.defaultManager removeItemAtPath:[bundle stringByAppendingPathComponent:@"Games"] error:nil];

            // 起局（这款正在跑：随行目录 = 包顶层）：旧键「宽屏强制启用」开着 → 转成满屏明确开并强开（没验证过也铺满）；有自适应满屏补丁时不强开（补丁铺满、S2Arm 让开）
            NSString *caps = [bundle stringByAppendingPathComponent:@"s2a_caps.tsv"], *ctsv = [bundle stringByAppendingPathComponent:@"cpatch.tsv"];
            [plain writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil];
            setenv("S2A_LAUNCH_GAME_ID", "G9", 1);
            // 11-15 维护者「没补丁的游戏手动打开满屏就走咱们通用方案」：旧键转成满屏明确开、没有自适应满屏补丁 → 我方通用满屏（VERIFIED / WIDESCREEN 都是 1），
            //   不再看 S2A_CAPS_OWN（k 0 没设、k 2 设了，结果一样）；k 1 有自适应满屏补丁 → 补丁铺满、S2Arm 让开
            NSString *wv = [bundle stringByAppendingPathComponent:@"widen_verified.tsv"];
            for (int k = 0; k < 5; k++) {
                [g9 removePersistentDomainForName:@"S2AGame.G9"];
                if (k == 1) { [tsv writeToFile:ctsv atomically:YES encoding:NSUTF8StringEncoding error:nil]; s2a_ios_set_fullscreen(nil, YES); }
                else if (k == 3) { [@"widen\t1\t# 默认开：widen_verified.tsv\n" writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil]; [@"x\n" writeToFile:wv atomically:YES encoding:NSUTF8StringEncoding error:nil]; }
                else if (k == 4) { [plain writeToFile:caps atomically:YES encoding:NSUTF8StringEncoding error:nil]; [NSFileManager.defaultManager removeItemAtPath:wv error:nil];
                                   unsetenv("S2A_LAUNCH_GAME_ID"); [NSUserDefaults.standardUserDefaults setBool:YES forKey:@"S2AWidescreen"]; }
                else [g9 setBool:YES forKey:@"S2AWidenForce"];
                clear_environment(); unsetenv("S2A_WIDEN_VERIFIED"); unsetenv("S2A_WIDEN_CAPS");
                if (k == 2) setenv("S2A_CAPS_OWN", "1", 1); else unsetenv("S2A_CAPS_OWN");
                if (k == 2) [NSFileManager.defaultManager removeItemAtPath:ctsv error:nil];   // k 1 写的自适应满屏补丁表别留到旧口径那轮
                s2a_ios_load_graphics_settings();
                const char *v = getenv("S2A_WIDEN_VERIFIED"), *ws = getenv("S2A_WIDESCREEN"), *cpo = getenv("S2A_CPATCH_ON");
                NSString *(^val)(const char *) = ^(const char *e) { return e ? @(e) : @"未设"; };
                NSString *got = [NSString stringWithFormat:@"VERIFIED=%@ WIDESCREEN=%@ CPATCH_ON=%@", val(v), val(ws), val(cpo)];
                NSString *want = k == 1 ? @"VERIFIED=未设 WIDESCREEN=0 CPATCH_ON=wsauto:fam" : k == 3 ? @"VERIFIED=未设 WIDESCREEN=未设 CPATCH_ON=未设" : @"VERIFIED=1 WIDESCREEN=1 CPATCH_ON=未设";
                BOOL shown = NO; int sr = s2a_ios_fullscreen_state(nil, &shown);
                BOOL keys = k == 1 || k == 3 || k == 4 || ([g9 boolForKey:@"S2AWidescreen"] && ![g9 objectForKey:@"S2AWidenForce"]);
                // 显示 = 起局（#2205）：设置页读到的生效值开 ⇔ 起局设了 VERIFIED=1 或由自适应满屏补丁铺满
                BOOL same = sr == 0 && shown == ((v && !strcmp(v, "1")) || (cpo && strstr(cpo, "wsauto:")));
                check([got isEqual:want] && keys && same,
                      [NSString stringWithFormat:@"起局满屏%@：期望 %@、显示与起局一致 → 真结果 %@、显示 %@", k == 1 ? @"（有自适应满屏补丁）" : k == 2 ? @"（旧键宽屏强制启用，旧口径）" : k == 3 ? @"（清单 widen 1 + 已验证名单、没选过，#2205）" : k == 4 ? @"（单款壳 App 级明确开）" : @"（旧键宽屏强制启用，没设旧口径径不强开）", want, got, shown ? @"开" : @"关"]);
                if (k == 4) { [NSUserDefaults.standardUserDefaults removeObjectForKey:@"S2AWidescreen"]; setenv("S2A_LAUNCH_GAME_ID", "G9", 1); }
            }
            [tsv writeToFile:ctsv atomically:YES encoding:NSUTF8StringEncoding error:nil];
            [g9 setObject:@[@"gfx:dof", @"wsauto:fam", @"widescreen:auto"] forKey:S2ACPatchDefaultsKey];
            unsetenv("S2A_WIDEN_DIRECT");
            for (NSString *mode in @[@"generic", @"community", @"auto", @"off", @"generic"]) {
                BOOL off = [mode isEqual:@"off"], generic = [mode isEqual:@"generic"];
                clear_environment(); unsetenv("S2A_WIDEN_VERIFIED");
                check(s2a_ios_set_fullscreen_mode(nil, mode), @"单行按款保存画幅方式（含关闭）");
                s2a_ios_reapply_graphics_settings(s2a_ios_settings_defaults());
                const char *cp = getenv("S2A_CPATCH_ON"), *full = getenv("S2A_WIDESCREEN"), *force = getenv("S2A_WIDEN_VERIFIED");
                check(cp && !strcmp(cp, generic || off ? "gfx:dof" : "gfx:dof,wsauto:fam") &&
                      full && !strcmp(full, generic ? "1" : "0") && (generic ? force && !strcmp(force,"1") : !force),
                      [NSString stringWithFormat:@"切换 %@ 后按实际起局环境检查，不叠两种画幅", mode]);
                const char *direct = getenv("S2A_WIDEN_DIRECT");
                NSString *visible = off ? @"off" : generic ? @"generic" : @"community";
                check([s2a_ios_fullscreen_plan(nil).selection isEqual:visible], @"显示下一局实际采用的方式");
                check(!direct,
                      [NSString stringWithFormat:@"切换 %@ 后保留主线直连画布，不额外禁止窄屏高度适配", mode]);
            }
            clear_environment(); unsetenv("S2A_WIDEN_DIRECT");
            [NSFileManager.defaultManager removeItemAtPath:wv error:nil];
            [g9 removePersistentDomainForName:@"S2AGame.G9"]; unsetenv("S2A_LAUNCH_GAME_ID"); unsetenv("S2A_WIDEN_VERIFIED"); unsetenv("S2A_WIDEN_CAPS");
            [NSFileManager.defaultManager removeItemAtPath:caps error:nil]; [NSFileManager.defaultManager removeItemAtPath:ctsv error:nil];
        }
        {   // #1209：导入合成的 control.nacp（pack/ns2_dump.py synth_nacp：支持表只写美式英语、显示版本 0x3060 =「?」）不是真表 → 当不知道（空），下拉列全部；真表照读
            NSString *gd = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"t_ios_lang_%d", getpid()]];
            [NSFileManager.defaultManager createDirectoryAtPath:[gd stringByAppendingPathComponent:@"ctl"] withIntermediateDirectories:YES attributes:nil error:nil];
            NSMutableData *n = [NSMutableData dataWithLength:0x4000]; uint32_t one = 1, real = 1u | 1u << 2 | 1u << 14;   // 美英；美英 + 日 + 简中
            [n replaceBytesInRange:NSMakeRange(0x302C, 4) withBytes:&one]; ((uint8_t *)n.mutableBytes)[0x3060] = '?';
            [n writeToFile:[gd stringByAppendingPathComponent:@"ctl/control.nacp"] atomically:YES]; setenv("S2A_GAME_DATA", gd.UTF8String, 1);
            NSArray *got = s2a_ios_game_supported_languages();
            check(got.count == 0, [NSString stringWithFormat:@"合成 nacp 的支持语言：期望 空（不知道） → 真结果 %@", got]);
            ((uint8_t *)n.mutableBytes)[0x3060] = '1'; [n replaceBytesInRange:NSMakeRange(0x302C, 4) withBytes:&real];
            [n writeToFile:[gd stringByAppendingPathComponent:@"ctl/control.nacp"] atomically:YES];
            got = s2a_ios_game_supported_languages(); NSArray *want = @[@"AmericanEnglish", @"Japanese", @"SimplifiedChinese"];
            check([got isEqual:want], [NSString stringWithFormat:@"真 nacp 的支持语言：期望 %@ → 真结果 %@", want, got]);
            unsetenv("S2A_GAME_DATA"); [NSFileManager.defaultManager removeItemAtPath:gd error:nil];
        }
        { int gb = game_dir_cases(); checks += 2; failures += gb; }
        clear_environment();
        [a removePersistentDomainForName:suiteA];
        [b removePersistentDomainForName:suiteB];
        printf("%s t_ios_settings：%d 项检查，%d 项失败\n", failures ? "✗" : "✓", checks, failures);
        return failures ? 1 : 0;
    }
}
