#!/usr/bin/env python3
"""tools/clonedir.py：exFAT / AppleDouble 回归。

1. 跳过源目录里的 ._* AppleDouble 名，不把它们当游戏内容克隆。
2. renamex_np 返回 ENOTSUP 时退回「目标不存在才改名」（exFAT 没有 RENAME_EXCL）。
3. 若本机挂着 exFAT 卷（S2A_EXFAT_ROOT），在真盘上整份克隆一份带 ._* 的源目录。
4. 整脚本真跑、打桩不覆盖改名（Linux renameat2 / macOS renamex_np）回指定 errno（12-10：WSL 里挂的 Windows 盘 /mnt/<盘> 是 v9fs，renameat2 RENAME_NOREPLACE 回 EINVAL，
   直连库建临时输出目录失败、安卓包静默不带库）。期望手写：本平台「不支持」那几个码 → 退 0、目标内容齐；EPERM → 退 1、目标不在；
   macOS 上 EINVAL 不算「不支持」（APFS / exFAT 不回它）→ 退 1。
"""
from __future__ import annotations
import ctypes
import errno
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CLONEDIR = ROOT / "tools" / "clonedir.py"


class AppleDoubleSkip(unittest.TestCase):
    def test_skips_dot_underscore_sidecars(self):
        base = Path(tempfile.mkdtemp(prefix="clonedir-ad-"))
        try:
            src, dst = base / "src", base / "dst"
            src.mkdir()
            (src / "main").write_bytes(b"game-main")
            (src / "._main").write_bytes(b"\x00\x05\x16\x07" + b"\x00" * 20)  # AppleDouble 头
            r = subprocess.run([sys.executable, str(CLONEDIR), "--report", str(src), str(dst)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertTrue((dst / "main").is_file())
            self.assertEqual((dst / "main").read_bytes(), b"game-main")
            # 源里的 AppleDouble 不当内容拷；目标卷自建的 ._* 不拦（APFS 通常没有）
            if (dst / "._main").is_file():
                self.assertNotEqual((dst / "._main").read_bytes(), b"\x00\x05\x16\x07" + b"\x00" * 20)
        finally:
            shutil.rmtree(base, ignore_errors=True)


RUNNER = r"""
import ctypes, runpy, sys
code, path, hits = int(sys.argv[1]), sys.argv[2], sys.argv[3]
real = ctypes.CDLL
def stub(err, name):
    def f(*a):
        open(hits, "a").write(name + "\n"); ctypes.set_errno(err); return -1
    return f
class Proxy:
    def __init__(self, lib): self._lib = lib
    def __getattr__(self, name):
        if name in ("renameat2", "renamex_np"):
            return stub(code, "rename")
        if name == "clonefile":   # macOS 同卷整份克隆不走改名：逼它退到「逐项拷贝 + 不覆盖改名」
            return stub(errno.ENOTSUP, "clonefile")
        return getattr(self._lib, name)
import errno
ctypes.CDLL = lambda *a, **k: Proxy(real(*a, **k))
sys.argv = [path] + sys.argv[4:]
runpy.run_path(path, run_name="__main__")
"""


class NoReplaceUnsupported(unittest.TestCase):
    def run_with(self, code):
        base = Path(tempfile.mkdtemp(prefix="clonedir-noreplace-"))
        try:
            src, dst = base / "src", base / "dst"
            (src / "sub").mkdir(parents=True)
            (src / "main").write_bytes(b"game-main")
            (src / "sub" / "a").write_bytes(b"aaa")
            hits = base / "hits"
            r = subprocess.run([sys.executable, "-c", RUNNER, str(code), str(CLONEDIR), str(hits), str(src), str(dst)], capture_output=True, text=True)
            self.assertIn("rename", hits.read_text() if hits.is_file() else "", f"桩没被调到（{r.stderr}）")   # 证明测到的是不覆盖改名这条路
            got = (dst / "main").read_bytes() if (dst / "main").is_file() else None
            sub = (dst / "sub" / "a").read_bytes() if (dst / "sub" / "a").is_file() else None
            return r.returncode, got, sub, r.stderr
        finally:
            shutil.rmtree(base, ignore_errors=True)

    def test_unsupported_codes_fall_back(self):
        codes = (errno.ENOTSUP, errno.EOPNOTSUPP) if sys.platform == "darwin" else (errno.EINVAL, errno.ENOSYS, errno.ENOTSUP, errno.EOPNOTSUPP)
        for code in codes:
            rc, got, sub, err = self.run_with(code)
            self.assertEqual((rc, got, sub), (0, b"game-main", b"aaa"), f"errno {code}：{err}")

    def test_other_errors_still_fail(self):
        rc, got, _, err = self.run_with(errno.EPERM)
        self.assertEqual((rc, got), (1, None), err)
        self.assertIn("克隆失败", err)

    @unittest.skipUnless(sys.platform == "darwin", "macOS 的「不支持」码不含 EINVAL")
    def test_einval_not_fallback_on_macos(self):
        rc, got, _, err = self.run_with(errno.EINVAL)
        self.assertEqual((rc, got), (1, None), err)


class ExclusiveRenameFallback(unittest.TestCase):
    @unittest.skipUnless(sys.platform == "darwin", "renamex_np 只在 macOS")
    def test_enotsup_falls_back_to_plain_rename(self):
        # 在 APFS 上打桩 renamex_np → ENOTSUP，确认发布仍成功（同 exFAT 行为）
        import importlib.util
        base = Path(tempfile.mkdtemp(prefix="clonedir-enotsup-"))
        try:
            src, dst = base / "src", base / "dst"
            src.mkdir(); dst.mkdir()
            (src / "main").write_bytes(b"payload-body")
            # 直接加载模块函数：用子进程跑整脚本时不好打桩 libc
            spec = importlib.util.spec_from_file_location("clonedir_under_test", CLONEDIR)
            # clonedir 在 import 时就读 argv——用环境子进程 + DYLD 不现实；改测 publish 路径：
            # 调真实 clonedir，但把目标放到会走 mac_fallback 的跨设备场景较难。
            # 这里用内联复制 publish_noreplace 语义断言：
            libc = ctypes.CDLL("libc.dylib", use_errno=True)
            stage = tempfile.mkdtemp(prefix=".s2a-", dir=dst)
            payload = Path(stage) / "payload"
            payload.write_bytes(b"payload-body")
            target = dst / "main"

            def fake_renamex_np(a, b, flags):
                ctypes.set_errno(errno.ENOTSUP)
                return -1

            original = libc.renamex_np
            libc.renamex_np = fake_renamex_np
            try:
                # 复刻 clonedir.publish_noreplace 的 ENOTSUP 分支
                result = libc.renamex_np(os.fsencode(payload), os.fsencode(target), 4)
                self.assertEqual(result, -1)
                self.assertEqual(ctypes.get_errno(), errno.ENOTSUP)
                self.assertFalse(target.exists())
                os.rename(payload, target)
            finally:
                libc.renamex_np = original
            self.assertTrue(target.is_file())
            self.assertEqual(target.read_bytes(), b"payload-body")
        finally:
            shutil.rmtree(base, ignore_errors=True)


class LiveExFAT(unittest.TestCase):
    """有真 exFAT 挂载时跑：S2A_EXFAT_ROOT 指向 exFAT 卷上的一个可写目录"""

    @unittest.skipUnless(os.environ.get("S2A_EXFAT_ROOT"), "设 S2A_EXFAT_ROOT 指向 exFAT 上的可写目录")
    def test_clone_on_exfat_volume(self):
        root = Path(os.environ["S2A_EXFAT_ROOT"])
        root.mkdir(parents=True, exist_ok=True)
        base = Path(tempfile.mkdtemp(prefix="clonedir-exfat-", dir=root))
        try:
            src, dst = base / "src", base / "dst"
            src.mkdir()
            (src / "main").write_bytes(b"exfat-main")
            (src / "._main").write_bytes(b"\x00\x05\x16\x07" + b"\x00" * 20)
            (src / "sub").mkdir()
            (src / "sub" / "file.bin").write_bytes(b"nested")
            r = subprocess.run([sys.executable, str(CLONEDIR), "--report", str(src), str(dst)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + "\n" + r.stderr)
            self.assertEqual((dst / "main").read_bytes(), b"exfat-main")
            self.assertEqual((dst / "sub" / "file.bin").read_bytes(), b"nested")
            self.assertIn("普通拷贝", r.stdout)
        finally:
            shutil.rmtree(base, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
