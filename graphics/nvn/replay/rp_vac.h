// 顶点存储拆分（编译结果 vertexCompute，Ryujinx 顶点转计算）派发里的纯计算部分：vb_info 的内容、图元数、工作组数、顺序索引。
// 填法照 Ryujinx VtgAsComputeState.RunVertex / VertexInfoBufferUpdater / VtgAsComputeContext.GetPrimitivesCount；不碰回放状态，宿主单测直接调。
#pragma once
#include <stdint.h>
#include <string.h>

// VertexInfoBuffer（Ryujinx.Graphics.Shader/VertexInfoBuffer.cs，std140）：vertex_counts、geometry_counts 各一个 uvec4，
//   vertex_strides、vertex_offsets 各 32 个 uvec4（步长 16）。= 解析器的 FD_VC_INFO_BYTES
enum { RP_VAC_INFO_BYTES = 16 + 16 + 32 * 16 + 32 * 16 };
enum { RP_VAC_MAX_GROUPS = 65535 };   // maxComputeWorkGroupCount 每维的规范保证下限：超过它的派发具名跳过，不拆批

// NVN 图元号与 Ryujinx PrimitiveTopology 同序（点 0、线 1、线环 2、线带 3、三角 4、三角带 5、扇 6、四边形 7、四边形带 8、多边形 9、
//   线邻接 10、线带邻接 11、三角邻接 12、三角带邻接 13、补丁 14）。照 GetPrimitivesCount 逐项（四边形按三角形计）
static inline uint32_t rp_vac_primitives(uint32_t prim, uint32_t count) {
    switch (prim) {
    case 1: return count / 2;
    case 10: return count / 4;
    case 2: return count > 1 ? count : 0;
    case 3: return count > 1 ? count - 1 : 0;
    case 11: return count > 3 ? count - 3 : 0;
    case 4: return count / 3;
    case 12: return count / 6;
    case 5: case 6: case 9: return count > 2 ? count - 2 : 0;
    case 13: return (count > 2 ? count - 2 : 0) / 2;
    case 7: return count / 4 * 2;
    case 8: return count > 2 ? (count - 2) / 2 * 2 : 0;
    default: return count;
    }
}

// vb_info：vertex_counts = (顶点 / 索引数, 实例数, 首顶点, 首实例)，geometry_counts = (图元数, 0, 0, 索引缓冲纹理里的起始元素)。
//   首顶点：不带索引的 first、带索引的 base vertex（同 Ryujinx DrawManager 传给 DrawAsCompute 的 firstVertex）。
//   vertex_strides / vertex_offsets 只给读顶点属性的着色器用（属性缓冲贴图 vb_data），这里清 0，由 rp_vac_info_attr 按位置填
static inline void rp_vac_info_fill(uint8_t *dst, uint32_t count, uint32_t instances, int32_t first_vertex, uint32_t first_instance,
                                    uint32_t primitives, uint32_t ib_offset) {
    const uint32_t vc[4] = { count, instances, (uint32_t)first_vertex, first_instance };
    const uint32_t gc[4] = { primitives, 0, 0, ib_offset };
    memset(dst, 0, RP_VAC_INFO_BYTES);
    memcpy(dst, vc, sizeof vc);
    memcpy(dst + 16, gc, sizeof gc);
}

// 工作组数：x 按顶点数、y 按实例数、各除以 SPIR-V 的 LocalSize 向上取整，z = 1（解析器已保证 LocalSize z = 1）。
//   0 = 成；-1 = LocalSize 为 0 或某一维超过 RP_VAC_MAX_GROUPS
static inline int rp_vac_groups(uint32_t count, uint32_t instances, const uint32_t local[3], uint32_t out[3]) {
    if (!local[0] || !local[1]) return -1;
    const uint64_t gx = ((uint64_t)count + local[0] - 1) / local[0], gy = ((uint64_t)instances + local[1] - 1) / local[1];
    if (gx > RP_VAC_MAX_GROUPS || gy > RP_VAC_MAX_GROUPS) return -1;
    out[0] = (uint32_t)gx; out[1] = (uint32_t)gy; out[2] = 1;
    return 0;
}

// 顶点属性缓冲纹理（计算版按位置 loc 读 vb_data[loc]）：保留位 src_reg 0 vb_info / 1 vertex_output / 2 索引缓冲纹理，3 + loc 是属性位置 loc 的缓冲纹理
enum { RP_VAC_MAX_ATTR = 32, RP_VAC_NRES = 3 + RP_VAC_MAX_ATTR };

// NVN 顶点属性格式（先经 nvn_vattr_fmt_canon）→ 单分量格式 + 分量数 + 分量字节（照 Ryujinx FormatTable.TryGetSingleComponentAttribFormat）。
//   0x01..0x30 按 R / RG / RGB / RGBA 各 12 种排：8 位 unorm、snorm、ui、i，16 位 f、unorm、snorm、ui、i，32 位 f、ui、i；单分量格式 = 同类型的 R 格式。
//   0 = 成；-1 = 拆不成单分量（打包 / 压缩格式）：调用方具名跳过，不按 Ryujinx 那样猜成 R32 读错数据
static inline int rp_vac_attr_format(uint32_t fmt, uint32_t *single, uint32_t *comps, uint32_t *csize) {
    if (fmt < 0x01 || fmt > 0x30) return -1;
    const uint32_t i = fmt - 1, t = i % 12;
    *single = 1 + t; *comps = i / 12 + 1; *csize = t < 4 ? 1 : t < 9 ? 2 : 4;
    return 0;
}

// vb_info 里属性位置 loc 的两格（照 Ryujinx VertexInfoBufferUpdater）：vertex_strides[loc] = (步长 ÷ 分量字节, 分量数 > 1, > 2, > 3)，
//   vertex_offsets[loc] = (起点对齐余数 ÷ 分量字节, 实例除数（不按实例取为 0）, 0, 0)
static inline void rp_vac_info_attr(uint8_t *dst, uint32_t loc, uint32_t stride_elems, uint32_t comps, uint32_t offset_elems, uint32_t divisor) {
    const uint32_t s[4] = { stride_elems, comps > 1, comps > 2, comps > 3 }, o[4] = { offset_elems, divisor, 0, 0 };
    memcpy(dst + 32 + 16 * loc, s, sizeof s);
    memcpy(dst + 32 + 32 * 16 + 16 * loc, o, sizeof o);
}

// 不带索引的绘制：索引缓冲纹理放 0..count-1（Ryujinx SetSequentialIndexBufferTexture；着色器无条件读 ib_data[geometry_counts.w + 线程号]，
//   绑空缓冲会让每个顶点都读成 0）
static inline void rp_vac_seq_fill(uint32_t *dst, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) dst[i] = i;
}
