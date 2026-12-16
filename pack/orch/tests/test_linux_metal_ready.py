#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Linux 出包入口认 Metal 工具链（pack/orch/oneclick_win.py _linux_metal_ready）。期望手写：
① 件齐、四件都是钉死资产 27A266a 的版本串 metalfe-32023.921.6 → True，S2A_METAL_TOOLCHAIN 写回这份目录（子进程与 xcrun 垫片只用它）
② 负对照：前端是 17B54 的 metalfe-32023.830.2、翻译器是 27（手拼混装）→ 抛 Fail，消息写出哪件什么版本；不当「没装」静默出无着色器包
③ 工具链目录不存在 → False（没装照旧黄字跳过）
④ 随包管线（cpso）起的两个工具拿到的环境：PATH 第一项是垫片目录、S2A_METAL_BACKEND=darling（缺了就报找不到 xcrun，包里一份管线都没有）
"""
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # pack/orch：discover -s pack/orch/tests 时也能 import
import oneclick_win  # noqa: E402


def negctl(case):
    """反证那段的输出包进负对照标记（tools/test_wired_lint.py：门禁红步摘要据此剔除按设计红出的行）"""
    print('【负对照开始】', flush=True)
    case.addCleanup(print, '【负对照结束】', flush=True)

NEW = b"metalfe-32023.921.6"
OLD = b"metalfe-32023.830.2"


def _host(root: Path, frontend: bytes) -> dict:
    tc = root / "tc"
    for rel, stamp in (("bin/metal", frontend), ("bin/air-lld", frontend), ("bin/air-nt", NEW), ("bin/air-pack", NEW)):
        (tc / rel).parent.mkdir(parents=True, exist_ok=True)
        (tc / rel).write_bytes(b"\0" + stamp + b"\0")
    (root / "shim").mkdir()
    (root / "shim/xcrun").write_text("", encoding="utf-8")
    (root / "darling/bin").mkdir(parents=True)
    (root / "darling/bin/darling-run").write_text("", encoding="utf-8")
    (root / "darling/libexec/darling").mkdir(parents=True)
    return {"S2A_METAL_BACKEND": "darling", "S2A_METAL_TOOLCHAIN": str(tc),
            "S2A_METAL_SHIM": str(root / "shim"), "S2A_DARLING_INSTALL": str(root / "darling")}


class LinuxMetalReady(unittest.TestCase):
    def test_pinned_toolchain_is_ready_and_exported(self):
        with tempfile.TemporaryDirectory() as temporary:
            env = _host(Path(temporary), NEW)
            with mock.patch.dict(os.environ, env, clear=False):
                self.assertTrue(oneclick_win._linux_metal_ready())
                self.assertEqual(os.environ["S2A_METAL_TOOLCHAIN"], str(Path(temporary) / "tc"))

    def test_old_frontend_fails_loudly(self):
        negctl(self)   # 负对照
        with tempfile.TemporaryDirectory() as temporary:
            env = _host(Path(temporary), OLD)
            with mock.patch.dict(os.environ, env, clear=False):
                with self.assertRaises(oneclick_win.Fail) as caught:
                    oneclick_win._linux_metal_ready()
            self.assertIn("bin/metal=metalfe-32023.830.2", str(caught.exception))

    def test_missing_toolchain_is_not_ready(self):
        with tempfile.TemporaryDirectory() as temporary:
            env = _host(Path(temporary), NEW)
            env["S2A_METAL_TOOLCHAIN"] = str(Path(temporary) / "none")
            with mock.patch.dict(os.environ, env, clear=False):
                self.assertFalse(oneclick_win._linux_metal_ready())

    def _cpso(self, cs, base, count):
        """桩两个管线工具（退出码, 日志），一对没出 → (说的话, 跳过事件的原因, 剩下的计数行)"""
        with tempfile.TemporaryDirectory() as temporary:
            out = Path(temporary); dlib = out / "direct"; dlib.mkdir()
            run = mock.Mock(out=out); run.step.side_effect = lambda _name, fn: fn()

            def sh(args, log, env=None, ok=(0,)):
                rc, text = cs if log.startswith("cs_") else base
                (out / log).write_text(text, encoding="utf-8")
                if log.startswith("base_"): (out / "cpso.count").write_text(count, encoding="utf-8")
                return rc
            run.sh.side_effect = sh
            pairs = mock.Mock(returncode=0, stdout="applegpu_g18p\t26\tx\n", stderr="")
            with mock.patch.object(oneclick_win, "LINUX", False), mock.patch.object(oneclick_win, "WIN", True), \
                    mock.patch.object(oneclick_win, "metal_bin", return_value=out / "tc/bin"), \
                    mock.patch.object(oneclick_win.subprocess, "run", return_value=pairs):
                oneclick_win.cpso(run, dlib, 1, None)
            return " ".join(c.args[0] for c in run.say.call_args_list), [c.kwargs.get("reason") for c in run.ev.call_args_list], (out / "cpso.count").read_text(encoding="utf-8")

    def test_nothing_built_says_the_real_reason(self):
        """一对没出的三种原因各说各的（12-13：计划就是 0 对，原先说成「Metal 开发工具出不了」）。期望手写"""
        zero, seven = "pipelines.ios26\t0\t0\n", "pipelines.ios26\t0\t7\n"
        said, why, left = self._cpso((0, ""), (0, ""), zero)
        self.assertIn("没有可提前编的", said); self.assertNotIn("出不了", said); self.assertEqual((why, left), ([], zero))
        said, why, left = self._cpso((0, ""), (3, "【黄】拉取基础管线这一步停了：这台的 Metal 工具出不了这个目标（x）"), seven)
        self.assertIn("Metal 开发工具出不了", said); self.assertEqual((why, left), (["tool"], "pipelines.ios26\t0\t0\ttool\n"))
        said, why, _ = self._cpso((0, ""), (3, "【黄】拉取基础管线 a × b 没编成（metal-tt，退出 1）：x"), seven)
        self.assertIn("没编成", said); self.assertNotIn("出不了", said); self.assertEqual(why, ["failed"])
        said, why, left = self._cpso((3, "【黄】计算管线 a 没编成（metal-tt 退出 1）：x"), (0, ""), zero)   # 计算管线没编成、基础管线 0 对：不当成没有可编的
        self.assertIn("没编成", said); self.assertEqual((why, left), (["failed"], ""))

    def test_bundled_pipeline_tools_get_the_xcrun_shim(self):
        with tempfile.TemporaryDirectory() as temporary:
            out = Path(temporary)
            dlib = out / "direct"
            dlib.mkdir()
            calls = []
            run = mock.Mock(out=out)
            run.step.side_effect = lambda _name, fn: fn()
            run.sh.side_effect = lambda args, _log, env=None, ok=(0,): calls.append((Path(args[3]).name, env))
            pairs = mock.Mock(returncode=0, stdout="applegpu_g18p\t27\tx\n", stderr="")
            with mock.patch.dict(os.environ, {"S2A_METAL_SHIM": str(out / "shim"), "S2A_PSO_SOURCES": "x"}, clear=False), \
                    mock.patch.object(oneclick_win, "LINUX", True), mock.patch.object(oneclick_win, "WIN", False), \
                    mock.patch.object(oneclick_win, "metal_exe", return_value=out / "tc/bin/metal"), \
                    mock.patch.object(oneclick_win.subprocess, "run", return_value=pairs):
                oneclick_win.cpso(run, dlib, 1, None)
        self.assertEqual([name for name, _ in calls], ["cs_pipelines.py", "base_pipelines.py"])
        for _, env in calls:
            self.assertEqual(env["PATH"].split(os.pathsep)[0], str(out / "shim"))
            self.assertEqual(env["S2A_METAL_BACKEND"], "darling")


if __name__ == "__main__":
    unittest.main()
