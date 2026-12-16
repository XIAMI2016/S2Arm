#!/usr/bin/env python3
# 单测共用：调 S2A.Dsh（graphics/tools/direct/dsh）的 C# 改写函数（dsh_cmp --fn，入口表在 dsh_cmp/Fn.cs）。直连着色器改写只有 C# 一份实现（不维护 Python 第二份）。
#   dll()：DSH_CMP_DLL 指定就用它；否则在 dsh_cmp/ 下 dotnet build -c Release -m:1（单节点、增量，持锁，与出包 dsh_batch 的构建及并发单测不互踩 S2A.Dsh 的 obj/）
#   batch([(名, [参数…]), …], dsx=None) → 每例 {"ok": 值} | {"err": 类名}（值的形状见 Fn.cs 文件头：元组 → 列表）
#   fn(名, *参数, dsx=None) → 值；C# 抛异常时抛 DshFnError(类名)。dsx = libdsx.dylib（spill_fix / color_round 等要它）
import json, os, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.abspath(os.path.join(HERE, '../../../..'))
PROJ = os.path.join(HERE, 'dsh_cmp', 'dsh_cmp.csproj'); OUT = os.path.join(HERE, 'dsh_cmp', 'bin', 'Release', 'net10.0', 'dsh_cmp.dll')
DSX = os.path.join(ROOT, 'build', 'dsx', 'libdsx.dylib')


class DshFnError(Exception):
    pass


def dotnet():
    d = os.environ.get('DOTNET') or os.path.expanduser('~/.dotnet/dotnet')
    return d if os.access(d, os.X_OK) else (shutil.which('dotnet') or d)


_dll = None
def dll():
    global _dll
    if _dll: return _dll
    if os.environ.get('DSH_CMP_DLL'):
        _dll = os.environ['DSH_CMP_DLL']; return _dll
    lkd = os.path.join(ROOT, 'build', 'dsh_batch'); os.makedirs(lkd, exist_ok=True)
    sys.path.insert(0, os.path.join(ROOT, 'translator')); import dsh_batch, xlock   # 按源内容判重编、不信时间戳（同 dsh_batch.build，见 src_digest）
    with xlock.held(os.path.join(lkd, '.lock')):   # 同出包 dmsh_build.py dsh_batch() 那把锁：两边都编 S2A.Dsh 工程、共用它的 obj/（xlock：等锁时打出谁拿着）
        dg = dsh_batch.src_digest(PROJ); stamp = os.path.join(os.path.dirname(OUT), '.src_digest'); last = open(stamp).read().strip() if os.path.exists(stamp) else ''
        # 源码摘要与上次编成时相同、产物在 → 不再调 dotnet build（同 dsh_batch.get 的快路）。12-15：原先每次调用都在锁里跑一遍增量编（重负载下几十秒），
        #   一组 Python 单测一个接一个拿这把锁，同一时刻要用 dsh_batch 的原生单测（nvn_vppack 编测试库）排在后面等，进程树 CPU 0、300 秒没输出，被看门狗判挂死
        if dg == last and os.path.exists(OUT): _dll = OUT; return _dll
        # -m:1：只用进程内节点、不起 MSBuild 子节点（11-14 macOS 宿主门禁 dsh_harden 红 MSB4166「Child node "2" exited prematurely」：
        #   子节点进程起来约 1 秒就崩，系统日志有它的 corpse，与被测代码无关）。单节点从机制上没有子节点可崩；
        #   这棵工程树（dsh_cmp → S2A.Dsh → Ryujinx.Graphics.Shader / Widen.Shader）可并行的少，本机重负载下实测单节点不慢于 -m:6
        r = subprocess.run([dotnet(), 'build', PROJ, '-c', 'Release', '-nodeReuse:false', '-v', 'q', '-m:1', *([] if dg == last else ['--no-incremental'])],
                           capture_output=True, text=True)
        if not r.returncode and os.path.exists(OUT): open(stamp, 'w').write(dg + '\n')
    if r.returncode or not os.path.exists(OUT):
        err = next((l for l in r.stdout.splitlines() if ' error ' in l), r.stdout[-300:] + r.stderr[-300:])
        raise SystemExit(f'✗ dsh_cmp 编不过（dotnet build {PROJ}）：{err.strip()[:300]}')
    _dll = OUT; return _dll


def run_ir(dll_path, env):
    """跑严格 IR 单测程序（tests/ampere_isa/*_ir.cs）：退出 0 还要见到它自己的收尾行「emitted IR: N/N; failures=0」且 N > 0。
    12-15 门禁洞：原先只回退出码，程序在 Main 之前就退出 0（0 例）也判绿。"""
    import re
    p = subprocess.run([dotnet(), str(dll_path)], env=env, timeout=60, capture_output=True, text=True)
    sys.stdout.write(p.stdout); sys.stderr.write(p.stderr)
    if p.returncode: return p.returncode
    if re.search(r'emitted IR: ([1-9][0-9]*)/\1; failures=0;', p.stdout): return 0
    print('【红】退出 0 但输出里没有收尾行「emitted IR: N/N; failures=0」——用例没跑到或提前退出')
    return 1


def batch(cases, dsx=None):
    with tempfile.TemporaryDirectory(prefix='dshfn_') as t:
        ci, co = os.path.join(t, 'cases.json'), os.path.join(t, 'res.json')
        with open(ci, 'w') as f: json.dump([{'fn': n, 'args': list(a)} for n, a in cases], f)
        cmd = [dotnet(), dll(), '--fn', ci, co] + (['--dsx', os.path.abspath(dsx)] if dsx else [])
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode or not os.path.exists(co): raise SystemExit(f'✗ dsh_cmp --fn 失败（退出 {r.returncode}）：{(r.stdout + r.stderr).strip()[-400:]}')
        with open(co) as f: res = json.load(f)
    if len(res) != len(cases): raise SystemExit(f'✗ dsh_cmp --fn 结果数 {len(res)} ≠ 用例数 {len(cases)}')
    return res


def fn(name, *args, dsx=None):
    r = batch([(name, args)], dsx)[0]
    if 'ok' not in r: raise DshFnError(r.get('err'))
    return r['ok']
