#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：pack/onphone/driver.py tests/onphone_resume_imports_test.py
"""手机出包续跑时各段自带导入路径：python3 tests/onphone_resume_imports_test.py（几秒，不要原生库）
  续跑从「第一个没完成的段」起，前面的段不在本进程里跑（12-11 实机：段 7 中途被杀、点继续，段 9 打包报 No module named 'rewriter'——
  rewriter.py 在 pack/，原先只有段 4 rewrite() 把 pack/ 加进 sys.path）。
  ① 整类：driver.py 每个顶层函数 import 的仓库内模块，只靠模块级路径（仓库根、pack/onphone、tools）加它自己往 sys.path 加的目录就找得到
  ② 实例：新进程里只 import driver、不跑段 4，直接调 program()（参数给坏的），失败原因不是 ModuleNotFoundError
期望手写：模块级路径照 driver.py 开头三行写死；② 只判错误类型。反证：改前 ① 报 program 找不到 rewriter、② 是 ModuleNotFoundError。"""
import ast
import os
from pathlib import Path
import subprocess
import sys
import tempfile

H = Path(__file__).resolve().parent.parent
bad = 0


def ck(name, ok, detail=""):
    global bad
    print(("通 " if ok else "不通 ") + name + (f"（{detail}）" if detail and not ok else ""))
    bad |= not ok


# ① 整类
src = (H / "pack/onphone/driver.py").read_text(encoding="utf-8")
tree = ast.parse(src)
BASE = {"", "pack/onphone", "tools"}   # driver.py 开头：sys.path 加仓库根、本目录，另 append tools


def path_of(node):
    s = ast.unparse(node)
    for q in ('"', "'"):
        k = f"R / {q}"
        if k in s:
            return s.split(k, 1)[1].split(q, 1)[0]
    return "" if s.strip() == "str(R)" else None


miss = []
for fn in (n for n in tree.body if isinstance(n, ast.FunctionDef)):
    own, mods = set(), set()
    for n in ast.walk(fn):
        if isinstance(n, ast.Call) and ast.unparse(n.func) in ("sys.path.insert", "sys.path.append") and n.args:
            p = path_of(n.args[-1])
            if p is not None:
                own.add(p)
        if isinstance(n, ast.Import):
            mods |= {a.name.split(".")[0] for a in n.names}
        if isinstance(n, ast.ImportFrom) and n.module and n.level == 0:
            mods.add(n.module.split(".")[0])
    for m in sorted(mods):
        found = lambda b: (H / b / f"{m}.py").is_file() or (H / b / m).is_dir()   # 模块文件或包目录
        repo = [str(p.parent.relative_to(H)) for p in H.glob(f"**/{m}.py") if ".git" not in p.parts and "build" not in p.parts]
        if repo and not any(found(b) for b in BASE | own):   # 仓库里有这个模块（标准库、第三方包不在仓库里，不管），可用路径下却找不到
            miss.append(f"{fn.name} → {m}（在 {sorted(repo)[0] if sorted(repo)[0] != '.' else '仓库根'}）")
ck("① 每段函数 import 的仓库内模块靠模块级路径 + 自己加的路径都找得到（不依赖别的段先在同一进程跑过）", not miss, "；".join(miss))

# ② 实例：只 import driver，不跑段 4，直接调 program()
code = ("import sys; sys.path.insert(0, sys.argv[1]); import driver\n"
        "from pathlib import Path\n"
        "try:\n"
        "    driver.program('0100000000000000', Path(sys.argv[2]) / 'nokit', Path(sys.argv[2]) / 'noshell', Path(sys.argv[2]) / 'out' / 'prog', None)\n"
        "except BaseException as e:\n"
        "    print('EXC', type(e).__name__, str(e)[:160])\n"
        "else:\n"
        "    print('EXC none')\n")
with tempfile.TemporaryDirectory() as d:
    r = subprocess.run([sys.executable, "-c", code, str(H / "pack/onphone"), d], capture_output=True, text=True, cwd=d)
    line = next((l for l in r.stdout.splitlines() if l.startswith("EXC")), "EXC ?（" + (r.stderr.strip()[-200:] or "无输出") + "）")
    ck("② 不跑段 4 直接调 program()：不是 ModuleNotFoundError", "ModuleNotFoundError" not in line, line)
print(f"{'✓' if not bad else '✗'} onphone_resume_imports：{'全通' if not bad else '有不通'}")
sys.exit(1 if bad else 0)
