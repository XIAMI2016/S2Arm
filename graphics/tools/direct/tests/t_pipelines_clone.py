#!/usr/bin/env python3
# 门禁覆盖：graphics/tools/direct/cs_pipelines.py graphics/tools/direct/base_pipelines.py
# cs_pipelines.clone 多线程同写一个目标（base_pipelines / cs_pipelines 用 ThreadPoolExecutor 并发出管线，两路碰上同一缓存键时同写一个缓存文件）：
#   16 条线程各 200 次同时 clone 到同一目标。期望按构造写死：没有任何一次抛异常；目标内容等于源；目录里不留 *.tmp。
#   修前临时件名只带进程号，同进程两条线程共用一个临时件：先改名的一条把它挪走，后一条 os.replace 报 FileNotFoundError（Ori 2 出包实例）
# put_same：Windows 上目标正被读着就不许覆盖。期望按定义写死：目标在 → 不抛、内容不变、自己的临时件不留；目标不在又没权限 → 照抛。
#   Windows 拿真句柄占着目标；别的系统占着也能覆盖，用假的 os.replace 报拒绝访问
import contextlib, os, sys, tempfile, threading
from pathlib import Path
from unittest.mock import patch
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import cs_pipelines
from cs_pipelines import clone, put_same

with tempfile.TemporaryDirectory() as d:
    d = Path(d); src = d / 'src.bin'; src.write_bytes(os.urandom(64 * 1024)); dst = d / 'cache' / 'ab' / 'ab12.e'; dst.parent.mkdir(parents=True)
    errs = []; go = threading.Barrier(16)
    def worker():
        go.wait()
        for _ in range(200):
            try: clone(src, dst, put_same)   # 出包写缓存就是这样调
            except Exception as e: errs.append(repr(e)); return
    ts = [threading.Thread(target=worker) for _ in range(16)]
    for t in ts: t.start()
    for t in ts: t.join()
    left = [p.name for p in dst.parent.iterdir() if p.name.endswith('.tmp')]
    ok = not errs and dst.read_bytes() == src.read_bytes() and not left
    print(('✓' if ok else '✗') + f' t_pipelines_clone：16 线程 × 200 次同写一个目标，异常 {len(errs)} 次{("（例 " + errs[0][:120] + "）") if errs else ""}，内容{"一致" if dst.read_bytes() == src.read_bytes() else "不一致"}，残留临时件 {len(left)} 个')

def denied(*_): raise PermissionError(13, '拒绝访问')


with tempfile.TemporaryDirectory() as d:
    d = Path(d); dst, tmp = d / 'm1.metallib', d / 'm1.7.metallib'
    real = contextlib.nullcontext() if os.name == 'nt' else patch.object(cs_pipelines.os, 'replace', denied)
    dst.write_bytes(b'first'); tmp.write_bytes(b'late')
    with open(dst, 'rb') as hold, real:
        try: put_same(tmp, dst); e1 = ''
        except OSError as e: e1 = repr(e)
        kept = hold.read()
    a = not e1 and kept == dst.read_bytes() == b'first' and not tmp.exists()
    tmp.write_bytes(b'late'); dst.unlink()
    with patch.object(cs_pipelines.os, 'replace', denied):
        try: put_same(tmp, dst); b = False
        except PermissionError: b = tmp.exists()
    print(('✓' if a else '✗') + f' put_same：目标占着{"（真句柄）" if os.name == "nt" else "（模拟）"}→ 用现成的；{e1 or "没抛"}，内容 {dst.name} = {kept!r}')
    print(('✓' if b else '✗') + ' put_same：目标不在又没权限 → 照抛，临时件不动')
sys.exit(0 if ok and a and b else 1)
