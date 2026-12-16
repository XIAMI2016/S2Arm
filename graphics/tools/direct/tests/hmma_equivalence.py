#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：graphics/tools/direct/tests/t_dsh_vk.sh 在 Linux 上传入实际发射的两份模块
"""Read back the two generated HMMA helpers on lavapipe with Vulkan validation."""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import hmma_cpu_model   # noqa: E402  独立 CPU 参照（PTX 片段布局 + 逐项 FP32 FMA + RNE 打包）

ROOT = Path(__file__).resolve().parents[4]
XC, VAL, work = sys.argv[1:]
work = Path(work)
ndk = Path(os.environ.get('ANDROID_NDK_HOME', '/opt/android-sdk/ndk/29.0.14206865'))
glslc = os.environ.get('GLSLC') or shutil.which('glslc')
if not glslc:
    glslc = ndk / 'shader-tools/linux-x86_64/glslc'
icd = os.environ.get('S2A_LAVAPIPE_ICD')
if not icd:
    icd = next(iter(Path('/usr/share/vulkan/icd.d').glob('lvp_icd*.json')), None)
if not icd:
    raise SystemExit('HMMA requires a lavapipe ICD')
env = {**os.environ, 'VK_ICD_FILENAMES': str(icd), 'VK_DRIVER_FILES': str(icd),
       'VK_INSTANCE_LAYERS': 'VK_LAYER_KHRONOS_validation',
       'VK_LAYER_ENABLES': 'VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT'}
if os.environ.get('S2A_VK_LAYER_DIR'):
    env['VK_LAYER_PATH'] = os.environ['S2A_VK_LAYER_DIR']

FIXTURE = """
layout(local_size_x = 32) in;
layout(std430, set = 1, binding = 0) buffer Output { uint data[64]; };
const uint ZERO = 0, ONE = 0x3c00, MIN = 0x0001, MAX = 0x7bff;
const uint NMAX = 0xfbff, INF = 0x7c00, NINF = 0xfc00, NAN = 0x7e55;
uint pair(uint lo, uint hi) { return lo | (hi << 16); }

void main()
{
    uint lane = gl_LocalInvocationID.x;
    // All lanes must see the case selector before lane zero writes the result.
    uint test_case = data[0];
    barrier();
    uint t = lane & 3u;
    uint a = ZERO, b = ZERO, a_hi = ZERO, b_hi = ZERO;
    switch (test_case) {
    case 0: // FP16 subnormal result from finite operands.
        a = pair(MIN, MIN | 0x8000); b = pair(ONE, ONE | 0x8000);
        break;
    case 1: // FP32 cancellation: large + zero - large + one, in this order.
        if (t == 0u) { a = pair(MAX, MAX); b = pair(MAX, ZERO); }
        if (t == 1u) { a = pair(NMAX, ONE); b = pair(MAX, ONE); }
        break;
    case 2: // The intermediate exceeds FP16 range, final rounded value is MAX.
        if (t == 0u) { a = pair(MAX, MAX); b = pair(ONE, ONE); }
        if (t == 1u) { a = pair(NMAX, ZERO); b = pair(ONE, ZERO); }
        break;
    case 3: // Opposite columns resolve to +Infinity and -Infinity.
        if (t == 0u) { a = pair(INF, ZERO); b = pair((lane & 4u) == 0u ? ONE : 0xbc00, ZERO); }
        break;
    case 4: // NaN operands, with all other terms finite.
        if (t == 0u) { a = pair(NAN, ZERO); b = pair(ONE, ZERO); }
        break;
    default: // Distinct lanes, A rows, high K fragments and B columns.
        a = packHalf2x16(vec2(1 + (lane >> 2), 1 + t));
        b = packHalf2x16(vec2(2 + (lane >> 2), 2 + t));
        a_hi = packHalf2x16(vec2(2 + (lane >> 2), 3 + t));
        b_hi = packHalf2x16(vec2(1 + (lane >> 2), 3 + t));
        break;
    }
    int upper;
    int lower = HELPER(int(lane), 0, int(a), int(a), int(a_hi), int(a_hi),
                       int(b), int(b_hi), 0, 0, upper);
    data[2 * lane] = uint(lower);
    data[2 * lane + 1] = uint(upper);
}
"""


def run(*argv, runtime=False):
    result = subprocess.run(argv, check=True, capture_output=True, text=True,
                            env=env if runtime else None)
    if runtime and re.search(r'Validation Error|VUID-|SYNC-HAZARD-', result.stderr + result.stdout):
        raise RuntimeError(result.stderr + result.stdout)
    return result.stdout


def helper_source(path, name):
    glsl = run(XC, path, '--version', '450', '--vulkan-semantics')
    tile, = re.findall(r'^shared (?:uint|uvec4) \w+\[\d+\];$', glsl, re.MULTILINE)
    helper, = re.findall(r'^int ' + re.escape(name) + r'\([^\n]+\)\n\{[\s\S]*?^\}', glsl, re.MULTILINE)
    # lavapipe can use subgroups smaller than an NV warp. All 32 invocations
    # call the helper uniformly in this fixture. Widen only synchronization
    # scope for both sides so this compares arithmetic, rather than GPU warp size.
    pair = r'subgroupMemoryBarrierShared\(\);\s*subgroupBarrier\(\);'
    helper, count = re.subn(pair, 'barrier();', helper)
    if count != 2:
        raise RuntimeError(f'{name}: expected two recognized workgroup barriers, got {count}')
    return tile + '\n' + helper


def swap_cancellation_pair(module, helper):
    """Exchange the two products for packed K=1 of the first accumulator."""
    tool_dir = Path(VAL).resolve().parent
    dis = shutil.which('spirv-dis') or tool_dir / 'spirv-dis'
    assembler = shutil.which('spirv-as') or tool_dir / 'spirv-as'
    lines = run(dis, module).splitlines()
    start = next(i for i, line in enumerate(lines) if re.match(
        r'^\s*%' + re.escape(helper) + r' = OpFunction ', line))
    end = next(i for i in range(start+1, len(lines)) if 'OpFunctionEnd' in lines[i])
    first, second = [i for i in range(start+1, end) if ' Fma ' in lines[i]][8:10]
    low, high = lines[first].split(), lines[second].split()
    if high[-1] != low[0]:
        raise RuntimeError('HMMA negative control must preserve the accumulator dependency')
    low[-3:-1], high[-3:-1] = high[-3:-1], low[-3:-1]
    lines[first:second+1] = [*lines[first+1:second], ' '.join(low), ' '.join(high)]
    assembly = work / 'hmma-swapped.spvasm'
    changed = assembly.with_suffix('.spv')
    assembly.write_text('\n'.join(lines) + '\n')
    run(assembler, '--target-env', 'vulkan1.1', assembly, '-o', changed)
    run(VAL, '--target-env', 'vulkan1.1', changed)
    return changed


def compile_case(tag, source, name):
    glsl = work / (tag + '.comp')
    spv = glsl.with_suffix('.spv')
    glsl.write_text('#version 450\n' + source + FIXTURE.replace('HELPER',name))
    run(glslc, '--target-env=vulkan1.1', glsl, '-o', spv)
    run(VAL, '--target-env', 'vulkan1.1', spv)
    return spv


original_name = 'dmsh_hmma16816_f16'
ordered_name = 'dmsh_hmma16816_f16_ordered'
original = helper_source(work / 'hmma-original.spv', original_name)
vector_module = work / 'hmma-vector.spv'
ordered = helper_source(vector_module, ordered_name)
swapped = helper_source(swap_cancellation_pair(vector_module, ordered_name), ordered_name)
modules = [compile_case('hmma-readback-original', original, original_name),
           compile_case('hmma-readback-ordered', ordered, ordered_name),
           compile_case('hmma-readback-swapped', swapped, ordered_name)]

includes = []
# Keep the host libc separate from the Android NDK when using its Vulkan headers.
if os.environ.get('VULKAN_HEADERS'):
    includes = ['-I', os.environ['VULKAN_HEADERS']]
elif ndk.is_dir():
    headers = ndk / 'toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include'
    for sub in ('vulkan', 'vk_video'):
        (work / sub).symlink_to(headers / sub)
    includes = ['-I', work]
runner = work / 'hmma-vulkan-runner'
run(os.environ.get('CC', 'cc'), '-std=c11', '-O1', *includes,
    ROOT / 'tests/shader_cases/vulkan_runner.c', ROOT / 'android/native/direct/vk_device.c',
    ROOT / 'android/native/direct/gs_path.c', '-Wl,-l:libvulkan.so.1', '-lm', '-o', runner)

def dispatch(module, case):
    source, output = work / 'hmma-input.bin', work / 'hmma-output.bin'
    source.write_bytes(struct.pack('<64I', case, *([0] * 63)))
    run(runner, 'compute', module, source, output, runtime=True)
    return struct.unpack('<64I', output.read_bytes())

for case, label in enumerate(('subnormal', 'cancellation', 'temporary FP16 overflow',
                              'signed infinities', 'NaN input', 'lane/fragment mapping')):
    baseline = dispatch(modules[0], case)
    optimized = dispatch(modules[1], case)
    mismatch = sum(a != b for a,b in zip(baseline, optimized))
    if mismatch:
        raise SystemExit(f'HMMA {label}: {mismatch}/64 packed values differ')
    want = hmma_cpu_model.expected(case)   # 原发射器与有序循环都要和独立 CPU 参照逐位一致（NaN 只要求同为 NaN）
    for tag, got in (('original', baseline), ('ordered', optimized)):
        bad = [i for i, (g, w) in enumerate(zip(got, want)) if not hmma_cpu_model.same(g, w)]
        if bad:
            i = bad[0]
            raise SystemExit(f'HMMA {label} {tag}: {len(bad)}/64 packed values differ from the CPU reference (first word {i}: {got[i]:#010x} vs {want[i]:#010x})')
    if case == 0:
        assert baseline[0] == 0x00080008, 'subnormal fixture must produce nonzero FP16 subnormals'
    if case == 1:
        assert baseline[0] == 0x3c003c00, 'cancellation fixture must leave one'
    if case == 2:
        assert baseline[0] == 0x7bff7bff, 'final value must fit in FP16'
    if case == 3:
        assert baseline[0] == 0xfc007c00, 'both signs of infinity must appear'
    if case == 4:
        assert baseline[0] & 0x7fff > 0x7c00, 'NaN fixture must produce a NaN'
    print(f'HMMA {label}: 64/64 packed outputs match (original = ordered = CPU reference)')

swapped = dispatch(modules[2], 1)
mismatch = sum(a != b for a,b in zip(dispatch(modules[0],1), swapped))
cpu_miss = sum(not hmma_cpu_model.same(g, w) for g, w in zip(swapped, hmma_cpu_model.expected(1)))
print('【负对照开始】')
print(f'HMMA swapped low/high FMA pair: {mismatch}/64 packed outputs differ, {cpu_miss}/64 differ from the CPU reference')
print('【负对照结束】')
if not mismatch or not cpu_miss:
    raise SystemExit('HMMA failed: swapping the two products must change cancellation results')
