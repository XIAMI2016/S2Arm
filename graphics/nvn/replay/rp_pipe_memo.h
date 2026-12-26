// 回放线程私有的图形管线备忘：配方（replay_pipe_desc 产出的描述）→ 后端管线句柄。
//   后端缓存命中每次要拿全局锁（session_accepting + 查找各一次）、散列加逐字段比约 800 字节；最差窗每帧上千次取管线，
//   锁和查找占了「取管线」的大头。回放线程先查这里，命中就不进后端。
// 正确性前提（与后端缓存按着色器指针做键是同一个前提）：后端管线局内不淘汰、指针不复用，只在会话收尾整批销毁；
//   管线持有它用到的着色器，描述里的着色器指针在管线存活期间不会被复用给别的着色器。所以表在回放复位（rp_draw_reset，
//   会话重开）时整表清空，与 g_cpipes（计算管线）同一个生命周期。
// 键：比后端 same_pipe_desc 更严——各阶段着色器 + 前 nspec 条特化常量，再加 cfmt 起到描述末尾的全部字节。
//   replay_pipe_desc 先整份清零再填，同一配方逐字节相同；只会多出「后端认为相等、这里不等」的未命中，不会出现错误命中。
// 只记取成功的管线：失败 / 跳过 / 首用还在等的笔不进表。
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nvn_backend.h"

#define RP_PM_N        256u   // 表项总数，2 的幂；两路组相联（128 组 × 2 路）
#define RP_PM_WAYS     2u
_Static_assert(RP_PM_WAYS == 2, "rp_pm_get 的换出选法按两路写");
#define RP_PM_SPEC_MAX 4u     // 各阶段特化常量合计超过这个数不进表（选层折叠只用 1 条）
#define RP_PM_TAIL     (sizeof(nvn_gpu_pipe_desc) - offsetof(nvn_gpu_pipe_desc, cfmt))

struct rp_pm_key {
    nvn_gpu_shader sh[5];
    uint8_t nspec[5], _pad[3];
    nvn_gpu_spec spec[RP_PM_SPEC_MAX];
    uint8_t tail[(RP_PM_TAIL + 7) & ~(size_t)7];
};
struct rp_pm_ent { uint64_t h; nvn_gpu_pipe p; uint64_t warm_frame; struct rp_pm_key k; };
// 两路组相联：直接映射时两个交替用的配方只要散列落同一格就互相顶掉、每笔都进后端（键含着色器指针，
//   落不落同格随地址布局变，约 1/256 的进程布局会撞上）。同组两路 + 每组记最近用的那一路，
//   未命中时先占空路、否则换掉较久没用的那路：同组两个交替配方都留得住。
struct rp_pm { struct rp_pm_ent e[RP_PM_N]; uint8_t mru[RP_PM_N / RP_PM_WAYS]; uint64_t hits, misses; };

// 由描述构造键；特化常量太多（不进表）返回 0
static inline int rp_pm_key_of(const nvn_gpu_pipe_desc *d, struct rp_pm_key *k, uint64_t *h_out) {
    memset(k, 0, sizeof *k);
    uint32_t ns = 0;
    for (int s = 0; s < 5; s++) {
        const uint32_t n = d->st[s].nspec;
        if (n > RP_PM_SPEC_MAX - ns) return 0;
        k->sh[s] = d->st[s].sh; k->nspec[s] = (uint8_t)n;
        memcpy(&k->spec[ns], d->st[s].spec, n * sizeof d->st[s].spec[0]);
        ns += n;
    }
    memcpy(k->tail, (const uint8_t *)d + offsetof(nvn_gpu_pipe_desc, cfmt), RP_PM_TAIL);
    uint64_t h = 0x9e3779b97f4a7c15ull;
    const uint8_t *b = (const uint8_t *)k;
    for (size_t i = 0; i + 8 <= sizeof *k; i += 8) { uint64_t w; memcpy(&w, b + i, 8); h = (h ^ w) * 0xff51afd7ed558ccdull; h ^= h >> 29; }
    *h_out = h ? h : 1;   // 0 留给空格
    return 1;
}

// 查：命中返回句柄（*ent 指向表项），否则 NULL（*ent 是这把键该落的格：本组空路，没有空路就是较久没用的那路；k / h 已备好，供 rp_pm_put）
static inline nvn_gpu_pipe rp_pm_get(struct rp_pm *m, const struct rp_pm_key *k, uint64_t h, struct rp_pm_ent **ent) {
    const size_t set = (size_t)(h & (RP_PM_N / RP_PM_WAYS - 1));
    struct rp_pm_ent *e = &m->e[set * RP_PM_WAYS];
    for (unsigned w = 0; w < RP_PM_WAYS; w++)
        if (e[w].h == h && e[w].p && memcmp(&e[w].k, k, sizeof *k) == 0) { m->mru[set] = (uint8_t)w; m->hits++; *ent = &e[w]; return e[w].p; }
    unsigned v = e[0].p ? (e[1].p ? 1u - m->mru[set] : 1u) : 0u;
    *ent = &e[v];
    m->misses++;
    return NULL;
}
static inline void rp_pm_put(struct rp_pm *m, struct rp_pm_ent *e, const struct rp_pm_key *k, uint64_t h, nvn_gpu_pipe p) {
    e->h = h; e->p = p; e->warm_frame = UINT64_MAX; e->k = *k;
    m->mru[(size_t)(e - m->e) / RP_PM_WAYS] = (uint8_t)((size_t)(e - m->e) % RP_PM_WAYS);
}
static inline void rp_pm_clear(struct rp_pm *m) { memset(m, 0, sizeof *m); }
