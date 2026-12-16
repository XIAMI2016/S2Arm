#!/usr/bin/env python3
"""pack/fn_match.py 单测（python3 tests/fn_match_test.py；tests/fn_match_test.sh 调）。
合成两版 NSO（不含任何游戏代码）：同一批函数在第二版里整体后移、adrp 指向的页也不同，期望值按指令编码手算。"""
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'pack'))
import fn_match as fm  # noqa: E402

RET, NOP = 0xd65f03c0, 0xd503201f


def bl(pc, target): return 0x94000000 | (((target - pc) >> 2) & 0x3ffffff)


def adrp(pc, target, rd):
    d = ((target & ~0xfff) - (pc & ~0xfff)) >> 12
    return 0x90000000 | ((d & 3) << 29) | (((d >> 2) & 0x7ffff) << 5) | rd


def nso(funcs, bid, shift=0, data_page=0x2000):
    """funcs: [(名, 起点, 生成器(起点, 地址表) → 指令字列表)]；返回 (NSO 字节, {名: 起点})"""
    addr = {n: s + shift for n, s, _ in funcs}
    text = bytearray(0x1000)
    struct.pack_into('<II', text, 0, 0x14000040, 0x1000)
    for n, s, gen in funcs:
        code = gen(addr[n], addr, data_page)
        struct.pack_into(f'<{len(code)}I', text, addr[n], *code)
    ro = bytearray(0x1000)
    EH, EF = 0x100, 0x200
    struct.pack_into('<4sIIIii', ro, 0, b'MOD0', 0, 0, 0, EH, EH + 0x80)
    cie = struct.pack('<II', 0x14, 0) + bytes([1]) + b'zR\0' + bytes([4, 0x78, 30, 1, 0x1B]) + bytes(7)
    ro[EF:EF + 0x18] = cie
    hdr = 0x1000 + EH
    struct.pack_into('<BBBBiI', ro, EH, 1, 0x1B, 0x03, 0x3B, (0x1000 + EF) - (hdr + 4), len(funcs))
    for i, (n, s, gen) in enumerate(sorted(funcs, key=lambda f: addr[f[0]])):
        f = 0x1000 + EF + 0x18 + i * 0x18
        size = 4 * len(gen(addr[n], addr, data_page))
        struct.pack_into('<IIii', ro, f - 0x1000, 0x10, (f + 4) - (0x1000 + EF), addr[n] - (f + 8), size)
        struct.pack_into('<ii', ro, EH + 12 + i * 8, addr[n] - hdr, f - hdr)
    data = bytes(0x1000)
    h = bytearray(0x100)
    h[:4] = b'NSO0'
    for k, (mo, seg) in enumerate(((0, text), (0x1000, ro), (0x2000, data))):
        struct.pack_into('<III', h, 0x10 + 0x10 * k, 0x100 + 0x1000 * k, mo, len(seg))
        struct.pack_into('<I', h, 0x60 + 4 * k, len(seg))
    h[0x40:0x50] = bytes.fromhex(bid)
    return bytes(h + text + ro + data), addr


# f_add 与 f_dup 完全相同（都 bl f_five）；f_data 读数据段；f_uniq 独一份；f_call 在第二版里改调 f_seven
F = [
    ('f_add', 0x100, lambda pc, a, dp: [0x91000400, bl(pc + 4, a['f_five']), RET]),
    ('f_dup', 0x180, lambda pc, a, dp: [0x91000400, bl(pc + 4, a['f_five']), RET]),
    ('f_five', 0x200, lambda pc, a, dp: [0x528000a0, RET]),
    ('f_seven', 0x240, lambda pc, a, dp: [0x528000e0, RET]),
    ('f_data', 0x280, lambda pc, a, dp: [adrp(pc, dp + 0x10, 8), 0xb9400000 | (4 << 10) | (8 << 5), RET]),
    ('f_uniq', 0x300, lambda pc, a, dp: [0x52800021, NOP, 0x52800042, RET]),
    ('f_call', 0x380, lambda pc, a, dp: [0x52800063, bl(pc + 4, a['f_five']), RET]),
]
F2 = [f if f[0] != 'f_call' else ('f_call', 0x380, lambda pc, a, dp: [0x52800063, bl(pc + 4, a['f_seven']), RET]) for f in F]
B1, B2 = '11' * 16, '22' * 16


class FnMatch(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        raw1, self.a1 = nso(F, B1)
        raw2, self.a2 = nso(F2, B2, shift=0x40, data_page=0x2000)
        (self.tmp / 'v1').write_bytes(raw1); (self.tmp / 'v2').write_bytes(raw2)
        self.i1 = fm.Image(*fm.load_nso(self.tmp / 'v1')[:2])
        self.i2 = fm.Image(*fm.load_nso(self.tmp / 'v2')[:2])

    def rule(self, img, name, rows, group='g', checked=B1[:16]):
        s = self.a1[name] if img is self.i1 else self.a2[name]
        return '\n'.join([f'group {group}', f'checked {checked}',
                          f'match {name} main {img.functions[s]:#x} {img.fingerprint(s)}'] + rows + ['end']) + '\n'

    def test_eh_frame_boundaries(self):
        self.assertEqual(self.i2.functions[self.a2['f_uniq']], 16)
        self.assertEqual(self.i2.containing(self.a2['f_uniq'] + 8), self.a2['f_uniq'])

    def test_unique_hit_moves_with_function(self):
        # f_uniq 在第二版里后移 0x40：+0x4 处的 nop 换成 mov w2, #3
        text = self.rule(self.i1, 'f_uniq', [f'c main +0x4 word {NOP:08x} 52800062'])
        out, applied, log = fm.expand(text, self.i2, B2, 'fps')
        self.assertEqual(applied, ['g'])
        self.assertIn(f'c\tmain\t{self.a2["f_uniq"] + 4:#x}\tword\t{NOP:08x}\t52800062', out)
        self.assertIn(f'build {B2[:16]}', out)

    def test_adrp_page_masked(self):
        _, _, _ = fm.load_nso(self.tmp / 'v2')
        raw3, a3 = nso(F, B2, shift=0x40, data_page=0x3000)
        (self.tmp / 'v3').write_bytes(raw3)
        i3 = fm.Image(*fm.load_nso(self.tmp / 'v3')[:2])
        self.assertEqual(self.i1.fingerprint(self.a1['f_data']), i3.fingerprint(a3['f_data']))

    def test_zero_hit_not_applied(self):
        text = f'group g\nchecked {B1[:16]}\nmatch x main 0x10 {"0" * 64}\nc main +0x4 word {NOP:08x} 52800062\nend\n'
        out, applied, log = fm.expand(text, self.i2, B2, 'fps')
        self.assertIsNone(out); self.assertEqual(applied, [])
        self.assertTrue(any('没找到' in l and '【黄】' in l for l in log))

    def test_duplicate_red(self):
        text = self.rule(self.i1, 'f_add', ['c main +0x0 word 91000400 91000800'])
        out, applied, log = fm.expand(text, self.i2, B2, 'fps')
        self.assertIsNone(out)
        self.assertTrue(any('不唯一' in l and '【红】' in l for l in log))
        with self.assertRaises(fm.MatchError):
            fm.derive(f'c main {self.a1["f_add"]:#x} word 91000400 91000800\n', self.i1, B1[:16])

    def test_group_all_or_nothing(self):
        ok = self.rule(self.i1, 'f_uniq', [f'c main +0x4 word {NOP:08x} 52800062']).splitlines()
        text = '\n'.join(ok[:-1] + [f'match x main 0x10 {"0" * 64}', 'end']) + '\n'
        out, applied, _ = fm.expand(text, self.i2, B2, 'fps')
        self.assertIsNone(out); self.assertEqual(applied, [])

    def test_original_word_mismatch_red(self):
        text = self.rule(self.i1, 'f_uniq', ['c main +0x4 word 12345678 52800062'])
        out, applied, log = fm.expand(text, self.i2, B2, 'fps')
        self.assertIsNone(out)
        self.assertTrue(any('原字' in l and '【红】' in l for l in log))

    def test_callee_change_breaks_fingerprint(self):
        self.assertNotEqual(self.i1.fingerprint(self.a1['f_call']), self.i2.fingerprint(self.a2['f_call']))
        self.assertEqual(self.i1.body(self.a1['f_call'])[0], self.i2.body(self.a2['f_call'])[0])   # 函数体本身归一化后相同

    def test_bl_original_word_follows_callee(self):
        # 第 4 版：f_five 与 f_seven 对调位置（f_call 不动），f_call +0x4 的 bl f_five 字随之改变，但指纹相同（被调者按大小 + 函数体记）。
        #   精确表写死的原字在第 4 版上必然不符；derive 把它写成 bl:@<被调规则>+0x0，展开时按第 4 版里 f_five 的地址算出应有的字逐字核
        F4 = [(n, {'f_five': 0x240, 'f_seven': 0x200}.get(n, s), g) for n, s, g in F]
        raw4, a4 = nso(F4, B2)
        (self.tmp / 'v4').write_bytes(raw4)
        i4 = fm.Image(*fm.load_nso(self.tmp / 'v4')[:2])
        w1, w4 = bl(self.a1['f_call'] + 4, self.a1['f_five']), bl(a4['f_call'] + 4, a4['f_five'])
        self.assertNotEqual(w1, w4)                                                     # 前提：两版这个 bl 字不同
        self.assertEqual(self.i1.fingerprint(self.a1['f_call']), i4.fingerprint(a4['f_call']))
        rules = fm.derive(f'c main {self.a1["f_call"] + 4:#x} word {w1:08x} d503201f\n', self.i1, B1[:16])
        self.assertIn(f'word\tbl:@f{self.a1["f_five"]:x}+0x0\td503201f', rules)
        back, _, _ = fm.expand(rules, self.i1, B1, 'fps')                               # 原版本展开回原字
        self.assertIn(f'c\tmain\t{self.a1["f_call"] + 4:#x}\tword\t{w1:08x}\td503201f', back)
        out, applied, log = fm.expand(rules, i4, B2, 'fps')
        self.assertEqual(applied, [B1[:16]], log)
        self.assertIn(f'c\tmain\t{a4["f_call"] + 4:#x}\tword\t{w4:08x}\td503201f', out)

    def test_lock_group_applies_without_checked(self):
        # 可重入锁包原调用（体字按 AArch64 编码手写，同 runtime/fix/README.md「可重入锁」）：derive 不写 checked，未核过的构建号命中也打；
        #   体字改一个字（放锁写成 32 位 stlr wzr）就不是锁类，derive 照写 checked，未核过的构建号只报不打
        c, five = self.a1['f_call'], self.a1['f_five']
        w1 = bl(c + 4, five)
        # 目标版本用第 4 版（f_five / f_seven 对调位置、f_call 指纹不变，构建号 B2 没核过）；第 2 版的 f_call 改调 f_seven，指纹本就不同
        F4 = [(n, {'f_five': 0x240, 'f_seven': 0x200}.get(n, s), g) for n, s, g in F]
        raw4, a4 = nso(F4, B2)
        (self.tmp / 'v4l').write_bytes(raw4)
        i4 = fm.Image(*fm.load_nso(self.tmp / 'v4l')[:2])
        on = 'adrp:x16 d1004210 tid:x17 f9400209 eb11013f 540000a1 b9400a09 11000529 b9000a09 b40000ff d50320bf d503205f c85ffe09 b5ffffc9 c80a7e11 35ffffaa'
        off = 'adrp:x16 d1004210 b9400a09 34000089 51000529 b9000a09 b400005f c89ffe1f'
        row = f'c main {c + 4:#x} veneer {w1:08x} {on} bl:{five:x} {off}\n'
        rules = fm.derive(row, self.i1, B1[:16])
        self.assertFalse(any(l.startswith('checked') for l in rules.splitlines()), rules)
        out, applied, log = fm.expand(rules, i4, B2, 'fix')
        self.assertEqual(applied, [B1[:16]], log)
        self.assertIn(f'c\tmain\t{a4["f_call"] + 4:#x}\tveneer\t{bl(a4["f_call"] + 4, a4["f_five"]):08x}', out)
        self.assertTrue(any('可重入锁类' in l for l in log), log)
        bad = fm.derive(row.replace('c89ffe1f', '889ffe1f'), self.i1, B1[:16])
        self.assertIn(f'checked {B1[:16]}', bad)
        out, applied, log = fm.expand(bad, i4, B2, 'fix')
        self.assertIsNone(out)
        self.assertTrue(any('没核过' in l for l in log), log)

    def test_fix_reports_unchecked_build(self):
        text = self.rule(self.i1, 'f_uniq', [f'c main +0x4 word {NOP:08x} 52800062'])
        out, applied, log = fm.expand(text, self.i2, B2, 'fix')
        self.assertIsNone(out)
        self.assertTrue(any('没核过' in l for l in log))
        out, applied, _ = fm.expand(text.replace(f'checked {B1[:16]}', f'checked {B1[:16]} {B2[:16]}'), self.i2, B2, 'fix')
        self.assertEqual(applied, ['g'])
        self.assertNotIn('build ', out)

    def test_source_group_applies_on_unchecked_build(self):
        # 社区实测组（source）：缺陷修补也在「唯一命中 + 原字全对」时就打，日志标社区实测；同一组去掉 source 仍只报不打
        text = self.rule(self.i1, 'f_uniq', [f'c main +0x4 word {NOP:08x} 52800062']).replace('checked', 'source nxnative abc123\nchecked')
        out, applied, log = fm.expand(text, self.i2, B2, 'fix')
        self.assertEqual(applied, ['g'])
        self.assertIn(f'c\tmain\t{self.a2["f_uniq"] + 4:#x}\tword\t{NOP:08x}\t52800062', out)
        self.assertTrue(any('社区实测' in l and 'nxnative abc123' in l for l in log))
        out2, applied2, log2 = fm.expand(text.replace('source nxnative abc123\n', ''), self.i2, B2, 'fix')
        self.assertIsNone(out2); self.assertTrue(any('没核过' in l for l in log2))

    def test_source_group_original_word_mismatch_not_applied(self):
        text = self.rule(self.i1, 'f_uniq', ['c main +0x4 word 12345678 52800062']).replace('checked', 'source nxnative abc123\nchecked')
        out, applied, log = fm.expand(text, self.i2, B2, 'fix')
        self.assertIsNone(out); self.assertEqual(applied, [])
        self.assertTrue(any('原字' in l and '【红】' in l for l in log))

    def test_nxn_print_dispatch(self):
        # nxn:<指纹> 走 nxnative 口径（pack/nxn_match.py）：有 capstone 时唯一命中照打；没有 capstone 时整组不适用（黄），不猜
        #   指纹算法本身的正确性另有真原件证据（一款主程序上复算对方记录的 6 个指纹全部一致），这里核接线
        try:
            import capstone  # noqa: F401
            have = True
        except ImportError:
            have = False
        if have:
            import nxn_match
            fp = nxn_match.NxnPrints(self.i1).fingerprint(self.a1['f_uniq'])
            self.assertNotEqual(fp, self.i1.fingerprint(self.a1['f_uniq']))   # 两种口径不同
        else:
            fp = '0' * 64
        text = '\n'.join(['group g', 'source nxnative abc123', f'match f_uniq main {self.i1.functions[self.a1["f_uniq"]]:#x} nxn:{fp}',
                           f'c main +0x4 word {NOP:08x} 52800062', 'end']) + '\n'
        out, applied, log = fm.expand(text, self.i2, B2, 'fix')
        if have:
            self.assertEqual(applied, ['g'])
            self.assertIn(f'{self.a2["f_uniq"] + 4:#x}', out)
        else:
            self.assertIsNone(out); self.assertTrue(any('capstone' in l and '【黄】' in l for l in log))

    def _jobs_layer(self, hide_capstone):
        """从作业层的加载路径跑 nxn: 规则：子进程只有 pack/jobs 在搜索路径（同 pack/jobs/main.py），fn_match 由 rewrite_refresh._fn_match 按文件路径取（D-E6VD）。
        → 子进程输出的字典；指纹由本进程按 nxnative 口径先算好"""
        try:
            import capstone  # noqa: F401
            import nxn_match
            fp = nxn_match.NxnPrints(self.i1).fingerprint(self.a1['f_uniq'])
        except ImportError:
            fp = '0' * 64
        with tempfile.TemporaryDirectory() as d:
            main = Path(d) / 'main'; main.write_bytes(nso(F2, B2, shift=0x40, data_page=0x2000)[0])
            rules = '\n'.join(['group g', 'source nxnative abc123', f'match f_uniq main {self.i1.functions[self.a1["f_uniq"]]:#x} nxn:{fp}',
                               f'c main +0x4 word {NOP:08x} 52800062', 'end']) + '\n'
            code = ('import json, sys\nrepo, main, rules, hide = sys.argv[1:5]\n'
                    'if hide == "1": sys.modules["capstone"] = None\n'
                    'sys.path.insert(0, repo + "/pack/jobs")\n'
                    'import types, rewrite_refresh as rr\n'
                    'fm = rr._fn_match(types.SimpleNamespace(engine=repo))\n'
                    'img = fm.Image(*fm.load_nso(main)[:2])\n'
                    'out, applied, log = fm.expand(rules, img, "%s", "fix")\n'
                    'print(json.dumps(dict(pack_on_path=any(p.rstrip("/").endswith("/pack") for p in sys.path), applied=applied, hit=bool(out), log=log)))\n' % B2)
            r = subprocess.run([sys.executable, '-B', '-c', code, str(REPO), str(main), rules, '1' if hide_capstone else '0'],
                               cwd=d, capture_output=True, text=True, encoding='utf-8', env={k: v for k, v in os.environ.items() if k != 'PYTHONPATH'})
            self.assertEqual(r.returncode, 0, r.stderr[-800:])
            return json.loads(r.stdout.strip().splitlines()[-1]), fp != '0' * 64

    def test_nxn_from_jobs_layer(self):
        got, have = self._jobs_layer(False)
        self.assertFalse(got['pack_on_path'], '子进程搜索路径里有 pack/：没测到作业层的加载路径')
        if have:
            self.assertEqual(got['applied'], ['g']); self.assertTrue(got['hit'])
        else:
            self.assertFalse(got['hit']); self.assertTrue(any('capstone' in l and '【黄】' in l for l in got['log']))

    def test_nxn_from_jobs_layer_without_capstone(self):
        got, _ = self._jobs_layer(True)   # Windows 嵌入 Python 没有 capstone：整组不适用（黄），不崩
        self.assertFalse(got['pack_on_path'])
        self.assertEqual(got['applied'], []); self.assertFalse(got['hit'])
        self.assertTrue(any('capstone' in l and '【黄】' in l for l in got['log']))

    def test_bl_token_relocated(self):
        five = self.a1['f_five']
        body = f'c main +0xc veneer {RET:08x} 52800000 bl:@f_five+0x0'   # f_uniq 的第 4 条（ret）
        text = '\n'.join(['group g', f'checked {B1[:16]}',
                          f'match f_uniq main {self.i1.functions[self.a1["f_uniq"]]:#x} {self.i1.fingerprint(self.a1["f_uniq"])}', body,
                          f'match f_five main {self.i1.functions[five]:#x} {self.i1.fingerprint(five)}', 'end']) + '\n'
        out, _, _ = fm.expand(text, self.i2, B2, 'fps')
        self.assertIn(f'bl:{self.a2["f_five"]:x}', out)

    def test_derive_roundtrip_identical(self):
        u, five = self.a1['f_uniq'], self.a1['f_five']
        table = (f'build {B1[:16]}\npresent display\n'
                 f'c main {u + 4:#x} word {NOP:08x} 52800062   # 换一条\n'
                 f'c main {u + 12:#x} veneer {RET:08x} 52800000 bl:{five:x}\n')
        rules = fm.derive(table, self.i1, B1[:16])
        back, applied, _ = fm.expand(rules, self.i1, B1, 'fps')
        want = sorted(l.split('#')[0].split() for l in table.splitlines() if l.startswith('c '))
        have = sorted(l.split('#')[0].split() for l in back.splitlines() if l.startswith('c'))
        self.assertEqual(want, have)
        self.assertIn('present display', back)
        moved, _, _ = fm.expand(rules, self.i2, B2, 'fps')
        self.assertIn(f'c\tmain\t{self.a2["f_uniq"] + 4:#x}\tword', moved)
        self.assertIn(f'bl:{self.a2["f_five"]:x}', moved)

    def test_w_rows_refused(self):
        with self.assertRaises(fm.MatchError):
            fm.derive(f'w main 0x2010 f32 60\nc main {self.a1["f_uniq"] + 4:#x} word {NOP:08x} 52800062\n', self.i1, B1[:16])

    def test_tables_exact_first_and_when(self):
        repo = self.tmp / 'repo'
        for k in ('fix', 'fps'): (repo / f'runtime/{k}/match').mkdir(parents=True)
        pid = '0100ABCD00000000'
        (repo / f'runtime/fix/match/{pid}.tsv').write_text(
            self.rule(self.i1, 'f_uniq', [f'c main +0x4 word {NOP:08x} 52800062'], group='step', checked=f'{B1[:16]} {B2[:16]}'))
        (repo / f'runtime/fps/match/{pid}.tsv').write_text('when fix step\nspeed 2040 0.5 2.0 2041\n')
        fix, fps, log = fm.tables(pid, self.tmp / 'v2', self.tmp / 'work', repo)
        self.assertEqual(fix.name, 'fn_match_fix.tsv'); self.assertEqual(fps.name, 'fn_match_fps.tsv')
        self.assertIn('speed 2040', fps.read_text()); self.assertIn(f'build {B2[:16]}', fps.read_text())
        (repo / f'runtime/fix/{B2[:16]}.tsv').write_text('# 精确表\n')
        fix, fps, log = fm.tables(pid, self.tmp / 'v2', self.tmp / 'work2', repo)
        self.assertEqual(fix, repo / f'runtime/fix/{B2[:16]}.tsv')
        self.assertIsNone(fps)   # 修补组没走规则（精确表优先），跟随它的步长行不随包
        self.assertTrue(any('精确表' in l for l in log))


if __name__ == '__main__':
    unittest.main(verbosity=2)
