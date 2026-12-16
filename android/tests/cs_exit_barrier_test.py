#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/standalone/cs-exit-barrier.sh 调它（vk 车道 run.sh 默认档按 standalone/*.sh 逐个跑）
"""Static check of the compute "early return before barrier" rewrite; NOT a GPU gate.

Needs a C compiler, glslangValidator (or glslc) and spirv-val (PATH, or --shader-tools).
For each case: compile GLSL, audit the input, rewrite, run spirv-val on the result,
and audit the output. The audit counts early returns that precede a barrier in the
compute entry point (-1 = shape not understood); a rewritten module must audit 0.
Extra SPIR-V files given with --spv are rewritten and checked the same way
(used locally for game-derived modules, which never enter the repository).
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
P.add_argument('--spv', type=Path, action='append', default=[])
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
HEAD = '''#version 450
layout(local_size_x=8, local_size_y=8) in;
layout(std430, binding=0) buffer B { uint d[]; } buf;
shared uint sh[64];
'''
# name: (audit before, returns rewritten, body)
CASES = {
    # The shape seen on device: one top-level early return, then a barrier.
    'ret_then_barrier': (1, 1, '''void main(){ uint i = gl_LocalInvocationIndex;
  sh[i] = i;
  if (buf.d[i] == 0u) return;
  barrier();
  buf.d[i] = sh[63u - i]; }'''),
    # Two early returns, two barriers, a loop and an if/else in between, a return after the last barrier.
    'two_returns_two_barriers': (2, 2, '''void main(){ uint i = gl_LocalInvocationIndex; uint acc = 0u;
  sh[i] = i;
  if (buf.d[i] == 1u) return;
  for (uint k = 0u; k < buf.d[64]; k++) acc += k;
  if (acc > 3u) sh[i] = acc; else sh[i] = 0u;
  barrier();
  if (buf.d[i] == 2u) { buf.d[i] = 7u; return; }
  sh[i] = sh[(i + 1u) & 63u];
  barrier();
  if (acc == 5u) return;
  buf.d[i] = sh[i] + acc; }'''),
    # Barrier directly in the merge block of the early-return selection.
    'barrier_in_merge': (1, 1, '''void main(){ uint i = gl_LocalInvocationIndex;
  if (i >= buf.d[0]) return;
  barrier();
  buf.d[i] = 1u; }'''),
    # Negative controls: left unchanged.
    'return_after_barrier': (0, 0, '''void main(){ uint i = gl_LocalInvocationIndex;
  sh[i] = i; barrier();
  if (buf.d[i] == 0u) return;
  buf.d[i] = sh[63u - i]; }'''),
    'no_return': (0, 0, '''void main(){ uint i = gl_LocalInvocationIndex;
  sh[i] = i; barrier(); buf.d[i] = sh[63u - i]; }'''),
    'no_barrier': (0, 0, '''void main(){ uint i = gl_LocalInvocationIndex;
  if (buf.d[i] == 0u) return; buf.d[i] = i; }'''),
    # Unsupported shapes: must stay unchanged (audit stays red, reason logged).
    'nested_return': (1, 0, '''void main(){ uint i = gl_LocalInvocationIndex;
  if (buf.d[0] > 1u) { if (buf.d[i] == 0u) return; sh[i] = 2u; }
  barrier(); buf.d[i] = sh[63u - i]; }'''),
    'barrier_in_loop': (-2, 0, '''void main(){ uint i = gl_LocalInvocationIndex;
  if (buf.d[i] == 0u) return;
  for (uint k = 0u; k < 4u; k++) { sh[i] = k; barrier(); }
  buf.d[i] = sh[63u - i]; }'''),
}
HELPER = r'''
#include <stdio.h>
#include "nvn_vk_cs_exit_barrier.h"
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 3;
    fseek(f, 0, SEEK_END); long z = ftell(f); rewind(f);
    if (z < 0 || z % 4) return 4;
    uint32_t *w = malloc((size_t)z + 4), *copy = malloc((size_t)z + 4);
    if (!w || !copy || fread(w, 1, (size_t)z, f) != (size_t)z) return 4;
    fclose(f);
    memcpy(copy, w, (size_t)z);
    uint32_t nw = (uint32_t)(z / 4), n = 0, r = 0; const char *why = "";
    int before = nvn_vk_cs_exit_barrier_audit(w, nw);
    uint32_t *o = nvn_vk_cs_exit_barrier(w, nw, &n, &r, &why);
    if (memcmp(w, copy, (size_t)z)) return 5;
    if (!o && (r || n != nw)) return 6;
    int after = nvn_vk_cs_exit_barrier_audit(o ? o : w, o ? n : nw);
    f = fopen(argv[2], "wb");
    if (!f) return 7;
    fwrite(o ? o : w, 4, o ? n : nw, f);
    fclose(f);
    printf("%d %u %d %s\n", before, r, after, why);
    free(o); free(copy); free(w);
    return 0;
}
'''
fails = 0
with tempfile.TemporaryDirectory(prefix='s2a-cs-exit-barrier-') as tmp:
    d = Path(tmp)
    (d / 'check.c').write_text(HELPER)
    exe = d / 'check.exe'
    subprocess.run([A.cc, '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-I' + str(ROOT / 'android/native/nvn'), str(d / 'check.c'), '-o', str(exe)], check=True)

    def run(spv, out):
        r = subprocess.run([exe, spv, out], check=True, capture_output=True, text=True, encoding='utf-8')
        b, n, a, why = r.stdout.strip().split(' ', 3)
        return int(b), int(n), int(a), why

    neg = False
    for name, (want_before, want_n, body) in CASES.items():
        if not want_n and not neg:
            print('【负对照开始】（以下模块按设计不改写，审计数保持原样）'); neg = True
        src, spv, out = d / (name + '.comp'), d / (name + '.spv'), d / (name + '.out.spv')
        src.write_text(HEAD + body + '\n')
        cmd = [GLSL, '-V', '--target-env', 'vulkan1.1', str(src), '-o', str(spv)] if 'glslang' in GLSL.lower() \
            else [GLSL, '--target-env=vulkan1.1', str(src), '-o', str(spv)]
        subprocess.run(cmd, check=True, capture_output=True)
        before, n, after, why = run(spv, out)
        subprocess.run([VAL, '--target-env', 'vulkan1.1', str(out)], check=True)
        ok = n == want_n and (before == want_before or (want_before == -2 and before != 0))
        ok = ok and (after == 0 if want_n else out.read_bytes() == spv.read_bytes())
        print(f"{'ok  ' if ok else 'FAIL'} {name}: audit {before} -> {after}, rewritten returns {n} ({why})")
        fails += not ok
    if neg:
        print('【负对照结束】')
    for spv in A.spv:
        out = d / (spv.stem + '.out.spv')
        before, n, after, why = run(spv, out)
        subprocess.run([VAL, '--target-env', 'vulkan1.1', str(out)], check=True)
        ok = after == 0
        print(f"{'ok  ' if ok else 'FAIL'} {spv.name}: audit {before} -> {after}, rewritten returns {n} ({why})")
        fails += not ok
    for name, words in [('short', [0x07230203]),
                        ('zero-length', [0x07230203, 0x10000, 0, 10, 0, 0]),
                        ('truncated', [0x07230203, 0x10000, 0, 10, 0, 9 << 16 | 25])]:
        src, dst = d / (name + '.spv'), d / (name + '.out')
        src.write_bytes(struct.pack('<' + 'I' * len(words), *words))
        run(src, dst)
        assert src.read_bytes() == dst.read_bytes(), name
    print(f"{len(CASES)} GLSL cases + {len(A.spv)} extra modules + 3 bounds cases; failures {fails}; GPU not exercised")
raise SystemExit(1 if fails else 0)
