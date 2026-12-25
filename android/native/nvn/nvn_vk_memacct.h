// 设备显存账（诊断，常开）：按类别记 vkAllocateMemory / vkFreeMemory 的存活字节。
// 记账与打日志在 backend_vulkan.c（backend_vulkan_memacct.inc）里；nvn_vk_bcdec.c 也编进不带新后端的直连核心，
// 所以这里按弱符号声明：没有定义时调用方判空跳过，不记账。
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

enum {
    NVK_MA_TEX = 0,      // 普通贴图（含渲染目标）
    NVK_MA_TEX_BC,       // BC 现解贴图本体（存的是解码后的格式）
    NVK_MA_BC_DST,       // BC 段内解码的临时目标图（随段释放）
    NVK_MA_BC_IN,        // BC 段内解码的输入块图（随段释放）
    NVK_MA_BC_SHADOW,    // BC 现解贴图的压缩原字节影子缓冲
    NVK_MA_STAGING,      // 段内暂存（arena / 上传暂存）
    NVK_MA_FRONT_BUF,    // 前端经 nvn_gpu_buf_create 要的缓冲（池镜像等）
    NVK_MA_WSI,          // 上屏中间图
    NVK_MA_BUF_PRE,      // 大池预分配后台线程预建的缓冲（backend_vulkan_buf_pre.inc；领走后照旧记在这一类）
    NVK_MA_OTHER,
    NVK_MA_SPARSE,       // 稀疏物理页堆块：只在真实分配 / 释放时记，映射和共享不重复记
    NVK_MA_N
};

void nvn_vk_memacct_alloc(VkDeviceMemory m, uint64_t bytes, int cat) __attribute__((weak));
void nvn_vk_memacct_free(VkDeviceMemory m) __attribute__((weak));
