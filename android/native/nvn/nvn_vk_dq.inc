// SPDX-License-Identifier: MIT
// 两级回放：驱动的 vkCmd* 调用挪到一条单独的录制线程上做。由 backend_vulkan.c 包含（在它的全部 #include 之后、第一处 Vulkan 调用之前）。
//
// 来源：nx2android（shirai91/nx2android，MIT，Copyright (c) 2026 seedds）nxnative/dm/android/gfx_vk_dq.c；队列、录制线程、各调用的
// 参数拷贝照原文，改接的地方：
//   - 原文在设备入口表里把函数指针换成包装；本后端直接调 Vulkan 符号，所以在本文件末尾把用到的名字重定向到包装（#define vkCmdDraw w_vkCmdDraw …），
//     真入口用 vkGetDeviceProcAddr 取。
//   - 包装恒在，开关 debug.s2a.nvk_dq 运行时可切（dq_poll：每 64 次提交读一次，切换点在提交处、队列已清空）。关着时包装直接调驱动。
//   - 补上 vkCmdBeginQuery / vkCmdEndQuery；销毁命令池 / 释放命令缓冲 / 重置命令缓冲前先清空队列。
//
// 做法（原文注释的意思）：回放照旧准备每一笔绘制（状态、描述符集、管线），但它的 vkCmd* 调用只写进一个队列，由录制线程按同样的次序
// 录进同一个命令缓冲。命令缓冲的开始 / 结束 / 分配、队列提交、呈现先等录制线程把队列里的调用全做完（vk_dq_drain）：命令池要外部同步，
// 一次提交必须带着它之前录的全部内容。参数拷不了的调用（带不认识的 pNext 链）等队列清空后直接调。
// 生产者不止一条线程（回放线程、呈现线程），每条记录在自旋锁里写。
#include "../../../runtime/include/s2a_mono_wait.h"
#include "nvn_vk_thread.h"   // nvk_driver_thread_create（宿主单测直接 include 本文件，不经 backend_vulkan.c）
#include <errno.h>
#include <sched.h>
#include <stdatomic.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#define VKLOG(...) do { char dq_b_[256]; snprintf(dq_b_, sizeof dq_b_, __VA_ARGS__); nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", dq_b_); } while (0)
#define DQ_U __attribute__((unused))

#define DQ_CMDS(X) \
    X(vkCmdPipelineBarrier) X(vkCmdCopyBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkCmdFillBuffer) X(vkCmdUpdateBuffer) \
    X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdClearAttachments) X(vkCmdResolveImage) X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBeginRendering) \
    X(vkCmdEndRendering) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkUpdateDescriptorSets) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdSetViewport) X(vkCmdSetScissor) \
    X(vkCmdSetBlendConstants) X(vkCmdSetStencilReference) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetDepthBias) X(vkCmdSetLineWidth) X(vkCmdDraw) \
    X(vkCmdPushConstants) X(vkCmdDrawIndexed) X(vkCmdDrawIndirect) X(vkCmdDrawIndexedIndirect) X(vkCmdDispatch) X(vkCmdDispatchIndirect) X(vkCmdResetQueryPool) \
    X(vkCmdWriteTimestamp) X(vkCmdBindTransformFeedbackBuffersEXT) X(vkCmdBeginTransformFeedbackEXT) X(vkCmdEndTransformFeedbackEXT) X(vkCmdDrawIndirectByteCountEXT) X(vkCmdDrawIndirectCount) X(vkCmdDrawIndexedIndirectCount) X(vkCmdBeginQuery) X(vkCmdEndQuery) \
    X(vkCmdSetCullModeEXT) X(vkCmdSetFrontFaceEXT) X(vkCmdSetDepthBiasEnableEXT) X(vkCmdSetPrimitiveRestartEnableEXT) X(vkCmdSetPatchControlPointsEXT) \
    X(vkCmdSetPolygonModeEXT) X(vkCmdSetRasterizationSamplesEXT) X(vkCmdSetDepthClampEnableEXT) X(vkCmdSetDepthClipNegativeOneToOneEXT) \
    X(vkCmdSetDepthTestEnableEXT) X(vkCmdSetDepthWriteEnableEXT) X(vkCmdSetDepthCompareOpEXT) X(vkCmdSetDepthBoundsTestEnableEXT) X(vkCmdSetStencilTestEnableEXT) X(vkCmdSetStencilOpEXT)
#define DQ_SYNC(X) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkAllocateCommandBuffers) X(vkResetCommandPool) X(vkQueueSubmit) X(vkQueueBindSparse) X(vkQueuePresentKHR) X(vkQueueWaitIdle) X(vkDeviceWaitIdle) \
    X(vkDestroyCommandPool) X(vkFreeCommandBuffers) X(vkResetCommandBuffer)
#define DQ_REAL(f) static PFN_##f r_##f;
DQ_CMDS(DQ_REAL)   // 命令缓冲之外的那几个入口（提交、呈现、池）直接调符号：它们没有版本 / 扩展的问题，宿主用例对其中几个打了桩
#define DQ_OP(f) OP_##f,
enum { OP_WRAP, DQ_CMDS(DQ_OP) OP_FILL, OP_DQ_BEGIN_CMD, OP_DQ_END_CMD, OP_DQ_RESET_POOL, OP_DQ_CALL, OP_N };   // OP_FILL：暂存填充；后三个：命令缓冲 begin/end 与整池 reset 也交给录制线程
// 诊断读数：每类调用经过包装多少次（不管开关开没开）。backend_vulkan_wsi.inc 随「对象读数」每 300 帧打一行。
#define DQ_NAME(f) #f,
static const char *const g_dq_names[OP_N] = { "wrap", DQ_CMDS(DQ_NAME) "fill", "begin_command_buffer", "end_command_buffer", "reset_command_pool", "call" };
static uint64_t g_dq_cnt[OP_N];
#define DQ_COUNT(op) do { \
    if (__builtin_expect(atomic_load_explicit(&g_dq_stat, memory_order_relaxed), 0)) \
        __atomic_fetch_add(&g_dq_cnt[op], 1, __ATOMIC_RELAXED); \
} while (0)

// ---- the queue: one producer, one consumer; positions count bytes since the start (the ring index is position % dq_RING), records 16-byte aligned ----
enum { dq_RING = 32 << 20 };
typedef struct { uint32_t op, size; VkCommandBuffer cb; } dq_rec_hdr;   // size: the whole record, header included
// 按写入方分组。整组占一行，避免编译器分开摆放各成员或把别的状态挤进行尾。
static struct {
    _Alignas(64) uint8_t *g_dq_ring;
    _Atomic int g_dq_on;   // 提交处调整，生产者读
    _Atomic int g_dq_opt;
    _Atomic int g_dq_stat;
    _Atomic int g_dq_spin;
    _Atomic int batch;
    _Atomic int g_dq_poll_us;
    _Atomic uint64_t g_dq_wake_bytes;
} g_dq_config = {.g_dq_opt = 1, .g_dq_spin = 200};
static struct {
    _Alignas(64) _Atomic uint32_t g_dq_pl;   // 慢路从 dq_rec_begin 到 dq_rec_end 持有，快路由 owner + busy 保护
    _Atomic unsigned owner;
    unsigned pending, fast;
    uint64_t g_dq_w;   // 单写者，推进时用松序原子写，供 pending 旁读；录制线程仍只读已发布位置
    uint64_t g_dq_rd_cached;               // 只由拥有写权的生产者读写
    _Atomic uint64_t g_dq_pub;
    uint64_t g_dq_recs;                    // 单写者，诊断可并发读
} g_dq_producer;
static struct {
    _Alignas(64) _Atomic uint64_t g_dq_rd;
    _Atomic uint32_t g_dq_cur_op;   // 清空超时报出正在录制的调用
} g_dq_recorder;
static struct {
    _Alignas(64) _Atomic int g_dq_sleeping;
    _Atomic int g_dq_draining;     // 等清空的线程数，先返回的线程只撤自己的标记
    _Atomic uint64_t g_dq_t0;      // 录制线程睡着时首条发布的时刻
} g_dq_waiters;
_Static_assert(sizeof g_dq_config == 64 && sizeof g_dq_producer == 64 &&
               sizeof g_dq_recorder == 64 && sizeof g_dq_waiters == 64, "DQ cache lines");

#define g_dq_ring g_dq_config.g_dq_ring
#define g_dq_on g_dq_config.g_dq_on
#define g_dq_opt g_dq_config.g_dq_opt
#define g_dq_stat g_dq_config.g_dq_stat
#define g_dq_spin g_dq_config.g_dq_spin
#define g_dq_poll_us g_dq_config.g_dq_poll_us
#define g_dq_wake_bytes g_dq_config.g_dq_wake_bytes
#define g_dq_pl g_dq_producer.g_dq_pl
#define g_dq_w g_dq_producer.g_dq_w
#define g_dq_rd_cached g_dq_producer.g_dq_rd_cached
#define g_dq_pub g_dq_producer.g_dq_pub
#define g_dq_recs g_dq_producer.g_dq_recs
#define g_dq_rd g_dq_recorder.g_dq_rd
#define g_dq_cur_op g_dq_recorder.g_dq_cur_op
#define g_dq_sleeping g_dq_waiters.g_dq_sleeping
#define g_dq_draining g_dq_waiters.g_dq_draining
#define g_dq_t0 g_dq_waiters.g_dq_t0

static pthread_mutex_t g_dq_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_dq_cv, g_dq_dcv = PTHREAD_COND_INITIALIZER;   // g_dq_cv 在 vk_dq_init 里按单调时钟初始化（录制线程定时醒要用）；录制线程起来之前没有人睡在它上面，也没有人叫它
static int g_dq_fatal;   // 录制线程执行 begin/end/reset 失败时的首个 VkResult；__atomic_* 读写（plain int，适配 Clang）
static unsigned g_dq_fatal_op;
static pthread_mutex_t g_dq_failure_mu = PTHREAD_MUTEX_INITIALIZER;   // 报错和清除时把 VkResult 与 op 作为一对读写
// 录制线程上 begin 失败的命令缓冲：之后排到它上面的调用（含 end）一律不做，直到它再被 begin 成功——同直连路径上调用方见 begin 失败就不再往里录。
//   不跳的话录制线程会往没 begin 的缓冲上录屏障 / end（校验层 VUID-…-commandBuffer-recording）。
//   只在录制线程（dq_run）里改；调用方线程只在 vk_dq_drain 之后读写（此时队列已空、录制线程不碰它）
enum { DQ_DEAD_MAX = 16 };
static VkCommandBuffer g_dq_dead[DQ_DEAD_MAX];
static unsigned g_dq_ndead;
static uint64_t g_dq_dead_skip;   // 因此没做的调用数（诊断计数，relaxed 原子访问）
static inline int dq_cb_dead(VkCommandBuffer cb) { for (unsigned i = 0; i < g_dq_ndead; i++) if (g_dq_dead[i] == cb) return 1; return 0; }
static inline void dq_cb_revive(VkCommandBuffer cb) { for (unsigned i = 0; i < g_dq_ndead; i++) if (g_dq_dead[i] == cb) { g_dq_dead[i] = g_dq_dead[--g_dq_ndead]; return; } }
static inline void dq_cb_kill(VkCommandBuffer cb) {
    if (dq_cb_dead(cb)) return;
    if (g_dq_ndead == DQ_DEAD_MAX) { memmove(g_dq_dead, g_dq_dead + 1, (DQ_DEAD_MAX - 1) * sizeof *g_dq_dead); g_dq_ndead--; }   // 满了丢最早的一个
    g_dq_dead[g_dq_ndead++] = cb;
}
#define DQ_ON() atomic_load_explicit(&g_dq_on, memory_order_relaxed)
static uint64_t g_dq_drains, g_dq_direct;   // 两个诊断计数，各线程可能同时读写：一律 relaxed 原子访问
static _Atomic uint64_t g_dq_drain_calls;   // 累计进入 vk_dq_drain() 次数（供用例验证退休段零误 drain）
static _Atomic int g_dq_drain_diag = 0;     // nvk_dq_drain_diag=1 诊断开关（默认关零开销）
enum dq_bds_cls {
    DQ_BDS_NONLIB_GFX = 0,
    DQ_BDS_LP_MIXED,
    DQ_BDS_LP_SPLIT,
    DQ_BDS_LP_DYN,
    DQ_BDS_LP_STATIC,
    DQ_BDS_COMPUTE,
    DQ_BDS_INTERNAL,
    DQ_BDS_N
};
static uint64_t g_dq_dd_bds_cnt[DQ_BDS_N];
static uint64_t g_dq_dd_bds_rng[3]; // 动静拆分双组绑定区间（cls==DQ_BDS_LP_SPLIT && nset==2）：[0]=s01(cnt==2), [1]=s1(first==1,cnt==1), [2]=s0(first==0,cnt==1)
static uint64_t g_dq_dd_bds_ndyn;
static uint64_t g_dq_dd_bds_co_stc;
static uint64_t g_dq_dd_memo_hit;
static uint64_t g_dq_dd_memo_miss;
static uint64_t g_dq_dd_bds_skip;
static uint64_t g_dq_dd_bds_pfx;
static uint64_t g_dq_dd_pl_hit;
static uint64_t g_dq_dd_pl_miss;
static uint64_t g_dq_dd_rec_op_cnt[OP_N];
static uint64_t g_dq_dd_rec_op_ns[OP_N];
static _Thread_local uint8_t g_dq_tls_bds_user;
static DQ_U inline int dq_drain_diag_on(void) {
    return atomic_load_explicit(&g_dq_drain_diag, memory_order_relaxed) != 0;
}
static DQ_U void dq_dd_note_bindds(uint8_t cls, uint32_t ndyn, uint32_t co_stc,
                                   uint32_t nset, uint32_t first, uint32_t cnt) {
    g_dq_tls_bds_user = 1;
    if (cls < DQ_BDS_INTERNAL) __atomic_fetch_add(&g_dq_dd_bds_cnt[cls], 1, __ATOMIC_RELAXED);
    if (cls == DQ_BDS_LP_SPLIT && nset == 2) {
        const unsigned ri = cnt >= 2 ? 0u : (first >= 1 ? 1u : 2u);
        __atomic_fetch_add(&g_dq_dd_bds_rng[ri], 1, __ATOMIC_RELAXED);
    }
    if (ndyn) __atomic_fetch_add(&g_dq_dd_bds_ndyn, ndyn, __ATOMIC_RELAXED);
    if (co_stc) __atomic_fetch_add(&g_dq_dd_bds_co_stc, co_stc, __ATOMIC_RELAXED);
}
static DQ_U void dq_dd_note_desc_memo(uint32_t hit, uint32_t miss) {
    if (hit) __atomic_fetch_add(&g_dq_dd_memo_hit, hit, __ATOMIC_RELAXED);
    if (miss) __atomic_fetch_add(&g_dq_dd_memo_miss, miss, __ATOMIC_RELAXED);
}
static DQ_U void dq_dd_note_bindds_skip(void) {
    __atomic_fetch_add(&g_dq_dd_bds_skip, 1, __ATOMIC_RELAXED);
}
static DQ_U void dq_dd_note_bindds_pfx(void) {
    __atomic_fetch_add(&g_dq_dd_bds_pfx, 1, __ATOMIC_RELAXED);
}
static DQ_U void dq_dd_note_playout(int hit) {
    if (hit) __atomic_fetch_add(&g_dq_dd_pl_hit, 1, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&g_dq_dd_pl_miss, 1, __ATOMIC_RELAXED);
}
static void dq_drain_diag_reset_baseline(void) {
    for (int i = 0; i < DQ_BDS_N; i++)
        (void)__atomic_exchange_n(&g_dq_dd_bds_cnt[i], 0, __ATOMIC_RELAXED);
    for (int i = 0; i < 3; i++)
        (void)__atomic_exchange_n(&g_dq_dd_bds_rng[i], 0, __ATOMIC_RELAXED);
    (void)__atomic_exchange_n(&g_dq_dd_bds_ndyn, 0, __ATOMIC_RELAXED);
    (void)__atomic_exchange_n(&g_dq_dd_bds_co_stc, 0, __ATOMIC_RELAXED);
    (void)__atomic_exchange_n(&g_dq_dd_memo_hit, 0, __ATOMIC_RELAXED);
    (void)__atomic_exchange_n(&g_dq_dd_memo_miss, 0, __ATOMIC_RELAXED);
    (void)__atomic_exchange_n(&g_dq_dd_bds_skip, 0, __ATOMIC_RELAXED);
    (void)__atomic_exchange_n(&g_dq_dd_bds_pfx, 0, __ATOMIC_RELAXED);
    (void)__atomic_exchange_n(&g_dq_dd_pl_hit, 0, __ATOMIC_RELAXED);
    (void)__atomic_exchange_n(&g_dq_dd_pl_miss, 0, __ATOMIC_RELAXED);
    for (int i = 0; i < OP_N; i++) {
        (void)__atomic_exchange_n(&g_dq_dd_rec_op_cnt[i], 0, __ATOMIC_RELAXED);
        (void)__atomic_exchange_n(&g_dq_dd_rec_op_ns[i], 0, __ATOMIC_RELAXED);
    }
}
static DQ_U void dq_drain_diag_flush(int force) {
    (void)force;
    if (!dq_drain_diag_on()) return;
    uint64_t bds_cnt[DQ_BDS_N], bds_rng[3], tot_bds = 0, tot_rec = 0, tot_rec_ns = 0;
    for (int i = 0; i < DQ_BDS_N; i++) {
        bds_cnt[i] = __atomic_exchange_n(&g_dq_dd_bds_cnt[i], 0, __ATOMIC_RELAXED);
        tot_bds += bds_cnt[i];
    }
    for (int i = 0; i < 3; i++)
        bds_rng[i] = __atomic_exchange_n(&g_dq_dd_bds_rng[i], 0, __ATOMIC_RELAXED);
    const uint64_t bds_ndyn = __atomic_exchange_n(&g_dq_dd_bds_ndyn, 0, __ATOMIC_RELAXED);
    const uint64_t bds_co_stc = __atomic_exchange_n(&g_dq_dd_bds_co_stc, 0, __ATOMIC_RELAXED);
    const uint64_t memo_hit = __atomic_exchange_n(&g_dq_dd_memo_hit, 0, __ATOMIC_RELAXED);
    const uint64_t memo_miss = __atomic_exchange_n(&g_dq_dd_memo_miss, 0, __ATOMIC_RELAXED);
    uint64_t dedup[4];
    dedup[0] = __atomic_exchange_n(&g_dq_dd_bds_skip, 0, __ATOMIC_RELAXED);
    dedup[1] = __atomic_exchange_n(&g_dq_dd_bds_pfx, 0, __ATOMIC_RELAXED);
    dedup[2] = __atomic_exchange_n(&g_dq_dd_pl_hit, 0, __ATOMIC_RELAXED);
    dedup[3] = dedup[2] + __atomic_exchange_n(&g_dq_dd_pl_miss, 0, __ATOMIC_RELAXED);
    const uint64_t dedup_tot = dedup[0] + dedup[1] + dedup[3];
    uint64_t rec_bind_cnt = 0, rec_bind_ns = 0;
    for (int i = 0; i < OP_N; i++) {
        const uint64_t c = __atomic_exchange_n(&g_dq_dd_rec_op_cnt[i], 0, __ATOMIC_RELAXED);
        const uint64_t ns = __atomic_exchange_n(&g_dq_dd_rec_op_ns[i], 0, __ATOMIC_RELAXED);
        tot_rec += c;
        tot_rec_ns += ns;
        if (i == OP_vkCmdBindDescriptorSets) { rec_bind_cnt = c; rec_bind_ns = ns; }
    }
    if (tot_rec) {
        char rline[192];
        snprintf(rline, sizeof rline, "nvk dq-drain-sites: recorder=total(n=%llu,%.2fms)",
                 (unsigned long long)tot_rec, (double)tot_rec_ns / 1e6);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", rline);
    }
    if (tot_bds || memo_hit || memo_miss || rec_bind_cnt || dedup_tot) {
        char line[640];
        snprintf(line, sizeof line,
            "nvk dq-drain-sites: bindds=[lp_split=%llu,lp_mixed=%llu,lp_dyn=%llu,lp_stc=%llu,nonlib=%llu,cs=%llu,int=%llu] rng=[s01=%llu,s1=%llu,s0=%llu] ndyn=%llu co_stc=%llu memo=[hit=%llu,miss=%llu] rec_bind_ns=%llu rec_bind_cnt=%llu dedup=[skip=%llu,pfx=%llu,pl_hit=%llu,pl_ask=%llu]",
            (unsigned long long)bds_cnt[DQ_BDS_LP_SPLIT],
            (unsigned long long)bds_cnt[DQ_BDS_LP_MIXED],
            (unsigned long long)bds_cnt[DQ_BDS_LP_DYN],
            (unsigned long long)bds_cnt[DQ_BDS_LP_STATIC],
            (unsigned long long)bds_cnt[DQ_BDS_NONLIB_GFX],
            (unsigned long long)bds_cnt[DQ_BDS_COMPUTE],
            (unsigned long long)bds_cnt[DQ_BDS_INTERNAL],
            (unsigned long long)bds_rng[0],
            (unsigned long long)bds_rng[1],
            (unsigned long long)bds_rng[2],
            (unsigned long long)bds_ndyn,
            (unsigned long long)bds_co_stc,
            (unsigned long long)memo_hit,
            (unsigned long long)memo_miss,
            (unsigned long long)rec_bind_ns,
            (unsigned long long)rec_bind_cnt,
            (unsigned long long)dedup[0],
            (unsigned long long)dedup[1],
            (unsigned long long)dedup[2],
            (unsigned long long)dedup[3]);
        nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", line);
    }
}
// 观察线程与长帧账各占一位，开关更新互不覆盖。录制线程每批沿用原来
// 判定是否计时的一次读；关闭观察时既不占槽，也不向线程局部标记写零。
enum { DQ_OBS_HITCH = 1u };
_Alignas(64) static _Atomic unsigned g_dq_observers;
static inline unsigned dq_observers(void) {
    return atomic_load_explicit(&g_dq_observers, memory_order_relaxed);
}
static inline int dq_hitch_on(void) { return (dq_observers() & DQ_OBS_HITCH) != 0; }
#include "nvn_vk_stage_watchdog.inc"
static pthread_t g_dq_rec_th;                          // 录制线程（读它的 CPU 时间用，见 nvn_vk_dbg_dq_thread_cpu_ns）

// 录制线程怎么等活（调试开关，开会话时读、之后每 64 次提交再读；通过同一套开关调节）：
//   nvk_dq_spin     没活时先 sched_yield 自旋几次再睡。缺省 200；0 = 直接睡。
//   nvk_dq_poll_us  睡法：0 = 睡到被叫醒；>0 = 定时醒（起始间隔这么多微秒，醒来没活就翻倍退避，封顶 DQ_POLL_MAX_US），靠定时醒把积压的活取走。
//   nvk_dq_wake_kb  生产者何时叫醒睡着的录制线程：0 = 每发布一条记录都叫；>0 = 积压不到这么多 KB 不叫（清空、环满、定时醒不受此限，积压最多等到下一次定时醒 / 过线 / 清空）。
// 低功耗优化开关 debug.s2a.nvk_dq_opt（缺省开；0 = 生产者用 sched_yield、默认逐条唤醒、逐条发布读指针 便于真机 A/B）
static int dq_read_opt_flag(void) { return nvn_plat_flag("nvk_dq_opt", 1) != 0; }   // 调试门同 nvn_plat_flag：玩家包只用缺省值
static inline void dq_cpu_pause(void) {
#if defined(__aarch64__)
    for (int k_ = 0; k_ < 16; k_++) __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    for (int k_ = 0; k_ < 16; k_++) __asm__ __volatile__("pause" ::: "memory");
#else
    sched_yield();
#endif
}
static inline void dq_pl_lock(void) {
    if (__builtin_expect(atomic_exchange_explicit(&g_dq_pl, 1u, memory_order_acquire) == 0u, 1)) return;
    unsigned spins = 0;
    for (;;) {
        while (atomic_load_explicit(&g_dq_pl, memory_order_relaxed)) {
            if (spins < 32) {
                spins++;
                dq_cpu_pause();
            } else {
                sched_yield();
            }
        }
        if (atomic_exchange_explicit(&g_dq_pl, 1u, memory_order_acquire) == 0u) return;
    }
}

static inline void dq_pl_unlock(void) {
    atomic_store_explicit(&g_dq_pl, 0u, memory_order_release);
}

// 同一生产者可以保留写权，但不能跨调用持有不可抢占的锁。慢路持 pl 先撤销写权，
// 只等已经进入的那条写完。槽位不复用、不指向 TLS，线程退出也能收尾，超出的线程走逐条发布。
enum { DQ_WRITERS = 64 };
static _Atomic unsigned dq_writer_count;
static _Atomic int dq_busy[DQ_WRITERS + 1];
static _Thread_local unsigned dq_writer;

static void dq_batch_reclaim(void) {   // 已持 pl
    unsigned old = atomic_exchange(&g_dq_producer.owner, 0);
    if (!old) return;
    while (atomic_load(&dq_busy[old])) dq_cpu_pause();
    if (g_dq_producer.pending) {
        atomic_store(&g_dq_pub, g_dq_w);
        g_dq_producer.pending = 0;
    }
}

static void dq_batch_enter(size_t need) {
    if (!dq_writer) dq_writer = atomic_fetch_add(&dq_writer_count, 1) + 1;
    if (dq_writer <= DQ_WRITERS && atomic_load(&g_dq_producer.owner) == dq_writer) {
        // 两侧均用 seq_cst：撤权方看见 busy，或本线程复查发现写权已撤。
        atomic_store(&dq_busy[dq_writer], 1);
        if (atomic_load(&g_dq_producer.owner) == dq_writer &&
            g_dq_w % dq_RING + need <= dq_RING && g_dq_w + need - g_dq_rd_cached <= dq_RING) {
            g_dq_producer.fast = dq_writer;
            return;
        }
        atomic_store(&dq_busy[dq_writer], 0);
    }
    dq_pl_lock();
    dq_batch_reclaim();   // 换线程、回绕和环满等待前先发布，快路绝不等录制线程腾空间
}

static void dq_batch_leave(void) {
    unsigned fast = g_dq_producer.fast;
    if (fast) {
        g_dq_producer.fast = 0;
        atomic_store(&dq_busy[fast], 0);
    } else {
        if (dq_writer <= DQ_WRITERS) atomic_store(&g_dq_producer.owner, dq_writer);
        dq_pl_unlock();
    }
}

static int dq_batch_small(const dq_rec_hdr *h) {
    if (h->size > 4096) return 0;
    switch (h->op) {
    case OP_vkCmdBindPipeline: case OP_vkCmdBindDescriptorSets: case OP_vkCmdBindVertexBuffers:
    case OP_vkCmdBindIndexBuffer: case OP_vkCmdPushConstants: case OP_vkCmdSetViewport:
    case OP_vkCmdSetScissor: case OP_vkCmdSetBlendConstants: case OP_vkCmdSetStencilReference:
    case OP_vkCmdSetStencilCompareMask: case OP_vkCmdSetStencilWriteMask: case OP_vkCmdSetDepthBias:
    case OP_vkCmdSetLineWidth: case OP_vkCmdSetCullModeEXT: case OP_vkCmdSetFrontFaceEXT:
    case OP_vkCmdSetDepthBiasEnableEXT: case OP_vkCmdSetPrimitiveRestartEnableEXT:
    case OP_vkCmdSetPatchControlPointsEXT: case OP_vkCmdSetPolygonModeEXT:
    case OP_vkCmdSetRasterizationSamplesEXT: case OP_vkCmdSetDepthClampEnableEXT:
    case OP_vkCmdSetDepthClipNegativeOneToOneEXT: case OP_vkCmdSetDepthTestEnableEXT:
    case OP_vkCmdSetDepthWriteEnableEXT: case OP_vkCmdSetDepthCompareOpEXT:
    case OP_vkCmdSetDepthBoundsTestEnableEXT: case OP_vkCmdSetStencilTestEnableEXT:
    case OP_vkCmdSetStencilOpEXT:
        return 1;
    default: return 0;   // draw、dispatch、屏障、结束通道、提交等均立即发布
    }
}

enum { DQ_POLL_MAX_US = 2000 };
// 诊断读数（nvk_diag 的 GPUTIME 位 开着才计；backend_vulkan_wsi.inc 随「对象读数」每 300 帧打一行）
enum { DQS_SLEEP, DQS_TMO, DQS_TMO_WORK, DQS_WAKE, DQS_DRAIN_WAIT, DQS_DRAIN_NS, DQS_N };   // 录制线程进睡眠次数 / 定时醒次数 / 其中醒来发现有活的次数 / 生产者真去叫醒的次数 / 清空要等的次数 / 清空等待总纳秒
static uint64_t g_dq_st[DQS_N];
#define DQ_ST(i, v) do { if (atomic_load_explicit(&g_dq_stat, memory_order_relaxed)) __atomic_fetch_add(&g_dq_st[i], (uint64_t)(v), __ATOMIC_RELAXED); } while (0)
static uint64_t dq_now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
// 长帧绑定/DQ 伴随行（开关 nvk_hitch_log，vk_dq_init 锁存）：关着时热路仅 1 次 relaxed 读、零 clock_gettime。
static _Atomic uint64_t g_dq_fr_ring_wait_ns, g_dq_fr_ring_wait_n;
static _Atomic uint64_t g_dq_fr_drain_wait_ns, g_dq_fr_drain_wait_n;
static _Atomic uint64_t g_dq_fr_op_ns[OP_N], g_dq_fr_op_cnt[OP_N];
static void dq_hitch_reset(void) {
    atomic_store_explicit(&g_dq_fr_ring_wait_ns, 0, memory_order_relaxed);
    atomic_store_explicit(&g_dq_fr_ring_wait_n, 0, memory_order_relaxed);
    atomic_store_explicit(&g_dq_fr_drain_wait_ns, 0, memory_order_relaxed);
    atomic_store_explicit(&g_dq_fr_drain_wait_n, 0, memory_order_relaxed);
    for (int i = 0; i < OP_N; i++) {
        atomic_store_explicit(&g_dq_fr_op_ns[i], 0, memory_order_relaxed);
        atomic_store_explicit(&g_dq_fr_op_cnt[i], 0, memory_order_relaxed);
    }
}
static DQ_U void dq_hitch_take(uint64_t *rw_ns, uint64_t *rw_n, uint64_t *dw_ns, uint64_t *dw_n,
                               uint64_t op_ns[OP_N], uint64_t op_cnt[OP_N]) {
    const uint64_t rns = atomic_exchange_explicit(&g_dq_fr_ring_wait_ns, 0, memory_order_relaxed);
    const uint64_t rn  = atomic_exchange_explicit(&g_dq_fr_ring_wait_n, 0, memory_order_relaxed);
    const uint64_t dns = atomic_exchange_explicit(&g_dq_fr_drain_wait_ns, 0, memory_order_relaxed);
    const uint64_t dn  = atomic_exchange_explicit(&g_dq_fr_drain_wait_n, 0, memory_order_relaxed);
    if (rw_ns) *rw_ns = rns;
    if (rw_n) *rw_n = rn;
    if (dw_ns) *dw_ns = dns;
    if (dw_n) *dw_n = dn;
    for (int i = 0; i < OP_N; i++) {
        const uint64_t ons = atomic_exchange_explicit(&g_dq_fr_op_ns[i], 0, memory_order_relaxed);
        const uint64_t oc  = atomic_exchange_explicit(&g_dq_fr_op_cnt[i], 0, memory_order_relaxed);
        if (op_ns) op_ns[i] = ons;
        if (op_cnt) op_cnt[i] = oc;
    }
}
// 等待分布读数（同样 nvk_diag 的 GPUTIME 位 开着才计）：两张直方图——
//   睡着后的等活：录制线程睡着期间，第一条被发布的记录从发布到它醒来开始录的间隔（叫醒、定时醒、调度的全部等待；录制线程醒着时发布的记录没有「睡」带来的等待，不计）；
//   清空等待：vk_dq_drain 从进来到队列清空的时长（回放线程在这段时间里干等）。
// 桶上界（微秒）20 / 50 / 100 / 200 / 500 / 1000 / 2000 / 5000，最后一桶 ≥ 5000；另记最大值（纳秒）。
enum { DQH_N = 9 };
static const uint32_t g_dq_hb_us[DQH_N - 1] = { 20, 50, 100, 200, 500, 1000, 2000, 5000 };
static const char *const g_dq_hb_name[DQH_N] = { "<20", "<50", "<100", "<200", "<500", "<1000", "<2000", "<5000", ">=5000" };
static uint64_t g_dq_hw[DQH_N], g_dq_hd[DQH_N];   // 睡着后的等活 / 清空等待：各桶次数
static uint64_t g_dq_hw_max, g_dq_hd_max;         // 对应的最大值（纳秒）
static void dq_hist_add(uint64_t *h, uint64_t *mx, uint64_t ns) {
    unsigned i = 0; while (i < DQH_N - 1 && ns >= (uint64_t)g_dq_hb_us[i] * 1000u) i++;
    __atomic_fetch_add(&h[i], 1, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(mx, __ATOMIC_RELAXED);
    while (ns > m && !__atomic_compare_exchange_n(mx, &m, ns, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
static unsigned dq_hist_pct(const uint64_t *h, uint64_t total, unsigned pct) {   // 第 pct 百分位落在哪个桶（total = 0 时返回 0）
    uint64_t need = (total * pct + 99) / 100, acc = 0; if (!need) need = 1;
    for (unsigned i = 0; i < DQH_N; i++) { acc += h[i]; if (acc >= need) return i; }
    return DQH_N - 1;
}
// 读数行：取走（清零）两张直方图，写成一行。backend_vulkan_wsi.inc 每 300 帧调一次
static DQ_U void dq_lat_line(char *b, size_t n) {
    uint64_t w[DQH_N], d[DQH_N], wt = 0, dt = 0;
    for (int i = 0; i < DQH_N; i++) { w[i] = __atomic_exchange_n(&g_dq_hw[i], 0, __ATOMIC_RELAXED); wt += w[i]; d[i] = __atomic_exchange_n(&g_dq_hd[i], 0, __ATOMIC_RELAXED); dt += d[i]; }
    const uint64_t wm = __atomic_exchange_n(&g_dq_hw_max, 0, __ATOMIC_RELAXED), dm = __atomic_exchange_n(&g_dq_hd_max, 0, __ATOMIC_RELAXED);
    snprintf(b, n, "两级回放等待分布（近 300 帧，微秒）：录制线程睡着后第一条记录从发布到被录 %llu 次，p50 %s、p99 %s、最大 %.0f；清空等待 %llu 次，p50 %s、p99 %s、最大 %.0f",
        (unsigned long long)wt, wt ? g_dq_hb_name[dq_hist_pct(w, wt, 50)] : "-", wt ? g_dq_hb_name[dq_hist_pct(w, wt, 99)] : "-", (double)wm / 1000.0,
        (unsigned long long)dt, dt ? g_dq_hb_name[dq_hist_pct(d, dt, 50)] : "-", dt ? g_dq_hb_name[dq_hist_pct(d, dt, 99)] : "-", (double)dm / 1000.0);
}

static void dq_wake(void) { if (atomic_load(&g_dq_sleeping)) { DQ_ST(DQS_WAKE, 1); pthread_mutex_lock(&g_dq_mu); pthread_cond_signal(&g_dq_cv); pthread_mutex_unlock(&g_dq_mu); } }
static void vk_dq_drain(void) {
    atomic_fetch_add_explicit(&g_dq_drain_calls, 1, memory_order_relaxed);
    if (!g_dq_ring) return;
    if (atomic_load_explicit(&g_dq_config.batch, memory_order_relaxed)) {
        dq_pl_lock();
        dq_batch_reclaim();
        dq_pl_unlock();
    }
    uint64_t w = atomic_load(&g_dq_pub);   // 到此刻已经写完的记录（原文在自旋锁里读写位置；这里读已发布的位置，免得开关关着时每个调用都过一次锁。别的线程正写到一半的那条不算，它那次调用还没返回）
    if (atomic_load_explicit(&g_dq_rd, memory_order_acquire) >= w) return;
    const int st_on = atomic_load_explicit(&g_dq_stat, memory_order_relaxed);
    const int hl_on = dq_hitch_on();
    const uint64_t t0 = (st_on || hl_on) ? dq_now_ns() : 0;
    __atomic_fetch_add(&g_dq_drains, 1, __ATOMIC_RELAXED); dq_wake();
    if (atomic_load_explicit(&g_dq_opt, memory_order_relaxed)) {
        for (int i = 0; i < 64 && atomic_load_explicit(&g_dq_rd, memory_order_acquire) < w; i++) dq_cpu_pause();
    }
    // Let the recorder run before paying the condition-wait cost for a short backlog.
    for (int i = 0; i < 2000 && atomic_load_explicit(&g_dq_rd, memory_order_acquire) < w; ++i)
        sched_yield();
    if (atomic_load_explicit(&g_dq_rd, memory_order_acquire) >= w) goto done;
    pthread_mutex_lock(&g_dq_mu); atomic_fetch_add(&g_dq_draining, 1);
    while (atomic_load_explicit(&g_dq_rd, memory_order_acquire) < w) { pthread_cond_signal(&g_dq_cv);
        struct timespec dl; clock_gettime(CLOCK_MONOTONIC, &dl); dl.tv_sec += 1;
        if (s2a_cond_wait_mono(&g_dq_dcv, &g_dq_mu, &dl)) { uint64_t rd = atomic_load(&g_dq_rd); static _Atomic int n; unsigned cur = atomic_load_explicit(&g_dq_cur_op, memory_order_relaxed);
            if (atomic_fetch_add_explicit(&n, 1, memory_order_relaxed) < 20) VKLOG("[RED] two-stage replay: a drain waits over 1 s: written %llu, published %llu, read %llu; the recorder is at op %u (%s)",
                (unsigned long long)w, (unsigned long long)atomic_load(&g_dq_pub), (unsigned long long)rd, cur, cur < OP_N ? g_dq_names[cur] : "?"); } }
    atomic_fetch_sub(&g_dq_draining, 1); pthread_mutex_unlock(&g_dq_mu);
done:
    if (t0) {
        const uint64_t ns = dq_now_ns() - t0;
        if (st_on) { DQ_ST(DQS_DRAIN_WAIT, 1); DQ_ST(DQS_DRAIN_NS, ns); dq_hist_add(g_dq_hd, &g_dq_hd_max, ns); }
        if (hl_on) { atomic_fetch_add_explicit(&g_dq_fr_drain_wait_ns, ns, memory_order_relaxed); atomic_fetch_add_explicit(&g_dq_fr_drain_wait_n, 1, memory_order_relaxed); }
    }
}
static void *dq_rec_begin(uint32_t op, VkCommandBuffer cb, size_t n) {   // room for a record with n bytes after its header
    size_t need = (sizeof(dq_rec_hdr) + n + 15) & ~(size_t)15;   // 16-byte records: the ring's end always has room for a whole header
    if (need > dq_RING / 4) return NULL;   // (no call copies that much: such a call is made directly)
    if (atomic_load_explicit(&g_dq_config.batch, memory_order_relaxed)) dq_batch_enter(need);
    else dq_pl_lock();   // released by dq_rec_end
    size_t off = (size_t)(g_dq_w % dq_RING);
    // 上次 acquire 到的读位置只会落后。按它算还有空间时不必读另一核的缓存行。
    // 保留两个环满循环的原文和缩进，供覆盖等待及唤醒的变异用例使用。
    if (off + need > dq_RING) {   // the rest of the ring is skipped
        if (__builtin_expect(g_dq_w + (dq_RING - off) - g_dq_rd_cached > dq_RING, 0)) {
            const uint64_t rw0_ = (__builtin_expect(dq_hitch_on(), 0) &&
                                   g_dq_w + (dq_RING - off) - atomic_load_explicit(&g_dq_rd, memory_order_acquire) > dq_RING) ? dq_now_ns() : 0;
        for (int sp_ = 0; g_dq_w + (dq_RING - off) - atomic_load_explicit(&g_dq_rd, memory_order_acquire) > dq_RING; sp_++) {
            dq_wake();
            if (atomic_load_explicit(&g_dq_opt, memory_order_relaxed) && sp_ < 32) dq_cpu_pause();
            else sched_yield();
        }
            if (rw0_) {
                atomic_fetch_add_explicit(&g_dq_fr_ring_wait_ns, dq_now_ns() - rw0_, memory_order_relaxed);
                atomic_fetch_add_explicit(&g_dq_fr_ring_wait_n, 1, memory_order_relaxed);
            }
            g_dq_rd_cached = atomic_load_explicit(&g_dq_rd, memory_order_acquire);
        }
        dq_rec_hdr *h = (dq_rec_hdr *)(g_dq_ring + off); h->op = OP_WRAP; h->size = (uint32_t)(dq_RING - off); __atomic_store_n(&g_dq_w, g_dq_w + dq_RING - off, __ATOMIC_RELAXED); atomic_store_explicit(&g_dq_pub, g_dq_w, memory_order_release); off = 0;
    }
    if (__builtin_expect(g_dq_w + need - g_dq_rd_cached > dq_RING, 0)) {
        const uint64_t rw1_ = (__builtin_expect(dq_hitch_on(), 0) &&
                               g_dq_w + need - atomic_load_explicit(&g_dq_rd, memory_order_acquire) > dq_RING) ? dq_now_ns() : 0;
    for (int sp_ = 0; g_dq_w + need - atomic_load_explicit(&g_dq_rd, memory_order_acquire) > dq_RING; sp_++) {
        dq_wake();
        if (atomic_load_explicit(&g_dq_opt, memory_order_relaxed) && sp_ < 32) dq_cpu_pause();
        else sched_yield();
    }
        if (rw1_) {
            atomic_fetch_add_explicit(&g_dq_fr_ring_wait_ns, dq_now_ns() - rw1_, memory_order_relaxed);
            atomic_fetch_add_explicit(&g_dq_fr_ring_wait_n, 1, memory_order_relaxed);
        }
        g_dq_rd_cached = atomic_load_explicit(&g_dq_rd, memory_order_acquire);
    }
    dq_rec_hdr *h = (dq_rec_hdr *)(g_dq_ring + off); h->op = op; h->size = (uint32_t)need; h->cb = cb;
    return h + 1;
}
static void dq_rec_end(void *payload) {
    dq_rec_hdr *h = (dq_rec_hdr *)payload - 1;
    const uint64_t w = g_dq_w + h->size;
    __atomic_store_n(&g_dq_w, w, __ATOMIC_RELAXED);
    __atomic_store_n(&g_dq_recs, g_dq_recs + 1, __ATOMIC_RELAXED);
    const int batch = atomic_load_explicit(&g_dq_config.batch, memory_order_relaxed);
    if (batch) {
        if (dq_writer <= DQ_WRITERS && dq_batch_small(h) && ++g_dq_producer.pending < 32 &&
            !atomic_load_explicit(&g_dq_sleeping, memory_order_relaxed)) {
            dq_batch_leave();
            return;
        }
        g_dq_producer.pending = 0;
    }
    // Capture before publication. The recorder can retire and recycle this slot immediately.
    const int is_call = h->op == OP_DQ_CALL;
    atomic_store(&g_dq_pub, w);   // (seq_cst, against the recorder's sleep flag: either it sees this record or this sees it asleep)
    if (batch) dq_batch_leave();
    else dq_pl_unlock();
    if (atomic_load(&g_dq_sleeping)) {   // 录制线程醒着就不用叫：它做完手头的会看到这一条
        if (atomic_load_explicit(&g_dq_stat, memory_order_relaxed) && !atomic_load_explicit(&g_dq_t0, memory_order_relaxed)) {   // 读数：记下睡着期间第一条记录发布的时刻（只在睡着时记，醒着时发布的记录不读时钟）
            uint64_t z = 0; atomic_compare_exchange_strong_explicit(&g_dq_t0, &z, dq_now_ns(), memory_order_relaxed, memory_order_relaxed);
        }
        // The worker can already be waiting for this callback, with no later publish or drain.
        if (is_call) { dq_wake(); return; }
        const uint64_t wb = atomic_load_explicit(&g_dq_wake_bytes, memory_order_relaxed), rd = atomic_load_explicit(&g_dq_rd, memory_order_acquire);   // 睡着时 g_dq_rd 不动，读它不会和录制线程抢缓存行
        if (!wb || (w > rd && w - rd >= wb)) dq_wake();   // 按批叫（wb > 0）：积压不够就让它睡着，等定时醒 / 下一次过线 / 清空来叫（w <= rd：别的生产者发布了更靠后的记录、已被取走，这一条也做完了，积压为零）
    }
}
// copying helpers: a record is a fixed struct followed by its arrays
#define DQ_ARR(T, p, n) ((n) && (p) ? (size_t)(n) * sizeof(T) : 0)
static uint8_t *dq_put(uint8_t **at, const void *src, size_t n) { uint8_t *d = *at; if (n) memcpy(d, src, n); *at += n; return d; }

// ---- the recorder thread ----
typedef struct { VkPipelineStageFlags src, dst; VkDependencyFlags dep; uint32_t nm, nb, ni; } a_barrier;
typedef struct { VkBuffer s, d; uint32_t n; } a_copybuf;
typedef struct { VkBuffer b; VkImage i; VkImageLayout l; uint32_t n; } a_b2i;
typedef struct { VkImage i; VkImageLayout l; VkBuffer b; uint32_t n; } a_i2b;
typedef struct { VkImage si; VkImageLayout sl; VkImage di; VkImageLayout dl; uint32_t n; VkFilter f; } a_img2;
typedef struct { VkBuffer b; VkDeviceSize off, size; uint32_t data; } a_fill;
typedef struct { VkBuffer b; VkDeviceSize off, size; } a_upd;
typedef struct { VkImage i; VkImageLayout l; VkClearColorValue c; VkClearDepthStencilValue ds; uint32_t n; } a_clrimg;
typedef struct { uint32_t na, nr; } a_clratt;
typedef struct { VkRenderPassBeginInfo bi; VkRenderPassAttachmentBeginInfo ab; int has_ab; VkSubpassContents c; } a_rpbegin;
typedef struct { VkRenderingInfo ri; int has_d, has_s; VkRenderingAttachmentInfo d, s; } a_rbegin;
typedef struct { VkPipelineBindPoint bp; VkPipeline p; } a_bindpipe;
typedef struct { VkPipelineBindPoint bp; VkPipelineLayout l; uint32_t first, n, ndyn; } a_sets;
typedef struct { VkDevice dev; uint32_t nwrite; uint32_t pad; } a_updesc;   // 后面跟 nwrite 个 VkWriteDescriptorSet，再跟按值拷进来的 info / view 数组；指针暂存成相对本记录 payload 的偏移
typedef struct { VkCommandBuffer cb; VkCommandBufferUsageFlags flags; } a_dq_begin;
typedef struct { VkDevice dev; VkCommandPool pool; VkCommandPoolResetFlags flags; } a_dq_pool;
typedef struct { uint32_t first, n; } a_range;
typedef struct { VkBuffer b; VkDeviceSize off; VkIndexType t; } a_index;
typedef struct { float c[4]; } a_blend;
typedef struct { VkStencilFaceFlags f; uint32_t v; } a_stencil;
typedef struct { float c, clamp, slope; } a_bias;
typedef struct { uint32_t v; } a_u32;
typedef struct { VkStencilFaceFlags f; VkStencilOp fail, pass, dfail; VkCompareOp cmp; } a_stencil_op;
typedef struct { uint32_t a, b, c, d; int32_t e; uint32_t f; } a_draw;
typedef struct { VkPipelineLayout l; VkShaderStageFlags st; uint32_t off, size; } a_push;
typedef struct { VkBuffer b; VkDeviceSize off; uint32_t n, stride; } a_indirect;
typedef struct { VkQueryPool p; uint32_t first, n; } a_qreset;
typedef struct { VkPipelineStageFlagBits st; VkQueryPool p; uint32_t q; } a_ts;
typedef struct { uint32_t first, n; int has_sizes, has_bufs, has_offs; } a_xfb;
typedef struct { uint32_t inst, first_inst; VkBuffer b; VkDeviceSize off; uint32_t ctr_off, stride; } a_bytecount;
typedef struct { VkBuffer b; VkDeviceSize off; VkBuffer cb; VkDeviceSize coff; uint32_t max, stride; } a_indcount;
typedef struct { VkQueryPool p; uint32_t q; VkQueryControlFlags fl; } a_query;
// 暂存填充（对照 iOS nvn_rec.h 的常量缓冲拷贝线程 ubc_*）：核心把常量缓冲拷进本段临时上传片，一款大型开放世界游戏（01007EF00011E000）神庙场景每帧约 1.1 万次、44 MB，占回放线程可观的一块。
// 这份拷贝排进同一个队列由录制线程按序做：GPU 只在提交之后读上传片，而 vkEndCommandBuffer 先清空队列，所以提交前一定拷完；
// 核心改来源内存之前按票号等（nvn_gpu_arena_fill_wait）。票号在生产者自旋锁里递增，录制线程按记录顺序做，所以「已做完」单调。
typedef struct { void *d; const void *s; uint64_t n, seq; } a_memfill;
static _Atomic uint64_t g_fill_seq, g_fill_done;
// 代拷（nvn_gpu_arena_fill_take）：核心改来源内存之前，相交、还没开始的那几笔由核心自己拷，不再干等录制线程把它前面的活全做完。
// 一台骁龙 8 至尊版手机上的读数（一款大型开放世界游戏洞内走动，每帧）：交异步填约 1,400 次、改内存前等填完约 260 次，
// 游戏线程 15.1% 时间耗在等待里的 sched_yield，录制线程 58.6% 在 sched_yield 空转——等的那一笔前面排着的绘制记录才是大头。
// 每笔填充一个状态字（按票号取模的旁挂表），字里带票号：w = 票号 << 2 | 状态，状态 0 未开始 / 1 有人在拷 / 2 拷完。
//   拷贝权：谁把 (票号, 0) CAS 成 (票号, 1) 谁拷，拷完 release 存 (票号, 2)。录制线程处理 OP_FILL 时 CAS 失败：
//     看到 (票号, 1) = 生产者正拷，等到 2 再往下（很少见，生产者拷的就是这一笔）；看到 (票号, 2) 或别的票号 = 生产者拷完了，跳过拷贝。
//   g_fill_done 只由录制线程按记录顺序推进：每一条都确认「已拷完」（自己拷完，或 acquire 读到 2）之后才 release 存它的票号，
//     所以「票号 ≤ g_fill_done 的都已拷完」不变；代拷不动 g_fill_done（新票号被代拷、旧票号还在排队时，水位不能越过旧票号）。
//   槽复用：生产者给新票号占槽时，槽里的旧票号若还不是 2 就先代拷 / 等它到 2（容量 FILL_TAB 远大于核心同时挂着的 UBF_N = 256，正常碰不到）；
//     所以槽里换成别的票号意味着旧票号已拷完，录制线程据此跳过。字里带票号，迟到的 CAS 不会误改复用后的槽。
//   内存序：拷贝者的 memcpy →（release 存 2）→ 另一方 acquire 读到 2 / CAS 失败时 acquire 读到的值，所以
//     ① 核心 rp_ub_fill_fence 返回时，相交的每一笔的读来源都 happens-before 核心随后改来源的写（内容是填充那一刻的）；
//     ② 录制线程推进 g_fill_done 与之后的提交（vkEndCommandBuffer 先清空队列）都在拷贝之后，GPU 读上传片时内容已在；
//     ③ 槽里的 d / s / n 由生产者在 release 存 (票号, 0) 之前写，代拷方 CAS 成功（acquire）后读，录制线程只用记录里自己那份。
enum { FILL_TAB_BASE = 1024, FILL_TAB = 2048, FILL_TODO = 0, FILL_BUSY = 1, FILL_DONE = 2 };   // FILL_TAB 是 2 的幂（Step 2D10-B1 扩窗至 2048，nvk_bind_dq_headroom=0 退回 1024）
#define FILL_W(seq, st) ((uint64_t)(seq) << 2 | (uint64_t)(st))
typedef struct { _Atomic uint64_t w; void *d; const void *s; uint64_t n; } dq_fill_slot;
static dq_fill_slot g_fill_tab[FILL_TAB];
static uint32_t g_fill_mask = FILL_TAB - 1;   // vk_dq_init 锁存（队列已空）：nvk_bind_dq_headroom=1 → 2047，=0 → 1023
#ifndef DQ_FILL_REC_HOOK
#define DQ_FILL_REC_HOOK(a) ((void)0)   // 用例钩子：录制线程认领了一笔、开拷之前（宿主用例在这里停住录制线程，造「录制线程正在拷」）
#endif
static void dq_fill_run(const a_memfill *a) {   // 录制线程
    _Atomic uint64_t *w = &g_fill_tab[a->seq & g_fill_mask].w;
    uint64_t e = FILL_W(a->seq, FILL_TODO);
    if (atomic_compare_exchange_strong_explicit(w, &e, FILL_W(a->seq, FILL_BUSY), memory_order_acquire, memory_order_acquire)) {
        DQ_FILL_REC_HOOK(a);
        memcpy(a->d, a->s, (size_t)a->n);
        atomic_store_explicit(w, FILL_W(a->seq, FILL_DONE), memory_order_release);
    } else if (e == FILL_W(a->seq, FILL_BUSY)) {
        for (int sp_ = 0; atomic_load_explicit(w, memory_order_acquire) == FILL_W(a->seq, FILL_BUSY); sp_++) {
            if (atomic_load_explicit(&g_dq_opt, memory_order_relaxed) && sp_ < 32) dq_cpu_pause();
            else sched_yield();
        }
    }   // 否则生产者已拷完（2，或槽已换成更新的票号）：跳过
    atomic_store_explicit(&g_fill_done, a->seq, memory_order_release);
}
// 让票号 t 这一笔拷完（生产者）。返回 0 = 早已拷完；1 = 本线程拷的；2 = 录制线程正在拷，等它拷完
static int dq_fill_take(uint64_t t) {
    if (!t || atomic_load_explicit(&g_fill_done, memory_order_acquire) >= t) return 0;
    dq_fill_slot *sl = &g_fill_tab[t & g_fill_mask];
    uint64_t e = FILL_W(t, FILL_TODO);
    if (atomic_compare_exchange_strong_explicit(&sl->w, &e, FILL_W(t, FILL_BUSY), memory_order_acquire, memory_order_acquire)) {
        memcpy(sl->d, sl->s, (size_t)sl->n);
        atomic_store_explicit(&sl->w, FILL_W(t, FILL_DONE), memory_order_release);
        return 1;
    }
    if (e != FILL_W(t, FILL_BUSY)) return 0;
    for (int sp_ = 0; atomic_load_explicit(&sl->w, memory_order_acquire) == FILL_W(t, FILL_BUSY); sp_++) {
        if (atomic_load_explicit(&g_dq_opt, memory_order_relaxed) && sp_ < 32) dq_cpu_pause();
        else sched_yield();
    }
    return 2;
}

static void dq_note_failure(unsigned op, VkResult rr) {
    pthread_mutex_lock(&g_dq_failure_mu);
    int expected = VK_SUCCESS;
    if (__atomic_compare_exchange_n(&g_dq_fatal, &expected, (int)rr, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        g_dq_fatal_op = op;
    pthread_mutex_unlock(&g_dq_failure_mu);
}

struct dq_failure { int result; unsigned op; };
// 在录制线程上按队列次序回调 fn(ctx, cb)：排在它前面的录制都已做完。回调里只许用 dq_raw_* 出口和叶子锁（不许取 g_mu /
// g_submit_mu、不许 vk_dq_drain——回放线程可能正持着它们等队列清空）。回 1 = 已入队；0 = 两级回放没开，调用方自己同步做。
typedef struct { void (*fn)(void *ctx, VkCommandBuffer cb); void *ctx; } a_dq_call;
static _Thread_local stage_mark g_dq_rec_stage;   // 录制线程当前的 WD_RECORD 标记：OP_DQ_CALL 回调期间暂离，回调自己报它在做的阶段
static void dq_poll(void);
static inline void dq_barrier_break(VkCommandBuffer cb);
static DQ_U int vk_dq_call(VkCommandBuffer cb, void (*fn)(void *ctx, VkCommandBuffer cb), void *ctx) {
    dq_barrier_break(cb);   // 回调可以经 dq_raw_* 录制命令。
    dq_poll();   // 异步提交不经 dq_queue_submit_drained，开关在这里跟（每 64 次读一次）；切到关时本次就回 0，调用方走同步提交
    if (!DQ_ON() || !g_dq_ring) return 0;
    uint8_t *base = dq_rec_begin(OP_DQ_CALL, cb, sizeof(a_dq_call));
    if (!base) return 0;
    *(a_dq_call *)base = (a_dq_call){fn, ctx};
    dq_rec_end(base);
    return 1;
}
static struct dq_failure dq_take_failure(void) {
    pthread_mutex_lock(&g_dq_failure_mu);
    struct dq_failure failure = {__atomic_exchange_n(&g_dq_fatal, VK_SUCCESS, __ATOMIC_RELAXED), g_dq_fatal_op};
    g_dq_fatal_op = 0;
    pthread_mutex_unlock(&g_dq_failure_mu);
    return failure;
}

static void dq_run(const dq_rec_hdr *h) {
    const uint8_t *p = (const uint8_t *)(h + 1); VkCommandBuffer cb = h->cb;
    // OP_DQ_CALL 不跳：回调自己看 cb 死没死（异步提交要把「开段 / 结束失败」变成段失败，跳过它工作线程就永远等不到结果）
    if (g_dq_ndead && cb && h->op != OP_DQ_BEGIN_CMD && h->op != OP_DQ_CALL && dq_cb_dead(cb)) { __atomic_fetch_add(&g_dq_dead_skip, 1, __ATOMIC_RELAXED); return; }
    switch (h->op) {
    case OP_vkCmdPipelineBarrier: { const a_barrier *a = (const void *)p; const uint8_t *q = p + sizeof *a;
        const VkMemoryBarrier *m = (const void *)q; q += a->nm * sizeof *m; const VkBufferMemoryBarrier *b = (const void *)q; q += a->nb * sizeof *b; const VkImageMemoryBarrier *im = (const void *)q;
        r_vkCmdPipelineBarrier(cb, a->src, a->dst, a->dep, a->nm, a->nm ? m : NULL, a->nb, a->nb ? b : NULL, a->ni, a->ni ? im : NULL); break; }
    case OP_vkCmdCopyBuffer: { const a_copybuf *a = (const void *)p; r_vkCmdCopyBuffer(cb, a->s, a->d, a->n, (const VkBufferCopy *)(p + sizeof *a)); break; }
    case OP_vkCmdCopyBufferToImage: { const a_b2i *a = (const void *)p; r_vkCmdCopyBufferToImage(cb, a->b, a->i, a->l, a->n, (const VkBufferImageCopy *)(p + sizeof *a)); break; }
    case OP_vkCmdCopyImageToBuffer: { const a_i2b *a = (const void *)p; r_vkCmdCopyImageToBuffer(cb, a->i, a->l, a->b, a->n, (const VkBufferImageCopy *)(p + sizeof *a)); break; }
    case OP_vkCmdCopyImage: { const a_img2 *a = (const void *)p; r_vkCmdCopyImage(cb, a->si, a->sl, a->di, a->dl, a->n, (const VkImageCopy *)(p + sizeof *a)); break; }
    case OP_vkCmdBlitImage: { const a_img2 *a = (const void *)p; r_vkCmdBlitImage(cb, a->si, a->sl, a->di, a->dl, a->n, (const VkImageBlit *)(p + sizeof *a), a->f); break; }
    case OP_vkCmdResolveImage: { const a_img2 *a = (const void *)p; r_vkCmdResolveImage(cb, a->si, a->sl, a->di, a->dl, a->n, (const VkImageResolve *)(p + sizeof *a)); break; }
    case OP_vkCmdFillBuffer: { const a_fill *a = (const void *)p; r_vkCmdFillBuffer(cb, a->b, a->off, a->size, a->data); break; }
    case OP_vkCmdUpdateBuffer: { const a_upd *a = (const void *)p; r_vkCmdUpdateBuffer(cb, a->b, a->off, a->size, p + sizeof *a); break; }
    case OP_vkCmdClearColorImage: { const a_clrimg *a = (const void *)p; r_vkCmdClearColorImage(cb, a->i, a->l, &a->c, a->n, (const VkImageSubresourceRange *)(p + sizeof *a)); break; }
    case OP_vkCmdClearDepthStencilImage: { const a_clrimg *a = (const void *)p; r_vkCmdClearDepthStencilImage(cb, a->i, a->l, &a->ds, a->n, (const VkImageSubresourceRange *)(p + sizeof *a)); break; }
    case OP_vkCmdClearAttachments: { const a_clratt *a = (const void *)p; const VkClearAttachment *at = (const void *)(p + sizeof *a);
        r_vkCmdClearAttachments(cb, a->na, at, a->nr, (const VkClearRect *)(at + a->na)); break; }
    case OP_vkCmdBeginRenderPass: { a_rpbegin a; memcpy(&a, p, sizeof a); const uint8_t *q = p + sizeof a;
        a.bi.pClearValues = a.bi.clearValueCount ? (const VkClearValue *)q : NULL; q += a.bi.clearValueCount * sizeof(VkClearValue);
        if (a.has_ab) { a.ab.pAttachments = (const VkImageView *)q; a.bi.pNext = &a.ab; } else a.bi.pNext = NULL;
        r_vkCmdBeginRenderPass(cb, &a.bi, a.c); break; }
    case OP_vkCmdEndRenderPass: r_vkCmdEndRenderPass(cb); break;
    case OP_vkCmdBeginRendering: { a_rbegin a; memcpy(&a, p, sizeof a);
        a.ri.pColorAttachments = a.ri.colorAttachmentCount ? (const VkRenderingAttachmentInfo *)(p + sizeof a) : NULL;
        a.ri.pDepthAttachment = a.has_d ? &a.d : NULL; a.ri.pStencilAttachment = a.has_s ? &a.s : NULL; r_vkCmdBeginRendering(cb, &a.ri); break; }
    case OP_vkCmdEndRendering: r_vkCmdEndRendering(cb); break;
    case OP_vkCmdBindPipeline: { const a_bindpipe *a = (const void *)p; r_vkCmdBindPipeline(cb, a->bp, a->p); break; }
    case OP_vkUpdateDescriptorSets: {
        const a_updesc *a = (const void *)p;
        VkWriteDescriptorSet *w = (VkWriteDescriptorSet *)(void *)(p + sizeof *a);
        for (uint32_t i = 0; i < a->nwrite; i++) {
            if (w[i].pBufferInfo) w[i].pBufferInfo = (const VkDescriptorBufferInfo *)(const void *)(p + (uintptr_t)w[i].pBufferInfo);
            if (w[i].pImageInfo) w[i].pImageInfo = (const VkDescriptorImageInfo *)(const void *)(p + (uintptr_t)w[i].pImageInfo);
            if (w[i].pTexelBufferView) w[i].pTexelBufferView = (const VkBufferView *)(const void *)(p + (uintptr_t)w[i].pTexelBufferView);
        }
        r_vkUpdateDescriptorSets(a->dev, a->nwrite, w, 0, NULL);
        break; }
    case OP_DQ_BEGIN_CMD: { const a_dq_begin *a = (const void *)p; VkCommandBufferBeginInfo bi; memset(&bi, 0, sizeof bi); bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO; bi.flags = a->flags;
        VkResult rr = vkBeginCommandBuffer(a->cb, &bi); if (rr != VK_SUCCESS) { dq_note_failure(h->op, rr); dq_cb_kill(a->cb); } else dq_cb_revive(a->cb); break; }
    case OP_DQ_CALL: {   // 回调里卡住要按它自己报的阶段算（异步提交报 submit），不能记在外层 record 上
        const a_dq_call *a = (const void *)p;
        const stage_mark rec = g_dq_rec_stage;
        if (rec) { stage_leave(rec); g_dq_rec_stage = 0; }
        a->fn(a->ctx, cb);
        if (rec) g_dq_rec_stage = stage_enter(WD_RECORD);
        break; }
    case OP_DQ_END_CMD: { VkCommandBuffer cb_end; memcpy(&cb_end, p, sizeof cb_end); VkResult rr = vkEndCommandBuffer(cb_end); if (rr != VK_SUCCESS) dq_note_failure(h->op, rr); break; }
    case OP_DQ_RESET_POOL: { const a_dq_pool *a = (const void *)p; VkResult rr = vkResetCommandPool(a->dev, a->pool, a->flags); if (rr != VK_SUCCESS) dq_note_failure(h->op, rr); break; }
    case OP_vkCmdBindDescriptorSets: { const a_sets *a = (const void *)p; const VkDescriptorSet *s = (const void *)(p + sizeof *a);
        r_vkCmdBindDescriptorSets(cb, a->bp, a->l, a->first, a->n, s, a->ndyn, a->ndyn ? (const uint32_t *)(s + a->n) : NULL); break; }
    case OP_vkCmdBindVertexBuffers: { const a_range *a = (const void *)p; const VkBuffer *b = (const void *)(p + sizeof *a);
        r_vkCmdBindVertexBuffers(cb, a->first, a->n, b, (const VkDeviceSize *)(b + a->n)); break; }
    case OP_vkCmdBindIndexBuffer: { const a_index *a = (const void *)p; r_vkCmdBindIndexBuffer(cb, a->b, a->off, a->t); break; }
    case OP_vkCmdSetViewport: { const a_range *a = (const void *)p; r_vkCmdSetViewport(cb, a->first, a->n, (const VkViewport *)(p + sizeof *a)); break; }
    case OP_vkCmdSetScissor: { const a_range *a = (const void *)p; r_vkCmdSetScissor(cb, a->first, a->n, (const VkRect2D *)(p + sizeof *a)); break; }
    case OP_vkCmdSetBlendConstants: { const a_blend *a = (const void *)p; r_vkCmdSetBlendConstants(cb, a->c); break; }
    case OP_vkCmdSetStencilReference: { const a_stencil *a = (const void *)p; r_vkCmdSetStencilReference(cb, a->f, a->v); break; }
    case OP_vkCmdSetStencilCompareMask: { const a_stencil *a = (const void *)p; r_vkCmdSetStencilCompareMask(cb, a->f, a->v); break; }
    case OP_vkCmdSetStencilWriteMask: { const a_stencil *a = (const void *)p; r_vkCmdSetStencilWriteMask(cb, a->f, a->v); break; }
    case OP_vkCmdSetDepthBias: { const a_bias *a = (const void *)p; r_vkCmdSetDepthBias(cb, a->c, a->clamp, a->slope); break; }
    case OP_vkCmdSetCullModeEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetCullModeEXT(cb, (VkCullModeFlags)a->v); break; }
    case OP_vkCmdSetFrontFaceEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetFrontFaceEXT(cb, (VkFrontFace)a->v); break; }
    case OP_vkCmdSetDepthBiasEnableEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetDepthBiasEnableEXT(cb, (VkBool32)a->v); break; }
    case OP_vkCmdSetPrimitiveRestartEnableEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetPrimitiveRestartEnableEXT(cb, (VkBool32)a->v); break; }
    case OP_vkCmdSetPatchControlPointsEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetPatchControlPointsEXT(cb, a->v); break; }
    case OP_vkCmdSetPolygonModeEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetPolygonModeEXT(cb, (VkPolygonMode)a->v); break; }
    case OP_vkCmdSetRasterizationSamplesEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetRasterizationSamplesEXT(cb, (VkSampleCountFlagBits)a->v); break; }
    case OP_vkCmdSetDepthClampEnableEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetDepthClampEnableEXT(cb, (VkBool32)a->v); break; }
    case OP_vkCmdSetDepthClipNegativeOneToOneEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetDepthClipNegativeOneToOneEXT(cb, (VkBool32)a->v); break; }
    case OP_vkCmdSetDepthTestEnableEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetDepthTestEnableEXT(cb, (VkBool32)a->v); break; }
    case OP_vkCmdSetDepthWriteEnableEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetDepthWriteEnableEXT(cb, (VkBool32)a->v); break; }
    case OP_vkCmdSetDepthCompareOpEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetDepthCompareOpEXT(cb, (VkCompareOp)a->v); break; }
    case OP_vkCmdSetDepthBoundsTestEnableEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetDepthBoundsTestEnableEXT(cb, (VkBool32)a->v); break; }
    case OP_vkCmdSetStencilTestEnableEXT: { const a_u32 *a = (const void *)p; r_vkCmdSetStencilTestEnableEXT(cb, (VkBool32)a->v); break; }
    case OP_vkCmdSetStencilOpEXT: { const a_stencil_op *a = (const void *)p; r_vkCmdSetStencilOpEXT(cb, a->f, a->fail, a->pass, a->dfail, a->cmp); break; }
    case OP_vkCmdSetLineWidth: { float w; memcpy(&w, p, sizeof w); r_vkCmdSetLineWidth(cb, w); break; }
    case OP_vkCmdDraw: { const a_draw *a = (const void *)p; r_vkCmdDraw(cb, a->a, a->b, a->c, a->d); break; }
    case OP_vkCmdDrawIndexed: { const a_draw *a = (const void *)p; r_vkCmdDrawIndexed(cb, a->a, a->b, a->c, a->e, a->f); break; }
    case OP_vkCmdPushConstants: { const a_push *a = (const void *)p; r_vkCmdPushConstants(cb, a->l, a->st, a->off, a->size, p + sizeof *a); break; }
    case OP_vkCmdDrawIndirect: { const a_indirect *a = (const void *)p; r_vkCmdDrawIndirect(cb, a->b, a->off, a->n, a->stride); break; }
    case OP_vkCmdDrawIndexedIndirect: { const a_indirect *a = (const void *)p; r_vkCmdDrawIndexedIndirect(cb, a->b, a->off, a->n, a->stride); break; }
    case OP_vkCmdDispatch: { const a_draw *a = (const void *)p; r_vkCmdDispatch(cb, a->a, a->b, a->c); break; }
    case OP_vkCmdDispatchIndirect: { const a_indirect *a = (const void *)p; r_vkCmdDispatchIndirect(cb, a->b, a->off); break; }
    case OP_vkCmdResetQueryPool: { const a_qreset *a = (const void *)p; r_vkCmdResetQueryPool(cb, a->p, a->first, a->n); break; }
    case OP_vkCmdWriteTimestamp: { const a_ts *a = (const void *)p; r_vkCmdWriteTimestamp(cb, a->st, a->p, a->q); break; }
    case OP_vkCmdBindTransformFeedbackBuffersEXT: { const a_xfb *a = (const void *)p; const VkBuffer *b = (const void *)(p + sizeof *a); const VkDeviceSize *o = (const void *)(b + a->n);
        r_vkCmdBindTransformFeedbackBuffersEXT(cb, a->first, a->n, b, o, a->has_sizes ? o + a->n : NULL); break; }
    case OP_vkCmdBeginTransformFeedbackEXT: case OP_vkCmdEndTransformFeedbackEXT: { const a_xfb *a = (const void *)p; const VkBuffer *b = (const void *)(p + sizeof *a);
        const VkDeviceSize *o = (const void *)(b + (a->has_bufs ? a->n : 0));
        (h->op == OP_vkCmdBeginTransformFeedbackEXT ? r_vkCmdBeginTransformFeedbackEXT : r_vkCmdEndTransformFeedbackEXT)(cb, a->first, a->n, a->has_bufs ? b : NULL, a->has_offs ? o : NULL); break; }
    case OP_vkCmdDrawIndirectCount: { const a_indcount *a = (const void *)p; r_vkCmdDrawIndirectCount(cb, a->b, a->off, a->cb, a->coff, a->max, a->stride); break; }
    case OP_vkCmdDrawIndexedIndirectCount: { const a_indcount *a = (const void *)p; r_vkCmdDrawIndexedIndirectCount(cb, a->b, a->off, a->cb, a->coff, a->max, a->stride); break; }
    case OP_vkCmdDrawIndirectByteCountEXT: { const a_bytecount *a = (const void *)p; r_vkCmdDrawIndirectByteCountEXT(cb, a->inst, a->first_inst, a->b, a->off, a->ctr_off, a->stride); break; }
    case OP_vkCmdBeginQuery: { const a_query *a = (const void *)p; r_vkCmdBeginQuery(cb, a->p, a->q, a->fl); break; }
    case OP_vkCmdEndQuery: { const a_query *a = (const void *)p; r_vkCmdEndQuery(cb, a->p, a->q); break; }
    case OP_FILL: dq_fill_run((const a_memfill *)(const void *)p); break;
    default: break;
    }
}
#ifdef __ANDROID__
// 录制线程是每帧必经的帧线程：常驻进 ADPF 会话（android/native/adpf_hint.c），不靠忙线程扫描的阈值。弱引用：没链 ADPF 的夹具地址为空
void s2a_adpf_pin_self(void) __attribute__((weak));
int s2a_android_set_thread_nice(int nice_value) __attribute__((weak));
void s2a_capacity_enter_recorder(int creator_tid) __attribute__((weak));
void s2a_capacity_leave(int role) __attribute__((weak));
static void dq_leave_capacity(void *unused) {
    (void)unused;
    if (s2a_capacity_leave) s2a_capacity_leave(1);
}
#endif
static void dq_run_timed(const dq_rec_hdr *h) {
    const uint64_t t0 = dq_now_ns();
    dq_run(h);
    const uint64_t dt = dq_now_ns() - t0;
    if (h->op < OP_N) {
        atomic_fetch_add_explicit(&g_dq_fr_op_ns[h->op], dt, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_dq_fr_op_cnt[h->op], 1, memory_order_relaxed);
        if (dq_drain_diag_on()) {
            __atomic_fetch_add(&g_dq_dd_rec_op_ns[h->op], dt, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_dq_dd_rec_op_cnt[h->op], 1, __ATOMIC_RELAXED);
        }
    }
}
// 致命行现场（runtime/src/crash_android_fatal.inc 弱引用，行尾 dq_op=）：崩在录制线程时报它正在回放哪条调用（D-2TJD：驱动在 dq_run 里读空指针，
//   致命行只有驱动内偏移，看不出是哪种命令）。别的线程回 NULL。信号处理里调：只读两个原子量和常量名字表，不拿锁不分配
static _Atomic uintptr_t g_dq_rec_self;
const char *s2a_vk_dq_fatal_op(void) {
    if (atomic_load_explicit(&g_dq_rec_self, memory_order_relaxed) != (uintptr_t)pthread_self()) return NULL;
    const unsigned op = atomic_load_explicit(&g_dq_cur_op, memory_order_relaxed);
    return op < OP_N ? g_dq_names[op] : "?";
}
static void *dq_recorder_main(void *arg) {
    (void)arg; 
    atomic_store_explicit(&g_dq_rec_self, (uintptr_t)pthread_self(), memory_order_relaxed);
#ifdef __ANDROID__
    pthread_setname_np(pthread_self(), "s2a-vk-record");
    if (s2a_android_set_thread_nice) s2a_android_set_thread_nice(-2);
    if (s2a_capacity_enter_recorder) s2a_capacity_enter_recorder((int)(intptr_t)arg);
    pthread_cleanup_push(dq_leave_capacity, NULL);
    if (s2a_adpf_pin_self) s2a_adpf_pin_self();
#endif
#ifdef __linux__
    prctl(PR_SET_TIMERSLACK, 1000UL, 0UL, 0UL, 0UL);   // 定时醒（nvk_dq_poll_us）别被默认 50 微秒的定时器松弛拖长；只作用于本线程
#endif
    uint64_t r = 0;
    for (;;) {
        uint64_t pub = atomic_load(&g_dq_pub);
        if (r == pub) {
            const int spin = atomic_load_explicit(&g_dq_spin, memory_order_relaxed);
            // Give the producer a scheduling opportunity before entering the condition wait.
            for (int i = 0; i < spin && (pub = atomic_load(&g_dq_pub)) == r; ++i)
                sched_yield();
            if (pub == r) {
                int wait_us = 0, tmo = 0;   // wait_us：这一觉的定时醒间隔，每次进睡眠从 nvk_dq_poll_us 起，醒来没活就翻倍
                pthread_mutex_lock(&g_dq_mu);
                if (atomic_load(&g_dq_draining)) pthread_cond_broadcast(&g_dq_dcv);
                atomic_store_explicit(&g_dq_t0, 0, memory_order_relaxed);   // 上一觉遗留的时间戳（生产者在我醒来之后才落下的）作废；下一行的 seq_cst 存储把它排在「睡着」标志之前
                // 先收尾批再宣布睡眠。环满的生产者可能持 pl 等本线程，持 mu 时只试取，不反向等锁。
                const int batch = atomic_load_explicit(&g_dq_config.batch, memory_order_relaxed);
                if (batch) {
                    unsigned unlocked = 0;
                    if (!atomic_compare_exchange_strong(&g_dq_pl, &unlocked, 1u)) {
                        pthread_mutex_unlock(&g_dq_mu);
                        sched_yield();
                        continue;
                    }
                    dq_batch_reclaim();
                }
                atomic_store(&g_dq_sleeping, 1); DQ_ST(DQS_SLEEP, 1);
                if (batch) dq_pl_unlock();
                while ((pub = atomic_load(&g_dq_pub)) == r) {
                    const int poll_us = atomic_load_explicit(&g_dq_poll_us, memory_order_relaxed);   // 每圈都读：开关变了，dq_tune 叫醒一下，这里就按新的睡
                    if (poll_us <= 0) { wait_us = 0; pthread_cond_wait(&g_dq_cv, &g_dq_mu); continue; }
                    if (wait_us <= 0) wait_us = poll_us;
                    struct timespec dl; clock_gettime(CLOCK_MONOTONIC, &dl);   // g_dq_cv 按单调时钟初始化：墙钟被改也不影响
                    dl.tv_nsec += (long)wait_us * 1000L; if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
                    if (pthread_cond_timedwait(&g_dq_cv, &g_dq_mu, &dl) == ETIMEDOUT) { tmo = 1; DQ_ST(DQS_TMO, 1); if (wait_us < DQ_POLL_MAX_US) wait_us *= 2; } else tmo = 0;   // 醒来没活：下次睡久一点（生产者停了就别白醒）
                }
                if (tmo) DQ_ST(DQS_TMO_WORK, 1);   // 是定时醒取走的活，不是谁叫醒的
                atomic_store(&g_dq_sleeping, 0); pthread_mutex_unlock(&g_dq_mu);
                if (atomic_load_explicit(&g_dq_stat, memory_order_relaxed)) { const uint64_t t0 = atomic_exchange_explicit(&g_dq_t0, 0, memory_order_relaxed); if (t0) dq_hist_add(g_dq_hw, &g_dq_hw_max, dq_now_ns() - t0); }   // 读数：睡着后第一条记录等了多久
            }
        }
        const unsigned observers = dq_observers();
        if (__builtin_expect(observers & DQ_OBS_WATCH, 0)) g_dq_rec_stage = stage_enter_active(WD_RECORD);
        if (__builtin_expect((observers & DQ_OBS_HITCH) ||
                             atomic_load_explicit(&g_dq_drain_diag, memory_order_relaxed), 0)) {
            unsigned nrec_ = 0;
            const int opt_ = atomic_load_explicit(&g_dq_opt, memory_order_relaxed);
            while (r != pub) {
                const dq_rec_hdr *h = (const dq_rec_hdr *)(g_dq_ring + r % dq_RING);
                atomic_store_explicit(&g_dq_cur_op, h->op, memory_order_relaxed);
                dq_run_timed(h);
                r += h->size;
                if (opt_) { if ((++nrec_ & 15u) == 0u) atomic_store_explicit(&g_dq_rd, r, memory_order_release); }
                else atomic_store(&g_dq_rd, r);
            }
            if (opt_) atomic_store_explicit(&g_dq_rd, r, memory_order_seq_cst);
        } else if (atomic_load_explicit(&g_dq_opt, memory_order_relaxed)) {
            unsigned nrec_ = 0;
            while (r != pub) {
                const dq_rec_hdr *h = (const dq_rec_hdr *)(g_dq_ring + r % dq_RING);
                atomic_store_explicit(&g_dq_cur_op, h->op, memory_order_relaxed);
                dq_run(h);
                r += h->size;
                if ((++nrec_ & 15u) == 0u) atomic_store_explicit(&g_dq_rd, r, memory_order_release);
            }
            atomic_store_explicit(&g_dq_rd, r, memory_order_seq_cst);
        } else {
            while (r != pub) { const dq_rec_hdr *h = (const dq_rec_hdr *)(g_dq_ring + r % dq_RING); atomic_store_explicit(&g_dq_cur_op, h->op, memory_order_relaxed); dq_run(h); r += h->size; atomic_store(&g_dq_rd, r); }
        }   // seq_cst (a plain stlr on arm64): the read position is stored, then g_dq_draining is read, against the drainer's "count it, then read the position"
        // 回调可能换过槽。按本批入口的开关退出，不能在中途关停时漏还槽。
        if (__builtin_expect(observers & DQ_OBS_WATCH, 0)) {
            stage_leave(g_dq_rec_stage);
            g_dq_rec_stage = 0;
        }
        if (atomic_load(&g_dq_draining)) { pthread_mutex_lock(&g_dq_mu); pthread_cond_broadcast(&g_dq_dcv); pthread_mutex_unlock(&g_dq_mu); }
    }
#ifdef __ANDROID__
    pthread_cleanup_pop(1);
#endif
    return NULL;
}

// ---- 暂存填充（生产者：回放线程）----
// 两级回放关着（或队列还没建）就在本线程直接拷，返回 0。
static DQ_U uint64_t vk_dq_fill(void *d, const void *s, uint64_t n) {
    DQ_COUNT(OP_FILL);
    a_memfill *a = DQ_ON() && g_dq_ring ? dq_rec_begin(OP_FILL, VK_NULL_HANDLE, sizeof *a) : NULL;
    if (!a) { memcpy(d, s, (size_t)n); return 0; }
    const uint64_t seq = atomic_load_explicit(&g_fill_seq, memory_order_relaxed) + 1;   // 自旋锁里：按记录顺序递增
    atomic_store_explicit(&g_fill_seq, seq, memory_order_relaxed);
    dq_fill_slot *sl = &g_fill_tab[seq & g_fill_mask];
    const uint64_t ow = atomic_load_explicit(&sl->w, memory_order_acquire);
    if ((ow >> 2) && (ow & 3) != FILL_DONE) dq_fill_take(ow >> 2);   // 槽里的旧票号还没拷完（录制线程落后 FILL_TAB 笔以上）：先让它拷完再复用
    sl->d = d; sl->s = s; sl->n = n;
    atomic_store_explicit(&sl->w, FILL_W(seq, FILL_TODO), memory_order_release);
    a->d = d; a->s = s; a->n = n; a->seq = seq;
    dq_rec_end(a);
    return seq;
}
static DQ_U int vk_dq_fill_take(uint64_t t) { return dq_fill_take(t); }
// 等票号 ≤ t 的填充做完：录制线程通常只落后几条，先叫醒它、让出几轮；还没到就走清空（它有睡眠与超时自报红），这条记录已发布，清空一定覆盖它
static DQ_U uint64_t vk_dq_fill_wait(uint64_t t) {
    uint64_t d = atomic_load_explicit(&g_fill_done, memory_order_acquire);
    if (!t || d >= t) return d;
    dq_wake();
    if (atomic_load_explicit(&g_dq_opt, memory_order_relaxed)) {
        for (int i = 0; i < 64 && (d = atomic_load_explicit(&g_fill_done, memory_order_acquire)) < t; i++) dq_cpu_pause();
    } else {
        for (int i = 0; i < 2000 && (d = atomic_load_explicit(&g_fill_done, memory_order_acquire)) < t; i++) sched_yield();
    }
    if (d < t) { vk_dq_drain(); d = atomic_load_explicit(&g_fill_done, memory_order_acquire); }
    return d;
}

// ---- 反馈快照记脏（backend_vulkan_feedback.inc feedback_borrow）：后端录的每条「写一张图」的传输命令都经过这里的包装，
//   进来先给目标 VkImage 记一个写序号（拷贝 / blit / 解析的目标、缓冲到图、清颜色图、清深度模板图）。每桶保留最近写过的四张图；
//   被逐出的写若晚于快照就无法证明图干净，仍须重拍。回放线程和上屏线程都调包装：表在自旋锁里动。
#ifdef S2A_TEST_FBW_ONE_BUCKET
enum { FBW_N = 1 };   // 像素夹具用真实 VkImage 构造确定的桶冲突。
#else
enum { FBW_N = 4096 };
#endif
enum { FBW_WAYS = 4 };
struct fbw_entry { VkImage img; uint64_t seq; };
struct fbw_bucket { struct fbw_entry ways[FBW_WAYS]; uint64_t evicted_max_seq; };
static struct fbw_bucket g_fbw[FBW_N];
static uint64_t g_fbw_seq;
static pthread_spinlock_t g_fbw_lk; static pthread_once_t g_fbw_once = PTHREAD_ONCE_INIT;
static void fbw_init(void) { pthread_spin_init(&g_fbw_lk, PTHREAD_PROCESS_PRIVATE); }
static void fbw_lock(void) { pthread_once(&g_fbw_once, fbw_init); pthread_spin_lock(&g_fbw_lk); }
static unsigned fbw_slot(VkImage i) { uint64_t h = (uint64_t)(uintptr_t)i * 0x9E3779B97F4A7C15ull; return (unsigned)(h >> 52) & (FBW_N - 1); }
static DQ_U void fb_img_written(VkImage i) {
    if (!i) return;
    fbw_lock();
    struct fbw_bucket *bucket = &g_fbw[fbw_slot(i)];
    struct fbw_entry *slot = &bucket->ways[0];
    for (unsigned n = 0; n < FBW_WAYS; n++) {
        struct fbw_entry *entry = &bucket->ways[n];
        if (entry->img == i) { slot = entry; break; }
        if (entry->seq < slot->seq) slot = entry;  // 空槽序号为 0
    }
    if (slot->img != i && slot->seq > bucket->evicted_max_seq)
        bucket->evicted_max_seq = slot->seq;
    if (g_fbw_seq < UINT64_MAX) g_fbw_seq++;
    *slot = (struct fbw_entry){i, g_fbw_seq};
    pthread_spin_unlock(&g_fbw_lk);
}
static DQ_U uint64_t fb_img_seq_now(void) {
    fbw_lock();
    const uint64_t seq = g_fbw_seq;
    pthread_spin_unlock(&g_fbw_lk);
    return seq;
}
// 调用方持写账锁：把一笔绘制的源图与所有快照放在同一个判定点。
static DQ_U int fb_img_written_since_locked(VkImage i, uint64_t since) {
    if (g_fbw_seq == UINT64_MAX) return 1;  // 序号用尽后保守重拍
    const struct fbw_bucket *bucket = &g_fbw[fbw_slot(i)];
    for (unsigned n = 0; n < FBW_WAYS; n++)
        if (bucket->ways[n].img == i) return bucket->ways[n].seq > since;
    return bucket->evicted_max_seq > since;
}

// 只看同一命令缓冲里紧邻的两条命令。Vulkan 要求同一 cb 在外部串行录制；
// 不同 cb 可以并录，散列撞槽时宁可多发，不读另一条线程正在写的五元组。
// 空槽 / 被其它 cb 占用时普通命令只读一次 tag。重置整池时用代次作废旧记录。
static _Atomic int g_barrier_dedup;
static _Atomic uint64_t g_barrier_epoch;
static struct dq_last_barrier {
    _Atomic uintptr_t tag;
    VkPipelineStageFlags src, dst;
    VkDependencyFlags dep;
    VkAccessFlags from, to;
    uint64_t epoch;
} g_barrier_slots[256];
static inline struct dq_last_barrier *dq_barrier_slot(VkCommandBuffer cb) {
    uintptr_t k = (uintptr_t)cb;
    return &g_barrier_slots[(k ^ (k >> 6) ^ (k >> 14)) & 255u];
}
static inline void dq_barrier_break(VkCommandBuffer cb) {
    struct dq_last_barrier *slot = dq_barrier_slot(cb);
    uintptr_t tag = (uintptr_t)cb;
    if (tag && atomic_load_explicit(&slot->tag, memory_order_relaxed) == tag)
        atomic_compare_exchange_strong_explicit(&slot->tag, &tag, 0, memory_order_release, memory_order_relaxed);
}
static int dq_barrier_same(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                           VkDependencyFlags dep, const VkMemoryBarrier *m) {
    struct dq_last_barrier *slot = dq_barrier_slot(cb);
    const uintptr_t old = atomic_exchange_explicit(&slot->tag, UINTPTR_MAX, memory_order_acquire);
    if (old == UINTPTR_MAX) return 0;
    const uint64_t epoch = atomic_load_explicit(&g_barrier_epoch, memory_order_relaxed);
    const int same = old == (uintptr_t)cb && slot->epoch == epoch && slot->src == src && slot->dst == dst &&
                     slot->dep == dep && slot->from == m->srcAccessMask && slot->to == m->dstAccessMask;
    slot->epoch = epoch; slot->src = src; slot->dst = dst; slot->dep = dep;
    slot->from = m->srcAccessMask; slot->to = m->dstAccessMask;
    atomic_store_explicit(&slot->tag, (uintptr_t)cb, memory_order_release);
    return same;
}

// ---- the wrappers (the producer) ----
// 直连兜底同样不往 begin 失败的缓冲上录（drain 之后录制线程空闲，这里读 g_dq_dead 安全）；第一个参数是 VkDevice 时不会在表里
#define DQ_DIRECT(f, h, ...) do { vk_dq_drain(); if (g_dq_ndead && dq_cb_dead((VkCommandBuffer)(void *)(h))) { __atomic_fetch_add(&g_dq_dead_skip, 1, __ATOMIC_RELAXED); break; } \
    __atomic_fetch_add(&g_dq_direct, 1, __ATOMIC_RELAXED); r_##f(h, ##__VA_ARGS__); } while (0)
// 写的命令记进「此前还没对顶点阶段可见的写」（backend_vulkan.c pd_note_cb，通道外部依赖只挡片元后用）：按命令种类分，包装开关开不开都记
static DQ_U uint32_t dq_pd_kind(int op) {
    switch (op) {
    case OP_vkCmdCopyBuffer: case OP_vkCmdCopyImageToBuffer: case OP_vkCmdFillBuffer: case OP_vkCmdUpdateBuffer:
        return NVK_PD_W_XFER;
    case OP_vkCmdCopyBufferToImage: case OP_vkCmdCopyImage: case OP_vkCmdBlitImage:
    case OP_vkCmdClearColorImage: case OP_vkCmdClearDepthStencilImage: case OP_vkCmdResolveImage:
        return NVK_PD_W_XFER_IMG;
    case OP_vkCmdDispatch: case OP_vkCmdDispatchIndirect: return g_pd_replay_dispatch ? 0 : NVK_PD_W_COMPUTE;   // 回放派发不记（backend_vulkan.c g_pd_replay_dispatch）
    case OP_vkCmdEndRenderPass: case OP_vkCmdEndRendering: return NVK_PD_W_ATTACH;
    case OP_vkCmdEndTransformFeedbackEXT: return NVK_PD_W_GSTORE;
    default: return 0;
    }
}
#define DQ_PD(op) do { if ((op) != OP_vkCmdPipelineBarrier) dq_barrier_break(cb); const uint32_t pk_ = dq_pd_kind(op); if (pk_) pd_note_cb(cb, pk_); pd_count_cb(cb); } while (0)
#define DQ_BEGIN(op, T, extra) DQ_COUNT(op); DQ_PD(op); uint8_t *base_ = DQ_ON() ? dq_rec_begin(op, cb, sizeof(T) + (extra)) : NULL; if (!base_) goto direct; T *a = (T *)base_; uint8_t *at_ = base_ + sizeof(T)
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags dep, uint32_t nm, const VkMemoryBarrier *m,
                                                         uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *im) {
    const int single = cb && nm == 1 && !nb && !ni && m && m->sType == VK_STRUCTURE_TYPE_MEMORY_BARRIER && !m->pNext;
    if (single && atomic_load_explicit(&g_barrier_dedup, memory_order_relaxed)) {
        if (dq_barrier_same(cb, src, dst, dep, m)) return;
    } else dq_barrier_break(cb);
    for (uint32_t i = 0; i < nm; i++) if (m[i].pNext) goto direct;
    for (uint32_t i = 0; i < nb; i++) if (b[i].pNext) goto direct;
    for (uint32_t i = 0; i < ni; i++) if (im[i].pNext) goto direct;
    { DQ_BEGIN(OP_vkCmdPipelineBarrier, a_barrier, DQ_ARR(VkMemoryBarrier, m, nm) + DQ_ARR(VkBufferMemoryBarrier, b, nb) + DQ_ARR(VkImageMemoryBarrier, im, ni));
      *a = (a_barrier){src, dst, dep, m ? nm : 0, b ? nb : 0, im ? ni : 0}; dq_put(&at_, m, DQ_ARR(VkMemoryBarrier, m, nm)); dq_put(&at_, b, DQ_ARR(VkBufferMemoryBarrier, b, nb)); dq_put(&at_, im, DQ_ARR(VkImageMemoryBarrier, im, ni));
      dq_rec_end(base_); return; }
direct: DQ_DIRECT(vkCmdPipelineBarrier, cb, src, dst, dep, nm, m, nb, b, ni, im);
}
#define W_REGIONS(f, OP, T, R, sig, init, call) W_REGIONS_W(f, OP, T, R, sig, init, call, VK_NULL_HANDLE)
#define W_REGIONS_W(f, OP, T, R, sig, init, call, dst) \
    static DQ_U VKAPI_ATTR void VKAPI_CALL w_##f sig { if (dst) fb_img_written(dst); { DQ_BEGIN(OP, T, DQ_ARR(R, rg, n)); *a = init; dq_put(&at_, rg, DQ_ARR(R, rg, n)); dq_rec_end(base_); return; } direct: DQ_DIRECT call; }   // dst：写的目标图（反馈快照记脏）
W_REGIONS(vkCmdCopyBuffer, OP_vkCmdCopyBuffer, a_copybuf, VkBufferCopy, (VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *rg), ((a_copybuf){s, d, n}), (vkCmdCopyBuffer, cb, s, d, n, rg))
W_REGIONS_W(vkCmdCopyBufferToImage, OP_vkCmdCopyBufferToImage, a_b2i, VkBufferImageCopy, (VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy *rg),
          ((a_b2i){b, i, l, n}), (vkCmdCopyBufferToImage, cb, b, i, l, n, rg), i)
W_REGIONS(vkCmdCopyImageToBuffer, OP_vkCmdCopyImageToBuffer, a_i2b, VkBufferImageCopy, (VkCommandBuffer cb, VkImage i, VkImageLayout l, VkBuffer b, uint32_t n, const VkBufferImageCopy *rg),
          ((a_i2b){i, l, b, n}), (vkCmdCopyImageToBuffer, cb, i, l, b, n, rg))
W_REGIONS_W(vkCmdCopyImage, OP_vkCmdCopyImage, a_img2, VkImageCopy, (VkCommandBuffer cb, VkImage si, VkImageLayout sl, VkImage di, VkImageLayout dl, uint32_t n, const VkImageCopy *rg),
          ((a_img2){si, sl, di, dl, n, VK_FILTER_NEAREST}), (vkCmdCopyImage, cb, si, sl, di, dl, n, rg), di)
W_REGIONS_W(vkCmdBlitImage, OP_vkCmdBlitImage, a_img2, VkImageBlit, (VkCommandBuffer cb, VkImage si, VkImageLayout sl, VkImage di, VkImageLayout dl, uint32_t n, const VkImageBlit *rg, VkFilter f),
          ((a_img2){si, sl, di, dl, n, f}), (vkCmdBlitImage, cb, si, sl, di, dl, n, rg, f), di)
W_REGIONS_W(vkCmdResolveImage, OP_vkCmdResolveImage, a_img2, VkImageResolve, (VkCommandBuffer cb, VkImage si, VkImageLayout sl, VkImage di, VkImageLayout dl, uint32_t n, const VkImageResolve *rg),
          ((a_img2){si, sl, di, dl, n, VK_FILTER_NEAREST}), (vkCmdResolveImage, cb, si, sl, di, dl, n, rg), di)
W_REGIONS(vkCmdSetViewport, OP_vkCmdSetViewport, a_range, VkViewport, (VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport *rg), ((a_range){first, n}), (vkCmdSetViewport, cb, first, n, rg))
W_REGIONS(vkCmdSetScissor, OP_vkCmdSetScissor, a_range, VkRect2D, (VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D *rg), ((a_range){first, n}), (vkCmdSetScissor, cb, first, n, rg))
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdFillBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, VkDeviceSize size, uint32_t data) {
    { DQ_BEGIN(OP_vkCmdFillBuffer, a_fill, 0); *a = (a_fill){b, off, size, data}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdFillBuffer, cb, b, off, size, data); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdUpdateBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, VkDeviceSize size, const void *data) {
    { DQ_BEGIN(OP_vkCmdUpdateBuffer, a_upd, (size_t)size); *a = (a_upd){b, off, size}; dq_put(&at_, data, (size_t)size); dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdUpdateBuffer, cb, b, off, size, data); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdClearColorImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue *c, uint32_t n, const VkImageSubresourceRange *rg) {
    fb_img_written(i);
    { DQ_BEGIN(OP_vkCmdClearColorImage, a_clrimg, DQ_ARR(VkImageSubresourceRange, rg, n)); memset(a, 0, sizeof *a); a->i = i; a->l = l; a->c = *c; a->n = n; dq_put(&at_, rg, DQ_ARR(VkImageSubresourceRange, rg, n)); dq_rec_end(base_); return; }
    direct: DQ_DIRECT(vkCmdClearColorImage, cb, i, l, c, n, rg); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdClearDepthStencilImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue *ds, uint32_t n, const VkImageSubresourceRange *rg) {
    fb_img_written(i);
    { DQ_BEGIN(OP_vkCmdClearDepthStencilImage, a_clrimg, DQ_ARR(VkImageSubresourceRange, rg, n)); memset(a, 0, sizeof *a); a->i = i; a->l = l; a->ds = *ds; a->n = n; dq_put(&at_, rg, DQ_ARR(VkImageSubresourceRange, rg, n)); dq_rec_end(base_); return; }
    direct: DQ_DIRECT(vkCmdClearDepthStencilImage, cb, i, l, ds, n, rg); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdClearAttachments(VkCommandBuffer cb, uint32_t na, const VkClearAttachment *at, uint32_t nr, const VkClearRect *rc) {
    { DQ_BEGIN(OP_vkCmdClearAttachments, a_clratt, DQ_ARR(VkClearAttachment, at, na) + DQ_ARR(VkClearRect, rc, nr)); *a = (a_clratt){na, nr};
      dq_put(&at_, at, DQ_ARR(VkClearAttachment, at, na)); dq_put(&at_, rc, DQ_ARR(VkClearRect, rc, nr)); dq_rec_end(base_); return; }
    direct: DQ_DIRECT(vkCmdClearAttachments, cb, na, at, nr, rc); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents c) {
    dq_barrier_break(cb);
    const VkRenderPassAttachmentBeginInfo *ab = NULL;
    if (bi->pNext) { const VkBaseInStructure *x = bi->pNext; if (x->sType != VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO || x->pNext) goto direct; ab = (const void *)x; }
    { size_t nc = DQ_ARR(VkClearValue, bi->pClearValues, bi->clearValueCount), nv = ab ? DQ_ARR(VkImageView, ab->pAttachments, ab->attachmentCount) : 0;
      DQ_BEGIN(OP_vkCmdBeginRenderPass, a_rpbegin, nc + nv); memset(a, 0, sizeof *a); a->bi = *bi; a->c = c;
      if (!bi->pClearValues) a->bi.clearValueCount = 0;
      if (ab) { a->ab = *ab; a->has_ab = 1; }
      dq_put(&at_, bi->pClearValues, nc); dq_put(&at_, ab ? ab->pAttachments : NULL, nv); dq_rec_end(base_); return; }
direct: DQ_DIRECT(vkCmdBeginRenderPass, cb, bi, c);
}
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    dq_barrier_break(cb);
    if (ri->pNext || (ri->pDepthAttachment && ri->pDepthAttachment->pNext) || (ri->pStencilAttachment && ri->pStencilAttachment->pNext)) goto direct;
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) if (ri->pColorAttachments[i].pNext) goto direct;
    { DQ_BEGIN(OP_vkCmdBeginRendering, a_rbegin, DQ_ARR(VkRenderingAttachmentInfo, ri->pColorAttachments, ri->colorAttachmentCount)); memset(a, 0, sizeof *a); a->ri = *ri;
      if (!ri->pColorAttachments) a->ri.colorAttachmentCount = 0;
      if (ri->pDepthAttachment) { a->d = *ri->pDepthAttachment; a->has_d = 1; }
      if (ri->pStencilAttachment) { a->s = *ri->pStencilAttachment; a->has_s = 1; }
      dq_put(&at_, ri->pColorAttachments, DQ_ARR(VkRenderingAttachmentInfo, ri->pColorAttachments, ri->colorAttachmentCount)); dq_rec_end(base_); return; }
direct: DQ_DIRECT(vkCmdBeginRendering, cb, ri);
}
#define W_NOARG(f) static DQ_U VKAPI_ATTR void VKAPI_CALL w_##f(VkCommandBuffer cb) { DQ_COUNT(OP_##f); DQ_PD(OP_##f); void *a = DQ_ON() ? dq_rec_begin(OP_##f, cb, 0) : NULL; if (!a) { DQ_DIRECT(f, cb); return; } dq_rec_end(a); }
W_NOARG(vkCmdEndRenderPass) W_NOARG(vkCmdEndRendering)
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline pl) {
    { DQ_BEGIN(OP_vkCmdBindPipeline, a_bindpipe, 0); *a = (a_bindpipe){bp, pl}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdBindPipeline, cb, bp, pl); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkUpdateDescriptorSets(VkDevice dev, uint32_t nwrite, const VkWriteDescriptorSet *wr, uint32_t ncopy, const VkCopyDescriptorSet *cp) {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (!nwrite || ncopy || !wr) goto direct;
    size_t extra = sizeof(a_updesc) + (size_t)nwrite * sizeof(VkWriteDescriptorSet);
    for (uint32_t i = 0; i < nwrite; i++) {
        if (wr[i].pNext) goto direct;
        const uint32_t c = wr[i].descriptorCount;
        if (wr[i].pBufferInfo) extra += (size_t)c * sizeof(VkDescriptorBufferInfo);
        else if (wr[i].pImageInfo) extra += (size_t)c * sizeof(VkDescriptorImageInfo);
        else if (wr[i].pTexelBufferView) extra += (size_t)c * sizeof(VkBufferView);
    }
    { DQ_BEGIN(OP_vkUpdateDescriptorSets, a_updesc, extra - sizeof(a_updesc));
      a->dev = dev; a->nwrite = nwrite; (void)at_;
      VkWriteDescriptorSet *dst = (VkWriteDescriptorSet *)(void *)(a + 1);
      uint8_t *pos = (uint8_t *)(dst + nwrite);
      for (uint32_t i = 0; i < nwrite; i++) {
          dst[i] = wr[i]; dst[i].pNext = NULL;
          const uint32_t c = wr[i].descriptorCount;
          if (wr[i].pBufferInfo) {
              uint8_t *at = pos; memcpy(at, wr[i].pBufferInfo, (size_t)c * sizeof(VkDescriptorBufferInfo)); pos += (size_t)c * sizeof(VkDescriptorBufferInfo);
              dst[i].pBufferInfo = (const VkDescriptorBufferInfo *)(uintptr_t)(at - (uint8_t *)a);
          } else if (wr[i].pImageInfo) {
              uint8_t *at = pos; memcpy(at, wr[i].pImageInfo, (size_t)c * sizeof(VkDescriptorImageInfo)); pos += (size_t)c * sizeof(VkDescriptorImageInfo);
              dst[i].pImageInfo = (const VkDescriptorImageInfo *)(uintptr_t)(at - (uint8_t *)a);
          } else if (wr[i].pTexelBufferView) {
              uint8_t *at = pos; memcpy(at, wr[i].pTexelBufferView, (size_t)c * sizeof(VkBufferView)); pos += (size_t)c * sizeof(VkBufferView);
              dst[i].pTexelBufferView = (const VkBufferView *)(uintptr_t)(at - (uint8_t *)a);
          }
      }
      (void)pos;
      dq_rec_end(base_); return; }
direct: DQ_DIRECT(vkUpdateDescriptorSets, dev, nwrite, wr, ncopy, cp);
}
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n, const VkDescriptorSet *s, uint32_t nd, const uint32_t *d) {
    if (__builtin_expect(atomic_load_explicit(&g_dq_drain_diag, memory_order_relaxed), 0)) {
        if (g_dq_tls_bds_user) g_dq_tls_bds_user = 0;
        else __atomic_fetch_add(&g_dq_dd_bds_cnt[DQ_BDS_INTERNAL], 1, __ATOMIC_RELAXED);
    }
    { DQ_BEGIN(OP_vkCmdBindDescriptorSets, a_sets, DQ_ARR(VkDescriptorSet, s, n) + DQ_ARR(uint32_t, d, nd)); *a = (a_sets){bp, l, first, n, d ? nd : 0};
      dq_put(&at_, s, DQ_ARR(VkDescriptorSet, s, n)); dq_put(&at_, d, DQ_ARR(uint32_t, d, nd)); dq_rec_end(base_); return; }
    direct: DQ_DIRECT(vkCmdBindDescriptorSets, cb, bp, l, first, n, s, nd, d); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o) {
    { DQ_BEGIN(OP_vkCmdBindVertexBuffers, a_range, DQ_ARR(VkBuffer, b, n) + DQ_ARR(VkDeviceSize, o, n)); *a = (a_range){first, n}; dq_put(&at_, b, DQ_ARR(VkBuffer, b, n)); dq_put(&at_, o, DQ_ARR(VkDeviceSize, o, n)); dq_rec_end(base_); return; }
    direct: DQ_DIRECT(vkCmdBindVertexBuffers, cb, first, n, b, o); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, VkIndexType t) {
    { DQ_BEGIN(OP_vkCmdBindIndexBuffer, a_index, 0); *a = (a_index){b, off, t}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdBindIndexBuffer, cb, b, off, t); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdSetBlendConstants(VkCommandBuffer cb, const float c[4]) {
    { DQ_BEGIN(OP_vkCmdSetBlendConstants, a_blend, 0); memcpy(a->c, c, sizeof a->c); (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdSetBlendConstants, cb, c); }
#define W_STENCIL(f) static DQ_U VKAPI_ATTR void VKAPI_CALL w_##f(VkCommandBuffer cb, VkStencilFaceFlags fl, uint32_t v) { \
    { DQ_BEGIN(OP_##f, a_stencil, 0); *a = (a_stencil){fl, v}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(f, cb, fl, v); }
W_STENCIL(vkCmdSetStencilReference) W_STENCIL(vkCmdSetStencilCompareMask) W_STENCIL(vkCmdSetStencilWriteMask)
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdSetDepthBias(VkCommandBuffer cb, float c, float clamp, float slope) {
    { DQ_BEGIN(OP_vkCmdSetDepthBias, a_bias, 0); *a = (a_bias){c, clamp, slope}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdSetDepthBias, cb, c, clamp, slope); }
#define W_EDS_U32(f, T) static DQ_U VKAPI_ATTR void VKAPI_CALL w_##f(VkCommandBuffer cb, T v) { \
    { DQ_BEGIN(OP_##f, a_u32, 0); *a = (a_u32){(uint32_t)v}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(f, cb, v); }
W_EDS_U32(vkCmdSetCullModeEXT, VkCullModeFlags)
W_EDS_U32(vkCmdSetFrontFaceEXT, VkFrontFace)
W_EDS_U32(vkCmdSetDepthBiasEnableEXT, VkBool32)
W_EDS_U32(vkCmdSetPrimitiveRestartEnableEXT, VkBool32)
W_EDS_U32(vkCmdSetPatchControlPointsEXT, uint32_t)
W_EDS_U32(vkCmdSetPolygonModeEXT, VkPolygonMode)
W_EDS_U32(vkCmdSetRasterizationSamplesEXT, VkSampleCountFlagBits)
W_EDS_U32(vkCmdSetDepthClampEnableEXT, VkBool32)
W_EDS_U32(vkCmdSetDepthClipNegativeOneToOneEXT, VkBool32)
W_EDS_U32(vkCmdSetDepthTestEnableEXT, VkBool32)
W_EDS_U32(vkCmdSetDepthWriteEnableEXT, VkBool32)
W_EDS_U32(vkCmdSetDepthCompareOpEXT, VkCompareOp)
W_EDS_U32(vkCmdSetDepthBoundsTestEnableEXT, VkBool32)
W_EDS_U32(vkCmdSetStencilTestEnableEXT, VkBool32)
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdSetStencilOpEXT(VkCommandBuffer cb, VkStencilFaceFlags f,
        VkStencilOp fail, VkStencilOp pass, VkStencilOp dfail, VkCompareOp cmp) {
    { DQ_BEGIN(OP_vkCmdSetStencilOpEXT, a_stencil_op, 0); *a = (a_stencil_op){f, fail, pass, dfail, cmp}; (void)at_; dq_rec_end(base_); return; }
    direct: DQ_DIRECT(vkCmdSetStencilOpEXT, cb, f, fail, pass, dfail, cmp); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdSetLineWidth(VkCommandBuffer cb, float w) {
    { DQ_BEGIN(OP_vkCmdSetLineWidth, float, 0); *a = w; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdSetLineWidth, cb, w); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    { DQ_BEGIN(OP_vkCmdDraw, a_draw, 0); *a = (a_draw){vc, ic, fv, fi, 0, 0}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdDraw, cb, vc, ic, fv, fi); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdDrawIndexed(VkCommandBuffer cb, uint32_t ic, uint32_t n, uint32_t fi, int32_t vo, uint32_t fin) {
    { DQ_BEGIN(OP_vkCmdDrawIndexed, a_draw, 0); *a = (a_draw){ic, n, fi, 0, vo, fin}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdDrawIndexed, cb, ic, n, fi, vo, fin); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t size, const void *v) {
    { DQ_BEGIN(OP_vkCmdPushConstants, a_push, size); *a = (a_push){l, st, off, size}; dq_put(&at_, v, size); dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdPushConstants, cb, l, st, off, size, v); }
#define W_INDIRECT(f) static DQ_U VKAPI_ATTR void VKAPI_CALL w_##f(VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, uint32_t n, uint32_t stride) { \
    { DQ_BEGIN(OP_##f, a_indirect, 0); *a = (a_indirect){b, off, n, stride}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(f, cb, b, off, n, stride); }
W_INDIRECT(vkCmdDrawIndirect) W_INDIRECT(vkCmdDrawIndexedIndirect)
#define W_INDCOUNT(f) static DQ_U VKAPI_ATTR void VKAPI_CALL w_##f(VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, VkBuffer c, VkDeviceSize coff, uint32_t max, uint32_t stride) { \
    { DQ_BEGIN(OP_##f, a_indcount, 0); *a = (a_indcount){b, off, c, coff, max, stride}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(f, cb, b, off, c, coff, max, stride); }
W_INDCOUNT(vkCmdDrawIndirectCount) W_INDCOUNT(vkCmdDrawIndexedIndirectCount)
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    { DQ_BEGIN(OP_vkCmdDispatch, a_draw, 0); *a = (a_draw){x, y, z, 0, 0, 0}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdDispatch, cb, x, y, z); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize off) {
    { DQ_BEGIN(OP_vkCmdDispatchIndirect, a_indirect, 0); *a = (a_indirect){b, off, 0, 0}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdDispatchIndirect, cb, b, off); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdResetQueryPool(VkCommandBuffer cb, VkQueryPool p, uint32_t first, uint32_t n) {
    { DQ_BEGIN(OP_vkCmdResetQueryPool, a_qreset, 0); *a = (a_qreset){p, first, n}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdResetQueryPool, cb, p, first, n); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdWriteTimestamp(VkCommandBuffer cb, VkPipelineStageFlagBits st, VkQueryPool p, uint32_t q) {
    { DQ_BEGIN(OP_vkCmdWriteTimestamp, a_ts, 0); *a = (a_ts){st, p, q}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdWriteTimestamp, cb, st, p, q); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdBindTransformFeedbackBuffersEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o, const VkDeviceSize *sz) {
    { DQ_BEGIN(OP_vkCmdBindTransformFeedbackBuffersEXT, a_xfb, DQ_ARR(VkBuffer, b, n) + DQ_ARR(VkDeviceSize, o, n) + DQ_ARR(VkDeviceSize, sz, n)); *a = (a_xfb){first, n, sz != NULL, 1, 1};
      dq_put(&at_, b, DQ_ARR(VkBuffer, b, n)); dq_put(&at_, o, DQ_ARR(VkDeviceSize, o, n)); dq_put(&at_, sz, DQ_ARR(VkDeviceSize, sz, n)); dq_rec_end(base_); return; }
    direct: DQ_DIRECT(vkCmdBindTransformFeedbackBuffersEXT, cb, first, n, b, o, sz); }
#define W_XFB(f) static DQ_U VKAPI_ATTR void VKAPI_CALL w_##f(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o) { \
    { DQ_BEGIN(OP_##f, a_xfb, DQ_ARR(VkBuffer, b, n) + DQ_ARR(VkDeviceSize, o, n)); *a = (a_xfb){first, n, 0, b != NULL, o != NULL}; \
      dq_put(&at_, b, DQ_ARR(VkBuffer, b, n)); dq_put(&at_, o, DQ_ARR(VkDeviceSize, o, n)); dq_rec_end(base_); return; } direct: DQ_DIRECT(f, cb, first, n, b, o); }
W_XFB(vkCmdBeginTransformFeedbackEXT) W_XFB(vkCmdEndTransformFeedbackEXT)
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdDrawIndirectByteCountEXT(VkCommandBuffer cb, uint32_t inst, uint32_t first_inst, VkBuffer b, VkDeviceSize off, uint32_t ctr_off, uint32_t stride) {
    { DQ_BEGIN(OP_vkCmdDrawIndirectByteCountEXT, a_bytecount, 0); *a = (a_bytecount){inst, first_inst, b, off, ctr_off, stride}; (void)at_; dq_rec_end(base_); return; }
    direct: DQ_DIRECT(vkCmdDrawIndirectByteCountEXT, cb, inst, first_inst, b, off, ctr_off, stride); }

static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdBeginQuery(VkCommandBuffer cb, VkQueryPool p, uint32_t q, VkQueryControlFlags fl) {
    { DQ_BEGIN(OP_vkCmdBeginQuery, a_query, 0); *a = (a_query){p, q, fl}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdBeginQuery, cb, p, q, fl); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkCmdEndQuery(VkCommandBuffer cb, VkQueryPool p, uint32_t q) {
    { DQ_BEGIN(OP_vkCmdEndQuery, a_query, 0); *a = (a_query){p, q, 0}; (void)at_; dq_rec_end(base_); return; } direct: DQ_DIRECT(vkCmdEndQuery, cb, p, q); }

// 占着命令池或队列的调用：先等队列里的调用全做完
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {
    dq_barrier_break(cb);
    if (!DQ_ON() || !g_dq_ring || (bi && (bi->pNext || bi->pInheritanceInfo))) { vk_dq_drain(); dq_cb_revive(cb); return vkBeginCommandBuffer(cb, bi); }
    { DQ_BEGIN(OP_DQ_BEGIN_CMD, a_dq_begin, 0); *a = (a_dq_begin){cb, bi ? bi->flags : 0}; (void)at_; dq_rec_end(base_); return VK_SUCCESS; }
direct: vk_dq_drain(); dq_cb_revive(cb); return vkBeginCommandBuffer(cb, bi);
}
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkEndCommandBuffer(VkCommandBuffer cb) {
    dq_barrier_break(cb);
    if (!DQ_ON() || !g_dq_ring) { vk_dq_drain(); stage_mark mark = stage_enter(WD_END_RECORD); VkResult result = vkEndCommandBuffer(cb); stage_leave(mark); return result; }
    // 记录路径下 end 的耗时落在录制线程的 WD_RECORD 里，不再单独算 WD_END_RECORD。
    { DQ_BEGIN(OP_DQ_END_CMD, VkCommandBuffer, 0); memcpy(a, &cb, sizeof cb); (void)at_; dq_rec_end(base_); return VK_SUCCESS; }
direct: vk_dq_drain(); { stage_mark mark = stage_enter(WD_END_RECORD); VkResult result = vkEndCommandBuffer(cb); stage_leave(mark); return result; }
}
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkAllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *cb) { vk_dq_drain(); return vkAllocateCommandBuffers(d, ai, cb); }
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkResetCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags f) {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    atomic_fetch_add_explicit(&g_barrier_epoch, 1, memory_order_relaxed);
    if (!DQ_ON() || !g_dq_ring) { vk_dq_drain(); return vkResetCommandPool(d, p, f); }
    { DQ_BEGIN(OP_DQ_RESET_POOL, a_dq_pool, 0); *a = (a_dq_pool){d, p, f}; (void)at_; dq_rec_end(base_); return VK_SUCCESS; }
direct: vk_dq_drain(); return vkResetCommandPool(d, p, f);
}
typedef VkResult (*dq_submit_fn)(void *, VkQueue, const VkSubmitInfo *, VkFence);
static VkResult dq_queue_submit_drained(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f, uint64_t *driver_ns,
                                        dq_submit_fn submit_one, void *ctx) {
    if (__atomic_load_n(&g_dq_fatal, __ATOMIC_ACQUIRE) != VK_SUCCESS) {
        const struct dq_failure failure = dq_take_failure();
        if (failure.result != VK_SUCCESS) {
            VKLOG("【红】DQ 录制线程执行 %s 失败（VkResult %d），提交返回失败", g_dq_names[failure.op], failure.result);
            return (VkResult)failure.result;
        }
    }
    dq_poll();
    stage_mark mark = stage_enter(WD_SUBMIT);
    const uint64_t start = driver_ns ? dq_now_ns() : 0;
    const VkResult result = submit_one ? submit_one(ctx, q, si, f) : vkQueueSubmit(q, n, si, f);
    if (driver_ns) *driver_ns = dq_now_ns() - start;
    stage_leave(mark);
    return result;
}
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) {
#ifdef NVK_NON_REPLAY_SUBMIT
    NVK_NON_REPLAY_SUBMIT();   // 回放提交直接调用 dq_queue_submit_drained 或 dq_raw_queue_submit
#endif
    vk_dq_drain();
    return dq_queue_submit_drained(q, n, si, f, NULL, NULL, NULL);
}
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkQueueBindSparse(VkQueue q, uint32_t n, const VkBindSparseInfo *bi, VkFence f) {
    vk_dq_drain();
    return vkQueueBindSparse(q, n, bi, f);
}
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *pi) { vk_dq_drain(); return vkQueuePresentKHR(q, pi); }
// 真销毁经 NVK_OBJ_DESTROY（定义说明见下面 DQ_DESTROY_OC 那段）；命令池的包装在那段之前，兜底定义放这里
#ifndef NVK_OBJ_DESTROY
#define NVK_OBJ_DESTROY(f) f
#endif
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkQueueWaitIdle(VkQueue q) { vk_dq_drain(); return vkQueueWaitIdle(q); }
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkDeviceWaitIdle(VkDevice d) { vk_dq_drain(); return vkDeviceWaitIdle(d); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkDestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) { vk_dq_drain(); NVK_OBJ_DESTROY(vkDestroyCommandPool)(d, p, a); }
static DQ_U VKAPI_ATTR void VKAPI_CALL w_vkFreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer *cb) { vk_dq_drain(); vkFreeCommandBuffers(d, p, n, cb); }
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f) {
    dq_barrier_break(cb);
    vk_dq_drain(); dq_cb_revive(cb); return vkResetCommandBuffer(cb, f);
}

// 录制线程等活的调试开关（见 g_dq_spin 处）：开会话时读一次，之后跟着 dq_poll 每 64 次提交再读（用例也靠这个在运行中切）
static void dq_tune(void) {
#ifdef __ANDROID__
    const int dedup_default = 1;
#else
    const int dedup_default = 0;
#endif
    atomic_store_explicit(&g_barrier_dedup, nvn_plat_flag("nvk_barrier_dedup", dedup_default) != 0, memory_order_relaxed);
    const int opt = dq_read_opt_flag();
    const int prev_opt = atomic_exchange_explicit(&g_dq_opt, opt, memory_order_relaxed);
    atomic_store_explicit(&g_dq_spin, nvn_plat_flag("nvk_dq_spin", 200), memory_order_relaxed);
    const int poll_us = nvn_plat_flag("nvk_dq_poll_us", 0);
    if (atomic_exchange_explicit(&g_dq_poll_us, poll_us, memory_order_relaxed) != poll_us) dq_wake();   // 睡法变了：叫醒睡着的录制线程，它每圈重读睡法，醒来就按新的睡
    const int kb = nvn_plat_flag("nvk_dq_wake_kb", 0);
    atomic_store_explicit(&g_dq_wake_bytes, kb > 0 ? (uint64_t)kb << 10 : 0, memory_order_relaxed);
    const int ddiag = nvn_plat_flag("nvk_dq_drain_diag", 0) != 0;
    const int prev_ddiag = atomic_load_explicit(&g_dq_drain_diag, memory_order_relaxed);
    if (ddiag && !prev_ddiag) {
        dq_drain_diag_reset_baseline();
        atomic_store_explicit(&g_dq_drain_diag, 1, memory_order_relaxed);
    } else if (!ddiag && prev_ddiag) {
        dq_drain_diag_flush(1);
        atomic_store_explicit(&g_dq_drain_diag, 0, memory_order_relaxed);
    }
    static int logged = 0;
    if (!logged || prev_opt != opt) {
        logged = 1;
        VKLOG("两级回放优化=%d（debug.s2a.nvk_dq_opt；wake_kb=%d）", opt, kb);
    }
}
// 开关（调试属性 nvk_dq，缺省开——11-17 旷野之息神庙场景调试包关 / 开 / 关交错：回放每帧 39.2 / 28.1 / 39.0 ms、帧率 18.4 / 23.5 / 18.4）：在提交处读——那里队列刚清空；别的线程这时还有没做完的记录也没关系，它之后的直接调用会先清空队列。
static void dq_poll(void) {
    static _Atomic uint32_t n; if (!g_dq_ring || (atomic_fetch_add_explicit(&n, 1, memory_order_relaxed) & 63)) return;
    dq_tune();
    int on = nvn_plat_flag("nvk_dq", 1) != 0;
    if (on != DQ_ON()) { vk_dq_drain(); atomic_store_explicit(&g_dq_on, on, memory_order_relaxed); VKLOG("两级回放%s（debug.s2a.nvk_dq）", on ? "开：vkCmd* 调用交给录制线程" : "关：回放线程自己录"); }
}
// 设备建好之后、第一处 Vulkan 命令之前调一次。取不到环内存就一直按「关」走。
static void vk_dq_init(VkDevice dev) {
    (void)dq_take_failure();
#define DQ_GET(f) r_##f = (PFN_##f)vkGetDeviceProcAddr(dev, #f);
    DQ_CMDS(DQ_GET)
    // IndirectCount 的真入口由后端在 vk_dq_init 之后按设备层选好的覆盖（backend_vulkan.c；s2a_vk_pick_entry：申请 1.1 → 已启用的 KHR 名）
    atomic_fetch_add_explicit(&g_barrier_epoch, 1, memory_order_relaxed);
    dq_tune();   // 每次开会话都读
    if (dq_drain_diag_on()) dq_drain_diag_reset_baseline();
    atomic_store_explicit(&g_dq_stat, diag_on(NVN_DIAG_GPUTIME), memory_order_relaxed);
    if (g_dq_ring) vk_dq_drain();   // 会话重开前清空队列，确保改 g_fill_mask / 长帧开关 时无在途记录
#ifdef __ANDROID__
    const int batch = nvn_plat_flag("nvk_dq_pub_batch", 1) != 0;
#else
    const int batch = nvn_plat_flag("nvk_dq_pub_batch", 0) != 0;
#endif
    pthread_mutex_lock(&g_dq_mu);   // 会话切换不能跨过录制线程的睡前检查
    atomic_store(&g_dq_config.batch, batch);
    pthread_mutex_unlock(&g_dq_mu);
    g_fill_mask = nvn_plat_flag("nvk_bind_dq_headroom", 1) ? (FILL_TAB - 1) : (FILL_TAB_BASE - 1);
    if (nvn_plat_flag("nvk_hitch_log", 0)) atomic_fetch_or_explicit(&g_dq_observers, DQ_OBS_HITCH, memory_order_relaxed);
    else atomic_fetch_and_explicit(&g_dq_observers, ~DQ_OBS_HITCH, memory_order_relaxed);
    dq_hitch_reset();
    if (g_dq_ring) return;   // 会话重开：队列和线程沿用
    uint8_t *ring = malloc(dq_RING);
    if (!ring) { VKLOG("【红】两级回放：队列内存分配失败，回放线程自己录"); return; }
    { pthread_condattr_t ca; pthread_condattr_init(&ca); pthread_condattr_setclock(&ca, CLOCK_MONOTONIC); pthread_cond_init(&g_dq_cv, &ca); pthread_condattr_destroy(&ca); }   // 录制线程起来之前：没有人睡在它上面
    pthread_t t;
    void *creator = NULL;
#ifdef __ANDROID__
    creator = (void *)(intptr_t)gettid();
#endif
    int rc = nvk_driver_thread_create(&t, dq_recorder_main, creator, 1);   // 首遇管线当场建：会进驱动编译器
    if (rc) { free(ring); VKLOG("【红】两级回放：录制线程起不来，回放线程自己录"); return; }
    g_dq_rec_th = t;
    g_dq_ring = ring;
    atomic_store_explicit(&g_dq_on, nvn_plat_flag("nvk_dq", 1) != 0, memory_order_relaxed);   // 起始值；之后由 dq_poll 在提交处跟着开关变
}

static DQ_U void vk_dq_shutdown(void) {
    // 录制线程跨会话沿用。先等本会话最后的记录做完，再清除尚未被提交取走的错误。
    vk_dq_drain();
    dq_drain_diag_flush(1);
    (void)dq_take_failure();
    g_dq_ndead = 0;
}

// 销毁：队列里可能还有引用这个对象的调用没做（录了命令、没提交就放弃的那一段——同步模型下录完再销毁无害，这里得先把队列做完）。
// 队列空时 vk_dq_drain 只是一次比较。原文没有这一层：它的引擎把资源销毁都推迟到槽退役之后。
#define DQ_DESTROY(f, T) static DQ_U VKAPI_ATTR void VKAPI_CALL w_##f(VkDevice d, T o, const VkAllocationCallbacks *a) { vk_dq_drain(); f(d, o, a); }
// 驱动侧对象计数要数的那几类：真销毁经 NVK_OBJ_DESTROY（后端的 backend_vulkan_objcount.inc 定义成「先过数再调驱动」；单独包含本文件的宿主用例直调驱动）
#define DQ_DESTROY_OC(f, T) static DQ_U VKAPI_ATTR void VKAPI_CALL w_##f(VkDevice d, T o, const VkAllocationCallbacks *a) { vk_dq_drain(); NVK_OBJ_DESTROY(f)(d, o, a); }
DQ_DESTROY(vkDestroyBuffer, VkBuffer)
DQ_DESTROY(vkDestroyImage, VkImage)
DQ_DESTROY_OC(vkDestroyImageView, VkImageView)
DQ_DESTROY_OC(vkDestroyBufferView, VkBufferView)
DQ_DESTROY_OC(vkDestroyFramebuffer, VkFramebuffer)
DQ_DESTROY_OC(vkDestroyRenderPass, VkRenderPass)
DQ_DESTROY_OC(vkDestroyPipeline, VkPipeline)
DQ_DESTROY(vkDestroyPipelineLayout, VkPipelineLayout)
DQ_DESTROY_OC(vkDestroyDescriptorPool, VkDescriptorPool)
DQ_DESTROY_OC(vkDestroyQueryPool, VkQueryPool)
DQ_DESTROY_OC(vkDestroySampler, VkSampler)
DQ_DESTROY_OC(vkFreeMemory, VkDeviceMemory)
DQ_DESTROY(vkDestroySemaphore, VkSemaphore)
DQ_DESTROY(vkDestroyFence, VkFence)
DQ_DESTROY_OC(vkDestroyDescriptorSetLayout, VkDescriptorSetLayout)
DQ_DESTROY_OC(vkDestroyShaderModule, VkShaderModule)
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkFreeDescriptorSets(VkDevice d, VkDescriptorPool p, uint32_t n, const VkDescriptorSet *s) { vk_dq_drain(); return vkFreeDescriptorSets(d, p, n, s); }
static DQ_U VKAPI_ATTR VkResult VKAPI_CALL w_vkResetDescriptorPool(VkDevice d, VkDescriptorPool p, VkDescriptorPoolResetFlags f) { vk_dq_drain(); const VkResult r = vkResetDescriptorPool(d, p, f); if (r == VK_SUCCESS) dpool_refill(p); return r; }

void nvn_vk_dbg_dq_drain(void) { vk_dq_drain(); }   // 用例用：等录制线程做完此刻之前交出的全部调用（begin / end / reset 也入队后，读驱动侧计数前要先等）
uint64_t nvn_vk_dbg_dq_recs(void) { return __atomic_load_n(&g_dq_recs, __ATOMIC_RELAXED); }   // 用例读：至今交给录制线程的调用数
uint64_t nvn_vk_dbg_dq_pending(void) {   // 用例读：队列里尚未被录制线程消化的字节数（0 = 已清空）
    if (!g_dq_ring) return 0;
    // 合批尾部已经写完但可能还未发布。只取快照，不触发发布或清空。
    const uint64_t w = __atomic_load_n(&g_dq_w, __ATOMIC_RELAXED);
    const uint64_t rd = atomic_load_explicit(&g_dq_rd, memory_order_acquire);
    return w > rd ? w - rd : 0;
}
uint32_t nvn_vk_dbg_dq_fill_tab(void) { return g_fill_mask + 1u; }   // 用例读：当前会话 FILL_TAB 有效槽数（2048 或 1024）
int nvn_vk_dbg_dq_hitch_on(void) { return dq_hitch_on(); }
uint64_t nvn_vk_dbg_dq_opcnt(const char *name) {   // 用例读：某一类调用经过包装多少次（按 g_dq_names 的名字查，找不到返回 0）
    for (int i = 0; i < OP_N; i++) if (g_dq_names[i] && !strcmp(g_dq_names[i], name)) return __atomic_load_n(&g_dq_cnt[i], __ATOMIC_RELAXED);
    return 0;
}
// 原始直调出口（零 vk_dq_drain）：供完成线程回收已过 GPU 围栏、绝不在 DQ 环里的段私有资源使用
static DQ_U VkResult dq_raw_queue_bind_sparse(VkQueue q, const VkBindSparseInfo *bi, VkFence f) {
    return vkQueueBindSparse(q, 1, bi, f);
}
static DQ_U VkResult dq_raw_queue_submit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) { return vkQueueSubmit(q, n, si, f); }
static DQ_U void dq_raw_destroy_semaphore(VkDevice d, VkSemaphore s) { vkDestroySemaphore(d, s, NULL); }
static DQ_U void dq_raw_destroy_fence(VkDevice d, VkFence f) { vkDestroyFence(d, f, NULL); }
static DQ_U VkResult dq_raw_reset_cmd_pool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags f) { return vkResetCommandPool(d, p, f); }
static DQ_U void dq_raw_destroy_cmd_pool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) { vkDestroyCommandPool(d, p, a); }
static DQ_U void dq_raw_destroy_desc_pool(VkDevice d, VkDescriptorPool p, const VkAllocationCallbacks *a) { NVK_OBJ_DESTROY(vkDestroyDescriptorPool)(d, p, a); }
static DQ_U void dq_raw_destroy_query_pool(VkDevice d, VkQueryPool p, const VkAllocationCallbacks *a) { NVK_OBJ_DESTROY(vkDestroyQueryPool)(d, p, a); }
static DQ_U void dq_raw_destroy_framebuffer(VkDevice d, VkFramebuffer f, const VkAllocationCallbacks *a) { NVK_OBJ_DESTROY(vkDestroyFramebuffer)(d, f, a); }
static DQ_U void dq_raw_destroy_render_pass(VkDevice d, VkRenderPass r, const VkAllocationCallbacks *a) { NVK_OBJ_DESTROY(vkDestroyRenderPass)(d, r, a); }
// 撞键后未发布的临时布局从未交给录制队列；描述符组布局仍需过 dslt 登记表。
static DQ_U void dq_raw_destroy_dsl(VkDevice d, VkDescriptorSetLayout l, const VkAllocationCallbacks *a) { NVK_OBJ_DESTROY(vkDestroyDescriptorSetLayout)(d, l, a); }
static DQ_U void dq_raw_destroy_pipeline_layout(VkDevice d, VkPipelineLayout l, const VkAllocationCallbacks *a) { vkDestroyPipelineLayout(d, l, a); }
static DQ_U void dq_raw_destroy_image_view(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) { NVK_OBJ_DESTROY(vkDestroyImageView)(d, v, a); }
static DQ_U void dq_raw_destroy_pipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a) { NVK_OBJ_DESTROY(vkDestroyPipeline)(d, p, a); }
static DQ_U void dq_raw_destroy_buffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) { vkDestroyBuffer(d, b, a); }
static DQ_U void dq_raw_free_memory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) { NVK_OBJ_DESTROY(vkFreeMemory)(d, m, a); }

uint64_t nvn_vk_dbg_dq_drain_calls(void) { return atomic_load_explicit(&g_dq_drain_calls, memory_order_relaxed); }   // 用例读：累计进入 vk_dq_drain() 次数
uint64_t nvn_vk_dbg_dq_stat(int i) { return i >= 0 && i < DQS_N ? __atomic_load_n(&g_dq_st[i], __ATOMIC_RELAXED) : 0; }   // 用例读：等活读数（见 DQS_*；nvk_diag 的 GPUTIME 位 开着才计）
int nvn_vk_dbg_dq_thread_cpu_ns(uint64_t *ns) {   // 用例读：录制线程至今用掉的 CPU 纳秒（没起来返回 -1）
    clockid_t cid; struct timespec ts;
    if (!g_dq_ring || pthread_getcpuclockid(g_dq_rec_th, &cid) || clock_gettime(cid, &ts)) return -1;
    *ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; return 0;
}

// submit_cbs() 前置缓冲（c->init_cb）直录入口：调用前 submit_cbs() 已显式调 vk_dq_drain() 且持 g_submit_mu，
// c->pool 与 c->init_cb 归本段独占且队列里没有挂给它的记录（含异步入队的 OP_DQ_RESET_POOL / OP_DQ_END_CMD）；
// 直调真实符号免去把 N 条建图屏障拆项入队并再做一次 vk_dq_drain，同时保留对宿主 -Wl,--wrap=vk* 测试桩的可见性。
static DQ_U VkResult dq_direct_alloc_cb(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *cb) {
    return vkAllocateCommandBuffers(d, ai, cb);
}
static DQ_U VkResult dq_direct_begin_cb(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {
    return vkBeginCommandBuffer(cb, bi);
}
static DQ_U VkResult dq_direct_end_cb(VkCommandBuffer cb) {
    return vkEndCommandBuffer(cb);
}
static DQ_U void dq_direct_reset_qp(VkCommandBuffer cb, VkQueryPool qp, uint32_t first, uint32_t count) {
    vkCmdResetQueryPool(cb, qp, first, count);
}
static DQ_U void dq_direct_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags dep,
                                   uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b,
                                   uint32_t ni, const VkImageMemoryBarrier *im) {
    vkCmdPipelineBarrier(cb, src, dst, dep, nm, m, nb, b, ni, im);
}

// ---- 从这里往下，后端里这些名字都走包装 ----
#define vkBeginCommandBuffer w_vkBeginCommandBuffer
#define vkEndCommandBuffer w_vkEndCommandBuffer
#define vkAllocateCommandBuffers w_vkAllocateCommandBuffers
#define vkResetCommandPool w_vkResetCommandPool
#define vkQueueSubmit w_vkQueueSubmit
#define vkQueueBindSparse w_vkQueueBindSparse
#define vkQueuePresentKHR w_vkQueuePresentKHR
#define vkQueueWaitIdle w_vkQueueWaitIdle
#define vkDeviceWaitIdle w_vkDeviceWaitIdle
#define vkDestroyCommandPool w_vkDestroyCommandPool
#define vkFreeCommandBuffers w_vkFreeCommandBuffers
#define vkResetCommandBuffer w_vkResetCommandBuffer
#define vkCmdPipelineBarrier w_vkCmdPipelineBarrier
#define vkCmdWriteTimestamp w_vkCmdWriteTimestamp
#define vkCmdPushConstants w_vkCmdPushConstants
#define vkCmdBlitImage w_vkCmdBlitImage
#define vkCmdClearColorImage w_vkCmdClearColorImage
#define vkCmdBindPipeline w_vkCmdBindPipeline
#define vkCmdBindTransformFeedbackBuffersEXT w_vkCmdBindTransformFeedbackBuffersEXT   // 变换反馈（backend_vulkan.c xfb_*）：扩展函数没有导出符号，走设备取到的 r_*
#define vkCmdBeginTransformFeedbackEXT w_vkCmdBeginTransformFeedbackEXT
#define vkCmdEndTransformFeedbackEXT w_vkCmdEndTransformFeedbackEXT
#define vkCmdDrawIndirectByteCountEXT w_vkCmdDrawIndirectByteCountEXT
#define vkCmdResetQueryPool w_vkCmdResetQueryPool
#define vkCmdEndQuery w_vkCmdEndQuery
#define vkCmdDrawIndirectCount w_vkCmdDrawIndirectCount
#define vkCmdDrawIndexedIndirectCount w_vkCmdDrawIndexedIndirectCount
#define vkCmdDrawIndirect w_vkCmdDrawIndirect
#define vkCmdDrawIndexedIndirect w_vkCmdDrawIndexedIndirect
#define vkCmdDispatch w_vkCmdDispatch
#define vkCmdCopyImage w_vkCmdCopyImage
#define vkCmdCopyBufferToImage w_vkCmdCopyBufferToImage
#define vkCmdCopyBuffer w_vkCmdCopyBuffer
#define vkCmdBindDescriptorSets w_vkCmdBindDescriptorSets
#define vkUpdateDescriptorSets w_vkUpdateDescriptorSets
#define vkCmdSetViewport w_vkCmdSetViewport
#define vkCmdSetStencilWriteMask w_vkCmdSetStencilWriteMask
#define vkCmdSetStencilReference w_vkCmdSetStencilReference
#define vkCmdSetStencilCompareMask w_vkCmdSetStencilCompareMask
#define vkCmdSetScissor w_vkCmdSetScissor
#define vkCmdSetDepthBias w_vkCmdSetDepthBias
#define vkCmdSetCullModeEXT w_vkCmdSetCullModeEXT
#define vkCmdSetFrontFaceEXT w_vkCmdSetFrontFaceEXT
#define vkCmdSetDepthBiasEnableEXT w_vkCmdSetDepthBiasEnableEXT
#define vkCmdSetPrimitiveRestartEnableEXT w_vkCmdSetPrimitiveRestartEnableEXT
#define vkCmdSetPatchControlPointsEXT w_vkCmdSetPatchControlPointsEXT
#define vkCmdSetPolygonModeEXT w_vkCmdSetPolygonModeEXT
#define vkCmdSetRasterizationSamplesEXT w_vkCmdSetRasterizationSamplesEXT
#define vkCmdSetDepthClampEnableEXT w_vkCmdSetDepthClampEnableEXT
#define vkCmdSetDepthClipNegativeOneToOneEXT w_vkCmdSetDepthClipNegativeOneToOneEXT
#define vkCmdSetDepthTestEnableEXT w_vkCmdSetDepthTestEnableEXT
#define vkCmdSetDepthWriteEnableEXT w_vkCmdSetDepthWriteEnableEXT
#define vkCmdSetDepthCompareOpEXT w_vkCmdSetDepthCompareOpEXT
#define vkCmdSetDepthBoundsTestEnableEXT w_vkCmdSetDepthBoundsTestEnableEXT
#define vkCmdSetStencilTestEnableEXT w_vkCmdSetStencilTestEnableEXT
#define vkCmdSetStencilOpEXT w_vkCmdSetStencilOpEXT
#define vkCmdSetBlendConstants w_vkCmdSetBlendConstants
#define vkCmdResolveImage w_vkCmdResolveImage
#define vkCmdFillBuffer w_vkCmdFillBuffer
#define vkCmdEndRenderPass w_vkCmdEndRenderPass
#define vkCmdEndRendering w_vkCmdEndRendering
#define vkCmdDrawIndexed w_vkCmdDrawIndexed
#define vkCmdDraw w_vkCmdDraw
#define vkCmdDispatchIndirect w_vkCmdDispatchIndirect
#define vkCmdCopyImageToBuffer w_vkCmdCopyImageToBuffer
#define vkCmdClearDepthStencilImage w_vkCmdClearDepthStencilImage
#define vkCmdBindVertexBuffers w_vkCmdBindVertexBuffers
#define vkCmdBindIndexBuffer w_vkCmdBindIndexBuffer
#define vkCmdBeginRenderPass w_vkCmdBeginRenderPass
#define vkCmdBeginRendering w_vkCmdBeginRendering
#define vkCmdBeginQuery w_vkCmdBeginQuery
#define vkDestroyBuffer w_vkDestroyBuffer
#define vkDestroyImage w_vkDestroyImage
#define vkDestroyImageView w_vkDestroyImageView
#define vkDestroyBufferView w_vkDestroyBufferView
#define vkDestroyFramebuffer w_vkDestroyFramebuffer
#define vkDestroyRenderPass w_vkDestroyRenderPass
#define vkDestroyPipeline w_vkDestroyPipeline
#define vkDestroyPipelineLayout w_vkDestroyPipelineLayout
#define vkDestroyDescriptorPool w_vkDestroyDescriptorPool
#define vkDestroyQueryPool w_vkDestroyQueryPool
#define vkDestroySampler w_vkDestroySampler
#define vkFreeMemory w_vkFreeMemory
#define vkDestroySemaphore w_vkDestroySemaphore
#define vkDestroyFence w_vkDestroyFence
#define vkDestroyDescriptorSetLayout w_vkDestroyDescriptorSetLayout
#define vkDestroyShaderModule w_vkDestroyShaderModule
#define vkFreeDescriptorSets w_vkFreeDescriptorSets
#define vkResetDescriptorPool w_vkResetDescriptorPool
