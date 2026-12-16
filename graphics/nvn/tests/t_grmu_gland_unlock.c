// Step 2D8-D 并发与语义单测（gland_land 拆出 g_rmu + rp_sample_pin_begin/end 无锁快路）：
//   ① GL_LANDING 无锁期间不阻塞 g_rmu（并发 rp_tex_mark_gpu_written / rp_sample_pin / rp_tex_debug_state 立返），落回字节逐位一致；
//   ② GL_LANDING × gland_explicit 全覆盖（含清零回写旧字节）与半覆盖（前 4 页清零、后 4 页 GPU 落回，且返回时已落完）；
//   ③ GL_LANDING × gland_note（落回期间 GPU 重写同图 → 转回 GL_CAND，下一轮可再主动落回）；
//   ④ GL_LANDING × nvn_be_alias_drop_pool（落回期间释放堆池并 free 内存 → ASan 零 UAF、buf 正常释放）；
//   ⑤ GL_LANDING × rp_res_reset（落回期间会话复位 → 等在途落回退净，零 UAF / 零泄漏）；
//   ⑥ 开关 nvk_gland_unlock=0 回退旧锁内路径且结果逐字节一致，默认=1；
//   ⑦ 开关 nvk_sample_pin_lf=1（默认=1）时 rp_sample_pin_begin / 空或失配 rp_sample_pin_end 走无锁路径（=0 走原锁路），
//      多线程高争用下 TSan/ASan 零告警、零漏放（rp_view_pin_pending==0）、并发改动必判 valid==0；
//   ⑧ 单遍 guest_hash + gland_pages 与 gpu_content_kept 语义逐位一致。
#define main replay_main
#define nvn_plat_flag base_plat_flag
#include "t_nvn_replay.c"
#undef main
#undef nvn_plat_flag
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>

static int g_flag_gland_unlock = 1;
static int g_flag_sample_pin_lf = 1;
static atomic_int g_gland_unlock_dflt = -1;
static atomic_int g_sample_pin_lf_dflt = -1;
static int g_flag_pin_lf = 1;

_Atomic uint64_t s2a_test_sample_pin_lf_begin;
_Atomic uint64_t s2a_test_sample_pin_lf_end;

int nvn_plat_flag(const char *n, int d) {
    if (!strcmp(n, "nvk_gland_unlock")) { atomic_store(&g_gland_unlock_dflt, d); return g_flag_gland_unlock; }
    if (!strcmp(n, "nvk_sample_pin_lf")) { atomic_store(&g_sample_pin_lf_dflt, d); return g_flag_sample_pin_lf; }
    if (!strcmp(n, "nvk_pin_lockfree")) return g_flag_pin_lf;
    if (!strcmp(n, "nvk_view_memo")) return 1;
    return base_plat_flag(n, d);
}

int rp_view_pin_pending(void);
void rp_sample_pin_begin(struct rp_sample_stamp *stamp);
int rp_sample_pin_end(const struct rp_sample_stamp *stamp, struct rp_sample_slot *const *slots, size_t count);

// ---------- 测试用屏障：把完成线程精准停在 GL_LANDING 无锁段 ----------
static pthread_mutex_t g_hook_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_hook_cv = PTHREAD_COND_INITIALIZER;
static int g_hook_arm;
static int g_hook_paused;
static int g_hook_release;
static atomic_int g_hook_hits;

void rp_test_gland_landing(void) {
    atomic_fetch_add(&g_hook_hits, 1);
    pthread_mutex_lock(&g_hook_mu);
    if (g_hook_arm) {
        g_hook_paused = 1;
        pthread_cond_broadcast(&g_hook_cv);
        while (!g_hook_release) pthread_cond_wait(&g_hook_cv, &g_hook_mu);
    }
    pthread_mutex_unlock(&g_hook_mu);
}

static void hook_arm(void) {
    pthread_mutex_lock(&g_hook_mu);
    g_hook_arm = 1; g_hook_paused = 0; g_hook_release = 0;
    pthread_mutex_unlock(&g_hook_mu);
}
static int hook_wait_paused_ms(int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&g_hook_mu);
    while (!g_hook_paused) {
        if (pthread_cond_timedwait(&g_hook_cv, &g_hook_mu, &ts) == ETIMEDOUT) break;
    }
    int ok = g_hook_paused;
    pthread_mutex_unlock(&g_hook_mu);
    return ok;
}
static void hook_release(void) {
    pthread_mutex_lock(&g_hook_mu);
    g_hook_release = 1;
    g_hook_arm = 0;
    pthread_cond_broadcast(&g_hook_cv);
    pthread_mutex_unlock(&g_hook_mu);
}

static void *complete_worker(void *u) {
    (void)u;
    fake_complete(NVN_GPU_DONE_OK);
    return NULL;
}

static int g_fails;
#define TCHECK(cond, msg) do { if (!(cond)) { printf("【红】%s:%d %s\n", __FILE__, __LINE__, msg); g_fails++; } } while (0)

static void setup_gland_env(void) {
    res_fresh();
    nvn_unimpl_reset();
    g_buf_cpu_auto = 1;
    g_tb_fill = 1;
    g_flag_gland = 1;
    g_flag_gland_eager = 1;
    g_caps_readback[2] = NVN_FORMAT_RG8;
    nvn_be_set_frame(1000);
}

static void build_want_rg8_64(uint8_t *want, size_t want_sz, const tex_t *t) {
    static uint8_t lin[64 * 64 * 2];
    for (int y = 0; y < 64; y++)
        for (int i = 0; i < 128; i++)
            lin[y * 128 + i] = gpu_byte(0, 0, 0, 0, (uint64_t)y, (uint64_t)i);
    memset(want, 0, want_sz);
    TCHECK(t->L.size <= want_sz && nvn_swizzle(&t->d, 0, 0, lin, 128, want) == 0, "swizzle want rg8 64x64");
}

static void build_want_rgba8_128x64(uint8_t *want, size_t want_sz, const tex_t *t) {
    static uint8_t lin[128 * 64 * 4];
    for (int y = 0; y < 64; y++)
        for (int i = 0; i < 512; i++)
            lin[y * 512 + i] = gpu_byte(0, 0, 0, 0, (uint64_t)y, (uint64_t)i);
    memset(want, 0, want_sz);
    TCHECK(t->L.size <= want_sz && nvn_swizzle(&t->d, 0, 0, lin, 512, want) == 0, "swizzle want rgba8 128x64");
}

// 1) GL_LANDING 无锁段内不阻塞 g_rmu，且像素逐字节一致
static void test_gland_unlock_nonblocking(void) {
    setup_gland_env();
    g_flag_gland_unlock = 1;
    tex_t a = mk_tex(9501, 0, NVN_FORMAT_RG8, 64, 64, 1, 0);
    tex_t b = mk_tex(9502, 0x40000, NVN_FORMAT_RG8, 64, 64, 1, 0);
    static uint8_t want[64 * 64 * 2 + 8192];
    build_want_rg8_64(want, sizeof want, &a);

    // 先把 b 建好，便于在 a 处于 GL_LANDING 时并发调 rp_tex_mark_gpu_written(&b)
    nvn_be_sub_begin();
    TCHECK(rp_tex_resolve(&b, &g_fake_cmd) != NULL, "resolve b");
    nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);

    // a：CPU 写入上传 + GPU 写，提交末尾主动暂存
    nvn_be_sub_begin();
    nvn_be_tex_cpu_written(&a);
    TCHECK(rp_tex_resolve(&a, &g_fake_cmd) != NULL, "resolve a");
    rp_tex_mark_gpu_written(&a);
    nvn_be_sub_commit();

    atomic_store(&g_hook_hits, 0);
    hook_arm();
    pthread_t th;
    pthread_create(&th, NULL, complete_worker, NULL);
    const int paused = hook_wait_paused_ms(1500);
    TCHECK(paused, "gland_ready entered unlocked GL_LANDING phase");

    if (paused) {
        // 关键：此时 th 停在 GL_LANDING（已放 g_rmu），以下操作均需拿 g_rmu 或无锁 pin，若锁未放则会死锁！
        rp_tex_mark_gpu_written(&b);
        struct rp_sample_stamp st;
        rp_sample_pin_begin(&st);
        TCHECK(rp_sample_pin_end(&st, NULL, 0) == 1, "sample_pin during GL_LANDING");
        TCHECK((rp_tex_debug_state(b.serial) & 4) != 0, "debug_state b gpu_written during GL_LANDING");
    }
    hook_release();
    pthread_join(th, NULL);

    TCHECK(atomic_load(&g_gland_unlock_dflt) == 1, "nvk_gland_unlock default must be 1");
    TCHECK(atomic_load(&g_hook_hits) == 1, "unlocked landing hook called once");
    TCHECK(!memcmp(a.mem, want, (size_t)a.L.size), "unlocked gland_land bytes bit-exact");

    // 开关=0 对照：不走无锁路径，结果同样逐字节一致
    g_flag_gland_unlock = 0;
    tex_t c = mk_tex(9503, 0x80000, NVN_FORMAT_RG8, 64, 64, 1, 0);
    nvn_be_sub_begin();
    nvn_be_tex_cpu_written(&c);
    TCHECK(rp_tex_resolve(&c, &g_fake_cmd) != NULL, "resolve c");
    rp_tex_mark_gpu_written(&c);
    nvn_be_sub_commit();
    atomic_store(&g_hook_hits, 0);
    fake_complete(NVN_GPU_DONE_OK);
    TCHECK(atomic_load(&g_hook_hits) == 0, "nvk_gland_unlock=0 skips unlocked landing");
    TCHECK(!memcmp(c.mem, want, (size_t)c.L.size), "legacy gland_land bytes bit-exact");
    g_flag_gland_unlock = 1;
}

// 2a) GL_LANDING × gland_explicit 全覆盖（写回 0，与 GPU 写前相同字节）：显式写必赢，不覆写 CPU 零字节
static void test_gland_landing_explicit_full(void) {
    setup_gland_env();
    g_flag_gland_unlock = 1;
    tex_t a = mk_tex(9511, 0, NVN_FORMAT_RG8, 64, 64, 1, 0);

    nvn_be_sub_begin();
    nvn_be_tex_cpu_written(&a);
    TCHECK(rp_tex_resolve(&a, &g_fake_cmd) != NULL, "resolve a full explicit");
    rp_tex_mark_gpu_written(&a);
    nvn_be_sub_commit();

    const int rel0 = g_buf_releases;
    hook_arm();
    pthread_t th;
    pthread_create(&th, NULL, complete_worker, NULL);
    const int paused = hook_wait_paused_ms(1500);
    TCHECK(paused, "paused in GL_LANDING for full explicit");
    if (paused) {
        memset(a.mem, 0, (size_t)a.L.size);
        nvn_be_tex_cpu_written(&a);   // 全块作废并移除项，不死锁
    }
    hook_release();
    pthread_join(th, NULL);

    TCHECK(all_zero(a.mem, a.L.size), "full explicit zero write preserved over GL_LANDING");
    TCHECK(g_buf_releases == rel0 + 1, "staging buffer released cleanly after drop during GL_LANDING");
}

// 2b) GL_LANDING × gland_explicit 部分覆盖：前 4 页显式清零保 CPU 字节，后 4 页照常落回 GPU 字节，且 explicit 返回时已落完
struct partial_exp_arg { tex_t half; atomic_int started, done; };
static void *partial_explicit_worker(void *u) {
    struct partial_exp_arg *p = u;
    memset(p->half.mem, 0, (size_t)p->half.L.size);
    atomic_store(&p->started, 1);
    nvn_be_tex_cpu_written(&p->half);
    atomic_store(&p->done, 1);
    return NULL;
}
static void test_gland_landing_explicit_partial(void) {
    setup_gland_env();
    g_flag_gland_unlock = 1;
    // 128x64 RGBA8 = 32 KiB (8 个 4 KiB 页)
    tex_t a = mk_tex(9512, 0, NVN_FORMAT_RGBA8, 128, 64, 1, 0);
    static uint8_t want[128 * 64 * 4 + 16384];
    build_want_rgba8_128x64(want, sizeof want, &a);
    TCHECK(a.L.size >= 32768, "rgba8 128x64 >= 32KiB");

    // 覆盖前半段（前 16 KiB = 4 页）的显式写描述
    tex_t half = mk_tex(9513, 0, NVN_FORMAT_RGBA8, 64, 64, 1, 0);
    TCHECK(half.L.size == 16384 && half.mem == a.mem, "half covers first 16KiB");

    nvn_be_sub_begin();
    nvn_be_tex_cpu_written(&a);
    TCHECK(rp_tex_resolve(&a, &g_fake_cmd) != NULL, "resolve a partial explicit");
    rp_tex_mark_gpu_written(&a);
    nvn_be_sub_commit();

    hook_arm();
    pthread_t th_comp, th_exp;
    pthread_create(&th_comp, NULL, complete_worker, NULL);
    const int paused = hook_wait_paused_ms(1500);
    TCHECK(paused, "paused in GL_LANDING for partial explicit");

    struct partial_exp_arg arg = { .half = half };
    atomic_init(&arg.started, 0);
    atomic_init(&arg.done, 0);
    if (paused) {
        pthread_create(&th_exp, NULL, partial_explicit_worker, &arg);
        while (!atomic_load(&arg.started)) { struct timespec d = {0, 1000000}; nanosleep(&d, NULL); }
        struct timespec d = {0, 20000000}; nanosleep(&d, NULL);   // 给 th_exp 进 gland_explicit 等 condvar 的时间
        TCHECK(atomic_load(&arg.done) == 0, "partial gland_explicit waits for GL_LANDING to finish before returning");
    }
    hook_release();
    if (paused) pthread_join(th_exp, NULL);
    pthread_join(th_comp, NULL);

    TCHECK(all_zero(a.mem, half.L.size), "partial explicit first 16KiB kept zero");
    TCHECK(!memcmp(a.mem + half.L.size, want + half.L.size, (size_t)(a.L.size - half.L.size)),
           "partial explicit second half got exact GPU bytes");
}

// 3) GL_LANDING × gland_note（落回期间同图再次被 GPU 写 → 记 again，落完回 GL_CAND，下一轮可再主动落回）
static void test_gland_landing_renote(void) {
    setup_gland_env();
    g_flag_gland_unlock = 1;
    tex_t a = mk_tex(9521, 0, NVN_FORMAT_RG8, 64, 64, 1, 0);
    const uint64_t e0 = rp_tex_gland_eager(), c0 = rp_tex_gland_count();

    nvn_be_sub_begin();
    nvn_be_tex_cpu_written(&a);
    TCHECK(rp_tex_resolve(&a, &g_fake_cmd) != NULL, "resolve a renote");
    rp_tex_mark_gpu_written(&a);
    nvn_be_sub_commit();

    hook_arm();
    pthread_t th;
    pthread_create(&th, NULL, complete_worker, NULL);
    const int paused = hook_wait_paused_ms(1500);
    TCHECK(paused, "paused in GL_LANDING for renote");
    if (paused) {
        // 落回期间 GPU 再次写了 a
        rp_tex_mark_gpu_written(&a);
    }
    hook_release();
    pthread_join(th, NULL);
    TCHECK(rp_tex_gland_eager() == e0 + 1 && rp_tex_gland_count() == c0 + 1, "first eager land done");

    // 30 帧后不再重新 mark_gpu_written，仅凭之前 again→GL_CAND 就应再次主动暂存落回
    nvn_be_set_frame(1030);
    nvn_be_sub_begin();
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    TCHECK(rp_tex_gland_eager() == e0 + 2 && rp_tex_gland_count() == c0 + 2, "again moved item back to GL_CAND and re-landed");
}

// 4) GL_LANDING × nvn_be_alias_drop_pool（堆分配池内存并立即 free：ASan 抓任何落回 UAF）
static void test_gland_landing_drop_pool(void) {
    setup_gland_env();
    g_flag_gland_unlock = 1;
    const size_t psz = 64 * 1024;
    uint8_t *pmem = calloc(1, psz);
    TCHECK(pmem != NULL, "alloc heap pool");
    pool_t hp = {0};
    hp.mem = pmem;
    hp.size = psz;
    hp.flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED;

    tex_t a = mk_tex(9531, 0, NVN_FORMAT_RG8, 64, 64, 1, 0);
    a.pool = &hp;
    a.mem = pmem;

    nvn_be_sub_begin();
    nvn_be_tex_cpu_written(&a);
    TCHECK(rp_tex_resolve(&a, &g_fake_cmd) != NULL, "resolve a heap pool");
    rp_tex_mark_gpu_written(&a);
    nvn_be_sub_commit();

    const int rel0 = g_buf_releases;
    hook_arm();
    pthread_t th;
    pthread_create(&th, NULL, complete_worker, NULL);
    const int paused = hook_wait_paused_ms(1500);
    TCHECK(paused, "paused in GL_LANDING for drop_pool");
    if (paused) {
        nvn_be_alias_drop_pool(&hp);
        free(pmem);   // 立即归还给 ASan 毒化：若 Phase 2/3 碰了 a.mem，ASan 当场爆红
        pmem = NULL;
    }
    hook_release();
    pthread_join(th, NULL);

    if (pmem) free(pmem);
    TCHECK(g_buf_releases == rel0 + 1, "staging buf freed cleanly after drop_pool during GL_LANDING");
}

// 5) GL_LANDING × rp_res_reset（复位等在途 GL_LANDING 退净，零 UAF / 零竞态）
static atomic_int g_reset_started, g_reset_done;
static void *reset_worker(void *u) {
    (void)u;
    atomic_store(&g_reset_started, 1);
    rp_res_reset();
    atomic_store(&g_reset_done, 1);
    return NULL;
}
static void test_gland_landing_reset(void) {
    setup_gland_env();
    g_flag_gland_unlock = 1;
    tex_t a = mk_tex(9541, 0, NVN_FORMAT_RG8, 64, 64, 1, 0);

    nvn_be_sub_begin();
    nvn_be_tex_cpu_written(&a);
    TCHECK(rp_tex_resolve(&a, &g_fake_cmd) != NULL, "resolve a reset");
    rp_tex_mark_gpu_written(&a);
    nvn_be_sub_commit();

    hook_arm();
    pthread_t th_comp, th_rst;
    pthread_create(&th_comp, NULL, complete_worker, NULL);
    const int paused = hook_wait_paused_ms(1500);
    TCHECK(paused, "paused in GL_LANDING for reset");

    atomic_store(&g_reset_started, 0);
    atomic_store(&g_reset_done, 0);
    if (paused) {
        pthread_create(&th_rst, NULL, reset_worker, NULL);
        while (!atomic_load(&g_reset_started)) { struct timespec d = {0, 1000000}; nanosleep(&d, NULL); }
        struct timespec d = {0, 20000000}; nanosleep(&d, NULL);
        TCHECK(atomic_load(&g_reset_done) == 0, "rp_res_reset waits for in-flight GL_LANDING to drain");
    }
    hook_release();
    if (paused) pthread_join(th_rst, NULL);
    pthread_join(th_comp, NULL);
    TCHECK(atomic_load(&g_reset_done) == 1, "rp_res_reset completed cleanly after GL_LANDING drained");
}

// 6) Blade 2：rp_sample_pin_begin / end 无锁快路 + TSan/ASan 高争用压测
enum { SP_NT = 8, SP_ID0 = 60 };
static tex_t SP_TX[SP_NT];
static atomic_int g_sp_stop;
static atomic_long g_sp_wins, g_sp_reuse_wins, g_sp_valid, g_sp_invalid, g_sp_churn;

static void *sp_thread_a(void *u) {
    (void)u;
    uint32_t s = 13579;
    struct rp_sample_slot slots[SP_NT];
    struct rp_sample_slot *ptrs[SP_NT];
    while (!atomic_load(&g_sp_stop)) {
        struct rp_sample_stamp st;
        rp_sample_pin_begin(&st);
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        if ((s & 3) == 0) {
            // reuse / 空提交快路：count == 0
            (void)rp_sample_pin_end(&st, NULL, 0);
            atomic_fetch_add(&g_sp_reuse_wins, 1);
            continue;
        }
        size_t n = 0;
        long acc = 0;
        for (int k = 0; k < SP_NT; k++) {
            s ^= s << 13; s ^= s >> 17; s ^= s << 5;
            if (s & 1) continue;
            nvn_gpu_view v = rp_view_by_id_decl(SP_ID0 + k, 0, 0, 0, &g_fake_cmd, NULL);
            nvn_gpu_samp sm = rp_samp_or_default(SP_ID0 + k, SP_ID0 + k);
            if (v && sm) {
                acc += v->rid + v->tag;
                slots[n] = (struct rp_sample_slot){ .view = v, .sampler = sm, .tex_id = SP_ID0 + k, .samp_id = SP_ID0 + k };
                ptrs[n] = &slots[n];
                n++;
            }
        }
        for (volatile int spin = 0; spin < 60; spin++) {}
        for (size_t i = 0; i < n; i++) acc += ptrs[i]->view->rid;   // 钉住期内读视图：提前放会被 ASan/TSan 抓
        int valid = rp_sample_pin_end(&st, ptrs, n);
        if (valid) atomic_fetch_add(&g_sp_valid, 1);
        else atomic_fetch_add(&g_sp_invalid, 1);
        atomic_fetch_add(&g_sp_wins, 1 + (acc == -1));
    }
    return NULL;
}
static void *sp_thread_b(void *u) {
    (void)u;
    uint32_t s = 24681;
    samp_par sp = {0};
    while (!atomic_load(&g_sp_stop)) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        int k = (int)(s % SP_NT);
        if (s & 16) {
            nvn_be_unreg_tex_range(SP_ID0 + k, 1);
            nvn_be_reg_tex(SP_ID0 + k, &SP_TX[k], NULL);
        } else if (s & 32) {
            nvn_be_tex_cpu_written(&SP_TX[k]);
        } else {
            sp.minf = (uint32_t)(s & 3);
            nvn_be_reg_samp(SP_ID0 + k, &sp);
        }
        atomic_fetch_add(&g_sp_churn, 1);
    }
    return NULL;
}

static void test_sample_pin_lockfree(void) {
    // 6a) 开关计数 + 精确戳失配校验
    for (int lf = 0; lf <= 1; lf++) {
        pass_fresh();
        g_buf_cpu_auto = 1;
        g_flag_sample_pin_lf = lf;
        g_flag_pin_lf = lf;
        tex_t t = mk_tex(9601, 0x10000, NVN_FORMAT_RGBA8, 16, 16, 1, 0);
        samp_par sp = {0};
        nvn_be_reg_tex(SP_ID0, &t, NULL);
        nvn_be_reg_samp(SP_ID0, &sp);
        nvn_be_sub_begin();

        atomic_store(&s2a_test_sample_pin_lf_begin, 0);
        atomic_store(&s2a_test_sample_pin_lf_end, 0);

        struct rp_sample_stamp st;
        rp_sample_pin_begin(&st);
        TCHECK(rp_sample_pin_end(&st, NULL, 0) == 1, "empty sample_pin_end valid");

        // 并发写入改动 content 纪元 → sample_pin_end 必判 invalid（且 lf=1 时无锁快拒）
        rp_sample_pin_begin(&st);
        nvn_gpu_view v = rp_view_by_id_decl(SP_ID0, 0, 0, 0, &g_fake_cmd, NULL);
        nvn_gpu_samp sm = rp_samp_or_default(SP_ID0, SP_ID0);
        TCHECK(v && sm, "view and sampler resolved");
        struct rp_sample_slot slot = { .view = v, .sampler = sm, .tex_id = SP_ID0, .samp_id = SP_ID0 };
        struct rp_sample_slot *ptr = &slot;
        nvn_be_tex_cpu_written(&t);
        int valid = rp_sample_pin_end(&st, &ptr, 1);
        TCHECK(valid == 0 && slot.serial == 0, "concurrent mark_cpu invalidates sample_pin_end");

        const uint64_t lfb = atomic_load(&s2a_test_sample_pin_lf_begin);
        const uint64_t lfe = atomic_load(&s2a_test_sample_pin_lf_end);
        if (lf) {
            TCHECK(lfb == 2, "nvk_sample_pin_lf=1 hits lockfree begin");
            TCHECK(lfe == 2, "nvk_sample_pin_lf=1 hits lockfree end on count==0 and stamp mismatch");
        } else {
            TCHECK(lfb == 0 && lfe == 0, "nvk_sample_pin_lf=0 uses locked path");
        }
        nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);
    }
    TCHECK(atomic_load(&g_sample_pin_lf_dflt) == 1, "nvk_sample_pin_lf default must be 1");

    // 6b) 双线程 TSan/ASan 压测（关/开两档）
    for (int lf = 0; lf <= 1; lf++) {
        pass_fresh();
        g_buf_cpu_auto = 1;
        g_flag_sample_pin_lf = lf;
        g_flag_pin_lf = lf;
        samp_par sp = {0};
        for (int k = 0; k < SP_NT; k++) {
            SP_TX[k] = mk_tex((uint64_t)(9700 + k), 0x200000 + 0x4000 * k, NVN_FORMAT_RGBA8, 16, 16, 1, 0);
            nvn_be_reg_tex(SP_ID0 + k, &SP_TX[k], NULL);
            nvn_be_reg_samp(SP_ID0 + k, &sp);
        }
        nvn_be_sub_begin();
        atomic_store(&g_sp_stop, 0);
        atomic_store(&g_sp_wins, 0);
        atomic_store(&g_sp_reuse_wins, 0);
        atomic_store(&g_sp_valid, 0);
        atomic_store(&g_sp_invalid, 0);
        atomic_store(&g_sp_churn, 0);
        pthread_t a, b;
        pthread_create(&a, NULL, sp_thread_a, NULL);
        pthread_create(&b, NULL, sp_thread_b, NULL);
        struct timespec d = {0, 400000000};
        nanosleep(&d, NULL);
        atomic_store(&g_sp_stop, 1);
        pthread_join(a, NULL);
        pthread_join(b, NULL);
        rp_view_pin_begin(); rp_view_pin_end();
        const int pend = rp_view_pin_pending();
        printf("sample_pin lf=%d：窗口 %ld（空 %ld、有效 %ld、失配 %ld）、并发改写 %ld；待放 %d\n",
               lf, atomic_load(&g_sp_wins), atomic_load(&g_sp_reuse_wins),
               atomic_load(&g_sp_valid), atomic_load(&g_sp_invalid), atomic_load(&g_sp_churn), pend);
        TCHECK(pend == 0, "no leaked pinned objects after sample_pin stress");
        TCHECK(atomic_load(&g_sp_wins) > 200 && atomic_load(&g_sp_churn) > 200, "sufficient concurrency interleaving");
        nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);
    }
    g_flag_sample_pin_lf = 1;
    g_flag_pin_lf = 1;
}

// 7) 单遍 guest_hash + gland_pages 与 gpu_content_kept 逐位等价
static void test_single_pass_guest_hash(void) {
    setup_gland_env();
    g_flag_gland_unlock = 1;
    g_flag_gland_eager = 0;   // 保持 GL_CAND，不自动落回
    tex_t a = mk_tex(9801, 0, NVN_FORMAT_RGBA8, 128, 64, 1, 0);
    for (size_t i = 0; i < (size_t)a.L.size; i++) a.mem[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);

    nvn_be_sub_begin();
    nvn_be_tex_cpu_written(&a);
    TCHECK(rp_tex_resolve(&a, &g_fake_cmd) != NULL, "resolve a hash");
    rp_tex_mark_gpu_written(&a);
    nvn_be_sub_commit(); fake_complete(NVN_GPU_DONE_OK);

    // 用同址别名新对象做推断写（原对象 a 的序号已被显式写过，g_cpu_ser==2 按规矩会判 CPU）
    tex_t a2 = mk_tex(9802, 0, NVN_FORMAT_RGBA8, 128, 64, 1, 0);

    // 字节未改 → 推断写必保持 GPU 所有权
    nvn_be_tex_cpu_inferred(&a2);
    TCHECK((rp_tex_debug_state(a.serial) & 4) != 0, "unchanged bytes keep GPU ownership");

    // 仅翻转末页最后一字节 → 推断写必察觉并转回 CPU
    a.mem[a.L.size - 1] ^= 0x01;
    nvn_be_tex_cpu_inferred(&a2);
    TCHECK((rp_tex_debug_state(a.serial) & 4) == 0 && (rp_tex_debug_state(a.serial) & 1) != 0,
           "1-byte flip at tail drops GPU ownership");
}

int main(void) {
    test_gland_unlock_nonblocking();
    test_gland_landing_explicit_full();
    test_gland_landing_explicit_partial();
    test_gland_landing_renote();
    test_gland_landing_drop_pool();
    test_gland_landing_reset();
    test_sample_pin_lockfree();
    test_single_pass_guest_hash();
    pass_fresh();
    printf("t_grmu_gland_unlock：%d 红\n", g_fails);
    printf("%s t_grmu_gland_unlock：%s\n", g_fails ? "✗" : "✓", g_fails ? "有不通" : "全过");
    return g_fails != 0;
}
