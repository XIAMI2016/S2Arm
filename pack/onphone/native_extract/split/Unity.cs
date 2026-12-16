// Unity：translator/unityfs.py（UnityFS 包、序列化文件、类型树解码、按版本生成 Shader 布局）与 translator/shader_split.py 的 Unity 部分
//   （unity_block / unity_program / unity_scan_kernels / unity_stages / unity_pass_index / unity_kw_pairs / unity_code_blobs / unity_compute / unity_shaders）。
//   类型树解出的对象用 Dictionary / List / long / double / bool / string / Mem 表示（不用反射、不生成代码）。
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using Obj = System.Collections.Generic.Dictionary<string, object>;

using S2A.OnPhone.Common;

namespace S2A.OnPhone.Extract;

public sealed class UNode
{
    public string Type, Name; public long Size; public long Flags; public List<UNode> Kids = new();
    public UNode(string t, string n, long z, long f) { Type = t; Name = n; Size = z; Flags = f; }
}

public sealed class NoTree : Exception { public NoTree(string m) : base(m) { } }
public sealed class LayoutMismatch : Exception { public LayoutMismatch(string m) : base(m) { } }

public static class UnityFs
{
    public const int CLASS_SHADER = 48, CLASS_COMPUTE_SHADER = 72;
    static readonly string[] STREAMS = { ".resS", ".resource" };

    static Mem Decomp(Mem raw, long size, long kind)
    {
        if (kind == 0) return raw;
        if (kind == 1)
        {
            int props = raw[0]; uint dict = raw.U32(1);
            return Lzma.Decode(raw.Sl(5), size, props % 9, props / 9 % 5, props / 45, dict).Sl(0, size);
        }
        if (kind == 2 || kind == 3) return Lz4.Block(raw, size);
        throw PyExc.Value($"UnityFS: unknown compression {kind}");
    }
    static (string s, long next) CStr(Mem d, long p)
    {
        long e = d.Find(0, p);
        if (e < 0) throw PyExc.Value("unterminated string");
        return (d.Sl(p, e).Utf8Replace(), e + 1);
    }

    public static IEnumerable<(string name, Mem data)> BundleFiles(Mem d)
    {
        if (!d.StartsWith("UnityFS\0"u8)) throw PyExc.Value("not UnityFS");
        d.Chk(8, 4); uint fmt = d.RU32BE(8);
        var (_, p) = CStr(d, 12); (_, p) = CStr(d, p);
        d.Chk(p, 20); long csz = d.RU32BE(p + 8), usz = d.RU32BE(p + 12); uint flags = d.RU32BE(p + 16); p += 20;
        if (fmt >= 7) p = (p + 15) & ~15L;
        Mem infoRaw;
        if ((flags & 0x80) != 0) infoRaw = d.Sl(d.N - csz);
        else { infoRaw = d.Sl(p, p + csz); p += csz; }
        var info = Decomp(infoRaw, usz, flags & 0x3f);
        long q = 16; info.Chk(q, 4); int nb = info.RI32BE(q); q += 4;
        var blocks = new List<(long u, long c, int f)>();
        for (int i = 0; i < nb; i++) { info.Chk(q, 10); blocks.Add((info.RU32BE(q), info.RU32BE(q + 4), info.RU16BE(q + 8))); q += 10; }
        info.Chk(q, 4); int nn = info.RI32BE(q); q += 4;
        var nodes = new List<(long off, long sz, string name)>();
        for (int i = 0; i < nn; i++)
        {
            info.Chk(q, 20); long off = info.RI64BE(q), sz = info.RI64BE(q + 8); q += 20;
            var (name, q2) = CStr(info, q); q = q2; nodes.Add((off, sz, name));
        }
        if ((flags & 0x200) != 0) p = (p + 15) & ~15L;
        var starts = new List<long>(); var at = new List<long>(); long u0 = 0;
        foreach (var (u, c, f) in blocks) { starts.Add(u0); at.Add(p); u0 += u; p += c; }
        int lastI = -1; Mem lastB = Mem.Empty;
        Mem Block(int i)
        {
            if (lastI != i)
            {
                lastB = Mem.Empty; var (u, c, f) = blocks[i]; lastI = i; lastB = Decomp(d.Sl(at[i], at[i] + c), u, f & 0x3f);
            }
            return lastB;
        }
        foreach (var (off, sz, name) in nodes)
        {
            if (STREAMS.Any(s => name.EndsWith(s, StringComparison.Ordinal))) continue;
            var parts = new List<Mem>(); long pos = off, end = off + sz;
            int bi = starts.BinarySearch(off); int i = bi >= 0 ? bi : ~bi - 1;
            // bisect_right(starts, off) - 1：相等时取最后一个等于 off 的起点
            if (bi >= 0) { while (i + 1 < starts.Count && starts[i + 1] == off) i++; }
            i = Math.Max(0, i);
            while (pos < end && i < blocks.Count)
            {
                var b = Block(i); var take = b.Sl(pos - starts[i], Math.Min(end, starts[i] + b.N) - starts[i]);
                parts.Add(take); pos += take.N; i++;
            }
            long n = 0; foreach (var x in parts) n += x.N;
            var arr = Mem.Alloc(n); long w = 0; foreach (var x in parts) { x.Span.CopyTo(arr.W(w, x.N)); w += x.N; }
            yield return (name, arr.M);
        }
    }

    public static string BundleVersion(Mem d) { var (_, p) = CStr(d, 12); return CStr(d, p).s; }

    public static Dictionary<long, string> CommonStrings(Mem image)
    {
        long a = image.Find(Encoding.ASCII.GetBytes("AABB\0AnimationClip\0AnimationCurve\0"));
        if (a < 0) throw PyExc.Value("no Unity common string table in main (AABB\\0AnimationClip...)");
        var tab = new Dictionary<long, string>(); long p = a;
        while (true)
        {
            long e = image.Index(0, p);
            if (e == p) break;
            var s = image.Sl(p, e); bool ok = true;
            foreach (byte ch in s.Span) if (ch < 0x20 || ch >= 0x7f) { ok = false; break; }
            if (!ok) break;
            tab[p - a] = s.Latin1(); p = e + 1;
        }
        return tab;
    }

    sealed class Reader
    {
        public Mem D; public long P; public readonly bool Le;
        public Reader(Mem d, bool le) { D = d; Le = le; }
        public void Align() { P = (P + 3) & ~3L; }
        long Take(int n) { long o = D.Chk(P, n); P += n; return o; }
        public long I32() { long o = Take(4); return Le ? D.RI32(o) : D.RI32BE(o); }
        public long U32() { long o = Take(4); return Le ? D.RU32(o) : D.RU32BE(o); }
        public long I16() { long o = Take(2); return Le ? D.RI16(o) : (short)D.RU16BE(o); }
        public long U16() { long o = Take(2); return Le ? D.RU16(o) : D.RU16BE(o); }
        public long U8() { long o = Take(1); return D.At(o); }
        public long I8() { long o = Take(1); return (sbyte)D.At(o); }
        public long I64() { long o = Take(8); return Le ? D.RI64(o) : D.RI64BE(o); }
        public ulong U64() { long o = Take(8); return Le ? D.RU64(o) : (ulong)D.RI64BE(o); }
        public bool Bool() { long o = Take(1); return D.At(o) != 0; }
        public double F32() { long o = Take(4); uint v = Le ? D.RU32(o) : D.RU32BE(o); return BitConverter.UInt32BitsToSingle(v); }
        public double F64() { long o = Take(8); ulong v = Le ? D.RU64(o) : (ulong)D.RI64BE(o); return BitConverter.UInt64BitsToDouble(v); }
    }

    static readonly Dictionary<string, char> PRIM = new()
    {
        ["SInt8"] = 'b', ["UInt8"] = 'B', ["char"] = 'B', ["bool"] = '?', ["SInt16"] = 'h', ["short"] = 'h', ["UInt16"] = 'H', ["unsigned short"] = 'H',
        ["SInt32"] = 'i', ["int"] = 'i', ["UInt32"] = 'I', ["unsigned int"] = 'I', ["Type*"] = 'i', ["SInt64"] = 'q', ["long long"] = 'q', ["UInt64"] = 'Q',
        ["unsigned long long"] = 'Q', ["FileSize"] = 'Q', ["float"] = 'f', ["double"] = 'd',
    };
    static int Width(char f) => f switch { 'b' or 'B' or '?' => 1, 'h' or 'H' => 2, 'i' or 'I' or 'f' => 4, _ => 8 };
    static object ReadPrim(Reader r, char f) => f switch
    {
        'b' => r.I8(), 'B' => r.U8(), '?' => r.Bool(), 'h' => r.I16(), 'H' => r.U16(), 'i' => r.I32(), 'I' => r.U32(),
        'q' => r.I64(), 'Q' => (object)(long)r.U64(), 'f' => r.F32(), _ => r.F64(),
    };

    static object Read(Reader r, UNode n)
    {
        object v;
        if (PRIM.TryGetValue(n.Type, out char pf) && n.Kids.Count == 0) v = ReadPrim(r, pf);
        else if (n.Type == "string")
        {
            long ln = r.I32(); var raw = r.D.Sl(r.P, r.P + ln); r.P += ln;
            v = Py.TryUtf8(raw.Span, out var s) ? s : raw;
            if (n.Kids.Count > 0 && (n.Kids[0].Flags & 0x4000) != 0) r.Align();
        }
        else if (n.Kids.Count > 0 && n.Kids[0].Type == "Array")
        {
            var arr = n.Kids[0]; long cnt = r.I32();
            if (arr.Kids.Count < 2) throw PyExc.Index("list index out of range");
            var el = arr.Kids[1];
            if ((el.Type == "UInt8" || el.Type == "char" || el.Type == "SInt8") && el.Kids.Count == 0) { v = r.D.Sl(r.P, r.P + cnt); r.P += cnt; }
            else if (PRIM.TryGetValue(el.Type, out char ef) && el.Kids.Count == 0)
            {
                int w = Width(ef); var l = new List<object>();
                if (cnt > 0)
                {
                    long st = r.P; r.D.Chk(st, checked((int)Math.Min(w * cnt, int.MaxValue)));
                    for (long i = 0; i < cnt; i++) l.Add(ReadPrim(r, ef));
                }
                else r.P += w * cnt;
                v = l;
            }
            else { var l = new List<object>(); for (long i = 0; i < cnt; i++) l.Add(Read(r, el)); v = l; }
            if ((arr.Flags & 0x4000) != 0) r.Align();
        }
        else if (n.Type == "TypelessData") { long cnt = r.I32(); v = r.D.Sl(r.P, r.P + cnt); r.P += cnt; }
        else { var o = new Obj(); foreach (var k in n.Kids) o[k.Name] = Read(r, k); v = o; }
        if ((n.Flags & 0x4000) != 0) r.Align();
        return v;
    }

    // ---- 按版本生成 Shader 布局（unityfs.py shader_layout，逐行对应）----
    static readonly (int, int, int) VMIN = (5, 5, 0), VMAX = (2022, 3, 999);
    public static (int, int, int)? UnityVersion(string s)
    {
        s ??= ""; int i = 0; var parts = new int[3];
        for (int k = 0; k < 3; k++)
        {
            int st = i; while (i < s.Length && s[i] >= '0' && s[i] <= '9') i++;
            if (i == st) return null;
            parts[k] = int.Parse(s.AsSpan(st, i - st));
            if (k < 2) { if (i >= s.Length || s[i] != '.') return null; i++; }
        }
        return parts[0] != 0 ? (parts[0], parts[1], parts[2]) : null;
    }
    static int Cmp((int, int, int) a, (int, int, int) b) => a.CompareTo(b);
    static bool Ge((int, int, int) v, int a, int b = 0, int c = 0) => Cmp(v, (a, b, c)) >= 0;
    static bool? PlayerFields((int, int, int) v)
    {
        if (Ge(v, 2022, 3, 5) || Ge(v, 2021, 3, 34) && !Ge(v, 2021, 4)) return true;
        if (Ge(v, 2021, 3) && !Ge(v, 2021, 4) || Ge(v, 2022, 1) && !Ge(v, 2022, 3, 5)) return null;
        return false;
    }
    static List<string> ShaderLayouts((int, int, int) v)
    {
        var p = PlayerFields(v);
        return p != null ? new List<string> { ShaderLayout(v, p.Value) } : new List<string> { ShaderLayout(v, false), ShaderLayout(v, true) };
    }
    static IEnumerable<string> Rep(string s, bool on) => on ? new[] { s } : Array.Empty<string>();
    static IEnumerable<string> Rep(IEnumerable<string> s, bool on) => on ? s : Array.Empty<string>();
    public static string ShaderLayout((int, int, int) v, bool? blobIndexArg = null)
    {
        bool ge(int a, int b = 0, int c = 0) => Ge(v, a, b, c);
        bool lt(int a, int b = 0, int c = 0) => !Ge(v, a, b, c);
        bool prm = ge(2020, 3, 2) && !(ge(2021) && lt(2021, 1, 1));
        bool partialCb = ge(2020, 3, 2) && !(ge(2021) && lt(2021, 1, 4));
        bool blobIndex = blobIndexArg ?? (PlayerFields(v) ?? false);
        string flt = "SerializedShaderFloatValue";
        var state = new List<string> { "string m_Name" };
        for (int i = 0; i < 8; i++) state.Add($"SerializedShaderRTBlendState rtBlend{i}");
        state.Add("bool! rtSeparateBlend"); state.AddRange(Rep($"{flt} zClip", ge(2017, 2)));
        state.AddRange(new[] { $"{flt} zTest", $"{flt} zWrite", $"{flt} culling" }); state.AddRange(Rep($"{flt} conservative", ge(2020, 1)));
        state.AddRange(new[] { $"{flt} offsetFactor", $"{flt} offsetUnits", $"{flt} alphaToMask" });
        state.AddRange(new[] { "SerializedStencilOp stencilOp", "SerializedStencilOp stencilOpFront", "SerializedStencilOp stencilOpBack", $"{flt} stencilReadMask", $"{flt} stencilWriteMask", $"{flt} stencilRef",
            $"{flt} fogStart", $"{flt} fogEnd", $"{flt} fogDensity", "SerializedShaderVectorValue fogColor", "int fogMode", "int gpuProgramID", "SerializedTagMap m_Tags", "int m_LOD", "bool! lighting" });
        var plist = new List<string> { "vector<data:VectorParameter> m_VectorParams", "vector<data:MatrixParameter> m_MatrixParams", "vector<data:TextureParameter> m_TextureParams", "vector<data:BufferBinding> m_BufferParams",
            "vector<data:ConstantBuffer> m_ConstantBuffers", "vector<data:BufferBinding> m_ConstantBufferBindings", "vector<data:UAVParameter> m_UAVParams" };
        plist.AddRange(Rep("vector<data:SamplerParameter> m_Samplers", ge(2017)));
        List<string> kw = ge(2019) && lt(2021, 2) ? new() { "vector<data:UInt16> m_GlobalKeywordIndices", "vector<data:UInt16> m_LocalKeywordIndices" }
                                                 : new() { "vector<data:UInt16>" + (ge(2017) ? "" : "~") + " m_KeywordIndices" };
        var sub = new List<string> { "unsigned int m_BlobIndex", "ParserBindChannels m_Channels" }; sub.AddRange(kw); sub.AddRange(new[] { "SInt8 m_ShaderHardwareTier", "SInt8! m_GpuProgramType" });
        if (prm) sub.Add("SerializedProgramParameters m_Parameters"); else sub.AddRange(plist);
        if (ge(2017, 2)) sub.Add((ge(2021) ? "SInt64" : "int") + " m_ShaderRequirements");
        var prog = new List<string> { "vector<data:SerializedSubProgram> m_SubPrograms" };
        prog.AddRange(Rep(new[] { "vector<data:vector<data:SerializedPlayerSubProgram>> m_PlayerSubPrograms", "vector<data:vector<data:unsigned int>> m_ParameterBlobIndices" }, blobIndex));
        prog.AddRange(Rep("SerializedProgramParameters m_CommonParameters", prm)); prog.AddRange(Rep("vector<data:UInt16> m_SerializedKeywordStateMask", ge(2022, 1)));
        var progs = new List<string>(); foreach (var s in new[] { "Vertex", "Fragment", "Geometry", "Hull", "Domain" }) progs.Add($"SerializedProgram prog{s}");
        progs.AddRange(Rep("SerializedProgram progRayTracing", ge(2019, 3)));
        var pas = new List<string>();
        if (ge(2020, 2)) pas.AddRange(new[] { "vector<data:Hash128> m_EditorDataHash", "vector<data:UInt8> m_Platforms" });
        if (ge(2020, 2) && lt(2021, 2)) pas.AddRange(new[] { "vector<data:UInt16> m_LocalKeywordMask", "vector<data:UInt16> m_GlobalKeywordMask" });
        pas.AddRange(new[] { "map<data:pair(string,int)>~ m_NameIndices", "int m_Type", "SerializedShaderState m_State", "unsigned int m_ProgramMask" }); pas.AddRange(progs);
        pas.AddRange(ge(2018) ? new[] { "bool m_HasInstancingVariant", "bool! m_HasProceduralInstancingVariant" } : new[] { "bool! m_HasInstancingVariant" });
        pas.AddRange(new[] { "string m_UseName", "string m_Name", "string m_TextureName", "SerializedTagMap m_Tags" });
        pas.AddRange(Rep("vector<data:UInt16> m_SerializedKeywordStateMask", ge(2021, 2) && lt(2022, 1)));
        var parsed = new List<string> { "SerializedProperties m_PropInfo", "vector<data:SerializedSubShader> m_SubShaders" };
        parsed.AddRange(Rep(new[] { "vector<data:string> m_KeywordNames", "vector<data:UInt8> m_KeywordFlags" }, ge(2021, 2)));
        parsed.AddRange(new[] { "string m_Name", "string m_CustomEditorName", "string m_FallbackName", "vector<data:SerializedShaderDependency> m_Dependencies" });
        parsed.AddRange(Rep("vector<data:SerializedCustomEditorForRenderPipeline> m_CustomEditorForRenderPipelines", ge(2021))); parsed.Add("bool! m_DisableNoSubshadersMessage");
        string seg = ge(2019, 3) ? "vector<data:vector<data:unsigned int>>" : "vector<data:unsigned int>";
        var shader = new List<string> { "string m_Name", "SerializedShader m_ParsedForm", "vector<data:unsigned int> platforms", $"{seg} offsets", $"{seg} compressedLengths", $"{seg} decompressedLengths", "vector<data:UInt8> compressedBlob" };
        shader.AddRange(Rep("vector<data:unsigned int> stageCounts", blobIndex)); shader.Add("vector<data:PPtr<Shader>> m_Dependencies");
        shader.AddRange(Rep("map<data:pair(string,PPtr<Texture>)>~ m_NonModifiableTextures", ge(2018))); shader.Add("bool! m_ShaderIsBaked");
        var structs = new List<(string, List<string>)>
        {
            ("SerializedTextureProperty", new() { "string m_DefaultName", "int m_TexDim" }),
            ("SerializedProperty", new List<string> { "string m_Name", "string m_Description", "vector<data:string> m_Attributes", "int m_Type", "unsigned int m_Flags" }.Concat(Enumerable.Range(0, 4).Select(i => $"float m_DefValue[{i}]")).Append("SerializedTextureProperty m_DefTexture").ToList()),
            ("SerializedProperties", new() { "vector<data:SerializedProperty> m_Props" }),
            ("Hash128", ge(2020, 2) ? Enumerable.Range(0, 16).Select(i => $"UInt8 bytes[{i}]").ToList() : null),
            ("SerializedShaderFloatValue", new() { "float val", "string name" }),
            ("SerializedShaderRTBlendState", new[] { "srcBlend", "destBlend", "srcBlendAlpha", "destBlendAlpha", "blendOp", "blendOpAlpha", "colMask" }.Select(n => $"{flt} {n}").ToList()),
            ("SerializedStencilOp", new[] { "pass", "fail", "zFail", "comp" }.Select(n => $"{flt} {n}").ToList()),
            ("SerializedShaderVectorValue", "xyzw".Select(n => $"{flt} {n}").Append("string name").ToList()),
            ("SerializedTagMap", new() { "map<data:pair(string,string)>~ tags" }),
            ("SerializedShaderState", state),
            ("ShaderBindChannel", new() { "SInt8 source", "SInt8 target" }),
            ("ParserBindChannels", new() { "vector<data:ShaderBindChannel>! m_Channels", "int m_SourceMap" }),
            ("VectorParameter", new() { "int m_NameIndex", "int m_Index", "int m_ArraySize", "SInt8 m_Type", "SInt8! m_Dim" }),
            ("MatrixParameter", new() { "int m_NameIndex", "int m_Index", "int m_ArraySize", "SInt8 m_Type", "SInt8! m_RowCount" }),
            ("TextureParameter", new List<string> { "int m_NameIndex", "int m_Index", "int m_SamplerIndex" }.Concat(Rep("bool m_MultiSampled", ge(2017, 3))).Append("SInt8! m_Dim").ToList()),
            ("BufferBinding", new List<string> { "int m_NameIndex", "int m_Index" }.Concat(Rep("int m_ArraySize", ge(2020))).ToList()),
            ("StructParameter", ge(2017, 3) ? new() { "int m_NameIndex", "int m_Index", "int m_ArraySize", "int m_StructSize", "vector<data:VectorParameter> m_VectorMembers", "vector<data:MatrixParameter> m_MatrixMembers" } : null),
            ("ConstantBuffer", new List<string> { "int m_NameIndex", "vector<data:MatrixParameter> m_MatrixParams", "vector<data:VectorParameter> m_VectorParams" }.Concat(Rep("vector<data:StructParameter> m_StructParams", ge(2017, 3))).Append("int m_Size").Concat(Rep("bool! m_IsPartialCB", partialCb)).ToList()),
            ("UAVParameter", new() { "int m_NameIndex", "int m_Index", "int m_OriginalIndex" }),
            ("SamplerParameter", ge(2017) ? new() { "unsigned int sampler", "int bindPoint" } : null),
            ("SerializedProgramParameters", prm ? plist : null),
            ("SerializedSubProgram", sub),
            ("SerializedPlayerSubProgram", blobIndex ? new() { "unsigned int m_BlobIndex", "vector<data:UInt16> m_KeywordIndices", "SInt64 m_ShaderRequirements", "SInt8! m_GpuProgramType" } : null),
            ("SerializedProgram", prog),
            ("SerializedPass", pas),
            ("SerializedSubShader", new() { "vector<data:SerializedPass> m_Passes", "SerializedTagMap m_Tags", "int m_LOD" }),
            ("SerializedShaderDependency", new() { "string from", "string to" }),
            ("SerializedCustomEditorForRenderPipeline", ge(2021) ? new() { "string customEditorName", "string renderPipelineType" } : null),
            ("SerializedShader", parsed),
            ("PPtr<Shader>", new() { "int m_FileID", "SInt64 m_PathID" }),
            ("PPtr<Texture>", ge(2018) ? new() { "int m_FileID", "SInt64 m_PathID" } : null),
            ("Shader", shader),
        };
        var sb = new StringBuilder();
        foreach (var (name, fields) in structs) if (fields != null && fields.Count > 0) sb.Append(name).Append(": ").Append(string.Join("; ", fields)).Append('\n');
        return sb.ToString();
    }

    static readonly string SHADER_5_5 = ShaderLayout((5, 5, 0)), SHADER_2018_3 = ShaderLayout((2018, 3, 10)), SHADER_2020_3 = ShaderLayout((2020, 3, 18)), SHADER_2022_3 = ShaderLayout((2022, 3, 17));
    public static readonly Dictionary<string, (string root, string layout)> KNOWN_TREES = new()
    {
        [TreeKey(CLASS_SHADER, "4496e93f2179252104401c8dda0a1751")] = ("Shader", SHADER_5_5),
        [TreeKey(CLASS_SHADER, "ea424a5fc1e48db62144df956f9e1005")] = ("Shader", SHADER_2022_3),
        [TreeKey(CLASS_SHADER, "a30e3dcf6c6d25153d6f64e5e41caf4e")] = ("Shader", SHADER_2020_3),
        [TreeKey(CLASS_SHADER, "8db760073e1392061e4a36995f0735af")] = ("Shader", SHADER_2018_3),
    };
    public static string TreeKey(long cid, string hashHex) => cid + ":" + hashHex;

    static List<string> SplitTop(string s, char sep)
    {
        var o = new List<string>(); int depth = 0; var cur = new StringBuilder();
        foreach (char ch in s)
        {
            if (ch == '<' || ch == '(') depth++; else if (ch == '>' || ch == ')') depth--;
            if (ch == sep && depth == 0) { o.Add(cur.ToString()); cur.Clear(); } else cur.Append(ch);
        }
        o.Add(cur.ToString()); return o;
    }

    public static UNode TreeFromLayout(string root, string layout)
    {
        var structs = new Dictionary<string, List<(string t, string n)>>();
        foreach (var line in layout.Trim().Split('\n'))
        {
            int k = line.IndexOf(": ", StringComparison.Ordinal); string name = line.Substring(0, k), body = line.Substring(k + 2);
            structs[name] = body.Split("; ").Select(f => { int sp = f.LastIndexOf(' '); return (f.Substring(0, sp), f.Substring(sp + 1)); }).ToList();
        }
        UNode Node(string t, string name)
        {
            long flags = 0;
            if (t.EndsWith('!')) { t = t[..^1]; flags = 0x4000; }
            long arrAlign = 0x4000;
            if (t.EndsWith('~')) { t = t[..^1]; arrAlign = 0; }
            UNode Array(UNode el) { var a = new UNode("Array", "Array", -1, arrAlign); a.Kids = new() { new UNode("int", "size", 4, 0), el }; return a; }
            UNode n;
            if (t == "string") { n = new UNode("string", name, -1, flags); n.Kids = new() { Array(new UNode("char", "data", 1, 0)) }; }
            else if (t.StartsWith("vector<", StringComparison.Ordinal) || t.StartsWith("map<", StringComparison.Ordinal))
            {
                string body = t[..^1]; int lt = body.IndexOf('<'); string kind = body.Substring(0, lt), inner = body.Substring(lt + 1);
                int c = inner.IndexOf(':'); string elName = inner.Substring(0, c), elType = inner.Substring(c + 1);
                n = new UNode(kind, name, -1, flags); n.Kids = new() { Array(Node(elType, elName)) };
            }
            else if (t.StartsWith("pair(", StringComparison.Ordinal))
            {
                var fs = SplitTop(t.Substring(5, t.Length - 6), ',');
                n = new UNode("pair", name, -1, flags); n.Kids = new() { Node(fs[0], "first"), Node(fs[1], "second") };
            }
            else if (structs.TryGetValue(t, out var fields)) { n = new UNode(t, name, -1, flags); n.Kids = fields.Select(f => Node(f.t, f.n)).ToList(); }
            else if (PRIM.TryGetValue(t, out char pf)) n = new UNode(t, name, Width(pf), flags);
            else throw PyExc.Value($"type tree layout: unknown type {t}");
            return n;
        }
        return Node(root, "Base");
    }

    static readonly ConcurrentDictionary<string, UNode> Known = new();
    public static UNode KnownTree(string key) => Known.GetOrAdd(key, k => TreeFromLayout(KNOWN_TREES[k].root, KNOWN_TREES[k].layout));

    static readonly ConcurrentDictionary<(int, int, int), List<UNode>> LayoutCache = new();
    static List<UNode> VersionTrees(long cid, (int, int, int)? v)
    {
        if (cid != CLASS_SHADER || v == null || Cmp(v.Value, VMIN) < 0 || Cmp(v.Value, VMAX) > 0) return new List<UNode>();
        return LayoutCache.GetOrAdd(v.Value, vv => ShaderLayouts(vv).Select(t => TreeFromLayout("Shader", t)).ToList());
    }

    static (object val, string why) Exact(Mem d, bool le, UNode root)
    {
        var o = new Reader(d, le);
        object val;
        try { val = Read(o, root); }
        catch (PyExc e) when (e.Name is "error" or "IndexError" or "ValueError" or "MemoryError" or "OverflowError") { return (null, e.Message); }
        catch (OverflowException e) { return (null, e.Message); }
        return o.P == d.N ? (val, null) : (null, $"reads {o.P} of its {d.N} bytes");
    }

    sealed class Meta { public bool Le; public string UVer; public List<(long cid, string h, UNode root)> TList = new(); public List<(long pid, long start, long size, int ti)> Objs = new(); public long Doff; }

    static Meta Metadata(Mem d, Dictionary<long, string> common, HashSet<long> want, Dictionary<string, UNode> trees)
    {
        d.Chk(0, 16); long msz = d.RU32BE(0), fsz = d.RU32BE(4), ver = d.RU32BE(8), doff = d.RU32BE(12);
        if (!(17 <= ver && ver <= 22)) throw PyExc.Value($"serialized file format {ver} is not supported");
        long p = 16; bool le = d[p] == 0; p += 4;
        if (ver >= 22) { d.Chk(p, 28); doff = d.RI64BE(p + 12); p += 28; }
        var m = new Meta { Le = le };
        var r = new Reader(d, le) { P = p };
        var (uver, np) = CStr(d, r.P); r.P = np; m.UVer = uver; r.I32(); bool tt = r.Bool();
        long nt = r.I32();
        for (long q = 0; q < nt; q++)
        {
            long cid = r.I32(); r.U8(); r.I16();
            if (cid == 114) r.P += 16;
            string h = Py.Hex(d.Sl(r.P, r.P + 16).Span); r.P += 16;
            UNode root = null;
            if (tt)
            {
                long nn = r.I32(), sb = r.I32();
                var raw = new List<(long lv, long to, long no, long bs, long mf)>();
                for (long i = 0; i < nn; i++)
                {
                    r.U16(); long lv = r.U8(); r.U8(); long to = r.U32(), no = r.U32(), bs = r.I32(); r.I32(); long mf = r.I32();
                    if (ver >= 19) r.U64();
                    raw.Add((lv, to, no, bs, mf));
                }
                var buf = d.Sl(r.P, r.P + sb); r.P += sb;
                string St(long o)
                {
                    if ((o & 0x80000000) != 0) return common.TryGetValue(o & 0x7fffffff, out var s) ? s : $"?{o & 0x7fffffff}";
                    return buf.Sl(o, buf.Index(0, o)).Utf8Replace();
                }
                var stack = new List<UNode>();
                foreach (var (lv, to, no, bs, mf) in raw)
                {
                    var nd = new UNode(St(to), St(no), bs, mf);
                    if (lv < stack.Count) stack.RemoveRange((int)lv, stack.Count - (int)lv);
                    if (stack.Count > 0) stack[^1].Kids.Add(nd); else root = nd;
                    stack.Add(nd);
                }
                if (ver >= 21) { long n = r.I32(); r.P += 4 * n; }
                if (trees != null && (want == null || want.Contains(cid))) trees.TryAdd(TreeKey(cid, h), root);
            }
            else if (trees != null) trees.TryGetValue(TreeKey(cid, h), out root);
            m.TList.Add((cid, h, root));
        }
        long no2 = r.I32();
        for (long q = 0; q < no2; q++)
        {
            r.Align(); long pid = r.I64(); long start = ver >= 22 ? r.I64() : r.U32(); long size = r.U32(); long ti = r.I32();
            m.Objs.Add((pid, start, size, (int)ti));
        }
        m.Doff = doff;
        return m;
    }

    static (long cid, string h, UNode root) TEnt(Meta m, int ti)
    {
        if (ti < 0) ti += m.TList.Count;
        if (ti < 0 || ti >= m.TList.Count) throw PyExc.Index("list index out of range");
        return m.TList[ti];
    }

    public static IEnumerable<(long cid, long pid, Obj o)> SerializedObjects(Mem d, Dictionary<long, string> common, HashSet<long> want = null, Dictionary<string, UNode> trees = null, bool layouts = false, string engine = "")
    {
        var m = Metadata(d, common, want, trees);
        var v = UnityVersion(m.UVer) ?? UnityVersion(engine);
        var picked = new Dictionary<int, UNode>();
        foreach (var (pid, start, size, ti) in m.Objs)
        {
            var (cid, h, root) = TEnt(m, ti);
            if (want != null && want.Count > 0 && !want.Contains(cid)) continue;
            var data = d.Sl(m.Doff + start, m.Doff + start + size);
            if (root == null && layouts)
            {
                if (!picked.ContainsKey(ti))
                {
                    var cands = VersionTrees(cid, v);
                    if (cands.Count == 0)
                        throw new NoTree($"class {cid} (type hash {h}, Unity {(m.UVer.Length > 0 ? m.UVer : engine.Length > 0 ? engine : "?")}): " + (v == null ? "the file records no Unity version" : $"no layout rules for class {cid} of this version"));
                    var mine = Enumerable.Range(0, m.Objs.Count).Where(o => m.Objs[o].ti == ti).ToList();
                    var fits = cands.Where(c => mine.All(o => Exact(d.Sl(m.Doff + m.Objs[o].start, m.Doff + m.Objs[o].start + m.Objs[o].size), m.Le, c).val != null)).ToList();
                    if (fits.Count != 1)
                    {
                        string why = fits.Count == 0 ? Exact(data, m.Le, cands[0]).why : $"{fits.Count} candidate layouts read all {mine.Count} objects";
                        throw new LayoutMismatch($"class {cid} (type hash {h}) object {pid}: the layout of Unity {(m.UVer.Length > 0 ? m.UVer : engine)} does not fit ({why})");
                    }
                    picked[ti] = fits[0];
                }
                yield return (cid, pid, (Obj)Exact(data, m.Le, picked[ti]).val);
                continue;
            }
            if (root == null) throw new NoTree($"class {cid} (type hash {h}) has no type tree available");
            var rd = new Reader(data, m.Le);
            yield return (cid, pid, Read(rd, root) as Obj ?? new Obj());
        }
    }

    public static IEnumerable<(long cid, long pid, Mem b)> RawObjects(Mem d, Dictionary<long, string> common, HashSet<long> want)
    {
        var m = Metadata(d, common, want, null);
        foreach (var (pid, start, size, ti) in m.Objs)
        {
            var t = TEnt(m, ti);
            if (want.Contains(t.cid)) yield return (t.cid, pid, d.Sl(m.Doff + start, m.Doff + start + size));
        }
    }

    public static bool IsSerialized(Mem d)
    {
        if (d.N < 48) return false;
        long ver = d.RU32BE(8);
        if (!(17 <= ver && ver <= 22) || !(d.At(16) == 0 || d.At(16) == 1)) return false;
        long msz, fsz, doff;
        if (ver >= 22) { msz = d.RU32BE(20); fsz = d.RI64BE(24); doff = d.RI64BE(32); }
        else { msz = d.RU32BE(0); fsz = d.RU32BE(4); doff = d.RU32BE(12); }
        return fsz == d.N && 0 < msz && msz < fsz && doff <= fsz;
    }

    static object Get(object o, string k) => o is Obj d && d.TryGetValue(k, out var v) ? v : null;
    static List<object> L(object o) => o as List<object> ?? new List<object>();

    public static IEnumerable<(object plat, long k, Mem sp)> ShaderPrograms(Obj sh, HashSet<object> only)
    {
        var blob = (Mem)Req(sh, "compressedBlob"); var plats = (List<object>)Req(sh, "platforms");
        var offsAll = (List<object>)Req(sh, "offsets"); var clAll = (List<object>)Req(sh, "compressedLengths"); var dlAll = (List<object>)Req(sh, "decompressedLengths");
        for (int i = 0; i < plats.Count; i++)
        {
            object plat = plats[i]; object offs = At(offsAll, i), clen = At(clAll, i), dlen = At(dlAll, i);
            if (offs is not List<object> ol)
            {
                long o0 = Convert.ToInt64(offs), c0 = Convert.ToInt64(clen);
                var s0 = Lz4.Block(blob.Sl(o0, o0 + c0), Convert.ToInt64(dlen)); long n = s0.U32(0);
                for (long k = 0; k < n; k++)
                {
                    s0.Chk(4 + 8 * k, 8); long off = s0.RU32(4 + 8 * k), ln = s0.RU32(8 + 8 * k);
                    if (only == null || only.Contains(k)) yield return (plat, k, s0.Sl(off, off + ln));
                }
                continue;
            }
            var cl = (List<object>)clen; var dl = (List<object>)dlen; var segs = new List<Mem>();
            for (int s = 0; s < Math.Min(ol.Count, Math.Min(cl.Count, dl.Count)); s++)
            {
                long o = Convert.ToInt64(ol[s]), c = Convert.ToInt64(cl[s]), u = Convert.ToInt64(dl[s]);
                segs.Add(Lz4.Block(blob.Sl(o, o + c), u));
            }
            if (segs.Count == 0) continue;
            var s0b = segs[0]; long nn = s0b.U32(0);
            for (long k = 0; k < nn; k++)
            {
                s0b.Chk(4 + 12 * k, 12); long off = s0b.RU32(4 + 12 * k), ln = s0b.RU32(8 + 12 * k), seg = s0b.RU32(12 + 12 * k);
                if (only == null || only.Contains(k))
                {
                    if (seg >= segs.Count) throw PyExc.Index("list index out of range");
                    yield return (plat, k, segs[(int)seg].Sl(off, off + ln));
                }
            }
        }
    }
    static object Req(Obj o, string k) => o.TryGetValue(k, out var v) ? v : throw new PyExc("KeyError", $"'{k}'");
    static object At(List<object> l, int i) => i < l.Count ? l[i] : throw PyExc.Index("list index out of range");

    public static (long ver, long ptype, List<string> kw, List<string> lkw, Mem code) Subprogram(Mem b)
    {
        var r = new Reader(b, true);
        long ver = r.I32(), ptype = r.I32(); r.P += 12;
        if (ver >= 201608170) r.P += 4;
        List<string> Strs()
        {
            var o = new List<string>(); long n = r.I32();
            for (long i = 0; i < n; i++) { long ln = r.I32(); o.Add(b.Sl(r.P, r.P + ln).Utf8Replace()); r.P += ln; r.Align(); }
            return o;
        }
        var kw = Strs(); var lkw = 201806140 <= ver && ver < 202012090 ? Strs() : new List<string>();
        long l2 = r.I32(); var code = b.Sl(r.P, r.P + l2); r.P += l2; r.Align();
        return (ver, ptype, kw, lkw, code);
    }
}

public sealed partial class ShaderSplit
{
    static readonly string[] NV_STAGES = { "vs", "ps", "gs", "hs", "ds", "cs" };

    (List<(string st, Mem ctl, Mem code)> blocks, string why) UnityBlock(Mem code, string stage)
    {
        var o = new List<(string, Mem, Mem)>();
        if (code.N == 0) return (o, "empty program code (0 bytes)");
        if (code.N >= 0x14 && code.Eq(0x10, CTL_MAGIC))
        {
            code.Chk(8, 8); long nctl = code.RI32(8), ncode = code.RI32(12); long a = 0x10, end = a + nctl + ncode;
            Mem ctl = code.Sl(a, a + nctl), cd = code.Sl(a + nctl, end);
            string why = end <= code.N ? Check("", stage, ctl, cd) : "block out of bounds";
            if (why != null) return (new(), $"{stage ?? "None"}: {why}");
            if (end != code.N) return (new(), $"program code is {Py.Hx(code.N)} bytes, but control section + code area end at {Py.Hx(end)}");
            o.Add((stage, ctl, cd)); return (o, null);
        }
        if (code.N < 0x60) return (o, $"program code is {Py.Hx(code.N)} bytes, shorter than its 0x60 header");
        long endAll = 0x60;
        for (int i = 0; i < NV_STAGES.Length; i++)
        {
            string st = NV_STAGES[i]; long off = code.RI32(4 * (6 + i)), nctl = code.RI32(4 * (12 + i)), ncode = code.RI32(4 * (18 + i));
            if (off == -1) continue;
            long a = 0x60 + off; Mem ctl = code.Sl(a, a + nctl), cd = code.Sl(a + nctl, a + nctl + ncode);
            string why = off >= 0 && a + nctl + ncode <= code.N ? Check("", st, ctl, cd) : "block out of bounds";
            if (why != null) return (new(), $"{st}: {why}");
            o.Add((st, ctl, cd)); endAll = Math.Max(endAll, a + nctl + ncode);
        }
        if (endAll != code.N) return (new(), $"program code is {Py.Hx(code.N)} bytes, but the stage blocks end at {Py.Hx(endAll)}");
        return (o, null);
    }

    List<(string st, Mem ctl, Mem code)> UnityProgram(Mem code, string where, string stage = null)
    {
        if (stage == null && code.N >= 0x14 && code.Eq(0x10, CTL_MAGIC)) throw Red($"{where}: pre-2019.3 subprogram whose stage is not in m_ParsedForm");
        var (o, why) = UnityBlock(code, stage);
        if (why != null) { Log($"[RED] {where}: program block left out ({why})"); Cur.Skipped.Add((where, why)); }
        return o;
    }

    List<Mem> UnityScanKernels(Mem b)
    {
        var o = new List<Mem>(); long p = 0;
        while (p + 4 + 0x14 <= b.N)
        {
            long n = b.RI32(p); long c = p + 4;
            if (0x14 <= n && n <= b.N - c && (b.Eq(c + 0x10, CTL_MAGIC) || n >= 0x60 && b.Sl(c + 0x60 + Math.Max(b.I32(c + 44), 0L)).Sl(0, 4).SeqEq(Mem.Copy(CTL_MAGIC))))
            {
                var (blocks, why) = UnityBlock(b.Sl(p + 4, p + 4 + n), "cs");
                if (why == null && blocks.Count == 1 && blocks[0].st == "cs") { o.Add(b.Sl(p + 4, p + 4 + n)); p = (p + 4 + n + 3) & ~3L; continue; }
            }
            p += 4;
        }
        return o;
    }

    static object G(object o, string k) => o is Obj d && d.TryGetValue(k, out var v) ? v : null;
    static List<object> Lst(object o) => o as List<object> ?? new List<object>();
    static bool Truthy(object o) => o switch { null => false, Obj d => d.Count > 0, List<object> l => l.Count > 0, string s => s.Length > 0, Mem m => m.N > 0, long l => l != 0, bool b => b, double x => x != 0, _ => true };
    static object Or(object o) => Truthy(o) ? o : null;

    static Dictionary<object, string> UnityStages(Obj o)
    {
        var m = new Dictionary<object, string>();
        foreach (var sub in Lst(G(Or(G(o, "m_ParsedForm")), "m_SubShaders")))
            foreach (var p in Lst(G(sub, "m_Passes")))
                foreach (var (field, st) in new[] { ("progVertex", "vs"), ("progFragment", "ps"), ("progGeometry", "gs"), ("progHull", "hs"), ("progDomain", "ds") })
                    foreach (var sp in Lst(G(Or(G(p, field)), "m_SubPrograms"))) m.TryAdd(G(sp, "m_BlobIndex") ?? NullKey, st);
        return m;
    }
    static readonly object NullKey = new();

    static Dictionary<object, List<(long si, long pi, string st, object tier)>> UnityPassIndex(Obj o)
    {
        var m = new Dictionary<object, List<(long, long, string, object)>>();
        var subs = Lst(G(Or(G(o, "m_ParsedForm")), "m_SubShaders"));
        for (int si = 0; si < subs.Count; si++)
        {
            var passes = Lst(G(subs[si], "m_Passes"));
            for (int pi = 0; pi < passes.Count; pi++)
                foreach (var (field, st) in new[] { ("progVertex", "vs"), ("progFragment", "ps") })
                    foreach (var sp in Lst(G(Or(G(passes[pi], field)), "m_SubPrograms")))
                    {
                        object k = G(sp, "m_BlobIndex") ?? NullKey;
                        if (!m.TryGetValue(k, out var l)) m[k] = l = new();
                        object tier = sp is Obj spd && spd.TryGetValue("m_ShaderHardwareTier", out var t) ? t : 0L;
                        l.Add((si, pi, st, tier));
                    }
        }
        return m;
    }

    static HashSet<(string, string)> UnityKwPairs(List<(string g, string st, HashSet<string> kw, string key)> progs)
    {
        var by = new Dictionary<string, (List<(HashSet<string>, string)> vs, List<(HashSet<string>, string)> ps)>(StringComparer.Ordinal); var order = new List<string>();
        foreach (var (g, st, kw, key) in progs)
        {
            if (!by.TryGetValue(g, out var e)) { by[g] = e = (new(), new()); order.Add(g); }
            (st == "vs" ? e.vs : e.ps).Add((kw, key));
        }
        var pairs = new HashSet<(string, string)>();
        foreach (var g in order)
        {
            var (vss, pss) = by[g];
            if (pss.Count == 0) continue;
            foreach (var (kw, vk) in vss)
            {
                var same = pss.Where(x => x.Item1.SetEquals(kw)).Select(x => x.Item2).ToList();
                if (same.Count == 0)
                {
                    int dmin = pss.Min(x => SymDiff(kw, x.Item1));
                    same = pss.Where(x => SymDiff(kw, x.Item1) == dmin).Select(x => x.Item2).ToList();
                }
                foreach (var pk in same) pairs.Add((vk, pk));
            }
        }
        return pairs;
    }
    static int SymDiff(HashSet<string> a, HashSet<string> b) => a.Count(x => !b.Contains(x)) + b.Count(x => !a.Contains(x));

    static HashSet<object> UnityCodeBlobs(Obj o)
    {
        var progs = new List<object>();
        foreach (var sub in Lst(G(Or(G(o, "m_ParsedForm")), "m_SubShaders")))
            foreach (var p in Lst(G(sub, "m_Passes")))
                foreach (var f in new[] { "progVertex", "progFragment", "progGeometry", "progHull", "progDomain" })
                    progs.Add(Or(G(p, f)) ?? new Obj());
        if (!progs.Any(p => p is Obj d && d.ContainsKey("m_ParameterBlobIndices"))) return null;
        var s = new HashSet<object>();
        foreach (var p in progs) foreach (var tier in Lst(G(p, "m_PlayerSubPrograms"))) foreach (var sp in Lst(tier)) s.Add(sp is Obj spd && spd.TryGetValue("m_BlobIndex", out var bi) ? bi : throw new PyExc("KeyError", "'m_BlobIndex'"));
        return s;
    }

    List<object> KernelVariants(Obj k, string where)
    {
        if (k.TryGetValue("uniqueVariants", out var u)) return Lst(u);
        if (k.TryGetValue("variantMap", out var vm)) return Lst(vm).Select(p => G(p, "second")).ToList();
        if (k.ContainsKey("code")) return new List<object> { k };
        throw Red($"{where}: ComputeShader kernel {PyStr(G(k, "name") ?? "?")} of an unknown layout (fields [{string.Join(", ", k.Keys.OrderBy(x => x, Py.StrComparer).Select(x => $"'{x}'"))}]): no uniqueVariants, variantMap or code");
    }
    /// <summary>f-string 里的 {值}：字符串原样，bytes 按 repr。</summary>
    static string PyStr(object o) => o switch { null => "None", string s => s, Mem m => PyBytesRepr(m), bool b => b ? "True" : "False", _ => Convert.ToString(o, System.Globalization.CultureInfo.InvariantCulture) };

    List<Sh> UnityCompute(Mem x, string @base, Dictionary<string, UNode> trees)
    {
        var o = new List<Sh>();
        try
        {
            foreach (var (cid, pid, ob) in UnityFs.SerializedObjects(x, Common, new HashSet<long> { UnityFs.CLASS_COMPUTE_SHADER }, trees))
                foreach (var v in Lst(ob.TryGetValue("variants", out var vv) ? vv : throw new PyExc("KeyError", "'variants'")))
                    foreach (var k in Lst(G(v, "kernels") ?? throw new PyExc("KeyError", "'kernels'")))
                    {
                        var kd = k as Obj ?? new Obj();
                        var kvs = KernelVariants(kd, $"{@base}#{PyStr(G(ob, "m_Name"))}");
                        for (int i = 0; i < kvs.Count; i++)
                        {
                            string where = $"{@base}#{PyStr(G(ob, "m_Name"))}#{PyStr(G(kd, "name"))}.{i}";
                            var code = G(kvs[i], "code") is Mem cm ? cm : throw new PyExc("KeyError", "'code'");
                            foreach (var (st, ctl, cd) in UnityProgram(code, where, "cs")) o.Add(new Sh(where, st, ctl, cd));
                        }
                    }
        }
        catch (NoTree)
        {
            if (!Second) throw;
            o = new List<Sh>();
            foreach (var (cid, pid, b) in UnityFs.RawObjects(x, Common, new HashSet<long> { UnityFs.CLASS_COMPUTE_SHADER }))
            {
                long n = b.I32(0); string name = b.Sl(4, 4 + n).Utf8Replace();
                var ks = UnityScanKernels(b);
                for (int i = 0; i < ks.Count; i++)
                    foreach (var (st, ctl, cd) in UnityProgram(ks[i], $"{@base}#{name}#kernel{i}", "cs")) o.Add(new Sh($"{@base}#{name}#kernel{i}", st, ctl, cd));
            }
        }
        return o;
    }

    void UnityShaders(Mem d, string label, List<Sh> o, Dictionary<string, UNode> trees)
    {
        if (Common == null) throw Red($"{label}: a Unity asset, but main has no Unity common string table");
        bool bundle = d.StartsWith("UnityFS\0"u8);
        IEnumerable<(string, Mem)> sers; string engine;
        if (bundle) { sers = UnityFs.BundleFiles(d); engine = UnityFs.BundleVersion(d); } else { sers = new[] { ("", d) }; engine = ""; }
        foreach (var (node, x) in sers)
        {
            if (!UnityFs.IsSerialized(x)) continue;
            string nlab = node.Length > 0 ? ":" + node : "";
            try
            {
                foreach (var (cid, pid, ob) in UnityFs.SerializedObjects(x, Common, new HashSet<long> { UnityFs.CLASS_SHADER }, trees, layouts: Second, engine: engine))
                {
                    object nameO = ob.TryGetValue("m_ParsedForm", out var pf) ? (G(pf, "m_Name") ?? throw new PyExc("KeyError", "'m_Name'")) : (ob.TryGetValue("m_Name", out var mn) ? mn : "?");
                    string name = PyStr(nameO);
                    var stages = UnityStages(ob); var passes = UnityPassIndex(ob); var progs = new List<(string, string, HashSet<string>, string)>();
                    foreach (var (plat, k, sp) in UnityFs.ShaderPrograms(ob, UnityCodeBlobs(ob)))
                    {
                        string where = $"{label}{nlab}#{name}#var{PyStr(plat)}.{k}";
                        var sub = UnityFs.Subprogram(sp); var kw = new HashSet<string>(sub.kw); kw.UnionWith(sub.lkw);
                        var got = UnityProgram(sub.code, where, stages.TryGetValue(k, out var stg) ? stg : null);
                        foreach (var (st, ctl, cd) in got) o.Add(new Sh(where, st, ctl, cd));
                        if (got.Count == 1 && (got[0].st == "vs" || got[0].st == "ps"))
                            if (passes.TryGetValue(k, out var pl))
                                foreach (var (si, pi, st, tier) in pl)
                                    if (st == got[0].st) progs.Add(($"{PyStr(plat)}\0{si}\0{pi}\0{PyStr(tier)}", st, kw, Skey(got[0].ctl, got[0].code)));
                    }
                    Cur.UnityPairs.UnionWith(UnityKwPairs(progs));
                }
            }
            catch (LayoutMismatch e) { throw Red($"{label}{nlab}: {e.Message}"); }
            o.AddRange(UnityCompute(x, $"{label}{nlab}", trees));
        }
    }
}
