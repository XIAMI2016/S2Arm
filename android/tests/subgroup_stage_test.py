#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/standalone/subgroup-stage.sh 调它（vk 车道 run.sh 默认档按 standalone/*.sh 逐个跑）
"""Static validation of the subgroup-stage lowering (android/native/nvn/nvn_vk_subgroup_stage.h); NOT a GPU gate.

A device whose VkPhysicalDeviceSubgroupProperties.supportedStages lacks a module's stage gets that module with its
subgroup operations lowered to single-lane semantics. Expected values are written by hand from that rule (per-opcode
count changes, the exact Ballot replacement, the constants it adds), never derived by running the lowering:
  - each lowered module passes spirv-val and keeps no GroupNonUniform instruction, capability or subgroup builtin;
  - a module whose stage the device supports, or with nothing to lower, comes back byte-identical (status 0);
  - an operation the lowering does not cover leaves the module byte-identical with status -1.
The 64-lane cases also execute a straight-line probe in a host interpreter (subgroup64.py).
Requires a C compiler, spirv-val and glslc or glslangValidator (PATH, or --shader-tools).
"""
import argparse
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
from collections import Counter

ROOT = Path(__file__).resolve().parents[2]
P = argparse.ArgumentParser(description=__doc__)
P.add_argument('--cc', default=shutil.which('cc') or shutil.which('clang'))
P.add_argument('--shader-tools', type=Path)
A = P.parse_args()


def tool(*names):
    for name in names:
        if A.shader_tools:
            for suffix in ('', '.exe'):
                p = A.shader_tools / (name + suffix)
                if p.is_file():
                    return str(p)
        p = shutil.which(name)
        if p:
            return p
    P.error('missing ' + ' / '.join(names))


if not A.cc:
    P.error('missing C compiler; pass --cc')
VAL = tool('spirv-val')
GLSL = tool('glslc', 'glslangValidator')

VS_STAGES = 0x30          # Adreno 7xx / 8xx: fragment + compute
FS_STAGES = 0x20          # Maleoon: compute only
ALL_STAGES = 0x3F

HEAD = '#version 450\n#extension GL_KHR_shader_subgroup_vote : require\n#extension GL_KHR_shader_subgroup_ballot : require\n' \
       '#extension GL_KHR_shader_subgroup_shuffle : require\n#extension GL_KHR_shader_subgroup_shuffle_relative : require\n' \
       '#extension GL_KHR_shader_subgroup_arithmetic : require\n'
VS_IO = 'layout(location=0) in vec4 a;\nlayout(location=0) out vec4 o;\n'
FS_IO = 'layout(location=0) in vec4 a;\nlayout(location=0) out vec4 o;\n'

# name: (stage mask, glsl, expected status, {opcode: count change}); status 1 rewritten / 0 unchanged / -1 unsupported.
# Opcodes: 83 CopyObject, 169 Select, 80 CompositeConstruct, 41 ConstantTrue, 43 Constant, 46 ConstantNull,
#          334 All, 335 Any, 336 AllEqual, 337 Broadcast, 338 BroadcastFirst, 339 Ballot, 333 Elect,
#          345-348 Shuffle / Xor / Up / Down, 349 IAdd, 350 FAdd, 358 FMax. The capability change is checked separately.
CASES = {
    # All / Any -> own predicate, AllEqual -> true
    'vote.vert': (VS_STAGES, HEAD + VS_IO + 'void main(){bool p=a.x>0.0;'
                  'o=vec4(subgroupAll(p),subgroupAny(p),subgroupAllEqual(a.y),1);gl_Position=a;}',
                  1, {334: -1, 335: -1, 336: -1, 83: +3, 41: +1}),
    # Ballot -> Select(uint, pred, 1, 0) + CompositeConstruct(uvec4, t, 0, 0, 0)
    'ballot.vert': (VS_STAGES, HEAD + VS_IO + 'void main(){uvec4 b=subgroupBallot(a.x>0.0);o=vec4(b);gl_Position=a;}',
                    1, {339: -1, 169: +1, 80: +1, 43: +1, 46: +1}),
    # Shuffle family and broadcasts -> own value
    'shuffle.vert': (VS_STAGES, HEAD + VS_IO + 'void main(){float v=a.x;uint i=uint(a.y);'
                     'o=vec4(subgroupShuffle(v,i)+subgroupShuffleXor(v,1u),subgroupShuffleUp(v,1u),subgroupShuffleDown(v,1u),'
                     'subgroupBroadcast(v,0u)+subgroupBroadcastFirst(v));gl_Position=a;}',
                     1, {345: -1, 346: -1, 347: -1, 348: -1, 337: -1, 338: -1, 83: +6}),
    # Reduce / inclusive -> own value; exclusive add -> 0 (the emitter's emulated lane id)
    'arith.vert': (VS_STAGES, HEAD + VS_IO + 'void main(){uint u=uint(a.x);'
                   'o=vec4(subgroupAdd(u),subgroupInclusiveAdd(u),subgroupExclusiveAdd(u),subgroupMax(a.y));gl_Position=a;}',
                   1, {349: -3, 358: -1, 83: +4, 46: +1}),
    'elect.vert': (VS_STAGES, HEAD + VS_IO + 'void main(){o=vec4(subgroupElect());gl_Position=a;}',
                   1, {333: -1, 83: +1, 41: +1}),
    # The fragment stage: kept on Adreno (supported), lowered on Maleoon
    'vote.frag.adreno': (VS_STAGES, HEAD + FS_IO + 'void main(){o=vec4(subgroupAny(a.x>0.0));}', 0, {}),
    'vote.frag.maleoon': (FS_STAGES, HEAD + FS_IO + 'void main(){o=vec4(subgroupAny(a.x>0.0));}', 1, {335: -1, 83: +1}),
    # A device supporting every stage: untouched
    'vote.vert.all': (ALL_STAGES, HEAD + VS_IO + 'void main(){o=vec4(subgroupAll(a.x>0.0));gl_Position=a;}', 0, {}),
    # Nothing to lower: untouched
    'plain.vert': (VS_STAGES, '#version 450\n' + VS_IO + 'void main(){o=a;gl_Position=a;}', 0, {}),
    # Not covered (exclusive multiply has identity 1, SubgroupSize builtin): untouched, status -1
    'exclmul.vert': (VS_STAGES, HEAD + VS_IO + 'void main(){o=vec4(subgroupExclusiveMul(a.x));gl_Position=a;}', -1, {}),
    'size.vert': (VS_STAGES, HEAD + VS_IO + 'void main(){o=vec4(gl_SubgroupSize);gl_Position=a;}', -1, {}),
}
# Builtins: lane id -> 0, Eq / Ge / Le mask -> bit 0, Gt / Lt mask -> 0; checked by the post-conditions and constants.
BUILTIN_FS = HEAD + FS_IO + ('void main(){uvec4 e=gl_SubgroupEqMask;'
                             'o=vec4(gl_SubgroupInvocationID,e.x,gl_SubgroupLtMask.x,gl_SubgroupGeMask.x+gl_SubgroupLeMask.y);}')

HELPER = r'''
#include <stdio.h>
#include "nvn_vk_subgroup64.h"
int main(int argc, char **argv) {
    if (argc != 4 && argc != 9) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 3;
    fseek(f, 0, SEEK_END);
    long z = ftell(f);
    rewind(f);
    if (z < 0 || z % 4) return 4;
    uint32_t *w = malloc((size_t)z + 4), *copy = malloc((size_t)z + 4);
    if (!w || !copy) return 4;
    if (fread(w, 1, (size_t)z, f) != (size_t)z) return 4;
    fclose(f);
    memcpy(copy, w, (size_t)z);
    uint32_t n = 0, c = 0;
    int st = 9;
    uint32_t supported = (uint32_t)strtoul(argv[3], NULL, 0);
    uint32_t *o = NULL;
    if (argc == 4) {
        o = nvn_vk_subgroup_stage(w, (uint32_t)(z / 4), supported, &n, &c, &st);
    } else {
        n = (uint32_t)(z / 4);
        st = 0;
        if (nvk_sg64_enabled(atoi(argv[4]), atoi(argv[5]), atoi(argv[6]), supported, (uint32_t)atoi(argv[8])))
            st = nvn_vk_subgroup64(w, n, (uint32_t)atoi(argv[7]), &o, &n);
    }
    if (memcmp(w, copy, (size_t)z)) return 5;                       // input never modified
    if ((st == NVK_SG_REWRITTEN) != (o != NULL)) return 6;
    if (!o && n != (uint32_t)z / 4) return 6;
    f = fopen(argv[2], "wb");
    if (!f) return 7;
    fwrite(o ? o : w, 4, n, f);
    fclose(f);
    printf("%d %u\n", st, c);
    free(o); free(copy); free(w);
    return 0;
}
'''


def words(path):
    b = path.read_bytes()
    return list(struct.unpack('<%dI' % (len(b) // 4), b))


def insts(w):
    p = 5
    while p < len(w):
        wc = w[p] >> 16
        assert wc, 'zero-length instruction'
        yield w[p] & 0xFFFF, w[p:p + wc]
        p += wc


GROUP_OPS = set(range(333, 367)) | {4431, 5110, 5111, 5296}
SUBGROUP_BUILTINS = {36, 37, 40, 41, 4416, 4417, 4418, 4419, 4420}


def opcodes(w):
    return Counter(op for op, _ in insts(w))


def subgroup_leftovers(w):
    out = []
    for op, q in insts(w):
        if op in GROUP_OPS:
            out.append('op %d' % op)
        if op == 17 and 61 <= q[1] <= 68:
            out.append('capability %d' % q[1])
        if op == 71 and len(q) >= 4 and q[2] == 11 and q[3] in SUBGROUP_BUILTINS:
            out.append('builtin %d' % q[3])
    return out


def compile_glsl(src, spv):
    if Path(GLSL).name.startswith('glslc'):
        cmd = [GLSL, '--target-env=vulkan1.1', str(src), '-o', str(spv)]
    else:
        cmd = [GLSL, '-V', '--target-env', 'vulkan1.1', str(src), '-o', str(spv)]
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


with tempfile.TemporaryDirectory(prefix='s2a-subgroup-stage-') as tmp:
    d = Path(tmp)
    (d / 'check.c').write_text(HELPER)
    exe = d / 'check.exe'
    subprocess.run([A.cc, '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-I' + str(ROOT / 'android/native/nvn'), str(d / 'check.c'), '-o', str(exe)], check=True)

    def run(name, glsl, mask):
        ext = '.vert' if '.vert' in name else '.frag'
        src, spv, out = d / (name + ext), d / (name + '.spv'), d / (name + '.out.spv')
        src.write_text(glsl)
        compile_glsl(src, spv)
        r = subprocess.run([exe, spv, out, str(mask)], check=True, capture_output=True, text=True)
        st, n = r.stdout.split()
        return spv, out, int(st), int(n)

    bad = []
    for name, (mask, glsl, want_st, delta) in CASES.items():
        spv, out, st, n = run(name, glsl, mask)
        before, after = words(spv), words(out)
        if st != want_st:
            bad.append('%s: status %d, want %d' % (name, st, want_st))
            continue
        if st != 1:
            if spv.read_bytes() != out.read_bytes():
                bad.append('%s: unchanged module differs' % name)
            continue
        subprocess.run([VAL, '--target-env', 'vulkan1.1', str(out)], check=True)
        caps = sum(1 for op, q in insts(before) if op == 17 and 61 <= q[1] <= 68)
        want = dict(delta)
        want[17] = -caps
        got = {op: opcodes(after)[op] - opcodes(before)[op] for op in set(opcodes(after)) | set(opcodes(before))}
        got = {op: v for op, v in got.items() if v}
        if got != want:
            bad.append('%s: opcode changes %s, want %s' % (name, sorted(got.items()), sorted(want.items())))
        left = subgroup_leftovers(after)
        if left:
            bad.append('%s: left %s' % (name, left))
        if n != -sum(v for op, v in delta.items() if op in GROUP_OPS):
            bad.append('%s: count %d' % (name, n))
        new_ids = sum(delta.get(op, 0) for op in (41, 43, 44, 46)) + delta.get(169, 0)   # new constants + Ballot temporaries
        if after[3] != before[3] + new_ids:
            bad.append('%s: id bound %d, want %d' % (name, after[3], before[3] + new_ids))
        print(name, 'lowered', n, 'valid')

    # Ballot replacement, word by word: Select(uint, pred, const 1, null) then CompositeConstruct(uvec4, t, null x3).
    _, out, _, _ = run('ballot.vert', CASES['ballot.vert'][1], VS_STAGES)
    w = words(out)
    defs = {q[2]: (op, q) for op, q in insts(w) if op in (43, 46) and len(q) >= 3}
    sel = [q for op, q in insts(w) if op == 169]
    con = [q for op, q in insts(w) if op == 80 and sel and q[3] == sel[0][2]]
    ok = len(sel) == 1 and len(con) == 1 and defs.get(sel[0][4], (0, []))[0] == 43 and defs[sel[0][4]][1][3] == 1 \
        and defs.get(sel[0][5], (0,))[0] == 46 and con[0][4:7] == [sel[0][5]] * 3
    if not ok:
        bad.append('ballot.vert: replacement shape')

    # Builtins in a fragment module on a device without fragment subgroups.
    spv, out, st, n = run('builtin.frag', BUILTIN_FS, FS_STAGES)
    if st != 1:
        bad.append('builtin.frag: status %d' % st)
    else:
        subprocess.run([VAL, '--target-env', 'vulkan1.1', str(out)], check=True)
        w = words(out)
        left = subgroup_leftovers(w)
        if left:
            bad.append('builtin.frag: left %s' % left)
        loads_of_builtins = n
        # every replaced load becomes a CopyObject of a constant; the module declares uint 1 and uvec4(1, 0, 0, 0)
        consts = {q[2]: q for op, q in insts(w) if op in (43, 44, 46) and len(q) >= 3}
        one = [i for i, q in consts.items() if (q[0] & 0xFFFF) == 43 and q[3:] == [1]]
        vec1 = [q for q in consts.values() if (q[0] & 0xFFFF) == 44 and len(q) == 7 and q[3] in one]
        if loads_of_builtins != 5 or not one or not vec1:
            bad.append('builtin.frag: %d loads lowered, constants one=%s vec1=%d' % (loads_of_builtins, one, len(vec1)))
        print('builtin.frag lowered', n, 'valid')
    spv, out, st, n = run('builtin.frag.adreno', BUILTIN_FS, VS_STAGES)
    if st != 0 or spv.read_bytes() != out.read_bytes():
        bad.append('builtin.frag.adreno: fragment supported, must stay unchanged (status %d)' % st)

    # Literal operands equal to the builtin variable id are not uses (a real offline library had OpCapability 47 /
    # OpMemberDecorate Offset 35 / OpConstant 60 next to builtin variables 47 / 35 / 60); a real pointer use still is.
    spv = d / 'builtin.frag.spv'
    w = words(spv)
    var = next(q[1] for op, q in insts(w) if op == 71 and len(q) >= 4 and q[2] == 11 and q[3] in SUBGROUP_BUILTINS)
    ptr = next(q[1] for op, q in insts(w) if op == 59 and q[2] == var)
    uint = next(q[1] for op, q in insts(w) if op == 21 and q[2] == 32 and q[3] == 0)
    first_fn = next(i for i, (op, _) in zip(range(10 ** 9), insts(w)) if op == 54)
    offs, p = [], 5
    while p < len(w):
        offs.append(p); p += w[p] >> 16
    def inject(where, inst):
        out = list(w); out[3] += 1
        return out[:where] + inst + out[where:]
    literal = inject(offs[first_fn], [4 << 16 | 43, uint, w[3], var])                # unused OpConstant %uint <var id>
    label = next(o for o in offs if (w[o] & 0xFFFF) == 248 and o > offs[first_fn])
    use = inject(label + 2, [4 << 16 | 83, ptr, w[3], var])                           # OpCopyObject of the builtin pointer
    for name, ws, want in (('literal-equals-var', literal, 1), ('pointer-copied', use, -1)):
        src, dst = d / (name + '.spv'), d / (name + '.out.spv')
        src.write_bytes(struct.pack('<%dI' % len(ws), *ws))
        r = subprocess.run([exe, src, dst, str(FS_STAGES)], check=True, capture_output=True, text=True)
        st = int(r.stdout.split()[0])
        if st != want:
            bad.append('%s: status %d, want %d' % (name, st, want))
        elif st == 1:
            subprocess.run([VAL, '--target-env', 'vulkan1.1', str(dst)], check=True)
        elif src.read_bytes() != dst.read_bytes():
            bad.append(name + ': unsupported module changed')

    # Truncated input: unchanged, no read past the end.
    for name, ws in [('short', [0x07230203]), ('zero-length', [0x07230203, 0x10000, 0, 10, 0, 0]),
                     ('truncated', [0x07230203, 0x10000, 0, 10, 0, 9 << 16 | 25])]:
        src, dst = d / (name + '.spv'), d / (name + '.out')
        src.write_bytes(struct.pack('<' + 'I' * len(ws), *ws))
        subprocess.run([exe, src, dst, str(VS_STAGES)], check=True, capture_output=True)
        if src.read_bytes() != dst.read_bytes():
            bad.append(name + ': changed')

    from subgroup64 import check_subgroup64
    check_subgroup64(d, exe, HEAD, compile_glsl, VAL, words, insts)
    assert not bad, '\n'.join(bad)
    print('%d modules + builtins (2) + pointer-use (2) + 3 bounds cases passed; GPU not exercised' % len(CASES))
