// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 共用底层（三）：Python 口径的异常与字符串小件。原先 nxsh（NxshFormats.cs 的 static class Py）与 split（split/Mem.cs 的 static class Py）
// 各写一份，成员大半重叠；这里取并集，同名成员取 Python 口径更全的那个（isspace 用 Unicode White_Space 的并集）。
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Text;

namespace S2A.OnPhone.Common;

/// <summary>Python 异常的替身：Name = type(e).__name__，Message = str(e)。scan_counted 按 Name: Message 记进跳过表。</summary>
public class PyExc : Exception
{
    public readonly string Name;
    public PyExc(string name, string msg) : base(msg) { Name = name; }
    public static PyExc Struct(string m) => new("error", m);
    public static PyExc Value(string m) => new("ValueError", m);
    public static PyExc Index(string m = "index out of range") => new("IndexError", m);
}

// nxsh 侧的异常族（成员名与 Python 异常类型同名；Name 供按名判类的地方用）
public class PyError : PyExc { public PyError(string m, string name = "Exception") : base(name, m) { } }
public class PyValueError : PyError { public PyValueError(string m) : base(m, "ValueError") { } }
public class PyStructError : PyError { public PyStructError(string m = "unpack out of range") : base(m, "error") { } }
public class PyIndexError : PyError { public PyIndexError(string m = "index out of range") : base(m, "IndexError") { } }
public class PyKeyError : PyError { public PyKeyError(string m) : base(m, "KeyError") { } }
public class PyRuntimeError : PyError { public PyRuntimeError(string m) : base(m, "RuntimeError") { } }
public class PyOSError : PyError { public PyOSError(string m) : base(m, "OSError") { } }
public class PyUnicodeError : PyValueError { public PyUnicodeError(string m) : base(m) { } }
public class ZlibError : PyError { public ZlibError(string m) : base(m, "error") { } }
public class LzmaError : PyError { public LzmaError(string m) : base(m, "LZMAError") { } }
public class Lz4Error : PyError { public Lz4Error(string m) : base(m, "LZ4BlockError") { } }

/// <summary>Python 口径的小工具：十六进制格式、字符串比较、空白切分、UTF-8 替换解码。</summary>
public static class Py
{
    public static readonly Encoding Utf8Strict = new UTF8Encoding(false, true);
    public static readonly Encoding Utf8Replace = new UTF8Encoding(false, false);
    public static readonly UTF8Encoding Utf8NoBom = new(false);
    static readonly UTF8Encoding Utf8Lax = new(false, false);
    static readonly UTF8Encoding Utf8StrictEx = new(false, true);

    /// <summary>f'{v:#x}'</summary>
    public static string Hx(long v) => v < 0 ? "-0x" + (-v).ToString("x") : "0x" + v.ToString("x");
    public static string Hx(ulong v) => "0x" + v.ToString("x");
    /// <summary>f'{v:x}'</summary>
    public static string X(long v) => v < 0 ? "-" + (-v).ToString("x") : v.ToString("x");
    public static string Hex(ReadOnlySpan<byte> b) => Convert.ToHexStringLower(b);
    /// <summary>'{:x}'.format(n)（负数带负号）</summary>
    public static string Hex(long v) => v < 0 ? "-" + ((ulong)(-v)).ToString("x") : v.ToString("x");
    public static string Latin1(ReadOnlySpan<byte> b) { var c = new char[b.Length]; for (int i = 0; i < b.Length; i++) c[i] = (char)b[i]; return new string(c); }
    public static byte[] Cat(List<byte[]> parts)
    {
        long n = 0; foreach (var p in parts) n += p.Length;
        var r = new byte[n]; long o = 0; foreach (var p in parts) { Buffer.BlockCopy(p, 0, r, (int)o, p.Length); o += p.Length; }
        return r;
    }
    public static uint U32(ReadOnlySpan<byte> b, long o) { if (o < 0 || o + 4 > b.Length) throw new PyStructError(); return BinaryPrimitives.ReadUInt32LittleEndian(b.Slice((int)o)); }
    public static ulong U64(ReadOnlySpan<byte> b, long o) { if (o < 0 || o + 8 > b.Length) throw new PyStructError(); return BinaryPrimitives.ReadUInt64LittleEndian(b.Slice((int)o)); }
    public static byte[] Slice(byte[] b, long a, long e) { if (a < 0) a = 0; if (e > b.Length) e = b.Length; if (a > b.Length) a = b.Length; if (e < a) e = a; return b.AsSpan((int)a, (int)(e - a)).ToArray(); }
    public static bool Starts(ReadOnlySpan<byte> b, ReadOnlySpan<byte> p) => b.Length >= p.Length && b.Slice(0, p.Length).SequenceEqual(p);

    /// <summary>Python str 比较（按码点）：等同 UTF-8 字节序。</summary>
    public static int Cmp(string a, string b)
    {
        int i = 0, j = 0;
        while (i < a.Length && j < b.Length)
        {
            int ca = Cp(a, ref i), cb = Cp(b, ref j);
            if (ca != cb) return ca < cb ? -1 : 1;
        }
        bool ea = i >= a.Length, eb = j >= b.Length;
        return ea && eb ? 0 : ea ? -1 : 1;
    }
    static int Cp(string s, ref int i)
    {
        char c = s[i];
        if (char.IsHighSurrogate(c) && i + 1 < s.Length && char.IsLowSurrogate(s[i + 1])) { int r = char.ConvertToUtf32(c, s[i + 1]); i += 2; return r; }
        i++; return c;
    }
    public static readonly Comparer<string> StrComparer = Comparer<string>.Create(Cmp);

    /// <summary>Python str.isspace 的字符集（str.split() 无参的分隔）。两版旧实现的并集：u2000–u200a / u2028 / u2029 / u3000 与 Unicode White_Space 都算。
    /// 码点写成 (char)0xXXXX：源码里直接写 \u2028 / \u2029 会被 C# 当换行（Unicode 转义在词法分析前展开）</summary>
    public static bool IsSpace(char c)
    {
        if (c <= (char)0xff) return c is '\t' or '\n' or '\v' or '\f' or '\r' or '\x1c' or '\x1d' or '\x1e' or '\x1f' or ' ' or '\x85' or '\xa0';
        return (c >= (char)0x2000 && c <= (char)0x200a) || c == (char)0x1680 || c == (char)0x2028 || c == (char)0x2029
            || c == (char)0x202f || c == (char)0x205f || c == (char)0x3000 || char.IsWhiteSpace(c);
    }
    /// <summary>' '.join(s.split())</summary>
    public static string JoinWs(string s)
    {
        var sb = new StringBuilder(s.Length); bool pend = false;
        foreach (char c in s)
        {
            if (IsSpace(c)) { pend = sb.Length > 0; continue; }
            if (pend) { sb.Append(' '); pend = false; }
            sb.Append(c);
        }
        return sb.ToString();
    }
    /// <summary>s[:n]（按码点截）</summary>
    public static string Cut(string s, int n)
    {
        int i = 0, k = 0;
        while (i < s.Length && k < n) { i += char.IsHighSurrogate(s[i]) && i + 1 < s.Length && char.IsLowSurrogate(s[i + 1]) ? 2 : 1; k++; }
        return s.Substring(0, i);
    }
    /// <summary>s.split()（Python 无参切分）</summary>
    public static List<string> SplitWs(string s)
    {
        var o = new List<string>(); var sb = new StringBuilder();
        foreach (char c in s)
        {
            if (IsSpace(c)) { if (sb.Length > 0) { o.Add(sb.ToString()); sb.Clear(); } }
            else sb.Append(c);
        }
        if (sb.Length > 0) o.Add(sb.ToString());
        return o;
    }
    /// <summary>s.strip()</summary>
    public static string Strip(string s)
    {
        int a = 0, b = s.Length;
        while (a < b && IsSpace(s[a])) a++;
        while (b > a && IsSpace(s[b - 1])) b--;
        return s.Substring(a, b - a);
    }

    /// <summary>bytes.decode('utf-8', 'replace')：与 CPython 的替换规则一致（每个最长的非法前缀换一个 U+FFFD）。.NET 的 UTF8Encoding 替换走同一规则（WHATWG / Unicode 推荐做法）。</summary>
    public static string DecodeUtf8Replace(ReadOnlySpan<byte> b) => Utf8Lax.GetString(b);
    /// <summary>bytes.decode('utf-8')（严格）：失败抛 UnicodeDecodeError。</summary>
    public static string DecodeUtf8(ReadOnlySpan<byte> b)
    {
        try { return Utf8StrictEx.GetString(b); }
        catch (DecoderFallbackException) { throw new PyExc("UnicodeDecodeError", "'utf-8' codec can't decode bytes"); }
    }
    public static bool TryUtf8(ReadOnlySpan<byte> b, out string s)
    {
        try { s = Utf8StrictEx.GetString(b); return true; } catch (DecoderFallbackException) { s = null; return false; }
    }
}
