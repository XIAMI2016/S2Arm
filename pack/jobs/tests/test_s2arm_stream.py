""".s2arm 边打边压（12-11 D-G3K5：原先整份 tar 拼进内存再整块压，几个 GB 的资源包派生件在内存紧的电脑上 ZstdError 内存不够）。
期望按 .s2arm 格式（install.write_s2arm 头注：ustar、首条 s2arm.json、次条 program/catalogue.json、其后各文件；整体一个带内容校验的 zstd 帧）手写，
不读被测实现推：整块压的入口 programs._compress 换成一调就抛的桩，证明不经它；解出的 tar 逐条核名字与内容；zstd 帧头描述字节第 2 位（内容校验）为 1。"""
import io
import json
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # pack/jobs：单独发现本文件时也能 import 作业层模块
import install
import programs


class S2armStream(unittest.TestCase):
    def test_streamed_container(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            a = d / "a.bin"; a.write_bytes(b"A" * 300_000)
            b = d / "b.txt"; b.write_bytes(b"shader lib bytes")
            cat = dict(name="测试", display_version="1.0", host_abi=1, chain="0be3f28548fd", rewriter_id="r", image="game.img", image_sha256="0" * 64)
            files = [("program/Games/x/a.bin", a), ("pack/shaders/direct/b.txt", b)]
            out = d / "0100000000010000.s2arm"
            def boom(*_a, **_k): raise AssertionError("整块压 programs._compress 被调用了")
            with patch.object(programs, "_compress", boom):
                got = install.write_s2arm(out, "0100000000010000", cat, files, source_sha="1" * 64, pack_id="p", signer=None)
            self.assertEqual(got, out)
            self.assertEqual([p.name for p in d.iterdir() if p.name.startswith(".")], [], "不留临时文件")
            raw = out.read_bytes()
            self.assertEqual(raw[:4], b"\x28\xb5\x2f\xfd", "zstd 帧魔数")
            self.assertTrue(raw[4] & 0x04, "帧头描述字节第 2 位：带内容校验（手机解完按它判包坏没坏）")
            with tarfile.open(fileobj=io.BytesIO(programs._decompress(raw)), mode="r:") as t:
                members = t.getmembers()
                self.assertEqual([m.name for m in members], ["s2arm.json", "program/catalogue.json", "program/Games/x/a.bin", "pack/shaders/direct/b.txt"])
                self.assertTrue(all(m.isfile() for m in members))
                head = json.loads(t.extractfile("s2arm.json").read())
                self.assertEqual((head["title_id"], head["pack"], head["signer"]), ("0100000000010000", "p", None))
                self.assertEqual(json.loads(t.extractfile("program/catalogue.json").read())["chain"], "0be3f28548fd")
                self.assertEqual(t.extractfile("program/Games/x/a.bin").read(), b"A" * 300_000)
                self.assertEqual(t.extractfile("pack/shaders/direct/b.txt").read(), b"shader lib bytes")

    def test_failure_leaves_no_partial(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            cat = dict(name="x", display_version="1", host_abi=1, chain="c", rewriter_id="r", image="i", image_sha256="0" * 64)
            long_name = "pack/" + "x" * 300   # ustar 放不下
            f = d / "f"; f.write_bytes(b"1")
            out = d / "g.s2arm"
            with self.assertRaises(Exception):
                install.write_s2arm(out, "0100000000010000", cat, [(long_name, f)], source_sha="1" * 64, pack_id="p", signer=None)
            self.assertFalse(out.exists())
            self.assertEqual([p.name for p in d.iterdir() if p.name.endswith(".partial")], [], "失败不留半个文件")


if __name__ == "__main__":
    unittest.main()
