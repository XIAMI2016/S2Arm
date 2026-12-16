#!/usr/bin/env python3
# 出库被结束后留下的 dshb_* 工作目录回收（graphics/tools/direct/dsh/batch/Build.cs Metal.SweepStaleWork，经 dsh_batch --sweep-stale-work <目录> 调）。
# 期望按规则手写，不跑被测实现算：属主进程已不在的 dshb_<进程号>_<32 位小写十六进制> 与 dshb_probe_<进程号> 删；
#   属主还活着的（本测试进程自己）、名字不合格式的、同名的普通文件、别的目录一律不动；删掉几个就打 swept <个数>。
# 反证：旧实现没有 --sweep-stale-work 这个入口，返回非 0 即红。用法：t_dshb_sweep.py
import os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__)); R = os.path.abspath(os.path.join(HERE, '../../../..'))
sys.path.insert(0, os.path.join(R, 'translator')); import dsh_batch
fails = []
def ck(what, cond):
    print(('✓ ' if cond else '✗ ') + what)
    if not cond: fails.append(what)

p = subprocess.Popen([sys.executable, '-c', 'pass']); p.wait(); dead = p.pid   # 已退出的进程号
live = os.getpid()
G = '0123456789abcdef0123456789abcdef'
with tempfile.TemporaryDirectory(prefix='t_dshb_sweep_') as td:
    gone = [f'dshb_{dead}_{G}', f'dshb_probe_{dead}']
    kept = [f'dshb_{live}_{G}', f'dshb_probe_{live}', f'dshb_{dead}', f'dshb_{dead}_{G[:31]}', f'dshb_{dead}_{G}x', 'keep_me']
    for d in gone + kept:
        os.makedirs(os.path.join(td, d, 'sub')); open(os.path.join(td, d, 'sub', 'side_1.dat'), 'wb').write(b'x' * 4096)
    open(os.path.join(td, f'dshb_{dead}_{"f" * 32}'), 'wb').write(b'file')   # 同名普通文件
    r = subprocess.run([*dsh_batch.get()[0], '--sweep-stale-work', td], capture_output=True, text=True)
    ck(f'入口返回 0（{(r.stdout + r.stderr).strip()[-200:]}）', r.returncode == 0)
    ck('打出 swept 2', r.stdout.strip() == 'swept 2')
    for d in gone: ck(f'删了 {d}', not os.path.exists(os.path.join(td, d)))
    for d in kept: ck(f'没动 {d}', os.path.isfile(os.path.join(td, d, 'sub', 'side_1.dat')))
    ck('同名普通文件没动', os.path.isfile(os.path.join(td, f'dshb_{dead}_{"f" * 32}')))
    r2 = subprocess.run([*dsh_batch.get()[0], '--sweep-stale-work', os.path.join(td, 'no_such_dir')], capture_output=True, text=True)
    ck('目录不存在：返回 0、swept 0', r2.returncode == 0 and r2.stdout.strip() == 'swept 0')
print(f'【红】{len(fails)} 项不符' if fails else '【绿】全部相符'); sys.exit(1 if fails else 0)
