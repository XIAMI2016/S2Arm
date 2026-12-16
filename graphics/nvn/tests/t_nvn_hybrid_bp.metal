// t_nvn_hybrid 的拉取式顶点库 <key>_bp（mk 编成 aaaaaaaaaaaaaaaa_bp.metallib）：前导 pull_prelude.metal 是 mk 从 graphics/tools/direct/dsh/pull/Pull.cs 的 Prelude 原样摘出的
//   （dm_vlayout / dm_fetch 就是出包那份），入口照 Pull.cs Variant 写出的形状：去掉 [[stage_in]]、加 constant dm_vlayout& dm_lay [[buffer(16)]] 与三个内建参数、
//   开头 in.m_N = as_type<T>(dm_fetch(dm_lay, 属性号u, ...))；新包一个入口 main0_d（返回前按 dm_lay.depth_zero 选深度约定）。
//   -DT_OLD_PACK 编成旧翻译器的形状（mk 另编 bbbbbbbbbbbbbbbb_bp.metallib）：两个入口 main0 / main0_z、没有 main0_d，测旧包在新宿主上照旧按深度模式取。精确版（stage_in）在 t_nvn_hybrid.m 里现编
#include <metal_stdlib>
using namespace metal;

#include "pull_prelude.metal"

struct VO { float4 p [[position]]; float4 a [[user(locn0)]]; };
struct VI { float4 m_0; };

#ifndef T_OLD_PACK
// -DT_BATCHED（mk 另编 cccccccccccccccc_bp.metallib）：批库形状（12-09 起 _bp 按批合编，Unity.VarSrc 给入口加 host_name s<键>_<入口>），库里没有不带前缀的 main0_d
#ifdef T_BATCHED
#define T_HN [[host_name("scccccccccccccccc_main0_d")]]
#else
#define T_HN
#endif
vertex VO main0_d T_HN (constant dm_vlayout& dm_lay [[buffer(16)]], uint dm_vid [[vertex_id]], uint dm_iid [[instance_id]], uint dm_bi [[base_instance]])
{
    VI in;
    in.m_0 = as_type<float4>(dm_fetch(dm_lay, 0u, dm_vid, dm_iid, dm_bi));
    VO o; o.p = float4(in.m_0.xy, 0, 1); o.a = in.m_0;
    o.p.z = (dm_lay.depth_zero != 0u) ? o.p.z : fma(o.p.z, 0.5, o.p.w * 0.5);
    return o;
}
#else
vertex VO main0(constant dm_vlayout& dm_lay [[buffer(16)]], uint dm_vid [[vertex_id]], uint dm_iid [[instance_id]], uint dm_bi [[base_instance]])
{
    VI in;
    in.m_0 = as_type<float4>(dm_fetch(dm_lay, 0u, dm_vid, dm_iid, dm_bi));
    VO o; o.p = float4(in.m_0.xy, 0, 1); o.a = in.m_0; o.p.z = fma(o.p.z, 0.5, o.p.w * 0.5); return o;
}
vertex VO main0_z(constant dm_vlayout& dm_lay [[buffer(16)]], uint dm_vid [[vertex_id]], uint dm_iid [[instance_id]], uint dm_bi [[base_instance]])
{
    VI in;
    in.m_0 = as_type<float4>(dm_fetch(dm_lay, 0u, dm_vid, dm_iid, dm_bi));
    VO o; o.p = float4(in.m_0.xy, 0, 1); o.a = in.m_0; return o;
}
#endif
