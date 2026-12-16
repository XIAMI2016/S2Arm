#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""Step 2D8-C2 冷池自适应前瞻保护窗与三类 mp 分账宿主单测 + 变异负对照。

正对照：t_dirty_rearm_win 全绿（普通编译 + ASan/UBSan）。
负对照：在 build/dirty-rearm-win-mutations/ 副本里对 nvn_dirty.c 做 5 项点变异（不碰源码树），每项必红。

用法：python3 graphics/nvn/tests/dirty_rearm_win_mutation_test.py
"""
import os
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
REPLAY = ROOT / 'graphics/nvn/replay'
DIRTY_DIR = ROOT / 'graphics/nvn/gfx/nvn'
DIRTY = DIRTY_DIR / 'nvn_dirty.c'
TEST = Path(__file__).with_name('t_dirty_rearm_win.c')
OUT = ROOT / 'build/dirty-rearm-win-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = shlex.split(os.environ.get('CC', 'cc'))
INC = [REPLAY, ROOT / 'runtime/include', ROOT / 'graphics/nvn/backend',
       *(ROOT / 'graphics/nvn' / p for p in ('gfx/nvn', 'gfx/nvn/include', 'gfx/tex', 'gfx'))]
WEAK_LINK = (subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'],
                            check=True, capture_output=True, text=True).stdout.split()
             if sys.platform == 'darwin' else [])
LINK = (['-Wl,-dead_strip', '-Wl,-exported_symbol,_main', *WEAK_LINK]
        if sys.platform == 'darwin' else ['-Wl,--gc-sections'])


def build_and_run(name, dirty_code, strict=False, sanitizers=False):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    (d / 'nvn_dirty.c').write_text(dirty_code, encoding='utf-8')
    exe = d / 't_dirty_rearm_win'
    cmd = [*CC, '-std=c11', '-D_DEFAULT_SOURCE', '-O1', '-g',
           *(['-Wall', '-Wextra', '-Werror'] if strict else ['-w']),
           *(['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if sanitizers else []),
           '-pthread', '-ffunction-sections', '-fdata-sections',
           '-I' + str(d), *('-I' + str(p) for p in INC),
           *LINK, str(d / 'nvn_dirty.c'), str(TEST), '-o', str(exe)]
    subprocess.run(cmd, check=True, cwd=ROOT)
    env = dict(os.environ)
    if sanitizers:
        env['ASAN_OPTIONS'] = 'detect_leaks=0'
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=60, env=env)


MUTANTS = [
    (
        '撤掉冷池前瞻扩窗（退回基线 64 次）',
        'uintptr_t span_end = (i == lq + 1) ? rearm_widen_forward(r, fp, lq, npg) : i;',
        'uintptr_t span_end = i;',
        'case1: 冷池 64 块指数扩窗 mprotect 次数从 64 压到 7',
    ),
    (
        '撤掉 mp_faults 缺页重置冷却守卫（活跃池持续缺页不重置冷却）',
        'if (faults != seen) {',
        'if (0 && faults != seen) {',
        'case4: 活跃写池高频缺页持续重置冷却',
    ),
    (
        '退回永久锁死（加载期写过后永不恢复冷扩）',
        'if (clean < (cd ? cd : REARM_COOLDOWN_BASE)) {',
        'if (1 || clean < (cd ? cd : REARM_COOLDOWN_BASE)) {',
        'case4c: 加载期写过的冷池冷却 4 块后恢复指数扩窗',
    ),
    (
        '撤掉前瞻区误伤冷却翻倍守卫（冷却恒定 4 不翻倍）',
        'if (whi > wlo && last >= wlo && first < whi) {',
        'if (0 && whi > wlo && last >= wlo && first < whi) {',
        'case4: 缺页打中前瞻区记 widen_bad_hits>=1',
    ),
    (
        '撤掉别名池禁扩窗守卫（aliases>0 仍扩窗）',
        'if (atomic_load_explicit(&r->aliases, memory_order_relaxed)) {',
        'if (0 && atomic_load_explicit(&r->aliases, memory_order_relaxed)) {',
        'case3d: 别名池 (aliases>0) 禁止扩窗',
    ),
    (
        '扩窗遇既有 PG_PROT 不截断（跨过已保护块）',
        'if (cur != PG_NONE) break;\n                uint8_t st = PG_NONE;',
        'if (cur == PG_BUSY) break;\n                uint8_t st = cur;',
        'case3a: 遇 chunk 4 PG_PROT 屏障后停扩',
    ),
    (
        '撤掉三类 mp 分账累计',
        'atomic_fetch_add_explicit(&g_mp_cause_calls[cause], 1, memory_order_relaxed);',
        '(void)cause;',
        'case7: breakdown rearm 计数/页数精确',
    ),
]


def main():
    dirty_orig = DIRTY.read_text(encoding='utf-8')
    r = build_and_run('pos', dirty_orig, strict=True, sanitizers=False)
    if r.returncode != 0 or '✓ t_dirty_rearm_win' not in r.stdout:
        sys.stderr.write(r.stdout + r.stderr)
        raise SystemExit('正控失败：t_dirty_rearm_win 未绿')
    print(f'正控：{r.stdout.strip()}')

    r_san = build_and_run('pos_asan', dirty_orig, strict=True, sanitizers=True)
    if r_san.returncode != 0 or '✓ t_dirty_rearm_win' not in r_san.stdout:
        sys.stderr.write(r_san.stdout + r_san.stderr)
        raise SystemExit('ASan/UBSan 正控失败')
    print(f'正控(ASan/UBSan)：{r_san.stdout.strip()}')

    print(f'【负对照开始】dirty_rearm_win：{len(MUTANTS)} 项点变异，每项必须精准拦截')
    for idx, (desc, old, new, expect_err) in enumerate(MUTANTS, 1):
        assert old in dirty_orig, f'变异 #{idx} 锚点未命中：{old!r}'
        mut = dirty_orig.replace(old, new, 1)
        assert mut != dirty_orig
        mr = build_and_run(f'mut_{idx}', mut, strict=False, sanitizers=False)
        out = mr.stdout + mr.stderr
        if mr.returncode == 0 or expect_err not in out:
            sys.stderr.write(f'【红】变异 #{idx}（{desc}）未按预期变红（rc={mr.returncode}）\n{out}\n')
            raise SystemExit(1)
        print(f'负对照 #{idx} 必红通过：{desc}（命中 {expect_err}）')
    print(f'【负对照结束】dirty_rearm_win {len(MUTANTS)} 项点变异全部精准拦截')

    shutil.rmtree(OUT, ignore_errors=True)
    print(f'✓ dirty_rearm_win_mutation_test：正控 + ASan/UBSan + {len(MUTANTS)} 项点变异全过')


if __name__ == '__main__':
    main()
