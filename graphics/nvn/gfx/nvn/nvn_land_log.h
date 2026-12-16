// 「GPU 写完的贴图回写到游戏内存」明细行怎么打（nvn_mtl.m land 那一路）：
//   原先「前 256 次、2 的幂次、或单次超过 2 ms」就打一行。慢机器上回写常常超过 2 ms，几乎每次都打：
//   一款大型开放世界游戏在 iPad mini 上跑 2 小时 22 分，这条占了 host.log 的 70%，64 MiB 撑满后中段 40 MiB 被裁掉（#3028）。
//   改成：前 256 次与 2 的幂次照旧单打；超过 2 ms 的计进 10 秒时间窗，只有打破本局纪录的那一次单打，
//   窗满 10 秒出一行汇总（次数、总耗时、最长一次）。纯函数，单测 graphics/nvn/tests/t_land_log.c
#ifndef NVN_LAND_LOG_H
#define NVN_LAND_LOG_H
#include <stdint.h>

#define LAND_LOG_SLOW_NS 2000000ull      // 单次超过这么久算慢回写
#define LAND_LOG_WIN_NS 10000000000ull   // 慢回写汇总时间窗

typedef struct {
    uint64_t win_t0, n, ns, max;   // 当前时间窗：起点、慢回写次数、总耗时、最长一次
    uint64_t rec;                  // 本局最慢的一次（打破它就单打一行）
} land_log_win;

typedef struct { uint64_t n, ns, max; } land_log_sum;   // 要打的一行汇总（n = 0 表示这次没有）

enum { LAND_LOG_LINE = 1, LAND_LOG_SUM = 2 };

// calls = 本局第几次回写（从 1 起），now / dur 纳秒。→ LAND_LOG_LINE（单打这一次的明细）| LAND_LOG_SUM（先打 *sum 那行汇总）
static inline int land_log_note(land_log_win *w, uint64_t calls, uint64_t now, uint64_t dur, land_log_sum *sum) {
    int r = 0;
    sum->n = sum->ns = sum->max = 0;
    if (w->n && now - w->win_t0 >= LAND_LOG_WIN_NS) {   // 上一个窗满了：交出汇总、清零
        sum->n = w->n; sum->ns = w->ns; sum->max = w->max;
        w->n = w->ns = w->max = 0;
        r |= LAND_LOG_SUM;
    }
    if (calls <= 256 || !(calls & (calls - 1))) r |= LAND_LOG_LINE;
    if (dur > LAND_LOG_SLOW_NS) {
        if (!w->n) w->win_t0 = now;
        w->n++; w->ns += dur; if (dur > w->max) w->max = dur;
        if (dur > w->rec) { w->rec = dur; r |= LAND_LOG_LINE; }
    }
    return r;
}
#endif
