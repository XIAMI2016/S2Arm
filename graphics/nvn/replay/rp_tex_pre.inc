// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
//
// 跨局首用贴图双指纹验证预算预上传（对齐 iOS 蓝本 graphics/nvn/gfx/nvn/nvn_mtl.m:5463-5676）：
//   1. 录制器：单帧首次贴图需求 >= TP_BIG（16 MiB）或单帧同步首传耗时 >= TP_BIG_NS（25 ms）时，
//      记录单图 >= TP_MIN_BYTES（16 KiB）的 (fmt,w,h,dep,lv,tgt,fl,bytes,fp) 到 <cache_dir>/tex_pre.tsv（v3，跨局保留 age < 3）；
//      指纹对 >8 KiB 纹理采样「首 4 KiB + 中段页对齐 4 KiB」（避开 Block-Linear 末尾 GOB / mip-tail 未初始化填充噪点）；
//      有新大帧条目并入时在帧末按 2s 防抖即时原子写盘（.tmp + rename），退局 stop_flush 作兜底补写。
//   2. 候选池：nvn_be_tex_init 仅收描述键在 tex_pre.tsv 内的贴图，未用贴图零入池、零开销；
//      采用热/冷多段真 FIFO 环形队列（seen==1 次帧复核优先 + 新登记优先 + 热 FIFO 轮询环 + 连续 miss>=16 静态僵尸冷环每帧限抽 8 个）。
//   3. 双指纹校验 + 帧间预算预上传：在 nvn_be_sub_commit 主段交出后每帧最多执行一次，轮询至多 TP_POLL=128 候选，
//      连续两次首/中段 4 KiB 安全 rp_cpu_peek 指纹均命中清单才转就绪；非长帧（扣除上帧自身预传耗时）且本帧同步首传 <16 MiB 时，
//      按 TP_MS=3.0ms（就绪突增 >=32 张放宽至 6.0ms）/ TP_MB=32 MiB 预算 + /proc/meminfo MemAvailable 余量守卫 + 120s/256 MiB <60% 命中止损，
//      在懒开的 post-commit 旁路段里直接走既有 rp_tex_resolve + nvn_dirty_protect 路径（零 pop-in、绝无未认领图挂待转布局表）。
//   4. 锁序（严格 DAG，禁止锁反转）：g_rmu（外）→ g_tp_mu（中） / rp_entry.c:g_mu（叶）；
//      所有文件 IO 仅在 g_tp_io_mu 下、锁外完成，绝不持 g_tp_mu 调 IO / rp_cpu_peek / g_rmu / rp_entry.c:g_mu。

#include "rp_cpu_peek.h"
#include <errno.h>
#include <time.h>

enum {
    TP_FP_SPAN = 4096u,
    TP_POLL = 128u,
    TP_RING_RESERVE = 16u,
    TP_COLD_MISS = 16u,
    TP_COLD_POLL = 8u,
    TP_SURGE_READY = 32u,
    TP_MAX_AGE = 3,
    TP_MAX_ENTRIES = 65536u,
    TP_DIAG_FRAMES = 300u,
};
#define TP_MIN_BYTES       (16ull << 10)
#define TP_BIG             (16ull << 20)
#define TP_BIG_NS          25000000ull
#define TP_MS_NS           3000000ull
#define TP_SURGE_MS_NS     6000000ull
#define TP_MB              (32ull << 20)
#define TP_SYNC_MB         (16ull << 20)
#define TP_AGE             120000000000ull
#define TP_JUDGE           (256ull << 20)
#define TP_SAVE_DEBOUNCE_NS 2000000000ull
#define TP_DIAG_INTERVAL_NS 5000000000ull
#define TP_MEM_MARGIN_MIN  (512ull << 20)
#define TP_MEM_MARGIN_MAX  (1024ull << 20)

typedef struct {
    uint32_t fmt, w, h, dep, lv, tgt, fl, pad;
    uint64_t bytes, fp;
} tp_kf;
_Static_assert(sizeof(tp_kf) == 48, "tp_kf must have no implicit padding");

typedef struct {
    tp_kf k;
    int age;
} tp_ent;

typedef struct {
    tex_t t;
    pool_t pool_snap;
    uint64_t ser, wlo, whi, last;
    int seen;
    uint16_t miss_streak;
} tp_cand;

typedef struct {
    tex_t t;
    pool_t pool_snap;
    uint64_t wlo, whi, fp;
} tp_ready;

typedef struct {
    uint64_t ser, ns, bytes;
    int hit, judged;
} tp_up;

// 弱链接声明（登记注释在 rp_res.c 中，供 weak_link_decl.py 扫描）
int rp_tex_pre_live_and_pool(uint64_t serial, uint64_t addr, uint64_t len) __attribute__((weak));
nvn_gpu_cmd rp_post_sub_begin(const char *label, uint64_t *sub_serial_out) __attribute__((weak));
int rp_post_sub_commit(nvn_gpu_cmd c) __attribute__((weak));
void rp_post_sub_abort(nvn_gpu_cmd c) __attribute__((weak));
int rp_tex_pre_mem_avail(uint64_t *avail_out, uint64_t *margin_out) __attribute__((weak));
uint64_t rp_tex_pre_now_ns(void) __attribute__((weak));

static pthread_mutex_t g_tp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_tp_io_mu = PTHREAD_MUTEX_INITIALIZER;

static _Atomic int g_tp_mode = -1;
static _Atomic int g_tp_diag = -1;
static _Atomic int g_tp_loaded = 0;
static _Atomic int g_tp_on = 0;
static _Atomic int g_tp_stopped = 0;

static nvn_hmap g_tp_want = {.klen = sizeof(tp_kf)};
static nvn_hmap g_tp_keys = {.klen = sizeof(tp_kf)};
static tp_ent *g_tp_prev;
static uint32_t g_tp_nprev;
static uint64_t g_tp_cap, g_tp_done_b;

typedef struct {
    tp_cand *buf;
    uint32_t head, count, cap;
} tp_q;

static tp_q g_tp_q_seen;
static tp_q g_tp_q_new;
static tp_q g_tp_q_ring;
static tp_q g_tp_q_cold;

static tp_ready *g_tp_r;
static uint32_t g_tp_nr, g_tp_rcap;

static tp_up *g_tp_u;
static uint32_t g_tp_nu, g_tp_ucap, g_tp_judged;
static nvn_hmap g_tp_uix = {.klen = 8};
static uint64_t g_tp_jb, g_tp_jh;

static tp_kf *g_tp_fr, *g_tp_run;
static uint32_t g_tp_nfr, g_tp_frcap, g_tp_nrun, g_tp_runcap;
static uint64_t g_tp_fr_b, g_tp_fr_ns, g_tp_sync_b;

static uint64_t g_tp_last_frame = UINT64_MAX;
static uint64_t g_tp_last_tick_ns;
static uint64_t g_tp_last_pre_ns;
static double g_tp_ema = 33.3;

static uint32_t tp_cand_total_locked(void) {
    return g_tp_q_seen.count + g_tp_q_new.count + g_tp_q_ring.count + g_tp_q_cold.count;
}

static int tp_q_push(tp_q *q, const tp_cand *v) {
    if (q->count == q->cap) {
        const uint32_t ncap = q->cap ? q->cap * 2u : 256u;
        tp_cand *nb = malloc((size_t)ncap * sizeof *nb);
        if (!nb) return 0;
        if (q->count > 0) {
            const uint32_t first = q->cap - q->head;
            const uint32_t n1 = q->count < first ? q->count : first;
            memcpy(nb, q->buf + q->head, (size_t)n1 * sizeof *nb);
            if (q->count > n1) memcpy(nb + n1, q->buf, (size_t)(q->count - n1) * sizeof *nb);
        }
        free(q->buf);
        q->buf = nb;
        q->head = 0;
        q->cap = ncap;
    }
    q->buf[(q->head + q->count) % q->cap] = *v;
    q->count++;
    return 1;
}

static int tp_q_pop(tp_q *q, tp_cand *out) {
    if (!q->count) return 0;
    *out = q->buf[q->head];
    q->head = (q->head + 1u) % q->cap;
    q->count--;
    return 1;
}

static void tp_q_free(tp_q *q) {
    free(q->buf);
    memset(q, 0, sizeof *q);
}

static int g_tp_dirty, g_tp_mem_held, g_tp_diag_dirty, g_tp_stop_logged;
static uint64_t g_tp_last_save_ns, g_tp_last_diag_ns;
static uint32_t g_tp_diag_frames;

// 诊断 / 单测统计账本
static uint64_t g_tp_rej, g_tp_polls, g_tp_miss, g_tp_zero;
static uint64_t g_tp_pre_n, g_tp_pre_b, g_tp_pre_ns;
static uint64_t g_tp_hit_n, g_tp_hit_b;
static uint64_t g_tp_mem_held_frames;
static uint64_t g_tp_rec_frames, g_tp_save_count, g_tp_saved_entries;

static uint64_t tp_now_ns(void) {
    if (rp_tex_pre_now_ns) return rp_tex_pre_now_ns();
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int tp_mode(void) {
    int m = atomic_load_explicit(&g_tp_mode, memory_order_acquire);
    if (m < 0) {
        m = nvn_plat_flag("nvk_tex_pre", NVK_TEX_PRE_DEFAULT);
        if (m < 0 || m > 2) m = NVK_TEX_PRE_DEFAULT;
        atomic_store_explicit(&g_tp_mode, m, memory_order_release);
    }
    return m;
}

static int tp_diag_on(void) {
    int d = atomic_load_explicit(&g_tp_diag, memory_order_acquire);
    if (d < 0) {
        d = nvn_plat_flag("nvk_tex_pre_diag", 0) != 0;
        atomic_store_explicit(&g_tp_diag, d, memory_order_release);
    }
    return d;
}

static uint64_t tp_span_hash(const uint8_t *s, size_t n) {
    uint64_t h = 1469598103934665603ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, s + i, 8);
        h = (h ^ w) * 1099511628211ull;
    }
    for (; i < n; i++) h = (h ^ s[i]) * 1099511628211ull;
    return h;
}

static int tp_fp_range(const uint8_t *base, uint64_t len, uint64_t *fp_out) {
    if (!base || !len) return 0;
    const uint64_t span = len < TP_FP_SPAN ? len : TP_FP_SPAN;
    uint8_t buf[2 * TP_FP_SPAN];
    size_t o = 0;
    if (!rp_cpu_peek(base, buf, (size_t)span)) return 0;
    o += (size_t)span;
    if (len > 2u * TP_FP_SPAN) {
        // 避开 Block-Linear 末尾 GOB / mip-tail 未初始化填充区：取中段页对齐 4 KiB（落入 mip0/有效像素区且不与首 4 KiB 重叠）
        uint64_t mid = (len >> 1) & ~(uint64_t)(TP_FP_SPAN - 1u);
        if (mid < TP_FP_SPAN) mid = TP_FP_SPAN;
        if (mid + TP_FP_SPAN > len) mid = len - TP_FP_SPAN;
        if (!rp_cpu_peek(base + mid, buf + o, TP_FP_SPAN)) return 0;
        o += TP_FP_SPAN;
    } else if (len > span) {
        const uint64_t rest = len - span;
        if (!rp_cpu_peek(base + span, buf + o, (size_t)rest)) return 0;
        o += (size_t)rest;
    }
    *fp_out = tp_span_hash(buf, o) ^ len;
    return 1;
}

static int tp_eligible(const tex_t *t, uint64_t *wlo_out, uint64_t *whi_out) {
    if (!t || !t->serial || !t->mem || !t->pool) return 0;
    if (t->pool->magic != MAGIC('P', 'O', 'O', 'L')) return 0;
    if (t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return 0;
    if (t->d.flags & (NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_VIDEO_DECODE)) return 0;
    if (t->pool->flags & (NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) return 0;
    if (fmt_depth(t->d.format)) return 0;
    uint64_t wlo = 0, whi = 0;
    tex_window(t, &wlo, &whi);
    if (whi <= wlo || (whi - wlo) < TP_MIN_BYTES) return 0;
    if (wlo_out) *wlo_out = wlo;
    if (whi_out) *whi_out = whi;
    return 1;
}

static void tp_make_key(const tex_t *t, uint64_t bytes, uint64_t fp, tp_kf *k) {
    memset(k, 0, sizeof *k);
    k->fmt = (uint32_t)t->d.format;
    k->w = t->d.width;
    k->h = t->d.height;
    k->dep = t->d.depth;
    k->lv = t->d.levels;
    k->tgt = (uint32_t)t->d.target;
    k->fl = (uint32_t)t->d.flags;
    k->bytes = bytes;
    k->fp = fp;
}

#pragma weak nvn_plat_dir   // 登记见 rp_res.c include 本文件处：宿主夹具不链平台件（plat_nvn.c 依赖 android/log.h）
static int tp_build_path(char *out, size_t cap, int tmp) {
    const char *dir = nvn_plat_dir ? nvn_plat_dir(NVN_PLAT_DIR_CACHE) : NULL;
    if (!dir || !dir[0]) return 0;
    int n = snprintf(out, cap, "%s/%s", dir, tmp ? "tex_pre.tsv.tmp" : "tex_pre.tsv");
    return n > 0 && (size_t)n < cap;
}

static void tp_load(void) {
    if (atomic_load_explicit(&g_tp_loaded, memory_order_acquire)) return;
    pthread_mutex_lock(&g_tp_io_mu);
    if (atomic_load_explicit(&g_tp_loaded, memory_order_acquire)) {
        pthread_mutex_unlock(&g_tp_io_mu);
        return;
    }
    tp_ent *prev = NULL;
    uint32_t nprev = 0, cap = 0;
    uint64_t tot = 0;
    char path[1024];
    if (tp_build_path(path, sizeof path, 0)) {
        FILE *f = fopen(path, "r");
        if (f) {
            char ln[256];
            if (fgets(ln, sizeof ln, f) && !strncmp(ln, "# tex_pre v3", 12)) {
                while (fgets(ln, sizeof ln, f) && nprev < TP_MAX_ENTRIES) {
                    if (ln[0] == '#' || ln[0] == '\n') continue;
                    tp_ent e;
                    memset(&e, 0, sizeof e);
                    unsigned long long by = 0, fp = 0;
                    if (sscanf(ln, "%x %u %u %u %u %u %x %llu %llx %d",
                               &e.k.fmt, &e.k.w, &e.k.h, &e.k.dep, &e.k.lv, &e.k.tgt, &e.k.fl,
                               &by, &fp, &e.age) != 10) continue;
                    if (by < TP_MIN_BYTES || e.age < 0 || e.age >= TP_MAX_AGE) continue;
                    e.k.bytes = (uint64_t)by;
                    e.k.fp = (uint64_t)fp;
                    if (nprev == cap) {
                        uint32_t nc = cap ? cap * 2 : 256;
                        if (nc > TP_MAX_ENTRIES) nc = TP_MAX_ENTRIES;
                        tp_ent *q = realloc(prev, (size_t)nc * sizeof *q);
                        if (!q) break;
                        prev = q;
                        cap = nc;
                    }
                    prev[nprev++] = e;
                    tot += e.k.bytes;
                }
            }
            fclose(f);
        }
    }
    const int mode = tp_mode();
    pthread_mutex_lock(&g_tp_mu);
    if (!atomic_load_explicit(&g_tp_loaded, memory_order_relaxed)) {
        g_tp_prev = prev;
        g_tp_nprev = nprev;
        g_tp_cap = tot;
        prev = NULL;
        for (uint32_t i = 0; i < g_tp_nprev; i++) {
            const tp_ent *e = &g_tp_prev[i];
            uintptr_t c = (uintptr_t)nvn_hm_get(&g_tp_want, &e->k);
            nvn_hm_put(&g_tp_want, &e->k, (void *)(c + 1));
            tp_kf k = e->k;
            k.fp = 0;
            nvn_hm_put(&g_tp_keys, &k, (void *)1);
        }
        atomic_store_explicit(&g_tp_on, (mode == 1 && g_tp_nprev > 0) ? 1 : 0, memory_order_release);
        atomic_store_explicit(&g_tp_loaded, 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_tp_mu);
    free(prev);
    pthread_mutex_unlock(&g_tp_io_mu);
}

static char *tp_format_tsv_locked(size_t *out_len, uint32_t *out_total) {
    nvn_hmap seen = {.klen = sizeof(tp_kf)};
    size_t cap = (size_t)(g_tp_nrun + g_tp_nprev) * 96 + 128;
    if (cap < 256) cap = 256;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    size_t o = (size_t)snprintf(buf, cap, "# tex_pre v3: format w h depth levels target flags bytes fingerprint age\n");
    uint32_t total = 0;
    for (uint32_t i = 0; i < g_tp_nrun; i++) {
        const tp_kf *k = &g_tp_run[i];
        uintptr_t c = (uintptr_t)nvn_hm_get(&seen, k);
        nvn_hm_put(&seen, k, (void *)(c + 1));
        if (o + 128 > cap) {
            size_t nc = cap * 2;
            char *q = realloc(buf, nc);
            if (!q) { free(buf); nvn_hm_clear(&seen, NULL); free(seen.slots); return NULL; }
            buf = q;
            cap = nc;
        }
        int n = snprintf(buf + o, cap - o, "%x %u %u %u %u %u %x %llu %016llx 0\n",
                         k->fmt, k->w, k->h, k->dep, k->lv, k->tgt, k->fl,
                         (unsigned long long)k->bytes, (unsigned long long)k->fp);
        if (n > 0) { o += (size_t)n; total++; }
    }
    for (uint32_t i = 0; i < g_tp_nprev; i++) {
        const tp_ent *e = &g_tp_prev[i];
        uintptr_t c = (uintptr_t)nvn_hm_get(&seen, &e->k);
        if (c) {
            if (c == 1) nvn_hm_del(&seen, &e->k);
            else nvn_hm_put(&seen, &e->k, (void *)(c - 1));
            continue;
        }
        if (e->age + 1 >= TP_MAX_AGE) continue;
        if (o + 128 > cap) {
            size_t nc = cap * 2;
            char *q = realloc(buf, nc);
            if (!q) { free(buf); nvn_hm_clear(&seen, NULL); free(seen.slots); return NULL; }
            buf = q;
            cap = nc;
        }
        int n = snprintf(buf + o, cap - o, "%x %u %u %u %u %u %x %llu %016llx %d\n",
                         e->k.fmt, e->k.w, e->k.h, e->k.dep, e->k.lv, e->k.tgt, e->k.fl,
                         (unsigned long long)e->k.bytes, (unsigned long long)e->k.fp, e->age + 1);
        if (n > 0) { o += (size_t)n; total++; }
    }
    nvn_hm_clear(&seen, NULL);
    free(seen.slots);
    *out_len = o;
    if (out_total) *out_total = total;
    return buf;
}

static int tp_write_tsv_atomic(const char *buf, size_t len) {
    char tmp[1024], dst[1024];
    if (!tp_build_path(tmp, sizeof tmp, 1) || !tp_build_path(dst, sizeof dst, 0)) return 0;
    pthread_mutex_lock(&g_tp_io_mu);
    FILE *f = fopen(tmp, "wb");
    int ok = 0;
    if (f) {
        const size_t w = len ? fwrite(buf, 1, len, f) : 0;
        const int cr = fclose(f);
        if (w == len && cr == 0 && rename(tmp, dst) == 0) ok = 1;
        else unlink(tmp);
    }
    pthread_mutex_unlock(&g_tp_io_mu);
    return ok;
}

static void tp_format_diag_locked(char *out, size_t cap, const char *tag) {
    const double hit_pct = g_tp_pre_b ? (100.0 * (double)g_tp_hit_b / (double)g_tp_pre_b) : 0.0;
    snprintf(out, cap,
             "%s mode=%d loaded=%u(%.1fMB) rec_frames=%llu saved=%llu/%llu cand=%u cold=%u ready=%u polls=%llu miss=%llu "
             "pre=%llu(%.1fMB,%.1fms) hit=%llu(%.1fMB,%.1f%%) mem_held=%llu stopped=%d",
             tag, tp_mode(), g_tp_nprev, (double)g_tp_cap / 1048576.0,
             (unsigned long long)g_tp_rec_frames, (unsigned long long)g_tp_saved_entries,
             (unsigned long long)g_tp_save_count, tp_cand_total_locked(), g_tp_q_cold.count, g_tp_nr,
             (unsigned long long)g_tp_polls, (unsigned long long)g_tp_miss,
             (unsigned long long)g_tp_pre_n, (double)g_tp_pre_b / 1048576.0, (double)g_tp_pre_ns / 1e6,
             (unsigned long long)g_tp_hit_n, (double)g_tp_hit_b / 1048576.0, hit_pct,
             (unsigned long long)g_tp_mem_held_frames, atomic_load_explicit(&g_tp_stopped, memory_order_relaxed));
}

// 持 g_tp_mu 调：若本帧首用需求达标，并入 g_tp_run 并置脏标记；清空当帧缓冲
static void tp_commit_frame_locked(void) {
    if ((g_tp_fr_b >= TP_BIG || g_tp_fr_ns >= TP_BIG_NS) && g_tp_nfr > 0) {
        uint32_t add = g_tp_nfr;
        if (g_tp_nrun < TP_MAX_ENTRIES) {
            if (add > TP_MAX_ENTRIES - g_tp_nrun) add = TP_MAX_ENTRIES - g_tp_nrun;
            if (g_tp_nrun + add > g_tp_runcap) {
                uint32_t c = g_tp_runcap ? g_tp_runcap : 1024;
                while (c < g_tp_nrun + add) c *= 2;
                if (c > TP_MAX_ENTRIES) c = TP_MAX_ENTRIES;
                tp_kf *q = realloc(g_tp_run, (size_t)c * sizeof *q);
                if (q) { g_tp_run = q; g_tp_runcap = c; }
            }
            if (g_tp_nrun + add <= g_tp_runcap) {
                memcpy(g_tp_run + g_tp_nrun, g_tp_fr, (size_t)add * sizeof *g_tp_fr);
                g_tp_nrun += add;
                g_tp_rec_frames++;
                g_tp_dirty = 1;
                g_tp_diag_dirty = 1;
            }
        }
    }
    g_tp_nfr = 0;
    g_tp_fr_b = 0;
    g_tp_fr_ns = 0;
}

static void tp_demand(const tex_t *t, uint64_t bytes, uint64_t fp, uint64_t up_ns) {
    tp_kf k;
    tp_make_key(t, bytes, fp, &k);
    pthread_mutex_lock(&g_tp_mu);
    if (g_tp_nfr == g_tp_frcap) {
        uint32_t c = g_tp_frcap ? g_tp_frcap * 2 : 512;
        if (c <= TP_MAX_ENTRIES) {
            tp_kf *q = realloc(g_tp_fr, (size_t)c * sizeof *q);
            if (q) { g_tp_fr = q; g_tp_frcap = c; }
        }
    }
    if (g_tp_nfr < g_tp_frcap) g_tp_fr[g_tp_nfr++] = k;
    g_tp_fr_b += bytes;
    g_tp_fr_ns += up_ns;
    pthread_mutex_unlock(&g_tp_mu);
}

// 持 g_rmu 调（tex_resolve_locked）：真实首传（非预上传）
static void tp_first_upload(const tex_t *t, uint64_t up_ns) {
    if (g_tp_active || tp_mode() == 0) return;
    uint64_t wlo = 0, whi = 0;
    if (!tp_eligible(t, &wlo, &whi)) return;
    const uint64_t bytes = whi - wlo;
    uint64_t fp = 0;
    if (!tp_fp_range(t->mem + wlo, bytes, &fp)) return;
    tp_demand(t, bytes, fp, up_ns);
    pthread_mutex_lock(&g_tp_mu);
    g_tp_sync_b += bytes;
    pthread_mutex_unlock(&g_tp_mu);
}

// 持 g_rmu 调（tex_resolve_locked）：预上传贴图首次被真实使用命中
static void tp_hit(const tex_t *t, struct rp_tex *x) {
    x->pre = 2;
    if (tp_mode() == 0) return;
    uint64_t wlo = 0, whi = 0;
    const int elig = tp_eligible(t, &wlo, &whi);
    if (elig) tp_demand(t, whi - wlo, x->pre_fp, 0);
    pthread_mutex_lock(&g_tp_mu);
    uintptr_t ix = (uintptr_t)nvn_hm_get(&g_tp_uix, &t->serial);
    if (ix && ix <= g_tp_nu) {
        tp_up *u = &g_tp_u[ix - 1];
        if (!u->hit) {
            u->hit = 1;
            g_tp_hit_n++;
            g_tp_hit_b += u->bytes;
            if (u->judged) g_tp_jh += u->bytes;
            g_tp_diag_dirty = 1;
        }
    }
    pthread_mutex_unlock(&g_tp_mu);
}

static int tp_storage_ok_snap(const tex_t *t, const pool_t *snap, uint64_t wlo, uint64_t whi) {
    if (!t || !t->serial || !t->mem || !t->pool || whi <= wlo) return 0;
    const uint64_t addr = (uint64_t)(uintptr_t)(t->mem + wlo);
    const uint64_t len = whi - wlo;
    if (rp_tex_pre_live_and_pool && !rp_tex_pre_live_and_pool(t->serial, addr, len)) return 0;
    pool_t pchk;
    if (!rp_cpu_peek(t->pool, &pchk, sizeof pchk)) return 0;
    if (pchk.magic != MAGIC('P', 'O', 'O', 'L') || pchk.mem != snap->mem || pchk.size != snap->size) return 0;
    return 1;
}

static int tp_mem_avail(uint64_t *avail_out, uint64_t *margin_out) {
    if (rp_tex_pre_mem_avail) return rp_tex_pre_mem_avail(avail_out, margin_out);
#if defined(__linux__)
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    uint64_t avail_kb = 0, total_kb = 0;
    int got_a = 0, got_t = 0;
    char line[160];
    while (fgets(line, sizeof line, f)) {
        unsigned long long kb = 0;
        if (!got_a && sscanf(line, "MemAvailable: %llu kB", &kb) == 1) { avail_kb = (uint64_t)kb; got_a = 1; }
        else if (!got_t && sscanf(line, "MemTotal: %llu kB", &kb) == 1) { total_kb = (uint64_t)kb; got_t = 1; }
        if (got_a && got_t) break;
    }
    fclose(f);
    if (!got_a) return 0;
    uint64_t margin = got_t ? ((total_kb * 1024ull) / 12ull) : TP_MEM_MARGIN_MIN;
    if (margin < TP_MEM_MARGIN_MIN) margin = TP_MEM_MARGIN_MIN;
    if (margin > TP_MEM_MARGIN_MAX) margin = TP_MEM_MARGIN_MAX;
    *avail_out = avail_kb * 1024ull;
    *margin_out = margin;
    return 1;
#else
    (void)avail_out;
    (void)margin_out;
    return 0;
#endif
}

static uint64_t tp_est_mem_bytes(const tex_t *t, uint64_t rd_bytes) {
    if (t->d.format >= 0x41 && t->d.format <= 0x50) {
        nvn_gpu_caps cp;
        nvn_gpu_caps_get(&cp);
        // Mali 等无硬件 BC 设备：BC1(ASTC 4x4) 约 2x，其余 BC(RGBA8) 约 4x；防溢出封顶
        if (cp.caps & NVN_GPU_CAP_BC1_SNAPSHOT) {
            const uint64_t mul = bc1_replay_format(t->d.format) ? 2ull : 4ull;
            return rd_bytes <= UINT64_MAX / mul ? rd_bytes * mul : rd_bytes;
        }
    }
    return rd_bytes;
}

static int tp_has_serial(uint64_t serial) {
    pthread_mutex_lock(&g_rmu);
    int has = nvn_hm_get(&g_by_serial, &serial) != NULL;
    pthread_mutex_unlock(&g_rmu);
    return has;
}

// 失败的 post-commit 预上传段回滚：标记所有在该段上传的贴图重新上传，保证零脏语义漂移
static void tp_abort_pre_sub(uint64_t sub) {
    rp_res_xfer_aborted(sub);
    pthread_mutex_lock(&g_rmu);
    for (uint32_t i = 0; i < g_by_serial.cap; i++) {
        struct rp_tex *x = nvn_hm_val_at(&g_by_serial, i);
        if (!x || x->up_sub != sub || x->gpu_written) continue;
        x->uploaded = 0;
        x->check_dirty = 1;
        x->pre = 0;
        x->bc1_upload_sub = 0;
        x->byte_upload_sub = 0;
        tex_bytes_drop(x);
        rev_uid(x->uid);
    }
    pthread_mutex_unlock(&g_rmu);
}

// 在 g_rmu 锁内原子校验存活 + 池有效 + 纯 CPU 贴图 + 无已有 GPU 别名后，走既有 tex_resolve_locked 路径预上传
static int tp_resolve_pre(const tex_t *t, const pool_t *snap, uint64_t wlo, uint64_t whi,
                          uint64_t fp, nvn_gpu_cmd pre_c, uint64_t pre_sub) {
    res_lock();
    if (!tp_storage_ok_snap(t, snap, wlo, whi) || by_serial_fast(res_tls(), t->serial)) {
        pthread_mutex_unlock(&g_rmu);
        return 0;
    }
    int sp = 0;
    if (!cpu_content(t, &sp) || sp) {
        pthread_mutex_unlock(&g_rmu);
        return 0;
    }
    alias_key ak;
    alias_key_of(&ak, t);
    struct rp_tex *retained = t->pool ? nvn_hm_get(&g_alias, &ak) : NULL;
    if (retained && gpu_content_kept(retained, t)) {
        pthread_mutex_unlock(&g_rmu);
        return 0;
    }
    g_tp_active = 1;
    g_tp_pre_cmd = pre_c;
    g_tp_pre_sub = pre_sub;
    struct rp_tex *x = tex_resolve_locked(t, pre_c, 0);
    g_tp_pre_cmd = NULL;
    g_tp_pre_sub = 0;
    g_tp_active = 0;
    int ok = 0;
    if (x && x->cpu && !x->gpu_written && x->uploaded) {
        x->pre = 1;
        x->pre_fp = fp;
        ok = 1;
    }
    pthread_mutex_unlock(&g_rmu);
    return ok;
}

// 客体线程（rp_entry.c nvn_be_tex_init 放开 g_mu 后调用）：仅当描述键在 tex_pre.tsv 内时入候选池
void rp_tex_pre_reg(const tex_t *t) {
    if (tp_mode() != 1) return;
    if (!atomic_load_explicit(&g_tp_loaded, memory_order_acquire)) tp_load();
    if (!atomic_load_explicit(&g_tp_on, memory_order_acquire) ||
        atomic_load_explicit(&g_tp_stopped, memory_order_acquire)) return;
    uint64_t wlo = 0, whi = 0;
    if (!tp_eligible(t, &wlo, &whi)) return;
    tp_kf k;
    tp_make_key(t, whi - wlo, 0, &k);
    pool_t psnap = *t->pool;
    pthread_mutex_lock(&g_tp_mu);
    if (atomic_load_explicit(&g_tp_on, memory_order_relaxed) &&
        !atomic_load_explicit(&g_tp_stopped, memory_order_relaxed) &&
        nvn_hm_get(&g_tp_keys, &k)) {
        const uint32_t lim = 4u * g_tp_nprev + 256u;
        if (tp_cand_total_locked() >= lim) {
            g_tp_rej++;
            pthread_mutex_unlock(&g_tp_mu);
            return;
        }
        tp_cand c;
        memset(&c, 0, sizeof c);
        c.t = *t;
        c.pool_snap = psnap;
        c.ser = t->serial;
        c.wlo = wlo;
        c.whi = whi;
        if (!tp_q_push(&g_tp_q_new, &c)) g_tp_rej++;
    }
    pthread_mutex_unlock(&g_tp_mu);
}

// 提交线程（rp_exec.c nvn_be_sub_commit 主段交出后调用，仍在 rp_tex_hold / rp_buf_hold 窗口内）：每帧最多一次
void rp_tex_pre_tick(void) {
    if (tp_mode() != 1) return;
    if (!atomic_load_explicit(&g_tp_loaded, memory_order_acquire)) tp_load();
    if (!atomic_load_explicit(&g_tp_on, memory_order_acquire) ||
        atomic_load_explicit(&g_tp_stopped, memory_order_acquire)) return;

    const uint64_t f = rp_frame();
    if (f == g_tp_last_frame) return;
    g_tp_last_frame = f;

    const uint64_t now = tp_now_ns();
    const uint64_t raw_dt_ns = (g_tp_last_tick_ns && now >= g_tp_last_tick_ns)
                                   ? (now - g_tp_last_tick_ns) : 0ull;
    g_tp_last_tick_ns = now;
    const uint64_t prev_pre_ns = g_tp_last_pre_ns;
    g_tp_last_pre_ns = 0;
    // 扣除上一帧自身预上传耗时，防止大贴图预传拉高 dt 误触发长帧跳过下一帧
    const uint64_t eff_dt_ns = raw_dt_ns > prev_pre_ns ? (raw_dt_ns - prev_pre_ns) : 0ull;
    const double dt = (double)eff_dt_ns / 1e6;
    const int longf = dt > 20.0 && dt > 1.4 * g_tp_ema;
    if (dt > 0.0) {
        const double cap_dt = dt < 3.0 * g_tp_ema ? dt : 3.0 * g_tp_ema;
        g_tp_ema += (cap_dt - g_tp_ema) / 16.0;
    }

    char stop_diag[320];
    stop_diag[0] = 0;
    pthread_mutex_lock(&g_tp_mu);
    const uint64_t sync_b = g_tp_sync_b;
    g_tp_sync_b = 0;
    for (; g_tp_judged < g_tp_nu && now >= g_tp_u[g_tp_judged].ns &&
           now - g_tp_u[g_tp_judged].ns > TP_AGE; g_tp_judged++) {
        tp_up *u = &g_tp_u[g_tp_judged];
        u->judged = 1;
        g_tp_jb += u->bytes;
        if (u->hit) g_tp_jh += u->bytes;
    }
    if (g_tp_jb >= TP_JUDGE && g_tp_jh * 10ull < g_tp_jb * 6ull) {
        atomic_store_explicit(&g_tp_stopped, 1, memory_order_release);
        g_tp_diag_dirty = 1;
        if (tp_diag_on()) tp_format_diag_locked(stop_diag, sizeof stop_diag, "stopped");
        pthread_mutex_unlock(&g_tp_mu);
        if (stop_diag[0]) nvn_plat_log(NVN_PLAT_LOG_INFO, "tex-pre", stop_diag);
        return;
    }

    // 锁内按热/冷多段真 FIFO 环形队列取出一批候选（不持 g_tp_mu 做 rp_cpu_peek 或 g_rmu/g_mu 查询）：
    //   1) seen==1 次帧复核队列优先（保 2 帧双指纹稳定，确认延迟压至 1 帧）；
    //   2) 新登记队列次之（进景新图不被存量未命中候选阻塞）；
    //   3) 热 FIFO 轮询环至少保留 TP_RING_RESERVE 槽（杜绝饿死），并吃满其余热配额；
    //   4) 静态僵尸冷环每帧严格上限 TP_COLD_POLL=8（既防永久遗漏，又砍 90% 无效 peek 并把热环延迟压至 <=2 帧）。
    tp_cand batch[TP_POLL];
    uint32_t nb = 0;
    const uint32_t cold_budget = g_tp_q_cold.count < TP_COLD_POLL ? g_tp_q_cold.count : TP_COLD_POLL;
    const uint32_t hot_lim = TP_POLL - cold_budget;
    const uint32_t reserve_ring = g_tp_q_ring.count ? (TP_RING_RESERVE < hot_lim ? TP_RING_RESERVE : hot_lim) : 0u;
    const uint32_t prio_lim = hot_lim - reserve_ring;
    while (nb < prio_lim && tp_q_pop(&g_tp_q_seen, &batch[nb])) nb++;
    while (nb < prio_lim && tp_q_pop(&g_tp_q_new, &batch[nb])) nb++;
    while (nb < hot_lim && tp_q_pop(&g_tp_q_ring, &batch[nb])) nb++;
    while (nb < hot_lim && tp_q_pop(&g_tp_q_seen, &batch[nb])) nb++;
    while (nb < hot_lim && tp_q_pop(&g_tp_q_new, &batch[nb])) nb++;
    uint32_t cold_popped = 0;
    while (nb < TP_POLL && cold_popped < TP_COLD_POLL && tp_q_pop(&g_tp_q_cold, &batch[nb])) {
        nb++;
        cold_popped++;
    }
    pthread_mutex_unlock(&g_tp_mu);

    uint64_t fps[TP_POLL];
    uint8_t st[TP_POLL]; // 0=drop, 1=check, 2=peek_fail
    for (uint32_t k = 0; k < nb; k++) {
        tp_cand *c = &batch[k];
        if (!tp_storage_ok_snap(&c->t, &c->pool_snap, c->wlo, c->whi) || tp_has_serial(c->ser)) {
            st[k] = 0;
            continue;
        }
        if (!tp_fp_range(c->t.mem + c->wlo, c->whi - c->wlo, &fps[k])) {
            st[k] = 2;
            continue;
        }
        st[k] = 1;
    }

    if (nb > 0) {
        pthread_mutex_lock(&g_tp_mu);
        for (uint32_t k = 0; k < nb; k++) {
            if (st[k] == 0) continue;
            tp_cand *c = &batch[k];
            int promoted = 0;
            if (st[k] == 1) {
                tp_kf key;
                tp_make_key(&c->t, c->whi - c->wlo, fps[k], &key);
                uintptr_t left = (uintptr_t)nvn_hm_get(&g_tp_want, &key);
                g_tp_polls++;
                if (!left) g_tp_miss++;
                if (left && c->seen && fps[k] == c->last) {
                    promoted = 1;
                    if (left == 1) nvn_hm_del(&g_tp_want, &key);
                    else nvn_hm_put(&g_tp_want, &key, (void *)(left - 1));
                    if (g_tp_nr == g_tp_rcap) {
                        uint32_t cp = g_tp_rcap ? g_tp_rcap * 2u : 256u;
                        tp_ready *q = realloc(g_tp_r, (size_t)cp * sizeof *q);
                        if (q) { g_tp_r = q; g_tp_rcap = cp; }
                    }
                    if (g_tp_nr < g_tp_rcap) {
                        g_tp_r[g_tp_nr++] = (tp_ready){c->t, c->pool_snap, c->wlo, c->whi, fps[k]};
                    }
                } else if (left) {
                    c->seen = 1;
                    c->last = fps[k];
                    c->miss_streak = 0;
                } else {
                    if (c->last == fps[k]) {
                        if (c->miss_streak < 0xffffu) c->miss_streak++;
                    } else {
                        c->miss_streak = 0; // 内容仍在变动（如流式解压），留热环高速复查
                    }
                    c->seen = 0;
                    c->last = fps[k];
                }
            } else {
                g_tp_polls++;
                g_tp_miss++;
                g_tp_zero++;
                if (c->miss_streak < 0xffffu) c->miss_streak++;
                c->seen = 0;
                c->last = 0;
            }
            if (!promoted) {
                tp_q *dst_q = c->seen ? &g_tp_q_seen
                                      : (c->miss_streak >= TP_COLD_MISS ? &g_tp_q_cold : &g_tp_q_ring);
                (void)tp_q_push(dst_q, c);
            }
        }
        pthread_mutex_unlock(&g_tp_mu);
    }

    if (!g_tp_nr || longf || sync_b >= TP_SYNC_MB || g_tp_done_b >= g_tp_cap) return;

    uint64_t avail = 0, margin = 0;
    const int lim = tp_mem_avail(&avail, &margin);
    const uint64_t t0 = tp_now_ns();
    uint64_t uploaded_b = 0;
    uint32_t i = 0, made = 0;
    uint32_t nu0 = 0;
    nvn_gpu_cmd pre_c = NULL;
    uint64_t pre_sub = 0;
    pthread_mutex_lock(&g_tp_mu);
    nu0 = g_tp_nu;
    pthread_mutex_unlock(&g_tp_mu);

    const uint64_t budget_ns = (g_tp_nr >= TP_SURGE_READY) ? TP_SURGE_MS_NS : TP_MS_NS;
    for (; i < g_tp_nr && uploaded_b < TP_MB && (tp_now_ns() - t0) < budget_ns && g_tp_done_b < g_tp_cap; ) {
        tp_ready *r = &g_tp_r[i];
        const uint64_t rd = r->whi - r->wlo;
        if (!tp_storage_ok_snap(&r->t, &r->pool_snap, r->wlo, r->whi) || tp_has_serial(r->t.serial) ||
            rp_buf_gpu_pending((uint64_t)(uintptr_t)(r->t.mem + r->wlo), rd)) {
            i++;
            continue;
        }
        const uint64_t need = tp_est_mem_bytes(&r->t, rd);
        if (lim && avail < need + margin) {
            g_tp_mem_held = 1;
            pthread_mutex_lock(&g_tp_mu);
            g_tp_mem_held_frames++;
            g_tp_diag_dirty = 1;
            pthread_mutex_unlock(&g_tp_mu);
            break; // 保留 r 及后续项在就绪列，不计错判
        }
        if (lim && g_tp_mem_held) g_tp_mem_held = 0;
        if (!pre_c) {
            if (!rp_post_sub_begin || !(pre_c = rp_post_sub_begin("nvn tex preupload", &pre_sub))) break;
        }
        const int ok = tp_resolve_pre(&r->t, &r->pool_snap, r->wlo, r->whi, r->fp, pre_c, pre_sub);
        i++;
        if (!ok) continue;
        avail = avail > need ? avail - need : 0;
        uploaded_b += rd;
        g_tp_done_b += rd;
        made++;
        pthread_mutex_lock(&g_tp_mu);
        if (g_tp_nu == g_tp_ucap) {
            uint32_t cp = g_tp_ucap ? g_tp_ucap * 2u : 512u;
            tp_up *q = realloc(g_tp_u, (size_t)cp * sizeof *q);
            if (q) { g_tp_u = q; g_tp_ucap = cp; }
        }
        if (g_tp_nu < g_tp_ucap) {
            g_tp_u[g_tp_nu] = (tp_up){r->t.serial, now, rd, 0, 0};
            nvn_hm_put(&g_tp_uix, &r->t.serial, (void *)(uintptr_t)(g_tp_nu + 1));
            g_tp_nu++;
        }
        g_tp_pre_n++;
        g_tp_pre_b += rd;
        g_tp_diag_dirty = 1;
        pthread_mutex_unlock(&g_tp_mu);
    }

    if (i > 0) {
        memmove(g_tp_r, g_tp_r + i, (size_t)(g_tp_nr - i) * sizeof *g_tp_r);
        g_tp_nr -= i;
    }
    if (pre_c) {
        if (made > 0) {
            if (!rp_post_sub_commit || !rp_post_sub_commit(pre_c)) {
                tp_abort_pre_sub(pre_sub);
                pthread_mutex_lock(&g_tp_mu);
                for (uint32_t k = nu0; k < g_tp_nu; k++) nvn_hm_del(&g_tp_uix, &g_tp_u[k].ser);
                g_tp_nu = nu0;
                g_tp_pre_n -= made;
                g_tp_pre_b -= uploaded_b;
                pthread_mutex_unlock(&g_tp_mu);
                g_tp_done_b -= uploaded_b;
            }
        } else if (rp_post_sub_abort) {
            rp_post_sub_abort(pre_c);
        }
    }
    const uint64_t elapsed = tp_now_ns() - t0;
    g_tp_last_pre_ns = elapsed;
    pthread_mutex_lock(&g_tp_mu);
    g_tp_pre_ns += elapsed;
    pthread_mutex_unlock(&g_tp_mu);
}

// 呈现线程每帧末尾（rp_present.c present_impl_）：汇总大帧需求，按 2s 防抖即时原子写盘，并在 diag=1 时周期打一行摘要
void rp_tex_pre_frame_end(void) {
    if (tp_mode() == 0) return;
    if (!atomic_load_explicit(&g_tp_loaded, memory_order_acquire)) tp_load();

    const uint64_t now = tp_now_ns();
    char *save_buf = NULL;
    size_t save_len = 0;
    uint32_t save_total = 0;
    char diag_line[320];
    diag_line[0] = 0;

    pthread_mutex_lock(&g_tp_mu);
    tp_commit_frame_locked();
    if (g_tp_dirty && (!g_tp_last_save_ns || (now >= g_tp_last_save_ns && now - g_tp_last_save_ns >= TP_SAVE_DEBOUNCE_NS))) {
        save_buf = tp_format_tsv_locked(&save_len, &save_total);
        if (save_buf) {
            g_tp_dirty = 0;
            g_tp_last_save_ns = now;
        }
    }
    g_tp_diag_frames++;
    if (tp_diag_on() && g_tp_diag_dirty &&
        (!g_tp_last_diag_ns || (now >= g_tp_last_diag_ns && now - g_tp_last_diag_ns >= TP_DIAG_INTERVAL_NS) ||
         g_tp_diag_frames >= TP_DIAG_FRAMES || atomic_load_explicit(&g_tp_stopped, memory_order_relaxed))) {
        tp_format_diag_locked(diag_line, sizeof diag_line, "periodic");
        g_tp_diag_dirty = 0;
        g_tp_last_diag_ns = now;
        g_tp_diag_frames = 0;
    }
    pthread_mutex_unlock(&g_tp_mu);

    if (save_buf) {
        if (tp_write_tsv_atomic(save_buf, save_len)) {
            pthread_mutex_lock(&g_tp_mu);
            g_tp_save_count++;
            g_tp_saved_entries = save_total;
            pthread_mutex_unlock(&g_tp_mu);
        }
        free(save_buf);
    }
    if (diag_line[0]) nvn_plat_log(NVN_PLAT_LOG_INFO, "tex-pre", diag_line);
}

// 退局兜底落盘 + diag=1 汇总（nvk_session.c retained-stop 与 rp_res_reset 均调）
void rp_tex_pre_stop_flush(void) {
    if (tp_mode() == 0) return;
    if (!atomic_load_explicit(&g_tp_loaded, memory_order_acquire)) tp_load();

    char *save_buf = NULL;
    size_t save_len = 0;
    uint32_t save_total = 0;
    pthread_mutex_lock(&g_tp_mu);
    tp_commit_frame_locked();
    if (g_tp_dirty) {
        save_buf = tp_format_tsv_locked(&save_len, &save_total);
        if (save_buf) g_tp_dirty = 0;
    }
    pthread_mutex_unlock(&g_tp_mu);

    if (save_buf) {
        if (tp_write_tsv_atomic(save_buf, save_len)) {
            pthread_mutex_lock(&g_tp_mu);
            g_tp_save_count++;
            g_tp_saved_entries = save_total;
            pthread_mutex_unlock(&g_tp_mu);
        }
        free(save_buf);
    }

    char diag_line[320];
    diag_line[0] = 0;
    pthread_mutex_lock(&g_tp_mu);
    if (tp_diag_on() && !g_tp_stop_logged &&
        (g_tp_nprev || g_tp_rec_frames || g_tp_pre_n || g_tp_hit_n || g_tp_polls || g_tp_save_count)) {
        tp_format_diag_locked(diag_line, sizeof diag_line, "summary");
        g_tp_stop_logged = 1;
    }
    pthread_mutex_unlock(&g_tp_mu);
    if (diag_line[0]) nvn_plat_log(NVN_PLAT_LOG_INFO, "tex-pre-summary", diag_line);
}

static void tp_reset(void) {
    pthread_mutex_lock(&g_tp_io_mu);
    pthread_mutex_lock(&g_tp_mu);
    nvn_hm_clear(&g_tp_want, NULL); free(g_tp_want.slots); nvn_hm_init(&g_tp_want, sizeof(tp_kf));
    nvn_hm_clear(&g_tp_keys, NULL); free(g_tp_keys.slots); nvn_hm_init(&g_tp_keys, sizeof(tp_kf));
    nvn_hm_clear(&g_tp_uix, NULL);  free(g_tp_uix.slots);  nvn_hm_init(&g_tp_uix, 8);
    free(g_tp_prev); g_tp_prev = NULL; g_tp_nprev = 0;
    tp_q_free(&g_tp_q_seen);
    tp_q_free(&g_tp_q_new);
    tp_q_free(&g_tp_q_ring);
    tp_q_free(&g_tp_q_cold);
    free(g_tp_r);    g_tp_r = NULL;    g_tp_nr = g_tp_rcap = 0;
    free(g_tp_u);    g_tp_u = NULL;    g_tp_nu = g_tp_ucap = g_tp_judged = 0;
    free(g_tp_fr);   g_tp_fr = NULL;   g_tp_nfr = g_tp_frcap = 0;
    free(g_tp_run);  g_tp_run = NULL;  g_tp_nrun = g_tp_runcap = 0;
    g_tp_cap = g_tp_done_b = g_tp_jb = g_tp_jh = 0;
    g_tp_fr_b = g_tp_fr_ns = g_tp_sync_b = 0;
    g_tp_last_frame = UINT64_MAX;
    g_tp_last_tick_ns = 0;
    g_tp_last_pre_ns = 0;
    g_tp_ema = 33.3;
    g_tp_dirty = g_tp_mem_held = g_tp_diag_dirty = g_tp_stop_logged = 0;
    g_tp_last_save_ns = g_tp_last_diag_ns = 0;
    g_tp_diag_frames = 0;
    g_tp_rej = g_tp_polls = g_tp_miss = g_tp_zero = 0;
    g_tp_pre_n = g_tp_pre_b = g_tp_pre_ns = 0;
    g_tp_hit_n = g_tp_hit_b = 0;
    g_tp_mem_held_frames = g_tp_rec_frames = g_tp_save_count = g_tp_saved_entries = 0;
    atomic_store_explicit(&g_tp_loaded, 0, memory_order_release);
    atomic_store_explicit(&g_tp_on, 0, memory_order_release);
    atomic_store_explicit(&g_tp_stopped, 0, memory_order_release);
    atomic_store_explicit(&g_tp_mode, -1, memory_order_release);
    atomic_store_explicit(&g_tp_diag, -1, memory_order_release);
    pthread_mutex_unlock(&g_tp_mu);
    pthread_mutex_unlock(&g_tp_io_mu);
}

void rp_tex_pre_get_stats(struct rp_tex_pre_stats *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_tp_mu);
    out->mode = atomic_load_explicit(&g_tp_mode, memory_order_relaxed);
    out->on = atomic_load_explicit(&g_tp_on, memory_order_relaxed);
    out->stopped = atomic_load_explicit(&g_tp_stopped, memory_order_relaxed);
    out->loaded = g_tp_nprev;
    out->candidates = tp_cand_total_locked();
    out->cold_candidates = g_tp_q_cold.count;
    out->ready = g_tp_nr;
    out->cap_bytes = g_tp_cap;
    out->done_bytes = g_tp_done_b;
    out->polls = g_tp_polls;
    out->miss = g_tp_miss;
    out->pre_n = g_tp_pre_n;
    out->pre_bytes = g_tp_pre_b;
    out->pre_ns = g_tp_pre_ns;
    out->hit_n = g_tp_hit_n;
    out->hit_bytes = g_tp_hit_b;
    out->mem_held_frames = g_tp_mem_held_frames;
    out->rec_frames = g_tp_rec_frames;
    out->save_count = g_tp_save_count;
    out->saved_entries = g_tp_saved_entries;
    pthread_mutex_unlock(&g_tp_mu);
}
