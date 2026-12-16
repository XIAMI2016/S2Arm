#!/usr/bin/env python3
"""pack/jobs/core.clone_tree：真机测试链收资源包（ipa.adopt_product）把整棵资源包克隆进游戏库。
期望手写：内容、相对路径与源一致；源里有软链时逐文件跟随软链拷成实体（同改前 copytree 的口径），不把软链原样留进游戏库"""
import os
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pack" / "jobs"))
import core  # noqa: E402


def tree(root):
    return {p.relative_to(root).as_posix(): (p.is_symlink(), p.read_bytes() if p.is_file() else None) for p in sorted(Path(root).rglob("*"))}


class CloneTree(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory(); self.d = Path(self.td.name)
        src = self.d / "src"; (src / "shaders/direct/pipelines").mkdir(parents=True)
        for i in range(300): (src / f"shaders/direct/pipelines/{i:04d}.bin").write_bytes(bytes([i % 256]) * (i + 1))
        (src / "index.tsv").write_text("a\t1\tx\n"); (src / "空.bin").write_bytes(b"")
        self.src = src

    def tearDown(self): self.td.cleanup()

    def test_whole_tree_arrives_with_same_bytes(self):
        whole = core.clone_tree(self.src, self.d / "out")
        self.assertEqual(tree(self.d / "out"), tree(self.src))
        if sys.platform == "darwin":   # Mac 临时目录在 APFS 系统卷上：整棵一次克隆成
            self.assertTrue(whole)

    def test_symlink_in_source_is_copied_as_content(self):
        (self.d / "outside.bin").write_bytes(b"real")
        os.symlink(self.d / "outside.bin", self.src / "link.bin")
        self.assertFalse(core.clone_tree(self.src, self.d / "out"))
        got = self.d / "out" / "link.bin"
        self.assertFalse(got.is_symlink()); self.assertEqual(got.read_bytes(), b"real")

    @unittest.skipUnless(sys.platform == "darwin", "整棵克隆只在 Mac APFS 上")
    def test_same_volume_clone_takes_no_new_blocks(self):
        # 12-09：收资源包（ipa.adopt_product）同盘必须克隆、不占新块（26 GB 的镜像整份复制会把测试数据盘写满）。
        #   12-10 改尺子：原先量卷上可用空间，门禁机同时有别的作业在写 / 删，读数跟着别人动，main fb38626b3 上红过。
        #   现在直接问 APFS 每个偏移落在盘上哪个物理位置（fcntl F_LOG2PHYS_EXT）：克隆与源共用同一批块，物理位置相同；
        #   整份复制（shutil.copytree）写了新块，物理位置不同——同一把尺子量出两种结果，证明尺子量得出。只看这几个文件自己，不受别的进程影响。
        #   期望（手写）：8 MiB 文件取 0 / 4 MiB / 末 1 MiB 三处，克隆与源物理位置全部相同；整份复制三处全部不同
        big = self.src / "romfs.img"
        with open(big, "wb") as f:
            f.write(os.urandom(8 << 20)); f.flush(); os.fsync(f.fileno())   # 落盘后才有物理位置（延迟分配时问不到）
        whole = core.clone_tree(self.src, self.d / "clone")
        import shutil
        shutil.copytree(self.src, self.d / "copy")
        offsets = (0, 4 << 20, 7 << 20)
        src_at = [phys(big, o) for o in offsets]
        self.assertEqual([phys(self.d / "clone/romfs.img", o) for o in offsets], src_at, "同卷克隆的数据不在源的块上：占了新块")
        copy_at = [phys(self.d / "copy/romfs.img", o) for o in offsets]
        self.assertTrue(all(c != s for c, s in zip(copy_at, src_at)), f"整份复制也落在源的块上：尺子量不出差别 {copy_at} / {src_at}")
        self.assertTrue(whole)
        self.assertEqual((self.d / "clone/romfs.img").read_bytes(), big.read_bytes())


def phys(path, offset):
    """文件 offset 处的数据在盘上的物理字节偏移（macOS fcntl F_LOG2PHYS_EXT；struct log2phys 按 4 字节对齐：u32 flags、off_t contigbytes、off_t devoffset）"""
    import fcntl
    import struct
    F_LOG2PHYS_EXT = 65
    fd = os.open(path, os.O_RDONLY)
    try:
        out = fcntl.fcntl(fd, F_LOG2PHYS_EXT, struct.pack("=Iqq", 0, 1 << 20, offset))
    finally:
        os.close(fd)
    return struct.unpack("=Iqq", out)[2]

if __name__ == "__main__":
    unittest.main()
