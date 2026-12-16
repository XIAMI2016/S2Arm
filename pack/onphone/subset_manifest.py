#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""手机出包的仓库子集清单：代码部分从源码静态算全（不再只靠审计「哪款游戏走到了哪条分支」），数据部分仍用审计量出来的记录。

为什么：清单原先只由 pack/onphone/audit_files.py 在审计钩子下跑一两款游戏量出来——只记那几局走到的分支。
  没走到的分支里 py("…") 起的脚本就漏了，装到手机上出包时才炸（FileNotFoundError: …/runtime_only_lib.py）。
  代码路径不该靠哪款游戏走到过：从编排入口出发把「它会跑的每个脚本 + 它们的 import 闭包」算全，与游戏无关。

一条命令再生（可在仓库里跑，不读仓库外的手工文件）：
  python3 pack/onphone/subset_manifest.py                    # → pack/onphone/subset_manifest.tsv（默认输出）
  python3 pack/onphone/subset_manifest.py --out <路径>        # pack/onphone/stage_ios.sh 不给清单时走这条
  python3 pack/onphone/subset_manifest.py --audit <另一份审计 tsv>…   # 再并进新量出来的数据记录
  python3 pack/onphone/subset_manifest.py --check <清单>      # 核这份清单是否含静态闭包全部文件（缺 → 退出 1）

清单口径同 audit_files.py：每行「文件|目录|写\t<相对仓库路径>」。静态闭包只产出「文件」；「目录」「写」照量出来的记录走。

静态闭包怎么算（都是「编排会执行到」的传递闭包，跟游戏无关）：
  ① 入口：pack/onphone/*.py（整目录——新加的编排文件自动纳入，不用改清单）。
  ② 每个文件里 py("…") / run_py(<路径表达式>) / runpy.run_path(…) / importlib.import_module("…") / __import__("…")
     的字面量（路径表达式认 R / HERE / __file__ 的派生与 os.path.join / Path 串联，见 const()）；另外整份 AST 里
     任何以 .py 结尾的字符串字面量只要在仓库里真有这个文件也收（间接传参的写法也漏不掉）。
  ③ 每个文件的 import / from … import … 闭包（含相对导入与各级包 __init__.py），按该文件的模块搜索根解析：
     脚本自己所在目录（inproc.run_py 会把它插到 sys.path 首位）+ 文件里 sys.path.insert 的字面量目录 + 仓库根。
     同一个名字在多个根下都有就都收（宁多勿漏；多的只是 .py，体积可忽略）。
  ④ 与「量出来的记录」取并集：数据文件（.tsv / .json / C# 源码等被当数据读的）、目录、原生库访问记录照旧并入。
     量出来的记录默认读 pack/onphone/subset_measured.tsv（原先仓库外那份 audit_union5.tsv 的仓库内副本），
     可用 --audit 再并新的；--measured none 只要静态闭包（单测负对照用）。
  ⑤ 按款数据表（PER_GAME 几个目录，文件名 / 目录名带程序号或构建号）整目录收：量出来的记录只有量过的那几款，
     别的款的表不在清单里，手机上就当「这款没有表」照出、不出声（0.8.1：缺陷修补表、帧率表、宽屏启用表、按款配置档都没进 App）。

完整性的证明面：代码文件由 ①②③ 的传递闭包保证（构造性：清单里每个文件 import 的仓库内模块都在清单里，
  入口里点名的每个脚本都在清单里）；按款数据表由 ⑤ 整目录保证；其余数据文件不在静态可达范围内，由审计记录保证。
"""
import argparse
import ast
import os
from pathlib import Path
import re
import sys

HERE = Path(__file__).resolve().parent
R = HERE.parent.parent
MEASURED = "pack/onphone/subset_measured.tsv"
PER_GAME = ("graphics/nvn/games", "graphics/widen/tables", "runtime/fix", "runtime/fps")   # 按款数据表目录（⑤）
PER_GAME_NAME = re.compile(r"(?<![0-9A-Za-z])(0[0-9A-Fa-f]{15}|[0-9a-f]{16}|[0-9a-f]{32})(?![0-9A-Za-z])")   # 程序号 / 构建号（16 或 32 位）


def per_game_files(root, d):
    """按款数据表目录 d 下的表（相对仓库路径，排好序）；目录不在 → 空"""
    root = Path(root)
    return sorted(p.relative_to(root).as_posix() for p in (root / d).rglob("*.tsv") if p.is_file())


def per_game_missing(root):
    """随包的仓库里哪几个按款数据表目录一张按款的表都没有 = 打包漏带（≠ 这款没有表）。仓库里每个目录都有表，只剩汇总文件也算缺"""
    return [d for d in PER_GAME if not any(PER_GAME_NAME.search(f) for f in per_game_files(root, d))]


def const(expr, names):
    """把路径表达式求成字符串：字面量 / R、HERE、__file__ / a / "b" / os.path.join(a, "b") / str(x) / Path(x) /
    x.resolve() / x.absolute() / x.parent。求不出 → None（不猜）"""
    if isinstance(expr, ast.Constant):
        return expr.value if isinstance(expr.value, str) else None
    if isinstance(expr, ast.Name):
        return names.get(expr.id)
    if isinstance(expr, ast.BinOp) and isinstance(expr.op, ast.Div):
        a, b = const(expr.left, names), const(expr.right, names)
        return os.path.join(a, b) if a is not None and b is not None else None
    if isinstance(expr, ast.Attribute):
        base = const(expr.value, names)
        if base is None:
            return None
        if expr.attr == "parent":
            return os.path.dirname(base)
        if expr.attr in ("resolve", "absolute", "expanduser"):
            return os.path.normpath(os.path.abspath(base))
        return None
    if isinstance(expr, ast.Call):
        f = expr.func
        name = f.id if isinstance(f, ast.Name) else (f.attr if isinstance(f, ast.Attribute) else "")
        if name in ("str", "fspath", "Path"):
            return const(expr.args[0], names) if expr.args else None
        if name == "join":
            got = [const(a, names) for a in expr.args]
            return os.path.join(*got) if got and all(g is not None for g in got) else None
        if name in ("resolve", "absolute", "expanduser") and isinstance(f, ast.Attribute):
            base = const(f.value, names)
            return os.path.normpath(os.path.abspath(base)) if base is not None else None
        return None
    return None


def rel_inside(p):
    """绝对或相对路径 → 相对仓库根的 posix 路径；不在仓库里 / 不是文件 → None"""
    if not p:
        return None
    ap = os.path.normpath(os.path.abspath(p))
    try:
        rel = os.path.relpath(ap, R)
    except ValueError:
        return None
    if rel == ".." or rel.startswith(".." + os.sep) or os.path.isabs(rel):
        return None
    return Path(rel).as_posix()


def module_files(name, roots):
    """模块名 → 仓库内对应文件（各级包的 __init__.py + 模块 .py，每个搜索根都找；都找不到 → 空）"""
    got = []
    parts = name.split(".") if name else []
    for root in roots:
        for i in range(1, len(parts) + 1):
            init = os.path.join(root, *parts[:i], "__init__.py")
            if os.path.isfile(init):
                got.append(init)
        mod = os.path.join(root, *parts) + ".py"
        if os.path.isfile(mod):
            got.append(mod)
    return got


def file_strings(tree):
    return [n.value for n in ast.walk(tree) if isinstance(n, ast.Constant) and isinstance(n.value, str)]


def scan(absfile, names, found_scripts, extra_roots):
    """扫一个文件：→ (要收的仓库内 .py 绝对路径[], 要收的搜索根绝对路径[], 模块名[])"""
    src = Path(absfile).read_text(encoding="utf-8", errors="replace")
    try:
        tree = ast.parse(src, filename=absfile)
    except SyntaxError:
        return [], [], []   # 其它平台的脚本 / 语法不通用：不 import 它，靠字符串字面量兜（下面照扫）
    vals = file_strings(tree)
    files, roots, mods = [], [], []
    for n in ast.walk(tree):
        if isinstance(n, ast.Import):
            mods.extend(a.name for a in n.names)
        elif isinstance(n, ast.ImportFrom):
            base = n.module or ""
            if n.level:   # 相对导入：按本文件所在包往上退 level-1 层
                d = os.path.dirname(absfile)
                for _ in range(n.level - 1):
                    d = os.path.dirname(d)
                mods.append(os.path.relpath(d, R).replace(os.sep, ".") + ("." + base if base else ""))
            elif base:
                mods.append(base)
            for a in n.names:   # from X import y：y 也可能是子模块
                if base and a.name != "*":
                    mods.append(base + "." + a.name)
        elif isinstance(n, ast.Call):
            f = n.func
            fn = f.id if isinstance(f, ast.Name) else (f.attr if isinstance(f, ast.Attribute) else "")
            if fn in ("py", "run_py", "run_path", "import_module", "__import__") and n.args:
                v = const(n.args[0], names)
                if v:
                    if fn in ("import_module", "__import__"):
                        mods.append(v.lstrip("."))
                    else:
                        for cand in (os.path.join(str(R), v), os.path.join(os.path.dirname(absfile), v)):
                            if os.path.isfile(cand):
                                files.append(cand)
                                break
            elif fn == "insert" and isinstance(f, ast.Attribute) and n.args:
                # sys.path.insert(0, <目录>)
                v = const(n.args[-1], names)
                if v and os.path.isdir(v):
                    roots.append(v)
    # 间接传参的 .py 路径：字面量本身就是仓库内某个 .py
    for v in vals:
        if not v.endswith(".py"):
            continue
        for cand in (os.path.join(str(R), v), os.path.join(os.path.dirname(absfile), v)):
            if os.path.isfile(cand):
                files.append(cand)
    return files, roots, mods


def static_closure(entries):
    """从入口出发的传递闭包：→ 相对仓库路径的集合（.py 文件）"""
    done, seen = [], set()
    queue = [os.path.abspath(e) for e in entries]
    while queue:
        cur = queue.pop()
        key = rel_inside(cur)
        if key is None or key in seen or not os.path.isfile(cur):
            continue
        seen.add(key)
        done.append(cur)
        names = {"HERE": os.path.dirname(cur), "R": str(R), "ROOT": str(R), "__file__": cur}
        files, extra, mods = scan(cur, names, set(), set())
        roots = [os.path.dirname(cur), str(R)] + extra
        for f in files:
            queue.append(f)
        for m in mods:
            for f in module_files(m, roots):
                queue.append(f)
    return {rel_inside(p) for p in done}


def digest_inputs(root):
    """App 内按源码摘要认预编件的两样（dsh_batch.prebuilt / spvc_inproc.prebuilt_id）读的源文件：手机上用子集自己再算一遍摘要，
    子集缺一个就判不过。同一个函数取文件集（dsh_batch.src_files / spvc_inproc.src_files），不靠量出来的记录追新加的源文件
    （12-09：main 新加 Ryujinx.Graphics.Shader 一个 .cs，清单没收，暂存核摘要报「子集不全」、出不了壳）。仓库里没有这两个文件（单测临时仓库）→ 空"""
    if not (Path(root) / "translator" / "dsh_batch.py").is_file():
        return set()
    import subprocess
    code = ("import os, sys; sys.path.insert(0, os.path.join(sys.argv[1], 'translator')); import dsh_batch, spvc_inproc\n"
            "for f in sorted(set(dsh_batch.src_files(os.path.join(dsh_batch.DSH, 'batch', 'dsh_batch.csproj'))) | set(spvc_inproc.src_files())): print(f)")
    r = subprocess.run([sys.executable, "-I", "-B", "-c", code, str(root)], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"【红】取预编件源码摘要的文件集失败：{r.stderr.strip()[-300:]}")
    return {k for k in (rel_inside(os.path.abspath(f)) for f in r.stdout.split("\n") if f) if k}


def read_tsv(path):
    out = {}
    p = Path(path)
    if not p.is_file():
        return out
    for line in p.read_text(encoding="utf-8", errors="replace").splitlines():
        kind, _, rel = line.partition("\t")
        if kind in ("文件", "目录", "写") and rel:
            out[rel] = kind
    return out


def build(entries, measured_paths, with_static=True):
    got = {}
    for p in measured_paths:
        for rel, kind in read_tsv(p).items():
            if got.get(rel) != "写":
                got[rel] = kind
    if with_static:
        for rel in static_closure(entries) | digest_inputs(R):
            if got.get(rel) != "写":
                got[rel] = "文件"
    for d in PER_GAME:
        for rel in per_game_files(R, d):
            if got.get(rel) != "写":
                got[rel] = "文件"
    for rel, kind in list(got.items()):
        if kind == "文件" and (R / rel).is_dir():
            got[rel] = "目录"
    return got


def entries(root):
    """入口：pack/onphone/*.py（新加的编排文件自动纳入）"""
    d = Path(root) / "pack" / "onphone"
    return sorted(str(p) for p in d.glob("*.py"))


def main():
    global R
    ap = argparse.ArgumentParser(description="手机出包仓库子集清单（静态闭包 + 量出来的记录）")
    ap.add_argument("--out", default=str(HERE / "subset_manifest.tsv"), help="输出清单（默认 pack/onphone/subset_manifest.tsv）")
    ap.add_argument("--audit", action="append", default=[], help="再并进来的审计 tsv（可重复）")
    ap.add_argument("--measured", default=None, help="量出来的记录（默认 pack/onphone/subset_measured.tsv；none = 不并）")
    ap.add_argument("--no-static", action="store_true", help="负对照：不算静态闭包，只并量出来的记录")
    ap.add_argument("--check", metavar="清单", help="核这份清单包含静态闭包全部文件；缺 → 退出 1")
    ap.add_argument("--root", default=str(R), help="仓库根（单测指向临时仓库）")
    a = ap.parse_args()
    R = Path(os.path.abspath(a.root))   # 不 resolve 符号链接：rel_inside 用 abspath 比，两边同一口径（/tmp → /private/tmp 会让整份闭包算空）
    meas = [] if a.measured == "none" else [a.measured or str(R / MEASURED), *a.audit]
    got = build(entries(a.root), meas, with_static=not a.no_static)
    if a.check:
        have = read_tsv(a.check)
        missing = sorted(set(static_closure(entries(a.root))) - set(have))
        for m in missing:
            print(f"清单缺 {m}", file=sys.stderr)
        print(f"{'✓' if not missing else '✗'} 清单含静态闭包全部 {len(static_closure(entries(a.root)))} 个文件 → 缺 {len(missing)}")
        return 1 if missing else 0
    lines = [f"{k}\t{r}" for r, k in sorted(got.items())]
    Path(a.out).write_text("\n".join(lines) + "\n", encoding="utf-8")
    n = sum(1 for k in got.values() if k == "文件")
    print(f"🟢 清单 {a.out}：{len(got)} 行（文件 {n}、目录 {len(got) - n}）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
