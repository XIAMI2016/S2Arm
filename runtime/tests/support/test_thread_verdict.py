# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""The real runner rejects contradictory child streams; no Android execution."""
import importlib.util
from pathlib import Path
import subprocess
import sys
import unittest
ROOT=Path(__file__).resolve().parents[3]
spec=importlib.util.spec_from_file_location("thread_runner",ROOT/"android/native/runtime/fault/tests/run_thread.py")
runner=importlib.util.module_from_spec(spec);spec.loader.exec_module(runner)
class Verdict(unittest.TestCase):
    def child(self,body):
        p=subprocess.run([sys.executable,"-c",body],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,timeout=30)
        return runner.valid_output(p.returncode,p.stdout,contains="PASS"),p
    def test_pass(self):
        self.assertTrue(self.child('print("PASS 4096")')[0])
    def test_fail_on_stderr_despite_pass_exit_zero(self):
        ok,p=self.child('import sys;print("PASS 4096");print("FAIL deadline",file=sys.stderr)')
        self.assertEqual(p.returncode,0);self.assertFalse(ok)
    def test_fail_on_stdout(self):
        self.assertFalse(self.child('print("FAIL deadline");print("PASS 4096")')[0])
    def test_nonzero_pass(self):
        self.assertFalse(self.child('print("PASS 4096");raise SystemExit(1)')[0])
    def test_missing_pass(self):
        self.assertFalse(self.child('print("checks=4096")')[0])
class ColimaGone(unittest.TestCase):
    """跑变体时 colima ssh 的回显：程序没跑（没有 S2A_EXIT 标记）且报虚拟机不在 → 环境未就绪；跑了就照常判。"""
    def test_mini_1211_message(self):   # 一台 Mac 门禁机 12-11 04:32:58 的原文
        self.assertTrue(runner.colima_gone('time="2026-12-11T04:32:58-08:00" level=fatal msg="colima not running"\n'))
    def test_is_not_running(self):
        self.assertTrue(runner.colima_gone('time="2026-12-11T04:42:16-08:00" level=fatal msg="colima is not running"\n'))
    def test_program_ran_and_failed(self):   # 虚拟机里程序跑完退 1：是被测代码的结论，不能吞成环境问题
        self.assertFalse(runner.colima_gone('FAIL off_guest is not quiescence\nS2A_EXIT=1\n'))
    def test_marker_wins_over_text(self):   # 程序自己打出这几个字也不算（标记在 = 程序跑完了）
        self.assertFalse(runner.colima_gone('colima not running\nS2A_EXIT=0\n'))
    def test_other_ssh_failure(self):   # 别的 ssh 失败（没标记、但不是虚拟机不在）照旧判红
        self.assertFalse(runner.colima_gone('ssh: connect to host 127.0.0.1 port 54321: Connection refused\n'))
class SshDropped(unittest.TestCase):
    """colima ssh 报 ssh 以 255 退出、没有 S2A_EXIT 标记：连接断了、没有结论（重跑一次）；有标记或别的错照常判。"""
    def test_gate_1214_message(self):   # 12-14 门禁 runtime-host 那次的形状：程序首行已打出，随后 colima 报 255
        self.assertTrue(runner.ssh_dropped('[s2a] 虚拟核：关\ntime="2026-12-14T14:54:02-08:00" level=fatal msg="exit status 255"\n'))
    def test_marker_wins(self):   # 标记在 = 虚拟机里的 sh 跑完了，按真实退出码判
        self.assertFalse(runner.ssh_dropped('level=fatal msg="exit status 255"\nS2A_EXIT=1\n'))
    def test_other_exit_status(self):   # 不是 255（不是 ssh 自己的传输错误）照旧判红
        self.assertFalse(runner.ssh_dropped('time="x" level=fatal msg="exit status 1"\n'))
    def test_connection_refused(self):
        self.assertFalse(runner.ssh_dropped('ssh: connect to host 127.0.0.1 port 54321: Connection refused\n'))
if __name__=="__main__":unittest.main()
