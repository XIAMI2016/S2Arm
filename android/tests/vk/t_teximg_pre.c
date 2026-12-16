// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Real-Vulkan contract fixture for Step 2D4-A (backend_vulkan_teximg_pre.inc):
//   1) Session 1: creates 2x >4 MiB textures (1024x1024 RGBA16F = 8 MiB) + 1x 256x256 dedicated RT
//      (simulated via vkGetImageMemoryRequirements2 prefersDedicatedAllocation=1), verifies intra-session
//      dedicated RT pair pool reuse (pool_put>=1, pool_hit>=1, 0 foreground vkAllocateMemory on reuse,
//      exact GPU clear+readback), and flushes <cache_dir>/teximg_pre.tsv on close.
//   2) Session 2 (same cache_dir): background worker asynchronously pre-creates the 3 blank handles
//      (pre_ok>=3); foreground nvn_gpu_tex_create claims all 3 (pre_hit==3) with 0 foreground
//      vkCreateImage and 0 foreground vkAllocateMemory, and renders/uploads with exact pixel readback.
//   3) Session 3 (TTL expiry): shifts created_ns past 60s TTL via test hook, verifies worker evicts all
//      unclaimed handles (expired>=3, held_bytes==0).
//   4) Session 4 (kill-switch nvk_teximg_pre=0): verifies 0 pre-alloc, 0 pool_put, 0 hits.
//   5) Runs under both nvk_dq=1 and nvk_dq=0 with Khronos VVL + SyncVal (0 errors).
#include "nvn_backend.h"
#include "nvn_plat_vk.h"
#include "vk_device.h"
#include "vk_die.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    TIP_STAT_MANIFEST_ROWS,
    TIP_STAT_PRE_OK,
    TIP_STAT_PRE_SKIP_MEM,
    TIP_STAT_PRE_HIT,
    TIP_STAT_POOL_PUT,
    TIP_STAT_POOL_HIT,
    TIP_STAT_EXPIRED,
    TIP_STAT_HELD_BYTES,
    TIP_STAT_N
};

extern void nvn_vk_teximg_pre_stats(uint64_t out[TIP_STAT_N]) __attribute__((weak));
extern uint64_t nvn_vk_teximg_pre_refill_count(void) __attribute__((weak));
extern void nvn_vk_teximg_pre_test_expire(void) __attribute__((weak));
extern void nvn_vk_teximg_pre_test_mem_guard(int mode) __attribute__((weak));
extern int nvn_vk_teximg_pre_hitch_take(char *line, size_t n);

static nvn_gpu_err err;
static int g_dq_mode = 1;
static int g_tip_flag = 1;
static int g_tip_refill_flag = 1;
static int g_tip_mb = 256, g_hitch;
static _Atomic int g_fail_pre_alloc;
static _Atomic unsigned g_failed_pre_allocs;
static unsigned g_failures = 0;
static uint64_t g_sig = 0;
static pthread_t g_main_tid;
static _Atomic int g_count_fg;
static _Atomic unsigned g_fg_create_img;
static _Atomic unsigned g_fg_alloc_mem;
static _Atomic int g_force_ded_rt = 1;
static PFN_vkGetImageMemoryRequirements2 g_real_req2;

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "teximg-pre failed line %d: %s rc=%d why=%s\n", __LINE__, #x, err.rc.code, err.why); s2a_vk_die(2); } } while (0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))
#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL " __VA_ARGS__); fprintf(stderr, "\n"); g_failures++; } } while (0)

// ---- Platform stubs ----
const char *const *nvn_plat_vk_instance_exts(uint32_t *n) { *n = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *w, VkSurfaceKHR *s) { (void)i; (void)w; *s = VK_NULL_HANDLE; return VK_ERROR_EXTENSION_NOT_PRESENT; }
int nvn_plat_window_size(void *w, uint32_t *x, uint32_t *y) { (void)w; (void)x; (void)y; return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *n, int d) {
    if (!strcmp(n, "nvk_dq")) return g_dq_mode;
    if (!strcmp(n, "nvk_teximg_pre")) return g_tip_flag;
    if (!strcmp(n, "nvk_teximg_pre_refill")) return g_tip_refill_flag;
    if (!strcmp(n, "nvk_teximg_pre_mb")) return g_tip_mb;
    if (!strcmp(n, "nvk_hitch_log")) return g_hitch;
    if (!strcmp(n, "nvk_texmem")) return 1;
    if (!strcmp(n, "nvk_dedicated_rt_alloc")) return 1;
    if (!strcmp(n, "nvk_tex_upload_pool")) return 0;
    if (!strcmp(n, "nvk_stg_pretouch")) return 0;
    if (!strcmp(n, "nvk_pipe_cache")) return 0;
    return d;
}
void nvn_plat_log(int l, const char *c, const char *s) {
    (void)l;
    fprintf(stderr, "[%s] %s\n", c ? c : "", s ? s : "");
}

// ---- Vulkan wrappers: simulate Mali prefersDedicatedAllocation=1 for RT & count foreground allocs ----
extern __typeof__(vkCreateImage) __real_vkCreateImage, __wrap_vkCreateImage;
extern __typeof__(vkAllocateMemory) __real_vkAllocateMemory, __wrap_vkAllocateMemory;
extern __typeof__(vkGetDeviceProcAddr) __real_vkGetDeviceProcAddr, __wrap_vkGetDeviceProcAddr;

static VKAPI_ATTR void VKAPI_CALL wrapped_req2(VkDevice dev, const VkImageMemoryRequirementsInfo2 *info,
                                               VkMemoryRequirements2 *req) {
    g_real_req2(dev, info, req);
    if (!atomic_load_explicit(&g_force_ded_rt, memory_order_relaxed)) return;
    // Simulate Mali AFBC: mark <= 4 MiB images as preferring dedicated allocation (backend only honors
    // prefersDedicatedAllocation for COLOR_ATTACHMENT / DEPTH_STENCIL_ATTACHMENT usage).
    VkBaseOutStructure *next = req->pNext;
    while (next && next->sType != VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS) next = next->pNext;
    if (next && req->memoryRequirements.size >= (64ull << 10) && req->memoryRequirements.size <= (4ull << 20)) {
        VkMemoryDedicatedRequirements *dr = (VkMemoryDedicatedRequirements *)next;
        dr->prefersDedicatedAllocation = VK_TRUE;
    }
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice dev, const char *name) {
    PFN_vkVoidFunction fn = __real_vkGetDeviceProcAddr(dev, name);
    if (fn && name && !strcmp(name, "vkGetImageMemoryRequirements2")) {
        g_real_req2 = (PFN_vkGetImageMemoryRequirements2)fn;
        return (PFN_vkVoidFunction)wrapped_req2;
    }
    return fn;
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateImage(VkDevice dev, const VkImageCreateInfo *ci,
                                                    const VkAllocationCallbacks *ac, VkImage *img) {
    if (atomic_load_explicit(&g_count_fg, memory_order_acquire) && pthread_equal(pthread_self(), g_main_tid))
        atomic_fetch_add_explicit(&g_fg_create_img, 1, memory_order_relaxed);
    return __real_vkCreateImage(dev, ci, ac, img);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateMemory(VkDevice dev, const VkMemoryAllocateInfo *ai,
                                                       const VkAllocationCallbacks *ac, VkDeviceMemory *mem) {
    if (atomic_load_explicit(&g_count_fg, memory_order_acquire) && pthread_equal(pthread_self(), g_main_tid))
        atomic_fetch_add_explicit(&g_fg_alloc_mem, 1, memory_order_relaxed);
    if (atomic_load(&g_fail_pre_alloc) && !pthread_equal(pthread_self(), g_main_tid) &&
        ai->allocationSize >= 700 * 1024 && ai->allocationSize <= 1024 * 1024) {
        atomic_fetch_add(&g_failed_pre_allocs, 1);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return __real_vkAllocateMemory(dev, ai, ac, mem);
}

static void on_done_ok(void *u, const nvn_gpu_done *d) {
    (void)u;
    REQUIRE(d->status == NVN_GPU_DONE_OK);
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000l };
    nanosleep(&ts, NULL);
}

static nvn_gpu_tex_desc make_rt_desc(void) {
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D;
    td.d.format = NVN_FORMAT_RGBA8;
    td.d.width = 256;
    td.d.height = 256;
    td.d.depth = 1;
    td.d.levels = 1;
    td.d.samples = 1;
    td.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_RENDER;
    return td;
}

static nvn_gpu_tex tracked_rt(unsigned width, unsigned height, unsigned fg_expected, const char *label) {
    nvn_gpu_tex_desc desc = make_rt_desc();
    desc.d.width = width;
    desc.d.height = height;
    nvn_gpu_tex texture = NULL;
    atomic_store(&g_fg_create_img, 0);
    atomic_store(&g_fg_alloc_mem, 0);
    atomic_store(&g_count_fg, 1);
    GPU(nvn_gpu_tex_create(&desc, &texture, &err));
    atomic_store(&g_count_fg, 0);
    CHECK(atomic_load(&g_fg_create_img) == fg_expected && atomic_load(&g_fg_alloc_mem) == fg_expected,
          "%s expected %u fg image/alloc got %u/%u", label, fg_expected,
          atomic_load(&g_fg_create_img), atomic_load(&g_fg_alloc_mem));
    return texture;
}

static void manifest_rt_peak(FILE *mf, const unsigned f[18], unsigned width, unsigned height,
                             unsigned peak, uint64_t ns, unsigned demand, unsigned first_ms) {
    fprintf(mf, "%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%x\t%x\t%u\t%u\t%u\t%u\t%x\t%x\t%u\t%u\t%llu\t1",
            f[0], f[1], f[2], f[3], width, height, f[6], f[7], f[8], f[9],
            f[10], f[11], f[12], f[13], f[14], f[15], f[16], f[17],
            peak, width * height * 4, (unsigned long long)ns);
    if (demand) fprintf(mf, "\t%u\t%u", first_ms, demand);
    fputc('\n', mf);
}

static void manifest_rt(FILE *mf, const unsigned f[18], unsigned width, unsigned height,
                        uint64_t ns, unsigned demand, unsigned first_ms) {
    manifest_rt_peak(mf, f, width, height, 1u, ns, demand, first_ms);
}

static nvn_gpu_tex_desc make_gt4m_desc(void) {
    nvn_gpu_tex_desc td = {0};
    td.d.target = NVN_TEXTURE_TARGET_2D;
    td.d.format = NVN_FORMAT_RGBA16F;
    td.d.width = 1024;
    td.d.height = 1024;
    td.d.depth = 1;
    td.d.levels = 1;
    td.d.samples = 1;
    td.usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD;
    return td;
}

static void verify_rt_clear(nvn_gpu_tex rt, float r, float g, float b, const char *tag) {
    nvn_gpu_view v = NULL;
    GPU(nvn_gpu_view_create(rt, NULL, &v, &err));
    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create(16, NVN_GPU_MEM_SHARED, NULL, &rb, &err));
    memset(nvn_gpu_buf_cpu(rb), 0x11, 16);

    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    nvn_gpu_pass_desc pd = {0};
    pd.ncolor = 1;
    pd.w = 256;
    pd.h = 256;
    pd.layers = 1;
    pd.color[0].view = v;
    pd.color[0].load = NVN_GPU_LOAD_CLEAR;
    pd.color[0].store = NVN_GPU_STORE_STORE;
    pd.color[0].clear.f[0] = r;
    pd.color[0].clear.f[1] = g;
    pd.color[0].clear.f[2] = b;
    pd.color[0].clear.f[3] = 1.0f;
    nvn_gpu_pass_begin(cmd, &pd);
    nvn_gpu_pass_end(cmd);
    NVNcopyRegion rg = {0, 0, 0, 2, 2, 1};
    nvn_gpu_copy_tex_buf(cmd, rt, 0, 0, &rg, rb, 0, 8, 16);
    GPU(nvn_gpu_cmd_commit(cmd, ++g_sig, on_done_ok, NULL, &err));
    GPU(nvn_gpu_fence_wait(g_sig, S2A_TEST_FENCE_NS, &err));

    const uint8_t *px = nvn_gpu_buf_cpu(rb);
    const uint8_t er = (uint8_t)(r * 255.0f + 0.5f);
    const uint8_t eg = (uint8_t)(g * 255.0f + 0.5f);
    const uint8_t eb = (uint8_t)(b * 255.0f + 0.5f);
    CHECK(px[0] == er && px[1] == eg && px[2] == eb && px[3] == 255,
          "%s RT readback expected (%u,%u,%u,255) got (%u,%u,%u,%u)",
          tag, er, eg, eb, px[0], px[1], px[2], px[3]);

    nvn_gpu_buf_release(rb, NULL, NULL);
    nvn_gpu_view_release(v);
}

static void verify_gt4m_upload(nvn_gpu_tex tex, const char *tag) {
    uint16_t src[4 * 4] = {
        0x3C00, 0x0000, 0x3C00, 0x3C00,
        0x3C00, 0x0000, 0x3C00, 0x3C00,
        0x3C00, 0x0000, 0x3C00, 0x3C00,
        0x3C00, 0x0000, 0x3C00, 0x3C00,
    };
    nvn_gpu_buf rb = NULL;
    GPU(nvn_gpu_buf_create(sizeof src, NVN_GPU_MEM_SHARED, NULL, &rb, &err));
    memset(nvn_gpu_buf_cpu(rb), 0, sizeof src);

    nvn_gpu_cmd cmd = NULL;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    NVNcopyRegion rg = {0, 0, 0, 2, 2, 1};
    nvn_gpu_tex_upload(cmd, tex, 0, 0, &rg, src, 16, sizeof src);
    nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, &rg, rb, 0, 16, sizeof src);
    GPU(nvn_gpu_cmd_commit(cmd, ++g_sig, on_done_ok, NULL, &err));
    GPU(nvn_gpu_fence_wait(g_sig, S2A_TEST_FENCE_NS, &err));

    CHECK(memcmp(nvn_gpu_buf_cpu(rb), src, sizeof src) == 0, "%s gt4m upload/readback mismatch", tag);
    nvn_gpu_buf_release(rb, NULL, NULL);
}

int main(int argc, char **argv) {
    g_dq_mode = (argc >= 2 && !strcmp(argv[1], "dq0")) ? 0 : 1;
    g_main_tid = pthread_self();

    struct s2a_vk_device dev = {0};
    char why[256] = {0};
    REQUIRE(s2a_vk_device_create(&dev, why, sizeof why) == 0);

    char cache_dir[256];
    snprintf(cache_dir, sizeof cache_dir, "/tmp/s2a-teximg-pre-%d-%d", (int)getpid(), g_dq_mode);
    mkdir(cache_dir, 0700);
    char manifest[300];
    snprintf(manifest, sizeof manifest, "%s/teximg_pre.tsv", cache_dir);
    unlink(manifest);

    CHECK(nvn_vk_teximg_pre_stats != NULL, "nvn_vk_teximg_pre_stats hook missing");

    const nvn_gpu_tex_desc rt_d = make_rt_desc();
    const nvn_gpu_tex_desc big_d = make_gt4m_desc();

    // ---- Session 1: learn manifest + intra-session dedicated RT pair pool ----
    g_tip_flag = 1;
    nvn_gpu_open_desc od = { .host_device = &dev, .cache_dir = cache_dir, .app_label = "teximg-pre" };
    GPU(nvn_gpu_open(&od, &err));

    nvn_gpu_tex big1 = NULL, big2 = NULL, rt1 = NULL, rt2 = NULL;
    GPU(nvn_gpu_tex_create(&big_d, &big1, &err));
    GPU(nvn_gpu_tex_create(&big_d, &big2, &err));
    GPU(nvn_gpu_tex_create(&rt_d, &rt1, &err));
    verify_rt_clear(rt1, 1.0f, 0.0f, 0.0f, "s1-rt1");

    // Release rt1 -> wait briefly for worker_main to finish post-fence cmd unref and pool rt1.
    nvn_gpu_tex_release(rt1);
    for (int wait = 0; wait < 200; wait++) {
        uint64_t tmp[TIP_STAT_N] = {0};
        if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(tmp);
        if (tmp[TIP_STAT_POOL_PUT] >= 1) break;
        sleep_ms(2);
    }

    // Re-create identical RT -> must hit intra-session pair pool with 0 fg vkCreateImage / vkAllocateMemory.
    atomic_store_explicit(&g_fg_create_img, 0, memory_order_relaxed);
    atomic_store_explicit(&g_fg_alloc_mem, 0, memory_order_relaxed);
    atomic_store_explicit(&g_count_fg, 1, memory_order_release);
    GPU(nvn_gpu_tex_create(&rt_d, &rt2, &err));
    atomic_store_explicit(&g_count_fg, 0, memory_order_release);
    const unsigned pool_fg_img = atomic_load_explicit(&g_fg_create_img, memory_order_relaxed);
    const unsigned pool_fg_mem = atomic_load_explicit(&g_fg_alloc_mem, memory_order_relaxed);
    verify_rt_clear(rt2, 0.0f, 1.0f, 0.0f, "s1-rt2-pooled");

    uint64_t st1[TIP_STAT_N] = {0};
    if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(st1);
    CHECK(st1[TIP_STAT_POOL_PUT] >= 1 && st1[TIP_STAT_POOL_HIT] >= 1,
          "s1 intra-session dedicated pool expected put>=1 hit>=1 got put=%llu hit=%llu",
          (unsigned long long)st1[TIP_STAT_POOL_PUT], (unsigned long long)st1[TIP_STAT_POOL_HIT]);
    CHECK(pool_fg_img == 0 && pool_fg_mem == 0,
          "s1 pool hit must do 0 fg vkCreateImage/vkAllocateMemory got img=%u mem=%u",
          pool_fg_img, pool_fg_mem);
    printf("teximg-pre s1 pool_put=%llu pool_hit=%llu fg_img=%u fg_mem=%u\n",
           (unsigned long long)st1[TIP_STAT_POOL_PUT], (unsigned long long)st1[TIP_STAT_POOL_HIT],
           pool_fg_img, pool_fg_mem);

    nvn_gpu_tex_release(rt2);
    nvn_gpu_tex_release(big1);
    nvn_gpu_tex_release(big2);
    GPU(nvn_gpu_close(5000000000ull, &err));

    struct stat ms;
    CHECK(stat(manifest, &ms) == 0 && ms.st_size > 0, "s1 close must flush non-empty manifest %s", manifest);

    // Save s1 manifest header + dedicated RT row template & verify real alloc_ns (< 60s, no uptime pollution).
    char s1_hdr[256] = {0};
    unsigned rt_f[18] = {0};
    int have_rt_tpl = 0;
    {
        FILE *mf = fopen(manifest, "r");
        if (mf) {
            if (fgets(s1_hdr, sizeof s1_hdr, mf)) {
                char ln[384];
                while (fgets(ln, sizeof ln, mf)) {
                    unsigned f[18] = {0}, pk = 0, ded = 0;
                    unsigned long long rb = 0, tns = 0;
                    if (sscanf(ln, "%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%x\t%x\t%u\t%u\t%u\t%u\t%x\t%x\t%u\t%llu\t%llu\t%u",
                               &f[0], &f[1], &f[2], &f[3], &f[4], &f[5], &f[6], &f[7], &f[8], &f[9],
                               &f[10], &f[11], &f[12], &f[13], &f[14], &f[15], &f[16], &f[17],
                               &pk, &rb, &tns, &ded) == 22) {
                        CHECK(tns > 0 && tns < 60000000000ull,
                              "s1 manifest alloc_ns must be real delta (<60s) got %llu", (unsigned long long)tns);
                        if (ded == 1 && !have_rt_tpl) {
                            memcpy(rt_f, f, sizeof rt_f);
                            have_rt_tpl = 1;
                        }
                    }
                }
            }
            fclose(mf);
        }
        CHECK(have_rt_tpl, "s1 manifest must contain dedicated RT template row");
        CHECK(!strncmp(s1_hdr, "S2A_PRE_V1\tteximg\t", 18) && strchr(s1_hdr, '\n'),
              "s1 manifest header comes from the shared prebuild layer: %s", s1_hdr);
    }

    // ---- Session 2: cross-session async pre-creation claim (2x gt4m + 1x dedicated RT) ----
    GPU(nvn_gpu_open(&od, &err));
    uint64_t st2[TIP_STAT_N] = {0};
    for (int wait = 0; wait < 300; wait++) {
        if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(st2);
        if (st2[TIP_STAT_PRE_OK] >= 3) break;
        sleep_ms(10);
    }
    CHECK(st2[TIP_STAT_MANIFEST_ROWS] >= 2 && st2[TIP_STAT_PRE_OK] >= 3,
          "s2 worker expected manifest>=2 pre_ok>=3 got manifest=%llu pre_ok=%llu skip_mem=%llu",
          (unsigned long long)st2[TIP_STAT_MANIFEST_ROWS], (unsigned long long)st2[TIP_STAT_PRE_OK],
          (unsigned long long)st2[TIP_STAT_PRE_SKIP_MEM]);

    atomic_store_explicit(&g_fg_create_img, 0, memory_order_relaxed);
    atomic_store_explicit(&g_fg_alloc_mem, 0, memory_order_relaxed);
    atomic_store_explicit(&g_count_fg, 1, memory_order_release);
    nvn_gpu_tex s2_big1 = NULL, s2_big2 = NULL, s2_rt = NULL;
    GPU(nvn_gpu_tex_create(&big_d, &s2_big1, &err));
    GPU(nvn_gpu_tex_create(&big_d, &s2_big2, &err));
    GPU(nvn_gpu_tex_create(&rt_d, &s2_rt, &err));
    atomic_store_explicit(&g_count_fg, 0, memory_order_release);

    const unsigned s2_fg_img = atomic_load_explicit(&g_fg_create_img, memory_order_relaxed);
    const unsigned s2_fg_mem = atomic_load_explicit(&g_fg_alloc_mem, memory_order_relaxed);
    if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(st2);
    CHECK(st2[TIP_STAT_PRE_HIT] >= 3, "s2 expected pre_hit>=3 got %llu", (unsigned long long)st2[TIP_STAT_PRE_HIT]);
    CHECK(s2_fg_img == 0 && s2_fg_mem == 0,
          "s2 pre-created claim must do 0 fg vkCreateImage/vkAllocateMemory got img=%u mem=%u",
          s2_fg_img, s2_fg_mem);
    verify_rt_clear(s2_rt, 0.0f, 0.0f, 1.0f, "s2-rt-pre");
    verify_gt4m_upload(s2_big1, "s2-big1-pre");
    printf("teximg-pre s2 manifest=%llu pre_ok=%llu pre_hit=%llu fg_img=%u fg_mem=%u\n",
           (unsigned long long)st2[TIP_STAT_MANIFEST_ROWS], (unsigned long long)st2[TIP_STAT_PRE_OK],
           (unsigned long long)st2[TIP_STAT_PRE_HIT], s2_fg_img, s2_fg_mem);

    nvn_gpu_tex_release(s2_rt);
    nvn_gpu_tex_release(s2_big1);
    nvn_gpu_tex_release(s2_big2);
    GPU(nvn_gpu_close(5000000000ull, &err));

    // ---- Session 3: 60s TTL eviction of unclaimed pre-created handles ----
    GPU(nvn_gpu_open(&od, &err));
    uint64_t st3[TIP_STAT_N] = {0};
    for (int wait = 0; wait < 300; wait++) {
        if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(st3);
        if (st3[TIP_STAT_PRE_OK] >= 3) break;
        sleep_ms(10);
    }
    CHECK(nvn_vk_teximg_pre_test_expire != NULL, "nvn_vk_teximg_pre_test_expire hook missing");
    if (nvn_vk_teximg_pre_test_expire) nvn_vk_teximg_pre_test_expire();
    for (int wait = 0; wait < 200; wait++) {
        if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(st3);
        if (st3[TIP_STAT_EXPIRED] >= 3 && st3[TIP_STAT_HELD_BYTES] == 0) break;
        sleep_ms(10);
    }
    CHECK(st3[TIP_STAT_EXPIRED] >= 3 && st3[TIP_STAT_HELD_BYTES] == 0,
          "s3 TTL eviction expected expired>=3 held=0 got expired=%llu held=%llu",
          (unsigned long long)st3[TIP_STAT_EXPIRED], (unsigned long long)st3[TIP_STAT_HELD_BYTES]);
    printf("teximg-pre s3 ttl_expired=%llu held=%llu\n",
           (unsigned long long)st3[TIP_STAT_EXPIRED], (unsigned long long)st3[TIP_STAT_HELD_BYTES]);
    GPU(nvn_gpu_close(5000000000ull, &err));

    // ---- Session 4: kill-switch nvk_teximg_pre=0 ----
    g_tip_flag = 0;
    GPU(nvn_gpu_open(&od, &err));
    sleep_ms(50);
    nvn_gpu_tex k_rt = NULL;
    GPU(nvn_gpu_tex_create(&rt_d, &k_rt, &err));
    nvn_gpu_tex_release(k_rt);
    uint64_t st4[TIP_STAT_N] = {0};
    if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(st4);
    CHECK(st4[TIP_STAT_PRE_OK] == 0 && st4[TIP_STAT_PRE_HIT] == 0 &&
          st4[TIP_STAT_POOL_PUT] == 0 && st4[TIP_STAT_POOL_HIT] == 0,
          "s4 kill-switch expected all 0 got pre_ok=%llu pre_hit=%llu pool_put=%llu pool_hit=%llu",
          (unsigned long long)st4[TIP_STAT_PRE_OK], (unsigned long long)st4[TIP_STAT_PRE_HIT],
          (unsigned long long)st4[TIP_STAT_POOL_PUT], (unsigned long long)st4[TIP_STAT_POOL_HIT]);
    printf("teximg-pre s4 off pre_ok=%llu pre_hit=%llu pool_put=%llu pool_hit=%llu\n",
           (unsigned long long)st4[TIP_STAT_PRE_OK], (unsigned long long)st4[TIP_STAT_PRE_HIT],
           (unsigned long long)st4[TIP_STAT_POOL_PUT], (unsigned long long)st4[TIP_STAT_POOL_HIT]);
    GPU(nvn_gpu_close(5000000000ull, &err));

    // ---- Session 5: >96 rows & >160 ready slots (100 rows, 15x peak=12 + 85x peak=1 = 265 inst) ----
    if (have_rt_tpl) {
        FILE *mf = fopen(manifest, "w");
        REQUIRE(mf != NULL);
        fputs(s1_hdr, mf);
        for (unsigned i = 0; i < 100; i++) {
            const unsigned w = 128 + i, h = 128;
            const unsigned pk = i < 15 ? 12u : 1u;
            const unsigned long long rb = (unsigned long long)w * h * 4ull;
            const unsigned long long tns = (unsigned long long)(200 - i) * 100000ull;
            fprintf(mf, "%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%x\t%x\t%u\t%u\t%u\t%u\t%x\t%x\t%u\t%llu\t%llu\t1\t0\t%u\n",
                    rt_f[0], rt_f[1], rt_f[2], rt_f[3], w, h, rt_f[6], rt_f[7], rt_f[8], rt_f[9],
                    rt_f[10], rt_f[11], rt_f[12], rt_f[13], rt_f[14], rt_f[15], rt_f[16], rt_f[17],
                    pk, rb, tns, pk);
        }
        fclose(mf);

        g_tip_flag = 1; g_tip_mb = 256;
        GPU(nvn_gpu_open(&od, &err));
        uint64_t st5[TIP_STAT_N] = {0};
        for (int wait = 0; wait < 500; wait++) {
            if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(st5);
            if (st5[TIP_STAT_PRE_OK] >= 265) break;
            sleep_ms(10);
        }
        CHECK(st5[TIP_STAT_MANIFEST_ROWS] >= 100 && st5[TIP_STAT_PRE_OK] >= 170,
              "s5 >96/>160 cap expected manifest>=100 pre_ok>=170 got manifest=%llu pre_ok=%llu",
              (unsigned long long)st5[TIP_STAT_MANIFEST_ROWS], (unsigned long long)st5[TIP_STAT_PRE_OK]);

        nvn_gpu_tex_desc tail_d = make_rt_desc();
        tail_d.d.width = 128 + 99; tail_d.d.height = 128;
        atomic_store_explicit(&g_fg_create_img, 0, memory_order_relaxed);
        atomic_store_explicit(&g_fg_alloc_mem, 0, memory_order_relaxed);
        atomic_store_explicit(&g_count_fg, 1, memory_order_release);
        nvn_gpu_tex tail_rt = NULL;
        GPU(nvn_gpu_tex_create(&tail_d, &tail_rt, &err));
        atomic_store_explicit(&g_count_fg, 0, memory_order_release);
        const unsigned s5_fg_img = atomic_load_explicit(&g_fg_create_img, memory_order_relaxed);
        const unsigned s5_fg_mem = atomic_load_explicit(&g_fg_alloc_mem, memory_order_relaxed);
        CHECK(s5_fg_img == 0 && s5_fg_mem == 0,
              "s5 tail row #100 must hit prewarmed pool with 0 fg alloc got img=%u mem=%u", s5_fg_img, s5_fg_mem);
        printf("teximg-pre s5 manifest=%llu pre_ok=%llu tail_fg_img=%u tail_fg_mem=%u\n",
               (unsigned long long)st5[TIP_STAT_MANIFEST_ROWS], (unsigned long long)st5[TIP_STAT_PRE_OK],
               s5_fg_img, s5_fg_mem);
        nvn_gpu_tex_release(tail_rt);
        GPU(nvn_gpu_close(5000000000ull, &err));

        // ---- Session 6: 2-pass Pass-1 coverage guarantee under tight 1 MiB budget ----
        mf = fopen(manifest, "w");
        REQUIRE(mf != NULL);
        fputs(s1_hdr, mf);
        // Key A: 256x256 (256 KiB), peak=12 (3 MiB > 1 MiB budget!), higher alloc_ns
        fprintf(mf, "%u\t%u\t%u\t%u\t256\t256\t%u\t%u\t%u\t%u\t%x\t%x\t%u\t%u\t%u\t%u\t%x\t%x\t12\t262144\t90000000\t1\t0\t12\n",
                rt_f[0], rt_f[1], rt_f[2], rt_f[3], rt_f[6], rt_f[7], rt_f[8], rt_f[9],
                rt_f[10], rt_f[11], rt_f[12], rt_f[13], rt_f[14], rt_f[15], rt_f[16], rt_f[17]);
        // Key B: 260x256 (~260 KiB), peak=1, lower alloc_ns -> Pass 1 must still prebuild 1x Key B!
        fprintf(mf, "%u\t%u\t%u\t%u\t260\t256\t%u\t%u\t%u\t%u\t%x\t%x\t%u\t%u\t%u\t%u\t%x\t%x\t1\t266240\t10000000\t1\t0\t1\n",
                rt_f[0], rt_f[1], rt_f[2], rt_f[3], rt_f[6], rt_f[7], rt_f[8], rt_f[9],
                rt_f[10], rt_f[11], rt_f[12], rt_f[13], rt_f[14], rt_f[15], rt_f[16], rt_f[17]);
        fclose(mf);

        g_tip_flag = 1; g_tip_mb = 1;
        GPU(nvn_gpu_open(&od, &err));
        uint64_t st6[TIP_STAT_N] = {0};
        for (int wait = 0; wait < 300; wait++) {
            if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(st6);
            if (st6[TIP_STAT_PRE_OK] >= 2 && st6[TIP_STAT_PRE_SKIP_MEM] >= 1) break;
            sleep_ms(10);
        }
        nvn_gpu_tex_desc kb_d = make_rt_desc();
        kb_d.d.width = 260; kb_d.d.height = 256;
        atomic_store_explicit(&g_fg_create_img, 0, memory_order_relaxed);
        atomic_store_explicit(&g_fg_alloc_mem, 0, memory_order_relaxed);
        atomic_store_explicit(&g_count_fg, 1, memory_order_release);
        nvn_gpu_tex kb_rt = NULL;
        GPU(nvn_gpu_tex_create(&kb_d, &kb_rt, &err));
        atomic_store_explicit(&g_count_fg, 0, memory_order_release);
        const unsigned s6_fg_img = atomic_load_explicit(&g_fg_create_img, memory_order_relaxed);
        const unsigned s6_fg_mem = atomic_load_explicit(&g_fg_alloc_mem, memory_order_relaxed);
        CHECK(s6_fg_img == 0 && s6_fg_mem == 0,
              "s6 2-pass tight budget must prebuild 1x Key B before Key A peak extras got img=%u mem=%u",
              s6_fg_img, s6_fg_mem);
        printf("teximg-pre s6 2pass pre_ok=%llu skip_mem=%llu kb_fg_img=%u kb_fg_mem=%u\n",
               (unsigned long long)st6[TIP_STAT_PRE_OK], (unsigned long long)st6[TIP_STAT_PRE_SKIP_MEM],
               s6_fg_img, s6_fg_mem);
        nvn_gpu_tex_release(kb_rt);
        GPU(nvn_gpu_close(5000000000ull, &err));
        g_tip_mb = 256;
    }

    // At 1 MiB only one of these 768+ KiB keys fits. A recorded build time over the 60 s sample cap
    // is dropped on load and must not crowd out a genuinely measured key.
    if (have_rt_tpl) {
        FILE *mf = fopen(manifest, "w");
        REQUIRE(mf != NULL);
        fputs(s1_hdr, mf);
        manifest_rt(mf, rt_f, 512, 384, 7200000000000ull, 1, 0);
        manifest_rt(mf, rt_f, 520, 384, 12000000ull, 1, 0);
        REQUIRE(fclose(mf) == 0);
        g_tip_mb = 1;
        g_hitch = 1;
        GPU(nvn_gpu_open(&od, &err));
        uint64_t stats[TIP_STAT_N] = {0};
        for (unsigned wait = 0; wait < 300; wait++) {
            if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(stats);
            if (stats[TIP_STAT_PRE_OK] && stats[TIP_STAT_PRE_SKIP_MEM]) break;
            sleep_ms(10);
        }
        CHECK(stats[TIP_STAT_MANIFEST_ROWS] == 2 && stats[TIP_STAT_PRE_OK] == 1 &&
              stats[TIP_STAT_PRE_SKIP_MEM] == 1, "s7 both keys loaded, only the measured one fits the tight budget");
        char line[640];
        nvn_gpu_tex different = tracked_rt(521, 384, 1, "s7 key-diff width must allocate");
        nvn_gpu_tex texture = tracked_rt(520, 384, 0, "s7 over-cap build time must not displace the measured key");
        nvn_gpu_tex depleted = tracked_rt(520, 384, 1, "s7 second request after claim must allocate");
        nvn_gpu_tex limited = tracked_rt(512, 384, 1, "s7 key skipped on budget must allocate");
        CHECK(nvn_vk_teximg_pre_hitch_take(line, sizeof line) && strstr(line, "manifest=V2 budget=1.0MiB") &&
              strstr(line, "key-diff:width") && strstr(line, "depleted") && strstr(line, "quota "),
              "s7 exclusive miss reasons for three distinct requests: %s", line);
        printf("teximg-pre s7 %s\n", line);
        CHECK(!nvn_vk_teximg_pre_hitch_take(line, sizeof line), "s7 diagnostic frame counters drain once");
        nvn_gpu_tex unknown = tracked_rt(256, 256, 1, "s7 key absent from the manifest must allocate");
        CHECK(nvn_vk_teximg_pre_hitch_take(line, sizeof line) && strstr(line, "unlearned"),
              "s7 absent key has independent unlearned reason: %s", line);
        nvn_gpu_tex_release(unknown);
        nvn_gpu_tex_release(limited); nvn_gpu_tex_release(depleted);
        nvn_gpu_tex_release(texture); nvn_gpu_tex_release(different);
        GPU(nvn_gpu_close(5000000000ull, &err));

        // V2 should attempt the early and frequent key first, even with lower measured latency.
        // That allocation fails on the worker. The other key still prebuilds and the original falls back.
        mf = fopen(manifest, "w");
        REQUIRE(mf != NULL);
        fputs(s1_hdr, mf);
        manifest_rt(mf, rt_f, 512, 384, 6000000ull, 5, 0);
        manifest_rt(mf, rt_f, 256, 384, 40000000ull, 1, 3000);
        REQUIRE(fclose(mf) == 0);
        atomic_store(&g_fail_pre_alloc, 1);
        GPU(nvn_gpu_open(&od, &err));
        memset(stats, 0, sizeof stats);
        for (unsigned wait = 0; wait < 300; wait++) {
            if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(stats);
            if (stats[TIP_STAT_PRE_OK]) break;
            sleep_ms(10);
        }
        atomic_store(&g_fail_pre_alloc, 0);
        const unsigned injected = atomic_load(&g_failed_pre_allocs);
        CHECK(injected >= 1 && stats[TIP_STAT_PRE_OK] == 1, "s8 early frequent key reaches OOM before the second key");
        nvn_gpu_tex backup = tracked_rt(256, 384, 0, "s8 unaffected key still ready");
        nvn_gpu_tex recovery = tracked_rt(512, 384, 1, "s8 foreground retains normal fallback after worker OOM");
        CHECK(nvn_vk_teximg_pre_hitch_take(line, sizeof line) && strstr(line, "manifest=V2") &&
              strstr(line, "build-failed"), "s8 build failure is visible: %s", line);
        nvn_gpu_tex_release(backup); nvn_gpu_tex_release(recovery);
        GPU(nvn_gpu_close(5000000000ull, &err));
        if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(stats);
        CHECK(stats[TIP_STAT_HELD_BYTES] == 0, "s8 OOM and close release all held image bytes");
        printf("teximg-pre s8 worker_oom=%u held_after_close=%llu\n", injected,
               (unsigned long long)stats[TIP_STAT_HELD_BYTES]);

        // ---- Session 9 (Step 2D12-A): Rolling refill clears reason=quota under tight 1 MiB budget,
        //      never exceeds 1 MiB resident budget, respects fg_cold anti-duplicate, and rolls back on refill=0 ----
        {
            mf = fopen(manifest, "w");
            REQUIRE(mf != NULL);
            fputs(s1_hdr, mf);
            // 3 keys x ~786 KiB each (total ~3.1 MiB across peak=1+2+1 > 1 MiB budget)
            manifest_rt_peak(mf, rt_f, 512, 384, 1u, 15000000ull, 1u, 0u);
            manifest_rt_peak(mf, rt_f, 516, 384, 2u, 10000000ull, 2u, 1000u);
            manifest_rt_peak(mf, rt_f, 520, 384, 1u,  8000000ull, 1u, 2000u);
            REQUIRE(fclose(mf) == 0);

            g_tip_flag = 1; g_tip_refill_flag = 1; g_tip_mb = 1; g_hitch = 1;
            if (nvn_vk_teximg_pre_test_mem_guard) nvn_vk_teximg_pre_test_mem_guard(0);
            GPU(nvn_gpu_open(&od, &err));
            memset(stats, 0, sizeof stats);
            for (unsigned wait = 0; wait < 300; wait++) {
                if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(stats);
                if (stats[TIP_STAT_PRE_OK] >= 1 && stats[TIP_STAT_PRE_SKIP_MEM] >= 2) break;
                sleep_ms(10);
            }
            CHECK(stats[TIP_STAT_PRE_OK] == 1 && stats[TIP_STAT_HELD_BYTES] <= (1ull << 20),
                  "s9 initial tight 1MiB burst want pre_ok=1 held<=1MiB got pre_ok=%llu held=%llu",
                  (unsigned long long)stats[TIP_STAT_PRE_OK], (unsigned long long)stats[TIP_STAT_HELD_BYTES]);

            // Foreground cold-creates Key 3 while Key 1 holds the 1 MiB budget -> fg_cold=1 must suppress Key 3 refill
            nvn_gpu_tex k3_fg = tracked_rt(520, 384, 1, "s9 Key 3 cold-built while Key 1 occupies budget");
            (void)nvn_vk_teximg_pre_hitch_take(line, sizeof line);

            // Claim Key 1 -> frees budget -> worker refills Key 2 copy #1
            nvn_gpu_tex k1 = tracked_rt(512, 384, 0, "s9 Key 1 hits initial prewarm");
            uint64_t rcnt = 0;
            for (unsigned wait = 0; wait < 300; wait++) {
                if (nvn_vk_teximg_pre_refill_count) rcnt = nvn_vk_teximg_pre_refill_count();
                if (rcnt >= 1) break;
                sleep_ms(10);
            }
            if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(stats);
            CHECK(rcnt == 1 && stats[TIP_STAT_HELD_BYTES] <= (1ull << 20),
                  "s9 rolling refill copy #1 want refill=1 held<=1MiB got refill=%llu held=%llu",
                  (unsigned long long)rcnt, (unsigned long long)stats[TIP_STAT_HELD_BYTES]);
            nvn_gpu_tex k2_a = tracked_rt(516, 384, 0, "s9 Key 2 copy #1 hits rolling refill");

            // Claiming Key 2 copy #1 frees budget again -> worker refills Key 2 copy #2 (Pass 2)
            for (unsigned wait = 0; wait < 300; wait++) {
                if (nvn_vk_teximg_pre_refill_count) rcnt = nvn_vk_teximg_pre_refill_count();
                if (rcnt >= 2) break;
                sleep_ms(10);
            }
            if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(stats);
            CHECK(rcnt == 2 && stats[TIP_STAT_HELD_BYTES] <= (1ull << 20),
                  "s9 rolling refill copy #2 want refill=2 held<=1MiB got refill=%llu held=%llu",
                  (unsigned long long)rcnt, (unsigned long long)stats[TIP_STAT_HELD_BYTES]);
            nvn_gpu_tex k2_b = tracked_rt(516, 384, 0, "s9 Key 2 copy #2 hits rolling refill");

            // Give worker time after Key 2 copy #2 is claimed: Key 3 was already cold-built by fg -> must NOT refill!
            sleep_ms(60);
            if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(stats);
            rcnt = nvn_vk_teximg_pre_refill_count ? nvn_vk_teximg_pre_refill_count() : 0;
            CHECK(rcnt == 2 && stats[TIP_STAT_PRE_OK] == 3 && stats[TIP_STAT_HELD_BYTES] == 0,
                  "s9 fg_cold must suppress redundant Key 3 refill want refill=2 pre_ok=3 held=0 got %llu/%llu/%llu",
                  (unsigned long long)rcnt, (unsigned long long)stats[TIP_STAT_PRE_OK],
                  (unsigned long long)stats[TIP_STAT_HELD_BYTES]);
            CHECK(!nvn_vk_teximg_pre_hitch_take(line, sizeof line), "s9 refilled Key 2 must leave 0 quota misses: %s", line);
            printf("teximg-pre s9 refill_ok=%llu pre_ok=%llu held=%llu\n",
                   (unsigned long long)rcnt, (unsigned long long)stats[TIP_STAT_PRE_OK],
                   (unsigned long long)stats[TIP_STAT_HELD_BYTES]);
            nvn_gpu_tex_release(k2_b); nvn_gpu_tex_release(k2_a); nvn_gpu_tex_release(k1); nvn_gpu_tex_release(k3_fg);
            GPU(nvn_gpu_close(5000000000ull, &err));

            // ABBA rollback: nvk_teximg_pre_refill=0 must keep Key 2 in quota miss without refilling
            mf = fopen(manifest, "w");
            REQUIRE(mf != NULL);
            fputs(s1_hdr, mf);
            manifest_rt_peak(mf, rt_f, 512, 384, 1u, 15000000ull, 1u, 0u);
            manifest_rt_peak(mf, rt_f, 516, 384, 1u, 10000000ull, 1u, 1000u);
            REQUIRE(fclose(mf) == 0);
            g_tip_refill_flag = 0; g_tip_mb = 1; g_hitch = 1;
            GPU(nvn_gpu_open(&od, &err));
            memset(stats, 0, sizeof stats);
            for (unsigned wait = 0; wait < 300; wait++) {
                if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(stats);
                if (stats[TIP_STAT_PRE_OK] >= 1 && stats[TIP_STAT_PRE_SKIP_MEM] >= 1) break;
                sleep_ms(10);
            }
            nvn_gpu_tex rb1 = tracked_rt(512, 384, 0, "s9b rollback Key 1 hits initial prewarm");
            sleep_ms(60);
            rcnt = nvn_vk_teximg_pre_refill_count ? nvn_vk_teximg_pre_refill_count() : 0;
            CHECK(rcnt == 0, "s9b refill=0 must not refill after claim got %llu", (unsigned long long)rcnt);
            nvn_gpu_tex rb2 = tracked_rt(516, 384, 1, "s9b refill=0 Key 2 must remain quota miss");
            CHECK(nvn_vk_teximg_pre_hitch_take(line, sizeof line) && strstr(line, "quota"),
                  "s9b refill=0 must report quota miss: %s", line);
            nvn_gpu_tex_release(rb2); nvn_gpu_tex_release(rb1);
            GPU(nvn_gpu_close(5000000000ull, &err));
            g_tip_refill_flag = 1;
        }

        // ---- Session 10 (Step 2D12-A): MemAvailable / heap85 headroom guard halts rolling refill cleanly ----
        {
            mf = fopen(manifest, "w");
            REQUIRE(mf != NULL);
            fputs(s1_hdr, mf);
            manifest_rt_peak(mf, rt_f, 512, 384, 1u, 15000000ull, 1u, 0u);
            manifest_rt_peak(mf, rt_f, 516, 384, 1u, 10000000ull, 1u, 1000u);
            REQUIRE(fclose(mf) == 0);
            g_tip_flag = 1; g_tip_refill_flag = 1; g_tip_mb = 1; g_hitch = 1;
            if (nvn_vk_teximg_pre_test_mem_guard) nvn_vk_teximg_pre_test_mem_guard(0);
            GPU(nvn_gpu_open(&od, &err));
            memset(stats, 0, sizeof stats);
            for (unsigned wait = 0; wait < 300; wait++) {
                if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(stats);
                if (stats[TIP_STAT_PRE_OK] >= 1 && stats[TIP_STAT_PRE_SKIP_MEM] >= 1) break;
                sleep_ms(10);
            }
            const uint64_t skip_before = stats[TIP_STAT_PRE_SKIP_MEM];
            if (nvn_vk_teximg_pre_test_mem_guard) nvn_vk_teximg_pre_test_mem_guard(1); // TIP_MISS_MEM_AVAIL
            nvn_gpu_tex g1 = tracked_rt(512, 384, 0, "s10 Key 1 hits initial prewarm");
            sleep_ms(60);
            if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(stats);
            const uint64_t rcnt10 = nvn_vk_teximg_pre_refill_count ? nvn_vk_teximg_pre_refill_count() : 0;
            CHECK(rcnt10 == 0 && stats[TIP_STAT_HELD_BYTES] == 0 && stats[TIP_STAT_PRE_SKIP_MEM] > skip_before,
                  "s10 MemAvailable guard must block rolling refill got refill=%llu held=%llu skip=%llu->%llu",
                  (unsigned long long)rcnt10, (unsigned long long)stats[TIP_STAT_HELD_BYTES],
                  (unsigned long long)skip_before, (unsigned long long)stats[TIP_STAT_PRE_SKIP_MEM]);
            nvn_gpu_tex g2 = tracked_rt(516, 384, 1, "s10 blocked Key 2 falls back to foreground");
            CHECK(nvn_vk_teximg_pre_hitch_take(line, sizeof line) && strstr(line, "mem_avail"),
                  "s10 MemAvailable guard miss must surface mem_avail: %s", line);
            printf("teximg-pre s10 guard=%s\n", line);
            if (nvn_vk_teximg_pre_test_mem_guard) nvn_vk_teximg_pre_test_mem_guard(0);
            nvn_gpu_tex_release(g2); nvn_gpu_tex_release(g1);
            GPU(nvn_gpu_close(5000000000ull, &err));
        }

        // ---- Session 11 (Step 2D12-A): Byte-aware ROI priority (compact high-ROI RT beats giant low-density texture) ----
        {
            mf = fopen(manifest, "w");
            REQUIRE(mf != NULL);
            fputs(s1_hdr, mf);
            // Giant 1600x1600 (~9.77 MiB): alloc=4ms, demand=1, first=2s -> old score 1.33ms > compact 0.77ms
            // Compact 1024x1024 (4 MiB):   alloc=5ms, demand=4, first=25s -> new ROI score 2.3x higher than giant!
            manifest_rt_peak(mf, rt_f, 1600, 1600, 1u, 4000000ull, 1u, 2000u);
            manifest_rt_peak(mf, rt_f, 1024, 1024, 2u, 5000000ull, 4u, 25000u);
            REQUIRE(fclose(mf) == 0);
            g_tip_flag = 1; g_tip_refill_flag = 0; g_tip_mb = 10; g_hitch = 1;
            GPU(nvn_gpu_open(&od, &err));
            memset(stats, 0, sizeof stats);
            for (unsigned wait = 0; wait < 300; wait++) {
                if (nvn_vk_teximg_pre_stats) nvn_vk_teximg_pre_stats(stats);
                if (stats[TIP_STAT_PRE_OK] >= 2 && stats[TIP_STAT_PRE_SKIP_MEM] >= 1) break;
                sleep_ms(10);
            }
            nvn_gpu_tex c1 = tracked_rt(1024, 1024, 0, "s11 ROI priority must prebuild compact RT copy #1");
            nvn_gpu_tex c2 = tracked_rt(1024, 1024, 0, "s11 ROI priority must prebuild compact RT copy #2");
            printf("teximg-pre s11 roi pre_ok=%llu skip_mem=%llu\n",
                   (unsigned long long)stats[TIP_STAT_PRE_OK], (unsigned long long)stats[TIP_STAT_PRE_SKIP_MEM]);
            nvn_gpu_tex_release(c2); nvn_gpu_tex_release(c1);
            GPU(nvn_gpu_close(5000000000ull, &err));
            g_tip_refill_flag = 1; g_tip_mb = 256;
        }
    }

    unlink(manifest);
    rmdir(cache_dir);
    s2a_vk_device_destroy(&dev, 1);
    printf("teximg-pre dq=%d failures=%u\n", g_dq_mode, g_failures);
    return g_failures ? 1 : 0;
}
