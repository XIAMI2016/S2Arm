// 游戏自己中止时写明原因（12-10 D-EFMQ / D-N86Y：Mewgenics 起局在交换链建好后 main 调 __assert_fail → nn::diag 中止 → Break 原因 0，
//   日志只有「Break 原因 0 位于 sdk+0x1a4540」与回溯，断言原文没有，定不了因；同类「进程自己中止、日志不写原因」一次根修）。
//   Break 之前游戏能被拦到的最后几处，各记一份，Break 时（svc_mem.c 0x26）当场打出：
//   ① 断言：装载器把游戏各模块对 __assert_fail 的导入绑到 assert_hook（叶子桩，跑在游戏栈上）：记下本线程的 (表达式, 文件, 行, 函数) 四个指针，
//      再调游戏 sdk 自己的 __assert_fail（它照旧中止，回溯不变）。Break 时按本线程取出，读游戏内存里的串打一行
//   ② C++ 异常：__cxa_throw 的导入绑到 guest_why.S 的 s2a_why_throw（只记 (对象, 类型信息) 进 64 格环、尾跳真 __cxa_throw——
//      异常要从调用方往上展开，中间不能多一帧没有展开信息的宿主帧）。没接住的异常最后 std::terminate → abort → Break：
//      在崩溃线程栈上（sp 往上 64 KB）找环里记的对象指针，对上的就是本线程抛出、还在展开 / 处理中的那个，打类型名（type_info 名字串）与
//      what()（libc++ 标准异常布局：对象 +8 是指向消息串的指针；自定义异常类不是这个布局时只打类型）
//   ③ 游戏的调试输出（svc OutputDebugString）：一直留最近 4 KB，Break 时打出（nn::diag / libc++abi 若经它写了中止说明，原文就在这里）
//   只读游戏内存（s2a_mem_readable 判过的），不调游戏代码
#include "native.h"
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

int s2a_mem_readable(uint64_t addr, uint64_t size);
void *sw_xstack_leaf(const char *name, void *fn);

// ① 断言
typedef void (*assert_fn)(const char *, const char *, int, const char *);
static assert_fn g_assert_real;
#define WHY_SLOTS 16
static struct { _Atomic uint64_t self; uint64_t expr, file, func; int line; } g_assert[WHY_SLOTS];   // 按线程（pthread_self）一格
static void assert_hook(const char *expr, const char *file, int line, const char *func) {
    uint64_t me = (uint64_t)(uintptr_t)pthread_self(); int k = (int)((me >> 4) % WHY_SLOTS);
    for (int i = 0; i < WHY_SLOTS; i++, k = (k + 1) % WHY_SLOTS) {
        uint64_t zero = 0;
        if (atomic_load(&g_assert[k].self) == me || atomic_compare_exchange_strong(&g_assert[k].self, &zero, me)) {
            g_assert[k].expr = (uint64_t)(uintptr_t)expr; g_assert[k].file = (uint64_t)(uintptr_t)file; g_assert[k].func = (uint64_t)(uintptr_t)func; g_assert[k].line = line;
            break;
        }
    }
    g_assert_real(expr, file, line, func);
    __builtin_trap();   // 游戏的 __assert_fail 不返回
}

// ② 异常（环与真入口由 guest_why.S 读写）
struct why_throw { uint64_t obj, tinfo; };
// guest_why.S 直接按页地址（adrp + add / ldr）取这三个：必须本模块内部可见，安卓共享库里默认可见性的全局量会被判可抢占、
//   lld 拒「R_AARCH64_ADR_PREL_PG_HI21 cannot be used against symbol …; recompile with -fPIC」（同 loader.c s2a_unres_slot）
__attribute__((visibility("hidden"))) struct why_throw g_why_throw[64];
__attribute__((visibility("hidden"))) _Atomic uint64_t g_why_throw_n;
__attribute__((visibility("hidden"))) uint64_t g_why_throw_real;
void s2a_why_throw(void);   // guest_why.S

// 装载器（loader.c relocate）对每个未定义导入问一次：v = 原路径解析到的地址（游戏 sdk 的定义），回要写进槽的值
uint64_t s2a_guest_why_import(const char *name, uint64_t v) {
    if (!v || !name) return v;
    if (!strcmp(name, "__assert_fail")) {
        if (g_assert_real && (uint64_t)(uintptr_t)g_assert_real != v) return v;   // 两份不同的定义：后来的不接（只认第一份）
        g_assert_real = (assert_fn)(uintptr_t)v;
        return (uint64_t)(uintptr_t)sw_xstack_leaf(name, (void *)assert_hook);
    }
    if (!strcmp(name, "__cxa_throw")) {
        if (g_why_throw_real && g_why_throw_real != v) return v;
        g_why_throw_real = v;
        return (uint64_t)(uintptr_t)s2a_why_throw;
    }
    return v;
}

// ③ 调试输出：环形 4 KB，每条后补换行
#define DBG_RING 4096
static char g_dbg[DBG_RING]; static uint64_t g_dbg_n; static pthread_mutex_t g_dbg_mu = PTHREAD_MUTEX_INITIALIZER;
void s2a_guest_why_dbg(const char *s, size_t n) {
    if (n > 1024) n = 1024;
    pthread_mutex_lock(&g_dbg_mu);
    for (size_t i = 0; i <= n; i++) { char c = i < n ? s[i] : '\n'; if (i == n && n && s[n - 1] == '\n') break; g_dbg[g_dbg_n++ % DBG_RING] = c; }
    pthread_mutex_unlock(&g_dbg_mu);
}

// 读游戏内存里的 C 串（最多 cap−1 字节，碰到不可读 / 非打印字符截断）；读不到回 0
static int guest_str(uint64_t p, char *out, size_t cap) {
    size_t n = 0;
    while (p && n + 1 < cap && s2a_mem_readable(p + n, 1)) {
        unsigned char c = *(const volatile unsigned char *)(uintptr_t)(p + n);
        if (!c) break;
        if (c < 0x20 && c != '\t') { out[n] = 0; return n > 0; }
        out[n++] = (char)c;
    }
    out[n] = 0;
    return n > 0;
}
static int guest_u64(uint64_t a, uint64_t *v) { if ((a & 7) || !s2a_mem_readable(a, 8)) return 0; *v = *(const volatile uint64_t *)(uintptr_t)a; return 1; }

// Break（原因 0）时调：sp = 游戏中止时的栈指针。各类有就打，回打了几行
int s2a_guest_why(uint64_t sp) {
    int lines = 0;
    uint64_t me = (uint64_t)(uintptr_t)pthread_self();
    for (int i = 0; i < WHY_SLOTS; i++) if (atomic_load(&g_assert[i].self) == me) {
        char e[256], f[256], fn[160];
        if (!guest_str(g_assert[i].expr, e, sizeof e)) snprintf(e, sizeof e, "（读不到 %#llx）", (unsigned long long)g_assert[i].expr);
        if (!guest_str(g_assert[i].file, f, sizeof f)) snprintf(f, sizeof f, "?");
        if (!guest_str(g_assert[i].func, fn, sizeof fn)) snprintf(fn, sizeof fn, "?");
        LOG("【红】游戏断言失败：%s（%s:%d，函数 %s）", e, f, g_assert[i].line, fn); lines++;
        break;
    }
    uint64_t total = atomic_load(&g_why_throw_n), n = total < 64 ? total : 64;
    for (uint64_t j = 0; j < n && sp; j++) {
        struct why_throw t = g_why_throw[(total - 1 - j) % 64];   // 新的先
        if (!t.obj) continue;
        uint64_t at = 0;
        for (uint64_t a = sp & ~7ull, v; a < sp + 0x10000; a += 8) { if (!guest_u64(a, &v)) break; if (v == t.obj) { at = a; break; } }
        if (!at) continue;
        char ty[200] = "?", msg[256] = ""; uint64_t name = 0, mp = 0;
        if (guest_u64(t.tinfo + 8, &name)) guest_str(name & ~(1ull << 63), ty, sizeof ty);   // libc++ type_info：+8 名字串（最高位是「名字不唯一」标志）
        if (guest_u64(t.obj + 8, &mp) && mp) guest_str(mp, msg, sizeof msg);
        LOG("【红】游戏没接住的 C++ 异常：类型 %s%s%s（对象 %#llx，栈上 sp+%#llx 处还引用着）", ty, msg[0] ? "，what() " : "", msg,
            (unsigned long long)t.obj, (unsigned long long)(at - sp)); lines++;
        break;
    }
    pthread_mutex_lock(&g_dbg_mu);
    uint64_t dn = g_dbg_n;
    if (dn) {
        uint64_t k = dn < DBG_RING ? dn : DBG_RING; char buf[DBG_RING + 1];
        for (uint64_t i = 0; i < k; i++) buf[i] = g_dbg[(dn - k + i) % DBG_RING];
        buf[k] = 0;
        pthread_mutex_unlock(&g_dbg_mu);
        LOG("游戏最后的调试输出（svc OutputDebugString，共 %llu 字节、下面是最后 %llu 字节）：", (unsigned long long)dn, (unsigned long long)k);
        for (char *save = NULL, *l = strtok_r(buf, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) LOG("  [游戏] %s", l);
        lines++;
    } else pthread_mutex_unlock(&g_dbg_mu);
    return lines;
}
