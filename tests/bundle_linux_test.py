# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Linux 包必须带签名工具 rcodesign（#3161：0.8.0 / 0.8.1 漏了两版）：缺件、没执行权限、缺许可都拒打；官方件 SHA-256 不符拒打"""
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "pack/jobs"))
from launchers.linux import bundle_linux  # noqa: E402
import check_bundle  # noqa: E402
import devcert  # noqa: E402


class RcodesignBundled(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.d = self.root / "Engine/Binaries/Prepare/rcodesign"
        self.d.mkdir(parents=True)

    def put(self, mode=0o755, lic=True):
        (self.d / "rcodesign").write_bytes(b"x")
        (self.d / "rcodesign").chmod(mode)
        if lic:
            (self.d / "LICENSE-apple-codesign-MPL-2.0.txt").write_text("MPL")

    def test_complete_passes(self):
        self.put()
        bundle_linux.check_rcodesign(self.root)

    def test_missing_refused(self):
        cases = {"缺工具": lambda: None, "没执行权限": lambda: self.put(0o644), "缺许可": lambda: self.put(lic=False)}
        for name, make in cases.items():
            with self.subTest(name):
                for f in self.d.iterdir():
                    f.unlink()
                make()
                with self.assertRaises(SystemExit) as e:
                    bundle_linux.check_rcodesign(self.root)
                self.assertIn("rcodesign", str(e.exception))

    def test_wrong_digest_refused(self):
        (self.root / devcert.RCODESIGN_RELEASE["linux"][0]).write_bytes(b"not the official file")
        with self.assertRaises(SystemExit) as e:
            devcert.fetch_rcodesign(self.root / "out", "linux", cache=self.root)
        self.assertIn("SHA-256", str(e.exception))
        self.assertFalse((self.root / "out").exists())


class CheckInputs(unittest.TestCase):
    """一个成品里两种包都要能出：缺哪样就在动手前红（0.8.3 的 AppImage 漏了 android/ 与 dsh_vklib，勾安卓必定失败，发出去才知道）"""
    FILES = ("p/launcher/S2Arm", "p/Prepare/Binaries/Prepare/prepare.json", "p/Prepare/Binaries/Prepare/dsh_vklib/dsh_vklib",
             "p/Prepare/Binaries/Prepare/dsh_batch/dsh_batch", "p/impactor/plumesign-linux-x86_64", "p/usbmuxd/bin/usbmuxd", "p/ca/cacert.pem",
             "p/tools/ipsw", "p/tools/7z", "rt/s2arm_env.sh", "shell/manifest.json", "darling/bin/darling-run", "tz/output/version.txt",
             *(f"fonts/{i}.bfttf" for i in range(7)))

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for rel in self.FILES:
            (self.root / rel).parent.mkdir(parents=True, exist_ok=True)
            (self.root / rel).write_bytes(b"x")

    def check(self, engine="/engine"):
        r = self.root
        with patch.dict(os.environ, {"S2A_ANDROID_ENGINE_DIR": engine} if engine else {}, clear=False):
            if not engine:
                os.environ.pop("S2A_ANDROID_ENGINE_DIR", None)
            bundle_linux.check_inputs(r / "p", r / "rt", r / "shell", r / "tz", r / "fonts", r / "darling")

    def test_complete_passes(self):
        self.check()

    def test_each_missing_piece_refused(self):
        for rel in self.FILES:
            with self.subTest(rel):
                (self.root / rel).unlink()
                with self.assertRaises(SystemExit):
                    self.check()
                (self.root / rel).write_bytes(b"x")

    def test_no_android_engine_refused(self):
        with self.assertRaisesRegex(SystemExit, "S2A_ANDROID_ENGINE_DIR"):
            self.check(engine=None)


class CheckBundle(unittest.TestCase):
    """成品核对：期望手写——0.8.3 两个附件各缺的那一套要点名报出来"""
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for rel, _, runs in check_bundle.COMMON + check_bundle.IPHONE + check_bundle.ANDROID:
            path = self.root / rel
            if runs is None:
                path.mkdir(parents=True); path = path / "x"
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"x"); path.chmod(0o755 if runs else 0o644)

    def test_complete(self):
        self.assertEqual(check_bundle.missing(self.root), [])
        self.assertEqual(check_bundle.main([str(self.root)]), 0)

    def test_android_set_missing_like_083_appimage(self):
        for rel in ("Engine/android/tools/make_pack.py", "Engine/Binaries/Prepare/dsh_vklib/dsh_vklib", "Engine/Binaries/Android/engine/identity.json"):
            (self.root / rel).unlink()
        lost = check_bundle.missing(self.root)
        self.assertEqual(len(lost), 3)
        self.assertTrue(all(line.startswith("安卓包：") for line in lost), lost)
        self.assertEqual(check_bundle.main([str(self.root)]), 1)

    def test_iphone_shell_and_version_missing_like_083_tar(self):
        (self.root / "Shell/manifest.json").unlink(); (self.root / "version.txt").unlink()
        self.assertEqual([line.split("：")[0] for line in check_bundle.missing(self.root)], ["两种包都要", "iPhone 包"])

    def test_empty_file_and_no_exec_bit(self):
        (self.root / "Engine/android/tools/make_pack.py").write_bytes(b"")
        (self.root / "darling/proot").chmod(0o644)
        lost = "\n".join(check_bundle.missing(self.root))
        self.assertIn("make_pack.py）没有或是空的", lost); self.assertIn("proot）没有执行权限", lost)


class AppRun(unittest.TestCase):
    """AppRun 缺省起界面；第一个参数是 s2armctl 时把其余参数原样交给命令行客户端。期望手写"""
    def run_it(self, *args):
        with tempfile.TemporaryDirectory() as t:
            d = Path(t, "S2 Arm"); d.mkdir()
            (d / "AppRun").write_text(bundle_linux.APPRUN, encoding="utf-8")
            for name in ("S2Arm", "s2armctl"):
                (d / name).write_text(f'#!/bin/sh\necho {name} "$#" "$@"\n', encoding="utf-8"); (d / name).chmod(0o755)
            return subprocess.run(["/bin/sh", str(d / "AppRun"), *args], capture_output=True, text=True, check=True).stdout.strip()

    def test_ui(self):
        self.assertEqual(self.run_it("--control", "a b"), "S2Arm 2 --control a b")

    def test_ctl(self):
        self.assertEqual(self.run_it("s2armctl", "build", "a b"), "s2armctl 2 build a b")


if __name__ == "__main__":
    unittest.main()
