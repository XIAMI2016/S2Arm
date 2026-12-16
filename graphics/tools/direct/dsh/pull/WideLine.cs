// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors

using System;
using System.Collections.Generic;
using System.Text.RegularExpressions;

namespace S2A.Dsh
{
    public static partial class DshPull
    {
        // #2433：Metal 的原生线固定为一个像素。第二个入口在裁剪之后应占的像素尺度上展开线段；
        // 原始顶点程序求端点和属性，片元程序、混合和掩码不变。输入块只在宽线绘制时绑定到原拉取槽。
        const string WidePrelude = """
struct dm_wide {
    dm_vlayout layout;
    ulong indices;
    uint bytes, first;
    int base;
    uint count, strip, restart, cut;
    float width;
    float2 scale;
    uint limit[16];
};
static inline uint dm_windex(constant dm_wide &w, uint i) {
    if (!w.bytes) return w.first + i;
    device const uchar *p = reinterpret_cast<device const uchar *>(w.indices) + ulong(i) * w.bytes;
    uint v = p[0];
    if (w.bytes >= 2u) v |= uint(p[1]) << 8;
    if (w.bytes == 4u) v |= (uint(p[2]) << 16) | (uint(p[3]) << 24);
    return v;
}
static inline uint4 dm_wfetch(constant dm_wide &w, uint a, uint vid, uint iid, uint bi) {
    constant dm_vlayout &l = w.layout;
    uint desc = l.attr[a], stream = desc >> 27, fmt = desc & 255u;
    if (stream >= 16u || !fmt || !w.limit[stream]) return uint4(0);
    uint stride = l.s[stream].stride, div = l.s[stream].divisor;
    uint index = !stride ? 0u : div ? (iid - bi) / div + bi : vid;
    uint f = dm_ftab[fmt], kind = f >> 4;
    uint size = kind >= 8u && kind <= 10u ? 4u : ((f & 3u) + 1u) << ((f >> 2) & 3u);
    ulong off = ulong(index) * stride + ((desc >> 8) & 0x7ffffu);
    if (off + size > w.limit[stream]) return uint4(0);
    return dm_decode(l.s[stream].base + off, fmt, false);
}
static inline float2 dm_wnormal(float4 a, float4 b, float2 scale) {
    float2 d = (b.xy * a.w - a.xy * b.w) * scale;
    float r = length(d);
    return r > 1.0e-8f ? float2(-d.y, d.x) / r : float2(0);
}

""";

        // 只调用没有写副作用的顶点程序。未知形参仍只出原入口，不能让一条不支持的线破坏普通绘制。
        static string WideEntry(List<string> ps, string vn, string pro, string fb)
        {
            if (!fb.Contains("out.gl_Position") || fb.Contains(".write(") || fb.Contains("atomic_")) return "";
            var args = new List<string>();
            var decl = new List<string>();
            var vertex = new List<string>();
            foreach (string param in ps)
            {
                var m = Regex.Match(param, @"^(.*?\b(\w+))\s+\[\[([^\]]+)\]\]$");
                if (!m.Success) return "";
                string type = m.Groups[1].Value, name = m.Groups[2].Value, binding = m.Groups[3].Value;
                if ((type.Contains("device ") && !type.Contains("const ")) || type.Contains("access::write") ||
                    type.Contains("access::read_write")) return "";
                if (name == "dm_lay")
                {
                    decl.Add("constant dm_wide& dm_w");
                    vertex.Add($"constant dm_wide& dm_w [[buffer({SLOT})]]");
                    args.Add("dm_w");
                }
                else
                {
                    decl.Add(type);
                    vertex.Add(param);
                    args.Add(binding == "vertex_id" ? "DM_ENDPOINT" :
                             binding == "base_vertex" ? "uint(dm_w.base)" : name);
                }
            }
            string Eval(string i) => "dm_wvertex(" + string.Join(", ", args).Replace("DM_ENDPOINT", $"({i} + uint(dm_w.base))") + ")";
            return "\n" + WidePrelude + "\nstatic inline main0_out dm_wvertex(" + string.Join(", ", decl) +
                ")\n{\n" + pro.Replace("dm_fetch(dm_lay,", "dm_wfetch(dm_w,") +
                fb.Replace(GlDepth, RtDepth.Replace("dm_lay.", "dm_w.layout.")) +
                "\n}\n\nvertex main0_out main0_wl(" + string.Join(", ", vertex) + ")\n" + $$"""
{
    // A strip shares the two expanded vertices at each point, including joins.
    // Separate lines still have two independent triangles per segment.
    uint corner = {{vn}} % 6u;
    bool end = corner == 2u || corner >= 4u;
    float side = corner == 1u || corner == 2u || corner == 4u ? 1.0f : -1.0f;
    uint i = ({{vn}} / 6u) * 2u + uint(end);
    if (dm_w.strip) {
        i = {{vn}} / 2u;
        side = ({{vn}} & 1u) ? -1.0f : 1.0f;
    }
    main0_out dead = {};
    dead.gl_Position = float4(0, 0, 0, 1);
    uint index = dm_windex(dm_w, i);
    if (dm_w.restart && index == dm_w.cut) {
        // Two duplicates disconnect the strips. Consecutive cuts share a collapsed pair.
        if (!dm_w.strip) return dead;
        bool next = ({{vn}} & 1u) != 0u;
        if (next ? i + 1u >= dm_w.count : i == 0u) return dead;
        i = next ? i + 1u : i - 1u;
        index = dm_windex(dm_w, i);
        if (index == dm_w.cut) return dead;
        side = -side;
    }
    bool left = dm_w.strip ? i > 0u : end;
    bool right = dm_w.strip ? i + 1u < dm_w.count : !end;
    uint lo = left ? dm_windex(dm_w, i - 1u) : 0u;
    uint hi = right ? dm_windex(dm_w, i + 1u) : 0u;
    if (dm_w.restart) {
        left = left && lo != dm_w.cut;
        right = right && hi != dm_w.cut;
    }
    if (!left && !right) return dead;
    main0_out r = {{Eval("index")}};
    float2 a = float2(0), b = float2(0);
    if (left) a = dm_wnormal({{Eval("lo")}}.gl_Position, r.gl_Position, dm_w.scale);
    if (right) b = dm_wnormal(r.gl_Position, {{Eval("hi")}}.gl_Position, dm_w.scale);
    float2 n = a + b;
    if (left && right && dot(a,a) > 0.5f && dot(b,b) > 0.5f) {
        float len = length(n);
        n = len > 1.0e-5f ? n / (len * max(0.5f, len * 0.5f)) : a;
    }
    r.gl_Position.xy += n * (side * 0.5f * dm_w.width) / dm_w.scale * r.gl_Position.w;
    return r;
}
""" + "\n";
        }
    }
}
