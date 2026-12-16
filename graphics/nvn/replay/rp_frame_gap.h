// 帧内段间空（显卡钟）：一帧里各段首段头 → 末段尾的跨度减各段合计。给报告时刻用，校准报告按所属段取快照，设备钟报告还可用各段交集还原先后。
//   语义同苹果端 nvn_mtl.m seg_idle_before：一次提交在真机显卡上背靠背执行；我们在段与段之间让显卡等宿主翻译，那段等待不该算进游戏量到的显卡时间。
//   只扣段与段之间：帧起点到首段交、回调延迟一概不扣，真过载仍如实报出来。**真机是否如此没有真机读数，只是与苹果端同语义。**
//   与苹果不同：苹果按一次提交扣，这里按一帧扣（同帧全部提交的段）。所有者：提交完成回调（完成线程按提交次序逐个调）。
#pragma once
#include <stdint.h>
#include <string.h>
enum { RP_GAP_RING = 16, RP_GAP_SEGS = 64 };
struct rp_gap { struct { uint64_t f, t0, t1, sum; int used; uint32_t n; uint64_t v[RP_GAP_SEGS][2]; } s[RP_GAP_RING]; };   // n / v：这一帧各段的首尾（超过 RP_GAP_SEGS 段就记不全，n 照加）
static inline void rp_gap_add(struct rp_gap *r, uint64_t f, uint64_t t0, uint64_t t1) {   // 一段做完；没有时刻（t1 = 0）不动
    if (!t1 || t1 < t0) return;
    __typeof__(r->s[0]) *s = &r->s[f % RP_GAP_RING];
    if (!s->used || s->f != f) { s->t1 = s->sum = 0; s->n = 0; s->used = 1; s->f = f; s->t0 = t0; }
    if (t0 < s->t0) s->t0 = t0;
    if (t1 > s->t1) s->t1 = t1;
    s->sum += t1 - t0;
    if (s->n < RP_GAP_SEGS) { s->v[s->n][0] = t0; s->v[s->n][1] = t1; }
    s->n++;
}
// 这一帧里设备钟 [a, b] 之间显卡真在做活的时间（各段与 [a, b] 的交，段间空不算）：1 = 有值。
// 取不到：这一帧没有段、段记不全、段互相重叠、a 在首段头之前（回绕 / 读数不可信）、b 超过末段尾、a > b。
static inline int rp_gap_active(const struct rp_gap *r, uint64_t f, uint64_t a, uint64_t b, uint64_t *out) {
    const __typeof__(r->s[0]) *s = &r->s[f % RP_GAP_RING];
    if (!s->used || s->f != f || s->n > RP_GAP_SEGS || s->sum > s->t1 - s->t0 || a < s->t0 || b > s->t1 || a > b) return 0;
    uint64_t t = 0;
    for (uint32_t i = 0; i < s->n; i++) {
        const uint64_t lo = s->v[i][0] > a ? s->v[i][0] : a, hi = s->v[i][1] < b ? s->v[i][1] : b;
        if (hi > lo) t += hi - lo;
    }
    *out = t; return 1;
}
static inline uint64_t rp_gap_idle(const struct rp_gap *r, uint64_t f) {   // 段重叠（读数不可信）按 0
    const __typeof__(r->s[0]) *s = &r->s[f % RP_GAP_RING];
    if (!s->used || s->f != f) return 0;
    const uint64_t span = s->t1 - s->t0;
    return span > s->sum ? span - s->sum : 0;
}
static inline uint64_t rp_gap_report_tick(uint64_t tick, uint64_t idle_ns, uint64_t hz) {   // 报告时刻减掉空；减过头不动
    const uint64_t d = (uint64_t)((unsigned __int128)idle_ns * hz / 1000000000u);
    return d < tick ? tick - d : tick;
}
