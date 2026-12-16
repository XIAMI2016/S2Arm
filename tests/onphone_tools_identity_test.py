#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""手机（App 内出包）的工具身份口径单测：python3 tests/onphone_tools_identity_test.py

两条判据（维护者 12-08 裁定：手机沿用 S2A_PREBUILT_TOOLS 那套，不另立第二套）：
  ① 不设手机模式（S2A_ONPHONE_INPROC）时，tools_now() 的结果与旧实现（git HEAD 那份）逐项相同——Mac / Windows / 鸿蒙行为不动；
  ② 手机模式下任一身份取不到都照现有逻辑报红并点名（dll / .source_sha / spvc 发布版本 / Metal 编译器身份），不留空放行；
     取齐时只有 Metal 两行与锁不同（由 own_compilers 照现有正则打 note 放行，放行范围不改）。
另核预编件记录判据：prebuilt() 在手机模式下按 .src_digest 同一判据认进程内库，prebuilt_xfp() 读同一目录的 .xfp。
另核直连翻译库：手机出库 --dsx 取 <S2A_PREBUILT_TOOLS>/dsx/libdsx.dylib（shader_build.phone_dsx），缺了点名报红，带负对照（加判据前的实现不点名）。
期望手写，不取自被测实现：锁值直接从 dmsh_chain.lock 读，旧实现从 git HEAD 取。
"""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

R = Path(__file__).resolve().parent.parent
def _need_git_worktree(root, why):   # 不在 git 工作树里（例如 git archive 导出的树）：具名报红退出，不静默失败一串（12-11）
    g = subprocess.run(["git", "-C", str(root), "rev-parse", "--is-inside-work-tree"], capture_output=True, text=True)
    if g.returncode != 0 or g.stdout.strip() != "true":
        print(f"【红】{Path(__file__).name}：{root} 不是 git 工作树（{(g.stderr.strip() or g.stdout.strip())[-160:]}）——本单测{why}；用 git worktree / clone 跑，别用 git archive 导出的树")
        sys.exit(1)


_need_git_worktree(R, "要从 git HEAD 取旧实现（translator/dmsh_chain.py、pack/onphone/shader_build.py）作逐项对照与负对照")
sys.path.insert(0, str(R / "translator"))

bad = 0


def ck(name, cond, detail=""):
    global bad
    print(("通 " if cond else "不通 ") + name + (("：" + detail) if detail and not cond else ""))
    if not cond:
        bad = 1


def clean_env(**kw):
    e = {k: v for k, v in os.environ.items() if not k.startswith(("S2A_", "XLATE", "DM_"))}
    e.update(kw)
    return e


def run(py, code, env):
    r = subprocess.run([sys.executable, "-c", code], capture_output=True, text=True, cwd=str(R), env=env)
    return r.returncode, r.stdout.strip(), r.stderr.strip()


# ---- ① 不设手机模式：与旧实现逐项相同 ----
import dmsh_chain  # noqa: E402

env = clean_env()
rc_new, out_new, err_new = run(None, "import sys;sys.path.insert(0,'translator');import dmsh_chain,json;print(json.dumps(dmsh_chain.tools_now()))", env)
old = R / "translator" / ".dmsh_chain_head.py"
try:
    head = subprocess.run(["git", "show", "HEAD:translator/dmsh_chain.py"], cwd=str(R), capture_output=True, text=True)
    ck("git HEAD 里取得到旧实现", head.returncode == 0, head.stderr.strip()[-200:])
    old.write_text(head.stdout, encoding="utf-8")
    rc_old, out_old, err_old = run(None, "import sys;sys.path.insert(0,'translator');import importlib.util as u;"
                                       "s=u.spec_from_file_location('old_chain','translator/.dmsh_chain_head.py');m=u.module_from_spec(s);s.loader.exec_module(m);"
                                       "import json;print(json.dumps(m.tools_now()))", env)
finally:
    try:
        old.unlink()
    except OSError:
        pass
ck("旧实现跑得成（Mac 模式）", rc_old == 0, err_old[-300:])
ck("新实现跑得成（Mac 模式）", rc_new == 0, err_new[-300:])
same = rc_old == rc_new == 0 and json.loads(out_old) == json.loads(out_new)
ck("不设手机模式：新实现 tools_now 与旧实现逐项相同", same,
   f"新 {out_new[:200]} / 旧 {out_old[:200]}")

# ---- ② 手机模式：缺失点名 / 取齐时只有 Metal 两行不符 ----
lock = dict(l.rstrip("\n").split("\t", 1) for l in open(R / "translator/dmsh_chain.lock") if "\t" in l and not l.startswith("#"))
T = Path(tempfile.mkdtemp(prefix="onphone_ident_"))
try:
    code = ("import sys;sys.path.insert(0,'translator');import dmsh_chain,json;print(json.dumps(dmsh_chain.tools_now()))")
    # 缺 Metal 身份（dsh 库没加载 / 没接上）
    e = clean_env(S2A_ONPHONE_INPROC="1", S2A_PREBUILT_TOOLS=str(T / "none"))
    rc, out, err = run(None, code, e)
    t = json.loads(out) if rc == 0 else {}
    ck("手机模式：缺 Metal 身份时两行都以 missing 开头（check_tools 点名）",
       rc == 0 and all(t.get(k, "").startswith("missing") for k in ("metal_macosx", "metal_iphoneos")), f"{out[:200]} {err[-200:]}")
    # 缺 spvc 发布版本记录
    shim = R / "translator" / "spvc_cli" / "gitversion.h"
    bak = shim.with_suffix(".h.identtest")
    shutil.move(str(shim), str(bak))
    try:
        rc, out, err = run(None, code, e)
        t = json.loads(out) if rc == 0 else {}
        ck("手机模式：缺 spvc 版本记录时 spirv-cross 以 missing 开头",
           rc == 0 and t.get("spirv-cross", "").startswith("missing"), f"{out[:200]} {err[-200:]}")
    finally:
        shutil.move(str(bak), str(shim))
    # 缺 .source_sha（随件里没有）
    sd = R / "translator" / "dmsh_xlate_bin" / ".source_sha"
    bak2 = sd.with_suffix(".identtest")
    shutil.move(str(sd), str(bak2))
    try:
        rc, out, err = run(None, code, e)
        t = json.loads(out) if rc == 0 else {}
        ck("手机模式：缺 .source_sha 时 xlate_source 以 missing 开头",
           rc == 0 and t.get("xlate_source", "").startswith("missing"), f"{out[:200]} {err[-200:]}")
    finally:
        shutil.move(str(bak2), str(sd))
    # 缺翻译器 dll
    dll = R / "translator" / "dmsh_xlate_bin" / "dmsh_xlate.dll"
    bak3 = dll.with_suffix(".dll.identtest")
    shutil.move(str(dll), str(bak3))
    try:
        rc, out, err = run(None, code, e)
        t = json.loads(out) if rc == 0 else {}
        ck("手机模式：缺 dmsh_xlate.dll 时该项记 missing（不抛异常栈）",
           rc == 0 and t.get("dmsh_xlate.dll") == "missing", f"{out[:200]} {err[-200:]}")
    finally:
        shutil.move(str(bak3), str(dll))
    # 取齐：只有 Metal 两行与锁不同，且 own_compilers 把它们放行
    e2 = clean_env(S2A_ONPHONE_INPROC="1", S2A_PREBUILT_TOOLS=str(T / "none"), S2A_METAL_IDENT="dshb-d 2 / ios-arm64")
    code2 = ("import sys;sys.path.insert(0,'translator');import dmsh_chain,json;"
             "print(json.dumps({'t':dmsh_chain.tools_now(),'own':dmsh_chain.own_compilers(dmsh_chain.check_tools())[0],"
             "'bad':dmsh_chain.own_compilers(dmsh_chain.check_tools())[1]}))")
    rc, out, err = run(None, code2, e2)
    o = json.loads(out) if rc == 0 else {}
    diff = sorted(k for k, v in (o.get("t") or {}).items() if lock.get(k) != v)
    ck("手机模式取齐：不符的只有 metal_macosx / metal_iphoneos", diff == ["metal_iphoneos", "metal_macosx"], str(diff))
    ck("手机模式取齐：Metal 两行进 own（note 放行），照停项为空",
       len(o.get("own") or []) == 2 and not o.get("bad"), f"own={o.get('own')} bad={o.get('bad')}")
    ck("手机模式取齐：spirv-cross 与锁相同（1.4.363.0）", (o.get("t") or {}).get("spirv-cross") == lock.get("spirv-cross"),
       str((o.get("t") or {}).get("spirv-cross")))

    # ---- 预编件记录：.src_digest 判据 + .xfp ----
    import dsh_batch
    dg = dsh_batch.src_digest(os.path.join(dsh_batch.DSH, "batch", "dsh_batch.csproj"))
    P = T / "prep" / "dsh_batch"
    P.mkdir(parents=True)
    xfp = "0123456789abcdef"
    (P / ".src_digest").write_text(dg + "\n")
    (P / ".xfp").write_text(xfp + "\n")
    e3 = clean_env(S2A_ONPHONE_INPROC="1", S2A_PREBUILT_TOOLS=str(T / "prep"))
    code3 = ("import sys;sys.path.insert(0,'translator');import dsh_batch,json;"
             "dg=dsh_batch.src_digest(__import__('os').path.join(dsh_batch.DSH,'batch','dsh_batch.csproj'));"
             "print(json.dumps([dsh_batch.prebuilt(dg),dsh_batch.prebuilt('0'*64),dsh_batch.prebuilt_xfp()]))")
    rc, out, err = run(None, code3, e3)
    a = json.loads(out) if rc == 0 else []
    ck("手机模式：摘要相同 → prebuilt 认进程内库", a and a[0] == "in-process", f"{out[:200]} {err[-200:]}")
    ck("手机模式：摘要不同 → prebuilt 不认（不绕过摘要判据）", a and a[1] is None, str(a))
    ck("手机模式：prebuilt_xfp 读同一目录的 .xfp", a and a[2] == xfp, str(a))
    (P / ".xfp").unlink()
    rc, out, err = run(None, code3, e3)
    a = json.loads(out) if rc == 0 else []
    ck("手机模式：缺 .xfp → prebuilt_xfp 给 None（上层点名报红）", a and a[2] is None, str(a))

    # ---- 直连翻译库 libdsx（出库 --dsx）：手机取 <S2A_PREBUILT_TOOLS>/dsx/libdsx.dylib，缺了点名报红 ----
    #   A/B 只差一个变量（这份文件在 / 不在）；身份由出库程序按 --dsx 那份算（Store.cs ToolLib.Fp），这里只核 --dsx 指到哪
    code4 = ("import sys,os,json;sys.path.insert(0,'pack/onphone');import shader_build as s;w=s.phone_dsx();"
             "print(json.dumps([w,os.environ.get('DSX_LIB')]))")
    DX = T / "prep" / "dsx"
    DX.mkdir(parents=True)
    (DX / "libdsx.dylib").write_bytes(b"\xcf\xfa\xed\xfe")
    rc, out, err = run(None, code4, e3)
    a = json.loads(out) if rc == 0 else []
    ck("手机模式：prebuilt/dsx/libdsx.dylib 在 → DSX_LIB 指它（direct_lib.py 的 --dsx 取它）",
       a and a[0] is None and a[1] == str(DX / "libdsx.dylib"), f"{out[:200]} {err[-200:]}")
    (DX / "libdsx.dylib").unlink()
    rc, out, err = run(None, code4, e3)
    a = json.loads(out) if rc == 0 else []
    ck("手机模式：缺 prebuilt/dsx/libdsx.dylib → 点名报红（说出缺的路径），DSX_LIB 不退回仓库 build/dsx",
       a and isinstance(a[0], str) and str(DX / "libdsx.dylib") in a[0] and "libdsx" in a[0] and a[1] is None, f"{out[:300]} {err[-200:]}")
    (DX / "libdsx.dylib").mkdir()
    rc, out, err = run(None, code4, e3)
    a = json.loads(out) if rc == 0 else []
    ck("手机模式：同名的是目录不是文件 → 照样点名报红", a and isinstance(a[0], str) and a[1] is None, f"{out[:200]} {err[-200:]}")
    rc, out, err = run(None, code4, dict(e3, DSX_LIB="/given/libdsx.dylib"))
    a = json.loads(out) if rc == 0 else []
    ck("调用方给了 DSX_LIB → 原样用（同 pack/stage_direct.sh）", a and a[0] is None and a[1] == "/given/libdsx.dylib", str(a))
    # 负对照：加这项判据之前的 shader_build.py（引入 phone_dsx 那次提交的父提交；未提交时取 HEAD）不设 DSX_LIB，
    #   缺库时出库 --dsx 落到 direct_lib.py 的缺省 <仓库>/build/dsx/libdsx.dylib（开发机上是 Mac 库、App 里不存在），不点名——本项判据抓得到这个缺陷
    intro = subprocess.run(["git", "log", "--format=%H", "-S", "def phone_dsx", "--", "pack/onphone/shader_build.py"],
                           cwd=str(R), capture_output=True, text=True).stdout.split()
    base = (intro[-1] + "^") if intro else "HEAD"
    old_sb = subprocess.run(["git", "show", f"{base}:pack/onphone/shader_build.py"], cwd=str(R), capture_output=True, text=True)
    dl = (R / "graphics/tools/direct/direct_lib.py").read_text(encoding="utf-8")
    # 引入 phone_dsx 的那一笔同时新建了 shader_build.py（整线压成一笔入车时）：父提交里没有这个文件 = 旧实现根本没有手机出库这一步，同样不认 prebuilt/dsx
    absent = old_sb.returncode != 0 and subprocess.run(["git", "cat-file", "-e", f"{base}:pack/onphone/shader_build.py"], cwd=str(R)).returncode != 0 \
        and subprocess.run(["git", "cat-file", "-e", base], cwd=str(R)).returncode == 0
    print("【负对照开始】")
    ck("负对照：旧 shader_build.py 不认 prebuilt/dsx（没有 phone_dsx、不碰 DSX_LIB，或旧树里没有这个文件），--dsx 落到 direct_lib.py 缺省的仓库 build/dsx",
       (absent or (old_sb.returncode == 0 and "def phone_dsx" not in old_sb.stdout and "DSX_LIB" not in old_sb.stdout))
       and "os.environ.get('DSX_LIB') or R + '/build/dsx/libdsx.dylib'" in dl, f"{base} {old_sb.stderr.strip()[-200:]}")
    print("【负对照结束】")
finally:
    shutil.rmtree(T, ignore_errors=True)

print("红" if bad else "绿")
sys.exit(bad)
