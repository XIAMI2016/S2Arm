# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""量出手机出包要带进 App 的仓库子集：在审计钩子下跑 phone_main.py（同一进程跑完整条 driver 流水），
记下流水打开过的仓库文件（open / open_code 事件，含导入的 .py；从 __pycache__ 缓存导入的按缓存换回源码 .py，见 pyc_source）和列过的仓库目录（os.listdir / os.scandir），写成清单。
  audit_files.py <清单> -- <phone_main.py 的参数…>
清单每行「文件\t<相对仓库路径>」或「目录\t<相对仓库路径>」；写模式打开的仓库文件记「写\t…」（应为 0 行：手机上 App 包只读）。
原生库读的文件（nx_unpack / 着色器抽取三件 / dsh 出库，都在 s2a_nx_unpack 库里，Python 钩子看不到）：跑之前设 S2A_AUDIT_LIST=<清单>.native.tsv，
  库加载时接上只记不拦的访问记录（pack/onphone/nx_unpack_lib/audit_open.c），跑完按同一个 rel() 换算成相对仓库路径并进清单（同一套「文件 / 写 / 目录」口径）；
  原生记录没出或接不上（「坏」行）→ 退出码 1，不静默少记。
pack/onphone/stage_ios.sh 按它拷子集；子集够不够由「从子集跑出的程序包与全树跑出的逐字节相同」来证，不靠这份清单本身。"""
import fcntl
import importlib.util
import os
from pathlib import Path
import runpy
import sys
import threading

R = Path(__file__).resolve().parent.parent.parent
SEEN = {}
BAD = []   # 按目录句柄打开、取不到句柄路径的（接不上 → 退出码 1，不静默少记）
_IN = threading.local()   # 正在 _os_open 里：那次的 open 事件已按句柄路径记过，钩子跳过
_real_os_open = os.open


def rel(p, root=R):
    if isinstance(p, int):
        return None
    try:
        q = Path(os.fsdecode(p))
        q = (q if q.is_absolute() else Path.cwd() / q).resolve()
        return str(q.relative_to(root))
    except (ValueError, OSError, TypeError):
        return None


def pyc_source(r, root=R):
    """读的是 __pycache__ 下的字节码缓存 → 它的源码 .py（相对根）；不是缓存 / 源码不在 → None。
    缓存有效时导入只开 .pyc、对 .py 只取 stat，不发 open 事件：同一条流水在缓存新旧不同时记出的 .py 不同，
    而暂存（pack/onphone/stage_ios.sh）不拷 __pycache__——12-08 两款审计并集缺 translator/dsh_batch.py 等（只有它的 .pyc），暂存子集摘要核对报红。
    按 importlib.util.source_from_cache（导入系统自己的对应规则）换回源码，与缓存在不在无关"""
    if not (r.endswith(".pyc") and "__pycache__" in r):
        return None
    try:
        s = Path(importlib.util.source_from_cache(str(root / r)))
    except (ValueError, NotImplementedError):
        return None
    return str(s.relative_to(root)) if s.is_file() else None


def hook(ev, args):
    if getattr(_IN, "on", False):
        return
    if ev == "open" and args:
        r = rel(args[0])
        if r is not None:
            mode = args[1] if len(args) > 1 and isinstance(args[1], str) else "r"
            kind = "写" if any(c in mode for c in "wax+") else "文件"
            if SEEN.get(r) != "写":
                SEEN[r] = kind
            src = pyc_source(r) if kind == "文件" else None
            if src is not None and SEEN.get(src) != "写":
                SEEN[src] = "文件"
    elif ev in ("os.listdir", "os.scandir") and args:
        r = rel(args[0] if args[0] is not None else ".")
        if r is not None:
            SEEN.setdefault(r, "目录")


def _os_open(path, flags, mode=0o777, *, dir_fd=None):
    """os.open 的包装：带 dir_fd 的相对名按句柄的真实路径（F_GETPATH）记。open 审计事件不带 dir_fd，钩子只能按当前目录拼，
    shutil.rmtree（Python 3.13 起按句柄逐层开）与 tools/clonedir.py open_parent 开的名字原先被记成「仓库根/<名>」（12-08 两款审计并集 13 条假条目，
    句柄在仓库内时真读的文件记错位置）。不带 dir_fd 或绝对路径照旧交给钩子"""
    if dir_fd is None or isinstance(path, int) or os.path.isabs(os.fsdecode(path)):
        return _real_os_open(path, flags, mode, dir_fd=dir_fd)
    try:
        base = fcntl.fcntl(dir_fd, fcntl.F_GETPATH, bytes(1024)).split(b"\0", 1)[0]
        r = rel(os.path.join(os.fsdecode(base), os.fsdecode(path)))
        if r is not None and SEEN.get(r) != "写":
            SEEN[r] = "文件"
    except OSError as e:
        BAD.append(f"按目录句柄打开 {os.fsdecode(path)}：取不到句柄路径（{e}）")
    _IN.on = True
    try:
        return _real_os_open(path, flags, mode, dir_fd=dir_fd)
    finally:
        _IN.on = False


def install():
    sys.addaudithook(hook)
    os.open = _os_open   # shutil / clonedir 都在调用时按 os.open 取，换模块属性即生效


def merge_native(path, seen, root=R):
    """原生访问记录（audit_open.c：每行「文件|写|目录|坏\t<绝对路径或原因>」）并进 seen，口径同 hook；→ 接不上的原因列表（空 = 记全了）"""
    try:
        lines = Path(path).read_text(encoding="utf-8", errors="replace").splitlines()
    except FileNotFoundError:
        return [f"原生访问记录没出（{path}：库没加载，或加载时没设 S2A_AUDIT_LIST）"]
    bad = []
    for line in lines:
        kind, _, p = line.partition("\t")
        if kind == "坏":
            bad.append(p)
            continue
        r = rel(p, root)
        if r is None:
            continue
        if kind == "目录":
            seen.setdefault(r, "目录")
        elif seen.get(r) != "写":
            seen[r] = "写" if kind == "写" else "文件"
    return bad


def main():
    out, sep, *rest = sys.argv[1:]
    assert sep == "--"
    native = out + ".native.tsv"
    if os.path.exists(native):
        os.remove(native)
    os.environ["S2A_AUDIT_LIST"] = native   # 要在原生库加载前设：库的构造函数只在加载时读一次
    install()
    sys.argv = [str(R / "pack/onphone/phone_main.py"), *rest]
    rc = 0
    try:
        runpy.run_path(sys.argv[0], run_name="__main__")
    except SystemExit as e:
        rc = e.code if isinstance(e.code, int) else 1
    bad = BAD + merge_native(native, SEEN)
    for b in bad:
        print(f"🔴 原生访问记录接不上：{b}", file=sys.stderr)
        rc = rc or 1
    with open(out, "w", encoding="utf-8") as f:
        for r, k in sorted(SEEN.items()):
            if k == "文件" and (R / r).is_dir():
                k = "目录"
            f.write(f"{k}\t{r}\n")
    sys.exit(rc)


if __name__ == "__main__":
    main()
