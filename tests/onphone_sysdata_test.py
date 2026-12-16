#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：pack/onphone/driver.py pack/onphone/sysdata_template.sh pack/fonts/open_fonts.sh
"""手机出包播种带上系统数据：python3 tests/onphone_sysdata_test.py（几秒，不要原生库、不要游戏）
  服务层的共享字体 / 时区 / Mii、屏蔽词只认游戏数据的 systemdata/（services/S2A.Services/Host.cs）。12-12 iPhone 实机：手机出的包没有 systemdata/，
  用共享字体的款开局即崩「共享字体：缺系统数据 FontStandard」。修法：出壳时做一份模板随 App（pack/onphone/sysdata_template.sh），driver.seed 克隆进产物根。
  期望手写（不跑被测实现推期望）：
  ① 解包结果没有 systemdata/、有模板（S2A_ONPHONE_SYSDATA）→ 产物根 systemdata/ 的相对路径与字节同模板
  ② 解包结果自己有 systemdata/ → 用它的，不用模板
  ③ 没有模板 → 产物根没有 systemdata/，打一行【黄】，播种照常（不拦出包）
  ④ 模板脚本：不覆盖已有目录（退出非 0、原目录不动）
  ⑤ 电脑播种（pack/seed_root.sh SEED_DIRS）带的每个目录，手机播种也带（原先漏 html/：开机先弹网页选单的款菜单出不来）
  反证：改前 driver.seed 不碰 systemdata，① 产物根没有 systemdata/。"""
import contextlib
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

H = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(H / "pack/onphone"))
sys.path.insert(0, str(H))
import driver as D  # noqa: E402


def files(d):
    return {str(p.relative_to(d)): p.read_bytes() for p in sorted(Path(d).rglob("*")) if p.is_file()}


def mk(d, rel, data):
    p = Path(d) / rel; p.parent.mkdir(parents=True, exist_ok=True); p.write_bytes(data)


class Seed(unittest.TestCase):
    def setUp(self):
        self.t = Path(tempfile.mkdtemp(prefix="onphone sysdata "))
        self.x = self.t / "extract"; mk(self.x, "exefs/main", b"\x01main"); mk(self.x, "romfs/a.bin", b"rom")
        self.tpl = self.t / "tpl"
        mk(self.tpl, "fonts/nintendo_udsg-r_std_003.bfttf", b"font-std"); mk(self.tpl, "fonts/nintendo_ext_003.bfttf", b"font-ext")
        mk(self.tpl, "010000000000080E/zoneinfo/UTC", b"TZif"); mk(self.tpl, "0100000000000823.synth", b"synth\n")
        self.old = os.environ.get("S2A_ONPHONE_SYSDATA")

    def tearDown(self):
        if self.old is None: os.environ.pop("S2A_ONPHONE_SYSDATA", None)
        else: os.environ["S2A_ONPHONE_SYSDATA"] = self.old
        subprocess.run(["rm", "-rf", str(self.t)])

    def seed(self):
        w = self.t / "root"; out = io.StringIO()
        with contextlib.redirect_stdout(out): D.seed(self.x, w)
        return w, out.getvalue()

    def test_template_cloned(self):   # ①
        os.environ["S2A_ONPHONE_SYSDATA"] = str(self.tpl)
        w, _ = self.seed()
        self.assertEqual(files(w / "systemdata"), {"fonts/nintendo_udsg-r_std_003.bfttf": b"font-std", "fonts/nintendo_ext_003.bfttf": b"font-ext",
                                                   "010000000000080E/zoneinfo/UTC": b"TZif", "0100000000000823.synth": b"synth\n"})
        self.assertEqual((w / "exefs/main").read_bytes(), b"\x01main")

    def test_dirs_same_as_seed_root(self):   # ⑤ 电脑播种（pack/seed_root.sh SEED_DIRS）带的每个目录手机也带
        line = next(l for l in (H / "pack/seed_root.sh").read_text(encoding="utf-8").splitlines() if l.startswith("SEED_DIRS=("))
        dirs = line[len("SEED_DIRS=("):line.index(")")].split()
        self.assertIn("exefs", dirs); self.assertGreaterEqual(len(dirs), 6)
        for d in dirs: mk(self.x, f"{d}/probe/p.bin", d.encode())
        w, _ = self.seed()
        lost = [d for d in dirs if not (w / d / "probe/p.bin").is_file() or (w / d / "probe/p.bin").read_bytes() != d.encode()]
        self.assertEqual(lost, [], f"电脑播种 {len(dirs)} 个目录，手机漏了 {lost}")

    def test_extract_own_wins(self):   # ②
        os.environ["S2A_ONPHONE_SYSDATA"] = str(self.tpl)
        mk(self.x, "systemdata/fonts/own.bfttf", b"own")
        w, _ = self.seed()
        self.assertEqual(files(w / "systemdata"), {"fonts/own.bfttf": b"own"})

    def test_no_template_yellow(self):   # ③
        os.environ["S2A_ONPHONE_SYSDATA"] = str(self.t / "none")
        w, out = self.seed()
        self.assertFalse((w / "systemdata").exists())
        self.assertIn("【黄】系统数据", out)
        self.assertEqual((w / "romfs/a.bin").read_bytes(), b"rom")

    def test_template_no_overwrite(self):   # ④
        d = self.t / "exists"; mk(d, "keep", b"k")
        r = subprocess.run(["bash", str(H / "pack/onphone/sysdata_template.sh"), str(d)], capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(files(d), {"keep": b"k"})


if __name__ == "__main__":
    unittest.main(verbosity=1)
