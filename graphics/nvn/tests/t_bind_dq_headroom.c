// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Step 2D10-B1 回放侧宿主单测：
//   1) UBF_N 扩窗（nvk_bind_dq_headroom=1 → 1024，=0 → 256）：600 笔未完成异步 UBO 填充零代拷，1024+17 笔精确代拷 17 笔；关档 256+17 精确代拷 17 笔；
//   2) C1 slab 会话预热与首 1 MiB 逐页预触（rp_draw_prewarm_c1）：
//      - 开档预建 1 块并对首 1 MiB 全部 256 页写 0 预触（哨兵 0xA5 全清零）、二次调用幂等、首笔 C1 绘制 0 次新建；
//      - 关档（nvk_bind_dq_headroom=0 或 nvk_stg_pretouch=0）跳过预热、首次绘制照常懒建；
//      - 预热 OOM 返回 0 且不占零表名额，恢复后绘制照常落进 C1 slab；
//   3) nvk_hitch_log=1 帧边界同步取走 RP_FR_UBF_STEAL_N/B 并通过弱钩子 nvn_gpu_hitch_dq_take 输出「长帧绑定DQ：」伴随行，
//      正常帧 format=0 清零不滞留，长帧 format=1 格式化并打印；nvk_hitch_log=0 时零投影、零调用。
#define main replay_fixture_main
#define nvn_plat_flag fixture_plat_flag
#define nvn_plat_log fixture_plat_log
#define nvn_gpu_arena_alloc fixture_arena_alloc
#define nvn_gpu_arena_fill fixture_arena_fill
#define nvn_gpu_arena_fill_wait fixture_arena_fill_wait
#define nvn_gpu_arena_fill_take fixture_arena_fill_take
#define nvn_gpu_buf_create fixture_buf_create
#define plat_now_ns fixture_plat_now_ns
#include "t_nvn_replay.c"
#undef plat_now_ns
#undef nvn_gpu_buf_create
#undef nvn_gpu_arena_fill_take
#undef nvn_gpu_arena_fill_wait
#undef nvn_gpu_arena_fill
#undef nvn_gpu_arena_alloc
#undef nvn_plat_log
#undef nvn_plat_flag
#undef main

#include <limits.h>

extern int rp_draw_prewarm_c1(void);
extern int rp_draw_test_c1_prewarmed(void);
extern uint32_t rp_draw_test_ubf_cap(void);
extern void rp_fr_perf_test_reset(void);
extern void rp_present_test_hitch_reset(void);

static int g_headroom_flag = INT_MIN;
static int g_pretouch_flag = INT_MIN;
static int g_hitch_log_flag = 0;
static int g_hitch_ms_flag = 80;
static int g_ub_fill_flag = 1;
static int g_ub_steal_flag = 1;
static int g_ub_opt_flag = 0;   // 关闭热页预测，确保每笔 UBO 都稳定走异步 OP_FILL

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_bind_dq_headroom") && g_headroom_flag != INT_MIN) return g_headroom_flag;
    if (!strcmp(name, "nvk_stg_pretouch") && g_pretouch_flag != INT_MIN) return g_pretouch_flag;
    if (!strcmp(name, "nvk_hitch_log")) return g_hitch_log_flag;
    if (!strcmp(name, "nvk_hitch_ms")) return g_hitch_ms_flag;
    if (!strcmp(name, "nvk_ub_fill")) return g_ub_fill_flag;
    if (!strcmp(name, "nvk_ub_fill_steal")) return g_ub_steal_flag;
    if (!strcmp(name, "nvk_ub_opt")) return g_ub_opt_flag;
    return fixture_plat_flag(name, dflt);
}

static char g_last_dq_log[512];
static int g_dq_log_count;
void nvn_plat_log(int level, const char *cls, const char *text) {
    if (level == NVN_PLAT_LOG_INFO && text && !strncmp(text, "长帧绑定DQ：", strlen("长帧绑定DQ："))) {
        snprintf(g_last_dq_log, sizeof g_last_dq_log, "%s", text);
        g_dq_log_count++;
    }
    fixture_plat_log(level, cls, text);
}

static uint8_t g_big_arena[4 << 20];
static size_t g_big_arena_used;
nvn_gpu_rc nvn_gpu_arena_alloc(nvn_gpu_cmd c, uint64_t bytes, uint32_t align, nvn_gpu_slice *out, nvn_gpu_err *err) {
    (void)c;
    if (align < 1) align = 1;
    g_big_arena_used = (g_big_arena_used + align - 1) / align * align;
    if (g_big_arena_used > sizeof g_big_arena || bytes > sizeof g_big_arena - g_big_arena_used) {
        memset(out, 0, sizeof *out);
        if (err) { memset(err, 0, sizeof *err); err->rc.code = NVN_GPU_E_OOM; }
        return (nvn_gpu_rc){NVN_GPU_E_OOM};
    }
    out->buf = &g_arena_buf;
    out->off = g_big_arena_used;
    out->cpu = g_big_arena + g_big_arena_used;
    out->va = 0;
    g_big_arena_used += (size_t)bytes;
    return (nvn_gpu_rc){NVN_GPU_OK};
}

// 2048 槽延迟填充替身：精准测 UBF_N=1024 vs 256 截断边界
enum { TEST_FILL_CAP = 2048 };
static int g_tfill_defer;
static struct { uint8_t *d; const void *s; uint64_t n, t; int taken; } g_tfill_q[TEST_FILL_CAP];
static int g_tfill_nq, g_tfill_head;
static uint64_t g_tfill_seq, g_tfill_done;
static int g_tfill_takes;

static void tfill_reset(int defer) {
    g_tfill_defer = defer;
    g_tfill_nq = g_tfill_head = 0;
    g_tfill_seq = g_tfill_done = 0;
    g_tfill_takes = 0;
}
static void tfill_run_to(uint64_t t) {
    while (g_tfill_head < g_tfill_nq && g_tfill_q[g_tfill_head].t <= t) {
        if (!g_tfill_q[g_tfill_head].taken)
            memcpy(g_tfill_q[g_tfill_head].d, g_tfill_q[g_tfill_head].s, (size_t)g_tfill_q[g_tfill_head].n);
        g_tfill_done = g_tfill_q[g_tfill_head].t;
        g_tfill_head++;
    }
}
uint64_t nvn_gpu_arena_fill(nvn_gpu_cmd c, const nvn_gpu_slice *sl, const void *src, uint64_t bytes) {
    (void)c;
    if (!g_tfill_defer || g_tfill_nq >= TEST_FILL_CAP) {
        memcpy(sl->cpu, src, (size_t)bytes);
        return 0;
    }
    const uint64_t t = ++g_tfill_seq;
    g_tfill_q[g_tfill_nq].d = sl->cpu;
    g_tfill_q[g_tfill_nq].s = src;
    g_tfill_q[g_tfill_nq].n = bytes;
    g_tfill_q[g_tfill_nq].t = t;
    g_tfill_q[g_tfill_nq].taken = 0;
    g_tfill_nq++;
    return t;
}
uint64_t nvn_gpu_arena_fill_wait(uint64_t t) {
    if (t && g_tfill_done < t) tfill_run_to(t);
    return g_tfill_done;
}
int nvn_gpu_arena_fill_take(uint64_t t) {
    if (!t || g_tfill_done >= t) return 0;
    for (int i = g_tfill_head; i < g_tfill_nq; i++) {
        if (g_tfill_q[i].t == t) {
            if (g_tfill_q[i].taken) return 0;
            memcpy(g_tfill_q[i].d, g_tfill_q[i].s, (size_t)g_tfill_q[i].n);
            g_tfill_q[i].taken = 1;
            g_tfill_takes++;
            return 1;
        }
    }
    return 0;
}

// 缓冲创建拦截：用 0xA5 哨兵初始化新建缓冲 CPU 映射，以便验证 C1 预触确实碰到了首 1 MiB 全部 256 页
static nvn_gpu_buf g_last_created_buf;
static int g_fill_sentinel_on_create;
nvn_gpu_rc nvn_gpu_buf_create(uint64_t bytes, int mem, const void *init, nvn_gpu_buf *out, nvn_gpu_err *err) {
    nvn_gpu_rc r = fixture_buf_create(bytes, mem, init, out, err);
    if (nvn_gpu_ok(r) && *out) {
        g_last_created_buf = *out;
        if (g_fill_sentinel_on_create && (*out)->cpu) memset((*out)->cpu, 0xA5, (size_t)bytes);
    }
    return r;
}

// 弱钩子 nvn_gpu_hitch_dq_take 的强定义替身：验证 rp_present.c 的调用时机、清零与传参
static int g_hitch_dq_calls, g_hitch_dq_fmt1_calls, g_hitch_dq_fmt0_calls;
static uint64_t g_hitch_dq_last_steal_n, g_hitch_dq_last_steal_b;
int nvn_gpu_hitch_dq_take(char *out, size_t cap, uint64_t ubf_steal_n, uint64_t ubf_steal_b, int format) {
    g_hitch_dq_calls++;
    if (!format) {
        g_hitch_dq_fmt0_calls++;
        return 0;
    }
    g_hitch_dq_fmt1_calls++;
    g_hitch_dq_last_steal_n = ubf_steal_n;
    g_hitch_dq_last_steal_b = ubf_steal_b;
    if (!out || !cap) return 0;
    return snprintf(out, cap, "长帧绑定DQ：stg_miss=3(768KiB) ubf_steal=%llu(%lluKiB) dq_ring_wait=0.00ms(0) dq_drain=0.00ms(0) dq_rec=1.50ms top3=[fill=1.00ms/4, vkCmdDraw=0.50ms/2]",
                    (unsigned long long)ubf_steal_n, (unsigned long long)(ubf_steal_b >> 10));
}

static uint64_t g_test_now_ns = 5000000000ull;
uint64_t plat_now_ns(void) { return g_test_now_ns; }

static void run_ubf_draws_in_sub(uint8_t *pool, int ndraws) {
    // 单次提交内分批执行，让 g_tfill_done 保持 0，精准测 UBF_N 环形槽满代拷边界
    nvn_be_sub_begin();
    int done = 0;
    while (done < ndraws) {
        stream s = {0};
        if (done == 0) {
            q_env(&s);
            g_fprog.nent[1] = 1;
            g_fprog.ent[1][0].cls = NVN_GPU_RES_UBO;
            g_fprog.ent[1][0].src_kind = NVN_RB_CBUF;
            g_fprog.ent[1][0].src_reg = 0;
        }
        const int batch = (ndraws - done > 32) ? 32 : (ndraws - done);
        for (int i = 0; i < batch; i++) {
            const int idx = done + i;
            p_bind_buf *ub = put(&s, OP_BIND_UBO, sizeof *ub);
            ub->stage = 1;
            ub->index = 0;
            ub->addr = (uint64_t)(uintptr_t)(pool + (size_t)idx * 512u);
            ub->size = 512;
            q_draw(&s);
        }
        end(&s);
        nvn_be_exec(s.b);
        done += batch;
    }
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
}

static void test_ubf_headroom(void) {
    static uint8_t pool[1200 * 512];
    memset(pool, 0x33, sizeof pool);

    // 1) 缺省档（nvk_bind_dq_headroom=1）：UBF_N=1024，600 笔未完成异步 UBO 填充零代拷
    g_headroom_flag = INT_MIN;
    pass_fresh();
    g_big_arena_used = 0;
    g_buf_cpu_auto = 1;
    tfill_reset(1);
    nvn_be_pool_add(pool, sizeof pool);
    CHECK(rp_draw_test_ubf_cap() == 1024);
    run_ubf_draws_in_sub(pool, 600);
    CHECK(g_tfill_seq == 600);
    CHECK(g_tfill_takes == 0);

    // 再推 441 笔（总 1041 = 1024 + 17）：精确触发 17 次槽满代拷
    run_ubf_draws_in_sub(pool + 600 * 512, 441);
    CHECK(g_tfill_seq == 1041);
    CHECK(g_tfill_takes == 17);

    // 2) 回退档（nvk_bind_dq_headroom=0）：UBF_N=256，256+17=273 笔精确触发 17 次槽满代拷
    g_headroom_flag = 0;
    pass_fresh();
    g_big_arena_used = 0;
    g_buf_cpu_auto = 1;
    tfill_reset(1);
    nvn_be_pool_add(pool, sizeof pool);
    CHECK(rp_draw_test_ubf_cap() == 256);
    run_ubf_draws_in_sub(pool, 273);
    CHECK(g_tfill_seq == 273);
    CHECK(g_tfill_takes == 17);

    g_headroom_flag = INT_MIN;
    g_buf_cpu_auto = 0;
    tfill_reset(0);
    pass_fresh();
}

static void draw_one_c1(uint8_t *c1_data, uint32_t c1_len) {
    stream s = {0};
    q_env(&s);
    g_fprog.nent[1] = 1;
    g_fprog.ent[1][0].cls = NVN_GPU_RES_UBO;
    g_fprog.ent[1][0].src_kind = NVN_RB_C1;
    g_fprog.c1_ok = 2u;
    g_fprog.c1[1] = c1_data;
    g_fprog.c1_len[1] = c1_len;
    q_draw(&s);
    end(&s);
    submit1(&s);
    fake_complete(NVN_GPU_DONE_OK);
}

static void test_c1_prewarm_and_touch(void) {
    static _Alignas(16) uint8_t c1_data[256];
    memset(c1_data, 0x7A, sizeof c1_data);

    // 1) 默认开档：rp_draw_prewarm_c1 预建 1 块并把首 1 MiB 全部 256 页写 0 预触，二次调用幂等，首笔 C1 绘制 0 次新建
    g_headroom_flag = INT_MIN;
    g_pretouch_flag = INT_MIN;
    g_fill_sentinel_on_create = 1;
    g_last_created_buf = NULL;
    pass_fresh();
    g_big_arena_used = 0;
    g_buf_cpu_auto = 1;
    tfill_reset(0);
    const int creates0 = g_buf_creates;
    CHECK(rp_draw_prewarm_c1() == 1);
    CHECK(rp_draw_test_c1_prewarmed() == 1);
    CHECK(g_buf_creates == creates0 + 1);
    CHECK(g_last_created_buf != NULL && g_last_created_buf->cpu != NULL);
    int touched_pages = 0;
    for (size_t o = 0; o < (1u << 20); o += 4096) {
        if (g_last_created_buf->cpu[o] == 0) touched_pages++;
    }
    CHECK(touched_pages == 256);
    // 幂等二次调用不再新建
    CHECK(rp_draw_prewarm_c1() == 1);
    CHECK(g_buf_creates == creates0 + 1);
    // 首笔 C1 绘制直接复用预热 slab，不触发新 nvn_gpu_buf_create
    draw_one_c1(c1_data, sizeof c1_data);
    CHECK(g_buf_creates == creates0 + 1);
    CHECK(memcmp(g_last_created_buf->cpu, c1_data, sizeof c1_data) == 0);

    // 2) nvk_bind_dq_headroom=0：跳过预热，首笔绘制照常懒建
    g_headroom_flag = 0;
    pass_fresh();
    g_big_arena_used = 0;
    g_buf_cpu_auto = 1;
    const int creates1 = g_buf_creates;
    CHECK(rp_draw_prewarm_c1() == 0);
    CHECK(rp_draw_test_c1_prewarmed() == 0);
    CHECK(g_buf_creates == creates1);
    draw_one_c1(c1_data, sizeof c1_data);
    CHECK(g_buf_creates == creates1 + 1);

    // 3) nvk_stg_pretouch=0：同样跳过预热
    g_headroom_flag = 1;
    g_pretouch_flag = 0;
    pass_fresh();
    g_big_arena_used = 0;
    g_buf_cpu_auto = 1;
    CHECK(rp_draw_prewarm_c1() == 0);
    CHECK(rp_draw_test_c1_prewarmed() == 0);

    // 4) 预热期 OOM：返回 0 且不占零表名额，恢复后首笔 C1 绘制照常建 slab 成功
    g_headroom_flag = 1;
    g_pretouch_flag = 1;
    pass_fresh();
    g_big_arena_used = 0;
    g_buf_cpu_auto = 1;
    g_buf_fail_bytes = 1 << 20;   // 零表一块 1 MiB（main #2830 起；原单块 4 MiB）
    CHECK(rp_draw_prewarm_c1() == 0);
    CHECK(rp_draw_test_c1_prewarmed() == 0);
    g_buf_fail_bytes = 0;
    const int creates_oom = g_buf_creates;
    draw_one_c1(c1_data, sizeof c1_data);
    CHECK(g_buf_creates == creates_oom + 1);

    g_fill_sentinel_on_create = 0;
    g_headroom_flag = INT_MIN;
    g_pretouch_flag = INT_MIN;
    g_buf_cpu_auto = 0;
    pass_fresh();
}

static void test_hitch_dq_line(void) {
    pass_fresh();
    rp_present_reset();
    memset(g_acq_script, 0, sizeof g_acq_script);
    g_acq_i = 0;
    tex_t pt = mk_tex(701, 0, NVN_FORMAT_RGBA8, 64, 64, 1, 0);
    rp_present_set_surface(&g_fake_surf, 60);

    // 1) nvk_hitch_log=0：热路零投影、零调用 nvn_gpu_hitch_dq_take
    g_hitch_log_flag = 0;
    rp_fr_perf_test_reset();
    rp_present_test_hitch_reset();
    g_hitch_dq_calls = g_hitch_dq_fmt0_calls = g_hitch_dq_fmt1_calls = 0;
    g_dq_log_count = 0;
    rp_perf_add(RP_PERF_UBO_FILL_STEAL_N, 12);
    rp_perf_add(RP_PERF_UBO_FILL_STEAL_B, 49152);
    uint64_t fr[RP_FR_N];
    rp_fr_perf_take(fr);
    CHECK(fr[RP_FR_UBF_STEAL_N] == 0);
    CHECK(fr[RP_FR_UBF_STEAL_B] == 0);
    g_test_now_ns = 5000000000ull;
    nvn_be_present(&pt, 1.0 / 30, NULL);
    g_test_now_ns += 100000000ull;   // +100ms
    nvn_be_present(&pt, 1.0 / 30, NULL);
    CHECK(g_hitch_dq_calls == 0);
    CHECK(g_dq_log_count == 0);

    // 2) nvk_hitch_log=1 + 门槛 15ms：正常帧调 format=0 清零不打印；长帧调 format=1 带上 steal 读数并打印「长帧绑定DQ：」
    g_hitch_log_flag = 1;
    g_hitch_ms_flag = 15;
    rp_fr_perf_test_reset();
    rp_present_test_hitch_reset();
    g_hitch_dq_calls = g_hitch_dq_fmt0_calls = g_hitch_dq_fmt1_calls = 0;
    g_hitch_dq_last_steal_n = g_hitch_dq_last_steal_b = 0;
    g_dq_log_count = 0;
    g_last_dq_log[0] = 0;

    // 起始帧建 g_gap_last，不计间隔
    g_test_now_ns = 10000000000ull;
    nvn_be_present(&pt, 1.0 / 30, NULL);
    // 正常短帧（10ms < 15ms）：应调 format=0 清零，不打印
    rp_perf_add(RP_PERF_UBO_FILL_STEAL_N, 5);
    rp_perf_add(RP_PERF_UBO_FILL_STEAL_B, 2048);
    g_test_now_ns += 10000000ull;
    nvn_be_present(&pt, 1.0 / 30, NULL);
    CHECK(g_hitch_dq_fmt0_calls == 1);
    CHECK(g_hitch_dq_fmt1_calls == 0);
    CHECK(g_dq_log_count == 0);

    // 长帧（25ms > 15ms）：仅带本帧 steal（7 笔 / 32768 字节，不混入上一短帧的 5 笔）
    rp_perf_add(RP_PERF_UBO_FILL_STEAL_N, 7);
    rp_perf_add(RP_PERF_UBO_FILL_STEAL_B, 32768);
    g_test_now_ns += 25000000ull;
    nvn_be_present(&pt, 1.0 / 30, NULL);
    CHECK(g_hitch_dq_fmt1_calls == 1);
    CHECK(g_hitch_dq_last_steal_n == 7);
    CHECK(g_hitch_dq_last_steal_b == 32768);
    CHECK(g_dq_log_count == 1);
    CHECK(strstr(g_last_dq_log, "ubf_steal=7(32KiB)") != NULL);

    rp_present_set_surface(NULL, 0);
    nvn_be_tex_release(&pt);
    g_hitch_log_flag = 0;
    rp_fr_perf_test_reset();
    rp_present_test_hitch_reset();
    pass_fresh();
    rp_present_reset();
}

int main(void) {
    test_ubf_headroom();
    test_c1_prewarm_and_touch();
    test_hitch_dq_line();
    if (g_fail) {
        fprintf(stderr, "【红】t_bind_dq_headroom：%d 项失败（共 %d 项检查）\n", g_fail, g_checks);
        return 1;
    }
    printf("✓ t_bind_dq_headroom：%d 项绿、0 项红\n", g_checks);
    return 0;
}
