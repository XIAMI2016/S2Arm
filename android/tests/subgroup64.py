# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Exercise the emitted instructions over a simulated wave, including divergent active masks."""
from functools import reduce
import operator
import struct
import subprocess

MASK = (1 << 32) - 1

# Straight-line shader. Each store is a separate observable result.
PROBE = """
layout(set=0,binding=0,std430) buffer Results { uint r[]; };
void main() {
    uint i = gl_SubgroupInvocationID;
    bool p = (i & 1u) == 0u;
    uvec4 a = subgroupBallot(true);
    uvec4 b = subgroupBallot(p);
    r[0] = gl_SubgroupSize; r[1] = i;
    r[2] = gl_SubgroupEqMask.x; r[3] = gl_SubgroupGeMask.x;
    r[4] = gl_SubgroupGtMask.x; r[5] = gl_SubgroupLeMask.x; r[6] = gl_SubgroupLtMask.x;
    r[7] = a.x; r[8] = b.x; r[9] = b.y | b.z | b.w;
    r[10] = subgroupBallotBitCount(b); r[11] = subgroupBallotInclusiveBitCount(b);
    r[12] = subgroupBallotExclusiveBitCount(b);
    r[13] = uint(subgroupElect()); r[14] = uint(subgroupAll(p));
    r[15] = uint(subgroupAny(p)); r[16] = uint(subgroupAllEqual(p));
    r[17] = subgroupBroadcastFirst(i); r[18] = subgroupBroadcast(i, 0u);
    r[19] = subgroupShuffle(i, 7u); r[20] = subgroupShuffleXor(i, 1u);
    r[21] = subgroupShuffleUp(i, 1u); r[22] = subgroupShuffleDown(i, 1u);
    r[23] = subgroupAdd(i); r[24] = subgroupInclusiveAdd(i); r[25] = subgroupExclusiveAdd(i);
    r[26] = uint(subgroupInverseBallot(b)); r[27] = uint(subgroupBallotBitExtract(b, i));
    r[28] = gl_SubgroupGeMask.y;
    r[29] = subgroupBallotFindLSB(a); r[30] = subgroupBallotFindMSB(a);
    r[31] = subgroupOr(1u << i); r[32] = subgroupAnd(~(1u << i)); r[33] = subgroupXor(1u << i);
    r[34] = uint(subgroupAnd(p)); r[35] = uint(subgroupOr(p)); r[36] = uint(subgroupXor(p));
}
"""


def execute(code, active):
    # Operate on physical lanes throughout. The expected values below use
    # separate logical groups. Treat an out-of-half shuffle as a test failure
    # even when the value happens to match.
    values = {i: {} for i in active}
    result = {i: {} for i in active}
    variables = {}
    ops = {128: int.__add__, 130: int.__sub__, 164: int.__eq__, 170: int.__eq__, 171: int.__ne__,
           174: int.__ge__, 196: int.__lshift__, 197: int.__or__, 198: int.__xor__, 199: int.__and__}
    for op, q in code:
        if op == 71 and q[2] == 11:
            variables[q[1]] = q[3]
        if op == 339:
            votes = sum(1 << i for i in active if values[i][q[4]])
        for i, v in values.items():
            if op == 43:
                v[q[2]] = q[3]
            elif op in (41, 42):
                v[q[2]] = int(op == 41)
            elif op == 59 and variables.get(q[2]) == 41:
                v[q[2]] = i
            elif op == 61:
                v[q[2]] = v[q[3]]
            elif op == 62:
                if isinstance(v.get(q[1]), tuple) and v[q[1]][0] == 'out':
                    result[i][v[q[1]][1]] = v[q[2]]
                else:
                    v[q[1]] = v[q[2]]
            elif op == 65:
                if len(q) == 6:
                    v[q[2]] = ('out', v[q[5]])
                elif q[3] in v:
                    v[q[2]] = v[q[3]][v[q[4]]]
            elif op in (83, 124):
                v[q[2]] = v[q[3]]
            elif op == 80:
                v[q[2]] = tuple(v[j] for j in q[3:])
            elif op in (77, 81):
                v[q[2]] = v[q[3]][q[4] if op == 81 else v[q[4]]]
            elif op in ops:
                v[q[2]] = ops[op](v[q[3]], v[q[4]]) & MASK
            elif op == 169:
                v[q[2]] = v[q[4]] if v[q[3]] else v[q[5]]
            elif op == 200:
                v[q[2]] = MASK ^ v[q[3]]
            elif op == 205:
                v[q[2]] = v[q[3]].bit_count()
            elif op == 339:
                v[q[2]] = (votes & MASK, votes >> 32, 0, 0)
            elif op in (343, 344):
                lo, hi, _, _ = v[q[4]]
                word = lo | (hi << 32)
                v[q[2]] = (word if op == 344 else word & -word).bit_length() - 1
            elif 359 <= op <= 364:
                combine = (operator.and_, operator.or_, operator.xor)[(op - 359) % 3]
                v[q[2]] = reduce(combine, (values[j][q[5]] for j in active))
            elif op == 345:
                j = v[q[5]]
                assert (j // 32) == (i // 32), ('cross-half shuffle', i, j)
                v[q[2]] = values[j][q[4]] if j in active else 0
            elif op == 349:
                v[q[2]] = sum(values[j][q[5]] for j in active
                              if q[4] == 0 or j < i or (q[4] == 1 and j == i)) & MASK
            elif 333 <= op <= 366:
                raise AssertionError(('unlowered', op))
    return result


def check_wave(code, active):
    result = execute(code, active)
    writers = []
    for raw, got in result.items():
        i = raw % 32
        group = [j % 32 for j in active if j // 32 == raw // 32]
        yes = [j for j in group if not j % 2]
        word = sum(1 << j for j in group)
        if got[1] == got[30]:
            writers.append(raw)
        ref = [32, i, 1 << i, MASK >> i << i, MASK ^ ((2 << i) - 1), (2 << i) - 1, (1 << i) - 1,
               word, sum(1 << j for j in yes), 0, len(yes), sum(j <= i for j in yes), sum(j < i for j in yes),
               i == min(group), yes == group, bool(yes), not yes or yes == group, min(group),
               0, 7, i ^ 1, i - 1, i + 1, sum(group), sum(j for j in group if j <= i),
               sum(j for j in group if j < i), i in yes, i in yes, 0, min(group), max(group),
               word, MASK ^ word, word, yes == group, bool(yes), len(yes) % 2]
        for k, expected in enumerate(ref):
            if 18 <= k <= 22 and expected not in group:
                continue  # inactive source or out of range: result undefined, index still checked
            assert got[k] == expected, ('wave', raw, 'slot', k, got[k], expected)
    expected = [max(g) for g in ([i for i in active if i < 32], [i for i in active if i >= 32]) if g]
    assert writers == expected, ('leader', writers, expected)
    print('PASS logical writers', writers, 'active', len(active))


def check_subgroup64(d, exe, head, compile_glsl, val, words, insts):
    def run(src, size=64, enabled=1, portable=1, stages=48, features=255, expect=1, stage=16):
        dest = d / 'result64.spv'
        r = subprocess.run([exe, src, dest, *map(str, [stages, size, enabled, portable, features, stage])],
                           check=True, text=True, capture_output=True)
        assert int(r.stdout.split()[0]) == expect, (
            'route', src, size, enabled, portable, stages, stage, hex(features), r.stdout)
        if expect != 1:
            assert dest.read_bytes() == src.read_bytes()
            return
        subprocess.run([val, '--target-env', 'vulkan1.1', dest], check=True)
        return list(insts(words(dest)))

    def compile_case(name, shader, suffix='.frag'):
        src, spv = d / (name + suffix), d / (name + '.spv')
        src.write_text(head + shader)
        compile_glsl(src, spv)
        return spv

    probe = compile_case('wave', PROBE)
    code = run(probe)
    for active in [range(32, 64), range(64), [0, 2, 8, 31, 33, 35, 63], [0, 6, 32, 37], [63]]:
        check_wave(code, active)
    # Negative controls target the rewritten instructions, keeping result ids
    # intact. The upper half alone must catch both missing word selection
    # and missing lane rebasing, even with no active lane in the low half.
    for name, opcode, failure in [('ballot', 81, ('slot', 7)), ('shuffle', 345, ('cross-half shuffle',))]:
        mutant = [(op, q.copy()) for op, q in code]
        for op, q in mutant:
            if op != opcode:
                continue
            if op == 81 and q[4] == 1:
                q[4] = 0
            elif op == 345:
                physical = next(p for k, p in code if k == 197 and p[2] == q[5])
                q[5] = physical[4]
        try:
            check_wave(mutant, range(32, 64))
        except AssertionError as error:
            detail = error.args[0]
            assert (detail[2:4] if name == 'ballot' else detail[:1]) == failure, detail
        else:
            raise AssertionError(name + ' mutation escaped')
        print('PASS detected', name, 'mutation')
    for width in (16, 32, 128):
        run(probe, size=width, expect=0)
    run(probe, enabled=0, expect=0)
    run(probe, stages=32, expect=0)
    compute = compile_case('compute', 'layout(local_size_x=64) in;' + PROBE, '.comp')
    check_wave(run(compute, stages=32, stage=32), range(32, 64))
    run(compute, stages=16, stage=32, expect=0)
    run(compute, stages=48, stage=32, features=0xfb, expect=-1)
    run(compute, stages=48, stage=32, portable=0, expect=0)
    print('PASS separate fragment and compute stage routing')
    # Check retained declarations separately from new capabilities. A single
    # missing feature must fail even when all the other bits are present.
    run(probe, features=0xfb, expect=-1)  # no arithmetic
    run(probe, features=1, expect=-1)
    for bit in (1, 2, 8, 16, 32):
        run(probe, features=255 ^ bit, expect=-1)
    add = compile_case('add', 'layout(location=0) out uint v;void main(){v=subgroupAdd(1u);}')
    run(add, features=1, expect=-1)
    run(add, features=5)
    plain = compile_case('none', 'void main(){}')
    run(plain, expect=0)
    for src, status in [(add, 1), (plain, 0)]:
        # Insert a valid, unused OpCapability at the start of the module.
        data = src.read_bytes()
        for cap in (67, 68):  # Clustered and Quad
            declared = d / f'{src.stem}-cap{cap}.spv'
            declared.write_bytes(data[:20] + struct.pack('<II', 2 << 16 | 17, cap) + data[20:])
            subprocess.run([val, '--target-env', 'vulkan1.1', declared], check=True)
            run(declared, features=255 ^ (1 << (cap - 61)), expect=-1)
            run(declared, expect=status)
    elect = compile_case('elect', 'layout(location=0) out uint v;void main(){v=uint(subgroupElect());}')
    run(elect, features=0xf7, expect=-1)  # Elect introduces Ballot
    run(elect, features=9)
    broadcast = compile_case('broadcast', 'layout(location=0) out uint v;void main(){v=subgroupBroadcast(1u,0u);}')
    run(broadcast, features=0xef, expect=-1)  # Broadcast introduces Shuffle
    run(broadcast, features=25)
    print('PASS retained and added subgroup capability checks')
    native = compile_case('native', """
        layout(location=0) out uint v;
        void main(){uint i=gl_SubgroupInvocationID; uvec4 m=subgroupBallot(true);
                    v=(i>=32u?m.y:m.x)+subgroupShuffle(i&31u,(i&32u)|1u);}
    """)
    run(native, portable=0, expect=0)
    # Invalid instruction length must not publish partially rewritten words.
    truncated = d / 'truncated.spv'
    truncated.write_bytes(probe.read_bytes()[:-4] + bytes(4))
    run(truncated, expect=-1)
    # No lane input: the rewrite must also extend the entry point and capabilities.
    run(compile_case('first', 'layout(location=0) out float f;void main(){f=subgroupBroadcastFirst(1.0);}'))
    run(compile_case('vector', """
        layout(location=0) out vec4 f;
        void main(){vec4 x=gl_FragCoord; f=subgroupMul(x)+subgroupMin(x)+subgroupMax(x)
            +subgroupAdd(x)+vec4(subgroupAllEqual(x));}
    """))
    run(compile_case('arith', """
        layout(location=0) out ivec4 v;
        void main(){int i=int(gl_FragCoord.x);uint u=uint(i);v=ivec4(subgroupMul(i),subgroupMin(i),
            subgroupMax(i),subgroupMin(u)+subgroupMax(u)+subgroupAnd(u)+subgroupOr(u)+subgroupXor(u));}
    """))
    print('PASS subgroup64 warp semantics, capabilities, stage/size/source guards and vector reductions')
