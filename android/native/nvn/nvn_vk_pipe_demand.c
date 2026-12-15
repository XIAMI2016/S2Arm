// 首用管线后台构建（安卓新回放层）。合同见 nvn_vk_pipe_demand.h。
#include "nvn_vk_pipe_demand.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "nvn_pipe_pend.h"
#include "nvn_plat.h"     // nvn_plat_flag / nvn_plat_log（debug.s2a.*）
#include "rp_shader.h"    // rp_shader_prog_borrow/return / struct rp_prog
// 弱链接[pipedemand]：s2a_fu_rt_reset（nvn_first_use.c 提供；android/tools/nvn_vk_pipe_demand_test.sh 不链它）
// 弱链接[pipedemand,replay]：nvn_vk_pipe_try_cached（backend_vulkan.c 提供；android/tools/nvn_vk_pipe_demand_test.sh 与 nvk_pipe_async_draw_test.sh 可不链后端）
void s2a_fu_rt_reset(void) __attribute__((weak));   // 首用 fresh/seen 历史清表（nvn_first_use.c；弱引用，宿主缺实现就跳过）
int nvn_vk_pipe_try_cached(const nvn_gpu_pipe_desc *d, const uint8_t identity[32], nvn_gpu_pipe *out) __attribute__((weak));

#define DEM_MAX NVK_PP_MAX
#define DEM_STAGES 5
#define NVK_DEMAND_MAX_WORKERS 4

enum { DEM_Q_NONE = 0, DEM_Q_NORMAL = 1, DEM_Q_URGENT = 2, DEM_Q_BUILDING = 3 };

// 待定键：管线描述（阶段着色器句柄置空）＋ 程序内容身份。必须带身份，见头文件「关键」。
struct dem_key {
    nvn_gpu_pipe_desc desc;
    uint8_t ident[32], variant_sha[32];
};
struct dem_job {
    int used;
    uint8_t qstate;           // DEM_Q_*（g_q_mu 下读写）
    nvn_gpu_pipe_desc desc;   // st[].sh 置空；后台/接管线程用借到的程序填
    uint8_t ident[32];
    uint8_t stagemask, cold;
    uint8_t variant_sha[32];
    uint64_t gen;             // 入队时的会话代号：停局后迟到的结果按它丢弃
};
struct dem_worker {
    pthread_t th;
    _Atomic int active;       // 1 = 已创建、尚未 pthread_join
    _Atomic int done;         // 1 = 线程主体即将返回
    uint64_t gen;
};

static nvk_pp g_pp;
static _Atomic int g_pp_init;
static _Atomic int g_running, g_accepting, g_stop;
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
static _Atomic int g_workers;
static _Atomic int g_test_on = -1;
static _Atomic int g_test_workers;
#endif
static struct dem_worker g_w[NVK_DEMAND_MAX_WORKERS];
static pthread_mutex_t g_q_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_q_cv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_life_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_stop_mu = PTHREAD_MUTEX_INITIALIZER;
static int q[DEM_MAX], qh, qn;
static int uq[DEM_MAX], uqh, uqn;
// 首遇在编（s2a_warm_progress 的 pending_first）：已入队（uqn + qn）＋ 正在建的条数。入队 +1、建完 −1、
//   停局丢弃队列时减去丢掉的条数；改队列长度的地方都在 g_q_mu 下同步改它，读的一侧只读这个原子量（任何线程、不取锁）
static _Atomic long g_pend;
static _Atomic uint64_t g_urgent_ups;
static struct dem_job g_jobs[DEM_MAX];
static struct nvn_pipe_demand_stats g_st;   // 原子累加
static _Atomic uint64_t g_start_lock_denials;
// 停局走了哪条路（只计数，供宿主测试按事件判，不按墙钟）：
//   busy = 另一个 stop 正持着生命周期锁，本次只关入口、不再排第二次有界等待；timeout = 有界等待到点、仍有 worker 没退，保留归属
static _Atomic uint64_t g_stop_busy_returns, g_stop_timeouts;
// 会话代号：每次 start / stop 加一。迟到的结果不会发布进下一局的待定表。
static _Atomic uint64_t g_gen;
static _Atomic int g_fu_reflection;
int nvk_fu_reflect_on(void) { return atomic_load_explicit(&g_fu_reflection, memory_order_relaxed); }
static int dem_gen_live(uint64_t gen) { return atomic_load_explicit(&g_gen, memory_order_acquire) == gen; }
static void dem_publish(uint64_t gen, int h, void *obj, int code, const char *why) {
    pthread_mutex_lock(&g_life_mu);   // start 在这把锁下换代 + reset：判代号与发布之间不会插进换代
    if (atomic_load_explicit(&g_accepting, memory_order_acquire) && dem_gen_live(gen)) {
        nvk_pp_publish(&g_pp, h, obj, code, why);
        __atomic_fetch_add(&g_st.published, 1, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&g_life_mu);
}

static int dem_eq(const void *a, const void *b) { return memcmp(a, b, sizeof(struct dem_key)) == 0; }

int nvn_vk_pipe_demand_on(void) {
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
    int test_on = atomic_load_explicit(&g_test_on, memory_order_acquire);
    if (test_on >= 0) return test_on;
#endif
    static int v = -1;
    if (v < 0) v = nvn_plat_flag("nvk_pipe_async", 1) ? 1 : 0;   // 缺省开（同 iOS）：首遇管线后台建、有界等待，玩家不因同步建管线卡帧
    return v;
}
uint32_t nvk_fu_item_ms(void)   { static int v = -2; if (v == -2) v = nvn_plat_flag("fu_item_ms", 2000); return v > 0 ? (uint32_t)v : 0; }
uint32_t nvk_fu_frame_ms(void)  { static int v = -2; if (v == -2) v = nvn_plat_flag("fu_frame_ms", 100); return v > 0 ? (uint32_t)v : 0; }
uint32_t nvk_fu_unsafe_ms(void) { static int v = -2; if (v == -2) v = nvn_plat_flag("fu_unsafe_ms", 10000); return v > 0 ? (uint32_t)v : 0; }

static int dem_want_workers(void) {
    int n = 0;
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
    n = atomic_load_explicit(&g_test_workers, memory_order_acquire);
#endif
    if (n <= 0) n = nvn_plat_flag("nvk_pipe_workers", 1);
    return n < 1 ? 1 : (n > NVK_DEMAND_MAX_WORKERS ? NVK_DEMAND_MAX_WORKERS : n);
}

static void dem_key(const nvn_gpu_pipe_desc *d, const uint8_t ident[32], struct dem_key *k) {
    memset(k, 0, sizeof *k);
    k->desc = *d;
    for (int st = 0; st < DEM_STAGES; st++) k->desc.st[st].sh = NULL;
    memcpy(k->ident, ident, 32);
}

static void q_push_locked(int *ring, int *head, int *len, int h) {
    ring[(*head + *len) % DEM_MAX] = h;
    (*len)++;
}

static int q_pop_locked(int *ring, int *head, int *len) {
    int h = ring[*head];
    *head = (*head + 1) % DEM_MAX;
    (*len)--;
    return h;
}

static int q_remove_locked(int *ring, int *head, int *len, int target_h) {
    for (int i = 0; i < *len; i++) {
        int idx = (*head + i) % DEM_MAX;
        if (ring[idx] != target_h) continue;
        for (int k = i; k + 1 < *len; k++) {
            ring[(*head + k) % DEM_MAX] = ring[(*head + k + 1) % DEM_MAX];
        }
        (*len)--;
        return 1;
    }
    return 0;
}

static void dem_copy_why(char *dst, size_t cap, const char *src) {
    if (!dst || !cap) return;
    if (src) {
        strncpy(dst, src, cap - 1);
        dst[cap - 1] = 0;
    } else {
        dst[0] = 0;
    }
}

// 返回：0 = 建好并发布；1 = 会话代号过期未建；2 = 构建失败并发布 FAILED。
static int dem_build_job(const struct dem_job *j, int h, nvn_gpu_pipe *out, char *why, size_t why_cap) {
    if (out) *out = NULL;
    if (why && why_cap) why[0] = 0;
    if (!dem_gen_live(j->gen)) return 1;   // 上一局的活：不建、不发布
    const struct rp_prog *prog = NULL;
    int br = rp_shader_prog_borrow(j->ident, &prog);
    if (br == 0) {
        const char *msg = "程序还没发布（借用失败；下一笔现场建）";
        __atomic_fetch_add(&g_st.failed, 1, __ATOMIC_RELAXED);
        dem_publish(j->gen, h, NULL, NVN_GPU_E_COMPILE, msg);
        dem_copy_why(why, why_cap, msg);
        return 2;
    }
    if (br < 0 || !prog) {
        const char *msg = "程序借用不可用（停局 / 借用表满）";
        __atomic_fetch_add(&g_st.failed, 1, __ATOMIC_RELAXED);
        dem_publish(j->gen, h, NULL, NVN_GPU_E_STOPPED, msg);
        dem_copy_why(why, why_cap, msg);
        return 2;
    }
    if (j->cold && (!prog->cold || memcmp(prog->cold->variant_sha, j->variant_sha, sizeof j->variant_sha))) {
        const char *msg = "cold fragment identity changed";
        rp_shader_prog_return(j->ident);
        __atomic_fetch_add(&g_st.failed, 1, __ATOMIC_RELAXED);
        dem_publish(j->gen, h, NULL, NVN_GPU_E_COMPILE, msg);
        dem_copy_why(why, why_cap, msg);
        return 2;
    }
    nvn_gpu_pipe_desc pd = j->desc;
    for (int st = 0; st < DEM_STAGES; st++) pd.st[st].sh = (j->stagemask >> st & 1u) ? prog->sh[st] : NULL;
    if (j->cold) pd.st[NVN_GPU_SH_FS].sh = prog->cold->fragment;
    nvn_gpu_pipe pipe = NULL;
    nvn_gpu_err err = {0};
    nvn_gpu_rc r = nvn_gpu_pipe_get(&pd, NVN_GPU_PIPE_SYNC, &pipe, &err);
    rp_shader_prog_return(j->ident);
    if (nvn_gpu_ok(r) && pipe) {
        __atomic_fetch_add(&g_st.built, 1, __ATOMIC_RELAXED);
        dem_publish(j->gen, h, pipe, 0, NULL);
        if (out) *out = pipe;
        return 0;
    }
    const char *msg = err.why[0] ? err.why : "后台建管线失败";
    __atomic_fetch_add(&g_st.failed, 1, __ATOMIC_RELAXED);
    dem_publish(j->gen, h, NULL, r.code ? r.code : NVN_GPU_E_COMPILE, msg);
    dem_copy_why(why, why_cap, msg);
    return 2;
}

static void *dem_main(void *arg) {
    struct dem_worker *w = (struct dem_worker *)arg;
    nvk_pipe_demand_worker_enter();
    const uint64_t mine = w->gen;
    for (;;) {
        pthread_mutex_lock(&g_q_mu);
        while (uqn == 0 && qn == 0 && !atomic_load_explicit(&g_stop, memory_order_acquire) && dem_gen_live(mine))
            pthread_cond_wait(&g_q_cv, &g_q_mu);
        if (!dem_gen_live(mine) || (atomic_load_explicit(&g_stop, memory_order_acquire) && uqn == 0 && qn == 0)) {
            pthread_mutex_unlock(&g_q_mu);
            break;
        }
        int h = (uqn > 0) ? q_pop_locked(uq, &uqh, &uqn) : q_pop_locked(q, &qh, &qn);
        struct dem_job j = g_jobs[h];
        g_jobs[h].used = 0;
        g_jobs[h].qstate = DEM_Q_BUILDING;
        pthread_mutex_unlock(&g_q_mu);
        (void)dem_build_job(&j, h, NULL, NULL, 0);
        atomic_fetch_sub_explicit(&g_pend, 1, memory_order_relaxed);
    }
    atomic_store_explicit(&w->done, 1, memory_order_release);
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
    atomic_fetch_sub_explicit(&g_workers, 1, memory_order_release);
#endif
    return NULL;
}

static int dem_all_workers_done(void) {
    for (int i = 0; i < NVK_DEMAND_MAX_WORKERS; i++) {
        if (atomic_load_explicit(&g_w[i].active, memory_order_acquire) &&
            !atomic_load_explicit(&g_w[i].done, memory_order_acquire)) {
            return 0;
        }
    }
    return 1;
}

static void dem_reap_locked(void) {
    int any_active = 0;
    for (int i = 0; i < NVK_DEMAND_MAX_WORKERS; i++) {
        if (!atomic_load_explicit(&g_w[i].active, memory_order_acquire)) continue;
        if (atomic_load_explicit(&g_w[i].done, memory_order_acquire)) {
            if (pthread_join(g_w[i].th, NULL) == 0) {
                atomic_store_explicit(&g_w[i].active, 0, memory_order_release);
                atomic_store_explicit(&g_w[i].done, 0, memory_order_release);
                continue;
            }
        }
        any_active = 1;
    }
    if (!any_active) atomic_store_explicit(&g_running, 0, memory_order_release);
}

void nvn_vk_pipe_demand_start(void) {
    if (!nvn_vk_pipe_demand_on()) return;
    int lock_rc = pthread_mutex_trylock(&g_stop_mu);
    if (lock_rc != 0) {
        uint64_t denials = atomic_fetch_add_explicit(&g_start_lock_denials, 1, memory_order_relaxed) + 1;
        char msg[160];
        snprintf(msg, sizeof msg, "nvn_vk_pipe_demand_start skipped: g_stop_mu trylock failed rc=%d denials=%llu",
                 lock_rc, (unsigned long long)denials);
        nvn_plat_log(NVN_PLAT_LOG_WARN, "pipe-demand", msg);
        return;
    }
    pthread_mutex_lock(&g_life_mu);
    dem_reap_locked();
    if (atomic_load_explicit(&g_running, memory_order_acquire)) {
        pthread_mutex_unlock(&g_life_mu);
        pthread_mutex_unlock(&g_stop_mu);
        return;
    }
    const uint64_t gen = atomic_fetch_add_explicit(&g_gen, 1, memory_order_acq_rel) + 1;
    if (!atomic_load_explicit(&g_pp_init, memory_order_acquire)) { nvk_pp_init(&g_pp, sizeof(struct dem_key)); atomic_store_explicit(&g_pp_init, 1, memory_order_release); }
    else nvk_pp_reset(&g_pp);
    if (s2a_fu_rt_reset) s2a_fu_rt_reset();   // 跨会话：清 fresh/seen 历史，别依赖帧号单调
    memset(&g_st, 0, sizeof g_st);
    atomic_store_explicit(&g_urgent_ups, 0, memory_order_relaxed);
    pthread_mutex_lock(&g_q_mu);
    atomic_fetch_sub_explicit(&g_pend, (long)(uqn + qn), memory_order_relaxed);
    uqh = uqn = qh = qn = 0;
    memset(g_jobs, 0, sizeof g_jobs);
    pthread_mutex_unlock(&g_q_mu);
    atomic_store_explicit(&g_stop, 0, memory_order_release);
    atomic_store_explicit(&g_accepting, 0, memory_order_release);
    atomic_store_explicit(&g_fu_reflection, nvn_plat_flag("nvk_fu_reflect_safe", 1) == 1, memory_order_relaxed);

    const int want = dem_want_workers();
    int started = 0;
    for (int i = 0; i < want; i++) {
        g_w[i].gen = gen;
        atomic_store_explicit(&g_w[i].done, 0, memory_order_release);
        atomic_store_explicit(&g_w[i].active, 1, memory_order_release);
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
        atomic_fetch_add_explicit(&g_workers, 1, memory_order_release);
#endif
        if (pthread_create(&g_w[i].th, NULL, dem_main, &g_w[i]) != 0) {
            atomic_store_explicit(&g_w[i].active, 0, memory_order_release);
#if defined(S2A_NVN_PIPE_DEMAND_TEST)
            atomic_fetch_sub_explicit(&g_workers, 1, memory_order_release);
#endif
            break;
        }
        started++;
    }
    if (started == 0) {
        atomic_store_explicit(&g_stop, 1, memory_order_release);
        pthread_mutex_unlock(&g_life_mu);
        pthread_mutex_unlock(&g_stop_mu);
        return;
    }
    atomic_store_explicit(&g_running, 1, memory_order_release);
    atomic_store_explicit(&g_accepting, 1, memory_order_release);
    pthread_mutex_unlock(&g_life_mu);
    pthread_mutex_unlock(&g_stop_mu);
}

void nvn_vk_pipe_demand_stop(void) {
    int owns_wait = pthread_mutex_trylock(&g_stop_mu) == 0;
    pthread_mutex_lock(&g_life_mu);
    atomic_store_explicit(&g_accepting, 0, memory_order_release);
    atomic_store_explicit(&g_stop, 1, memory_order_release);
    atomic_fetch_add_explicit(&g_gen, 1, memory_order_acq_rel);
    pthread_mutex_lock(&g_q_mu);
    for (int i = 0; i < uqn; i++) {
        int h = uq[(uqh + i) % DEM_MAX];
        g_jobs[h].used = 0;
        g_jobs[h].qstate = DEM_Q_NONE;
    }
    for (int i = 0; i < qn; i++) {
        int h = q[(qh + i) % DEM_MAX];
        g_jobs[h].used = 0;
        g_jobs[h].qstate = DEM_Q_NONE;
    }
    atomic_fetch_sub_explicit(&g_pend, (long)(uqn + qn), memory_order_relaxed);
    uqn = qn = 0;   // 丢弃未开工的队列：只等当前在途的建完（有界）
    pthread_cond_broadcast(&g_q_cv);
    pthread_mutex_unlock(&g_q_mu);
    int running = atomic_load_explicit(&g_running, memory_order_acquire);
    pthread_mutex_unlock(&g_life_mu);
    if (!owns_wait) { atomic_fetch_add_explicit(&g_stop_busy_returns, 1, memory_order_relaxed); return; }
    if (!running) { pthread_mutex_unlock(&g_stop_mu); return; }
    // 有界等待：超时后已退出的 worker 先回收，滞留 worker 保持 joinable，直到退出后再回收。
    int done = 0;
    for (int i = 0; i < 500; i++) {
        if (dem_all_workers_done()) { done = 1; break; }
        struct timespec ts = {0, 1000000L}; nanosleep(&ts, NULL);
    }
    pthread_mutex_lock(&g_life_mu);
    dem_reap_locked();
    int still_running = atomic_load_explicit(&g_running, memory_order_acquire);
    pthread_mutex_unlock(&g_life_mu);
    if (!done && still_running) atomic_fetch_add_explicit(&g_stop_timeouts, 1, memory_order_relaxed);
    pthread_mutex_unlock(&g_stop_mu);
}

int nvn_vk_pipe_demand_quiescent(void) {
    if (pthread_mutex_trylock(&g_stop_mu) != 0) return 0;
    if (pthread_mutex_trylock(&g_life_mu) != 0) {
        pthread_mutex_unlock(&g_stop_mu);
        return 0;
    }
    dem_reap_locked();
    int idle = !atomic_load_explicit(&g_running, memory_order_acquire);
    pthread_mutex_unlock(&g_life_mu);
    pthread_mutex_unlock(&g_stop_mu);
    return idle;
}

#if defined(S2A_NVN_PIPE_DEMAND_TEST)
int nvn_vk_pipe_demand_worker_count(void) {
    return atomic_load_explicit(&g_workers, memory_order_acquire);
}

uint64_t nvn_vk_pipe_demand_test_start_lock_denials(void) {
    return atomic_load_explicit(&g_start_lock_denials, memory_order_acquire);
}

uint64_t nvn_vk_pipe_demand_test_stop_busy_returns(void) {
    return atomic_load_explicit(&g_stop_busy_returns, memory_order_acquire);
}

uint64_t nvn_vk_pipe_demand_test_stop_timeouts(void) {
    return atomic_load_explicit(&g_stop_timeouts, memory_order_acquire);
}

void nvn_vk_pipe_demand_test_set_on(int on) {
    atomic_store_explicit(&g_test_on, on ? 1 : 0, memory_order_release);
}

void nvn_vk_pipe_demand_test_set_workers(int n) {
    atomic_store_explicit(&g_test_workers, n, memory_order_release);
}

int nvn_vk_pipe_demand_test_lifecycle_busy(void) {
    if (pthread_mutex_trylock(&g_stop_mu) != 0) return 1;
    pthread_mutex_unlock(&g_stop_mu);
    return 0;
}

int nvn_vk_pipe_demand_test_lock_lifecycle(void) {
    return pthread_mutex_lock(&g_stop_mu);
}

void nvn_vk_pipe_demand_test_unlock_lifecycle(void) {
    pthread_mutex_unlock(&g_stop_mu);
}
#endif

static int dem_kick(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32],
                    const uint8_t *variant_sha, nvn_gpu_pipe *cached, int urgent, int *fresh) {
    if (cached) *cached = NULL;
    if (fresh) *fresh = 0;
    if (!d || !prog_identity) return NVK_DEMAND_NONE;
    if (nvn_gpu_pipe_lookup(d, cached)) return NVK_DEMAND_READY;
    if (!nvn_vk_pipe_demand_on()) return NVK_DEMAND_NONE;
    pthread_mutex_lock(&g_life_mu);
    if (!atomic_load_explicit(&g_accepting, memory_order_acquire) ||
        !atomic_load_explicit(&g_running, memory_order_acquire)) {
        pthread_mutex_unlock(&g_life_mu);
        return NVK_DEMAND_NONE;
    }

    // 只产生 VS/FS/GS：带 TCS/TES 的描述本层不建，回退 SYNC（不静默截阶段）。
    uint8_t mask = 0;
    for (int st = 0; st < DEM_STAGES; st++) if (d->st[st].sh) mask |= (uint8_t)(1u << st);
    if (mask & ~0x7u) { pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_NONE; }

    struct dem_key key; dem_key(d, prog_identity, &key);
    if (variant_sha) memcpy(key.variant_sha, variant_sha, sizeof key.variant_sha);
    int h = -1;
    int r = nvk_pp_enter(&g_pp, &key, dem_eq, &h);
    if (r == NVK_PP_ENTER_FOLLOW) {
        void *obj = NULL; int code = 0; char why[NVK_PP_WHY];
        int st = nvk_pp_state(&g_pp, &key, dem_eq, &obj, &code, why, sizeof why);
        if (st == NVK_PP_READY) { if (cached) *cached = (nvn_gpu_pipe)obj; pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_READY; }
        if (st == NVK_PP_FAILED) { pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_FAILED; }
        if (st == NVK_PP_COMPILING) {
            if (urgent && !variant_sha && h >= 0 && h < DEM_MAX) {
                pthread_mutex_lock(&g_q_mu);
                if (g_jobs[h].used && !g_jobs[h].cold && g_jobs[h].qstate == DEM_Q_NORMAL && uqn < DEM_MAX) {
                    if (q_remove_locked(q, &qh, &qn, h)) {
                        q_push_locked(uq, &uqh, &uqn, h);
                        g_jobs[h].qstate = DEM_Q_URGENT;
                        atomic_fetch_add_explicit(&g_urgent_ups, 1, memory_order_relaxed);
                        pthread_cond_signal(&g_q_cv);
                    }
                }
                pthread_mutex_unlock(&g_q_mu);
            }
            __atomic_fetch_add(&g_st.dedup, 1, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_life_mu);
            return NVK_DEMAND_PENDING;
        }
        pthread_mutex_unlock(&g_life_mu);
        return NVK_DEMAND_NONE;
    }
    if (r != NVK_PP_ENTER_BUILDER) { __atomic_fetch_add(&g_st.full, 1, __ATOMIC_RELAXED); pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_NONE; }

    struct dem_job *j = &g_jobs[h];
    if (j->used) { nvk_pp_abandon(&g_pp, h); pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_NONE; }
    const uint64_t gen = atomic_load_explicit(&g_gen, memory_order_acquire);

    // 仅本配方首次成为 BUILDER 时在 g_life_mu 锁外探测驱动 VkPipelineCache；
    // 已在途的后续重复 kick 在上面 FOLLOW 分支直接计 dedup 返回 PENDING，绝不重复探测。
    if (!variant_sha && nvn_vk_pipe_try_cached) {
        pthread_mutex_unlock(&g_life_mu);
        nvn_gpu_pipe hit = NULL;
        int cached_ok = nvn_vk_pipe_try_cached(d, prog_identity, &hit);
        pthread_mutex_lock(&g_life_mu);
        const int live = atomic_load_explicit(&g_accepting, memory_order_acquire) &&
                         atomic_load_explicit(&g_running, memory_order_acquire) &&
                         dem_gen_live(gen);
        if (cached_ok && hit) {
            if (live) {
                nvk_pp_publish(&g_pp, h, hit, 0, NULL);
                __atomic_fetch_add(&g_st.published, 1, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_st.cache_hits, 1, __ATOMIC_RELAXED);
                if (cached) *cached = hit;
                pthread_mutex_unlock(&g_life_mu);
                return NVK_DEMAND_READY;
            }
            pthread_mutex_unlock(&g_life_mu);
            return NVK_DEMAND_NONE;
        }
        if (!live) {
            pthread_mutex_unlock(&g_life_mu);
            return NVK_DEMAND_NONE;
        }
        j = &g_jobs[h];
        if (j->used) { nvk_pp_abandon(&g_pp, h); pthread_mutex_unlock(&g_life_mu); return NVK_DEMAND_NONE; }
    }

    pthread_mutex_lock(&g_q_mu);
    const int use_urgent = urgent && !variant_sha;
    if ((use_urgent && uqn == DEM_MAX) || (!use_urgent && (qn == DEM_MAX || (variant_sha && qn >= 8)))) {
        pthread_mutex_unlock(&g_q_mu);
        nvk_pp_abandon(&g_pp, h);
        __atomic_fetch_add(&g_st.full, 1, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&g_life_mu);
        return NVK_DEMAND_NONE;
    }
    j->used = 1;
    j->desc = *d;
    for (int st = 0; st < DEM_STAGES; st++) j->desc.st[st].sh = NULL;
    memcpy(j->ident, prog_identity, 32);
    j->stagemask = (uint8_t)(mask & 0x7u);
    j->cold = variant_sha != NULL;
    memcpy(j->variant_sha, key.variant_sha, sizeof j->variant_sha);
    j->gen = gen;
    if (use_urgent) {
        q_push_locked(uq, &uqh, &uqn, h);
        j->qstate = DEM_Q_URGENT;
    } else {
        q_push_locked(q, &qh, &qn, h);
        j->qstate = DEM_Q_NORMAL;
    }
    atomic_fetch_add_explicit(&g_pend, 1, memory_order_relaxed);
    pthread_cond_signal(&g_q_cv);
    pthread_mutex_unlock(&g_q_mu);
    if (fresh) *fresh = 1;
    __atomic_fetch_add(&g_st.kicked, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_life_mu);
    return NVK_DEMAND_PENDING;
}

int nvn_vk_pipe_demand_kick(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], nvn_gpu_pipe *cached) {
    return dem_kick(d, prog_identity, NULL, cached, 0, NULL);
}

int nvn_vk_pipe_demand_kick_urgent(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], nvn_gpu_pipe *cached, int *fresh) {
    return dem_kick(d, prog_identity, NULL, cached, 1, fresh);
}

int nvn_vk_pipe_demand_cold_kick(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32],
                                const uint8_t variant_sha[32], nvn_gpu_pipe *cached) {
    return variant_sha ? dem_kick(d, prog_identity, variant_sha, cached, 0, NULL) : NVK_DEMAND_NONE;
}

static int claim_find_and_pop_locked(int *ring, int *head, int *len, const struct dem_key *want, struct dem_job *out_job) {
    for (int i = 0; i < *len; i++) {
        int h = ring[(*head + i) % DEM_MAX];
        struct dem_job *j = &g_jobs[h];
        if (!j->used || j->cold) continue;
        if (memcmp(&j->desc, &want->desc, sizeof want->desc) != 0) continue;
        if (memcmp(j->ident, want->ident, 32) != 0) continue;
        (void)q_remove_locked(ring, head, len, h);
        *out_job = *j;
        j->used = 0;
        j->qstate = DEM_Q_BUILDING;
        return h;
    }
    return -1;
}

int nvn_vk_pipe_demand_claim(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32],
                             nvn_gpu_pipe *out, char *why, size_t why_cap) {
    if (out) *out = NULL;
    if (why && why_cap) why[0] = 0;
    if (!d || !prog_identity) return 1;
    if (nvn_gpu_pipe_lookup(d, out)) return 0;
    if (!nvn_vk_pipe_demand_on() || !atomic_load_explicit(&g_accepting, memory_order_acquire)) return 1;

    struct dem_key want; dem_key(d, prog_identity, &want);
    struct dem_job j;
    pthread_mutex_lock(&g_q_mu);
    int h = claim_find_and_pop_locked(uq, &uqh, &uqn, &want, &j);
    if (h < 0) h = claim_find_and_pop_locked(q, &qh, &qn, &want, &j);
    pthread_mutex_unlock(&g_q_mu);
    if (h < 0) return 1;

    int rc = dem_build_job(&j, h, out, why, why_cap);
    atomic_fetch_sub_explicit(&g_pend, 1, memory_order_relaxed);
    return rc;
}

uint64_t nvn_vk_pipe_demand_urgent_ups(void) {
    return atomic_load_explicit(&g_urgent_ups, memory_order_relaxed);
}

int nvn_vk_pipe_demand_state(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], nvn_gpu_pipe *cached) {
    if (cached) *cached = NULL;
    if (!d || !prog_identity) return NVK_DEMAND_NONE;
    if (nvn_gpu_pipe_lookup(d, cached)) return NVK_DEMAND_READY;
    if (!nvn_vk_pipe_demand_on() || !atomic_load_explicit(&g_accepting, memory_order_acquire)) return NVK_DEMAND_NONE;
    struct dem_key key; dem_key(d, prog_identity, &key);
    void *obj = NULL; int code = 0; char why[NVK_PP_WHY];
    int st = nvk_pp_state(&g_pp, &key, dem_eq, &obj, &code, why, sizeof why);
    if (st == NVK_PP_READY) { *cached = (nvn_gpu_pipe)obj; return NVK_DEMAND_READY; }
    if (st == NVK_PP_FAILED) return NVK_DEMAND_FAILED;
    if (st == NVK_PP_COMPILING) return NVK_DEMAND_PENDING;
    return NVK_DEMAND_NONE;
}

int nvn_vk_pipe_demand_wait(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], uint32_t wait_ms, nvn_gpu_pipe *out, char *why, size_t why_cap) {
    if (out) *out = NULL;
    if (why && why_cap) why[0] = 0;
    if (!d || !prog_identity) return 3;
    if (nvn_gpu_pipe_lookup(d, out)) return 0;
    if (!nvn_vk_pipe_demand_on() || !atomic_load_explicit(&g_accepting, memory_order_acquire)) return 3;
    struct dem_key key; dem_key(d, prog_identity, &key);
    void *obj = NULL; int code = 0;
    int w = nvk_pp_wait(&g_pp, &key, dem_eq, wait_ms, &obj, &code, why, why_cap);
    if (w == NVK_PP_WAIT_READY) { *out = (nvn_gpu_pipe)obj; return 0; }
    if (w == NVK_PP_WAIT_FAILED) return 2;
    if (w == NVK_PP_WAIT_TIMEOUT) { __atomic_fetch_add(&g_st.timeouts, 1, __ATOMIC_RELAXED); return 1; }
    return 3;
}

void nvn_vk_pipe_demand_mark(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], int is_stuck) {
    if (!d || !prog_identity || !atomic_load_explicit(&g_pp_init, memory_order_acquire)) return;
    struct dem_key key; dem_key(d, prog_identity, &key);
    nvk_pp_mark(&g_pp, &key, dem_eq, is_stuck);
}
int nvn_vk_pipe_demand_marks(const nvn_gpu_pipe_desc *d, const uint8_t prog_identity[32], int *late, int *stuck) {
    if (late) *late = 0;
    if (stuck) *stuck = 0;
    if (!d || !prog_identity || !atomic_load_explicit(&g_pp_init, memory_order_acquire)) return 0;
    struct dem_key key; dem_key(d, prog_identity, &key);
    return nvk_pp_marks(&g_pp, &key, dem_eq, late, stuck);
}

long nvn_vk_pipe_demand_pending(void) { return atomic_load_explicit(&g_pend, memory_order_relaxed); }

void nvn_vk_pipe_demand_stats(struct nvn_pipe_demand_stats *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->kicked = __atomic_load_n(&g_st.kicked, __ATOMIC_RELAXED);
    out->dedup = __atomic_load_n(&g_st.dedup, __ATOMIC_RELAXED);
    out->published = __atomic_load_n(&g_st.published, __ATOMIC_RELAXED);
    out->built = __atomic_load_n(&g_st.built, __ATOMIC_RELAXED);
    out->failed = __atomic_load_n(&g_st.failed, __ATOMIC_RELAXED);
    out->timeouts = __atomic_load_n(&g_st.timeouts, __ATOMIC_RELAXED);
    out->full = __atomic_load_n(&g_st.full, __ATOMIC_RELAXED);
    out->cache_hits = __atomic_load_n(&g_st.cache_hits, __ATOMIC_RELAXED);
}
