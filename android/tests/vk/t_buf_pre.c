// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#include "nvn_backend.h"
#include "nvn_plat_vk.h"
#include "rp_exec.h"
#include "s2a_hostapi.h"
#include "vk_device.h"
#include <pthread.h>
#include <sched.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MIB (1024ull * 1024)
// Keep the driver allocation counter distinct from an 8 MiB small-buffer slab.
#define LARGE (9 * MIB)
void nvn_vk_buf_pre_start(const char *, const char *, const char *, const char *) __attribute__((weak));
void nvn_vk_buf_pre_pool_add(const void *, uint64_t, uint32_t) __attribute__((weak));
nvn_gpu_rc nvn_vk_buf_pre_mirror_create(const void *, uint64_t, uint64_t *, nvn_gpu_buf *, nvn_gpu_err *) __attribute__((weak));
void nvn_vk_buf_pre_used(const void *, uint64_t) __attribute__((weak));
void nvn_vk_buf_pre_stop(void) __attribute__((weak));
void nvn_vk_buf_pre_pool_del(const void *) __attribute__((weak));
void nvn_vk_buf_pre_pool_invalidate(const void *, uint64_t) __attribute__((weak));
void nvn_vk_buf_pre_test_expire(const void *) __attribute__((weak));
void rp_buf_reset(void);

#define main buf_pre_other_fixture_main
#define guest dispatch_guest
#define err dispatch_err
#define rp_pool_find dispatch_pool_find
#define nvn_plat_flag dispatch_flag
#define nvn_plat_log dispatch_log
#define nvn_plat_vk_instance_exts dispatch_instance_exts
#define nvn_plat_vk_surface_create dispatch_surface_create
#define nvn_plat_window_size dispatch_window_size
#define nvn_plat_safepoint dispatch_safepoint
#include "t_replay_dispatch_barrier.c"
#undef main
#undef guest
#undef err
#undef rp_pool_find
#undef nvn_plat_flag
#undef nvn_plat_log
#undef nvn_plat_vk_instance_exts
#undef nvn_plat_vk_surface_create
#undef nvn_plat_window_size
#undef nvn_plat_safepoint
#undef REQUIRE
#undef GPU
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "buf_pre assertion at %d: %s\n", __LINE__, #x); exit(2); } } while (0)
#define GPU(x) REQUIRE(nvn_gpu_ok(x))

static nvn_gpu_err err;
static int dq, enabled = 1;
static alignas(4096) unsigned char guest[LARGE];
static const char *content_scope = "game-content";
static _Atomic unsigned published, ready, rejected, waiting, claims, reservations_denied, vk_denied;
static _Atomic int vk_tight;   // 1 = 跨局预建共用层的显存预算读数报「已用 90%」（backend_vulkan_pre.inc 第二条水位）
static _Atomic unsigned live, peak_live, manifest_reads, worker_10m;
static _Atomic uint64_t hold_bytes = LARGE, delay_bytes;
static _Atomic uint64_t test_clock_ns;   // 非 0 = 前台线程读这个时钟，不读真实时间：清单按分配耗时决定记不记，机器一忙真实耗时就会多记
static _Atomic int hold_alloc, alloc_entered, fail_worker, reader_returned;
enum { FAIL_ALLOC = 1, FAIL_BIND, FAIL_MAP };
static pthread_mutex_t alloc_mu = PTHREAD_MUTEX_INITIALIZER;
static VkDeviceMemory target_allocs[8];

int rp_pool_find(uint64_t addr, uint64_t n, const uint8_t **mem, uint64_t *size) {
    const uintptr_t base = (uintptr_t)guest;
    if (addr < base || n > LARGE || addr - base > LARGE - n) return 0;
    if (mem) *mem = guest;
    if (size) *size = LARGE;
    return 1;
}
static _Thread_local int is_foreground;
static _Atomic unsigned async_allocs, sync_allocs;
static _Atomic uint64_t available = 4 * 1024 * MIB;

const char *const *nvn_plat_vk_instance_exts(uint32_t *n) { *n = 0; return NULL; }
VkResult nvn_plat_vk_surface_create(VkInstance i, void *w, VkSurfaceKHR *s) {
    *s = VK_NULL_HANDLE;
    return VK_ERROR_EXTENSION_NOT_PRESENT;
}
int nvn_plat_window_size(void *w, uint32_t *x, uint32_t *y) { return 0; }
void nvn_plat_safepoint(void) {}
int nvn_plat_flag(const char *name, int fallback) {
    if (!strcmp(name, "nvk_buf_pre")) return enabled;
    if (!strcmp(name, "nvk_buf_pre_diag")) return 1;
    if (!strcmp(name, "nvk_dq")) return dq;
    return fallback;
}
void nvn_plat_log(int level, const char *category, const char *line) {
    fprintf(stderr, "[%s] %s\n", category, line);
    if (strcmp(category, "buf_pre")) return;
    if (!strncmp(line, "manifest published", 18)) atomic_fetch_add(&published, 1);
    if (!strncmp(line, "worker-ready ", 13)) atomic_fetch_add(&ready, 1);
    if (!strncmp(line, "worker-begin ", 13) && strstr(line, " bytes=10485760 "))
        atomic_fetch_add(&worker_10m, 1);
    if (!strncmp(line, "worker-rejected ", 16)) atomic_fetch_add(&rejected, 1);
    if (!strncmp(line, "foreground-wait ", 16)) atomic_fetch_add(&waiting, 1);
    if (!strncmp(line, "claim-", 6)) atomic_fetch_add(&claims, 1);
    if (!strncmp(line, "reserve-denied ", 15)) atomic_fetch_add(&reservations_denied, 1);
    if (!strncmp(line, "reserve-denied ", 15) && strstr(line, " why=vk_budget ")) atomic_fetch_add(&vk_denied, 1);
}
// 共用层显存预算替身：不收紧时回 0 = 照常读驱动（lavapipe 有没有 VK_EXT_memory_budget 都行）
int pre_test_vk_budget(uint64_t *use, uint64_t *bud) {
    if (!atomic_load(&vk_tight)) return -1;
    *bud = 1000 * MIB; *use = 900 * MIB;
    return 1;
}

static int query_memory(void *host, s2a_host_meminfo *out) {
    out->total_bytes = 6 * 1024 * MIB;
    out->available_bytes = atomic_load(&available);
    return 0;
}
const s2a_host_api_v1 *s2a_host_get(void) {
    static const s2a_host_meminfo_v1 mem = {.query = query_memory};
    static const s2a_host_api_v1 api = {.meminfo = &mem};
    return &api;
}

VkResult __real_vkAllocateMemory(VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *);
void __real_vkFreeMemory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks *);
VkResult __real_vkBindBufferMemory(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
VkResult __real_vkMapMemory(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **);
int __real_clock_gettime(clockid_t, struct timespec *);

int __wrap_clock_gettime(clockid_t id, struct timespec *ts) {
    if (!is_foreground || !atomic_load(&test_clock_ns)) return __real_clock_gettime(id, ts);
    const uint64_t t = atomic_fetch_add(&test_clock_ns, 1000);   // 每读一次走 1 微秒：首用提前量为 0 的行不合法
    *ts = (struct timespec){(time_t)(t / 1000000000u), (long)(t % 1000000000u)};
    return 0;
}

VkResult __wrap_vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo *alloc, const VkAllocationCallbacks *cb, VkDeviceMemory *out) {
    const int target = alloc->allocationSize == LARGE;
    const int worker = !is_foreground;
    if (!worker && alloc->allocationSize == atomic_load(&delay_bytes)) {
        atomic_fetch_add(&test_clock_ns, 6000000);   // 过记录门槛（3 毫秒）的那几个池
    }
    if (worker && alloc->allocationSize == atomic_load(&hold_bytes) && atomic_load(&hold_alloc)) {
        atomic_store(&alloc_entered, 1);
        while (atomic_load(&hold_alloc)) sched_yield();
    }
    if (target && worker && atomic_load(&fail_worker) == FAIL_ALLOC) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkResult result = __real_vkAllocateMemory(d, alloc, cb, out);
    if (target && result == VK_SUCCESS) {
        if (worker) atomic_fetch_add(&async_allocs, 1);
        else atomic_fetch_add(&sync_allocs, 1);
        pthread_mutex_lock(&alloc_mu);
        size_t i = 0;
        while (i < 8 && target_allocs[i]) ++i;
        REQUIRE(i < 8);
        target_allocs[i] = *out;
        unsigned n = atomic_fetch_add(&live, 1) + 1;
        if (n > atomic_load(&peak_live)) atomic_store(&peak_live, n);
        pthread_mutex_unlock(&alloc_mu);
    }
    return result;
}

void __wrap_vkFreeMemory(VkDevice d, VkDeviceMemory memory, const VkAllocationCallbacks *cb) {
    __real_vkFreeMemory(d, memory, cb);
    pthread_mutex_lock(&alloc_mu);
    for (size_t i = 0; i < 8; ++i) {
        if (target_allocs[i] == memory) {
            target_allocs[i] = VK_NULL_HANDLE;
            atomic_fetch_sub(&live, 1);
            break;
        }
    }
    pthread_mutex_unlock(&alloc_mu);
}

static int fail_stage(VkDeviceMemory memory, int stage) {
    if (is_foreground || atomic_load(&fail_worker) != stage) return 0;
    pthread_mutex_lock(&alloc_mu);
    int fail = 0;
    for (size_t i = 0; i < 8; ++i) fail |= target_allocs[i] == memory;
    pthread_mutex_unlock(&alloc_mu);
    return fail;
}

VkResult __wrap_vkBindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory memory, VkDeviceSize off) {
    return fail_stage(memory, FAIL_BIND) ? VK_ERROR_OUT_OF_DEVICE_MEMORY : __real_vkBindBufferMemory(d, b, memory, off);
}
VkResult __wrap_vkMapMemory(VkDevice d, VkDeviceMemory memory, VkDeviceSize off, VkDeviceSize len,
                           VkMemoryMapFlags flags, void **out) {
    return fail_stage(memory, FAIL_MAP) ? VK_ERROR_MEMORY_MAP_FAILED : __real_vkMapMemory(d, memory, off, len, flags, out);
}

FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode) {
    const char *name = strrchr(path, '/');
    if (name && !strcmp(name, "/buf_pre.tsv") && !strcmp(mode, "r")) atomic_fetch_add(&manifest_reads, 1);
    return __real_fopen(path, mode);
}

static void open_backend(struct s2a_vk_device *dev, const char *dir) {
    nvn_gpu_open_desc desc = {.host_device = dev, .app_label = "buf-pre"};
    GPU(nvn_gpu_open(&desc, &err));
    if (nvn_vk_buf_pre_start) nvn_vk_buf_pre_start(dir, "fixture", content_scope, "modules");
}

static void add_pool(const void *mem, uint64_t size, uint32_t flags) {
    if (nvn_vk_buf_pre_pool_add) nvn_vk_buf_pre_pool_add(mem, size, flags);
}

static nvn_gpu_buf create_mirror(const void *mem, uint64_t size, int used) {
    nvn_gpu_buf b = NULL;
    uint64_t proof = 0;
    if (nvn_vk_buf_pre_mirror_create) {
        GPU(nvn_vk_buf_pre_mirror_create(mem, size, &proof, &b, &err));
        if (used) nvn_vk_buf_pre_used(mem, proof);
    } else GPU(nvn_gpu_buf_create(size, NVN_GPU_MEM_SHARED, NULL, &b, &err));
    return b;
}

static void tick(void) {
    const struct timespec delay = {0, 10000000};
    nanosleep(&delay, NULL);
}

static int wait_for(const _Atomic unsigned *value, unsigned count) {
    for (int n = 0; n < 200; n++) {
        if (atomic_load(value) >= count) return 1;
        tick();
    }
    return 0;
}

static void readback(nvn_gpu_buf mirror) {
    static const uint32_t pattern[] = {0xdec0ded, 0x12345678, 0xfedcba98, 12345};
    nvn_gpu_buf target;
    GPU(nvn_gpu_buf_create(sizeof pattern, NVN_GPU_MEM_SHARED, NULL, &target, &err));
    nvn_gpu_cmd cmd;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    nvn_gpu_buf_write(cmd, mirror, 0, pattern, sizeof pattern);
    nvn_gpu_copy_buf(cmd, mirror, 0, target, 0, sizeof pattern);
    GPU(nvn_gpu_cmd_commit(cmd, 2, NULL, NULL, &err));
    GPU(nvn_gpu_fence_wait(2, 5000000000ull, &err));
    REQUIRE(!memcmp(nvn_gpu_buf_cpu(target), pattern, sizeof pattern));
    nvn_gpu_buf_release(target, NULL, NULL);
}

static void reset_counts(void) {
    REQUIRE(atomic_load(&live) == 0);
    atomic_store(&peak_live, 0);
    atomic_store(&sync_allocs, 0);
    atomic_store(&async_allocs, 0);
    atomic_store(&claims, 0);
    atomic_store(&ready, 0);
    atomic_store(&rejected, 0);
    atomic_store(&waiting, 0);
    atomic_store(&reservations_denied, 0);
    atomic_store(&vk_denied, 0);
    atomic_store(&worker_10m, 0);
}

static void close_backend(void) {
    GPU(nvn_gpu_close(5000000000ull, &err));
    REQUIRE(atomic_load(&live) == 0);
}

static nvn_gpu_buf reader_buf;
static nvn_gpu_rc reader_rc;
static void *reader(void *mem) {
    is_foreground = 1;
    uint64_t proof = 0;
    nvn_gpu_err error;
    reader_rc = nvn_vk_buf_pre_mirror_create(mem, LARGE, &proof, &reader_buf, &error);
    atomic_store(&reader_returned, 1);
    return NULL;
}

static void wait_until_worker_inside_alloc(void) {
    for (int n = 0; n < 200 && !atomic_load(&alloc_entered); n++) tick();
    REQUIRE(atomic_load(&alloc_entered));
}

enum race_case { RACE_CLAIM, RACE_STOP, RACE_REUSE };

static void race(struct s2a_vk_device *dev, const char *dir, const void *pool, enum race_case scenario) {
    reset_counts();
    atomic_store(&reader_returned, 0);
    atomic_store(&alloc_entered, 0);
    atomic_store(&hold_alloc, 1);
    open_backend(dev, dir);
    add_pool(pool, LARGE, 0x24);
    wait_until_worker_inside_alloc();
    pthread_t thread;
    REQUIRE(!pthread_create(&thread, NULL, reader, (void *)pool));
    REQUIRE(wait_for(&waiting, 1));
    REQUIRE(!atomic_load(&reader_returned));
    if (scenario == RACE_REUSE) {
        nvn_vk_buf_pre_pool_del(pool);
        add_pool(pool, LARGE, 0x24);
        REQUIRE(!atomic_load(&reader_returned));
    }
    if (scenario == RACE_STOP) {
        nvn_vk_buf_pre_stop();
        REQUIRE(!pthread_join(thread, NULL));
        REQUIRE(reader_rc.code == NVN_GPU_E_STOPPED && reader_buf == NULL);
        REQUIRE(nvn_gpu_close(1000000, &err).code == NVN_GPU_E_TIMEOUT);
    }
    atomic_store(&hold_alloc, 0);
    if (scenario != RACE_STOP) {
        const int claimed = scenario == RACE_CLAIM;
        REQUIRE(!pthread_join(thread, NULL));
        GPU(reader_rc);
        REQUIRE(reader_buf && atomic_load(&claims) == (unsigned)claimed && atomic_load(&async_allocs) == 1 &&
                atomic_load(&sync_allocs) == (unsigned)!claimed && atomic_load(&peak_live) == 1);
        nvn_gpu_buf_release(reader_buf, NULL, NULL);
    }
    close_backend();
    static const char *const names[] = {"same-result wait", "stop + retry close", "same-address new lifetime"};
    printf("buf_pre DQ=%d ALLOCATING %s: one owner, zero leak\n", dq, names[scenario]);
}

static void negative_input(struct s2a_vk_device *dev, const char *dir, const void *pool, uint32_t flags) {
    reset_counts();
    open_backend(dev, dir);
    add_pool(pool, LARGE, flags);
    for (int n = 0; n < 8; ++n) tick();
    REQUIRE(atomic_load(&async_allocs) == 0);
    close_backend();
}

static void expiry_or_delete(struct s2a_vk_device *dev, const char *dir, const void *pool, int expire) {
    reset_counts();
    open_backend(dev, dir);
    add_pool(pool, LARGE, 0x24);
    REQUIRE(wait_for(&ready, 1));
    REQUIRE(atomic_load(&live) == 1);
    if (expire) nvn_vk_buf_pre_test_expire(pool);
    else nvn_vk_buf_pre_pool_del(pool);
    // Starting another lifetime at the same address while the old ticket is discarded
    // must wait for actual destruction, even when that lifetime has no ticket.
    nvn_gpu_buf b = create_mirror(pool, LARGE, 0);
    REQUIRE(atomic_load(&async_allocs) == 1 && atomic_load(&sync_allocs) == 1 &&
            atomic_load(&peak_live) == 1 && atomic_load(&claims) == 0);
    nvn_gpu_buf_release(b, NULL, NULL);
    close_backend();
}

static void replay_training(struct s2a_vk_device *dev, const char *dir, int train, int exit_without_close) {
    open_backend(dev, dir);
    add_pool(guest, LARGE, 0x24);
    if (!train && nvn_vk_buf_pre_start) REQUIRE(wait_for(&ready, 1));
    uint32_t stamp = 0x1234abcd;
    memcpy(guest, &stamp, sizeof stamp);
    GPU(nvn_gpu_cmd_begin(NULL, &active, &err));
    if (!train && nvn_vk_buf_pre_start) {
        uint64_t key;
        REQUIRE(rp_buf_gpu_write_note((uintptr_t)guest + 4096, sizeof stamp, &key));
        REQUIRE(atomic_load(&claims) == 1);
    }
    nvn_gpu_buf mirror;
    uint64_t off;
    REQUIRE(rp_buf_resolve(active, (uintptr_t)guest, sizeof stamp, &mirror, &off));
    REQUIRE(off == 0);
    GPU(nvn_gpu_cmd_commit(active, 1, NULL, NULL, &err));
    GPU(nvn_gpu_fence_wait(1, 5000000000ull, &err));
    REQUIRE(!memcmp(nvn_gpu_buf_cpu(mirror), &stamp, sizeof stamp));
    if (train && nvn_vk_buf_pre_start) REQUIRE(wait_for(&published, 1));
    if (exit_without_close) {
        REQUIRE(atomic_load(&published) == 1);
        fprintf(stderr, "buf_pre DQ=%d manifest committed while open; exiting without close\n", dq);
        _Exit(0);
    }
    if (!train) readback(mirror);
    rp_buf_reset();
    close_backend();
}

static const struct scout_pool {
    uint64_t bytes;
    uint32_t flags;
    int used;
    int learned;
} scout[] = {
    {527433728, 0x24, 0, 0}, {264404992, 0x24, 1, 1},
    {116391936, 0x18c, 0, 0}, {116391936, 0, 0, 0},
    {39890944, 0x61, 0, 0}, {38236160, 0x21, 0, 0}, {25165824, 0x12, 0, 0},
    {20647936, 0x24, 1, 1}, {17805312, 0x24, 0, 0}, {17694720, 0x21, 0, 0},
    {13561856, 0x61, 0, 0}, {10485760, 0x12, 1, 1}, {8388608, 0x22, 0, 0},
    {7778304, 0x24, 1, 1}, {7409664, 0x22, 1, 0}, {5935104, 0x24, 1, 0},
    {4718592, 0x22, 1, 1}, {4599808, 0x24, 0, 0},
};

static const void *scout_address(size_t i) {
    return (const void *)(uintptr_t)(0x100000000ull + i * 1024 * MIB);
}

static void scout_shape(struct s2a_vk_device *dev) {
    char dir[] = "/tmp/s2a-buf-pre-scout-XXXXXX";
    REQUIRE(mkdtemp(dir));
    char path[256];
    snprintf(path, sizeof path, "%s/buf_pre.tsv", dir);
    atomic_store(&available, 4 * 1024 * MIB);
    reset_counts();
    open_backend(dev, dir);
    struct timespec now;
    REQUIRE(!clock_gettime(CLOCK_MONOTONIC, &now));
    atomic_store(&test_clock_ns, (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec);
    for (size_t i = 0; i < sizeof scout / sizeof scout[0]; ++i) {
        const struct scout_pool *p = &scout[i];
        if (p->flags) add_pool(scout_address(i), p->bytes, p->flags);
        if (p->used) {
            atomic_store(&delay_bytes, p->bytes < 8 * MIB && p->learned ? p->bytes : 0);
            nvn_gpu_buf b = create_mirror(scout_address(i), p->bytes, 1);
            nvn_gpu_buf_release(b, NULL, NULL);
        }
    }
    atomic_store(&delay_bytes, 0);
    const uint64_t extra = 35 * MIB;
    add_pool(scout_address(19), extra, 0x24);
    nvn_gpu_buf training = create_mirror(scout_address(19), extra, 1);
    nvn_gpu_buf_release(training, NULL, NULL);
    close_backend();
    atomic_store(&test_clock_ns, 0);

    char manifest[4096] = {0};
    FILE *f = fopen(path, "rb");
    REQUIRE(f);
    REQUIRE(fread(manifest, 1, sizeof manifest - 1, f) > 0 && feof(f));
    REQUIRE(!fclose(f));
    for (size_t i = 0; i < sizeof scout / sizeof scout[0]; ++i) {
        char key[96];
        snprintf(key, sizeof key, "\n%llu\t%08x\t", (unsigned long long)scout[i].bytes, scout[i].flags);
        REQUIRE((strstr(manifest, key) != NULL) == scout[i].learned);
    }

    open_backend(dev, dir);
    unsigned expected = 0;
    for (size_t i = 0; i < sizeof scout / sizeof scout[0]; ++i) {
        const struct scout_pool *p = &scout[i];
        if (p->flags) add_pool(scout_address(i + 30), p->bytes, p->flags);
        if (p->learned) REQUIRE(wait_for(&ready, ++expected));
    }
    add_pool(scout_address(50), extra, 0x24);
    REQUIRE(wait_for(&reservations_denied, 1));
    REQUIRE(atomic_load(&ready) == 5);
    close_backend();
    printf("buf_pre DQ=%d scout 18 records / 7 consumed / 5 learned / 5 ready; extra 35 MiB denied by total budget\n", dq);

    reset_counts();
    atomic_store(&hold_bytes, scout[1].bytes);
    atomic_store(&alloc_entered, 0);
    atomic_store(&hold_alloc, 1);
    open_backend(dev, dir);
    add_pool(scout_address(1), scout[1].bytes, scout[1].flags);
    wait_until_worker_inside_alloc();
    add_pool(scout_address(11), scout[11].bytes, scout[11].flags);
    nvn_gpu_buf queued = create_mirror(scout_address(11), scout[11].bytes, 0);
    REQUIRE(queued && atomic_load(&claims) == 0);
    nvn_gpu_buf_release(queued, NULL, NULL);
    add_pool(scout_address(51), scout[1].bytes, scout[1].flags);
    // Let the worker run a later independent ticket before close. If QUEUED
    // survived the foreground claim, the older 10 MiB job reaches Vulkan first.
    for (int n = 0; n < 3; ++n) tick();
    add_pool(scout_address(7), scout[7].bytes, scout[7].flags);
    atomic_store(&hold_alloc, 0);
    REQUIRE(wait_for(&ready, 1));
    REQUIRE(atomic_load(&worker_10m) == 0);
    close_backend();
    f = fopen(path, "rb");
    REQUIRE(f);
    memset(manifest, 0, sizeof manifest);
    REQUIRE(fread(manifest, 1, sizeof manifest - 1, f) > 0 && feof(f));
    REQUIRE(!fclose(f));
    REQUIRE(atomic_load(&ready) == 1 && !strstr(manifest, "\n264404992\t00000024\t"));
    printf("buf_pre DQ=%d queued foreground wins; late equal key revokes inflight proof\n", dq);
    REQUIRE(!unlink(path));
    REQUIRE(!rmdir(dir));
}

int main(int argc, char **argv) {
    REQUIRE(argc == 2 || argc == 4);
    dq = atoi(argv[1]);
    is_foreground = 1;
    struct s2a_vk_device dev;
    char why[240];
    REQUIRE(!s2a_vk_device_create(&dev, why, sizeof why));
    if (argc == 4) {
        const int persist = !strcmp(argv[2], "persist");
        REQUIRE(persist || !strcmp(argv[2], "resume"));
        replay_training(&dev, argv[3], persist, persist);
        REQUIRE(atomic_load(&sync_allocs) == 0 && atomic_load(&async_allocs) == 1);
        REQUIRE(!s2a_vk_device_destroy(&dev, 1));
        printf("buf_pre DQ=%d resumed after process exit: worker=1 foreground=0 readback=match\n", dq);
        return 0;
    }
    char dir[] = "/tmp/s2a-buf-pre-XXXXXX";
    REQUIRE(mkdtemp(dir));
    char path[256];
    snprintf(path, sizeof path, "%s/buf_pre.tsv", dir);
    const void *pool = (const void *)(uintptr_t)0x10000000;
    replay_training(&dev, dir, 1, 0);
    replay_training(&dev, dir, 0, 0);
    printf("buf_pre DQ=%d sync_alloc=%u worker_alloc=%u readback=match\n", dq,
           atomic_load(&sync_allocs), atomic_load(&async_allocs));
    REQUIRE(atomic_load(&sync_allocs) == 1 && atomic_load(&async_allocs) == 1);

    enabled = 0;
    const unsigned prior_reads = atomic_load(&manifest_reads);
    const unsigned prior_publications = atomic_load(&published);
    reset_counts();
    open_backend(&dev, dir);
    add_pool(pool, LARGE, 0x24);
    nvn_gpu_buf off_buffer = create_mirror(pool, LARGE, 1);
    nvn_gpu_buf_release(off_buffer, NULL, NULL);
    close_backend();
    REQUIRE(atomic_load(&async_allocs) == 0 && atomic_load(&sync_allocs) == 1);
    REQUIRE(atomic_load(&manifest_reads) == prior_reads && atomic_load(&published) == prior_publications);
    REQUIRE(!access(path, F_OK));
    enabled = 1;
    negative_input(&dev, dir, pool, 0x22);
    content_scope = "other-game";
    negative_input(&dev, dir, pool, 0x24);
    content_scope = "game-content";

    // A partial final record rejects the entire manifest. A partial tmp file
    // alongside the intact published manifest is ignored.
    char committed[2048] = {0};
    FILE *cache = fopen(path, "rb");
    REQUIRE(cache);
    const size_t committed_len = fread(committed, 1, sizeof committed, cache);
    REQUIRE(committed_len > 0 && feof(cache) && !fclose(cache));
    cache = fopen(path, "ab");
    REQUIRE(cache && fputs("partial", cache) >= 0 && !fclose(cache));
    negative_input(&dev, dir, pool, 0x24);
    cache = fopen(path, "wb");
    REQUIRE(cache && fwrite(committed, 1, committed_len, cache) == committed_len && !fclose(cache));
    char partial[256];
    snprintf(partial, sizeof partial, "%s/buf_pre.tsv.tmp.partial", dir);
    cache = fopen(partial, "wb");
    REQUIRE(cache && fputs("partial", cache) >= 0 && !fclose(cache));

    expiry_or_delete(&dev, dir, pool, 1);
    expiry_or_delete(&dev, dir, pool, 0);
    race(&dev, dir, pool, RACE_CLAIM);
    race(&dev, dir, pool, RACE_STOP);
    race(&dev, dir, pool, RACE_REUSE);
    atomic_store(&reader_returned, 0);
    for (int stage = FAIL_ALLOC; stage <= FAIL_MAP; ++stage) {
        reset_counts();
        atomic_store(&fail_worker, stage);
        open_backend(&dev, dir);
        add_pool(pool, LARGE, 0x24);
        REQUIRE(wait_for(&rejected, 1));
        nvn_gpu_buf b = create_mirror(pool, LARGE, 0);
        REQUIRE(atomic_load(&peak_live) == 1 && atomic_load(&sync_allocs) == 1);
        nvn_gpu_buf_release(b, NULL, NULL);
        close_backend();
    }
    atomic_store(&fail_worker, 0);
    atomic_store(&available, 512 * MIB);
    reset_counts();
    open_backend(&dev, dir);
    add_pool(pool, LARGE, 0x24);
    REQUIRE(wait_for(&reservations_denied, 1));
    nvn_gpu_buf b = create_mirror(pool, LARGE, 0);
    REQUIRE(atomic_load(&async_allocs) == 0 && atomic_load(&sync_allocs) == 1);
    nvn_gpu_buf_release(b, NULL, NULL);
    close_backend();
    // 共用层第二条水位：宿主内存够，显存预算已用 90%（> 85%）→ 不预建，前台照常现建
    atomic_store(&available, 4 * 1024 * MIB);
    atomic_store(&vk_tight, 1);
    reset_counts();
    open_backend(&dev, dir);
    add_pool(pool, LARGE, 0x24);
    REQUIRE(wait_for(&vk_denied, 1));
    b = create_mirror(pool, LARGE, 0);
    REQUIRE(atomic_load(&async_allocs) == 0 && atomic_load(&sync_allocs) == 1);
    nvn_gpu_buf_release(b, NULL, NULL);
    close_backend();
    atomic_store(&vk_tight, 0);
    printf("buf_pre DQ=%d pressure, VK budget, TTL, delete, alloc/bind/map rollback, flags and scope: PASS\n", dq);
    scout_shape(&dev);
    REQUIRE(!s2a_vk_device_destroy(&dev, 1));
    REQUIRE(!unlink(path));
    REQUIRE(!unlink(partial));
    REQUIRE(!rmdir(dir));
    return 0;
}
