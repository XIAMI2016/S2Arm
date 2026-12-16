// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 门禁间接：graphics/nvn/tests/tex_pre_mutation_test.py 编译并运行本单测。
// 跨局首用贴图双指纹验证预算预上传（rp_tex_pre.inc）全功能单测：
//   1. nvk_tex_pre=0 全关（保留既有 tex_pre.tsv、零指纹/录制/预上传/日志）
//   2. 录制触发（>=24 MiB 字节门槛 / >=40 ms 耗时门槛 / <64 KiB 过滤 / 2s 防抖 + 即时写盘 / stop_flush / age<3 老化）
//   3. nvk_tex_pre=2 仅录制不预上传
//   4. 候选过滤 + 双指纹校验 + 写入抖动拒预传 + 首次真用命中零重传 + 预传后 CPU 写自动脏重传语义等价
//   5. 预算截断（TP_MB=32 MiB / TP_MS=3.0 ms）+ 长帧跳过 + 本帧同步首传>=16 MiB 跳过
//   6. 内存余量守卫暂停与恢复（avail < need + margin）
//   7. 60% 命中止损（TP_AGE=120s, TP_JUDGE=256 MiB）正反双例
//   8. 生命周期防 UAF（Finalize / pool_del+magic=0 / post-commit 失败回滚重传）
//   9. 诊断开关（nvk_tex_pre_diag=0 零噪声 vs =1 周期+退局汇总）
#define main replay_fixture_main
#define nvn_plat_flag fixture_plat_flag
#define nvn_plat_dir fixture_plat_dir
#define nvn_plat_log fixture_plat_log
#define nvn_gpu_tex_upload fixture_gpu_tex_upload
#define nvn_gpu_cmd_commit fixture_gpu_cmd_commit
#include "t_nvn_replay.c"
#undef nvn_gpu_cmd_commit
#undef nvn_gpu_tex_upload
#undef nvn_plat_log
#undef nvn_plat_dir
#undef nvn_plat_flag
#undef main

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_tp_flag_mode = 1;
static int g_tp_flag_diag = 0;
static char g_tp_dir[512];
static uint64_t g_mock_now_ns = 10000000000ull; // 10s
static uint64_t g_upload_advance_ns = 0;
static int g_mock_mem_on = 0;
static uint64_t g_mock_mem_avail = 0;
static uint64_t g_mock_mem_margin = 0;
static int g_fail_next_commit = 0;
static uint64_t g_diag_logs = 0, g_diag_summary_logs = 0;
static uint8_t g_last_up_sample[16];
static uint64_t g_last_up_bytes = 0;
static uint64_t g_up_calls = 0;

uint64_t rp_tex_pre_now_ns(void) { return g_mock_now_ns; }
int rp_tex_pre_mem_avail(uint64_t *avail_out, uint64_t *margin_out) {
    if (!g_mock_mem_on) return 0;
    *avail_out = g_mock_mem_avail;
    *margin_out = g_mock_mem_margin;
    return 1;
}

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_tex_pre")) return g_tp_flag_mode;
    if (!strcmp(name, "nvk_tex_pre_diag")) return g_tp_flag_diag;
    if (!strcmp(name, "nvk_tex_byte_equal")) return 0; // 避免大测试图占 64MB byte_cache
    return fixture_plat_flag(name, dflt);
}

const char *nvn_plat_dir(int which) {
    if (which == NVN_PLAT_DIR_CACHE) return g_tp_dir[0] ? g_tp_dir : NULL;
    return fixture_plat_dir(which);
}

void nvn_plat_log(int level, const char *cls, const char *text) {
    if (cls && !strcmp(cls, "tex-pre")) g_diag_logs++;
    if (cls && !strcmp(cls, "tex-pre-summary")) g_diag_summary_logs++;
    fixture_plat_log(level, cls, text);
}

void nvn_gpu_tex_upload(nvn_gpu_cmd c, nvn_gpu_tex t, uint32_t level, uint32_t layer,
                        const NVNcopyRegion *r, const void *src, uint64_t row_bytes, uint64_t image_bytes) {
    g_up_calls++;
    g_last_up_bytes = image_bytes;
    if (src && image_bytes >= sizeof g_last_up_sample) memcpy(g_last_up_sample, src, sizeof g_last_up_sample);
    g_mock_now_ns += g_upload_advance_ns;
    fixture_gpu_tex_upload(c, t, level, layer, r, src, row_bytes, image_bytes);
}

nvn_gpu_rc nvn_gpu_cmd_commit(nvn_gpu_cmd c, uint64_t signal, nvn_gpu_done_fn done, void *user, nvn_gpu_err *err) {
    if (g_fail_next_commit) {
        g_fail_next_commit = 0;
        if (err) {
            err->rc.code = NVN_GPU_E_DEVICE;
            snprintf(err->why, sizeof err->why, "injected commit fail");
        }
        return (nvn_gpu_rc){NVN_GPU_E_DEVICE};
    }
    return fixture_gpu_cmd_commit(c, signal, done, user, err);
}

static char *read_file_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    char *b = calloc(1, (size_t)sz + 1);
    if (!b) { fclose(f); return NULL; }
    size_t got = sz ? fread(b, 1, (size_t)sz, f) : 0;
    fclose(f);
    if (out_len) *out_len = got;
    return b;
}

static int count_tsv_entries(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char ln[256];
    int n = 0;
    while (fgets(ln, sizeof ln, f)) {
        if (ln[0] == '#' || ln[0] == '\n') continue;
        n++;
    }
    fclose(f);
    return n;
}

static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static void mk_fresh_dir(char *out, size_t cap) {
    char tmpl[] = "/tmp/s2a-tex-pre-XXXXXX";
    char *d = mkdtemp(tmpl);
    CHECK(d != NULL);
    snprintf(out, cap, "%s", d ? d : "");
}

static void rm_cache_dir(const char *dir) {
    if (!dir || !dir[0]) return;
    char p[600];
    snprintf(p, sizeof p, "%s/tex_pre.tsv", dir);
    unlink(p);
    snprintf(p, sizeof p, "%s/tex_pre.tsv.tmp", dir);
    unlink(p);
    rmdir(dir);
}

static void session_reset(int mode, int diag) {
    nvn_be_shutdown_session();
    g_tp_flag_mode = mode;
    g_tp_flag_diag = diag;
    g_upload_advance_ns = 0;
    g_mock_mem_on = 0;
    g_fail_next_commit = 0;
    g_diag_logs = 0;
    g_diag_summary_logs = 0;
    g_up_calls = 0;
    g_protects = 0;
    g_dirty_now = 1;
    g_dirty_written = 0;
    g_dirty_map = 1;
    nvn_be_set_frame(0);
}

// 在给定 pool 偏移创建一张带真实布局的 2D RGBA8 贴图（block-linear）
static tex_t make_pool_tex(pool_t *p, uint64_t ser, uint64_t off, uint32_t w, uint32_t h, uint8_t pat) {
    tex_t t;
    memset(&t, 0, sizeof t);
    t.magic = MAGIC('T', 'E', 'X', 0);
    t.d.target = NVN_TEXTURE_TARGET_2D;
    t.d.format = NVN_FORMAT_RGBA8;
    t.d.width = w;
    t.d.height = h;
    t.d.depth = 1;
    t.d.levels = 1;
    t.d.samples = 1;
    t.has_layout = 1;
    t.pool = p;
    t.off = (int64_t)off;
    t.mem = p->mem + off;
    t.serial = ser;
    nvn_tex_layout(&t.d, &t.L);
    CHECK(t.L.size > 0 && off + t.L.size <= p->size);
    if (pat) {
        memset(t.mem, pat, (size_t)t.L.size);
        t.mem[0] = (uint8_t)(pat ^ 0x5Au);
        t.mem[t.L.size - 1] = (uint8_t)(pat ^ 0xA5u);
    }
    return t;
}

static void do_empty_frame_tick(uint64_t frame, uint64_t step_ns) {
    g_mock_now_ns += step_ns;
    nvn_be_set_frame(frame);
    nvn_be_sub_begin();
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
}

// 1. nvk_tex_pre=0 全关：不修改既有 tex_pre.tsv、零录制/预上传/日志
static void t_mode0_off(void) {
    mk_fresh_dir(g_tp_dir, sizeof g_tp_dir);
    char tsv[600];
    snprintf(tsv, sizeof tsv, "%s/tex_pre.tsv", g_tp_dir);
    const char *sentinel = "# tex_pre v3: format w h depth levels target flags bytes fingerprint age\n"
                           "25 256 256 1 1 1 0 262144 123456789abcdef0 0\n";
    FILE *f = fopen(tsv, "wb");
    CHECK(f != NULL);
    fwrite(sentinel, 1, strlen(sentinel), f);
    fclose(f);

    session_reset(0, 1);
    const size_t psz = 32u << 20;
    uint8_t *mem = calloc(1, psz);
    CHECK(mem != NULL);
    pool_t pool = {.magic = MAGIC('P', 'O', 'O', 'L'), .mem = mem, .size = psz};
    nvn_be_pool_add(mem, psz);

    nvn_be_set_frame(1);
    nvn_be_sub_begin();
    for (int i = 0; i < 6; i++) {
        tex_t t = make_pool_tex(&pool, 100 + (uint64_t)i, (uint64_t)i * (4u << 20), 1024, 1024, (uint8_t)(0x10 + i));
        nvn_be_tex_init(&t);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) != NULL);
    }
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    rp_tex_pre_stop_flush();

    struct rp_tex_pre_stats st;
    rp_tex_pre_get_stats(&st);
    CHECK(st.mode == 0 && st.on == 0 && st.rec_frames == 0 && st.save_count == 0 && st.pre_n == 0 && st.polls == 0);
    CHECK(g_diag_logs == 0 && g_diag_summary_logs == 0);

    size_t len = 0;
    char *after = read_file_all(tsv, &len);
    CHECK(after != NULL && len == strlen(sentinel) && !memcmp(after, sentinel, len));
    free(after);

    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);
    nvn_be_shutdown_session();
    free(mem);
    rm_cache_dir(g_tp_dir);
}

// 2. 录制器：40ms 耗时门槛 + <16KiB 过滤 + 24MiB 字节门槛 + 2s 防抖 + 即时写盘 + stop_flush + age<3 老化
static void t_record_thresholds_debounce_and_aging(void) {
    mk_fresh_dir(g_tp_dir, sizeof g_tp_dir);
    char tsv[600], tmp[600];
    snprintf(tsv, sizeof tsv, "%s/tex_pre.tsv", g_tp_dir);
    snprintf(tmp, sizeof tmp, "%s/tex_pre.tsv.tmp", g_tp_dir);

    session_reset(1, 0);
    const size_t psz = 40u << 20;
    uint8_t *mem = calloc(1, psz);
    CHECK(mem != NULL);
    pool_t pool = {.magic = MAGIC('P', 'O', 'O', 'L'), .mem = mem, .size = psz};
    nvn_be_pool_add(mem, psz);

    // 帧 1：小帧（256 KiB, 1 ms）→ 不触发录制
    g_mock_now_ns = 10000000000ull;
    g_upload_advance_ns = 1000000ull;
    nvn_be_set_frame(1);
    nvn_be_sub_begin();
    tex_t t_small_frame = make_pool_tex(&pool, 200, 0, 256, 256, 0x21);
    nvn_be_tex_init(&t_small_frame);
    CHECK(rp_tex_resolve(&t_small_frame, &g_fake_cmd) != NULL);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    CHECK(!file_exists(tsv));

    // 帧 2：45ms 耗时触发 + 混入一张 <16KiB（32x32 RGBA8 = 4KiB）小图 + 一张 16KiB（64x64 RGBA8）+ 一张 256KiB 大图
    // 期望：立即原子落盘，过滤 <16KiB，保留 16KiB 与 256KiB 两张图，无残留 .tmp
    g_mock_now_ns += 16000000ull;
    g_upload_advance_ns = 45000000ull;
    nvn_be_set_frame(2);
    nvn_be_sub_begin();
    tex_t t_tiny = make_pool_tex(&pool, 201, 1u << 20, 32, 32, 0x22);
    CHECK(t_tiny.L.size < (16u << 10));
    tex_t t_keep16 = make_pool_tex(&pool, 203, (1u << 20) + (64u << 10), 64, 64, 0x24);
    CHECK(t_keep16.L.size == (16u << 10));
    tex_t t_keep = make_pool_tex(&pool, 202, 2u << 20, 256, 256, 0x23);
    nvn_be_tex_init(&t_tiny);
    nvn_be_tex_init(&t_keep16);
    nvn_be_tex_init(&t_keep);
    CHECK(rp_tex_resolve(&t_tiny, &g_fake_cmd) != NULL);
    CHECK(rp_tex_resolve(&t_keep16, &g_fake_cmd) != NULL);
    CHECK(rp_tex_resolve(&t_keep, &g_fake_cmd) != NULL);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();

    struct rp_tex_pre_stats st;
    rp_tex_pre_get_stats(&st);
    CHECK(st.rec_frames == 1 && st.save_count == 1 && st.saved_entries == 2);
    CHECK(file_exists(tsv) && !file_exists(tmp));
    CHECK(count_tsv_entries(tsv) == 2);

    // 帧 3（0.5s 后）：16 MiB（4 x 4 MiB）字节门槛触发，但在 2s 防抖期内不立即写盘
    g_upload_advance_ns = 100000ull;
    g_mock_now_ns += 500000000ull;
    nvn_be_set_frame(3);
    nvn_be_sub_begin();
    for (int i = 0; i < 4; i++) {
        tex_t t = make_pool_tex(&pool, 210 + (uint64_t)i, (4u << 20) + (uint64_t)i * (4u << 20), 1024, 1024, (uint8_t)(0x30 + i));
        nvn_be_tex_init(&t);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) != NULL);
    }
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    rp_tex_pre_get_stats(&st);
    CHECK(st.rec_frames == 2 && st.save_count == 1); // 防抖生效

    // 帧 4（再过 2.1s）：防抖期满，自动原子落盘（2 + 4 = 6 条）
    g_mock_now_ns += 2100000000ull;
    rp_tex_pre_frame_end();
    rp_tex_pre_get_stats(&st);
    CHECK(st.save_count == 2 && st.saved_entries == 6 && count_tsv_entries(tsv) == 6);

    // 跨局老化（age 0 → 1 → 2 → 丢弃）：连续 3 局未再见到这 6 条，同时每局录一条新图触发合并写盘
    for (int run = 0; run < 3; run++) {
        session_reset(2, 0); // mode=2 仅录制
        nvn_be_pool_add(mem, psz);
        g_mock_now_ns += 5000000000ull;
        g_upload_advance_ns = 26000000ull; // 26ms >= TP_BIG_NS(25ms)
        nvn_be_set_frame(1);
        nvn_be_sub_begin();
        tex_t tn = make_pool_tex(&pool, 300 + (uint64_t)run, 32u << 20, 256, 256, (uint8_t)(0x60 + run));
        nvn_be_tex_init(&tn);
        CHECK(rp_tex_resolve(&tn, &g_fake_cmd) != NULL);
        nvn_be_sub_commit();
        fake_complete(NVN_GPU_DONE_OK);
        rp_tex_pre_frame_end();
        rp_tex_pre_get_stats(&st);
        CHECK(st.pre_n == 0 && st.polls == 0); // mode=2 绝不预上传
        if (run == 0) CHECK(count_tsv_entries(tsv) == 7);      // 旧 6(age=1) + 新 1(age=0)
        else if (run == 1) CHECK(count_tsv_entries(tsv) == 8); // 旧 6(age=2) + run0(age=1) + 新 1(age=0)
        else CHECK(count_tsv_entries(tsv) == 3);               // 旧 6 满 age=3 淘汰，仅剩 run0(age=2)+run1(age=1)+run2(age=0)
        nvn_be_pool_del(mem);
        nvn_be_alias_drop_pool(&pool);
    }

    nvn_be_shutdown_session();
    free(mem);
    rm_cache_dir(g_tp_dir);
}

// 3. 候选过滤 + 双指纹稳定 + 写入抖动拒预传 + 首次真用零重传 + 预传后 CPU 写自动脏重传
static void t_double_fp_jitter_and_reupload_equiv(void) {
    mk_fresh_dir(g_tp_dir, sizeof g_tp_dir);
    const size_t psz = 8u << 20;
    uint8_t *mem = calloc(1, psz);
    CHECK(mem != NULL);
    pool_t pool = {.magic = MAGIC('P', 'O', 'O', 'L'), .mem = mem, .size = psz};

    // Run 1：录制 A（256x256 pat=0x41）和 B（256x256 pat=0x42）
    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    g_upload_advance_ns = 45000000ull;
    nvn_be_set_frame(1);
    nvn_be_sub_begin();
    tex_t a1 = make_pool_tex(&pool, 400, 0, 256, 256, 0x41);
    tex_t b1 = make_pool_tex(&pool, 401, 1u << 20, 256, 256, 0x42);
    nvn_be_tex_init(&a1);
    nvn_be_tex_init(&b1);
    CHECK(rp_tex_resolve(&a1, &g_fake_cmd) != NULL);
    CHECK(rp_tex_resolve(&b1, &g_fake_cmd) != NULL);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);

    // Run 2：启用预上传
    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 20000000000ull;

    // 未在清单里的不同尺寸纹理 U → 绝不入候选池
    tex_t u2 = make_pool_tex(&pool, 500, 2u << 20, 512, 256, 0x43);
    nvn_be_tex_init(&u2);
    struct rp_tex_pre_stats st;
    rp_tex_pre_get_stats(&st);
    CHECK(st.loaded == 2 && st.on == 1 && st.candidates == 0);

    // 注册 A（稳定）和 B（先匹配一次，再写入抖动）
    tex_t a2 = make_pool_tex(&pool, 501, 0, 256, 256, 0x41);
    tex_t b2 = make_pool_tex(&pool, 502, 1u << 20, 256, 256, 0x42);
    nvn_be_tex_init(&a2);
    nvn_be_tex_init(&b2);
    rp_tex_pre_get_stats(&st);
    CHECK(st.candidates == 2);

    // 帧 1：第 1 次轮询 → A/B 均 seen=1，但未满两次，pre_n 必须为 0
    do_empty_frame_tick(1, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 0 && st.polls >= 2);

    // 在第 2 次轮询前制造 B 写入抖动（改首字节）
    b2.mem[0] ^= 0xFFu;
    do_empty_frame_tick(2, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 1 && st.candidates == 1); // 只有稳定的 A 预上传了，抖动的 B 被拒！
    CHECK(g_protects > 0); // 预上传走正常 nvn_dirty_protect

    // B 恢复最终内容并稳定两帧 → 第 3 帧首次匹配（仍不传），第 4 帧第二次匹配预上传
    b2.mem[0] ^= 0xFFu;
    do_empty_frame_tick(3, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 1);
    do_empty_frame_tick(4, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 2 && st.candidates == 0);

    // 首次真实使用 A：零额外上传，hit_n == 1
    uint64_t up0 = rp_res_uploads();
    nvn_be_set_frame(5);
    nvn_be_sub_begin();
    CHECK(rp_tex_resolve(&a2, &g_fake_cmd) != NULL);
    CHECK(rp_res_uploads() == up0); // 零重传！
    rp_tex_pre_get_stats(&st);
    CHECK(st.hit_n == 1 && st.hit_bytes == a2.L.size);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);

    // 预上传后客体 CPU 改写 A 内容并推进脏代号 → 下次使用必须自动重传新字节（语义等价）
    memset(a2.mem, 0x99, (size_t)a2.L.size);
    g_dirty_written = g_dirty_now + 1;
    g_dirty_now += 2;
    nvn_be_set_frame(6);
    nvn_be_sub_begin();
    CHECK(rp_tex_resolve(&a2, &g_fake_cmd) != NULL);
    CHECK(rp_res_uploads() == up0 + 1);
    CHECK(g_last_up_sample[0] == 0x99 && g_last_up_sample[15] == 0x99);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);

    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);
    nvn_be_shutdown_session();
    free(mem);
    rm_cache_dir(g_tp_dir);
}

// 4. 预算截断（TP_MB=32 MiB & TP_MS=3.0 ms）+ 长帧跳过 + 同步首传 >=16 MiB 跳过 + 内存余量暂停/恢复
static void t_budget_guards_and_mem_headroom(void) {
    mk_fresh_dir(g_tp_dir, sizeof g_tp_dir);
    const size_t psz = 80u << 20;
    uint8_t *mem = calloc(1, psz);
    CHECK(mem != NULL);
    pool_t pool = {.magic = MAGIC('P', 'O', 'O', 'L'), .mem = mem, .size = psz};

    // Run 1：录制 3 张 16 MiB（2048x2048 RGBA8）+ 2 张 256 KiB（256x256 RGBA8）
    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    nvn_be_set_frame(1);
    nvn_be_sub_begin();
    for (int i = 0; i < 3; i++) {
        tex_t t = make_pool_tex(&pool, 600 + (uint64_t)i, (uint64_t)i * (16u << 20), 2048, 2048, (uint8_t)(0x51 + i));
        nvn_be_tex_init(&t);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) != NULL);
    }
    for (int i = 0; i < 2; i++) {
        tex_t t = make_pool_tex(&pool, 610 + (uint64_t)i, (48u << 20) + (uint64_t)i * (1u << 20), 256, 256, (uint8_t)(0x61 + i));
        nvn_be_tex_init(&t);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) != NULL);
    }
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);

    // Run 2A：测长帧跳过 + 内存暂停/恢复 + 32 MiB 截断
    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 30000000000ull;
    for (int i = 0; i < 3; i++) {
        tex_t t = make_pool_tex(&pool, 700 + (uint64_t)i, (uint64_t)i * (16u << 20), 2048, 2048, (uint8_t)(0x51 + i));
        nvn_be_tex_init(&t);
    }
    // 帧 1：首次轮询（EMA 稳在 ~33ms）
    do_empty_frame_tick(1, 16000000ull);
    // 帧 2：长帧（dt = 100ms > 1.4 * 33ms）→ 轮询晋升 3 张就绪，但跳过预上传！
    do_empty_frame_tick(2, 100000000ull);
    struct rp_tex_pre_stats st;
    rp_tex_pre_get_stats(&st);
    CHECK(st.ready == 3 && st.pre_n == 0);

    // 帧 3：内存余量不足（avail=512 MiB, margin=512 MiB → 不够 16 MiB + 512 MiB）→ 暂停并保留就绪队列
    g_mock_mem_on = 1;
    g_mock_mem_avail = 512ull << 20;
    g_mock_mem_margin = 512ull << 20;
    do_empty_frame_tick(3, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.ready == 3 && st.pre_n == 0 && st.mem_held_frames == 1);

    // 帧 4：恢复内存余量 → 按 TP_MB=32 MiB 截断：3 张 16 MiB 只传 2 张（32 MiB），第 3 张留到下一帧
    g_mock_mem_avail = 2048ull << 20;
    do_empty_frame_tick(4, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 2 && st.ready == 1);

    // 帧 5：本帧同步首传 >=16 MiB（传一张非清单的 16 MiB 图）→ 跳过剩余第 3 张预上传
    g_mock_now_ns += 16000000ull;
    nvn_be_set_frame(5);
    nvn_be_sub_begin();
    tex_t sync16 = make_pool_tex(&pool, 750, 56u << 20, 2048, 2048, 0x77);
    nvn_be_tex_init(&sync16);
    CHECK(rp_tex_resolve(&sync16, &g_fake_cmd) != NULL);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 2 && st.ready == 1);

    // 帧 6：正常安静帧 → 传完第 3 张
    do_empty_frame_tick(6, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 3 && st.ready == 0);

    // Run 2B：测 TP_MS=3.0 ms 时间预算截断（2 张 256 KiB，第 1 张上传耗时 4 ms → 第 2 张留到下一帧）
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);
    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 40000000000ull;
    for (int i = 0; i < 2; i++) {
        tex_t t = make_pool_tex(&pool, 800 + (uint64_t)i, (48u << 20) + (uint64_t)i * (1u << 20), 256, 256, (uint8_t)(0x61 + i));
        nvn_be_tex_init(&t);
    }
    do_empty_frame_tick(1, 16000000ull);
    g_upload_advance_ns = 4000000ull; // 4 ms > TP_MS (3.0 ms)
    do_empty_frame_tick(2, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 1 && st.ready == 1);
    do_empty_frame_tick(3, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 2 && st.ready == 0);

    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);
    nvn_be_shutdown_session();
    free(mem);
    rm_cache_dir(g_tp_dir);
}

// 5. 60% 命中止损（TP_AGE=120s, TP_JUDGE=256 MiB）：正例（<60% 停）与反例（>=60% 不停）
static void t_stoploss_60pct(void) {
    mk_fresh_dir(g_tp_dir, sizeof g_tp_dir);
    // 复用同一 16 MiB 缓冲：18 条 16 MiB 贴图（每张 2048x2048 RGBA8 = 16 MiB，总 288 MiB > 256 MiB）
    const size_t psz = 16u << 20;
    uint8_t *mem = calloc(1, psz);
    CHECK(mem != NULL);
    pool_t pool = {.magic = MAGIC('P', 'O', 'O', 'L'), .mem = mem, .size = psz};

    // 手写 v2 清单：同一 16 MiB 描述和指纹出现 18 次（模拟多张同规格同内容贴图）
    tex_t sample = make_pool_tex(&pool, 900, 0, 2048, 2048, 0x88);
    // 先用 Run 1（18 次单图）不现实，直接跑 2 张 16 MiB 录制取真实指纹，再扩写成 18 条
    session_reset(2, 0);
    nvn_be_pool_add(mem, psz);
    g_upload_advance_ns = 45000000ull;
    nvn_be_set_frame(1);
    nvn_be_sub_begin();
    nvn_be_tex_init(&sample);
    CHECK(rp_tex_resolve(&sample, &g_fake_cmd) != NULL);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);

    char tsv[600];
    snprintf(tsv, sizeof tsv, "%s/tex_pre.tsv", g_tp_dir);
    char *orig = read_file_all(tsv, NULL);
    CHECK(orig != NULL);
    char *line2 = strchr(orig, '\n');
    CHECK(line2 != NULL && line2[1] != '\0');
    line2++;
    FILE *fw = fopen(tsv, "wb");
    CHECK(fw != NULL);
    fprintf(fw, "# tex_pre v3: format w h depth levels target flags bytes fingerprint age\n");
    for (int i = 0; i < 18; i++) fputs(line2, fw);
    fclose(fw);
    free(orig);

    // 情形 A：预上传 17 x 16 MiB = 272 MiB，仅用 5 张 = 80 MiB（29.4% < 60%），过 121s → 触发止损！
    session_reset(1, 1);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 50000000000ull;
    tex_t ts[18];
    for (int i = 0; i < 17; i++) {
        ts[i] = make_pool_tex(&pool, 1000 + (uint64_t)i, 0, 2048, 2048, 0x88);
        nvn_be_tex_init(&ts[i]);
    }
    uint64_t fr = 1;
    // 预上传 17 张（每帧最多 2 张 = 32 MiB，10 帧全部传完）
    for (int k = 0; k < 12; k++) do_empty_frame_tick(fr++, 16000000ull);
    struct rp_tex_pre_stats st;
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 17 && st.stopped == 0);

    // 只真实使用 5 张
    nvn_be_set_frame(fr++);
    nvn_be_sub_begin();
    for (int i = 0; i < 5; i++) CHECK(rp_tex_resolve(&ts[i], &g_fake_cmd) != NULL);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);

    // 推进 121 秒 → 评判 272 MiB，命中 80 MiB (<60%) → stopped=1
    do_empty_frame_tick(fr++, 121000000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.stopped == 1);
    CHECK(g_diag_logs >= 1); // diag=1 时 stopped 打诊断行

    // 止损后新注册第 18 张不再入候选、不再预上传
    ts[17] = make_pool_tex(&pool, 1017, 0, 2048, 2048, 0x88);
    nvn_be_tex_init(&ts[17]);
    do_empty_frame_tick(fr++, 16000000ull);
    do_empty_frame_tick(fr++, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 17 && st.candidates == 0);
    rp_tex_pre_stop_flush();
    CHECK(g_diag_summary_logs == 1);
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);

    // 情形 B（反例）：预上传 17 张，真实使用 11 张（64.7% >= 60%），过 121s → 不止损！
    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 200000000000ull;
    for (int i = 0; i < 17; i++) {
        ts[i] = make_pool_tex(&pool, 1100 + (uint64_t)i, 0, 2048, 2048, 0x88);
        nvn_be_tex_init(&ts[i]);
    }
    fr = 1;
    for (int k = 0; k < 12; k++) do_empty_frame_tick(fr++, 16000000ull);
    nvn_be_set_frame(fr++);
    nvn_be_sub_begin();
    for (int i = 0; i < 11; i++) CHECK(rp_tex_resolve(&ts[i], &g_fake_cmd) != NULL);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    do_empty_frame_tick(fr++, 121000000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.stopped == 0 && st.hit_n == 11);
    CHECK(g_diag_logs == 0 && g_diag_summary_logs == 0); // diag=0 零噪声

    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);
    nvn_be_shutdown_session();
    free(mem);
    rm_cache_dir(g_tp_dir);
}

// 6. 生命周期防 UAF（Finalize / pool_del+magic=0）与 post-commit 提交失败回滚重传
static void t_lifecycle_and_commit_abort(void) {
    mk_fresh_dir(g_tp_dir, sizeof g_tp_dir);
    const size_t psz = 4u << 20;
    uint8_t *mem = calloc(1, psz);
    CHECK(mem != NULL);
    pool_t pool = {.magic = MAGIC('P', 'O', 'O', 'L'), .mem = mem, .size = psz};

    // Run 1：录 3 张 256 KiB
    session_reset(2, 0);
    nvn_be_pool_add(mem, psz);
    g_upload_advance_ns = 45000000ull;
    nvn_be_set_frame(1);
    nvn_be_sub_begin();
    for (int i = 0; i < 3; i++) {
        tex_t t = make_pool_tex(&pool, 1200 + (uint64_t)i, (uint64_t)i * (512u << 10), 256, 256, (uint8_t)(0xA1 + i));
        nvn_be_tex_init(&t);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) != NULL);
    }
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);

    // Run 2：A 在轮询前 Finalize；B 在第 2 次轮询后提交失败回滚；C 的池被注销并置 magic=0
    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 60000000000ull;
    tex_t a = make_pool_tex(&pool, 1300, 0, 256, 256, 0xA1);
    tex_t b = make_pool_tex(&pool, 1301, 512u << 10, 256, 256, 0xA2);
    nvn_be_tex_init(&a);
    nvn_be_tex_init(&b);
    nvn_be_tex_release(&a); // Finalize A

    do_empty_frame_tick(1, 16000000ull);
    struct rp_tex_pre_stats st;
    rp_tex_pre_get_stats(&st);
    CHECK(st.candidates == 1); // A 已丢弃，只剩 B

    // 注入第 2 次提交（即 post-commit 旁路段）失败：先正常 commit 主段，再让旁路段失败
    // 主段先走一次，我们在 sub_commit 内部无法直接分两次；因此给主段留正常提交，在 B 即将预上传时手动验证失败回滚：
    // 做法：帧 2 设 g_fail_next_commit 不可区分主/旁，改为在帧 2 长帧先让 B 进 ready，帧 3 直接在主段后失败
    // 实际上：帧 2 长帧 → B 进 ready 且主段成功；帧 3 用自定义检查：g_fail_next_commit=1 时主段失败则 ok=0 不进 pre_tick，
    // 所以我们用单独计数：第 2 次 commit 失败！
    do_empty_frame_tick(2, 100000000ull); // 长帧：B 晋升 ready，主段成功，未预上传
    rp_tex_pre_get_stats(&st);
    CHECK(st.ready == 1 && st.pre_n == 0);

    // 模拟 post-commit 旁路段失败：直接经 rp_tex_pre_tick 外部不调主段，或设帧号推进直接调 rp_tex_pre_tick
    g_mock_now_ns += 16000000ull;
    nvn_be_set_frame(3);
    g_fail_next_commit = 1;
    rp_tex_pre_tick();
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 0 && st.pre_bytes == 0); // 回滚清零！

    // B 之后真用：因已回滚 uploaded=0/check_dirty=1，必须正常重新上传
    uint64_t up0 = rp_res_uploads();
    nvn_be_set_frame(4);
    nvn_be_sub_begin();
    CHECK(rp_tex_resolve(&b, &g_fake_cmd) != NULL);
    CHECK(rp_res_uploads() == up0 + 1);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);

    // C 注册后其池销毁 + magic 清零 → 轮询直接安全丢弃，零 UAF
    tex_t c = make_pool_tex(&pool, 1302, 1024u << 10, 256, 256, 0xA3);
    nvn_be_tex_init(&c);
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);
    pool.magic = 0;
    do_empty_frame_tick(5, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.candidates == 0 && st.pre_n == 0);

    nvn_be_shutdown_session();
    free(mem);
    rm_cache_dir(g_tp_dir);
}

// 7. FIFO 环形队列防饿死（>TP_POLL=128 的 201 候选）+ seen==1 次帧复核 + longf 扣自身预传 + ready>=32 突增 6ms 预算
static void t_fifo_no_starvation_surge_and_self_longf(void) {
    mk_fresh_dir(g_tp_dir, sizeof g_tp_dir);
    const size_t psz = 2u << 20;
    uint8_t *mem = calloc(1, psz);
    CHECK(mem != NULL);
    pool_t pool = {.magic = MAGIC('P', 'O', 'O', 'L'), .mem = mem, .size = psz};

    // Part A：201 候选（> TP_POLL=128）全部进入主 FIFO 环后，把位于队前部（index 10）的目标贴图写为已录指纹
    // 期望：FIFO 队头轮询第 1 帧即扫到并进 seen==1 优先队列，次帧即刻完成双指纹确认并预上传；旧尾交换会永久饿死 index 0..72
    session_reset(2, 0);
    nvn_be_pool_add(mem, psz);
    g_upload_advance_ns = 45000000ull;
    nvn_be_set_frame(1);
    nvn_be_sub_begin();
    tex_t rec_t = make_pool_tex(&pool, 1400, 0, 256, 256, 0xD1);
    nvn_be_tex_init(&rec_t);
    CHECK(rp_tex_resolve(&rec_t, &g_fake_cmd) != NULL);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);

    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 70000000000ull;
    // 槽 0 (0..256KiB) 放干扰字节 0x11；槽 1 (512KiB..768KiB) 为目标贴图（初始也填干扰字节 0x22，落入主环后再填入 0xD1）
    memset(mem, 0x11, 256u << 10);
    memset(mem + (512u << 10), 0x22, 256u << 10);
    tex_t cands[201];
    for (int i = 0; i < 201; i++) {
        const uint64_t off = (i == 10) ? (512u << 10) : 0ull;
        cands[i] = make_pool_tex(&pool, 1500 + (uint64_t)i, off, 256, 256, (i == 10) ? 0x22 : 0x11);
        nvn_be_tex_init(&cands[i]);
    }
    // 2 帧把 201 个候选全部从 new 队列扫入主 FIFO 环（2 * 128 = 256 >= 201）
    do_empty_frame_tick(1, 16000000ull);
    do_empty_frame_tick(2, 16000000ull);
    struct rp_tex_pre_stats st;
    rp_tex_pre_get_stats(&st);
    CHECK(st.candidates == 201 && st.pre_n == 0);

    // 写入目标贴图（index 10）的真实内容（同 Run 1 录制字节）
    tex_t ref_fill = make_pool_tex(&pool, 1510, 512u << 10, 256, 256, 0xD1);
    (void)ref_fill;
    // 帧 3-4：FIFO 环依次滚过全部 201 项，帧 4 命中 index 10 → 移入 seen==1 优先队列（仍未满 2 次，pre_n == 0）
    do_empty_frame_tick(3, 16000000ull);
    do_empty_frame_tick(4, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 0);
    // 帧 5：seen==1 优先队列次帧立刻复核 index 10（无需再等整圈）→ 完成双指纹预上传！
    do_empty_frame_tick(5, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 1 && st.candidates == 200);
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);

    // Part B：longf 扣除上一帧自身预传耗时 + ready >= 32 突增 6.0 ms 预算
    char tsv[600];
    snprintf(tsv, sizeof tsv, "%s/tex_pre.tsv", g_tp_dir);
    char *orig = read_file_all(tsv, NULL);
    CHECK(orig != NULL);
    char *line2 = strchr(orig, '\n');
    CHECK(line2 != NULL && line2[1] != '\0');
    line2++;
    FILE *fw = fopen(tsv, "wb");
    CHECK(fw != NULL);
    fprintf(fw, "# tex_pre v3: format w h depth levels target flags bytes fingerprint age\n");
    for (int i = 0; i < 40; i++) fputs(line2, fw);
    fclose(fw);
    free(orig);

    // B1：单张大耗时预传（40 ms）后，紧邻下一帧常规间隔 16 ms（raw_dt=56 ms > 1.4*33.3 ms）不应自我误判为 longf
    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 90000000000ull;
    tex_t pair[2];
    for (int i = 0; i < 2; i++) {
        pair[i] = make_pool_tex(&pool, 1800 + (uint64_t)i, 0, 256, 256, 0xD1);
        nvn_be_tex_init(&pair[i]);
    }
    do_empty_frame_tick(1, 16000000ull);
    g_upload_advance_ns = 40000000ull; // 单张预传耗 40 ms → 本帧只传 1 张，留 1 张在 ready
    do_empty_frame_tick(2, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 1 && st.ready == 1);
    // 下一帧：raw_dt = 40ms(上帧预传) + 16ms(本帧间隔) = 56ms，扣除自身预传 40ms 后 eff_dt=16ms，立刻预传第 2 张！
    g_upload_advance_ns = 500000ull;
    do_empty_frame_tick(3, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 2 && st.ready == 0);
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);

    // B2：ready >= 32 突增期预算放宽至 6.0 ms（每张 2.0 ms 时，单帧传 3 张 = 6.0 ms，而非稳态 3.0 ms 仅传 2 张）
    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 120000000000ull;
    tex_t surge[36];
    for (int i = 0; i < 36; i++) {
        surge[i] = make_pool_tex(&pool, 1900 + (uint64_t)i, 0, 256, 256, 0xD1);
        nvn_be_tex_init(&surge[i]);
    }
    do_empty_frame_tick(1, 16000000ull);
    do_empty_frame_tick(2, 100000000ull); // 长帧：36 张全进 ready，暂不预传
    rp_tex_pre_get_stats(&st);
    CHECK(st.ready == 36 && st.pre_n == 0);
    g_upload_advance_ns = 2000000ull; // 每张 2.0 ms：突增 6.0 ms 预算下可传 3 张（0->2->4->6ms 停）
    do_empty_frame_tick(3, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 3 && st.ready == 33);

    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);
    nvn_be_shutdown_session();
    free(mem);
    rm_cache_dir(g_tp_dir);
}

// 8. Step 2D1b：v2 旧清单自动忽略重建 + 尾 4 KiB 填充免疫 / 中段 4 KiB 敏感 + 热冷双环退避 + 16 MiB / 25 ms 门槛
static void t_2d1b_mid_fp_cold_ring_and_thresholds(void) {
    mk_fresh_dir(g_tp_dir, sizeof g_tp_dir);
    char tsv[600];
    snprintf(tsv, sizeof tsv, "%s/tex_pre.tsv", g_tp_dir);

    // Part A：旧 v2 清单必须自动忽略（loaded==0, on==0），不混用旧尾哈希
    {
        FILE *f = fopen(tsv, "wb");
        CHECK(f != NULL);
        fprintf(f, "# tex_pre v2: format w h depth levels target flags bytes fingerprint age\n"
                   "25 256 256 1 1 1 0 262144 123456789abcdef0 0\n");
        fclose(f);
        session_reset(1, 0);
        do_empty_frame_tick(1, 16000000ull);
        struct rp_tex_pre_stats st;
        rp_tex_pre_get_stats(&st);
        CHECK(st.loaded == 0 && st.on == 0);
        nvn_be_shutdown_session();
    }

    // Part B：尾 4 KiB GOB 填充脏字节不影响指纹命中；中段 4 KiB 改写必拒预上传
    const size_t psz = 20u << 20;
    uint8_t *mem = calloc(1, psz);
    CHECK(mem != NULL);
    pool_t pool = {.magic = MAGIC('P', 'O', 'O', 'L'), .mem = mem, .size = psz};

    session_reset(2, 0);
    nvn_be_pool_add(mem, psz);
    g_upload_advance_ns = 30000000ull; // >= 25ms
    nvn_be_set_frame(1);
    nvn_be_sub_begin();
    tex_t r1 = make_pool_tex(&pool, 2100, 0, 256, 256, 0xE1);
    tex_t r2 = make_pool_tex(&pool, 2101, 512u << 10, 256, 256, 0xE2);
    nvn_be_tex_init(&r1);
    nvn_be_tex_init(&r2);
    CHECK(rp_tex_resolve(&r1, &g_fake_cmd) != NULL);
    CHECK(rp_tex_resolve(&r2, &g_fake_cmd) != NULL);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    // 确认落盘头为 # tex_pre v3
    char *saved_txt = read_file_all(tsv, NULL);
    CHECK(saved_txt != NULL && !strncmp(saved_txt, "# tex_pre v3", 12));
    free(saved_txt);
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);

    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 150000000000ull;
    tex_t tail_dirty = make_pool_tex(&pool, 2200, 0, 256, 256, 0xE1);
    tex_t mid_dirty = make_pool_tex(&pool, 2201, 512u << 10, 256, 256, 0xE2);
    // 篡改 tail_dirty 末尾 4 KiB（模拟 Block-Linear 尾 GOB 未初始化残留噪点）→ 仍须命中预上传！
    memset(tail_dirty.mem + tail_dirty.L.size - 4096u, 0x5C, 4096u);
    // 篡改 mid_dirty 中段页对齐 4 KiB → 必须拒预上传！
    const uint64_t mid_off = (mid_dirty.L.size >> 1) & ~4095ull;
    mid_dirty.mem[mid_off + 17] ^= 0xFFu;
    nvn_be_tex_init(&tail_dirty);
    nvn_be_tex_init(&mid_dirty);
    do_empty_frame_tick(1, 16000000ull);
    do_empty_frame_tick(2, 16000000ull);
    struct rp_tex_pre_stats st;
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 1 && st.candidates == 1); // 仅 tail_dirty 命中预上传，mid_dirty 被拒
    // 明确验证是 tail_dirty 命中预上传（零额外上传），而 mid_dirty 未被预上传（首次真用必须走前台上传）
    const uint64_t up_b0 = rp_res_uploads();
    nvn_be_set_frame(3);
    nvn_be_sub_begin();
    CHECK(rp_tex_resolve(&tail_dirty, &g_fake_cmd) != NULL);
    CHECK(rp_res_uploads() == up_b0); // tail_dirty 必须命中预上传！
    CHECK(rp_tex_resolve(&mid_dirty, &g_fake_cmd) != NULL);
    CHECK(rp_res_uploads() == up_b0 + 1); // mid_dirty 必须未预上传、走前台首传！
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);

    // Part C：热/冷双环退避：240 个静态僵尸候选沉入冷环后，安静帧每帧轮询 <=8 且新流式图 <=2 帧命中预上传
    session_reset(1, 0);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 170000000000ull;
    tex_t zombies[240];
    for (int i = 0; i < 240; i++) {
        zombies[i] = make_pool_tex(&pool, 2300 + (uint64_t)i, 1u << 20, 256, 256, 0x33); // 非清单指纹
        nvn_be_tex_init(&zombies[i]);
    }
    uint64_t fr = 1;
    // 跑足够帧让 240 僵尸连续 miss >= 16 全部沉入冷环（240/128 ≈ 1.9 帧/轮，18 轮 ≈ 35 帧）
    for (int k = 0; k < 50; k++) do_empty_frame_tick(fr++, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK(st.cold_candidates == 240 && st.candidates == 240 && st.pre_n == 0);
    // 安静帧冷环限抽 TP_COLD_POLL=8：连续 5 帧总轮询增量 <= 40（无冷环退避会高达 5*128=640）
    const uint64_t polls0 = st.polls;
    for (int k = 0; k < 5; k++) do_empty_frame_tick(fr++, 16000000ull);
    rp_tex_pre_get_stats(&st);
    CHECK((st.polls - polls0) <= 40);

    // 新登记流式图 S（初始内容未解压完 → 首轮 miss 落入热环），随后写入最终内容 → 仅需 2 帧即完成预上传！
    tex_t stream_t = make_pool_tex(&pool, 2700, 0, 256, 256, 0x77);
    nvn_be_tex_init(&stream_t);
    do_empty_frame_tick(fr++, 16000000ull); // new 队列首轮 miss → 进入热环
    (void)make_pool_tex(&pool, 2700, 0, 256, 256, 0xE1); // 后台解压完成，填入匹配清单的内容
    do_empty_frame_tick(fr++, 16000000ull); // 热环 1 帧即扫到 → seen=1
    do_empty_frame_tick(fr++, 16000000ull); // 次帧复核 → 完成双指纹预上传！
    rp_tex_pre_get_stats(&st);
    CHECK(st.pre_n == 1 && st.cold_candidates == 240);
    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);

    // Part D：12 MiB / 20 ms 均不触发录制；16 MiB / 26 ms 各自触发录制
    rm_cache_dir(g_tp_dir);
    mk_fresh_dir(g_tp_dir, sizeof g_tp_dir);
    snprintf(tsv, sizeof tsv, "%s/tex_pre.tsv", g_tp_dir);
    session_reset(2, 0);
    nvn_be_pool_add(mem, psz);
    g_mock_now_ns = 190000000000ull;
    g_upload_advance_ns = 100000ull; // 0.1ms/张
    // 12 MiB（3 x 4 MiB）不触发
    nvn_be_set_frame(1);
    nvn_be_sub_begin();
    for (int i = 0; i < 3; i++) {
        tex_t t = make_pool_tex(&pool, 2800 + (uint64_t)i, (uint64_t)i * (4u << 20), 1024, 1024, (uint8_t)(0xB1 + i));
        nvn_be_tex_init(&t);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) != NULL);
    }
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    rp_tex_pre_get_stats(&st);
    CHECK(st.rec_frames == 0 && !file_exists(tsv));

    // 20 ms 单图不触发（< 25 ms）
    g_upload_advance_ns = 20000000ull;
    nvn_be_set_frame(2);
    nvn_be_sub_begin();
    tex_t t20 = make_pool_tex(&pool, 2810, 12u << 20, 256, 256, 0xB9);
    nvn_be_tex_init(&t20);
    CHECK(rp_tex_resolve(&t20, &g_fake_cmd) != NULL);
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    rp_tex_pre_get_stats(&st);
    CHECK(st.rec_frames == 0 && !file_exists(tsv));

    // 16 MiB（4 x 4 MiB，仅 0.4ms）立即触发录制！
    g_upload_advance_ns = 100000ull;
    nvn_be_set_frame(3);
    nvn_be_sub_begin();
    for (int i = 0; i < 4; i++) {
        tex_t t = make_pool_tex(&pool, 2820 + (uint64_t)i, (uint64_t)i * (4u << 20), 1024, 1024, (uint8_t)(0xC1 + i));
        nvn_be_tex_init(&t);
        CHECK(rp_tex_resolve(&t, &g_fake_cmd) != NULL);
    }
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    rp_tex_pre_frame_end();
    rp_tex_pre_get_stats(&st);
    CHECK(st.rec_frames == 1 && st.saved_entries == 4 && file_exists(tsv));

    nvn_be_pool_del(mem);
    nvn_be_alias_drop_pool(&pool);
    nvn_be_shutdown_session();
    free(mem);
    rm_cache_dir(g_tp_dir);
}

int main(void) {
    t_mode0_off();
    t_record_thresholds_debounce_and_aging();
    t_double_fp_jitter_and_reupload_equiv();
    t_budget_guards_and_mem_headroom();
    t_stoploss_60pct();
    t_lifecycle_and_commit_abort();
    t_fifo_no_starvation_surge_and_self_longf();
    t_2d1b_mid_fp_cold_ring_and_thresholds();
    printf("%s t_nvn_tex_pre：%d 项检查，%d 项红\n", g_fail ? "✗" : "✓", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
