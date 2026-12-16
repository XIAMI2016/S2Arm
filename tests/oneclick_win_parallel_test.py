#!/usr/bin/env python3
"""pack/orch/oneclick_win.py 并行度按内存封顶（#711：Windows 16 GB 抽取按逻辑核数开满进程池、MemoryError）单测：python3 tests/oneclick_win_parallel_test.py
期望按 tools/cores.sh 同一口径手算（不跑被测实现）：
  抽取 / 改写 = min(核数, 内存 GB × 3 // 4 × 2 // 3)，至少 1
  直连库编译 = min(核数, 1 + (内存 GB × 1024 × 3 // 4 − 1740 − 128) // 96)，至少 1（128 / 96 是 Windows metal.exe 12-10 实测峰值 / p90 取整，不是 Mac 的 1065 / 420）
  16 GB / 32 核：12 × 2 // 3 = 8；1 + (12288 − 1868) // 96 = 1 + 108 = 109 → 32 → (8, 32)
  16 GB / 12 核：(8, 12)      8 GB / 8 核：6 × 2 // 3 = 4；1 + 4276 // 96 = 45 → 8 → (4, 8)
  4 GB / 8 核：3 × 2 // 3 = 2；1 + 1204 // 96 = 13 → 8 → (2, 8)    2 GB / 8 核：1 × 2 // 3 = 0 → 1；1 + (−332) // 96 = −3 → 1 → (1, 1)
  内存读不到 / 16 核：(16, 16)（不拦，照旧）     环境 S2A_CPU_BAKE=3、S2A_DIRECT_J=5：用给的
  此刻可用内存（执行锁读写化后玩着一款也能出包）：预算 = min(总量 × 3/4, 可用 − 1 GB)
    32 GB / 32 核、可用 30000 MB（空闲）：min(24, 28) = 24 GB → 16；min(24576, 28976) = 24576 MB → 1 + 22708 // 96 = 237 → 32 → (16, 32)（同不给可用）
    32 GB / 32 核、可用 9216 MB（一局占着）：min(24, 8) = 8 → 8 × 2 // 3 = 5；min(24576, 8192) = 8192 → 1 + 6324 // 96 = 66 → 32 → (5, 32)
    32 GB / 32 核、可用 3584 MB（12-10 实况：WSL 占着）：min(24, 2) = 2 → 1；2560 MB → 1 + 692 // 96 = 8 → (1, 8)（Mac 口径同条件 1 + (−245) // 420 = 0 → 1 路）
    16 GB / 8 核、可用 2048 MB：min(12, 1) = 1 → 0 → 1；1024 MB → 1 + (−844) // 96 = −8 → 1 → (1, 1)
  direct() 交给直连库脚本的 J / S2A_CPU_BAKE 就是上面两个数（S2A_MEM_TOTAL_GB=16、--jobs 32 → J=32、S2A_CPU_BAKE=8）
  工作根联接退回拷贝（v0.3.1 exFAT）：建不了联接 → 整份拷、内容一样；目标已在 → 报错"""
import os, sys, tempfile
from pathlib import Path

R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R))
from pack.orch import oneclick_win as ow   # noqa: E402
ow.LINUX = False   # 这些单测按 Windows / Mac 的编排写：Linux 开发机上钉回非 Linux，免得走进 Darling 分支

bad = 0
def chk(name, want, got):
    global bad
    ok = want == got; bad += not ok
    print(f'{"通" if ok else "不通"} {name}：期望 {want!r} → 真结果 {got!r}')

chk('metal 内存常数：Mac（非 Windows、非 Linux）256 / 128', (256, 128), ow.metal_mb())
ow.LINUX = True
chk('metal 内存常数：Linux 256 / 160', (256, 160), ow.metal_mb())
ow.LINUX = False
ow.metal_mb = lambda: (128, 96)   # 下面路数各例按 Windows 实测值算（单测不在 Windows 上跑，WIN 是假）
for k in ('S2A_CPU_BAKE', 'S2A_DIRECT_J', 'S2A_MEM_TOTAL_GB', 'S2A_MEM_AVAIL_MB', 'S2A_DIRECT_CACHE', 'S2A_DIRECT_CACHE_ROOT', 'S2A_PSO_SOURCES', 'S2A_PSO_KNOW'):
    os.environ.pop(k, None)
for (gb, jobs), want in {(16, 32): (8, 32), (16, 12): (8, 12), (8, 8): (4, 8), (4, 8): (2, 8), (2, 8): (1, 1), (None, 16): (16, 16)}.items():
    chk(f'{gb} GB / {jobs} 核', want, ow.parallel(jobs, gb))
for (gb, jobs, avail), want in {(32, 32, 30000): (16, 32), (32, 32, None): (16, 32), (32, 32, 9216): (5, 32), (32, 32, 3584): (1, 8), (16, 8, 2048): (1, 1)}.items():
    chk(f'{gb} GB / {jobs} 核 / 可用 {avail} MB', want, ow.parallel(jobs, gb, avail))
os.environ['S2A_CPU_BAKE'] = '3'; os.environ['S2A_DIRECT_J'] = '5'
chk('环境给了就用给的', (3, 5), ow.parallel(32, 16))
os.environ.pop('S2A_CPU_BAKE'); os.environ.pop('S2A_DIRECT_J')
os.environ['S2A_MEM_TOTAL_GB'] = '16'
chk('S2A_MEM_TOTAL_GB 手动指定', 16, ow.mem_gb())
os.environ['S2A_MEM_AVAIL_MB'] = '1000000'   # direct() 那条按总量算（门禁在 Windows 上跑时不读真可用内存）
chk('S2A_MEM_AVAIL_MB 手动指定', 1000000, ow.mem_avail_mb())

# Linux 读 /proc/meminfo 的 MemAvailable（原先只认 Windows，日志写「此刻可用 读不到」、路数只按总量封顶）：16777216 kB → 16384 MB；Mac 照旧 None
import builtins, io
keep_env, keep_plat, keep_open = os.environ.pop('S2A_MEM_AVAIL_MB'), sys.platform, builtins.open
builtins.open = lambda f, *a, **k: io.StringIO('MemTotal: 33554432 kB\nMemFree: 1 kB\nMemAvailable: 16777216 kB\n') if f == '/proc/meminfo' else keep_open(f, *a, **k)
try:
    sys.platform = 'linux'; chk('Linux 可用内存取 MemAvailable', 16384, ow.mem_avail_mb())
    sys.platform = 'darwin'; chk('Mac 不在这里读', None, ow.mem_avail_mb())
finally:
    sys.platform, builtins.open = keep_plat, keep_open; os.environ['S2A_MEM_AVAIL_MB'] = keep_env

seen = {}
real_sh = ow.Run.sh
def fake_sh(self, args, log, env=None, ok=(0,), cwd=None):
    if log != 'direct_lib.log': return real_sh(self, args, log, env, ok, cwd)
    seen['J'], seen['BAKE'] = env['J'], env['S2A_CPU_BAKE']
    return 0
ow.Run.sh = fake_sh
with tempfile.TemporaryDirectory() as t:
    t = Path(t); cur = t / 'cur'; cur.mkdir()
    ow.direct(ow.Run(t / 'o'), cur, 'ios', 32, '0100abcd00001000')
chk('direct() 交给直连库脚本的 J / S2A_CPU_BAKE', ('32', '8'), (seen.get('J'), seen.get('BAKE')))
# v0.3.1：工作根联到现行各项建不了联接（exFAT / FAT32 上 CreateJunction 报 WinError 1）→ 整份拷过来，内容一样；目标已在照旧报错（不悄悄覆盖）
real_symlink = os.symlink
def no_links(*a, **k): raise OSError(1, 'Incorrect function')
with tempfile.TemporaryDirectory() as t:
    t = Path(t); (t / 'src' / 'sub').mkdir(parents=True); (t / 'src' / 'sub' / 'f').write_bytes(b'x')
    os.symlink = no_links
    try:
        ow.junction(t / 'dst', t / 'src')
        chk('建不了联接：整份拷过来', (False, b'x'), ((t / 'dst').is_symlink(), (t / 'dst' / 'sub' / 'f').read_bytes()))
        try: ow.junction(t / 'dst', t / 'src'); again = '没报错'
        except OSError: again = '报错'
        chk('目标已在：照旧报错、不覆盖', '报错', again)
    finally:
        os.symlink = real_symlink
sys.exit(1 if bad else 0)
