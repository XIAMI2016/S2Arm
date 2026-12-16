// Vulkan 驱动管线缓存（VkPipelineCache）的落盘/恢复文件层。
//
// 目的（方案 §8.5.11）：进程内 VkPipelineCache 只在本次会话有效，重开一局所有管线
// 都要重新让驱动编译。这里把驱动返回的 cache 数据原子写到应用私有目录，下次用
// initialData 恢复；是否命中仍由驱动按 pipeline create info（含 SPIR-V）判断。
//
// 隔离：文件名带 pipelineCacheUUID（设备+驱动），并带头里的格式版本；不同驱动/不同
// 缓存格式不会互读。损坏（magic/版本/长度/SHA-256 不符、短读、超上限）一律拒绝，
// 当作没有缓存，绝不把坏数据交给驱动。
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVK_DRIVER_CACHE_MAGIC 0x53324150u   // "S2AP" little-endian
#define NVK_DRIVER_CACHE_VERSION 1u
#define NVK_DRIVER_CACHE_MAX (512u << 20)    // 文件层硬上限 512 MiB：超过就不落盘/不加载。本机实际用的上限见 NVK_DRIVER_CACHE_LIMIT()
#define NVK_DRIVER_CACHE_FLOOR (64u << 20)   // 本机上限的下限（原先全机型统一 64 MiB）

// 本机驱动管线缓存上限：物理内存的 1/32，夹在 64 MiB～512 MiB；开关 nvk_plc_max_mib（>0，单位 MiB）指定时用它（同样不超硬上限）。
// 原先全机型 64 MiB：Adreno 750 上一款大型游戏预热完要 283 MB，只能存部分快照，预热完成标记（要求缓存 ≤ 上限）永远不成立，
//   每次进游戏都整轮重新预热约 20 分钟（#3213）。按内存放开：16 GB 机 512 MiB，8 GB 256 MiB，6 GB 192 MiB，4 GB 及以下 64 MiB。
//   用宏是因为本头文件也被不链平台层的测试包含：只在用到的地方展开对 nvn_plat_flag 的调用。
static inline size_t nvk_driver_cache_limit_of(int flag_mib) {
    if (flag_mib > 0) {
        const size_t want = (size_t)flag_mib << 20;
        return want < NVK_DRIVER_CACHE_MAX ? want : NVK_DRIVER_CACHE_MAX;
    }
#if defined(_SC_PHYS_PAGES)   // 安卓（bionic）总有；严格 -std=c11 的宿主测试编译看不见它，按下限走（这些测试都用开关钉上限）
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    if (pages <= 0 || page <= 0) return NVK_DRIVER_CACHE_FLOOR;
    const uint64_t by_ram = (uint64_t)pages * (uint64_t)page / 32u;
    return by_ram < NVK_DRIVER_CACHE_FLOOR ? NVK_DRIVER_CACHE_FLOOR : by_ram > NVK_DRIVER_CACHE_MAX ? NVK_DRIVER_CACHE_MAX : (size_t)by_ram;
#else
    return NVK_DRIVER_CACHE_FLOOR;
#endif
}
#define NVK_DRIVER_CACHE_LIMIT() nvk_driver_cache_limit_of(nvn_plat_flag("nvk_plc_max_mib", 0))
#define NVK_DRIVER_CACHE_NAME 64

#define NVK_PIPELINE_CACHE_HEADER_BYTES 32u

struct nvk_driver_cache_status {
    uint64_t epoch, created, committed;
    size_t loaded_bytes, saved_bytes, live_bytes;
    uint8_t uuid[16], saved_digest[32];
    int persistent, partial, saving;
};
// 成功返回 1。measure=0 不向驱动取数，只读已有回执。
int nvn_gpu_vk_pipe_cache_status(struct nvk_driver_cache_status *out, int measure);
void nvn_gpu_vk_pipe_cache_flush(uint64_t deadline);
// Backend writer notification. A null previous digest denotes the first complete lineage.
// This runs outside the backend cache lock, before the writer reports completion.
void nvk_shader_driver_cache_saved(uint64_t epoch, uint64_t generation,
                                   const uint8_t previous[32], const uint8_t digest[32], int continued);


static inline int nvk_driver_cache_blob_complete(const struct nvk_driver_cache_status *cache) {
    const uint8_t empty[sizeof cache->saved_digest] = {0};
    return cache->persistent && !cache->partial &&
           cache->saved_bytes > NVK_PIPELINE_CACHE_HEADER_BYTES && cache->saved_bytes <= NVK_DRIVER_CACHE_MAX &&
           memcmp(cache->saved_digest, empty, sizeof empty) != 0;
}

// 回执只适用于驱动实际载入的完整快照。局内写回更换摘要后重新判冷。
static inline int nvk_driver_cache_loaded_complete(const struct nvk_driver_cache_status *cache) {
    return cache->epoch && !cache->committed && cache->loaded_bytes == cache->saved_bytes &&
           nvk_driver_cache_blob_complete(cache);
}

// <uuid 32 hex>-v<版本>.bin；uuid 为 VkPhysicalDeviceProperties.pipelineCacheUUID。
int nvk_driver_cache_name(const uint8_t uuid[16], char out[NVK_DRIVER_CACHE_NAME]);

// 读：成功返回 0，*data = malloc 的负载（调用方 free），*size = 负载字节数。
// partial 可为 NULL；有效时返回该文件是否为驱动裁剪的部分快照。
// 文件不存在返回 1（不是错误）；损坏/超限返回负数并写 why。
int nvk_driver_cache_read(const char *dir, const uint8_t uuid[16], void **data, size_t *size, int *partial,
                          char *why, size_t why_size);

// 核对当前磁盘完整快照仍是已确认的旧负载。流式校验，不额外分配整个 blob。
int nvk_driver_cache_matches(const char *dir, const uint8_t uuid[16], size_t size, const uint8_t digest[32]);

// 写：先写同目录临时文件并 fsync，再 rename 原子替换；失败返回负数并写 why。
// size 为 0 或超过上限直接拒绝（空缓存没有恢复价值）。
// 裁剪快照携带经 SHA-256 校验的 partial 位；完整快照沿用 v1 格式。
int nvk_driver_cache_write(const char *dir, const uint8_t uuid[16], const void *data, size_t size, int partial,
                           char *why, size_t why_size);

// 删同目录里认得出的旧标识缓存文件（<32 位小写十六进制>-v<数字>.bin、普通文件、不是 keep 那份），不进子目录。
// 换缓存标识（驱动升级 / 换缓存域）后旧文件再也不会被读到，留着只占玩家的盘。
// 返回删掉的个数，*bytes = 删掉的字节数（可为 NULL）；目录打不开返回 -1。
int nvk_driver_cache_prune(const char *dir, const uint8_t keep[16], uint64_t *bytes);

#ifdef __cplusplus
}
#endif
