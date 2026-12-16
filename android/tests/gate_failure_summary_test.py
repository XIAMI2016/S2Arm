#!/usr/bin/env python3
"""Failure summaries must identify the failing child, not earlier red controls."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
HELPER = ROOT / 'android/tools/gate_step.sh'


class GateFailureSummaryTest(unittest.TestCase):
    def run_steps(self, failing):
        script = r'''set -euo pipefail
source "$1"
s2a_gate_init
trap 's2a_gate_finish $?' EXIT
s2a_gate_step bash -c 'echo "【红】earlier expected negative control"; exit 0'
s2a_gate_step bash -c "$2"
'''
        # 夹具里先跑一个按设计打【红】的负对照子项：这段运行期包进负对照标记（tools/test_wired_lint.py），判定在段外
        print('【负对照开始】', flush=True)
        try:
            return subprocess.run(['bash', '-c', script, 'fixture', str(HELPER), failing],
                                  text=True, capture_output=True)
        finally:
            print('【负对照结束】', flush=True)

    def test_first_red_of_failing_child_is_final_line_and_rc_is_preserved(self):
        result = self.run_steps('echo "【红】actual failing child" >&2; echo "【红】later detail"; echo "success-looking output"; exit 7')
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertEqual(result.stderr.splitlines()[-1], '【红】actual failing child')
        self.assertIn('earlier expected negative control', result.stdout)
        self.assertIn('success-looking output', result.stdout)

    def run_many(self, marker, env=None):
        # 12-02 跑完全部再汇总：两个失败子项之后还有一个成功子项，期望按构造手写——后面的照跑、两段证据都留、退出码取第一个失败子项
        script = r"""set -euo pipefail
source "$1"
s2a_gate_init
trap 's2a_gate_finish $?' EXIT
s2a_gate_step bash -c 'echo "【红】first failing child"; for i in $(seq 1 250); do echo "first line $i"; done; exit 7'
s2a_gate_step bash -c 'echo "【红】second failing child"; exit 3'
s2a_gate_step bash -c "touch $2"
"""
        return subprocess.run(['bash', '-c', script, 'fixture', str(HELPER), str(marker)], text=True, capture_output=True,
                              env=dict(os.environ, **(env or {})))

    def test_keeps_going_and_keeps_every_red_step_tail(self):
        with tempfile.TemporaryDirectory() as d:
            marker = Path(d) / 'later_step_ran'
            result = self.run_many(marker)
            self.assertEqual(result.returncode, 7, result.stderr)
            self.assertTrue(marker.exists(), '第一个红之后的子项没跑')
            self.assertIn('✗ 子项 bash -c echo "【红】first failing child"', result.stderr)
            self.assertIn('✗ 子项 bash -c echo "【红】second failing child"', result.stderr)
            self.assertEqual(result.stderr.count('【子项输出末 200 行开始】'), 2)
            self.assertIn('first line 250', result.stderr)
            self.assertNotIn('first line 50\n', result.stderr)   # 只留末 200 行：第 51 行起

    def test_stop_first_restores_old_behaviour(self):
        with tempfile.TemporaryDirectory() as d:
            marker = Path(d) / 'later_step_ran'
            result = self.run_many(marker, {'S2A_GATE_STOP_FIRST': '1'})
            self.assertEqual(result.returncode, 7, result.stderr)
            self.assertFalse(marker.exists())
            self.assertNotIn('second failing child', result.stderr)

    def test_unmarked_failure_stays_red_and_includes_child_rc(self):
        result = self.run_steps('echo "compiler failed" >&2; exit 9')
        self.assertEqual(result.returncode, 9, result.stderr)
        self.assertIn('rc=9', result.stderr.splitlines()[-1])
        self.assertIn('compiler failed', result.stderr.splitlines()[-1])

    def test_failing_child_overrides_earlier_informational_note(self):
        # 11-07 gate-host：先有一条「仅 Linux 未运行」说明，之后视频工厂合同那一步 rc=75；摘要必须是 rc=75 那一步，不是说明
        script = r'''set -euo pipefail
source "$1"
s2a_gate_init
trap 's2a_gate_finish $?' EXIT
s2a_gate_note "W2 dispatch snapshot / record chain：未运行（仅 Linux 主机 libvulkan.so.1 组件测试）"
s2a_gate_step bash -c 'echo "PASS earlier"; echo "missing repository-pinned .NET SDK" >&2; exit 75'
s2a_gate_note "later informational note"
'''
        result = subprocess.run(['bash', '-c', script, 'fixture', str(HELPER)], text=True, capture_output=True)
        self.assertEqual(result.returncode, 75, result.stderr)
        last = result.stderr.splitlines()[-1]
        self.assertIn('rc=75', last)
        self.assertIn('missing repository-pinned .NET SDK', last)
        self.assertNotIn('W2 dispatch', last)

    def test_note_alone_before_exit_stays_the_summary(self):
        script = r'''source "$1"; s2a_gate_init; trap 's2a_gate_finish $?' EXIT
s2a_gate_note "🔴 门禁找不到 JDK 17 的 javac"; exit 1'''
        result = subprocess.run(['bash', '-c', script, 'fixture', str(HELPER)], text=True, capture_output=True)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertEqual(result.stderr.splitlines()[-1], '🔴 门禁找不到 JDK 17 的 javac')

    def test_runs_all_and_counts_steps(self):
        # 跑完全部再汇总（12-12）：一步失败、一步没登记子项键都不挡后面的步；汇总行报跑了几步、红几步，退出码取第一个失败子项的
        import tempfile, os
        with tempfile.TemporaryDirectory() as d:
            tsv = os.path.join(d, 'k.tsv')
            open(tsv, 'w').write('rule\tapp\tstep_ok\nrule\tapp\tstep_bad\n')
            script = ('set -euo pipefail; repo_dir=/nonexist; out=/nonexist2; source "$1"; s2a_gate_init; trap \'s2a_gate_finish $?\' EXIT; '
                      's2a_gate_keys_init "$2"; '
                      's2a_gate_step bash -c "echo step_ok"; s2a_gate_step bash -c "echo step_bad; exit 3"; '
                      's2a_gate_step bash -c "echo unreg_ran"; s2a_gate_step bash -c "echo step_ok again"')
            r = subprocess.run(['bash', '-c', script, 'fixture', str(HELPER), tsv], text=True, capture_output=True)
            self.assertEqual(r.returncode, 3, r.stderr)
            self.assertIn('unreg_ran', r.stdout)
            self.assertIn('step_ok again', r.stdout)
            self.assertIn('安卓单测汇总：跑了 4 步，红 2 步（退出码 3）', r.stdout)
            self.assertIn('✗ 子项键没登记：bash -c echo unreg_ran', r.stderr)
            r = subprocess.run(['bash', '-c', script, 'fixture', str(HELPER), tsv], text=True, capture_output=True,
                               env={**os.environ, 'S2A_GATE_STOP_FIRST': '1'})
            self.assertEqual(r.returncode, 3, r.stderr)
            self.assertNotIn('unreg_ran', r.stdout)
            self.assertIn('安卓单测汇总：跑了 2 步，红 1 步（退出码 3）', r.stdout)

    def test_success_has_no_failure_summary(self):
        script = 'set -euo pipefail; source "$1"; s2a_gate_init; trap \'s2a_gate_finish $?\' EXIT; s2a_gate_step bash -c "echo ok"'
        result = subprocess.run(['bash', '-c', script, 'fixture', str(HELPER)], text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        # 成功也打一行射程（跑了几步、红几步），在标准输出；标准错误保持为空
        self.assertEqual(result.stdout.strip().splitlines(), ['ok', '安卓单测汇总：跑了 1 步，红 0 步（退出码 0）'])
        self.assertEqual(result.stderr, '')


if __name__ == '__main__':
    unittest.main()
