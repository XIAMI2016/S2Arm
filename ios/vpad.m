// 触屏虚拟手柄（基础版，设计稿参考分支 touch/design 的 docs/原生触摸方案设计.md §6.1）：完整 Switch 按键 + 左右摇杆，掌机模式下经 InputPump.InputHook 喂给 Ryujinx HID。
//   左半屏空白处按下 = 浮动左摇杆（按下点为中心，拖 60 pt 推满，松手消失）；右半屏空白处按下 = 浮动右摇杆（同上，转镜头）；
//   摇杆按下 LS / RS 三种按法：看得见的 LS / RS 键（默认布局：LS 在十字键上方、RS 在 ABXY 左下，照 Switch 手柄原位）；
//   浮动摇杆点一下不拖（≤0.25 秒、≤10 点）= 按一下；双击左 / 右半屏（第二下按住）= 按住——这两种手势只在这一侧没有看得见的 LS / RS 键时生效（#2303）。ABXY 右下按 Switch 原位（A 右、B 下、X 上、Y 左）；十字键左上；ZL L / R ZR 上缘两侧；－ ＋ 顶部中间。
//   ZL / ZR 按住 2 秒锁定（松手后游戏仍收到按下，键上小锁变闭锁 + 轻震），再点一下抬手解锁；功能开着时小锁常驻，按游戏在设置里可关。
//   碰屏恢复按键高亮，3 秒无触摸降到设定的最低透明度（缺省 25%，可调 0–100%）；热区不变。
// 线程：UIKit 主线程写，InputPump 的 HID 线程约 60 Hz 读 s2a_vpad_read（固定快照，不访问设备）。
// 触屏直通：游戏自己带一套 Switch 触屏 UI（main.bin 有 SwitchTouchInput / TouchInterface、"New touch event" 等符号，
//   开机就调 ActivateTouchScreen），但 S2Arm 一直只喂手柄，Hid.Touchscreen 里永远是 0 个触点，所以点屏幕没有任何反应。
//   「触屏布局…」列表里的两个内置项二选一：默认布局 / 自定义方案 = 只显示虚拟按键，触摸全被这层吃掉，游戏收不到任何触点；
//   「触屏直通」= 一个按键都不画、摇杆也不响应，所有手指直接进游戏，靠四指长按 1.5 s 的菜单切回来。
//   两套方案互斥：按键方案不发触点（否则按 A / 推摇杆都会被游戏当成点按，误触），直通方案不发手柄。
// 布局格式、文件管理与方案切换：vpad_layout / vpad_settings；拖拽编辑与吸附另行设计。
// 弱链接[ios,lab,touchtest]：s2a_ap_snapshot（自动玩家（C#）提供；链接行按这行放行未定义，runtime/build.mk 自动收）
// 弱链接[lab,touchtest]：s2a_dev_on（runtime/src/os.c 开发设施开关；App 里总有，只有触屏对照单测只编本文件一段、没链 os.c；输入工作台同样）
// 弱链接[lab]：nxgal_present_frame（渲染层提供；输入工作台不链渲染层，ios/lab/build.sh 生成工程时注入）
// 弱链接[lab]：s2a_widen_game（runtime/src/widen.c：游戏自己出宽图 = 第二层；输入工作台不编宽屏模块，取不到按游戏不知道宽屏处理）
// 弱链接[lab]：s2a_game_canvas（runtime/src/widen.c：游戏画布 = 触点坐标空间，审计 P1-92；输入工作台取不到按 1280×720）
// 弱链接[lab]：s2a_screen_w_after_load（runtime/src/widen.c：装载后的屏幕宽，装载前回 0；直连还没挂出图层时上屏比例按它 : 1080。输入工作台取不到按拉伸铺满）
// 弱链接[lab]：s2a_direct_out_aspect（graphics/nvn/host_adapt.m：直连出图层当前的出图宽高比，触点矩形与上屏同一口径；输入工作台不链渲染层）
// 弱链接[lab]：s2a_dprompt_notice（dprompt.m 提供的提示条；输入工作台不编 dprompt.m，取不到就不提示）
// 弱链接[lab]：s2a_dprompt_ask（dprompt.m 提供的带两个按钮的提示条；输入工作台不编 dprompt.m，取不到就退回 s2a_dprompt_notice 或不提示）
#import "sgrade_style.h"
#import "sgrade_line.h"
NSDictionary *s2a_ios_sgrade_state(NSString *gid);   // ios/game_options.m：S 级按类状态（同作业层 sgradeState）
void s2a_ios_sgrade_counts(NSString *gid, NSInteger *cheatOn, NSInteger *cheatAll, NSInteger *patchOn, NSInteger *patchAll);   // ios/game_options.m
#import "cpatch_settings.h"
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import "controller.h"
#import "vpad.h"
#import "vpad_settings.h"
#import "settings.h"
#import "vpad_cheats.h"   // 齿轮菜单：金手指面板
#import "s2a_l10n.h"
// 弱链接[lab,touchtest]：s2a_ios_ext_connected（extdisplay.m 提供外屏连接查询，输入工作台 / 触屏单测不链接）
// 弱链接[lab]：s2a_hud_brief_show（ios/hud.m 简版性能浮层；输入工作台不链 hud.m / 原生核，取不到就不显示）
void s2a_hud_brief_show(UIView *root, BOOL on) __attribute__((weak_import));
// 弱链接[lab]：s2a_hud_panel_shown（同上，开发浮层大面板（设置里「诊断浮层」）挂着没有；输入工作台取不到 = 没挂）
// 弱链接[lab]：s2a_hud_panel_close（同上，当场收起大面板）
BOOL s2a_hud_panel_shown(void) __attribute__((weak_import));
void s2a_hud_panel_close(void) __attribute__((weak_import));
BOOL s2a_ios_ext_connected(void) __attribute__((weak_import));
// 弱链接[lab]：s2a_fi_set_live（graphics/nvn/gfx/nvn/nvn_present_fi.inc 补帧当场开 / 关；输入工作台不链图形层，取不到就不切）
void s2a_fi_set_live(int on) __attribute__((weak_import));
// 弱链接[lab]：S2A_AudioSetVolume（游戏音量当场生效，#1186 开发乙线宿主接线：AppleHardwareDeviceDriver.Volume 逐样本乘；取不到就只记偏好、下次起局生效 S2A_AUDIO_VOLUME）
void S2A_AudioSetVolume(int percent) __attribute__((weak_import));
#import "app_settings.h"   // 齿轮菜单：存档管理 / 更多设置（s2a_settings_runtime / s2a_settings_present）
#import "play_layout.h"
#include "s2a_docs.h"   // iOS 进程级容器 Documents（s2a_container_docs）
#include "s2a_pad.h"
#include "keyboard.h"   // 外接键盘改键页（齿轮菜单第一层，#1869）
#include "s2a_direct_prompt.h"   // 触屏提示的文案（与 launchers/shared/experience.v1.json prompts 逐字一致）
#include <stdatomic.h>
#include <dlfcn.h>
#include <objc/message.h>
#import <Metal/Metal.h>
#include <pthread.h>
#include <sys/stat.h>
#include "native.h"
#include "s2a_unattended.h"
// 弱链接[lab]：s2a_main_build_id（runtime/src/loader.c 主程序构建号；输入工作台不链原生核，取不到按没有）
const char *s2a_main_build_id(void) __attribute__((weak_import));
uint64_t s2a_ap_frames(void);                                   // ap_host.c：上屏帧数
int s2a_autoplay_on(void) __attribute__((weak_import));         // tests/autoplay：自动玩家在跑时不录
void s2a_ap_snapshot(const char *path) __attribute__((weak_import));
// graphics/metal/gal_present.m：最近一帧的真实出图尺寸（游戏自己的渲染像素）：触点坐标空间就用它。
int nxgal_present_frame(int32_t *w, int32_t *h, float *ax, float *ay, int32_t *stretched) __attribute__((weak_import));
int s2a_widen_game(void) __attribute__((weak_import));
void s2a_game_canvas(int *w, int *h) __attribute__((weak_import));   // 同上（runtime/src/widen.c，审计 P1-92 触点画布）
int s2a_screen_w_after_load(void) __attribute__((weak_import));
double s2a_direct_out_aspect(void) __attribute__((weak_import));
// 弱链接[lab,touchtest]：s2a_direct_out_rect（直连层实际摆放矩形；无游戏的工作台回退到区域计算）
CGRect s2a_direct_out_rect(void) __attribute__((weak_import));

// ---- 录手柄（10-21 维护者 拍板：录 维护者 实机玩的虚拟手柄按键，正式局 MARK 后回放）----
// 开发包人玩时缺省就录（玩家包 Info.plist S2ADevFacilities=0 不录，#845：每次存档整份拷存档 + 截图进 Documents/padrec，玩家「文件」App 里越积越多）：按键 / 摇杆状态每变一次写一行「上屏帧号 \t 按键位 \t 左 x \t 左 y \t 右 x \t 右 y \t 录制起毫秒」到 Documents/padrec/<款>_<时刻>.tsv；
// 游戏每次存档提交（C# IFileSystem.Commit → s2a_padrec_mark）写一行「帧号 \t 存档 \t 第 N 次 \t 毫秒」、截 <同名>.save<N>.png，
// 返回 <同名>.save<N> 给 C# 把当时的存档整份拷进这个目录（services Saves.Snapshot）。每个存档点各留一份：退出时的自动存档不再盖掉玩家要的那次，
// 选哪个存档点回放由 tools/padrec_cut.py 定（之后有 ≥60 秒输入的最后一个）。自动玩家在跑时不录
static pthread_mutex_t g_rmu = PTHREAD_MUTEX_INITIALIZER; static FILE *g_rec; static char g_rpath[1024]; static int g_roff;
static uint32_t g_rb = ~0u; static uint64_t g_rs, g_rflush, g_rt0; static int g_nsave; static char g_rsave[1100];
static uint64_t rec_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
int s2a_dev_on(void) __attribute__((weak_import));   // runtime/src/os.c：开发设施总开关，缺省 0
// 开发设施关着时，把以前积下的 Documents/padrec 整个删掉（11-17：玩家手机一小时长近 3 GB，「文件」App 里越积越多；只给自动玩家 / 回放用，
//   删了对玩家零影响）。每个进程只做一次、放后台线程删，不挡起局
static void padrec_purge(void) {
    static atomic_int done; if (atomic_exchange(&done, 1)) return;
#if TARGET_OS_IPHONE
    char dir[900]; s2a_container_docs(dir, sizeof dir); strlcat(dir, "/padrec", sizeof dir);
#else
    char dir[900]; s2a_docs_root(dir, sizeof dir); strlcat(dir, "/padrec", sizeof dir);
#endif
    struct stat st; if (stat(dir, &st) || !S_ISDIR(st.st_mode)) return;
    NSString *p = @(dir);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSError *err = nil; BOOL ok = [NSFileManager.defaultManager removeItemAtPath:p error:&err];
        LOG("录手柄：开发设施关着，清掉以前积下的 %s：%s", p.UTF8String, ok ? "已删" : err.localizedDescription.UTF8String);
    });
}
static int rec_open(void) {   // 持 g_rmu
    if (g_rec || g_roff) return g_rec != NULL;
    if (s2a_autoplay_on && s2a_autoplay_on()) { g_roff = 1; return 0; }
    if (!s2a_dev_on || !s2a_dev_on()) { g_roff = 1; padrec_purge(); return 0; }   // 不录（#845，11-17 缺省关）：拿不到开关也当关；关着时把以前积下的 padrec 清掉
    NSString *bid = NSBundle.mainBundle.bundleIdentifier ?: @"s2arm"; NSString *g = [bid componentsSeparatedByString:@"."].lastObject;
#if TARGET_OS_IPHONE
    char dir[900]; s2a_container_docs(dir, sizeof dir); strlcat(dir, "/padrec", sizeof dir); mkdir(dir, 0755);
#else   // 触屏对照工具（native-test-touch_compat）在 macOS 上编本文件：容器 Documents 只在 iOS 有，这里按文档根
    char dir[900]; s2a_docs_root(dir, sizeof dir); strlcat(dir, "/padrec", sizeof dir); mkdir(dir, 0755);
#endif
    time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm); char ts[32]; strftime(ts, sizeof ts, "%m%d_%H%M%S", &tm);
    snprintf(g_rpath, sizeof g_rpath, "%s/%s_%s.tsv", dir, g.UTF8String, ts);
    g_rec = fopen(g_rpath, "w"); if (!g_rec) { g_roff = 1; LOG("【红】录手柄：建 %s 失败", g_rpath); return 0; }
    g_rt0 = rec_ms();
    fprintf(g_rec, "# 构建号 %s\n", s2a_main_build_id ? s2a_main_build_id() : "");   // 主程序构建号（exefs/main 0x40 起 16 字节）：执行器按它定 saves/<款>_<构建号>/
    fprintf(g_rec, "# 录手柄 款 %s：帧号（上屏）\t按键位\t左x\t左y\t右x\t右y\t毫秒；「帧号\t存档\tN\t毫秒」= 游戏第 N 次存档提交（存档副本 <同名>.saveN/、截图 <同名>.saveN.png）\n", g.UTF8String); fflush(g_rec);
    LOG("录手柄：写 %s", g_rpath); return 1;
}
static void rec_note(uint32_t b, uint64_t s) {   // HID 线程，约 60 Hz
    if (b == g_rb && s == g_rs) return;
    pthread_mutex_lock(&g_rmu);
    if (rec_open()) {
        g_rb = b; g_rs = s; uint64_t f = s2a_ap_frames();
        fprintf(g_rec, "%llu\t%#x\t%d\t%d\t%d\t%d\t%llu\n", (unsigned long long)f, b, (int16_t)(uint16_t)s, (int16_t)(uint16_t)(s >> 16), (int16_t)(uint16_t)(s >> 32), (int16_t)(uint16_t)(s >> 48), (unsigned long long)(rec_ms() - g_rt0));
        if (f >= g_rflush + 30) { fflush(g_rec); g_rflush = f; }
    }
    pthread_mutex_unlock(&g_rmu);
}
// C# 存档提交时调（services InputPump 按符号查，Mac 宿主没有这个导出）：返回本存档点的副本目录 <同名>.save<N>（C# 拷存档进去），不录时返回 NULL。
//   返回的缓冲在下一次调用前有效（调用方是 FS 服务线程，Commit 串行）
__attribute__((visibility("default"), used)) const char *s2a_padrec_mark(void) {
    if (s2a_pad_has_controller()) return NULL; // 实体手柄不触发触屏录制的截图、存档副本或文本写入。
    const char *ret = NULL;
    pthread_mutex_lock(&g_rmu);
    if (rec_open()) {
        uint64_t f = s2a_ap_frames(); int n = ++g_nsave;
        fprintf(g_rec, "%llu\t存档\t%d\t%llu\n", (unsigned long long)f, n, (unsigned long long)(rec_ms() - g_rt0)); fflush(g_rec);
        snprintf(g_rsave, sizeof g_rsave, "%.*s.save%d", (int)strlen(g_rpath) - 4, g_rpath, n);
        char png[1200]; snprintf(png, sizeof png, "%s.png", g_rsave);
        if (s2a_ap_snapshot) s2a_ap_snapshot(png);
        LOG("录手柄：第 %d 次存档提交（帧 %llu），截图 %s", n, (unsigned long long)f, png); ret = g_rsave;
    }
    pthread_mutex_unlock(&g_rmu);
    return ret;
}

// 按键位 = HidNpadButton 位序（Ryujinx ControllerKeys 同序）
enum { B_A = 0, B_B, B_X, B_Y, B_LS, B_RS, B_L, B_R, B_ZL, B_ZR, B_PLUS, B_MINUS, B_LEFT, B_UP, B_RIGHT, B_DOWN };
// 八方向十字键的触点记成 kDpadHeld + 方向位（vpad_layout.h dpadDirectionsAt：上 1 / 下 2 / 左 4 / 右 8），publish 时换成按键位
enum { kDpadHeld = 1000 };
static uint32_t dpad_bits(int dirs) {
    return (dirs & 1 ? 1u << B_UP : 0) | (dirs & 2 ? 1u << B_DOWN : 0) | (dirs & 4 ? 1u << B_LEFT : 0) | (dirs & 8 ? 1u << B_RIGHT : 0);
}
static _Atomic int g_reads;

// ---- 触点坐标空间（10-25 定案：直接取渲染层真值，不猜、不标定）----
// 触点要落在游戏自己的像素空间里。这个空间就是它这一帧真正出图的那块画布（cw×ch）：
//   Ryujinx 把 TouchState.X/Y 原样写进共享内存（compat/…/TouchDevice.cs:37，patches 无触摸补丁），
//   之后「触点 → 屏幕位置」是游戏内部做的，它归一化用的分母就是自己的渲染尺寸。
//   所以唯一不会错的做法是问渲染层：这一帧源贴图多大（nxgal_present_frame），触点空间就是多大。
// 为什么不再用「显示宽」（10-25 前一版）：那是从 S2ADisplay 报的分辨率推的，只在「游戏真按它出图」时成立；
//   宽屏点只标了 9 个、游戏可能照旧出 1280 的图再被拉伸铺满，这时分母是 1280，按 1564 发就整体偏右 22%。
//   实机两轮都留着几 % 到 20% 的残差，根子就在这层猜测上。
// 换设备为什么不用改：这条链路里一个设备相关的常数都没有——画面矩形来自上屏层这一帧的真实几何（gal_present.m 的
//   dst_rect 同一套算式），分母来自渲染层这一帧的真实出图尺寸，两者都是运行期量。所以 16:9（1920×1080、1334×750）、
//   19.5:9（2346×1080）、21:9、iPad 4:3（上下留边）走的是同一段代码：屏幕比 16:9 窄时上下带黑边，触点只落在画面内。
// 拿不到渲染层（直连模式 / 还没出第一帧）才退回显示宽，与旧行为一致。
static int g_src_w, g_src_h;   // 最近一帧真实出图尺寸（gameRect 里顺手填）
// 出图贴图是「游戏自己的尺寸 × 渲染倍率」（设置里的「渲染分辨率倍率」，S2A_RES_SCALE：0.5 / 0.75 / 1 / 1.5 / 2）。
//   倍率只改宿主侧的纹理像素，游戏看到的画布没变，所以触点空间要除回来——否则选 2 倍时触点会整体放大一倍。
//   倍率是起局前由 ios/settings.m 从 App 设置写进环境变量的（显式环境变量优先），与 GraphicsSettings 同一来源。
//   每次现读（settings.m s2a_ios_res_scale）：设置页「立刻重启」重写环境变量后进程内重启，不能沿用上一局的倍率（审计 P1-9）
static float g_res_scale(void) {
    static float last = 1.0f;
    float v = s2a_ios_res_scale(s2a_ios_settings_defaults());
    if (v != last) { last = v; LOG("触屏：渲染倍率 %gx，触点空间按游戏尺寸（出图 ÷ %g）算", v, v); }
    return v;
}
// 屏幕上打一行触屏真值（四指菜单里开关，缺省关）：手指点 → 触点 → 画面矩形 → 出图尺寸，一张截图就能定案。
static int g_hud_on;
static NSString *const kHudKey = @"S2A.touchHud";

static void note_read(s2a_pad_source source, uint32_t b, const int32_t *sticks) {
    uint64_t s = 0; for (int i = 0; i < 4; i++) s |= (uint64_t)(uint16_t)sticks[i] << (16 * i);
    if (atomic_fetch_add(&g_reads, 1) == 0) LOG("输入：HID 线程开始读取触屏 / 实体手柄快照");
    if (source == S2A_PAD_TOUCH) rec_note(b, s);
}
// 弱链接[touchtest]：s2a_ios_mouse_take
void s2a_ios_mouse_take(int32_t sticks[4]) __attribute__((weak_import));   // mouse.m：鼠标视角位移（触屏读数对照单测只编本文件这一段，不带 mouse.m；电视版不编本文件）
// C# InputPump 查这个导出接到 InputHook：返回按键位，sticks[4] = 左 x / y、右 x / y（±32767，上为正）
__attribute__((visibility("default"), used)) uint32_t s2a_vpad_read(int32_t *sticks) {
    s2a_pad_source source; uint32_t b = s2a_pad_read(sticks, &source);
    if (s2a_ios_mouse_take) s2a_ios_mouse_take(sticks);   // 鼠标视角位移加进右摇杆，读一次消费一次（同 Mac s2a_vpad_read）
    note_read(source, b, sticks);
    return b;
}
__attribute__((visibility("default"), used)) void s2a_vpad_read_ex(s2a_pad_snapshot *out) {
    s2a_pad_read_ex(out);
    if (s2a_ios_mouse_take) s2a_ios_mouse_take(out->axes);   // 同上（同 Mac s2a_vpad_read_ex）
    note_read((s2a_pad_source)out->source, out->buttons, out->axes);
}

// 仅挂当前游戏的手机窗口；不能挂在 vpad 内（接实体手柄后 vpad 会隐藏）。
#import "vpad_screen_lock.h"
#import "warm_line.h"   // 齿轮菜单最上面的后台预热行（#502）
#include "../graphics/nvn/gfx/nvn/s2a_warm.h"   // s2a_warm_state（公开图形接口，两端共用这一份定义）
@interface S2AScreenLockView : UIView
@property(nonatomic, copy) void (^unlock)(void);
- (void)showHint;
@end
@implementation S2AScreenLockView {
    UILabel *_hint; NSTimer *_hintTimer;
    S2AVPadScreenLockState _taps;
    UITouch *_finger; CGPoint _start; double _down; CGFloat _movement;
}
- (instancetype)initWithFrame:(CGRect)frame {
    if (!(self = [super initWithFrame:frame])) return nil;
    self.backgroundColor = UIColor.blackColor; self.opaque = YES; self.multipleTouchEnabled = YES;
    self.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    self.accessibilityIdentifier = @"vpad.screenLock"; self.isAccessibilityElement = YES;
    self.accessibilityViewIsModal = YES; self.accessibilityLabel = S2AL(@"vpad.screenLock.title");
    self.accessibilityHint = S2AL(@"vpad.screenLock.hint");
    self.accessibilityCustomActions = @[[[UIAccessibilityCustomAction alloc] initWithName:S2AL(@"vpad.screenLock.unlock") target:self selector:@selector(accessibilityUnlock)]];
    _hint = [UILabel new]; _hint.text = S2AL(@"vpad.screenLock.hint"); _hint.textColor = UIColor.whiteColor;
    _hint.numberOfLines = 0; _hint.textAlignment = NSTextAlignmentCenter; _hint.userInteractionEnabled = NO;
    _hint.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody]; _hint.adjustsFontForContentSizeCategory = YES;
    _hint.accessibilityIdentifier = @"vpad.screenLock.hint"; _hint.translatesAutoresizingMaskIntoConstraints = NO;
    [self addSubview:_hint]; [NSLayoutConstraint activateConstraints:@[
        [_hint.centerXAnchor constraintEqualToAnchor:self.safeAreaLayoutGuide.centerXAnchor],
        [_hint.centerYAnchor constraintEqualToAnchor:self.safeAreaLayoutGuide.centerYAnchor],
        [_hint.widthAnchor constraintLessThanOrEqualToAnchor:self.safeAreaLayoutGuide.widthAnchor multiplier:0.85]]];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(resetTouches) name:UIApplicationWillResignActiveNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(showHint) name:UIApplicationDidBecomeActiveNotification object:nil];
    return self;
}
- (void)resetTouches { _taps = (S2AVPadScreenLockState){0}; _finger = nil; }
- (void)showHint {
    [self resetTouches]; [_hintTimer invalidate]; [_hint.layer removeAllAnimations]; _hint.alpha = 1;
    __weak S2AScreenLockView *ws = self;
    _hintTimer = [NSTimer scheduledTimerWithTimeInterval:4 repeats:NO block:^(__unused NSTimer *t) {
        S2AScreenLockView *v = ws; if (!v) return;
        [UIView animateWithDuration:0.3 animations:^{ v->_hint.alpha = 0; }];
    }];
    UIAccessibilityPostNotification(UIAccessibilityScreenChangedNotification, self);
}
- (BOOL)accessibilityUnlock { if (self.unlock) self.unlock(); return YES; }
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (_finger || touches.count != 1 || event.allTouches.count != 1) { [self resetTouches]; return; }
    _finger = touches.anyObject; _start = [_finger locationInView:self]; _down = _finger.timestamp; _movement = 0;
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (!_finger) return;
    CGPoint p = [_finger locationInView:self]; _movement = MAX(_movement, hypot(p.x - _start.x, p.y - _start.y));
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (!_finger || ![touches containsObject:_finger]) return;
    CGPoint p = [_finger locationInView:self]; _movement = MAX(_movement, hypot(p.x - _start.x, p.y - _start.y));
    BOOL unlock = S2AVPadScreenLockTap(&_taps, _finger.timestamp, _finger.timestamp - _down, _movement, 1);
    _finger = nil; if (unlock && self.unlock) self.unlock();
}
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self resetTouches]; }
- (void)removeFromSuperview { [_hintTimer invalidate]; _hintTimer = nil; [super removeFromSuperview]; }
- (void)dealloc { [_hintTimer invalidate]; [NSNotificationCenter.defaultCenter removeObserver:self]; }
@end

@interface S2AVPadView : UIView
- (void)setInputEnabled:(BOOL)enabled;
- (void)addLayoutAction:(UIAlertController *)menu controller:(UIViewController *)controller;
- (void)refreshTouchHud;
- (int)readTouches:(int32_t *)xy attributes:(uint32_t *)attributes;   // HID 线程调用，内部加锁
- (void)pointerTouch:(UITouch *)t phase:(int)phase;   // 触控板左键当触屏点（主线程）
- (void)offerTouchHint;
- (int)setTouchOnly:(BOOL)on source:(S2AVPadTouchSwitch)source why:(NSString *)why;
- (BOOL)touchOnly;
@end
static __weak S2AVPadView *g_vpad;
static _Atomic int g_touch_only = -1;   // 当前方案（reloadLayout 写）：1 仅触屏、0 按键、-1 没挂
static _Atomic int g_user_chose = -1;   // 玩家手动选过方案：1 是、0 否、-1 没挂
// 触屏提示（审计 P1-3）提示过了；提示条由 dprompt.m 提供
static NSString *const kTouchHintKey = @"S2AVPadTouchHintShown";
void s2a_dprompt_notice(NSString *title, NSString *body, double delay, double seconds) __attribute__((weak_import));
void s2a_dprompt_ask(NSString *title, NSString *body, NSString *accept, NSString *decline, double delay, double seconds, void (^cb)(BOOL)) __attribute__((weak_import));
@implementation S2AVPadView {
    NSArray<UILabel *> *_keys;                         // 可见按键（tag = 位号）
    NSMapTable<UITouch *, NSNumber *> *_held;          // 触点 → 位号（按键）/ -1 左摇杆 / -2 右摇杆 / kDpadHeld + 方向位（八方向十字键，#268）
    CGPoint _c[2]; UITouch *_stick[2]; UIView *_ring[2], *_knob[2];
    int16_t _ax[4]; uint32_t _stickPress;              // 摇杆量；双击按下的 LS / RS 位
    NSTimeInterval _lastUp[2]; CGPoint _lastUpAt[2];
    NSTimeInterval _downAt[2]; CGFloat _maxMove[2];    // 摇杆这一按的按下时刻、离按下点最远距离（点按 = 摇杆按下，S2AVPadStickTapIsPress）
    NSTimer *_fade;
    UIImpactFeedbackGenerator *_impactFeedback;
    S2AVPadHapticState _hapticState;
    S2AVPadHoldLockState _holdLock; NSTimer *_holdLockTimer; double _holdLockDue;   // ZL / ZR 按住锁定
    CGFloat _stickTravel[2];
    S2AVPadLayoutStore *_layoutStore;
    NSURL *_layoutDirectory, *_settingsDirectory;
    UIView *_controls;
    BOOL _split;
    CGRect _division;
    S2AVPadLayout *_layout;
    CGRect _safeRect, _lastBounds;
    CGFloat _radius[2]; CGRect _activation[2];
    NSString *_layoutProblem;
    BOOL _inputEnabled, _settingsOpen, _usingDefault;
    // 纯触屏模式（内置方案 touch）：虚拟按键一个不画，摇杆不响应，所有手指按原样写进 Hid.Touchscreen。
    //   槽位制：一根手指固定占一个下标，Start 只发首帧、End 发末帧，中间帧下标不变 = 游戏认得出是同一根手指。
    BOOL _touchOnly;
    int32_t _slotX[16], _slotY[16]; uint8_t _slotState[16]; BOOL _slotStart[16];   // 0 空闲 / 1 按住 / 2 等发 End
    uint16_t _pointerSlots;   // 按键模式下虚拟按键收起时，触控板左键当触屏点占的槽（controller.m 转来，#1869 PR 2）
    NSMapTable<UITouch *, NSNumber *> *_slot;
    UILabel *_hud;                          // 触屏真值那一行（见 g_hud_on）
    S2AScreenLockView *_screenLock;
    _Atomic int _screenLocked;   // HID 线程也读，遮罩本身只在主线程操作
    UIButton *_gear; NSTimer *_gearFade;    // 游戏内设置入口：屏幕左上角常驻，闲置时淡到看得见但不抢画面
    UIButton *_reportBtn;                   // 故障报修：左上角齿轮右边一颗（11-19 维护者定：从齿轮菜单里拿出来，玩家更容易提交），同样式、同淡出
    UIButton *_snapBtn; NSString *_snapDir; // 0.6.0 快照：右上角和齿轮对称的存档按钮（同样式、同淡出）；单击存、长按出「回到这一刻」。起局没开快照就不建
    BOOL _touchWanted;                      // 游戏启用过触屏（s2a_vpad_touch_wanted）
    int _autoTouch;                         // 本局覆盖（自动切 / 提示条「切到触屏」，S2AVPadTouchAuto / Session）：1 = 本局按仅触屏跑、不改持久化选择；0 = 没有覆盖
    // 拖动编辑按键位置（11-07 维护者）：编辑期间不向游戏发输入，手指拖哪个键挪哪个键；完成存成本款游戏的「我的布局」并选中
    BOOL _editing;
    UIView *_editBar;
    UIScrollView *_editScroll;   // 分屏编辑：卡片留上区，单键面板贴键；矮区域可滚动
    NSMapTable<UITouch *, UILabel *> *_drag;
    NSMapTable<UITouch *, NSValue *> *_dragOffset;
    NSDictionary *_scales;                      // 取键用的每键倍率
    UITouch *_ringDrag[2];                      // 固定摇杆：编辑时拖位置
    UILabel *_selected; UIView *_keyPanel; UILabel *_keyTitle; UISlider *_sizeSlider, *_alphaSlider; UISwitch *_hideSwitch;
    BOOL _askingMotor;   // 试震后「手柄震了吗」已经排上，别连点几档弹几次
    NSMutableDictionary<NSString *, NSArray *> *_menuLive;   // 齿轮菜单改值条目：标识 → @[该不该打勾, 该不该变灰]（查询块不持有条目，不成环）
    UIView *_card; BOOL _panelHidden; UISlider *_gSize, *_gAlpha, *_gIdle; UILabel *_gSizeValue, *_gAlphaValue, *_gIdleValue, *_sizeValue, *_alphaValue; NSArray<UIButton *> *_swatches;   // B 方案编辑卡片
}
static const CGFloat kHit = 10;
static const uint32_t kHoldLockKeys = (1u << B_ZL) | (1u << B_ZR);
// 方案三「描线」（11-07 维护者 选定）：无底色只描线 + 细投影，ABXY 字淡青，按下淡白填充；不扎眼、亮暗场景都看得清
static NSInteger g_theme;   // 按键配色（store.keyTheme）：0 = 默认描线
static UIColor *vp_theme(CGFloat alpha) {
    static const CGFloat c[][3] = {{0, 0, 0}, {.35, .7, 1}, {1, .62, .25}, {.4, .9, .5}, {1, .55, .75}};
    return [UIColor colorWithRed:c[g_theme][0] green:c[g_theme][1] blue:c[g_theme][2] alpha:alpha];
}
static UIColor *vp_line(void) { return g_theme ? vp_theme(0.85) : [UIColor colorWithWhite:1 alpha:0.78]; }
static UIColor *vp_text(void) { return g_theme ? vp_theme(0.92) : [UIColor colorWithWhite:1 alpha:0.86]; }
static UIColor *vp_face(void) { return g_theme ? vp_theme(0.95) : [UIColor colorWithRed:150 / 255.0 green:215 / 255.0 blue:230 / 255.0 alpha:0.9]; }
// 按下高亮与按键同形（11-07 维护者：圆钮按下出方框）：按键是 UILabel，UILabel 的 backgroundColor 画进自身内容、不受 cornerRadius 约束，
//   而投影要画在框外不能开 masksToBounds → 填充色只设到 layer.backgroundColor（图层背景按 cornerRadius 自带圆角）
static void vp_fill(UIView *key, BOOL pressed) { key.layer.backgroundColor = pressed ? [UIColor colorWithWhite:1 alpha:0.3].CGColor : NULL; }
// 全部虚拟按键 / 摇杆的整体透明度（11-07 维护者：游戏库设置里一个全局拉杆，全部游戏共用）：App 级偏好 S2AVPadOpacity 0–1，缺省 1；
//   乘在闲置 / 碰屏两档透明度之上（S2AVPadKeyOpacity）。进游戏时读一次（设置在游戏库里改，下次进游戏生效）
static CGFloat vp_opacity(void) {
    static CGFloat v = -1;
    if (v < 0) { id o = [NSUserDefaults.standardUserDefaults objectForKey:@"S2AVPadOpacity"];
        v = [o isKindOfClass:NSNumber.class] ? MAX(0.1, MIN(1, [o doubleValue])) : 1; }
    return v;
}
static void vp_shadow(CALayer *l) { l.shadowColor = UIColor.blackColor.CGColor; l.shadowOpacity = 0.45; l.shadowRadius = 1; l.shadowOffset = CGSizeMake(0, 1); }
// ZL / ZR 右侧的小锁：功能开着时常驻，开锁 = 没锁定，闭锁（淡青）= 锁定中。两张图建键时备好，切换只翻 highlighted。
static const NSInteger kLockBadgeTag = 1000;
static void vp_add_lock_badge(UIView *key) {
    UIImageSymbolConfiguration *size = [UIImageSymbolConfiguration configurationWithPointSize:10 weight:UIImageSymbolWeightBold];
    UIImageView *badge = [[UIImageView alloc] initWithImage:[[UIImage systemImageNamed:@"lock.open.fill" withConfiguration:size] imageWithTintColor:vp_text() renderingMode:UIImageRenderingModeAlwaysOriginal]
                                           highlightedImage:[[UIImage systemImageNamed:@"lock.fill" withConfiguration:size] imageWithTintColor:vp_face() renderingMode:UIImageRenderingModeAlwaysOriginal]];
    badge.tag = kLockBadgeTag; badge.accessibilityIdentifier = @"vpad.holdLock.badge"; badge.translatesAutoresizingMaskIntoConstraints = NO; vp_shadow(badge.layer);
    [key addSubview:badge];
    [NSLayoutConstraint activateConstraints:@[[badge.trailingAnchor constraintEqualToAnchor:key.trailingAnchor constant:-6], [badge.centerYAnchor constraintEqualToAnchor:key.centerYAnchor]]];
}
static void vp_lock(UIView *key, BOOL enabled, BOOL locked) {
    UIImageView *badge = (UIImageView *)[key viewWithTag:kLockBadgeTag]; if (!badge) return;
    badge.hidden = !enabled; badge.highlighted = locked;
    key.accessibilityValue = !enabled ? nil : locked ? S2AL(@"vpad.a11y.locked") : S2AL(@"vpad.a11y.unlocked");
}
static NSArray<NSString *> *button_ids(void) {
    return @[@"A", @"B", @"X", @"Y", @"LS", @"RS", @"L", @"R", @"ZL", @"ZR", @"PLUS", @"MINUS", @"LEFT", @"UP", @"RIGHT", @"DOWN"];
}
static NSString *button_label(NSString *identifier) {
    NSDictionary *labels = @{@"PLUS": @"＋", @"MINUS": @"－", @"UP": @"▲", @"DOWN": @"▼", @"LEFT": @"◀︎", @"RIGHT": @"▶︎"};
    return labels[identifier] ?: identifier;
}
- (instancetype)initWithFrame:(CGRect)f {
    if (!(self = [super initWithFrame:f])) return nil;
    self.multipleTouchEnabled = YES; self.backgroundColor = UIColor.clearColor; self.layer.zPosition = 1000;   // 压在其它子视图之上（直连出图层 11-02 起挂在最底层，host_adapt.m）
    _held = [NSMapTable strongToStrongObjectsMapTable];
    _slot = [NSMapTable strongToStrongObjectsMapTable];
    _inputEnabled = YES;
    _division=CGRectNull; _split=s2a_ios_play_layout().split;
    _controls=[[UIView alloc] initWithFrame:self.bounds]; _controls.userInteractionEnabled=NO; [self addSubview:_controls];
    g_hud_on = [NSUserDefaults.standardUserDefaults boolForKey:kHudKey];
    NSURL *docs = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask].firstObject;
    // 布局与选择按游戏存（11-07 维护者：按游戏单独记住、不套用到其他游戏）：多款容器壳选游戏后 S2A_DOCS = Documents/games/<游戏号>（launchctx.c），
    //   单款壳 = Documents，与原先同一目录；闲置透明度 / 触感 / 摇杆手感仍按 App 存（全部游戏共用）
    const char *gd = getenv("S2A_DOCS"); NSURL *gameDocs = gd && *gd ? [NSURL fileURLWithPath:@(gd) isDirectory:YES] : docs;
    _layoutDirectory=[gameDocs URLByAppendingPathComponent:@"VPadLayouts" isDirectory:YES];
    _settingsDirectory=[docs URLByAppendingPathComponent:@"VPadLayouts" isDirectory:YES];
    // 旧版 App 级「我的布局」接进这款（11-15 维护者：每款记自己的布局）：只复制进这款的布局列表、不替玩家选上，每款从默认布局开始（vpad_layout.h）
    NSUInteger adopted = [S2AVPadLayoutStore adoptLegacyLayoutsFrom:_settingsDirectory into:_layoutDirectory];
    if (adopted) LOG("触屏布局：旧版 App 级布局 %lu 份复制进这款的布局列表（不自动选上）", (unsigned long)adopted);
    _layoutStore = [[S2AVPadLayoutStore alloc] initWithDirectory:_layoutDirectory settingsDirectory:_settingsDirectory split:_split];
    [self reloadLayout];
    _gear = [UIButton buttonWithType:UIButtonTypeSystem]; _gear.accessibilityIdentifier = @"vpad.settings"; _gear.accessibilityLabel = S2AL(@"common.settings");
    [_gear setImage:[UIImage systemImageNamed:@"gearshape.fill"] forState:UIControlStateNormal]; _gear.tintColor = UIColor.whiteColor;
    _gear.backgroundColor = [UIColor colorWithWhite:0 alpha:0.45]; _gear.layer.cornerRadius = 18;
    // 齿轮 = 系统菜单（11-09 维护者 定 B 方案）：点开弹 UIMenu，只盖左侧一条、游戏画面看得见；开关类直接打勾，不进新页面。条目每次打开现算（uncached）
    _gear.showsMenuAsPrimaryAction = YES; _gear.menu = [self gearMenu];
    [_gear addTarget:self action:@selector(wakeGear) forControlEvents:UIControlEventMenuActionTriggered];
    [self addSubview:_gear];
    _reportBtn = [UIButton buttonWithType:UIButtonTypeSystem]; _reportBtn.accessibilityIdentifier = @"vpad.report"; _reportBtn.accessibilityLabel = S2AL(@"diag.report.title");
    [_reportBtn setImage:[UIImage systemImageNamed:@"exclamationmark.bubble.fill"] forState:UIControlStateNormal]; _reportBtn.tintColor = UIColor.whiteColor;
    _reportBtn.backgroundColor = [UIColor colorWithWhite:0 alpha:0.45]; _reportBtn.layer.cornerRadius = 18;   // 与齿轮同一套
    [_reportBtn addTarget:self action:@selector(reportTapped) forControlEvents:UIControlEventTouchUpInside];
    [self addSubview:_reportBtn];
    [self buildSnapButton];
    [self wakeGear];
    for (int i = 0; i < 2; i++) {
        _ring[i] = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 124, 124)]; _ring[i].layer.cornerRadius = 62;
        // 摇杆区用方案二「石墨」（11-07 维护者：B 方案的两个摇杆区替换 C 方案的）：深灰半透明实底、无描边，摇杆头浅灰
        _ring[i].layer.borderWidth = 0; _ring[i].backgroundColor = [UIColor colorWithRed:20 / 255.0 green:22 / 255.0 blue:26 / 255.0 alpha:0.32];
        _knob[i] = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 52, 52)]; _knob[i].layer.cornerRadius = 26;
        _knob[i].backgroundColor = [UIColor colorWithRed:210 / 255.0 green:214 / 255.0 blue:220 / 255.0 alpha:0.59];
        _ring[i].alpha = _knob[i].alpha = vp_opacity();
        _ring[i].hidden = _knob[i].hidden = YES; _ring[i].userInteractionEnabled = _knob[i].userInteractionEnabled = NO; [_controls addSubview:_ring[i]]; [_controls addSubview:_knob[i]];
    }
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(lostFocus:) name:UIApplicationWillResignActiveNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(lostFocus:) name:UIApplicationDidEnterBackgroundNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(playLayoutChanged:) name:S2APlayLayoutChanged object:nil];
    [self wake];
    return self;
}
- (void)wakeGear {   // 刚显示时看得清，3 秒后淡到 0.35：玩家找得到，又不挡画面
    [_gearFade invalidate]; _gear.alpha = _snapBtn.alpha = _reportBtn.alpha = 0.9;
    _gearFade = [NSTimer scheduledTimerWithTimeInterval:3 repeats:NO block:^(NSTimer *t) { (void)t;
        [UIView animateWithDuration:0.4 animations:^{ self->_gear.alpha = self->_snapBtn.alpha = self->_reportBtn.alpha = 0.35; }]; }];
}
// ---------- 齿轮菜单（B 方案：一级 → 二级，见 docs 设计稿「游戏内手柄设置 B 方案稿」）----------
// 四指长按 / 手柄长按「+」照旧开整页设置（系统菜单不能由代码弹出）；菜单最下「更多设置」也到整页
static UIAction *vp_act(NSString *title, NSString *icon, BOOL on, void (^run)(void)) {
    UIAction *a = [UIAction actionWithTitle:title image:icon ? [UIImage systemImageNamed:icon] : nil identifier:nil handler:^(__unused UIAction *x) { run(); }];
    a.state = on ? UIMenuElementStateOn : UIMenuElementStateOff; return a;
}
static UIMenu *vp_sub(NSString *title, NSString *icon, NSArray<UIMenuElement *> *children) {
    return [UIMenu menuWithTitle:title image:icon ? [UIImage systemImageNamed:icon] : nil identifier:nil options:0 children:children];
}
static UIMenu *vp_inline(NSArray<UIMenuElement *> *children) { return [UIMenu menuWithTitle:@"" image:nil identifier:nil options:UIMenuOptionsDisplayInline children:children]; }
void s2a_rumble_apply_settings(void);   // controller.m：游戏震动开关 / 强度改完立即生效
void s2a_rumble_preview(void);          // controller.m：按当前档位试震 0.3 秒
int s2a_pad_motor_state(void);          // controller.m：1 = 试震后要问手柄震没震；2 = 这只手柄的震动由手机代劳
void s2a_pad_motor_set(int shakes);
- (UIMenu *)gearMenu {
    __weak S2AVPadView *ws = self;
    UIDeferredMenuElement *body = [UIDeferredMenuElement elementWithUncachedProvider:^(void (^done)(NSArray<UIMenuElement *> *)) {
        S2AVPadView *v = ws; [v wakeGear]; done(v ? [v gearItems] : @[]); }];
    return [UIMenu menuWithTitle:S2AL(@"vpad.menu.title") children:@[body]];
}
- (void)afterMenu:(void (^)(void))run {   // 菜单收起动画还没走完时同一帧开别的界面会被吞掉：等它收完
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.35 * NSEC_PER_SEC)), dispatch_get_main_queue(), run);
}
// #3252：make = 本款这份设为全部游戏的默认；否则本款恢复跟随默认。两者都改了盘上的跟随状态，按新目录重建存储
- (void)menuGlobal:(BOOL)make {
    NSError *e; BOOL ok = make ? [_layoutStore makeGlobalDefault:&e] : [_layoutStore followGlobal:&e];
    if (!ok) { [self menuError:S2AL(@"vpad.error.globalNotSaved") error:e]; return; }
    LOG("触屏布局：%s", make ? "本款这份设为全部游戏的默认，本款改为跟随" : "本款恢复跟随全部游戏的默认（自己那份留在 .own_backup）");
    [self reloadLayout];
}
- (BOOL)menuChoseLayout:(NSString *)identifier {   // 同设置页选方案（vpad_settings.m chooseLayout + openLayouts 的 changed）
    NSError *error;
    if (![_layoutStore selectIdentifier:identifier error:&error]) { [self menuError:S2AL(@"vpad.error.layoutNotSwitched") error:error]; return NO; }
    [_layoutStore markManual:nil]; _autoTouch = 0; [self reloadLayout]; return YES;
}
// 试震后问一句手柄震没震（#1974）：有的夹持手柄没有马达，系统却说它能震，只有手里拿着的人知道。每只手柄答一次就记住
- (void)rumblePreviewAsk {
    s2a_rumble_preview();
    if (s2a_pad_motor_state() != 1 || _askingMotor) return;
    _askingMotor = YES; __weak S2AVPadView *ws = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        S2AVPadView *v = ws; if (!v) return;
        [v->_gear.contextMenuInteraction dismissMenu];   // 菜单开着时提示框弹不出来
        [v afterMenu:^{ [ws askPadMotor]; }]; });
}
- (void)askPadMotor {
    _askingMotor = NO;
    UIViewController *c = self.window.rootViewController; if (!c || s2a_pad_motor_state() != 1) return;
    c = s2a_top_presenter(c); __weak S2AVPadView *ws = self;
    UIAlertController *a = [UIAlertController alertControllerWithTitle:S2AL(@"vpad.padMotor.title") message:S2AL(@"vpad.padMotor.message") preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"vpad.padMotor.yes") style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *x) { s2a_pad_motor_set(1); }]];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"vpad.padMotor.no") style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *x) { s2a_pad_motor_set(0); s2a_rumble_preview(); }]];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"vpad.padMotor.again") style:UIAlertActionStyleCancel handler:^(__unused UIAlertAction *x) { [ws rumblePreviewAsk]; }]];
    [c presentViewController:a animated:YES completion:nil];
}
- (void)menuError:(NSString *)title error:(NSError *)error {
    LOG("【红】齿轮菜单：%s：%s", title.UTF8String, error.localizedDescription.UTF8String);
    UIViewController *c = self.window.rootViewController; if (!c) return;   // 报错不因已有页面就吞掉，弹在最上层
    c = s2a_top_presenter(c);
    UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:error.localizedDescription preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"common.ok") style:UIAlertActionStyleDefault handler:nil]]; [c presentViewController:a animated:YES completion:nil];
}
// 改值类条目点完不收起菜单（11-09 维护者：「每次点击一个不同档级，这个小标签页就缩没了……这种体验很差」）：开关 / 档位 / 灵敏度 / 布局带 KeepsMenuPresented。
//   菜单开着时直接改选项的 state 界面不会刷新（11-09 第一版这么做，维护者：「所有的勾选功能都失效了」）——要经 UIContextMenuInteraction
//   updateVisibleMenuWithBlock 把正在显示的那层菜单按新状态换一份。所以每个改值条目带固定标识、登记「该不该打勾 / 该不该变灰」的查询（_menuLive），
//   点下只做两件事：改设置，刷新正在显示的菜单。去别的页面的条目（编辑、手感细调、画面…、存档管理、更多设置）照旧点完收起
typedef BOOL (^VPFlag)(void);
- (UIAction *)live:(NSString *)ident title:(NSString *)title note:(NSString *)note on:(VPFlag)on disabled:(VPFlag)disabled run:(void (^)(void))run {
    __weak S2AVPadView *ws = self;
    UIAction *a = [UIAction actionWithTitle:title image:nil identifier:ident handler:^(__unused UIAction *x) { run(); [ws refreshMenu]; }];
    a.subtitle = note; _menuLive[ident] = @[on, disabled ?: ^BOOL{ return NO; }]; [self applyLive:a]; return a;
}
- (void)applyLive:(UIAction *)a {
    NSArray *f = _menuLive[a.identifier]; if (!f) return;
    a.state = ((VPFlag)f[0])() ? UIMenuElementStateOn : UIMenuElementStateOff;
    a.attributes = UIMenuElementAttributesKeepsMenuPresented | (((VPFlag)f[1])() ? UIMenuElementAttributesDisabled : 0);
}
- (UIMenu *)refreshedMenu:(UIMenu *)m {
    NSMutableArray<UIMenuElement *> *kids = [NSMutableArray arrayWithCapacity:m.children.count];
    for (UIMenuElement *e in m.children) {
        if ([e isKindOfClass:UIMenu.class]) [kids addObject:[self refreshedMenu:(UIMenu *)e]];
        else if ([e isKindOfClass:UIAction.class] && _menuLive[((UIAction *)e).identifier]) { UIAction *c = [e copy]; [self applyLive:c]; [kids addObject:c]; }
        else [kids addObject:e];
    }
    return [m menuByReplacingChildren:kids];
}
// ---------- 后台预热行（#502）----------
// 弱链接[lab]：s2a_warm_progress（graphics/nvn/gfx/nvn/nvn_mtl.m；输入工作台不链直连层，取不到就不出这一行）
static NSString *vp_warm_line(void) {
    int s2a_warm_progress(s2a_warm_state *) __attribute__((weak_import));
    s2a_warm_state w = {0};
    if (!s2a_warm_progress || !s2a_warm_progress(&w)) return nil;
    return s2a_warm_menu_line(w.phase, w.total, w.done, w.rate, w.pending_first);
}
static UIAction *vp_warm_action(NSString *title) {
    UIAction *a = [UIAction actionWithTitle:title image:[UIImage systemImageNamed:@"hourglass"] identifier:@"vpad.warm" handler:^(__unused UIAction *x) {}];
    a.attributes = UIMenuElementAttributesDisabled; return a;
}
- (void)refreshMenu {
    __weak S2AVPadView *ws = self;
    [_gear.contextMenuInteraction updateVisibleMenuWithBlock:^UIMenu *(UIMenu *visible) { S2AVPadView *v = ws; return v ? [v refreshedMenu:visible] : visible; }];
}
// S 级优化三项（11-15 维护者定：满屏 / 帧率解锁 / 金手指挪到齿轮菜单一级，金色 S，复用现有开关、不加新开关；三端同一套，
//   三端界面定稿）。副标题一句写现在用的是什么（sgrade_line.m s2a_sgrade_row_note）；系统菜单的字不能上色，金色落在 S 图标上。
//   满屏 / 带社区帧率补丁的帧率改动下次起局才生效：点完收菜单、问要不要立即重启；纯补帧当场切（s2a_fi_set_live）
// 这台设备能不能补帧：同运行时（graphics/nvn/gfx/nvn/nvn_present_fi.inc）按名字取 MetalFX 补帧描述类问它；底料里的 fiSupported 是出包机的值，不能信
static BOOL vp_fi_supported(void) {
    static BOOL ok; static dispatch_once_t once;
    dispatch_once(&once, ^{
        dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_LAZY);
        Class dc = NSClassFromString(@"MTLFXFrameInterpolatorDescriptor"); id dev = MTLCreateSystemDefaultDevice();
        ok = dc && dev && [dc respondsToSelector:@selector(supportsDevice:)] && ((BOOL (*)(id, SEL, id))objc_msgSend)(dc, @selector(supportsDevice:), dev);
    });
    return ok;
}
static NSString *vp_running_gid(void) { const char *g = getenv("S2A_LAUNCH_GAME_ID"); return g && *g ? @(g) : nil; }   // 同 settings.m current_gid：自动关记录按款存
- (UIMenu *)sgradeSection {
    __weak S2AVPadView *ws = self;
    UIImage *gold = [[s2a_sgrade_image() imageByPreparingThumbnailOfSize:CGSizeMake(26, 26)] ?: s2a_sgrade_image() imageWithRenderingMode:UIImageRenderingModeAlwaysOriginal];
    NSDictionary *sg = s2a_ios_sgrade_state(vp_running_gid());
    NSArray<S2ACPatchGroup *> *pg = s2a_cpatch_bundled_groups();
    NSInteger target = 0; BOOL fpsPatch = NO;
    for (S2ACPatchGroup *g in pg) for (S2ACPatchItem *it in g.items) if (it.followsFps60) { fpsPatch = YES; target = MAX(target, it.targetFps); }
    NSString *(^when)(NSDate *) = ^NSString *(NSDate *w) { return [NSDateFormatter localizedStringFromDate:w dateStyle:NSDateFormatterShortStyle timeStyle:NSDateFormatterNoStyle]; };
    NSMutableArray<UIMenuElement *> *rows = [NSMutableArray array];
    // 只有一行满屏，选择关闭也走同一个重启提示。
    BOOL fs = NO;
    if (s2a_ios_fullscreen_state(nil, &fs)) {
        UIAction *wide = [UIAction actionWithTitle:S2AL(@"cpatch.group.widescreen") image:gold
            identifier:@"vp.sg.fullscreen" handler:^(__unused UIAction *action) {}];
        wide.subtitle = S2AL(@"settings.widen.blocked");
        wide.attributes = UIMenuElementAttributesDisabled;
        [rows addObject:wide];
    } else {
        S2AFullscreenPlan *plan = s2a_ios_fullscreen_plan(nil);
        NSMutableArray<UIMenuElement *> *methods = [NSMutableArray array];
        for (NSDictionary *entry in plan.methods) {
            NSString *mode = entry[@"value"];
            UIAction *pick = [UIAction actionWithTitle:entry[@"label"] image:nil
                identifier:[@"vp.sg.fullscreen." stringByAppendingString:mode] handler:^(__unused UIAction *action) {
                    // Selecting the resolved default pins it for this game, even if it already has a checkmark.
                    BOOL changed = ![s2a_ios_fullscreen_plan(nil).selection isEqual:mode];
                    if (s2a_ios_set_fullscreen_mode(nil, mode) && changed) [ws afterMenu:^{ [ws sgradeRestartPrompt]; }];
                }];
            pick.state = [plan.selection isEqual:mode] ? UIMenuElementStateOn : UIMenuElementStateOff;
            if (!plan.available && [mode isEqual:@"community"]) {
                pick.attributes = UIMenuElementAttributesDisabled;
                pick.subtitle = S2AL(@"settings.fullscreen.missing");
            }
            [methods addObject:pick];
        }
        UIMenu *menu = [UIMenu menuWithTitle:S2AL(@"cpatch.group.widescreen") image:gold
            identifier:@"vp.sg.fullscreen" options:UIMenuOptionsSingleSelection children:methods];
        menu.subtitle = plan.selectionLabel;
        [rows addObject:menu];
    }
    // 帧率解锁：一个开关取最好的来源（有社区帧率补丁用补丁，没有用补帧，不叠加）；开关显示的是帧率此刻有没有被解锁
    //   开关只写 S2AFps60（settings.m s2a_ios_fi_on 跟着它：明确关 = 补丁和补帧一起关、回原帧率；没选过 = 补帧照旧开）；补帧当场切，补丁下次起局
    BOOL fiOk = vp_fi_supported();
    BOOL fpsOff = NO; NSString *fpsNote = s2a_sgrade_row_note(@"fps", sg[@"fps"], target, fpsPatch, s2a_ios_fps60_on(), fiOk, when, &fpsOff);
    BOOL (^unlocked)(void) = ^BOOL{ return (fpsPatch && s2a_ios_fps60_on()) || (fiOk && s2a_ios_fi_on()); };
    UIAction *fps = [self live:@"vp.sg.fps" title:S2AL(@"sgrade.row.fps") note:fpsNote on:unlocked disabled:^BOOL{ return fpsOff; } run:^{
        BOOL on = !unlocked();
        s2a_ios_set_fps60(on); if (fiOk && s2a_fi_set_live) s2a_fi_set_live(on);
        if (fpsPatch) [ws afterMenu:^{ [ws sgradeRestartPrompt]; }];   // 补丁要下次起局才换上 / 撤下
    }];
    fps.image = gold; [rows addObject:fps];
    // 金手指：进现有金手指页，不加总开关；这款没有就置灰写去电脑上导入
    NSInteger con = 0, call = 0, pon = 0, pall = 0; s2a_ios_sgrade_counts(nil, &con, &call, &pon, &pall);
    UIAction *cheats = vp_act(S2AL(@"cheats.title"), nil, NO, ^{ [ws afterMenu:^{
        UIViewController *c = ws.window.rootViewController; if (!c || c.presentedViewController) return;
        [ws setSettingsOpen:YES]; s2a_cheats_present(s2a_top_presenter(c), ^{ [ws setSettingsOpen:NO]; }); }]; });
    cheats.image = gold;
    cheats.subtitle = call > 0 ? [NSString stringWithFormat:S2AL(@"sgrade.counts"), (long)con, (long)call] : S2AL(@"sgrade.cheats.none");
    if (call == 0) cheats.attributes = UIMenuElementAttributesDisabled;
    [rows addObject:cheats];
    // 社区补丁明细（逐份开关，这款有才列）：打开的页与整页设置里点进去的是同一页（cpatch_settings.m）
    if (pg.count) [rows addObject:vp_act([S2AL(@"sgrade.cpatch.detail") stringByAppendingString:@"…"], @"square.stack.3d.up", NO, ^{ [ws afterMenu:^{
        UIViewController *c = ws.window.rootViewController; if (!c || c.presentedViewController) return;
        UIViewController *page = s2a_cpatch_settings_controller(pg); if (!page) return;
        UINavigationController *n = [[UINavigationController alloc] initWithRootViewController:page];
        page.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemDone primaryAction:
            [UIAction actionWithTitle:@"" image:nil identifier:nil handler:^(__unused UIAction *x) { [n dismissViewControllerAnimated:YES completion:^{ [ws setSettingsOpen:NO]; }]; }]];
        [ws setSettingsOpen:YES]; [c presentViewController:n animated:YES completion:nil]; }]; })];
    return vp_inline(rows);
}
// 改了下次起局才生效的 S 级开关：同整页设置关页时那一问（app_settings.m），能重启就给「立即重启」
- (void)sgradeRestartPrompt {
    UIViewController *c = self.window.rootViewController; if (!c) return; c = s2a_top_presenter(c);
    S2ASettingsRuntime *rt = s2a_settings_runtime(); BOOL can = rt.restart && rt.canRestart && rt.canRestart();
    UIAlertController *a = [UIAlertController alertControllerWithTitle:S2AL(@"settings.restart.title")
        message:can ? S2AL(@"settings.restart.message") : S2AL(@"settings.restart.messageLater") preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:can ? S2AL(@"common.restartLater") : S2AL(@"common.done") style:UIAlertActionStyleCancel handler:nil]];
    if (can) {
        __weak S2AVPadView *ws = self;
        UIAlertAction *now = [UIAlertAction actionWithTitle:S2AL(@"common.restartNow") style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *x) {
            rt.restart(^(NSString *error) { if (error) [ws menuError:S2AL(@"app.restart.failed") error:[NSError errorWithDomain:@"S2Arm" code:1 userInfo:@{NSLocalizedDescriptionKey: error}]]; }); }];
        [a addAction:now]; a.preferredAction = now;
    }
    [c presentViewController:a animated:YES completion:nil];
}
- (NSArray<UIMenuElement *> *)gearItems {
    __weak S2AVPadView *ws = self; S2AVPadLayoutStore *st = _layoutStore; NSUserDefaults *d = NSUserDefaults.standardUserDefaults;
    _menuLive = [NSMutableDictionary dictionary];
    NSMutableArray<UIMenuElement *> *items = [NSMutableArray array];
    // 后台预热行（#502）：清单没编完或首遇还在编才有，置灰不可点；编完自动消失。读数按打开菜单那一刻（不随开着刷新，见下）
    NSString *warm = vp_warm_line();
    // 预热行按打开菜单那一刻的读数显示，菜单开着时不再刷新（#3031：原先每秒 updateVisibleMenuWithBlock 换这一行，UIKit 整个重建可见菜单——
    //   文字跟着闪、往下拉的滚动位置被重置回顶部）；下次打开菜单再取新读数
    if (warm) [items addObject:vp_inline(@[vp_warm_action(warm)])];
    // 显示 / 隐藏按键：第一层第一项，回按键不用进「按键布局」子菜单找。玩家显式选择 = 手动保存（同设置页），清掉本局覆盖（提示条 / 自动切）
    BOOL touch = _touchOnly;
    [items addObject:vp_inline(@[vp_act(touch ? S2AL(@"vpad.menu.showKeys") : S2AL(@"vpad.menu.hideKeys"), touch ? @"eye" : @"eye.slash", NO, ^{
        [ws setTouchOnly:!touch source:S2AVPadTouchSaved why:@"齿轮菜单"]; })])];
    // 0.6.0 快照（起局带了存档开关才有）：「存下这一刻」一点就存、游戏不停；有完整快照时多「回到上次存下的这一刻」
    // 弱链接[lab]：s2a_snap_logging（即时快照：runtime/src/snapsw.c、snapshot.c、session.c 提供；输入工作台不链原生核，取不到菜单就不出这两项）
    // 弱链接[lab]：s2a_snap_dir_for（即时快照：runtime/src/snapsw.c、snapshot.c、session.c 提供；输入工作台不链原生核，取不到菜单就不出这两项）
    // 弱链接[lab]：s2a_snap_exists（即时快照：runtime/src/snapsw.c、snapshot.c、session.c 提供；输入工作台不链原生核，取不到菜单就不出这两项）
    // 弱链接[lab]：s2a_snap_on_done（即时快照：runtime/src/snapsw.c、snapshot.c、session.c 提供；输入工作台不链原生核，取不到菜单就不出这两项）
    // 弱链接[lab]：s2a_snap_request_save（即时快照：runtime/src/snapsw.c、snapshot.c、session.c 提供；输入工作台不链原生核，取不到菜单就不出这两项）
    // 弱链接[lab]：s2a_snap_save_changed（即时快照：runtime/src/snapsw.c、snapshot.c、session.c 提供；输入工作台不链原生核，取不到菜单就不出这两项）
    // 弱链接[lab]：s2a_snap_off_reason（即时快照：runtime/src/snapsw.c 提供；输入工作台不链原生核，取不到就不出这一项）
    // 弱链接[lab]：s2a_host_restart（即时快照：runtime/src/snapsw.c、snapshot.c、session.c 提供；输入工作台不链原生核，取不到菜单就不出这两项）
    { int s2a_snap_logging(void) __attribute__((weak)); int s2a_snap_dir_for(const char *, char *, size_t) __attribute__((weak)); int s2a_snap_exists(const char *) __attribute__((weak));
      char sd[2048];
      if (s2a_snap_logging && s2a_snap_logging() && s2a_snap_dir_for && !s2a_snap_dir_for(NULL, sd, sizeof sd)) {
          NSString *dir = @(sd);
          NSMutableArray<UIMenuElement *> *snap = [NSMutableArray array];
          [snap addObject:vp_act(S2AL(@"vpad.snap.save"), @"record.circle", NO, ^{ [ws afterMenu:^{ [ws snapSave:dir]; }]; })];
          if (s2a_snap_exists && s2a_snap_exists(sd)) [snap addObject:vp_act(S2AL(@"vpad.snap.restore"), @"clock.arrow.circlepath", NO, ^{ [ws afterMenu:^{ [ws snapRestore:dir]; }]; })];
          [items addObject:vp_inline(snap)];
      } else {   // 这一局快照被宿主关了（vawin.c：这台设备地址空间放不下这款的标准布局、窗口外也放不下快照用的区）：照样列出、置灰并写原因，不让玩家以为功能丢了
          int s2a_snap_off_reason(void) __attribute__((weak));
          if (s2a_snap_off_reason && s2a_snap_off_reason() == 1) {
              UIAction *off = vp_act(S2AL(@"vpad.snap.save"), @"record.circle", NO, ^{});
              off.attributes = UIMenuElementAttributesDisabled; off.subtitle = S2AL(@"vpad.snap.offAddress");
              // 弱链接[lab]：s2a_snap_off_numbers（runtime/src/vawin.c；快照被关根修 ⑤：置灰写原因带数字——游戏要多少、快照要多少、这台设备能给多少，游戏那项不知道写「?」）
              int s2a_snap_off_numbers(uint64_t *, uint64_t *, uint64_t *) __attribute__((weak)); uint64_t gm = 0, sn = 0, hv = 0;
              if (s2a_snap_off_numbers && s2a_snap_off_numbers(&gm, &sn, &hv)) {
                  NSString *(^gb)(uint64_t) = ^NSString *(uint64_t b) { return [NSString localizedStringWithFormat:@"%.1f", b / 1073741824.0]; };
                  off.subtitle = [off.subtitle stringByAppendingString:[NSString stringWithFormat:S2AL(@"vpad.snap.offAddressNums"), gm ? gb(gm) : @"?", gb(sn), gb(hv)]]; }
              [items addObject:vp_inline(@[off])];
          } else if (s2a_snap_off_reason && s2a_snap_off_reason() == 2) {   // 服务请求日志超过上限（SnapLog.LogCapBytes）：这一局放弃即时存档
              UIAction *off = vp_act(S2AL(@"vpad.snap.save"), @"record.circle", NO, ^{});
              off.attributes = UIMenuElementAttributesDisabled; off.subtitle = S2AL(@"vpad.snap.offLogCap");
              [items addObject:vp_inline(@[off])];
          } } }
    [items addObject:[self sgradeSection]];
    UIAction *edit = vp_act(S2AL(@"vpad.edit.title"), @"gamecontroller", NO, ^{ [ws afterMenu:^{ [ws beginEditing]; }]; });
    if (_touchOnly) { edit.attributes = UIMenuElementAttributesDisabled; edit.subtitle = S2AL(@"vpad.menu.editDisabled"); }
    [items addObject:edit];
    // 外接键盘的改键页（keyboard_settings.m，#1869）：与「编辑虚拟按键」并排放第一层；接着键盘或这款改过键位才列（拔了键盘还能回来看 / 恢复默认）
    if (s2a_ios_keyboard_connected() || s2a_ios_mouse_connected() || s2a_ios_keyboard_customized())
        [items addObject:vp_act(S2AL(@"kbd.menu"), @"keyboard", NO, ^{ [ws afterMenu:^{ [ws openKeyboard]; }]; })];
    // 分配玩家（player_assign.m，#1606 ④）：连着两只以上手柄或分配过才列，同 Mac 启动器「分配玩家」
    if (s2a_ios_player_assign_wanted())
        [items addObject:vp_act(S2AL(@"assign.menu"), @"person.2", NO, ^{ [ws afterMenu:^{ [ws openPlayerAssign]; }]; })];
    // 按键布局（选方案：菜单不收，选中的打勾；「编辑虚拟按键」在切到仅触屏后变灰要等下次打开菜单）
    NSMutableArray<UIMenuElement *> *lay = [NSMutableArray array];
    void (^addLayout)(NSString *, NSString *, NSString *) = ^(NSString *lid, NSString *name, NSString *note) {
        [lay addObject:[self live:[@"vp.layout." stringByAppendingString:lid] title:name note:note on:^BOOL{ return [st.selectedIdentifier isEqualToString:lid]; } disabled:nil
                              run:^{ [ws menuChoseLayout:lid]; }]]; };
    addLayout(S2AVPadLayoutDefaultIdentifier, S2AL(@"vpad.layout.default"), nil);
    addLayout(S2AVPadLayout2DIdentifier, S2AL(@"vpad.layout.2d"), S2AL(@"vpad.layout.2d.note"));   // #268：一键切 2D，切回点「默认布局」
    addLayout(S2AVPadLayoutTouchIdentifier, S2AL(@"vpad.layout.touch"), S2AL(@"vpad.layout.touch.note"));
    for (S2AVPadLayout *l in st.layouts) if (![S2AVPadLayout isBuiltinIdentifier:l.identifier]) addLayout(l.identifier, l.displayName, nil);
    [lay addObject:vp_inline(@[vp_act(S2AL(@"vpad.menu.manageLayouts"), @"folder", NO, ^{ [ws afterMenu:^{ [ws openLayouts]; }]; })])];
    // 全部游戏共用的默认布局（#3252，多款容器壳才有）：本款跟随 / 单独一行状态；单独改过的才列「设为全部游戏的默认」「恢复默认」
    if (st.canFollowGlobal) {
        BOOL follows = st.followsGlobal;
        UIAction *state = vp_act(follows ? S2AL(@"vpad.global.following") : S2AL(@"vpad.global.own"), follows ? @"link" : @"slider.horizontal.3", NO, ^{});
        state.attributes = UIMenuElementAttributesDisabled; if (follows) state.subtitle = S2AL(@"vpad.global.following.note");
        NSMutableArray<UIMenuElement *> *g = [NSMutableArray arrayWithObject:state];
        if (!follows) {
            UIAction *make = vp_act(S2AL(@"vpad.global.make"), @"square.on.square", NO, ^{ [ws menuGlobal:YES]; }); make.subtitle = S2AL(@"vpad.global.make.note");
            UIAction *back = vp_act(S2AL(@"vpad.global.follow"), @"arrow.uturn.backward", NO, ^{ [ws menuGlobal:NO]; }); back.subtitle = S2AL(@"vpad.global.follow.note");
            [g addObjectsFromArray:@[make, back]];
        }
        [lay addObject:vp_inline(g)];
    }
    [items addObject:vp_sub(S2AL(@"vpad.layout.buttons"), @"square.grid.2x2", lay)];
    // 摇杆
    UIAction *fixed = [self live:@"vp.stick.fixed" title:S2AL(@"vpad.stick.fixed") note:S2AL(@"vpad.menu.stickFixed.note") on:^BOOL{ return st.stickFixed; } disabled:nil run:^{ NSError *e;
        if (![st setStickFixed:!st.stickFixed sensitivity:st.stickSensitivity error:&e]) [ws menuError:S2AL(@"vpad.error.stickNotSaved") error:e]; else [ws stickModeChanged]; }];
    NSMutableArray<UIMenuElement *> *sens = [NSMutableArray array];
    for (NSNumber *n in @[@0.6, @0.8, @1.0, @1.2, @1.5, @2.0]) { CGFloat x = n.doubleValue;
        [sens addObject:[self live:[NSString stringWithFormat:@"vp.stick.sens.%.1f", x] title:[NSString stringWithFormat:S2AL(@"vpad.stick.sensValue"), x] note:nil
                                on:^BOOL{ return fabs(st.stickSensitivity - x) < 0.05; } disabled:nil run:^{ NSError *e;
            if (![st setStickFixed:st.stickFixed sensitivity:x error:&e]) [ws menuError:S2AL(@"vpad.error.stickNotSaved") error:e]; else [ws stickModeChanged]; }]]; }
    UIAction *lock = [self live:@"vp.stick.holdlock" title:S2AL(@"vpad.holdLock") note:S2AL(@"vpad.menu.holdLock.note") on:^BOOL{ return st.holdLockEnabled; } disabled:nil run:^{ NSError *e;
        if (![st setHoldLockEnabled:!st.holdLockEnabled error:&e]) [ws menuError:S2AL(@"vpad.error.lockNotSaved") error:e]; }];
    UIAction *fine = vp_act(S2AL(@"vpad.menu.stickTuning"), nil, NO, ^{ [ws afterMenu:^{ [ws openLayouts]; }]; }); fine.subtitle = S2AL(@"vpad.menu.stickTuning.note");
    [items addObject:vp_sub(S2AL(@"vpad.menu.sticks"), @"circle.circle", @[fixed, vp_sub(S2AL(@"vpad.stick.sensitivity"), nil, sens), fine, lock])];
    // 震动：档位单选、选了就按那一档试震；关掉游戏震动时档位变灰
    VPFlag rumbleOn = ^BOOL{ id o = [d objectForKey:@"S2ARumbleOn"]; return o ? [o boolValue] : YES; };
    NSInteger (^level)(void) = ^NSInteger{ id o = [d objectForKey:@"S2ARumbleLevel"]; return o ? MAX(0, MIN(5, [o integerValue])) : 2; };
    UIAction *game = [self live:@"vp.rumble.on" title:S2AL(@"vpad.rumble") note:S2AL(@"vpad.menu.rumble.note") on:rumbleOn disabled:nil run:^{
        [d setBool:!rumbleOn() forKey:@"S2ARumbleOn"]; s2a_rumble_apply_settings(); if (rumbleOn()) [ws rumblePreviewAsk]; }];
    NSMutableArray<UIMenuElement *> *levels = [NSMutableArray array]; NSArray *names = @[S2AL(@"vpad.rumble.level.0"), S2AL(@"vpad.rumble.level.1"), S2AL(@"vpad.rumble.level.2"), S2AL(@"vpad.rumble.level.3"), S2AL(@"vpad.rumble.level.4"), S2AL(@"vpad.rumble.level.5")];
    for (NSInteger i = 0; i < 5; i++)
        [levels addObject:[self live:[NSString stringWithFormat:@"vp.rumble.level.%ld", (long)i] title:names[i] note:nil on:^BOOL{ return rumbleOn() && level() == i; }
                            disabled:^BOOL{ return !rumbleOn(); } run:^{ [d setInteger:i forKey:@"S2ARumbleLevel"]; s2a_rumble_apply_settings(); [ws rumblePreviewAsk]; }]];
    UIAction *tap = [self live:@"vp.haptic.keys" title:S2AL(@"vpad.haptic.keys") note:S2AL(@"vpad.menu.haptic.note") on:^BOOL{ return st.hapticFeedbackEnabled; } disabled:nil run:^{ NSError *e;
        if (![st setHapticFeedbackEnabled:!st.hapticFeedbackEnabled error:&e]) [ws menuError:S2AL(@"vpad.error.hapticNotSaved") error:e]; }];
    // 手机马达（phone_motion.m S2APhoneHaptics，缺省开）：关掉后只在手柄上震；11-14 从整页设置挪来，震动相关都在这一处
    VPFlag phoneMotor = ^BOOL{ id o = [d objectForKey:@"S2APhoneHaptics"]; return o ? [o boolValue] : YES; };
    UIAction *motor = [self live:@"vp.rumble.phone" title:S2AL(@"settings.toggle.phoneHaptics") note:nil on:phoneMotor disabled:^BOOL{ return !rumbleOn(); }
                             run:^{ [d setBool:!phoneMotor() forKey:@"S2APhoneHaptics"]; }];
    NSMutableArray<UIMenuElement *> *rumble = [NSMutableArray arrayWithArray:@[game, vp_inline(levels), motor, tap]];
    if (s2a_pad_motor_state() == 2) {   // 这只手柄的震动由手机代劳：答错了 / 型号认错了从这里改回去
        UIAction *back = vp_act(S2AL(@"vpad.padMotor.back"), @"gamecontroller", NO, ^{ s2a_pad_motor_set(1); s2a_rumble_preview(); });
        back.subtitle = S2AL(@"vpad.padMotor.back.note"); [rumble addObject:back];
    }
    [items addObject:vp_sub(S2AL(@"vpad.menu.rumble"), @"iphone.radiowaves.left.and.right", rumble)];
    // 游戏音量（#1186：边听歌边玩时单独压低游戏声，不动系统音量、不影响别的 App）：一行五档、按游戏记、当场生效；静音就是 0 那一档，不另设开关。
    //   系统菜单放不了滑条，照震动强度一行几档。存 S2AGameVolume（0–100，没设过 = 100；s2a_ios_per_game_keys 按游戏分层）
    {
        NSUserDefaults *gd = s2a_ios_settings_defaults();
        NSInteger (^vol)(void) = ^NSInteger{ id o = [gd objectForKey:@"S2AGameVolume"]; return o ? MAX(0, MIN(100, [o integerValue])) : 100; };
        NSMutableArray<UIMenuElement *> *vols = [NSMutableArray array];
        for (NSNumber *p in @[@0, @25, @50, @75, @100]) {
            NSInteger v = p.integerValue;
            NSString *title = v == 0 ? S2AL(@"vpad.volume.mute") : [NSString stringWithFormat:@"%ld%%", (long)v];
            [vols addObject:[self live:[NSString stringWithFormat:@"vp.volume.%ld", (long)v] title:title note:nil on:^BOOL{ return vol() == v; } disabled:nil
                                   run:^{ [gd setInteger:v forKey:@"S2AGameVolume"]; if (S2A_AudioSetVolume) S2A_AudioSetVolume((int)v); }]];
        }
        [items addObject:vp_sub(S2AL(@"vpad.menu.volume"), @"speaker.wave.2", @[vp_inline(vols)])];
    }
    // 手柄与体感（controller.m / phone_motion.m 监听偏好变化，改完即生效）
    VPFlag gyro = ^BOOL{ id o = [d objectForKey:@"S2APhoneGyro"]; return o ? [o boolValue] : YES; };
    [items addObject:vp_sub(S2AL(@"vpad.menu.pad"), @"scope", @[
        [self live:@"vp.pad.ns2pro" title:S2AL(@"vpad.menu.ns2pro") note:nil on:^BOOL{ return [d boolForKey:@"S2ANS2ProAdapterEnabled"]; } disabled:nil
               run:^{ [d setBool:![d boolForKey:@"S2ANS2ProAdapterEnabled"] forKey:@"S2ANS2ProAdapterEnabled"]; }],
        // 说明一句第三方手柄（八位堂、盖世小鸡等 Xbox 外形）切到 Switch 模式才有体感（11-16，手柄左右马达 + 第三方体感同版）
        [self live:@"vp.pad.gyro" title:S2AL(@"vpad.menu.gyro") note:S2AL(@"vpad.menu.gyro.note") on:gyro disabled:nil run:^{ [d setBool:!gyro() forKey:@"S2APhoneGyro"]; }],
        // 手柄按键布局（定义表 game_settings.v1.json 的 padFace，所有游戏共用）：controller.m 监听偏好变化转给 pad.c，下一次按键即按新布局；
        //   勾选看 pad.c 解析后的值（旧值 letter / position 也落到对应一项）
        vp_inline(@[[self live:@"vp.pad.face.auto" title:S2AL(@"vpad.menu.face.auto") note:S2AL(@"vpad.menu.face.auto.note")
                            on:^BOOL{ return s2a_pad_layout_parse([d stringForKey:@"padFace"].UTF8String) == S2A_PAD_LAYOUT_AUTO; }
                      disabled:nil run:^{ [d setObject:@"auto" forKey:@"padFace"]; }],
                     [self live:@"vp.pad.face.switch" title:S2AL(@"vpad.menu.face.switch") note:S2AL(@"vpad.menu.face.switch.note")
                            on:^BOOL{ return s2a_pad_layout_parse([d stringForKey:@"padFace"].UTF8String) == S2A_PAD_LAYOUT_SWITCH; }
                      disabled:nil run:^{ [d setObject:@"switch" forKey:@"padFace"]; }],
                     [self live:@"vp.pad.face.xbox" title:S2AL(@"vpad.menu.face.xbox") note:S2AL(@"vpad.menu.face.xbox.note")
                            on:^BOOL{ return s2a_pad_layout_parse([d stringForKey:@"padFace"].UTF8String) == S2A_PAD_LAYOUT_XBOX; }
                      disabled:nil run:^{ [d setObject:@"xbox" forKey:@"padFace"]; }]])])];
    // 性能浮层（hud.m 简版：右上角「帧率 · 内存」），改完立即显示 / 收起。设置里的诊断大面板开着也算「开」：这里关 = 两块一起收（D-RFS8）
    [items addObject:[self live:@"vp.hud.brief" title:S2AL(@"vpad.menu.hud") note:S2AL(@"vpad.menu.hud.note")
                            on:^BOOL{ return [d boolForKey:@"S2APerfHUD"] || (s2a_hud_panel_shown && s2a_hud_panel_shown()); } disabled:nil
                            run:^{ BOOL panel = s2a_hud_panel_shown && s2a_hud_panel_shown(), on = !([d boolForKey:@"S2APerfHUD"] || panel);
                                   [d setBool:on forKey:@"S2APerfHUD"]; if (s2a_hud_brief_show) s2a_hud_brief_show(ws.superview, on);
                                   if (!on && panel) s2a_hud_panel_close(); }]];
    // 补帧：11-15 并入一级「帧率解锁」（sgradeSection），这里不再单列
    // 只在外接显示器场景存在时提供，避免没有用途的菜单项占位。
    if (s2a_ios_ext_connected && s2a_ios_ext_connected()) {
        UIAction *screenLock = [UIAction actionWithTitle:S2AL(@"vpad.screenLock.title") image:[UIImage systemImageNamed:@"lock.fill"] identifier:@"vpad.screenLock.action" handler:^(__unused UIAction *action) {
            [ws afterMenu:^{ [ws showScreenLock]; }];
        }];
        screenLock.subtitle = S2AL(@"vpad.screenLock.note");
        [items addObject:screenLock];
    }
    // S 级优化：11-15 起三项（满屏 / 帧率解锁 / 金手指）与「社区补丁明细…」都在菜单最上面（sgradeSection）
    S2ASettingsRuntime *rt = s2a_settings_runtime();
    // 切换游戏（只多款容器有）：确认框与收尾在 app.m，与整页设置「切换游戏」同一个回调
    if (rt.switchGame) [items addObject:vp_act(S2APICK(S2A_DPROMPT_SWITCH_GAME_TITLE), @"square.stack", NO, ^{ [ws afterMenu:^{ UIViewController *c = ws.window.rootViewController; if (c && !c.presentedViewController) rt.switchGame(c); }]; })];
    if (rt.manageSaves) [items addObject:vp_act(S2AL(@"vpad.menu.saves"), @"tray.full", NO, ^{ [ws afterMenu:^{ UIViewController *c = ws.window.rootViewController; if (c && !c.presentedViewController) rt.manageSaves(c); }]; })];
    // 整页设置（画面 / 宽屏 / 60 帧 / 主机模式 / 补丁 / 操作 / 诊断；按本款能力判可不可开、改完要重启的逻辑全在 app_settings.m）：
    //   原先「画面…」与「更多设置」两项打开的是同一页，11-13 合成一项
    UIAction *full = vp_act(S2AL(@"vpad.menu.settings"), @"gearshape", NO, ^{ [ws afterMenu:^{ [ws openFullSettings]; }]; }); full.subtitle = S2AL(@"vpad.menu.settings.note");
    [items addObject:full];
    return items;
}
// ---------- 0.6.0 快照：存下这一刻 / 回到上次存下的这一刻 ----------
// 右上角存档按钮（11-19 维护者定稿：和齿轮对称、同风格半透明、每款只留一份）。单击 = 存下这一刻（游戏不停）；
//   长按 = 系统菜单，只有一项「回到这一刻」（缩略图 + 存下的时间），要再点一次才回去——这一下就是防误触，不另弹说明框
// 弱链接[lab]：s2a_snap_logging（即时快照：runtime/src/snapsw.c、snapshot.c 提供；输入工作台不链原生核，取不到就不建按钮）
// 弱链接[lab]：s2a_snap_dir_for（同上）
// 弱链接[lab]：s2a_snap_exists（同上）
// 弱链接[lab]：s2a_snap_delete（同上：runtime/src/snapdel.c）
// 弱链接[lab]：s2a_snap_busy（同上：runtime/src/snapshot.c，正在存档时置灰「删除这一刻」）
static unsigned long long s2a_snap_bytes(NSString *dir);
- (void)buildSnapButton {
    int s2a_snap_logging(void) __attribute__((weak)); int s2a_snap_dir_for(const char *, char *, size_t) __attribute__((weak));
    char sd[2048];
    if (!(s2a_snap_logging && s2a_snap_logging() && s2a_snap_dir_for && !s2a_snap_dir_for(NULL, sd, sizeof sd))) return;
    _snapDir = @(sd);
    _snapBtn = [UIButton buttonWithType:UIButtonTypeSystem]; _snapBtn.accessibilityIdentifier = @"vpad.snap"; _snapBtn.accessibilityLabel = S2AL(@"vpad.snap.save");
    _snapBtn.accessibilityHint = S2AL(@"vpad.snap.button.hint");
    [_snapBtn setImage:[UIImage systemImageNamed:@"record.circle"] forState:UIControlStateNormal]; _snapBtn.tintColor = UIColor.whiteColor;
    _snapBtn.backgroundColor = [UIColor colorWithWhite:0 alpha:0.45]; _snapBtn.layer.cornerRadius = 18;   // 与齿轮同一套
    [_snapBtn addTarget:self action:@selector(snapTapped) forControlEvents:UIControlEventTouchUpInside];
    __weak S2AVPadView *ws = self;
    _snapBtn.showsMenuAsPrimaryAction = NO;   // 有 menu、但不是主动作 = 长按才弹
    _snapBtn.menu = [UIMenu menuWithTitle:@"" children:@[[UIDeferredMenuElement elementWithUncachedProvider:^(void (^done)(NSArray<UIMenuElement *> *)) {
        S2AVPadView *v = ws; [v wakeGear]; done(v ? [v snapRestoreItems] : @[]); }]]];
    [self addSubview:_snapBtn];
}
- (void)snapTapped { [self wakeGear]; [self snapSave:_snapDir]; }
// 故障报修（11-19 维护者定：从齿轮菜单拿出来放齿轮右边）：写清哪款游戏、做了什么、看到了什么（必填）→ 打包上传、给短码（diag.m s2a_diag_report）
- (void)reportTapped { [self wakeGear]; void s2a_diag_report(void); s2a_diag_report(); }
// 快照的缩略图与存下的时间：先用快照里的小图 thumb.png，没有就用存档那一刻的整帧 a_last.png；时间取图的修改时间（存下那一刻写的）；存的时候没取到画面的快照没有图，时间取清单 manifest.tsv 的修改时间
static UIImage *snap_thumb(NSString *dir, CGFloat w, NSDate **when) {
    for (NSString *n in @[@"thumb.png", @"a_last.png"]) {
        NSString *p = [dir stringByAppendingPathComponent:n];
        NSDictionary *at = [NSFileManager.defaultManager attributesOfItemAtPath:p error:nil]; if (!at) continue;
        if (when) *when = at.fileModificationDate;
        UIImage *im = [UIImage imageWithContentsOfFile:p]; if (!im || im.size.width <= 0) return nil;
        CGSize sz = CGSizeMake(w, round(w * im.size.height / im.size.width));
        UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:sz];
        return [r imageWithActions:^(__unused UIGraphicsImageRendererContext *c) { [im drawInRect:(CGRect){CGPointZero, sz}]; }];
    }
    if (when) *when = [NSFileManager.defaultManager attributesOfItemAtPath:[dir stringByAppendingPathComponent:@"manifest.tsv"] error:nil].fileModificationDate;
    return nil;
}
static NSString *snap_when_text(NSDate *d) {
    if (!d) return @"";
    NSDateFormatter *f = [NSDateFormatter new]; f.doesRelativeDateFormatting = YES; f.dateStyle = NSDateFormatterShortStyle; f.timeStyle = NSDateFormatterShortStyle;
    return [f stringFromDate:d];
}
- (NSArray<UIMenuElement *> *)snapRestoreItems {
    int s2a_snap_exists(const char *) __attribute__((weak));
    __weak S2AVPadView *ws = self; NSString *dir = _snapDir;
    if (!(dir && s2a_snap_exists && s2a_snap_exists(dir.fileSystemRepresentation))) {
        UIAction *none = vp_act(S2AL(@"vpad.snap.none"), @"record.circle", NO, ^{});
        none.attributes = UIMenuElementAttributesDisabled; return @[none];
    }
    NSDate *when = nil; UIImage *th = snap_thumb(dir, 96, &when);
    UIAction *go = [UIAction actionWithTitle:S2AL(@"vpad.snap.restore") image:th ?: [UIImage systemImageNamed:@"clock.arrow.circlepath"] identifier:nil
                                     handler:^(__unused UIAction *x) { [ws afterMenu:^{ [ws snapRestore:dir]; }]; }];
    go.subtitle = snap_when_text(when);
    // 删除这一刻（11-19 维护者定）：显示这份占多少空间；删了回不来，点了再确认一次，确认就删
    unsigned long long bytes = s2a_snap_bytes(dir);
    UIAction *del = [UIAction actionWithTitle:S2AL(@"vpad.snap.delete") image:[UIImage systemImageNamed:@"trash"] identifier:nil
                                      handler:^(__unused UIAction *x) { [ws afterMenu:^{ [ws snapDeleteAsk:dir bytes:bytes]; }]; }];
    int s2a_snap_busy(void) __attribute__((weak));
    del.attributes = UIMenuElementAttributesDestructive | (s2a_snap_busy && s2a_snap_busy() ? UIMenuElementAttributesDisabled : 0);   // 正在存时不能删
    del.subtitle = [NSString stringWithFormat:S2AL(@"vpad.snap.size"), [NSByteCountFormatter stringFromByteCount:(long long)bytes countStyle:NSByteCountFormatterCountStyleFile]];
    return @[go, del];
}
// 快照占的空间：目录下所有文件实际占的字节（按分配块算，删掉就腾出这么多）
static unsigned long long s2a_snap_bytes(NSString *dir) {
    unsigned long long n = 0;
    NSDirectoryEnumerator<NSURL *> *it = [NSFileManager.defaultManager enumeratorAtURL:[NSURL fileURLWithPath:dir isDirectory:YES]
        includingPropertiesForKeys:@[NSURLTotalFileAllocatedSizeKey] options:0 errorHandler:nil];
    for (NSURL *u in it) { NSNumber *v = nil; [u getResourceValue:&v forKey:NSURLTotalFileAllocatedSizeKey error:nil]; n += v.unsignedLongLongValue; }
    return n;
}
- (void)snapDeleteAsk:(NSString *)dir bytes:(unsigned long long)bytes {
    int s2a_snap_delete(const char *) __attribute__((weak));
    if (!s2a_snap_delete) return;
    NSString *size = [NSByteCountFormatter stringFromByteCount:(long long)bytes countStyle:NSByteCountFormatterCountStyleFile];
    UIAlertController *a = [UIAlertController alertControllerWithTitle:S2AL(@"vpad.snap.delete.title")
                                                               message:[NSString stringWithFormat:S2AL(@"vpad.snap.delete.body"), size] preferredStyle:UIAlertControllerStyleAlert];
    __weak S2AVPadView *ws = self;
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"common.cancel") style:UIAlertActionStyleCancel handler:nil]];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"vpad.snap.delete") style:UIAlertActionStyleDestructive handler:^(__unused UIAlertAction *x) {
        int rc = s2a_snap_delete(dir.fileSystemRepresentation);
        LOG("即时快照：玩家在游戏里删掉这一刻（约 %s）→ %s", size.UTF8String, rc == -2 ? "正在存，没删" : rc ? "没删干净" : "已删");
        [ws snapToast:rc == -2 ? S2AL(@"vpad.snap.busy") : rc ? S2AL(@"vpad.snap.deleteFailed") : S2AL(@"vpad.snap.deleted")]; }]];
    UIViewController *p = self.window.rootViewController; while (p.presentedViewController) p = p.presentedViewController; [p presentViewController:a animated:YES completion:nil];
}
// 存好后的轻提示：缩略图 + 时间（前两次再带一句「长按可回到这里」——玩家靠这句发现回去的入口），在存档按钮左边，2 秒淡出、不挡操作
- (void)snapSavedToast {
    UIWindow *w = self.window; if (!w || !_snapDir) { [self snapToast:S2AL(@"vpad.snap.saved")]; return; }
    NSUserDefaults *d = NSUserDefaults.standardUserDefaults; NSInteger shown = [d integerForKey:@"vpad.snap.hintShown"];
    NSDate *when = nil; UIImage *th = snap_thumb(_snapDir, 64, &when);
    NSString *line = snap_when_text(when ?: [NSDate date]);
    if (shown < 2) { line = [NSString stringWithFormat:S2AL(@"vpad.snap.savedHint"), line]; [d setInteger:shown + 1 forKey:@"vpad.snap.hintShown"]; }
    UIView *box = [UIView new]; box.backgroundColor = [UIColor colorWithWhite:0.08 alpha:0.88]; box.layer.cornerRadius = 12; box.userInteractionEnabled = NO; box.layer.zPosition = 20001;
    UIImageView *iv = [[UIImageView alloc] initWithImage:th]; iv.layer.cornerRadius = 5; iv.clipsToBounds = YES; iv.contentMode = UIViewContentModeScaleAspectFill;
    UILabel *t = [UILabel new]; t.numberOfLines = 2; t.textColor = UIColor.whiteColor;
    NSMutableAttributedString *as = [[NSMutableAttributedString alloc] initWithString:S2AL(@"vpad.snap.saved") attributes:@{NSFontAttributeName: [UIFont boldSystemFontOfSize:14]}];
    [as appendAttributedString:[[NSAttributedString alloc] initWithString:[@"\n" stringByAppendingString:line] attributes:@{NSFontAttributeName: [UIFont systemFontOfSize:12], NSForegroundColorAttributeName: [UIColor colorWithWhite:1 alpha:0.8]}]];
    t.attributedText = as; [t sizeToFit];
    CGFloat pad = 6, tw = th ? 64 : 0, thh = th ? round(64 * th.size.height / th.size.width) : 0, h = MAX(thh, t.bounds.size.height) + pad * 2;
    iv.frame = CGRectMake(pad, (h - thh) / 2, tw, thh); t.frame = CGRectMake(pad + tw + (th ? 8 : 4), (h - t.bounds.size.height) / 2, t.bounds.size.width, t.bounds.size.height);
    CGFloat bw = CGRectGetMaxX(t.frame) + 10;
    CGRect b = [self convertRect:_snapBtn.frame toView:w];
    box.frame = CGRectMake(MAX(8, CGRectGetMinX(b) - 8 - bw), CGRectGetMinY(b), bw, h);
    if (th) [box addSubview:iv]; [box addSubview:t]; [w addSubview:box];
    [UIView animateWithDuration:0.4 delay:2.0 options:0 animations:^{ box.alpha = 0; } completion:^(__unused BOOL done) { [box removeFromSuperview]; }];
}
- (void)snapToast:(NSString *)text {   // 轻提示：屏幕上方一行字，2 秒淡出，不挡操作
    UIWindow *w = self.window; if (!w) return;
    UILabel *l = [UILabel new]; l.text = [@"  " stringByAppendingString:[text stringByAppendingString:@"  "]]; l.textColor = UIColor.whiteColor; l.font = [UIFont boldSystemFontOfSize:15];
    l.backgroundColor = [UIColor colorWithWhite:0 alpha:0.7]; l.layer.cornerRadius = 10; l.clipsToBounds = YES; l.userInteractionEnabled = NO; l.layer.zPosition = 20001;
    [l sizeToFit]; CGRect f = l.frame; f.size.height += 12; f.origin.x = (w.bounds.size.width - f.size.width) / 2; f.origin.y = w.safeAreaInsets.top + 16; l.frame = f;
    [w addSubview:l]; [UIView animateWithDuration:0.4 delay:2.0 options:0 animations:^{ l.alpha = 0; } completion:^(__unused BOOL done) { [l removeFromSuperview]; }];
}
static __weak S2AVPadView *g_snap_view;
static void snap_done(int ok, const char *dir) { (void)dir; dispatch_async(dispatch_get_main_queue(), ^{ if (ok) [g_snap_view snapSavedToast]; else [g_snap_view snapToast:S2AL(@"vpad.snap.notSaved")]; }); }
- (void)snapSave:(NSString *)dir {
    void s2a_snap_on_done(void (*)(int, const char *)) __attribute__((weak)); int s2a_snap_request_save(const char *) __attribute__((weak));
    if (!s2a_snap_request_save) return;
    g_snap_view = self; if (s2a_snap_on_done) s2a_snap_on_done(snap_done);
    int rc = s2a_snap_request_save(dir.fileSystemRepresentation);
    [self snapToast:rc == 0 ? S2AL(@"vpad.snap.saving") : rc == -2 ? S2AL(@"vpad.snap.busy") : rc == -3 ? S2AL(@"vpad.snap.notSavedLogCap") : S2AL(@"vpad.snap.notSaved")];   // -3：这一局请求日志超限已放弃即时存档（snapsw.c s2a_snap_save_gate）
}
static void snap_restart_result(int result, const char *detail, void *context) {
    (void)context; if (!result) return;
    NSString *why = detail ? @(detail) : @""; dispatch_async(dispatch_get_main_queue(), ^{ [g_snap_view snapToast:[NSString stringWithFormat:S2AL(@"vpad.snap.restoreFailed"), why]]; });
}
- (void)snapRestoreNow:(NSString *)dir rollback:(BOOL)rollback {
    int s2a_host_restart(void (*)(int, const char *, void *), void *) __attribute__((weak));
    if (!s2a_host_restart) return;
    setenv("S2A_SNAP_RESTORE", dir.fileSystemRepresentation, 1);
    if (rollback) setenv("S2A_SNAP_SAVE_ROLLBACK", "1", 1); else unsetenv("S2A_SNAP_SAVE_ROLLBACK");
    g_snap_view = self;
    int rc = s2a_host_restart(snap_restart_result, NULL);
    if (rc) { unsetenv("S2A_SNAP_RESTORE"); unsetenv("S2A_SNAP_SAVE_ROLLBACK"); [self snapToast:[NSString stringWithFormat:S2AL(@"vpad.snap.restoreFailed"), @""]]; }
}
// 弱链接[lab]：s2a_snap_fits_inplace（即时快照：runtime/src/snapshot.c 提供；输入工作台不链原生核，取不到就不预检、照旧走重启）
- (void)snapRestore:(NSString *)dir {
    int s2a_snap_save_changed(const char *) __attribute__((weak)); int s2a_snap_fits_inplace(const char *) __attribute__((weak));
    // 游戏里回不去（快照存的时候窗口 / 命令记录区落点与这一局不同，进程内重启搬不了窗口）：先问引擎，接不上就不重启、不拆这一局，
    //   直接告诉玩家去游戏库恢复（那条路起宿主前按快照清单原址重占，runtime/src/vawin.c snap_retake）
    if (s2a_snap_fits_inplace && s2a_snap_fits_inplace(dir.fileSystemRepresentation) == 0) {
        UIAlertController *n = [UIAlertController alertControllerWithTitle:S2AL(@"vpad.snap.useLibrary.title") message:S2AL(@"vpad.snap.useLibrary.body") preferredStyle:UIAlertControllerStyleAlert];
        [n addAction:[UIAlertAction actionWithTitle:S2AL(@"common.ok") style:UIAlertActionStyleDefault handler:nil]];
        UIViewController *q = self.window.rootViewController; while (q.presentedViewController) q = q.presentedViewController; [q presentViewController:n animated:YES completion:nil];
        return; }
    // 存快照之后游戏又存过档：回去会把游戏存档退回那一刻——先问玩家（当前存档会先整棵备份）；没变过就直接回
    if (!(s2a_snap_save_changed && s2a_snap_save_changed(dir.fileSystemRepresentation) == 1)) { [self snapRestoreNow:dir rollback:NO]; return; }
    UIAlertController *a = [UIAlertController alertControllerWithTitle:S2AL(@"vpad.snap.saveChanged.title") message:S2AL(@"vpad.snap.saveChanged.body") preferredStyle:UIAlertControllerStyleAlert];
    __weak S2AVPadView *ws = self;
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"common.cancel") style:UIAlertActionStyleCancel handler:nil]];
    [a addAction:[UIAlertAction actionWithTitle:S2AL(@"vpad.snap.saveChanged.go") style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *x) { [ws snapRestoreNow:dir rollback:YES]; }]];
    UIViewController *p = self.window.rootViewController; while (p.presentedViewController) p = p.presentedViewController; [p presentViewController:a animated:YES completion:nil];
}
- (void)showScreenLock {
    UIWindow *window = self.window; if (_screenLock || !window) return;
    _screenLock = [[S2AScreenLockView alloc] initWithFrame:window.bounds];
    // 同时保证绘制顺序与命中顺序；不碰外屏窗口、亮度或游戏运行状态。
    _screenLock.layer.zPosition = 20000;   // 开发 / 简版 HUD 为 10000
    __weak S2AVPadView *ws = self;
    _screenLock.unlock = ^{ [ws hideScreenLock]; };
    atomic_store(&_screenLocked, 1);
    [self clearTouches]; [window addSubview:_screenLock]; [_screenLock showHint];
}
- (void)hideScreenLock {
    S2AScreenLockView *cover = _screenLock; if (!cover) return;
    _screenLock = nil; atomic_store(&_screenLocked, 0); [self clearTouches]; [self publish]; [self wake];
    [cover removeFromSuperview];
    UIAccessibilityPostNotification(UIAccessibilityScreenChangedNotification, _gear);
}
- (void)didMoveToWindow {
    [super didMoveToWindow];
    if (_screenLock && self.window != _screenLock.window) {
        [_screenLock removeFromSuperview]; _screenLock = nil;
        atomic_store(&_screenLocked, 0); [self clearTouches];
    }
}
- (void)openFullSettings { void s2a_diag_open_menu(void); s2a_diag_open_menu(); }   // 同四指长按：整页设置，游戏不退出，开着时触屏输入停住
- (void)dealloc { [_screenLock removeFromSuperview]; [NSNotificationCenter.defaultCenter removeObserver:self]; [_gearFade invalidate]; [_fade invalidate]; [_holdLockTimer invalidate]; }
- (void)clearTouches {
    S2A_MAIN_ONLY("-[S2AVPadView clearTouches]");
    [_fade invalidate]; _fade = nil;
    [_held removeAllObjects]; _stickPress = 0;
    _hapticState = (S2AVPadHapticState){0}; memset(_stickTravel, 0, sizeof _stickTravel); _impactFeedback = nil;
    _holdLock = (S2AVPadHoldLockState){0}; [_holdLockTimer invalidate]; _holdLockTimer = nil; _holdLockDue = 0;   // 失焦 / 接手柄 / 开设置都放开：不留看不见的按住
    memset(_ax, 0, sizeof _ax); memset(_lastUp, 0, sizeof _lastUp);
    memset(_ringDrag, 0, sizeof _ringDrag);
    for (int i = 0; i < 2; i++) { _stick[i] = nil; [self restStick:i]; }
    [_slot removeAllObjects];
    @synchronized(self) {
        for (int i = 0; i < 16; i++) if (_slotState[i] == 1) _slotState[i] = 2;   // 按住的手指补一帧 End 再释放
    }
    for (UILabel *key in _keys) { vp_fill(key, NO); vp_lock(key, _layoutStore.holdLockEnabled, NO); }
    int32_t axes[4] = {0};
    // Disconnect clears pad.c's short-press latch as well as held state. Merely
    // publishing zero buttons leaves a press queued for the next HID read.
    s2a_pad_update(S2A_PAD_TOUCH, 0, 0, NULL);
    if (_inputEnabled && !_settingsOpen && !_editing && !atomic_load(&_screenLocked)) s2a_pad_update(S2A_PAD_TOUCH, 1, 0, axes);
}
- (CGPoint)fixedCenter:(int)side {
    CGPoint c = [_layoutStore stickCenter:side]; return CGPointMake(CGRectGetMinX(_safeRect) + c.x * _safeRect.size.width, CGRectGetMinY(_safeRect) + c.y * _safeRect.size.height);
}
- (void)restStick:(int)side {   // 松手 / 清触点后的样子：浮动隐藏，固定回到自己的位置（常驻）
    BOOL show = _layoutStore.stickFixed && !_touchOnly && !CGRectIsEmpty(_safeRect) && _layout.sticks.count;   // 2D 布局没有摇杆：固定摇杆也不画
    _ring[side].hidden = _knob[side].hidden = !show;
    if (show) _ring[side].center = _knob[side].center = [self fixedCenter:side];
}
- (void)stickModeChanged { [self clearTouches]; [self setNeedsLayout]; }
- (void)lostFocus:(NSNotification *)notification { [self clearTouches]; }
- (void)playLayoutChanged:(NSNotification *)notification { [self clearTouches]; [self setNeedsLayout]; }
- (CGRect)layoutSafeRect {
    S2APlayLayout l=s2a_ios_play_layout();
    if (!CGRectIsEmpty(l.game)) return S2APlayControlsRect(l,self.bounds);
    UIEdgeInsets insets = self.safeAreaInsets;
    insets.left = MAX(insets.left, 16); insets.right = MAX(insets.right, 16); insets.bottom = MAX(insets.bottom, 8);
    CGRect rect = UIEdgeInsetsInsetRect(self.bounds, insets);
    if (CGRectIsNull(rect)) return CGRectZero;
    return CGRectMake(rect.origin.x, rect.origin.y, MAX(1, rect.size.width), MAX(1, rect.size.height));
}
- (S2AVPadKeyStyle)styleOf:(UILabel *)key { return [_layoutStore keyStyle:key.accessibilityLabel]; }
- (void)refreshScales { _scales = [_layoutStore keyScalesIncludingHidden:_editing]; }
- (CGFloat)keyAlpha:(UILabel *)key active:(BOOL)active { return S2AVPadKeyOpacity(_layoutStore.idleKeyOpacity, active) * vp_opacity() * [self styleOf:key].opacity * _layoutStore.globalOpacity; }
- (void)rebuildKeys {
    g_theme = _layoutStore.keyTheme; [self refreshScales];
    for (UILabel *key in _keys) [key removeFromSuperview];
    if (_touchOnly) { _keys = @[]; return; }   // 纯触屏：一个按键都不建，也就没有热点、没有长按能「呼出」的东西
    NSMutableArray *keys = [NSMutableArray array]; NSArray *ids = button_ids();
    for (NSDictionary *button in _layout.buttons) {
        UILabel *key = [UILabel new]; NSString *identifier = button[@"id"];
        key.text = button_label(identifier); key.tag = [ids indexOfObject:identifier]; key.textAlignment = NSTextAlignmentCenter;
        key.accessibilityIdentifier = [@"vpad.button." stringByAppendingString:identifier]; key.accessibilityLabel = identifier;
        BOOL face = key.tag >= B_A && key.tag <= B_Y;   // ABXY 字淡青
        key.textColor = face ? vp_face() : vp_text(); key.font = [UIFont boldSystemFontOfSize:(key.tag >= B_LEFT || key.tag == B_LS || key.tag == B_RS) ? 13 : face ? 17 : 14];
        key.backgroundColor = UIColor.clearColor; vp_fill(key, NO); key.layer.borderWidth = 1.6; key.layer.borderColor = vp_line().CGColor;
        key.layer.masksToBounds = NO; vp_shadow(key.layer);   // 投影要画在框外：不裁边
        if (kHoldLockKeys >> key.tag & 1) { vp_add_lock_badge(key); vp_lock(key, _layoutStore.holdLockEnabled, NO); }
        key.hidden = [_layoutStore keyStyle:identifier].hidden;
        [_controls addSubview:key]; [keys addObject:key];
    }
    _keys = keys;
}
// 内置的按键布局按当前安全区现算：选了 2D 就是 2D（#268），其余（default / 选中的文件读不出）是默认布局
- (S2AVPadLayout *)builtinLayout:(CGRect)safe {
    return [_layoutStore.selectedIdentifier isEqualToString:S2AVPadLayout2DIdentifier] ? [S2AVPadLayout twoDForSafeRect:safe] : [S2AVPadLayout defaultForSafeRect:safe split:_split];
}
- (void)reloadLayout {
    [self clearTouches];
    _layoutStore=[[S2AVPadLayoutStore alloc] initWithDirectory:_layoutDirectory settingsDirectory:_settingsDirectory split:_split];
    NSError *error; S2AVPadLayout *selected = [_layoutStore selectedLayout:&error];
    _touchOnly = _autoTouch || [_layoutStore.selectedIdentifier isEqualToString:S2AVPadLayoutTouchIdentifier];   // 自动切只覆盖本次运行
    _usingDefault = !selected && !_touchOnly;
    _layout = selected ?: [self builtinLayout:[self layoutSafeRect]];
    _layoutProblem = error.localizedDescription;
    if (error) LOG("触屏布局：选定方案加载失败，暂用默认布局：%s", error.localizedDescription.UTF8String);
    [self rebuildKeys]; [self setNeedsLayout]; [self wake];
    atomic_store(&g_touch_only, _touchOnly ? 1 : 0); atomic_store(&g_user_chose, _layoutStore.manualChosen ? 1 : 0);
    s2a_ios_mouse_sync();   // 切到仅触屏：鼠标视角不该再锁着
    if (_touchOnly) { LOG("触屏布局：纯触屏（不显示虚拟按键，手指直接交给游戏）"); return; }
    LOG("触屏布局：应用 %s（schema 1）", _layout.identifier.UTF8String);
}
- (void)addLayoutAction:(UIAlertController *)menu controller:(UIViewController *)controller {
    if (!self.window || ![self isDescendantOfView:controller.view]) return;
    if (_layoutProblem.length) menu.message = S2AL(@"vpad.alert.layoutLoadFailed");
    // 菜单是一次四指长按叫出来的：纯触屏模式下这四根手指已经进了游戏，收菜单时就地抬手，别在游戏里留下四点点按。
    [self clearTouches];
    __weak S2AVPadView *weakSelf = self;
    __weak UIAlertController *weakMenu = menu;
    [menu addAction:[UIAlertAction actionWithTitle:S2AL(@"vpad.alert.touchLayout") style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
        // The action sheet may still be presented while its handler executes.
        // Wait for its dismissal rather than stacking the settings navigation.
        void (^show)(void) = ^{ [weakSelf openLayouts]; };
        UIAlertController *sheet = weakMenu;
        if (sheet.presentingViewController) [sheet dismissViewControllerAnimated:YES completion:show];
        else dispatch_async(dispatch_get_main_queue(), show);
    }]];
    if (!_touchOnly) [menu addAction:[UIAlertAction actionWithTitle:S2AL(@"vpad.alert.editPositions") style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
        void (^go)(void) = ^{ [weakSelf beginEditing]; };
        UIAlertController *sheet = weakMenu;
        if (sheet.presentingViewController) [sheet dismissViewControllerAnimated:YES completion:go];
        else dispatch_async(dispatch_get_main_queue(), go);
    }]];
    // 触屏真值一行：手指点 → 触点 → 画面矩形 → 出图尺寸。缺省关，开了才在屏幕下方显示（不拦触摸）。
    [menu addAction:[UIAlertAction actionWithTitle:(g_hud_on ? S2AL(@"vpad.alert.touchHud.on") : S2AL(@"vpad.alert.touchHud.off"))
                                            style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
        s2a_vpad_set_touch_hud(!g_hud_on);
    }]];
}
// ---------- 拖动编辑按键位置 ----------
// ---------- 原地编辑（B 方案，11-09 维护者 过稿）----------
// 顶上一条半透明工具栏（隐藏面板 / 全部重置 / 完成，没有取消：拖动、拉杆都当场生效，「全部重置」回默认）；
//   没选键时屏幕中上一张半透明卡片调整体（不透明度 / 大小 / 闲置透明度 / 配色 / 滑动切换按键）；点中一个键，卡片换成贴着它的单键面板。
static UIVisualEffectView *vp_glass(CGFloat radius) {
    UIVisualEffectView *v = [[UIVisualEffectView alloc] initWithEffect:[UIBlurEffect effectWithStyle:UIBlurEffectStyleSystemThinMaterial]];
    v.layer.cornerRadius = radius; v.layer.cornerCurve = kCACornerCurveContinuous; v.clipsToBounds = YES; return v;
}
static UILabel *vp_text_label(NSString *t, CGFloat size, BOOL secondary) {
    UILabel *l = [UILabel new]; l.text = t; l.font = [UIFont systemFontOfSize:size]; l.numberOfLines = 0;
    l.textColor = secondary ? UIColor.secondaryLabelColor : UIColor.labelColor; return l;
}
static UIStackView *vp_row(NSArray<UIView *> *views) {
    UIStackView *r = [[UIStackView alloc] initWithArrangedSubviews:views]; r.axis = UILayoutConstraintAxisHorizontal; r.spacing = 10; r.alignment = UIStackViewAlignmentCenter; return r;
}
static UIStackView *vp_column(NSArray<UIView *> *views) {
    UIStackView *c = [[UIStackView alloc] initWithArrangedSubviews:views]; c.axis = UILayoutConstraintAxisVertical; c.spacing = 9; return c;
}
static void vp_fill_glass(UIVisualEffectView *g, UIStackView *content) {
    content.translatesAutoresizingMaskIntoConstraints = NO; [g.contentView addSubview:content];
    [NSLayoutConstraint activateConstraints:@[[content.leadingAnchor constraintEqualToAnchor:g.contentView.leadingAnchor constant:14],
        [content.trailingAnchor constraintEqualToAnchor:g.contentView.trailingAnchor constant:-14],
        [content.topAnchor constraintEqualToAnchor:g.contentView.topAnchor constant:11], [content.bottomAnchor constraintEqualToAnchor:g.contentView.bottomAnchor constant:-11]]];
}
static NSString *const kSlideSwitchKey = @"S2AVPadSlideSwitch";   // 滑动切换按键（App 级，全部游戏共用；缺省关）
- (UIStackView *)sliderRow:(NSString *)title low:(float)low high:(float)high value:(float)value id:(NSString *)identifier
                    changed:(SEL)changed commit:(SEL)commit slider:(UISlider * __strong *)out valueLabel:(UILabel * __strong *)valueOut {
    UILabel *name = vp_text_label(title, 13, NO); [name.widthAnchor constraintEqualToConstant:84].active = YES;
    UISlider *s = [UISlider new]; s.minimumValue = low; s.maximumValue = high; s.value = value; s.accessibilityIdentifier = identifier; s.accessibilityLabel = title;
    [s addTarget:self action:changed forControlEvents:UIControlEventValueChanged];
    [s addTarget:self action:commit forControlEvents:UIControlEventTouchUpInside | UIControlEventTouchUpOutside];
    UILabel *v = vp_text_label(@"", 12, YES); v.textAlignment = NSTextAlignmentRight; [v.widthAnchor constraintEqualToConstant:40].active = YES;
    *out = s; *valueOut = v; return vp_row(@[name, s, v]);
}
- (UIStackView *)switchRow:(NSString *)title note:(NSString *)note on:(BOOL)on id:(NSString *)identifier action:(SEL)action control:(UISwitch * __strong *)out {
    UILabel *name = vp_text_label(title, 13, NO); UILabel *sub = vp_text_label(note, 10.5, YES);
    UIStackView *texts = vp_column(@[name, sub]); texts.spacing = 2;
    UISwitch *sw = [UISwitch new]; sw.on = on; sw.accessibilityIdentifier = identifier; sw.accessibilityLabel = title;
    [sw addTarget:self action:action forControlEvents:UIControlEventValueChanged]; [sw setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    if (out) *out = sw; return vp_row(@[texts, sw]);
}
- (UIButton *)barButton:(NSString *)title tag:(NSInteger)tag color:(UIColor *)color bold:(BOOL)bold action:(SEL)action {
    UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem]; [b setTitle:title forState:UIControlStateNormal]; b.tag = tag;
    b.titleLabel.font = bold ? [UIFont boldSystemFontOfSize:15] : [UIFont systemFontOfSize:15]; if (color) [b setTitleColor:color forState:UIControlStateNormal];
    [b addTarget:self action:action forControlEvents:UIControlEventTouchUpInside]; return b;
}
- (void)beginEditing {
    if (_editing || _touchOnly || _settingsOpen) return;
    _editing = YES; _panelHidden = NO; [self clearTouches]; [_fade invalidate]; _fade = nil;
    s2a_pad_update(S2A_PAD_TOUCH, 0, 0, NULL);   // 编辑期间触屏源不可用：游戏收不到半截按键
    _drag = [NSMapTable strongToStrongObjectsMapTable]; _dragOffset = [NSMapTable strongToStrongObjectsMapTable];
    [self refreshScales];
    for (UILabel *l in _keys) { [l.layer removeAllAnimations]; l.hidden = NO; l.alpha = [self styleOf:l].hidden ? 0.35 : 1; l.layer.borderColor = vp_face().CGColor; }
    // 顶栏
    UIVisualEffectView *bar = vp_glass(0); bar.accessibilityIdentifier = @"vpad.edit"; _editBar = bar;
    UILabel *title = vp_text_label(S2AL(@"vpad.edit.title"), 15, NO); title.font = [UIFont boldSystemFontOfSize:15]; title.textAlignment = NSTextAlignmentCenter; title.tag = 1;
    UIButton *panel = [self barButton:S2AL(@"vpad.edit.hidePanel") tag:2 color:nil bold:NO action:@selector(togglePanel)]; panel.accessibilityIdentifier = @"vpad.edit.panel";
    UIButton *reset = [self barButton:S2AL(@"vpad.edit.resetAll") tag:3 color:UIColor.systemOrangeColor bold:NO action:@selector(editReset)]; reset.accessibilityIdentifier = @"vpad.edit.reset";
    UIButton *done = [self barButton:S2AL(@"common.done") tag:4 color:nil bold:YES action:@selector(editDone)]; done.accessibilityIdentifier = @"vpad.edit.done";
    for (UIView *v in @[title, panel, reset, done]) [bar.contentView addSubview:v];
    // 整体卡片
    UIVisualEffectView *card = vp_glass(14); card.accessibilityIdentifier = @"vpad.edit.global"; _card = card; UILabel *v0, *v1, *v2;
    UIStackView *rows = vp_column(@[
        vp_text_label(S2AL(@"vpad.edit.hint"), 11, YES),
        [self sliderRow:S2AL(@"vpad.edit.globalOpacity") low:0.2 high:1 value:_layoutStore.globalOpacity id:@"vpad.edit.globalAlpha" changed:@selector(globalChanged:) commit:@selector(globalCommit) slider:&_gAlpha valueLabel:&v0],
        [self sliderRow:S2AL(@"vpad.edit.globalSize") low:S2A_VPAD_SCALE_MIN high:S2A_VPAD_SCALE_MAX value:_layoutStore.globalScale id:@"vpad.edit.globalSize" changed:@selector(globalChanged:) commit:@selector(globalCommit) slider:&_gSize valueLabel:&v1],
        [self sliderRow:S2AL(@"vpad.idleOpacity") low:0 high:1 value:_layoutStore.idleKeyOpacity id:@"vpad.edit.idle" changed:@selector(idleChanged:) commit:@selector(idleCommit) slider:&_gIdle valueLabel:&v2],
        [self swatchRow],
        [self switchRow:S2AL(@"vpad.edit.slide") note:S2AL(@"vpad.edit.slide.note") on:[NSUserDefaults.standardUserDefaults boolForKey:kSlideSwitchKey] id:@"vpad.edit.slide" action:@selector(slideChanged:) control:NULL]]);
    _gAlphaValue = v0; _gSizeValue = v1; _gIdleValue = v2; vp_fill_glass(card, rows);
    [self addSubview:bar]; [self addSubview:card]; [self buildKeyPanel];
    if (_split) {
        _editScroll = [UIScrollView new]; _editScroll.accessibilityIdentifier = @"vpad.edit.scroll";
        _editScroll.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
        [self addSubview:_editScroll]; [_editScroll addSubview:card]; [_editScroll addSubview:_keyPanel];
    }
    [self refreshPanelValues]; [self setNeedsLayout];
    LOG("触屏布局：进入按键位置编辑（%s）", _layout.identifier.UTF8String);
}
- (UIStackView *)swatchRow {
    UILabel *name = vp_text_label(S2AL(@"vpad.edit.theme"), 13, NO); [name.widthAnchor constraintEqualToConstant:84].active = YES;
    NSMutableArray *views = [NSMutableArray arrayWithObject:name]; NSMutableArray *sw = [NSMutableArray array];
    static const CGFloat c[][3] = {{1, 1, 1}, {.35, .7, 1}, {1, .62, .25}, {.4, .9, .5}, {1, .55, .75}};   // 同 vp_theme；0 = 默认描线（白）
    NSArray *names = @[S2AL(@"vpad.edit.theme.0"), S2AL(@"vpad.edit.theme.1"), S2AL(@"vpad.edit.theme.2"), S2AL(@"vpad.edit.theme.3"), S2AL(@"vpad.edit.theme.4")];
    for (NSInteger i = 0; i < 5; i++) {
        UIButton *b = [UIButton buttonWithType:UIButtonTypeCustom]; b.tag = i; b.accessibilityLabel = [NSString stringWithFormat:S2AL(@"vpad.edit.theme.a11y"), names[i]];
        b.accessibilityIdentifier = [NSString stringWithFormat:@"vpad.edit.theme.%ld", (long)i];
        b.backgroundColor = [UIColor colorWithRed:c[i][0] green:c[i][1] blue:c[i][2] alpha:1]; b.layer.cornerRadius = 13; b.layer.borderColor = UIColor.systemBlueColor.CGColor;
        [b.widthAnchor constraintEqualToConstant:26].active = YES; [b.heightAnchor constraintEqualToConstant:26].active = YES;
        [b addTarget:self action:@selector(swatchTapped:) forControlEvents:UIControlEventTouchUpInside]; [views addObject:b]; [sw addObject:b];
    }
    [views addObject:[UIView new]]; _swatches = sw;
    UIStackView *r = vp_row(views); r.spacing = 8; return r;
}
- (void)refreshPanelValues {
    _gAlphaValue.text = [NSString stringWithFormat:@"%.2f", _gAlpha.value]; _gSizeValue.text = [NSString stringWithFormat:@"%.1fx", _gSize.value];
    _gIdleValue.text = [NSString stringWithFormat:@"%.0f%%", _gIdle.value * 100];
    for (UIButton *b in _swatches) { BOOL on = b.tag == _layoutStore.keyTheme; b.layer.borderWidth = on ? 3 : 0; b.accessibilityValue = on ? S2AL(@"vpad.a11y.selected") : nil; }
    _sizeValue.text = [NSString stringWithFormat:@"%.1fx", _sizeSlider.value]; _alphaValue.text = [NSString stringWithFormat:@"%.2f", _alphaSlider.value];
}
- (void)buildKeyPanel {
    UIVisualEffectView *g = vp_glass(14); g.hidden = YES; g.accessibilityIdentifier = @"vpad.edit.key"; _keyPanel = g; UILabel *v0, *v1;
    _keyTitle = vp_text_label(@"", 14, NO); _keyTitle.font = [UIFont boldSystemFontOfSize:14];
    UIStackView *size = [self sliderRow:S2AL(@"vpad.edit.size") low:S2A_VPAD_SCALE_MIN high:S2A_VPAD_SCALE_MAX value:1 id:@"vpad.edit.size" changed:@selector(panelChanged:) commit:@selector(panelCommit) slider:&_sizeSlider valueLabel:&v0];
    UIStackView *alpha = [self sliderRow:S2AL(@"vpad.edit.opacity") low:0.2 high:1 value:1 id:@"vpad.edit.alpha" changed:@selector(panelChanged:) commit:@selector(panelCommit) slider:&_alphaSlider valueLabel:&v1];
    _sizeValue = v0; _alphaValue = v1;
    UIStackView *hide = [self switchRow:S2AL(@"vpad.edit.hideKey") note:S2AL(@"vpad.edit.hideKey.note") on:NO id:@"vpad.edit.hide" action:@selector(hideChanged) control:&_hideSwitch];
    UIButton *resetKey = [UIButton buttonWithType:UIButtonTypeSystem]; [resetKey setTitle:S2AL(@"vpad.edit.resetKey") forState:UIControlStateNormal]; resetKey.accessibilityIdentifier = @"vpad.edit.key.reset";
    [resetKey addTarget:self action:@selector(resetSelectedKey) forControlEvents:UIControlEventTouchUpInside];
    UIButton *back = [UIButton buttonWithType:UIButtonTypeSystem]; [back setTitle:S2AL(@"vpad.edit.backToAll") forState:UIControlStateNormal]; back.accessibilityIdentifier = @"vpad.edit.key.back";
    [back addTarget:self action:@selector(deselectKey) forControlEvents:UIControlEventTouchUpInside];
    UIStackView *buttons = vp_row(@[resetKey, back]); buttons.distribution = UIStackViewDistributionFillEqually;
    vp_fill_glass(g, vp_column(@[_keyTitle, size, alpha, hide, buttons])); [self addSubview:g];
}
- (void)selectKey:(UILabel *)key {
    if (_selected != key) _editScroll.contentOffset = CGPointZero;
    _selected = key; _keyPanel.hidden = !key || _panelHidden; _card.hidden = key != nil || _panelHidden;
    for (UILabel *l in _keys) l.layer.borderWidth = l == key ? 3 : 1.5;   // 点中的键描粗边
    [self setNeedsLayout];
    if (!key) return;
    S2AVPadKeyStyle s = [self styleOf:key];
    _keyTitle.text = [NSString stringWithFormat:S2AL(@"vpad.edit.keyTitle"), key.text]; _sizeSlider.value = s.scale; _alphaSlider.value = s.opacity; _hideSwitch.on = s.hidden;
    [self refreshPanelValues]; [self setNeedsLayout];
}
- (void)deselectKey { [self selectKey:nil]; }
- (void)togglePanel {
    _panelHidden = !_panelHidden; [(UIButton *)[_editBar viewWithTag:2] setTitle:_panelHidden ? S2AL(@"vpad.edit.showPanel") : S2AL(@"vpad.edit.hidePanel") forState:UIControlStateNormal];
    [self selectKey:_selected];
}
- (void)resetSelectedKey {   // 只复位这个键的大小 / 透明度 / 隐藏，位置不动（位置在「全部重置」里回默认）
    if (!_selected) return; _sizeSlider.value = 1; _alphaSlider.value = 1; _hideSwitch.on = NO; [self applySelected:YES]; [self refreshPanelValues];
}
- (void)applySelected:(BOOL)persist {   // 改完当场生效：绕键中心缩放，不动位置；游戏继续跑
    if (!_selected) return;
    S2AVPadKeyStyle s = {_sizeSlider.value, _alphaSlider.value, _hideSwitch.on}; NSError *error;
    if (![_layoutStore setKeyStyle:s forKey:_selected.accessibilityLabel persist:persist error:&error]) { LOG("【红】按键外观保存失败：%s", error.localizedDescription.UTF8String); return; }
    NSUInteger i = [_keys indexOfObject:_selected]; CGRect f = [_layout frameForButton:_layout.buttons[i] safeRect:_safeRect]; CGPoint c = _selected.center;
    CGFloat g = _layoutStore.globalScale;
    _selected.bounds = CGRectMake(0, 0, f.size.width * s.scale * g, f.size.height * s.scale * g); _selected.center = c;
    _selected.alpha = s.hidden ? 0.35 : s.opacity * _layoutStore.globalOpacity; [self refreshScales]; [self refreshPanelValues];
}
- (void)panelChanged:(UISlider *)slider { (void)slider; [self applySelected:NO]; }
- (void)panelCommit { [self applySelected:YES]; }
- (void)hideChanged { [self applySelected:YES]; }
- (void)applyGlobal:(BOOL)persist {   // 整体大小 / 透明度：所有键当场跟着变，位置不动
    NSError *error;
    if (![_layoutStore setGlobalScale:_gSize.value opacity:_gAlpha.value persist:persist error:&error]) { LOG("【红】按键外观保存失败：%s", error.localizedDescription.UTF8String); return; }
    for (NSUInteger i = 0; i < _keys.count && i < _layout.buttons.count; i++) { UILabel *l = _keys[i]; CGPoint c = l.center; S2AVPadKeyStyle s = [self styleOf:l];
        CGRect f = [_layout frameForButton:_layout.buttons[i] safeRect:_safeRect]; l.bounds = CGRectMake(0, 0, f.size.width * s.scale * _gSize.value, f.size.height * s.scale * _gSize.value); l.center = c;
        l.alpha = s.hidden ? 0.35 : s.opacity * _gAlpha.value; }
    [self refreshScales]; [self refreshPanelValues];
}
- (void)globalChanged:(UISlider *)slider { (void)slider; [self applyGlobal:NO]; }
- (void)globalCommit { [self applyGlobal:YES]; }
- (void)idleChanged:(UISlider *)slider { (void)slider; [self refreshPanelValues]; }
- (void)idleCommit {   // 闲置透明度（App 级）：编辑时按键全亮，出了编辑、停手 3 秒后才看得到效果
    NSError *error; if (![_layoutStore setIdleKeyOpacity:_gIdle.value error:&error]) LOG("【红】闲置透明度保存失败：%s", error.localizedDescription.UTF8String);
    [self refreshPanelValues];
}
- (void)slideChanged:(UISwitch *)sw { [NSUserDefaults.standardUserDefaults setBool:sw.on forKey:kSlideSwitchKey]; }
- (void)swatchTapped:(UIButton *)b {
    NSError *error; if (![_layoutStore setKeyTheme:b.tag error:&error]) { LOG("【红】按键配色保存失败：%s", error.localizedDescription.UTF8String); return; }
    g_theme = b.tag;
    for (UILabel *l in _keys) { BOOL face = l.tag >= B_A && l.tag <= B_Y; l.textColor = face ? vp_face() : vp_text(); l.layer.borderColor = vp_face().CGColor; }
    [self refreshPanelValues];
}
- (void)endEditing {
    [_editScroll removeFromSuperview]; _editScroll = nil;
    _editing = NO; [_editBar removeFromSuperview]; _editBar = nil; [_card removeFromSuperview]; _card = nil; _drag = nil; _dragOffset = nil;
    [_keyPanel removeFromSuperview]; _keyPanel = nil; _selected = nil; _swatches = nil; [self refreshScales];
    for (UILabel *l in _keys) { l.layer.borderColor = vp_line().CGColor; l.layer.borderWidth = 1.5; }
}
- (void)editReset {   // 全部重置：外观回默认、切回内置默认布局（本款「我的布局」文件保留，同管理页的恢复默认），留在编辑里接着调
    NSError *error; [_layoutStore resetKeyStyles:&error]; g_theme = 0; [self endEditing];
    if (![_layoutStore selectIdentifier:S2AVPadLayoutDefaultIdentifier error:&error]) LOG("【红】触屏布局：全部重置失败：%s", error.localizedDescription.UTF8String);
    else { [_layoutStore markManual:nil]; LOG("触屏布局：本款游戏全部重置为默认按键位置与外观"); }
    // 重建的按键视图尺寸是 0，要经 layoutSubviews 按布局摆位；编辑中 layoutSubviews 不摆键（位置归手指），
    //   所以先在非编辑状态下当场排一次版再进编辑（11-09 维护者手测：原先直接进编辑，全部按键缩在左上角叠成一团）
    [self reloadLayout]; [self setNeedsLayout]; [self layoutIfNeeded]; [self beginEditing];
}
- (void)editDone {
    NSMutableDictionary *centers = [NSMutableDictionary dictionary];
    for (NSUInteger i = 0; i < _keys.count && i < _layout.buttons.count; i++)
        centers[_layout.buttons[i][@"id"]] = @[@(_keys[i].center.x), @(_keys[i].center.y)];
    NSError *error;
    S2AVPadLayout *mine = [_layout layoutWithButtonCenters:centers safeRect:_safeRect identifier:S2AVPadLayoutMineIdentifier name:S2AL(@"vpad.layout.mine") error:&error];
    BOOL ok = mine && [_layoutStore replaceLayout:mine error:&error] && [_layoutStore selectIdentifier:S2AVPadLayoutMineIdentifier error:&error];
    [self endEditing];
    if (ok) { [_layoutStore markManual:nil]; LOG("触屏布局：本款游戏的按键位置已保存（我的布局）"); }
    else {
        LOG("【红】触屏布局：保存按键位置失败：%s", error.localizedDescription.UTF8String);
        UIViewController *c = self.window.rootViewController;
        if (c && !c.presentedViewController) {
            UIAlertController *a = [UIAlertController alertControllerWithTitle:S2AL(@"vpad.error.positionsNotSaved") message:error.localizedDescription preferredStyle:UIAlertControllerStyleAlert];
            [a addAction:[UIAlertAction actionWithTitle:S2AL(@"common.ok") style:UIAlertActionStyleDefault handler:nil]]; [c presentViewController:a animated:YES completion:nil];
        }
    }
    [self reloadLayout];
}
- (void)layoutEditBar {
    if (!_editBar) return;
    CGRect g = self.safeAreaLayoutGuide.layoutFrame, B = self.bounds;
    BOOL compact = g.size.width < 520; CGFloat barH = compact ? 88 : 44;
    _editBar.frame = CGRectMake(0, 0, B.size.width, CGRectGetMinY(g) + barH); [self bringSubviewToFront:_editBar];
    CGFloat y = CGRectGetMinY(g), x0 = CGRectGetMinX(g) + 16, x1 = CGRectGetMaxX(g) - 16;
    UIView *panel = [_editBar viewWithTag:2], *reset = [_editBar viewWithTag:3], *done = [_editBar viewWithTag:4], *title = [_editBar viewWithTag:1];
    [panel sizeToFit]; [reset sizeToFit]; [done sizeToFit];
    panel.frame = CGRectMake(x0, y, MAX(panel.bounds.size.width, 72), barH); reset.frame = CGRectMake(CGRectGetMaxX(panel.frame) + 18, y, MAX(reset.bounds.size.width, 72), barH);
    done.frame = CGRectMake(x1 - MAX(done.bounds.size.width, 56), y, MAX(done.bounds.size.width, 56), barH); title.frame = CGRectMake(CGRectGetMidX(g) - 90, y, 180, barH);
    if (compact) {
        title.frame = CGRectMake(x0, y, x1 - x0, 44);
        CGFloat w = (x1 - x0) / 3;
        panel.frame = CGRectMake(x0, y + 44, w, 44); reset.frame = CGRectMake(x0 + w, y + 44, w, 44); done.frame = CGRectMake(x0 + 2 * w, y + 44, w, 44);
    }
    if (_editScroll) {
        UIView *panelView = _selected ? _keyPanel : _card;
        CGRect area = _selected ? _safeRect : CGRectIntersection(g, s2a_ios_game_area());
        CGFloat top = _selected ? CGRectGetMinY(area) + 8 : MAX(CGRectGetMinY(area), y + barH) + 10;
        CGFloat width = MAX(0, MIN(_selected ? 300 : 340, area.size.width - 32));
        CGSize size = [panelView systemLayoutSizeFittingSize:CGSizeMake(width, 0) withHorizontalFittingPriority:UILayoutPriorityRequired verticalFittingPriority:UILayoutPriorityFittingSizeLevel];
        CGFloat height = MAX(0, MIN(size.height, CGRectGetMaxY(area) - top - 8));
        CGFloat x = CGRectGetMidX(area) - width / 2, py = top;
        if (_selected) {
            CGRect key = [_controls convertRect:_selected.frame toView:self];
            x = CGRectGetMidX(key) > CGRectGetMidX(area) ? CGRectGetMinX(key) - 14 - width : CGRectGetMaxX(key) + 14;
            x = MAX(CGRectGetMinX(area) + 8, MIN(CGRectGetMaxX(area) - 8 - width, x));
            py = MAX(top, MIN(CGRectGetMaxY(area) - 8 - height, CGRectGetMidY(key) - height / 2));
        }
        _editScroll.frame = CGRectMake(x, py, width, height); _editScroll.hidden = _panelHidden;
        panelView.frame = CGRectMake(0, 0, width, size.height); _editScroll.contentSize = panelView.bounds.size;
        [self bringSubviewToFront:_editScroll]; [self bringSubviewToFront:_editBar];
        return;
    }
    // 整体卡片：屏幕中上，顶栏下方
    CGFloat cw = MIN(340, g.size.width - 32); CGSize cs = [_card systemLayoutSizeFittingSize:CGSizeMake(cw, 0) withHorizontalFittingPriority:UILayoutPriorityRequired verticalFittingPriority:UILayoutPriorityFittingSizeLevel];
    _card.frame = CGRectMake(CGRectGetMidX(g) - cw / 2, y + barH + 10, cw, MIN(cs.height, CGRectGetMaxY(g) - y - barH - 20)); [self bringSubviewToFront:_card];
    // 单键面板：贴着选中的键，放在键的另一侧（键在右半边就放左边），不挡住它
    CGFloat pw = MIN(300, g.size.width - 32); CGSize ps = [_keyPanel systemLayoutSizeFittingSize:CGSizeMake(pw, 0) withHorizontalFittingPriority:UILayoutPriorityRequired verticalFittingPriority:UILayoutPriorityFittingSizeLevel];
    if (_selected) {
        CGRect k = _selected.frame; BOOL right = CGRectGetMidX(k) > CGRectGetMidX(g);
        CGFloat px = right ? CGRectGetMinX(k) - 14 - pw : CGRectGetMaxX(k) + 14; px = MAX(CGRectGetMinX(g) + 8, MIN(CGRectGetMaxX(g) - 8 - pw, px));
        CGFloat py = CGRectGetMidY(k) - ps.height / 2; py = MAX(y + barH + 8, MIN(CGRectGetMaxY(g) - 8 - ps.height, py));
        _keyPanel.frame = CGRectMake(px, py, pw, ps.height);
    }
    [self bringSubviewToFront:_keyPanel];
}
- (void)openLayouts {
    UIViewController *controller = self.window.rootViewController;
    if (!controller || _settingsOpen) return;
    controller = s2a_top_presenter(controller);
    _settingsOpen = YES; [self clearTouches];
    __weak S2AVPadView *weakSelf = self;
    S2AVPadSettings *settings = [[S2AVPadSettings alloc] initWithStore:_layoutStore current:_layout changed:^{
        S2AVPadView *view = weakSelf; if (!view) return;
        [view->_layoutStore markManual:nil]; view->_autoTouch = 0;   // 设置里选方案 = 玩家手动选过，自动切的本次覆盖作废
        [view reloadLayout];
    } closed:^{
        S2AVPadView *view = weakSelf; if (!view) return;
        view->_settingsOpen = NO; [view clearTouches]; [view wake];
    }];
    UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:settings];
    navigation.modalInPresentation = YES;
    [controller presentViewController:navigation animated:YES completion:nil];
}
// 外接键盘改键页（keyboard_settings.m，#1869）：同 openLayouts，开着时触屏输入停住
- (void)openKeyboard {
    UIViewController *controller = self.window.rootViewController;
    if (!controller || _settingsOpen) return;
    controller = s2a_top_presenter(controller);
    _settingsOpen = YES; [self clearTouches];
    __weak S2AVPadView *weakSelf = self;
    [controller presentViewController:s2a_ios_keyboard_settings(^{
        S2AVPadView *view = weakSelf; if (!view) return;
        view->_settingsOpen = NO; [view clearTouches]; [view wake];
    }) animated:YES completion:nil];
}
// 分配玩家面板（player_assign.m）：同 openKeyboard，开着时触屏输入停住
- (void)openPlayerAssign {
    UIViewController *controller = self.window.rootViewController;
    if (!controller || _settingsOpen) return;
    controller = s2a_top_presenter(controller);
    _settingsOpen = YES; [self clearTouches];
    __weak S2AVPadView *weakSelf = self;
    [controller presentViewController:s2a_ios_player_assign(^{
        S2AVPadView *view = weakSelf; if (!view) return;
        view->_settingsOpen = NO; [view clearTouches]; [view wake];
    }) animated:YES completion:nil];
}
- (void)setSettingsOpen:(BOOL)open {
    _settingsOpen = open; [self clearTouches]; if (!open) [self wake];
}
// 审计 P1-3：游戏启用了触屏（C# InputPump 读 Hid.Touchscreen.Active 后经 s2a_vpad_touch_wanted 转告）而当前是按键方案时，提示一次怎么切到「仅触屏操作」（本 App 只提示一次）。
//   两套方案保持互斥、不做「又有按键又透传」：默认布局左右半屏空白处都是浮动摇杆的激活区，按键以外没有空地可透传，透传就等于推摇杆时游戏也收到点按；
//   很多游戏开机就启用触屏、分不出真用不用，所以只提示、不自动切。自动化局不提示
//   11-04 维护者（一款第一方益智游戏标题页只认触屏）曾在屏幕上方常驻「键 / 触」切换钮；11-09 维护者 删掉，切换在齿轮菜单「按键布局」（点开即到，不再藏得深）；
//   提示条（本 App 只提示一次）带「切到触屏」按钮，一点就切。切换与持久化在 vpad_layout.m setTouchOnly:（单测 t_vpad_toggle）
- (void)offerTouchHint {
    _touchWanted = YES;
    if (s2a_unattended()) return;
    LOG("触屏布局：游戏启用了触屏（当前 %s）", _touchOnly ? "触屏" : "按键");
    NSUserDefaults *u = NSUserDefaults.standardUserDefaults;
    if (_touchOnly || [u boolForKey:kTouchHintKey]) return;
    // 等 3 秒再定弹不弹：游戏常先启用触屏（ActivateTouchScreen）、再声明触屏配置（SetTouchScreenConfiguration → 一次成功线的自动切，
    //   ios/touch_config.m），一款第一方益智游戏就是这样。3 秒后已是仅触屏（被自动切了）就不弹「切到触屏」，也不记「提示过」，免得两条依次弹
    __weak S2AVPadView *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        S2AVPadView *view = weakSelf; if (!view || view->_touchOnly) { if (view) LOG("触屏布局：3 秒内已切到仅触屏（自动切），不弹「切到触屏」"); return; }
        [u setBool:YES forKey:kTouchHintKey];
        if (s2a_dprompt_ask) s2a_dprompt_ask(S2APICK(S2A_DPROMPT_VPAD_TOUCH_TITLE), S2APICK(S2A_DPROMPT_VPAD_TOUCH_BODY), S2APICK(S2A_DPROMPT_VPAD_TOUCH_ACCEPT), S2APICK(S2A_DPROMPT_VPAD_TOUCH_DECLINE), 0, 15, ^(BOOL accept) {
            LOG("触屏布局：提示条 %s", accept ? "点了「切到触屏」" : "没切（先不用 / 超时）");
            if (accept) [weakSelf setTouchOnly:YES source:S2AVPadTouchSession why:@"提示条"];   // 只这一局：下次开局仍是存下的方案
        });
        else if (s2a_dprompt_notice) s2a_dprompt_notice(S2APICK(S2A_DPROMPT_VPAD_TOUCH_TITLE), S2APICK(S2A_DPROMPT_VPAD_TOUCH_BODY), 0, 15);
    });
}
- (BOOL)touchOnly { return _touchOnly; }
// 切换方案（齿轮「显示 / 隐藏按键」/ 提示条 / s2a_vpad_set_touch_only 共用；主线程）：返回 1 真切了、0 没变（或自动切遇到玩家手动选过）、-1 写盘失败（保持原方案）
//   三种来源的判定在 vpad_layout.m switchTouchOnly:source:session:（单测 t_vpad_touch_switch）：Saved 持久化 + 记手动、清本局覆盖；
//   Session（提示条）只这一局、手动选过也照切；Auto（游戏声明触屏配置）玩家手动选过就不切，否则只这一局
- (int)setTouchOnly:(BOOL)on source:(S2AVPadTouchSwitch)source why:(NSString *)why {
    NSError *error; int r = [_layoutStore switchTouchOnly:on source:source session:&_autoTouch error:&error];
    if (r < 0) { LOG("【红】触屏布局：切到%s失败（%s）：%s", on ? "触屏" : "按键", why.UTF8String, error.localizedDescription.UTF8String); [self reloadLayout]; return -1; }
    if (!r && source == S2AVPadTouchAuto && _layoutStore.manualChosen) { LOG("触屏布局：自动切到%s跳过（玩家手动选过方案；%s）", on ? "触屏" : "按键", why.UTF8String); return 0; }
    [self reloadLayout];
    if (r) LOG("触屏布局：切到%s（%s，%s）", _touchOnly ? "仅触屏操作" : "按键布局", why.UTF8String,
               source == S2AVPadTouchSaved ? "手动、已保存" : source == S2AVPadTouchSession ? "手动、只这一局" : "自动、只这一局");
    return r;
}
- (NSString *)layoutName {
    return _touchOnly ? S2AL(@"vpad.layout.touch") : _usingDefault && ![_layout.identifier isEqualToString:S2AVPadLayout2DIdentifier] ? S2AL(@"vpad.layout.buttons") : _layout.displayName;
}
- (UIViewController *)layoutController {
    __weak S2AVPadView *weakSelf = self;
    S2AVPadLayoutStore *store=_layoutStore; CGRect safe=[self layoutSafeRect]; BOOL split=_split;
    S2AVPadSettings *settings = [[S2AVPadSettings alloc] initWithStore:_layoutStore current:_layout changed:^{
        [weakSelf reloadLayout];
    } closed:nil];
    settings.embeddedInSettings = YES;
    settings.editRequested = ^{ [weakSelf beginEditing]; };
    settings.stickModeChanged = ^{ [weakSelf stickModeChanged]; };
    settings.currentLayout = ^S2AVPadLayout *{
        S2AVPadView *view=weakSelf;
        if (view && view->_split==split) return view->_layout;
        return [store selectedLayout:nil] ?: ([store.selectedIdentifier isEqualToString:S2AVPadLayout2DIdentifier] ? [S2AVPadLayout twoDForSafeRect:safe] : [S2AVPadLayout defaultForSafeRect:safe split:split]);
    };
    return settings;
}
- (void)layoutSubviews {
    [super layoutSubviews];
    S2APlayLayout l=s2a_ios_play_layout();
    BOOL modeChanged=l.split!=_split;
    if (modeChanged) {
        if (_editing) [self endEditing];
        _split=l.split;
        _layoutStore=[[S2AVPadLayoutStore alloc] initWithDirectory:_layoutDirectory settingsDirectory:_settingsDirectory split:_split];
        [self reloadLayout];
    }
    CGRect safe = [self layoutSafeRect];
    _controls.frame=_split?safe:self.bounds; _controls.bounds=_controls.frame; _controls.clipsToBounds=_split;
    if (_split) {
        CGRect gap=CGRectIntersection(safe,l.division);
        if (!CGRectIsNull(gap) && !CGRectIsEmpty(gap)) {
            UIBezierPath *path=[UIBezierPath bezierPathWithRect:safe]; [path appendPath:[UIBezierPath bezierPathWithRect:gap]];
            CAShapeLayer *mask=[CAShapeLayer layer]; mask.path=path.CGPath; mask.fillRule=kCAFillRuleEvenOdd; _controls.layer.mask=mask;
        } else _controls.layer.mask=nil;
    } else _controls.layer.mask=nil;
    {   // 设置入口放安全区左上角；折叠屏内屏圆角比安全区报的大、又有开孔，四周再让 20 点（短边 ≥ 500 点才算大屏）
        CGRect g = self.safeAreaLayoutGuide.layoutFrame; CGFloat inset = MIN(self.bounds.size.width, self.bounds.size.height) >= 500 ? 20 : 4;
        _gear.frame = CGRectMake(CGRectGetMinX(g) + inset, CGRectGetMinY(g) + inset, 36, 36); _gear.hidden = _editing; [self bringSubviewToFront:_gear];
        _reportBtn.frame = CGRectOffset(_gear.frame, 36 + 8, 0); _reportBtn.hidden = _editing; [self bringSubviewToFront:_reportBtn];   // 齿轮右边 8 点
        if (_snapBtn) { _snapBtn.frame = CGRectMake(CGRectGetMaxX(g) - inset - 36, CGRectGetMinY(g) + inset, 36, 36); _snapBtn.hidden = _editing; [self bringSubviewToFront:_snapBtn]; } }
    if (!CGRectEqualToRect(_safeRect, safe) || !CGRectEqualToRect(_lastBounds, self.bounds) || !CGRectEqualToRect(_division,l.division)) {
        if (_editing) [self endEditing];   // 转屏 / 安全区变了：拖到一半的位置按旧几何算，放弃
        [self clearTouches]; _safeRect = safe; _lastBounds = self.bounds; _division=l.division;
        if (_usingDefault) { _layout = [self builtinLayout:safe]; [self rebuildKeys]; }
        [self wake];
    }
    [self layoutEditBar];
    if (_editing) return;   // 编辑中按键位置由手指决定，不按布局重摆
    CGFloat unit = MIN(safe.size.width, safe.size.height);
    for (NSUInteger i = 0; i < _keys.count; i++) {
        NSDictionary *button = _layout.buttons[i]; UILabel *key = _keys[i];
        CGFloat scale = [self styleOf:key].scale * _layoutStore.globalScale;
        key.frame = [_layout frameForButton:button safeRect:safe avoiding:_split?_division:CGRectNull scale:scale];
        key.layer.cornerRadius = MIN([button[@"cornerRadius"] doubleValue] * unit, MIN(key.bounds.size.width, key.bounds.size.height) / 2);
    }
    // 截图测试开关（按下态不经 XCTest 也能在真机截到）：S2A_VPAD_TEST_PRESSED=A,X,ZR,UP… 把这些键画成按下态，下一次真触屏即恢复
    const char *testPressed = getenv("S2A_VPAD_TEST_PRESSED");
    if (testPressed && *testPressed) { NSArray *ids = [@(testPressed) componentsSeparatedByString:@","];
        for (UILabel *key in _keys) if ([ids containsObject:key.accessibilityLabel]) vp_fill(key, YES); }
    // 没有摇杆的布局（2D）：两边激活区清空、圈收起，左右半屏都不再起摇杆
    for (int i = 0; i < 2; i++) { _activation[i] = CGRectNull; _radius[i] = 0; if (!_stick[i] && !_ringDrag[i]) [self restStick:i]; }
    for (NSDictionary *stick in _layout.sticks) {
        int side = [stick[@"id"] isEqualToString:@"left"] ? 0 : 1;
        _activation[side] = [_layout activationForStick:stick safeRect:safe]; _radius[side] = [_layout radiusForStick:stick safeRect:safe] * _layoutStore.globalScale;
        _ring[side].alpha = _knob[side].alpha = vp_opacity() * _layoutStore.globalOpacity;
        if (!_stick[side] && !_ringDrag[side]) [self restStick:side];
        _ring[side].bounds = CGRectMake(0, 0, 2 * _radius[side] + 4, 2 * _radius[side] + 4); _ring[side].layer.cornerRadius = _radius[side] + 2;
        CGFloat knob = _radius[side] * 52 / 60; _knob[side].bounds = CGRectMake(0, 0, knob, knob); _knob[side].layer.cornerRadius = knob / 2;
    }
}
// 与 layoutSubviews 摆键同一份几何（frameForButton + _safeRect），取键逻辑在 vpad_layout.m buttonAt:（单测 t_vpad_stick_press）
- (int)keyAt:(CGPoint)p {
    if (!_keys.count) return -1;
    NSString *identifier = [_layout buttonAt:p safeRect:_safeRect slop:kHit avoiding:_split?_division:CGRectNull nearest:_split scales:_scales];
    return identifier ? (int)[button_ids() indexOfObject:identifier] : -1;
}
// 手指不动时没有触屏事件：到期时间变了才重排定时器，推摇杆的连续事件不反复建
- (void)armHoldLock {
    double due = S2AVPadHoldLockDeadline(&_holdLock);
    if (due == _holdLockDue) return;
    [_holdLockTimer invalidate]; _holdLockTimer = nil; _holdLockDue = due;
    if (due <= 0) return;
    __weak S2AVPadView *weakSelf = self;
    _holdLockTimer = [NSTimer scheduledTimerWithTimeInterval:MAX(0, due - CACurrentMediaTime()) repeats:NO block:^(NSTimer *t) { (void)t;
        S2AVPadView *view = weakSelf; if (!view) return;
        view->_holdLockTimer = nil; view->_holdLockDue = 0; [view publish]; }];
}
- (void)publish {
    if (self.hidden || !_inputEnabled || _settingsOpen || _editing || atomic_load(&_screenLocked)) return;
    uint32_t held = 0; for (NSNumber *n in _held.objectEnumerator) if (n.intValue >= kDpadHeld) held |= dpad_bits(n.intValue - kDpadHeld); else if (n.intValue >= 0) held |= 1u << n.intValue;
    uint32_t lockChanged = S2AVPadHoldLockStep(&_holdLock, held, kHoldLockKeys, CACurrentMediaTime(), _layoutStore.holdLockEnabled && !_touchOnly);
    uint32_t b = _stickPress | held | _holdLock.locked;
    int32_t axes[4]; for (int i = 0; i < 4; i++) axes[i] = _ax[i];
    s2a_pad_update(S2A_PAD_TOUCH, 1, b, axes);
    for (UILabel *l in _keys) { vp_fill(l, b >> l.tag & 1); vp_lock(l, _layoutStore.holdLockEnabled, _holdLock.locked >> l.tag & 1); }
    // pad_update 已释放输入锁；UIKit 反馈只在主线程触屏事件上运行，不进入 HID / 游戏震动链。
    uint8_t active = (_stick[0] ? 1 : 0) | (_stick[1] ? 2 : 0);
    uint8_t edges = (_stickTravel[0] >= 1 ? 1 : 0) | (_stickTravel[1] >= 1 ? 2 : 0);
    BOOL pulse = S2AVPadHapticStep(&_hapticState, b, active, edges, _layoutStore.hapticFeedbackEnabled && !_touchOnly);
    if (pulse || (lockChanged && _layoutStore.hapticFeedbackEnabled)) {
        if (!_impactFeedback) _impactFeedback = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight];
        [_impactFeedback impactOccurred]; [_impactFeedback prepare];
    }
    if (lockChanged) [self wake];
    [self armHoldLock];
}
// 碰屏恢复按键高亮；闲置 3 秒后降至玩家设定的最低透明度（缺省 25%）。
- (void)wake {
    if (self.hidden || _touchOnly || _editing) return;   // 纯触屏没有要显示 / 淡出的按键；编辑中按键常亮
    [_fade invalidate]; for (UILabel *l in _keys) {
        [l.layer removeAnimationForKey:@"opacity"];
        l.alpha = _holdLock.locked >> l.tag & 1 ? 1 : [self keyAlpha:l active:YES];   // 锁定的键不淡出，闭锁标记始终看得清
    }
    _fade = [NSTimer scheduledTimerWithTimeInterval:3 repeats:NO block:^(NSTimer *t) { (void)t;
        if (self->_held.count) { [self wake]; return; }
        [UIView animateWithDuration:0.4 animations:^{ for (UILabel *l in self->_keys) if (!(self->_holdLock.locked >> l.tag & 1)) l.alpha = [self keyAlpha:l active:NO]; }]; }];
}
- (void)setInputEnabled:(BOOL)enabled {
    S2A_MAIN_ONLY("-[S2AVPadView setInputEnabled:]");
    BOOL hide = !enabled && !_touchOnly;   // 纯触屏模式下接了实体手柄也留着这一层：手指和手柄是两条独立输入
    if (_inputEnabled == enabled && self.hidden == hide) return;
    _inputEnabled = enabled; [self clearTouches];
    for (UILabel *key in _keys) [key.layer removeAllAnimations];
    self.userInteractionEnabled = enabled || _touchOnly; self.hidden = hide; self.accessibilityElementsHidden = hide;
    if (enabled) { [self publish]; [self wake]; }
    LOG("触屏手柄：%s", enabled ? "恢复" : "隐藏并清空触点");
}
// 游戏画面在屏幕上的矩形：与上屏层（graphics/metal/gal_present.m:183 的 dst_rect）同一套算式——
//   呈现参数取渲染层这一帧的真值，同一套 fminf、同一套「截断后差不到一像素就铺满」（真机 2868×1320 出图
//   1564×720 时 W·rx = 2867.35，不补这一条右侧留一列黑）。两边算出同一个矩形，触点才不会差半格。
// 算式放在「像素」域里做（bounds × nativeScale，与 gal_ios_layer.m 给图层设的 drawableSize 同一份）：
//   铺满阈值是「1 像素」，在点域里写 1.0 就是 1 点 = 3 像素，3x 屏上会比上屏层更容易判满屏（iPhone 16/15
//   2556×1179 出图 1560×720：上屏 2554 宽两侧各 1 px，点域算成整宽）——差 2 px，换设备不必赌这一下。
// 顺手记下这一帧的真实出图尺寸（g_src_w/g_src_h）：触点坐标空间就是它，见 switchPoint。
- (CGRect)gameRect {
    if (s2a_direct_out_rect) { CGRect r=s2a_direct_out_rect(); if (!CGRectIsEmpty(r)) return r; }
    CGRect b = s2a_ios_game_area(); if (CGRectIsEmpty(b)) b=self.bounds;
    if (b.size.width <= 0 || b.size.height <= 0) return CGRectZero;
    int32_t iw = 0, ih = 0; float ax = 0, ay = 0; int32_t st = 0;
    BOOL have = nxgal_present_frame && nxgal_present_frame(&iw, &ih, &ax, &ay, &st);
    if (have) { g_src_w = iw; g_src_h = ih; }
    // 直连模式渲染层不给出图（nxgal_present_frame 只有通用出图层有）：直连上屏的画面比例 = 出图层当前的出图比例（host_adapt.m g_out_a：放宽 2346:1080 铺满、
    //   窄屏加高 1920:屏高、宽屏没生效 / 玩家选回原生 16:9 后 16:9 居中带黑边）。原先一律按屏幕宽 : 1080，后两种情况落点偏（审计 P1-79）；还没挂层时照旧按屏幕宽 : 1080
    else if (s2a_direct_out_aspect && s2a_direct_out_aspect() > 0) { ax = (float)s2a_direct_out_aspect(); ay = 1; st = 0; have = YES; }
    //   装载前（多款容器停在游戏库、单款加载页）不问屏幕宽：本款宽不宽要装载后才判得了，装载前按拉伸铺满（这时还没有游戏画面）
    else { int sw = s2a_screen_w_after_load ? s2a_screen_w_after_load() : 0; if (sw > 0) { ax = (float)sw; ay = 1080; st = 0; have = YES; } }
    BOOL stretched = !have || st || !(ax > 0) || !(ay > 0);   // 还没出过图 / 比例缺失：按满屏
    CGFloat s = self.window.screen.nativeScale ?: UIScreen.mainScreen.nativeScale;
    if (s <= 0) s = 1;
    CGFloat W = MAX(1, round(b.size.width * s)), H = MAX(1, round(b.size.height * s));   // 与 drawableSize 同值
    CGFloat rx = stretched ? 1.0 : MIN(1.0, H * ax / (W * ay));
    CGFloat ry = stretched ? 1.0 : MIN(1.0, W * ay / (H * ax));
    CGFloat dw = W * rx, dh = H * ry;
    if (W - dw < 1.0) dw = W;
    if (H - dh < 1.0) dh = H;
    dw = MAX(trunc(dw), 1), dh = MAX(trunc(dh), 1);   // 上屏层是 int 截断
    CGFloat ox = trunc((W - dw) / 2), oy = trunc((H - dh) / 2);                        // 整数除 2 居中
    CGRect r = CGRectMake(b.origin.x + ox / s, b.origin.y + oy / s, dw / s, dh / s);   // 换回点给 UIKit
    { static CGRect last; static int lw, lh;   // 画面矩形或出图尺寸变了才记一行（查触摸对不上用，不刷屏）
      if (!CGRectEqualToRect(r, last) || lw != g_src_w || lh != g_src_h) {
        last = r; lw = g_src_w; lh = g_src_h;
        LOG("触屏：游戏画面 %.0fx%.0f@%.0f,%.0f 像素（画布 %.0fx%.0f，出图 %dx%d，%s）", dw, dh, ox, oy,
            W, H, g_src_w, g_src_h, stretched ? "拉伸铺满" : "按出图比"); } }
    return r;
}
// 触屏真值一行（g_hud_on 打开时）：手指点 / 发出的触点 / 画面矩形 / 出图尺寸全在一行里。
// 只读不拦触摸；对不上时截一张图就能算出该改哪个数，不必让玩家做标定。
- (void)refreshTouchHud {
    if (!g_hud_on) { [_hud removeFromSuperview]; _hud = nil; }
}
- (void)hudLine:(NSString *)t {
    if (!g_hud_on) { return; }
    if (!_hud) {
        _hud = [[UILabel alloc] init];
        _hud.font = [UIFont monospacedSystemFontOfSize:11 weight:UIFontWeightMedium];
        _hud.textColor = UIColor.whiteColor; _hud.backgroundColor = [UIColor colorWithWhite:0 alpha:0.6];
        _hud.numberOfLines = 3; _hud.textAlignment = NSTextAlignmentCenter;
        _hud.layer.cornerRadius = 4; _hud.clipsToBounds = YES; _hud.userInteractionEnabled = NO;
        [self addSubview:_hud];
    }
    _hud.text = t;
    CGSize sz = [_hud sizeThatFits:CGSizeMake(MAX(self.bounds.size.width - 24, 120), 1e9)];
    _hud.bounds = CGRectMake(0, 0, sz.width + 14, sz.height + 8);
    _hud.center = CGPointMake(CGRectGetMidX(self.bounds), self.bounds.size.height - sz.height / 2 - 16);
}
// 视图点 → 游戏像素。落在画面外返回 (-1,-1)：那里游戏自己的触屏也收不到。
// 分母 = 游戏这一帧真实出图尺寸（g_src_w/g_src_h，gameRect 从渲染层取的那组，除以渲染倍率）：
//   游戏把触点归一化时用的就是自己的画布尺寸，所以「画面内比例 × 画布尺寸」是恒等式，与它按哪个分辨率出图、
//   屏幕是 16:9 还是 19.5:9 还是 4:3、渲染倍率设多少都无关（倍率只乘宿主侧纹理，见 g_res_scale）。
//   不再用「显示宽 1564」：那只在游戏真按显示分辨率出图时成立；出图还是 1280 时按 1564 发会整体放大 22%。
- (CGPoint)switchPoint:(CGPoint)p {
    CGRect g = [self gameRect];
    if (p.x < CGRectGetMinX(g) || p.x > CGRectGetMaxX(g) || p.y < CGRectGetMinY(g) || p.y > CGRectGetMaxY(g)) return CGPointMake(-1, -1);
    int bw = g_src_w, bh = g_src_h;
    // 游戏不知道宽屏（第二层没开：宿主第三层整套放宽或根本没放宽）：游戏按 Switch 触摸屏固定的 1280×720 读触点，宿主把它 16:9 的界面画布
    //   横向拉满整个画面，所以「画面内比例 × 1280」就是游戏坐标（11-02 测试设备2 牧场物语：直连模式渲染层不给出图尺寸，退回显示宽 1564，
    //   手指在画面 68% 处发成 1069、游戏读成 1069/1280 = 84% 处，纯触屏模式一下都点不中；维护者 照片里底部图例贴在屏宽约 93% 处，即 1280 拉满全宽）。
    //   游戏自己出宽图（第二层，s2a_widen_game）时游戏的画布本来就宽，照旧按真实出图 / 显示宽（11-01 银河 2 宽屏局按 1280 点 OK 落到左边即这一类）
    if (!(s2a_widen_game && s2a_widen_game())) { bw = 1280; bh = 720; }
    else if (bw > 0 && bh > 0) { float k = g_res_scale(); if (k != 1.0f) { bw = (int)lroundf(bw / k); bh = (int)lroundf(bh / k); } }
    else if (s2a_game_canvas) s2a_game_canvas(&bw, &bh);   // 渲染层没给（直连模式 / 还没出第一帧）：按游戏画布（宽、高都按屏比，审计 P1-92）   // 渲染层没给（直连模式 / 还没出第一帧）：退回显示宽
    CGFloat x = (p.x - CGRectGetMinX(g)) / MAX(g.size.width, 1) * bw;
    CGFloat y = (p.y - CGRectGetMinY(g)) / MAX(g.size.height, 1) * bh;
    return CGPointMake(MIN(bw - 1, MAX(0, x)), MIN(bh - 1, MAX(0, y)));
}
// HID 线程每帧调一次。返回触点个数（≤ 16）；attributes 用 TouchAttribute（1 = Start、2 = End、0 = 无）。
// 只有「触屏直通」方案才写触点：虚拟按键方案（含默认布局）整层吃掉触摸，游戏收不到任何触点——
//   否则手指去按 A / 摇杆时会被当成点按，游戏里的按钮跟着误触发。
- (int)readTouches:(int32_t *)xy attributes:(uint32_t *)attributes {
    @synchronized(self) {
        // 不碰 UIKit（hidden 之类）——这是 HID 线程。暂停期间不留半截触点，免得恢复后补发一帧 End。
        if (_settingsOpen || (!_touchOnly && !_pointerSlots) || atomic_load(&_screenLocked)) { for (int i = 0; i < 16; i++) _slotState[i] = 0; _pointerSlots = 0; return 0; }
        int n = 0;
        for (int i = 0; i < 16; i++) {
            if (_slotState[i] == 0) continue;
            xy[2 * n] = _slotX[i]; xy[2 * n + 1] = _slotY[i];
            if (_slotState[i] == 2) { attributes[n] = 2u; _slotState[i] = 0; _pointerSlots &= (uint16_t)~(1u << i); }
            else { attributes[n] = _slotStart[i] ? 1u : 0u; _slotStart[i] = NO; }
            n++;
        }
        return n;
    }
}
// 纯触屏：一根手指占一个固定槽位。落在黑边上的按下不建槽（游戏那边同样收不到），后续 move / end 自然忽略。
- (void)beginSlot:(UITouch *)t at:(CGPoint)p {
    CGPoint s = [self switchPoint:p];
    if (_hud || g_hud_on) {
        CGRect g = [self gameRect];
        float k = g_res_scale();
        [self hudLine:[NSString stringWithFormat:S2AL(@"vpad.hud.touch"),
                  g_src_w, g_src_h, k == 1.0f ? S2AL(@"vpad.hud.touchSpace") : S2AL(@"vpad.hud.touchSpaceScaled"), k, g.size.width, g.size.height, g.origin.x, g.origin.y, p.x, p.y, s.x, s.y,
                  self.bounds.size.width, self.bounds.size.height]];
    }
    { static int n; if (n++ < 8) {   // 前 8 次按下各记一行：真机上触点对不上时有据可查（不刷屏）
        if (s.x < 0) { CGRect g = [self gameRect]; LOG("触屏：手指 %.0f,%.0f 在画面 %.0fx%.0f@%.0f,%.0f 外 → 丢弃", p.x, p.y, g.size.width, g.size.height, g.origin.x, g.origin.y); }
        else LOG("触屏：手指 %.0f,%.0f → 触点 %.0f,%.0f（出图 %dx%d × %g）", p.x, p.y, s.x, s.y, g_src_w, g_src_h, g_res_scale()); } }
    if (s.x < 0) return;
    int slot = -1;
    for (int i = 0; i < 16 && slot < 0; i++) if (_slotState[i] == 0) slot = i;
    for (int i = 0; i < 16 && slot < 0; i++) if (_slotState[i] == 2) slot = i;   // 槽满：挤掉一个已经抬手、还没发完 End 的
    if (slot < 0) return;
    @synchronized(self) {
        _slotX[slot] = (int32_t)lround(s.x); _slotY[slot] = (int32_t)lround(s.y);
        _slotState[slot] = 1; _slotStart[slot] = YES;
    }
    [_slot setObject:@(slot) forKey:t];
    [self publish];
}
- (void)moveSlot:(UITouch *)t at:(CGPoint)p {
    NSNumber *n = [_slot objectForKey:t]; if (!n) return;
    int slot = n.intValue; CGPoint s = [self switchPoint:p]; if (s.x < 0) return;   // 拖到黑边上：停在最后一点
    @synchronized(self) { if (_slotState[slot] == 1) { _slotX[slot] = (int32_t)lround(s.x); _slotY[slot] = (int32_t)lround(s.y); } }
}
- (void)endSlot:(UITouch *)t {
    NSNumber *n = [_slot objectForKey:t]; if (!n) return; [_slot removeObjectForKey:t];
    int slot = n.intValue;
    @synchronized(self) { _slotState[slot] = _slotState[slot] == 1 ? 2 : 0; }   // End 由 HID 线程下一帧发出去
}
- (void)pointerTouch:(UITouch *)t phase:(int)phase {
    CGPoint p = [t locationInView:self];
    if (phase == 0) {
        [self beginSlot:t at:p];
        NSNumber *n = [_slot objectForKey:t];
        if (n) @synchronized(self) { _pointerSlots |= (uint16_t)(1u << n.intValue); }
    } else if (phase == 1) [self moveSlot:t at:p];
    else [self endSlot:t];
}
- (void)moveStick:(int)k to:(CGPoint)p {
    CGFloat radius = MAX(_radius[k], 1);
    CGFloat dx = (p.x - _c[k].x) / radius, dy = (p.y - _c[k].y) / radius, m = hypot(dx, dy); if (m > 1) { dx /= m; dy /= m; }
    CGPoint sens = S2AVPadStickSensitivity(CGPointMake((p.x - _c[k].x) / radius, (p.y - _c[k].y) / radius), _layoutStore.stickSensitivity);
    _stickTravel[k] = m;
    _maxMove[k] = MAX(_maxMove[k], hypot(p.x - _c[k].x, p.y - _c[k].y));
    // 触屏源直接写 pad_update，不经过实体手柄的 s2a_pad_stick；死区只应用一次。
    CGPoint output = S2AVPadStickResponse(sens, _layoutStore.stickDeadzone, _layoutStore.stickSaturation, _layoutStore.stickExponent);
    _ax[2 * k] = (int16_t)lround(output.x * 32767); _ax[2 * k + 1] = (int16_t)lround(-output.y * 32767);
    _knob[k].center = CGPointMake(_c[k].x + dx * radius, _c[k].y + dy * radius);
}
- (void)touchesBegan:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {
    if (atomic_load(&_screenLocked)) return;
    if (_editing) {
        for (UITouch *t in ts) {
            CGPoint p = [t locationInView:self]; int k = [self keyAt:p];
            if (_layoutStore.stickFixed && k < 0) { BOOL grabbed = NO; for (int i = 0; i < 2 && !grabbed; i++) if (!_ringDrag[i] && hypot(p.x - _ring[i].center.x, p.y - _ring[i].center.y) <= _radius[i]) { _ringDrag[i] = t; grabbed = YES; } if (grabbed) continue; }
            if (k < 0) { [self selectKey:nil]; continue; }
            for (UILabel *l in _keys) if (l.tag == k) { [self selectKey:l]; [_drag setObject:l forKey:t];
                [_dragOffset setObject:[NSValue valueWithCGPoint:CGPointMake(l.center.x - p.x, l.center.y - p.y)] forKey:t]; vp_fill(l, YES); break; }
        }
        return;
    }
    if (_settingsOpen || (!_inputEnabled && !_touchOnly)) return;
    [self wake];
    for (UITouch *t in ts) {
        if (t.type == UITouchTypeIndirectPointer && !(e.buttonMask & UIEventButtonMaskPrimary)) continue;   // 触控板 / 鼠标右键、中键：不当手指（照鼠标映射走 mouse.m）
        CGPoint p = [t locationInView:self];
        if (_touchOnly) { [self beginSlot:t at:p]; continue; }   // 纯触屏：没有按键也没有摇杆，这一下直接进游戏
        if (_split && (!CGRectContainsPoint(_safeRect,p) || CGRectContainsPoint(_division,p))) continue;
        int dirs = [_layout dpadDirectionsAt:p safeRect:_safeRect];   // 2D：十字键圆区内按方向记（含斜角），优先于单个方向键
        if (dirs >= 0) { [_held setObject:@(kDpadHeld + dirs) forKey:t]; continue; }
        int k = [self keyAt:p];
        if (k >= 0) { [_held setObject:@(k) forKey:t]; continue; }
        int side = -1;
        if (_layoutStore.stickFixed) { for (int i = 0; i < 2; i++) { CGPoint c = [self fixedCenter:i]; if (hypot(p.x - c.x, p.y - c.y) <= _radius[i] * 1.3) { side = i; break; } } }   // 固定：只认摇杆圈附近
        else side = CGRectContainsPoint(_activation[0], p) ? 0 : CGRectContainsPoint(_activation[1], p) ? 1 : -1;
        if (side < 0 || _stick[side]) continue;
        _stick[side] = t; _c[side] = _layoutStore.stickFixed ? [self fixedCenter:side] : p; _downAt[side] = t.timestamp; _maxMove[side] = 0; [_held setObject:@(-1 - side) forKey:t];
        if ([self stickGesture:side] && t.timestamp - _lastUp[side] < 0.3 && hypot(p.x - _lastUpAt[side].x, p.y - _lastUpAt[side].y) < 40) _stickPress |= 1u << (side ? B_RS : B_LS);   // 双击：第二下按住 = 摇杆按下
        _ring[side].center = _c[side]; _knob[side].center = _c[side]; _ring[side].hidden = _knob[side].hidden = NO;
        [self moveStick:side to:p];
    }
    [self publish];
}
- (void)touchesMoved:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {
    if (_editing) {
        for (int i = 0; i < 2; i++) if (_ringDrag[i] && [ts containsObject:_ringDrag[i]]) { CGPoint p = [_ringDrag[i] locationInView:self]; _ring[i].center = _knob[i].center = p; }
        for (UITouch *t in ts) { UILabel *l = [_drag objectForKey:t]; if (!l) continue;
            CGPoint p = [t locationInView:self], o = [_dragOffset objectForKey:t].CGPointValue;
            CGFloat hw = l.bounds.size.width / 2, hh = l.bounds.size.height / 2;   // 中心钳在安全区内：整个键不出界
            l.center = CGPointMake(MAX(CGRectGetMinX(_safeRect) + hw, MIN(CGRectGetMaxX(_safeRect) - hw, p.x + o.x)),
                                   MAX(CGRectGetMinY(_safeRect) + hh, MIN(CGRectGetMaxY(_safeRect) - hh, p.y + o.y))); }
        return;
    }
    for (UITouch *t in ts) {
        CGPoint p = [t locationInView:self];
        if (_touchOnly) { [self moveSlot:t at:p]; continue; }
        NSNumber *n = [_held objectForKey:t]; if (!n) continue;
        if (n.intValue < 0) { [self moveStick:-1 - n.intValue to:p]; continue; }
        if (n.intValue >= kDpadHeld) { int dirs = [_layout dpadDirectionsAt:p safeRect:_safeRect]; if (dirs >= 0) [_held setObject:@(kDpadHeld + dirs) forKey:t]; continue; }   // 滑出圆区保持最后的方向（同实体十字键按着滑）
        if (n.intValue >= 0) { int k = [self keyAt:p];   // 十字键一直可以滑着换方向；开了「滑动切换按键」（编辑卡片，App 级）所有按键都能滑着换
            if (k >= 0 && k != n.intValue && ((n.intValue >= B_LEFT && k >= B_LEFT) || [NSUserDefaults.standardUserDefaults boolForKey:kSlideSwitchKey])) [_held setObject:@(k) forKey:t]; }
    }
    [self publish];
}
// 浮动摇杆的点按 / 双击当 LS / RS：只在这一侧没有看得见的 LS / RS 键时兜底（#2303：有键时，连按十字键偏出命中框一点就落到浮动摇杆上，
//   点一下变成按 LS、快速两下变成按住 LS）。键在布局里且没隐藏 → 只认那个键；没有这个键或隐藏了 → 照旧用手势
- (BOOL)stickGesture:(int)side {
    NSString *key = side ? @"RS" : @"LS";
    for (NSDictionary *b in _layout.buttons) if ([b[@"id"] isEqualToString:key]) return [_layoutStore keyStyle:key].hidden;
    return YES;
}
- (void)end:(NSSet<UITouch *> *)ts {
    uint32_t tap = 0;
    for (UITouch *t in ts) {
        if (_touchOnly) { [self endSlot:t]; continue; }
        NSNumber *n = [_held objectForKey:t]; if (!n) continue; [_held removeObjectForKey:t];
        if (n.intValue < 0) { int side = -1 - n.intValue; uint32_t bit = 1u << (side ? B_RS : B_LS);
            // 点按不拖 = 按一下摇杆（双击第二下按住时已经按着，不再补一下）
            if (!(_stickPress & bit) && [self stickGesture:side] && S2AVPadStickTapIsPress(t.timestamp - _downAt[side], _maxMove[side])) tap |= bit;
            _stick[side] = nil; _ax[2 * side] = _ax[2 * side + 1] = 0; _stickPress &= ~bit;
            [self restStick:side]; _lastUp[side] = t.timestamp; _lastUpAt[side] = [t locationInView:self]; }
    }
    // 先发一拍「按着」再发松开：pad.c 的短按锁存把这次按下留到 HID 下一次读取，和按键短按同一条路
    if (tap) { _stickPress |= tap; [self publish]; _stickPress &= ~tap; }
    [self publish]; [self wake];
}
- (void)editRelease:(NSSet<UITouch *> *)ts {
    for (int i = 0; i < 2; i++) if (_ringDrag[i] && [ts containsObject:_ringDrag[i]]) { CGPoint c = _ring[i].center; NSError *e; _ringDrag[i] = nil;
        CGPoint n = CGPointMake(MAX(0, MIN(1, (c.x - CGRectGetMinX(_safeRect)) / _safeRect.size.width)), MAX(0, MIN(1, (c.y - CGRectGetMinY(_safeRect)) / _safeRect.size.height)));
        if (![_layoutStore setStickCenter:n side:i error:&e]) LOG("【红】摇杆位置保存失败：%s", e.localizedDescription.UTF8String); }
    for (UITouch *t in ts) { vp_fill([_drag objectForKey:t], NO); [_drag removeObjectForKey:t]; [_dragOffset removeObjectForKey:t]; } }
- (void)touchesEnded:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e { if (_editing) { [self editRelease:ts]; return; } [self end:ts]; }
- (void)touchesCancelled:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e { if (_editing) { [self editRelease:ts]; return; } [self clearTouches]; [self wake]; }
@end

// C# InputPump 按符号查这个导出：每帧问一次当前触点。
// 返回触点个数（0..16）；xy = {x0,y0,…} 用游戏自己的画布坐标系（一般是 1280×720；宽屏款是游戏真出图的宽，如 1564×720），
// attributes 是 TouchAttribute（1 Start、2 End、0 无）。
// 触控板左键当触屏点（controller.m 触摸观察转来，主线程）：按键模式下虚拟按键收起时这一层收不到触摸，借触点槽送进游戏（同 Mac 左键点画面 = 触屏）
void s2a_vpad_pointer_touch(UITouch *touch, int phase) {
    S2AVPadView *v = g_vpad; if (!v) return;
    [v pointerTouch:touch phase:phase];
}
__attribute__((visibility("default"), used)) int s2a_vpad_read_touch(int32_t *xy, uint32_t *attributes) {
    S2AVPadView *v = g_vpad; return v ? [v readTouches:xy attributes:attributes] : 0;
}
// C# InputPump 按符号查（审计 P1-3）：游戏启用了触屏后 HID 线程每拍调一次，返回 1 = 收下了（之后不再调），0 = 还没出首帧、下一拍再问
//   （首帧前加载页盖在提示条上面，提示了也看不见）。收下后派回主线程按当前方案决定提不提示
__attribute__((visibility("default"), used)) int s2a_vpad_touch_wanted(void) {
    if (!s2a_ap_frames()) return 0;
    dispatch_async(dispatch_get_main_queue(), ^{ [g_vpad offerTouchHint]; });
    return 1;
}

// 切「仅触屏 / 按键」方案（屏角切换钮、提示条、一次成功线「游戏声明触屏配置时自动切」共用一处）：on 1 = 切到仅触屏、0 = 切回按键；
//   manual = S2AVPadTouchSwitch：0 自动（只这一局；玩家手动选过时返回 0 不切）、1 手动保存（持久化 + 记「手动选过」）、2 手动只这一局（不写盘）；其他值按 1；why 进日志。
//   主线程调：同步执行，返回 1 真切了、0 没切、-1 写盘失败或虚拟手柄没挂。别的线程（如 C# HID 线程）调：派主线程执行、立即返回 2
//   （不 dispatch_sync：主线程可能正等 HID 线程的锁）。结果看 s2a_vpad_touch_only() 与日志「触屏布局：切到…」
__attribute__((visibility("default"), used)) int s2a_vpad_set_touch_only(int on, int manual, const char *why) {
    NSString *w = why ? @(why) : @"未注明";
    S2AVPadTouchSwitch src = manual == S2AVPadTouchAuto || manual == S2AVPadTouchSession ? (S2AVPadTouchSwitch)manual : S2AVPadTouchSaved;
    if (!NSThread.isMainThread) { dispatch_async(dispatch_get_main_queue(), ^{ S2AVPadView *v = g_vpad; if (v) [v setTouchOnly:on != 0 source:src why:w]; }); return 2; }
    S2AVPadView *v = g_vpad; return v ? [v setTouchOnly:on != 0 source:src why:w] : -1;
}
// 当前是不是「仅触屏」方案（含自动切的本次覆盖）：1 是、0 否、-1 虚拟手柄没挂（任意线程，读原子量）
__attribute__((visibility("default"), used)) int s2a_vpad_touch_only(void) { return atomic_load(&g_touch_only); }
// 玩家手动选过方案：1 是、0 否、-1 虚拟手柄没挂（任意线程）
__attribute__((visibility("default"), used)) int s2a_vpad_touch_user_chose(void) { return atomic_load(&g_user_chose); }

void s2a_vpad_attach(UIView *root) {
    // 真机手柄回放可单独关掉这一局的触摸输入及虚拟按键。仅隐藏按键会让触点直通游戏；
    // 不建触屏层时 read_touch 和 pointer_touch 都没有输入源，仍保留控制器与补帧的正常初始化。
    const char *ap = getenv("S2A_AUTOPLAY"), *off = getenv("S2A_AP_NO_TOUCH");
    BOOL replayOnly = ap && !strcmp(ap, "1") && off && !strcmp(off, "1");
    S2AVPadView *v = replayOnly ? nil : [[S2AVPadView alloc] initWithFrame:root.bounds];
    g_vpad = v;
    if (v) { v.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight; [root addSubview:v]; }
    if (s2a_fi_set_live) s2a_fi_set_live(s2a_ios_fi_on());   // 补帧开关按游戏记住（起局即按设置，局中由齿轮菜单切）
    if (s2a_hud_brief_show && [NSUserDefaults.standardUserDefaults boolForKey:@"S2APerfHUD"]) s2a_hud_brief_show(root, YES);   // 简版性能浮层（齿轮菜单「性能浮层」）跨局记住
    s2a_controller_attach(root, ^(BOOL enabled) { [v setInputEnabled:enabled]; });
    if (replayOnly) { LOG("自动玩家：本局不接收屏幕触摸，不显示虚拟按键（S2A_AP_NO_TOUCH）"); return; }
    { int cw0 = 1280, ch0 = 720; if (s2a_game_canvas) s2a_game_canvas(&cw0, &ch0);
    LOG("虚拟手柄：已挂到根视图（布局方案：完整 Switch 按键 + 左右浮动摇杆；触点空间取渲染层出图尺寸，未出图时按游戏画布 %d×%d）", cw0, ch0); }
}

void s2a_vpad_add_layout_action(UIAlertController *menu, UIViewController *controller) {
    [g_vpad addLayoutAction:menu controller:controller];
}
void s2a_vpad_set_settings_open(BOOL open) { [g_vpad setSettingsOpen:open]; }
void s2a_vpad_set_touch_hud(BOOL enabled) {
    g_hud_on = enabled;
    [NSUserDefaults.standardUserDefaults setBool:enabled forKey:kHudKey];
    [g_vpad refreshTouchHud];
    LOG("触屏：诊断信息 %s", enabled ? "开" : "关");
}
BOOL s2a_vpad_has_layouts(void) { return g_vpad.window != nil; }
NSString *s2a_vpad_layout_name(void) { return [g_vpad layoutName] ?: S2AL(@"vpad.layout.notLoaded"); }
UIViewController *s2a_vpad_layout_controller(void) { return g_vpad.window ? [g_vpad layoutController] : nil; }
