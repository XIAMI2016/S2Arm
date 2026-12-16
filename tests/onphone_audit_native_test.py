#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：pack/onphone/nx_unpack_lib/audit_open.c pack/onphone/audit_files.py tests/onphone_audit_native_test.py
# 门禁手动：要先用 pack/onphone/build_native.sh 现编 s2a_nx_unpack.dylib（dotnet NativeAOT，十几分钟）作参数
"""原生库读文件的访问记录（只记不拦）自测：python3 tests/onphone_audit_native_test.py <s2a_nx_unpack.dylib>（Mac，几秒）
  库按 bash pack/onphone/build_native.sh <目录> nxunpack macos 出（<目录>/nxu-pub-macos/s2a_nx_unpack.dylib）。
  ① 设 S2A_AUDIT_LIST：构造临时仓库根，调一次会读仓库文件的入口（s2a_nx_unpack_main <仓库根>/keys/prod.keys --inspect <仓库根>/src/x.nsp），
     记录按 audit_files.merge_native 并进审计表，表里有「keys/prod.keys → 文件」「src/x.nsp → 文件」；库自己写的日志（仓库根外）不进表
  ② 负对照：不设 S2A_AUDIT_LIST 跑同一调用，不产生记录文件
  ③ 负对照：记录里有「坏」行 → merge_native 报出原因（不静默少记）
期望手写（两条相对路径按构造的目录写死，不取自被测实现）。每个调用在单独的子进程里（库的构造函数只在加载时读一次环境变量）。"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

H = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(H / "pack" / "onphone"))
import audit_files  # noqa: E402

CALL = r'''
import ctypes, sys
l = ctypes.CDLL(sys.argv[1]); f = l.s2a_nx_unpack_main
f.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p), ctypes.c_char_p, ctypes.c_char_p]
b = [x.encode() for x in sys.argv[3:]]
sys.exit(0 if f(len(b), (ctypes.c_char_p * len(b))(*b), (sys.argv[2] + '.out').encode(), (sys.argv[2] + '.err').encode()) >= 0 else 1)
'''


def main():
    lib = Path(sys.argv[1]).resolve()
    bad = 0

    def ck(name, ok, detail=""):
        nonlocal bad
        print(("通 " if ok else "不通 ") + name + (f"（{detail}）" if detail and not ok else ""))
        bad |= not ok

    with tempfile.TemporaryDirectory() as t:
        t = Path(t).resolve()
        repo, outside = t / "repo", t / "outside"
        (repo / "keys").mkdir(parents=True)
        (repo / "src").mkdir()
        outside.mkdir()
        (repo / "keys" / "prod.keys").write_text("header_key = 00\n")
        (repo / "src" / "x.nsp").write_bytes(b"x")
        args = [str(repo / "keys" / "prod.keys"), "--inspect", str(repo / "src" / "x.nsp")]
        rec = t / "audit.native.tsv"
        env = dict(os.environ, S2A_AUDIT_LIST=str(rec))
        subprocess.run([sys.executable, "-c", CALL, str(lib), str(outside / "call1"), *args], env=env, check=True)
        seen = {}
        why = audit_files.merge_native(rec, seen, root=repo)
        ck("① 记录接上（无「坏」行）", why == [], str(why))
        ck("① keys/prod.keys 记为文件", seen.get("keys/prod.keys") == "文件", str(seen))
        ck("① src/x.nsp 记为文件", seen.get("src/x.nsp") == "文件", str(seen))
        ck("① 仓库根外的日志不进表", all(not k.startswith("..") and "call1" not in k for k in seen), str(seen))

        print("【负对照开始】")
        env2 = {k: v for k, v in os.environ.items() if k != "S2A_AUDIT_LIST"}
        rec2 = t / "audit2.native.tsv"
        subprocess.run([sys.executable, "-c", CALL, str(lib), str(outside / "call2"), *args], env=env2, check=True)
        ck("② 不设 S2A_AUDIT_LIST 不产生记录文件", not rec2.exists() and sorted(p.name for p in t.glob("*.tsv")) == ["audit.native.tsv"],
           str(sorted(p.name for p in t.glob("*.tsv"))))

        rec3 = t / "bad.tsv"
        rec3.write_text("坏\t取不到 opendir\n", encoding="utf-8")
        ck("③ 「坏」行报出原因", audit_files.merge_native(rec3, {}, root=repo) == ["取不到 opendir"])
        ck("③ 记录文件不在报「没出」", len(audit_files.merge_native(t / "none.tsv", {}, root=repo)) == 1)
        print("【负对照结束】")
    print(f"{'✓' if not bad else '✗'} onphone_audit_native：{'全通' if not bad else '有不通'}（库 {lib}）")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
