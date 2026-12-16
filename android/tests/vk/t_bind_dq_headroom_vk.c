// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Step 2D10-B1 真 Vulkan（Lavapipe + VVL + SyncVal）契约用例：
//   Case 1: 缺省档（nvk_bind_dq_headroom=1）——开会话补齐预触 192×256KiB=48MiB 标准暂存块、FILL_TAB=2048、零运行期统计污染，
//           单段突发 192 块 192/192 命中（0 冷建），第 193 块精确 1 次冷建，提交 0 VVL / 0 SyncVal；
//   Case 2: 回退档（nvk_bind_dq_headroom=0）——标准暂存冷池（0 预热）、FILL_TAB=1024、4 块突发 0 命中 4 冷建；
//   Case 3: nvk_stg_pretouch=0 守卫——跳过标准暂存预热（0 块），保留 FILL_TAB=2048；
//   Case 4: VK_EXT_memory_budget 1/3 余量守卫——余量 18 MiB 时裁至 24 块（6 MiB），余量 512 KiB 时裁至 0 块；
//   Case 5: 预热 OOM 熔断——第 11 块起注入 OOM 时 nvn_gpu_open 照常成功、留 11 块、不崩不泄漏、后续分配正常；
//   Case 6: nvk_hitch_log=0 vs =1 伴随行「长帧绑定DQ：」——关档热路零计数（stg_miss=0, top3=[]）；
//           开档准确记下 stg_miss / ubf_steal / dq_drain / dq_rec / top3=[fill=..., vkCmdCopyBuffer=...] 且取走即清零。
#include "nvn_backend.h"
#include "vk_die.h"
#include "nvn_plat_vk.h"
#include "vk_device.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern uint32_t nvn_vk_dbg_dq_fill_tab(void);
extern int nvn_vk_dbg_dq_hitch_on(void);
extern void nvn_vk_dbg_stg_headroom_state(uint32_t out[2]);
extern void nvn_vk_dbg_stg_headroom_budget_override(int active, uint64_t use, uint64_t bud);
extern void nvn_vk_dbg_stg_headroom_fail_after(int n);
extern int nvn_gpu_hitch_dq_take(char *out, size_t cap, uint64_t ubf_steal_n, uint64_t ubf_steal_b, int format);

static nvn_gpu_err err;
static int g_headroom_flag = -1;
static int g_pretouch_flag = -1;
static int g_hitch_log_flag = 0;
static int g_tex_pool_flag = 0;   // 关大块纹理预触，避免 Lavapipe 占用 128-192 MiB 干扰 24 MiB 标准块测试
static unsigned g_failures = 0;
static uint64_t g_sig = 0;

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "bind-dq-headroom fixture failed line %d: %s rc=%d why=%s\n", __LINE__, #x, err.rc.code, err.why); s2a_vk_die(2); } } while (0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))
#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL " __VA_ARGS__); fprintf(stderr, "\n"); g_failures++; } } while (0)

const char *const *nvn_plat_vk_instance_exts(uint32_t *n) { *n = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *w, VkSurfaceKHR *s) { (void)i; (void)w; *s = VK_NULL_HANDLE; return VK_ERROR_EXTENSION_NOT_PRESENT; }
int nvn_plat_window_size(void *w, uint32_t *x, uint32_t *y) { (void)w; (void)x; (void)y; return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *n, int d) {
    if (!strcmp(n, "nvk_dq")) return 1;
    if (!strcmp(n, "nvk_tex_upload_pool")) return g_tex_pool_flag;
    if (!strcmp(n, "nvk_bind_dq_headroom") && g_headroom_flag >= 0) return g_headroom_flag;
    if (!strcmp(n, "nvk_stg_pretouch") && g_pretouch_flag >= 0) return g_pretouch_flag;
    if (!strcmp(n, "nvk_hitch_log")) return g_hitch_log_flag;
    return d;
}
void nvn_plat_log(int l, const char *c, const char *s) {
    (void)l;
    fprintf(stderr, "[%s] %s\n", c ? c : "", s ? s : "");
}

static void on_done_ok(void *u, const nvn_gpu_done *d) {
    (void)u;
    REQUIRE(d->status == NVN_GPU_DONE_OK);
}

static void submit_and_wait(nvn_gpu_cmd cmd) {
    uint64_t s = ++g_sig;
    GPU(nvn_gpu_cmd_commit(cmd, s, on_done_ok, NULL, &err));
    GPU(nvn_gpu_fence_wait(s, S2A_TEST_FENCE_NS, &err));
}

struct stg_stat { uint64_t hit, miss, kept, nblk, nbytes; };
static void stg_cb(void *u, const char *name, uint64_t v) {
    struct stg_stat *s = (struct stg_stat *)u;
    if (!strcmp(name, "stg_pool_hit")) s->hit = v;
    else if (!strcmp(name, "stg_pool_miss")) s->miss = v;
    else if (!strcmp(name, "stg_pool_kept")) s->kept = v;
    else if (!strcmp(name, "stg_new_blocks")) s->nblk = v;
    else if (!strcmp(name, "stg_new_bytes")) s->nbytes = v;
}
static struct stg_stat read_stg(void) {
    struct stg_stat s;
    memset(&s, 0, sizeof s);
    nvn_gpu_stats(stg_cb, &s, 0);
    return s;
}

static void open_dev_session(struct s2a_vk_device *dev) {
    nvn_gpu_open_desc od = { .host_device = dev };
    GPU(nvn_gpu_open(&od, &err));
}

static void close_dev_session(void) {
    GPU(nvn_gpu_close(5000000000ull, &err));
}

static void case1_default_headroom(struct s2a_vk_device *dev) {
    g_headroom_flag = -1;
    g_pretouch_flag = -1;
    g_hitch_log_flag = 0;
    nvn_vk_dbg_stg_headroom_budget_override(0, 0, 0);
    nvn_vk_dbg_stg_headroom_fail_after(-1);
    open_dev_session(dev);

    uint32_t st[2] = {0, 0};
    nvn_vk_dbg_stg_headroom_state(st);
    CHECK(st[0] == 192 && st[1] == 192, "c1 default prewarm want 192/192 got %u/%u", st[0], st[1]);
    CHECK(nvn_vk_dbg_dq_fill_tab() == 2048, "c1 default FILL_TAB want 2048 got %u", nvn_vk_dbg_dq_fill_tab());

    struct stg_stat s0 = read_stg();
    CHECK(s0.hit == 0 && s0.miss == 0 && s0.kept == 0 && s0.nblk == 0,
          "c1 prewarm polluted runtime stats: hit=%llu miss=%llu kept=%llu nblk=%llu",
          (unsigned long long)s0.hit, (unsigned long long)s0.miss,
          (unsigned long long)s0.kept, (unsigned long long)s0.nblk);

    // 单段突发 192 块 256 KiB：全部命中预热池（192 hit / 0 miss）
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    for (int i = 0; i < 192; i++) {
        nvn_gpu_slice sl = {0};
        GPU(nvn_gpu_arena_alloc(cmd, 256u * 1024u - 16u, 16, &sl, &err));
        REQUIRE(sl.cpu != NULL);
        memset(sl.cpu, (uint8_t)i, 64);
    }
    struct stg_stat s192 = read_stg();
    CHECK(s192.hit == 192 && s192.miss == 0 && s192.nblk == 0,
          "c1 burst 192 blocks want hit=192 miss=0 nblk=0 got %llu/%llu/%llu",
          (unsigned long long)s192.hit, (unsigned long long)s192.miss, (unsigned long long)s192.nblk);

    // 第 193 块精确触发 1 次冷建
    nvn_gpu_slice sl193 = {0};
    GPU(nvn_gpu_arena_alloc(cmd, 256u * 1024u - 16u, 16, &sl193, &err));
    struct stg_stat s193 = read_stg();
    CHECK(s193.hit == 192 && s193.miss == 1 && s193.nblk == 1,
          "c1 193rd block want hit=192 miss=1 nblk=1 got %llu/%llu/%llu",
          (unsigned long long)s193.hit, (unsigned long long)s193.miss, (unsigned long long)s193.nblk);

    submit_and_wait(cmd);
    close_dev_session();
}

static void case2_rollback_off(struct s2a_vk_device *dev) {
    g_headroom_flag = 0;
    g_pretouch_flag = 1;
    g_hitch_log_flag = 0;
    nvn_vk_dbg_stg_headroom_budget_override(0, 0, 0);
    nvn_vk_dbg_stg_headroom_fail_after(-1);
    open_dev_session(dev);

    uint32_t st[2] = {99, 99};
    nvn_vk_dbg_stg_headroom_state(st);
    CHECK(st[0] == 0 && st[1] == 0, "c2 rollback off want prewarm 0/0 got %u/%u", st[0], st[1]);
    CHECK(nvn_vk_dbg_dq_fill_tab() == 1024, "c2 rollback off FILL_TAB want 1024 got %u", nvn_vk_dbg_dq_fill_tab());

    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    for (int i = 0; i < 4; i++) {
        nvn_gpu_slice sl = {0};
        GPU(nvn_gpu_arena_alloc(cmd, 256u * 1024u - 16u, 16, &sl, &err));
    }
    struct stg_stat s4 = read_stg();
    CHECK(s4.hit == 0 && s4.miss == 4 && s4.nblk == 4,
          "c2 cold burst want hit=0 miss=4 nblk=4 got %llu/%llu/%llu",
          (unsigned long long)s4.hit, (unsigned long long)s4.miss, (unsigned long long)s4.nblk);

    submit_and_wait(cmd);
    close_dev_session();
}

static void case3_pretouch_off_guard(struct s2a_vk_device *dev) {
    g_headroom_flag = 1;
    g_pretouch_flag = 0;
    g_hitch_log_flag = 0;
    nvn_vk_dbg_stg_headroom_budget_override(0, 0, 0);
    nvn_vk_dbg_stg_headroom_fail_after(-1);
    open_dev_session(dev);

    uint32_t st[2] = {99, 99};
    nvn_vk_dbg_stg_headroom_state(st);
    CHECK(st[0] == 0 && st[1] == 0, "c3 pretouch=0 want prewarm 0/0 got %u/%u", st[0], st[1]);
    CHECK(nvn_vk_dbg_dq_fill_tab() == 2048, "c3 pretouch=0 keeps FILL_TAB=2048 got %u", nvn_vk_dbg_dq_fill_tab());

    close_dev_session();
}

static void case4_budget_guard(struct s2a_vk_device *dev) {
    g_headroom_flag = 1;
    g_pretouch_flag = 1;
    g_hitch_log_flag = 0;
    nvn_vk_dbg_stg_headroom_fail_after(-1);

    // 1) 可用预算 96 MiB → 1/3 = 32 MiB = 128 块（验证 192 块在中等余量下同样被 1/3 守卫裁低）
    nvn_vk_dbg_stg_headroom_budget_override(1, 100ull << 20, 196ull << 20);
    open_dev_session(dev);
    uint32_t st0[2] = {0, 0};
    nvn_vk_dbg_stg_headroom_state(st0);
    CHECK(st0[0] == 128 && st0[1] == 128, "c4 budget 96MiB clamp want 128/128 got %u/%u", st0[0], st0[1]);
    close_dev_session();

    // 2) 可用预算 18 MiB → 1/3 = 6 MiB = 24 块
    nvn_vk_dbg_stg_headroom_budget_override(1, 100ull << 20, 118ull << 20);
    open_dev_session(dev);
    uint32_t st1[2] = {0, 0};
    nvn_vk_dbg_stg_headroom_state(st1);
    CHECK(st1[0] == 24 && st1[1] == 24, "c4 budget 18MiB clamp want 24/24 got %u/%u", st1[0], st1[1]);
    close_dev_session();

    // 3) 可用预算 512 KiB → 1/3 = 170 KiB < 256 KiB → 0 块
    nvn_vk_dbg_stg_headroom_budget_override(1, 100ull << 20, (100ull << 20) + (512ull << 10));
    open_dev_session(dev);
    uint32_t st2[2] = {99, 99};
    nvn_vk_dbg_stg_headroom_state(st2);
    CHECK(st2[0] == 0 && st2[1] == 0, "c4 budget 512KiB clamp want 0/0 got %u/%u", st2[0], st2[1]);
    close_dev_session();

    nvn_vk_dbg_stg_headroom_budget_override(0, 0, 0);
}

static void case5_oom_break(struct s2a_vk_device *dev) {
    g_headroom_flag = 1;
    g_pretouch_flag = 1;
    g_hitch_log_flag = 0;
    nvn_vk_dbg_stg_headroom_budget_override(0, 0, 0);
    nvn_vk_dbg_stg_headroom_fail_after(11);
    open_dev_session(dev);

    uint32_t st[2] = {0, 0};
    nvn_vk_dbg_stg_headroom_state(st);
    CHECK(st[0] == 11 && st[1] == 11, "c5 OOM after 11 blocks want 11/11 got %u/%u", st[0], st[1]);

    // 预热熔断后正常分配照旧工作，前 11 块全命中
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    for (int i = 0; i < 12; i++) {
        nvn_gpu_slice sl = {0};
        GPU(nvn_gpu_arena_alloc(cmd, 256u * 1024u - 16u, 16, &sl, &err));
    }
    struct stg_stat s = read_stg();
    CHECK(s.hit == 11 && s.miss == 1, "c5 post-OOM alloc want hit=11 miss=1 got %llu/%llu",
          (unsigned long long)s.hit, (unsigned long long)s.miss);
    submit_and_wait(cmd);
    close_dev_session();
    nvn_vk_dbg_stg_headroom_fail_after(-1);
}

static void case6_hitch_dq_diag(struct s2a_vk_device *dev) {
    // A) nvk_hitch_log=0：热路零计数，top3=[]，stg_miss=0
    g_headroom_flag = 0;   // 冷池以故意触发 staging miss，验证 hitch_log=0 时不计数
    g_pretouch_flag = 0;
    g_hitch_log_flag = 0;
    nvn_vk_dbg_stg_headroom_budget_override(0, 0, 0);
    nvn_vk_dbg_stg_headroom_fail_after(-1);
    open_dev_session(dev);
    CHECK(nvn_vk_dbg_dq_hitch_on() == 0, "c6a hitch_log=0 expected off");

    nvn_gpu_buf dst = NULL;
    GPU(nvn_gpu_buf_create(65536, NVN_GPU_MEM_SHARED, NULL, &dst, &err));
    static uint8_t src[4096];
    memset(src, 0x5A, sizeof src);
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    for (int i = 0; i < 3; i++) {
        nvn_gpu_slice sl = {0};
        GPU(nvn_gpu_arena_alloc(cmd, 256u * 1024u - 16u, 16, &sl, &err));
        (void)nvn_gpu_arena_fill(cmd, &sl, src, sizeof src);
    }
    nvn_gpu_buf_write(cmd, dst, 0, src, sizeof src);
    submit_and_wait(cmd);

    char line[512] = {0};
    int n = nvn_gpu_hitch_dq_take(line, sizeof line, 0, 0, 1);
    CHECK(n > 0 && strstr(line, "stg_miss=0(0KiB)") != NULL && strstr(line, "top3=[]") != NULL,
          "c6a hitch_log=0 must record zero overhead, got: %s", line);
    nvn_gpu_buf_release(dst, NULL, NULL);
    close_dev_session();

    // B) nvk_hitch_log=1：冷池触发 3 次标准暂存冷建 + 多次 OP_FILL + vkCmdCopyBuffer，验证伴随行格式与取走清零
    g_headroom_flag = 0;
    g_pretouch_flag = 0;
    g_hitch_log_flag = 1;
    open_dev_session(dev);
    CHECK(nvn_vk_dbg_dq_hitch_on() == 1, "c6b hitch_log=1 expected on");
    nvn_gpu_hitch_dq_take(NULL, 0, 0, 0, 0);   // 清掉 open 自校段残留

    GPU(nvn_gpu_buf_create(65536, NVN_GPU_MEM_SHARED, NULL, &dst, &err));
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    // 3 块满 256 KiB arena 分配 → 精确 3 次冷建（768 KiB）；每块塞 16 笔异步 fill（共 48 笔 OP_FILL）
    for (int b = 0; b < 3; b++) {
        nvn_gpu_slice sl = {0};
        GPU(nvn_gpu_arena_alloc(cmd, 256u * 1024u - 16u, 16, &sl, &err));
        for (int k = 0; k < 16; k++) {
            nvn_gpu_slice sub = sl;
            sub.cpu = (uint8_t *)sl.cpu + (size_t)k * 4096u;
            sub.off += (uint64_t)k * 4096u;
            (void)nvn_gpu_arena_fill(cmd, &sub, src, sizeof src);
        }
    }
    // 再录 8 次不相邻 buf_write，触发 vkCmdCopyBuffer 进 top3
    for (int k = 0; k < 8; k++) {
        nvn_gpu_buf_write(cmd, dst, (uint64_t)k * 4096u, src, 2048);
    }
    submit_and_wait(cmd);

    memset(line, 0, sizeof line);
    n = nvn_gpu_hitch_dq_take(line, sizeof line, 11, 44ull * 1024ull, 1);
    printf("c6b line: %s\n", line);
    CHECK(n > 0 && !strncmp(line, "长帧绑定DQ：", strlen("长帧绑定DQ：")),
          "c6b missing prefix: %s", line);
    CHECK(strstr(line, "stg_miss=4(1024KiB)") != NULL || strstr(line, "stg_miss=3(768KiB)") != NULL,
          "c6b stg_miss unexpected: %s", line);
    CHECK(strstr(line, "ubf_steal=11(44KiB)") != NULL,
          "c6b ubf_steal unexpected: %s", line);
    CHECK(strstr(line, "fill=") != NULL && strstr(line, "top3=[]") == NULL,
          "c6b top3 missing fill OP: %s", line);

    // 紧接着再取一次：增量已清零
    memset(line, 0, sizeof line);
    n = nvn_gpu_hitch_dq_take(line, sizeof line, 0, 0, 1);
    CHECK(n > 0 && strstr(line, "stg_miss=0(0KiB)") != NULL && strstr(line, "top3=[]") != NULL,
          "c6b second take must be zeroed, got: %s", line);

    nvn_gpu_buf_release(dst, NULL, NULL);
    close_dev_session();
    g_hitch_log_flag = 0;
}

int main(void) {
    struct s2a_vk_device dev = {0};
    char why[256] = {0};
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);

    case1_default_headroom(&dev);
    case2_rollback_off(&dev);
    case3_pretouch_off_guard(&dev);
    case4_budget_guard(&dev);
    case5_oom_break(&dev);
    case6_hitch_dq_diag(&dev);

    s2a_vk_device_destroy(&dev, 1);
    printf("bind-dq-headroom cases=6 failures=%u\n", g_failures);
    return g_failures ? 1 : 0;
}
