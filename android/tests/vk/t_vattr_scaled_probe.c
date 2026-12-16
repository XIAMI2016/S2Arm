// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Lavapipe + VVL + SyncVal test for startup 8/16-bit USCALED/SSCALED behavioral probe:
//   1. Packed 2-pipeline probe passes 16/16 with 0 VVL/SyncVal errors, 0 VkPipelineCache creates,
//      2 vkCreateGraphicsPipelines calls, and submit_mu held around vkQueueSubmit.
//   2. Readback negative control: flipping 1 bit in any format row rejects that format (16/16),
//      partial fallback mask keeps #2945 RGBA16_I2F on CPU decode while 32-bit always CPU-decodes.
//   3. VK_TIMEOUT pending handoff: 0 destroy/unmap/free calls on timeout, pending.fence populated,
//      then deferred wait + nvn_vk_vattr_probe_pending_destroy reaps all objects with 0 VVL leaks.
//   4. VK_ERROR_DEVICE_LOST fault injection returns NVK_VP_DEVICE_LOST and pass_mask=0x0000.
//   5. Crash-loop sentinel: pre-existing sentinel skips GPU submission (NVK_VP_SKIPPED_CRASH);
//      normal run creates and cleanly unlinks the sentinel on completion.
//   6. Packed pipeline creation failure automatically falls back to single-format pipelines (16/16).
//   7. gl_Position checksum negative control: perturbing exp_h[0] by +1.0 ejects vertex off-screen
//      so pixel remains clear sentinel -999999.0f.
//   8. Bit-for-bit pixel parity: native packed USCALED/SSCALED vs CPU-decoded RGBA32F (240/240 pixels).
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "include/nvn.h"
#include "nvn_vk_format.h"

typedef struct {
    int tracking;
    int destroy_calls;
    int submit_calls;
    int submit_locked_ok;
    int pcache_create_calls;
    int pipe_create_calls;
    int fail_first_pipe;
    pthread_mutex_t *expected_mu;
    VkResult inject_wait_result;
    VkImage imgs[4]; int n_imgs;
    VkImageView views[4]; int n_views;
    VkBuffer bufs[8]; int n_bufs;
    VkDeviceMemory mems[8]; int n_mems;
    VkDeviceMemory mapped[8]; int n_mapped;
    VkRenderPass rps[4]; int n_rps;
    VkFramebuffer fbs[4]; int n_fbs;
    VkShaderModule mods[8]; int n_mods;
    VkPipelineLayout pls[4]; int n_pls;
    VkPipeline pipes[64]; int n_pipes;
    VkCommandPool cps[4]; int n_cps;
    VkFence fences[4]; int n_fences;
} test_vk_hook;
static test_vk_hook g_hook;

#define HOOK_REMOVE(arr, cnt, val) do { \
    for (int i_ = 0; i_ < (cnt); i_++) if ((arr)[i_] == (val)) { (arr)[i_] = VK_NULL_HANDLE; break; } \
} while (0)

static VkResult h_vkCreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *o) {
    VkResult r = vkCreateImage(d, ci, a, o);
    if (r == VK_SUCCESS && g_hook.tracking && g_hook.n_imgs < 4) g_hook.imgs[g_hook.n_imgs++] = *o;
    return r;
}
static VkResult h_vkCreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *o) {
    VkResult r = vkCreateImageView(d, ci, a, o);
    if (r == VK_SUCCESS && g_hook.tracking && g_hook.n_views < 4) g_hook.views[g_hook.n_views++] = *o;
    return r;
}
static VkResult h_vkCreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *o) {
    VkResult r = vkCreateBuffer(d, ci, a, o);
    if (r == VK_SUCCESS && g_hook.tracking && g_hook.n_bufs < 8) g_hook.bufs[g_hook.n_bufs++] = *o;
    return r;
}
static VkResult h_vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *o) {
    VkResult r = vkAllocateMemory(d, ai, a, o);
    if (r == VK_SUCCESS && g_hook.tracking && g_hook.n_mems < 8) g_hook.mems[g_hook.n_mems++] = *o;
    return r;
}
static VkResult h_vkMapMemory(VkDevice d, VkDeviceMemory m, VkDeviceSize off, VkDeviceSize sz, VkMemoryMapFlags fl, void **p) {
    VkResult r = vkMapMemory(d, m, off, sz, fl, p);
    if (r == VK_SUCCESS && g_hook.tracking && g_hook.n_mapped < 8) g_hook.mapped[g_hook.n_mapped++] = m;
    return r;
}
static VkResult h_vkCreateRenderPass(VkDevice d, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *a, VkRenderPass *o) {
    VkResult r = vkCreateRenderPass(d, ci, a, o);
    if (r == VK_SUCCESS && g_hook.tracking && g_hook.n_rps < 4) g_hook.rps[g_hook.n_rps++] = *o;
    return r;
}
static VkResult h_vkCreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo *ci, const VkAllocationCallbacks *a, VkFramebuffer *o) {
    VkResult r = vkCreateFramebuffer(d, ci, a, o);
    if (r == VK_SUCCESS && g_hook.tracking && g_hook.n_fbs < 4) g_hook.fbs[g_hook.n_fbs++] = *o;
    return r;
}
static VkResult h_vkCreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *o) {
    VkResult r = vkCreateShaderModule(d, ci, a, o);
    if (r == VK_SUCCESS && g_hook.tracking && g_hook.n_mods < 8) g_hook.mods[g_hook.n_mods++] = *o;
    return r;
}
static VkResult h_vkCreatePipelineLayout(VkDevice d, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineLayout *o) {
    VkResult r = vkCreatePipelineLayout(d, ci, a, o);
    if (r == VK_SUCCESS && g_hook.tracking && g_hook.n_pls < 4) g_hook.pls[g_hook.n_pls++] = *o;
    return r;
}
static __attribute__((unused)) VkResult h_vkCreatePipelineCache(VkDevice d, const VkPipelineCacheCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineCache *o) {
    g_hook.pcache_create_calls++;
    return vkCreatePipelineCache(d, ci, a, o);
}
static VkResult h_vkCreateGraphicsPipelines(VkDevice d, VkPipelineCache pc, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                            const VkAllocationCallbacks *a, VkPipeline *o) {
    g_hook.pipe_create_calls++;
    if (g_hook.fail_first_pipe) {
        g_hook.fail_first_pipe = 0;
        for (uint32_t i = 0; i < n; i++) o[i] = VK_NULL_HANDLE;
        return VK_ERROR_UNKNOWN;
    }
    VkResult r = vkCreateGraphicsPipelines(d, pc, n, ci, a, o);
    if (r == VK_SUCCESS && g_hook.tracking) {
        for (uint32_t i = 0; i < n && g_hook.n_pipes < 64; i++) g_hook.pipes[g_hook.n_pipes++] = o[i];
    }
    return r;
}
static VkResult h_vkCreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *o) {
    VkResult r = vkCreateCommandPool(d, ci, a, o);
    if (r == VK_SUCCESS && g_hook.tracking && g_hook.n_cps < 4) g_hook.cps[g_hook.n_cps++] = *o;
    return r;
}
static VkResult h_vkCreateFence(VkDevice d, const VkFenceCreateInfo *ci, const VkAllocationCallbacks *a, VkFence *o) {
    VkResult r = vkCreateFence(d, ci, a, o);
    if (r == VK_SUCCESS && g_hook.tracking && g_hook.n_fences < 4) g_hook.fences[g_hook.n_fences++] = *o;
    return r;
}
static void h_vkDestroyFence(VkDevice d, VkFence f, const VkAllocationCallbacks *a) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.fences, g_hook.n_fences, f); }
    vkDestroyFence(d, f, a);
}
static void h_vkDestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.cps, g_hook.n_cps, p); }
    vkDestroyCommandPool(d, p, a);
}
static void h_vkDestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.pipes, g_hook.n_pipes, p); }
    vkDestroyPipeline(d, p, a);
}
static void h_vkDestroyPipelineLayout(VkDevice d, VkPipelineLayout p, const VkAllocationCallbacks *a) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.pls, g_hook.n_pls, p); }
    vkDestroyPipelineLayout(d, p, a);
}
static void h_vkDestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.mods, g_hook.n_mods, m); }
    vkDestroyShaderModule(d, m, a);
}
static void h_vkDestroyFramebuffer(VkDevice d, VkFramebuffer f, const VkAllocationCallbacks *a) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.fbs, g_hook.n_fbs, f); }
    vkDestroyFramebuffer(d, f, a);
}
static void h_vkDestroyRenderPass(VkDevice d, VkRenderPass r, const VkAllocationCallbacks *a) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.rps, g_hook.n_rps, r); }
    vkDestroyRenderPass(d, r, a);
}
static void h_vkUnmapMemory(VkDevice d, VkDeviceMemory m) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.mapped, g_hook.n_mapped, m); }
    vkUnmapMemory(d, m);
}
static void h_vkDestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.bufs, g_hook.n_bufs, b); }
    vkDestroyBuffer(d, b, a);
}
static void h_vkFreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.mems, g_hook.n_mems, m); }
    vkFreeMemory(d, m, a);
}
static void h_vkDestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.views, g_hook.n_views, v); }
    vkDestroyImageView(d, v, a);
}
static void h_vkDestroyImage(VkDevice d, VkImage im, const VkAllocationCallbacks *a) {
    if (g_hook.tracking) { g_hook.destroy_calls++; if (g_hook.inject_wait_result == VK_TIMEOUT) return; HOOK_REMOVE(g_hook.imgs, g_hook.n_imgs, im); }
    vkDestroyImage(d, im, a);
}
static VkResult h_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) {
    g_hook.submit_calls++;
    if (g_hook.expected_mu) {
        int tr = pthread_mutex_trylock(g_hook.expected_mu);
        if (tr == EBUSY) g_hook.submit_locked_ok++;
        else if (tr == 0) pthread_mutex_unlock(g_hook.expected_mu);
    }
    return vkQueueSubmit(q, n, si, f);
}
static VkResult h_vkWaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t ns) {
    if (g_hook.inject_wait_result == VK_TIMEOUT) return VK_TIMEOUT;
    if (g_hook.inject_wait_result == VK_ERROR_DEVICE_LOST) {
        (void)vkWaitForFences(d, n, f, all, ns);
        return VK_ERROR_DEVICE_LOST;
    }
    return vkWaitForFences(d, n, f, all, ns);
}
static void hook_reap_fallback(VkDevice dev) {
    for (int i = 0; i < g_hook.n_fences; i++) if (g_hook.fences[i]) vkDestroyFence(dev, g_hook.fences[i], NULL);
    for (int i = 0; i < g_hook.n_cps; i++)    if (g_hook.cps[i])    vkDestroyCommandPool(dev, g_hook.cps[i], NULL);
    for (int i = 0; i < g_hook.n_pipes; i++)  if (g_hook.pipes[i])  vkDestroyPipeline(dev, g_hook.pipes[i], NULL);
    for (int i = 0; i < g_hook.n_pls; i++)    if (g_hook.pls[i])    vkDestroyPipelineLayout(dev, g_hook.pls[i], NULL);
    for (int i = 0; i < g_hook.n_mods; i++)   if (g_hook.mods[i])   vkDestroyShaderModule(dev, g_hook.mods[i], NULL);
    for (int i = 0; i < g_hook.n_fbs; i++)    if (g_hook.fbs[i])    vkDestroyFramebuffer(dev, g_hook.fbs[i], NULL);
    for (int i = 0; i < g_hook.n_rps; i++)    if (g_hook.rps[i])    vkDestroyRenderPass(dev, g_hook.rps[i], NULL);
    for (int i = 0; i < g_hook.n_mapped; i++) if (g_hook.mapped[i]) vkUnmapMemory(dev, g_hook.mapped[i]);
    for (int i = 0; i < g_hook.n_bufs; i++)   if (g_hook.bufs[i])   vkDestroyBuffer(dev, g_hook.bufs[i], NULL);
    for (int i = 0; i < g_hook.n_views; i++)  if (g_hook.views[i])  vkDestroyImageView(dev, g_hook.views[i], NULL);
    for (int i = 0; i < g_hook.n_imgs; i++)   if (g_hook.imgs[i])   vkDestroyImage(dev, g_hook.imgs[i], NULL);
    for (int i = 0; i < g_hook.n_mems; i++)   if (g_hook.mems[i])   vkFreeMemory(dev, g_hook.mems[i], NULL);
}

#define vkCreateImage              h_vkCreateImage
#define vkCreateImageView          h_vkCreateImageView
#define vkCreateBuffer             h_vkCreateBuffer
#define vkAllocateMemory           h_vkAllocateMemory
#define vkMapMemory                h_vkMapMemory
#define vkCreateRenderPass         h_vkCreateRenderPass
#define vkCreateFramebuffer        h_vkCreateFramebuffer
#define vkCreateShaderModule       h_vkCreateShaderModule
#define vkCreatePipelineLayout     h_vkCreatePipelineLayout
#define vkCreatePipelineCache      h_vkCreatePipelineCache
#define vkCreateGraphicsPipelines  h_vkCreateGraphicsPipelines
#define vkCreateCommandPool        h_vkCreateCommandPool
#define vkCreateFence              h_vkCreateFence
#define vkDestroyFence             h_vkDestroyFence
#define vkDestroyCommandPool       h_vkDestroyCommandPool
#define vkDestroyPipeline          h_vkDestroyPipeline
#define vkDestroyPipelineLayout    h_vkDestroyPipelineLayout
#define vkDestroyShaderModule      h_vkDestroyShaderModule
#define vkDestroyFramebuffer       h_vkDestroyFramebuffer
#define vkDestroyRenderPass        h_vkDestroyRenderPass
#define vkUnmapMemory              h_vkUnmapMemory
#define vkDestroyBuffer            h_vkDestroyBuffer
#define vkFreeMemory               h_vkFreeMemory
#define vkDestroyImageView         h_vkDestroyImageView
#define vkDestroyImage             h_vkDestroyImage
#define vkQueueSubmit              h_vkQueueSubmit
#define vkWaitForFences            h_vkWaitForFences
#include "nvn_vk_vattr_probe.inc"
#undef vkCreateImage
#undef vkCreateImageView
#undef vkCreateBuffer
#undef vkAllocateMemory
#undef vkMapMemory
#undef vkCreateRenderPass
#undef vkCreateFramebuffer
#undef vkCreateShaderModule
#undef vkCreatePipelineLayout
#undef vkCreatePipelineCache
#undef vkCreateGraphicsPipelines
#undef vkCreateCommandPool
#undef vkCreateFence
#undef vkDestroyFence
#undef vkDestroyCommandPool
#undef vkDestroyPipeline
#undef vkDestroyPipelineLayout
#undef vkDestroyShaderModule
#undef vkDestroyFramebuffer
#undef vkDestroyRenderPass
#undef vkUnmapMemory
#undef vkDestroyBuffer
#undef vkFreeMemory
#undef vkDestroyImageView
#undef vkDestroyImage
#undef vkQueueSubmit
#undef vkWaitForFences

#define VK_OK(expr) do { \
    VkResult r_ = (expr); \
    if (r_ != VK_SUCCESS) { \
        fprintf(stderr, "FATAL: %s -> %d at line %d\n", #expr, (int)r_, __LINE__); \
        exit(2); \
    } \
} while (0)

// Render all 16 formats via CPU-decoded R32G32B32A32_SFLOAT buffers (nvk_vattr_scaled_probe=0 path)
// using the exact same single VS + FS (with gl_Position checksum) to verify bit-for-bit parity.
// Also optionally perturbs format 0's exp_h[0] by +1.0f when `perturb_pos` is 1 to prove
// gl_Position rejects mismatched decoded attributes by leaving clear sentinel -999999.0f.
static void render_cpu_decode_reference(VkPhysicalDevice phys, VkDevice dev, VkQueue queue, uint32_t qfi,
                                        int perturb_pos, float out_rgba32f[NVK_VP_W * NVK_VP_H * 4]) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);

    VkImage img; VkDeviceMemory img_mem; VkImageView img_view;
    VkImageCreateInfo ii = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R32G32B32A32_SFLOAT, .extent = {NVK_VP_W, NVK_VP_H, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_OK(vkCreateImage(dev, &ii, NULL, &img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, img, &mr);
    uint32_t mt = nvk_vp_find_mem(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL);
    if (mt == UINT32_MAX) mt = nvk_vp_find_mem(&mp, mr.memoryTypeBits, 0, NULL);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt};
    VK_OK(vkAllocateMemory(dev, &ai, NULL, &img_mem));
    VK_OK(vkBindImageMemory(dev, img, img_mem, 0));
    VkImageViewCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R32G32B32A32_SFLOAT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VK_OK(vkCreateImageView(dev, &vi, NULL, &img_view));

    const VkDeviceSize vb_row = NVK_VP_TOTAL_SLOTS * 16u;
    const VkDeviceSize vb_bytes = NVN_VK_VATTR_SCALED_N * vb_row;
    const VkDeviceSize rb_bytes = (VkDeviceSize)NVK_VP_W * NVK_VP_H * 4u * sizeof(float);

    VkBuffer vb, rb; VkDeviceMemory vb_mem, rb_mem; void *vb_map, *rb_map;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = vb_bytes,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VK_OK(vkCreateBuffer(dev, &bi, NULL, &vb));
    vkGetBufferMemoryRequirements(dev, vb, &mr);
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = nvk_vp_find_mem(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, NULL);
    VK_OK(vkAllocateMemory(dev, &ai, NULL, &vb_mem));
    VK_OK(vkBindBufferMemory(dev, vb, vb_mem, 0));
    VK_OK(vkMapMemory(dev, vb_mem, 0, vb_bytes, 0, &vb_map));

    bi.size = rb_bytes; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VK_OK(vkCreateBuffer(dev, &bi, NULL, &rb));
    vkGetBufferMemoryRequirements(dev, rb, &mr);
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = nvk_vp_find_mem(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, NULL);
    VK_OK(vkAllocateMemory(dev, &ai, NULL, &rb_mem));
    VK_OK(vkBindBufferMemory(dev, rb, rb_mem, 0));
    VK_OK(vkMapMemory(dev, rb_mem, 0, rb_bytes, 0, &rb_map));

    uint8_t raw_vb[NVK_VP_VB_BYTES];
    nvk_vp_fill_vb(raw_vb);
    for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
        uint32_t nf = 0; int bits = 0;
        nvn_vk_vattr_scaled_entry(f, &nf, NULL, NULL, &bits, NULL);
        const uint32_t aoff = nvk_vp_packed_offset(f);
        float *dst = (float *)((uint8_t *)vb_map + (size_t)f * vb_row);
        for (uint32_t v = 0; v < NVK_VP_NVTX; v++)
            nvn_vattr_cpu_decode(nf, raw_vb + nvk_vp_bind_off(bits, 0) + v * nvk_vp_stride(bits, 0) + aoff, dst + (size_t)v * 4u);
        for (uint32_t inst = 0; inst < NVK_VP_NINST; inst++)
            nvn_vattr_cpu_decode(nf, raw_vb + nvk_vp_bind_off(bits, 1) + inst * nvk_vp_stride(bits, 1) + aoff, dst + (size_t)(NVK_VP_NVTX + inst) * 4u);
    }

    VkAttachmentDescription att = {
        .format = VK_FORMAT_R32G32B32A32_SFLOAT, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &cref};
    VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sp};
    VkRenderPass rp; VK_OK(vkCreateRenderPass(dev, &rpi, NULL, &rp));
    VkFramebufferCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp, .attachmentCount = 1, .pAttachments = &img_view, .width = NVK_VP_W, .height = NVK_VP_H, .layers = 1};
    VkFramebuffer fb; VK_OK(vkCreateFramebuffer(dev, &fbi, NULL, &fb));

    VkShaderModuleCreateInfo smci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    VkShaderModule vs, fs;
    smci.codeSize = sizeof nvk_vattr_probe_single_vs_spv; smci.pCode = nvk_vattr_probe_single_vs_spv; VK_OK(vkCreateShaderModule(dev, &smci, NULL, &vs));
    smci.codeSize = sizeof nvk_vattr_probe_fs_spv; smci.pCode = nvk_vattr_probe_fs_spv; VK_OK(vkCreateShaderModule(dev, &smci, NULL, &fs));
    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(nvk_vp_pc)};
    VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
    VkPipelineLayout pl; VK_OK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));

    VkPipeline pv = nvk_vp_make_single_pipe(dev, pl, rp, vs, fs, VK_FORMAT_R32G32B32A32_SFLOAT, 0, 16, 0);
    VkPipeline pi = nvk_vp_make_single_pipe(dev, pl, rp, vs, fs, VK_FORMAT_R32G32B32A32_SFLOAT, 0, 16, 1);

    VkCommandPool cp; VkCommandBuffer cb; VkFence fence;
    VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, .queueFamilyIndex = qfi};
    VK_OK(vkCreateCommandPool(dev, &cpi, NULL, &cp));
    VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VK_OK(vkAllocateCommandBuffers(dev, &cbai, &cb));
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_OK(vkCreateFence(dev, &fci, NULL, &fence));

    VkCommandBufferBeginInfo cbbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_OK(vkBeginCommandBuffer(cb, &cbbi));
    VkClearValue cv = {.color = {.float32 = {-999999.0f, -999999.0f, -999999.0f, -999999.0f}}};
    VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, .framebuffer = fb, .renderArea = {{0, 0}, {NVK_VP_W, NVK_VP_H}}, .clearValueCount = 1, .pClearValues = &cv};
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
        VkDeviceSize voff = (VkDeviceSize)f * vb_row;
        VkDeviceSize ioff = voff + (VkDeviceSize)NVK_VP_NVTX * 16u;
        nvk_vp_pc pc;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pv);
        vkCmdBindVertexBuffers(cb, 0, 1, &vb, &voff);
        nvk_vp_fill_pc(&pc, f, 0, raw_vb);
        if (perturb_pos && f == 0) pc.exp_h[0] += 1.0f;
        vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, &pc);
        vkCmdDraw(cb, NVK_VP_NVTX, 1, 0, 0);

        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pi);
        vkCmdBindVertexBuffers(cb, 0, 1, &vb, &ioff);
        nvk_vp_fill_pc(&pc, f, 1, raw_vb);
        vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, &pc);
        vkCmdDraw(cb, 1, NVK_VP_NINST, 0, 0);
    }
    vkCmdEndRenderPass(cb);
    nvk_vp_record_copy_to_rb(cb, img, rb, rb_bytes);
    VK_OK(vkEndCommandBuffer(cb));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    VK_OK(vkQueueSubmit(queue, 1, &si, fence));
    VK_OK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ull));
    memcpy(out_rgba32f, rb_map, (size_t)rb_bytes);

    vkDestroyFence(dev, fence, NULL);
    vkDestroyCommandPool(dev, cp, NULL);
    vkDestroyPipeline(dev, pv, NULL); vkDestroyPipeline(dev, pi, NULL);
    vkDestroyPipelineLayout(dev, pl, NULL);
    vkDestroyShaderModule(dev, vs, NULL); vkDestroyShaderModule(dev, fs, NULL);
    vkDestroyFramebuffer(dev, fb, NULL); vkDestroyRenderPass(dev, rp, NULL);
    vkUnmapMemory(dev, rb_mem); vkDestroyBuffer(dev, rb, NULL); vkFreeMemory(dev, rb_mem, NULL);
    vkUnmapMemory(dev, vb_mem); vkDestroyBuffer(dev, vb, NULL); vkFreeMemory(dev, vb_mem, NULL);
    vkDestroyImageView(dev, img_view, NULL); vkDestroyImage(dev, img, NULL); vkFreeMemory(dev, img_mem, NULL);
}

int main(void) {
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "t_vattr_scaled_probe", .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance inst; VK_OK(vkCreateInstance(&ici, NULL, &inst));

    uint32_t ndev = 1; VkPhysicalDevice phys;
    VK_OK(vkEnumeratePhysicalDevices(inst, &ndev, &phys));
    uint32_t nqf = 16; VkQueueFamilyProperties qfp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nqf, qfp);
    uint32_t qfi = 0;
    for (uint32_t i = 0; i < nqf; i++) if (qfp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfi = i; break; }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qfi, .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
    VkDevice dev; VK_OK(vkCreateDevice(phys, &dci, NULL, &dev));
    VkQueue q; vkGetDeviceQueue(dev, qfi, 0, &q);

    int bad = 0;
    uint32_t feat_mask = 0, pass_mask = 0;
    double ms = 0.0;
    float native_rb[NVK_VP_W * NVK_VP_H * 4];
    float cpu_rb[NVK_VP_W * NVK_VP_H * 4];
    pthread_mutex_t submit_mu = PTHREAD_MUTEX_INITIALIZER;

    // 1. Packed 2-pipeline probe: 16/16 pass, 0 VkPipelineCache creates, 2 pipelines, submit_mu locked
    memset(&g_hook, 0, sizeof g_hook);
    g_hook.expected_mu = &submit_mu;
    nvn_vk_vattr_probe_pending pend = {0};
    int rc = nvn_vk_vattr_probe_run_raw(phys, dev, q, qfi, &submit_mu, NULL, &pend, &feat_mask, &pass_mask, &ms, native_rb);
    printf("probe: rc=%d feat=0x%04x(%d/16) pass=0x%04x(%d/16) %.2f ms submit_mu_locked=%d/%d pcache=%d pipes=%d\n",
           rc, feat_mask, __builtin_popcount(feat_mask), pass_mask, __builtin_popcount(pass_mask), ms,
           g_hook.submit_locked_ok, g_hook.submit_calls, g_hook.pcache_create_calls, g_hook.pipe_create_calls);
    if (rc != NVK_VP_OK || feat_mask != 0xffffu || pass_mask != 0xffffu || pend.fence != VK_NULL_HANDLE ||
        g_hook.submit_calls != 1 || g_hook.submit_locked_ok != 1 ||
        g_hook.pcache_create_calls != 0 || g_hook.pipe_create_calls != 2) {
        fprintf(stderr, "FAIL: expected 16/16 pass, pcache=0, pipes=2, locked submit (rc=%d feat=0x%04x pass=0x%04x lock=%d/%d pc=%d pipes=%d)\n",
                rc, feat_mask, pass_mask, g_hook.submit_locked_ok, g_hook.submit_calls,
                g_hook.pcache_create_calls, g_hook.pipe_create_calls);
        bad++;
    }

    // 2. Readback negative control: flip 1 bit in each format row
    uint8_t raw_vb[NVK_VP_VB_BYTES];
    nvk_vp_fill_vb(raw_vb);
    uint32_t fault_mask = 0;
    for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
        float row_bad[NVK_VP_W * 4];
        memcpy(row_bad, native_rb + (size_t)f * NVK_VP_W * 4u, sizeof row_bad);
        const size_t flip_slot = (size_t)((f % 2 == 0) ? (f % NVK_VP_NVTX) : (NVK_VP_NVTX + (f % NVK_VP_NINST)));
        const size_t flip_comp = (size_t)(f % 4);
        uint32_t bits;
        memcpy(&bits, &row_bad[flip_slot * 4u + flip_comp], 4);
        bits ^= 1u;
        memcpy(&row_bad[flip_slot * 4u + flip_comp], &bits, 4);
        if (nvn_vk_vattr_probe_verify_row(f, row_bad, raw_vb)) {
            fprintf(stderr, "FAIL: corrupted readback bit accepted for format idx=%d\n", f);
            fault_mask |= 1u << (unsigned)f;
            bad++;
        }
    }
    printf("fault-injection: rejected=%d/16 (accepted_mask=0x%04x)\n", 16 - __builtin_popcount(fault_mask), fault_mask);

    // Partial failure fallback check (#2945 RGBA16_I2F bit 15)
    nvn_vk_vattr_set_scaled_ok_mask(pass_mask & ~(1u << 15));
    if (nvn_vattr_must_cpu_decode(NVN_FORMAT_RGBA16_I2F) != 1 ||
        nvn_vattr_must_cpu_decode(NVN_FORMAT_RGBA16_UI2F) != 0 ||
        nvn_vattr_must_cpu_decode(NVN_FORMAT_RGBA32_I2F) != 1) {
        fprintf(stderr, "FAIL: partial fallback mask check\n");
        bad++;
    }
    nvn_vk_vattr_set_scaled_ok_mask(0u);

    // 3. VK_TIMEOUT pending handoff (0 destroy calls on timeout, then close-style wait + pending_destroy)
    {
        uint32_t to_feat = 0, to_pass = 0xffffu;
        double to_ms = 0.0;
        memset(&g_hook, 0, sizeof g_hook);
        g_hook.tracking = 1;
        g_hook.expected_mu = &submit_mu;
        g_hook.inject_wait_result = VK_TIMEOUT;
        nvn_vk_vattr_probe_pending to_pend = {0};
        int rc_to = nvn_vk_vattr_probe_run_raw(phys, dev, q, qfi, &submit_mu, NULL, &to_pend, &to_feat, &to_pass, &to_ms, NULL);
        printf("timeout-fault: rc=%d pass=0x%04x destroy_calls=%d pending_fence=%d pending_pipes=%u\n",
               rc_to, to_pass, g_hook.destroy_calls, to_pend.fence != VK_NULL_HANDLE ? 1 : 0, to_pend.npipes);
        if (rc_to != NVK_VP_TIMEOUT || to_pass != 0u || g_hook.destroy_calls != 0 || to_pend.fence == VK_NULL_HANDLE) {
            fprintf(stderr, "FAIL: VK_TIMEOUT must hand off pending without destroying (rc=%d pass=0x%04x destroy=%d fence=%d)\n",
                    rc_to, to_pass, g_hook.destroy_calls, to_pend.fence != VK_NULL_HANDLE ? 1 : 0);
            bad++;
        }
        g_hook.tracking = 0;
        g_hook.inject_wait_result = VK_SUCCESS;
        if (to_pend.fence) {
            VK_OK(vkWaitForFences(dev, 1, &to_pend.fence, VK_TRUE, 2000000000ull));
            nvn_vk_vattr_probe_pending_destroy(dev, &to_pend);
        } else {
            // Mutated path skipped handoff: wait idle and reap tracked handles to avoid crashing before reporting FAIL.
            VK_OK(vkDeviceWaitIdle(dev));
            hook_reap_fallback(dev);
        }
    }

    // 4. VK_ERROR_DEVICE_LOST fault injection
    {
        uint32_t dl_feat = 0, dl_pass = 0xffffu;
        double dl_ms = 0.0;
        memset(&g_hook, 0, sizeof g_hook);
        g_hook.expected_mu = &submit_mu;
        g_hook.inject_wait_result = VK_ERROR_DEVICE_LOST;
        nvn_vk_vattr_probe_pending dl_pend = {0};
        int rc_dl = nvn_vk_vattr_probe_run_raw(phys, dev, q, qfi, &submit_mu, NULL, &dl_pend, &dl_feat, &dl_pass, &dl_ms, NULL);
        g_hook.inject_wait_result = VK_SUCCESS;
        printf("device-lost-fault: rc=%d pass=0x%04x\n", rc_dl, dl_pass);
        if (rc_dl != NVK_VP_DEVICE_LOST || dl_pass != 0u || dl_pend.fence != VK_NULL_HANDLE) {
            fprintf(stderr, "FAIL: VK_ERROR_DEVICE_LOST expected rc=%d pass=0x0000\n", NVK_VP_DEVICE_LOST);
            bad++;
        }
    }

    // 5. Crash-loop sentinel test
    {
        char tmp_dir[] = "/tmp/s2a-vp-sent-XXXXXX";
        if (!mkdtemp(tmp_dir)) { perror("mkdtemp"); bad++; }
        else {
            char sent_path[512] = {0};
            // Pre-plant sentinel as if a prior boot crashed inside probe
            int pre_exists = nvn_vk_vattr_probe_sentinel_enter(phys, tmp_dir, sent_path, sizeof sent_path);
            uint32_t sf = 0, sp = 0xffffu; double sms = 0.0;
            memset(&g_hook, 0, sizeof g_hook);
            g_hook.expected_mu = &submit_mu;
            int rc_skip = nvn_vk_vattr_probe_run_raw(phys, dev, q, qfi, &submit_mu, tmp_dir, NULL, &sf, &sp, &sms, NULL);
            printf("crash-sentinel-skip: pre=%d rc=%d pass=0x%04x submits=%d\n", pre_exists, rc_skip, sp, g_hook.submit_calls);
            if (pre_exists != 0 || rc_skip != NVK_VP_SKIPPED_CRASH || sp != 0u || g_hook.submit_calls != 0) {
                fprintf(stderr, "FAIL: crash sentinel must skip probe with 0 submits\n");
                bad++;
            }
            // Remove sentinel -> normal run succeeds and unlinks sentinel
            nvn_vk_vattr_probe_sentinel_leave(sent_path);
            memset(&g_hook, 0, sizeof g_hook);
            g_hook.expected_mu = &submit_mu;
            int rc_ok = nvn_vk_vattr_probe_run_raw(phys, dev, q, qfi, &submit_mu, tmp_dir, NULL, &sf, &sp, &sms, NULL);
            int still_there = (access(sent_path, F_OK) == 0);
            printf("crash-sentinel-clean: rc=%d pass=0x%04x leftover=%d\n", rc_ok, sp, still_there);
            if (rc_ok != NVK_VP_OK || sp != 0xffffu || still_there) {
                fprintf(stderr, "FAIL: normal run must pass 16/16 and unlink sentinel\n");
                bad++;
            }
            (void)rmdir(tmp_dir);
        }
    }

    // 6. Packed pipeline failure -> automatic single-format fallback still passes 16/16
    {
        uint32_t fb_feat = 0, fb_pass = 0; double fb_ms = 0.0;
        memset(&g_hook, 0, sizeof g_hook);
        g_hook.expected_mu = &submit_mu;
        g_hook.fail_first_pipe = 1;
        int rc_fb = nvn_vk_vattr_probe_run_raw(phys, dev, q, qfi, &submit_mu, NULL, NULL, &fb_feat, &fb_pass, &fb_ms, NULL);
        printf("packed-fallback: rc=%d pass=0x%04x pipes=%d pcache=%d\n",
               rc_fb, fb_pass, g_hook.pipe_create_calls, g_hook.pcache_create_calls);
        if (rc_fb != NVK_VP_OK || fb_pass != 0xffffu || g_hook.pcache_create_calls != 0 || g_hook.pipe_create_calls <= 2) {
            fprintf(stderr, "FAIL: packed failure must fall back to single-format pipelines and pass 16/16\n");
            bad++;
        }
    }

    // 7. gl_Position checksum negative control + 8. Bit-exact pixel parity (240/240)
    render_cpu_decode_reference(phys, dev, q, qfi, 0, cpu_rb);
    int parity_ok = 0;
    for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
        const size_t off = (size_t)f * NVK_VP_W * 4u;
        if (memcmp(native_rb + off, cpu_rb + off, NVK_VP_TOTAL_SLOTS * 4u * sizeof(float)) == 0) {
            parity_ok++;
        } else {
            fprintf(stderr, "FAIL: native packed vs CPU-decode RGBA32F mismatch on format idx=%d\n", f);
            bad++;
        }
    }
    printf("pixel-parity (native packed USCALED/SSCALED vs CPU RGBA32F): %d/16 formats (%d/240 pixels)\n",
           parity_ok, parity_ok * NVK_VP_TOTAL_SLOTS);

    {
        float bad_pos_rb[NVK_VP_W * NVK_VP_H * 4];
        render_cpu_decode_reference(phys, dev, q, qfi, 1, bad_pos_rb);
        const int ejected = (bad_pos_rb[0] == -999999.0f && bad_pos_rb[1] == -999999.0f &&
                             bad_pos_rb[2] == -999999.0f && bad_pos_rb[3] == -999999.0f);
        printf("gl-position-check: perturbed_slot0_ejected=%d (got %.1f)\n", ejected, bad_pos_rb[0]);
        if (!ejected) {
            fprintf(stderr, "FAIL: perturbed gl_Position checksum did not eject vertex off-screen\n");
            bad++;
        }
    }

    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);

    if (bad) {
        printf("RESULT: FAIL (%d failures)\n", bad);
        return 1;
    }
    printf("✓ t_vattr_scaled_probe: RESULT: PASS\n");
    return 0;
}
