// 等别的线程在建的着色器时把等待者的急迫度借给建造者（nvn_mtl.m flight_wait_locked，11-02 GTA III：游戏渲染线程在 shader_load_depth 里干等
//   后台预取队列 dm.nvn.sh-pre（QOS_CLASS_BACKGROUND）上一支卡在读库缺页的着色器，超过 10 秒，UE 挂死看门狗故意崩溃；dispatch group 没有属主，系统不做优先级继承）。
// 直接包含生产 nvn_mtl.m，调生产函数 flight_wait_locked。建造者 = BACKGROUND 队列上的线程，在等待开始前、等待中各读一次自己线程的基础调度优先级（THREAD_EXTENDED_INFO pth_priority，含借来的 override；不读随负载衰减的 pth_curpri）。
// 期望（按 Darwin QoS 档位手写，与被测实现无关）：BACKGROUND 基础优先级 4；显式覆盖 pthread_override_qos_class_start_np 在本机实测封顶 DEFAULT（31：要 USER_INITIATED /
//   USER_INTERACTIVE 都得 31，要 UTILITY 得 20，11-02 独立小程序量）。DEFAULT 已出后台档的 CPU 与 I/O 节流（节流 I/O 档只给 BACKGROUND / UTILITY），10 秒卡的正是节流
//   借来的档封顶等待者自己的档：进程被压了 QoS（11-23 门禁：本机门禁步有时按 UTILITY 起，taskpolicy -c utility 实测等待者 20、借到 20；
//   -c background 等待者 4、借到 4），原先死判 ≥ 31，一台机器的门禁红、另一台绿。所以期望 = min(31, 等待者等待前自己的基础优先级)：
//   ① 登记了建造者（生产路径 shader_load_depth 建 flight 时记 pthread_self）→ 等待中建造者优先级 ≥ 期望（借到了），等待前 ≤ 20（确实是后台档）
//   ② 没登记建造者（= 改前：dispatch_group_wait 干等，没人可借）→ 等待中不高于等待前（反证：夹具真能测出没借到的情形）
//   等待者自己就不比建造者高（进程被压到后台档）：没有更高的档可借，测不出，打一行 SKIP 写明、不算过也不算红
#include "nvn_mtl_view.h"   // nvn_mtl.m 的声明视图（tools/nvn_mtl_view.py）：nvn_mtl.m 编一次、各单测共用，链 $(NVN_MTL_VIEW_LIB)
#include <mach/mach.h>
static unsigned checks, fails;
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) fails++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
static int pri_of(mach_port_t t) {
    thread_extended_info_data_t i; mach_msg_type_number_t n = THREAD_EXTENDED_INFO_COUNT;
    kern_return_t r = thread_info(t, THREAD_EXTENDED_INFO, (thread_info_t)&i, &n);
    // 读基础优先级 pth_priority（QoS 档与借来的 override 都落在这上面），不读 pth_curpri：分时线程的当前优先级随占用 CPU 衰减，
    //   负载高时 override 已生效也会读到 31 衰减后的 20（11-21 门禁 ① 假红）；判据要问的是「借到没有」，不是此刻调度器给了几
    return r == KERN_SUCCESS ? i.pth_priority : -1;
}
static int curpri(void) { mach_port_t t = mach_thread_self(); int p = pri_of(t); mach_port_deallocate(mach_task_self(), t); return p; }
static _Atomic int g_want = 31;   // ① 读到这一档就算借到（主线程在等待前按自己的档定）
// 12-11：建造者不再是一开始就在后台档队列上起的块。门禁机负载 40–56 时后台档线程整段被饿（7 天 10 次、12-04 起），
//   它连「登记好了」都发不出来，等待者干等到 alarm(30) 被 SIGALRM 杀（make 报 Alarm clock，组记「异常退出（rc=2）」）。现在：
//   建造者由主线程 pthread_create（随主线程的档，立刻跑）：登记自己、挂上 flight、发「好了」，然后才自降到 BACKGROUND（降档那一刻可能被当场换下，
//   所以信号必须在降档之前发）；之后它只等「收尾」信号。等待前 / 等待中的优先级都由别的线程（主线程、正常档的观察线程）用 thread_info 读建造者的线程端口，
//   不靠建造者自己在后台档被调度；
//   等待带上限（① 10 秒、② 1 秒）：借用坏了是 ① FAIL，不是挂死
typedef struct { ShaderFlight *f; int reg, b0, b1; uint64_t lim; mach_port_t port; dispatch_semaphore_t ready, go, fin; } Shw;
static void *builder_main(void *a) {
    Shw *w = a;
    if (w->reg) w->f->builder = pthread_self();
    os_unfair_lock_lock(&g_shader_lock); if (!g_shader_flights) g_shader_flights = [NSMutableDictionary dictionary]; g_shader_flights[@"t"] = w->f; os_unfair_lock_unlock(&g_shader_lock);
    w->port = pthread_mach_thread_np(pthread_self());
    dispatch_semaphore_signal(w->ready);
    pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);   // 生产里建造者在后台预取队列（QOS_CLASS_BACKGROUND）上
    dispatch_semaphore_wait(w->fin, DISPATCH_TIME_FOREVER);
    os_unfair_lock_lock(&g_shader_lock); [g_shader_flights removeObjectForKey:@"t"]; dispatch_group_leave(w->f->done); os_unfair_lock_unlock(&g_shader_lock);
    return NULL;
}
static void *observer_main(void *a) {
    Shw *w = a;
    dispatch_semaphore_wait(w->go, DISPATCH_TIME_FOREVER);
    // 等到等待者真进了 flight_wait_locked 再读：生产函数先借优先级（override）、再解 g_shader_lock，故拿得到锁 = 借这一步已做完（或 ② 根本没借）
    while (!os_unfair_lock_trylock(&g_shader_lock)) usleep(1000);
    os_unfair_lock_unlock(&g_shader_lock);
    // 借来的优先级按事件判：连续读，直到读到借到的档或上限（① 5 秒：负载高时系统施加 override 可能晚于这一刻，11-21 门禁负载 70 下 ① 假红过）；
    //   ② 反证没人借，用短窗：200 ms 内一直 ≤ 20（负载高时只会漏检，不会假红）
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); int hi = -1;
    for (;;) { int p = pri_of(w->port); if (p > hi) hi = p; if ((w->reg && p >= g_want) || clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 >= w->lim) break; usleep(1000); }
    w->b1 = hi; dispatch_semaphore_signal(w->fin);
    return NULL;
}
static void one(int register_builder, int *before, int *during, int *waiter) {
    static Shw w;   // ② 的建造者没人借档、收尾可能很晚才轮到它跑：放静态区，进程退出前一直有效
    w = (Shw){ .reg = register_builder, .b0 = -1, .b1 = -1, .lim = register_builder ? 5000000000ull : 200000000ull,
               .ready = dispatch_semaphore_create(0), .go = dispatch_semaphore_create(0), .fin = dispatch_semaphore_create(0) };
    w.f = [ShaderFlight new]; w.f->done = dispatch_group_create(); dispatch_group_enter(w.f->done);
    pthread_t bt, ot;
    pthread_create(&bt, NULL, builder_main, &w); pthread_detach(bt);
    dispatch_semaphore_wait(w.ready, DISPATCH_TIME_FOREVER);
    // 等建造者降到后台档（它降档前还在正常档，很快跑到那一步）：读它的端口到 ≤ 20，至多 5 秒；读不到就照实记下最后一次读数，① 判红而不是挂死
    for (uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);;) { w.b0 = pri_of(w.port); if ((w.b0 >= 0 && w.b0 <= 20) || clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0 >= 5000000000ull) break; usleep(1000); }
    *waiter = curpri();   // 等待者（本线程）自己的基础优先级：能借出去的上限
    g_want = *waiter < 31 ? *waiter : 31;
    pthread_create(&ot, NULL, observer_main, &w);
    os_unfair_lock_lock(&g_shader_lock); dispatch_semaphore_signal(w.go);
    int done_; (void)flight_wait_locked(w.f, register_builder ? 10000 : 1000, &done_);   // 生产函数：持锁进入、内部解锁；带上限，借用坏了不挂死
    pthread_join(ot, NULL);
    *before = w.b0; *during = w.b1;
}
int main(void) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0); alarm(30);
    int b0, b1, w; one(1, &b0, &b1, &w);
    int want = w < 31 ? w : 31;
    if (want <= b0) {
        printf("SKIP ①② 等待者自己的基础优先级只有 %d、不比建造者（%d）高（进程被压到后台档）：没有更高的档可借，这一环境测不出优先级借用\n", w, b0);
        printf("✓ t_nvn_shwait：0 项，0 项失败（跳过：等待者 %d ≤ 建造者 %d）\n", w, b0);
        return 0;
    }
    VERIFY(b0 >= 0 && b0 <= 20 && b1 >= want, "① 登记了建造者：建造者优先级 等待前 %d（期望 ≤ 20，后台档）→ 等待中 %d（期望 ≥ %d = min(31, 等待者自己的 %d)，借到了）", b0, b1, want, w);
    int c0; one(0, &c0, &b1, &w);
    VERIFY(c0 >= 0 && c0 <= 20 && b1 >= 0 && b1 <= c0, "② 反证 没登记建造者（改前干等）：等待前 %d → 等待中 %d（期望不高于等待前，没借到）", c0, b1);
    printf("%s t_nvn_shwait：%u 项，%u 项失败\n", fails ? "✗" : "✓", checks, fails);
    return fails != 0;
} }
