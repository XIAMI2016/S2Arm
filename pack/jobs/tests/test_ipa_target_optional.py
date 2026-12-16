#!/usr/bin/env python3
"""一包通用（10-30 维护者）：出 iPhone 包不要目标设备（pack/jobs/ipa.py resolve_target）。
   新用例单独成文件（列车线 10-30：公用大测试文件人人往里加，合入时互相冲突）。"""
import unittest
from unittest.mock import patch

from jobcase import JobCase
from core import Failure
import ipa
import target


class DirectTargetOptional(JobCase):

    def test_direct_pack_target_is_optional(self):
        """一包通用（10-30）：不要目标设备；SDK 比目标旧不拦；目标装不了照旧拦"""
        self.c.r.pop("target", None)
        for devices in ([], [dict(gpuArch="applegpu_g17p", os=26), dict(gpuArch="applegpu_g18p", os=27)]):
            with self.subTest(devices=devices), patch.object(target, "connected", return_value=devices):
                self.assertIsNone(ipa.resolve_target(self.c))
        with patch.object(target, "connected", side_effect=target.TargetError("probe broke", code="target_unsupported")):
            self.assertIsNone(ipa.resolve_target(self.c))
        self.c.r["target"] = dict(model="fixture", gpuArch="applegpu_g18p", os=27)
        with patch.object(target, "os_choices", return_value=[26]):
            self.assertEqual(ipa.resolve_target(self.c)["os"], 27)
        self.c.r["target"] = dict(model="fixture", gpuArch="applegpu_g17p", os=17)
        with patch.object(target, "os_choices", return_value=[27]), patch.object(self.c, "diagnostic") as warn:   # 目标装不了也照出包、提醒一句（11-13）
            self.assertEqual(ipa.resolve_target(self.c)["os"], 17)
        self.assertEqual(warn.call_args.kwargs["code"], "target_unsupported")

    def test_unknown_gpu_does_not_block(self):
        """诊断 D-6FTP：玩家的 iPhone19,7 比所用 Xcode 的设备特征库新，前端带来的目标 gpuArch 为空。期望手写：
        不拦、照常出包，交回请求里的目标（地址窗口提示只读 os = 27）"""
        self.c.r["target"] = dict(model="iPhone 4", productType="iPhone19,7", gpuArch="", os=27)
        with patch.object(target, "os_choices", return_value=[26]):
            self.assertEqual(ipa.resolve_target(self.c), dict(model="iPhone 4", productType="iPhone19,7", gpuArch="", os=27))

    def test_target_feeds_pso_pairs(self):
        """随包管线：每台设备真实的「架构:系统大版本」逐对交给出包（S2A_PSO_PAIRS），不做全组合；期望手写（对 pack/pso_targets.tsv：iOS 26 没有 g19p，g9p 不在 27）"""
        self.assertEqual(ipa.pso_env([dict(gpuArch="applegpu_g17p", os=27)]), {"S2A_PSO_PAIRS": "applegpu_g17p:27"})
        self.assertEqual(ipa.pso_env([dict(gpuArch="applegpu_g18p", os=0)]), {"S2A_PSO_PAIRS": "applegpu_g18p"})
        self.assertEqual(ipa.pso_env([dict(gpuArch="", os=27)]), {})
        self.assertEqual(ipa.pso_env([]), {})
        devs = [dict(gpuArch="applegpu_g19p", os=27), dict(gpuArch="applegpu_g16p", os=26), dict(gpuArch="applegpu_g19p", os=27),
                dict(gpuArch="applegpu_g18p", os=27), dict(gpuArch="applegpu_g18p", os=26), dict(gpuArch="applegpu_g19p", os=26), dict(gpuArch="applegpu_g9p", os=27)]
        self.assertEqual(ipa.pso_env(devs), {"S2A_PSO_PAIRS": "applegpu_g19p:27 applegpu_g16p:26 applegpu_g18p:27 applegpu_g18p:26"})

    def test_pso_targets_without_selection(self):
        """九成玩家包 0 份随包管线（12-02）：没选设备、配对过几台时原先整段跳过。改后：选了 / 恰好一台 → 那台；
        否则 = 这台电脑配对过的全部认得出 GPU 的设备（另报认不出的台数）；一台都没有 → 常见机型表。期望手写"""
        one = dict(gpuArch="applegpu_g18p", os=27)
        p = patch.object(ipa, "LINUX", False); p.start(); self.addCleanup(p.stop)   # 读配对过的设备是 Mac 那条（devicectl）：跑在 Linux 开发机上也按 Mac 核
        with patch.object(target, "connected", side_effect=AssertionError("选了就不该再查")):
            self.assertEqual(ipa.pso_targets(self.c, one), ([one], 0, "selected"))
        devs = [dict(udid="A", gpuArch="applegpu_g19p", os=27), dict(udid="B", gpuArch="", os=27), dict(udid="C", gpuArch="applegpu_g16p", os=26)]
        dflt = [dict(gpuArch="applegpu_g19p", os=27, model="A20"), dict(gpuArch="applegpu_g18p", os=27, model="A19")]
        with patch.object(ipa, "default_pairs", return_value=dflt):
            with patch.object(target, "connected", return_value=devs):
                self.assertEqual(ipa.pso_targets(self.c, None), ([devs[0], devs[2]], 1, "paired"))
                self.assertEqual(ipa.pso_targets(self.c, dict(gpuArch="", os=27)), ([devs[0], devs[2]], 1, "paired"))
            with patch.object(target, "connected", return_value=[devs[1]]):   # 配对过的都认不出 → 常见机型表，认不出的台数照报
                self.assertEqual(ipa.pso_targets(self.c, None), (dflt, 1, "default"))
            with patch.object(target, "connected", side_effect=target.TargetError("probe broke")):
                self.assertEqual(ipa.pso_targets(self.c, None), (dflt, 0, "default"))
        with patch.object(ipa, "default_pairs", return_value=[]), patch.object(target, "connected", return_value=[]):
            self.assertEqual(ipa.pso_targets(self.c, None), ([], 0, ""))

    def test_default_pairs_table_parses(self):
        """随引擎的常见机型表能读出、每行架构在目标表里出得了（不然 archs.py 整段报红）"""
        from archs import target_table
        rows, table = ipa.default_pairs(), target_table()
        self.assertTrue(rows)
        for r in rows:
            self.assertEqual(table.get(("ios", r["os"], r["gpuArch"]), (0, "缺"))[1], "", r)

    def test_base_pipelines_note(self):
        """包里有 Metal 直连库、却一份随包基础管线都没有 → 完成页明说没带上和原因；有管线 / 没库 / 运行时现编空库 → 不说。期望手写"""
        root = self.root / "bproot"; d = root / "shaders/direct"
        (d / "b-0123456789ab").mkdir(parents=True); (d / "b-0123456789ab/lib.idx").write_bytes(b"x")
        cases = [([], 0, "这款没带上随包管线：导出时没选要装的设备，这台电脑也没连过 iPhone / iPad"),
                 ([], 2, "这款没带上随包管线：电脑上的 Xcode 认不出要装的设备的 GPU，请把 Xcode 更新到最新版"),
                 ([dict(gpuArch="applegpu_g18p", os=27)], 0, "这款没带上随包管线：出包时没编成")]
        for tgts, unknown, want in cases:
            with self.subTest(want=want), patch.object(self.c, "diagnostic") as diag:
                ipa.base_pipelines_note(self.c, root, tgts, unknown)
                diag.assert_called_once_with(want, code="base_pipelines_missing", severity="warning")
        (d / "pipelines.ios27").mkdir(); (d / "pipelines.ios27/pabc.mtl4archive.lzfse").write_bytes(b"x")
        with patch.object(self.c, "diagnostic") as diag:
            ipa.base_pipelines_note(self.c, root, [], 0, "paired"); diag.assert_not_called()
        with patch.object(self.c, "diagnostic") as diag:   # 按常见机型表出的：明说出了哪几款
            ipa.base_pipelines_note(self.c, root, [dict(gpuArch="applegpu_g19p", os=27, model="A20"), dict(gpuArch="applegpu_g18p", os=27, model="A19"),   # 只出了 27 那份：只列 27
                                                   dict(gpuArch="applegpu_g18p", os=26, model="A19")], 0, "default")
            self.assertEqual([x.args[0] for x in diag.call_args_list],   # 要了 26、只出了 27：先明说 26 没编成，再列出了的
                             ["这次没带上 iOS 26 的随包管线：出包时没编成", "随包管线按常见机型出了：iOS 27: A20, A19；你的设备不在其中的话，首次遇到的画面会现编"])
        # Windows 出包机：要 iOS 27、26 两份，工具只出得了 26（Windows 出包机 32023.850，12-02）→ 明说缺 iOS 27；默认表那句只列出了的 26
        #   （出包阶段在计数行末尾记 tool）；同样缺 27、没记 tool（12-13 路径带空格、支支没编成）→ 说没编成，不赖工具版本
        (d / "pipelines.ios27/pabc.mtl4archive.lzfse").unlink(); (d / "pipelines.ios26").mkdir(); (d / "pipelines.ios26/pabc.mtl4archive").write_bytes(b"x")
        with patch.object(self.c, "diagnostic") as diag:
            ipa.base_pipelines_note(self.c, root, [dict(gpuArch="applegpu_g18p", os=27), dict(gpuArch="applegpu_g18p", os=26)], 0, "paired", win=True)
            diag.assert_called_once_with("这次没带上 iOS 27 的随包管线：出包时没编成", code="base_pipelines_missing", severity="warning")
        (root / ".stage_direct_cpso.count").write_text("pipelines.ios27\t0\t0\ttool\n")
        with patch.object(self.c, "diagnostic") as diag:
            ipa.base_pipelines_note(self.c, root, [dict(gpuArch="applegpu_g19p", os=27, model="A20"), dict(gpuArch="applegpu_g18p", os=26, model="A19")], 0, "default", win=True)
            self.assertEqual([x.args[0] for x in diag.call_args_list],
                             ["这次没带上 iOS 27 的随包管线：这台电脑的 Metal 开发工具版本不支持",
                              "随包管线按常见机型出了：iOS 26: A19；你的设备不在其中的话，首次遇到的画面会现编"])
        (root / ".stage_direct_cpso.count").unlink()
        with patch.object(self.c, "diagnostic") as diag:   # Mac 上要的都出了：不说
            ipa.base_pipelines_note(self.c, root, [dict(gpuArch="applegpu_g18p", os=26, model="A19")], 0, "paired", win=False); diag.assert_not_called()
        with patch.object(self.c, "diagnostic") as diag:   # Mac 上要 27、26，只出了 26：明说 27 没编成
            ipa.base_pipelines_note(self.c, root, [dict(gpuArch="applegpu_g18p", os=27), dict(gpuArch="applegpu_g18p", os=26)], 0, "paired", win=False)
            diag.assert_called_once_with("这次没带上 iOS 27 的随包管线：出包时没编成", code="base_pipelines_missing", severity="warning")
        (d / "pipelines.ios26/pabc.mtl4archive").unlink(); (d / "runtime_only.txt").write_text("空库\n")
        with patch.object(self.c, "diagnostic") as diag:
            ipa.base_pipelines_note(self.c, root, [], 0); diag.assert_not_called()
        empty = self.root / "vk"; (empty / "shaders/direct/b-0123456789ab-vk").mkdir(parents=True); (empty / "shaders/direct/b-0123456789ab-vk/lib.idx").write_bytes(b"x")
        with patch.object(self.c, "diagnostic") as diag:
            ipa.base_pipelines_note(self.c, empty, [], 0); diag.assert_not_called()

    def test_base_pipelines_partial(self):
        """出了但没出全（出包阶段在产物根写 .stage_direct_cpso.count「目录名 \t 出 \t 共」，base_pipelines.py --count）→ 完成页明说「只出了一部分」带各大版本 x / y；
        出全 / 计数文件读不出 → 不说。12-09 一款 23 对只出 2 对，原先包里有就不提。期望手写"""
        root = self.root / "bppart"; d = root / "shaders/direct"
        (d / "b-0123456789ab").mkdir(parents=True); (d / "b-0123456789ab/lib.idx").write_bytes(b"x")
        for v in ("ios27", "ios26"):
            (d / f"pipelines.{v}").mkdir(); (d / f"pipelines.{v}/pabc.mtl4archive").write_bytes(b"x")
        tg = [dict(gpuArch="applegpu_g18p", os=27), dict(gpuArch="applegpu_g18p", os=26)]
        cnt = root / ".stage_direct_cpso.count"; cnt.write_text("pipelines.ios27\t2\t23\npipelines.ios26\t23\t23\n")
        with patch.object(self.c, "diagnostic") as diag:
            ipa.base_pipelines_note(self.c, root, tg, 0, "paired", win=False)
            diag.assert_called_once_with("这次随包管线只出了一部分（iOS 27: 2 / 23），没编成的画面第一次遇到要手机现编", code="base_pipelines_partial", severity="warning")
        cnt.write_text("pipelines.ios27\t2\t23\npipelines.ios26\t5\t9\n")
        with patch.object(self.c, "diagnostic") as diag:   # 两个大版本都缺：按目录名排序列出
            ipa.base_pipelines_note(self.c, root, tg, 0, "paired", win=False)
            diag.assert_called_once_with("这次随包管线只出了一部分（iOS 26: 5 / 9 · iOS 27: 2 / 23），没编成的画面第一次遇到要手机现编", code="base_pipelines_partial", severity="warning")
        # 计划就是 0 对（12-13 一款 Windows / Linux 都 0 对，原先说成「Metal 开发工具版本不支持」）：什么都没失败，不说；真没编成的大版本照说
        for v in ("ios27", "ios26"): (d / f"pipelines.{v}/pabc.mtl4archive").unlink()
        cnt.write_text("pipelines.ios27\t0\t0\npipelines.ios26\t0\t0\n")
        for win in (True, False):
            with patch.object(self.c, "diagnostic") as diag:
                self.assertIsNone(ipa.base_pipelines_note(self.c, root, tg, 0, "paired", win=win)); diag.assert_not_called()
        cnt.write_text("pipelines.ios27\t0\t7\npipelines.ios26\t0\t0\n")
        with patch.object(self.c, "diagnostic") as diag:
            ipa.base_pipelines_note(self.c, root, tg, 0, "paired", win=True)
            diag.assert_called_once_with("这次没带上 iOS 27 的随包管线：出包时没编成", code="base_pipelines_missing", severity="warning")
        cnt.write_text("pipelines.ios27\t0\t0\ttool\npipelines.ios26\t0\t7\n")   # 一个工具不认、一个没编成：各说各的
        with patch.object(self.c, "diagnostic") as diag:
            ipa.base_pipelines_note(self.c, root, tg, 0, "paired", win=True)
            self.assertEqual([x.args[0] for x in diag.call_args_list],
                             ["这次没带上 iOS 27 的随包管线：这台电脑的 Metal 开发工具版本不支持", "这次没带上 iOS 26 的随包管线：出包时没编成"])
        for v in ("ios27", "ios26"): (d / f"pipelines.{v}/pabc.mtl4archive").write_bytes(b"x")
        cnt.write_text("pipelines.ios27\t23\t23\npipelines.ios26\t坏\n")
        with patch.object(self.c, "diagnostic") as diag:   # 出全的、读不出的：不说
            ipa.base_pipelines_note(self.c, root, tg, 0, "paired", win=False); diag.assert_not_called()

class OfflineShadersEmpty(unittest.TestCase):
    """D-82RV：Vulkan / OpenGL 款离线表只有表头 → 完成页两句（没预编、会边玩边编）；有一支、或有 keys.tsv → 不提"""

    def notes(self, **files):
        import tempfile
        from pathlib import Path
        with tempfile.TemporaryDirectory() as t:
            for n, body in files.items():
                p = Path(t) / n.replace("__", "/").replace("_tsv", ".tsv"); p.parent.mkdir(parents=True, exist_ok=True); p.write_text(body, encoding="utf-8")
            return ipa.no_pipelines_notes(t)

    def test_header_only(self):
        for n in ("vk__vk_shaders_tsv", "gl__gl_shaders_tsv"):
            got = self.notes(**{n: "# s2arm-lib 2\n"})
            self.assertEqual(len(got), 2, n); self.assertIn("没能在出包时预编", got[0]); self.assertIn("边玩边编", got[1])

    def test_has_shaders(self):
        self.assertEqual(self.notes(vk__vk_shaders_tsv="# s2arm-lib 2\n0011223344556677\tvertex\n"), [])
        self.assertEqual(self.notes(vk__vk_shaders_tsv="# s2arm-lib 2\n", keys_tsv="0011223344556677\n"), [])
        self.assertEqual(self.notes(), [])


if __name__ == "__main__":
    unittest.main()
