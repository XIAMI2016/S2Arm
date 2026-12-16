#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：pack/onphone/subset_manifest.py tests/onphone_subset_manifest_test.py runtime/fix/ runtime/fps/ graphics/widen/tables/ graphics/nvn/games/
"""子集清单的静态闭包：python3 tests/onphone_subset_manifest_test.py（几秒，不跑游戏、不要原生库）
  ① 临时仓库：driver 风格 py("x/y.py")，x/y.py 里再 import x.z → 清单含 x/y.py 与 x/z.py（脚本 + 一层 import 闭包）
  ② 负对照：同一次生成加 --no-static（不算闭包、只并量出来的记录）→ 两个都不在（说明 ① 测得出漏脚本）
  ③ 真仓：driver.py 里每个 py("…") 字面量都在清单里；graphics/tools/direct/runtime_only_lib.py 点名必须在
  ④ 真仓：清单一条命令再生（与 pack/onphone/subset_manifest.tsv 逐字节相同），且闭包里每个 .py 在仓库内的 import 都在清单里
  ⑥ 仓库里每张按款数据表（路径带程序号 / 构建号）都在清单里；随包漏带一类认得出
期望手写（临时仓库按构造写死；真仓按 driver.py 里读出的字面量算）。"""
import ast
from pathlib import Path
import subprocess
import os
import re
import sys
import tempfile

H = Path(__file__).resolve().parent.parent
TOOL = H / "pack" / "onphone" / "subset_manifest.py"
MANIFEST = H / "pack" / "onphone" / "subset_manifest.tsv"
bad = 0


def ck(name, ok, detail=""):
    global bad
    print(("通 " if ok else "不通 ") + name + (f"（{detail}）" if detail and not ok else ""))
    bad |= not ok


def gen(root, out, *extra):
    return subprocess.run([sys.executable, "-I", str(TOOL), "--root", str(root), "--out", str(out), *extra],
                          capture_output=True, text=True)


def rows_kind(p):
    return [tuple(l.split("\t", 1)[::-1]) for l in Path(p).read_text(encoding="utf-8").splitlines() if "\t" in l and not l.startswith("#")]


def rows(p):
    t = Path(p).read_text(encoding="utf-8")
    return {line.split("\t", 1)[1] for line in t.splitlines() if line}


with tempfile.TemporaryDirectory() as d:
    t = Path(d)
    (t / "pack" / "onphone").mkdir(parents=True)
    (t / "pack" / "onphone" / "driver.py").write_text(
        'def py(script, *a):\n    return script\n\n\npy("x/y.py")\n', encoding="utf-8")
    (t / "x").mkdir()
    (t / "x" / "y.py").write_text("import x.z\n", encoding="utf-8")
    (t / "x" / "z.py").write_text("V = 1\n", encoding="utf-8")
    r = gen(t, t / "out.tsv", "--measured", "none")
    o = rows(t / "out.tsv") if (t / "out.tsv").is_file() else set()
    ck("① 生成退出 0", r.returncode == 0, (r.stderr or r.stdout)[-300:])
    ck("① py(\"x/y.py\") 起的脚本在清单里", "x/y.py" in o, str(sorted(o)))
    ck("① 它的 import 闭包 x/z.py 在清单里", "x/z.py" in o, str(sorted(o)))
    print("【负对照开始】")
    gen(t, t / "neg.tsv", "--measured", "none", "--no-static")
    n = rows(t / "neg.tsv") if (t / "neg.tsv").is_file() else set()
    ck("② 负对照：不算静态闭包时两个都不在", "x/y.py" not in n and "x/z.py" not in n, str(sorted(n)))
    print("【负对照结束】")

have = rows(MANIFEST)
lits = []
tree = ast.parse((H / "pack" / "onphone" / "driver.py").read_text(encoding="utf-8"))
for node in ast.walk(tree):
    if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id == "py" and node.args:
        a = node.args[0]
        a = a.value if isinstance(a, ast.Constant) else (a.left.value if isinstance(a, ast.BinOp) else None)
        if isinstance(a, str):
            lits.append(a.strip('"'))
ck("③ driver.py 里读到了 py() 字面量", len(lits) > 10, str(len(lits)))
miss = [x for x in lits if x not in have]
ck(f"③ driver.py 的 {len(lits)} 个 py(\"…\") 字面量都在清单里", not miss, str(miss))
ck("③ runtime_only_lib.py 在清单里", "graphics/tools/direct/runtime_only_lib.py" in have)

with tempfile.TemporaryDirectory() as d:
    regen = Path(d) / "regen.tsv"
    r = gen(H, regen)
    ck("④ 一条命令再生退出 0", r.returncode == 0, (r.stderr or r.stdout)[-300:])
    ck("④ 再生的清单与提交的逐字节相同（不漂）", regen.is_file() and regen.read_bytes() == MANIFEST.read_bytes())
leak = []
for rel in sorted(x for x in have if x.endswith(".py")):
    src = H / rel
    if not src.is_file():
        leak.append(f"{rel} 不在仓库里")
        continue
    try:
        tree = ast.parse(src.read_text(encoding="utf-8", errors="replace"))
    except SyntaxError:
        continue
    for node in ast.walk(tree):
        if isinstance(node, ast.ImportFrom) and not node.level and node.module:
            m = node.module.replace(".", "/")
            for cand in (f"{m}.py", f"{m}/__init__.py"):
                if (H / cand).is_file() and cand not in have:
                    leak.append(f"{rel} → {cand}")
        elif isinstance(node, ast.Import):
            for a in node.names:
                m = a.name.replace(".", "/")
                for cand in (f"{m}.py", f"{m}/__init__.py"):
                    if (H / cand).is_file() and cand not in have:
                        leak.append(f"{rel} → {cand}")
ck("④ 清单里每个 .py 的仓库内 import 都在清单里", not leak, str(leak[:6]))
# ⑥ 按款数据表：仓库里电脑出包会读的每张按款表，手机包里逐文件都在。分母扫仓库实际文件得出，不用清单工具的目录表（PER_GAME），也不手写款：
#   路径里带程序号 / 构建号的 .tsv 都算按款表；docs/（给人看的名单，出包只拿它打提示）、android/（安卓工程）、测试目录不算。新加一类按款目录没进清单 → 这里红
#   （0.8.1：缺陷修补表、帧率表、宽屏启用表、按款配置档都没进 App，有表的款在手机上照「没有表」出包，不出声）
tracked = subprocess.run(["git", "-C", str(H), "-c", "core.quotepath=off", "ls-files", "-z", "--", "*.tsv"], capture_output=True, text=True)
pg = [f for f in tracked.stdout.split("\0") if re.search(r"(?<![0-9A-Za-z])(0[0-9A-Fa-f]{15}|[0-9a-f]{16}|[0-9a-f]{32})(?![0-9A-Za-z])", f)
      and not f.startswith(("docs/", "android/")) and not any(p in ("tests", "test") or p.endswith(".Tests") for p in f.split("/"))]
kinds = sorted({"/".join(f.split("/")[:3 if f.startswith("graphics/") else 2]) for f in pg})
files6 = {r for r, k in rows_kind(MANIFEST) if k == "文件"}
miss6 = [f for f in pg if f not in files6]
print(f"  按款表 {len(pg)} 张，分布 {kinds}")
ck("⑥ 仓库里找得到按款表（分母不为 0）", len(pg) > 50 and len(kinds) >= 4, f"{len(pg)} {kinds}")
ck(f"⑥ {len(pg)} 张按款表都在手机清单里", not miss6, f"缺 {len(miss6)}：{miss6[:4]}")
sys.path.insert(0, str(TOOL.parent))
import subset_manifest  # noqa: E402
with tempfile.TemporaryDirectory() as d:   # 随包缺目录要认得出（取表时只看到「文件不在」，同「这款没有表」）：0.8.1 的样子 = 宽屏只剩汇总、修补表整个不在
    t = Path(d)
    for f in ("graphics/nvn/games/0100000000000001/game.tsv", "graphics/widen/tables/verified.tsv", "runtime/fps/00112233445566aa.tsv"):
        (t / f).parent.mkdir(parents=True, exist_ok=True)
        (t / f).write_text("x\n", encoding="utf-8")
    ck("⑥ 缺目录 / 只剩汇总都认作漏带，有表的不误报", subset_manifest.per_game_missing(t) == ["graphics/widen/tables", "runtime/fix"], str(subset_manifest.per_game_missing(t)))
ck("⑥ 本仓库一类都不缺", subset_manifest.per_game_missing(H) == [], str(subset_manifest.per_game_missing(H)))
# ⑤ App 内按源码摘要认预编件（dsh_batch.src_digest / spvc_inproc.identity）：摘要真读到的每个文件都在提交的清单里（期望按「拦下 open 记读了什么」另算，不经 src_files）
#   12-09：main 新加一个 Ryujinx 着色器 .cs，清单没收，暂存核摘要报「子集不全」、出不了壳
import builtins  # noqa: E402
sys.path.insert(0, str(H / "translator"))
import dsh_batch, spvc_inproc  # noqa: E402
reads, _open = set(), builtins.open
def _rec(f, *a, **k):
    if isinstance(f, (str, os.PathLike)): reads.add(os.path.relpath(os.path.abspath(f), H))
    return _open(f, *a, **k)
builtins.open = _rec
try:
    dsh_batch.src_digest(os.path.join(dsh_batch.DSH, "batch", "dsh_batch.csproj")); spvc_inproc._id = None; spvc_inproc.identity()
finally:
    builtins.open = _open
have5 = {r for r, k in rows_kind(H / "pack/onphone/subset_manifest.tsv") if k == "文件"}
# 只算仓库里的文件：同一进程里别的代码（门禁的读文件记录钩子写它自己的 gate2_reads.txt 等）经 open 碰到的仓库外文件与清单无关
reads = {r for r in reads if r != ".." and not r.startswith("../")}
miss5 = sorted(r for r in reads if not r.endswith(".csproj.user") and r not in have5)
ck(f"⑤ 预编件源码摘要读的 {len(reads)} 个文件都在清单里（「文件」行）", reads and not miss5, str(miss5[:6]))
print(f"{'✓' if not bad else '✗'} onphone_subset_manifest：{'全通' if not bad else '有不通'}")
sys.exit(1 if bad else 0)
