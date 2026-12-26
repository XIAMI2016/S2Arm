#!/usr/bin/env python3
"""随包管线没编成的完整输出（出包阶段两个管线工具的 --fail-log → 产物根 .stage_direct_cpso.fail.log）带进完成页和诊断包（pack/jobs/ipa.py pipeline_failures）。
   12-24 玩家版出包一对 metal-tt 退出 1，读数只剩一行「applegpu-nt command failed」，原因要靠我们的机器复现。期望手写：
   ① 产物根有失败原文 + 计数「2 / 23」：拷成本任务日志 <任务>-pipelines-fail.log（逐字节相同）；「只出了一部分」那条提醒的 logPath 指它、
      「复制错误摘要」的 detail 带着原文两段
   ② 失败原文是空文件 / 没有：不建任务日志，提醒的 logPath 照旧是本任务日志（last_log）
   ③ 诊断包按任务号收日志目录（core.task_of_log）：<任务号>-pipelines-fail.log 认得出是这个任务的
   ④ 只有计算管线没编成（基础管线计数满「23 / 23」，失败原文 2 段计算管线）：完成页恰一句「这次有 2 支计算管线没编成…」，
      logPath 指失败原文；原文只有基础管线段（①）时不出这句"""
import unittest

from jobcase import JobCase
from core import task_of_log
import ipa

TEXT = ("=== 拉取基础管线 0000000000000001 × 0000000000000003（ios 27.0，applegpu_g18p）（metal-tt）：退出 1\n第一行\nerror: applegpu-nt command failed\n\n"
        "=== 计算管线 0000000000000004（ios 27.0，applegpu_g18p；metal-tt）：退出 1\n第二段原文\n\n")


class PipelineFailures(JobCase):

    def root_with(self, name, fail):
        root = self.root / name; d = root / "shaders/direct"
        (d / "b-0123456789ab").mkdir(parents=True); (d / "b-0123456789ab/lib.idx").write_bytes(b"x")
        (d / "pipelines.ios27").mkdir(); (d / "pipelines.ios27/pabc.mtl4archive").write_bytes(b"x")
        (root / ".stage_direct_cpso.count").write_text("pipelines.ios27\t2\t23\n")
        if fail is not None:
            (root / ".stage_direct_cpso.fail.log").write_text(fail, encoding="utf-8")
        return root

    def note(self, root):
        self.c.job["diagnostics"] = []
        ipa.base_pipelines_note(self.c, root, [dict(gpuArch="applegpu_g18p", os=27)], 0, "paired", win=False)
        return [x for x in self.c.job["diagnostics"] if x["code"] == "base_pipelines_partial"]

    def test_completion_page_points_at_failures(self):
        dest = self.c.logs / f"{self.c.task}-pipelines-fail.log"
        got = self.note(self.root_with("fail", TEXT))
        self.assertEqual([x["summary"] for x in got], ["这次有 1 支计算管线没编成，用到它们的画面第一次遇到要手机现编",
                                                     "这次随包管线只出了一部分（iOS 27: 2 / 23），没编成的画面第一次遇到要手机现编"])
        got = got[1:]
        self.assertEqual(dest.read_text(encoding="utf-8"), TEXT)
        self.assertEqual(got[0]["logPath"], str(dest))
        self.assertIn("拉取基础管线 0000000000000001 × 0000000000000003", got[0]["detail"])
        self.assertIn("第二段原文", got[0]["detail"])

    def test_no_failures_no_log(self):
        dest = self.c.logs / f"{self.c.task}-pipelines-fail.log"
        for name, fail in (("empty", ""), ("none", None)):
            with self.subTest(name):
                self.c.last_log = self.c.logs / f"{self.c.task}.log"
                got = self.note(self.root_with(name, fail))
                self.assertFalse(dest.exists())
                self.assertEqual(got[0]["logPath"], str(self.c.last_log))

    def test_compute_only_failures(self):
        cs = ("=== 计算管线 0000000000000004（ios 27.0，applegpu_g18p；metal-tt）：退出 1\n原文一\n\n"
              "=== 计算管线 0000000000000005（ios 27.0，applegpu_g18p；metal-tt）：退出 1\n原文二\n\n")
        root = self.root_with("cs", cs); (root / ".stage_direct_cpso.count").write_text("pipelines.ios27\t23\t23\n")
        self.note(root)
        got = [x for x in self.c.job["diagnostics"] if "计算管线" in x["summary"]]
        self.assertEqual([x["summary"] for x in got], ["这次有 2 支计算管线没编成，用到它们的画面第一次遇到要手机现编"])
        self.assertEqual(got[0]["logPath"], str(self.c.logs / f"{self.c.task}-pipelines-fail.log"))
        self.assertIn("原文二", got[0]["detail"])
        self.note(self.root_with("base_only", TEXT.split("=== 计算管线")[0]))
        self.assertEqual([x for x in self.c.job["diagnostics"] if "计算管线" in x["summary"]], [])

    def test_bundle_owns_it(self):
        task = "0f1e2d3c-4b5a-6978-8796-a5b4c3d2e1f0"
        self.assertEqual(task_of_log(f"{task}-pipelines-fail.log"), task)


if __name__ == "__main__":
    unittest.main()
