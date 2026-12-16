#!/usr/bin/env python3
"""pack/resource_input_key.py 同款跨根摘要缓存单测（11-05 根修：产物根重新克隆后 inode / ctime 全变，18.6 万文件全部重采约 8 分钟）。
期望按规则手写，不用被测函数推：
  ① 原根算一次键：3 个文件全采（exefs/main、romfs/a、romfs/b）
  ② 同款新根 = 原根的拷贝（保留字节数与 mtime，inode / ctime 变）：键与原根相同，只重采 exefs/main（1 次）
  ③ 负对照：新根里 romfs/a 改了内容（同长、mtime 变）→ 重采 romfs/a，键变
  ④ 负对照：别的款（根名 @ 前不同）同内容 → 不借用，全采
  ⑤ 负对照（审计 P1-54 口径，同 tests/pkg_key_inputs_test.sh）：克隆根算过键后，原根里 romfs/a 原地改一个字节、mtime 改回原值
     （字节数 + mtime 与同款缓存一致、inode 不变、ctime 变）→ 必须重采 romfs/a，键变
  ⑥ 算键期间输入被改一次（11-29 010015100B514000「resource changed while hashing」整单失败）：romfs/a 第一次读时被 touch（内容不变、修改 / 变更时间变）→
     不抛错；键与没被改的同内容根相同；不写本根缓存（下次重算）；黄行写明 romfs/a 与「修改时间」
  ⑦ 一直在被改（每次读都 touch）：重读 3 次后照当前字节算 → 键同上、不写缓存、有黄行
  负对照：改前 ⑥ ⑦ 都抛 OSError('resource changed while hashing')，整单失败
"""
import os, shutil, sys, tempfile, time, unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'pack'))
import resource_input_key as rik  # noqa: E402


class TitleMemo(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory(prefix='rik-'); self.base = Path(self.t.name)
        r = self.base / 't0100aaaa@pkg-1'
        (r / 'exefs').mkdir(parents=True); (r / 'romfs').mkdir()
        (r / 'exefs/main').write_bytes(b'MAIN' * 100)
        (r / 'romfs/a').write_bytes(b'a' * 1000)
        (r / 'romfs/b').write_bytes(os.urandom(300 * 1024))   # 大于 2 × 64 KiB，走首尾抽样
        self.src = r
        self.reads = []
        real = rik.read_digest
        def counted(path, expected, full):
            self.reads.append(Path(path).relative_to(Path(path).parents[1]).as_posix()); return real(path, expected, full)
        self._real = real; rik.read_digest = counted

    def tearDown(self):
        rik.read_digest = self._real; self.t.cleanup()

    def clone(self, name):
        dst = self.base / name; shutil.copytree(self.src, dst, copy_function=shutil.copy2)   # copy2 保留 mtime，同 clonefile / cp -c
        return dst

    def test_clone_reuses_digests(self):
        k1 = rik.resource_key(self.src)
        self.assertEqual(sorted(self.reads), ['exefs/main', 'romfs/a', 'romfs/b'])
        self.reads.clear(); time.sleep(0.01)
        k2 = rik.resource_key(self.clone('t0100aaaa@pkg-2'))
        self.assertEqual(k2, k1, '同款克隆根内容没变：键相同')
        self.assertEqual(self.reads, ['exefs/main'], '只重算 exefs/main，romfs 按字节数 + mtime 复用')

    def test_changed_content_resamples(self):
        k1 = rik.resource_key(self.src); self.reads.clear()
        dst = self.clone('t0100aaaa@pkg-3'); time.sleep(0.01)
        (dst / 'romfs/a').write_bytes(b'z' * 1000)   # 同长改内容，mtime 自然变
        k3 = rik.resource_key(dst)
        self.assertIn('romfs/a', self.reads); self.assertNotIn('romfs/b', self.reads)
        self.assertNotEqual(k3, k1, '内容变了：键变')

    def test_other_title_not_borrowed(self):
        rik.resource_key(self.src); self.reads.clear()
        rik.resource_key(self.clone('t0100bbbb@pkg-1'))
        self.assertEqual(sorted(self.reads), ['exefs/main', 'romfs/a', 'romfs/b'], '别的款不借用摘要')

    def test_inplace_edit_same_mtime_resamples(self):
        k1 = rik.resource_key(self.src)
        rik.resource_key(self.clone('t0100aaaa@pkg-4'))   # 同款缓存此时记着克隆根那份（内容同原根）
        self.reads.clear(); time.sleep(0.01)
        a = self.src / 'romfs/a'; st = a.stat()
        with a.open('r+b') as f: f.seek(500); f.write(b'z')
        os.utime(a, ns=(st.st_atime_ns, st.st_mtime_ns))
        k5 = rik.resource_key(self.src)
        self.assertIn('romfs/a', self.reads, '本根原地改过（ctime 变）：不许借同款缓存')
        self.assertNotEqual(k5, k1, '内容变了：键变')


class ChangedWhileHashing(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory(prefix='rik-chg-'); self.base = Path(self.t.name)
        def make(name):
            r = self.base / name
            (r / 'exefs').mkdir(parents=True); (r / 'romfs').mkdir()
            (r / 'exefs/main').write_bytes(b'MAIN' * 100)
            (r / 'romfs/a').write_bytes(b'a' * 1000)
            (r / 'romfs/b').write_bytes(bytes(range(256)) * 1200)
            return r
        self.clean_key = rik.resource_key(make('t0100bbbb@pkg-1'))   # 没被改的同内容根
        self.root = make('t0100cccc@pkg-1')
        self._real = rik.read_digest

    def tearDown(self):
        rik.read_digest = self._real; self.t.cleanup()

    def run_with(self, times):
        n = {'k': 0}; real = self._real
        def touching(path, expected, full, *image):
            if Path(path).name == 'a' and n['k'] < times:
                n['k'] += 1; t = time.time() + n['k']; os.utime(path, (t, t))   # 内容不变，修改 / 变更时间变
            return real(path, expected, full, *image)
        rik.read_digest = touching
        import io, contextlib
        err = io.StringIO()
        handoff = self.base / 'resource-input.key'
        with contextlib.redirect_stderr(err), patch.dict(os.environ, {'S2A_RESOURCE_KEY_ONCE_FILE': str(handoff)}):
            key = rik.resource_key(self.root, handoff=True)
        self.assertFalse(handoff.exists(), '读数不稳，没有可交接的缓存快照')
        return key, err.getvalue()

    def test_changed_once(self):
        key, err = self.run_with(1)
        self.assertEqual(key, self.clean_key, '⑥ 内容没变：键与没被改的同内容根相同')
        self.assertIsNone(rik.load_memo(self.root.resolve()), '⑥ 读数不稳：不写本根缓存')
        self.assertIn('【黄】', err); self.assertIn('romfs/a', err); self.assertIn('修改时间', err)

    def test_keeps_changing(self):
        key, err = self.run_with(99)
        self.assertEqual(key, self.clean_key, '⑦ 一直在变：照当前字节算，键同上')
        self.assertIsNone(rik.load_memo(self.root.resolve()), '⑦ 不写本根缓存')
        self.assertIn('【黄】', err); self.assertIn('romfs/a', err)


class SharedAocLink(unittest.TestCase):
    """⑧ 一键出包 --consume（rik.SHARED）：产物根 aoc/ 里是指向解包那一份的绝对软链（clonedir --link）→ 按目标普通文件算，键与同字节真文件的根相同；
    负对照：不带开关时软链照旧拒绝（ValueError）。期望手写"""
    def setUp(self):
        self.t = tempfile.TemporaryDirectory(prefix='rik-aoc-'); b = Path(self.t.name)
        self.real, self.link = b / 't0100aaaa@real', b / 't0100aaaa@link'
        for r in (self.real, self.link):
            (r / 'exefs').mkdir(parents=True); (r / 'exefs/main').write_bytes(b'MAIN' * 100)
            (r / 'romfs').mkdir(); (r / 'romfs/a').write_bytes(b'a' * 1000)
            (r / 'aoc/1').mkdir(parents=True)
        data = os.urandom(200 * 1024)
        (self.real / 'aoc/1/data').write_bytes(data)
        (b / 'extract/aoc/1').mkdir(parents=True); (b / 'extract/aoc/1/data').write_bytes(data)
        os.symlink(b / 'extract/aoc/1/data', self.link / 'aoc/1/data')
        self.saved = rik.SHARED

    def tearDown(self):
        rik.SHARED = self.saved; self.t.cleanup()

    def test_link_counts_as_target(self):
        rik.SHARED = True
        self.assertEqual(rik.resource_key(self.link), rik.resource_key(self.real), '⑧ 软链按目标普通文件算：键与同字节真文件根相同')

    def test_link_rejected_without_consume(self):
        rik.SHARED = False
        with self.assertRaises(ValueError):
            rik.resource_key(self.link)


if __name__ == '__main__':
    unittest.main()
