#!/usr/bin/env python3
# 存储缓冲逐字读合并（S2A.Dsh DshCompiler.WideLoads，经 dsh_cmp --fn wide_loads 调；照 nxnative dmsh_wide.py（MIT）改成适配加固后的写法）。
# 片段照时之笛（Switch 2）着色器的真实写法手写（SPIRV-Cross 输出 + gal_spvx.c 加固：每个字 min(下标, 末项)）。期望按规则手推（不跑被测实现）：
#   ① 同一只读缓冲、同一根值、字节偏移 0/4/8/12 → 一次 packed_uint4，整段都有效时用固定分量，越过绑定末端和地址回绕时各字按原索引钳位
#   ② 偏移 220/224（根值的 16 字节格里第 3、4 个字跨格）→ 不合并（一串要从 16 字节边界起）；偏移 0/4/8 → packed_uint3
#   ③ 两个字之间有存储 / 给已有变量赋值 / 花括号 → 不合并
#   ④ 末项表达式不同 → 不合并；不是只读缓冲（device 不带 const）→ 不合并；低位的字不是先读的 → 不合并
#   ⑤ 两个函数体里同名的变量各管各的（函数体按第 0 列的 '{' '}' 分段）
#   ⑥ GPU 对拍：2/3/4 字读，覆盖缓冲比向量短的情况、四种字节余数、跨尾部和从负偏移回到 0，按原字节地址逐字手算
#   --self-check：仅去掉逐字回退中的 30 位掩码，末字到首字的回绕必须与逐字期望不符。
#   DSH_CMP_DLL 指向旧版会看到长度 10、首字节偏移 −12 的第四个字错误地读到末字。用法：python3 graphics/tools/direct/tests/t_dsh_wide.py
import os, sys
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE); import dshfn

HEAD = """#include <metal_stdlib>
using namespace metal;
struct _27
{
    uint _m0[1];
};
struct spvDescriptorSetBuffer0
{
    %s _27* vp_s2 [[id(5)]];
};
vertex main0_out main0(constant spvDescriptorSetBuffer0& spvDescriptorSet0 [[buffer(0)]])
{
    uint _1580 = max(_1578, 1u) - 1u;
"""
def f(body, ro=True, tail="}\n"): return HEAD % ("const device" if ro else "device") + body + tail
def load(i, last="_1580"): return f"(*spvDescriptorSet0.vp_s2)._m0[min({i}, {last})]"
FOUR = "".join(f"    uint _i{k} = uint(int(uint(_149{f' + {4*k}' if k else ''}) >> uint(2)));\n    float _f{k} = as_type<float>({load(f'_i{k}')});\n" for k in range(4))
checks = fails = 0
def case(name, src, want, width=0):
    global checks, fails
    got = dshfn.fn("wide_loads", src); checks += 1
    if width:
        # 辅助函数只声明一次、内含一次相应宽度的向量读，函数体的边界语义在 ⑥ 由 GPU 读回核。
        head, sep, tail = got.partition("using namespace metal;\n")
        helper, close, body = tail.partition("\n}\n")
        if sep and close and helper.count(f"uint{width} s2a_wide{width}(") == 1 and helper.count(f"packed_uint{width}") == 1:
            got = head + sep + body
    if got != want: fails += 1; print(f"✗ {name}\n--- 期望\n{want}\n--- 真结果\n{got}")
    else: print(f"✓ {name}")
# ① 四个字
want = f("    uint _i0 = uint(int(uint(_149) >> uint(2)));\n"
         "    uint4 _dmw0 = s2a_wide4((const device uint*)&(*spvDescriptorSet0.vp_s2)._m0[0], _i0, _1580);\n"
         "    float _f0 = as_type<float>(_dmw0.x);\n"
         + "".join(f"    uint _i{k} = uint(int(uint(_149 + {4*k}) >> uint(2)));\n    float _f{k} = as_type<float>(_dmw0.{'xyzw'[k]});\n" for k in range(1, 4)))
case("① 同基址连续 4 个字 → 一次 packed_uint4", f(FOUR), want, 4)
# ② 根值经 int 加法链：_155 = _149 + 16，读 _155 起的 3 个字；另有跨 16 字节格的 220/224 两个字不合并
src = ("    int _155 = _149 + 16;\n" + "".join(f"    uint _j{k} = uint(int(uint(_155{f' + {4*k}' if k else ''}) >> uint(2)));\n    float _g{k} = as_type<float>({load(f'_j{k}')});\n" for k in range(3))
       + f"    uint _a = uint(int(uint(_149 + 220) >> uint(2)));\n    float _ga = as_type<float>({load('_a')});\n"
       + f"    uint _b = uint(int(uint(_149 + 224) >> uint(2)));\n    float _gb = as_type<float>({load('_b')});\n")
want = ("    int _155 = _149 + 16;\n    uint _j0 = uint(int(uint(_155) >> uint(2)));\n"
        "    uint3 _dmw0 = s2a_wide3((const device uint*)&(*spvDescriptorSet0.vp_s2)._m0[0], _j0, _1580);\n"
        "    float _g0 = as_type<float>(_dmw0.x);\n"
        + "".join(f"    uint _j{k} = uint(int(uint(_155 + {4*k}) >> uint(2)));\n    float _g{k} = as_type<float>(_dmw0.{'xyzw'[k]});\n" for k in range(1, 3))
        + f"    uint _a = uint(int(uint(_149 + 220) >> uint(2)));\n    float _ga = as_type<float>({load('_a')});\n"
        + f"    uint _b = uint(int(uint(_149 + 224) >> uint(2)));\n    float _gb = as_type<float>({load('_b')});\n")
case("② 经加法链的 3 个字 → packed_uint3；跨 16 字节格的两个字不动", f(src), f(want), 3)
# ③ 中间有存储 / 赋值 / 花括号
two = lambda mid: (f"    uint _i0 = uint(int(uint(_149) >> uint(2)));\n    float _f0 = as_type<float>({load('_i0')});\n" + mid
                   + f"    uint _i1 = uint(int(uint(_149 + 4) >> uint(2)));\n    float _f1 = as_type<float>({load('_i1')});\n")
for nm, mid in (("存储", "    (*spvDescriptorSet0.vp_s3)._m0[0] = 1u;\n"), ("给已有变量赋值", "    _149 = _149 + 1;\n"), ("花括号", "    if (_x)\n    {\n    }\n")):
    s = f(two(mid)); case(f"③ 两字之间有{nm} → 不合并", s, s)
# ④ 末项不同 / 非只读 / 低位后读
s = f(f"    uint _i0 = uint(int(uint(_149) >> uint(2)));\n    float _f0 = as_type<float>({load('_i0', '_1581')});\n"
      f"    uint _i1 = uint(int(uint(_149 + 4) >> uint(2)));\n    float _f1 = as_type<float>({load('_i1')});\n"); case("④ 末项表达式不同 → 不合并", s, s)
s = f(FOUR, ro=False); case("④ 可写缓冲（device）→ 不合并", s, s)
s = f(f"    uint _i1 = uint(int(uint(_149 + 4) >> uint(2)));\n    float _f1 = as_type<float>({load('_i1')});\n"
      f"    uint _i0 = uint(int(uint(_149) >> uint(2)));\n    float _f0 = as_type<float>({load('_i0')});\n"); case("④ 低位的字后读 → 不合并", s, s)
# ⑤ 两个函数体各自分段：第二个函数里 _149 是另一个值，只在各自体内合并
second = "\nvertex main0_out main0_z(constant spvDescriptorSetBuffer0& spvDescriptorSet0 [[buffer(0)]])\n{\n" + two("") + "}\n"
got = dshfn.fn("wide_loads", f(two(""), tail="}\n" + second)); checks += 1
ok = got.count("uint2 _dmw") == 2 and got.count("packed_uint2") == 1 and "_dmw0" in got and "_dmw1" in got
print(("✓" if ok else "✗") + " ⑤ 两个函数体各合并一次（_dmw0、_dmw1）"); fails += not ok
# ⑥ GPU 对拍：越界时各字仍同逐字钳位（11-14：原先越界直接取第 k 个分量，读到末尾往回的另一个字）
import shutil, subprocess, tempfile
from pathlib import Path
KSRC = """#include <metal_stdlib>
using namespace metal;
struct _27
{
    uint _m0[1];
};
struct spvDescriptorSetBuffer0
{
    const device _27* vp_s2 [[id(5)]];
};
"""
for width in (2, 3, 4):
    KSRC += """kernel void check%d(constant spvDescriptorSetBuffer0& spvDescriptorSet0 [[buffer(0)]], constant uint& L [[buffer(1)]], device uint* out [[buffer(2)]], uint gid [[thread_position_in_grid]])
{
    uint _1580 = max(L, 1u) - 1u;
    int _149 = (int(gid & 31u) - 4) * 4 + int(gid >> 5u);
""" % width
    for k in range(width):
        off = f" + {4*k}" if k else ""
        KSRC += f"    uint _i{k} = uint(int(uint(_149{off}) >> uint(2)));\n    uint _f{k} = {load(f'_i{k}')};\n"
    KSRC += "".join(f"    out[gid * 4u + {k}u] = _f{k};\n" for k in range(width)) + "}\n"
GRUN = r"""#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) { @autoreleasepool {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice(); if (!d) return 2; NSError *e = nil;
    id<MTLLibrary> lib = [d newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&e];
    const unsigned T = 128, lengths[] = {1, 2, 3, 4, 10, 24, 40}; int bad = 0;
    id<MTLCommandQueue> q = [d newCommandQueue];
    for (unsigned n = 2; n <= 4; n++) {
      id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithFormat:@"check%u", n]];
      id<MTLComputePipelineState> ps = fn ? [d newComputePipelineStateWithFunction:fn error:&e] : nil;
      if (!ps) { fprintf(stderr, "%s\n", e.localizedDescription.UTF8String); return 1; }
      for (unsigned t = 0; t < sizeof lengths / sizeof *lengths; t++) {
        uint32_t L = lengths[t];
        id<MTLBuffer> data = [d newBufferWithLength:L * 4 options:MTLResourceStorageModeShared];
        uint32_t *a = data.contents; for (unsigned j = 0; j < L; j++) a[j] = 0xA000u + j;
        uint64_t addr = data.gpuAddress;
        id<MTLBuffer> out = [d newBufferWithLength:T * 16 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> en = [cb computeCommandEncoder];
        [en setComputePipelineState:ps]; [en setBytes:&addr length:8 atIndex:0]; [en setBytes:&L length:4 atIndex:1]; [en setBuffer:out offset:0 atIndex:2];
        [en useResource:data usage:MTLResourceUsageRead];
        [en dispatchThreads:MTLSizeMake(T, 1, 1) threadsPerThreadgroup:MTLSizeMake(T, 1, 1)]; [en endEncoding]; [cb commit]; [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusError) { fprintf(stderr, "%s\n", cb.error.localizedDescription.UTF8String); return 1; }
        const uint32_t *b = out.contents;
        for (unsigned g = 0; g < T; g++) for (unsigned k = 0; k < n; k++) {
            uint32_t addr = ((g & 31u) - 4u) * 4u + (g >> 5u) + k * 4u;
            unsigned i = addr / 4, last = L - 1, w = i < last ? i : last; uint32_t want = 0xA000u + w;
            if (b[g * 4 + k] != want) { if (bad++ < 6) fprintf(stderr, "L=%u gid %u word %u: %#x, want %#x\n", L, g, k, b[g * 4 + k], want); }
        }
      }
    }
    return bad != 0;
} }
"""
if shutil.which("xcrun") and shutil.which("clang"):
    kout = dshfn.fn("wide_loads", KSRC); checks += 1
    merged = all(kout.count(f"packed_uint{n}") == 1 for n in (2, 3, 4)) and dshfn.fn("wide_loads", kout) == kout
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp); (root / "k.metal").write_text(kout); (root / "run.m").write_text(GRUN)
        args = ["metal", "-O1", "-fwrapv", "-fmetal-math-mode=relaxed", "-fpreserve-invariance", str(root / "k.metal")]
        subprocess.run(["xcrun", "-sdk", "iphoneos", *args, "-mios-version-min=18.0", "-c", "-o", str(root / "k.air")], check=True)
        cm = subprocess.run(["xcrun", "-sdk", "macosx", *args, "-mmacosx-version-min=15.0", "-o", str(root / "k.metallib")], capture_output=True, text=True)
        cr = subprocess.run(["clang", "-fobjc-arc", "-O1", str(root / "run.m"), "-framework", "Metal", "-framework", "Foundation", "-o", str(root / "run")], capture_output=True, text=True)
        r = subprocess.run([str(root / "run"), str(root / "k.metallib")], capture_output=True, text=True) if cm.returncode == 0 and cr.returncode == 0 else None
        ok = merged and r is not None and r.returncode == 0
        if not ok: fails += 1
        print(("✓" if ok else "✗") + " ⑥ GPU 逐字核对 2/3/4 字、7 种缓冲长度，共 8064 个字"
              + ("" if ok else f"\n合并={merged} 编译={cm.stderr[-400:]}{cr.stderr[-200:]} 运行={(r.stderr if r else '')[-600:]}"))
        if ok and "--self-check" in sys.argv:
            checks += 1
            mutant = kout.replace(" & 0x3fffffffu, last)", " & 0xffffffffu, last)")
            if mutant == kout:
                raise RuntimeError("没有命中回绕分支")
            (root / "k.metal").write_text(mutant)
            subprocess.run(["xcrun", "-sdk", "macosx", *args, "-mmacosx-version-min=15.0", "-o", str(root / "wrong.metallib")], check=True)
            wrong = subprocess.run([str(root / "run"), str(root / "wrong.metallib")], capture_output=True, text=True)
            print("【负对照开始】")
            print(wrong.stderr[:400].rstrip())
            print("【负对照结束】")
            if wrong.returncode == 1 and "L=2 gid 3 word 1: 0xa001, want 0xa000" in wrong.stderr:
                print("负对照·预期：去掉字号回绕后，第 2 个字误读到尾项")
            else:
                print("【红】去掉字号回绕后没有在指定的字上失败")
                fails += 1
else:
    print("⑥ 跳过 GPU 对拍：本机没有 xcrun / clang（判不了，不算过）"); checks += 1; fails += 1
print(f"{'✗' if fails else '✓'} t_dsh_wide：{checks} 项，{fails} 项不符"); sys.exit(1 if fails else 0)
