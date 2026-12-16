#!/usr/bin/env python3
# srcpack 多内容键的取舍规则（graphics/tools/shbake/srcpack.py）：
#   同一个键有多份不同内容时，取「(控制段, 机器码) 字节序最小」的那份，与包的到达顺序无关。
#   期望值手写：两份载荷的字节序在测试里直接给出，不由被测实现算出。
import os
import sys
import tempfile
import struct
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'graphics', 'tools', 'shbake'))
import srcpack


def pack(path, records):
    """按 srcpack 布局手写一个包：records = [(键, 控制段, 机器码)]"""
    with open(path, 'wb') as f:
        for key, ctl, code in records:
            kb = key.encode('ascii')
            f.write(struct.pack('<H', len(kb))); f.write(kb)
            f.write(struct.pack('<II', len(ctl), len(code))); f.write(ctl); f.write(code)


def read(pk):
    out = {}
    with open(pk, 'rb') as f:
        while True:
            h = f.read(2)
            if len(h) < 2: break
            (kl,) = struct.unpack('<H', h); k = f.read(kl).decode('ascii')
            (cl, dl) = struct.unpack('<II', f.read(8))
            out[k] = (f.read(cl), f.read(dl))
    return out


class ContentMin(unittest.TestCase):
    def test_two_arrival_orders_pick_same(self):
        # 手写期望：控制段 b'\x00\x01' > b'\x00\x00'，所以第二份胜（先比控制段，控制段相同才比机器码）
        a = (b'\x00\x01', b'AAAA')
        b = (b'\x00\x00', b'ZZZZ')
        expect = b
        for order in ((a, b), (b, a)):
            with tempfile.TemporaryDirectory() as d:
                os.makedirs(os.path.join(d, 'src'))
                pack(os.path.join(d, 'src', 'p11.pk'), [('K1',) + order[0]])
                pack(os.path.join(d, 'src', 'p22.pk'), [('K1',) + order[1]])
                srcpack.consolidate(d)
                got = read(os.path.join(d, 'src', 'p0.pk'))
                self.assertEqual(got['K1'], expect, f'到达顺序 {order} 选错')
                self.assertEqual(sorted(os.listdir(os.path.join(d, 'src'))), ['p0.pk'])

    def test_tie_goes_to_code(self):
        # 控制段相同 → 比机器码：b'AA' < b'AB'
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, 'src'))
            pack(os.path.join(d, 'src', 'p1.pk'), [('K2', b'\x00', b'AB')])
            pack(os.path.join(d, 'src', 'p2.pk'), [('K2', b'\x00', b'AA')])
            srcpack.consolidate(d)
            self.assertEqual(read(os.path.join(d, 'src', 'p0.pk'))['K2'], (b'\x00', b'AA'))

    def test_reader_rule_matches_without_consolidate(self):
        # 读端（抽取中途、没跑 consolidate）也照同一规则，不看文件名顺序
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, 'src'))
            pack(os.path.join(d, 'src', 'p1.pk'), [('K3', b'\x00', b'AB')])
            pack(os.path.join(d, 'src', 'p2.pk'), [('K3', b'\x00', b'AA')])
            src = srcpack.Src(d)
            try:
                self.assertEqual(src.get('K3'), (b'AA', b'\x00'))
            finally:
                src.close()

    def test_writer_keeps_smaller(self):
        # 同一写端：先大后小 → 合并后是小
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, 'src'))
            w = srcpack.Writer(d)
            w.put('K4', b'ZZZZ', b'\x00\x05'); w.put('K4', b'AAAA', b'\x00\x01'); w.close()
            srcpack.consolidate(d)
            self.assertEqual(read(os.path.join(d, 'src', 'p0.pk'))['K4'], (b'\x00\x01', b'AAAA'))


class OpenDelete(unittest.TestCase):
    """Windows 的规则：文件还开着就删 / 换名，报 PermissionError（WinError 32）。任何系统上都按它卡：记下 srcpack 打开的每个句柄，
    删 / 换名时目标（或源）还有没关的就抛。抽取主进程自己也写包（程序镜像、补扫），所以写端也要在合并前关"""

    def test_consolidate_closes_before_delete(self):
        real = dict(open=open, remove=os.remove, replace=os.replace); hs = []

        def op(path, *a, **k):
            h = real['open'](path, *a, **k); hs.append((os.path.abspath(path), h)); return h

        def guard(*paths):
            for p in map(os.path.abspath, paths):
                if any(q == p and not h.closed for q, h in hs): raise PermissionError(32, '另一个程序正在使用此文件', p)

        def rm(p): guard(p); real['remove'](p)
        def mv(a, b): guard(a, b); real['replace'](a, b)
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, 'src')); pack(os.path.join(d, 'src', 'p1.pk'), [('K5', b'\x00', b'AA')])
            from unittest import mock
            with mock.patch.object(srcpack, 'open', op, create=True), mock.patch.object(os, 'remove', rm), mock.patch.object(os, 'replace', mv):
                w = srcpack.writer(d); w.put('K6', b'BB', b'\x01'); w.flush()
                print('【负对照开始】', flush=True)
                with self.assertRaises(PermissionError): rm(w.f.name)   # 负对照：桩真的会拦
                print('【负对照结束】', flush=True)
                srcpack.consolidate(d)
                srcpack.consolidate(d)   # 再合一遍：p0.pk 自己就是来源，换名前也得关
            self.assertEqual(read(os.path.join(d, 'src', 'p0.pk')), {'K5': (b'\x00', b'AA'), 'K6': (b'\x01', b'BB')})
            self.assertEqual(os.listdir(os.path.join(d, 'src')), ['p0.pk'])

    def test_put_after_consolidate(self):
        with tempfile.TemporaryDirectory() as d:
            w = srcpack.writer(d); w.put('K7', b'AA', b'\x00'); w.flush(); srcpack.consolidate(d)
            w = srcpack.writer(d); w.put('K8', b'BB', b'\x00'); w.flush(); srcpack.consolidate(d)
            self.assertEqual(sorted(read(os.path.join(d, 'src', 'p0.pk'))), ['K7', 'K8'])


class ExtractBlobMin(unittest.TestCase):
    """抽取端任务内的同键取舍（nxsh_extract.put_blob）：同一键两份内容、两种到达顺序，留下字节序最小的那份"""

    def test_two_arrival_orders(self):
        root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
        sys.path.insert(0, os.path.join(root, 'pack', 'onphone', 'pyshim'))
        sys.path.insert(0, os.path.join(root, 'graphics', 'tools', 'shbake'))
        import nxsh_extract
        # 手写期望：控制段 b'\x00\x00' < b'\x00\x01'，所以第二份胜
        a = (b'AAAA', b'\x00\x01')
        b = (b'ZZZZ', b'\x00\x00')
        for order in ((a, b), (b, a)):
            blobs = {}
            for code, ctl in order:
                nxsh_extract.put_blob(blobs, 'K', code, ctl)
            self.assertEqual(blobs['K'], b, f'到达顺序 {order} 选错')

    def test_tie_goes_to_code(self):
        # 控制段相同 → 比机器码：b'AA' < b'AB'
        sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'graphics', 'tools', 'shbake'))
        import nxsh_extract
        for order in (((b'AB', b'\x00'), (b'AA', b'\x00')), ((b'AA', b'\x00'), (b'AB', b'\x00'))):
            blobs = {}
            for code, ctl in order:
                nxsh_extract.put_blob(blobs, 'K', code, ctl)
            self.assertEqual(blobs['K'], (b'AA', b'\x00'))


if __name__ == '__main__':
    unittest.main()
