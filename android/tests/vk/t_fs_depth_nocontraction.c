// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// Lavapipe + VVL end-to-end test for android/native/direct/spirv_fs_depth_precise.h:
//   Same undecorated DepthReplacing FS (`fma(x, -z, x) + z`, runtime UBO n=50, z=0.5):
//     - Raw (unpatched): Mesa NIR rewrites to `fma(1 - x, z, x)` -> D16=0x9919 -> EQUAL vs 0x3f191919 FAILS.
//     - Patched via s2a_spirv_fs_depth_precise: D16=0x9918 -> EQUAL vs 0x3f191919 PASSES.
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "spirv_fs_depth_precise.h"

#define W 16u
#define H 16u

#define VK_OK(expr) do { \
    VkResult r_ = (expr); \
    if (r_ != VK_SUCCESS) { \
        fprintf(stderr, "FATAL: %s -> %d at line %d\n", #expr, (int)r_, __LINE__); \
        exit(2); \
    } \
} while (0)

static uint8_t *read_file_all(const char *path, size_t *len_out) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { fprintf(stderr, "open %s failed\n", path); exit(2); }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0) { fclose(fp); fprintf(stderr, "empty %s\n", path); exit(2); }
    uint8_t *p = (uint8_t *)malloc((size_t)sz);
    if (!p || fread(p, 1, (size_t)sz, fp) != (size_t)sz) { fprintf(stderr, "read %s failed\n", path); exit(2); }
    fclose(fp);
    *len_out = (size_t)sz;
    return p;
}

static uint32_t find_mem(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want) return i;
    fprintf(stderr, "no mem type bits=0x%x flags=0x%x\n", bits, (unsigned)want);
    exit(2);
}

typedef struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkPhysicalDeviceMemoryProperties mp;
    VkDevice dev;
    VkQueue q;
    VkCommandPool cp;
    VkCommandBuffer cb;
    VkImage d16_img, col_img;
    VkDeviceMemory d16_mem, col_mem;
    VkImageView d16_view, col_view;
    VkBuffer ubo_buf, d16_buf, col_buf;
    VkDeviceMemory ubo_mem, d16_rb_mem, col_rb_mem;
    void *ubo_ptr;
    uint16_t *d16_ptr;
    uint32_t *col_ptr;
    VkRenderPass rp_clear, rp_load;
    VkFramebuffer fb_clear, fb_load;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool dp;
    VkDescriptorSet ds;
    VkPipelineLayout pl_pc, pl_ubo;
    VkPipeline pipe_eq;
} Ctx;

static void make_buf(Ctx *c, VkDeviceSize sz, VkBufferUsageFlags usage,
                     VkBuffer *b, VkDeviceMemory *m, void **mapped) {
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sz,
        .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VK_OK(vkCreateBuffer(c->dev, &bi, NULL, b));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(c->dev, *b, &mr);
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = find_mem(&c->mp, mr.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
    };
    VK_OK(vkAllocateMemory(c->dev, &ai, NULL, m));
    VK_OK(vkBindBufferMemory(c->dev, *b, *m, 0));
    VK_OK(vkMapMemory(c->dev, *m, 0, sz, 0, mapped));
}

static void make_img(Ctx *c, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags asp,
                     VkImage *img, VkDeviceMemory *mem, VkImageView *view) {
    VkImageCreateInfo ii = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt, .extent = {W, H, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_OK(vkCreateImage(c->dev, &ii, NULL, img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(c->dev, *img, &mr);
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = find_mem(&c->mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    VK_OK(vkAllocateMemory(c->dev, &ai, NULL, mem));
    VK_OK(vkBindImageMemory(c->dev, *img, *mem, 0));
    VkImageViewCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt, .subresourceRange = {asp, 0, 1, 0, 1},
    };
    VK_OK(vkCreateImageView(c->dev, &vi, NULL, view));
}

static VkRenderPass make_rp(VkDevice dev, VkAttachmentLoadOp d_load) {
    VkAttachmentDescription atts[2] = {
        {
            .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        },
        {
            .format = VK_FORMAT_D16_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = d_load, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = (d_load == VK_ATTACHMENT_LOAD_OP_LOAD)
                                 ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                 : VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        },
    };
    VkAttachmentReference cr = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference dr = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &cr, .pDepthStencilAttachment = &dr,
    };
    VkRenderPassCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 2, .pAttachments = atts, .subpassCount = 1, .pSubpasses = &sp,
    };
    VkRenderPass rp;
    VK_OK(vkCreateRenderPass(dev, &ci, NULL, &rp));
    return rp;
}

static VkPipeline make_pipe(VkDevice dev, VkPipelineLayout pl, VkRenderPass rp,
                            VkShaderModule vs, VkShaderModule fs,
                            VkBool32 depth_write, VkCompareOp cmp) {
    VkPipelineShaderStageCreateInfo st[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"},
    };
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkViewport vp = {0, 0, (float)W, (float)H, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {W, H}};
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
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_TRUE, .depthWriteEnable = depth_write, .depthCompareOp = cmp,
    };
    VkPipelineColorBlendAttachmentState cba = {
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba,
    };
    VkGraphicsPipelineCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &cb, .layout = pl, .renderPass = rp,
    };
    VkPipeline p;
    VK_OK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &pci, NULL, &p));
    return p;
}

static void run_arm(Ctx *c, VkPipeline fs_pipe, uint32_t ref_bits, uint16_t *d16_out, uint32_t *eq_col_out) {
    struct { uint32_t n; float z; uint32_t pad[2]; } ubo = {50u, 0.5f, {0, 0}};
    memcpy(c->ubo_ptr, &ubo, sizeof ubo);

    VkClearValue cv[2] = {{{.float32 = {0, 0, 0, 0}}}, {.depthStencil = {0.0f, 0}}};
    VkRenderPassBeginInfo rbi1 = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = c->rp_clear, .framebuffer = c->fb_clear,
        .renderArea = {{0, 0}, {W, H}}, .clearValueCount = 2, .pClearValues = cv,
    };
    VkRenderPassBeginInfo rbi2 = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = c->rp_load, .framebuffer = c->fb_load,
        .renderArea = {{0, 0}, {W, H}}, .clearValueCount = 2, .pClearValues = cv,
    };

    VK_OK(vkResetCommandBuffer(c->cb, 0));
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_OK(vkBeginCommandBuffer(c->cb, &bi));

    vkCmdBeginRenderPass(c->cb, &rbi1, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, fs_pipe);
    vkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pl_ubo, 0, 1, &c->ds, 0, NULL);
    vkCmdPushConstants(c->cb, c->pl_ubo, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(uint32_t), &ref_bits);
    vkCmdDraw(c->cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(c->cb);

    VkImageMemoryBarrier d_bar = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = c->d16_img, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                         0, 0, NULL, 0, NULL, 1, &d_bar);

    vkCmdBeginRenderPass(c->cb, &rbi2, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pipe_eq);
    vkCmdPushConstants(c->cb, c->pl_pc, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(uint32_t), &ref_bits);
    vkCmdDraw(c->cb, 3, 1, 0, 0);
    vkCmdEndRenderPass(c->cb);

    VkImageMemoryBarrier rb_bars[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = c->d16_img, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1},
        },
        {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = c->col_img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        },
    };
    vkCmdPipelineBarrier(c->cb,
                         VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, rb_bars);

    VkBufferImageCopy dc = {.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
    VkBufferImageCopy cc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, H, 1}};
    vkCmdCopyImageToBuffer(c->cb, c->d16_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->d16_buf, 1, &dc);
    vkCmdCopyImageToBuffer(c->cb, c->col_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->col_buf, 1, &cc);

    VK_OK(vkEndCommandBuffer(c->cb));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c->cb};
    VK_OK(vkQueueSubmit(c->q, 1, &si, VK_NULL_HANDLE));
    VK_OK(vkQueueWaitIdle(c->q));

    *d16_out = c->d16_ptr[(H / 2) * W + (W / 2)];
    *eq_col_out = c->col_ptr[(H / 2) * W + (W / 2)];
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "Usage: %s <vs.spv> <fs_eq.spv> <fs_raw.spv>\n", argv[0]);
        return 2;
    }
    size_t vs_len = 0, eq_len = 0, raw_len = 0;
    uint8_t *vs_spv = read_file_all(argv[1], &vs_len);
    uint8_t *eq_spv = read_file_all(argv[2], &eq_len);
    uint8_t *raw_spv = read_file_all(argv[3], &raw_len);

    uint32_t *patched_spv = NULL;
    size_t patched_len = 0;
    char err[256] = {0};
    int added = s2a_spirv_fs_depth_precise((const uint32_t *)raw_spv, raw_len, &patched_spv, &patched_len, err, sizeof err);
    if (added <= 0 || !patched_spv) {
        fprintf(stderr, "RESULT: FAIL (patch returned %d, err=%s)\n", added, err);
        return 1;
    }

    Ctx c = {0};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "t_fs_depth_nc", .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VK_OK(vkCreateInstance(&ici, NULL, &c.inst));

    uint32_t ndev = 1;
    VK_OK(vkEnumeratePhysicalDevices(c.inst, &ndev, &c.phys));
    vkGetPhysicalDeviceMemoryProperties(c.phys, &c.mp);

    uint32_t nqf = 16;
    VkQueueFamilyProperties qfp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(c.phys, &nqf, qfp);
    uint32_t qfi = 0;
    for (uint32_t i = 0; i < nqf; i++) if (qfp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfi = i; break; }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qfi, .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
    VK_OK(vkCreateDevice(c.phys, &dci, NULL, &c.dev));
    vkGetDeviceQueue(c.dev, qfi, 0, &c.q);

    VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfi};
    VK_OK(vkCreateCommandPool(c.dev, &cpi, NULL, &c.cp));
    VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = c.cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VK_OK(vkAllocateCommandBuffers(c.dev, &cbai, &c.cb));

    make_img(&c, VK_FORMAT_D16_UNORM, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, &c.d16_img, &c.d16_mem, &c.d16_view);
    make_img(&c, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &c.col_img, &c.col_mem, &c.col_view);
    void *p = NULL;
    make_buf(&c, 16, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &c.ubo_buf, &c.ubo_mem, &c.ubo_ptr);
    make_buf(&c, W * H * sizeof(uint16_t), VK_BUFFER_USAGE_TRANSFER_DST_BIT, &c.d16_buf, &c.d16_rb_mem, &p); c.d16_ptr = (uint16_t *)p;
    make_buf(&c, W * H * sizeof(uint32_t), VK_BUFFER_USAGE_TRANSFER_DST_BIT, &c.col_buf, &c.col_rb_mem, &p); c.col_ptr = (uint32_t *)p;

    c.rp_clear = make_rp(c.dev, VK_ATTACHMENT_LOAD_OP_CLEAR);
    c.rp_load  = make_rp(c.dev, VK_ATTACHMENT_LOAD_OP_LOAD);
    VkImageView views[2] = {c.col_view, c.d16_view};
    VkFramebufferCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = c.rp_clear, .attachmentCount = 2, .pAttachments = views, .width = W, .height = H, .layers = 1};
    VK_OK(vkCreateFramebuffer(c.dev, &fbi, NULL, &c.fb_clear));
    fbi.renderPass = c.rp_load;
    VK_OK(vkCreateFramebuffer(c.dev, &fbi, NULL, &c.fb_load));

    VkDescriptorSetLayoutBinding dslb = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
    VkDescriptorSetLayoutCreateInfo dslci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &dslb};
    VK_OK(vkCreateDescriptorSetLayout(c.dev, &dslci, NULL, &c.dsl));
    VkDescriptorPoolSize dps = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1};
    VkDescriptorPoolCreateInfo dpci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &dps};
    VK_OK(vkCreateDescriptorPool(c.dev, &dpci, NULL, &c.dp));
    VkDescriptorSetAllocateInfo dsai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = c.dp, .descriptorSetCount = 1, .pSetLayouts = &c.dsl};
    VK_OK(vkAllocateDescriptorSets(c.dev, &dsai, &c.ds));
    VkDescriptorBufferInfo dbi = {c.ubo_buf, 0, 16};
    VkWriteDescriptorSet wds = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = c.ds, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &dbi};
    vkUpdateDescriptorSets(c.dev, 1, &wds, 0, NULL);

    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
    VK_OK(vkCreatePipelineLayout(c.dev, &plci, NULL, &c.pl_pc));
    plci.setLayoutCount = 1; plci.pSetLayouts = &c.dsl;
    VK_OK(vkCreatePipelineLayout(c.dev, &plci, NULL, &c.pl_ubo));

    VkShaderModuleCreateInfo smci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    VkShaderModule m_vs, m_eq, m_raw, m_pat;
    smci.codeSize = vs_len;      smci.pCode = (const uint32_t *)vs_spv;   VK_OK(vkCreateShaderModule(c.dev, &smci, NULL, &m_vs));
    smci.codeSize = eq_len;      smci.pCode = (const uint32_t *)eq_spv;   VK_OK(vkCreateShaderModule(c.dev, &smci, NULL, &m_eq));
    smci.codeSize = raw_len;     smci.pCode = (const uint32_t *)raw_spv;  VK_OK(vkCreateShaderModule(c.dev, &smci, NULL, &m_raw));
    smci.codeSize = patched_len; smci.pCode = patched_spv;                VK_OK(vkCreateShaderModule(c.dev, &smci, NULL, &m_pat));

    c.pipe_eq = make_pipe(c.dev, c.pl_pc, c.rp_load, m_vs, m_eq, VK_FALSE, VK_COMPARE_OP_EQUAL);
    VkPipeline p_raw = make_pipe(c.dev, c.pl_ubo, c.rp_clear, m_vs, m_raw, VK_TRUE, VK_COMPARE_OP_ALWAYS);
    VkPipeline p_pat = make_pipe(c.dev, c.pl_ubo, c.rp_clear, m_vs, m_pat, VK_TRUE, VK_COMPARE_OP_ALWAYS);

    uint16_t d16_raw = 0, d16_pat = 0;
    uint32_t col_raw = 0, col_pat = 0;
    const uint32_t water_ref = 0x3f191919u;
    run_arm(&c, p_raw, water_ref, &d16_raw, &col_raw);
    run_arm(&c, p_pat, water_ref, &d16_pat, &col_pat);

    const int raw_shifted = (d16_raw == 0x9919u && col_raw != 0xff00ff00u);
    printf("raw     (unpatched): D16=0x%04x EQUAL=%s (0x%08x) nir_rewrite_observed=%d\n",
           d16_raw, col_raw == 0xff00ff00u ? "PASS" : "FAIL", col_raw, raw_shifted);
    printf("patched (added=%2d) : D16=0x%04x EQUAL=%s (0x%08x)\n",
           added, d16_pat, col_pat == 0xff00ff00u ? "PASS" : "FAIL", col_pat);

    // Patched module must ALWAYS land on 0x9918 / EQUAL_PASS regardless of driver version.
    // Raw unpatched module is expected to fail (0x9919) on Mesa NIR versions with the
    // fadd(ffma(a,-b,a),b) algebraic rewrite; if a future driver version doesn't rewrite raw,
    // spirv-dis decoration assertions + unit mutation guard still enforce NoContraction coverage.
    int ok = (d16_pat == 0x9918u && col_pat == 0xff00ff00u &&
              (raw_shifted || (d16_raw == 0x9918u && col_raw == 0xff00ff00u)));

    vkDestroyPipeline(c.dev, p_raw, NULL);
    vkDestroyPipeline(c.dev, p_pat, NULL);
    vkDestroyPipeline(c.dev, c.pipe_eq, NULL);
    vkDestroyShaderModule(c.dev, m_vs, NULL);
    vkDestroyShaderModule(c.dev, m_eq, NULL);
    vkDestroyShaderModule(c.dev, m_raw, NULL);
    vkDestroyShaderModule(c.dev, m_pat, NULL);
    vkDestroyPipelineLayout(c.dev, c.pl_pc, NULL);
    vkDestroyPipelineLayout(c.dev, c.pl_ubo, NULL);
    vkDestroyDescriptorPool(c.dev, c.dp, NULL);
    vkDestroyDescriptorSetLayout(c.dev, c.dsl, NULL);
    vkDestroyFramebuffer(c.dev, c.fb_clear, NULL);
    vkDestroyFramebuffer(c.dev, c.fb_load, NULL);
    vkDestroyRenderPass(c.dev, c.rp_clear, NULL);
    vkDestroyRenderPass(c.dev, c.rp_load, NULL);
    vkDestroyBuffer(c.dev, c.ubo_buf, NULL); vkFreeMemory(c.dev, c.ubo_mem, NULL);
    vkDestroyBuffer(c.dev, c.d16_buf, NULL); vkFreeMemory(c.dev, c.d16_rb_mem, NULL);
    vkDestroyBuffer(c.dev, c.col_buf, NULL); vkFreeMemory(c.dev, c.col_rb_mem, NULL);
    vkDestroyImageView(c.dev, c.d16_view, NULL); vkDestroyImage(c.dev, c.d16_img, NULL); vkFreeMemory(c.dev, c.d16_mem, NULL);
    vkDestroyImageView(c.dev, c.col_view, NULL); vkDestroyImage(c.dev, c.col_img, NULL); vkFreeMemory(c.dev, c.col_mem, NULL);
    vkDestroyCommandPool(c.dev, c.cp, NULL);
    vkDestroyDevice(c.dev, NULL);
    vkDestroyInstance(c.inst, NULL);
    free(vs_spv); free(eq_spv); free(raw_spv); free(patched_spv);

    if (!ok) {
        printf("RESULT: FAIL\n");
        return 1;
    }
    printf("RESULT: PASS\n");
    return 0;
}
