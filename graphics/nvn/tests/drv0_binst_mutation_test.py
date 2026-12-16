#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""DRV0 结构性解耦与空阶段跳过的点变异（rp_draw.c bind_stage_at）。

正对照：t_nvn_res 整套绿。每个变异体在 build/ 下的副本里重编 rp_draw.c，t_nvn_res 必须红在指定断言：
  旧行为（首实例变了所有阶段都不能沿用）/ 读 DRV0 的阶段也不重建 / 去掉空阶段跳过。
源码树不动。

用法：python3 drv0_binst_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tools'))
import cc_cache  # noqa: E402  同一局各变异测试共享不变源的目标文件（tools/cc_cache.py，S2A_CC_CACHE_DIR）
OUT = ROOT / 'build/drv0-binst-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
DRAW = 'graphics/nvn/replay/rp_draw.c'

srcs = ['graphics/nvn/tests/t_nvn_res.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
        *('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_draw.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
        'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
objs = {}


def obj(x):
    o = OUT / ('obj_%s.o' % Path(x).stem)
    cc_cache.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
    return str(o)


def run(name, code):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / 'rp_draw.c'; src.write_text(code, encoding='utf-8')
    o = d / 'rp_draw.o'
    cc_cache.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    cc_cache.run([CC, *(v for k, v in objs.items() if k != DRAW), str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=180)


HELPER = 'static int prog_stage_reads_drv0(const struct rp_prog *pg, int pi) {\n'
SKIP = '    if (gfx && pg->nent[pi] == 0 && g_lb[pi].ok && g_lb[pi].n == 0 && g_bind_keep[pi] &&'
mutations = [
    ('旧行为：所有阶段都按首实例判不能沿用', HELPER, HELPER + '    return 1;\n',
     'g_bind_calls[1] == 1'),
    ('读 DRV0 的阶段也不按首实例重建', HELPER, HELPER + '    return 0;\n',
     'g_fb[0][0].u.b.buf == &g_arena_buf'),
    ('空阶段不跳过', SKIP, '    if (0 && gfx && pg->nent[pi] == 0 && g_lb[pi].ok && g_lb[pi].n == 0 && g_bind_keep[pi] &&',
     'g_bind_calls[3] == 1'),
]


def main():
    for x in srcs:
        objs[x] = obj(x)
    base = (ROOT / DRAW).read_text(encoding='utf-8')
    pos = run('positive', base)
    if pos.returncode:
        raise SystemExit('正对照没过\n' + pos.stdout[-3000:] + pos.stderr[-1000:])
    print('正对照：t_nvn_res 绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, old, new, want) in enumerate(mutations):
        if base.count(old) != 1:
            raise SystemExit('%s：变异锚点不唯一（%d 处）' % (name, base.count(old)))
        r = run('m%d' % i, base.replace(old, new))
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        if want not in r.stdout:
            reds = [l for l in r.stdout.splitlines() if '【红】' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:8])))
        print('  %s：已拦住（红在「%s」）' % (name, want), flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: DRV0 结构性解耦与空阶段跳过共 %d 个变异体全部被单测拦住' % len(mutations))


main()
