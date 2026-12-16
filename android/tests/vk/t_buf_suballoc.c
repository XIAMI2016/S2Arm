// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#include "t_backend_vk.c"
#undef nvn_plat_flag
#undef main

enum { COLD = 320, BYTES = 65536, TRACE_MAX = 1024 };
static const uint64_t TIMEOUT_NS = 5000000000ull;
static int pool_disabled, tracking, force_dedicated, force_big_align;
static int fail_big_alloc, fail_big_map, fail_bind;
static unsigned forced_type = UINT32_MAX, actual_type = UINT32_MAX;
static unsigned alias_start, allocs, maps, unmaps, frees, failed_allocs, failed_maps, failed_binds;
static unsigned dedicated_allocs;
static pthread_mutex_t trace_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t trace_cv = PTHREAD_COND_INITIALIZER;
static int block_bind, bind_entered;
static struct mem_record {
    VkDeviceMemory memory;
    VkDeviceSize size;
    unsigned bindings;
    int mapped;
} mem_records[TRACE_MAX];
static struct binding_record {
    VkBuffer buffer;
    unsigned memory;
} binding_records[TRACE_MAX];
static unsigned nmemory, nbindings;
static PFN_vkGetBufferMemoryRequirements2 reqs2_real;

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_bufsub")) return pool_disabled ? 0 : dflt;
    if (!strcmp(name, "nvk_bcdec_prewarm") || !strcmp(name, "nvk_stg_pretouch")) return 0;
    return backend_fixture_flag(name, dflt);
}

static void trace_require(int cond, const char *what) {
    if (cond) return;
    fprintf(stderr, "FAIL %s\n", what);
    exit(1);
}

static unsigned find_memory(VkDeviceMemory memory) {
    for (unsigned i = nmemory; i; i--) if (mem_records[i - 1].memory == memory) return i - 1;
    return TRACE_MAX;
}

static VKAPI_ATTR void VKAPI_CALL reqs2_hook(VkDevice d, const VkBufferMemoryRequirementsInfo2 *q, VkMemoryRequirements2 *r) {
    reqs2_real(d, q, r);
    if (!tracking) return;
    if (forced_type != UINT32_MAX) r->memoryRequirements.memoryTypeBits = 1u << forced_type;
    if (force_big_align) r->memoryRequirements.alignment = 2u << 20;
    if (force_dedicated && r->pNext) {
        VkMemoryDedicatedRequirements *dedicated = r->pNext;
        dedicated->requiresDedicatedAllocation = dedicated->prefersDedicatedAllocation = VK_TRUE;
    }
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __real_vkGetDeviceProcAddr(VkDevice, const char *);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice d, const char *name) {
    PFN_vkVoidFunction proc = __real_vkGetDeviceProcAddr(d, name);
    if (proc && !strcmp(name, "vkGetBufferMemoryRequirements2")) {
        reqs2_real = (PFN_vkGetBufferMemoryRequirements2)proc;
        return (PFN_vkVoidFunction)reqs2_hook;
    }
    return proc;
}

VkResult __real_vkAllocateMemory(VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *);
VkResult __real_vkMapMemory(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **);
void __real_vkUnmapMemory(VkDevice, VkDeviceMemory);
void __real_vkFreeMemory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks *);
VkResult __real_vkBindBufferMemory(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
void __real_vkDestroyBuffer(VkDevice, VkBuffer, const VkAllocationCallbacks *);

VkResult __wrap_vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *cb, VkDeviceMemory *out) {
    VkMemoryAllocateInfo real = *ai;
    pthread_mutex_lock(&trace_mu);
    if (tracking && ai->memoryTypeIndex >= alias_start && actual_type != UINT32_MAX)
        real.memoryTypeIndex = actual_type;   // 两个逻辑 type 都交到 lavapipe 的真实同类型；Vulkan 从未看到伪造的索引
    if (tracking && fail_big_alloc && ai->allocationSize >= (8ull << 20)) {
        failed_allocs++;
        pthread_mutex_unlock(&trace_mu);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    VkResult result = __real_vkAllocateMemory(d, &real, cb, out);
    if (tracking && result == VK_SUCCESS) {
        trace_require(nmemory < TRACE_MAX, "trace memory capacity");
        mem_records[nmemory++] = (struct mem_record){.memory = *out, .size = ai->allocationSize};
        if (!ai->pNext && actual_type == UINT32_MAX) actual_type = real.memoryTypeIndex;
        if (ai->pNext && ((const VkBaseInStructure *)ai->pNext)->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO)
            dedicated_allocs++;
        allocs++;
    }
    pthread_mutex_unlock(&trace_mu);
    return result;
}

VkResult __wrap_vkMapMemory(VkDevice d, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size,
                            VkMemoryMapFlags flags, void **out) {
    pthread_mutex_lock(&trace_mu);
    const unsigned i = find_memory(memory);
    if (i < nmemory && fail_big_map && mem_records[i].size >= (8ull << 20)) {
        failed_maps++;
        pthread_mutex_unlock(&trace_mu);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    const VkResult result = __real_vkMapMemory(d, memory, offset, size, flags, out);
    if (i < nmemory && result == VK_SUCCESS) {
        trace_require(!mem_records[i].mapped, "memory mapped twice");
        mem_records[i].mapped = 1;
        maps++;
    }
    pthread_mutex_unlock(&trace_mu);
    return result;
}

void __wrap_vkUnmapMemory(VkDevice d, VkDeviceMemory memory) {
    pthread_mutex_lock(&trace_mu);
    const unsigned i = find_memory(memory);
    if (i < nmemory) {
        trace_require(mem_records[i].mapped && !mem_records[i].bindings, "unmap while a slab buffer remains bound");
        mem_records[i].mapped = 0;
        unmaps++;
    }
    __real_vkUnmapMemory(d, memory);
    pthread_mutex_unlock(&trace_mu);
}

void __wrap_vkFreeMemory(VkDevice d, VkDeviceMemory memory, const VkAllocationCallbacks *cb) {
    pthread_mutex_lock(&trace_mu);
    const unsigned i = find_memory(memory);
    if (i < nmemory) {
        trace_require(!mem_records[i].bindings && !mem_records[i].mapped, "free while a slab buffer remains bound or mapped");
        mem_records[i].memory = VK_NULL_HANDLE;
        frees++;
    }
    __real_vkFreeMemory(d, memory, cb);
    pthread_mutex_unlock(&trace_mu);
}

VkResult __wrap_vkBindBufferMemory(VkDevice d, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize off) {
    pthread_mutex_lock(&trace_mu);
    if (tracking && fail_bind) {
        failed_binds++;
        pthread_mutex_unlock(&trace_mu);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (tracking && block_bind) {
        bind_entered = 1;
        pthread_cond_broadcast(&trace_cv);
        while (block_bind) pthread_cond_wait(&trace_cv, &trace_mu);
    }
    const VkResult result = __real_vkBindBufferMemory(d, buffer, memory, off);
    const unsigned i = find_memory(memory);
    if (i < nmemory && result == VK_SUCCESS) {
        trace_require(nbindings < TRACE_MAX, "trace binding capacity");
        binding_records[nbindings++] = (struct binding_record){buffer, i};
        mem_records[i].bindings++;
    }
    pthread_mutex_unlock(&trace_mu);
    return result;
}

void __wrap_vkDestroyBuffer(VkDevice d, VkBuffer buffer, const VkAllocationCallbacks *cb) {
    // The trace lock is separate from recorder, submission and allocator locks.
    __real_vkDestroyBuffer(d, buffer, cb);
    pthread_mutex_lock(&trace_mu);
    for (unsigned i = 0; i < nbindings; i++) {
        if (binding_records[i].buffer != buffer) continue;
        mem_records[binding_records[i].memory].bindings--;
        binding_records[i] = binding_records[--nbindings];
        break;
    }
    pthread_mutex_unlock(&trace_mu);
}

static void wait_retire(int expected) {
    for (unsigned i = 0; i < 2000 && atomic_load(&g_retired) < expected; i++) sleep_ms(1);
    trace_require(atomic_load(&g_retired) == expected, "buffer retirement count");
}

static void close_check(void) {
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(TIMEOUT_NS, &err)), "close: %s", err.why);
    printf("bufsub close allocs=%u maps=%u unmaps=%u frees=%u live_bindings=%u\n", allocs, maps, unmaps, frees, nbindings);
    trace_require(allocs == frees && maps == unmaps && nbindings == 0, "close leaked storage");
}

struct pending_create { nvn_gpu_buf b; nvn_gpu_rc r; };
static void *create_during_close(void *arg) {
    struct pending_create *p = arg;
    p->r = nvn_gpu_buf_create(BYTES, NVN_GPU_MEM_SHARED, NULL, &p->b, NULL);
    return NULL;
}

static void close_with_creation(void) {
    struct pending_create p = {0};
    pthread_t thread;
    block_bind = 1;
    trace_require(!pthread_create(&thread, NULL, create_during_close, &p), "creation thread");
    pthread_mutex_lock(&trace_mu);
    while (!bind_entered) pthread_cond_wait(&trace_cv, &trace_mu);
    pthread_mutex_unlock(&trace_mu);
    nvn_gpu_err err = {0};
    const nvn_gpu_rc r = nvn_gpu_close(20000000ull, &err);
    trace_require(r.code == NVN_GPU_E_TIMEOUT, "close did not wait for slab creation");
    pthread_mutex_lock(&trace_mu);
    block_bind = 0;
    pthread_cond_broadcast(&trace_cv);
    pthread_mutex_unlock(&trace_mu);
    trace_require(!pthread_join(thread, NULL), "creation join");
    CHECK(p.r.code == NVN_GPU_E_STOPPED && p.b == NULL, "creation raced with shutdown");
}

int main(int argc, char **argv) {
    pool_disabled = argc > 1 && !strcmp(argv[1], "off");
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "create device: %s\n", why);
        return 2;
    }
    alias_start = g_dev.memory.memoryTypeCount;
    g_desc.host_device = &g_dev;
    g_desc.app_label = "buf-suballoc";
    if (!open_backend()) return 2;
    tracking = 1;

    static uint8_t init[BYTES];
    for (unsigned i = 0; i < BYTES; i++) init[i] = (uint8_t)(i * 11u + (i >> 8));
    nvn_gpu_buf b[COLD] = {0};
    for (unsigned i = 0; i < COLD; i++) {
        init[0] = (uint8_t)i;
        b[i] = make_buf(BYTES, NVN_GPU_MEM_SHARED, init);
        trace_require(b[i] && !memcmp(nvn_gpu_buf_cpu(b[i]), init, BYTES), "byte-exact init");
    }
    const unsigned expected = pool_disabled ? COLD : 3;
    printf("bufsub cold buffers=%u allocs=%u maps=%u expected=%u\n", COLD, allocs, maps, expected);
    trace_require(allocs == expected && maps == expected, "cold allocation/map count");
    if (pool_disabled) {
        close_check();
        s2a_vk_device_destroy(&g_dev, 1);
        return g_fail != 0;
    }

    uint8_t *hole = nvn_gpu_buf_cpu(b[7]);
    nvn_gpu_buf_release(b[7], on_retire, NULL);
    b[7] = NULL;
    wait_retire(1);
    fail_bind = 1;
    nvn_gpu_buf failed = NULL;
    CHECK(!OK(nvn_gpu_buf_create(BYTES, NVN_GPU_MEM_SHARED, NULL, &failed, NULL)) &&
          !failed && failed_binds == 1, "bind failure not surfaced");
    fail_bind = 0;
    b[7] = make_buf(BYTES, NVN_GPU_MEM_SHARED, init);
    trace_require(b[7] && nvn_gpu_buf_cpu(b[7]) == hole && allocs == expected && maps == expected,
                  "hole reuse after bind rollback");

    trace_require(actual_type < alias_start && alias_start + 2 <= VK_MAX_MEMORY_TYPES, "lavapipe alias setup");
    for (unsigned i = 0; i < 2; i++) g_dev.memory.memoryTypes[alias_start + i] = g_dev.memory.memoryTypes[actual_type];
    g_dev.memory.memoryTypeCount += 2;

    forced_type = alias_start;
    nvn_gpu_buf alias = make_buf(BYTES, NVN_GPU_MEM_SHARED, init);
    trace_require(alias && allocs == expected + 1 && maps == expected + 1, "memory type isolation");

    forced_type = alias_start + 1;
    fail_big_alloc = 1;
    nvn_gpu_buf oom = make_buf(BYTES, NVN_GPU_MEM_SHARED, init);
    fail_big_alloc = 0;
    trace_require(oom && failed_allocs == 1 && allocs == expected + 2 && maps == expected + 2,
                  "slab OOM fallback");
    fail_big_map = 1;
    nvn_gpu_buf map = make_buf(BYTES, NVN_GPU_MEM_SHARED, init);
    fail_big_map = 0;
    trace_require(map && failed_maps == 1 && frees == 1 && allocs == expected + 4 && maps == expected + 3,
                  "slab map failure rollback");
    nvn_gpu_buf second = make_buf(BYTES, NVN_GPU_MEM_SHARED, init);
    trace_require(second && allocs == expected + 5 && maps == expected + 4, "slab retry after OOM and map failure");

    forced_type = UINT32_MAX;
    force_dedicated = 1;
    nvn_gpu_buf dedicated = make_buf(BYTES, NVN_GPU_MEM_SHARED, init);
    force_dedicated = 0;
    trace_require(dedicated && dedicated_allocs == 1 && allocs == expected + 6, "required dedicated bypass");
    force_big_align = 1;
    nvn_gpu_buf aligned = make_buf(BYTES, NVN_GPU_MEM_SHARED, init);
    force_big_align = 0;
    trace_require(aligned && allocs == expected + 7, "large alignment bypass");

    extern uint64_t nvn_vk_dbg_dq_recs(void);
    const uint64_t dq_before = nvn_vk_dbg_dq_recs();
    nvn_gpu_cmd cmd = begin_cmd();
    trace_require(cmd != NULL, "copy command begin");
    nvn_gpu_copy_buf(cmd, b[7], 0, b[8], 0, BYTES);
    nvn_gpu_buf_release(b[7], on_retire, NULL);
    b[7] = NULL;
    trace_require(atomic_load(&g_retired) == 1, "recorded buffer retired early");
    nvn_gpu_buf hold = make_buf(BYTES, NVN_GPU_MEM_SHARED, NULL);
    trace_require(hold && nvn_gpu_buf_cpu(hold) != hole, "recorded span reused before GPU completion");
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_cmd_commit(cmd, 1, on_done, NULL, &err)), "commit: %s", err.why);
    CHECK(OK(nvn_gpu_fence_wait(1, TIMEOUT_NS, &err)), "wait: %s", err.why);
    wait_retire(2);
    trace_require(!memcmp(nvn_gpu_buf_cpu(b[8]), init, BYTES), "byte-exact GPU copy");
    trace_require((nvn_vk_dbg_dq_recs() > dq_before) == !!getenv("S2A_TEST_NVK_DQ"), "DQ mode");
    b[7] = make_buf(BYTES, NVN_GPU_MEM_SHARED, NULL);
    trace_require(b[7] && nvn_gpu_buf_cpu(b[7]) == hole, "recorded span not returned after retirement");

    const size_t host_align = g_dev.properties.limits.minMemoryMapAlignment;
    const unsigned before_small = allocs;
    for (unsigned i = 0; i < 2; i++) {
        nvn_gpu_buf odd = make_buf(65, NVN_GPU_MEM_SHARED, init);
        const void *mapped = nvn_gpu_buf_cpu(odd);
        trace_require(mapped && (uintptr_t)mapped % host_align == 0 && !memcmp(mapped, init, 65), "odd buffer alignment and init");
    }
    trace_require(allocs == before_small, "odd buffer slab hit");

    const unsigned before_large = allocs;
    nvn_gpu_buf large = make_buf((4ull << 20) + 4, NVN_GPU_MEM_SHARED, NULL);
    trace_require(large && allocs == before_large + 1, "large shared buffer bypass");
    const unsigned before_private = allocs;
    cmd = begin_cmd();
    trace_require(cmd != NULL, "abort command begin");
    nvn_gpu_slice slice = {0};
    CHECK(OK(nvn_gpu_arena_alloc(cmd, 128, 16, &slice, &err)), "private arena allocation: %s", err.why);
    trace_require(slice.cpu && allocs == before_private + 1, "private arena bypass");
    uint8_t *abort_hole = nvn_gpu_buf_cpu(b[9]);
    nvn_gpu_copy_buf(cmd, b[9], 0, b[10], 0, BYTES);
    nvn_gpu_buf_release(b[9], on_retire, NULL);
    trace_require(atomic_load(&g_retired) == 2, "aborted buffer retired while recording");
    nvn_gpu_cmd_abort(cmd);
    wait_retire(3);
    b[9] = make_buf(BYTES, NVN_GPU_MEM_SHARED, NULL);
    trace_require(b[9] && nvn_gpu_buf_cpu(b[9]) == abort_hole, "aborted span not returned");

    close_with_creation();
    close_check();
    s2a_vk_device_destroy(&g_dev, 1);
    printf("PASS bufsub (%d checks)\n", atomic_load(&g_nchk));
    return g_fail != 0;
}
