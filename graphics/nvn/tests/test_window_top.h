// 上屏类测试（t_fps_limit / t_present_residency / t_present_settings）的被测窗口提到屏保层（12-12）：
//   门禁机的桌面有人在用是常态（维护者：桌面有人和 AI 在用，不能耽误门禁），桌面上别的 App 窗口盖住被测窗口时系统不回呈现回调，
//   一天 9 次「实际显示 0 次」红都是 occluded=1。提到屏保层（高于普通 App 窗口），别的窗口盖不住它；
//   只 orderFrontRegardless，不 makeKey / 不 activate，不抢键盘焦点、不打断正在用桌面的人。
//   每个测试进程只跑一格、几秒就退出，窗口随进程消失＝测完即复原。S2A_TEST_WINDOW_TOP=0 关（本机手调时用）。
//   调用方先声明 void *s2a_mac_front_layer(void)；在主线程调（生产窗口刚出图层、开测之前）
static void test_window_top(void) {
    const char *e = getenv("S2A_TEST_WINDOW_TOP");
    if (e && !strcmp(e, "0")) return;
    for (NSWindow *w in NSApp.windows) {
        if ((__bridge void *)w.contentView.layer != s2a_mac_front_layer()) continue;
        w.level = NSScreenSaverWindowLevel; [w orderFrontRegardless];
        printf("被测窗口提到屏保层（level %ld），不取键盘焦点；本进程 active=%d\n", (long)w.level, NSApp.isActive);
        fflush(stdout);
    }
}

// 不抢前台、焦点事件在测试进程内投递（12-12）：门禁机桌面有人在用时，测试 App 激活 / 抢 key 会打断正在用的人，抢不到又红。
//   脚本给 S2A_FRONT_NO_ACTIVATE=1：生产前端不调 activateIgnoringOtherApps；本进程开头（s2a_front_run 之前）装模拟：
//   -[NSApplication isActive] 与被测窗口的 -[NSWindow isKeyWindow] 返回模拟值（初值都是 1），生产 game_window_focused 读到的就是它；
//   改焦点 = 改模拟值 + 投递 AppKit 本来会发的那条通知（应用委托 / 窗口委托自动收到），走的是生产同一处理路径，不碰系统真实焦点。
#include <objc/runtime.h>
#include <stdatomic.h>
static _Atomic int g_tf_on, g_tf_active = 1, g_tf_key = 1;
static BOOL (*g_tf_orig_active)(id, SEL), (*g_tf_orig_key)(id, SEL);
static BOOL tf_is_active(id s, SEL c) { return atomic_load(&g_tf_on) ? (BOOL)atomic_load(&g_tf_active) : g_tf_orig_active(s, c); }
static BOOL tf_is_key(id s, SEL c) {
    if (atomic_load(&g_tf_on) && s2a_mac_front_layer() && (__bridge void *)((NSWindow *)s).contentView.layer == s2a_mac_front_layer()) return (BOOL)atomic_load(&g_tf_key);
    return g_tf_orig_key(s, c);
}
static int test_focus_sim(void) { return atomic_load(&g_tf_on); }
static void test_focus_sim_install(void) {   // s2a_front_run 之前调；只在 S2A_FRONT_NO_ACTIVATE=1 时装
    const char *e = getenv("S2A_FRONT_NO_ACTIVATE");
    if (!(e && !strcmp(e, "1")) || atomic_load(&g_tf_on)) return;
    Method m = class_getInstanceMethod([NSApplication class], @selector(isActive));
    g_tf_orig_active = (BOOL (*)(id, SEL))method_setImplementation(m, (IMP)tf_is_active);
    m = class_getInstanceMethod([NSWindow class], @selector(isKeyWindow));
    g_tf_orig_key = (BOOL (*)(id, SEL))method_setImplementation(m, (IMP)tf_is_key);
    atomic_store(&g_tf_on, 1);
    printf("焦点模拟：不激活本 App，前台 / key 用模拟值（初值 1），焦点事件在进程内投递\n"); fflush(stdout);
}
static void test_focus_set_active(int on) {   // 主线程：本进程「失活 / 回到前台」
    atomic_store(&g_tf_active, on);
    [NSNotificationCenter.defaultCenter postNotificationName:on ? NSApplicationDidBecomeActiveNotification : NSApplicationDidResignActiveNotification object:NSApp];
}
static void test_focus_set_key(NSWindow *w, int on) {   // 主线程：被测窗口「失去 / 拿回 key」
    atomic_store(&g_tf_key, on);
    [NSNotificationCenter.defaultCenter postNotificationName:on ? NSWindowDidBecomeKeyNotification : NSWindowDidResignKeyNotification object:w];
}
