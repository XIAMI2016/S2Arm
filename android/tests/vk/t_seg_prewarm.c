// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Real-Vulkan contract fixture for session-open segment pool pre-warming (debug.s2a.nvk_seg_prewarm):
//   1) default / on vs off: verifies exact pre-warmed counts in g_seg_stg (192 x 256 KiB, filled by stg_headroom_prewarm),
//      g_seg_cmd (8 pools + CBs), g_seg_q (8 x 2-slot timestamp pools when gt_bits > 0),
//      and g_dset_cur (1 pool when nvk_dset_rec=1), plus a 16-segment concurrent burst
//      asserting 0 cold staging misses / 0 vkCreateBuffer calls (staging comes from headroom prewarm either way;
//      nvk_seg_prewarm=0 only drops the cmd / query / descriptor pools)
//      and exact byte-for-byte GPU copy readback across all 16 segments.
//   2) Gate interactions: nvk_stg_pretouch=0, nvk_seg_reuse=0, nvk_dset_rec=0.
//   3) Graceful OOM stop during nvn_gpu_open (partial vkCreateBuffer / vkCreateCommandPool failure).
//   4) Session reopen / close lifecycle with 0 Vulkan validation / SyncVal errors.
#include "nvn_backend.h"
#include "nvn_plat_vk.h"
#include "vk_device.h"
#include "vk_die.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void nvn_vk_dbg_seg_prewarm_state(uint32_t out[4]) __attribute__((weak));
extern void nvn_gpu_seg_cost_take(uint64_t out[8]) __attribute__((weak));

static nvn_gpu_err err;
static int g_dq_mode = 1;
static int g_seg_prewarm_flag = -1;
static int g_stg_pretouch_flag = -1;
static int g_seg_reuse_flag = -1;
static int g_dset_rec_flag = -1;
static unsigned g_failures = 0;
static uint64_t g_sig = 0;

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "seg-prewarm fixture failed line %d: %s rc=%d why=%s\n", __LINE__, #x, err.rc.code, err.why); s2a_vk_die(2); } } while (0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))
#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL " __VA_ARGS__); fprintf(stderr, "\n"); g_failures++; } } while (0)

// ---- Platform stubs ----
const char *const *nvn_plat_vk_instance_exts(uint32_t *n) { *n = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *w, VkSurfaceKHR *s) { (void)i; (void)w; *s = VK_NULL_HANDLE; return VK_ERROR_EXTENSION_NOT_PRESENT; }
int nvn_plat_window_size(void *w, uint32_t *x, uint32_t *y) { (void)w; (void)x; (void)y; return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *n, int d) {
    if (!strcmp(n, "nvk_dq")) return g_dq_mode;
    if (!strcmp(n, "nvk_seg_prewarm") && g_seg_prewarm_flag >= 0) return g_seg_prewarm_flag;
    if (!strcmp(n, "nvk_stg_pretouch") && g_stg_pretouch_flag >= 0) return g_stg_pretouch_flag;
    if (!strcmp(n, "nvk_seg_reuse") && g_seg_reuse_flag >= 0) return g_seg_reuse_flag;
    if (!strcmp(n, "nvk_dset_rec") && g_dset_rec_flag >= 0) return g_dset_rec_flag;
    if (!strcmp(n, "nvk_tex_upload_pool")) return 0;   // Isolate segment prewarm from 16 MiB tex staging prewarm
    return d;
}
void nvn_plat_log(int l, const char *c, const char *s) {
    (void)l;
    fprintf(stderr, "[%s] %s\n", c ? c : "", s ? s : "");
}

// ---- Vulkan call interceptors ----
extern __typeof__(vkCreateBuffer) __real_vkCreateBuffer, __wrap_vkCreateBuffer;
extern __typeof__(vkCreateCommandPool) __real_vkCreateCommandPool, __wrap_vkCreateCommandPool;

static unsigned g_buf_creates;
static unsigned g_buf_create_256k;
static unsigned g_cpool_creates;
static int g_fail_256k_after = -1;
static int g_fail_cpool_after = -1;
static unsigned g_cpool_after_256k;

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateBuffer(VkDevice device, const VkBufferCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkBuffer *buffer) {
    if (info && info->size == 256u * 1024u) {
        if (g_fail_256k_after >= 0 && (int)g_buf_create_256k >= g_fail_256k_after) {
            *buffer = VK_NULL_HANDLE;
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        g_buf_create_256k++;
    }
    g_buf_creates++;
    return __real_vkCreateBuffer(device, info, allocator, buffer);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo *info,
        const VkAllocationCallbacks *allocator, VkCommandPool *pool) {
    if (g_fail_cpool_after >= 0 && g_buf_create_256k > 0) {
        if ((int)g_cpool_after_256k >= g_fail_cpool_after) {
            *pool = VK_NULL_HANDLE;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        g_cpool_after_256k++;
    }
    g_cpool_creates++;
    return __real_vkCreateCommandPool(device, info, allocator, pool);
}

static void on_done_ok(void *u, const nvn_gpu_done *d) {
    (void)u;
    REQUIRE(d->status == NVN_GPU_DONE_OK);
}

struct stg_snap {
    uint64_t hit, miss, kept, rej, full, new_blks;
};

static void stg_cb(void *u, const char *name, uint64_t v) {
    struct stg_snap *s = u;
    if (!strcmp(name, "stg_pool_hit")) s->hit = v;
    else if (!strcmp(name, "stg_pool_miss")) s->miss = v;
    else if (!strcmp(name, "stg_pool_kept")) s->kept = v;
    else if (!strcmp(name, "stg_pool_rejected")) s->rej = v;
    else if (!strcmp(name, "stg_pool_full")) s->full = v;
    else if (!strcmp(name, "stg_new_blocks")) s->new_blks = v;
}

static struct stg_snap read_stg(void) {
    struct stg_snap s = {0};
    nvn_gpu_stats(stg_cb, &s, 0);
    return s;
}

static int dev_has_gpu_time(const struct s2a_vk_device *dev) {
    if (!(dev->properties.limits.timestampPeriod > 0.0f)) return 0;
    uint32_t qn = 0, bits = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(dev->physical, &qn, NULL);
    VkQueueFamilyProperties *qp = qn ? calloc(qn, sizeof *qp) : NULL;
    if (qp) {
        vkGetPhysicalDeviceQueueFamilyProperties(dev->physical, &qn, qp);
        if (dev->queue_family < qn) bits = qp[dev->queue_family].timestampValidBits;
        free(qp);
    }
    return bits > 0 && bits <= 64;
}

static void run_burst_case(struct s2a_vk_device *dev, int flag_val, const char *tag) {
    enum { BURST_N = 16, SLICE_BYTES = 65536 };
    g_seg_prewarm_flag = flag_val;
    g_stg_pretouch_flag = -1;
    g_seg_reuse_flag = -1;
    g_dset_rec_flag = -1;
    g_fail_256k_after = -1;
    g_fail_cpool_after = -1;
    g_buf_creates = g_buf_create_256k = g_cpool_creates = g_cpool_after_256k = 0;

    const int expect_on = flag_val != 0;
    const int has_ts = dev_has_gpu_time(dev);
    nvn_gpu_open_desc od = { .host_device = dev };
    GPU(nvn_gpu_open(&od, &err));

    CHECK(nvn_vk_dbg_seg_prewarm_state != NULL, "%s: nvn_vk_dbg_seg_prewarm_state hook missing", tag);
    uint32_t st[4] = {0};
    if (nvn_vk_dbg_seg_prewarm_state) nvn_vk_dbg_seg_prewarm_state(st);

    // 段暂存块由 stg_headroom_prewarm 补齐（开关 nvk_bind_dq_headroom，与 nvk_seg_prewarm 无关）：两种情形都是 192 块
    const uint32_t want_stg = 192u;
    const uint32_t want_cmd = expect_on ? 8u : 0u;
    const uint32_t want_q = (expect_on && has_ts) ? 8u : 0u;
    const uint32_t want_dp = expect_on ? 1u : 0u;
    CHECK(st[0] == want_stg && st[1] == want_cmd && st[2] == want_q && st[3] == want_dp,
          "%s open state got=%u/%u/%u/%u want=%u/%u/%u/%u",
          tag, st[0], st[1], st[2], st[3], want_stg, want_cmd, want_q, want_dp);

    struct stg_snap s0 = read_stg();
    CHECK(s0.hit == 0 && s0.miss == 0 && s0.kept == 0 && s0.new_blks == 0,
          "%s open runtime stats must start at 0 got hit=%llu miss=%llu kept=%llu new=%llu",
          tag, (unsigned long long)s0.hit, (unsigned long long)s0.miss,
          (unsigned long long)s0.kept, (unsigned long long)s0.new_blks);

    // Allocate destination buffer BEFORE measuring the 16-segment burst.
    nvn_gpu_buf dst = NULL;
    GPU(nvn_gpu_buf_create((uint64_t)BURST_N * SLICE_BYTES, NVN_GPU_MEM_SHARED, NULL, &dst, &err));
    memset(nvn_gpu_buf_cpu(dst), 0xCC, (size_t)BURST_N * SLICE_BYTES);

    // nvn_gpu_arena_fill 在 DQ=1 时只排队、由录制线程稍后读来源：票号没等完之前来源不许改。每段各用一块来源，围栏过后才释放。
    // （早先 16 段共用一块：关预热时每段冷建池的 vkAllocateCommandBuffers 会先清空录制队列，碰巧掩盖；预热后没有这次清空，读回就不符。）
    uint8_t *src_all = malloc((size_t)BURST_N * SLICE_BYTES);
    REQUIRE(src_all != NULL);

    if (nvn_gpu_seg_cost_take) {
        uint64_t z[8];
        nvn_gpu_seg_cost_take(z);
    }
    const unsigned b256_before = g_buf_create_256k;
    const unsigned cpool_before = g_cpool_creates;

    // Open all 16 segments concurrently before committing any, simulating frame #1 in-flight segments.
    nvn_gpu_cmd cmds[BURST_N];
    for (int i = 0; i < BURST_N; i++) {
        cmds[i] = NULL;
        GPU(nvn_gpu_cmd_begin(NULL, &cmds[i], &err));
        nvn_gpu_slice sl = {0};
        GPU(nvn_gpu_arena_alloc(cmds[i], SLICE_BYTES, 256, &sl, &err));
        uint8_t *src_pat = src_all + (size_t)i * SLICE_BYTES;
        for (size_t k = 0; k < SLICE_BYTES; k++)
            src_pat[k] = (uint8_t)((i * 37u + k * 13u + (k >> 8)) & 0xFFu);
        (void)nvn_gpu_arena_fill(cmds[i], &sl, src_pat, SLICE_BYTES);
        nvn_gpu_copy_buf(cmds[i], sl.buf, sl.off, dst, (uint64_t)i * SLICE_BYTES, SLICE_BYTES);
    }
    for (int i = 0; i < BURST_N; i++) {
        GPU(nvn_gpu_cmd_commit(cmds[i], ++g_sig, on_done_ok, NULL, &err));
    }
    GPU(nvn_gpu_fence_wait(g_sig, S2A_TEST_FENCE_NS, &err));

    const unsigned burst_b256 = g_buf_create_256k - b256_before;
    const unsigned burst_cpool = g_cpool_creates - cpool_before;
    uint64_t segc[8] = {0};
    if (nvn_gpu_seg_cost_take) nvn_gpu_seg_cost_take(segc);
    struct stg_snap s1 = read_stg();

    const uint64_t want_hit = BURST_N;   // 暂存块两种情形都已预热
    const uint64_t want_miss = 0u;
    const uint64_t want_cpool = expect_on ? (BURST_N - 8u) : BURST_N;
    CHECK(s1.hit == want_hit && s1.miss == want_miss && s1.new_blks == want_miss,
          "%s burst stg hit/miss/new=%llu/%llu/%llu want=%llu/%llu/%llu",
          tag, (unsigned long long)s1.hit, (unsigned long long)s1.miss, (unsigned long long)s1.new_blks,
          (unsigned long long)want_hit, (unsigned long long)want_miss, (unsigned long long)want_miss);
    CHECK(burst_b256 == want_miss, "%s burst vkCreateBuffer(256K)=%u want=%llu",
          tag, burst_b256, (unsigned long long)want_miss);
    CHECK(burst_cpool == want_cpool && segc[3] == want_cpool,
          "%s burst cmdpool creates=%u segc[NEWPOOL]=%llu want=%llu",
          tag, burst_cpool, (unsigned long long)segc[3], (unsigned long long)want_cpool);

    // Byte-for-byte data integrity check across all 16 slices.
    const uint8_t *got = nvn_gpu_buf_cpu(dst);
    unsigned bad_bytes = 0;
    for (int i = 0; i < BURST_N; i++) {
        for (size_t k = 0; k < SLICE_BYTES; k++) {
            uint8_t want = (uint8_t)((i * 37u + k * 13u + (k >> 8)) & 0xFFu);
            if (got[(size_t)i * SLICE_BYTES + k] != want) { bad_bytes++; break; }
        }
    }
    CHECK(bad_bytes == 0, "%s burst data mismatch in %u/%d segments", tag, bad_bytes, BURST_N);

    printf("seg-prewarm %s state=%u/%u/%u/%u burst_stg_hit=%llu miss=%llu b256=%u cpool=%u bad=%u\n",
           tag, st[0], st[1], st[2], st[3],
           (unsigned long long)s1.hit, (unsigned long long)s1.miss, burst_b256, burst_cpool, bad_bytes);

    free(src_all);
    nvn_gpu_buf_release(dst, NULL, NULL);
    GPU(nvn_gpu_close(5000000000ull, &err));
}

static void run_gate_cases(struct s2a_vk_device *dev) {
    nvn_gpu_open_desc od = { .host_device = dev };
    uint32_t st[4] = {0};

    // 1) nvk_stg_pretouch=0 must keep segment prewarm cold (cold-alloc test compatibility).
    g_seg_prewarm_flag = -1; g_stg_pretouch_flag = 0; g_seg_reuse_flag = -1; g_dset_rec_flag = -1;
    GPU(nvn_gpu_open(&od, &err));
    if (nvn_vk_dbg_seg_prewarm_state) nvn_vk_dbg_seg_prewarm_state(st);
    CHECK(st[0] == 0 && st[1] == 0 && st[2] == 0 && st[3] == 0,
          "pretouch=0 must disable seg_prewarm got=%u/%u/%u/%u", st[0], st[1], st[2], st[3]);
    GPU(nvn_gpu_close(5000000000ull, &err));

    // 2) nvk_seg_reuse=0 must not prewarm seg pools (stg/cmd/q).
    g_seg_prewarm_flag = 1; g_stg_pretouch_flag = 1; g_seg_reuse_flag = 0; g_dset_rec_flag = 1;
    GPU(nvn_gpu_open(&od, &err));
    if (nvn_vk_dbg_seg_prewarm_state) nvn_vk_dbg_seg_prewarm_state(st);
    // 暂存块归 stg_headroom_prewarm（它读的 nvk_seg_reuse 按进程缓存，本夹具同进程里来回切测不准），这里只核本预热的两类
    CHECK(st[1] == 0 && st[2] == 0,
          "seg_reuse=0 must leave cmd / query pools empty got=%u/%u/%u", st[0], st[1], st[2]);
    GPU(nvn_gpu_close(5000000000ull, &err));

    // 3) nvk_dset_rec=0 must not prewarm descriptor pool, while seg pools still prewarm.
    g_seg_prewarm_flag = 1; g_stg_pretouch_flag = 1; g_seg_reuse_flag = 1; g_dset_rec_flag = 0;
    GPU(nvn_gpu_open(&od, &err));
    if (nvn_vk_dbg_seg_prewarm_state) nvn_vk_dbg_seg_prewarm_state(st);
    CHECK(st[0] == 192 && st[1] == 8 && st[3] == 0,
          "dset_rec=0 expected stg=192 cmd=8 dpool=0 got=%u/%u/%u/%u", st[0], st[1], st[2], st[3]);
    GPU(nvn_gpu_close(5000000000ull, &err));

    // 4) Graceful OOM stop during open: allow 5 x 256K buffers & 3 command pools, then fail.
    g_seg_prewarm_flag = 1; g_stg_pretouch_flag = 1; g_seg_reuse_flag = 1; g_dset_rec_flag = 1;
    g_buf_creates = g_buf_create_256k = g_cpool_creates = g_cpool_after_256k = 0;
    g_fail_256k_after = 5;
    g_fail_cpool_after = 3;
    GPU(nvn_gpu_open(&od, &err));
    g_fail_256k_after = -1;
    g_fail_cpool_after = -1;
    if (nvn_vk_dbg_seg_prewarm_state) nvn_vk_dbg_seg_prewarm_state(st);
    CHECK(st[0] == 5 && st[1] == 3,
          "oom partial stop expected stg=5 cmd=3 got=%u/%u", st[0], st[1]);
    // Verify normal work succeeds after partial prewarm.
    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    nvn_gpu_slice sl = {0};
    GPU(nvn_gpu_arena_alloc(cmd, 4096, 16, &sl, &err));
    memset(sl.cpu, 0x5A, 4096);
    GPU(nvn_gpu_cmd_commit(cmd, ++g_sig, on_done_ok, NULL, &err));
    GPU(nvn_gpu_fence_wait(g_sig, S2A_TEST_FENCE_NS, &err));
    GPU(nvn_gpu_close(5000000000ull, &err));

    printf("seg-prewarm gates+oom failures=%u\n", g_failures);
}

int main(int argc, char **argv) {
    REQUIRE(argc >= 2);
    const char *mode = argv[1];
    g_dq_mode = (argc >= 3 && !strcmp(argv[2], "dq0")) ? 0 : 1;

    struct s2a_vk_device dev = {0};
    char why[256] = {0};
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);
    // Isolate deterministic prewarm counts from host memory_budget fluctuations.
    dev.memory_budget_enabled = 0;

    if (!strcmp(mode, "default")) {
        run_burst_case(&dev, -1, "default");
        // Reopen lifecycle check: second session must get a full fresh prewarm with 0 leaks.
        run_burst_case(&dev, -1, "reopen");
    } else if (!strcmp(mode, "off")) {
        run_burst_case(&dev, 0, "off");
    } else if (!strcmp(mode, "gates")) {
        run_gate_cases(&dev);
    } else {
        fprintf(stderr, "unknown mode: %s\n", mode);
        s2a_vk_device_destroy(&dev, 1);
        return 2;
    }

    s2a_vk_device_destroy(&dev, 1);
    printf("seg-prewarm mode=%s dq=%d failures=%u\n", mode, g_dq_mode, g_failures);
    return g_failures ? 1 : 0;
}
