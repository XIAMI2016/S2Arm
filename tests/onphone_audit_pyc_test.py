#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：pack/onphone/audit_files.py tests/onphone_audit_pyc_test.py
"""审计钩子对字节码缓存导入的记法：python3 tests/onphone_audit_pyc_test.py（几秒，不要原生库）
  ① 缓存有效时导入（只开 __pycache__/m.cpython-*.pyc、不开 m.py）：清单里照样有源码 pkg/m.py「文件」
  ② 负对照：不换回源码（pyc_source 置空）跑同一导入 → 只有 .pyc、没有 pkg/m.py（说明 ① 测得出这个错）
  ③ 源码不在的孤立缓存：不凭空记出 .py
期望手写（相对路径按构造的目录写死）。每种装法在单独子进程里（审计钩子装上卸不掉）。"""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

H = Path(__file__).resolve().parent.parent
CALL = r'''
import json, sys
sys.path.insert(0, sys.argv[1]); import audit_files as a
root = a.Path(sys.argv[2]); a.rel.__defaults__ = (root,); a.pyc_source.__defaults__ = (root,)
if sys.argv[3] == "nomap": a.pyc_source = lambda r, root=None: None
a.install()
sys.path.insert(0, str(root / "pkg")); import m
print(json.dumps({"seen": a.SEEN}))
'''
bad = 0


def ck(name, ok, detail=""):
    global bad
    print(("通 " if ok else "不通 ") + name + (f"（{detail}）" if detail and not ok else ""))
    bad |= not ok


def run(mode, t):
    r = subprocess.run([sys.executable, "-I", "-c", CALL, str(H / "pack" / "onphone"), str(t), mode], cwd=str(t), capture_output=True, text=True)
    return json.loads(r.stdout) if r.returncode == 0 else {"err": r.stderr[-300:]}


with tempfile.TemporaryDirectory() as d:
    t = Path(d).resolve()
    (t / "pkg").mkdir()
    (t / "pkg" / "m.py").write_text("X = 1\n")
    subprocess.run([sys.executable, "-I", "-c", f"import sys; sys.dont_write_bytecode = False; sys.path.insert(0, {str(t / 'pkg')!r}); import m"], check=True)   # 先写好缓存（自己打开写字节码：Xcode 自带的 python3 缺省不写，-I 也关不掉，12-11 Mac 实机上「前提」因此不通）
    pyc = sorted(p.relative_to(t).as_posix() for p in (t / "pkg" / "__pycache__").glob("m.*.pyc"))
    ck("前提：缓存已写好", len(pyc) == 1, str(pyc))
    o = run("map", t)
    s = o.get("seen", {})
    ck("① 跑得成", "err" not in o, str(o.get("err")))
    ck("① 缓存导入记出了缓存本身", pyc and s.get(pyc[0]) == "文件", str(s))
    ck("① 缓存导入换回源码 pkg/m.py「文件」", s.get("pkg/m.py") == "文件", str(s))
    print("【负对照开始】")
    n = run("nomap", t).get("seen", {})
    ck("② 负对照：不换回源码时只有 .pyc、没有 pkg/m.py", pyc and n.get(pyc[0]) == "文件" and "pkg/m.py" not in n, str(n))
    print("【负对照结束】")
    (t / "pkg" / "m.py").unlink()
    sys.path.insert(0, str(H / "pack" / "onphone"))
    import audit_files  # noqa: E402
    ck("③ 源码不在的孤立缓存不记出 .py", pyc and audit_files.pyc_source(pyc[0], t) is None, str(pyc))
print(f"{'✓' if not bad else '✗'} onphone_audit_pyc：{'全通' if not bad else '有不通'}")
sys.exit(1 if bad else 0)
