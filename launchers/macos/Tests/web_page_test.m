// 离线网页小程序 Mac 端单测（ios/web_page.m 的 WKWebView 网页视图 + 公用分发 runtime/src/web_page.c）：真起 AppKit 窗口（内容视图挂 CAMetalLayer，同 Mac 前端的游戏窗口），
//   经 s2a_host_web_open 打开临时目录里的合成页面，程序代替服务层输入泵送手柄（s2a_host_web_pad），核回调。期望按约定手写（runtime/include/s2a_web_page.h）：
//   ① 页面按标准映射 1 号键（= 手柄 A，NpadButton 位 0）时 window.close()（游戏条款页的写法）→ ended 原因 4、无最后 URL，只回一次
//   ② 页面跳到回调 URL 下 → ended 原因 3、最后 URL = 跳去的那个
//   ③ 内容消息：宿主发 "hi" → 页面回 "echo:hi"（msg 回调）；宿主发 "bye" → 页面 nx.endApplet() → ended 原因 0
//   ④ 首页按 B（位 1）→ ended 原因 1
//   ⑤ 开局隐藏：按 A 不进页面（不轮询输入）；s2a_host_web_show 后按 A → 页面发 "pressed"
//   ⑥ s2a_host_web_close 收起 → 页面视图离开窗口、不回调
//   ⑦ 无人值守（S2A_AUTOPLAY=1）返回 0；验收开关 S2A_WEB_PAGE_UI=1 照开
//   ⑧ 文档里没有的文件 → 404（页面 fetch 读到 404 后回消息 "status:404"）；文档里有的 → 200
//   ⑨ 页面真显示 = 游戏画面上已有内容：通知加载模型（s2a_load_first_frame）一次，首启加载页收起、页面和虚拟手柄露出来
//      （12-08 真机：条款页在首帧之前打开，压在首启加载页下面看不见，游戏等确认、加载页等首帧，卡死）。开局隐藏的页不算，show 后才算
#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdio.h>
#include <stdlib.h>
#include <objc/message.h>
#include "../../../runtime/src/web_page.c"
#import "../../../ios/web_page.m"
static int g_first_content;   // ⑨ 加载模型桩：页面显示时被告知「画面上已有内容」的次数
void s2a_load_first_frame(uint64_t now) { (void)now; g_first_content++; }
uint64_t now_ns(void) { return 0; }

static int bad;
static void ck(int ok, const char *what) { printf("%s %s\n", ok ? "通" : "不通", what); if (!ok) bad++; }

static int g_ended, g_reason; static char g_url[512]; static int64_t g_id;
static NSMutableArray<NSString *> *g_msgs;
static void on_msg(int64_t id, const char *s) { (void)id; [g_msgs addObject:@(s)]; }
static void on_end(int64_t id, uint32_t reason, const char *url) { g_id = id; g_ended++; g_reason = (int)reason; snprintf(g_url, sizeof g_url, "%s", url ? url : ""); }

static void spin(double s) { [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:s]]; }
static int wait_for(int (^cond)(void), double s) { for (int i = 0; i < (int)(s / 0.05) && !cond(); i++) spin(0.05); return cond(); }
static NSString *g_dir;
static void page(NSString *name, NSString *body) {
    NSString *html = [NSString stringWithFormat:@"<!doctype html><html><body><button id=b>x</button><script>%@</script></body></html>", body];
    [html writeToFile:[g_dir stringByAppendingPathComponent:name] atomically:YES encoding:NSUTF8StringEncoding error:nil];
}
static int open_page(int64_t id, NSString *path, BOOL hidden) {
    g_ended = 0; g_reason = -1; g_url[0] = 0; [g_msgs removeAllObjects];
    NSString *json = [NSString stringWithFormat:@"{\"dir\":\"%@\",\"path\":\"%@\",\"callback\":\"http://localhost/cb\",\"hidden\":%s,\"repeat_delay\":0,\"repeat_pulse\":0}", g_dir, path, hidden ? "true" : "false"];
    int rc = s2a_host_web_open(id, json.UTF8String, on_msg, on_end);
    // 跑单测的机器常熄屏：窗口不可见时 WebKit 把页面当隐藏文档（visibilityState hidden，requestAnimationFrame 不跑、计时器压到约 1 秒、页面发回的消息延后），
    //   12-08 实测 7 项因此不通。单测里关掉这个网页视图的窗口遮挡检测（WebKit 私有开关，只在单测用；玩家的游戏窗口在前台可见，不受影响）
    for (int i = 0; i < 20 && rc == 1 && (!g_box || g_box.ident != id); i++) spin(0.01);
    SEL sel = NSSelectorFromString(@"_setWindowOcclusionDetectionEnabled:");
    if (g_box && [g_box.web respondsToSelector:sel]) ((void (*)(NSObject *, SEL, BOOL))objc_msgSend)(g_box.web, sel, NO);
    return rc;
}
// 手柄按一下：按住 0.2 秒再松（页面 60 Hz 轮询）
static void press(uint64_t bit) { s2a_host_web_pad(bit, 0, 0, 0, 0); spin(0.2); s2a_host_web_pad(0, 0, 0, 0, 0); spin(0.2); }
// 页面加载完（SHIM 的 __dm 就绪、页面脚本跑过）
static int loaded(void) { return g_box && g_box.loaded; }

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication]; [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        NSWindow *win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 640, 360) styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 640, 360)]; view.wantsLayer = YES; view.layer = [CAMetalLayer layer]; win.contentView = view;
        [win makeKeyAndOrderFront:nil]; spin(0.2);
        unsetenv("S2A_AUTOPLAY"); unsetenv("S2A_UNATTENDED"); unsetenv("S2A_WEB_PAGE_UI");
        g_msgs = [NSMutableArray array];
        g_dir = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"s2a_webtest_%d", getpid()]];
        [NSFileManager.defaultManager createDirectoryAtPath:[g_dir stringByAppendingPathComponent:@"sub"] withIntermediateDirectories:YES attributes:nil error:nil];
        // 游戏条款页的写法：每帧读手柄，标准映射 1 号键按下就 close()
        page(@"sub/terms.html", @"(function u(){var p=navigator.getGamepads()[0];if(p&&p.buttons[1].pressed){close();return;}requestAnimationFrame(u);})();");
        page(@"cb.html", @"setTimeout(function(){location.href='http://localhost/cb?game=2';},100);");
        page(@"msg.html", @"nx.addEventListener('message',function(e){if(e.data==='bye')nx.endApplet();else nx.sendMessage('echo:'+e.data);});");
        page(@"back.html", @"");
        page(@"hidden.html", @"(function u(){var p=navigator.getGamepads()[0];if(p&&p.buttons[1].pressed){nx.sendMessage('pressed');return;}requestAnimationFrame(u);})();");
        page(@"fetch.html", @"fetch('nope.txt').then(function(r){nx.sendMessage('status:'+r.status);return fetch('msg.html');}).then(function(r){nx.sendMessage('status:'+r.status);});");

        ck(open_page(1, @"sub/terms.html", NO) == 1, "① 打开返回 1");
        ck(wait_for(^{ return loaded(); }, 5), "① 页面加载完");
        ck(g_first_content == 1, "⑨ 页面显示 → 告诉加载模型画面上已有内容 1 次（首启加载页收起，页面不被压在下面）");
        ck(g_box.superview == view, "① 网页视图挂在游戏窗口的内容视图上");
        press(1);
        ck(wait_for(^{ return g_ended; }, 3) && g_reason == 4 && g_url[0] == 0 && g_id == 1, "① 按 A → 页面 close() → 原因 4、无最后 URL");
        spin(0.3); ck(g_ended == 1, "① 只回一次"); ck(g_box == nil && view.subviews.count == 0, "① 结束后网页视图离开窗口");

        ck(open_page(2, @"cb.html", NO) == 1, "② 打开");
        ck(wait_for(^{ return g_ended; }, 5) && g_reason == 3 && !strcmp(g_url, "http://localhost/cb?game=2"), "② 跳回调 URL → 原因 3、最后 URL http://localhost/cb?game=2");

        ck(open_page(3, @"msg.html", NO) == 1, "③ 打开");
        s2a_host_web_send(3, "hi");   // 加载前发的先排队，加载完送达
        ck(wait_for(^{ return (int)[g_msgs containsObject:@"echo:hi"]; }, 5), "③ 宿主发 hi → 页面回 echo:hi");
        s2a_host_web_send(3, "bye");
        ck(wait_for(^{ return g_ended; }, 3) && g_reason == 0, "③ 宿主发 bye → nx.endApplet → 原因 0");

        ck(open_page(4, @"back.html", NO) == 1, "④ 打开");
        wait_for(^{ return loaded(); }, 5); spin(0.2);
        press(2);
        ck(wait_for(^{ return g_ended; }, 3) && g_reason == 1, "④ 首页按 B → 原因 1");

        int ff0 = g_first_content;
        ck(open_page(5, @"hidden.html", YES) == 1, "⑤ 开局隐藏打开");
        wait_for(^{ return loaded(); }, 5); spin(0.2);
        press(1); spin(0.3);
        ck(g_msgs.count == 0 && g_box.alphaValue == 0, "⑤ 隐藏时按 A 不进页面、视图透明");
        ck(g_first_content == ff0, "⑨ 开局隐藏打开不告诉加载模型（页面看不见）");
        s2a_host_web_show(5); spin(0.3);
        ck(g_first_content == ff0 + 1, "⑨ 开局隐藏的页 show 后才告诉加载模型（隐藏时不算）");
        ck(g_box.alphaValue == 1, "⑤ show 后显示");
        press(1);
        ck(wait_for(^{ return (int)[g_msgs containsObject:@"pressed"]; }, 3), "⑤ show 后按 A → 页面收到");

        s2a_host_web_close(5); spin(0.3);
        ck(g_box == nil && view.subviews.count == 0 && g_ended == 0, "⑥ close 收起、不回调");

        setenv("S2A_AUTOPLAY", "1", 1);
        ck(open_page(6, @"back.html", NO) == 0, "⑦ 无人值守返回 0");
        setenv("S2A_WEB_PAGE_UI", "1", 1);
        ck(open_page(7, @"back.html", NO) == 1, "⑦ 验收开关照开");
        wait_for(^{ return loaded(); }, 5); s2a_host_web_close(7); spin(0.3);
        unsetenv("S2A_AUTOPLAY"); unsetenv("S2A_WEB_PAGE_UI");

        ck(open_page(8, @"fetch.html", NO) == 1, "⑧ 打开");
        ck(wait_for(^{ return (int)(g_msgs.count >= 2); }, 5) && [g_msgs[0] isEqualToString:@"status:404"] && [g_msgs[1] isEqualToString:@"status:200"],
           "⑧ 文档里没有的文件 404、有的 200");
        s2a_host_web_close(8); spin(0.3);

        [NSFileManager.defaultManager removeItemAtPath:g_dir error:nil];
    }
    printf(bad ? "web_page_mac 单测有不通\n" : "web_page_mac 单测全过\n");
    return bad ? 1 : 0;
}
