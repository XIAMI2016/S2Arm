#!/usr/bin/env python3
"""runtime/fix/match/01001B300B9BE000.tsv（任务环与四个原子小函数补内存屏障，#3143）：tests/fix_jobring_barrier_test.sh 调。
仓库不带游戏原件：按真表里各函数的大小合成六个函数，表里点到的字放真表的原字、其余放各不相同的占位指令，再把真表的指纹换成合成函数的指纹；
改字行一字不动。期望的改后指令按 AArch64 编码手写，不从表里读。"""
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(REPO / 'pack'), str(REPO / 'tests')]
import fn_match as fm  # noqa: E402
import fn_match_test as base  # noqa: E402  合成 NSO

TABLE = REPO / 'runtime/fix/match/01001B300B9BE000.tsv'
BID = '2607a74f5df7754cc0357b5df7e49693'
DMB, NOP, RET = 0xd5033bbf, 0xd503201f, 0xd65f03c0
AND_MOD = 0x1200258c   # and w12, w12, #0x3ff
TAKE = [DMB, 0x1100056c, AND_MOD, NOP, NOP, NOP]   # dmb ish; add w12, w11, #1; and w12, w12, #0x3ff; nop × 3
# 规则名 → {相对偏移: 改后的字}
WANT = {
    'f45d050': {0x0: 0x889ffc01, 0x4: DMB, 0x8: RET, 0xc: 0},                 # stlr w1, [x0]; dmb ish; ret
    'f45d060': {0x0: DMB, 0x4: 0x88dffc00, 0x8: RET, 0xc: 0},                 # dmb ish; ldar w0, [x0]; ret
    'f45d070': {0x0: DMB, 0x4: 0xbd000000, 0x8: DMB, 0xc: RET},               # dmb ish; str s0, [x0]; dmb ish; ret
    'f45d080': {0x0: DMB, 0x4: 0xbd400000, 0x8: DMB, 0xc: RET},               # dmb ish; ldr s0, [x0]; dmb ish; ret
    'f515b60': {0x9c + 4 * i: w for i, w in enumerate(TAKE)},
    'f5160d0': {0x30: DMB, 0x34: NOP, **{0x84 + 4 * i: w for i, w in enumerate(TAKE)}},
}
# 小函数里表没点到、但上面要核的原字
FIXED = {'f45d050': {0x4: DMB, 0x8: RET}, 'f45d060': {0x0: DMB, 0x8: RET}, 'f45d070': {}, 'f45d080': {0x0: DMB, 0x4: 0xbd400000}}
START = {'f45d050': 0x100, 'f45d060': 0x110, 'f45d070': 0x120, 'f45d080': 0x130, 'f515b60': 0x200, 'f5160d0': 0x400}


class Barrier(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.text = TABLE.read_text(encoding='utf-8')
        cls.rules = fm.parse(cls.text)['groups'][0]['rules']

    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.addCleanup(self.t.cleanup)
        self.dir = Path(self.t.name)

    def build(self, bid=BID, wreck=None):
        """→ (main 路径, 规则文件文本)。wreck = (规则名, 相对偏移)：指纹照算，原件里那个字与表不符"""
        funcs, pad = [], {}
        for r in self.rules:
            words = {o: w for o, w in FIXED.get(r['name'], {}).items()}
            words.update({int(b[2][1:], 16): int(b[4], 16) for b, _ in r['rows']})
            if wreck and wreck[0] == r['name']: words[wreck[1]] ^= 0x40   # 换一个寄存器位（不碰成 x18：改写器会动它）
            seq = [words.get(4 * i, 0x52800000 | ((START[r['name']] + i) & 0xffff) << 5) for i in range(r['size'] // 4)]   # 占位 movz w0, #<独有值>
            if 4 * (r['size'] // 4 - 1) not in words: seq[-1] = RET
            funcs.append((r['name'], START[r['name']], lambda pc, a, dp, seq=seq: seq))
            pad[r['name']] = words.get(r['size'])
        raw, addr = base.nso(funcs, bid)
        path = self.dir / 'main'
        path.write_bytes(raw)
        img = fm.Image(*fm.load_nso(path)[:2])
        text = self.text
        for r in self.rules:
            old, = r['prints']
            text = text.replace(old, img.fingerprint(addr[r['name']]))
        return path, text

    def rewrite(self, path, text):
        """同出包：规则按 fn_match.tables 展开 → C 改写器 → 改后的代码段"""
        repo = self.dir / 'repo'
        (repo / 'runtime/fix/match').mkdir(parents=True, exist_ok=True)
        (repo / 'runtime/fix/match/01001B300B9BE000.tsv').write_text(text, encoding='utf-8')
        fix, _, log = fm.tables('01001B300B9BE000', path, self.dir / 'work', repo)
        out = self.dir / 'out'
        out.mkdir(exist_ok=True)
        env = {k: v for k, v in os.environ.items() if not k.startswith('S2A_')}
        if fix: env['S2A_FIX_TSV'] = str(fix)
        p = subprocess.run([os.environ['REW'], str(path), str(out), 'main'], env=env, capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        return (out / 'main.patched.bin').read_bytes(), fix, log, p.stdout + p.stderr

    def words(self, code):
        return {n: {o: struct.unpack_from('<I', code, START[n] + o)[0] for o in w} for n, w in WANT.items()}

    def original(self, path):
        raw = path.read_bytes()[0x100:0x1100]
        return self.words(raw)

    def test_rows(self):
        self.assertEqual([r['name'] for r in self.rules], list(WANT))
        self.assertEqual(sum(len(r['rows']) for r in self.rules), 22)
        self.assertEqual(fm.parse(self.text)['groups'][0]['checked'], {BID[:16]})

    def test_applied(self):
        path, text = self.build()
        code, fix, log, out = self.rewrite(path, text)
        self.assertIsNotNone(fix, log)
        self.assertEqual(self.words(code), WANT)
        self.assertEqual(out.count('游戏缺陷修补'), 22)

    def test_one_word_differs_nothing_applied(self):
        """任何一处原字不符，整组都不打——只改一半的六条序列会算错读下标"""
        sites = [(r['name'], int(b[2][1:], 16)) for r in self.rules for b, _ in r['rows']]
        self.assertEqual(len(sites), 22)
        for site in sites:
            if site[1] >= next(r['size'] for r in self.rules if r['name'] == site[0]): continue   # 函数外的补位字另测
            with self.subTest(site=site):
                path, text = self.build(wreck=site)
                code, fix, log, _ = self.rewrite(path, text)
                self.assertIsNone(fix)
                self.assertTrue(any('整组不打' in x for x in log), log)
                self.assertEqual(self.words(code), self.original(path))

    def test_pad_word_used_nothing_applied(self):
        path, text = self.build()
        raw = bytearray(path.read_bytes())
        struct.pack_into('<I', raw, 0x100 + START['f45d070'] + 0xc, NOP)   # 补位字不是 0：那里有别的代码，不能拿来放 ret
        path.write_bytes(raw)
        code, fix, log, _ = self.rewrite(path, text)
        self.assertIsNone(fix)
        self.assertEqual(self.words(code), self.original(path))

    def test_other_build_nothing_applied(self):
        path, text = self.build(bid='00112233445566778899aabbccddeeff')
        code, fix, log, _ = self.rewrite(path, text)
        self.assertIsNone(fix)
        self.assertTrue(any('没核过' in x for x in log), log)
        self.assertEqual(self.words(code), self.original(path))

    def test_next_index_same_as_original(self):
        """六条有符号取模换成 add + and：读下标的全部取值 0–1023 上结果相同"""
        for i in range(1024):
            w9, w10 = i + 1, i + 0x400
            w10 = (w10 if w9 < 0 else w9) & ~0x3ff   # csinc w10, w10, w11, lt；and w10, w10, #0xfffffc00
            self.assertEqual(w9 - w10, (i + 1) & 0x3ff)


if __name__ == '__main__':
    unittest.main()
