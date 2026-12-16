"""一键出包逐行输出 → 里程碑（pack/jobs/milestones.py OneclickLines：打 iPhone 包、出安卓包共用，最后一段 id 是参数）。
样例行照 pack/oneclick/oneclick.sh 的 t() 格式（「[时刻] 文本」）与 pack/orch/oneclick_win.py 的步开头 / 收尾行手写；
期望段序按「Mac：④ 刷新 → 准备资源，直连临时版本 → 编译着色器库，最后一段标志行 → 最后一段；Windows：按步名表」手写，不跑被测逻辑推。"""
import os
from pathlib import Path
import re
import tempfile
import threading
import time
import types
import unittest
from unittest import mock

import jobcase  # noqa: F401  按其他 pack/jobs 单测的做法先导入，设好模块路径

import milestones as ms

ONECLICK_SH = Path(__file__).resolve().parents[2] / "oneclick" / "oneclick.sh"
ANALYZE = [] if os.name == "nt" else ["analyze"]   # Windows 的计划没有分析画面（plan 去掉，见 milestones.plan）

MAC_HEAD = [
    "[12:00:00] ① 认出：合成游戏（1.0.0，程序号 0100000000ABCDEF，款 合成款）；单本体；输出 /out",
    "[12:00:01] ▶ 播种开始",
    "[12:00:02] ④ 播种：合成款@oc-1",
    "[12:00:02]    播种完成，用时 1 秒",
    "[12:00:02] ▶ 刷新各阶段开始",
    "[12:00:02] ④ 刷新各阶段（改写 / 系统数据 / 宽屏界面布局 / 追加内容 / RomFS 索引 / 直连配置推导 / 抽取 / 直连库；首次几分钟到十几分钟）…",
]
MAC_ANDROID_TAIL = [
    "[12:05:00]    🟢 合成款 Android 共享资源已刷新：合成款@r-2",
    "[12:05:00] ④ 安卓出包（改写模块、资源包）…",
    "[12:05:00]    刷新各阶段完成，用时 4 分 58 秒",
    "[12:05:00] ▶ 安卓出包开始",
    "[12:06:00] 🟢 完成：程序 /out/android-delivery/program + 资源包 /out/android-delivery/pack",
]
MAC_IOS_TAIL = [
    "[12:05:00]    🟢 合成款 直连库已刷新",
    "[12:05:00] ▶ 出包开始",
    "[12:05:00] ④ 出包（编 App、adhoc 签名、资源包）…",
    "[12:09:00] 🟢 完成：合成款.ipa",
]


def win_android_lines(direct_profile_rc=0, direct_rc=0, chain=True):
    """oneclick_win --target android 的步序（每步开头行 + 收尾行）；rc 非 0 的收尾行带「（rc=N）」；chain=False：直连链整段没跑"""
    steps = [("编 nx_unpack", 0), ("认游戏", 0), ("解包", 0), ("直连版本旁注", 0), ("判游戏解码器", 0), ("判运行时 GLSLC", 0),
             ("播种", 0), ("安卓轻阶段", 0)]
    if chain:
        steps.append(("安卓 direct_profile", direct_profile_rc))
        if direct_profile_rc == 0:
            steps.append(("抽取 + 直连库", direct_rc))
    steps += [("组工作根", 0), ("安卓出包", 0)]
    out = []
    for name, rc in steps:
        out.append(f"[10:00:00] 开始：{name}")
        out.append(f"[10:00:09] {name}：9.0 秒" + (f"（rc={rc}）" if rc else ""))
    return out


class Recorder:
    """假作业上下文：发计划后按顺序记下进过的段（ms.enter 的第二个参数）"""
    def __init__(self, test, kind):
        tmp = tempfile.TemporaryDirectory()
        test.addCleanup(tmp.cleanup)
        self.c = types.SimpleNamespace(guard=threading.RLock(), r={}, private=Path(tmp.name), milestone=None,
                                       begin=lambda *a: None, emit=lambda *a, **k: None)
        self.base = Path(tmp.name)
        ms.plan(self.c, 1.0, kind)
        patcher = mock.patch.object(ms, "enter", wraps=ms.enter)
        self.enter = patcher.start()
        test.addCleanup(patcher.stop)

    def entered(self):
        return [call.args[1] for call in self.enter.call_args_list]


def wait_for(c, mid, seconds=60):   # 防挂死上限，不是判据（12-07：原 6 秒等每秒一次的观察者，门禁机停顿时假红）
    end = time.monotonic() + seconds
    while time.monotonic() < end and getattr(c, "milestone", None) != mid:
        time.sleep(0.05)
    return getattr(c, "milestone", None)


class MacAndroidTests(unittest.TestCase):
    def roots_with_direct_lib(self, base):
        """产物根：安卓刷新已开工配置推导那一组（.refresh/<款>.<进程号>/direct_profile.out）、直连临时版本已出现"""
        roots = base / "roots"
        (roots / ".refresh" / "合成款.42").mkdir(parents=True)
        (roots / ".refresh" / "合成款.42" / "direct_profile.out").write_text("")
        (roots / "合成款@dl-1.tmp").mkdir()
        return roots

    def test_full_sequence_with_direct_lib(self):
        r = Recorder(self, "android_dual")
        lines = ms.OneclickLines(r.c, self.roots_with_direct_lib(r.base), "android")
        try:
            for t in MAC_HEAD:
                lines(t)
            self.assertEqual(lines.kuan, "合成款")
            self.assertEqual(wait_for(r.c, "direct"), "direct")   # 观察者每秒看一次产物根
            for t in MAC_ANDROID_TAIL:
                lines(t)
        finally:
            lines.close()
        self.assertEqual(r.entered(), ["refresh", *ANALYZE, "direct", "android"])

    def test_no_direct_lib_goes_straight_to_android(self):
        # 没有直连库的款（直连链没出库）：准备资源之后直接到打安卓包，不卡在前面、不倒退
        r = Recorder(self, "android_dual")
        lines = ms.OneclickLines(r.c, r.base / "roots", "android")
        try:
            for t in MAC_HEAD + MAC_ANDROID_TAIL:
                lines(t)
        finally:
            lines.close()
        self.assertEqual(r.entered(), ["refresh", "android"])
        self.assertFalse(lines.watcher.t.is_alive(), "最后一段开始时观察者要收掉")

    def test_ios_final_mark_ignored_in_android_mode(self):
        r = Recorder(self, "android_dual")
        lines = ms.OneclickLines(r.c, r.base / "roots", "android")
        try:
            for t in MAC_HEAD + MAC_IOS_TAIL:
                lines(t)
        finally:
            lines.close()
        self.assertEqual(r.entered(), ["refresh"])

    def test_oneclick_sh_prints_android_mark(self):
        """oneclick.sh 安卓分支在安卓出包开工前打这一行开头标志（t "…"），作业层按它进打安卓包；iPhone 的「④ 出包」照旧"""
        src = ONECLICK_SH.read_text(encoding="utf-8")
        android = src[src.index('if [ "$TGT" = android ]; then\n  # 刷新那行'):src.index("lap 安卓出包")]
        said = re.findall(r'\bt "([^"]*)"', android)
        self.assertTrue(any(s.startswith(ms.MAC_FINAL_MARKS["android"]) for s in said), said)
        self.assertIn('t "' + ms.MAC_FINAL_MARKS["ipa"] + "（", src)


class ShadersPartialTests(unittest.TestCase):
    """一路着色器抽取作废时完成页要说（12-13：Windows 一款 115 支只剩 3 支，出包一路绿）"""
    LOG = ("  [抽取] 🟡 S2Arm 抽取没跑成（缺 112 支：PermissionError: [WinError 32] 另一个程序正在使用此文件，进程无法访问。: "
           "'C:\\\\Users\\\\某人\\\\x\\\\s2x\\\\src\\\\p13688.pk'；C:/x/s2x.log），只用直连抽取的结果\n")
    WHY = "缺 112 支：PermissionError: [WinError 32] 另一个程序正在使用此文件，进程无法访问。"

    def test_log_to_completion_page(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[3]))
        from pack.orch import oneclick_win as ow
        self.assertEqual(ow.SHADERS_PARTIAL, ms.SHADERS_PARTIAL)
        with tempfile.TemporaryDirectory() as t:
            run = mock.Mock(out=Path(t)); lib = Path(t) / "direct"; lib.mkdir(); log = Path(t) / "direct_lib.log"
            log.write_text("[抽取] 🟢 8 路\n", encoding="utf-8")
            self.assertEqual(ow.built_lib(run, lib), lib); run.say.assert_not_called()   # 抽取正常：不说
            log.write_text(self.LOG, encoding="utf-8")
            self.assertEqual(ow.built_lib(run, lib), lib)   # 照常交库，不拦出包
            said = run.say.call_args.args[0]
        for kind in ("ipa", "android"):   # iPhone 包、安卓包共用
            c = mock.Mock(); lines = ms.OneclickLines(c, Path("/none"), kind)
            lines(said); lines(said); lines("[10:00:09] 组工作根：9.0 秒".replace("组工作根", "别的"))
            c.diagnostic.assert_called_once_with("有一部分着色器没能提前编好，原因：" + self.WHY, code="direct_partial", severity="warning")


class MacIosUnchangedTests(unittest.TestCase):
    def test_ios_sequence(self):
        r = Recorder(self, "ipa_dual")
        lines = ms.OneclickLines(r.c, r.base / "roots", "ipa")
        try:
            for t in MAC_HEAD + MAC_IOS_TAIL:
                lines(t)
        finally:
            lines.close()
        self.assertEqual(r.entered(), ["refresh", "ipa"])

    def test_ios_watcher_needs_ui_layout_and_aoc(self):
        # iPhone 刷新：追加内容 ‖ 界面布局都收尾才进分析画面；只有追加内容收尾不算（安卓那条 direct_profile.out 的路不改变这一点）
        with tempfile.TemporaryDirectory() as d:
            roots = Path(d)
            run = roots / ".refresh" / "合成款.7"
            run.mkdir(parents=True)
            w = ms.DirectWatcher(types.SimpleNamespace(), roots, "合成款")
            (run / "aoc.rc").write_text("0")
            self.assertFalse(w.assets_done())
            (run / "uilayout.rc").write_text("0")
            self.assertTrue(w.assets_done())
            other = ms.DirectWatcher(types.SimpleNamespace(), roots, "别款")
            self.assertFalse(other.assets_done())


class WinAndroidTests(unittest.TestCase):
    def feed(self, kind, texts, final="android"):
        r = Recorder(self, kind)
        lines = ms.OneclickLines(r.c, r.base / "roots", final)
        seen = []
        for t in texts:
            lines(t)
            seen.append((t, r.c.milestone))
        lines.close()
        return r.entered(), dict(seen)

    def test_full_sequence(self):
        entered, _ = self.feed("android_dual", win_android_lines())
        self.assertEqual(entered, ["refresh", "direct", "android"])

    def test_failed_step_does_not_advance(self):
        texts = win_android_lines(direct_rc=12)
        entered, at = self.feed("android_dual", texts)
        self.assertEqual(at["[10:00:09] 抽取 + 直连库：9.0 秒（rc=12）"], "direct")   # 收尾行失败：停在编译着色器库
        self.assertEqual(entered, ["refresh", "direct", "android"])                    # 黄口径照常出包：组工作根开头才进打安卓包
        texts = win_android_lines(direct_profile_rc=3)
        entered, at = self.feed("android_dual", texts)
        self.assertEqual(at["[10:00:09] 安卓 direct_profile：9.0 秒（rc=3）"], "refresh")
        self.assertEqual(entered, ["refresh", "android"])

    def test_no_direct_chain(self):
        entered, _ = self.feed("android_dual", win_android_lines(chain=False))
        self.assertEqual(entered, ["refresh", "android"])

    def test_ios_windows_sequence_unchanged(self):
        texts = []
        for name in ("解包", "播种", "八个轻阶段", "抽取 + 直连库", "组工作根", "ipa 收尾"):
            texts += [f"[10:00:00] 开始：{name}", f"[10:00:09] {name}：9.0 秒"]
        entered, _ = self.feed("ipa_dual", texts, final="ipa")
        self.assertEqual(entered, ["refresh", "direct", "ipa"])


if __name__ == "__main__":
    unittest.main()
