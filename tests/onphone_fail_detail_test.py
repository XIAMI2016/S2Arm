#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：pack/onphone/shader_build.py
"""手机出包段 7 出库失败要带原因原文：python3 tests/onphone_fail_detail_test.py（不到 1 秒，不要原生库）
  12-12 iPhone 实机：一款 2.8 万着色器的大型 3D 游戏段 7 只报「出库失败，退出码 1」，原因原文进了作业目录里没人读的 build.err，作业目录一删就没了。
  期望手写：
  ① 本段 stdout 文件里有 direct_lib 报红行与 dsh 的 [RED] 异常行 → fail_detail 取最后一条，接成「：<原文>」；自己那句「出库失败，退出码」不算
  ② 没有报红行 → 空（不拿普通进度行冒充原因）
  ③ stdout 不是文件（没 name）、工作日志不存在 → 空、不抛
  ④ dsh 原生入口的错误流与标准输出写同一份（_dsh 里 err = log），报红读的日志末尾里才有异常原文
  反证：改前没有 fail_detail（① 取不到），_dsh 的 err 是单独的 build.err（④ 不通）"""
import io
import os
from pathlib import Path
import sys
import tempfile
import unittest

H = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(H / "pack/onphone"))
sys.path.insert(0, str(H))
import shader_build as S  # noqa: E402


class FailDetail(unittest.TestCase):
    def setUp(self):
        self.t = Path(tempfile.mkdtemp(prefix="fail detail "))
        self.old = sys.stdout

    def tearDown(self):
        sys.stdout = self.old

    def run_with(self, text, work_text=None):
        p = self.t / "shader_build.log"; p.write_text(text, encoding="utf-8")
        w = self.t / "work.log"
        if work_text is not None: w.write_text(work_text, encoding="utf-8")
        with open(p, "a", encoding="utf-8") as f:
            sys.stdout = f
            try: return S.fail_detail(str(w))
            finally: sys.stdout = self.old

    def test_last_red_line(self):   # ①
        got = self.run_with("[着色器出库] D 路可用\n[直连库] 翻译与收尾 70%\n🔴 直连库出库失败：dsh_batch 退出码 1：[RED] 直连出库出错：OutOfMemoryException：x（托管堆 2170 MB / 硬上限 2176 MB）\n[着色器出库] 🔴 出库失败，退出码 1\n")
        self.assertEqual(got, "：🔴 直连库出库失败：dsh_batch 退出码 1：[RED] 直连出库出错：OutOfMemoryException：x（托管堆 2170 MB / 硬上限 2176 MB）")

    def test_red_from_work_log(self):   # ①（工作日志里的【红】也算，取全部来源里最后一条）
        self.assertEqual(self.run_with("进度 50%\n", "【红】库段写不出：盘满\n"), "：【红】库段写不出：盘满")

    def test_no_red(self):   # ②
        self.assertEqual(self.run_with("[直连库] 翻译与收尾 70%\n[着色器出库] 🔴 出库失败，退出码 1\n"), "")

    def test_no_file(self):   # ③
        sys.stdout = io.StringIO()
        try: self.assertEqual(S.fail_detail(str(self.t / "none.log")), "")
        finally: sys.stdout = self.old

    def test_err_same_as_log(self):   # ④
        src = (H / "pack/onphone/shader_build.py").read_text(encoding="utf-8")
        body = src.split("def _dsh(", 1)[1].split("\n    def ", 1)[0]
        self.assertIn("err = log", body)
        self.assertNotIn('"build.err"', body)


if __name__ == "__main__":
    unittest.main(verbosity=1)
