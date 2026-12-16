// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 手机出包的界面（0.8.0；编排见 ios/onphone_pack.m）：游戏库设置「在这台 iPhone 上出包」→ s2a_shell_onphone_pack：
//   没有 prod.keys 先选密钥（拷一份进 Library/Application Support/S2Arm/keys/）→ 选原件（UIDocumentPicker 原地打开、不拷 10 GB 级的大文件，
//   存安全作用域书签供续跑；任何文件都能选，.nsp / .nsz / .xci / .xcz 之外的由解包报真原因）→ 出包页。
//   出包页：分段列表（已完成 / 当前 / 待做 / 未接入）、当前段名与段内进度条、总进度条与百分比、已用时间、内存读数，暂停 / 继续 / 取消；
//   完成后「去游戏库」（游戏库已刷新，这款可玩）；失败显示真实原因，可「重试」（从失败的段接着跑）或「放弃」。页面可以下滑收起，出包照跑，再点入口回来。
//   App 被杀后再进来：游戏库出现时有没跑完的活就弹出出包页（停着、等玩家点继续或放弃），不自动开跑。
// 前后台（每段的预期）：
//   切到后台（含锁屏）时先 beginBackgroundTask 争取时间；出包开始 / 继续时（玩家在前台点的）若系统有 BGContinuedProcessingTask（iOS 26+），
//   同时提交一个「继续处理」任务（系统在灵动岛 / 锁屏显示进度，App 在后台可以继续跑到系统收回为止；不申请 GPU 资源——要额外权限，侧载装不上）。
//   · 认游戏 / 存档身份 / 解包 / 改写 / 着色器抽取 / 程序件 / 程序包 / 签名 / 装进游戏库：只用 CPU 和存储，后台照跑；
//     只有 beginBackgroundTask 时约 30 秒，有继续处理任务时到系统收回为止。时间快到（过期回调）→ 停在下一个检查点（不丢进度），回前台自动接着跑；
//     正在调的原生库（解包 / 改写某模块）不能中途停，若系统先把 App 挂起，回前台后从挂起处接着跑；若挂起期间 App 被杀，下次从最后完成的段重跑。
//   · 着色器出库与预编：翻译与编库是编译服务的 CPU 活，同上在后台照跑（12-11 实机实测：继续处理任务下后台编了 5 分 31 秒后被系统收回，后台编译服务约 0.7 核、
//     前台约 3.6 核）；只有段末的首查预热要 GPU，那一步在后台停在检查点，回前台自动接着跑。
//   出包在跑（含正在暂停）就关自动锁屏，出包页收起也一样（锁屏 = 进后台）；出完 / 失败 / 取消 / 停着就交还（app.m 保持亮屏的第 4 位，s2a_opp_keep_awake 判）。
#import <UIKit/UIKit.h>
#if !TARGET_OS_TV   // 电视没有文件选择器，也不在电视上出包
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <BackgroundTasks/BackgroundTasks.h>
#include "onphone_pack.h"
#include "onphone_verdict.h"   // s2a_opp_test_action：测试开关 S2A_ONPHONE_ACTION 解析
#include "s2a_docs.h"          // s2a_container_docs：测试开关的相对路径按容器 Documents 算
#include "native.h"
#import "notice.h"           // s2a_notice_button / s2a_notice_accent：同宿主提示页的胶囊按钮与品牌色
#import "picker_present.h"   // s2a_present_picker
#import "s2a_l10n.h"

static NSString *work_dir(void) { return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/S2Arm/onphone_pack"]; }
static NSString *keys_path(void) { return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/S2Arm/keys/prod.keys"]; }

@interface S2AOnPhonePackVC : UIViewController
- (void)apply:(const s2a_opp_snapshot *)s;
@end
static __weak S2AOnPhonePackVC *g_page;
static s2a_opp_snapshot g_last;
static void act_resume(void);                        // 出包页「继续 / 重试」
static void act_discard(S2AOnPhonePackVC *vc);      // 出包页「放弃 / 取消」确认之后；vc 可空（测试开关、出包页没开）
static void pick_game(int keys_saved);   // keys_saved：刚存好密钥，先说一句再选游戏
static void present_picker(int keys);

// ---- 后台：beginBackgroundTask + BGContinuedProcessingTask ----
static UIBackgroundTaskIdentifier g_bgt;   // lifecycle_init 里置 UIBackgroundTaskInvalid（它不是编译期常量）
static id g_cpt;   // BGContinuedProcessingTask（iOS 26+）正在跑的那个
static void cpt_finish(BOOL ok) {
    if (@available(iOS 26.0, *)) {
        BGContinuedProcessingTask *t = g_cpt; g_cpt = nil;
        if (t) { [t setTaskCompletedWithSuccess:ok]; LOG("手机出包：继续处理任务结束（%s）", ok ? "完成" : "未完成"); }
    }
}
static void cpt_submit(void) {   // 玩家在前台点开始 / 继续时调（系统要求由用户动作发起、App 在前台）
    if (@available(iOS 26.0, *)) {
        if (g_cpt) return;
        NSString *bid = NSBundle.mainBundle.bundleIdentifier ?: @"";
        NSString *ident = [NSString stringWithFormat:@"%@.onphonepack.%@", bid, [NSUUID.UUID.UUIDString substringToIndex:8]];   // 每次新名字：同一个名字注册两次系统会杀进程
        BOOL reg = [BGTaskScheduler.sharedScheduler registerForTaskWithIdentifier:ident usingQueue:nil launchHandler:^(__kindof BGTask *task) {
            dispatch_async(dispatch_get_main_queue(), ^{
                BGContinuedProcessingTask *t = task; g_cpt = t;
                t.progress.totalUnitCount = 1000;
                t.expirationHandler = ^{ dispatch_async(dispatch_get_main_queue(), ^{
                    LOG("手机出包：继续处理任务被系统收回：停在下一个检查点"); s2a_onphone_pack_bg_expired(1); cpt_finish(NO); }); };
                LOG("手机出包：继续处理任务开始（%s）", ident.UTF8String);
                if (!s2a_onphone_pack_active()) cpt_finish(YES);   // 开始前就已经跑完 / 取消了
            });
        }];
        if (!reg) { LOG("手机出包：继续处理任务注册不了（Info.plist 的 BGTaskSchedulerPermittedIdentifiers 里没有 %s.onphonepack.*：装机工具改了包名？）；后台只有约 30 秒", bid.UTF8String); return; }
        NSString *name = g_last.name[0] ? @(g_last.name) : @(g_last.src_name);
        BGContinuedProcessingTaskRequest *rq = [[BGContinuedProcessingTaskRequest alloc] initWithIdentifier:ident
            title:[NSString stringWithFormat:S2AL(@"onphonePack.bg.title"), name] subtitle:S2AL(@"onphonePack.state.running")];
        rq.strategy = BGContinuedProcessingTaskRequestSubmissionStrategyFail;   // 排不上就不排：后台靠 beginBackgroundTask，回前台照跑
        void (^done)(NSError *) = ^(NSError *e) { if (e) LOG("手机出包：继续处理任务提交不上：%s（不影响前台出包）", e.description.UTF8String); else LOG("手机出包：继续处理任务已提交（%s）", ident.UTF8String); };
        SEL s = NSSelectorFromString(@"submitTaskRequest:completionHandler:");
        if ([BGTaskScheduler.sharedScheduler respondsToSelector:s]) ((void (*)(id, SEL, id, id))[BGTaskScheduler.sharedScheduler methodForSelector:s])(BGTaskScheduler.sharedScheduler, s, rq, done);
        else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            NSError *e = nil; [BGTaskScheduler.sharedScheduler submitTaskRequest:rq error:&e]; done(e);
#pragma clang diagnostic pop
        }
    }
}
static void cpt_progress(const s2a_opp_snapshot *s) {
    if (@available(iOS 26.0, *)) {
        BGContinuedProcessingTask *t = g_cpt; if (!t) return;
        t.progress.completedUnitCount = (int64_t)(s->total_frac * 1000);
        NSString *name = s->name[0] ? @(s->name) : @(s->src_name);
        [t updateTitle:[NSString stringWithFormat:S2AL(@"onphonePack.bg.title"), name]
              subtitle:[NSString stringWithFormat:S2AL(@"onphonePack.bg.subtitle"), s2a_onphone_pack_stage_name(s->stage), (int)(s->total_frac * 100)]];
    }
}
void s2a_ios_pack_awake(int on);   // app.m：保持亮屏的「手机出包」那一位（与游戏库解包、游戏画面各记各的，不互相关掉）
static void keep_awake(void) { s2a_ios_pack_awake(s2a_opp_keep_awake(g_last.state)); }   // 出包在跑就不自动锁屏，出包页收起也一样（锁屏 = 进后台 = 出包变慢、约 5 分钟后停）
static void on_snapshot(const s2a_opp_snapshot *s, void *ctx) {   // 主线程（编排层回调）
    (void)ctx; g_last = *s;
    [g_page apply:s];
    cpt_progress(s);
    if (s->state == S2A_OPP_DONE || s->state == S2A_OPP_FAILED || s->state == S2A_OPP_CANCELLED) cpt_finish(s->state == S2A_OPP_DONE);
    else if (s->state == S2A_OPP_PAUSED && (s->pause_why & S2A_OPP_PAUSE_USER)) cpt_finish(NO);   // 玩家暂停：交还继续处理任务（停着的任务会被系统判卡住收回），继续时再提交
    keep_awake();
}
__attribute__((constructor)) static void lifecycle_init(void) {
    g_bgt = UIBackgroundTaskInvalid;
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    [nc addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) { (void)n;
        s2a_onphone_pack_set_background(1);
        if (!s2a_onphone_pack_active() || g_bgt != UIBackgroundTaskInvalid) return;
        g_bgt = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"S2A on-phone pack" expirationHandler:^{
            if (!g_cpt) s2a_onphone_pack_bg_expired(1);   // 有继续处理任务时它管后台时间；只有这个时，时间到就停在检查点
            LOG("手机出包：后台时间到（%s）", g_cpt ? "继续处理任务还在" : "停在下一个检查点");
            [UIApplication.sharedApplication endBackgroundTask:g_bgt]; g_bgt = UIBackgroundTaskInvalid;
        }];
        { NSTimeInterval rem = UIApplication.sharedApplication.backgroundTimeRemaining;   // 系统还没把 App 当后台时读到 DBL_MAX（12-11 xbg 日志打出 300 多位的数）
          if (rem > 1e6) LOG("手机出包：进后台，后台时间系统还没给出（继续处理任务%s）", g_cpt ? "在跑" : "没有");
          else LOG("手机出包：进后台，申请到后台时间约 %.0f 秒，继续处理任务%s", rem, g_cpt ? "在跑" : "没有"); }
    }];
    [nc addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) { (void)n;
        s2a_onphone_pack_set_background(0); s2a_onphone_pack_bg_expired(0);
        if (g_bgt != UIBackgroundTaskInvalid) { [UIApplication.sharedApplication endBackgroundTask:g_bgt]; g_bgt = UIBackgroundTaskInvalid; }
    }];
    [nc addObserverForName:UIApplicationDidReceiveMemoryWarningNotification object:nil queue:nil usingBlock:^(NSNotification *n) { (void)n; s2a_onphone_pack_mem_warning(); }];
}

// ---- 出包页 ----
static UILabel *mk_label(CGFloat size, UIFontWeight w, CGFloat alpha) {
    UILabel *l = [UILabel new]; l.font = [UIFont systemFontOfSize:size weight:w]; l.textColor = [UIColor colorWithWhite:1 alpha:alpha]; l.numberOfLines = 0;
    l.adjustsFontForContentSizeCategory = YES; return l;
}
static UIProgressView *mk_bar(CGFloat h) {
    UIProgressView *b = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
    b.progressTintColor = s2a_notice_accent(); b.trackTintColor = [UIColor colorWithWhite:1 alpha:0.14];
    b.layer.cornerRadius = h / 2; b.clipsToBounds = YES; [b.heightAnchor constraintEqualToConstant:h].active = YES; return b;
}
static NSString *fmt_time(double s) { long t = (long)s; return t >= 3600 ? [NSString stringWithFormat:@"%ld:%02ld:%02ld", t / 3600, t / 60 % 60, t % 60] : [NSString stringWithFormat:@"%ld:%02ld", t / 60, t % 60]; }
static NSString *fmt_bytes(uint64_t b) { return [NSByteCountFormatter stringFromByteCount:(long long)b countStyle:NSByteCountFormatterCountStyleMemory]; }

@implementation S2AOnPhonePackVC {
    UILabel *_title, *_game, *_state, *_stageName, *_stagePct, *_total, *_elapsed, *_mem, *_msg;
    UIProgressView *_stageBar, *_totalBar;
    NSMutableArray<UIImageView *> *_rowIcon; NSMutableArray<UILabel *> *_rowName, *_rowState;
    UIStackView *_buttons; int _shownState, _shownPause;
}
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor colorWithRed:0.055 green:0.055 blue:0.063 alpha:1]; self.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
    UIScrollView *sv = [UIScrollView new]; sv.translatesAutoresizingMaskIntoConstraints = NO; sv.alwaysBounceVertical = YES; [self.view addSubview:sv];
    UIStackView *col = [UIStackView new]; col.axis = UILayoutConstraintAxisVertical; col.spacing = 10; col.translatesAutoresizingMaskIntoConstraints = NO; [sv addSubview:col];
    UILayoutGuide *g = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [sv.topAnchor constraintEqualToAnchor:g.topAnchor], [sv.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor],
        [sv.leadingAnchor constraintEqualToAnchor:g.leadingAnchor], [sv.trailingAnchor constraintEqualToAnchor:g.trailingAnchor],
        [col.topAnchor constraintEqualToAnchor:sv.contentLayoutGuide.topAnchor constant:22], [col.bottomAnchor constraintEqualToAnchor:sv.contentLayoutGuide.bottomAnchor constant:-28],
        [col.leadingAnchor constraintGreaterThanOrEqualToAnchor:sv.frameLayoutGuide.leadingAnchor constant:24], [col.trailingAnchor constraintLessThanOrEqualToAnchor:sv.frameLayoutGuide.trailingAnchor constant:-24],
        [col.centerXAnchor constraintEqualToAnchor:sv.frameLayoutGuide.centerXAnchor], [col.widthAnchor constraintLessThanOrEqualToConstant:620]]];
    NSLayoutConstraint *fill = [col.widthAnchor constraintEqualToAnchor:sv.frameLayoutGuide.widthAnchor constant:-48]; fill.priority = UILayoutPriorityRequired - 1; fill.active = YES;   // 高过标签的抗压缩 / 抱紧（750），否则多行标签会把整列挤窄；窄屏占满（两边各留 24），宽屏（横屏 / iPad）居中、最宽 620
    _title = mk_label(26, UIFontWeightBold, 1); _title.text = S2AL(@"onphonePack.title");
    _game = mk_label(16, UIFontWeightSemibold, 0.86); _state = mk_label(15, UIFontWeightRegular, 0.62);
    [col addArrangedSubview:_title]; [col addArrangedSubview:_game]; [col addArrangedSubview:_state]; [col setCustomSpacing:22 afterView:_state];
    // 当前段
    UIStackView *sr = [UIStackView new]; _stageName = mk_label(17, UIFontWeightSemibold, 1); _stagePct = mk_label(17, UIFontWeightSemibold, 0.7);
    _stagePct.textAlignment = NSTextAlignmentRight; [_stagePct setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    _stagePct.font = [UIFont monospacedDigitSystemFontOfSize:17 weight:UIFontWeightSemibold];
    [sr addArrangedSubview:_stageName]; [sr addArrangedSubview:_stagePct];
    _stageBar = mk_bar(6);
    [col addArrangedSubview:sr]; [col addArrangedSubview:_stageBar]; [col setCustomSpacing:20 afterView:_stageBar];
    // 总进度
    UIStackView *tr = [UIStackView new]; _total = mk_label(15, UIFontWeightMedium, 0.86); _elapsed = mk_label(15, UIFontWeightRegular, 0.62);
    _elapsed.textAlignment = NSTextAlignmentRight; _elapsed.font = [UIFont monospacedDigitSystemFontOfSize:15 weight:UIFontWeightRegular];
    _total.font = [UIFont monospacedDigitSystemFontOfSize:15 weight:UIFontWeightMedium];
    [tr addArrangedSubview:_total]; [tr addArrangedSubview:_elapsed];
    _totalBar = mk_bar(10);
    _mem = mk_label(12, UIFontWeightRegular, 0.45);
    [col addArrangedSubview:tr]; [col addArrangedSubview:_totalBar]; [col addArrangedSubview:_mem]; [col setCustomSpacing:22 afterView:_mem];
    // 分段列表
    UIView *card = [UIView new]; card.backgroundColor = [UIColor colorWithWhite:1 alpha:0.06]; card.layer.cornerRadius = 16;
    UIStackView *rows = [UIStackView new]; rows.axis = UILayoutConstraintAxisVertical; rows.spacing = 12; rows.translatesAutoresizingMaskIntoConstraints = NO; [card addSubview:rows];
    [NSLayoutConstraint activateConstraints:@[[rows.topAnchor constraintEqualToAnchor:card.topAnchor constant:16], [rows.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-16],
        [rows.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:16], [rows.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-16]]];
    _rowIcon = [NSMutableArray array]; _rowName = [NSMutableArray array]; _rowState = [NSMutableArray array];
    for (int i = 0; i < S2A_OPP_COUNT; i++) {
        UIStackView *r = [UIStackView new]; r.spacing = 12; r.alignment = UIStackViewAlignmentCenter;
        UIImageView *ic = [UIImageView new]; ic.contentMode = UIViewContentModeScaleAspectFit; [ic.widthAnchor constraintEqualToConstant:22].active = YES; [ic.heightAnchor constraintEqualToConstant:22].active = YES;
        UILabel *n = mk_label(15, UIFontWeightRegular, 0.9); n.text = s2a_onphone_pack_stage_name(i);
        UILabel *st = mk_label(13, UIFontWeightRegular, 0.5); st.textAlignment = NSTextAlignmentRight; st.numberOfLines = 1;
        [st setContentCompressionResistancePriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
        [r addArrangedSubview:ic]; [r addArrangedSubview:n]; [r addArrangedSubview:st]; [rows addArrangedSubview:r];
        [_rowIcon addObject:ic]; [_rowName addObject:n]; [_rowState addObject:st];
    }
    [col addArrangedSubview:card]; [col setCustomSpacing:18 afterView:card];
    _msg = mk_label(14, UIFontWeightRegular, 0.7);
    [col addArrangedSubview:_msg]; [col setCustomSpacing:20 afterView:_msg];
    _buttons = [UIStackView new]; _buttons.spacing = 12; _buttons.distribution = UIStackViewDistributionFillEqually;
    [col addArrangedSubview:_buttons];
    _shownState = -1; _shownPause = -1;
    [self apply:&g_last];
}
- (NSString *)stateText:(const s2a_opp_snapshot *)s {
    switch (s->state) {
        case S2A_OPP_RUNNING: return S2AL(@"onphonePack.state.running");
        case S2A_OPP_PAUSING: return S2AL(@"onphonePack.state.pausing");
        case S2A_OPP_PAUSED: return s->pause_why & S2A_OPP_PAUSE_USER ? S2AL(@"onphonePack.state.paused")
                                  : s->pause_why & S2A_OPP_PAUSE_BG_GPU ? S2AL(@"onphonePack.state.pausedBgGpu") : S2AL(@"onphonePack.state.pausedBgTime");
        case S2A_OPP_CANCELLING: return S2AL(@"onphonePack.state.cancelling");
        case S2A_OPP_DONE: return [NSString stringWithFormat:S2AL(@"onphonePack.state.done"), @(s->name)];
        case S2A_OPP_FAILED: return S2AL(@"onphonePack.state.failed");
        case S2A_OPP_CANCELLED: return S2AL(@"onphonePack.state.cancelled");
        case S2A_OPP_SAVED: return [NSString stringWithFormat:S2AL(@"onphonePack.state.saved"), s2a_onphone_pack_stage_name(s->stage)];
        default: return @"";
    }
}
- (void)apply:(const s2a_opp_snapshot *)s {
    if (!self.isViewLoaded) return;
    NSString *name = s->name[0] ? @(s->name) : @(s->src_name);
    _game.text = s->version[0] ? [NSString stringWithFormat:@"%@ · %@", name, @(s->version)] : name;
    _state.text = [self stateText:s];
    BOOL fin = s->state == S2A_OPP_DONE || s->state == S2A_OPP_CANCELLED;
    // 段号写出来：段 6 到 100% 后段 7 从 0% 起，只看段内进度条像重来了（一款大型 3D 游戏实测）；总进度条在下面一行
    // 一支着色器都没预编：不写「全部完成」，这一段也不打勾（原因在下面黄字里）
    BOOL bare = s->state == S2A_OPP_DONE && s->degrade[0];
    _stageName.text = bare ? S2AL(@"onphonePack.stage.noShaders") : fin ? S2AL(@"onphonePack.stage.all") : [NSString stringWithFormat:S2AL(@"onphonePack.stageOf"), s->stage + 1, S2A_OPP_COUNT, s2a_onphone_pack_stage_name(s->stage)];
    double sf = fin ? (s->state == S2A_OPP_DONE) : s->status[s->stage] == S2A_OPP_ST_DONE ? 1 : s->status[s->stage] == S2A_OPP_ST_RUNNING ? s->stage_frac : 0;
    _stagePct.text = [NSString stringWithFormat:@"%d%%", (int)(sf * 100)];
    [_stageBar setProgress:(float)sf animated:YES]; [_totalBar setProgress:(float)s->total_frac animated:YES];
    _total.text = [NSString stringWithFormat:S2AL(@"onphonePack.total"), (int)(s->total_frac * 100)];
    // 预计还要多久（12-09：总进度改按时间算之后另给一句；当前段还没测出速度时写「正在估算」，不拿先验当承诺）
    NSString *el = [NSString stringWithFormat:S2AL(@"onphonePack.elapsed"), fmt_time(s->elapsed_s)];
    if (!fin && s->state != S2A_OPP_FAILED) {
        int m = (int)(s->eta_s / 60 + 0.5);
        NSString *eta = !s->eta_rated ? S2AL(@"onphonePack.etaPending") : m < 1 ? S2AL(@"onphonePack.etaUnder1") : [NSString stringWithFormat:S2AL(@"onphonePack.eta"), m];
        el = [NSString stringWithFormat:@"%@ · %@", el, eta];
    }
    _elapsed.text = el;
    _mem.text = s->footprint ? [NSString stringWithFormat:S2AL(@"onphonePack.memory"), fmt_bytes(s->footprint), fmt_bytes(s->avail)] : @"";
    for (int i = 0; i < S2A_OPP_COUNT; i++) {
        int st = bare && i == S2A_OPP_SHADER_BUILD ? S2A_OPP_ST_SKIPPED : s->status[i]; NSString *sym, *txt; UIColor *tint;
        switch (st) {
            case S2A_OPP_ST_DONE: sym = @"checkmark.circle.fill"; tint = s2a_notice_accent(); txt = S2AL(@"onphonePack.status.done"); break;
            case S2A_OPP_ST_RUNNING: sym = s->state == S2A_OPP_PAUSED || s->state == S2A_OPP_PAUSING ? @"pause.circle.fill" : @"arrow.triangle.2.circlepath.circle.fill";
                tint = UIColor.whiteColor; txt = [NSString stringWithFormat:@"%d%%", (int)(s->stage_frac * 100)]; break;
            case S2A_OPP_ST_SKIPPED: sym = @"minus.circle"; tint = [UIColor colorWithWhite:1 alpha:0.4]; txt = S2AL(@"onphonePack.status.skipped"); break;
            case S2A_OPP_ST_FAILED: sym = @"xmark.octagon.fill"; tint = UIColor.systemRedColor; txt = S2AL(@"onphonePack.status.failed"); break;
            default: sym = @"circle"; tint = [UIColor colorWithWhite:1 alpha:0.3]; txt = S2AL(@"onphonePack.status.todo"); break;
        }
        _rowIcon[i].image = [UIImage systemImageNamed:sym]; _rowIcon[i].tintColor = tint; _rowState[i].text = txt;
        _rowName[i].alpha = st == S2A_OPP_ST_TODO || st == S2A_OPP_ST_SKIPPED ? 0.55 : 1;
        _rowName[i].font = [UIFont systemFontOfSize:15 weight:st == S2A_OPP_ST_RUNNING ? UIFontWeightSemibold : UIFontWeightRegular];
    }
    NSMutableArray *m = [NSMutableArray array];
    if (s->state == S2A_OPP_FAILED && s->why[0]) [m addObject:@(s->why)];
    if (s->note[0]) [m addObject:@(s->note)];
    if (s->no_shaders && !fin) [m addObject:S2AL(@"onphonePack.note.noShadersHere")];
    if (s->more[0]) [m addObject:@(s->more)];
    if (s->mem_warned && !fin) [m addObject:S2AL(@"onphonePack.memoryWarned")];
    if (s->state == S2A_OPP_RUNNING || s->state == S2A_OPP_PAUSING || s->state == S2A_OPP_PAUSED || s->state == S2A_OPP_SAVED) [m addObject:S2AL(@"onphonePack.hint")];
    UIColor *base = s->state == S2A_OPP_FAILED ? [UIColor colorWithRed:1 green:0.55 blue:0.5 alpha:1] : [UIColor colorWithWhite:1 alpha:0.7];
    NSString *body = [m componentsJoinedByString:@"\n\n"];
    NSMutableAttributedString *at = [[NSMutableAttributedString alloc] initWithString:body attributes:@{NSForegroundColorAttributeName: base, NSFontAttributeName: _msg.font}];
    if (s->state == S2A_OPP_DONE && s->degrade[0])   // 降级要响：段 7 出了空库 / 运行时现编库，完成页置顶一条黄字（整句与原因在编排层 s2a_opp_degrade_note 生成）
        [at insertAttributedString:[[NSAttributedString alloc] initWithString:[NSString stringWithFormat:@"%@%@", @(s->degrade), body.length ? @"\n\n" : @""]
                                                                   attributes:@{NSForegroundColorAttributeName: UIColor.systemYellowColor, NSFontAttributeName: _msg.font}] atIndex:0];
    _msg.attributedText = at;
    int pk = s->state == S2A_OPP_PAUSED ? (s->pause_why & S2A_OPP_PAUSE_USER ? 1 : 2) : 0;
    if (_shownState != s->state || _shownPause != pk) { _shownState = s->state; _shownPause = pk; [self rebuildButtons:s]; }
}
- (void)addButton:(NSString *)title primary:(BOOL)p id:(NSString *)ident tap:(void (^)(void))tap {
    UIButton *b = s2a_notice_button(title, p, ^(UIButton *x) { (void)x; tap(); });
    b.accessibilityIdentifier = ident; [_buttons addArrangedSubview:b];
}
- (void)rebuildButtons:(const s2a_opp_snapshot *)s {
    for (UIView *v in _buttons.arrangedSubviews) [v removeFromSuperview];
    __weak S2AOnPhonePackVC *ws = self;
    int st = s->state;
    if (st == S2A_OPP_RUNNING || st == S2A_OPP_PAUSING) {
        [self addButton:S2AL(@"onphonePack.btn.pause") primary:NO id:@"onphonePack.pause" tap:^{ s2a_onphone_pack_pause(); }];
        [self addButton:S2AL(@"onphonePack.btn.cancel") primary:NO id:@"onphonePack.cancel" tap:^{ [ws confirmCancel]; }];
    } else if (st == S2A_OPP_PAUSED) {
        if (s->pause_why & (S2A_OPP_PAUSE_USER | S2A_OPP_PAUSE_BG_EXPIRED))
            [self addButton:S2AL(@"onphonePack.btn.continue") primary:YES id:@"onphonePack.continue" tap:^{ s2a_onphone_pack_continue(); cpt_submit(); }];
        [self addButton:S2AL(@"onphonePack.btn.cancel") primary:NO id:@"onphonePack.cancel" tap:^{ [ws confirmCancel]; }];
    } else if (st == S2A_OPP_SAVED || st == S2A_OPP_FAILED) {
        [self addButton:st == S2A_OPP_FAILED ? S2AL(@"onphonePack.btn.retry") : S2AL(@"onphonePack.btn.continue") primary:YES id:@"onphonePack.resume" tap:^{ act_resume(); }];
        [self addButton:S2AL(@"onphonePack.btn.discard") primary:NO id:@"onphonePack.discard" tap:^{ [ws confirmCancel]; }];
    } else if (st == S2A_OPP_DONE) {
        [self addButton:S2AL(@"onphonePack.btn.library") primary:YES id:@"onphonePack.library" tap:^{ [ws dismissViewControllerAnimated:YES completion:nil]; }];
    } else {
        [self addButton:S2AL(@"onphonePack.btn.close") primary:NO id:@"onphonePack.close" tap:^{ [ws dismissViewControllerAnimated:YES completion:nil]; }];
    }
}
- (void)confirmCancel {
    UIAlertController *a = [UIAlertController alertControllerWithTitle:S2AL(@"onphonePack.cancel.title") message:S2AL(@"onphonePack.cancel.body") preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"onphonePack.cancel.no") style:UIAlertActionStyleCancel handler:nil]];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"onphonePack.cancel.yes") style:UIAlertActionStyleDestructive handler:^(UIAlertAction *x) { (void)x; act_discard(self); }]];
    [self presentViewController:a animated:YES completion:nil];
}
@end

// ---- 入口 ----
static UIViewController *top_vc(void) {
    UIWindow *w = nil;
    for (UIScene *sc in UIApplication.sharedApplication.connectedScenes)
        if ([sc isKindOfClass:UIWindowScene.class]) for (UIWindow *x in ((UIWindowScene *)sc).windows) if (x.isKeyWindow || !w) w = x;
    UIViewController *v = w.rootViewController; while (v.presentedViewController) v = v.presentedViewController;
    return v;
}
static void show_page(void) {
    if (g_page.viewIfLoaded.window) return;
    S2AOnPhonePackVC *vc = [S2AOnPhonePackVC new]; g_page = vc;
    UIViewController *top = top_vc(); if (!top) { LOG("【红】手机出包：没有窗口，出包页开不出来"); return; }
    [top presentViewController:vc animated:YES completion:nil];
}
// 选择器选好之后的处理（按钮与测试开关 S2A_ONPHONE_ACTION 共用这两处，验收走的就是玩家那条路）
// 是不是出得了包的密钥文件：至少要有 header_key（64 位十六进制），每个游戏都靠它解头；没有它任何一款都出不了包（同电脑端 pack/jobs/library.py validate_keys 的最低要求）
static int keys_usable(NSURL *u) {
    NSNumber *sz = nil; [u getResourceValue:&sz forKey:NSURLFileSizeKey error:nil]; if (sz.unsignedLongLongValue > 1 << 20) return 0;   // 选成了游戏文件：不读进内存
    NSString *t = [NSString stringWithContentsOfURL:u encoding:NSUTF8StringEncoding error:nil]; if (!t) return 0;
    return [t rangeOfString:@"(?m)^\\s*\\x{FEFF}?header_key\\s*=\\s*(0x)?[0-9A-Fa-f]{64}\\s*(#.*)?$" options:NSRegularExpressionSearch].location != NSNotFound;
}
static void ask_then(NSString *title, NSString *body, NSString *go, void (^then)(void)) {
    UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:body preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"onphonePack.btn.later") style:UIAlertActionStyleCancel handler:nil]];
    [a addAction:[UIAlertAction actionWithTitle:go style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { (void)x; then(); }]];
    [top_vc() presentViewController:a animated:YES completion:nil];
}
static void keys_from_url(NSURL *u) {   // prod.keys：拷一份进 App（选择器 asCopy 给的是临时副本）
    if (!keys_usable(u)) {   // 选错了文件：不存、不动已有的那份，说清楚再让玩家选（原先照存，出包才失败，而且把好的那份盖掉了）
        LOG("【黄】手机出包：选的不是能用的密钥文件（没有 header_key），没有存，原来的%s", [NSFileManager.defaultManager fileExistsAtPath:keys_path()] ? "还在" : "也没有");
        dispatch_async(dispatch_get_main_queue(), ^{ ask_then(S2AL(@"onphonePack.keys.bad.title"), S2AL(@"onphonePack.keys.bad.body"), S2AL(@"onphonePack.keys.pick"), ^{ present_picker(1); }); });
        return;
    }
    NSFileManager *fm = NSFileManager.defaultManager; NSString *k = keys_path();
    [fm createDirectoryAtPath:k.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
    NSString *t = [k stringByAppendingString:@".new"]; [fm removeItemAtPath:t error:nil]; NSError *e = nil;   // 先拷全再换上：拷到一半失败（盘满）时原来那份还在
    BOOL ok = [fm copyItemAtPath:u.path toPath:t error:&e] && rename(t.fileSystemRepresentation, k.fileSystemRepresentation) == 0;
    LOG("手机出包：密钥 %s → %s %s", u.lastPathComponent.UTF8String, k.UTF8String, ok ? "已存" : e.description.UTF8String);
    if (ok) dispatch_async(dispatch_get_main_queue(), ^{ pick_game(1); });
}
// 本体、升级档、DLC 可以一次全选：哪个是什么由编排层按文件里写的程序号和类型分（pack/source_pick.py，与电脑端同一份），这里不看文件名
static void pack_from_urls(NSArray<NSURL *> *urls) {
    NSMutableArray *srcs = [NSMutableArray array];
    for (NSURL *u in urls) {
        BOOL scoped = [u startAccessingSecurityScopedResource]; NSError *e = nil;
        NSData *bm = [u bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:&e];
        LOG("手机出包：选了原件 %s（书签 %lu 字节%s%s）", u.path.UTF8String, (unsigned long)bm.length, e ? "，" : "", e ? e.localizedDescription.UTF8String : "");
        [srcs addObject:@{@"src": u.path, @"bookmark": [bm base64EncodedStringWithOptions:0] ?: @""}];
        if (scoped) [u stopAccessingSecurityScopedResource];   // 编排线程按书签自己再取访问权
    }
    memset(&g_last, 0, sizeof g_last); snprintf(g_last.src_name, sizeof g_last.src_name, "%s", urls[0].lastPathComponent.UTF8String); g_last.state = S2A_OPP_RUNNING;
    int r = s2a_onphone_pack_start(srcs, work_dir().fileSystemRepresentation, keys_path().fileSystemRepresentation, on_snapshot, NULL);
    if (r) LOG("【黄】手机出包：没开始（%d：已有一单在跑或上次的活没处理）", r);
    else cpt_submit();
    show_page();
}
static void act_resume(void) {
    if (s2a_onphone_pack_resume(work_dir().fileSystemRepresentation, keys_path().fileSystemRepresentation, on_snapshot, NULL) == 0) cpt_submit();
}
static void act_discard(S2AOnPhonePackVC *vc) {
    BOOL running = s2a_onphone_pack_active();
    s2a_onphone_pack_cancel();
    if (!running) { s2a_onphone_pack_snapshot(&g_last); [vc apply:&g_last]; }   // 上次留下 / 失败的：当场清理，没有编排线程回调；取编排层清理后的快照（已取消、没做完的段回到未做）
}
@interface S2AOnPhonePickDelegate : NSObject <UIDocumentPickerDelegate> @property int keys; @end
static S2AOnPhonePickDelegate *g_pick;
@implementation S2AOnPhonePickDelegate
- (void)documentPicker:(UIDocumentPickerViewController *)c didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    (void)c; if (!urls.count) return;
    if (self.keys) keys_from_url(urls[0]); else pack_from_urls(urls);
}
@end
static void present_picker(int keys) {
    if (!g_pick) g_pick = [S2AOnPhonePickDelegate new];
    g_pick.keys = keys;
    // 原件任何文件都能选（.nsp / .nsz / .xci / .xcz 没有系统类型，分享来的扩展名也可能被改；不是游戏文件时解包报真原因）；原地打开不拷贝。
    //   类型给 UTTypeItem 不给 UTTypeData：机上别的 App 可以给这些扩展名登记自己的类型，登记的类型不一定声明属于 public.data，
    //   按 UTTypeData 筛时那份文件点了没反应、选择器不回调（#3230：本机文件 App 里的 xci，6 次弹出 0 次回调，密钥那次照常）
    UIDocumentPickerViewController *p = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[UTTypeItem] asCopy:keys ? YES : NO];
    p.delegate = g_pick; p.allowsMultipleSelection = !keys;
    s2a_present_picker(top_vc(), p, keys ? "onphone-keys" : "onphone-src");
}
// 选原件。刚存好密钥时先说一句（原先接着弹出一模一样的选文件界面，玩家以为密钥没导进去，#3153）
static void pick_game(int keys_saved) {
    if (!keys_saved) { present_picker(0); return; }
    ask_then(S2AL(@"onphonePack.keys.saved"), S2AL(@"onphonePack.src.next"), S2AL(@"onphonePack.src.pick"), ^{ present_picker(0); });
}
// 游戏库设置「在这台 iPhone 上出包」（S2ArmShellBridge s2a_shell.h；主线程）
void s2a_shell_onphone_pack(void) {
    s2a_opp_snapshot s;
    if (s2a_onphone_pack_saved(work_dir().fileSystemRepresentation, &s)) { if (!s2a_onphone_pack_active()) g_last = s; show_page(); return; }   // 在跑 / 上次没跑完：直接到出包页
    if (![NSFileManager.defaultManager fileExistsAtPath:keys_path()]) {
        UIAlertController *a = [UIAlertController alertControllerWithTitle:S2AL(@"onphonePack.keys.title") message:S2AL(@"onphonePack.keys.body") preferredStyle:UIAlertControllerStyleAlert];
        [a addAction:[UIAlertAction actionWithTitle:S2AL(@"onphonePack.btn.later") style:UIAlertActionStyleCancel handler:nil]];
        [a addAction:[UIAlertAction actionWithTitle:S2AL(@"onphonePack.keys.pick") style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { (void)x; present_picker(1); }]];
        [top_vc() presentViewController:a animated:YES completion:nil];
        return;
    }
    pick_game(0);
}
// App 被杀后再进来：游戏库第一次出现时（app.m s2a_shell_library_appeared 调）有没跑完 / 失败的活就弹出出包页，停着等玩家点继续 / 放弃。主线程
int s2a_shell_onphone_pack_ok(void);
void s2a_onphone_pack_offer_resume(void) {
    s2a_opp_snapshot s;
    if (!s2a_shell_onphone_pack_ok() || s2a_onphone_pack_active() || !s2a_onphone_pack_saved(work_dir().fileSystemRepresentation, &s)) return;
    g_last = s; LOG("手机出包：有上次没跑完的活（%s），弹出出包页等玩家决定", s.name[0] ? s.name : s.src_name);
    dispatch_async(dispatch_get_main_queue(), ^{ show_page(); });   // 下一拍：游戏库这一拍刚挂上，等它进窗口再盖出包页
}
// 验收用测试开关 S2A_ONPHONE_ACTION（tests/真机契约.md §1；只有 devicectl 起 App 能带环境变量，玩家点开不会有）：游戏库可操作后替玩家按出包页上的一个按钮，
//   调的就是按钮 / 选择器回调那一个函数（s2a_shell_onphone_pack / pack_from_urls / keys_from_url / act_resume / act_discard），只换掉「点」这一步：
//   验收不依赖 UI 自动化点屏（那要在手机上输锁屏密码开自动化）。放弃不弹确认框（等同点了确认）。主线程，游戏库第一次出现时调（app.m s2a_shell_library_appeared）
void s2a_onphone_pack_test_action(void) {
    const char *v = getenv("S2A_ONPHONE_ACTION"); char docs[1024], path[1200];
    s2a_container_docs(docs, sizeof docs);
    int act = s2a_opp_test_action(v, docs, path, sizeof path);
    if (act == S2A_OPA_NONE) return;
    if (act == S2A_OPA_BAD) { LOG("【红】手机出包：测试开关 S2A_ONPHONE_ACTION=%s 不认得（open / pack:<Documents 下相对路径> / keys:<…> / resume / discard，路径不能绝对或含 ..）", v); return; }
    if (!s2a_shell_onphone_pack_ok()) { LOG("【红】手机出包：测试开关 S2A_ONPHONE_ACTION=%s，但这份 App 不带手机出包组件", v); return; }
    if ((act == S2A_OPA_PACK || act == S2A_OPA_KEYS) && ![NSFileManager.defaultManager fileExistsAtPath:@(path)]) { LOG("【红】手机出包：测试开关 S2A_ONPHONE_ACTION=%s，文件不在：%s", v, path); return; }
    LOG("手机出包：测试开关 S2A_ONPHONE_ACTION=%s，替玩家按这一步", v);
    NSString *ps = @(path);
    dispatch_async(dispatch_get_main_queue(), ^{   // 下一拍：游戏库这一拍刚挂上（同 offer_resume），等它进窗口再盖出包页 / 选择器
        switch (act) {
            case S2A_OPA_OPEN: s2a_shell_onphone_pack(); break;
            case S2A_OPA_PACK: {   // 给的是文件夹 = 一次选中里面全部文件
                NSURL *u = [NSURL fileURLWithPath:ps]; NSArray *in = [[NSFileManager.defaultManager contentsOfDirectoryAtURL:u includingPropertiesForKeys:nil options:NSDirectoryEnumerationSkipsHiddenFiles error:nil]
                    sortedArrayUsingComparator:^(NSURL *a, NSURL *b) { return [a.path compare:b.path]; }];
                pack_from_urls(in.count ? in : @[u]); break; }
            case S2A_OPA_KEYS: keys_from_url([NSURL fileURLWithPath:ps]); break;
            case S2A_OPA_RESUME: act_resume(); show_page(); break;
            case S2A_OPA_DISCARD: act_discard(g_page); break;
        }
    });
}
// 这份 App 带不带手机出包组件（App 包里有 Python.framework 与 phone_pack.py）：没有时游戏库不出这一行
int s2a_shell_onphone_pack_ok(void) {
    NSString *b = NSBundle.mainBundle.bundlePath; NSFileManager *fm = NSFileManager.defaultManager;
    return [fm fileExistsAtPath:[b stringByAppendingPathComponent:@"Frameworks/Python.framework/Python"]] &&
           [fm fileExistsAtPath:[b stringByAppendingPathComponent:@"onphone/s2a_py/pack/onphone/phone_pack.py"]];
}
// 离屏出图用（界面截图只离屏渲染）：按给的快照建一张出包页，不接编排层
UIViewController *s2a_onphone_pack_preview_vc(const s2a_opp_snapshot *s) { g_last = *s; S2AOnPhonePackVC *vc = [S2AOnPhonePackVC new]; [vc loadViewIfNeeded]; return vc; }
#endif
