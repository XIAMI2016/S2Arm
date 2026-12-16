#!/usr/bin/env python3
# 门禁覆盖：pack/onphone/phone_pack.py graphics/tools/direct/direct_lib.py graphics/tools/direct/run_knowledge.py tests/onphone_run_root_test.py
# 手机出包的运行根：iOS 的 HOME（App 数据目录根）下不让建目录，只有 Library 等子目录可写。
#   造一个同样的 HOME（根只读、Library/Caches 可写），子进程里先调 phone_pack.phone_run_root() 再取直连缓存目录与管线种子目录：
#   期望都落在 <HOME>/Library/Caches/S2Arm/run 下且建得出来（期望路径按 iOS 目录约定手写，不由被测实现算）。
# 负对照：同一子进程不调 phone_run_root()，直连缓存目录建不出来（PermissionError）。
# 相对路径：S2A_RUN_ROOT=Library/Caches/S2Arm/run_cold（真机验收经 devicectl 传，拿不到容器绝对路径）按 HOME 展开。
import os
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PROBE = r'''
import os, sys, types
sys.path[:0] = [os.path.join(R, 'pack', 'onphone'), R, os.path.join(R, 'graphics', 'tools', 'direct')]
import phone_pack
if CALL: phone_pack.phone_run_root()
import direct_lib, run_knowledge
c = direct_lib.Lib.cache_dir(types.SimpleNamespace(TID='0100000000010000'))
s = run_knowledge.default_sources('0100000000010000')[0]
for d in (c, s):
    try: os.makedirs(d, exist_ok=True); print('OK', d)
    except PermissionError as e: print('PERM', d)
'''


def run(home, call, rr=None):
    env = {k: v for k, v in os.environ.items() if k not in ('S2A_RUN_ROOT', 'S2A_DIRECT_CACHE_ROOT', 'S2A_DIRECT_CACHE', 'S2A_PSO_SOURCES', 'S2A_PSO_SOURCES_EXTRA')}
    env['HOME'] = home
    if rr: env['S2A_RUN_ROOT'] = rr
    code = f'R = {ROOT!r}; CALL = {call!r}\n' + PROBE
    p = subprocess.run([sys.executable, '-c', code], env=env, capture_output=True, text=True, timeout=120)
    return p.returncode, p.stdout, p.stderr


class RunRoot(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory(); self.home = os.path.join(self.t.name, 'app')
        os.makedirs(os.path.join(self.home, 'Library', 'Caches'))
        os.chmod(self.home, 0o555)   # 同 iOS App 数据目录根：根下不能建目录，Library 可写

    def tearDown(self):
        os.chmod(self.home, 0o755); self.t.cleanup()

    def test_phone_root_under_caches(self):
        rc, out, err = run(self.home, True)
        self.assertEqual(rc, 0, err)
        want = os.path.join(self.home, 'Library', 'Caches', 'S2Arm', 'run') + os.sep
        lines = out.split('\n')[:2]
        self.assertEqual([l.split(' ', 1)[0] for l in lines], ['OK', 'OK'], out)
        for l in lines: self.assertTrue(l.split(' ', 1)[1].startswith(want), l)

    def test_relative_run_root_under_home(self):
        rc, out, err = run(self.home, True, 'Library/Caches/S2Arm/run_cold')
        self.assertEqual(rc, 0, err)
        want = os.path.join(self.home, 'Library', 'Caches', 'S2Arm', 'run_cold') + os.sep
        lines = out.split('\n')[:2]
        self.assertEqual([l.split(' ', 1)[0] for l in lines], ['OK', 'OK'], out)
        for l in lines: self.assertTrue(l.split(' ', 1)[1].startswith(want), l)

    def test_absolute_run_root_kept(self):
        a = os.path.join(self.t.name, 'abs_run')
        rc, out, err = run(self.home, True, a)
        self.assertEqual(rc, 0, err)
        for l in out.split('\n')[:2]: self.assertTrue(l.split(' ', 1)[1].startswith(a + os.sep), l)

    def test_negative_without_default(self):
        print('【负对照开始】', flush=True)
        try:
            rc, out, err = run(self.home, False)
            self.assertEqual(rc, 0, err)
            self.assertTrue(out.startswith('PERM ' + os.path.join(self.home, '.s2arm')), out)
        finally:
            print('【负对照结束】', flush=True)


if __name__ == '__main__':
    unittest.main()
