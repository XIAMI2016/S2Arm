// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#define nvn_plat_log backend_fixture_log
#include "t_backend_vk.c"
#undef nvn_plat_flag
#undef nvn_plat_log
#undef main

enum { MIB = 1u << 20 };
static pthread_mutex_t test_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t test_cv = PTHREAD_COND_INITIALIZER;
static pthread_t client;
static unsigned entered, live;
static int tracking, hold_worker, fail_worker, fail_16m, fail_8m, fail_8m_once;
static int async_enabled = 1, prof = 1;
static unsigned reports;
static VkDeviceMemory objects[512];

enum { READY, GROW, FAIL, SLABS, SPARE, DIRECT, RESERVE, N_STATS };
void texsub_fixture_stats(uint64_t out[N_STATS]);
void texsub_fixture_report(void);
int texsub_fixture_unlocked(void);
void nvn_gpu_vk_texsub_report_retained(void);

static void require(int ok, const char *what) {
    if (ok) return;
    fprintf(stderr, "FAIL texsub async: %s\n", what);
    exit(1);
}
int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_texsub_diag")) return prof;
    if (!strcmp(name, "nvk_texsub_async")) return async_enabled ? dflt : 0;
    if (!strcmp(name, "nvk_bufsub_async")) return 0;
    if (!strcmp(name, "nvk_stg_pretouch") || !strcmp(name, "nvk_bcdec_prewarm")) return 0;
    return backend_fixture_flag(name, dflt);
}
void nvn_plat_log(int level, const char *cls, const char *line) {
    if (!strcmp(cls, "texsub-async")) reports++;
    backend_fixture_log(level, cls, line);
}
VkResult __real_vkAllocateMemory(VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *);
VkResult __wrap_vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo *a, const VkAllocationCallbacks *cb, VkDeviceMemory *mem) {
    pthread_mutex_lock(&test_mu);
    int fail_alloc = 0;
    if (tracking && !a->pNext && (a->allocationSize == 8 * MIB ||
                                  a->allocationSize == 16 * MIB ||
                                  a->allocationSize == 32 * MIB)) {
        if (!pthread_equal(pthread_self(), client)) {
            entered++;
            pthread_cond_broadcast(&test_cv);
            while (hold_worker) pthread_cond_wait(&test_cv, &test_mu);
            fail_alloc = fail_worker;
        } else {
            require(texsub_fixture_unlocked(), "foreground vkAllocateMemory runs outside the pool lock");
            fail_alloc = (a->allocationSize == 16 * MIB && fail_16m) || (a->allocationSize == 8 * MIB && fail_8m);
            if (a->allocationSize == 8 * MIB && fail_8m_once) {
                fail_8m_once = 0;
                fail_alloc = 1;
            }
        }
    }
    pthread_mutex_unlock(&test_mu);
    if (fail_alloc) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    const VkResult result = __real_vkAllocateMemory(d, a, cb, mem);
    if (result == VK_SUCCESS) {
        pthread_mutex_lock(&test_mu);
        require(live < sizeof objects / sizeof objects[0], "trace capacity");
        objects[live++] = *mem;
        pthread_mutex_unlock(&test_mu);
    }
    return result;
}
void __real_vkFreeMemory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks *);
void __wrap_vkFreeMemory(VkDevice d, VkDeviceMemory mem, const VkAllocationCallbacks *cb) {
    if (mem) {
        pthread_mutex_lock(&test_mu);
        unsigned i = 0;
        while (i < live && objects[i] != mem) i++;
        require(i < live, "VkDeviceMemory freed exactly once");
        objects[i] = objects[--live];
        pthread_mutex_unlock(&test_mu);
    }
    __real_vkFreeMemory(d, mem, cb);
}

static void new_session(int async, int profile) {
    hold_worker = fail_worker = fail_16m = fail_8m = fail_8m_once = 0;
    entered = reports = tracking = 0;
    async_enabled = async;
    prof = profile;
    require(open_backend(), "open backend");
    tracking = 1;
}
static void wait_count(unsigned stat, uint64_t want) {
    for (unsigned i = 0; i < 2000; i++) {
        uint64_t out[N_STATS];
        texsub_fixture_stats(out);
        if (out[stat] == want) return;
        const struct timespec pause = {0, 1000000};
        nanosleep(&pause, NULL);
    }
    require(0, "worker state reached");
}
static void wait_worker(void) {
    pthread_mutex_lock(&test_mu);
    while (!entered) pthread_cond_wait(&test_cv, &test_mu);
    pthread_mutex_unlock(&test_mu);
}
static void release_worker(void) {
    pthread_mutex_lock(&test_mu);
    hold_worker = 0;
    pthread_cond_broadcast(&test_cv);
    pthread_mutex_unlock(&test_mu);
}
static nvn_gpu_tex make_subtexture(void) {
    nvn_gpu_tex t = make_tex(1024, 1024, NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED);
    require(t != NULL, "create suballocation candidate");
    return t;
}
static void close_ok(unsigned expected_reports) {
    nvn_gpu_err e = {0};
    require(OK(nvn_gpu_close(S2A_TEST_FENCE_NS, &e)), "close completed");
    require(live == 0, "close freed every VkDeviceMemory");
    require(reports == expected_reports, "one report per session or quiet when disabled");
}
static void texture_round_trip(nvn_gpu_tex tex) {
    const NVNcopyRegion rect = {0, 0, 0, 16, 16, 1};
    uint8_t src[16 * 16 * 4];
    for (unsigned i = 0; i < sizeof src; i++) src[i] = (uint8_t)(i * 13u);
    nvn_gpu_buf dst = make_buf(sizeof src, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_cmd c = begin_cmd();
    nvn_gpu_err e = {0};
    require(c && dst, "readback objects");
    nvn_gpu_tex_upload(c, tex, 0, 0, &rect, src, 16 * 4, sizeof src);
    nvn_gpu_copy_tex_buf(c, tex, 0, 0, &rect, dst, 0, 16 * 4, sizeof src);
    require(OK(nvn_gpu_cmd_commit(c, 1, NULL, NULL, &e)) &&
            OK(nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &e)), "upload and readback finished");
    require(memcmp(src, buf_cpu(dst), sizeof src) == 0, "exact texture bytes from asynchronous slab");
    nvn_gpu_buf_release(dst, NULL, NULL);
}
static void ready_late_and_retained(void) {
    new_session(1, 1);
    hold_worker = 1;
    make_subtexture();
    make_subtexture();
    wait_worker();
    puts("texsub async worker held in the driver");
    fflush(stdout);

    // Progress even while the driver call on the worker remains blocked.
    make_subtexture();
    wait_count(GROW, 2);
    make_subtexture();
    release_worker();
    wait_count(SPARE, 1);
    nvn_gpu_tex ready = make_subtexture();
    wait_count(READY, 1);
    texture_round_trip(ready);

    texsub_fixture_report();   // sampler must also work while another operation holds the pool lock
    nvn_gpu_vk_texsub_report_retained();
    require(reports == 1, "duplicate retained stop suppressed");
    close_ok(1);
    puts("PASS texsub worker and foreground lock separation, ready hit, exact pixels and retained Stop");
}
static void oom_fallbacks(void) {
    new_session(1, 0);
    fail_worker = 1;
    make_subtexture();
    make_subtexture();
    wait_count(FAIL, 1);
    make_subtexture();
    wait_count(GROW, 2);
    nvn_gpu_vk_texsub_report_retained();
    close_ok(1);

    new_session(0, 0);
    for (unsigned i = 0; i < 4; i++) make_subtexture();
    fail_16m = 1;
    make_subtexture();
    wait_count(GROW, 3);      // 16 MiB refused, then 8 MiB accepted
    make_subtexture();
    fail_8m = 1;
    make_subtexture();
    wait_count(DIRECT, 1);    // Both slab sizes refused, direct image allocation accepted
    close_ok(0);

    new_session(1, 0);
    make_subtexture();
    make_subtexture();
    wait_count(SPARE, 1);
    fail_8m_once = 1;
    require(make_tex(2048, 1024, NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED) != NULL,
            "direct-image OOM retry reclaims speculative backing");
    wait_count(SPARE, 0);
    wait_count(DIRECT, 1);
    close_ok(0);
    puts("PASS texsub async OOM receipt, 16 → 8 MiB → direct fallback and unused spare reclamation");
}
static void close_timeout(void) {
    new_session(1, 0);
    hold_worker = 1;
    make_subtexture();
    make_subtexture();
    wait_worker();
    nvn_gpu_err e = {0};
    require(nvn_gpu_close(20000000, &e).code == NVN_GPU_E_TIMEOUT, "close times out with device retained");
    release_worker();
    close_ok(0);
    new_session(1, 0);
    wait_count(RESERVE, 0);
    wait_count(SLABS, 0);
    make_subtexture();
    close_ok(0);
    puts("PASS texsub close timeout, retry, and reopen free all old slabs");
}
int main(void) {
    client = pthread_self();
    char why[256];
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "create device: %s\n", why);
        return 2;
    }
    g_desc.host_device = &g_dev;
    g_desc.app_label = "texsub-async";
    ready_late_and_retained();
    oom_fallbacks();
    close_timeout();
    s2a_vk_device_destroy(&g_dev, 1);
    return g_fail != 0;
}
