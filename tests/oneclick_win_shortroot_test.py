#!/usr/bin/env python3
"""Windows 一键出包 result 事件里的路径换回（诊断#0e3bd5）：python3 tests/oneclick_win_shortroot_test.py
期望按规则写：登记一条短入口 C:\\Data\\A\\AppData\\Local\\S2A\\j\\gkam → 玩家路径 D:\\Lib\\games\\x\\build\\ios，
  Run.ev 写出的 result 里 ipa 路径
  ① 大小写与登记不同（c:\\users\\a\\appdata\\local\\s2a\\j\\GKAM\\pkg\\t.ipa）→ 换成 D:\\Lib\\games\\x\\build\\ios\\pkg\\t.ipa
  ② 分隔符是 /（C:/Data/A/AppData/Local/S2A/j/gkam/pkg/t.ipa）→ 换成 D:\\Lib\\games\\x\\build\\ios/pkg/t.ipa（前缀换回，尾巴原样）
  ③ 写法完全一致 → 照旧换回；文案中间夹着短路径（say）→ 照旧换回
  反证（手工核过，不写成常驻用例：show 后来也改成不分大小写）：把 Run.ev 换回只走 show 的旧实现，① ② 原样留着短路径
④ pack/jobs/ipa.py win_oneclick：回报的 ipa 不存在且还在 \\S2A\\j\\ 下 → 报明确的 Failure，不是 WinError 3 / FileNotFoundError
⑤ 入口目录回退（#2374）：<LOCALAPPDATA>\\S2A\\j 下的联接隔着建不了目录（安全软件 / 沙盒规则）→ 拆掉、改在 <TEMP>\\S2A\\j 建，
  选中的入口目录写进 S2A_SHORT_ENTRY_DIR；两处都不行 → None、S2A_SHORT_ROOTS 不留；show 也认 TEMP 下的残留入口"""
import json, os, sys, tempfile, unittest
from pathlib import Path
from unittest import mock

R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R)); sys.path.insert(0, str(R / "pack/jobs"))
from pack.orch import oneclick_win, shortroot   # noqa: E402

SHORT = r"C:\Data\A\AppData\Local\S2A\j\gkam"
LONG = r"D:\Lib\games\x\build\ios"


class Ev(unittest.TestCase):
    def ev(self, **kw):
        with tempfile.TemporaryDirectory() as d, mock.patch.dict(os.environ, {shortroot.ENV: f"{LONG}\t{SHORT}"}):
            ev = Path(d) / "ev.jsonl"
            run = oneclick_win.Run(Path(d) / "out", str(ev))
            run.ev("result", **kw); run.evf.close(); run.timing.close()
            return json.loads(ev.read_text(encoding="utf-8").splitlines()[-1])

    def test_case_mismatch(self):
        self.assertEqual(self.ev(ipa=r"c:\data\a\appdata\local\s2a\j\GKAM\pkg\t.ipa")["ipa"], LONG + r"\pkg\t.ipa")

    def test_slash_mismatch(self):
        self.assertEqual(self.ev(ipa="C:/Data/A/AppData/Local/S2A/j/gkam/pkg/t.ipa")["ipa"], LONG + "/pkg/t.ipa")

    def test_exact_and_text(self):
        self.assertEqual(self.ev(ipa=SHORT + r"\pkg\t.ipa")["ipa"], LONG + r"\pkg\t.ipa")
        self.assertEqual(self.ev(msg=f"出到 {SHORT}\\pkg\\t.ipa 了")["msg"], f"出到 {LONG}\\pkg\\t.ipa 了")


class Copy(unittest.TestCase):
    def test_lost_short_path_is_clear_failure(self):
        import ipa as ipamod
        from core import Failure
        with tempfile.TemporaryDirectory() as d:
            out = Path(d); ev = out / "ev.jsonl"
            ev.write_text(json.dumps({"ev": "result", "ok": True, "ipa": r"C:\Data\A\AppData\Local\S2A\j\gkam\pkg\t.ipa", "pack": r"C:\x"}) + "\n", encoding="utf-8")
            c = mock.Mock(); c.keys = out / "k"; c.engine = out
            with mock.patch.object(ipamod, "bundled_shell", lambda c: "shell"):
                with self.assertRaises(Failure) as e:
                    ipamod.win_oneclick(c, "oneclick", "ex", out / "fonts", out, ev, out / "log", {}, None)
            self.assertIn("短路径入口", str(e.exception))


class EntryFallback(unittest.TestCase):
    ENV = {"LOCALAPPDATA": r"C:\U\AppData\Local", "TEMP": r"C:\U\AppData\Local\Temp"}
    FIRST, SECOND = r"C:\U\AppData\Local\S2A\j", r"C:\U\AppData\Local\Temp\S2A\j"
    DEEP = "D:\\" + "x" * 120   # 够长，needed() 要短入口

    def test_candidates(self):
        self.assertEqual(shortroot.entry_dirs(self.ENV), [self.FIRST, self.SECOND])
        self.assertEqual(shortroot.entry_dirs({"LOCALAPPDATA": r"C:\A", "TEMP": r"c:\a"}), [r"C:\A\S2A\j"])   # 同一目录（不分大小写）只试一次
        self.assertEqual(shortroot.entry_dirs({"LOCALAPPDATA": r"C:\A"}), [r"C:\A\S2A\j"])
        self.assertEqual(shortroot.entry_dirs({"TEMP": r"C:\T"}), [r"C:\T\S2A\j"])
        self.assertEqual(shortroot.entry_dir({**self.ENV, shortroot.ENTRY_ENV: self.SECOND}), self.SECOND)

    def run_enter(self, usable_roots):
        made, removed = [], []
        def enter_at(root, full):
            link = root + "\\abcd"
            made.append(link)
            os.environ[shortroot.ENV] = f"{full[0]}\t{link}"
            return {full[0]: link}, [link]
        env = {k: v for k, v in os.environ.items() if k not in (shortroot.ENV, shortroot.ENTRY_ENV)}
        env.update(self.ENV)
        with mock.patch.dict(os.environ, env, clear=True), \
                mock.patch.object(shortroot, "_enter_at", enter_at), \
                mock.patch.object(shortroot, "_usable", lambda link: any(link.startswith(r) for r in usable_roots)), \
                mock.patch.object(shortroot, "remove_entry", removed.append), \
                mock.patch.object(shortroot.atexit, "register", lambda *a: None):
            got = shortroot.enter(self.DEEP)
            return got, made, removed, os.environ.get(shortroot.ENTRY_ENV), os.environ.get(shortroot.ENV)

    def test_first_entry_usable(self):
        got, made, removed, entry, _ = self.run_enter([self.FIRST])
        self.assertEqual(got, {self.DEEP: self.FIRST + "\\abcd"})
        self.assertEqual((made, removed, entry), ([self.FIRST + "\\abcd"], [], self.FIRST))

    def test_falls_back_to_temp(self):
        got, made, removed, entry, table = self.run_enter([self.SECOND])
        self.assertEqual(got, {self.DEEP: self.SECOND + "\\abcd"})
        self.assertEqual(made, [self.FIRST + "\\abcd", self.SECOND + "\\abcd"])
        self.assertEqual(removed, [self.FIRST + "\\abcd"])   # 用不了的那个入口拆掉
        self.assertEqual(entry, self.SECOND)
        self.assertEqual(table, f"{self.DEEP}\t{self.SECOND}\\abcd")

    def test_none_usable_long_paths(self):
        got, made, removed, entry, table = self.run_enter([])
        self.assertIsNone(got)
        self.assertEqual(removed, made)
        self.assertIsNone(entry); self.assertIsNone(table)

    def test_show_knows_temp_entry(self):
        link = self.SECOND + "\\gkam"
        env = {k: v for k, v in os.environ.items() if k not in (shortroot.ENV, shortroot.ENTRY_ENV)}
        env.update(self.ENV)
        with mock.patch.dict(os.environ, env, clear=True):
            got = shortroot.show(link + r"\pkg\t.apk", readlink=lambda p: "\\\\?\\" + LONG if p.lower() == link.lower() else p)
        self.assertEqual(got, LONG + r"\pkg\t.apk")


class SweepEveryRoot(unittest.TestCase):
    """退到 TEMP 建的入口，崩溃残留也要被启动器空闲清扫扫到（sweep 不给 root 时扫所有候选入口目录）。
    入口目录打桩成两个本机临时目录：候选清单本身（缺省 + TEMP）由 test_candidates 覆盖，这里只看 sweep 的射程"""

    def roots(self):
        local, temp = tempfile.TemporaryDirectory(), tempfile.TemporaryDirectory()
        for d in (local, temp):
            self.addCleanup(d.cleanup)
        return local.name, temp.name

    def test_default_sweep_covers_temp_root(self):
        first, second = self.roots()
        Path(first, "dead.pid").write_text("111")
        Path(second, "dead.pid").write_text("111")
        with mock.patch.object(shortroot, "entry_dirs", lambda env=None: [first, second]):
            self.assertEqual(shortroot.sweep(alive=lambda pid: False), 2)
        self.assertFalse(os.path.exists(os.path.join(first, "dead.pid")))
        self.assertFalse(os.path.exists(os.path.join(second, "dead.pid")))   # TEMP 位置的残也要扫

    def test_default_sweep_keeps_live_temp_entry(self):
        _, second = self.roots()
        Path(second, "live.pid").write_text("222")
        with mock.patch.object(shortroot, "entry_dirs", lambda env=None: [second]):
            self.assertEqual(shortroot.sweep(alive=lambda pid: pid == 222), 0)
        self.assertTrue(os.path.exists(os.path.join(second, "live.pid")))

if __name__ == "__main__":
    unittest.main()
