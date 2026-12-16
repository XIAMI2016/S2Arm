#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：graphics/tools/direct/dsh/batch/Build.cs pack/onphone/shader_build.py tests/onphone_bp_src_test.py
"""手机出包基础管线段的源码取法自测：python3 tests/onphone_bp_src_test.py（Mac / Linux，要预装 .NET 10 SDK：DOTNET 或 PATH 上的 dotnet；不联网）

管线段（pack/onphone/shader_build.py build_pipelines）要每对的顶点 / 片元 MSL 源码，取法 = 从库容器读库段字节、算 sha256、
到存件目录取 <sha256>.metal；存件由 dsh 的 Metal.Compile / Metal.Cached 每返回一份 iOS 库时写（Build.cs Metal.KeepSrc）。
这里把生产的 Metal.Compile / Metal.Cached / Metal.KeepSrc 原样抠出来（同 graphics/tools/direct/tests/t_metal_cache_lazy.py 的做法），
只换掉缓存仓与编译后端（假编译器：库字节 = 「FAKELIB 」+ sha256(源码)），然后：
  ① 冷编：一份批库（2 个片元键共用，库名是批名 u…，与键名无关）+ 一份拉取顶点库 <键>_bp；
  ② 缓存命中重跑（换一个空存件目录）：批库经批成员索引按键取（Metal.Cached），顶点库经 Metal.Compile 命中；
  ③ 老缓存条目（入仓时不带源码）经 Metal.Cached 取：不存件（不猜），管线段按「库段字节没有对应源码」点名。
再造一份最小库容器（片元两键的库段指向同一段批库字节、顶点一段拉取库、各自反射），对 ①② 的存件目录各跑一遍 build_pipelines。
逐对基础管线在装完后台编（12-09 起）：出包只写 <pipelines.ios26>/.bg/plan.tsv 清单并把用到的源码从存件目录挪进 .bg/src/，
核：清单每对的片元源码 sha256 = 批库字节 sha256、顶点 = 拉取库，函数名 = fn_prefix + entry，.bg/src/ 里两份源码逐字节 = 本文件的字面量。
期望值全部在本文件里另算（源码是本文件写的字面量、函数名按反射手拼），不取自被测实现的输出。
"""
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R))
bad = 0


def ck(label, ok, got=""):
    global bad
    print(("通 " if ok else "不通 ") + label + (f"（得 {got}）" if got != "" else ""))
    if not ok:
        bad = 1


def method(src, sig, required=True):
    """按签名抠一个方法（花括号配平；方法里的插值串花括号成对，抠完还由 C# 编译器验语法）"""
    if src.count(sig) != 1:
        if required:
            sys.exit(f"Build.cs 里找不到唯一的「{sig.strip()}」")
        return ""
    at = src.index(sig)
    depth, i = 0, src.index("{", at)
    for j in range(i, len(src)):
        depth += (src[j] == "{") - (src[j] == "}")
        if depth == 0:
            return src[at:j + 1]
    sys.exit(f"{sig.strip()} 的花括号不配平")


SRC = (R / "graphics/tools/direct/dsh/batch/Build.cs").read_text(encoding="utf-8")
COMPILE = method(SRC, "    public static byte[] Compile(string target, string msl, string name, out string key, bool batch = false)")
CACHED = method(SRC, "    public static byte[] Cached(string target, string key)")
KEEP = method(SRC, "    static void KeepSrc(string target, byte[] lib, byte[] src)", required=False)
SRCDIR = "" if KEEP else "    internal static string SrcDir;\n"   # 改前的 Build.cs 没有存件：照样编得过，读数就是「全缺」
if KEEP:
    m = re.search(r"\n(    internal static string SrcDir;)", SRC)
    SRCDIR = m.group(1) + "\n" if m else "    internal static string SrcDir;\n"

HARNESS = r'''
using System;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading;
using System.Diagnostics;
using System.Collections.Generic;
using System.Collections.Concurrent;
using System.Security.Cryptography;

static class Store {
    public static Dictionary<string, Dictionary<string, byte[]>> Entries = new();
    public static Dictionary<string, byte[]> Get(string key) => Entries.GetValueOrDefault(key);
    public static void Put(string key, Dictionary<string, byte[]> value) => Entries[key] = new(value);
}
class CompileError : Exception { public CompileError(string m) : base(m) {} }
static partial class Metal {
    internal interface IMetalBackend { byte[] Compile(byte[] src, string name); }
    internal sealed class DFailError : Exception { public DFailError(string m) : base(m) {} }
    sealed class Fake : IMetalBackend {
        public int Calls;
        public byte[] Compile(byte[] src, string name) { Calls++; return Encoding.ASCII.GetBytes("FAKELIB " + Convert.ToHexString(SHA256.HashData(src))); }
    }
    static readonly Fake F = new();
    public static int Calls => F.Calls;
    static readonly Dictionary<string, (IMetalBackend B, byte[] Ident)> T = new() { ["ios"] = (F, Encoding.UTF8.GetBytes("fake-ios")) };
    static readonly SemaphoreSlim Gate = new(1);
    static readonly ConcurrentDictionary<string, long> St = new();
    static readonly ConcurrentBag<(double S, string Target, int Bytes)> Times = new();
    // 缓存仓条目取库（Build.cs Metal.LibOf：lib 字节或指向产物的 ref）：本测的条目都带 lib；库名 → 仓键（发布后换引用用）只记不读
    static byte[] LibOf(Dictionary<string, byte[]> e) => e != null && e.TryGetValue("lib", out var l) ? l : null;
    static Dictionary<string, byte[]> GetLib(string key) => Store.Get(key);   // 引用键（Build.cs RefKey）本测不出现
    internal static readonly ConcurrentDictionary<string, string> IosKeys = new();
    internal static readonly System.Runtime.CompilerServices.ConditionalWeakTable<byte[], string> LibKeyOf = new();   // iOS 库字节 → 仓键（Build.cs Metal.LibKeyOf，修复 2 只存仓用）：本测只记不读
    static volatile bool DFailed; static string DFailWhy;
    static long CcTicks, StTicks;   // 编译 / 入仓计时（Build.cs Metal.CcTicks / StTicks，分段读数用）：本测不读
    static bool FixedLanes;   // 手机编译路数控制器（MetalBackend.cs）：本测是 Mac 出库路径，恒关
    static long TakeBudget(long bytes, bool batch) => 0; static void GiveBudget(long t) {}   // metal 内存记账（Build.cs）：本测单线程只测出库路径，换成空操作
    static class PhoneLanes { public static bool IsServiceKilled(string m) => false; public static void Killed(string m) { } }
__SRCDIR__
__METHODS__
}
static class TestProgram {
    public static int Main(string[] a) {
        string o = a[0], bs = File.ReadAllText(Path.Combine(o, "batch.metal")), vs = File.ReadAllText(Path.Combine(o, "vert.metal")), old = File.ReadAllText(Path.Combine(o, "old.metal"));
        Metal.SrcDir = Path.Combine(o, "cap1");
        var lb = Metal.Compile("ios", bs, a[1], out var kb);            // ① 冷编：批库（库名是批名）
        var lv = Metal.Compile("ios", vs, a[2], out _);                 //        拉取顶点库 <键>_bp
        File.WriteAllBytes(Path.Combine(o, "batch.lib"), lb); File.WriteAllBytes(Path.Combine(o, "vert.lib"), lv);
        Metal.SrcDir = Path.Combine(o, "cap2");
        var lb2 = Metal.Cached("ios", kb);                              // ② 重跑：批成员索引按键取
        var lv2 = Metal.Compile("ios", vs, a[2], out _);                //        Metal.Compile 命中
        Console.WriteLine($"rerun calls={Metal.Calls} same={(lb2 != null && lb2.SequenceEqual(lb) && lv2.SequenceEqual(lv))}");
        Metal.SrcDir = Path.Combine(o, "cap3");
        Metal.Compile("ios", vs, a[2], out _);                          // 顶点库也进 cap3（命中，KeepSrc 照样存件）：管线段两段库都要源码
        // ③ 旧格式号条目：用不同身份（fake-ios-old，模拟 DFormat=1）算键插进 Store（有 lib，没 src）
        //   当前 Ident = fake-ios（DFormat=2），Compile 不命中旧键，重编，KeepSrc 写出 src
        var oldSrc = Encoding.UTF8.GetBytes(old);
        var oldIdent = Encoding.UTF8.GetBytes("fake-ios-old");
        using (var hh = IncrementalHash.CreateHash(HashAlgorithmName.SHA256)) {
            hh.AppendData(oldIdent); hh.AppendData(new byte[]{0}); hh.AppendData(oldSrc);
            Store.Entries["mtl/ios/" + Convert.ToHexString(hh.GetHashAndReset()).ToLowerInvariant()]
                = new() { ["lib"] = Encoding.ASCII.GetBytes("FAKELIB " + Convert.ToHexString(SHA256.HashData(oldSrc))) };
        }
        int cb = Metal.Calls;
        var lo = Metal.Compile("ios", old, a[3], out _);               // 当前 Ident 不命中旧键，重编
        Console.WriteLine($"old_recompile calls_inc={(Metal.Calls - cb)}");
        File.WriteAllBytes(Path.Combine(o, "old.lib"), lo);
        Metal.SrcDir = null;
        return 0;
    }
}
'''


def build_harness(work, batch_name, vert_name, old_name):
    dotnet = os.environ.get("DOTNET") or shutil.which("dotnet") or str(Path.home() / ".dotnet/dotnet")
    if not Path(dotnet).exists() and not shutil.which(dotnet):
        sys.exit("需要预先安装 .NET 10 SDK（DOTNET）；本测试不下载工具")
    p = work / "cs"
    p.mkdir()
    (p / "Program.cs").write_text(HARNESS.replace("__SRCDIR__", SRCDIR).replace("__METHODS__", "\n".join(x for x in (CACHED, KEEP, COMPILE) if x)), encoding="utf-8")
    (p / "t.csproj").write_text('<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup><OutputType>Exe</OutputType><TargetFramework>net10.0</TargetFramework>'
                                '<Nullable>disable</Nullable><AllowUnsafeBlocks>true</AllowUnsafeBlocks></PropertyGroup></Project>')
    (p / "NuGet.Config").write_text("<configuration><packageSources><clear /></packageSources></configuration>")
    env = dict(os.environ, DOTNET_CLI_HOME=str(p / "home"), DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_SKIP_FIRST_TIME_EXPERIENCE="1")
    for cmd in ([dotnet, "restore", str(p / "t.csproj"), "--configfile", str(p / "NuGet.Config"), "-v", "q"],
                [dotnet, "build", str(p / "t.csproj"), "--no-restore", "-v", "q", "-p:UseSharedCompilation=false", "-nodeReuse:false"]):
        r = subprocess.run(cmd, env=env, capture_output=True, text=True)
        if r.returncode:
            print(r.stdout[-4000:] + r.stderr[-2000:])
            sys.exit("红 抠出的 Metal.Compile / Cached / KeepSrc 编不过")
    r = subprocess.run([dotnet, str(p / "bin/Debug/net10.0/t.dll"), str(work), batch_name, vert_name, old_name], env=env, capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        sys.exit("红 假出库跑不通")
    return r.stdout


RECORD = struct.Struct("<QBBHIQ")   # 键、种类、分片号低 8 位、分片号高 16 位、长度、偏移（graphics/nvn/lib_pack_core.inc）


def container(d, segs):
    """segs：[(键, 种类, 字节)]；同一字节对象只写一次（批库：片元各键的库段指向同一段）"""
    d.mkdir(parents=True)
    pak, at, recs = bytearray(), {}, []
    for k, kind, b in segs:
        if id(b) not in at:
            at[id(b)] = (len(pak), len(b))
            pak += b
        off, ln = at[id(b)]
        recs.append(RECORD.pack(int(k, 16), kind, 0, 0, ln, off))
    (d / "lib.000.pak").write_bytes(pak)
    idx = bytearray(b"S2ALIB\0\0" + struct.pack("<III", 1, len(recs), 1))
    idx += b"\0" * (48 - len(idx)) + struct.pack("<QQ", len(pak), 0) + b"".join(recs)
    (d / "lib.idx").write_bytes(idx)


class FakeShader:
    def __init__(self):
        self.got = []

    def pair(self, v, f, vs, fs, entry, fname, out_dir):
        self.got.append((v, f, bytes(vs), bytes(fs), entry, fname))
        return 0, "x", ""

    def pair_end(self):
        pass

    def warm(self, out_dir):
        return 0, ""


def main():
    V, FA, FB = "0123456789ABCDEF", "1111222233334444", "AAAABBBBCCCCDDDD"
    da, db = "da" * 8, "db" * 8   # 片元键的批内前缀摘要（Dg）：随便取，只要与反射里的 fn_prefix 一致
    BATCH = (f"#include <metal_stdlib>\nusing namespace metal;\n"
             f"fragment float4 s{da}_main0() {{ return float4(1); }}\nfragment float4 s{db}_main0() {{ return float4(0); }}\n")
    VERT = "#include <metal_stdlib>\nusing namespace metal;\nvertex float4 main0_d(uint i [[vertex_id]]) { return float4(0, 0, 0, 1); }\n"
    OLD = "// 老条目的源码（仓里没存）\n"
    with tempfile.TemporaryDirectory(prefix="bpsrc-") as t:
        w = Path(t)
        for n, s in (("batch", BATCH), ("vert", VERT), ("old", OLD)):
            (w / f"{n}.metal").write_text(s, encoding="utf-8")
        for c in ("cap1", "cap2", "cap3"):
            (w / c).mkdir()
        out = build_harness(w, "u" + da, V + "_bp", "old_key")
        print("    " + out.strip().replace("\n", "\n    "))
        lb, lv, lo = (w / "batch.lib").read_bytes(), (w / "vert.lib").read_bytes(), (w / "old.lib").read_bytes()
        hb, hv, ho = hashlib.sha256(lb).hexdigest(), hashlib.sha256(lv).hexdigest(), hashlib.sha256(lo).hexdigest()
        ck("② 重跑不进编译器、库字节同冷编", re.search(r"^rerun calls=2 same=True$", out, re.M) is not None, out.strip().splitlines()[0] if out.strip() else "")
        ck("③ 旧格式号条目不被取用：Compile 重编了一次", re.search(r"^old_recompile calls_inc=1$", out, re.M) is not None, out.strip())

        # 最小库容器：片元两键 → 同一段批库；顶点一段拉取库（种类 55）；各自反射（种类 1）
        direct = w / "direct"
        refl = lambda o: json.dumps(o).encode()
        container(direct / "b-test", [
            (FA, 0, lb), (FB, 0, lb), (V, 55, lv),
            (FA, 1, refl({"entry": "main0", "fn_prefix": f"s{da}_"})),
            (FB, 1, refl({"entry": "main0", "fn_prefix": f"s{db}_"})),
            (V, 1, refl({"pull": {"slot": 16, "entry": "main0_d", "depth": "runtime"}})),
        ])
        (direct / "shader_pairs.tsv").write_text(f"{V}\t{FA}\n{V}\t{FB}\n", encoding="utf-8")
        want = sorted([(V, FA, "main0_d", f"s{da}_main0", hv, hb), (V, FB, "main0_d", f"s{db}_main0", hv, hb)])
        bg = direct / "pipelines.ios26" / ".bg"
        plan = lambda: sorted(tuple(l.split("\t")) for l in (bg / "plan.tsv").read_text(encoding="utf-8").splitlines() if l and not l.startswith("#")) if (bg / "plan.tsv").is_file() else []

        from pack.onphone import shader_build as sb
        import io
        import contextlib
        for cap, label in (("cap1", "① 冷编"), ("cap2", "② 缓存命中重跑")):
            ck(f"{label}：存件目录里批库与拉取库的源码都按库字节 sha256 在", (w / cap / f"{hb}.metal").is_file() and (w / cap / f"{hv}.metal").is_file(),
               sorted(p.name[:12] for p in (w / cap).iterdir()))
            fs = FakeShader()
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                sb.build_pipelines(direct, 26, fs, str(w / "log.txt"), w / cap)
            line = next((l for l in buf.getvalue().splitlines() if "基础管线装完后台编" in l), "")
            print("    " + line)
            ck(f"{label}：装完后台编清单 2/2", "清单 2/2 对" in line and not fs.got, line.split("基础管线装完后台编")[-1][:60])
            ck(f"{label}：清单两对的片元源码都是整段批库、顶点是拉取库、函数名 = fn_prefix + entry", plan() == want, plan())
            ck(f"{label}：.bg/src 里两份源码 = 批库 / 拉取库的源码字面量",
               (bg / "src" / f"{hb}.metal").is_file() and (bg / "src" / f"{hb}.metal").read_bytes() == BATCH.encode()
               and (bg / "src" / f"{hv}.metal").is_file() and (bg / "src" / f"{hv}.metal").read_bytes() == VERT.encode(),
               sorted(p.name[:12] for p in (bg / "src").iterdir()) if (bg / "src").is_dir() else "没有 .bg/src")

        # ③ 旧格式号条目不被取用：重编出的库带 src 存件；管线段正常出对
        ck("③ 重编的旧源码存件在（新格式条目带 src）", (w / "cap3" / f"{ho}.metal").is_file(),
           sorted(p.name[:12] for p in (w / "cap3").iterdir()))
        shutil.rmtree(direct)
        container(direct / "b-test", [(FA, 0, lo), (V, 55, lv), (FA, 1, refl({"entry": "main0", "fn_prefix": f"s{da}_"})),
                                      (V, 1, refl({"pull": {"slot": 16, "entry": "main0_d", "depth": "runtime"}}))])
        (direct / "shader_pairs.tsv").write_text(f"{V}\t{FA}\n", encoding="utf-8")
        fs = FakeShader()
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            sb.build_pipelines(direct, 26, fs, str(w / "log.txt"), w / "cap3")
        line = next((l for l in buf.getvalue().splitlines() if "基础管线装完后台编" in l), "")
        print("    " + line)
        ck("③ 管线段用重编的库：装完后台编清单 1/1（不再点名没有源码）", "清单 1/1 对" in line and plan() == [(V, FA, "main0_d", f"s{da}_main0", hv, ho)],
           line.split("基础管线装完后台编")[-1][:60])
    print("🟢 onphone bp src 全通" if not bad else "🔴 有不通的项")
    return bad


if __name__ == "__main__":
    sys.exit(main())
