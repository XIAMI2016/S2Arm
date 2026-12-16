#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：pack/onphone/parity.tsv pack/onphone/subset_manifest.tsv tests/onphone_parity_test.py pack/*.tsv pack/*.json tools/*.tsv runtime/*.tsv graphics/*.tsv translator/*.tsv
"""手机出包与电脑出包对账：python3 tests/onphone_parity_test.py（一两秒）
  电脑引擎清单（launchers/macos/bundle_engine.py snapshot_files，发版打包用的同一份）减手机清单，剩下每个文件、每个出包阶段脚本都要在 pack/onphone/parity.tsv 里有判定。
  红 = 新加了手机包没带的数据表或出包阶段：手机出包要读 → 进清单 / 在 driver.py 里补这一步；确实不读 → 在判定表里写一行理由。"""
from fnmatch import fnmatchcase
from pathlib import Path
import sys

H = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(H))
from launchers.macos.bundle_engine import snapshot_files  # noqa: E402

VERDICTS = ("手机用不上", "有替代", "漏")
DATA_DIRS = ("pack", "tools", "translator", "graphics/tools", "graphics/widen", "graphics/nvn/tools", "graphics/nvn/games", "graphics/cpatch", "runtime/rewriter", "runtime/fix", "runtime/fps")


def table():
    rows = [l.split("\t") for l in (H / "pack/onphone/parity.tsv").read_text(encoding="utf-8").splitlines() if l and not l.startswith("#")]
    assert all(len(r) == 4 and r[0] in ("步骤", "文件") and r[2] in VERDICTS and r[3] for r in rows), [r for r in rows if len(r) != 4 or r[2] not in VERDICTS]
    return {r[1] for r in rows if r[0] == "步骤"}, [r[1] for r in rows if r[0] == "文件"], rows


def unjudged(names, pats): return sorted(n for n in names if not any(fnmatchcase(n, p) for p in pats))


steps, pats, rows = table()
phone = {l.split("\t", 1)[1] for l in (H / "pack/onphone/subset_manifest.tsv").read_text(encoding="utf-8").splitlines() if l.startswith("文件\t")}
engine = [p.as_posix() for p in snapshot_files(H)]
diff = [f for f in engine if f not in phone]
stages = sorted(p.stem for p in (H / "pack").glob("stage_*.sh"))
bad = 0


def ck(name, ok, detail=""):
    global bad
    print(("通 " if ok else "不通 ") + name + (f"（{detail}）" if detail and not ok else ""))
    bad |= not ok


ck("分母不为 0", len(engine) > 5000 and len(diff) > 1000 and len(stages) > 8, f"{len(engine)} {len(diff)} {len(stages)}")
miss = unjudged(diff, pats)
ck(f"电脑 {len(engine)} 个文件减手机 {len(phone)} 个，差的 {len(diff)} 个都有判定", not miss, f"没判定 {len(miss)}：{miss[:8]}")
ck(f"{len(stages)} 个出包阶段都有判定", set(stages) <= steps, str(sorted(set(stages) - steps)))
wide = [p for p in pats if p.endswith("/*") and p[:-2] in DATA_DIRS]
ck("出包会读的目录没有整目录放行", not wide, str(wide))
probe = [f"{d}/new_table.tsv" for d in DATA_DIRS] + ["pack/new_rules.json", "graphics/widen/tables/t0100000000000000_0/widen_enable.handheld.tsv"]
ck(f"反证：这些目录新加 {len(probe)} 张表没判定就认得出", unjudged(probe, pats) == sorted(probe), str(sorted(set(probe) - set(unjudged(probe, pats)))))
print("已知漏：" + "；".join(f"{r[1]}（{r[3]}）" for r in rows if r[2] == "漏"))
print(f"{'✓' if not bad else '✗'} onphone_parity：{'全通' if not bad else '有不通'}")
sys.exit(1 if bad else 0)
