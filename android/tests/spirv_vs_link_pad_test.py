#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Validate SPIR-V link padding without a driver or game files.

With --capture TSV SPV_DIR, additionally use a private local refusal capture.
"""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import tempfile

TESTS = Path(__file__).resolve().parent
DIRECT = TESTS.parent / 'native/direct'
TARGET = ['--target-env', 'vulkan1.1']
VS_ASM = TESTS / 'vk/shaders/libpack_vsdepth_remap.vert.spvasm'


def run(*args):
    return subprocess.check_output(args, text=True)


def assemble(src, out):
    run('spirv-as', *TARGET, src, '-o', out)
    return out


def fs_input(shape, location=9, second=False, decoration='', entry=True):
    ty = {'f32': '%f32', 'vec2': '%v2', 'vec3': '%v3', 'vec4': '%v4',
          'int': '%int', 'array': '%array'}[shape]
    return f'''
OpCapability Shader
{'OpCapability SampleRateShading' if decoration == 'Sample' else ''}
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %main "main" {'%vary' if entry else ''} {'%alias' if second else ''}
OpExecutionMode %main OriginUpperLeft
OpDecorate %vary Location {location}
{f'OpDecorate %vary {decoration}' if decoration else ''}
{f'OpDecorate %alias Location {location}' if second else ''}
%void = OpTypeVoid
%fn = OpTypeFunction %void
%f32 = OpTypeFloat 32
%v2 = OpTypeVector %f32 2
%v3 = OpTypeVector %f32 3
%v4 = OpTypeVector %f32 4
%int = OpTypeInt 32 0
%two = OpConstant %int 2
%array = OpTypeArray %v4 %two
%ptr = OpTypePointer Input {ty}
%vary = OpVariable %ptr Input
{'%alias = OpVariable %ptr Input' if second else ''}
%main = OpFunction %void None %fn
%start = OpLabel
OpReturn
OpFunctionEnd
'''


def test_suite(out, cli):
    source = out / 'test.spvasm'

    def asm(name, content):
        source.write_text(content)
        return assemble(source, out / f'{name}.spv')

    def pad(vs, fs, miss, limit, into='-'):
        run(cli, vs, fs, hex(miss), str(limit), into)

    vs_text = VS_ASM.read_text()
    # A helper before main plus a Function variable in main exercise the insertion point.
    vs_text = vs_text.replace('%voidfn =', '%tmp_ptr = OpTypePointer Function %float\n%voidfn =')
    vs_text = vs_text.replace('%bb = OpLabel', '%bb = OpLabel\n%tmp = OpVariable %tmp_ptr Function')
    vs = asm('vs', vs_text)
    run('spirv-val', *TARGET, vs)
    positives = [('f32', ''), ('vec2', 'NoPerspective'), ('vec3', 'Centroid'),
                 ('vec4', 'Flat'), ('vec4', 'Sample')]
    for i, (shape, decoration) in enumerate(positives):
        fs = asm(f'positive-{i}', fs_input(shape, decoration=decoration))
        run('spirv-val', *TARGET, fs)
        patched = out / f'patched-{i}.spv'
        pad(vs, fs, 1 << 9, 64, patched)
        run('spirv-val', *TARGET, patched)
        code = run('spirv-dis', '--raw-id', patched)
        main = code.split('OpEntryPoint Vertex ', 1)[1].split()[0]
        body = next(line for line in code.splitlines() if f'{main} = OpFunction ' in line)
        init = code.split(body)[1]
        assert init.index('OpVariable') < init.index('OpStore') < init.index('OpFunctionCall')
        if decoration in ('Flat', 'NoPerspective'):
            assert f' {decoration}\n' in code
        elif decoration:
            assert f' {decoration}\n' not in code

    # Exact total: built-in Position consumes four components, as does the added vec4.
    one = asm('limit-input', fs_input('vec4', 1))
    limit_spv = out / 'exact-limit.spv'
    pad(vs, one, 2, 8, limit_spv)
    run('spirv-val', *TARGET, limit_spv)
    zero = asm('zero-location', fs_input('vec4', 0))
    multiple = fs_input('vec4', 9, second=True).replace('OpDecorate %alias Location 9', 'OpDecorate %alias Location 5')
    multiple = asm('multiple', multiple)
    combined = out / 'combined.spv'
    pad(vs, multiple, (1 << 5) | (1 << 9), 64, combined)
    run('spirv-val', *TARGET, combined)
    fs_bad = {
        'integer': fs_input('int', decoration='Flat'),
        'array': fs_input('array'),
        'duplicate-location': fs_input('vec4', second=True),
        'component': fs_input('vec2', decoration='Component 1'),
        'unknown-decoration': fs_input('vec4', decoration='RelaxedPrecision'),
        'not-entry': fs_input('vec4', entry=False),
    }
    for name, code in fs_bad.items():
        pad(vs, asm(name, code), 1 << 9, 64)
    good = asm('good', fs_input('vec4'))
    vs_bad = {
        'xfb-capability': 'OpCapability TransformFeedback\n' + vs_text,
        'xfb-mode': vs_text.replace('OpDecorate %vertex', 'OpExecutionMode %main Xfb\nOpDecorate %vertex', 1),
        'xfb-decoration': vs_text.replace('OpDecorate %vertex', 'OpDecorate %position XfbBuffer 0\nOpDecorate %vertex', 1),
        'occupied-location': vs_text.replace('%position\n', '%position %overlap\n', 1)
            .replace('OpDecorate %vertex', 'OpDecorate %overlap Location 9\nOpDecorate %vertex', 1)
            .replace('%helper = OpFunction', '%overlap = OpVariable %output_vec4 Output\n%helper = OpFunction', 1),
    }
    for name, code in vs_bad.items():
        pad(asm(name, code), good, 1 << 9, 64)
    pad(vs, zero, 1, 7)  # Would fit if Position were excluded from the total.
    pad(vs, good, 1 << 9, 36)  # Location 9 needs at least 40 device components.
    pad(vs, good, 1 << 32, 256)
    pad(vs, good, (1 << 9) | (1 << 10), 64)
    raw = vs.read_bytes()
    for name, malformed in [('magic', bytes(4) + raw[4:]), ('bound', raw[:12] + bytes(4) + raw[16:]),
                            ('instruction', raw[:20] + struct.pack('<I', 0) + raw[24:]),
                            ('truncated', raw[:-1])]:
        path = out / f'{name}.spv'
        path.write_bytes(malformed)
        pad(path, good, 1 << 9, 64)
        pad(vs, path, 1 << 9, 64)
    print(f'link pad unit: {len(positives) + 2} accepts, {len(fs_bad) + len(vs_bad) + 12} rejects')


def test_capture(out, cli, tsv, spv_dir, limit):
    pairs = set()
    for line in tsv.read_text().splitlines():
        vs, fs, mask, _chain, gs = line.split('\t')
        if gs != '-':
            raise ValueError('Capture must contain standalone VS/FS pairs')
        pairs.add((vs, fs, mask))
    if not pairs:
        raise ValueError('Empty refusal capture')
    for i, (vs, fs, mask) in enumerate(sorted(pairs)):
        v = spv_dir / f'{vs}.spv'
        f = spv_dir / f'{fs}.spv'
        patched = out / f'capture-{i}.spv'
        run('spirv-val', *TARGET, v)
        run('spirv-val', *TARGET, f)
        run(cli, v, f, mask, str(limit), patched)
        run('spirv-val', *TARGET, patched)
        print(f'capture pair {i + 1}/{len(pairs)} {vs}/{fs} miss={mask} spirv-val=PASS')
    print(f'link pad capture: {len(pairs)}/{len(pairs)} valid, max_vertex_output_components={limit}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--capture', nargs=2, type=Path, metavar=('TSV', 'SPV_DIR'))
    parser.add_argument('--limit', type=int, default=128)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='link-pad-') as tmp:
        out = Path(tmp)
        cli = out / 'link-pad'
        run(os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
            '-I', DIRECT, TESTS / 'spirv_vs_link_pad_cli.c', '-o', cli)
        test_suite(out, cli)
        if args.capture:
            test_capture(out, cli, *args.capture, args.limit)


if __name__ == '__main__':
    main()
