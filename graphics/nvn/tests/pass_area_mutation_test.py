#!/usr/bin/env python3
"""通道渲染区域收窄（rp_pass.c rp_pass_prepare_draw / rp_pass_flags_refresh，开关 nvk_pass_area）的点变异：
每个变异体撤掉 / 改坏一处，t_nvn_replay 必须红在指定的那一行上。
  · t_pass_area_guards：第一笔裁剪 3,5 16x12 定区域；第二笔裁剪 15,10 24x14 越出（右边 39 > 19）/ 第二笔不设裁剪，
    期望 2 个通道、第二个整张 LOAD，替身后端的区域不变式越界 0 次——这些期望按矩形手算，不跑被测实现。
  · 缺省开：WITHIN 档不设开关值，期望第一遍区域宽 16。
变异落在 rp_pass.c；每个变异体在 build/ 下的副本里只重编 rp_pass.c 再链接，源码树不动。

用法：python3 pass_area_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tools'))
import cc_cache  # noqa: E402  同一局各变异测试共享不变源的目标文件（tools/cc_cache.py，S2A_CC_CACHE_DIR）
OUT = ROOT / 'build/pass-area-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
PASS = 'graphics/nvn/replay/rp_pass.c'

GUARD = 'if (P.area_on && (!known || !pass_area_contains(sc.x, sc.y, (uint32_t)sc.w, (uint32_t)sc.h))) {'   # 本仓这处是块（另记 P.area_cut）：变异只改条件
DFLT = 'g_fl_area = nvn_plat_flag("nvk_pass_area", 1) != 0;'

# (名字, [(锚点, 替换)], 期望红的那一行里必须出现的片段)
mutations = [
    ('后一笔越出区域不收通道', [(GUARD, 'if (P.area_on && known && 0) {')],
     'g_area_escape == esc0'),
    ('后一笔没有裁剪仍续接局部通道', [(GUARD, 'if (P.area_on && known && !pass_area_contains(sc.x, sc.y, (uint32_t)sc.w, (uint32_t)sc.h)) {')],
     'g_area_escape == esc0'),
    ('缺省改回关', [(DFLT, 'g_fl_area = nvn_plat_flag("nvk_pass_area", 0) != 0;')],
     "g_pd[0].area_w == (local ? 16u : 0u)"),
]

others = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
          *('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c', 'rp_present.c', 'rp_draw.c', 'nvn_unimpl.c')),
          'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
objs = []


def run(name, code):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / 'rp_pass.c'; src.write_text(code, encoding='utf-8')
    o = d / 'rp_pass.o'
    cc_cache.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    cc_cache.run([CC, *objs, str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180)


def main():
    for x in others:
        o = OUT / ('obj_%s.o' % Path(x).stem)
        cc_cache.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
        objs.append(str(o))
    src = (ROOT / PASS).read_text(encoding='utf-8')
    pos = run('positive', src)
    if pos.returncode:
        red_exit('正对照没过', pos)
    print('正对照：', [l for l in pos.stdout.splitlines() if '项检查' in l or '渲染区域不变式' in l][-2:], flush=True)
    for i, (name, edits, want) in enumerate(mutations):
        code = src
        for old, new in edits:
            assert code.count(old) == 1, (name, '变异锚点', old[:60])
            code = code.replace(old, new)
        r = run('m%d' % i, code)
        out = r.stdout + r.stderr
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        if want not in out:
            reds = [l for l in out.splitlines() if '【红】' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, want, '\n'.join(reds[:6])))
        print('  %s：已拦住（红在「%s」）' % (name, want), flush=True)
    print('PASS: 通道渲染区域收窄共 %d 个变异体全部被单测拦住' % len(mutations))


main()
