#!/usr/bin/env python3
"""部分沿用（rp_draw.c nvk_bind_part：只换常量缓冲地址、或只改写了部分常量缓冲内容的阶段，没变的项沿用上一组绑定）的负对照。
正对照三档（关 / 沿用 / 沿用并逐项比对）整套必须绿；每个变异体拿掉一条沿用条件，沿用或比对那档必须红，关那档必须仍绿。
段号那条是等价的（换段一律重立脏，部分沿用不成立），不列；GPU 待写回（g_ub_pq）那条没有单独的用例（沿用只在没有待写回时成立，靠读码）。
用法：python3 bind_part_mutation_test.py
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
OUT = ROOT / 'build/bind-part-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
RES = 'graphics/nvn/replay/rp_draw.c'

mutations = [
    ('不核写入区间','(part_clean || !rp_write_touched(g_lb[pi].wmark, cb->addr, (uint32_t)cbuf_len(cb)))','1'),   # 写代号变了不再一律否掉部分沿用：被写过的常量缓冲项必须重取
    ('不核 base instance','(!prog_stage_reads_drv0(pg, pi) || g_lb[pi].base_instance == base_instance);','1;'),   # 只有读 DRV0 的阶段核首实例（#2684）；变异成都不核
    ('不核常量地址','g_lb[pi].ub_a[i] == cb->addr && ',''),
    ('不核常量长度','&& g_lb[pi].ub_s[i] == cb->size &&','&&'),
    ('存储缓冲脏也算部分沿用','g_bind_part_dirty[st] = !rp_args_dirty[st] && rp_bind_dirty[st];','g_bind_part_dirty[st] = 1;'),
]
srcs = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
        *('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_draw.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
        'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
objs = {}


def obj(x):
    o = OUT / ('obj_%s.o' % Path(x).stem)
    cc_cache.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
    return str(o)


def run(name, target, code, env=None):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / Path(target).name; src.write_text(code, encoding='utf-8')
    o = d / (Path(target).stem + '.o')
    cc_cache.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    cc_cache.run([CC, *(v for k, v in objs.items() if k != target), str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    # 本仓的常量缓冲「只换地址」用例在单独进程 --bind-only（按 nvk_ubo_dirty_split=0）跑：主流程 + 它两个都过才算过
    a = subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180, env={**os.environ, **(env or {})})
    b = subprocess.run([str(exe), '--bind-only'], capture_output=True, text=True, cwd=ROOT, timeout=180, env={**os.environ, **(env or {})})
    return subprocess.CompletedProcess(a.args, a.returncode or b.returncode, a.stdout + b.stdout, a.stderr + b.stderr)


TIERS = [{'T_BIND_PART': '0'}, {'T_BIND_PART': '1'}, {'T_BIND_PART': '2'}]


def main():
    for x in srcs:
        objs[x] = obj(x)
    base = (ROOT / RES).read_text(encoding='utf-8')
    for t in TIERS:
        pos = run('positive', RES, base, t)
        if pos.returncode:
            red_exit('正对照没过 %s' % t, pos)
    print('正对照：三档全绿', flush=True)
    print('【负对照开始】', flush=True)
    # 失败先收口负对照块再报红：真红不能落在【负对照开始】…【负对照结束】里被当成预期的红
    def fail(msg, proc=None):
        print('【负对照结束】', flush=True)
        if proc is not None:
            red_exit(msg, proc)
        raise SystemExit(msg)
    for i, (name, old, new) in enumerate(mutations):
        if base.count(old) != 1:
            fail('%s：变异锚点命中 %d 处（要 1 处）' % (name, base.count(old)))
        runs = [[run('m%d_%d' % (i, n), RES, base.replace(old, new), t) for _ in range(3)] for n, t in enumerate(TIERS)]
        reds = [[x.returncode for x in row] for row in runs]   # 各跑 3 次：红得不稳不算拦住
        if any(reds[0]):
            fail(name + '：关那档也红了', next(x for x in runs[0] if x.returncode))
        if not any(all(x) for x in reds[1:]):
            fail(name + '：变异体居然通过了')
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print("PASS: 部分沿用共 %d 个变异体全部被单测拦住" % len(mutations))


main()
