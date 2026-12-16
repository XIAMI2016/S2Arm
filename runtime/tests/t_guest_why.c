// 游戏自己中止时写明原因（runtime/src/guest_why.c + guest_why.S）：装载器按导入名给的接管入口真被调到、真进游戏的定义，
//   Break 时（s2a_guest_why）打出的行与手写期望逐字对。游戏 sdk 的 __assert_fail / __cxa_throw 用本程序里的假实现代替（longjmp 回来，代替「不返回」）。
//   期望按语义手算：
//   ① 断言：接管入口 ≠ 原地址；调接管入口 → 假 __assert_fail 收到同样四个参数；本线程 Break 打「游戏断言失败：frame != NULL（src/gpu.c:42，函数 claim_window）」，
//      别的线程 Break 不打（断言按线程记）
//   ② 异常：接管入口是汇编尾跳桩，假 __cxa_throw 收到同样 (对象, 类型信息, 析构) 三个参数、返回地址是调用方（尾跳没多一帧）；
//      对象指针在「栈」上（sp+0x28）→ 打「类型 St13runtime_error，what() boom（… sp+0x28 …）」；不在栈上的对象不打；抛 70 次（环 64 格绕回）后最新的照样找得到
//   ③ 调试输出：两条 → 打「[游戏] hello」「[游戏] world」；超过 4 KB 只留最后 4 KB
//   ④ 别的导入名、原地址 0：原样返回
#define S2A_LOGCAP_IMPL 1   // 本单测给 s2a_log_out 强定义（截日志行）
#include "../src/native.h"
#include <mach/mach.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>

uint64_t s2a_guest_why_import(const char *name, uint64_t v);
int s2a_guest_why(uint64_t sp);
void s2a_guest_why_dbg(const char *s, size_t n);

static char g_out[65536]; static size_t g_on; static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
void s2a_log_out(int fd, const char *p, size_t n) { (void)fd; pthread_mutex_lock(&g_mu); if (g_on + n < sizeof g_out) { memcpy(g_out + g_on, p, n); g_on += n; g_out[g_on] = 0; } pthread_mutex_unlock(&g_mu); }
int s2a_mem_readable(uint64_t a, uint64_t n) { char b[8]; vm_size_t got = 0; return n <= 8 && vm_read_overwrite(mach_task_self(), (vm_address_t)a, (vm_size_t)n, (vm_address_t)b, &got) == KERN_SUCCESS && got == n; }
void *sw_xstack_leaf(const char *name, void *fn) { (void)name; return fn; }

static int bad;
static void ck(int ok, const char *name, const char *expect, const char *got) { bad += !ok; printf("%s t_guest_why %s：%s → %s\n", ok ? "✓" : "✗", name, expect, got); }
static void reset(void) { pthread_mutex_lock(&g_mu); g_on = 0; g_out[0] = 0; pthread_mutex_unlock(&g_mu); }

static __thread jmp_buf t_jb;
static const char *a_expr, *a_file, *a_func; static int a_line;
static void fake_assert(const char *e, const char *f, int l, const char *fn) { a_expr = e; a_file = f; a_line = l; a_func = fn; longjmp(t_jb, 1); }
static void *t_obj, *t_ti, *t_dest, *t_ret;
static void fake_throw(void *o, void *ti, void *d) { t_obj = o; t_ti = ti; t_dest = d; t_ret = __builtin_return_address(0); longjmp(t_jb, 1); }

static uint64_t g_assert_stub;
static void *assert_thread(void *arg) {
    (void)arg;
    if (!setjmp(t_jb)) ((void (*)(const char *, const char *, int, const char *))(uintptr_t)g_assert_stub)("frame != NULL", "src/gpu.c", 42, "claim_window");
    reset(); s2a_guest_why(0);
    return strdup(g_out);
}
// 调用后再有一条语句，编译器就不能把这次调用变成尾跳（尾跳时返回地址落在 main，量的就不是桩有没有多一帧）
__attribute__((noinline)) static void call_throw(void (*stub)(void *, void *, void *), void *o, void *ti) { stub(o, ti, (void *)0x1234); __asm__ volatile("" ::: "memory"); }

int main(void) {
    // ④
    char g[64];
    uint64_t same = s2a_guest_why_import("memcpy", 0x5000), zero = s2a_guest_why_import("__assert_fail", 0);
    snprintf(g, sizeof g, "memcpy→%#llx、0→%#llx", (unsigned long long)same, (unsigned long long)zero);
    ck(same == 0x5000 && zero == 0, "④ 别的名字 / 原地址 0 原样返回", "memcpy→0x5000、0→0", g);
    // ①
    uint64_t as = s2a_guest_why_import("__assert_fail", (uint64_t)(uintptr_t)fake_assert);
    g_assert_stub = as;
    pthread_t th; void *tout = NULL;
    pthread_create(&th, NULL, assert_thread, NULL); pthread_join(th, &tout);
    int args = a_expr && !strcmp(a_expr, "frame != NULL") && !strcmp(a_file, "src/gpu.c") && a_line == 42 && !strcmp(a_func, "claim_window");
    ck(as && as != (uint64_t)(uintptr_t)fake_assert && args, "① 接管入口进真 __assert_fail", "入口 ≠ 原地址、四个参数原样", args ? "原样" : "不对");
    const char *want = "【红】游戏断言失败：frame != NULL（src/gpu.c:42，函数 claim_window）";
    ck(tout && strstr(tout, want) != NULL, "① 本线程 Break 打断言原文", want, tout && *(char *)tout ? (char *)tout : "（空）");
    reset(); s2a_guest_why(0);
    ck(!strstr(g_out, "游戏断言失败"), "① 别的线程 Break 不打", "没有「游戏断言失败」", g_on ? g_out : "（空）");
    free(tout);
    // ②
    static const char tname[] = "St13runtime_error", msg[] = "boom";
    uint64_t ti[2] = {0, (uint64_t)(uintptr_t)tname}, obj[2] = {0, (uint64_t)(uintptr_t)msg}, other[2] = {0, (uint64_t)(uintptr_t)msg};
    uint64_t ts = s2a_guest_why_import("__cxa_throw", (uint64_t)(uintptr_t)fake_throw);
    void (*stub)(void *, void *, void *) = (void (*)(void *, void *, void *))(uintptr_t)ts;
    void *ret_expect = NULL;
    if (!setjmp(t_jb)) call_throw(stub, obj, ti);
    ret_expect = t_ret;
    int targs = t_obj == obj && t_ti == ti && t_dest == (void *)0x1234;
    char rb[96]; snprintf(rb, sizeof rb, "参数%s、返回地址在 call_throw 里：%s", targs ? "原样" : "不对",
        (uintptr_t)ret_expect > (uintptr_t)call_throw && (uintptr_t)ret_expect < (uintptr_t)call_throw + 64 ? "是" : "否");
    ck(ts && ts != (uint64_t)(uintptr_t)fake_throw && targs && (uintptr_t)ret_expect > (uintptr_t)call_throw && (uintptr_t)ret_expect < (uintptr_t)call_throw + 64,
       "② 汇编桩尾跳真 __cxa_throw", "参数原样、返回地址在调用方（没多一帧）", rb);
    if (!setjmp(t_jb)) call_throw(stub, other, ti);   // 不在栈上的那个（后抛）
    uint64_t stk[16] = {0}; stk[5] = (uint64_t)(uintptr_t)obj;
    reset(); s2a_guest_why((uint64_t)(uintptr_t)stk);
    ck(strstr(g_out, "【红】游戏没接住的 C++ 异常：类型 St13runtime_error，what() boom") && strstr(g_out, "sp+0x28") && !strstr(g_out, "游戏断言失败"),
       "② 栈上引用着的异常打类型与 what()", "类型 St13runtime_error，what() boom、sp+0x28；不打别的线程的断言", g_on ? g_out : "（空）");
    stk[5] = 0; reset(); s2a_guest_why((uint64_t)(uintptr_t)stk);
    ck(!strstr(g_out, "C++ 异常"), "② 对象不在栈上不打", "没有「C++ 异常」", g_on ? g_out : "（空）");
    for (int i = 0; i < 70; i++) if (!setjmp(t_jb)) call_throw(stub, other, ti);
    if (!setjmp(t_jb)) call_throw(stub, obj, ti);
    stk[3] = (uint64_t)(uintptr_t)obj; reset(); s2a_guest_why((uint64_t)(uintptr_t)stk);
    ck(strstr(g_out, "what() boom") && strstr(g_out, "sp+0x18"), "② 环绕回后最新的照样找得到", "抛 72 次后 what() boom、sp+0x18", g_on ? g_out : "（空）");
    // ③
    s2a_guest_why_dbg("hello\n", 6); s2a_guest_why_dbg("world", 5);
    stk[3] = 0; reset(); s2a_guest_why(0);
    ck(strstr(g_out, "[游戏] hello\n") && strstr(g_out, "[游戏] world\n") && strstr(g_out, "共 12 字节"), "③ 调试输出两条", "「[游戏] hello」「[游戏] world」、共 12 字节", g_on ? g_out : "（空）");
    char big[1000]; memset(big, 'x', sizeof big); big[999] = '\n';
    for (int i = 0; i < 5; i++) s2a_guest_why_dbg(big, sizeof big);
    s2a_guest_why_dbg("tail", 4);
    reset(); s2a_guest_why(0);
    ck(!strstr(g_out, "hello") && strstr(g_out, "[游戏] tail\n") && strstr(g_out, "最后 4096 字节"), "③ 超过 4 KB 只留最后 4 KB", "没有 hello、有 tail、最后 4096 字节", strstr(g_out, "tail") ? "有 tail" : g_out);
    return bad ? 1 : 0;
}
