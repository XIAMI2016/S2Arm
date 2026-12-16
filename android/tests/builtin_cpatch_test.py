#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""仓内随码的社区补丁索引（android/cpatch/gfx，android/tools/make_pack.py BUILTIN_CPATCH）：
- 索引里有本款程序号的行 → 作业没给 S2A_CPATCH_DIRS 也把这个目录交给 community_selection；作业给了就追加在后面；
- 没有本款的行 → 与原先相同（作业没给就不打，给了只用作业的）；S2A_CPATCH=none（出包页取消 S 级优化）→ 不打；
- 进包的那条走同一个 pack/cpatch.py scan：合成 main 上按仓内格式写的 pchtxt 被收成 gfx: 段；
- 仓内真索引：每行的文件存在、sha256 列与内容相同、pchtxt 能解析、开着的段不带看不懂的行。
期望值手写（合成产物根程序号 0100000000ABCDEF、构建号取合成 main 0x40 起 12 字节）。没跑真游戏主程序：仓内补丁对真主程序的偏移与原字节不在这里证。
负对照：去掉追加那一行 / 去掉程序号过滤，各自至少一个用例红。
"""
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
MAKE = REPO / 'android/tools/make_pack.py'


def load(path):
    spec = importlib.util.spec_from_file_location('android_pack_builtin', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


pack = load(MAKE)
sys.path.insert(0, str(REPO))
from pack.orch import stages   # noqa: E402  先按包导入（cpatch 会把 pack/ 与 tools/ 插到最前，之后 pack 就成了 pack/pack.py）
sys.path.append(str(REPO / 'pack'))
import cpatch   # noqa: E402


class BuiltinCpatchTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='builtin-cpatch-'))
        self.root = Path(pack.synthetic_root(str(self.tmp)))
        self.exefs = self.root / 'exefs'
        self.build = (self.exefs / 'main').read_bytes()[0x40:0x4c].hex().upper()
        self.env = {k: v for k, v in os.environ.items() if not k.startswith('S2A_')}

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def index(self, name, program):
        d = self.tmp / name / 'gfx'
        d.mkdir(parents=True)
        body = f'@nsobid-{self.build}\n@flag offset_shift 0x100\n\n// fixture\n@enabled\n00004010 AABBCCDD\n'
        (d / 'p.pchtxt').write_text(body)
        digest = hashlib.sha256(body.encode()).hexdigest()
        (d / 'INDEX.tsv').write_text(f'title_id\tpath\tkind\tlicense\tsha256\n{program}\tp.pchtxt\tpchtxt\tApache-2.0\t{digest}\n')
        return d, 'gfx:' + digest[:16]

    def selection(self, module, builtin, **env):
        seen = []

        def fake(e, pid, bid):
            seen.append((e.get('S2A_CPATCH_DIRS'), pid))
            dirs = [Path(p) for p in e['S2A_CPATCH_DIRS'].split(os.pathsep) if p]
            return dirs, '', bool(dirs)
        with mock.patch.dict(os.environ, dict(self.env, **env), clear=True), mock.patch.object(stages, 'community_selection', fake):
            return module.community_patches(str(self.exefs), builtin=str(builtin)), seen

    def run_cases(self, module):
        """→ 各用例实际值；期望值在 test_cases 里手写"""
        mine, _ = self.index('mine', '0100000000ABCDEF')
        other, _ = self.index('other', '0100AAAA00BBC000')
        job, _ = self.index('job', '0100000000ABCDEF')
        got = {}
        got['mine_alone'] = self.selection(module, mine)
        got['mine_with_job'] = self.selection(module, mine, S2A_CPATCH_DIRS=str(job))
        got['other_alone'] = self.selection(module, other)
        got['other_with_job'] = self.selection(module, other, S2A_CPATCH_DIRS=str(job))
        got['mine_off'] = self.selection(module, mine, S2A_CPATCH='none')
        got['missing'] = self.selection(module, self.tmp / 'absent')
        return got, mine, job

    def test_cases(self):
        got, mine, job = self.run_cases(pack)
        self.assertEqual(got['mine_alone'], (([str(mine)], ''), [(str(mine), '0100000000ABCDEF')]))
        self.assertEqual(got['mine_with_job'][0], ([str(job), str(mine)], ''))
        self.assertEqual(got['other_alone'], (None, []))
        self.assertEqual(got['other_with_job'][0], ([str(job)], ''))
        self.assertEqual(got['mine_off'], (None, []))
        self.assertEqual(got['missing'], (None, []))

    def test_scan_takes_builtin_format(self):
        # 进包走的就是 pack/cpatch.py scan（同下载索引）：data 段 0x4010 写 AABBCCDD，编号 gfx:<内容 sha256 前 16 位>
        mine, uid = self.index('mine', '0100000000ABCDEF')
        got = [(c['id'], c['cat'], c['module'], c['writes']) for c in cpatch.scan([str(mine)], str(self.exefs))]
        self.assertEqual(got, [(uid, 'gfx', 'main', [(0x4010, bytes.fromhex('AABBCCDD'))])])

    def test_repo_index(self):
        index = Path(pack.BUILTIN_CPATCH)
        rows = (index / 'INDEX.tsv').read_text(encoding='utf-8').splitlines()
        head = rows[0].split('\t')
        self.assertEqual(index.name, 'gfx')
        self.assertTrue(rows[1:], '仓内索引至少一行')
        for line in rows[1:]:
            r = dict(zip(head, line.split('\t')))
            data = (index / r['path']).read_bytes()
            self.assertEqual(hashlib.sha256(data).hexdigest(), r['sha256'], r['path'])
            self.assertTrue(r['license'] and r['origin'], r['path'])
            _, secs = cpatch.parse_pchtxt(data.decode('utf-8'))
            on = [s for s in secs if s['enabled']]
            self.assertTrue(on and all(s['writes'] and not s['bad'] and len(s['bid']) == 32 for s in on), r['path'])
        self.assertEqual(pack.builtin_cpatch_programs(), {r.split('\t')[0].upper()[:13] for r in rows[1:]})


def mutant_red(old, new):
    source = MAKE.read_text(encoding='utf-8')
    if source.count(old) != 1:
        raise AssertionError('负对照锚点不唯一：' + old)
    path = MAKE.with_name(f'.make_pack_builtin_mutant_{os.getpid()}.py')
    try:
        path.write_text(source.replace(old, new), encoding='utf-8')
        module = load(path)
        case = BuiltinCpatchTest('test_cases')
        case.setUp()
        try:
            got, mine, job = case.run_cases(module)
            expect = {'mine_alone': (([str(mine)], ''), [(str(mine), '0100000000ABCDEF')]),
                      'mine_with_job': ([str(job), str(mine)], ''), 'other_alone': (None, []),
                      'other_with_job': ([str(job)], ''), 'mine_off': (None, []), 'missing': (None, [])}
            actual = {k: (v if k in ('mine_alone', 'other_alone', 'mine_off', 'missing') else v[0]) for k, v in got.items()}
            return actual != expect
        except SystemExit:
            return True
        finally:
            case.tearDown()
    finally:
        path.unlink(missing_ok=True)


if __name__ == '__main__':
    result = unittest.main(exit=False, verbosity=1).result
    if not result.wasSuccessful():
        sys.exit(1)
    print('【负对照开始】', flush=True)
    controls = {
        'no_append': ("            env['S2A_CPATCH_DIRS'] = os.pathsep.join([p for p in env.get('S2A_CPATCH_DIRS', '').split(os.pathsep) if p] + [builtin])\n", '            pass\n'),
        'no_program_filter': ('        if pid[:13] in builtin_programs:\n', '        if True:\n'),
    }
    bad = []
    for name, (old, new) in controls.items():
        red = mutant_red(old, new)
        print(f'negative control {name}: {"RED" if red else "GREEN (未抓到)"}', flush=True)
        if not red:
            bad.append(name)
    print('【负对照结束】', flush=True)
    if bad:
        sys.exit('负对照没变红：' + ', '.join(bad))
    print('builtin cpatch: ok')
