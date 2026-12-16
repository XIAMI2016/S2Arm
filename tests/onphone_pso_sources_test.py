#!/usr/bin/env python3
# 门禁覆盖：pack/onphone/phone_pack.py graphics/tools/direct/run_knowledge.py tests/onphone_pso_sources_test.py
# 手机出包的跑局来源：本机这一款真跑记下的管线（wire/<程序号>/pso_user.tsv）与下载的云端种子（同目录 pso_cloud.tsv）交 S2A_PSO_SOURCES，
#   出库的跑局知识快照（run_knowledge.default_sources）由它们出配对表 P 行与种子表 R 行——单阶段程序款（UE 等）的真实顶点 / 片元配对只有这条来源。
# 期望（按 iOS 目录约定手写，不由被测实现算）：多款容器 <HOME>/Documents/games/<号>/wire/<号>/，单款包 <HOME>/Documents/wire/<号>/，号一律大写；
#   本机记录在前、云端种子在后（首用序）；两份都没有 → 不设，照旧 <运行根>/s2arm/pso_seed/<号>；外面显式给了 S2A_PSO_SOURCES 不动。
import os
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TID = '01007B5017A12000'
PROBE = r'''
import os, sys
sys.path[:0] = [os.path.join(R, 'pack', 'onphone'), R, os.path.join(R, 'graphics', 'tools', 'direct')]
import phone_pack
phone_pack.phone_run_root(); phone_pack.phone_pso_sources(TID)
import run_knowledge
print('\n'.join(run_knowledge.default_sources(TID.upper())))
'''


def run(home, tid, src=None):
    env = {k: v for k, v in os.environ.items() if k not in ('S2A_RUN_ROOT', 'S2A_PSO_SOURCES', 'S2A_PSO_SOURCES_EXTRA')}
    env['HOME'] = home
    if src: env['S2A_PSO_SOURCES'] = src
    p = subprocess.run([sys.executable, '-c', f'R = {ROOT!r}; TID = {tid!r}\n' + PROBE], env=env, capture_output=True, text=True, timeout=120)
    return p.returncode, p.stdout.split(), p.stderr


class PsoSources(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory(); self.home = self.t.name

    def tearDown(self): self.t.cleanup()

    def put(self, *rel):
        p = os.path.join(self.home, *rel); os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, 'w').write('R\tab\n'); return p

    def test_multi_game_user_then_cloud(self):
        c = self.put('Documents', 'games', TID, 'wire', TID, 'pso_cloud.tsv')
        u = self.put('Documents', 'games', TID, 'wire', TID, 'pso_user.tsv')
        rc, out, err = run(self.home, TID.lower())   # 号给小写也按大写目录找
        self.assertEqual(rc, 0, err); self.assertEqual(out, [u, c])

    def test_single_game_package(self):
        u = self.put('Documents', 'wire', TID, 'pso_user.tsv')
        rc, out, err = run(self.home, TID)
        self.assertEqual(rc, 0, err); self.assertEqual(out, [u])

    def test_none_keeps_default(self):
        rc, out, err = run(self.home, TID)
        self.assertEqual(rc, 0, err)
        self.assertEqual(out, [os.path.join(self.home, 'Library', 'Caches', 'S2Arm', 'run', 's2arm', 'pso_seed', TID)])

    def test_explicit_kept(self):
        self.put('Documents', 'games', TID, 'wire', TID, 'pso_user.tsv')
        rc, out, err = run(self.home, TID, '/x/given.tsv')
        self.assertEqual(rc, 0, err); self.assertEqual(out, ['/x/given.tsv'])


if __name__ == '__main__':
    unittest.main()
