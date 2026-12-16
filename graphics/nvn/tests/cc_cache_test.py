#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""tools/cc_cache.py（变异测试用的进程内目标文件复用）自身的用例，期望值手写：
① 同一源文件链两次 → 第二次命中，退出码照旧 3
② .c 不变、只改它包含的头文件（3 → 7）→ 不命中旧件，退出码 7（改头文件的变异不会拿到旧目标文件）
③ 同一路径改源文件内容（5 → 6）→ 退出码 6
④ S2A_CC_CACHE_OFF=1 → 不计命中，结果照旧
⑤ 编译错误 → 返回非零，check=True 时抛 CalledProcessError
⑥ 依赖表保留转义空格与续行；只改带空格路径的头文件 → 不命中旧件，退出码 17
⑦ 单个「-c 源 -o 目标」编译：第二次命中，-o 照样写出，链出退出码 9
⑧ S2A_CC_CACHE_DIR 跨进程：第二个进程共享命中 1；改头文件后第三个进程不命中、退出码 23
⑨ 带 -MD（门禁按 .d 学依赖）：真编与命中都在目标文件旁写出 .d，内容相同、含源文件与它包含的头文件；-MF 指定路径照写
⑩ S2A_CCDEPS_DIR（门禁 ccdeps 学依赖）：真编、命中各往该目录写一份 .d（共 2 份），都含被包含的头文件绝对路径
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tools'))
import cc_cache  # noqa: E402

CC = os.environ.get('CC', 'cc')
bad, n = [], 0


def ok(cond, what, got=''):
    global n
    n += 1
    print(('✓ ' if cond else '✗ ') + what + ('' if cond else f'（真结果 {got}）'))
    if not cond: bad.append(what)


def build(td, name, code):
    src = Path(td) / (name + '.c'); src.write_text(code)
    exe = Path(td) / name
    r = cc_cache.run([CC, '-std=c11', '-Wall', '-Werror', '-I' + td, str(src), '-o', str(exe)], capture_output=True, text=True)
    return r, exe


with tempfile.TemporaryDirectory(prefix='cc-cache-test-') as td:
    hdr = Path(td) / 'val.h'; hdr.write_text('#define VAL 3\n')
    code = '#include "val.h"\nint main(void) { return VAL; }\n'
    r, exe = build(td, 'hdr', code)
    ok(r.returncode == 0 and subprocess.run([str(exe)]).returncode == 3, '首次编出退出码 3', r.stderr)
    h0 = cc_cache.STATS['hit']
    r, exe = build(td, 'hdr', code)
    ok(cc_cache.STATS['hit'] - h0 == 1 and subprocess.run([str(exe)]).returncode == 3, '① 第二次命中、退出码 3', cc_cache.STATS)
    hdr.write_text('#define VAL 7\n'); h0 = cc_cache.STATS['hit']
    r, exe = build(td, 'hdr', code)
    rc = subprocess.run([str(exe)]).returncode
    ok(cc_cache.STATS['hit'] - h0 == 0 and rc == 7, '② 只改头文件：不命中，退出码 7', rc)
    build(td, 'src', 'int main(void) { return 5; }\n')
    r, exe = build(td, 'src', 'int main(void) { return 6; }\n')
    rc = subprocess.run([str(exe)]).returncode
    ok(rc == 6, '③ 改源文件：退出码 6', rc)
    os.environ['S2A_CC_CACHE_OFF'] = '1'
    try:
        h0 = cc_cache.STATS['hit']
        r, exe = build(td, 'src', 'int main(void) { return 6; }\n')
        ok(cc_cache.STATS['hit'] - h0 == 0 and subprocess.run([str(exe)]).returncode == 6, '④ 关缓存：不计命中，退出码 6')
    finally:
        del os.environ['S2A_CC_CACHE_OFF']
    r, _ = build(td, 'broken', 'int main(void) { return x; }\n')
    ok(r.returncode != 0 and 'x' in r.stderr, '⑤ 编译错误照样非零并带报错', r.returncode)
    try:
        src = Path(td) / 'broken.c'
        cc_cache.run([CC, str(src), '-o', str(Path(td) / 'b2')], check=True, capture_output=True, text=True)
        ok(False, '⑤ check=True 编译错误抛异常', '没抛')
    except subprocess.CalledProcessError:
        ok(True, '⑤ check=True 编译错误抛异常')

    depfile = Path(td) / 'paths.d'
    depfile.write_text('out.o: main.c include/plain.h \\\n include/with\\ space.h\n')
    deps = cc_cache._deps(depfile)
    ok(deps == ['main.c', 'include/plain.h', 'include/with space.h'], '⑥ 保留依赖路径的转义空格与续行', deps)

    hdr = Path(td) / 'with space' / 'val.h'
    hdr.parent.mkdir()
    hdr.write_text('#define VAL 3\n')
    code = '#include "with space/val.h"\nint main(void) { return VAL; }\n'
    r, exe = build(td, 'space', code)
    ok(r.returncode == 0 and subprocess.run([str(exe)]).returncode == 3, '⑥ 首次编译：退出码 3', r.stderr)
    h0 = cc_cache.STATS['hit']
    r, exe = build(td, 'space', code)
    ok(r.returncode == 0 and cc_cache.STATS['hit'] - h0 == 1 and subprocess.run([str(exe)]).returncode == 3,
       '⑥ 头文件不变：命中，退出码 3', cc_cache.STATS)
    hdr.write_text('#define VAL 17\n')
    h0 = cc_cache.STATS['hit']
    r, exe = build(td, 'space', code)
    rc = subprocess.run([str(exe)]).returncode if r.returncode == 0 else None
    hits = cc_cache.STATS['hit'] - h0
    ok(hits == 0 and rc == 17, '⑥ 只改带空格路径的头文件：不命中，退出码 17', f'命中 {hits}，退出码 {rc}')

    # ⑦ 单个 -c 编译：第二次命中，输出 .o 照样写到 -o 指的地方，链出来退出码 9
    one = Path(td) / 'one.c'; one.write_text('int main(void) { return 9; }\n')
    objs = []
    for i in range(2):
        o = Path(td) / f'one{i}.o'
        h0 = cc_cache.STATS['hit']
        r = cc_cache.run([CC, '-std=c11', '-c', str(one), '-o', str(o)], capture_output=True, text=True)
        objs.append((r.returncode, o.exists(), cc_cache.STATS['hit'] - h0))
    subprocess.run([CC, str(Path(td) / 'one1.o'), '-o', str(Path(td) / 'one')], check=True)
    rc = subprocess.run([str(Path(td) / 'one')]).returncode
    ok(objs == [(0, True, 0), (0, True, 1)] and rc == 9, '⑦ 单个 -c：首次编、第二次命中，.o 都写出，退出码 9', f'{objs} 退出码 {rc}')

    # ⑧ 跨进程（S2A_CC_CACHE_DIR）：子进程甲编、子进程乙同一源同一头文件 → 共享命中 1；改头文件后子进程丙 → 共享命中 0、退出码 23
    share = Path(td) / 'share'; hdr = Path(td) / 'xp.h'; hdr.write_text('#define VAL 21\n')
    (Path(td) / 'xp.c').write_text('#include "xp.h"\nint main(void) { return VAL; }\n')
    child = ('import sys, subprocess; sys.path.insert(0, %r); import cc_cache; td = %r; '
             'r = cc_cache.run([%r, "-I" + td, td + "/xp.c", "-o", td + "/xp"], capture_output=True, text=True); '
             'print(cc_cache.STATS["shared_hit"], r.returncode, subprocess.run([td + "/xp"]).returncode)') % (
        str(Path(cc_cache.__file__).parent), td, CC)
    env = {**os.environ, 'S2A_CC_CACHE_DIR': str(share)}

    def kid():
        return subprocess.run([sys.executable, '-c', child], env=env, capture_output=True, text=True).stdout.split()

    a, b = kid(), kid()
    hdr.write_text('#define VAL 23\n')
    c = kid()
    ok(a == ['0', '0', '21'] and b == ['1', '0', '21'] and c == ['0', '0', '23'],
       '⑧ 跨进程：甲 0 命中 / 乙共享命中 1 / 改头文件后丙 0 命中、退出码 23', f'甲 {a} 乙 {b} 丙 {c}')

    # ⑨ -MD：第一次真编、第二次命中，两次都写出 md0.d / md1.d（目标文件旁），依赖含 md.c 与 mdh.h；-MF 指定路径照写
    (Path(td) / 'mdh.h').write_text('#define MDV 4\n')
    (Path(td) / 'md.c').write_text('#include "mdh.h"\nint mdv(void) { return MDV; }\n')
    got = []
    for i in range(2):
        o = Path(td) / f'md{i}.o'
        h0 = cc_cache.STATS['hit']
        r = cc_cache.run([CC, '-std=c11', '-I' + td, '-MD', '-c', str(Path(td) / 'md.c'), '-o', str(o)], capture_output=True, text=True)
        d = Path(td) / f'md{i}.d'
        deps = {Path(x).name for x in cc_cache._deps(d)} if d.exists() else set()
        got.append((r.returncode, cc_cache.STATS['hit'] - h0, {'md.c', 'mdh.h'} <= deps))
    mf = Path(td) / 'elsewhere.d'
    cc_cache.run([CC, '-std=c11', '-I' + td, '-MD', '-MF', str(mf), '-c', str(Path(td) / 'md.c'), '-o', str(Path(td) / 'md2.o')], capture_output=True, text=True)
    ok(got == [(0, 0, True), (0, 1, True)] and mf.exists() and 'mdh.h' in mf.read_text(),
       '⑨ -MD：真编 / 命中都写 .d 且含头文件，-MF 照写', f'{got} -MF 写出 {mf.exists()}')

    # ⑩ S2A_CCDEPS_DIR：同一源编两次（真编 + 命中），目录里出现 2 份 .d，各含 cdh.h 的绝对路径
    cdd = Path(td) / 'ccdeps'
    (Path(td) / 'cdh.h').write_text('#define CDV 5\n')
    (Path(td) / 'cd.c').write_text('#include "cdh.h"\nint cdv(void) { return CDV; }\n')
    os.environ['S2A_CCDEPS_DIR'] = str(cdd)
    try:
        for i in range(2):
            cc_cache.run([CC, '-std=c11', '-I' + td, '-c', str(Path(td) / 'cd.c'), '-o', str(Path(td) / f'cd{i}.o')], capture_output=True, text=True)
    finally:
        del os.environ['S2A_CCDEPS_DIR']
    ds = sorted(cdd.glob('*.d')) if cdd.exists() else []
    hdr_abs = str((Path(td) / 'cdh.h').resolve())
    ok(len(ds) == 2 and all(hdr_abs in cc_cache._deps(d) for d in ds), '⑩ S2A_CCDEPS_DIR：真编 / 命中各写一份 .d、含头文件绝对路径',
       f'{len(ds)} 份：' + '；'.join(d.read_text()[:120] for d in ds))

print(f'期望 {n} 项全符 → 真结果 ' + ('全符' if not bad else f'{len(bad)} 项不符：' + '；'.join(bad)))
sys.exit(1 if bad else 0)
