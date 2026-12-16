#!/usr/bin/env python3
"""安卓首局预热随包种子整理（android/tools/vk_warm_seed.py）单测：python3 android/tests/vk_warm_seed_test.py

文件按宿主格式手写（程序清单版本 5：92 字节头 + Σ(112 字节条目头 + 两段 0x100 的 c1 + 4 + 规范输入原文补齐到 4) + 8；
管线清单 32 + n*388，见 android/native/nvn/nvn_vk_{prog,pipe}_warm.c），期望的目录名、条数、字节由测试自己算，不调被测实现：
  ① 一台设备一份（程序 P1 P2 + 管线 P1 P2 P9）→ 固定目录 seed/ 下：程序清单逐字节原样，管线清单只剩 P1 P2（P9 的程序不在），
     条数 2、校验和按手算 FNV-1a 重算
  ② 坏文件不收不崩：程序清单 FNV 坏、规范输入长度为 0；管线清单条目大小不符 → 程序照收、不带管线；旧名 programs-v1-*.bin 不看
  ③ 两份来源：取程序条目多的；换来源先后、换子目录名结果逐字节相同
  ④ 不同设备两份：只出一份（seed/），取条目多的那份，不按设备分目录
  ⑦ 不论翻译器闭包都收（12-02 定）：闭包 A / B 各记一份 → 同一个 seed/、取条目多的（闭包 B 那份），不打红；工具没有按闭包筛的参数
  ⑤ 没有来源 / 来源不存在：输出目录是空的、退 0、汇总行写「空」
  ⑥ 默认来源：S2A_VK_WARM_SOURCES 没给时读 <S2A_RUN_ROOT>/s2arm/vk_warm/<程序号>/
"""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, '..', 'tools', 'vk_warm_seed.py')


def read(path):
    with open(path, 'rb') as f: return f.read()


def fnv(b):   # 宿主清单的 FNV-1a 起始值是 1469598103934665603（nvn_vk_{prog,pipe}_warm.c 原样，不是标准的 14695981039346656037），照抄
    h = 1469598103934665603
    for x in b: h = ((h ^ x) * 0x100000001b3) % (1 << 64)
    return h


def ident(n): return bytes((n * 31 + i + 1) & 0xFF for i in range(32))


def sha8(s): return hashlib.sha256(s.encode()).digest()[:8]


def device_key(profile):   # 宿主口径：profile 原文去掉 translatorClosure / profileHash 两个值后的 SHA-256；这里的 profile 是不含这两个键的普通串
    return hashlib.sha256(profile.encode()).digest()


def blank_input(n, size=None):   # 规范输入原文（存盘形式）：工具只核结构（长度），内容随便；37 字节逼出补齐
    return b'S2AI1' + bytes([n]) * (32 if size is None else size)


def prog_file(ids, profile='profile-A', closure='closure-A', corrupt=False, input_len=None):
    hdr = struct.pack('<IIII', 0x31575053, 6, 112, len(ids)) + hashlib.sha256(profile.encode()).digest() + struct.pack('<i', 7) + sha8(closure) + device_key(profile)
    assert len(hdr) == 92
    def entry(n):
        x = blank_input(n)
        il = len(x) if input_len is None else input_len
        return (ident(n) + struct.pack('<I', 3) + bytes(40) + b'\x03\x02\x00\x00' + struct.pack('<IIIIIIQ', 0x100, 0x100, 0, 0, 0, 9, 1) + bytes([n]) * 0x200   # 112 字节头 + 两段 0x100 的 c1
                + struct.pack('<I', il) + x + bytes(-len(x) % 4))
    b = hdr + b''.join(entry(n) for n in ids)
    return b + struct.pack('<Q', fnv(b) ^ (1 if corrupt else 0)), 'programs-v6.bin'


DESC = 352   # nvn_vk_pipe_warm.h NVK_PW_DESC_BYTES
ENTRY = 32 + DESC + 4


def pipe_entry(n): return ident(n) + bytes([3]) + bytes([n]) * 351 + struct.pack('<I', 5)


def pipe_file(ids, entry_size=ENTRY):
    body = b''.join(pipe_entry(n) for n in ids)
    return b'S2APW1\0\0' + struct.pack('<IIII', 2, DESC, entry_size, len(ids)) + struct.pack('<Q', fnv(body)) + body


def put(d, name, b):
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, name), 'wb') as f: f.write(b)


def run(out, *srcs, env=None):
    e = dict(os.environ); e.pop('S2A_VK_WARM_SOURCES', None); e.update(env or {})
    r = subprocess.run([sys.executable, TOOL, out, '0100AAAA00000000', *srcs], capture_output=True, text=True, env=e)
    return r.returncode, r.stdout


def tree(d):
    res = {}
    for root, _, files in os.walk(d):
        for f in files:
            p = os.path.join(root, f); res[os.path.relpath(p, d)] = read(p)
    return res


class T(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory(); self.d = self.t.name
        self.dir_a = 'seed'   # 每款一份、固定目录名（同宿主 NVK_PROG_WARM_SEED_DIR）

    def tearDown(self): self.t.cleanup()

    def test_preserves_v3_late_depth_recipe(self):
        programs, name = prog_file([1])
        src = os.path.join(self.d, 'src-v3')
        put(src, name, programs)
        late = bytearray(pipe_entry(1))
        late[32 + DESC - 1] = 2
        records = pipe_entry(1) + late
        v3 = b'S2APW1\0\0' + struct.pack('<IIIIQ', 3, DESC, ENTRY, 2, fnv(records)) + records
        put(src, 'pipes-v2-352.bin', pipe_file([1]))
        put(src, 'pipes-v3-352.bin', v3)
        out = os.path.join(self.d, 'out-v3')
        code, log = run(out, src)
        self.assertEqual(code, 0, log)
        result = tree(out)
        self.assertEqual(result[f'{self.dir_a}/pipes-v3-352.bin'], v3)
        self.assertNotIn(f'{self.dir_a}/pipes-v2-352.bin', result)

    def test_1_pair_and_filter(self):
        pb, pn = prog_file([1, 2]); src = os.path.join(self.d, 'src')
        put(src, pn, pb); put(src, 'pipes-v2-352.bin', pipe_file([1, 2, 9]))
        rc, out = run(os.path.join(self.d, 'out'), src)
        self.assertEqual(rc, 0, out)
        got = tree(os.path.join(self.d, 'out'))
        self.assertEqual(sorted(got), sorted([f'{self.dir_a}/{pn}', f'{self.dir_a}/pipes-v2-352.bin']))
        self.assertEqual(got[f'{self.dir_a}/{pn}'], pb)
        body = pipe_entry(1) + pipe_entry(2)
        want = b'S2APW1\0\0' + struct.pack('<IIII', 2, DESC, ENTRY, 2) + struct.pack('<Q', fnv(body)) + body
        self.assertEqual(got[f'{self.dir_a}/pipes-v2-352.bin'], want)
        self.assertIn('程序 2 条、管线 2 条（程序不在的管线 1 条不收）', out)

    def test_2_bad_files_skipped(self):
        pb, pn = prog_file([1, 2]); bad, _ = prog_file([3], corrupt=True); zero, _ = prog_file([4], input_len=0)
        src = os.path.join(self.d, 'src')
        put(src, pn, pb); put(src, 'pipes-v2-352.bin', pipe_file([1], entry_size=ENTRY + 12))
        put(os.path.join(src, 'b'), pn, bad)                                  # 校验和坏
        put(os.path.join(src, 'c'), pn, zero)                                 # 规范输入长度 0
        put(os.path.join(src, 'd'), 'programs-v1-0000000000000000.bin', pb)   # 旧名：不看（不打行）
        rc, out = run(os.path.join(self.d, 'out'), src)
        self.assertEqual(rc, 0, out)
        got = tree(os.path.join(self.d, 'out'))
        self.assertEqual(sorted(got), [f'{self.dir_a}/{pn}'])
        self.assertEqual(out.count('【黄】'), 3, out)

    def test_3_bigger_wins_order_free(self):
        p2, pn = prog_file([1, 2]); p3, _ = prog_file([1, 2, 3])
        a, b = os.path.join(self.d, 'a'), os.path.join(self.d, 'b')
        put(a, pn, p2); put(b, pn, p3); put(b, 'pipes-v2-352.bin', pipe_file([3]))
        run(os.path.join(self.d, 'o1'), a, b); run(os.path.join(self.d, 'o2'), b, a)
        x, y = os.path.join(self.d, 'x'), os.path.join(self.d, 'y')
        put(os.path.join(x, 'zz'), pn, p2); put(os.path.join(x, 'aa'), pn, p3); put(os.path.join(x, 'aa'), 'pipes-v2-352.bin', pipe_file([3]))
        run(os.path.join(self.d, 'o3'), x)
        o1, o2, o3 = (tree(os.path.join(self.d, k)) for k in ('o1', 'o2', 'o3'))
        self.assertEqual(o1[f'{self.dir_a}/{pn}'], p3)
        self.assertEqual(o1, o2); self.assertEqual(o1, o3)

    def test_4_two_profiles(self):
        pa, pn = prog_file([1]); pbb, _ = prog_file([2, 3], profile='profile-B')
        put(os.path.join(self.d, 's', '1'), pn, pa); put(os.path.join(self.d, 's', '2'), pn, pbb)
        rc, out = run(os.path.join(self.d, 'out'), os.path.join(self.d, 's'))
        self.assertEqual(rc, 0, out)
        got = tree(os.path.join(self.d, 'out'))
        self.assertEqual(sorted(got), [f'{self.dir_a}/{pn}'])
        self.assertEqual(got[f'{self.dir_a}/{pn}'], pbb)   # 别的设备记的那份条目多：照收，不分目录

    def test_5_no_source(self):
        rc, out = run(os.path.join(self.d, 'out'), os.path.join(self.d, 'nope'))
        self.assertEqual(rc, 0); self.assertEqual(tree(os.path.join(self.d, 'out')), {}); self.assertIn('空', out)

    def test_6_default_source(self):
        pb, pn = prog_file([1]); put(os.path.join(self.d, 'run', 's2arm', 'vk_warm', '0100AAAA00000000'), pn, pb)
        rc, out = run(os.path.join(self.d, 'out'), env={'S2A_RUN_ROOT': os.path.join(self.d, 'run')})
        self.assertEqual(rc, 0, out); self.assertEqual(sorted(tree(os.path.join(self.d, 'out'))), [f'{self.dir_a}/{pn}'])

    def test_7_any_closure(self):
        pa, pn = prog_file([1, 2], closure='closure-A'); pbb, _ = prog_file([1, 2, 3], closure='closure-B')
        put(os.path.join(self.d, 's', 'a'), pn, pa); put(os.path.join(self.d, 's', 'b'), pn, pbb)
        rc, out = run(os.path.join(self.d, 'out'), os.path.join(self.d, 's'))
        self.assertEqual(rc, 0, out)
        got = tree(os.path.join(self.d, 'out'))
        self.assertEqual(sorted(got), [f'{self.dir_a}/{pn}'])
        self.assertEqual(got[f'{self.dir_a}/{pn}'], pbb)   # 闭包 B 那份条目多：照收，不因闭包不同落选
        self.assertNotIn('【红】', out)
        self.assertNotIn('--closure', read(TOOL).decode())


if __name__ == '__main__':
    unittest.main(verbosity=2)
