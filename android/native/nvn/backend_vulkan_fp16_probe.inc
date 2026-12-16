// SPDX-License-Identifier: Apache-2.0
// 三维半浮点存储的上溢自测（#2404）：首次要用时派发一次计算，把 ±70000 写进 1×1×1 的 RGBA16F 三维图再读回。
//   Vulkan 允许有限上溢出无穷或最大有限值，两种实现都合规；游戏的目标硬件（NVIDIA）出最大有限值。
//   读数（RTX 4090 / Adreno 830 / Intel UHD）：±65504 → 不用改写着色器；Mali-G925：±Inf → 要改写（half_store_compute_pipeline）。
//   每条带这类写的计算管线，改写要在派发线程上再建一条变体，本来就对的设备不该付这笔。
//   自测跑不起来（资源建不出、提交失败）按「要改写」：画面对优先。
// 着色器：layout(binding=0, rgba16f) writeonly image3D img; push_constant vec4 v; main(){ imageStore(img, ivec3(0), v); }
static const uint32_t k_half_probe_spv[] = {
    0x07230203,0x00010300,0x000d000a,0x0000001a,0x00000000,0x00020011,0x00000001,0x0006000b,
    0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
    0x0005000f,0x00000005,0x00000004,0x6e69616d,0x00000000,0x00060010,0x00000004,0x00000011,
    0x00000001,0x00000001,0x00000001,0x00040047,0x00000009,0x00000022,0x00000000,0x00040047,
    0x00000009,0x00000021,0x00000000,0x00030047,0x00000009,0x00000019,0x00050048,0x00000010,
    0x00000000,0x00000023,0x00000000,0x00030047,0x00000010,0x00000002,0x00040047,0x00000019,
    0x0000000b,0x00000019,0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,
    0x00000006,0x00000020,0x00090019,0x00000007,0x00000006,0x00000002,0x00000000,0x00000000,
    0x00000000,0x00000002,0x00000002,0x00040020,0x00000008,0x00000000,0x00000007,0x0004003b,
    0x00000008,0x00000009,0x00000000,0x00040015,0x0000000b,0x00000020,0x00000001,0x00040017,
    0x0000000c,0x0000000b,0x00000003,0x0004002b,0x0000000b,0x0000000d,0x00000000,0x0006002c,
    0x0000000c,0x0000000e,0x0000000d,0x0000000d,0x0000000d,0x00040017,0x0000000f,0x00000006,
    0x00000004,0x0003001e,0x00000010,0x0000000f,0x00040020,0x00000011,0x00000009,0x00000010,
    0x0004003b,0x00000011,0x00000012,0x00000009,0x00040020,0x00000013,0x00000009,0x0000000f,
    0x00040015,0x00000016,0x00000020,0x00000000,0x00040017,0x00000017,0x00000016,0x00000003,
    0x0004002b,0x00000016,0x00000018,0x00000001,0x0006002c,0x00000017,0x00000019,0x00000018,
    0x00000018,0x00000018,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,0x000200f8,
    0x00000005,0x0004003d,0x00000007,0x0000000a,0x00000009,0x00050041,0x00000013,0x00000014,
    0x00000012,0x0000000d,0x0004003d,0x0000000f,0x00000015,0x00000014,0x00040063,0x0000000a,
    0x0000000e,0x00000015,0x000100fd,0x00010038,
};
// 1 = 有限上溢写成无穷（要改写）；0 = 写成最大有限值；-1 = 自测没跑成
static int half_store_overflow_probe(void) {
    struct s2a_vk_device *d = g.dev;
    int result = -1;
    VkImage image = VK_NULL_HANDLE; VkDeviceMemory image_mem = VK_NULL_HANDLE, buf_mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE; VkDescriptorSetLayout dsl = VK_NULL_HANDLE; VkPipelineLayout layout = VK_NULL_HANDLE;
    VkShaderModule module = VK_NULL_HANDLE; VkPipeline pipe = VK_NULL_HANDLE; VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkCommandPool cpool = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE; void *mapped = NULL;
    const VkFormat format = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g.phys, format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) return -1;
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_3D, .format = format, .extent = {1, 1, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 8, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vkCreateImage(g.d, &ii, NULL, &image) != VK_SUCCESS || vkCreateBuffer(g.d, &bi, NULL, &buf) != VK_SUCCESS) goto out;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g.d, image, &mr);
    VkMemoryAllocateInfo ma = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = s2a_vk_memory_type(d, mr.memoryTypeBits, 0, NULL)};
    if (ma.memoryTypeIndex == UINT32_MAX || ma_alloc(g.d, &ma, &image_mem, NVK_MA_OTHER) != VK_SUCCESS ||
        vkBindImageMemory(g.d, image, image_mem, 0) != VK_SUCCESS) goto out;
    vkGetBufferMemoryRequirements(g.d, buf, &mr);
    ma.allocationSize = mr.size;
    ma.memoryTypeIndex = s2a_vk_memory_type(d, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, NULL);
    if (ma.memoryTypeIndex == UINT32_MAX || ma_alloc(g.d, &ma, &buf_mem, NVK_MA_OTHER) != VK_SUCCESS ||
        vkBindBufferMemory(g.d, buf, buf_mem, 0) != VK_SUCCESS || vkMapMemory(g.d, buf_mem, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) goto out;
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_3D, .format = format, .subresourceRange = range};
    const VkDescriptorSetLayoutBinding lb = {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &lb};
    const VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    VkShaderModuleCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof k_half_probe_spv, .pCode = k_half_probe_spv};
    if (vkCreateImageView(g.d, &vi, NULL, &view) != VK_SUCCESS || vkCreateDescriptorSetLayout(g.d, &li, NULL, &dsl) != VK_SUCCESS ||
        vkCreatePipelineLayout(g.d, &pl, NULL, &layout) != VK_SUCCESS || vkCreateShaderModule(g.d, &si, NULL, &module) != VK_SUCCESS) goto out;
    VkComputePipelineCreateInfo cp = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"}};
    const VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1};
    VkDescriptorPoolCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps};
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (plc_create_aux_compute(&cp, &pipe) != VK_SUCCESS || vkCreateDescriptorPool(g.d, &di, NULL, &dpool) != VK_SUCCESS) goto out;
    VkDescriptorSetAllocateInfo da = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
    if (vkAllocateDescriptorSets(g.d, &da, &set) != VK_SUCCESS) goto out;
    const VkDescriptorImageInfo ci = {VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &ci};
    vkUpdateDescriptorSets(g.d, 1, &wr, 0, NULL);
    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = d->queue_family};
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (vkCreateCommandPool(g.d, &pci, NULL, &cpool) != VK_SUCCESS || vkCreateFence(g.d, &fci, NULL, &fence) != VK_SUCCESS) goto out;
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vkAllocateCommandBuffers(g.d, &ai, &cb) != VK_SUCCESS || vkBeginCommandBuffer(cb, &begin) != VK_SUCCESS) goto out;
    VkImageMemoryBarrier to_general = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image, .subresourceRange = range};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &to_general);
    const float value[4] = {70000.f, -70000.f, 1.f, 3.4e38f};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof value, value);
    vkCmdDispatch(cb, 1, 1, 1);
    VkMemoryBarrier written = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &written, 0, NULL, 0, NULL);
    const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {1, 1, 1}};
    vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &copy);
    VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
    if (vkEndCommandBuffer(cb) != VK_SUCCESS) goto out;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    pthread_mutex_lock(&g_submit_mu);
    VkResult r = vkQueueSubmit(g.queue, 1, &submit, fence);
    pthread_mutex_unlock(&g_submit_mu);
    if (r != VK_SUCCESS) goto out;
    if (vkWaitForFences(g.d, 1, &fence, VK_TRUE, 1000000000ull) != VK_SUCCESS) return -1;   // 还在跑：资源不能拆，留给设备销毁
    uint16_t half[4];
    memcpy(half, mapped, sizeof half);
    if (half[2] != 0x3c00u) goto out;   // 对照分量都不对：读数不可信，按没跑成
    result = !(half[0] == 0x7bffu && half[1] == 0xfbffu && half[3] == 0x7bffu);
    char line[160];
    snprintf(line, sizeof line, "三维半浮点存储上溢自测：%04x %04x %04x → %s", half[0], half[1], half[3], result ? "改写着色器钳到有限端点" : "设备本来就钳，不改写");
    nvn_plat_log(NVN_PLAT_LOG_INFO, "gpu", line);
out:
    if (fence) vkDestroyFence(g.d, fence, NULL);
    if (cpool) vkDestroyCommandPool(g.d, cpool, NULL);
    if (dpool) vkDestroyDescriptorPool(g.d, dpool, NULL);
    if (pipe) vkDestroyPipeline(g.d, pipe, NULL);
    if (module) vkDestroyShaderModule(g.d, module, NULL);
    if (layout) vkDestroyPipelineLayout(g.d, layout, NULL);
    if (dsl) vkDestroyDescriptorSetLayout(g.d, dsl, NULL);
    if (view) vkDestroyImageView(g.d, view, NULL);
    if (image) vkDestroyImage(g.d, image, NULL);
    if (buf) vkDestroyBuffer(g.d, buf, NULL);
    if (image_mem) vkFreeMemory(g.d, image_mem, NULL);
    if (buf_mem) vkFreeMemory(g.d, buf_mem, NULL);
    return result;
}
