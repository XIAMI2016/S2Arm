"""pid_start：机器满载时 /bin/ps 5 秒没回（12-09 门禁机满载，test_saves 建 Context 时 TimeoutExpired 整例 ERROR）。
期望手写：ps 超时 → 返回空串（与 ps 不许 exec 同一退化：辨陌生人检查跳过），不抛异常；ps 正常 → 原样返回它的输出。"""
import subprocess, sys, unittest
from pathlib import Path
from unittest import mock
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import core


class PidStartTimeout(unittest.TestCase):
    @unittest.skipIf(core.os.name == "nt", "Windows 走 winproc")
    def test_ps_timeout_degrades_to_empty(self):
        with mock.patch.object(core.subprocess, "run", side_effect=subprocess.TimeoutExpired(["/bin/ps"], 5)):
            self.assertEqual(core.pid_start(123), "")

    @unittest.skipIf(core.os.name == "nt", "Windows 走 winproc")
    def test_ps_ok_passthrough(self):
        done = subprocess.CompletedProcess(["/bin/ps"], 0, stdout="Wed Dec  9 18:00:00 2026\n", stderr="")
        with mock.patch.object(core.subprocess, "run", return_value=done):
            self.assertEqual(core.pid_start(123), "Wed Dec  9 18:00:00 2026")


if __name__ == "__main__":
    unittest.main()
