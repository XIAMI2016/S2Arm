// 出包库（s2a_nx_unpack）的 .NET 运行时单独选 GC 档（12-08，iPhone18,2 一款大型 3D 游戏：GlslcNeed.NsoLoad 在按需档下 OOM）。
// 调用点：onphone_pack.m 的出包控制线程 runner 开头一次（任何一段之前：解包段的 Python 经 ctypes 调 s2a_nx_unpack_main，同库同运行时，晚于它就不生效）。
// 机制在 runtime/src/gclimit.c 的 s2a_gc_limit_for_pack：按出包余量（1 GB，游戏局 5 GB）临时选档 → 调这里的 nx_init
//   （dlopen 也在这时发生，保证本库的运行时初始化落在宿主设好变量的窗口内）→ 把 5 个变量还原。
//   ＊「出包库运行时已初始化」只判一次：之后再调只打一行日志，不重选（运行时不再读这组变量）。
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include "native.h"
#include "nx_pack_gc.h"

typedef void (*nx_init_fn)(void);
static void *g_h; static int g_tried; static nx_init_fn g_init;

static nx_init_fn nx_init_entry(void) {   // 第一次用到才 dlopen（RTLD_LOCAL 同 onphone_pack.m 的 nx_extract_entry，重复装载只是引用计数）
    if (g_tried) return g_init;
    g_tried = 1;
    NSString *p = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"Frameworks/s2a_nx_unpack.framework/s2a_nx_unpack"];
    g_h = dlopen(p.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
    if (!g_h) { LOG("【红】出包 GC 上限：s2a_nx_unpack 打不开（%s）", dlerror() ?: "?"); return NULL; }
    g_init = (nx_init_fn)dlsym(g_h, "s2a_nx_init");
    if (!g_init) LOG("【红】出包 GC 上限：s2a_nx_unpack 里没有 s2a_nx_init（库版本旧？）");
    return g_init;
}

void s2a_nx_pack_gc_init(void) {
    nx_init_fn init = nx_init_entry();
    if (!init) { LOG("【红】出包 GC 上限：拿不到出包库的初始化入口，出包库将按游戏局的档起"); return; }
    s2a_gc_limit_for_pack(init);
}
