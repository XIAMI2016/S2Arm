#!/usr/bin/env python3
"""安卓门禁子步并行（android/tools/gate_step.sh s2a_gate_par_*，12-12）。期望按构造手写：
① 4 个各睡 1 秒的子步、并发 4、键全可并行 → 墙钟 < 2.5 秒（串行要 4 秒），4 个标记都在
② 6 个各睡 1 秒的子步、并发 2 → 同时在跑的最多 2 个，墙钟 ≥ 2.9 秒
③ 同一脚本的两个子步（同道）→ 时间段不重叠
④ 并行里一个子步红（rc 7）：整体退出码 7、它的红行摘要在、别的子步照跑；每个子步的输出整段连续不交错
⑤ GATE_ONLY 混了不可并行的键 → 串行（墙钟 ≥ 3.9 秒）
⑥ test.sh 的样子：子步在子进程里后台起、子进程靠 EXIT trap 等待，外层 gate.sh 汇总 → 外层拿到红与全部标记
⑦ s2a_gate_par_n：峰值 1 MB → min(核, 上限)；峰值 10^9 MB → 1；峰值 0 → 1；核 3 上限 8 → 3"""
import os
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HELPER = ROOT / 'android/tools/gate_step.sh'
HEAD = r'''set -euo pipefail
source "$HELPER"
s2a_gate_init
trap 's2a_gate_finish $?' EXIT
'''


def run(body, env, d):
    t0 = time.monotonic()
    r = subprocess.run(['bash', '-c', HEAD + body], text=True, capture_output=True, cwd=d,
                       env=dict(os.environ, HELPER=str(HELPER), D=d, **env))
    return r, time.monotonic() - t0


def spans(d):
    """每个子步写 <名>.span：「开始 结束」（单调钟，python 写）"""
    out = {}
    for p in Path(d).glob('*.span'):
        a, b = p.read_text().split()
        out[p.stem] = (float(a), float(b))
    return out


SLEEPER = 'import sys, time; a = time.time(); time.sleep(float(sys.argv[2])); b = time.time(); open(sys.argv[1] + ".span", "w").write(f"{a} {b}")'
PAR = {'GATE_ONLY': 'replay', 'S2A_GATE_PAR_KEYS': 'replay'}


class GateStepPar(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp()
        Path(self.d, 'sl.py').write_text(SLEEPER)
        Path(self.d, 'sl2.py').write_text(SLEEPER)

    def steps(self, names, script='sl.py', sec=1):
        return ''.join(f'S2A_GATE_PAR_N=$N s2a_gate_step python3 "$D/{script}" "$D/{n}" {sec}\n' for n in names)

    def per_script(self, names, sec=1):   # 各用各的脚本（同一脚本按设计同道串行，见 ③）
        for x in names:
            Path(self.d, f'sl_{x}.py').write_text(SLEEPER)
        return ''.join(f'S2A_GATE_PAR_N=$N s2a_gate_step python3 "$D/sl_{x}.py" "$D/{x}" {sec}\n' for x in names)

    def test_1_parallel_faster(self):
        r, t = run(self.per_script(['a', 'b', 'c', 'd']), dict(PAR, N='4'), self.d)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(sorted(spans(self.d)), ['a', 'b', 'c', 'd'])
        self.assertLess(t, 2.5, t)

    def test_2_cap(self):
        names = [f's{i}' for i in range(6)]
        body = ''.join(f'S2A_GATE_PAR_N=2 s2a_gate_step python3 "$D/{"sl.py" if i % 2 else "sl2.py"}" "$D/s{i}" 1\n' for i in range(6))
        r, t = run(body, PAR, self.d)
        self.assertEqual(r.returncode, 0, r.stderr)
        sp = spans(self.d); self.assertEqual(sorted(sp), names)
        pts = sorted([(a, 1) for a, b in sp.values()] + [(b, -1) for a, b in sp.values()], key=lambda x: (x[0], x[1]))
        cur = mx = 0
        for _, v in pts:
            cur += v; mx = max(mx, cur)
        self.assertLessEqual(mx, 2); self.assertGreaterEqual(t, 2.9)

    def test_3_same_lane_serial(self):
        r, _ = run(self.steps(['x', 'y'], script='sl.py', sec=0.7), dict(PAR, N='4'), self.d)
        self.assertEqual(r.returncode, 0, r.stderr)
        (a1, b1), (a2, b2) = sorted(spans(self.d).values())
        self.assertGreaterEqual(a2, b1 - 0.01)

    def test_4_red_and_no_interleave(self):
        body = ''.join(f'''S2A_GATE_PAR_N=4 s2a_gate_step bash -c 'for i in 1 2 3 4 5; do echo "{n}-$i"; sleep 0.1; done' \n''' for n in 'pqr')
        body += '''S2A_GATE_PAR_N=4 s2a_gate_step bash -c 'echo "【红】bad child"; exit 7'\n'''
        r, _ = run(body, PAR, self.d)
        self.assertEqual(r.returncode, 7, r.stderr)
        self.assertIn('✗ 子项 bash -c echo "【红】bad child"', r.stderr)
        lines = [l for l in r.stdout.splitlines() if l[:2] in ('p-', 'q-', 'r-')]
        self.assertEqual(len(lines), 15)
        for n in 'pqr':
            idx = [i for i, l in enumerate(lines) if l.startswith(n + '-')]
            self.assertEqual(idx, list(range(idx[0], idx[0] + 5)), r.stdout)

    def test_5_mixed_keys_serial(self):
        r, t = run(self.per_script(['a', 'b', 'c', 'd']), dict(PAR, N='4', GATE_ONLY='replay app'), self.d)
        self.assertEqual(r.returncode, 0, r.stderr); self.assertGreaterEqual(t, 3.9)

    def test_6_child_process_like_test_sh(self):
        Path(self.d, 'child.sh').write_text('''set -euo pipefail
source "$HELPER"
trap '! type s2a_gate_par_wait > /dev/null 2>&1 || s2a_gate_par_wait' EXIT
S2A_GATE_PAR_N=4
s2a_gate_step python3 "$D/sl.py" "$D/c1" 1
s2a_gate_step python3 "$D/sl2.py" "$D/c2" 1
s2a_gate_step bash -c 'sleep 0.5; echo "【红】late red"; exit 5'
''')
        r, t = run('bash "$D/child.sh"\n', PAR, self.d)
        self.assertEqual(r.returncode, 5, r.stderr)
        self.assertEqual(sorted(spans(self.d)), ['c1', 'c2'])
        self.assertIn('late red', r.stderr); self.assertLess(t, 2.5, t)

    def test_7_par_n(self):
        def n(*a):
            return subprocess.run(['bash', '-c', 'source "$1"; s2a_gate_par_n "$2" "$3" "$4"', 'x', str(HELPER), *map(str, a)],
                                  text=True, capture_output=True).stdout.strip()
        self.assertEqual(n(8, 8, 1), '8'); self.assertEqual(n(3, 8, 1), '3'); self.assertEqual(n(16, 8, 1), '8')
        self.assertEqual(n(8, 8, 10 ** 9), '1'); self.assertEqual(n(8, 8, 0), '1')


if __name__ == '__main__':
    unittest.main()
