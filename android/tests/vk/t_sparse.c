// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 小图覆盖 t_nvn_stex S1–S6。验证绑定参数、真实在飞读和最终像素，不能用缺能力跳过基线。
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn_backend.h"
#include "nvn_plat.h"
#include "nvn_plat_vk.h"
#include "vk_device.h"
#include "vk_die.h"

extern int nvn_gpu_tex_zero(nvn_gpu_cmd, nvn_gpu_tex);
extern int nvn_gpu_buf_invalidate_cpu(nvn_gpu_buf, uint64_t, uint64_t);
extern VkImage sparse_test_pending(nvn_gpu_tex);
extern void sparse_test_budget(unsigned);
extern void __real_vkGetPhysicalDeviceProperties(VkPhysicalDevice, VkPhysicalDeviceProperties *);
extern void __real_vkCmdPipelineBarrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, const VkMemoryBarrier *, uint32_t, const VkBufferMemoryBarrier *, uint32_t, const VkImageMemoryBarrier *);
extern unsigned sparse_test_pages(unsigned *blocks);
extern VkResult __real_vkCreateImage(VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *);
extern VkResult __real_vkQueueBindSparse(VkQueue, uint32_t, const VkBindSparseInfo *, VkFence);
extern VkResult __real_vkQueueSubmit(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
static nvn_gpu_err err;
static pthread_t main_thread;
static struct s2a_vk_device dev;
static int async;
static _Atomic int creates;
static _Atomic int inject, failed, after_fault, markers, bindings, waits, callbacks, gate_pending;
static VkSemaphore gate;
static VkFence reading;
static VkSemaphore before, ready;
static int simulate_strict, extra_lod;
static _Atomic(VkImage) watched;
static _Atomic(VkCommandBuffer) init_cb;
static _Atomic int tail_seen, init_seen, pages_seen, use_seen;
static uint64_t expected_tail, expected_meta;
static uint64_t signal_id;
static nvn_gpu_buf readback;
enum { PAGE = 65536, RB = 8 * PAGE };
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL sparse line %d: %s\n", __LINE__, #x); s2a_vk_die(1); } } while (0)
#define GPU(call) do { nvn_gpu_rc r_ = (call); if (!nvn_gpu_ok(r_)) { \
    fprintf(stderr, "FAIL sparse line %d: %s rc=%d %s\n", __LINE__, #call, r_.code, err.why); s2a_vk_die(1); } } while (0)

// 只包装本夹具的设备查询。真实设备须先经过完整的拒绝路径，再重建设备启用特性。
void __wrap_vkGetPhysicalDeviceProperties(VkPhysicalDevice gpu, VkPhysicalDeviceProperties *p) {
    __real_vkGetPhysicalDeviceProperties(gpu, p);
    if (simulate_strict && gpu == dev.physical && p == &dev.properties) {
        CHECK(p->deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && !strncmp(p->deviceName, "llvmpipe", 8));
        CHECK(!p->sparseProperties.residencyNonResidentStrict);
        p->sparseProperties.residencyNonResidentStrict = VK_TRUE;
    }
}
const char *const *nvn_plat_vk_instance_exts(uint32_t *n) {
    static const char *const exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
    *n = 2;
    return exts;
}
int nvn_plat_window_size(void *native, uint32_t *w, uint32_t *h) {
    (void)native;
    *w = *h = 256;
    return 1;
}
VkResult nvn_plat_vk_surface_create(VkInstance instance, void *native, VkSurfaceKHR *out) {
    (void)native;
    PFN_vkCreateHeadlessSurfaceEXT create = (PFN_vkCreateHeadlessSurfaceEXT)vkGetInstanceProcAddr(instance, "vkCreateHeadlessSurfaceEXT");
    VkHeadlessSurfaceCreateInfoEXT ci = {.sType=VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    return create ? create(instance, &ci, NULL, out) : VK_ERROR_EXTENSION_NOT_PRESENT;
}
void __wrap_vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
        VkDependencyFlags dep, uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b,
        uint32_t ni, const VkImageMemoryBarrier *im) {
    for (uint32_t i = 0; i < ni; i++)
        if (im[i].image == watched && im[i].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
            CHECK(!init_cb && im[i].newLayout == VK_IMAGE_LAYOUT_GENERAL);
            init_cb = cb;
        }
    __real_vkCmdPipelineBarrier(cb, src, dst, dep, nm, m, nb, b, ni, im);
}
int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_dq") || !strcmp(name, "nvk_dq_async_submit")) return async;
    return dflt;
}
void nvn_plat_log(int level, const char *cls, const char *text) {
    (void)level;
    fprintf(stderr, "[%s] %s\n", cls, text);
}
VkResult __wrap_vkCreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out) {
    if (ci->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) {
        CHECK(ci->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT);
        CHECK(ci->flags & VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT);
        CHECK(!!(ci->flags & VK_IMAGE_CREATE_SPARSE_ALIASED_BIT) == !!dev.core_features.sparseResidencyAliased);
        creates++;
    }
    return __real_vkCreateImage(d, ci, a, out);
}
VkResult __wrap_vkQueueBindSparse(VkQueue q, uint32_t n, const VkBindSparseInfo *bi, VkFence f) {
    CHECK(!!pthread_equal(main_thread, pthread_self()) == !async);
    CHECK(n == 1 && bi->signalSemaphoreCount == 1 && !ready);
    CHECK(bi->waitSemaphoreCount == !!before);
    if (before) CHECK(bi->pWaitSemaphores[0] == before);
    if (watched) {
        if (bi->imageOpaqueBindCount) {
            CHECK(!tail_seen && !init_seen && !bi->imageBindCount && bi->imageOpaqueBindCount == 1);
            const VkSparseImageOpaqueMemoryBindInfo *o = bi->pImageOpaqueBinds;
            CHECK(o->image == watched);
            uint64_t tail = 0, meta = 0;
            for (uint32_t i=0; i<o->bindCount; i++) {
                CHECK(o->pBinds[i].memory);
                if (o->pBinds[i].flags & VK_SPARSE_MEMORY_BIND_METADATA_BIT) meta += o->pBinds[i].size;
                else tail += o->pBinds[i].size;
            }
            CHECK(tail == expected_tail && meta == expected_meta);
            tail_seen = 1;
        } else {
            CHECK(before && init_seen && !pages_seen && bi->imageBindCount == 1);
            CHECK(bi->pImageBinds[0].image == watched && bi->pImageBinds[0].bindCount == 1u + extra_lod);
            pages_seen = 1;
        }
    }
    if (atomic_exchange(&inject, 0)) {
        CHECK(before);
        failed = 1;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    before = VK_NULL_HANDLE;
    ready = bi->pSignalSemaphores[0];
    bindings++;
    return __real_vkQueueBindSparse(q, n, bi, f);
}
VkResult __wrap_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) {
    if (failed) after_fault++;
    if (watched && init_cb && n == 1 && si->commandBufferCount && si->pCommandBuffers[0] == init_cb && !init_seen) {
        CHECK(si->commandBufferCount == 1 && si->signalSemaphoreCount == 1 && !before && !pages_seen);
        CHECK(tail_seen == !!(expected_tail || expected_meta));
        init_seen = 1;
    }
    int waited = !!ready;
    if (ready) {
        CHECK(n == 1 && si->waitSemaphoreCount == 1 && si->pWaitSemaphores[0] == ready);
        CHECK(si->pWaitDstStageMask[0] == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        if (watched && pages_seen) {
            CHECK(init_seen && si->commandBufferCount == 1 && si->pCommandBuffers[0] != init_cb);
            use_seen = 1;
        }
        waits++;
        ready = VK_NULL_HANDLE;
    }
    // 普通替换用空段发 S0。新图用 init_cb 发同一信号；WSI 的取图 / 呈现信号与这条链无关。
    if (n == 1 && si->signalSemaphoreCount == 1 && (!si->waitSemaphoreCount || waited)) {
        CHECK(!before && !ready);
        before = si->pSignalSemaphores[0];
        if (!si->commandBufferCount) markers++;
        if (gate_pending == 2) {
            // 前段确定在飞，先检查真实 fence，再由主机发时间线信号放行。
            CHECK(vkGetFenceStatus(dev.device, reading) == VK_NOT_READY);
            PFN_vkSignalSemaphoreKHR signal = (PFN_vkSignalSemaphoreKHR)vkGetDeviceProcAddr(dev.device, "vkSignalSemaphoreKHR");
            VkSemaphoreSignalInfo ss = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore=gate, .value=1};
            CHECK(signal && signal(dev.device, &ss) == VK_SUCCESS);
            gate_pending = 0;
        }
    } else if (!waited && gate_pending == 1) {
        CHECK(n == 1 && !si->waitSemaphoreCount && !si->pNext);
        uint64_t value = 1;
        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkTimelineSemaphoreSubmitInfo wait = {.sType=VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .waitSemaphoreValueCount=1, .pWaitSemaphoreValues=&value};
        VkSubmitInfo held = *si;
        held.pNext = &wait;
        held.waitSemaphoreCount = 1;
        held.pWaitSemaphores = &gate;
        held.pWaitDstStageMask = &stage;
        reading = f;
        gate_pending = 2;
        return __real_vkQueueSubmit(q, n, &held, f);
    }
    return __real_vkQueueSubmit(q, n, si, f);
}
static void done(void *user, const nvn_gpu_done *d) {
    (void)user;
    CHECK(d->status == NVN_GPU_DONE_FAILED && d->why && strstr(d->why, "vkQueueBindSparse"));
    callbacks++;
}
static nvn_gpu_cmd begin(void) {
    nvn_gpu_cmd c;
    GPU(nvn_gpu_cmd_begin(NULL, &c, &err));
    return c;
}
static void submit(nvn_gpu_cmd c, int wait) {
    GPU(nvn_gpu_cmd_commit(c, ++signal_id, NULL, NULL, &err));
    if (wait) GPU(nvn_gpu_fence_wait(signal_id, S2A_TEST_FENCE_NS, &err));
}
static void read_tile(nvn_gpu_cmd c, nvn_gpu_tex t, unsigned layer, unsigned level, int x, int size, unsigned slot) {
    NVNcopyRegion area = {x, 0, 0, size, size, 1};
    nvn_gpu_copy_tex_buf(c, t, level, layer, &area, readback, slot * PAGE, size * 4, size * size * 4);
}
static void verify(unsigned slot, unsigned bytes, uint8_t value) {
    CHECK(nvn_gpu_buf_invalidate_cpu(readback, 0, RB));
    const uint8_t *p = nvn_gpu_buf_cpu(readback) + slot * PAGE;
    for (unsigned i = 0; i < bytes; i++)
        if (p[i] != value) {
            fprintf(stderr, "FAIL sparse slot %u byte %u expected %u got %u\n", slot, i, value, p[i]);
            s2a_vk_die(1);
        }
}
static void upload(nvn_gpu_cmd c, nvn_gpu_tex t, unsigned layer, unsigned level, int size, uint8_t value) {
    uint8_t src[PAGE];
    memset(src, value, sizeof src);
    NVNcopyRegion area = {0, 0, 0, size, size, 1};
    nvn_gpu_tex_upload(c, t, level, layer, &area, src, size * 4, size * size * 4);
}
static void map(nvn_gpu_cmd c, nvn_gpu_tex tex, uint64_t key, uint32_t flags, uint32_t expect) {
    nvn_gpu_sparse_tile t = {.share_key = key, .flags = flags};
    GPU(nvn_gpu_tex_sparse_update(c, tex, &t, 1));
    CHECK((t.flags & (NVN_GPU_SPARSE_NEW | NVN_GPU_SPARSE_REUSED)) == expect);
}

static void watch_init(nvn_gpu_tex t, const nvn_gpu_sparse_info *info, int extra) {
    expected_tail = info->tail_bytes;
    expected_meta = info->metadata_bytes;
    extra_lod = extra;
    init_cb = VK_NULL_HANDLE;
    tail_seen = init_seen = pages_seen = use_seen = 0;
    watched = sparse_test_pending(t);
    CHECK(watched);
}
static void check_init(nvn_gpu_tex t) {
    CHECK(!sparse_test_pending(t) && init_seen && pages_seen && use_seen && !before && !ready);
    watched = VK_NULL_HANDLE;
}
static void present_between(nvn_gpu_surface surface, nvn_gpu_tex_desc dense, nvn_gpu_tex pending) {
    dense.d.target = NVN_TEXTURE_TARGET_2D;
    dense.d.depth = dense.d.levels = 1;
    dense.d.flags = 0;
    dense.usage &= ~NVN_GPU_TEX_SPARSE;
    nvn_gpu_tex src;
    nvn_gpu_view view;
    nvn_gpu_drawable dr = {0};
    GPU(nvn_gpu_tex_create(&dense, &src, &err));
    GPU(nvn_gpu_view_create(src, NULL, &view, &err));
    GPU(nvn_gpu_drawable_acquire(surface, S2A_TEST_FENCE_NS, NULL, &dr, &err));
    nvn_gpu_present_desc present = {.src=view, .filter=1};
    GPU(nvn_gpu_present(surface, &dr, &present, 1, NULL, NULL, &err));
    CHECK(!sparse_test_pending(src) && sparse_test_pending(pending) == watched && !init_cb && !tail_seen);
    nvn_gpu_view_release(view);
    nvn_gpu_tex_release(src);
}

static void exercise(nvn_gpu_tex_desc td, const nvn_gpu_sparse_info *info, int fault) {
    const uint32_t fresh = NVN_GPU_SPARSE_NEW, reused = NVN_GPU_SPARSE_REUSED;
    const uint32_t keep = NVN_GPU_SPARSE_KEEP, unmap = NVN_GPU_SPARSE_UNMAP;
    unsigned blocks;
    GPU(nvn_gpu_buf_create(RB, NVN_GPU_MEM_SHARED, NULL, &readback, &err));
    memset(nvn_gpu_buf_cpu(readback), 0x99, RB);
    nvn_gpu_tex a, b;
    nvn_gpu_surface surface;
    GPU(nvn_gpu_surface_attach((void *)1, &surface, &err));
    GPU(nvn_gpu_tex_create(&td, &a, &err));
    CHECK(creates == 1);
    CHECK(info->tile_w == 128 && info->tile_h == 128 && info->tile_d == 1 && info->paged_levels == 3);
    CHECK(info->aliased && info->miptail_first_lod && info->miptail_first_lod <= td.d.levels && info->address_bytes < (2ull << 30));
    // Lavapipe 可报 firstLod == mipLevels、tailSize == 0。此时 NVN 尾部仍须按宿主粒度映射。
    watch_init(a, info, info->miptail_first_lod > 3);
    unsigned tails = sparse_test_pages(&blocks);
    CHECK(tails == (info->tail_bytes + info->metadata_bytes) / PAGE && tails < info->address_bytes / PAGE);
    nvn_gpu_cmd c = begin();
    nvn_gpu_sparse_tile dup[2] = {{.layer=1, .share_key=PAGE}, {.layer=1, .share_key=2*PAGE}};
    GPU(nvn_gpu_tex_sparse_update(c, a, dup, 2));
    CHECK(!dup[0].flags && dup[1].flags == fresh);
    nvn_gpu_sparse_tile small = {.layer=1, .level=3};
    if (extra_lod) GPU(nvn_gpu_tex_sparse_update(c, a, &small, 1));
    upload(c, a, 1, 0, 128, 0x51);
    upload(c, a, 1, 3, 64, 0x7c);
    read_tile(c, a, 1, 0, 0, 128, 0);
    read_tile(c, a, 1, 0, 128, 128, 1);
    read_tile(c, a, 1, 3, 0, 64, 2);
    present_between(surface, td, a);
    submit(c, 1);
    check_init(a);
    GPU(nvn_gpu_surface_detach(surface, S2A_TEST_FENCE_NS, &err));
    printf("sparse WSI async=%d tail=%llu metadata=%llu init -> pages -> use OK\n",
           async, (unsigned long long)expected_tail, (unsigned long long)expected_meta);
    CHECK(sparse_test_pages(&blocks) == tails + 1 + extra_lod && blocks == 1);
    verify(0, PAGE, 0x51); verify(1, PAGE, 0); verify(2, 64*64*4, 0x7c);
    c = begin();
    upload(c, a, 1, 0, 128, 0x23);
    submit(c, 1);
    VkSemaphoreTypeCreateInfo timeline = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType=VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo sc = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext=&timeline};
    CHECK(dev.timeline_semaphore_enabled && vkCreateSemaphore(dev.device, &sc, NULL, &gate) == VK_SUCCESS);
    c = begin();
    read_tile(c, a, 1, 0, 0, 128, 3);
    gate_pending = 1;
    submit(c, 0);
    c = begin();
    dup[1].share_key = 3*PAGE;
    GPU(nvn_gpu_tex_sparse_update(c, a, &dup[1], 1));
    CHECK(dup[1].flags == fresh);
    upload(c, a, 1, 0, 128, 0x42);
    read_tile(c, a, 1, 0, 0, 128, 4);
    submit(c, 1);
    CHECK(!gate_pending && markers == 1);
    vkDestroySemaphore(dev.device, gate, NULL);
    verify(3, PAGE, 0x23); verify(4, PAGE, 0x42);
    c = begin();
    small.flags = unmap;
    if (extra_lod) GPU(nvn_gpu_tex_sparse_update(c, a, &small, 1));
    dup[1].flags = unmap;
    GPU(nvn_gpu_tex_sparse_update(c, a, &dup[1], 1));
    read_tile(c, a, 1, 0, 0, 128, 4);
    submit(c, 1);
    verify(4, PAGE, 0);
    CHECK(sparse_test_pages(&blocks) == tails);
    printf("S1/S2 array, tail, zero, in-flight replacement, unmap OK\n");

    td.d.target = NVN_TEXTURE_TARGET_2D; td.d.depth = td.d.levels = 1;
    GPU(nvn_gpu_tex_create(&td, &b, &err));
    CHECK(creates == 2);
    tails = sparse_test_pages(&blocks);
    c = begin();
    map(c, a, 4*PAGE, keep, fresh);
    map(c, b, 4*PAGE, keep, reused);
    nvn_gpu_sparse_tile same = {.tile_x=1, .share_key=4*PAGE};
    GPU(nvn_gpu_tex_sparse_update(c, a, &same, 1));
    CHECK(same.flags == reused);
    CHECK(!nvn_gpu_tex_zero(c, b) && !nvn_gpu_tex_copy_storage(c, b, b));
    // GPU 图像拷贝写共享页；跨 VkImage 显式全屏障。
    nvn_gpu_tex_desc dense = td;
    dense.usage &= ~NVN_GPU_TEX_SPARSE;
    dense.d.flags = 0;
    nvn_gpu_tex src;
    GPU(nvn_gpu_tex_create(&dense, &src, &err));
    upload(c, src, 0, 0, 128, 0xad);
    NVNcopyRegion area = {0,0,0,128,128,1};
    nvn_gpu_copy_tex(c, src, 0, 0, &area, b, 0, 0, &area);
    nvn_gpu_barrier(c, 0);
    read_tile(c, a, 0, 0, 0, 128, 0);
    read_tile(c, a, 0, 0, 128, 128, 1);
    submit(c, 1);
    verify(0, PAGE, 0xad); verify(1, PAGE, 0xad);
    CHECK(sparse_test_pages(&blocks) == tails + 1);
    c = begin();
    map(c, a, 0, unmap, 0); map(c, b, 0, unmap, 0);
    same.flags = unmap;
    GPU(nvn_gpu_tex_sparse_update(c, a, &same, 1));
    submit(c, 1);
    CHECK(sparse_test_pages(&blocks) == tails + 1);
    // 旧图已解除全部别名，留存页首次映射到另一张刚创建的图。转换不能覆盖 0xad。
    nvn_gpu_tex newly_created;
    nvn_gpu_sparse_info new_info;
    GPU(nvn_gpu_tex_sparse_info(&td, &new_info));
    GPU(nvn_gpu_tex_create(&td, &newly_created, &err));
    watch_init(newly_created, &new_info, 0);
    c = begin();
    map(c, newly_created, 4*PAGE, keep, reused);
    read_tile(c, newly_created, 0, 0, 0, 128, 2);
    submit(c, 1);
    check_init(newly_created);
    verify(2, PAGE, 0xad);
    c = begin();
    map(c, newly_created, 0, unmap, 0);
    submit(c, 1);
    nvn_gpu_tex_release(newly_created);
    c = begin();
    map(c, b, 4*PAGE, keep, reused);
    read_tile(c, b, 0, 0, 0, 128, 2);
    submit(c, 1);
    verify(2, PAGE, 0xad);
    nvn_gpu_sparse_phys_drop(4*PAGE, 5*PAGE);
    printf("S3/S4/S5 aliases, GPU copy, retained content OK\n");

    if (fault) {
        c = begin();
        map(c, b, 0, unmap, 0);
        inject = 1;
        nvn_gpu_rc r = nvn_gpu_cmd_commit(c, ++signal_id, done, NULL, &err);
        CHECK(async ? nvn_gpu_ok(r) : !nvn_gpu_ok(r));
        CHECK(nvn_gpu_fence_wait(signal_id, S2A_TEST_FENCE_NS, &err).code == NVN_GPU_E_FAILED);
        CHECK(nvn_gpu_fence_failed() == signal_id);
    } else {
        c = begin();
        map(c, b, 0, unmap, 0);
        submit(c, 1);
        CHECK(sparse_test_pages(&blocks) == tails);
        // 前图可能仍有独占尾部。再过一段，确保上一段的引用已经归还，再单测空块回收。
        nvn_gpu_tex_release(a);
        nvn_gpu_tex_release(b);
        a = b = NULL;
        submit(begin(), 1);
        CHECK(sparse_test_pages(&blocks) == 0 && blocks == 1);
        td.d.width = td.d.height = 4096;
        nvn_gpu_tex big;
        GPU(nvn_gpu_tex_create(&td, &big, &err));
        nvn_gpu_sparse_tile pages[513] = {0};
        for (unsigned i = 0; i < 513; i++) { pages[i].tile_x = i%32; pages[i].tile_y = i/32; }
        submit(begin(), 1);  // 单独完成新图初始化，避免尾部掩盖空批次
        unsigned big_tails = sparse_test_pages(&blocks);
        CHECK(big_tails < 512);
        sparse_test_budget(1);
        c = begin();
        CHECK(nvn_gpu_tex_sparse_update(c, big, pages, 513).code == NVN_GPU_E_OOM);
        CHECK(sparse_test_pages(&blocks) == big_tails);
        CHECK(vkCreateSemaphore(dev.device, &sc, NULL, &gate) == VK_SUCCESS);
        gate_pending = 1;
        submit(c, 0);  // 时间线仍为 0，首段不可能退休
        c = begin();
        map(c, big, 0, 0, fresh);
        PFN_vkSignalSemaphoreKHR release = (PFN_vkSignalSemaphoreKHR)vkGetDeviceProcAddr(dev.device, "vkSignalSemaphoreKHR");
        VkSemaphoreSignalInfo ss = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore=gate, .value=1};
        CHECK(release && release(dev.device, &ss) == VK_SUCCESS);
        GPU(nvn_gpu_fence_wait(signal_id, S2A_TEST_FENCE_NS, &err));
        CHECK(gate_pending == 2);
        gate_pending = 0;
        vkDestroySemaphore(dev.device, gate, NULL);
        submit(c, 1);
        sparse_test_budget(0);
        c = begin();
        GPU(nvn_gpu_tex_sparse_update(c, big, pages, 513));
        submit(c, 1);
        CHECK(sparse_test_pages(&blocks) == big_tails + 513 && blocks == 2);
        for (unsigned i = 0; i < 513; i++) pages[i].flags = unmap;
        c = begin();
        GPU(nvn_gpu_tex_sparse_update(c, big, pages, 513));
        submit(c, 1);
        CHECK(sparse_test_pages(&blocks) == big_tails);
        nvn_gpu_tex_release(big);
        submit(begin(), 1);
        CHECK(sparse_test_pages(&blocks) == 0 && blocks == 1);
        CHECK(bindings == waits && markers >= 5);
        printf("S6 513 tiles, empty block retired OK\n");
    }
    nvn_gpu_buf_release(readback, NULL, NULL);
    nvn_gpu_tex_release(src);
    if (b) nvn_gpu_tex_release(b);
    if (a) nvn_gpu_tex_release(a);
}

static void no_alias(nvn_gpu_tex_desc td) {
    nvn_gpu_tex a, b;
    GPU(nvn_gpu_tex_create(&td, &a, &err));
    nvn_gpu_cmd c = begin();
    map(c, a, PAGE, NVN_GPU_SPARSE_KEEP, NVN_GPU_SPARSE_NEW);
    upload(c, a, 0, 0, 128, 0x36);
    submit(c, 1);
    c = begin();
    map(c, a, 0, NVN_GPU_SPARSE_UNMAP, 0);
    submit(c, 1);
    c = begin();
    map(c, a, PAGE, NVN_GPU_SPARSE_KEEP, NVN_GPU_SPARSE_REUSED);
    submit(c, 1);
    c = begin();
    map(c, a, 0, NVN_GPU_SPARSE_UNMAP, 0);
    submit(c, 1);
    c = begin();
    nvn_gpu_sparse_tile moved = {.tile_x=1, .share_key=PAGE, .flags=NVN_GPU_SPARSE_KEEP};
    GPU(nvn_gpu_tex_sparse_update(c, a, &moved, 1));
    CHECK(moved.flags == (NVN_GPU_SPARSE_KEEP | NVN_GPU_SPARSE_NEW));
    submit(c, 1);
    c = begin();
    moved.flags = NVN_GPU_SPARSE_UNMAP;
    GPU(nvn_gpu_tex_sparse_update(c, a, &moved, 1));
    submit(c, 1);
    GPU(nvn_gpu_tex_create(&td, &b, &err));
    c = begin();
    moved.flags = NVN_GPU_SPARSE_KEEP;
    GPU(nvn_gpu_tex_sparse_update(c, b, &moved, 1));
    CHECK(moved.flags == (NVN_GPU_SPARSE_KEEP | NVN_GPU_SPARSE_NEW));
    submit(c, 1);
    nvn_gpu_sparse_phys_drop(PAGE, 2*PAGE);
    nvn_gpu_tex_release(a);
    nvn_gpu_tex_release(b);
    printf("sparse noalias same tile REUSED, different tile / image NEW OK\n");
}

int main(int argc, char **argv) {
    CHECK(argc == 3);
    main_thread = pthread_self();
    async = atoi(argv[1]);
    int fault = !strcmp(argv[2], "fault"), hidden = !strcmp(argv[2], "hidden");
    char why[256] = {0};
    if (s2a_vk_device_create(&dev, why, sizeof why)) { fprintf(stderr, "FAIL device %s\n", why); return 1; }
    int noalias = !strcmp(argv[2], "noalias");
    if (noalias) dev.core_features.sparseResidencyAliased = VK_FALSE;  // 仅让后端不使用别名
    nvn_gpu_open_desc od = {.host_device=&dev};
    GPU(nvn_gpu_open(&od, &err));
    nvn_gpu_caps caps;
    nvn_gpu_caps_get(&caps);
    nvn_gpu_tex_desc td = {.d={.width=512, .height=512, .depth=2, .levels=10, .format=NVN_FORMAT_RGBA8,
        .target=NVN_TEXTURE_TARGET_2D_ARRAY, .flags=NVN_TEXTURE_FLAGS_SPARSE},
        .usage=NVN_GPU_TEX_SPARSE | NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_VIEW_FMT};
    nvn_gpu_sparse_info info;
    if (dev.driver_id == VK_DRIVER_ID_MESA_LLVMPIPE && !dev.properties.sparseProperties.residencyNonResidentStrict) {
        CHECK(!(caps.caps & NVN_GPU_CAP_SPARSE_TEX) && !dev.core_features.sparseBinding);
        CHECK(nvn_gpu_tex_sparse_info(&td, &info).code == NVN_GPU_E_UNSUPPORTED && info.why[0]);
        fprintf(stderr, "sparse Lavapipe REAL caps strict=0: SPARSE_TEX=0, sparse_info=E_UNSUPPORTED OK\n");
        GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
        CHECK(!s2a_vk_device_destroy(&dev, 1));
        simulate_strict = 1;
        fprintf(stderr, "sparse Lavapipe *** SIMULATED residencyNonResidentStrict=1, FIXTURE ONLY ***\n");
        CHECK(!s2a_vk_device_create(&dev, why, sizeof why));
        CHECK(dev.driver_id == VK_DRIVER_ID_MESA_LLVMPIPE && dev.properties.sparseProperties.residencyNonResidentStrict);
        if (noalias) dev.core_features.sparseResidencyAliased = VK_FALSE;
        GPU(nvn_gpu_open(&od, &err));
        nvn_gpu_caps_get(&caps);
    }
    if (hidden) {
        CHECK(!(caps.caps & NVN_GPU_CAP_SPARSE_TEX) && !dev.core_features.sparseBinding && !dev.core_features.sparseResidencyAliased);
        CHECK(nvn_gpu_tex_sparse_info(&td, &info).code == NVN_GPU_E_UNSUPPORTED && info.why[0]);
        nvn_gpu_tex t;
        CHECK(nvn_gpu_tex_create(&td, &t, &err).code == NVN_GPU_E_UNSUPPORTED && !t && !bindings && !creates);
        td.usage &= ~NVN_GPU_TEX_SPARSE;
        td.d.flags = 0;
        GPU(nvn_gpu_tex_create(&td, &t, &err));
        nvn_gpu_tex_release(t);
    } else {
        fprintf(stderr, "sparse probe strict=%u binding=%u image2D=%u aliased=%u maintenance4=%d addressSpace=%llu\n",
                dev.properties.sparseProperties.residencyNonResidentStrict, dev.core_features.sparseBinding,
                dev.core_features.sparseResidencyImage2D, dev.core_features.sparseResidencyAliased,
                !!(dev.sparse_memory_req && dev.sparse_image_req), (unsigned long long)dev.properties.limits.sparseAddressSpaceSize);
        CHECK(caps.caps & NVN_GPU_CAP_SPARSE_TEX);
        nvn_gpu_rc probe = nvn_gpu_tex_sparse_info(&td, &info);
        if (!nvn_gpu_ok(probe)) fprintf(stderr, "FAIL sparse preflight rc=%d %s\n", probe.code, info.why);
        CHECK(nvn_gpu_ok(probe) && !creates);
        nvn_gpu_tex_desc invalid = td;
        invalid.d.samples = 4;
        nvn_gpu_sparse_info rejected;
        CHECK(nvn_gpu_tex_sparse_info(&invalid, &rejected).code == NVN_GPU_E_UNSUPPORTED && rejected.why[0] && !creates);
        if (noalias) {
            CHECK(!info.aliased);
            no_alias(td);
        } else exercise(td, &info, fault);
    }
    GPU(nvn_gpu_close(S2A_TEST_FENCE_NS, &err));
    if (fault) CHECK(failed && callbacks == 1 && !after_fault);
    unsigned blocks;
    CHECK(!sparse_test_pages(&blocks) && !blocks);
    s2a_vk_device_destroy(&dev, 1);
    printf("sparse PASS async=%d mode=%s binds=%d waits=%d markers=%d failures=%d\n",
           async, argv[2], bindings, waits, markers, callbacks);
}
