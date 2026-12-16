# SPDX-License-Identifier: Apache-2.0
"""出 iPhone / iPad 包缺 Metal 工具：开工前就停、提示去装，只这一种方案（12-15 维护者拍板 #3235 D-BE46：「没装 Metal 开发工具就提示用户安装」）。
原先 Windows 缺 Metal 走「这次不带着色器库、继续往下走」，12-10 起在最后核资源包时整单失败（跑了半天才报「出包未完成」）；Linux 另有「仍然出包」。
口径（期望手写，不由被测实现推）：
  ① 一键出包编排（pack/orch/oneclick_win.py metal_gate）：Windows 没有 metal.exe / Linux 离线着色器没装好 → 解包之前就停，原因写缺什么、去哪装；
     安卓不核；装好了照常往下走。没有 --without-shaders / S2A_NO_SHADER_LIB_OK 这条放行路。
  ② --metal-check：作业层解包前先问同一判据，缺 → 打玩家句退 1，就绪退 0。
  ③ 停下的原因归 metal_unavailable；作业契约里没有 withoutShaders，带了也不再放行。
  ④ 失败页显示真实原因：只说得出「哪一步没成」的码（出包未完成 等）上屏时接上这一单的原因原文。"""
import contextlib
import io
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

from jobcase import JobCase, ROOT
from core import Failure
import errors

sys.path.insert(0, str(ROOT))
from pack.orch import oneclick_win as ow   # noqa: E402


class Gate(unittest.TestCase):
    def missing(self, target="ios", win=False, linux=False, metal=False, ready=False):
        with tempfile.TemporaryDirectory() as t:
            exe = Path(t) / "metal.exe"
            if metal:
                exe.write_bytes(b"")
            with patch.object(ow, "WIN", win), patch.object(ow, "LINUX", linux), patch.object(ow, "metal_exe", return_value=exe), \
                    patch.object(ow, "_linux_metal_ready", return_value=ready):
                return ow.metal_missing(target)

    def test_windows_without_metal_says_install(self):
        for target in ("ios", "mac"):
            why = self.missing(target, win=True)
            for want in ("需要先安装 Metal 开发工具", "准备这台电脑", "接着出包"):
                self.assertIn(want, why or "")

    def test_linux_without_shaders_says_install(self):
        why = self.missing(linux=True)
        for want in ("需要先安装离线着色器", "设置 → 离线着色器", "下载并安装离线着色器"):
            self.assertIn(want, why or "")

    def test_ready_android_and_mac_not_gated(self):
        self.assertIsNone(self.missing(win=True, metal=True))       # Windows 装好了
        self.assertIsNone(self.missing(linux=True, ready=True))     # Linux 装好了
        self.assertIsNone(self.missing("android", win=True))        # 安卓出 Vulkan 库，不要 Metal
        self.assertIsNone(self.missing("android", linux=True))
        self.assertIsNone(self.missing())                           # Mac：xcrun 自带

    def test_stops_before_unpack_no_bypass(self):
        # 缺 Metal：解包 / 读解包目录一步都不走就停；以前能放行的 --without-shaders 已没有（argparse 拒）、S2A_NO_SHADER_LIB_OK 不再放行
        with tempfile.TemporaryDirectory() as t, contextlib.ExitStack() as st:
            st.enter_context(patch.dict(os.environ, {"S2A_NO_SHADER_LIB_OK": "1"}))
            st.callback(setattr, tempfile, "tempdir", tempfile.tempdir)
            for k, v in dict(WIN=True, LINUX=False, metal_exe=lambda *a, **k: Path(t) / "no-metal.exe", work_temp=lambda *a: None,
                             share_walk_dir=lambda *a: None, env_items=lambda target, shell: [("python", True, "")],
                             unpack=self.fail_called("解包"), from_extract=self.fail_called("读解包目录")).items():
                st.enter_context(patch.object(ow, k, v))
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = ow.main(["x.nsp", "--out", str(Path(t) / "o")])
            self.assertNotEqual(rc, 0)
            self.assertIn("需要先安装 Metal 开发工具", out.getvalue())
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                ow.main(["x.nsp", "--out", str(Path(t) / "o2"), "--without-shaders"])

    @staticmethod
    def fail_called(what):
        def f(*a, **k):
            raise AssertionError(what + "：Metal 闸前不该走到这一步")
        return f

    def test_metal_check_cli(self):
        with tempfile.TemporaryDirectory() as t:
            exe = Path(t) / "metal.exe"
            for present, rc_want in ((False, 1), (True, 0)):
                if present:
                    exe.write_bytes(b"")
                out = io.StringIO()
                with patch.object(ow, "WIN", True), patch.object(ow, "LINUX", False), patch.object(ow, "metal_exe", return_value=exe), \
                        contextlib.redirect_stdout(out):
                    rc = ow.main(["--metal-check", "--target", "ios"])
                self.assertEqual(rc, rc_want)
                self.assertEqual("需要先安装 Metal 开发工具" in out.getvalue(), not present)

    def test_direct_refuses_without_metal(self):
        # 直调直连阶段（绕过开头）也不许没 Metal 往下走出空库（4785ce29e 那条降级路已删）
        with tempfile.TemporaryDirectory() as t, patch.object(ow, "WIN", True), patch.object(ow, "LINUX", False), \
                patch.object(ow, "metal_exe", return_value=Path(t) / "no.exe"):
            with self.assertRaises(ow.Fail):
                ow.direct(ow.Run(Path(t) / "o", None), Path(t), "ios", 1, "X")

    def test_failure_classified_as_metal_unavailable(self):
        for why in (self.missing(win=True), self.missing(linux=True)):
            code, _ = errors.classify_failure("direct", None, ["【红】" + why])
            self.assertEqual(code, "metal_unavailable")


class SaidCause(unittest.TestCase):
    def test_vague_code_shows_real_reason(self):
        why = "资源包没带直连库（direct 目录里没有 b-* 库）"
        said, _ = errors.player_words("package_failed", None, ("【红】" + why,))
        self.assertEqual(said, "出包未完成。原因：" + why)

    def test_reason_from_log_red_line(self):
        with tempfile.TemporaryDirectory() as t:
            log = Path(t) / "x.log"
            log.write_text("一行\n🔴 dsh_batch.py 退出码 1：找不到 b-*\n", encoding="utf-8")
            said, _ = errors.player_words("compilation_failed", log)
            self.assertEqual(said, "编译失败。原因：dsh_batch.py 退出码 1：找不到 b-*")

    def test_specific_codes_unchanged_and_long_cut(self):
        said, _ = errors.player_words("metal_unavailable", None, ("随便一句",))
        self.assertEqual(said, "缺少 Metal 组件：编着色器要用的 Metal 组件没装上。")
        said, _ = errors.player_words("package_failed", None, ("长" * 400,))
        self.assertEqual(said, "出包未完成。原因：" + "长" * 300 + "…")
        said, _ = errors.player_words("package_failed")
        self.assertEqual(said, "出包未完成。")   # 没有原因原文：不编


class Contract(JobCase):
    def test_without_shaders_gone(self):
        # 契约里没有 withoutShaders；旧启动器带了也不再换成任何放行环境
        import json
        schema = json.loads((ROOT / "pack/contracts/job-request.v1.schema.json").read_text(encoding="utf-8"))
        self.assertNotIn("withoutShaders", schema["properties"])
        from core import Context
        env = Context(self.request | dict(taskId="mr-ipa", operation="ipa", gameId="0100000000010000", withoutShaders=True)).env()
        self.assertNotIn("S2A_NO_SHADER_LIB_OK", env)

if __name__ == "__main__":
    unittest.main()
