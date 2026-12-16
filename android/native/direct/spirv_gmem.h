// SPDX-License-Identifier: Apache-2.0
// GlobalToStorage 的只读池表。查表、进位、越界分支仍是原来的双字运算，
// 只有最后的宿主地址换成池表 SSBO 内的字节偏移（rp_gmem.h）。预编和现编共用。
// 不向设备提交物理指针，也不要求 shaderInt64。写日志、真正的 64 位运算不在此合同内。
#pragma once
#include "spirv_storage.h"
#include "../../../graphics/third_party/spirv_cross/spirv.h"

// 只在已逐条核过长度的模块里找定义。表和普通 SSBO 可以共用结构体类型，不能按名字认表。
static inline const uint32_t *s2a_gmem_def(const uint32_t *w, size_t n, uint32_t id, uint32_t op, uint32_t len) {
    if (!id || id >= w[3]) return NULL;
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        if (w[i] == ((len << 16) | op) && w[i+1] == id) return w+i;
    }
    return NULL;
}

// 库中原始模块先转换再过能力检查；结果解析时也要确认已转换模块的表形状和反馈点。
static inline int s2a_spv_gmem(uint8_t *bytes, size_t *size, uint32_t set, uint32_t binding, int logical) {
    if (!bytes || ((uintptr_t)bytes & 3u) || !size || *size < 20 || (*size & 3u)) return -1;
    uint32_t *w = (uint32_t *)bytes;
    size_t n = *size / 4;
    if (w[0] != SpvMagicNumber || !w[3] || w[3] > 4194303u) return -1;
    uint32_t map = 0, u32 = 0, u64 = 0, vec = 0, phys = 0, ptr = 0, zero = 0;
    int physical = 0, int64 = 0, model = 0, ro = 0;
    // 装饰顺序不限，绑定号在不同 set 上可以重复。只给实际的那个变量去掉 NonWritable，
    // 因为访问位图的原子或也落在这块 SSBO 内；游戏内存仍是只读的。
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t *p = w + i;
        uint32_t c = p[0] >> 16, op = p[0] & 65535u;
        if (!c || c > n - i) return -1;
        if (op == SpvOpCapability && c == 2) {
            physical += p[1] == SpvCapabilityPhysicalStorageBufferAddresses;
            int64 += p[1] == SpvCapabilityInt64;
            if (p[1] == SpvCapabilityInt64Atomics) return -1;
        }
        if (op == SpvOpMemoryModel && c == 3 && p[1] == (logical ? SpvAddressingModelLogical : SpvAddressingModelPhysicalStorageBuffer64)) model++;
        if (op == SpvOpTypeInt && c == 4 && p[2] == 64) {
            if (u64 || p[3]) return -1;
            u64 = p[1];
        }
        if (op == SpvOpTypeInt && c == 4 && p[2] == 32 && !p[3]) u32 = p[1];
        if (op == SpvOpTypeVector && c == 4 && p[2] == u32 && p[3] == 2) vec = p[1];
        if (op == SpvOpTypePointer && c == 4 && p[2] == SpvStorageClassPhysicalStorageBuffer) {
            if (phys || p[3] != u32) return -1;
            phys = p[1];
        }
        if (op == SpvOpDecorate && c == 4 && p[2] == SpvDecorationBinding && p[3] == binding) {
            for (size_t j = 5; j < n; j += w[j] >> 16) {
                if (!(w[j] >> 16) || (w[j] >> 16) > n - j) return -1;
                if (w[j] == ((4u << 16) | SpvOpDecorate) && w[j+1] == p[1] &&
                    w[j+2] == SpvDecorationDescriptorSet && w[j+3] == set) {
                    if (map) return -1;
                    map = p[1];
                }
                if ((w[j] & 65535u) == SpvOpFunction) break;
            }
        }
    }
    if (model != 1 || !map || !u32) return -1;
    if (logical ? (physical || int64 || u64 || phys) : (physical != 1 || int64 != 1 || !vec || !u64 || !phys)) return -1;

    // 只接翻译器那一组连续指令。uint64 和物理指针类型均不得有别的消费者。
    unsigned loads = 0, notes = 0;
    uint32_t map_type = 0, map_class = 0, shift = 0;
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t *p = w + i;
        uint32_t c = p[0] >> 16, op = p[0] & 65535u;
        if (op == SpvOpDecorate && c == 3 && p[1] == map && p[2] == SpvDecorationNonWritable) ro++;
        if (op == SpvOpVariable && c == 4 && p[2] == map) { map_type = p[1]; map_class = p[3]; }
        if (op == SpvOpAccessChain && c == 6 && p[3] == map) {
            if (ptr && (ptr != p[1] || zero != p[4])) return -1;
            ptr = p[1]; zero = p[4];
        }
        if (logical) {
            // 普通的表内访问是查表本身，只有紧接着右移两位的访问才可能是降级生成的数据访问。
            if (op == SpvOpConvertUToPtr) return -1;
            if (op != SpvOpAccessChain || c != 6 || p[3] != map || i < 10 ||
                p[-5] != ((5u << 16) | SpvOpShiftRightLogical) || p[-4] != u32 || p[-3] != p[5]) continue;
            if (shift && shift != p[-1]) return -1;
            shift = p[-1];
            if (n-i >= 12 && p[6] == ((6u << 16) | SpvOpLoad) && p[7] == u32 && p[9] == p[2] &&
                p[10] == SpvMemoryAccessAlignedMask && p[11] == 4) loads++;
            else if (n-i >= 21 && p[14] == ((7u << 16) | SpvOpAtomicOr) && p[15] == u32 && p[17] == p[2]) notes++;
            else return -1;
            continue;
        }
        if (op == SpvOpConvertUToPtr) {
            if (i < 14 || c != 4 || p[1] != phys ||
                p[-4] != ((4u << 16) | SpvOpBitcast) || p[-3] != u64 || p[-2] != p[3] ||
                p[-9] != ((5u << 16) | SpvOpCompositeConstruct) || p[-8] != vec || p[-7] != p[-1]) return -1;
            // 读数据 / 读访问位。唯一允许的物理原子操作是查询函数冷热分支的两个记位点。
            if (n - i >= 10 && p[4] == ((6u << 16) | SpvOpLoad) && p[5] == u32 && p[7] == p[2] &&
                p[8] == SpvMemoryAccessAlignedMask && p[9] == 4) loads++;
            else if (n - i >= 19 && p[4] == ((4u << 16) | SpvOpLoad) &&
                     p[8] == ((4u << 16) | SpvOpBitcast) && p[9] == u32 && p[11] == p[6] &&
                     p[12] == ((7u << 16) | SpvOpAtomicOr) && p[13] == u32 && p[15] == p[2] && p[18] == p[10]) notes++;
            else return -1;
        } else if (op == SpvOpBitcast && c == 4 && p[1] == u64) {
            if (n - i < 8 || p[4] != ((4u << 16) | SpvOpConvertUToPtr)) return -1;
        } else if (c >= 2 && (p[1] == u64 || p[1] == phys) && op != SpvOpTypeInt && op != SpvOpTypePointer) return -1;
        if (op >= SpvOpTypeVector && op <= SpvOpTypeFunction)
            for (uint32_t j = 2; j < c; j++) if (p[j] == u64 || p[j] == phys) return -1;
    }
    if (!ptr || !zero || ro != !logical || loads < 3 || notes != 2 ||
        (map_class != SpvStorageClassUniform && map_class != SpvStorageClassStorageBuffer)) return -1;
    // 起点必须是块内第 0 个成员，元素必须为步长 4 的 uint，不能把普通常量块当成表。
    const uint32_t *member = s2a_gmem_def(w, n, ptr, SpvOpTypePointer, 4);
    const uint32_t *block = s2a_gmem_def(w, n, map_type, SpvOpTypePointer, 4);
    if (!member || member[2] != map_class || member[3] != u32 || !block || block[2] != map_class) return -1;
    const uint32_t *type = s2a_gmem_def(w, n, block[3], SpvOpTypeStruct, 3);
    const uint32_t *array = type ? s2a_gmem_def(w, n, type[2], SpvOpTypeRuntimeArray, 3) : NULL;
    if (!array || array[2] != u32) return -1;
    const uint32_t decoration = map_class == SpvStorageClassUniform ? SpvDecorationBufferBlock : SpvDecorationBlock;
    int ssbo = 0, stride = 0, offset = 0, is_zero = 0, is_two = 0;
    for (size_t i = 5; i < n; i += w[i] >> 16) {
        const uint32_t *p = w + i;
        if (p[0] == ((3u << 16) | SpvOpDecorate) && p[1] == block[3] && p[2] == decoration) ssbo++;
        if (p[0] == ((4u << 16) | SpvOpDecorate) && p[1] == type[2] && p[2] == SpvDecorationArrayStride && p[3] == 4) stride++;
        if (p[0] == ((5u << 16) | SpvOpMemberDecorate) && p[1] == block[3] && !p[2] && p[3] == SpvDecorationOffset && !p[4]) offset++;
        if (p[0] == ((4u << 16) | SpvOpConstant)) {
            if (p[2] == zero && !p[3]) is_zero++;
            if (p[2] == shift && p[1] == u32 && p[3] == 2) is_two++;
        }
    }
    if (ssbo != 1 || stride != 1 || offset != 1 || is_zero != 1) return -1;
    if (logical) return is_two == 1 ? 0 : -1;

    // 原地缩短。原 ulong 类型号改作常量 2，原向量结果改作字下标，保持所有下游结果号。
    size_t out = 5;
    for (size_t i = 5; i < n;) {
        uint32_t *p = w + i, c = p[0] >> 16, op = p[0] & 65535u;
        static const char ext[] = "SPV_KHR_physical_storage_buffer";
        if ((op == SpvOpCapability && c == 2 && (p[1] == SpvCapabilityPhysicalStorageBufferAddresses || p[1] == SpvCapabilityInt64)) ||
            (op == SpvOpExtension && (c-1)*4 >= sizeof ext && !memcmp(p+1, ext, sizeof ext)) ||
            (op == SpvOpDecorate && c == 3 && p[1] == map && p[2] == SpvDecorationNonWritable) ||
            (op == SpvOpTypePointer && c == 4 && p[1] == phys)) { i += c; continue; }
        if (op == SpvOpMemoryModel && c == 3) p[1] = SpvAddressingModelLogical;
        if (op == SpvOpTypeInt && c == 4 && p[1] == u64) {
            p[0] = (4u << 16) | SpvOpConstant; p[1] = u32; p[2] = u64; p[3] = 2;
        }
        if (op == SpvOpCompositeConstruct && c == 5 && n - i >= 13 &&
            p[5] == ((4u << 16) | SpvOpBitcast) && p[6] == u64) {
            const uint32_t seq[] = {(5u << 16) | SpvOpShiftRightLogical, u32, p[2], p[3], u64,
                                    (6u << 16) | SpvOpAccessChain, ptr, p[11], map, zero, p[2]};
            memcpy(w+out, seq, sizeof seq); out += 11; i += 13;
        } else {
            memmove(w+out, p, c * sizeof *w); out += c; i += c;
        }
    }
    *size = out * 4;
    return 0;
}

static inline int s2a_spv_gmem_lower(uint8_t *bytes, size_t *size, uint32_t set, uint32_t binding) {
    return s2a_spv_gmem(bytes, size, set, binding, 0);
}
