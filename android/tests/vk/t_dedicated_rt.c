// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main feedback_main_unused
#define __wrap_vkGetDeviceProcAddr fixture_get_device_proc_addr
#include "t_feedback.c"
#undef __wrap_vkGetDeviceProcAddr
#undef main

struct allocation_case {
    VkImage image, dedicated_image;
    VkDeviceMemory memory;
    VkDeviceSize required_size, allocated_size, bind_offset;
    int active, prefers, requires, queried, allocations;
};
static struct allocation_case probe;
static _Atomic(VkDeviceMemory) expect_free;
static _Atomic int freed;
static int prefer_rt, force_off, hide_requirements2, deny_dedicated, min_kb_zero, suballoc_mode;
static PFN_vkGetImageMemoryRequirements2 real_requirements2;

int __real_nvn_plat_flag(const char *, int);
int __wrap_nvn_plat_flag(const char *name, int fallback) {
    if (!strcmp(name, "nvk_texmem")) return 1;
    if (!strcmp(name, "nvk_tex_suballoc")) return suballoc_mode ? 1 : 0;
    if (!strcmp(name, "nvk_teximg_pre")) return 0;   // 本夹具直接观测专用显存退休时是否调用 vkFreeMemory，不进 teximg_pre 局内池
    if (!strcmp(name, "nvk_dedicated_rt_alloc") && force_off) return 0;
    if (!strcmp(name, "nvk_dedicated_rt_min_kb") && min_kb_zero) return 0;
    return __real_nvn_plat_flag(name, fallback);
}

extern __typeof__(vkCreateImage) __real_vkCreateImage;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateImage(VkDevice device, const VkImageCreateInfo *info,
    const VkAllocationCallbacks *allocator, VkImage *image) {
    VkResult result = __real_vkCreateImage(device, info, allocator, image);
    if (probe.active && result == VK_SUCCESS) {
        REQUIRE(!probe.image);
        probe.image = *image;
    }
    return result;
}

static VKAPI_ATTR void VKAPI_CALL traced_requirements2(VkDevice device,
    const VkImageMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *requirements) {
    real_requirements2(device, info, requirements);
    if (!probe.active || info->image != probe.image) return;
    REQUIRE(requirements->sType == VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2);
    VkBaseOutStructure *next = requirements->pNext;
    while (next && next->sType != VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS) next = next->pNext;
    REQUIRE(next);
    VkMemoryDedicatedRequirements *dedicated = (VkMemoryDedicatedRequirements *)next;
    dedicated->requiresDedicatedAllocation = probe.requires;
    dedicated->prefersDedicatedAllocation = probe.prefers || probe.requires;
    probe.required_size = requirements->memoryRequirements.size;
    probe.queried++;
}

extern __typeof__(vkGetDeviceProcAddr) __real_vkGetDeviceProcAddr;
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice device, const char *name) {
    PFN_vkVoidFunction fn = fixture_get_device_proc_addr(device, name);
    if (strcmp(name, "vkGetImageMemoryRequirements2")) return fn;
    if (hide_requirements2) return NULL;
    real_requirements2 = (PFN_vkGetImageMemoryRequirements2)fn;
    return fn ? (PFN_vkVoidFunction)traced_requirements2 : NULL;
}

extern __typeof__(vkAllocateMemory) __real_vkAllocateMemory;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
    const VkAllocationCallbacks *allocator, VkDeviceMemory *memory) {
    if (probe.active) {
        const VkBaseInStructure *next = info->pNext;
        while (next && next->sType != VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) next = next->pNext;
        probe.allocations++;
        probe.allocated_size = info->allocationSize;
        if (next) {
            const VkMemoryDedicatedAllocateInfo *dedicated = (const VkMemoryDedicatedAllocateInfo *)next;
            REQUIRE(dedicated->buffer == VK_NULL_HANDLE);
            probe.dedicated_image = dedicated->image;
            if (deny_dedicated) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    }
    return __real_vkAllocateMemory(device, info, allocator, memory);
}

extern __typeof__(vkBindImageMemory) __real_vkBindImageMemory;
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkBindImageMemory(VkDevice device, VkImage image,
    VkDeviceMemory memory, VkDeviceSize offset) {
    if (probe.active && image == probe.image) {
        if (!suballoc_mode || probe.dedicated_image) REQUIRE(!offset);
        probe.memory = memory;
        probe.bind_offset = offset;
    }
    return __real_vkBindImageMemory(device, image, memory, offset);
}

extern __typeof__(vkFreeMemory) __real_vkFreeMemory;
VKAPI_ATTR void VKAPI_CALL __wrap_vkFreeMemory(VkDevice device, VkDeviceMemory memory,
    const VkAllocationCallbacks *allocator) {
    if (atomic_load(&expect_free) == memory) atomic_store(&freed, 1);
    __real_vkFreeMemory(device, memory, allocator);
}

static nvn_gpu_tex make_image_sz(unsigned w, unsigned h, unsigned format, unsigned usage,
    int prefers, int requires, int dedicated, const char *label) {
    nvn_gpu_tex_desc desc = {0};
    desc.d.width = w;
    desc.d.height = h;
    desc.d.depth = desc.d.levels = 1;
    desc.d.target = NVN_TEXTURE_TARGET_2D;
    desc.d.format = format;
    desc.usage = usage;
    probe = (struct allocation_case){.active = 1, .prefers = prefers, .requires = requires};
    nvn_gpu_tex result = NULL;
    GPU(nvn_gpu_tex_create(&desc, &result, &err));
    probe.active = 0;
    printf("%s query=%d alloc=%d dedicated=%d expected=%d bytes=%llu/%llu off=%llu\n",
           label, probe.queried, probe.allocations, !!probe.dedicated_image, dedicated,
           (unsigned long long)probe.allocated_size, (unsigned long long)probe.required_size,
           (unsigned long long)probe.bind_offset);
    REQUIRE(probe.image && probe.memory);
    REQUIRE(probe.dedicated_image == (dedicated ? probe.image : VK_NULL_HANDLE));
    REQUIRE(probe.queried == !hide_requirements2);
    if (dedicated) REQUIRE(probe.allocations == 1 && probe.allocated_size == probe.required_size);
    return result;
}

static nvn_gpu_tex make_image(unsigned format, unsigned usage, int prefers, int requires,
    int dedicated, const char *label) {
    // 128x128 RGBA8/D32F/D24S8 均 >= 64 KiB，跨过默认 nvk_dedicated_rt_min_kb=64 门槛。
    return make_image_sz(128, 128, format, usage, prefers, requires, dedicated, label);
}

int main(int argc, char **argv) {
    REQUIRE(argc == 2);
    force_off = !strcmp(argv[1], "off");
    hide_requirements2 = !strcmp(argv[1], "missing-entry");
    min_kb_zero = !strcmp(argv[1], "min-kb-0");
    suballoc_mode = !strcmp(argv[1], "suballoc");
    REQUIRE(force_off || hide_requirements2 || min_kb_zero || suballoc_mode || !strcmp(argv[1], "default"));
    prefer_rt = !force_off && !hide_requirements2;
    struct s2a_vk_device device;
    char why[256];
    REQUIRE(!s2a_vk_device_create(&device, why, sizeof why));
    const nvn_gpu_open_desc open = {.host_device = &device, .app_label = "dedicated-rt"};
    GPU(nvn_gpu_open(&open, &err));
    const unsigned rt = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED;

    if (suballoc_mode) {
        // 默认 nvk_dedicated_rt_min_kb=64 下，<64 KiB 的小 RT 走 texsub 共享大块，不发独立 vkAllocateMemory。
        nvn_gpu_tex small_a = make_image_sz(4, 4, NVN_FORMAT_RGBA8, rt, 1, 0, 0, "small rt suballoc a");
        REQUIRE(probe.required_size < (64ull << 10));
        const VkDeviceMemory slab_mem = probe.memory;
        nvn_gpu_tex small_b = make_image_sz(4, 4, NVN_FORMAT_RGBA8, rt, 1, 0, 0, "small rt suballoc b");
        REQUIRE(probe.allocations == 0 && probe.memory == slab_mem);
        // requiresDedicatedAllocation=1 绝不受 min_kb 门槛跳过。
        nvn_gpu_tex small_req = make_image_sz(4, 4, NVN_FORMAT_RGBA8, rt, 0, 1, 1, "small rt required");
        REQUIRE(probe.bind_offset == 0 && probe.memory != slab_mem);
        // >=64 KiB 的 RT 仍按 prefersDedicatedAllocation 走独占分配。
        nvn_gpu_tex big_pref = make_image_sz(128, 128, NVN_FORMAT_RGBA8, rt, 1, 0, 1, "large rt preferred");
        REQUIRE(probe.required_size >= (64ull << 10) && probe.bind_offset == 0 && probe.memory != slab_mem);
        nvn_gpu_tex_release(big_pref);
        nvn_gpu_tex_release(small_req);
        nvn_gpu_tex_release(small_b);
        nvn_gpu_tex_release(small_a);
        GPU(nvn_gpu_close(5000000000ull, &err));
        REQUIRE(!s2a_vk_device_destroy(&device, 1));
        printf("dedicated RT: mode=suballoc min_kb=64 small_suballoc=ok required_kept=ok\n");
        return 0;
    }

    if (min_kb_zero) {
        // nvk_dedicated_rt_min_kb=0 退回旧行为：连 4x4 小 RT 也走独占分配。
        nvn_gpu_tex small_old = make_image_sz(4, 4, NVN_FORMAT_RGBA8, rt, 1, 0, 1, "small rt min_kb=0");
        REQUIRE(probe.required_size < (64ull << 10));
        nvn_gpu_tex_release(small_old);
        GPU(nvn_gpu_close(5000000000ull, &err));
        REQUIRE(!s2a_vk_device_destroy(&device, 1));
        printf("dedicated RT: mode=min-kb-0 small_dedicated=ok\n");
        return 0;
    }

    nvn_gpu_tex plain = make_image(NVN_FORMAT_RGBA8, rt, 0, 0, 0, "color no preference");
    if (!hide_requirements2) REQUIRE(probe.required_size && probe.allocated_size == probe.required_size);
    VkDeviceMemory recycled = probe.memory;
    const int plain_queries = probe.queried;
    nvn_gpu_tex_release(plain);

    nvn_gpu_tex color = make_image(NVN_FORMAT_RGBA8, rt, 1, 0, prefer_rt, "color preferred");
    const VkDeviceMemory color_memory = probe.memory;
    REQUIRE((color_memory != recycled) == prefer_rt);
    REQUIRE(probe.allocations == prefer_rt && plain_queries == !hide_requirements2);
    if (prefer_rt) {
        deny_dedicated = 1;
        nvn_gpu_tex fallback = make_image(NVN_FORMAT_RGBA8, rt, 1, 0, 1, "color preferred allocation denied");
        REQUIRE(probe.memory == recycled);
        puts("color preferred denial: bound pooled memory");
        nvn_gpu_tex_release(fallback);
        deny_dedicated = 0;
    }
    nvn_gpu_tex depth = make_image(NVN_FORMAT_DEPTH32F, rt, 1, 0, prefer_rt, "depth preferred");
    nvn_gpu_tex stencil = make_image(NVN_FORMAT_DEPTH24_STENCIL8, NVN_GPU_TEX_RENDER, 1, 0, prefer_rt,
                                      "depth-stencil preferred");
    nvn_gpu_tex_release(stencil);
    nvn_gpu_tex preferred_sample = make_image(NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED, 1, 0, 0, "sample preference");
    nvn_gpu_tex_release(preferred_sample);
    if (prefer_rt) {
        nvn_gpu_tex small_pref = make_image_sz(4, 4, NVN_FORMAT_RGBA8, rt, 1, 0, 0, "small color preferred skipped");
        REQUIRE(probe.required_size < (64ull << 10));
        nvn_gpu_tex_release(small_pref);
    }
    if (!hide_requirements2) {
        nvn_gpu_tex required_sample = make_image(NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED, 0, 1, 1, "sample required");
        expect_free = probe.memory;
        nvn_gpu_tex_release(required_sample);
        REQUIRE(atomic_load(&freed));
        expect_free = VK_NULL_HANDLE;

        // 强制专用失败时，即使池里有同尺寸普通显存也应拒绝绑定。
        nvn_gpu_tex_desc rejected = {0};
        rejected.d.width = rejected.d.height = 4;
        rejected.d.depth = rejected.d.levels = 1;
        rejected.d.target = NVN_TEXTURE_TARGET_2D;
        rejected.d.format = NVN_FORMAT_RGBA8;
        rejected.usage = NVN_GPU_TEX_SAMPLED;
        probe = (struct allocation_case){.active = 1, .requires = 1};
        deny_dedicated = 1;
        nvn_gpu_tex impossible = NULL;
        nvn_gpu_rc denied = nvn_gpu_tex_create(&rejected, &impossible, &err);
        probe.active = deny_dedicated = 0;
        REQUIRE(denied.code == NVN_GPU_E_OOM && !impossible);
        REQUIRE(probe.queried == 1 && probe.allocations == 1 && !probe.memory);
        printf("sample required allocation denied: query=%d alloc=%d bind=0\n", probe.queried, probe.allocations);
    }

    nvn_gpu_view cv, dv;
    GPU(nvn_gpu_view_create(color, NULL, &cv, &err));
    GPU(nvn_gpu_view_create(depth, NULL, &dv, &err));
    nvn_gpu_buf buffer;
    GPU(nvn_gpu_buf_create(128, NVN_GPU_MEM_SHARED, NULL, &buffer, &err));

    nvn_gpu_cmd cmd;
    GPU(nvn_gpu_cmd_begin(NULL, &cmd, &err));
    begin_pass(cmd, cv, NVN_GPU_LOAD_CLEAR, 4);
    nvn_gpu_pass_end(cmd);
    const float depth_clear[4] = {0.5f, 0, 0, 0};
    nvn_gpu_clear_view(cmd, dv, depth_clear, NULL, 0);
    const NVNcopyRegion copy4x4 = {0, 0, 0, 4, 4, 1};
    nvn_gpu_copy_tex_buf(cmd, color, 0, 0, &copy4x4, buffer, 0, 16, 64);
    nvn_gpu_copy_tex_buf(cmd, depth, 0, 0, &copy4x4, buffer, 64, 16, 64);
    GPU(nvn_gpu_cmd_commit(cmd, 1, done, NULL, &err));
    GPU(nvn_gpu_fence_wait(1, S2A_TEST_FENCE_NS, &err));
    const unsigned char *bytes = nvn_gpu_buf_cpu(buffer);
    for (unsigned i = 0; i < 16; i++) {
        REQUIRE(bytes[i * 4] == 64 && !bytes[i * 4 + 1] && !bytes[i * 4 + 2] && bytes[i * 4 + 3] == 255);
        uint32_t depth_bits;
        memcpy(&depth_bits, bytes + 64 + i * 4, 4);
        REQUIRE(depth_bits == 0x3f000000u);
    }
    nvn_gpu_view_release(cv);
    nvn_gpu_view_release(dv);
    atomic_store(&freed, 0);
    expect_free = color_memory;
    nvn_gpu_tex_release(color);
    // 栅栏 1 先于前段归还附件引用而发布。等下一空段完成，在关闭会话前验证释放。
    nvn_gpu_cmd empty;
    GPU(nvn_gpu_cmd_begin(NULL, &empty, &err));
    GPU(nvn_gpu_cmd_commit(empty, 2, done, NULL, &err));
    GPU(nvn_gpu_fence_wait(2, S2A_TEST_FENCE_NS, &err));
    const int color_freed = atomic_load(&freed);
    printf("color retired: freed=%d expected=%d before close\n", color_freed, prefer_rt);
    REQUIRE(color_freed == prefer_rt);
    expect_free = VK_NULL_HANDLE;
    nvn_gpu_tex_release(depth);
    nvn_gpu_buf_release(buffer, NULL, NULL);
    GPU(nvn_gpu_close(5000000000ull, &err));
    REQUIRE(!s2a_vk_device_destroy(&device, 1));
    printf("dedicated RT: mode=%s preference=%d color=16/16 depth=16/16 cache=ok\n", argv[1], prefer_rt);
    return 0;
}
