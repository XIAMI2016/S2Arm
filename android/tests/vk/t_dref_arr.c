// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 显式 LOD 的 2D 阵列深度比较改写（android/native/nvn/nvn_vk_dref_arr.h）的等价对拍：真设备上原指令与改写后逐样本比。
//   t_dref_arr <原 .spv>   （standalone/dref-arr.sh 编 shaders/dref_arr.comp 后调用，lavapipe + validation）
// 图：D32_SFLOAT 2D 阵列 13×7×3 层，确定性伪随机深度（含与参考值恰好相等的格子）。
// 样本：4096 个（u, v ∈ [-0.3, 1.3]，层 0..2 含小数，参考值一半取格子里的原值、一半随机）。
// 采样器：比较函数 8 种 × 寻址 4 种（夹边 / 重复 / 镜像 / 夹边框白），magFilter = minFilter = LINEAR。
//   判据：改写与原指令逐样本差 ≤ 2 × 2^-subTexelPrecisionBits（双线性权重的硬件量化）+ 1e-6。
// 反证（文档里说明不等价的那一档）：magFilter = minFilter = NEAREST 时，同一批样本改写与原指令必须有差（证明对拍能看见差别）。
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn_vk_dref_arr.h"

#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("FAIL %s = %d (line %d)\n", #x, (int)r_, __LINE__); exit(2); } } while (0)
enum { W = 13, H = 7, L = 3, N = 4096 };
static VkDevice d; static VkPhysicalDevice pd; static VkQueue q; static uint32_t qf; static VkCommandPool cp;
static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    printf("FAIL no memory type\n"); exit(2);
}
typedef struct { VkBuffer b; VkDeviceMemory m; void *p; } buf_t;
static buf_t buf(VkDeviceSize n, VkBufferUsageFlags u) {
    buf_t r; VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = u };
    CK(vkCreateBuffer(d, &bi, NULL, &r.b)); VkMemoryRequirements mr; vkGetBufferMemoryRequirements(d, r.b, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    CK(vkAllocateMemory(d, &ai, NULL, &r.m)); CK(vkBindBufferMemory(d, r.b, r.m, 0)); CK(vkMapMemory(d, r.m, 0, VK_WHOLE_SIZE, 0, &r.p));
    return r;
}
static VkCommandBuffer cmd_begin(void) {
    VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer c; CK(vkAllocateCommandBuffers(d, &ai, &c));
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    CK(vkBeginCommandBuffer(c, &bi)); return c;
}
static void cmd_end(VkCommandBuffer c) {
    CK(vkEndCommandBuffer(c)); VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c };
    CK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE)); CK(vkQueueWaitIdle(q)); vkFreeCommandBuffers(d, cp, 1, &c);
}
static uint32_t rng = 0x2468ace1u;
static float frand(void) { rng = rng * 1664525u + 1013904223u; return (float)(rng >> 8) / 16777216.0f; }
static uint32_t *load(const char *path, size_t *nw) {
    FILE *f = fopen(path, "rb"); if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint32_t *w = malloc(n); if (fread(w, 1, n, f) != (size_t)n) exit(2); fclose(f); *nw = (size_t)n / 4; return w;
}
static VkPipeline make_pipe(const uint32_t *code, size_t nw, VkPipelineLayout pl) {
    VkShaderModuleCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nw * 4, .pCode = code };
    VkShaderModule m; CK(vkCreateShaderModule(d, &si, NULL, &m));
    VkComputePipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main" }, .layout = pl };
    VkPipeline p; CK(vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, NULL, &p)); vkDestroyShaderModule(d, m, NULL); return p;
}
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);   // 驱动在进程退出时 abort（销毁过的互斥量），缓冲里的读数会丢
    if (argc != 2) return 64;
    size_t nw; uint32_t *orig = load(argv[1], &nw);
    uint32_t rnw = 0, cnt = 0; uint32_t *rew = nvn_vk_dref_arr(orig, (uint32_t)nw, &rnw, &cnt);
    if (!rew || cnt != 1) { printf("FAIL 改写处数 %u（期望 1）\n", cnt); return 1; }
    // gather 的坐标必须正好 3 分量（u, v, layer）：Adreno 830 对 vec4 坐标（.w 是参考值）的数组 DrefGather 取错纹素
    // （CPU 参照 2714/4096 超差、最大 1.0），SPIR-V 虽允许尾部多余分量。这一条不依赖跑测的 GPU 是否有同样毛病。
    {
        uint32_t ngather = 0, bad3 = 0;
        for (uint32_t p = 5; p < rnw; p += rew[p] >> 16) {
            if ((rew[p] & 65535) != 97) continue;
            ngather++;
            const uint32_t c = rew[p + 4]; uint32_t ty = 0, comps = 0;
            for (uint32_t q = 5; q < rnw && !ty; q += rew[q] >> 16) if ((rew[q] >> 16) >= 3 && (rew[q] & 65535) != 23 && rew[q + 2] == c) ty = rew[q + 1];
            for (uint32_t q = 5; q < rnw && ty && !comps; q += rew[q] >> 16) if ((rew[q] & 65535) == 23 && rew[q + 1] == ty) comps = rew[q + 3];
            if (comps != 3) { bad3++; printf("FAIL OpImageDrefGather 的坐标 %u 分量（期望 3：u, v, layer）\n", comps); }
        }
        if (ngather != 1 || bad3) { printf("FAIL 改写后 OpImageDrefGather %u 处、坐标不是 3 分量 %u 处\n", ngather, bad3); return 1; }
    }
    uint32_t sb[4]; const uint32_t nsb = nvn_vk_dref_arr_vars(orig, (uint32_t)nw, sb, 4);
    if (nsb != 1 || sb[0] != 0) { printf("FAIL 改写处采样的变量 %u 个（期望 1 个 set 0 / binding 0）\n", nsb); return 1; }
    VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai };
    VkInstance inst; CK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t np = 1; VkResult er = vkEnumeratePhysicalDevices(inst, &np, &pd); if ((er && er != VK_INCOMPLETE) || !np) { printf("FAIL no device\n"); return 2; }
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
    { VkFormatProperties fp; vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_D32_SFLOAT, &fp);
      printf("D32_SFLOAT optimal：FILTER_LINEAR=%d（没有这一位，LINEAR 采样结果由驱动自定，不能当参照）\n",
             !!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)); }
    uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL); VkQueueFamilyProperties qp[16]; if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp); for (qf = 0; qf < nq && !(qp[qf].queueFlags & VK_QUEUE_COMPUTE_BIT); qf++) {}
    float pri = 1.f; VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qf, .queueCount = 1, .pQueuePriorities = &pri };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
    CK(vkCreateDevice(pd, &dci, NULL, &d)); vkGetDeviceQueue(d, qf, 0, &q);
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = qf };
    CK(vkCreateCommandPool(d, &pci, NULL, &cp));
    // 深度图
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_D32_SFLOAT,
        .extent = {W, H, 1}, .mipLevels = 1, .arrayLayers = L, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT };
    VkImage img; CK(vkCreateImage(d, &ii, NULL, &img)); VkMemoryRequirements mr; vkGetImageMemoryRequirements(d, img, &mr);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mem_type(mr.memoryTypeBits, 0) };
    VkDeviceMemory im; CK(vkAllocateMemory(d, &mai, NULL, &im)); CK(vkBindImageMemory(d, img, im, 0));
    static float depth[L][H][W];
    for (int l = 0; l < L; l++) for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) depth[l][y][x] = frand();
    buf_t st = buf(sizeof depth, VK_BUFFER_USAGE_TRANSFER_SRC_BIT); memcpy(st.p, depth, sizeof depth);
    VkCommandBuffer c = cmd_begin();
    VkImageMemoryBarrier b1 = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, L} };
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
    VkBufferImageCopy bic = { .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, L}, .imageExtent = {W, H, 1} };
    vkCmdCopyBufferToImage(c, st.b, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    VkImageMemoryBarrier b2 = b1; b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b2);
    cmd_end(c);
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
        .format = VK_FORMAT_D32_SFLOAT, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, L} };
    VkImageView view; CK(vkCreateImageView(d, &vi, NULL, &view));
    // 样本
    buf_t in = buf(sizeof(float) * 4 * N, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT), out = buf(sizeof(float) * N, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    float *qv = in.p;
    for (int i = 0; i < N; i++) {
        const float u = -0.3f + 1.6f * frand(), v = -0.3f + 1.6f * frand(), layer = frand() * 2.6f;
        const int tx = (int)(frand() * W) % W, ty = (int)(frand() * H) % H, tl = (int)(layer + 0.5f) % L;
        qv[4 * i] = u; qv[4 * i + 1] = v; qv[4 * i + 2] = layer; qv[4 * i + 3] = (i & 1) ? depth[tl][ty][tx] : frand();
    }
    VkDescriptorSetLayoutBinding lb[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL} };
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = lb };
    VkDescriptorSetLayout dsl; CK(vkCreateDescriptorSetLayout(d, &lci, NULL, &dsl));
    VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl };
    VkPipelineLayout pl; CK(vkCreatePipelineLayout(d, &pli, NULL, &pl));
    VkPipeline p_orig = make_pipe(orig, nw, pl), p_rew = make_pipe(rew, rnw, pl);
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}};
    VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = ps };
    VkDescriptorPool dp; CK(vkCreateDescriptorPool(d, &dpi, NULL, &dp));
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    VkDescriptorSet ds; CK(vkAllocateDescriptorSets(d, &dai, &ds));
    static float r_orig[N], r_rew[N];
    const VkCompareOp cmps[8] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL,
                                 VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS};
    const VkSamplerAddressMode addr[4] = {VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                          VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
    const double tol = 2.0 / (double)(1u << props.limits.subTexelPrecisionBits) + 1e-6;
    int lin_bad = 0, lin_cases = 0, near_diff_cases = 0, cpu_bad = 0; double lin_worst = 0;
    for (int filt = 0; filt < 2; filt++) for (int ci = 0; ci < 8; ci++) for (int ai2 = 0; ai2 < 4; ai2++) {
        const VkFilter fl = filt ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = fl, .minFilter = fl,
            .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU = addr[ai2], .addressModeV = addr[ai2], .addressModeW = addr[ai2],
            .compareEnable = VK_TRUE, .compareOp = cmps[ci], .maxLod = 0.f, .borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE };
        VkSampler smp; CK(vkCreateSampler(d, &sci, NULL, &smp));
        VkDescriptorImageInfo dii = { smp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkDescriptorBufferInfo dbi[2] = {{in.b, 0, VK_WHOLE_SIZE}, {out.b, 0, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet wr[3] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &dii },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[0] },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[1] } };
        vkUpdateDescriptorSets(d, 3, wr, 0, NULL);
        for (int pass = 0; pass < 2; pass++) {
            c = cmd_begin();
            vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, pass ? p_rew : p_orig);
            vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
            vkCmdDispatch(c, N / 64, 1, 1);
            VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
            vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            cmd_end(c);
            memcpy(pass ? r_rew : r_orig, out.p, sizeof r_orig);
        }
        double worst = 0; int bad = 0;
        for (int i = 0; i < N; i++) { const double e = fabs((double)r_orig[i] - (double)r_rew[i]); if (e > worst) worst = e; if (e > tol) bad++; }
        if (!filt && ci == 1 && ai2 == 0) { int frac_o = 0, frac_r = 0;
            for (int i = 0; i < N; i++) { frac_o += r_orig[i] > 1e-6f && r_orig[i] < 1.f - 1e-6f; frac_r += r_rew[i] > 1e-6f && r_rew[i] < 1.f - 1e-6f; }
            printf("LINEAR LESS 夹边：原指令 %d/%d 个样本落在 (0,1) 之间（有过滤）；改写 %d/%d\n", frac_o, N, frac_r, N);
            // CPU 参照（规范的 LINEAR 深度比较：2×2 各自比较 dref < 纹素，再按双线性权重混；夹边、层号四舍五入夹到 [0, L-1]）
            double eo = 0, er = 0; int bo = 0, br = 0;
            for (int i = 0; i < N; i++) {
                const float u = qv[4 * i], v = qv[4 * i + 1], ref = qv[4 * i + 3];
                int l = (int)lrintf(qv[4 * i + 2]); if (l < 0) l = 0; if (l > L - 1) l = L - 1;
                const double x = (double)u * W - 0.5, y = (double)v * H - 0.5; const int x0 = (int)floor(x), y0 = (int)floor(y);
                const double fx = x - x0, fy = y - y0; double acc = 0;
                for (int dy = 0; dy < 2; dy++) for (int dx = 0; dx < 2; dx++) {
                    int xx = x0 + dx, yy = y0 + dy; if (xx < 0) xx = 0; if (xx > W - 1) xx = W - 1; if (yy < 0) yy = 0; if (yy > H - 1) yy = H - 1;
                    const double c = ref < depth[l][yy][xx] ? 1.0 : 0.0;
                    acc += c * (dx ? fx : 1 - fx) * (dy ? fy : 1 - fy);
                }
                const double d1 = fabs(r_orig[i] - acc), d2 = fabs(r_rew[i] - acc);
                if (d1 > eo) eo = d1;
                if (d2 > er) er = d2;
                bo += d1 > tol;
                br += d2 > tol;
            }
            printf("CPU 参照（LINEAR LESS 夹边）：原指令 超差 %d/%d 最大 %.4f；改写 超差 %d/%d 最大 %.4f\n", bo, N, eo, br, N, er);
            if (br) cpu_bad = 1; }
        if (!filt) { lin_cases++; if (bad) { lin_bad++; printf("FAIL linear cmp=%d addr=%d: %d/%d 样本超差，最大 %.6f（限 %.6f）\n", (int)cmps[ci], (int)addr[ai2], bad, N, worst, tol); }
                     if (worst > lin_worst) lin_worst = worst; }
        else if (worst > tol) near_diff_cases++;
        vkDestroySampler(d, smp, NULL);
    }
    printf("dref-arr: 改写 1 处；LINEAR %d 组（比较函数 8 × 寻址 4）× %d 样本：超差组 %d，最大差 %.6f（限 %.6f，subTexelPrecisionBits %u）；"
           "NEAREST 反证 %d/32 组看得见差别\n", lin_cases, N, lin_bad, lin_worst, tol, props.limits.subTexelPrecisionBits, near_diff_cases);
    const int ok = lin_bad == 0 && near_diff_cases > 0 && !cpu_bad;
    printf("%s\n", ok ? "RESULT: PASS" : "RESULT: FAIL");
    return ok ? 0 : 1;
}
