// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#define __wrap_vkCreateComputePipelines backend_fixture_create_compute
#include "t_backend_vk.c"
#undef __wrap_vkCreateComputePipelines
#undef nvn_plat_flag
#undef main

static pthread_mutex_t bc_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bc_cv = PTHREAD_COND_INITIALIZER;
static int hold_bc, fail_bc, upload_waits, uncached_bc, destroyed_caches, thread_starts;
static int bc_calls, other_cs, uncached_other, prewarm_flag = -1;
static int bc_worker_known, bc_joins, early_destroy;
static pthread_t bc_worker;
static _Thread_local int watching_upload;

int nvn_plat_flag(const char *name, int dflt) {
    // Count the completion and BC prewarm workers without the texture allocator worker.
    if (!strcmp(name, "nvk_texsub_async")) return 0;
    if (!strcmp(name, "nvk_bcdec_prewarm") && prewarm_flag >= 0) return prewarm_flag;
    return backend_fixture_flag(name, dflt);
}

extern __typeof__(pthread_create) __real_pthread_create;
int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*start)(void *), void *arg) {
    // 录制队列与缓存写盘线程使用分离属性，只比对会话中可 join 的线程。按分离状态判，不按「有没有属性」判：
    // 会进驱动编译器的可 join 线程（BC 预热）带开大栈的属性（nvn_vk_thread.h），属性非空但仍可 join。
    int detach = PTHREAD_CREATE_JOINABLE;
    if (attr && pthread_attr_getdetachstate(attr, &detach)) detach = PTHREAD_CREATE_JOINABLE;
    if (detach == PTHREAD_CREATE_JOINABLE) {
        pthread_mutex_lock(&bc_mu);
        thread_starts++;
        pthread_mutex_unlock(&bc_mu);
    }
    return __real_pthread_create(thread, attr, start, arg);
}

extern __typeof__(pthread_join) __real_pthread_join;
int __wrap_pthread_join(pthread_t thread, void **result) {
    int rc = __real_pthread_join(thread, result);
    pthread_mutex_lock(&bc_mu);
    if (rc == 0 && bc_worker_known && pthread_equal(thread, bc_worker)) bc_joins++;
    pthread_mutex_unlock(&bc_mu);
    return rc;
}

extern __typeof__(pthread_cond_wait) __real_pthread_cond_wait;
int __wrap_pthread_cond_wait(pthread_cond_t *cv, pthread_mutex_t *mu) {
    if (watching_upload) {
        pthread_mutex_lock(&bc_mu);
        upload_waits++;
        pthread_cond_broadcast(&bc_cv);
        pthread_mutex_unlock(&bc_mu);
    }
    return __real_pthread_cond_wait(cv, mu);
}

extern __typeof__(vkDestroyPipelineCache) __real_vkDestroyPipelineCache;
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyPipelineCache(VkDevice device, VkPipelineCache cache,
                                                        const VkAllocationCallbacks *alloc) {
    pthread_mutex_lock(&bc_mu);
    destroyed_caches++;
    early_destroy += bc_worker_known && bc_joins == 0;
    pthread_mutex_unlock(&bc_mu);
    __real_vkDestroyPipelineCache(device, cache, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
        const VkComputePipelineCreateInfo *infos, const VkAllocationCallbacks *alloc, VkPipeline *out) {
    // 该夹具只触发解排和 BC 解码，后者是唯一带两项特化常量的管线。
    const VkSpecializationInfo *spec = count == 1 ? infos->stage.pSpecializationInfo : NULL;
    const int bc = spec && spec->mapEntryCount == 2 && spec->dataSize == 8;
    int reject = 0;
    pthread_mutex_lock(&bc_mu);
    const int cached = cache != VK_NULL_HANDLE && cache == g_plc_rec.last_cache;
    if (bc) {
        if (hold_bc && !bc_worker_known) {
            bc_worker = pthread_self();
            bc_worker_known = 1;
        }
        bc_calls++;
        uncached_bc += !cached;
        pthread_cond_broadcast(&bc_cv);
        while (hold_bc) __real_pthread_cond_wait(&bc_cv, &bc_mu);
        reject = fail_bc;
    } else {
        other_cs++;
        uncached_other += !cached;
    }
    pthread_mutex_unlock(&bc_mu);
    if (reject) {
        *out = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return backend_fixture_create_compute(device, cache, count, infos, alloc, out);
}

static void reset_probe(int hold, int fail) {
    pthread_mutex_lock(&bc_mu);
    hold_bc = hold;
    fail_bc = fail;
    bc_calls = upload_waits = uncached_bc = other_cs = uncached_other = 0;
    thread_starts = destroyed_caches = 0;
    bc_worker_known = bc_joins = early_destroy = 0;
    pthread_mutex_unlock(&bc_mu);
}

static int wait_observed(const int *count) {
    struct timespec end;
    clock_gettime(CLOCK_REALTIME, &end);
    end.tv_sec += 3;
    pthread_mutex_lock(&bc_mu);
    while (!*count) {
        if (pthread_cond_timedwait(&bc_cv, &bc_mu, &end) != 0) break;
    }
    const int seen = *count != 0;
    pthread_mutex_unlock(&bc_mu);
    return seen;
}

static void release_compile(void) {
    pthread_mutex_lock(&bc_mu);
    hold_bc = 0;
    pthread_cond_broadcast(&bc_cv);
    pthread_mutex_unlock(&bc_mu);
}

struct upload_result { nvn_gpu_tex tex; nvn_gpu_rc rc; nvn_gpu_err err; };
static void *upload(void *arg) {
    static const uint8_t blocks[8] = {0xe0, 0x07, 0, 0xf8, 0, 0, 0, 0};
    struct upload_result *r = arg;
    nvn_gpu_cmd cmd = begin_cmd();
    watching_upload = 1;
    nvn_gpu_tex_upload(cmd, r->tex, 0, 0, NULL, blocks, 8, 8);
    watching_upload = 0;
    r->rc = nvn_gpu_cmd_commit(cmd, 1, on_done, NULL, &r->err);
    if (OK(r->rc)) r->rc = nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &r->err);
    return NULL;
}

static int close_ok(void) {
    nvn_gpu_err e = {0};
    const nvn_gpu_rc rc = nvn_gpu_close(5000000000ull, &e);
    CHECK(OK(rc), "bcdec close: %d %s", rc.code, e.why);
    return OK(rc);
}

static int warm_and_upload(int fail) {
    reset_probe(1, fail);
    if (!open_backend()) return 0;
    CHECK(other_cs > 0 && !uncached_other, "session helper pipeline must receive non-null cache");
    const int started = wait_observed(&bc_calls);
    CHECK(started, "BC compile must start before any upload");
    if (!started) return close_ok();
    struct upload_result r = {.tex = make_tex(4, 4, NVN_FORMAT_RGBA_DXT1, NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD)};
    pthread_t t;
    const int created = r.tex && pthread_create(&t, NULL, upload, &r) == 0;
    CHECK(created, "BC first upload thread");
    if (created) CHECK(wait_observed(&upload_waits), "first upload must wait for running BC compile");
    release_compile();
    if (created) {
        pthread_join(t, NULL);
        if (fail)
            CHECK(r.rc.code == NVN_GPU_E_DEVICE && strstr(r.err.why, "s3tc compute pipeline failed"),
                  "BC failure surfaces only on upload, with family: %d %s", r.rc.code, r.err.why);
        else CHECK(OK(r.rc), "BC first upload uses prewarmed decoder: %d %s", r.rc.code, r.err.why);
    }
    if (r.tex) nvn_gpu_tex_release(r.tex);
    struct c88_run cache = {0};
    nvn_gpu_stats(c88_stat_cb, &cache, 0);
    CHECK(cache.st_made == (uint64_t)(other_cs + (fail ? 0 : NVN_VK_BCDEC_VARIANTS)),
          "aux and BC pipelines count towards cache generation: %llu", (unsigned long long)cache.st_made);
    if (!close_ok()) return 0;
    CHECK(bc_joins == 1 && !early_destroy, "close must join prewarm before cache destruction");
    CHECK(bc_calls == (fail ? 1 : NVN_VK_BCDEC_VARIANTS) && !uncached_bc,
          "BC variants compile once with session cache: calls=%d uncached=%d", bc_calls, uncached_bc);
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    char why[192] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) return 2;
    g_desc.host_device = &g_dev;
    g_dev.bc_decode_mask = 0;
    reset_probe(0, 0);
    if (!open_backend()) return 2;
    const int normal_threads = thread_starts;
    CHECK(normal_threads == 1, "mask zero starts only the completion worker: %d", normal_threads);
    if (!close_ok()) return 2;
    CHECK(bc_calls == 0, "mask zero must avoid BC compile");
    g_dev.bc_decode_mask = 1u << (NVN_FORMAT_RGBA_DXT1 - NVN_FORMAT_RGB_DXT1);
    prewarm_flag = 0;
    reset_probe(0, 0);
    if (!open_backend()) return 2;
    CHECK(thread_starts == normal_threads && bc_calls == 0, "opt-out and mask zero start no BC worker");
    struct upload_result r = {.tex = make_tex(4, 4, NVN_FORMAT_RGBA_DXT1, NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD)};
    if (!r.tex) return 2;
    upload(&r);
    nvn_gpu_tex_release(r.tex);
    CHECK(OK(r.rc) && bc_calls == NVN_VK_BCDEC_VARIANTS && !uncached_bc,
          "opt-out uses cached lazy decoder: %d %s", r.rc.code, r.err.why);
    if (!close_ok()) return 2;
    prewarm_flag = -1;
    g_desc.cache_dir = argv[1];
    if (!warm_and_upload(0) || !warm_and_upload(1)) return 2;
    CHECK(g_plc_rec.last_initial > 0, "short prewarm session cache must load at next open");

    // 失败只记结果，未上传 BC 的会话照常关。超时时保留缓存在内的会话资源。
    reset_probe(1, 1);
    if (!open_backend()) return 2;
    const int started = wait_observed(&bc_calls);
    CHECK(started && thread_starts == normal_threads + 1, "one BC prewarm worker for decode mask");
    if (started) {
        nvn_gpu_err e = {0};
        CHECK(nvn_gpu_close(0, &e).code == NVN_GPU_E_TIMEOUT && destroyed_caches == 0,
              "close timeout must retain cache while BC compile is running: %s", e.why);
    }
    release_compile();
    if (!close_ok()) return 2;
    CHECK(bc_calls == 1, "close finishes failed prewarm without exposing unused BC error");
    CHECK(bc_joins == 1 && !early_destroy, "close retry must join prewarm before cache destruction");
    s2a_vk_device_destroy(&g_dev, 1);
    printf("BCDEC prewarm failures=%d\n", g_fail);
    return g_fail != 0;
}
