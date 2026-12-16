#!/usr/bin/env python3
"""DshCompiler.ShareFmaInputs 只合并 NoContraction 的防折叠读。"""
import re, subprocess, sys, tempfile
from pathlib import Path
import dshfn

REPO = Path(__file__).resolve().parents[4]
FIX = REPO / 'tests/msl_nocontraction'


def run(*args, **kw):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True, **kw).stdout


def share(src):
    return dshfn.fn('share_fma_inputs', src)


def compile_air(src, sdk):
    minimum = '-mios-version-min=18.0' if sdk == 'iphoneos' else '-mmacosx-version-min=15.0'
    flags = ['xcrun', '-sdk', sdk, 'metal', '-w', '-O1', '-fwrapv', minimum, '-fmetal-math-mode=relaxed', '-fpreserve-invariance']
    air = src.with_suffix('.air')
    run(*flags, '-S', '-emit-llvm', src, '-o', src.with_suffix('.ll'))
    if sdk == 'macosx':
        run(*flags, '-c', src, '-o', air)
        run('xcrun', '-sdk', sdk, 'metallib', air, '-o', src.with_suffix('.metallib'))
    return src.with_suffix('.ll').read_text()


def main(d):
    # 由仓内 SPIRV-Cross 实际生成模板。矩阵版、标量版、向量版、嵌套调用均有。
    run('glslangValidator', '-V', '--target-env', 'vulkan1.1', FIX / 't.comp', '-o', d / 't.spv')
    run(sys.executable, '-c', 'import spvc_inproc,sys;sys.exit(spvc_inproc.run(sys.argv[1:]).returncode)',
        '--msl', '--msl-version', '30100', '--msl-decoration-binding', d / 't.spv', '--output', d / 'base.metal', cwd=REPO / 'translator')
    base = (d / 'base.metal').read_text()
    # 再放一组标量，含分支。保留同一输入的显式分步舍入及有区别的负对照。
    head, body = base.split('kernel void main0(', 1)
    assert 'float4 p = spvFAdd(spvFMul(x, y), z);' in body
    base = base.replace('float4 q =', '''if (i & 1u)
    {
        p.z = spvFSub(spvFMul(x.z, y.z), z.z);
        p.w = spvFAdd(spvFMul(x.w, y.w), z.w);
    }
    float4 q =''')
    (d / 'base.metal').write_text(base)
    changed = share(base)
    assert changed != base and share(changed) == changed
    assert changed.count('spvFMulMatrix') == base.count('spvFMulMatrix') > 0
    assert changed.count('spvFMulVectorMatrix') == base.count('spvFMulVectorMatrix') > 0

    call = 'spvFMul(x, y)'
    entry = 'kernel void main0()\n{\n    float x = 2.0f, y = 3.0f;\n    x = ' + call + ';\n}\n'
    repeated = entry.replace(call, call + ' + ' + call)
    for x in (entry, head + entry, head + head + repeated, repeated, head + repeated[:-2],
              head.replace('T(z)', 'T(-z)') + repeated, head + repeated.replace('spvFMul', 'my_spvFMul'),
              head + repeated.replace('main0', 'another'), head + repeated.replace('x = 2', 's2a_ncz = 2')):
        assert share(x) == x, x[-150:]
    for kind in ('vertex', 'fragment', 'kernel'):
        outside = 'float f(float x, float y) { return spvFMul(x, y); }\n'
        x = head + outside + repeated.replace('kernel', kind) + outside.replace(' f(', ' g(')
        y = share(x)
        assert x != y and outside in y and y.endswith(outside.replace(' f(', ' g('))
    print('✓ 入口范围、模板与名字防误认、矩阵、单次调用和幂等')

    (d / 'share.metal').write_text(changed)
    for sdk in ('iphoneos', 'macosx'):
        old, new = [compile_air(d / (name + '.metal'), sdk) for name in ('base', 'share')]
        assert new.count('load volatile') < old.count('load volatile')
        assert new.count('store volatile') < old.count('store volatile')
        assert re.search(r'call [^\n]*@air\.fma\.', new) and not re.search(r'call [^\n]*@_Z\d+(?:s2a_nc|spvF)', new)
        for args in re.findall(r'@air\.fma\.\w+\(([^)]*)\)', new):
            assert not re.search(r'(?:float|<\d+ x float>) (?:0\.000000e\+00|zeroinitializer)$', args)
            assert not re.match(r'(?:float|<\d+ x float>) -?1\.000000e\+00,', args)
        print(f"✓ {sdk} AIR，volatile 读 {old.count('load volatile')} → {new.count('load volatile')}，保留非字面量 fma")

    run('xcrun', '-sdk', 'macosx', 'clang', '-fobjc-arc', '-O1', FIX / 'run.m', '-framework', 'Foundation', '-framework', 'Metal', '-o', d / 'run')
    log = run(d / 'run', d / 'base.metallib', d / 'share.metallib')
    assert 'share.metallib：0 / 1310720 ' in log, log
    print('✓ Mac GPU 随机数与边界值 1,310,720 个字逐位一致')
    plain = base.replace('fma(l, r, T(z))', 'l * r').replace('fma(T(o), l, r)', 'l + r').replace('fma(T(-o), r, l)', 'l - r')
    (d / 'plain.metal').write_text(plain)
    compile_air(d / 'plain.metal', 'macosx')
    print('【负对照开始】', flush=True)
    log = run(d / 'run', d / 'base.metallib', d / 'plain.metallib')
    print(log.strip().splitlines()[-1])
    print('【负对照结束】', flush=True)
    assert re.search(r'plain\.metallib：[1-9]\d* / 1310720 ', log), log


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(tmp))
