#!/usr/bin/env python3
"""回放主线程近路（rp_exec.c / rp_entry.c nvk_hot_cheap：分时计数单写者数组 + 池查找备忘不经 TLS）的负对照。
正对照两档（关 / 开）整套必须绿；每个变异体改坏一处，开那档必须红（t_hot_cheap 的计数核对），关那档必须仍绿。
用法：python3 hot_cheap_mutation_test.py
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
OUT = ROOT / 'build/hot-cheap-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
RES = 'graphics/nvn/replay/rp_exec.c'

RES2 = 'graphics/nvn/replay/rp_res.c'
mutations = [
    ('主线程那份不记', RES, '__atomic_store_n(&g_pf_own[i], __atomic_load_n(&g_pf_own[i], __ATOMIC_RELAXED) + v, __ATOMIC_RELAXED);', '(void)v;'),
    ('取数不并主线程那份', RES, '+ (own - g_pf_own_last[i]); g_pf_own_last[i] = own;', '+ 0 * own;'),
    ('取数后不记上次读数', RES, '+ (own - g_pf_own_last[i]); g_pf_own_last[i] = own;', '+ (own - g_pf_own_last[i]);'),
    ('从不认定主线程', RES, 'g_hot_owner = pthread_self(); __atomic_store_n(&g_hot_state, 2, __ATOMIC_RELEASE);', 'g_hot_owner = pthread_self();'),
    ('取视图命中读数不并主线程那份', RES2, '*hit = atomic_load(&g_vm_hit) + __atomic_load_n(&g_vm_hit_own, __ATOMIC_RELAXED);', '*hit = atomic_load(&g_vm_hit);'),
    ('窄作废命中读数不并主线程那份', RES2, 'w[0] = atomic_load(&g_vr_hit) + __atomic_load_n(&g_vr_hit_own, __ATOMIC_RELAXED);', 'w[0] = atomic_load(&g_vr_hit);'),
    ('主线程那份视图计数不记', RES2, 'if (own_) __atomic_store_n(&(own), __atomic_load_n(&(own), __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED); \\', 'if (own_) (void)0; \\'),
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


def build(name, target, code):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / Path(target).name; src.write_text(code, encoding='utf-8')
    o = d / (Path(target).stem + '.o')
    cc_cache.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    cc_cache.run([CC, *(v for k, v in objs.items() if k != target), str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return exe


def run(exe, env=None):   # 档位只是运行时环境变量：同一变体编链一次，各档各遍都跑这一份
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180, env={**os.environ, **(env or {})})


TIERS = [{'T_HOT': '0'}, {'T_HOT': '1'}, {'T_HOT': '1', 'T_VIEW_MEMO': '1', 'T_VIEW_WAYS': '2'}, {'T_HOT': '1', 'T_VIEW_MEMO': '1', 'T_VIEW_REUSE': '1'}]   # 后两档打开取视图备忘的计数核对（t_view_ways）


def main():
    for x in srcs:
        objs[x] = obj(x)
    src = {t: (ROOT / t).read_text(encoding='utf-8') for t in (RES, RES2)}
    pexe = build('positive', RES, src[RES])
    for t in TIERS:
        pos = run(pexe, t)
        if pos.returncode:
            red_exit('正对照没过 %s' % t, pos)
    print('正对照：四档全绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, tgt, old, new) in enumerate(mutations):
        assert src[tgt].count(old) == 1, (name, '变异锚点')
        mexe = build('m%d' % i, tgt, src[tgt].replace(old, new))
        runs = [[run(mexe, t) for _ in range(3)] for t in TIERS]
        reds = [[x.returncode for x in row] for row in runs]   # 各跑 3 次：红得不稳不算拦住
        if any(reds[0]):
            red_exit(name + '：关那档也红了', next(x for x in runs[0] if x.returncode))
        if not any(all(x) for x in reds[1:]):
            raise SystemExit(name + '：变异体居然通过了')
        print('  %s：已拦住' % name, flush=True)
    print('【负对照结束】', flush=True)
    print("PASS: 主线程近路共 %d 个变异体全部被单测拦住" % len(mutations))


main()
