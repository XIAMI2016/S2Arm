#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：pack/onphone/audit_files.py tests/onphone_audit_dirfd_test.py
"""审计钩子按目录句柄打开的记法：python3 tests/onphone_audit_dirfd_test.py（几秒，不要原生库）
  ① audit_files.install() 下：os.open(名, dir_fd=句柄) 与 shutil.rmtree 逐层开的名字记成「句柄目录/名」相对根的路径，不出现裸名字
  ② 负对照：只装钩子、不包装 os.open → 复现裸名字（说明 ① 测得出这个错）
期望手写（相对路径按构造的目录写死）。每种装法在单独子进程里（审计钩子装上卸不掉）。"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

H = Path(__file__).resolve().parent.parent
CALL = r'''
import json, os, shutil, sys
sys.path.insert(0, sys.argv[1]); import audit_files as a
root = sys.argv[2]; a.rel.__defaults__ = (a.Path(root),)
if sys.argv[3] == "wrap": a.install()
else: sys.addaudithook(a.hook)
fd = os.open(root + "/w", os.O_RDONLY | os.O_DIRECTORY)
os.close(os.open("a.txt", os.O_RDONLY, dir_fd=fd)); os.close(fd)
shutil.rmtree(root + "/w/pkg")
print(json.dumps({"seen": a.SEEN, "bad": a.BAD}))
'''
bad = 0


def ck(name, ok, detail=""):
    global bad
    print(("通 " if ok else "不通 ") + name + (f"（{detail}）" if detail and not ok else ""))
    bad |= not ok


def run(mode, t):
    (t / "w" / "pkg" / "sub").mkdir(parents=True, exist_ok=True)
    (t / "w" / "pkg" / "sub" / "f").write_text("x")
    (t / "w" / "a.txt").write_text("x")
    r = subprocess.run([sys.executable, "-c", CALL, str(H / "pack" / "onphone"), str(t), mode], cwd=str(t), capture_output=True, text=True)
    return json.loads(r.stdout) if r.returncode == 0 else {"err": r.stderr[-300:]}


with tempfile.TemporaryDirectory() as d:
    t = Path(d).resolve()
    o = run("wrap", t)
    s = o.get("seen", {})
    ck("① 跑得成", "err" not in o, str(o.get("err")))
    ck("① dir_fd 打开记成 w/a.txt", s.get("w/a.txt") == "文件", str(s))
    ck("① rmtree 逐层开记成 w/pkg/sub", "w/pkg/sub" in s, str(s))
    ck("① 不出现裸名字 a.txt / sub", "a.txt" not in s and "sub" not in s, str(s))
    ck("① 句柄路径全取得到（BAD 空）", o.get("bad") == [], str(o.get("bad")))
    print("【负对照开始】")
    n = run("hook", t).get("seen", {})
    ck("② 负对照：不包装 os.open 时出现裸名字 a.txt", n.get("a.txt") == "文件", str(n))
    print("【负对照结束】")
print(f"{'✓' if not bad else '✗'} onphone_audit_dirfd：{'全通' if not bad else '有不通'}")
sys.exit(1 if bad else 0)
