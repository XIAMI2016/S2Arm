#!/usr/bin/env python3
"""抽取：判「像不像机器码」不许整段复制候选（12-13）。大文件里的压缩数据会碰巧带着控制段标记，后面的机器码长度是乱数、可达几个 GB；
原先整段切出来再拆成 Python 整数列表，一款大型游戏单个抽取进程涨过 18 GB。
跑法：python3 tests/test_extract_codeok_mem.py"""
import collections, mmap, os, random, struct, sys, tempfile, tracemalloc, unittest
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'graphics', 'tools', 'shbake'))
import nxsh_extract as x

NOP, BRA, EXIT = 0x50b0000000070f00, 0xe2400fffff87000f, 0xe30000000007000f


def ctl(c1o, dn=0, cn=0x708):
    b = bytearray(cn); b[:8] = bytes.fromhex('3412769801000000')
    struct.pack_into('<I', b, 0x20, cn); struct.pack_into('<2I', b, 0x700, c1o, dn); return bytes(b)


def words(*w): return struct.pack(f'<{len(w)}Q', *w)


class CodeOk(unittest.TestCase):
    def test_by_hand(self):
        pad = 0x10000 // 8   # 一块 64 KB 的字数
        for name, code, c1o, want in (
                ('出口 + NOP 收尾', words(1, EXIT, NOP), 24, True),
                ('跳回自身收尾、末尾补 0', words(EXIT, BRA, 0, 0), 32, True),
                ('没有出口指令', words(1, 2, NOP), 24, False),
                ('最后一个字不是 NOP / 跳回自身', words(EXIT, NOP, 5), 24, False),
                ('全 0', words(0, 0, 0), 24, False),
                ('终点不是 8 的倍数', words(EXIT, NOP, 0), 20, False),
                ('终点小于 16', words(EXIT), 8, False),
                ('终点越过机器码长', words(EXIT, NOP), 24, False),
                ('终点之后是常量段，不看', words(EXIT, NOP, 7, 7), 16, True),
                ('出口指令的字节错位 4，不算', b'\0' * 4 + words(EXIT) + b'\1' * 4 + words(NOP), 24, False),
                ('末尾的 0 跨好几块', words(EXIT, NOP, *[0] * (3 * pad)), 8 * (3 * pad + 2), True),
                ('出口指令在第二块', words(*[1] * (pad + 5), EXIT, NOP), 8 * (pad + 7), True)):
            with self.subTest(name):
                self.assertIs(x.code_ok(code, ctl(c1o)), want)
                self.assertIs(x.code_ok_at(b'\x55' * 13 + code + b'\x55' * 9, 13, len(code), ctl(c1o)), want)

    def test_same_answer_as_word_list(self):
        def ref(code, c):   # 定义照字面写：拆成字、去末尾 0、看最后一个字和有没有出口
            o = struct.unpack_from('<I', c, 0x700)[0]
            if not (16 <= o <= len(code)) or o % 8: return False
            w = list(struct.unpack_from(f'<{o // 8}Q', code, 0))
            while w and w[-1] == 0: w.pop()
            return bool(w) and w[-1] in (NOP, BRA, 0xe2400fffff07000f) and EXIT in w
        r = random.Random(1213); got = collections.Counter()
        for _ in range(20000):
            code = words(*[r.choice((0, 0, 1, NOP, BRA, EXIT, 0xe2400fffff07000f)) for _ in range(r.randrange(1, 9))])
            c = ctl(r.choice((8 * r.randrange(0, 10), r.randrange(0, 72)))); want = ref(code, c)
            self.assertIs(x.code_ok(code, c), want); got[want] += 1
        self.assertTrue(got[True] > 500 and got[False] > 500, got)   # 两种答案都真走到过


class HugeBogusLength(unittest.TestCase):
    def test_memory(self):
        size, at = 1 << 30, 600 << 20   # 稀疏文件：读到的全是 0，不占盘
        with tempfile.NamedTemporaryFile() as f:
            f.truncate(size); f.seek(at); f.write(ctl(256 << 20, 300 << 20)); f.flush()   # 控制段后面记着 300 MB 的「机器码」
            m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            rows, blobs, stat = [], {}, collections.Counter()
            tracemalloc.start()
            try: n = x.scan_adj('f', m, rows, blobs, stat); peak = tracemalloc.get_traced_memory()[1]
            finally: tracemalloc.stop(); m.close()
        self.assertEqual((n, rows, blobs), (0, [], {}))
        self.assertLess(peak, 8 << 20, f'峰值 {peak / 1048576:.0f} MB')


if __name__ == '__main__': unittest.main()
