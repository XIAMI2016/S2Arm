// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Startup GPU behavioral probe for 8/16-bit USCALED/SSCALED vertex attributes.
//
// Zero vendor hardcoding, zero VkPipelineCache usage (avoids polluting host test hooks),
// zero vertexPipelineStoresAndAtomics / SSBO / descriptor-set dependency:
//   1. Checks vkGetPhysicalDeviceFormatProperties().bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT.
//   2. Primary path builds only 2 packed pipelines (VERTEX & INSTANCE rate, 16 locations 0..15)
//      with VK_NULL_HANDLE pipeline cache, packing all 8-bit formats on binding 0 (bind_offset=19,
//      non-4/non-256 aligned, odd strides 23/25, attr.offset=0 on R8_U + mixed unaligned offsets)
//      and all 16-bit formats on binding 1 (bind_offset=1026, non-4/non-256 aligned, even non-4
//      strides 46/50, attr.offset=0 on RGBA16_S + mixed 2-byte aligned offsets).
//   3. All 4 decoded components drive BOTH gl_Position.xy (via an exact integer-in-float32 checksum
//      against push constants so Adreno binning VS / Mali IDVS position shaders cannot bypass scaled
//      fetches) AND flat out vec4 (for bit-exact IEEE-754 memcmp against nvn_vattr_cpu_decode()).
//   4. Automatic single-format fallback: if packed pipeline creation fails or any format fails in
//      packed mode, unverified formats are isolated into per-format 1-location pipelines so one
//      broken format never masks the remaining formats.
//   5. On VK_TIMEOUT, all in-flight handles are transferred to nvn_vk_vattr_probe_pending for
//      deferred wait+destroy during nvn_gpu_close (zero UAF, zero device-destroy leak).
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "nvn_vk_format.h"
#include "backend_vulkan_vattr_probe_spv.h"

enum {
    NVK_VP_W = 32,
    NVK_VP_H = NVN_VK_VATTR_SCALED_N,
    NVK_VP_NVTX = 9,
    NVK_VP_NINST = 6,
    NVK_VP_TOTAL_SLOTS = NVK_VP_NVTX + NVK_VP_NINST, // 15 adversarial pixels per format row
    NVK_VP_VB_BYTES = 4096,
    // Packed stream layout inside the 4096-byte VB (non-4 / non-256 aligned bind offsets):
    //   [0..15]      zeroed 16B dummy RGBA32F (binding 2, stride 0, used only for disabled slots)
    //   [16..511]    8-bit vertex-rate stream   (bind_offset = 19, stride = 23)
    //   [512..1023]  8-bit instance-rate stream (bind_offset = 515, stride = 25)
    //   [1024..2047] 16-bit vertex-rate stream  (bind_offset = 1026, stride = 46)
    //   [2048..3071] 16-bit instance-rate stream(bind_offset = 2050, stride = 50)
    NVK_VP_OFF_B8_VTX   = 19,
    NVK_VP_OFF_B8_INST  = 515,
    NVK_VP_OFF_B16_VTX  = 1026,
    NVK_VP_OFF_B16_INST = 2050,
    NVK_VP_STRIDE_B8_VTX   = 23,
    NVK_VP_STRIDE_B8_INST  = 25,
    NVK_VP_STRIDE_B16_VTX  = 46,
    NVK_VP_STRIDE_B16_INST = 50,
    NVK_VP_OK            =  0,
    NVK_VP_ERR           = -1,
    NVK_VP_TIMEOUT       = -2, // vkWaitForFences timed out; in-flight handles handed to pending_out
    NVK_VP_DEVICE_LOST   = -3, // vkQueueSubmit / vkWaitForFences returned VK_ERROR_DEVICE_LOST
    NVK_VP_SKIPPED_CRASH = -4, // inflight crash sentinel present from a prior boot
};

typedef struct {
    uint32_t fmt_idx;
    uint32_t x_base;
    uint32_t use_inst;
    uint32_t pad;
    float exp_h[12];
} nvk_vp_pc;

typedef struct nvn_vk_vattr_probe_pending {
    VkFence fence;
    VkCommandPool cp;
    VkPipeline pipes[NVN_VK_VATTR_SCALED_N * 2 + 2];
    uint32_t npipes;
    VkPipelineLayout pl;
    VkShaderModule vs_packed;
    VkShaderModule vs_single;
    VkShaderModule fs;
    VkFramebuffer fb;
    VkRenderPass rp;
    VkBuffer vb;
    VkBuffer rb;
    VkDeviceMemory vb_mem;
    VkDeviceMemory rb_mem;
    VkDeviceMemory img_mem;
    void *vb_map;
    void *rb_map;
    VkImageView img_view;
    VkImage img;
} nvn_vk_vattr_probe_pending;

static inline void nvn_vk_vattr_probe_pending_destroy(VkDevice dev, nvn_vk_vattr_probe_pending *p) {
    if (!p || !dev) return;
    if (p->fence) vkDestroyFence(dev, p->fence, NULL);
    if (p->cp) vkDestroyCommandPool(dev, p->cp, NULL);
    for (uint32_t i = 0; i < p->npipes && i < (uint32_t)(sizeof p->pipes / sizeof p->pipes[0]); i++) {
        if (p->pipes[i]) vkDestroyPipeline(dev, p->pipes[i], NULL);
    }
    if (p->pl) vkDestroyPipelineLayout(dev, p->pl, NULL);
    if (p->vs_packed) vkDestroyShaderModule(dev, p->vs_packed, NULL);
    if (p->vs_single) vkDestroyShaderModule(dev, p->vs_single, NULL);
    if (p->fs) vkDestroyShaderModule(dev, p->fs, NULL);
    if (p->fb) vkDestroyFramebuffer(dev, p->fb, NULL);
    if (p->rp) vkDestroyRenderPass(dev, p->rp, NULL);
    if (p->rb_map) vkUnmapMemory(dev, p->rb_mem);
    if (p->rb) vkDestroyBuffer(dev, p->rb, NULL);
    if (p->rb_mem) vkFreeMemory(dev, p->rb_mem, NULL);
    if (p->vb_map) vkUnmapMemory(dev, p->vb_mem);
    if (p->vb) vkDestroyBuffer(dev, p->vb, NULL);
    if (p->vb_mem) vkFreeMemory(dev, p->vb_mem, NULL);
    if (p->img_view) vkDestroyImageView(dev, p->img_view, NULL);
    if (p->img) vkDestroyImage(dev, p->img, NULL);
    if (p->img_mem) vkFreeMemory(dev, p->img_mem, NULL);
    memset(p, 0, sizeof *p);
}

// Per-format byte offset within its packed stream (8-bit binding 0 or 16-bit binding 1).
// Covers attr.offset == 0 (R8_UI2F and #2945 RGBA16_I2F) alongside unaligned/non-4-byte offsets,
// with 0xA5 poison gaps between attributes.
static inline uint32_t nvk_vp_packed_offset(int idx) {
    switch (idx) {
    case 0:  return 0u;  // R8_UI2F (1B)   -- attr.offset = 0
    case 1:  return 2u;  // R8_I2F  (1B)   -- 1B poison at [1]
    case 4:  return 3u;  // RG8_UI2F (2B)  -- odd offset
    case 5:  return 5u;  // RG8_I2F  (2B)  -- odd offset
    case 8:  return 7u;  // RGB8_UI2F (3B) -- odd offset
    case 9:  return 10u; // RGB8_I2F  (3B)
    case 12: return 13u; // RGBA8_UI2F (4B)-- odd offset
    case 13: return 17u; // RGBA8_I2F  (4B)-- odd offset (2B poison at [21..22])

    case 15: return 0u;  // RGBA16_I2F (8B, #2945) -- attr.offset = 0
    case 2:  return 10u; // R16_UI2F (2B)  -- 2B poison at [8..9]
    case 3:  return 12u; // R16_I2F  (2B)
    case 6:  return 14u; // RG16_UI2F (4B) -- non-4-aligned
    case 7:  return 18u; // RG16_I2F  (4B) -- non-4-aligned
    case 10: return 22u; // RGB16_UI2F (6B)-- non-4-aligned
    case 11: return 28u; // RGB16_I2F  (6B)
    case 14: return 34u; // RGBA16_UI2F(8B)-- non-4-aligned (4B poison at [42..45])
    default: return 0u;
    }
}

static inline uint32_t nvk_vp_bind_off(int bits, int is_inst) {
    if (bits == 8) return is_inst ? NVK_VP_OFF_B8_INST : NVK_VP_OFF_B8_VTX;
    return is_inst ? NVK_VP_OFF_B16_INST : NVK_VP_OFF_B16_VTX;
}

static inline uint32_t nvk_vp_stride(int bits, int is_inst) {
    if (bits == 8) return is_inst ? NVK_VP_STRIDE_B8_INST : NVK_VP_STRIDE_B8_VTX;
    return is_inst ? NVK_VP_STRIDE_B16_INST : NVK_VP_STRIDE_B16_VTX;
}

static inline void nvk_vp_write_elem(uint8_t *dst, int comps, int bits, int is_signed, uint32_t slot, uint32_t salt) {
    static const uint8_t  u8v[9]  = {0u, 1u, 32u, 127u, 128u, 200u, 254u, 255u, 73u};
    static const int8_t   s8v[9]  = {-128, -32, -1, 0, 1, 32, 127, -64, 99};
    static const uint16_t u16v[9] = {0u, 1u, 32u, 200u, 255u, 256u, 32767u, 32768u, 65535u};
    static const int16_t  s16v[9] = {-32768, -200, -32, -1, 0, 1, 32, 200, 32767};
    for (int c = 0; c < comps; c++) {
        const uint32_t k = (slot + (uint32_t)c * 3u + salt) % 9u;
        if (bits == 8) {
            dst[c] = is_signed ? (uint8_t)s8v[k] : u8v[k];
        } else {
            const uint16_t raw = is_signed ? (uint16_t)s16v[k] : u16v[k];
            memcpy(dst + (size_t)c * 2u, &raw, 2);
        }
    }
}

// Fill the entire 4096-byte packed VB covering all 16 formats (vertex-rate & instance-rate).
static inline void nvk_vp_fill_vb(uint8_t vb[NVK_VP_VB_BYTES]) {
    memset(vb, 0xA5, NVK_VP_VB_BYTES); // poison padding bytes to catch stride/offset leaks
    memset(vb, 0, 16);                 // binding 2 dummy RGBA32F (for disabled slots)
    for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
        int comps = 0, bits = 0, is_signed = 0;
        nvn_vk_vattr_scaled_entry(f, NULL, NULL, &comps, &bits, &is_signed);
        const uint32_t attr_off = nvk_vp_packed_offset(f);
        const uint32_t v_base = nvk_vp_bind_off(bits, 0);
        const uint32_t v_st   = nvk_vp_stride(bits, 0);
        const uint32_t i_base = nvk_vp_bind_off(bits, 1);
        const uint32_t i_st   = nvk_vp_stride(bits, 1);
        for (uint32_t v = 0; v < NVK_VP_NVTX; v++)
            nvk_vp_write_elem(vb + v_base + v * v_st + attr_off, comps, bits, is_signed, v, (uint32_t)f);
        for (uint32_t inst = 0; inst < NVK_VP_NINST; inst++)
            nvk_vp_write_elem(vb + i_base + inst * i_st + attr_off, comps, bits, is_signed, inst, (uint32_t)f + 5u);
    }
}

static inline float nvk_vp_hash_vec4(const float v[4]) {
    return v[0] + v[1] * 3.0f + v[2] * 5.0f + v[3] * 7.0f;
}

static inline void nvk_vp_fill_pc(nvk_vp_pc *pc, int idx, int is_inst, const uint8_t vb[NVK_VP_VB_BYTES]) {
    memset(pc, 0, sizeof *pc);
    uint32_t nvn_fmt = 0;
    int comps = 0, bits = 0;
    nvn_vk_vattr_scaled_entry(idx, &nvn_fmt, NULL, &comps, &bits, NULL);
    const uint32_t attr_off = nvk_vp_packed_offset(idx);
    const uint32_t base = nvk_vp_bind_off(bits, is_inst);
    const uint32_t st   = nvk_vp_stride(bits, is_inst);
    const uint32_t count = is_inst ? NVK_VP_NINST : NVK_VP_NVTX;
    pc->fmt_idx  = (uint32_t)idx;
    pc->x_base   = is_inst ? NVK_VP_NVTX : 0u;
    pc->use_inst = is_inst ? 1u : 0u;
    for (uint32_t k = 0; k < count; k++) {
        float exp[4];
        nvn_vattr_cpu_decode(nvn_fmt, vb + base + k * st + attr_off, exp);
        pc->exp_h[k] = nvk_vp_hash_vec4(exp);
    }
}

// Bit-exact verification of all 15 pixels for format row `idx` against nvn_vattr_cpu_decode().
static inline int nvn_vk_vattr_probe_verify_row(int idx, const float *row_rgba32f, const uint8_t vb[NVK_VP_VB_BYTES]) {
    uint32_t nvn_fmt = 0;
    int comps = 0, bits = 0;
    if (!nvn_vk_vattr_scaled_entry(idx, &nvn_fmt, NULL, &comps, &bits, NULL)) return 0;
    const uint32_t attr_off = nvk_vp_packed_offset(idx);
    const uint32_t v_base = nvk_vp_bind_off(bits, 0);
    const uint32_t v_st   = nvk_vp_stride(bits, 0);
    const uint32_t i_base = nvk_vp_bind_off(bits, 1);
    const uint32_t i_st   = nvk_vp_stride(bits, 1);
    float exp[4];
    for (uint32_t v = 0; v < NVK_VP_NVTX; v++) {
        nvn_vattr_cpu_decode(nvn_fmt, vb + v_base + v * v_st + attr_off, exp);
        if (memcmp(row_rgba32f + (size_t)v * 4u, exp, sizeof exp) != 0) return 0;
    }
    for (uint32_t inst = 0; inst < NVK_VP_NINST; inst++) {
        nvn_vattr_cpu_decode(nvn_fmt, vb + i_base + inst * i_st + attr_off, exp);
        if (memcmp(row_rgba32f + (size_t)(NVK_VP_NVTX + inst) * 4u, exp, sizeof exp) != 0) return 0;
    }
    return 1;
}

static inline uint32_t nvk_vp_find_mem(const VkPhysicalDeviceMemoryProperties *mp, uint32_t type_bits,
                                       VkMemoryPropertyFlags want, VkMemoryPropertyFlags *got_flags) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want) {
            if (got_flags) *got_flags = mp->memoryTypes[i].propertyFlags;
            return i;
        }
    }
    return UINT32_MAX;
}

static inline VkPipeline nvk_vp_make_pipe_generic(VkDevice dev, VkPipelineLayout pl, VkRenderPass rp,
                                                  VkShaderModule vs, VkShaderModule fs,
                                                  uint32_t nvb, const VkVertexInputBindingDescription *vb,
                                                  uint32_t nva, const VkVertexInputAttributeDescription *va) {
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"},
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = nvb, .pVertexBindingDescriptions = vb,
        .vertexAttributeDescriptionCount = nva, .pVertexAttributeDescriptions = va,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
    };
    VkViewport vp = {0.0f, 0.0f, (float)NVK_VP_W, (float)NVK_VP_H, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {NVK_VP_W, NVK_VP_H}};
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineColorBlendAttachmentState cba = {
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cbs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba,
    };
    VkGraphicsPipelineCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pColorBlendState = &cbs, .layout = pl, .renderPass = rp,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    // Always VK_NULL_HANDLE: never call vkCreatePipelineCache in probe (preserves C88 pipeline cache invariants).
    if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &pci, NULL, &pipe) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return pipe;
}

static inline VkPipeline nvk_vp_make_packed_pipe(VkDevice dev, VkPipelineLayout pl, VkRenderPass rp,
                                                 VkShaderModule vs_packed, VkShaderModule fs,
                                                 uint32_t feat_mask, int is_inst) {
    const VkVertexInputRate rate = is_inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
    VkVertexInputBindingDescription vb[3] = {
        {.binding = 0, .stride = nvk_vp_stride(8, is_inst),  .inputRate = rate},
        {.binding = 1, .stride = nvk_vp_stride(16, is_inst), .inputRate = rate},
        {.binding = 2, .stride = 0u,                         .inputRate = rate},
    };
    VkVertexInputAttributeDescription va[NVN_VK_VATTR_SCALED_N];
    for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
        if (feat_mask & (1u << (unsigned)f)) {
            VkFormat vkf = VK_FORMAT_UNDEFINED;
            int bits = 0;
            nvn_vk_vattr_scaled_entry(f, NULL, &vkf, NULL, &bits, NULL);
            va[f] = (VkVertexInputAttributeDescription){
                .location = (uint32_t)f,
                .binding  = (bits == 8) ? 0u : 1u,
                .format   = vkf,
                .offset   = nvk_vp_packed_offset(f),
            };
        } else {
            // Disabled slot placeholder: guaranteed valid RGBA32F on zeroed binding 2.
            va[f] = (VkVertexInputAttributeDescription){
                .location = (uint32_t)f,
                .binding  = 2u,
                .format   = VK_FORMAT_R32G32B32A32_SFLOAT,
                .offset   = 0u,
            };
        }
    }
    return nvk_vp_make_pipe_generic(dev, pl, rp, vs_packed, fs, 3, vb, NVN_VK_VATTR_SCALED_N, va);
}

static inline VkPipeline nvk_vp_make_single_pipe(VkDevice dev, VkPipelineLayout pl, VkRenderPass rp,
                                                 VkShaderModule vs_single, VkShaderModule fs,
                                                 VkFormat vkf, uint32_t offset, uint32_t stride, int is_inst) {
    VkVertexInputBindingDescription vb = {
        .binding = 0, .stride = stride,
        .inputRate = is_inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX,
    };
    VkVertexInputAttributeDescription va = {.location = 0, .binding = 0, .format = vkf, .offset = offset};
    return nvk_vp_make_pipe_generic(dev, pl, rp, vs_single, fs, 1, &vb, 1, &va);
}

static inline uint64_t nvk_vp_mono_ns(void) {
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC, &ts) == 0
               ? (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec
               : 0ull;
}

// Crash-loop sentinel keyed by driver fingerprint (zero vendor hardcoding).
// Returns 1 if a sentinel from a prior crashed/hung boot already exists (caller must skip probe),
// 0 otherwise (path_out receives the created sentinel path to unlink on clean completion, or "" if unavailable).
static inline int nvn_vk_vattr_probe_sentinel_enter(VkPhysicalDevice phys, const char *cache_dir,
                                                    char *path_out, size_t path_cap) {
    if (path_out && path_cap) path_out[0] = '\0';
    if (!cache_dir || !*cache_dir || !path_out || path_cap < 128) return 0;
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(phys, &pp);
    char uuid_hex[33];
    for (int i = 0; i < 16; i++)
        snprintf(uuid_hex + i * 2, 3, "%02x", (unsigned)pp.pipelineCacheUUID[i]);
    const int n = snprintf(path_out, path_cap, "%s/vattr-probe-%08x_%08x_%08x_%s.inflight",
                           cache_dir, pp.vendorID, pp.deviceID, pp.driverVersion, uuid_hex);
    if (n <= 0 || (size_t)n >= path_cap) { path_out[0] = '\0'; return 0; }
    int fd = open(path_out, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST) return 1; // prior boot crashed/hung inside probe on this driver
        path_out[0] = '\0';
        return 0;
    }
    const char mark[] = "inflight\n";
    ssize_t wn = write(fd, mark, sizeof mark - 1);
    (void)wn;
    (void)fsync(fd);
    close(fd);
    return 0;
}

static inline void nvn_vk_vattr_probe_sentinel_leave(const char *path) {
    if (path && *path) (void)unlink(path);
}

static inline void nvk_vp_record_copy_to_rb(VkCommandBuffer cb, VkImage img, VkBuffer rb, VkDeviceSize rb_bytes) {
    VkImageMemoryBarrier ib = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
    VkBufferImageCopy region = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {NVK_VP_W, NVK_VP_H, 1},
    };
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &region);
    VkBufferMemoryBarrier bb = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = rb, .offset = 0, .size = rb_bytes,
    };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, NULL, 1, &bb, 0, NULL);
}

// Run the startup GPU behavioral probe on the shared graphics queue during nvn_gpu_open
// (before worker/warm threads start, while DQ is empty; vkQueueSubmit is serialized by submit_mu).
// Returns NVK_VP_OK (0) on normal completion (even if 0 formats pass),
// NVK_VP_TIMEOUT (-2) on fence timeout (in-flight handles transferred to pending_out if non-NULL),
// NVK_VP_DEVICE_LOST (-3) on VK_ERROR_DEVICE_LOST,
// NVK_VP_SKIPPED_CRASH (-4) if a crash sentinel exists in cache_dir,
// NVK_VP_ERR (-1) on other infrastructure/submission errors (pass_mask_out = 0).
static inline int nvn_vk_vattr_probe_run_raw(VkPhysicalDevice phys, VkDevice dev, VkQueue queue, uint32_t qfi,
                                             pthread_mutex_t *submit_mu, const char *cache_dir,
                                             nvn_vk_vattr_probe_pending *pending_out,
                                             uint32_t *feat_mask_out, uint32_t *pass_mask_out, double *ms_out,
                                             float *debug_readback_out) {
    const uint64_t t0 = nvk_vp_mono_ns();
    uint32_t feat_mask = 0, pass_mask = 0;
    if (feat_mask_out) *feat_mask_out = 0;
    if (pass_mask_out) *pass_mask_out = 0;
    if (ms_out) *ms_out = 0.0;
    if (pending_out) memset(pending_out, 0, sizeof *pending_out);

    char sentinel_path[512] = {0};
    if (nvn_vk_vattr_probe_sentinel_enter(phys, cache_dir, sentinel_path, sizeof sentinel_path)) {
        if (ms_out) *ms_out = (double)(nvk_vp_mono_ns() - t0) / 1e6;
        return NVK_VP_SKIPPED_CRASH;
    }

    VkFormatProperties rt_fp;
    vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R32G32B32A32_SFLOAT, &rt_fp);
    if (!(rt_fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
        nvn_vk_vattr_probe_sentinel_leave(sentinel_path);
        if (ms_out) *ms_out = (double)(nvk_vp_mono_ns() - t0) / 1e6;
        return NVK_VP_ERR;
    }

    for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
        VkFormat vkf = VK_FORMAT_UNDEFINED;
        VkFormatProperties fp;
        nvn_vk_vattr_scaled_entry(f, NULL, &vkf, NULL, NULL, NULL);
        vkGetPhysicalDeviceFormatProperties(phys, vkf, &fp);
        if (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)
            feat_mask |= 1u << (unsigned)f;
    }
    if (feat_mask_out) *feat_mask_out = feat_mask;
    if (!feat_mask) {
        nvn_vk_vattr_probe_sentinel_leave(sentinel_path);
        if (ms_out) *ms_out = (double)(nvk_vp_mono_ns() - t0) / 1e6;
        return NVK_VP_OK;
    }

    int ret = NVK_VP_ERR;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);

    nvn_vk_vattr_probe_pending res;
    memset(&res, 0, sizeof res);
    VkMemoryPropertyFlags vb_flags = 0, rb_flags = 0;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const VkDeviceSize vb_bytes = NVK_VP_VB_BYTES;
    const VkDeviceSize rb_bytes = (VkDeviceSize)NVK_VP_W * NVK_VP_H * 4u * sizeof(float);

    // 1. RGBA32F color target image
    {
        VkImageCreateInfo ii = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R32G32B32A32_SFLOAT, .extent = {NVK_VP_W, NVK_VP_H, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        if (vkCreateImage(dev, &ii, NULL, &res.img) != VK_SUCCESS) goto cleanup;
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(dev, res.img, &mr);
        uint32_t mt = nvk_vp_find_mem(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL);
        if (mt == UINT32_MAX) mt = nvk_vp_find_mem(&mp, mr.memoryTypeBits, 0, NULL);
        if (mt == UINT32_MAX) goto cleanup;
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt};
        if (vkAllocateMemory(dev, &ai, NULL, &res.img_mem) != VK_SUCCESS) goto cleanup;
        if (vkBindImageMemory(dev, res.img, res.img_mem, 0) != VK_SUCCESS) goto cleanup;
        VkImageViewCreateInfo vi = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = res.img,
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R32G32B32A32_SFLOAT,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        if (vkCreateImageView(dev, &vi, NULL, &res.img_view) != VK_SUCCESS) goto cleanup;
    }

    // 2. Host-visible VB & readback buffers
    {
        VkBufferCreateInfo bi = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = vb_bytes,
            .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        if (vkCreateBuffer(dev, &bi, NULL, &res.vb) != VK_SUCCESS) goto cleanup;
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(dev, res.vb, &mr);
        uint32_t mt = nvk_vp_find_mem(&mp, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &vb_flags);
        if (mt == UINT32_MAX) mt = nvk_vp_find_mem(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &vb_flags);
        if (mt == UINT32_MAX) goto cleanup;
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt};
        if (vkAllocateMemory(dev, &ai, NULL, &res.vb_mem) != VK_SUCCESS) goto cleanup;
        if (vkBindBufferMemory(dev, res.vb, res.vb_mem, 0) != VK_SUCCESS) goto cleanup;
        if (vkMapMemory(dev, res.vb_mem, 0, vb_bytes, 0, &res.vb_map) != VK_SUCCESS) goto cleanup;

        bi.size = rb_bytes;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(dev, &bi, NULL, &res.rb) != VK_SUCCESS) goto cleanup;
        vkGetBufferMemoryRequirements(dev, res.rb, &mr);
        mt = nvk_vp_find_mem(&mp, mr.memoryTypeBits,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &rb_flags);
        if (mt == UINT32_MAX) mt = nvk_vp_find_mem(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &rb_flags);
        if (mt == UINT32_MAX) goto cleanup;
        ai.allocationSize = mr.size; ai.memoryTypeIndex = mt;
        if (vkAllocateMemory(dev, &ai, NULL, &res.rb_mem) != VK_SUCCESS) goto cleanup;
        if (vkBindBufferMemory(dev, res.rb, res.rb_mem, 0) != VK_SUCCESS) goto cleanup;
        if (vkMapMemory(dev, res.rb_mem, 0, rb_bytes, 0, &res.rb_map) != VK_SUCCESS) goto cleanup;
    }

    nvk_vp_fill_vb((uint8_t *)res.vb_map);
    memset(res.rb_map, 0x7f, (size_t)rb_bytes);
    if (!(vb_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange mr = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = res.vb_mem, .offset = 0, .size = VK_WHOLE_SIZE};
        vkFlushMappedMemoryRanges(dev, 1, &mr);
    }

    // 3. Render pass, framebuffer, shaders, pipeline layout, command pool, fence
    {
        VkAttachmentDescription att = {
            .format = VK_FORMAT_R32G32B32A32_SFLOAT, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
        VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sp = {
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1, .pColorAttachments = &cref,
        };
        VkRenderPassCreateInfo rpi = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = 1, .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sp,
        };
        if (vkCreateRenderPass(dev, &rpi, NULL, &res.rp) != VK_SUCCESS) goto cleanup;

        VkFramebufferCreateInfo fbi = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = res.rp,
            .attachmentCount = 1, .pAttachments = &res.img_view,
            .width = NVK_VP_W, .height = NVK_VP_H, .layers = 1,
        };
        if (vkCreateFramebuffer(dev, &fbi, NULL, &res.fb) != VK_SUCCESS) goto cleanup;

        VkShaderModuleCreateInfo smci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = sizeof nvk_vattr_probe_fs_spv; smci.pCode = nvk_vattr_probe_fs_spv;
        if (vkCreateShaderModule(dev, &smci, NULL, &res.fs) != VK_SUCCESS) goto cleanup;

        VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(nvk_vp_pc)};
        VkPipelineLayoutCreateInfo plci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr,
        };
        if (vkCreatePipelineLayout(dev, &plci, NULL, &res.pl) != VK_SUCCESS) goto cleanup;

        VkCommandPoolCreateInfo cpi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = qfi,
        };
        if (vkCreateCommandPool(dev, &cpi, NULL, &res.cp) != VK_SUCCESS) goto cleanup;
        VkCommandBufferAllocateInfo cbai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = res.cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
        };
        if (vkAllocateCommandBuffers(dev, &cbai, &cb) != VK_SUCCESS) goto cleanup;
        VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(dev, &fci, NULL, &res.fence) != VK_SUCCESS) goto cleanup;
    }

    // 4. Primary packed pass: 2 pipelines total (VERTEX & INSTANCE), 16 locations, VK_NULL_HANDLE cache.
    int packed_ran = 0;
    if (props.limits.maxVertexInputAttributes >= NVN_VK_VATTR_SCALED_N &&
        props.limits.maxVertexInputBindings >= 3u) {
        VkShaderModuleCreateInfo smci = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof nvk_vattr_probe_packed_vs_spv, .pCode = nvk_vattr_probe_packed_vs_spv,
        };
        if (vkCreateShaderModule(dev, &smci, NULL, &res.vs_packed) == VK_SUCCESS) {
            VkPipeline pv = nvk_vp_make_packed_pipe(dev, res.pl, res.rp, res.vs_packed, res.fs, feat_mask, 0);
            if (pv) res.pipes[res.npipes++] = pv;
            VkPipeline pi = pv ? nvk_vp_make_packed_pipe(dev, res.pl, res.rp, res.vs_packed, res.fs, feat_mask, 1) : VK_NULL_HANDLE;
            if (pi) res.pipes[res.npipes++] = pi;
            if (pv && pi) {
                VkCommandBufferBeginInfo bi = {
                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                };
                if (vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) goto cleanup;
                VkClearValue cv = {.color = {.float32 = {-999999.0f, -999999.0f, -999999.0f, -999999.0f}}};
                VkRenderPassBeginInfo rbi = {
                    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = res.rp, .framebuffer = res.fb,
                    .renderArea = {{0, 0}, {NVK_VP_W, NVK_VP_H}}, .clearValueCount = 1, .pClearValues = &cv,
                };
                vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);

                const VkBuffer bufs[3] = {res.vb, res.vb, res.vb};
                const VkDeviceSize v_offs[3] = {NVK_VP_OFF_B8_VTX, NVK_VP_OFF_B16_VTX, 0u};
                const VkDeviceSize i_offs[3] = {NVK_VP_OFF_B8_INST, NVK_VP_OFF_B16_INST, 0u};
                nvk_vp_pc pc;

                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pv);
                vkCmdBindVertexBuffers(cb, 0, 3, bufs, v_offs);
                for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
                    if (!(feat_mask & (1u << (unsigned)f))) continue;
                    nvk_vp_fill_pc(&pc, f, 0, (const uint8_t *)res.vb_map);
                    vkCmdPushConstants(cb, res.pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, &pc);
                    vkCmdDraw(cb, NVK_VP_NVTX, 1, 0, 0);
                }

                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pi);
                vkCmdBindVertexBuffers(cb, 0, 3, bufs, i_offs);
                for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
                    if (!(feat_mask & (1u << (unsigned)f))) continue;
                    nvk_vp_fill_pc(&pc, f, 1, (const uint8_t *)res.vb_map);
                    vkCmdPushConstants(cb, res.pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, &pc);
                    vkCmdDraw(cb, 1, NVK_VP_NINST, 0, 0);
                }

                vkCmdEndRenderPass(cb);
                nvk_vp_record_copy_to_rb(cb, res.img, res.rb, rb_bytes);
                if (vkEndCommandBuffer(cb) != VK_SUCCESS) goto cleanup;

                VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
                if (submit_mu) pthread_mutex_lock(submit_mu);
                const VkResult sr = vkQueueSubmit(queue, 1, &si, res.fence);
                if (submit_mu) pthread_mutex_unlock(submit_mu);
                if (sr != VK_SUCCESS && sr != VK_ERROR_DEVICE_LOST) goto cleanup;
                const VkResult wr = vkWaitForFences(dev, 1, &res.fence, VK_TRUE, 2000000000ull);
                if (wr == VK_TIMEOUT || (wr != VK_SUCCESS && wr != VK_ERROR_DEVICE_LOST)) {
                    // Fence is not signaled: transfer live handles to pending_out for deferred wait+destroy in close.
                    if (pending_out) *pending_out = res;
                    memset(&res, 0, sizeof res);
                    if (pass_mask_out) *pass_mask_out = 0u;
                    if (ms_out) *ms_out = (double)(nvk_vp_mono_ns() - t0) / 1e6;
                    return (sr == VK_ERROR_DEVICE_LOST) ? NVK_VP_DEVICE_LOST :
                           (wr == VK_TIMEOUT) ? NVK_VP_TIMEOUT : NVK_VP_ERR;
                }
                if (sr == VK_ERROR_DEVICE_LOST || wr == VK_ERROR_DEVICE_LOST) {
                    ret = NVK_VP_DEVICE_LOST;
                    goto cleanup;
                }
                if (!(rb_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                    VkMappedMemoryRange mr = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = res.rb_mem, .offset = 0, .size = VK_WHOLE_SIZE};
                    vkInvalidateMappedMemoryRanges(dev, 1, &mr);
                }
                const float *rb_f = (const float *)res.rb_map;
                if (debug_readback_out) memcpy(debug_readback_out, rb_f, (size_t)rb_bytes);
                for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
                    if (!(feat_mask & (1u << (unsigned)f))) continue;
                    if (nvn_vk_vattr_probe_verify_row(f, rb_f + (size_t)f * NVK_VP_W * 4u, (const uint8_t *)res.vb_map))
                        pass_mask |= 1u << (unsigned)f;
                }
                packed_ran = 1;
            }
        }
    }

    // 5. Automatic single-format fallback: runs only if packed pipelines could not be created OR
    //    if any advertised format failed in packed mode (isolates broken formats from healthy ones).
    const uint32_t remain_mask = feat_mask & ~pass_mask;
    if (!packed_ran || remain_mask != 0u) {
        if (packed_ran) {
            if (vkResetFences(dev, 1, &res.fence) != VK_SUCCESS) goto cleanup;
            if (vkResetCommandPool(dev, res.cp, 0) != VK_SUCCESS) goto cleanup;
        }
        VkShaderModuleCreateInfo smci = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof nvk_vattr_probe_single_vs_spv, .pCode = nvk_vattr_probe_single_vs_spv,
        };
        if (vkCreateShaderModule(dev, &smci, NULL, &res.vs_single) != VK_SUCCESS) goto cleanup;

        VkPipeline sp_vtx[NVN_VK_VATTR_SCALED_N] = {0};
        VkPipeline sp_inst[NVN_VK_VATTR_SCALED_N] = {0};
        uint32_t built_mask = 0;
        for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
            if (!(remain_mask & (1u << (unsigned)f))) continue;
            VkFormat vkf = VK_FORMAT_UNDEFINED;
            int bits = 0;
            nvn_vk_vattr_scaled_entry(f, NULL, &vkf, NULL, &bits, NULL);
            const uint32_t aoff = nvk_vp_packed_offset(f);
            sp_vtx[f]  = nvk_vp_make_single_pipe(dev, res.pl, res.rp, res.vs_single, res.fs, vkf, aoff, nvk_vp_stride(bits, 0), 0);
            if (sp_vtx[f]) res.pipes[res.npipes++] = sp_vtx[f];
            sp_inst[f] = sp_vtx[f] ? nvk_vp_make_single_pipe(dev, res.pl, res.rp, res.vs_single, res.fs, vkf, aoff, nvk_vp_stride(bits, 1), 1) : VK_NULL_HANDLE;
            if (sp_inst[f]) res.pipes[res.npipes++] = sp_inst[f];
            if (sp_vtx[f] && sp_inst[f]) built_mask |= 1u << (unsigned)f;
        }
        if (built_mask) {
            memset(res.rb_map, 0x7f, (size_t)rb_bytes);
            VkCommandBufferBeginInfo bi = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            };
            if (vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) goto cleanup;
            VkClearValue cv = {.color = {.float32 = {-999999.0f, -999999.0f, -999999.0f, -999999.0f}}};
            VkRenderPassBeginInfo rbi = {
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = res.rp, .framebuffer = res.fb,
                .renderArea = {{0, 0}, {NVK_VP_W, NVK_VP_H}}, .clearValueCount = 1, .pClearValues = &cv,
            };
            vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            nvk_vp_pc pc;
            for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
                if (!(built_mask & (1u << (unsigned)f))) continue;
                int bits = 0;
                nvn_vk_vattr_scaled_entry(f, NULL, NULL, NULL, &bits, NULL);
                VkDeviceSize v_off = nvk_vp_bind_off(bits, 0);
                VkDeviceSize i_off = nvk_vp_bind_off(bits, 1);
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, sp_vtx[f]);
                vkCmdBindVertexBuffers(cb, 0, 1, &res.vb, &v_off);
                nvk_vp_fill_pc(&pc, f, 0, (const uint8_t *)res.vb_map);
                vkCmdPushConstants(cb, res.pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, &pc);
                vkCmdDraw(cb, NVK_VP_NVTX, 1, 0, 0);

                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, sp_inst[f]);
                vkCmdBindVertexBuffers(cb, 0, 1, &res.vb, &i_off);
                nvk_vp_fill_pc(&pc, f, 1, (const uint8_t *)res.vb_map);
                vkCmdPushConstants(cb, res.pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, &pc);
                vkCmdDraw(cb, 1, NVK_VP_NINST, 0, 0);
            }
            vkCmdEndRenderPass(cb);
            nvk_vp_record_copy_to_rb(cb, res.img, res.rb, rb_bytes);
            if (vkEndCommandBuffer(cb) != VK_SUCCESS) goto cleanup;

            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
            if (submit_mu) pthread_mutex_lock(submit_mu);
            const VkResult sr = vkQueueSubmit(queue, 1, &si, res.fence);
            if (submit_mu) pthread_mutex_unlock(submit_mu);
            if (sr != VK_SUCCESS && sr != VK_ERROR_DEVICE_LOST) goto cleanup;
            const VkResult wr = vkWaitForFences(dev, 1, &res.fence, VK_TRUE, 2000000000ull);
            if (wr == VK_TIMEOUT || (wr != VK_SUCCESS && wr != VK_ERROR_DEVICE_LOST)) {
                if (pending_out) *pending_out = res;
                memset(&res, 0, sizeof res);
                if (pass_mask_out) *pass_mask_out = 0u;
                if (ms_out) *ms_out = (double)(nvk_vp_mono_ns() - t0) / 1e6;
                return (sr == VK_ERROR_DEVICE_LOST) ? NVK_VP_DEVICE_LOST :
                       (wr == VK_TIMEOUT) ? NVK_VP_TIMEOUT : NVK_VP_ERR;
            }
            if (sr == VK_ERROR_DEVICE_LOST || wr == VK_ERROR_DEVICE_LOST) {
                ret = NVK_VP_DEVICE_LOST;
                goto cleanup;
            }
            if (!(rb_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                VkMappedMemoryRange mr = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = res.rb_mem, .offset = 0, .size = VK_WHOLE_SIZE};
                vkInvalidateMappedMemoryRanges(dev, 1, &mr);
            }
            const float *rb_f = (const float *)res.rb_map;
            for (int f = 0; f < NVN_VK_VATTR_SCALED_N; f++) {
                if (!(built_mask & (1u << (unsigned)f))) continue;
                if (debug_readback_out) {
                    memcpy(debug_readback_out + (size_t)f * NVK_VP_W * 4u,
                           rb_f + (size_t)f * NVK_VP_W * 4u,
                           (size_t)NVK_VP_W * 4u * sizeof(float));
                }
                if (nvn_vk_vattr_probe_verify_row(f, rb_f + (size_t)f * NVK_VP_W * 4u, (const uint8_t *)res.vb_map))
                    pass_mask |= 1u << (unsigned)f;
            }
        }
    }
    ret = NVK_VP_OK;

cleanup:
    nvn_vk_vattr_probe_pending_destroy(dev, &res);
    if (ret == NVK_VP_OK) nvn_vk_vattr_probe_sentinel_leave(sentinel_path);
    if (pass_mask_out) *pass_mask_out = (ret == NVK_VP_OK) ? pass_mask : 0u;
    if (ms_out) *ms_out = (double)(nvk_vp_mono_ns() - t0) / 1e6;
    return ret;
}
