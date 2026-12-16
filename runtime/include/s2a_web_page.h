// 离线网页小程序的宿主网页视图（游戏自带的 HtmlDocument 页面：说明书、条款、部分游戏的启动菜单 / 暂停菜单）：服务层 services/S2A.Services/WebPage.cs
//   经 Native.cs Imports 直连下面的导出（公用核心 runtime/src/web_page.c 分发），平台实现启动时用 s2a_web_page_provide 登记：苹果 ios/web_page.m（WKWebView，
//   iOS 与 Mac 玩家前端共用一份）；安卓 / 鸿蒙后端未接时没登记，open 回 0，服务层照旧应答。
//   open(id, json, msg, ended)：json = {"dir":页面根目录,"path":文档路径（可带 ?query）,"callback":回调 URL 前缀,"hidden":开局隐藏,"repeat_delay":帧,"repeat_pulse":帧}
//     （UTF-8、以 0 结尾，调用期间有效）。返回 1 = 已排上显示，之后 ended 恰好一次（close 收起的除外）；0 = 不显示（没登记 / 无人值守局，验收开关 S2A_WEB_PAGE_UI=1 除外）。
//   ended(id, reason, last_url)：退出原因 0 nx.endApplet、1 首页按 B、3 跳到回调 URL（last_url = 那个 URL）、4 window.close / 页面进程没了；last_url 可为 NULL，回调期间有效。
//   msg(id, utf8)：页面 window.nx.sendMessage 发给游戏的内容消息。两个回调在平台界面线程调，服务层只拷文本、转线程池。
//   show(id)：显示开局隐藏的页面；send(id, utf8)：游戏发给页面的内容消息；close(id)：收起且不再回调（游戏要求结束，服务层自己按原因 2 交回）。任何线程可调，不认识的 id 忽略。
//   pad(buttons, lx, ly, rx, ry)：服务层输入泵在页面显示时每次 HID 提交送一号手柄（nn::hid::NpadButton 位、摇杆 ±32767，y 向上为正）；平台用 s2a_web_pad_peek 读最新一份
#pragma once
#include <stdint.h>
typedef void (*s2a_web_msg_cb)(int64_t id, const char *utf8);
typedef void (*s2a_web_ended_cb)(int64_t id, uint32_t reason, const char *last_url);
int s2a_host_web_open(int64_t id, const char *json, s2a_web_msg_cb msg, s2a_web_ended_cb ended);
void s2a_host_web_show(int64_t id);
void s2a_host_web_send(int64_t id, const char *utf8);
void s2a_host_web_close(int64_t id);
void s2a_host_web_pad(uint64_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry);
void s2a_web_pad_peek(uint64_t *buttons, int32_t axes[4]);
typedef struct {
    int (*open)(int64_t id, const char *json, s2a_web_msg_cb msg, s2a_web_ended_cb ended);
    void (*show)(int64_t id);
    void (*send)(int64_t id, const char *utf8);
    void (*close)(int64_t id);
} s2a_web_page_ops;
void s2a_web_page_provide(const s2a_web_page_ops *ops);
