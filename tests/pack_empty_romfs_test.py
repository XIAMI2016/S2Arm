#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Empty standard RomFS containers must survive resource packaging."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PACK = Path(os.environ.get("S2A_TEST_PACK_FILE", ROOT / "pack/pack.py"))


class EmptyRomfsTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="s2arm-empty-romfs-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.source = self.root / "source"
        self.source.mkdir()
        # Standard header and root directory; no file metadata or payload.
        end = 0xFFFFFFFF
        self.blob = struct.pack("<10Q", 0x50, 0x50, 4, 0x54, 24,
                                0x6C, 4, 0x70, 0, 0x70)
        self.blob += struct.pack("<I6II", end, 0, end, end, end, end, 0, end)
        (self.source / "romfs.std").write_bytes(self.blob)
        self.output = self.root / "pack.files"
        self.args = [str(self.output), f"romfs={self.source / 'romfs'}"]

    def run_script(self, script, *args):
        result = subprocess.run([sys.executable, str(script), *args],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result

    def pack(self):
        self.run_script(PACK, *self.args)

    def verify(self):
        result = self.run_script(ROOT / "pack/verify.py", *self.args)
        self.assertFalse(Path(str(self.output) + ".verify_warn.txt").exists(),
                         result.stdout)

    def test_empty_container_is_copied_and_verified(self):
        self.pack()
        self.verify()
        self.assertEqual((self.output / "romfs.std").read_bytes(), self.blob)
        self.assertEqual((self.output / "index.tsv").read_bytes(), b"")

    def test_empty_container_with_other_resources(self):
        npdm = self.source / "main.npdm"
        npdm.write_bytes(b"synthetic npdm")
        self.args.append(f"exefs/main.npdm={npdm}")
        self.pack()
        self.assertEqual((self.output / "romfs.std").read_bytes(), self.blob)
        self.assertEqual((self.output / "exefs/main.npdm").read_bytes(),
                         b"synthetic npdm")
        self.verify()

    def test_missing_container_invalidates_check_and_is_repaired(self):
        self.pack()
        self.run_script(PACK, *self.args, "--check")
        (self.output / "romfs.std").unlink()
        result = subprocess.run([sys.executable, str(PACK), *self.args, "--check"],
                                capture_output=True)
        self.assertEqual(result.returncode, 1)
        self.pack()
        self.verify()

    # 12-11 维护者定（占盘 A）：没有块克隆的盘（Linux ext4 等）上资源包的 romfs.std 与解包那份共用一份数据（硬链接）、去写权限只读；
    #   「包里坏了 → 判坏 → 修好」不能因为共用就丢。期望手写，两种损坏最后都要字节正确，共用的平台修好后照旧共用：
    #   ① 原地写坏：共用时写不进去（只读，非 root）；写进去了（root 无视权限位，或 Mac 克隆不共用）→ --check 判坏（退 1）；
    #      源也跟着坏了（共用）→ 从原件重解（同一键出包每单先删解包目录重解：新文件换进源路径）再出包
    #   ② 换名写坏（删掉包里这个名字、写一份坏的）→ --check 判坏（退 1）→ 重出包从源修好
    def check_rc(self):
        return subprocess.run([sys.executable, str(PACK), *self.args, "--check"], capture_output=True).returncode

    def assert_repaired(self, shared):
        target, source = self.output / "romfs.std", self.source / "romfs.std"
        self.assertEqual(target.read_bytes(), self.blob)
        self.assertEqual(source.read_bytes(), self.blob)
        if shared:
            self.assertTrue(os.path.samefile(target, source))
        self.assertEqual(self.check_rc(), 0)

    def test_corrupt_in_place_is_refused_or_repaired_from_original(self):
        self.pack()
        target, source = self.output / "romfs.std", self.source / "romfs.std"
        shared = os.path.samefile(target, source)
        try:
            with open(target, "r+b") as f:
                f.write(b"X" * len(self.blob))
            wrote = True
        except PermissionError:
            wrote = False
        if not wrote:   # 共用、只读：写不进去，两份都没变
            self.assertTrue(shared)
            self.assertEqual(target.read_bytes(), self.blob)
            self.assertEqual(self.check_rc(), 0)
            return
        self.assertEqual(self.check_rc(), 1)
        if shared:   # 源同一份、一起坏了：从源再出包修不好（明确报红、不悄悄过），要从原件重解
            self.assertEqual(source.read_bytes(), b"X" * len(self.blob))
            p = subprocess.run([sys.executable, str(PACK), *self.args], capture_output=True, text=True)
            self.assertNotEqual(p.returncode, 0); self.assertIn("从原件重解", p.stdout + p.stderr)
            fresh = self.source / "romfs.std.new"
            fresh.write_bytes(self.blob); os.replace(fresh, source)
        self.pack()
        self.assert_repaired(shared)

    def test_corrupt_by_replacing_name_is_repaired(self):
        self.pack()
        target = self.output / "romfs.std"
        shared = os.path.samefile(target, self.source / "romfs.std")
        target.unlink(); target.write_bytes(b"X" * len(self.blob))
        self.assertEqual(self.check_rc(), 1)
        self.pack()
        self.assert_repaired(shared)
        self.verify()

    def test_nested_empty_container(self):
        self.args = [str(self.output), f"aoc/title/romfs={self.source / 'romfs'}"]
        self.pack()
        self.assertEqual((self.output / "aoc/title/romfs.std").read_bytes(),
                         self.blob)
        self.verify()


if __name__ == "__main__":
    unittest.main()
