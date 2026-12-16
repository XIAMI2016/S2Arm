#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""随包运行时下载件（launchers/macos/runtime_sources.py，12-09）。curl 用假的（只写文件、记参数），期望手写：
  ① S2A_RT_CACHE=<临时目录> → downloads() 的每个路径都在 <临时目录>/sources 下（不再在各树 build/macos 下）
  ② 缓存里没有 → 调 curl 一次，参数带 --speed-limit 51200 --speed-time 60（低于 50 KB/s 持续 60 秒算卡住；原先 1 B/s 判不了龟速），
     写的是 <名>.part-<pid>，内容哈希对 → 换名成正式文件、临时件不留
  ③ 缓存里已有哈希对的文件（别的树下过）→ 不调 curl，直接用
  ④ 缓存里的文件哈希不对 → 重下，换成对的
  ⑤ 下来的内容哈希不对 → 报 sha256 不符，正式文件不产生、临时件不留"""
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest
from hashlib import sha256
from unittest import mock

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import runtime_sources  # noqa: E402

GOOD = b"pinned archive bytes"
SPEC = {"url": "https://example.invalid/x.tar.gz", "sha256": sha256(GOOD).hexdigest()}


class Download(unittest.TestCase):
    def setUp(self):
        self.tmp = pathlib.Path(tempfile.mkdtemp())
        p = mock.patch.dict(os.environ, {"S2A_RT_CACHE": str(self.tmp)})
        p.start(); self.addCleanup(p.stop)
        self.calls, self.body = [], GOOD

    def fake_curl(self, cmd, check):
        self.calls.append(cmd)
        pathlib.Path(cmd[cmd.index("-o") + 1]).write_bytes(self.body)
        return subprocess.CompletedProcess(cmd, 0)

    def get(self):
        with mock.patch.object(runtime_sources.subprocess, "run", self.fake_curl):
            return runtime_sources._download("x", SPEC)

    def test_paths_in_shared_cache(self):
        for _, _, path in runtime_sources.downloads():
            self.assertEqual(path.parent, self.tmp / "sources")

    def test_cold_download(self):
        out = self.get()
        self.assertEqual(out, self.tmp / "sources/x.tar.gz")
        self.assertEqual(out.read_bytes(), GOOD)
        self.assertEqual(len(self.calls), 1)
        c = self.calls[0]
        self.assertEqual(c[c.index("--speed-limit") + 1], "51200")
        self.assertEqual(c[c.index("--speed-time") + 1], "60")
        self.assertEqual(c[c.index("-o") + 1], str(self.tmp / f"sources/x.tar.gz.part-{os.getpid()}"))
        self.assertEqual(sorted(p.name for p in (self.tmp / "sources").iterdir()), ["x.tar.gz"])

    def test_shared_hit_no_curl(self):
        (self.tmp / "sources").mkdir(parents=True)
        (self.tmp / "sources/x.tar.gz").write_bytes(GOOD)
        self.assertEqual(self.get().read_bytes(), GOOD)
        self.assertEqual(self.calls, [])

    def test_bad_cached_redownloads(self):
        (self.tmp / "sources").mkdir(parents=True)
        (self.tmp / "sources/x.tar.gz").write_bytes(b"half")
        self.assertEqual(self.get().read_bytes(), GOOD)
        self.assertEqual(len(self.calls), 1)

    def test_bad_download_rejected(self):
        self.body = b"tampered"
        with self.assertRaisesRegex(RuntimeError, "sha256"):
            self.get()
        self.assertEqual(list((self.tmp / "sources").iterdir()), [])


if __name__ == "__main__":
    unittest.main()
