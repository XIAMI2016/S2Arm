# SPDX-License-Identifier: Apache-2.0
"""linuxenv.py：iPhone 包和安卓包同一份报告。缺 Darling / Metal 工具链只提示（安卓包用不着、iPhone 包也照样能出），缺字体 / iOS 壳挡，zstd 版本不符只提示。期望按规则手写。"""
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import linuxenv


def _fonts(root, n):
    (root / "fonts").mkdir()
    for i in range(n):
        (root / f"fonts/{i}.bfttf").write_bytes(b"x")


def _apple(root, version="metalfe-32023.921.6"):
    """Metal 工具链 + Darling 的假布局。缺省版本串 = 钉死资产 27A266a 的实测值"""
    (root / "metal/bin").mkdir(parents=True)
    for name in ("metal", "air-lld"):
        (root / "metal/bin" / name).write_bytes(b"\0" + version.encode() + b"\0")
    (root / "darling/bin").mkdir(parents=True)
    (root / "darling/bin/darling-run").write_text("", encoding="utf-8")
    (root / "darling/libexec/darling").mkdir(parents=True)


class LinuxEnv(unittest.TestCase):
    def _check(self, root, shell=True, **request):
        if shell:
            (root / "Shell/root").mkdir(parents=True)
            (root / "Shell/manifest.json").write_text("{}", encoding="utf-8")
        env = {"S2A_FONTS": str(root / "fonts"), "S2A_METAL_TOOLCHAIN": str(root / "metal"), "S2A_DARLING_INSTALL": str(root / "darling"), "PATH": "/nonexistent"}
        host = mock.patch.multiple(linuxenv.platform, system=mock.DEFAULT, machine=mock.DEFAULT)
        with host as p, mock.patch.dict(os.environ, env, clear=False):
            p["system"].return_value, p["machine"].return_value = "Linux", "x86_64"
            return linuxenv.check({"targetDir": str(root), "shell": str(root / "Shell"), **request})

    def test_missing_apple_toolchain_only_warns(self):
        # 全新电脑没装 Metal 工具链：照样就绪（能出安卓包、也能出不带离线着色器的 iPhone 包），两项都报缺、都不挡
        with tempfile.TemporaryDirectory() as t:
            root = Path(t); _fonts(root, 7)
            report = self._check(root)
        by_id = {c["id"]: c for c in report["checks"]}
        self.assertEqual([(by_id[k]["status"], by_id[k]["blocking"]) for k in ("darling", "metal")], [("missing", False)] * 2)
        self.assertTrue(report["ready"], report)

    def test_apple_toolchain_recognised(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t); _fonts(root, 7); _apple(root)
            by_id = {c["id"]: c["status"] for c in self._check(root)["checks"]}
        self.assertEqual((by_id["darling"], by_id["metal"]), ("ok", "ok"))

    def test_old_toolchain_reported_missing(self):
        # 件都在、但是旧版 17B54 的版本串：判缺，消息里带实际版本
        with tempfile.TemporaryDirectory() as t:
            root = Path(t); _fonts(root, 7); _apple(root, "metalfe-32023.830.2")
            metal = next(c for c in self._check(root)["checks"] if c["id"] == "metal")
        self.assertEqual(metal["status"], "missing")
        self.assertIn("metalfe-32023.830.2", metal["message"])

    def test_missing_shell_blocks(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t); _fonts(root, 7)
            report = self._check(root, shell=False)
        self.assertTrue(next(c for c in report["checks"] if c["id"] == "shell")["blocking"])
        self.assertFalse(report["ready"])

    def test_complete_layout_is_ready(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t); _fonts(root, 7)
            report = self._check(root)
        self.assertTrue(report["ready"], report)

    def test_missing_fonts_blocks(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t); _fonts(root, 3)
            report = self._check(root)
        by_id = {c["id"]: c for c in report["checks"]}
        self.assertEqual(by_id["fonts"]["status"], "missing")
        self.assertTrue(by_id["fonts"]["blocking"])
        self.assertFalse(report["ready"])

    def test_zstd_mismatch_only_warns(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t); _fonts(root, 7)
            with mock.patch.object(linuxenv.shutil, "which", return_value=None):
                report = self._check(root)
        by_id = {c["id"]: c for c in report["checks"]}
        self.assertEqual(by_id["zstd"]["status"], "mismatch")
        self.assertFalse(by_id["zstd"]["blocking"])
        self.assertTrue(report["ready"])

    def test_non_linux_host_blocks(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t); _fonts(root, 7)
            with mock.patch.object(linuxenv.platform, "system", return_value="Darwin"), \
                 mock.patch.dict(os.environ, {"S2A_FONTS": str(root / "fonts")}, clear=False):
                report = linuxenv.check({"targetDir": str(root)})
        by_id = {c["id"]: c for c in report["checks"]}
        self.assertEqual(by_id["host"]["status"], "mismatch")
        self.assertFalse(report["ready"])


if __name__ == "__main__":
    unittest.main()
