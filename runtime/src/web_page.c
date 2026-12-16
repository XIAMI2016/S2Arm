// 离线网页小程序的公用分发（约定见 runtime/include/s2a_web_page.h）：服务层经 Native.cs Imports 直连这些导出，平台网页视图启动时登记（苹果 ios/web_page.m）；
//   没登记的平台、无人值守局（自动化起的局，同系统键盘的 s2a_text_input_interactive 口径，验收开关 S2A_WEB_PAGE_UI=1 照显示）回 0，服务层照旧应答。
//   一号手柄状态由服务层输入泵写、平台的页面按 60 Hz 读（原子量，不加锁）
#include "s2a_web_page.h"
#include "s2a_unattended.h"
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static _Atomic(const s2a_web_page_ops *) g_ops;
static _Atomic uint64_t g_buttons;
static _Atomic int32_t g_axes[4];

void s2a_web_page_provide(const s2a_web_page_ops *ops) { atomic_store(&g_ops, ops); }

static int web_interactive(void) {
    const char *f = getenv("S2A_WEB_PAGE_UI");
    return (f && strcmp(f, "1") == 0) || !s2a_unattended();
}

int s2a_host_web_open(int64_t id, const char *json, s2a_web_msg_cb msg, s2a_web_ended_cb ended) {
    const s2a_web_page_ops *o = atomic_load(&g_ops);
    if (!o || !o->open || !web_interactive()) return 0;
    return o->open(id, json, msg, ended) == 1;
}

void s2a_host_web_show(int64_t id) { const s2a_web_page_ops *o = atomic_load(&g_ops); if (o && o->show) o->show(id); }
void s2a_host_web_send(int64_t id, const char *utf8) { const s2a_web_page_ops *o = atomic_load(&g_ops); if (o && o->send) o->send(id, utf8); }
void s2a_host_web_close(int64_t id) { const s2a_web_page_ops *o = atomic_load(&g_ops); if (o && o->close) o->close(id); }

void s2a_host_web_pad(uint64_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry) {
    atomic_store(&g_axes[0], lx); atomic_store(&g_axes[1], ly); atomic_store(&g_axes[2], rx); atomic_store(&g_axes[3], ry);
    atomic_store(&g_buttons, buttons);
}

void s2a_web_pad_peek(uint64_t *buttons, int32_t axes[4]) {
    *buttons = atomic_load(&g_buttons);
    for (int i = 0; i < 4; i++) axes[i] = atomic_load(&g_axes[i]);
}
