// 程序预热清单的宿主回归（nvn_vk_prog_warm.c）：纯逻辑 + 文件层，无 GPU。
// 覆盖：首次无文件 / 记录去重与 uses / 有界淘汰最冷（含缺省上限 8192）/ uses 热点排序 / 落盘→读回逐字段一致（含 c1）/
//       坏文件整份拒绝（magic·版本·条目大小·条数·长度·FNV·截断）/ 换设备 / 换 ABI / 换闭包都照收、身份按本机重算/
//       合法条目容量过滤 / 落盘没变化不重写 / 统计记账 / reset / 旧版文件落盘后删 / 规范输入缺 / 不符的 note 不记。
// 期望值不来自被测实现：uses 与淘汰结果按测试自己构造的顺序手算，文件长度按格式手算
//   （92 + Σ(112 + 各有效阶段 c1 补齐到 4 + 4 + 存盘形式规范输入补齐到 4) + 8；存盘形式的长度由夹具用编码器算）。
// 换闭包后的身份逐字节核对在 nvn_vk_warm_reident_test.c（连管线清单一起）。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1   // mkdtemp / st_mtim 在严格 -std=c11 下也要可见
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "nvn_vk_prog_warm.h"
#include "nvn_plat.h"
#include "direct/compile_request.h"
#include "../../runtime/src/s2a_sha256.h"
#include "prog_warm_input_fixture.h"
#ifdef __APPLE__   // 文件修改时间字段：Linux / 安卓是 st_mtim，苹果是 st_mtimespec（宿主测试在 macOS 上也编）
#define S2A_ST_MTIM st_mtimespec
#else
#define S2A_ST_MTIM st_mtim
#endif

static int checks, failures;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; fprintf(stderr, "FAIL: "); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

// ---- 平台替身：缓存目录、调试开关、日志 ----
static char g_dir[512];
static int g_warm_max = -1;
static int g_compute_warm = -1;
// profile 原文照真机形状：闭包与 profileHash 都在里面（换闭包时两者一起变，设备能力 caps 不变）
static char g_profile[512];
static char g_closure[64] = "closure-A";
static char g_caps[32] = "caps-A";
static const char *cur_profile(void) {
    uint8_t h[32]; char both[128]; snprintf(both, sizeof both, "%s|%s", g_closure, g_caps); fx_sha(both, strlen(both), h);
    char hx[17]; for (int i = 0; i < 8; i++) snprintf(hx + 2 * i, 3, "%02x", h[i]);
    snprintf(g_profile, sizeof g_profile, "{\"schema\":\"s2a-direct-profile-v1\",\"profileHash\":\"sha256-%s\",\"translatorClosure\":\"%s\",\"caps\":\"%s\"}",
             hx, g_closure, g_caps);
    return g_profile;
}
static int32_t g_abi = 7;
static char g_last_red[512], g_last_warn[512], g_last_info[2048];
const char *nvn_plat_dir(int which) { return which == NVN_PLAT_DIR_CACHE && g_dir[0] ? g_dir : NULL; }
int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_warm_max")) return g_warm_max >= 0 ? g_warm_max : dflt;
    if (!strcmp(name, "nvk_compute_warm")) return g_compute_warm >= 0 ? g_compute_warm : dflt;
    return dflt;
}
void nvn_plat_log(int level, const char *cls, const char *text) {
    (void)cls;
    if (level == NVN_PLAT_LOG_RED) snprintf(g_last_red, sizeof g_last_red, "%s", text);
    if (level == NVN_PLAT_LOG_WARN) snprintf(g_last_warn, sizeof g_last_warn, "%s", text);
    snprintf(g_last_info, sizeof g_last_info, "%s", text);
}
int s2a_direct_provider_compile_context(struct s2a_direct_compile_context *out) {
    if (!g_closure[0]) return -1;
    memset(out, 0, sizeof *out);
    cur_profile();
    out->session = 1; out->generation = 1; out->profile_json = g_profile; out->profile_bytes = strlen(g_profile);
    out->direct_abi = (uint32_t)g_abi; out->translator_closure = g_closure;
    return 0;
}

// ---- 夹具 ----
// 身份 = SHA-256(按本局闭包 / profile 编码的规范输入)，原文随记录带上（同 nvk_shader.c 的调用方）。
static void rec_bind_input(struct nvk_prog_rec *r, uint32_t n) {
    r->input = fx_input_dup(n, r->stage_mask, (const uint8_t (*)[8])r->keys, g_closure, cur_profile(), g_abi, &r->input_len);
    fx_identity(n, r->stage_mask, (const uint8_t (*)[8])r->keys, g_closure, cur_profile(), g_abi, r->identity);
}
static struct nvk_prog_rec mkrec(int n, uint32_t mask) {
    struct nvk_prog_rec r;
    memset(&r, 0, sizeof r);
    r.stage_mask = mask;
    for (int i = 0; i < NVK_PROG_REC_STAGES; i++)
        for (int b = 0; b < 8; b++) r.keys[i][b] = (uint8_t)(n * 7 + i * 3 + b);
    rec_bind_input(&r, (uint32_t)n);
    r.c1_ok = (uint8_t)(mask == 32u ? 1u : mask);
    static uint8_t c1tab[256][NVK_PROG_REC_STAGES][NVK_PROG_REC_C1_MIN];   // c1 内容只随 (n*3+i) 的低 8 位变：按 n 的低 8 位共用一份
    for (int i = 0; i < NVK_PROG_REC_STAGES; i++) {
        uint8_t *c = c1tab[n & 255][i]; memset(c, (uint8_t)(n * 3 + i), NVK_PROG_REC_C1_MIN);
        if (r.c1_ok & (1u << i)) { r.c1[i] = c; r.c1_len[i] = NVK_PROG_REC_C1_MIN; }
    }
    return r;
}
// near=-w（深度模式 = 1）的记录：规范输入换成深度模式置位的编码，身份随之重算；input 由调用方 free。
static struct nvk_prog_rec mkrec_neg1(int n) {
    struct nvk_prog_rec r = mkrec(n, 3);
    struct s2a_input_identity_decoded *dec = calloc(1, sizeof *dec);
    uint8_t *input = malloc(S2A_INPUT_IDENTITY_MAX);
    size_t len = 0;
    if (dec && input && !s2a_input_identity_decode(r.input, r.input_len, dec, NULL, 0)) {
        dec->gfx.has_depth_mode = dec->gfx.depth_mode = 1;
        if (s2a_input_identity_encode(&dec->id, input, S2A_INPUT_IDENTITY_MAX, &len)) len = 0;
    }
    free(dec);
    free((void *)r.input);
    r.input = len ? input : NULL;
    r.input_len = (uint32_t)len;
    if (!len) { free(input); return r; }
    s2a_sha256 h;
    s2a_sha256_init(&h);
    s2a_sha256_update(&h, input, len);
    s2a_sha256_final(&h, r.identity);
    return r;
}
static int rec_is(const struct nvk_prog_rec *r, int n) {
    struct nvk_prog_rec x = mkrec(n, r->stage_mask);
    return !memcmp(r->identity, x.identity, 32);
}
// 宽身份：缺省上限用例要上万个互不相同的身份。序号写进阶段 0 的键前 4 字节（小端，随记录落盘读回），身份照常由规范输入算。
static struct nvk_prog_rec mkwide(uint32_t n) {
    struct nvk_prog_rec r = mkrec(1, 1);
    memset(r.keys[0], 0x5a, 8);
    r.keys[0][0] = (uint8_t)n; r.keys[0][1] = (uint8_t)(n >> 8); r.keys[0][2] = (uint8_t)(n >> 16); r.keys[0][3] = (uint8_t)(n >> 24);
    free((void *)r.input);
    rec_bind_input(&r, 100000u + n);
    return r;
}
static uint32_t wide_of(const struct nvk_prog_rec *r) {
    return (uint32_t)r->keys[0][0] | (uint32_t)r->keys[0][1] << 8 | (uint32_t)r->keys[0][2] << 16 | (uint32_t)r->keys[0][3] << 24;
}
static int read_file(const char *path, uint8_t **out, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return -1; }
    uint8_t *b = (uint8_t *)malloc((size_t)n);
    if (!b) { fclose(f); return -1; }
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return -1; }
    fclose(f); *out = b; *len = (size_t)n;
    return 0;
}
static int write_file(const char *path, const uint8_t *buf, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int ok = fwrite(buf, 1, len, f) == len;
    fclose(f);
    return ok ? 0 : -1;
}
static void dir_reset(void) { g_warm_max = -1; nvk_prog_warm_reset(); }
static int exists(const char *path) { struct stat st; return stat(path, &st) == 0; }
// 一条掩码 3 的 mkrec 记录在文件里的字节数：112 + 两段 0x100 的 c1 + 4 + 存盘形式规范输入（闭包空串、profile 摘要置 0）补齐到 4
static size_t ent3(void) {
    struct nvk_prog_rec r = mkrec(1, 3);
    uint8_t b[S2A_INPUT_IDENTITY_MAX];
    size_t bl = fx_encode(1, 3, (const uint8_t (*)[8])r.keys, NULL, NULL, g_abi, b, sizeof b);
    return 112 + 0x200 + 4 + ((bl + 3) & ~(size_t)3);
}
static int load_now(void) { return nvk_prog_warm_load(); }
static void stats_now(struct nvk_prog_warm_stats *s) { nvk_prog_warm_stats(s); }

static int same_file(const char *file, const uint8_t *expected, size_t size) {
    uint8_t *got = NULL;
    size_t n = 0;
    int same = expected && read_file(file, &got, &n) == 0 && n == size && !memcmp(expected, got, n);
    free(got);
    return same;
}

static void check_note_proof(const char *file) {
    unlink(file);
    dir_reset();
    g_warm_max = 2;
    struct nvk_prog_rec a = mkrec(87, 3), b = mkrec(88, 3), c = mkrec(89, 3), got;
    struct nvk_prog_note_proof proof = {0}, old;
    struct nvk_prog_warm_stats stats;
    b.uses = UINT32_MAX - 1;
    a.uses = UINT32_MAX;
    a.lp_ok = b.lp_ok = 2;
    b.alias = 1;
    nvk_prog_warm_note(&b);
    CHECK(!nvk_prog_warm_prove(&proof, &b, a.identity), "missing representative forbids proof");
    nvk_prog_warm_note(&a);
    nvk_prog_warm_save();
    dir_reset();
    g_warm_max = 2;
    CHECK(load_now() == 2, "proof fixture reloads both known identities");
    CHECK(nvk_prog_warm_prove(&proof, &b, a.identity), "stable warm payload proves before its first note");
    CHECK(nvk_prog_warm_touch_proven(&proof, &b, a.identity), "proven use touches representative and variant");
    CHECK(nvk_prog_warm_touch_proven(&proof, &b, a.identity), "repeated proven use has the same effect");
    stats_now(&stats);
    CHECK(stats.recorded == 4 && nvk_prog_warm_save_periodic() == 0, "touches account for heat only");
    nvk_prog_warm_save();
    uint8_t *saved = NULL;
    size_t saved_len = 0;
    CHECK(read_file(file, &saved, &saved_len) == 0 && saved_len >= 92 + sizeof b.identity &&
          !memcmp(saved + 92, b.identity, sizeof b.identity),
          "variant touch follows representative in persisted recency order");
    free(saved);
    CHECK(load_now() == 2, "saved proven uses reload");
    CHECK(!nvk_prog_warm_touch_proven(&proof, &b, a.identity), "manifest merge invalidates an old proof");
    CHECK(nvk_prog_warm_take(&got) && rec_is(&got, 87) && got.uses == UINT32_MAX, "representative use saturates");
    CHECK(nvk_prog_warm_take_alias(&got) && rec_is(&got, 88) && got.uses == UINT32_MAX, "variant use saturates");
    CHECK(nvk_prog_warm_prove(&proof, &b, a.identity), "can prove freshly loaded variant");
    old = proof;
    struct nvk_prog_rec changed = b;
    changed.lp_ok = 0;
    nvk_prog_warm_note(&changed);
    CHECK(!nvk_prog_warm_touch_proven(&old, &b, a.identity), "LP metadata change invalidates proof");
    changed.lp_ok = b.lp_ok;
    nvk_prog_warm_note(&changed);
    CHECK(!nvk_prog_warm_touch_proven(&old, &b, a.identity), "metadata ABA invalidates proof");
    CHECK(nvk_prog_warm_prove(&proof, &b, a.identity), "restored metadata gets a fresh proof");
    nvk_prog_warm_note(&c);   // 淘汰变体，下一次 note 重用同一个槽
    nvk_prog_warm_note(&b);
    CHECK(!nvk_prog_warm_touch_proven(&proof, &b, a.identity), "slot reuse with identical identity invalidates proof");
    CHECK(nvk_prog_warm_prove(&proof, &b, a.identity), "record can prove after eviction and return");
    uint8_t c1[NVK_PROG_REC_C1_MIN];
    memset(c1, 0xa7, sizeof c1);
    changed.c1[1] = c1;
    changed.c1_ok = 1;
    CHECK(!nvk_prog_warm_prove(&old, &changed, a.identity), "missing C1 must fall back to source capture");
    changed.c1_ok = 3;
    nvk_prog_warm_note(&changed);
    CHECK(!nvk_prog_warm_touch_proven(&proof, &b, a.identity), "new resident C1 invalidates proof");
    CHECK(nvk_prog_warm_prove(&proof, &changed, a.identity), "new resident C1 can be proved");
    dir_reset();
    CHECK(!nvk_prog_warm_touch_proven(&proof, &changed, a.identity), "reset clears the proof");
    free((void *)a.input); free((void *)b.input); free((void *)c.input);
}

static void check_periodic_save(const char *file) {
    dir_reset();
    g_warm_max = 2;
    struct nvk_prog_rec a = mkrec(1, 3), b = mkrec(2, 3), c = mkrec(3, 3), got;
    nvk_prog_warm_note(&a);
    nvk_prog_warm_note(&b);
    CHECK(nvk_prog_warm_save_periodic() == 1, "periodic program save publishes new payload");
    uint8_t *before = NULL;
    size_t n = 0;
    CHECK(read_file(file, &before, &n) == 0, "new payload creates the program manifest");
    CHECK(nvk_prog_warm_touch(a.identity), "program touch hits");
    nvk_prog_warm_note(&a);   // 同样的阶段键、载荷和 c1，仅加热度
    CHECK(nvk_prog_warm_save_periodic() == 0 && same_file(file, before, n),
          "periodic program save skips heat and keeps the original file");

    char tmp[640];
    snprintf(tmp, sizeof tmp, "%s.tmp.%ld", file, (long)getpid());
    CHECK(mkdir(tmp, 0700) == 0, "obstruct program temp path");
    nvk_prog_warm_save();   // 收尾有热度要写，写失败后也只剩热度待存
    CHECK(same_file(file, before, n), "failed heat save preserves program manifest");
    CHECK(rmdir(tmp) == 0, "release program temp path");
    CHECK(nvk_prog_warm_save_periodic() == 0 && same_file(file, before, n),
          "failed heat save does not invent program payload dirty");
    nvk_prog_warm_save();
    CHECK(!same_file(file, before, n), "full program save retries the heat update");
    free(before);
    nvk_prog_warm_reset();
    g_warm_max = 2;
    CHECK(load_now() == 2 && nvk_prog_warm_take(&got) == 1 && rec_is(&got, 1) && got.uses == 3,
          "full program save persists the new heat order and use count");
    CHECK(got.texture_array_length == 4096 && got.sampler_array_length == 4096,
          "预热带还原编译请求里的两个池长");

    uint8_t c1[NVK_PROG_REC_C1_MIN];
    memset(c1, 0xb7, sizeof c1);
    a.c1[0] = c1;
    nvk_prog_warm_note(&a);
    CHECK(nvk_prog_warm_save_periodic() == 1, "changed bytes at the same c1 length trigger periodic save");
    nvk_prog_warm_reset();
    g_warm_max = 2;
    CHECK(load_now() == 2 && nvk_prog_warm_take(&got) == 1 && rec_is(&got, 1) && got.c1[0] &&
          got.c1[0][0] == 0xb7, "periodic program save persists the changed c1");
    nvk_prog_warm_note(&a);
    CHECK(nvk_prog_warm_save_periodic() == 0, "equal c1 from a caller snapshot does not change payload");

    before = NULL;
    CHECK(read_file(file, &before, &n) == 0, "read before program eviction");
    nvk_prog_warm_note(&c);
    CHECK(mkdir(tmp, 0700) == 0, "obstruct program eviction save");
    CHECK(nvk_prog_warm_save_periodic() == 0 && same_file(file, before, n),
          "failed program payload save preserves old file");
    CHECK(rmdir(tmp) == 0, "release program eviction save");
    CHECK(nvk_prog_warm_save_periodic() == 1 && !same_file(file, before, n),
          "program payload failure retries at the next period");
    CHECK(nvk_prog_warm_save_periodic() == 0, "successful program save clears dirty flags");
    free(before);
    nvk_prog_warm_reset();
    g_warm_max = 2;
    CHECK(load_now() == 2 && nvk_prog_warm_contains(a.identity) && nvk_prog_warm_contains(c.identity) &&
          !nvk_prog_warm_contains(b.identity), "periodic program save persists the eviction");
    free((void *)a.input);
    free((void *)b.input);
    free((void *)c.input);
    unlink(file);
}

int main(void) {
    char tmpl[] = "/tmp/nvk-prog-warm-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL, "temp dir");
    if (!dir) return 1;
    snprintf(g_dir, sizeof g_dir, "%s", dir);
    char file[600], legacy[600], legacy_c[600], legacy_v5[600];
    snprintf(file, sizeof file, "%s/programs-v6.bin", dir);   // 一款一份、固定名
    snprintf(legacy, sizeof legacy, "%s/programs-v1.bin", dir);
    snprintf(legacy_c, sizeof legacy_c, "%s/programs-v1-0123456789abcdef.bin", dir);
    snprintf(legacy_v5, sizeof legacy_v5, "%s/programs-v5.bin", dir);
    const size_t E3 = ent3(), H = 92;

    // 1) 首次没有文件：readiness 事实齐 → 0 条（不是失败），pending 0。
    {
        nvk_prog_warm_reset();
        CHECK(load_now() == 0, "new session without a manifest loads 0 entries");
        struct nvk_prog_warm_stats s; stats_now(&s);
        CHECK(s.loaded == 0 && s.rejected == 0, "empty manifest counts nothing");
        CHECK(nvk_prog_warm_pending() == 0, "empty manifest has nothing pending");
        CHECK(!nvk_prog_warm_contains(mkrec(1, 3).identity), "empty manifest contains nothing");
    }
    // 没有缓存目录 / 上下文没就绪：返回 -1（调度器重试），不是「没有清单」。
    {
        char saved[512]; snprintf(saved, sizeof saved, "%s", g_dir);
        g_dir[0] = 0;
        CHECK(load_now() == -1, "no cache directory answers retry (-1)");
        snprintf(g_dir, sizeof g_dir, "%s", saved);
    }

    // 带 GS 空槽的细分记录：在量产序列化器里写读 TCS、TES 的键和完整 c1。
    {
        dir_reset();
        struct nvk_prog_rec a = mkrec(3, 0x1b);
        memset(a.keys[2], 0, sizeof a.keys[2]);
        nvk_prog_warm_note(&a);
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        struct nvk_prog_rec got = {0};
        CHECK(load_now() == 1 && nvk_prog_warm_take(&got) == 1, "tessellation record round-trips");
        CHECK(got.stage_mask == 0x1b && got.c1_ok == 0x1b && !memcmp(got.keys, a.keys, sizeof a.keys),
              "tessellation record preserves its five NVN slots");
        CHECK(!got.c1[2] && got.c1[3] && got.c1[4] && got.c1[3][0] == 12 && got.c1[4][255] == 13,
              "tessellation record keeps TCS/TES c1 and the GS hole");
    }

    // 2) 记录去重 + uses：同一身份 note 两次 uses=2，不产生两条。
    {
        dir_reset();
        struct nvk_prog_rec a = mkrec(1, 3);
        nvk_prog_warm_note(&a);
        nvk_prog_warm_note(&a);
        struct nvk_prog_warm_stats s; stats_now(&s);
        CHECK(s.recorded == 2, "duplicate note is accepted and counted (uses bump), got %llu", (unsigned long long)s.recorded);
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        CHECK(load_now() == 1, "one identity round-trips through the manifest file");
        struct nvk_prog_rec got;
        CHECK(nvk_prog_warm_take(&got) == 1 && rec_is(&got, 1) && got.uses == 2,
              "round-trip keeps identity and uses (2), got uses=%u", (unsigned)got.uses);
        CHECK(got.c1_ok == 3 && got.c1[0][0] == 3 && got.c1[1][255] == 4, "round-trip keeps c1 bytes per stage");
        CHECK(got.stage_mask == 3 && !memcmp(got.keys[1], a.keys[1], 8), "round-trip keeps stage mask and keys");
        CHECK(nvk_prog_warm_take(&got) == 0, "cursor is exhausted after one take");
    }


    // 2z) 代表身份：touch 只给已有条目加使用、不新增；不在清单里的返回 0，什么也不记
    {
        dir_reset();
        struct nvk_prog_rec a = mkrec(1, 3), none = mkrec(2, 3);
        CHECK(nvk_prog_warm_touch(a.identity) == 0, "touch on an empty list finds nothing");
        nvk_prog_warm_note(&a);
        CHECK(nvk_prog_warm_touch(a.identity) == 1 && nvk_prog_warm_touch(a.identity) == 1, "touch finds the noted identity");
        CHECK(nvk_prog_warm_touch(none.identity) == 0, "touch on an unknown identity finds nothing");
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        CHECK(load_now() == 1, "touch adds no entry");
        struct nvk_prog_rec got;
        CHECK(nvk_prog_warm_take(&got) == 1 && rec_is(&got, 1) && got.uses == 3, "touch counted two uses (got uses=%u, want 3)", (unsigned)got.uses);
    }

    // 2y) 同内容组的变体（rec.alias）：标记随清单落盘读回；读回后 take 只给代表（按 uses 热点序），
    //     代表没取完 take_alias 给 0，取完后才按热点序给变体；pending / alias_pending 分开记。
    //     期望手算：代表 1(uses 1)、3(uses 2)；变体 2(uses 4)、4(uses 3) → take 次序 3、1；take_alias 次序 2、4。
    {
        dir_reset();
        struct nvk_prog_rec r1 = mkrec(1, 3), v2 = mkrec(2, 3), r3 = mkrec(3, 3), v4 = mkrec(4, 3);
        v2.alias = 1; v4.alias = 1;
        nvk_prog_warm_note(&r1);
        for (int i = 0; i < 4; i++) nvk_prog_warm_note(&v2);
        for (int i = 0; i < 2; i++) nvk_prog_warm_note(&r3);
        for (int i = 0; i < 3; i++) nvk_prog_warm_note(&v4);
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        CHECK(load_now() == 4, "alias round-trip loads all 4 records");
        CHECK(nvk_prog_warm_pending() == 2 && nvk_prog_warm_alias_pending() == 2, "pending counts 2 representatives and 2 variants (got %d / %d)",
              nvk_prog_warm_pending(), nvk_prog_warm_alias_pending());
        struct nvk_prog_rec g;
        CHECK(nvk_prog_warm_take_alias(&g) == 0, "variants wait until every representative is taken");
        CHECK(nvk_prog_warm_take(&g) == 1 && rec_is(&g, 3) && g.alias == 0, "take #1 is representative 3 (uses 2)");
        CHECK(nvk_prog_warm_take_alias(&g) == 0, "variants still wait with one representative left");
        CHECK(nvk_prog_warm_take(&g) == 1 && rec_is(&g, 1) && g.alias == 0, "take #2 is representative 1 (uses 1)");
        CHECK(nvk_prog_warm_take(&g) == 0, "take never hands out a variant");
        CHECK(nvk_prog_warm_take_alias(&g) == 1 && rec_is(&g, 2) && g.alias == 1 && g.uses == 4, "take_alias #1 is variant 2 (uses 4), alias kept");
        CHECK(nvk_prog_warm_take_alias(&g) == 1 && rec_is(&g, 4) && g.alias == 1 && g.uses == 3, "take_alias #2 is variant 4 (uses 3), alias kept");
        CHECK(nvk_prog_warm_take_alias(&g) == 0 && nvk_prog_warm_alias_pending() == 0, "variant cursor is exhausted");
    }
    // 2x) 满表淘汰先挑变体：上限 3，代表 1(uses 1)、变体 2(uses 5)、代表 3(uses 1)，再记 4 → 淘汰变体 2（它 uses 最高也先走）。
    {
        dir_reset();
        g_warm_max = 3;
        struct nvk_prog_rec r1 = mkrec(1, 3), v2 = mkrec(2, 3), r3 = mkrec(3, 3), r4 = mkrec(4, 3);
        v2.alias = 1;
        nvk_prog_warm_note(&r1);
        for (int i = 0; i < 5; i++) nvk_prog_warm_note(&v2);
        nvk_prog_warm_note(&r3);
        nvk_prog_warm_note(&r4);
        CHECK(!nvk_prog_warm_contains(v2.identity) && nvk_prog_warm_contains(r1.identity) && nvk_prog_warm_contains(r3.identity) &&
              nvk_prog_warm_contains(r4.identity), "full list evicts the variant before any representative");
        g_warm_max = -1;
    }

    // 2a) 预编库可用位 lp_ok：随清单落盘读回；旧清单（保留字节为 0）读作 0；同身份再 note 时按最新值刷新。
    {
        dir_reset();
        struct nvk_prog_rec a = mkrec(1, 3), b = mkrec(2, 3);
        a.lp_ok = 1; b.lp_ok = 0;
        nvk_prog_warm_note(&a); nvk_prog_warm_note(&b);
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        CHECK(load_now() == 2, "two records round-trip for lp_ok");
        struct nvk_prog_rec g1, g2;
        CHECK(nvk_prog_warm_take(&g1) == 1 && nvk_prog_warm_take(&g2) == 1, "both lp_ok records are taken");
        struct nvk_prog_rec *ga = rec_is(&g1, 1) ? &g1 : &g2, *gb = rec_is(&g1, 1) ? &g2 : &g1;
        CHECK(rec_is(ga, 1) && ga->lp_ok == 1 && !ga->lp_ssbo_window && rec_is(gb, 2) && gb->lp_ok == 0 && !gb->lp_ssbo_window, "lp_ok round-trips per record (%u, %u)", (unsigned)ga->lp_ok, (unsigned)gb->lp_ok);
        b.lp_ok = 2;
        b.lp_ssbo_window = 1;
        nvk_prog_warm_note(&b);   // 实际命中带补偿的库件后刷新。
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        CHECK(load_now() == 2, "records survive the lp_ok refresh");
        CHECK(nvk_prog_warm_take(&g1) == 1 && nvk_prog_warm_take(&g2) == 1, "refreshed records are taken");
        gb = rec_is(&g1, 2) ? &g1 : &g2;
        CHECK(rec_is(gb, 2) && gb->lp_ok == 2 && gb->lp_ssbo_window == 1, "a later note round-trips the required SSBO window");
    }


    // 版本 6 的头长 92 字节、记录头长 112 字节（其后两段 c1、再接存盘形式的规范输入）。独立核对 LP_OK 后一个字节，
    // 再用正确校验和模拟对齐记录与窗口字节非法的清单。
    {
        enum { HEADER = 92, ENTRY = 112, LP = HEADER + 77, WINDOW = HEADER + 78 };
        dir_reset();
        struct nvk_prog_rec r = mkrec(19, 3);
        r.lp_ok = 2;
        r.lp_ssbo_window = 1;
        nvk_prog_warm_note(&r);
        nvk_prog_warm_save();
        uint8_t *wire = NULL;
        size_t size = 0;
        const int readable = read_file(file, &wire, &size) == 0 && size == HEADER + E3 + 8 && E3 > ENTRY + 2 * 256 + 4;
        CHECK(readable, "v6 record header and both c1 blocks keep their size");
        if (readable) {
            CHECK(wire[4] == 6 && wire[8] == ENTRY && wire[LP] == 2 && wire[WINDOW] == 1 &&
                  wire[WINDOW + 1] == 0, "v6 window immediately follows LP_OK and zremap remains clear");
            for (unsigned bad = 0; bad <= 1; bad++) {
                wire[WINDOW] = bad ? 2 : 0;
                uint64_t sum = 1469598103934665603ull;
                for (size_t k = 0; k < size - 8; k++) { sum ^= wire[k]; sum *= 1099511628211ull; }
                for (unsigned k = 0; k < 8; k++) wire[size - 8 + k] = (uint8_t)(sum >> (8 * k));
                CHECK(write_file(file, wire, size) == 0, "v6 compatibility fixture written");
                nvk_prog_warm_reset();
                struct nvk_prog_rec got = {0};
                if (bad) CHECK(load_now() == 0 && nvk_prog_warm_take(&got) == 0, "invalid v6 window value is filtered");
                else CHECK(load_now() == 1 && nvk_prog_warm_take(&got) == 1 && rec_is(&got, 19) &&
                           got.lp_ok == 2 && !got.lp_ssbo_window && got.c1_ok == 3 &&
                           got.c1[1][255] == 58, "zero flags load as aligned and preserve c1");
            }
        }
        free(wire);
    }

    // 保留末级 VS 的深度重映射事实以及原始输入身份。
    {
        dir_reset();
        struct nvk_prog_rec r = mkrec(20, 3), got = {0};
        struct s2a_input_identity_decoded *dec = calloc(1, sizeof *dec);
        uint8_t input[S2A_INPUT_IDENTITY_MAX];
        size_t len = 0;
        if (dec && !s2a_input_identity_decode(r.input, r.input_len, dec, NULL, 0)) {
            dec->gfx.has_depth_mode = dec->gfx.depth_mode = 1;
            CHECK(!s2a_input_identity_encode(&dec->id, input, sizeof input, &len), "encode near=-w input");
        }
        free(dec);
        free((void *)r.input);
        if (len) {
            r.input = input;
            r.input_len = (uint32_t)len;
            s2a_sha256 hash;
            s2a_sha256_init(&hash);
            s2a_sha256_update(&hash, input, len);
            s2a_sha256_final(&hash, r.identity);
            r.lp_ok = 2;
            r.lp_zremap = 1;
            nvk_prog_warm_note(&r);
            nvk_prog_warm_save();
            nvk_prog_warm_reset();
            CHECK(load_now() == 1 && nvk_prog_warm_take(&got) == 1 &&
                  got.depth_neg1 && got.lp_zremap == 1 && got.lp_ok == 2 && !got.lp_ssbo_window &&
                  !memcmp(got.identity, r.identity, 32), "v6 remap preserves flags and depth program identity");
        } else CHECK(0, "near=-w fixture has canonical input");
    }

    // 2z) 条目头标志字节分位（v6）：位 0 = 变体（alias），位 1 = VS 深度重映射（lp_zremap）。两者四种组合同时落盘读回都不丢，
    //     盘上字节按格式手算（HEADER 92 + 标志位于条目第 79 字节）：只有变体 = 1、只有重映射 = 2、都有 = 3、都没有 = 0。
    //     记录：A(31) 代表、B(32) 变体、C(33) 重映射、D(34) 变体 + 重映射；重映射的两条用 near=-w 输入、lp_ok = 2。
    {
        enum { HEADER = 92, FLAGS = HEADER + 79 };
        struct nvk_prog_rec v[4] = {mkrec(31, 3), mkrec(32, 3), mkrec_neg1(33), mkrec_neg1(34)};
        const uint8_t want_alias[4] = {0, 1, 0, 1}, want_zremap[4] = {0, 0, 1, 1}, want_byte[4] = {0, 1, 2, 3};
        CHECK(v[2].input && v[3].input, "near=-w fixtures for the flag matrix");
        for (int k = 0; k < 4; k++) { v[k].alias = want_alias[k]; v[k].lp_zremap = want_zremap[k]; if (want_zremap[k]) v[k].lp_ok = 2; }
        // 单条落盘：标志字节逐个手算核对
        for (int k = 0; k < 4; k++) {
            dir_reset();
            nvk_prog_warm_note(&v[k]);
            nvk_prog_warm_save();
            uint8_t *wire = NULL; size_t size = 0;
            CHECK(read_file(file, &wire, &size) == 0 && size > FLAGS && wire[FLAGS] == want_byte[k],
                  "flag byte of record %d is %u (got %u)", k, want_byte[k], wire && size > FLAGS ? wire[FLAGS] : 0xffu);
            free(wire);
        }
        // 四条同存同读：take 给两条代表、take_alias 给两条变体，逐条按身份对回标志
        dir_reset();
        for (int k = 0; k < 4; k++) for (int u = 0; u <= k; u++) nvk_prog_warm_note(&v[k]);   // uses 1..4，次序可手算
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        CHECK(load_now() == 4, "flag matrix loads all 4 records (got %d)", nvk_prog_warm_pending() + nvk_prog_warm_alias_pending());
        int seen[4] = {0}, bad = 0, from_take = 0, from_alias = 0;
        struct nvk_prog_rec got;
        while (nvk_prog_warm_take(&got)) {
            from_take++;
            int k = -1; for (int j = 0; j < 4; j++) if (!memcmp(got.identity, v[j].identity, 32)) k = j;
            if (k < 0 || got.alias || got.lp_zremap != want_zremap[k] || got.depth_neg1 != want_zremap[k]) bad++; else seen[k]++;
        }
        while (nvk_prog_warm_take_alias(&got)) {
            from_alias++;
            int k = -1; for (int j = 0; j < 4; j++) if (!memcmp(got.identity, v[j].identity, 32)) k = j;
            if (k < 0 || !got.alias || got.lp_zremap != want_zremap[k] || got.depth_neg1 != want_zremap[k]) bad++; else seen[k]++;
        }
        CHECK(!bad && from_take == 2 && from_alias == 2 && seen[0] == 1 && seen[1] == 1 && seen[2] == 1 && seen[3] == 1,
              "alias and zremap flags round-trip independently (bad=%d take=%d alias=%d seen=%d%d%d%d)",
              bad, from_take, from_alias, seen[0], seen[1], seen[2], seen[3]);
        // 未知标志位（位 2 起）：该条过滤；同一字节清零的对照照常载入。期望：位 2 → 0 条，0 → 1 条。
        dir_reset();
        nvk_prog_warm_note(&v[0]);
        nvk_prog_warm_save();
        uint8_t *wire = NULL; size_t size = 0;
        if (read_file(file, &wire, &size) == 0 && size > FLAGS) {
            for (unsigned pass = 0; pass < 2; pass++) {
                wire[FLAGS] = pass ? 0 : 4;
                uint64_t sum = 1469598103934665603ull;
                for (size_t k = 0; k < size - 8; k++) { sum ^= wire[k]; sum *= 1099511628211ull; }
                for (unsigned k = 0; k < 8; k++) wire[size - 8 + k] = (uint8_t)(sum >> (8 * k));
                CHECK(write_file(file, wire, size) == 0, "unknown flag fixture written");
                nvk_prog_warm_reset();
                if (!pass) CHECK(load_now() == 0, "unknown flag bit is filtered");
                else CHECK(load_now() == 1, "cleared flag byte loads the same record");
            }
        } else CHECK(0, "unknown flag fixture readable");
        free(wire);
        for (int k = 0; k < 4; k++) free((void *)v[k].input);
    }

    // 2b) 无 c1 的 note：真实 draw 命中「已发布」的程序时没有源快照（只有身份与阶段键），这种 note
    //     不得抹掉记录里已有的 c1（预热产品必须与真实解析逐位一致，c1 缺了 rp_draw 会跳过绘制），
    //     uses 照常 ++、keys 照旧保留。
    {
        dir_reset();
        struct nvk_prog_rec a = mkrec(1, 3);            // c1_ok=3，c1[i] 全为 n*3+i
        CHECK(a.c1_ok == 3, "fixture carries c1 for stages 0 and 1");
        nvk_prog_warm_note(&a);
        struct nvk_prog_rec b = mkrec(1, 3);
        b.c1_ok = 0;                                     // 无源快照的 note
        static uint8_t ee[NVK_PROG_REC_C1_MIN]; memset(ee, 0xee, sizeof ee);
        for (int i = 0; i < NVK_PROG_REC_STAGES; i++) { b.c1[i] = ee; b.c1_len[i] = sizeof ee; }   // 有效位为 0：这些字节不该进清单
        nvk_prog_warm_note(&b);
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        CHECK(load_now() == 1, "c1-less note keeps exactly one record for the identity");
        struct nvk_prog_rec got;
        CHECK(nvk_prog_warm_take(&got) == 1 && rec_is(&got, 1), "c1-less note round-trips the identity");
        CHECK(got.uses == 2, "c1-less note still bumps uses (got %u)", (unsigned)got.uses);
        CHECK(got.c1_ok == 3 && got.c1[0][0] == 3 && got.c1[1][255] == 4,
              "c1-less note never erases the recorded c1 (c1_ok=%u, c1[0][0]=%u)", (unsigned)got.c1_ok, (unsigned)got.c1[0][0]);
        CHECK(!got.c1[2] && got.c1_len[2] == 0, "c1-less note does not invent c1 for an unrecorded stage");
        CHECK(!memcmp(got.keys[1], a.keys[1], 8) && got.stage_mask == 3, "c1-less note keeps the recorded keys / stage mask");
    }

    // 2c) 本局预热集冻结（外部复核 P1「冻结了数量，身份集合仍会变化」的 repro）：载入之后 take 的顺序与集合
    //     必须就是文件里那份；运行期的 note、热点重排、淘汰、周期 save 都不许影响它，否则同一身份被取两次、
    //     另一个身份永远漏掉（复核复现的 A→A）。
    {
        dir_reset();
        struct nvk_prog_rec a = mkrec(1, 3), b = mkrec(2, 3), c = mkrec(3, 3);
        for (int i = 0; i < 10; i++) nvk_prog_warm_note(&a);   // uses=10，最热
        for (int i = 0; i < 5; i++) nvk_prog_warm_note(&b);    // uses=5
        nvk_prog_warm_note(&c);                                // uses=1
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        CHECK(load_now() == 3, "frozen: three identities load");
        struct nvk_prog_rec got;
        CHECK(nvk_prog_warm_take(&got) == 1 && rec_is(&got, 1), "frozen: first take = hottest A");
        for (int i = 0; i < 20; i++) nvk_prog_warm_note(&b);   // 运行期：B 变最热
        struct nvk_prog_rec d = mkrec(4, 3);
        nvk_prog_warm_note(&d);                               // 运行期：插入新身份 D
        nvk_prog_warm_save();                                 // 落盘（排序现在只排下标副本，不动实时表）
        CHECK(nvk_prog_warm_take(&got) == 1 && rec_is(&got, 2),
              "frozen: second take must still be B from the loaded plan (got A repeat=%d, D=%d)",
              rec_is(&got, 1), rec_is(&got, 4));
        {   // 集合唯一性：剩下必须恰好是 C 一条，且全程没有重复
            int ntake = 0, dup = 0, ns = 0;
            struct nvk_prog_rec seen[4];
            while (nvk_prog_warm_take(&got)) {
                for (int i = 0; i < ns; i++) if (!memcmp(seen[i].identity, got.identity, 32)) dup = 1;
                if (ns < 4) seen[ns++] = got;
                ntake++;
            }
            CHECK(ntake == 1 && !dup && ns == 1 && rec_is(&seen[0], 3),
                  "frozen: exactly C left, no duplicates (ntake=%d dup=%d)", ntake, dup);
        }
        CHECK(nvk_prog_warm_contains(d.identity), "frozen: the run-time note still lands in the live table (next session)");
    }

    // 3) 有界：上限 3 时淘汰最冷的一条（uses 最低，同 uses 最久没用），不拒绝新条目。
    {
        dir_reset();
        g_warm_max = 3;
        for (int n = 1; n <= 2; n++) { struct nvk_prog_rec r = mkrec(1, 1); nvk_prog_warm_note(&r); }   // A uses=2
        for (int n = 2; n <= 5; n++) { struct nvk_prog_rec r = mkrec(n, 1); nvk_prog_warm_note(&r); }   // B..E
        struct nvk_prog_rec a = mkrec(1, 1), b = mkrec(2, 1), c = mkrec(3, 1), d = mkrec(4, 1), e = mkrec(5, 1);
        CHECK(nvk_prog_warm_contains(a.identity), "hottest entry (uses=2) survives eviction");
        CHECK(nvk_prog_warm_contains(e.identity) && nvk_prog_warm_contains(d.identity), "newest entries survive eviction");
        CHECK(!nvk_prog_warm_contains(b.identity) && !nvk_prog_warm_contains(c.identity), "coldest entries are evicted");
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        g_warm_max = -1;
        int nloaded = load_now();
        CHECK(nloaded == 3, "bounded manifest keeps exactly the limit, got %d", nloaded);
        struct nvk_prog_rec got; int order_ok = 1; int expect[3] = {1, 5, 4};   // uses 降序，再按最近使用降序
        for (int i = 0; i < 3; i++) { if (!nvk_prog_warm_take(&got) || !rec_is(&got, expect[i])) order_ok = 0; }
        CHECK(order_ok, "hot order: uses desc, then most-recently-used (expected 1,5,4)");
        CHECK(nvk_prog_warm_pending() == 0, "take cursor drives pending to 0");
    }

    // 3a') 计算程序保底不淘汰：上限 3，先记一条冷计算程序（stage_mask 32，uses 1、最早），再灌 5 条更热的图形程序。
    //      原规则挑 uses 最小、最久没用的 = 正是计算那条；保底后它留在表里，落盘读回还在。变异体：去掉保底 → 红。
    {
        dir_reset(); g_warm_max = 3;
        struct nvk_prog_rec cs = mkrec(60, 1); cs.stage_mask = 32u; rec_bind_input(&cs, 60);
        nvk_prog_warm_note(&cs);
        for (int i = 0; i < 5; i++) { struct nvk_prog_rec r = mkrec(61 + i, 1); for (int k = 0; k < 2 + i; k++) nvk_prog_warm_note(&r); }
        CHECK(nvk_prog_warm_contains(cs.identity), "the cold compute program survives a full table of hotter graphics programs");
        nvk_prog_warm_save(); nvk_prog_warm_reset(); g_warm_max = -1;
        CHECK(load_now() == 3 && nvk_prog_warm_contains(cs.identity), "the compute program is still there after save + load");
    }

    // 3b) 缺省上限 8192（#1325）：没设 nvk_warm_max 时清单留 8192 条，挤掉的是最冷的。
    //     期望手算：热组 1..100 各记 3 次（uses 3），冷组 101..9000 各记 1 次（8900 条）。前 8192 条进表后表满
    //     （100 热 + 冷 101..8192），之后每进一条冷的就挤掉冷里最老的一条：8193..9000 共 808 条进来，挤掉 101..908；
    //     留下 100 热 + 冷 909..9000（8092 条）= 8192 条。落盘 → 读回逐条核对集合，热的排在最前。
    //     变异体：缺省回到 4096 → 读回 4096 条；缺省抬到硬顶 16384 → 读回 9000 条；两个都红。
    {
        dir_reset();   // g_warm_max = -1：nvn_plat_flag 返回代码里传进来的缺省值
        for (uint32_t n = 1; n <= 100; n++) { struct nvk_prog_rec r = mkwide(n); for (int k = 0; k < 3; k++) nvk_prog_warm_note(&r); }
        for (uint32_t n = 101; n <= 9000; n++) { struct nvk_prog_rec r = mkwide(n); nvk_prog_warm_note(&r); }
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        int nloaded = load_now();
        CHECK(nloaded == 8192, "default limit keeps exactly 8192 entries, got %d", nloaded);
        static unsigned char seen[9001];
        memset(seen, 0, sizeof seen);
        int dup = 0, hot_first = 1, taken = 0;
        struct nvk_prog_rec got;
        while (nvk_prog_warm_take(&got)) {
            uint32_t n = wide_of(&got);
            if (n < 1 || n > 9000) { dup = -1; break; }
            if (seen[n]) dup++;
            seen[n] = 1;
            if (taken < 100 && n > 100) hot_first = 0;   // uses 降序：前 100 条必须是热组
            taken++;
        }
        CHECK(dup == 0 && taken == 8192, "take hands out 8192 distinct identities (dup %d, taken %d)", dup, taken);
        int hot_ok = 1, evicted_ok = 1, kept_ok = 1;
        for (uint32_t n = 1; n <= 100; n++) if (!seen[n]) hot_ok = 0;
        for (uint32_t n = 101; n <= 908; n++) if (seen[n]) evicted_ok = 0;
        for (uint32_t n = 909; n <= 9000; n++) if (!seen[n]) kept_ok = 0;
        CHECK(hot_ok, "all 100 hot entries (uses 3) survive the default limit");
        CHECK(evicted_ok, "the 808 oldest cold entries (101..908) are the ones evicted");
        CHECK(kept_ok, "the newest 8092 cold entries (909..9000) are kept");
        CHECK(hot_first, "hot entries are handed out first (uses desc)");
    }

    // 4) 落盘格式与「没变化不重写」：文件长度按格式手算；dirty 清掉后 save 不碰文件。
    {
        nvk_prog_warm_reset();
        for (int n = 1; n <= 2; n++) { struct nvk_prog_rec r = mkrec(n, 3); nvk_prog_warm_note(&r); }
        nvk_prog_warm_save();
        struct stat st1;
        CHECK(stat(file, &st1) == 0, "manifest file exists after save");
        CHECK((uint64_t)st1.st_size == H + 2 * E3 + 8, "file size = 92 + n*%zu + 8, got %lld", E3, (long long)st1.st_size);
        struct timespec nap = {0, 30 * 1000000}; nanosleep(&nap, NULL);
        nvk_prog_warm_save();   // 没有变化：直接返回，不动文件
        struct stat st2;
        CHECK(stat(file, &st2) == 0, "manifest file still there");
        CHECK(st1.st_ino == st2.st_ino && st1.S2A_ST_MTIM.tv_sec == st2.S2A_ST_MTIM.tv_sec &&
              st1.S2A_ST_MTIM.tv_nsec == st2.S2A_ST_MTIM.tv_nsec, "save without changes does not rewrite the file");
        struct nvk_prog_rec r = mkrec(3, 3);
        nvk_prog_warm_note(&r);
        nvk_prog_warm_save();
        struct stat st3;
        CHECK(stat(file, &st3) == 0 && (uint64_t)st3.st_size == H + 3 * E3 + 8,
              "save after a note rewrites the manifest");
    }

    // 5) 坏文件整份拒绝：magic / 版本 / 条目大小 / 条数 / 长度 / FNV / 截断。
    {
        uint8_t *good = NULL; size_t glen = 0;
        CHECK(read_file(file, &good, &glen) == 0 && glen == H + 3 * E3 + 8, "good manifest is readable");
        if (!good || glen != H + 3 * E3 + 8) { printf("nvn_vk_prog_warm: cannot continue without a good manifest (%d checks, %d failed)\n", checks, failures); free(good); return 1; }
        struct { const char *name; size_t len; size_t at; uint8_t v; } cases[] = {
            { "magic", glen, 0, 'X' },
            { "version", glen, 4, 2 },
            { "entry size", glen, 8, 0x41 },
            { "count", glen, 12, 4 },
            { "fnv", glen, 0, 0 },   // 特殊：改最后一个字节（下面单独处理）
        };
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            uint8_t *bad = (uint8_t *)malloc(glen);
            memcpy(bad, good, glen);
            if (!strcmp(cases[i].name, "fnv")) bad[glen - 1] ^= 0xFF;
            else bad[cases[i].at] = cases[i].v;
            CHECK(write_file(file, bad, glen) == 0, "%s corruption written", cases[i].name);
            free(bad);
            nvk_prog_warm_reset();
            CHECK(load_now() == 0, "corrupt manifest (%s) is rejected as a whole", cases[i].name);
            struct nvk_prog_warm_stats s; stats_now(&s);
            CHECK(s.loaded == 0, "corrupt manifest (%s) loads 0 entries", cases[i].name);
            CHECK(g_last_red[0] != 0, "corrupt manifest (%s) reports a red line", cases[i].name);
        }
        // 截断与超长
        {
            uint8_t *bad = (uint8_t *)malloc(glen);
            memcpy(bad, good, glen);
            CHECK(write_file(file, bad, glen - 1) == 0, "truncated manifest written");
            nvk_prog_warm_reset();
            CHECK(load_now() == 0, "truncated manifest is rejected");
            uint8_t *longer = (uint8_t *)calloc(glen + E3, 1);
            memcpy(longer, good, glen);
            CHECK(write_file(file, longer, glen + E3) == 0, "oversized manifest written");
            nvk_prog_warm_reset();
            CHECK(load_now() == 0, "manifest longer than its entry count claims is rejected");
            free(longer);
            free(bad);
        }
        // 旧版本（版本 5：没有 VS 深度重映射位）：整份按「旧版清单」拒收（打黄、不打红），不按版本 6 误读；
        //   本局照常记，落盘写成版本 6，下一局按版本 6 读回。期望值手算：好文件只改版本字段为 5、FNV 按同一公式重算。
        {
            uint8_t *old = (uint8_t *)malloc(glen); memcpy(old, good, glen);
            old[4] = 5;
            uint64_t h = 1469598103934665603ull; for (size_t k = 0; k < glen - 8; k++) { h ^= old[k]; h *= 1099511628211ull; }
            for (int k = 0; k < 8; k++) old[glen - 8 + (size_t)k] = (uint8_t)(h >> (8 * k));
            CHECK(write_file(file, old, glen) == 0, "version-5 manifest written");
            free(old);
            nvk_prog_warm_reset(); g_last_red[0] = g_last_warn[0] = 0;
            CHECK(load_now() == 0, "version-5 manifest is rejected as a whole (not misread as version 6)");
            struct nvk_prog_warm_stats s; stats_now(&s);
            CHECK(s.loaded == 0 && !g_last_red[0] && strstr(g_last_warn, "旧版清单"), "version-5 manifest is dropped with a yellow line: loaded=%llu red=%s warn=%s", (unsigned long long)s.loaded, g_last_red, g_last_warn);
            struct nvk_prog_rec r = mkrec(9, 3); nvk_prog_warm_note(&r); nvk_prog_warm_save();
            uint8_t *nb = NULL; size_t nl = 0;
            CHECK(read_file(file, &nb, &nl) == 0 && nl == H + E3 + 8 && nb[4] == 6 && nb[8] == 112, "after a version-5 file, save rewrites it as version 6 (len=%zu ver=%u)", nl, nb ? nb[4] : 0);
            free(nb);
            nvk_prog_warm_reset();
            CHECK(load_now() == 1, "the rewritten version-6 manifest loads back");
        }
        // c1 整段往返（八方旅人调色 LUT 的片元 c1 是 2304 字节）：期望 片元段长 2304、首尾字节原样，文件 = 60 + (112 + 0x100 + 2304) + 8。
        {
            static uint8_t big[2304]; for (int k = 0; k < 2304; k++) big[k] = (uint8_t)(k * 13 + 1);
            nvk_prog_warm_reset(); dir_reset();
            struct nvk_prog_rec r = mkrec(11, 3); r.c1[1] = big; r.c1_len[1] = sizeof big;
            nvk_prog_warm_note(&r);
            big[0] ^= 0xff;   // note 必须拷了自己的副本：调用方改自己的缓冲不影响清单
            nvk_prog_warm_save();
            struct stat stb; CHECK(stat(file, &stb) == 0 && (uint64_t)stb.st_size == H + E3 - 0x100 + 2304 + 8, "long c1 file size (got %lld)", (long long)stb.st_size);
            nvk_prog_warm_reset();
            CHECK(load_now() == 1, "long c1 manifest loads back");
            struct nvk_prog_rec got;
            big[0] ^= 0xff;
            CHECK(nvk_prog_warm_take(&got) == 1 && got.c1_len[1] == 2304 && got.c1[1] && !memcmp(got.c1[1], big, 2304) && got.c1_len[0] == 0x100,
                  "long c1 round-trips whole (len=%u)", (unsigned)got.c1_len[1]);
            nvk_prog_warm_reset(); dir_reset();
            for (int n = 1; n <= 3; n++) { struct nvk_prog_rec q = mkrec(n, 3); nvk_prog_warm_note(&q); }
            nvk_prog_warm_save();   // 后面的用例要那份 3 条的好文件
        }
        // 恢复好文件（后面的用例要用）
        CHECK(write_file(file, good, glen) == 0, "good manifest restored");
        free(good);
    }

    // 6) 不按设备 / 接口版本 / 翻译器整份拒（12-02 定：游戏侧输入不许因版本 / 设备整份拒）。
    //    设备能力（caps，等价于 supportLayout 等 profile 内容）/ directABI 变：3 条全收、不打黄红，身份按本机重算、文件头不同只作标注。
    //    换闭包（profile 原文里的闭包与 profileHash 跟着变）：同样 3 条全收、身份按新闭包改算（逐字节核对在 nvn_vk_warm_reident_test.c）。
    {
        for (int i = 0; i < 2; i++) {
            char saved_caps[32]; snprintf(saved_caps, sizeof saved_caps, "%s", g_caps);
            int32_t saved_abi = g_abi;
            struct nvk_prog_rec a_old = mkrec(1, 3);
            if (i == 0) g_caps[0] = (char)(g_caps[0] ^ 1);        // 设备能力变一个字节（同一版翻译器）
            if (i == 1) g_abi = saved_abi + 1;
            struct nvk_prog_rec a_new = mkrec(1, 3);               // 本机（新设备 / 新 ABI）下的身份，夹具直接算
            nvk_prog_warm_reset(); g_last_red[0] = g_last_warn[0] = 0;
            CHECK(load_now() == 3, "manifest from another %s is accepted whole (3 entries)", i == 0 ? "device" : "ABI");
            struct nvk_prog_warm_stats s; stats_now(&s);
            CHECK(s.loaded == 3 && s.rejected == 0 && s.remapped == 3 && s.other_device == 1 && s.reident_n == 3,
                  "another %s: every identity recomputed for this device, header difference only noted (remapped=%llu other=%llu reident=%llu)",
                  i == 0 ? "device" : "ABI", (unsigned long long)s.remapped, (unsigned long long)s.other_device, (unsigned long long)s.reident_n);
            CHECK(!g_last_red[0] && !g_last_warn[0], "another %s is neither red nor yellow: warn=%s red=%s", i == 0 ? "device" : "ABI", g_last_warn, g_last_red);
            CHECK(memcmp(a_old.identity, a_new.identity, 32) && nvk_prog_warm_contains(a_new.identity) && !nvk_prog_warm_contains(a_old.identity),
                  "another %s: the live table holds this device's identity", i == 0 ? "device" : "ABI");
            snprintf(g_caps, sizeof g_caps, "%s", saved_caps);
            g_abi = saved_abi;
        }
        {   // 换闭包：同一份文件照收，身份跟着新闭包变
            char saved_closure[64]; snprintf(saved_closure, sizeof saved_closure, "%s", g_closure);
            struct nvk_prog_rec a_old = mkrec(1, 3);
            g_closure[0] = (char)(g_closure[0] ^ 1);
            struct nvk_prog_rec a_new = mkrec(1, 3);
            nvk_prog_warm_reset(); g_last_red[0] = g_last_warn[0] = 0;
            CHECK(load_now() == 3, "another closure keeps all 3 entries of the same manifest");
            struct nvk_prog_warm_stats s; stats_now(&s);
            CHECK(s.loaded == 3 && s.rejected == 0 && s.remapped == 3 && !g_last_red[0] && !g_last_warn[0],
                  "closure change remaps every identity without a rejection (remapped=%llu rejected=%llu red=%s warn=%s)",
                  (unsigned long long)s.remapped, (unsigned long long)s.rejected, g_last_red, g_last_warn);
            CHECK(memcmp(a_old.identity, a_new.identity, 32) && nvk_prog_warm_contains(a_new.identity) && !nvk_prog_warm_contains(a_old.identity),
                  "the live table holds the identity under the new closure, not the old one");
            uint8_t mapped[32];
            CHECK(nvk_prog_warm_remap(a_old.identity, mapped) == 1 && !memcmp(mapped, a_new.identity, 32), "remap: old identity -> new identity");
            CHECK(nvk_prog_warm_remap(a_new.identity, mapped) == 0 && !memcmp(mapped, a_new.identity, 32), "remap: an unknown identity maps to itself");
            snprintf(g_closure, sizeof g_closure, "%s", saved_closure);
        }
        nvk_prog_warm_reset();
        CHECK(load_now() == 3, "same session facts accept the manifest again");
        struct nvk_prog_warm_stats s; stats_now(&s);
        CHECK(s.remapped == 0, "same closure: nothing is remapped (got %llu)", (unsigned long long)s.remapped);
    }

    // 7) 有效清单的容量过滤才计逐条 rejected。用生产 save 写三条，再用上限 2 加载。
    {
        dir_reset();
        struct nvk_prog_rec hot = mkrec(1, 3), warm = mkrec(2, 3), cold = mkrec(3, 3);
        hot.uses = 9; warm.uses = 5; cold.uses = 1;
        nvk_prog_warm_note(&cold); nvk_prog_warm_note(&warm); nvk_prog_warm_note(&hot);
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        g_warm_max = 2;
        CHECK(load_now() == 2, "valid manifest accepts two entries at the smaller limit");
        struct nvk_prog_warm_stats s; stats_now(&s);
        CHECK(s.loaded == 2 && s.rejected == 1, "capacity-dropped entry counts as rejected, loaded=%llu rejected=%llu",
              (unsigned long long)s.loaded, (unsigned long long)s.rejected);
        struct nvk_prog_rec got;
        CHECK(nvk_prog_warm_take(&got) == 1 && rec_is(&got, 1), "capacity keeps hottest entry first");
        CHECK(nvk_prog_warm_take(&got) == 1 && rec_is(&got, 2), "capacity keeps second-hottest entry");
        CHECK(!nvk_prog_warm_contains(cold.identity) && nvk_prog_warm_take(&got) == 0, "cold entry excluded from table and plan");
        g_warm_max = -1;
    }

    // 8) 统计记账 + reset。
    {
        nvk_prog_warm_reset();
        struct nvk_prog_warm_stats s; stats_now(&s);
        CHECK(s.loaded == 0 && s.recorded == 0 && s.built == 0 && s.failed == 0 && s.draw_hits == 0 && s.draw_miss == 0,
              "reset clears the session counters");
        nvk_prog_warm_stat_build(0);
        nvk_prog_warm_stat_build(1);
        nvk_prog_warm_stat_build(-1);
        nvk_prog_warm_stat_draw_hit();
        nvk_prog_warm_stat_draw_miss();
        stats_now(&s);
        CHECK(s.built == 1 && s.retried == 1 && s.failed == 1 && s.draw_hits == 1 && s.draw_miss == 1,
              "build / draw counters are recorded (built=%llu retried=%llu failed=%llu hits=%llu miss=%llu)",
              (unsigned long long)s.built, (unsigned long long)s.retried, (unsigned long long)s.failed,
              (unsigned long long)s.draw_hits, (unsigned long long)s.draw_miss);
        nvk_prog_warm_reset();
        stats_now(&s);
        CHECK(s.built == 0 && s.draw_hits == 0, "reset clears build / draw counters too");
    }

    // 9) 同局缺文件不清场；同进程第二局由会话 reset 清掉上一局条目。
    {
        dir_reset();
        struct nvk_prog_rec a = mkrec(1, 1);
        nvk_prog_warm_note(&a);
        CHECK(nvk_prog_warm_contains(a.identity), "note is visible in this session");
        unlink(file);
        CHECK(load_now() == 0 && nvk_prog_warm_contains(a.identity), "same session: missing file preserves current note");
        nvk_prog_warm_reset();
        CHECK(load_now() == 0, "next session: missing file loads 0");
        CHECK(!nvk_prog_warm_contains(a.identity), "next session: previous session's note is cleared");
    }

    // 10) A/B 交替（两臂闭包不同）：一款一份、同一个文件名；换臂读回照收（身份按本臂闭包改算），落盘写本臂身份，再换回去仍全收。
    {
        char ca[64]; snprintf(ca, sizeof ca, "%s", g_closure);
        dir_reset(); unlink(file);
        for (int n = 1; n <= 3; n++) { struct nvk_prog_rec r = mkrec(n, 3); nvk_prog_warm_note(&r); }
        nvk_prog_warm_save();
        snprintf(g_closure, sizeof g_closure, "closure-B"); nvk_prog_warm_reset();
        CHECK(load_now() == 3, "arm B reads A's manifest: 3 entries");
        for (int n = 4; n <= 5; n++) { struct nvk_prog_rec r = mkrec(n, 3); nvk_prog_warm_note(&r); }
        nvk_prog_warm_save();
        snprintf(g_closure, sizeof g_closure, "%s", ca); nvk_prog_warm_reset();
        CHECK(load_now() == 5, "back on arm A: all 5 entries (3 from A, 2 recorded on B)");
        int all = 1; for (int n = 1; n <= 5; n++) { struct nvk_prog_rec r = mkrec(n, 3); if (!nvk_prog_warm_contains(r.identity)) all = 0; }
        CHECK(all, "back on arm A: every entry carries arm A's identity");
    }
    // 11) 旧版文件（一款一份的 programs-v1.bin、按闭包分的 programs-v1-<闭包>.bin、上一版的 programs-v5.bin）：不读，落盘成功后删掉，本版文件留着。
    {
        CHECK(write_file(legacy, (const uint8_t *)"x", 1) == 0 && write_file(legacy_c, (const uint8_t *)"y", 1) == 0 &&
              write_file(legacy_v5, (const uint8_t *)"z", 1) == 0, "stray old-format files");
        nvk_prog_warm_reset();
        CHECK(load_now() == 5, "old-format files are not read");
        { struct nvk_prog_rec r = mkrec(6, 3); nvk_prog_warm_note(&r); }
        nvk_prog_warm_save();
        CHECK(exists(file) && !exists(legacy) && !exists(legacy_c) && !exists(legacy_v5), "save drops the old-format files (current=%d legacy=%d per-closure=%d v5=%d)",
              exists(file), exists(legacy), exists(legacy_c), exists(legacy_v5));
    }
    // 12) note 的规范输入：没带 / 与身份对不上（SHA-256 不符）的不进表，计 input_bad、打一行红；带对的照收。
    {
        dir_reset(); g_last_red[0] = 0;
        struct nvk_prog_rec none = mkrec(21, 3); none.input = NULL; none.input_len = 0;
        nvk_prog_warm_note(&none);
        struct nvk_prog_rec wrong = mkrec(22, 3), other = mkrec(23, 3);
        wrong.input = other.input; wrong.input_len = other.input_len;   // 别人的原文
        nvk_prog_warm_note(&wrong);
        struct nvk_prog_warm_stats s; stats_now(&s);
        CHECK(!nvk_prog_warm_contains(none.identity) && !nvk_prog_warm_contains(wrong.identity) && s.input_bad == 2 && s.recorded == 0,
              "notes without / with a mismatching input are not recorded (input_bad=%llu recorded=%llu)", (unsigned long long)s.input_bad, (unsigned long long)s.recorded);
        CHECK(strstr(g_last_red, "SHA-256 与身份不符") != NULL, "mismatching input reports a red line: %s", g_last_red);
        nvk_prog_warm_note(&other);
        CHECK(nvk_prog_warm_contains(other.identity), "a note with its own input is recorded");
        unlink(file);
    }
    // 12) 计算程序预热计划缺省开启（nvk_compute_warm 未设读生产缺省 1 并置顶），显式设 0 时从预热计划排除。
    {
        dir_reset();
        g_compute_warm = -1;
        struct nvk_prog_rec gfx = mkrec(1, 3), cs = mkrec(2, 32);
        gfx.uses = 10; cs.uses = 1;
        nvk_prog_warm_note(&gfx); nvk_prog_warm_note(&cs);
        nvk_prog_warm_save();
        nvk_prog_warm_reset();
        CHECK(load_now() == 2, "compute warm default: manifest loads both entries");
        struct nvk_prog_rec first = {0}, second = {0}, end = {0};
        CHECK(nvk_prog_warm_take(&first) == 1 && first.stage_mask == 32u && rec_is(&first, 2),
              "compute warm default includes and prioritizes compute program");
        CHECK(nvk_prog_warm_take(&second) == 1 && second.stage_mask == 3u && rec_is(&second, 1),
              "compute warm default keeps graphics program after compute");
        CHECK(nvk_prog_warm_take(&end) == 0, "compute warm default plan has two entries");
        g_compute_warm = 0;
        nvk_prog_warm_reset();
        CHECK(load_now() == 2, "compute warm off: manifest still loads entries");
        CHECK(nvk_prog_warm_take(&first) == 1 && first.stage_mask == 3u && rec_is(&first, 1),
              "compute warm off yields graphics entry only");
        CHECK(nvk_prog_warm_take(&second) == 0, "compute warm off excludes compute entry from plan");
        g_compute_warm = -1;
        unlink(file);
    }
    check_note_proof(file);
    check_periodic_save(file);
    printf("nvn_vk_prog_warm: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
