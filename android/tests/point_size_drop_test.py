#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/standalone/point-size-drop.sh 调它（vk 车道 run.sh 默认档按 standalone/*.sh 逐个跑）
"""Static check of the OHOS "vertex point size only where points are rasterized" rewrite
(android/native/nvn/nvn_vk_point_size.h); NOT a GPU gate.

Needs a C compiler, glslangValidator (or glslc) and spirv-val (PATH, or --shader-tools).
The helper calls the rewrite only when nvk_point_size_wanted() says so, like the host does, and is
built twice: with -D__OHOS__ and without (Android / macOS).
  OHOS, triangles, VS+FS          -> PointSize gone from the vertex module, other builtins kept, spirv-val clean;
  OHOS, points rasterized         -> byte-identical;
  OHOS, unsupported shapes        -> byte-identical (transform feedback, not a vertex module);
  Android, every case and policy  -> byte-identical (negative control: the rewrite never runs there).
Expected results come from the GLSL sources alone.
"""
import argparse
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
P = argparse.ArgumentParser(description=__doc__)
P.add_argument('--cc', default=shutil.which('cc') or shutil.which('clang'))
P.add_argument('--shader-tools', type=Path, action='append', default=[])
A = P.parse_args()


def tool(*names):
    for name in names:
        for d in A.shader_tools:
            for suffix in ('', '.exe'):
                p = d / (name + suffix)
                if p.is_file():
                    return str(p)
        p = shutil.which(name)
        if p:
            return p
    P.error('missing ' + '/'.join(names))


if not A.cc:
    P.error('missing C compiler; pass --cc')
GLSL, VAL = tool('glslangValidator', 'glslc'), tool('spirv-val')
VS = '#version 450\nlayout(location=0) in vec4 a;\nlayout(location=0) out vec4 o0;\nlayout(location=1) out vec4 o1;\n'
# glslang declares the whole gl_PerVertex output block (Position, PointSize, ClipDistance, CullDistance)
# whatever the shader writes, so a rewritten module keeps the other three.
ALL_BUT_PS = ['Position', 'ClipDistance', 'CullDistance']
# name: (stage, source, kept builtins after the rewrite on OHOS / None = must stay unchanged)
CASES = {
    # The device shape: position + point size + one clip distance + generic outputs.
    'pos_ps_clip': ('vert', VS + 'out float gl_ClipDistance[1];\nvoid main(){ gl_Position = a; gl_PointSize = 4.0;'
                    ' gl_ClipDistance[0] = a.x; o0 = a; o1 = a.yxwz; }', ALL_BUT_PS),
    # Point size declared by the block but never written.
    'pos_only': ('vert', VS + 'void main(){ gl_Position = a; o0 = a; o1 = a; }', ALL_BUT_PS),
    # Clip and cull distances after point size: both indices shift down.
    'pos_ps_clip_cull': ('vert', VS + 'out float gl_ClipDistance[2];\nout float gl_CullDistance[1];\n'
                         'void main(){ gl_PointSize = a.w; gl_ClipDistance[1] = a.y; gl_CullDistance[0] = a.z;'
                         ' gl_ClipDistance[0] = a.x; gl_Position = a; o0 = a; o1 = a; }',
                         ALL_BUT_PS),
    # Unsupported: the shader reads its own point size back (a use other than a store).
    'ps_read_back': ('vert', VS + 'void main(){ gl_PointSize = a.w; gl_Position = a; o0 = vec4(gl_PointSize); o1 = a; }', None),
    # Unsupported: point size captured by transform feedback.
    'xfb': ('vert', '#version 450\nlayout(location=0) in vec4 a;\nlayout(xfb_buffer=0, xfb_stride=20) out gl_PerVertex {'
            ' layout(xfb_offset=0) vec4 gl_Position; layout(xfb_offset=16) float gl_PointSize; };\n'
            'void main(){ gl_Position = a; gl_PointSize = 2.0; }', None),
    # Not a vertex module.
    'frag': ('frag', '#version 450\nlayout(location=0) in vec4 a;\nlayout(location=0) out vec4 c;\nvoid main(){ c = a; }', None),
}
HELPER = r'''
#include <stdio.h>
#include "nvn_vk_point_size.h"
int main(int argc, char **argv) {
    if (argc != 6) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 3;
    fseek(f, 0, SEEK_END); long z = ftell(f); rewind(f);
    if (z < 0 || z % 4) return 4;
    uint32_t *w = malloc((size_t)z + 4), *copy = malloc((size_t)z + 4);
    if (!w || !copy || fread(w, 1, (size_t)z, f) != (size_t)z) return 4;
    fclose(f);
    memcpy(copy, w, (size_t)z);
    uint32_t nw = (uint32_t)(z / 4), n = 0; int status = NVK_PS_UNCHANGED; const char *why = "not wanted";
    uint32_t *o = NULL;
    if (nvk_point_size_wanted(atoi(argv[3]), (uint32_t)atoi(argv[4]), atoi(argv[5])))
        o = nvn_vk_drop_point_size(w, nw, &n, &status, &why);
    if (memcmp(w, copy, (size_t)z)) return 5;
    if (!o != (status == NVK_PS_UNCHANGED)) return 6;
    f = fopen(argv[2], "wb");
    if (!f) return 7;
    fwrite(o ? o : w, 4, o ? n : nw, f);
    fclose(f);
    printf("%d %s\n", status, status ? "rewritten" : why);
    free(o); free(copy); free(w);
    return 0;
}
'''
BUILTINS = ('Position', 'PointSize', 'ClipDistance', 'CullDistance')
BUILTINS_ALL = list(BUILTINS)


def inject_id_valued_constants(src, dst):
    # Literal / id confusion (seen on a whole device library: 290 of 963 vertex modules): add 32-bit integer
    # constants whose VALUES equal the block variable's id and the PointSize access chain's id. A use-scan
    # that reads literals as ids then sees "uses" that do not exist; the rewrite must still happen.
    w = list(struct.unpack('<%dI' % (src.stat().st_size // 4), src.read_bytes()))
    insts, i = [], 5
    while i < len(w):
        insts.append((i, w[i] & 0xffff, w[i:i + (w[i] >> 16)])); i += w[i] >> 16
    st = next(x[1] for _, op, x in insts if op == 72 and x[3] == 11 and x[4] == 1)
    member = next(x[2] for _, op, x in insts if op == 72 and x[3] == 11 and x[4] == 1)
    ptr = next(x[1] for _, op, x in insts if op == 32 and x[2] == 3 and x[3] == st)
    var = next(x[2] for _, op, x in insts if op == 59 and x[1] == ptr)
    consts = {x[2]: x[3] for _, op, x in insts if op == 43 and len(x) == 4}
    chain = next(x[2] for _, op, x in insts if op in (65, 66) and x[3] == var and consts.get(x[4]) == member)
    ints = {x[1] for _, op, x in insts if op == 21 and x[2] == 32}
    at, ty = next((pos + len(x), x[1]) for pos, op, x in insts if op == 43 and x[1] in ints)
    bound = w[3]
    add = [4 << 16 | 43, ty, bound, var, 4 << 16 | 43, ty, bound + 1, chain]
    w = w[:at] + add + w[at:]
    w[3] = bound + 2
    dst.write_bytes(struct.pack('<%dI' % len(w), *w))
    return var, chain


BUILTIN_ID = {0: 'Position', 1: 'PointSize', 3: 'ClipDistance', 4: 'CullDistance'}


def builtins(spv):
    # Builtins declared as block members: OpMemberDecorate (72) <struct> <member> BuiltIn (11) <builtin>.
    b = spv.read_bytes()
    w = struct.unpack('<%dI' % (len(b) // 4), b)
    found, i = set(), 5
    while i < len(w):
        n, op = w[i] >> 16, w[i] & 0xffff
        if op == 72 and n >= 5 and w[i + 3] == 11 and w[i + 4] in BUILTIN_ID:
            found.add(BUILTIN_ID[w[i + 4]])
        i += max(n, 1)
    return [x for x in BUILTINS if x in found]


fails = 0
with tempfile.TemporaryDirectory(prefix='s2a-point-size-') as tmp:
    d = Path(tmp)
    (d / 'check.c').write_text(HELPER)
    exe = {}
    for plat, extra in (('ohos', ['-D__OHOS__']), ('android', [])):
        exe[plat] = d / f'check_{plat}.exe'
        subprocess.run([A.cc, '-std=c11', '-Wall', '-Wextra', '-Werror', *extra,
                        '-I' + str(ROOT / 'android/native/nvn'), str(d / 'check.c'), '-o', str(exe[plat])], check=True)

    def run(plat, spv, out, points, stages, tf):
        r = subprocess.run([exe[plat], spv, out, str(points), str(stages), str(tf)],
                           check=True, capture_output=True, text=True, encoding='utf-8')
        status, why = r.stdout.strip().split(' ', 1)
        return int(status), why

    def check(label, ok, detail):
        global fails
        print(f"{'ok  ' if ok else 'FAIL'} {label}: {detail}")
        fails += not ok

    for name, (stage, body, kept) in CASES.items():
        src, spv = d / f'{name}.{stage}', d / f'{name}.spv'
        src.write_text(body + '\n')
        cmd = [GLSL, '-V', '--target-env', 'vulkan1.1', str(src), '-o', str(spv)] if 'glslang' in GLSL.lower() \
            else [GLSL, '--target-env=vulkan1.1', str(src), '-o', str(spv)]
        subprocess.run(cmd, check=True, capture_output=True)
        before = builtins(spv)
        # OHOS, triangles, VS+FS, no transform feedback.
        out = d / f'{name}.ohos.spv'
        status, why = run('ohos', spv, out, 0, 3, 0)
        subprocess.run([VAL, '--target-env', 'vulkan1.1', str(out)], check=True)
        if kept is None:
            check(f'ohos {name}', status == 0 and out.read_bytes() == spv.read_bytes(), f'unchanged ({why})')
        else:
            after = builtins(out)
            check(f'ohos {name}', status == 1 and before == BUILTINS_ALL and after == kept,
                  f'builtins {before} -> {after}, want {kept}')
        # OHOS, points rasterized / a geometry stage between / transform feedback on: not wanted.
        for label, pts, stages, tf in (('points', 1, 3, 0), ('vs+gs+fs', 0, 7, 0), ('xfb on', 0, 3, 1)):
            out = d / f'{name}.ohos.{pts}{stages}{tf}.spv'
            status, why = run('ohos', spv, out, pts, stages, tf)
            check(f'ohos {name} {label}', status == 0 and out.read_bytes() == spv.read_bytes(), f'unchanged ({why})')
    # Constants whose values collide with the ids the rewrite tracks: still rewritten, still valid.
    spv, inj = d / 'pos_ps_clip.spv', d / 'pos_ps_clip.idconst.spv'
    var, chain = inject_id_valued_constants(spv, inj)
    subprocess.run([VAL, '--target-env', 'vulkan1.1', str(inj)], check=True)
    out = d / 'pos_ps_clip.idconst.ohos.spv'
    status, why = run('ohos', inj, out, 0, 3, 0)
    subprocess.run([VAL, '--target-env', 'vulkan1.1', str(out)], check=True)
    check('ohos id-valued constants', status == 1 and builtins(out) == ALL_BUT_PS,
          f'constants = %{var} (block variable), %{chain} (PointSize chain): {why}, builtins {builtins(out)}')
    print('【负对照开始】安卓编译：任何图元 / 阶段组合都不许走省略点大小那条路，模块逐字节等于输入')
    for name in CASES:
        spv = d / f'{name}.spv'
        for pts in (0, 1):
            for stages in (3, 7):
                for tf in (0, 1):
                    out = d / f'{name}.android.{pts}{stages}{tf}.spv'
                    status, why = run('android', spv, out, pts, stages, tf)
                    if status != 0 or out.read_bytes() != spv.read_bytes():
                        check(f'android {name} {pts}{stages}{tf}', False, 'rewritten on Android')
    print(f'【负对照结束】安卓 {len(CASES)} 个模块 × 8 种组合')
    # Bounds: truncated / not SPIR-V input stays unchanged.
    for name, words in [('short', [0x07230203]), ('truncated', [0x07230203, 0x10000, 0, 10, 0, 9 << 16 | 25])]:
        src, dst = d / f'{name}.spv', d / f'{name}.out'
        src.write_bytes(struct.pack('<' + 'I' * len(words), *words))
        status, why = run('ohos', src, dst, 0, 3, 0)
        check(f'bounds {name}', status == 0 and src.read_bytes() == dst.read_bytes(), why)
    print(f'{len(CASES)} GLSL modules × (OHOS 4 policies + Android 8) + 1 id-valued-constant module + 2 bounds cases; failures {fails}; GPU not exercised')
raise SystemExit(1 if fails else 0)
