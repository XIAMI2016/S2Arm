# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""S 级升级补可读瓦片版着色器（pack/jobs/sgrade_bf.py 与 rewrite_refresh._refresh_bf_ios）。合成目录夹具，期望值按写进去的内容手算；
整份重出（rebuild：跑出包阶段脚本）桩掉——它的真跑验收是010074F013262000 Mac 产物根实测（见提交说明）"""
import contextlib
import hashlib
import json
import shutil
import struct
import subprocess
import sys
import os
import tempfile
import types
import unittest
from pathlib import Path
from unittest.mock import patch

import jobcase  # noqa: F401  把 pack/jobs 加进路径（同其他作业层单测）
import rewrite_refresh as rr
import sgrade_bf
from core import Failure


FULL_JSON = json.dumps(dict(built=115, merge=dict(direct=3, s2arm=115)))                        # 0.8.3 及以前的完整库（没有 extract_lost）
LOST_JSON = json.dumps(dict(built=3, merge=dict(direct=3, s2arm=0)))                            # 同一款丢了一路抽取（12-14 实测的计数）


def setUpModule():
    # 临时目录放哪（library.scratch_root，跟着游戏走）另在 test_space_measured 测；这里的合成作业没有游戏库，临时活放私有目录
    p = patch.object(sgrade_bf, "_scratch", lambda c, g: c.private); p.start(); unittest.addModuleCleanup(p.stop)


class AddToPack(unittest.TestCase):
    def test_rows_under_prefix_replaced_and_manifest_rewritten(self):
        with tempfile.TemporaryDirectory() as t:
            p = Path(t)
            (p / "index.tsv").write_text("game.img\t1\taa\nshaders/direct/b-c/bf/lib.idx\t5\told\n", encoding="utf-8")
            (p / "manifest.json").write_text(json.dumps({"version": 2, "files": 2, "total": 6, "index_sha256": "x"}), encoding="utf-8")
            (p / "shaders/direct/b-c/bf").mkdir(parents=True); (p / "shaders/direct/b-c/bf/lib.idx").write_bytes(b"abc")
            pid = sgrade_bf.add_to_pack(p, "shaders/direct/b-c/bf/", ["shaders/direct/b-c/bf/lib.idx"])
            want = "game.img\t1\taa\nshaders/direct/b-c/bf/lib.idx\t3\t" + hashlib.sha256(b"abc").hexdigest() + "\n"
            self.assertEqual((p / "index.tsv").read_text(encoding="utf-8"), want)
            m = json.loads((p / "manifest.json").read_text(encoding="utf-8"))
            self.assertEqual((m["files"], m["total"], m["index_sha256"], m["version"]), (2, 4, hashlib.sha256(want.encode()).hexdigest(), 2))
            self.assertEqual(pid, m["index_sha256"], "返回新资源包号（game.json ios.pack，put_game 据此判要推）")


class RefreshBfIos(unittest.TestCase):
    def setUp(self):
        self.info = {"A": {"ios": {"bfGen": sgrade_bf.BF_GEN}}, "B": {"ios": {}}, "C": {"ios": {"bfGen": 0}}, "D": {"ios": {}}}
        self.events = []
        self.c = types.SimpleNamespace(emit=lambda kind, msg="", **k: self.events.append(msg),
                                       catalog=lambda: {"games": [{"id": g, "name": g + "游戏"} for g in "ABCD"]})

    def test_four_outcomes(self):
        called = []
        def up(c, g):
            called.append(g)
            if g == "D":
                raise Failure("重出失败")
            return {"B": "updated", "C": "unavailable"}[g]
        with patch.object(rr.layout, "game_info", side_effect=lambda c, g: self.info[g]), \
             patch.object(rr.layout, "update_info", side_effect=lambda c, g, **f: self.info[g].update(f)), \
             patch.object(sgrade_bf, "upgrade_ios", side_effect=up):
            self.assertEqual(rr._refresh_bf_ios(self.c, ["A", "B", "C", "D"]), ["B"])
        self.assertEqual(called, ["B", "C", "D"], "代数已是本引擎的（A）不重出")
        self.assertEqual(self.info["C"]["ios"].get("bfMissing"), sgrade_bf.BF_GEN, "取不到原料：记这一代，「更新 iPhone」不再因它重组容器")
        self.assertNotIn("bfMissing", self.info["D"]["ios"], "出错不是缺原料：不记，下次再试")
        self.assertTrue(any("C游戏" in e and "需要原件" in e and "B游戏" not in e for e in self.events), self.events)
        self.assertTrue(any(e.startswith("【红】D游戏") for e in self.events), self.events)

    def test_due(self):
        with patch.object(sgrade_bf.layout, "game_info", side_effect=lambda c, g: self.info[g]), \
             patch.object(sgrade_bf.layout, "ios_pack", return_value=Path("/nonexistent")), \
             patch.object(sgrade_bf, "lib_dir", return_value=Path("/x/b-c")):
            self.info["C"]["ios"]["bfMissing"] = sgrade_bf.BF_GEN
            self.assertEqual([g for g in "ABCD" if sgrade_bf.due(self.c, g)], ["B", "D"], "A 已是本代、C 本代缺原料试过")


class UpgradeMac(unittest.TestCase):
    def test_swap_and_manifest(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); rt = t / "runtime"; (rt / "romfs").mkdir(parents=True); (rt / "shaders/direct").mkdir(parents=True)
            (rt / "shaders/direct/keys.tsv").write_text("old\n"); (rt / "shaders/direct/old_only.tsv").write_text("o")
            (rt / "manifest.json").write_text(json.dumps({"files": {"main.patched.bin": [3, ""], "shaders/direct/keys.tsv": [4, ""],
                                                                    "shaders/direct/old_only.tsv": [1, ""]}, "rewriterId": "r"}))
            new = t / "new"; (new / "b-c").mkdir(parents=True); (new / "keys.tsv").write_text("k1\nk2\n"); (new / "b-c/lib.idx").write_bytes(b"12345")
            locks = []
            @contextlib.contextmanager
            def lock():
                locks.append(1); yield True
            (t / "engine.json").write_text(json.dumps({"version": "0.6.3"}))   # built_by / built_older 读发版号
            c = types.SimpleNamespace(emit=lambda *a, **k: None, private=t, engine=t, library=t)
            with patch.object(sgrade_bf, "rebuild", return_value=new):
                self.assertTrue(sgrade_bf.upgrade_mac(c, "G", rt, lock))
                m = json.loads((rt / "manifest.json").read_text())
                self.assertEqual(m["files"], {"main.patched.bin": [3, ""], "shaders/direct/keys.tsv": [6, ""], "shaders/direct/b-c/lib.idx": [5, ""]})
                self.assertEqual((m["bfGen"], m["rewriterId"]), (sgrade_bf.BF_GEN, "r"))
                self.assertEqual(sorted(p.relative_to(rt).as_posix() for p in rt.rglob("*") if p.is_file() and "shaders" in p.parts),
                                 ["shaders/direct/b-c/lib.idx", "shaders/direct/keys.tsv"], "旧库整份换掉、不留临时目录")
                self.assertEqual(locks, [1], "换库在锁里做一次")
                self.assertFalse(sgrade_bf.upgrade_mac(c, "G", rt, lock), "代数已是本引擎的：不再重出")

    def test_old_lib_generation_and_shader_miss_rebuild_and_record(self):
        """11-21：_bf 代数已是本引擎的、但库内容代数（libGen）旧 / 现场漏翻且库是旧版启动器出的（shaderMiss）→ 照样重出，
        并记本版 libGen 与 builtBy，「建议更新」里 Mac 那份的原因随之消掉（原先只认 bfGen，点了更新永远消不掉）。期望手写"""
        import host_update
        for label, extra, miss in (("libGen 旧", {}, 0), ("shaderMiss", {"libGen": host_update.LIB_GEN, "builtBy": {"version": "0.6.0"}}, 3)):
            with self.subTest(label), tempfile.TemporaryDirectory() as t:
                t = Path(t); rt = t / "runtime"; (rt / "romfs").mkdir(parents=True); (rt / "shaders/direct").mkdir(parents=True)
                (rt / "shaders/direct/keys.tsv").write_text("old\n")
                (rt / "manifest.json").write_text(json.dumps(dict({"files": {"shaders/direct/keys.tsv": [4, ""]}, "bfGen": sgrade_bf.BF_GEN}, **extra)))
                if miss:
                    (t / "temp/G").mkdir(parents=True); (t / "temp/G/shader_fallback.json").write_text(json.dumps({"count": miss}))
                (t / "engine.json").write_text(json.dumps({"version": "0.6.3"}))
                new = t / "new"; (new / "b-c").mkdir(parents=True); (new / "keys.tsv").write_text("k\n"); (new / "b-c/lib.idx").write_bytes(b"1")
                c = types.SimpleNamespace(emit=lambda *a, **k: None, private=t, engine=t, library=t)
                with patch.object(sgrade_bf, "rebuild", return_value=new):
                    self.assertTrue(sgrade_bf.upgrade_mac(c, "G", rt))
                    m = json.loads((rt / "manifest.json").read_text())
                    self.assertEqual((m["libGen"], m["builtBy"]["version"]), (host_update.LIB_GEN, "0.6.3"))
                    self.assertFalse(sgrade_bf.mac_due(c, "G", m, rt), "更新完：Mac 那份不再要更新")
                    self.assertFalse(sgrade_bf.upgrade_mac(c, "G", rt), "再点：不再重出")

    def test_translator_fix_for_mac_rebuilds_and_records_xfp(self):
        """翻译器修复清单 mac 那一档：期望手写——清单 release 0.6.3 X0 → step X0→X1（键 k）。Mac 运行版本是 0.6.3 出的、库里有 k：
        标 mac 的 → 判要重出，重出后清单记新库的翻译器指纹 X1，不再判要更新（点完消掉）；同一个键只标 ios → Mac 那份不判。
        反证：mac_due 去掉 xlateFix 那一项，第一条红；_upgrade_mac 不记 xlateFp，「重出后不再要」红"""
        import host_update
        k = "00000000000000a1"
        for plat, due in (("mac", True), ("ios", False), ("mac,ios", True)):
            with self.subTest(plat), tempfile.TemporaryDirectory() as t:
                t = Path(t); rt = t / "runtime"; (rt / "romfs").mkdir(parents=True); (rt / "shaders/direct").mkdir(parents=True)
                (rt / "shaders/direct/keys.tsv").write_text(k + "\n")
                (rt / "manifest.json").write_text(json.dumps({"files": {"shaders/direct/keys.tsv": [17, ""]}, "bfGen": sgrade_bf.BF_GEN,
                                                              "libGen": host_update.LIB_GEN, "builtBy": {"version": "0.6.3"}}))
                (t / "engine.json").write_text(json.dumps({"version": "0.6.3"}))
                (t / "translator").mkdir(); (t / "translator/xlate_affected.tsv").write_text(f"release\t0.6.3\tX0\nstep\tX0\tX1\t1\t修复\nkey\tX1\t{k}\t{plat}\n")
                new = t / "new"; (new / "b-c").mkdir(parents=True); (new / "keys.tsv").write_text(k + "\n"); (new / "b-c/lib.idx").write_bytes(b"1")
                (new / "b-c/inputs.tsv").write_text("xfp\tX1\n")
                c = types.SimpleNamespace(emit=lambda *a, **k: None, private=t, engine=t, library=t)
                m0 = json.loads((rt / "manifest.json").read_text())
                self.assertEqual(sgrade_bf.mac_due(c, "G", m0, rt), due)
                self.assertEqual(host_update.mac_xlate_fix(c, "G", m0, rt), due, "「建议更新」与「更新这款」同一判据")
                with patch.object(sgrade_bf, "rebuild", return_value=new):
                    self.assertEqual(sgrade_bf.upgrade_mac(c, "G", rt), due)
                if due:
                    m = json.loads((rt / "manifest.json").read_text())
                    self.assertEqual(m.get("xlateFp"), "X1", "记新库的翻译器指纹")
                    self.assertFalse(sgrade_bf.mac_due(c, "G", m, rt), "重出后：不再要更新")

    def test_vulkan_gl_game_records_without_rebuild(self):
        """D-RAKK（mac/0.6.5，0100CD801CE5E000）：Vulkan / OpenGL 款的 Mac 运行版本只有空的直连目录、库代数没记 → 原先判要重出，
        重出必「不完整」，每点「更新这款」整单失败。期望（手写）：不调重出、不动库文件，记本版 bfGen / libGen，之后 mac_due 不再判要更新；
        NVN 款（判成 nvn）照旧重出"""
        import host_update
        for api, rebuilt in (("gl", False), ("vulkan", False), ("nvn", True)):
            with self.subTest(api), tempfile.TemporaryDirectory() as t:
                t = Path(t); rt = t / "runtime"; (rt / "romfs").mkdir(parents=True); (rt / "shaders/direct").mkdir(parents=True)
                (rt / "shaders/direct/keys.tsv").write_text("")
                (rt / "manifest.json").write_text(json.dumps({"files": {"shaders/direct/keys.tsv": [0, ""]}}))
                (t / "engine.json").write_text(json.dumps({"version": "0.6.5"}))
                new = t / "new"; (new / "b-c").mkdir(parents=True); (new / "keys.tsv").write_text("k\n"); (new / "b-c/lib.idx").write_bytes(b"1")
                c = types.SimpleNamespace(emit=lambda *a, **k: None, private=t, engine=t, library=t)
                calls = []
                with patch.object(sgrade_bf, "gfx_api", return_value=api), \
                        patch.object(sgrade_bf, "rebuild", side_effect=lambda *a, **k: calls.append(1) or new):
                    self.assertTrue(sgrade_bf.mac_due(c, "G", json.loads((rt / "manifest.json").read_text()), rt), "库代数没记：判要更新")
                    self.assertEqual(sgrade_bf.upgrade_mac(c, "G", rt), rebuilt)
                    m = json.loads((rt / "manifest.json").read_text())
                    self.assertEqual((bool(calls), m.get("libGen"), m.get("bfGen")), (rebuilt, host_update.LIB_GEN, sgrade_bf.BF_GEN))
                    self.assertFalse(sgrade_bf.mac_due(c, "G", m, rt), "做完：不再判要更新")
                    if not rebuilt:
                        self.assertEqual(sorted(p.name for p in (rt / "shaders/direct").iterdir()), ["keys.tsv"], "库目录不动")

    def test_gfx_api_unknown_without_exefs(self):
        c = types.SimpleNamespace(engine=Path(__file__).resolve().parents[3])
        with tempfile.TemporaryDirectory() as t:
            self.assertEqual(sgrade_bf.gfx_api(c, t), "unknown", "没有 exefs：判不了，调用方照旧按 NVN 走")

    def test_busy_gives_up_without_touching(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); rt = t / "runtime"; (rt / "romfs").mkdir(parents=True); (rt / "shaders/direct").mkdir(parents=True)
            (rt / "shaders/direct/keys.tsv").write_text("old\n"); m0 = json.dumps({"files": {"shaders/direct/keys.tsv": [4, ""]}})
            (rt / "manifest.json").write_text(m0)
            new = t / "new"; (new / "b-c").mkdir(parents=True); (new / "keys.tsv").write_text("k\n"); (new / "b-c/lib.idx").write_bytes(b"1")
            @contextlib.contextmanager
            def busy():
                yield False
            (t / "engine.json").write_text(json.dumps({"version": "0.6.3"}))   # built_by / built_older 读发版号
            c = types.SimpleNamespace(emit=lambda *a, **k: None, private=t, engine=t, library=t)
            with patch.object(sgrade_bf, "rebuild", return_value=new):
                self.assertFalse(sgrade_bf.upgrade_mac(c, "G", rt, busy), "玩家正在开局：这次放弃")
            self.assertEqual(((rt / "shaders/direct/keys.tsv").read_text(), (rt / "manifest.json").read_text()), ("old\n", m0), "运行版本与清单一个字节不动、不记代数")
            self.assertFalse((rt / "shaders/direct.sgbf").exists(), "不留临时目录")

    def test_mac_runtime_with_game_img(self):
        # 一款一份资源（0.6.0）：Mac 运行版本只有 game.img（iPhone 资源包那份的硬链接）、没有 romfs.std / romfs/：重出时 rebuild 看到的 romfs.std
        #   = game.img 的 RomFS 段（字节手写对比），补完删掉，game.img 不动
        import os
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); rt = t / "runtime"; (rt / "shaders/direct").mkdir(parents=True)
            engine = Path(sgrade_bf.__file__).resolve().parents[2]
            img = sgrade_bf._img(types.SimpleNamespace(engine=engine))
            seg = os.urandom(50001); ro = img.PAGE
            with open(rt / "game.img", "wb") as f:
                f.write(img.HDR.pack(img.MAGIC, img.FORMAT, 0, b"0100AAAA00000000", b"", ro, len(seg), ro + len(seg), 0, ro + len(seg)))
                f.seek(ro); f.write(seg)
            before = (rt / "game.img").read_bytes()
            (rt / "shaders/direct/keys.tsv").write_text("old\n")
            (rt / "manifest.json").write_text(json.dumps({"files": {"game.img": [len(before), ""], "shaders/direct/keys.tsv": [4, ""]}}))
            new = t / "new"; new.mkdir(); (new / "keys.tsv").write_text("k\n")
            seen = []
            def rebuild(c, gid, runtime, target, tmp, **k):
                seen.append((runtime / "romfs.std").read_bytes()); return new
            c = types.SimpleNamespace(emit=lambda *a, **k: None, private=t, engine=engine)
            with patch.object(sgrade_bf, "rebuild", rebuild):
                self.assertTrue(sgrade_bf.upgrade_mac(c, "G", rt, None))
            self.assertEqual(seen, [seg], "重出看到的 romfs.std = RomFS 段")
            self.assertFalse((rt / "romfs.std").exists(), "补完删掉临时 romfs.std")
            self.assertEqual((rt / "game.img").read_bytes(), before, "game.img 不动")


class IosInputsImage(unittest.TestCase):
    def test_romfs_segment_becomes_image_byte_for_byte(self):
        # iPhone 款从 game.img 取材：标准 RomFS 段原样拷成临时产物根的 romfs.std（段内容按写进去的字节手写对比：不多不少），不展开成 romfs/ 散文件；
        #   其余条目（aoc/…）照旧放回产物根
        import os
        import struct
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); engine = Path(sgrade_bf.__file__).resolve().parents[2]
            c = types.SimpleNamespace(engine=engine)
            img = sgrade_bf._img(c)
            seg, aoc = os.urandom(70001), b"dlc payload"
            ro = img.PAGE; ao = img.up(ro + len(seg)); toc = img.toc_bytes([("aoc/1/data", ao, len(aoc))]); to = img.up(ao + len(aoc))
            pack, kit, exefs = t / "pack", t / "kit", t / "exefs"
            for d in (pack, kit, exefs): d.mkdir()
            (exefs / "main").write_bytes(b"main")
            with open(pack / "game.img", "wb") as f:
                f.write(img.HDR.pack(img.MAGIC, img.FORMAT, 0, b"0100AAAA00000000", b"pk", ro, len(seg), to, len(toc), to + len(toc)))
                f.seek(ro); f.write(seg); f.seek(ao); f.write(aoc); f.seek(to); f.write(toc)
            fake_sgrade = types.SimpleNamespace(saved_program=lambda c, g: exefs)
            with patch.object(sgrade_bf.layout, "ios_pack", return_value=pack), patch.object(sgrade_bf.layout, "ios_kit", return_value=kit), \
                 patch.object(sgrade_bf.layout, "image_mac", return_value=t / "no-mac"), patch.dict("sys.modules", {"sgrade": fake_sgrade}):
                root, how = sgrade_bf.ios_inputs(c, "0100AAAA00000000", t / "work")
            self.assertEqual(how, "game.img")
            self.assertEqual((root / "romfs.std").read_bytes(), seg, "镜像 = game.img 的 RomFS 段，逐字节相同")
            self.assertFalse((root / "romfs").exists(), "不展开 romfs/")
            self.assertEqual((root / "aoc/1/data").read_bytes(), aoc)
            self.assertTrue(sgrade_bf._has_romfs(root))


    def test_virtual_img_gives_source_image(self):
        # 12-09：收资源包只写虚拟描述 game.img.v（pack/img.py VIRTUAL）。原料照取：romfs.std = 源镜像逐字节（同卷克隆，不经现拼拷 26 GB）、aoc 条目照放回；
        #   原先只认真 game.img，虚拟那份会被当成没原料
        import contextlib, io, os, struct
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); engine = Path(sgrade_bf.__file__).resolve().parents[2]
            c = types.SimpleNamespace(engine=engine); img = sgrade_bf._img(c)
            payload, nm = os.urandom(70000), b"data.bin"   # 标准 RomFS：根目录 + 一个文件（按公开格式手写，同 tests/img_test.py tiny_std）
            nmp = nm + b"\0" * (-len(nm) % 4)
            dmeta = struct.pack("<6I", 0, 0xFFFFFFFF, 0xFFFFFFFF, 0, 0xFFFFFFFF, 0)
            fmeta = struct.pack("<IIQQII", 0, 0xFFFFFFFF, 0, len(payload), 0xFFFFFFFF, len(nm)) + nmp
            dmo = 0x54; fho = dmo + len(dmeta); fmo = fho + 4
            b = struct.pack("<10Q", 0x50, 0x50, 4, dmo, len(dmeta), fho, 4, fmo, len(fmeta), 0x200) + struct.pack("<I", 0) + dmeta + struct.pack("<I", 0) + fmeta
            std = b + b"\0" * (0x200 - len(b)) + payload
            pack, kit, exefs, root0 = t / "pack", t / "kit", t / "exefs", t / "r0"
            for d in (kit, exefs, root0): d.mkdir()
            (root0 / "unpack.tsv").write_text("title_id\t0100AAAA00000000\n", encoding="utf-8")
            (pack / "aoc/1").mkdir(parents=True); (pack / "aoc/1/data").write_bytes(b"dlc payload"); (pack / "romfs.std").write_bytes(std)
            (pack / "index.tsv").write_text("aoc/1/data\t11\th\n", encoding="utf-8")
            (exefs / "main").write_bytes(b"main")
            with contextlib.redirect_stdout(io.StringIO()): img.convert(str(root0), str(pack), gid="0100AAAA00000000", virtual=True)
            self.assertFalse((pack / "game.img").exists()); self.assertTrue((pack / "game.img.v").is_file())
            fake_sgrade = types.SimpleNamespace(saved_program=lambda c, g: exefs)
            with patch.object(sgrade_bf.layout, "ios_pack", return_value=pack), patch.object(sgrade_bf.layout, "ios_kit", return_value=kit), \
                 patch.object(sgrade_bf.layout, "image_mac", return_value=t / "no-mac"), patch.dict("sys.modules", {"sgrade": fake_sgrade}):
                root, how = sgrade_bf.ios_inputs(c, "0100AAAA00000000", t / "work")
            self.assertEqual(how, "game.img")
            self.assertEqual((root / "romfs.std").read_bytes(), std, "镜像 = 源 romfs.std，逐字节相同")
            self.assertEqual((root / "aoc/1/data").read_bytes(), b"dlc payload")


class CopyRangeDiskFull(unittest.TestCase):
    """12-15：从 game.img 拷 RomFS 段写满盘 → 不预检、写满当场报缺多少 / 哪块盘 / 哪个文件，并删掉半截文件；
    虚拟 IMG 的 romfs.std 克隆不了（exFAT）→ 软链源，不整份拷。期望手写"""
    def test_enospc_reports_and_removes_partial(self):
        class Zeros:   # 假 game.img：一段 20 GB 的 RomFS（读不完、不占盘）
            def seek(self, n): pass
            def read(self, n): return bytes(n)
        with tempfile.TemporaryDirectory() as d:
            dst = Path(d) / "src" / "romfs.std"
            real_open = open
            class Full:   # 写进第一块 4 MiB 后盘满
                def __init__(self, f): self.f, self.n = f, 0
                def __enter__(self): return self
                def __exit__(self, *a): self.f.close()
                def write(self, b):
                    self.n += 1
                    if self.n > 1: raise OSError(28, "No space left on device", str(dst))
                    self.f.write(b)
            fake = lambda p, mode="r", *a, **k: Full(real_open(p, mode, *a, **k)) if "w" in mode else real_open(p, mode, *a, **k)
            with patch.object(sgrade_bf, "open", fake, create=True), self.assertRaises(Failure) as cm:
                sgrade_bf._copy_range(Zeros(), 0, 20 * 10**9, dst)
            e, msg = cm.exception, str(cm.exception)
            self.assertEqual(e.code, "disk_full")
            self.assertIn("romfs.std", msg)
            self.assertIn("共 20.0 GB", msg)
            self.assertIn("还差约 20.0 GB", msg)   # 20e9 − 4 MiB
            self.assertIn(f"所在的盘是 {sgrade_bf._mount_of(d)}", msg)
            self.assertFalse(dst.exists(), "写了一半的文件要删掉")

    def test_truncated_img_removes_partial(self):
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / "game.img"; src.write_bytes(b"x" * 100)
            dst = Path(d) / "romfs.std"
            with open(src, "rb") as f, self.assertRaises(Failure):
                sgrade_bf._copy_range(f, 0, 200, dst)
            self.assertFalse(dst.exists())

    def test_clone_shares_std_instead_of_copying(self):
        # 临时产物根克隆：romfs.std 不交给 clonedir（它跟随软链 / 克隆不了就整拷），走 share——卷不能克隆时是带身份记录的软链，不整份拷
        import layout
        c = types.SimpleNamespace(engine=str(Path(sgrade_bf.__file__).resolve().parents[2]))
        share = layout.share_std(c)
        with tempfile.TemporaryDirectory() as d:
            src, dst = Path(d) / "src", Path(d) / "roots" / "g@sgbf"
            (src / "exefs").mkdir(parents=True); (src / "exefs/main").write_bytes(b"m"); (src / "romfs.std").write_bytes(b"r" * 4096)
            dst.parent.mkdir()
            with patch.object(share, "_clone", lambda s_, d_: False):   # 模拟 exFAT：不能克隆
                sgrade_bf._clone(c, src, dst)
            std = dst / "romfs.std"
            self.assertTrue(std.is_symlink()); self.assertEqual(os.readlink(std), os.path.realpath(src / "romfs.std"))
            self.assertTrue((dst / share.REC).is_file()); self.assertIsNone(share.check(str(dst)))
            self.assertEqual((dst / "exefs/main").read_bytes(), b"m")
            # 源本身是软链（ios_inputs 建的）：照样只建软链到真实文件
            dst2 = Path(d) / "roots" / "g@b"
            with patch.object(share, "_clone", lambda s_, d_: False):
                sgrade_bf._clone(c, dst, dst2)
            self.assertEqual(os.readlink(dst2 / "romfs.std"), os.path.realpath(src / "romfs.std"))

    def test_broken_std_link_is_red_not_missing(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d) / "r"; root.mkdir(); os.symlink(str(Path(d) / "gone.std"), root / "romfs.std")
            with self.assertRaises(Failure) as cm:
                sgrade_bf._has_romfs(root)
            self.assertIn("断了的软链", str(cm.exception))
            c = types.SimpleNamespace(engine=str(Path(sgrade_bf.__file__).resolve().parents[2]))
            with self.assertRaises(Failure):
                sgrade_bf._clone(c, root, Path(d) / "x")


class IosInputsLoose(unittest.TestCase):
    """#1961：旧版出包留下的散文件形态（.pack/romfs/ + index.tsv，没有 game.img）也是原料——原先回 (None, 'none')，「更新这款」误报「游戏文件不在了」"""

    def _lay(self, t, *, loose=True, program=True, aoc=False):
        pack, kit, exefs = t / "pack", t / "kit", t / "exefs"
        for d in (pack, kit): d.mkdir()
        if loose:
            (pack / "romfs/Data").mkdir(parents=True)
            (pack / "romfs/Data/a.bin").write_bytes(b"A" * 4096)
            (pack / "index.tsv").write_text("romfs/Data/a.bin\t4096\tx\n", encoding="utf-8")
            (pack / "ctl").mkdir(); (pack / "ctl/control.nacp").write_bytes(b"nacp")
        if aoc:
            (pack / "aoc/1").mkdir(parents=True); (pack / "aoc/1/data").write_bytes(b"dlc")
            (pack / "aoc.tsv").write_text("1\n", encoding="utf-8")
        (kit / "direct.tsv").write_text("k\n", encoding="utf-8")
        if program:
            exefs.mkdir(); (exefs / "main").write_bytes(b"main"); (exefs / "main.npdm").write_bytes(b"npdm")
        return pack, kit, (exefs if program else None)

    def _inputs(self, t, pack, kit, exefs):
        c = types.SimpleNamespace(engine=Path(sgrade_bf.__file__).resolve().parents[2])
        fake_sgrade = types.SimpleNamespace(saved_program=lambda c, g: exefs)
        with patch.object(sgrade_bf.layout, "ios_pack", return_value=pack), patch.object(sgrade_bf.layout, "ios_kit", return_value=kit), \
             patch.object(sgrade_bf.layout, "image_mac", return_value=t / "no-mac"), patch.dict("sys.modules", {"sgrade": fake_sgrade}):
            return sgrade_bf.ios_inputs(c, "0100AAAA00000000", t / "work")

    def test_loose_pack_is_a_source_and_romfs_is_linked_not_copied(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); pack, kit, exefs = self._lay(t, aoc=True)
            root, how = self._inputs(t, pack, kit, exefs)
            self.assertEqual(how, "romfs", "散文件形态认作原料（改前回 none）")
            self.assertTrue((root / "romfs").is_symlink(), "romfs/ 只做链接，不拷几 GB")
            self.assertEqual((root / "romfs").resolve(), (pack / "romfs").resolve())
            self.assertEqual((root / "romfs/Data/a.bin").read_bytes(), b"A" * 4096, "经链接读到原文件")
            self.assertEqual((root / "exefs/main").read_bytes(), b"main")
            self.assertEqual((root / "ctl/control.nacp").read_bytes(), b"nacp")
            self.assertEqual((root / "aoc/1/data").read_bytes(), b"dlc")
            self.assertEqual((root / "aoc.tsv").read_text(encoding="utf-8"), "1\n")
            self.assertEqual((root / "direct.tsv").read_text(encoding="utf-8"), "k\n")
            self.assertTrue(sgrade_bf._has_romfs(root))

    def test_removing_the_work_dir_leaves_the_library_romfs(self):
        # 重出完临时目录整个删掉（TemporaryDirectory / rmtree）：只删链接，游戏库里的 .pack/romfs/ 一个字节不少
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); pack, kit, exefs = self._lay(t)
            root, _ = self._inputs(t, pack, kit, exefs)
            sgrade_bf.layout.remove_tree(t / "work")
            self.assertFalse((t / "work").exists())
            self.assertEqual((pack / "romfs/Data/a.bin").read_bytes(), b"A" * 4096)

    def test_loose_pack_without_program_or_index_is_not_a_source(self):
        # 反证两条：没有原始程序（也没 Mac 版可借）→ 照旧 none；只有 romfs/ 没有 index.tsv（不是完整出好的包）→ none
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); pack, kit, _ = self._lay(t, program=False)
            self.assertEqual(self._inputs(t, pack, kit, None), (None, "none"))
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); pack, kit, exefs = self._lay(t)
            (pack / "index.tsv").unlink()
            self.assertEqual(self._inputs(t, pack, kit, exefs), (None, "none"))




class RechainIos(unittest.TestCase):
    """0.6.0（11-17 维护者定）：着色器链变了只重编这款的着色器库、不重出整款（sgrade_bf.rechain_ios）。资源包与 game.json 是合成的，
    rebuild（跑出包阶段脚本）与 ios_inputs（取原料）桩掉；期望按写进去的内容手算"""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(); self.addCleanup(self.tmp.cleanup)
        t = Path(self.tmp.name)
        self.pack = t / "pack"
        (self.pack / "romfs").mkdir(parents=True); (self.pack / "romfs/a").write_bytes(b"12345")
        old = self.pack / "shaders/direct/b-old"; old.mkdir(parents=True)
        (old / "lib.idx").write_bytes(b"OLD"); (self.pack / "shaders/direct/keys.tsv").write_text("k\n")
        rows = ["romfs/a\t5\th1", "shaders/direct/b-old/lib.idx\t3\th2", "shaders/direct/keys.tsv\t2\th3"]
        (self.pack / "index.tsv").write_text("".join(r + "\n" for r in rows), encoding="utf-8")
        (self.pack / "manifest.json").write_text(json.dumps({"version": 2, "files": 3, "total": 10, "index_sha256": "pid0"}), encoding="utf-8")
        self.new = t / "built/shaders/direct"
        (self.new / "b-new").mkdir(parents=True); (self.new / "b-new/lib.idx").write_bytes(b"NEWLIB"); (self.new / "keys.tsv").write_text("k2\n"); (self.new / "direct_lib.json").write_text(FULL_JSON)
        import host_update
        self.info = {"ios": {"dmshChain": "old", "pack": "pid0", "bfGen": 0, "shellId": "S", "libGen": host_update.LIB_GEN}}
        self.c = types.SimpleNamespace(emit=lambda *a, **k: None, private=str(t), logs=str(t), task="t")

    BUILT = {"version": "9.9.9", "display": "9.9.9"}   # 本版启动器（桩）：重编后记进 builtBy
    ENGINE_ID = "xfp1 lock1 in1"   # 本引擎出库的印章三项（桩，sgrade_bf.engine_lib_id）

    def run_rechain(self, chain="new", src=True, rebuilt=None, ios_miss=0, cur="9.9.9", mode="now", stub_rebuild=True):
        calls = []
        self.spawned = getattr(self, "spawned", [])
        def inputs(c, gid, work):
            return (Path(work) / "root", "game.img") if src else (None, "none")
        def build(c, gid, s, plat, work, **k):
            calls.append(plat); self.old_seed = k.get("old_manifest"); return rebuilt or self.new
        import contextlib
        with patch("host_update.engine_compat", lambda c: dict(hostAbi=1, dmshChain=chain)), \
                patch("host_update.shader_misses", lambda c, g: dict(ios=ios_miss, mac=0)), patch("host_update.built_by", lambda c: self.BUILT), \
                patch("core.release_version", lambda engine: cur), patch("sgrade_bf.packed_by", lambda engine: dict(packed_by_version="v9.9.9", packed_by_build="abc123456")), patch.object(self.c, "engine", None, create=True), \
                patch.object(sgrade_bf.layout, "game_info", lambda c, g: self.info), patch.object(sgrade_bf.layout, "ios_pack", lambda c, g: self.pack), \
                patch.object(sgrade_bf.layout, "update_info", lambda c, g, ios: self.info.update(ios=ios)), \
                patch.object(sgrade_bf, "rebuild_background", lambda c, g: self.spawned.append(g) or True), \
                patch.object(sgrade_bf, "engine_lib_id", lambda c, g: self.ENGINE_ID), \
                patch.object(sgrade_bf, "_install_lock", lambda c, g, m: contextlib.nullcontext()), \
                patch.object(sgrade_bf, "ios_inputs", inputs), (patch.object(sgrade_bf, "rebuild", build) if stub_rebuild else contextlib.nullcontext()):
            return sgrade_bf.rechain_ios(self.c, "0100AAAA00000000", mode=mode), calls

    def reasons(self, chain, ios_miss=0, cur="9.9.9"):
        """「建议更新」判据（host_update._game_hint + shader_hint，真实现）对这份记录给出的原因"""
        import host_update
        with patch.object(host_update.layout, "program_info", lambda c, g: self.info["ios"]), patch("core.release_version", lambda engine: cur), patch("sgrade_bf.packed_by", lambda engine: dict(packed_by_version="v9.9.9", packed_by_build="abc123456")), \
                patch.object(host_update.layout, "ios_pack", lambda c, g: self.pack), \
                patch("host_update.shader_misses", lambda c, g: dict(ios=ios_miss, mac=0)), patch.object(self.c, "engine", None, create=True):
            why = host_update._game_hint(self.c, "0100AAAA00000000", None, dict(hostAbi=1, dmshChain=chain))
            if host_update.shader_hint(self.c, "0100AAAA00000000"):
                why.append("shaderMiss")
        return why

    def test_judgment_and_update_are_one_definition(self):
        """11-21 走查红（杀戮尖塔，只走 GL、没有直连库、记录里没有 libGen）：判定标「建议更新」、更新却跳过 → 点完还在。
        维护者定：判定列出的每一项更新都要做掉，更新不做的不算。逐个组合核「判定有 iPhone 着色器库原因」⇔「更新会重编（不是 skip）」。期望按定义手写"""
        import itertools, host_update
        for has_lib, chain_same, gen_old, miss in itertools.product((True, False), (True, False), (True, False), (0, 3)):
            with self.subTest(has_lib=has_lib, chain_same=chain_same, gen_old=gen_old, miss=miss):
                self.setUp()
                if not has_lib:
                    shutil.rmtree(self.pack / "shaders/direct/b-old")   # 只走 GL 的款：shaders/direct 下没有 b-<链>
                self.info["ios"].update(dmshChain="new" if chain_same else "old", builtBy={"version": "0.5.8", "display": "0.5.8"})
                if gen_old:
                    del self.info["ios"]["libGen"]
                why = [r for r in self.reasons("new", miss) if r in ("shader", "libGen", "shaderMiss")]
                ran = self.run_rechain(chain="new", ios_miss=miss)[0]
                want_reason = has_lib and (not chain_same or gen_old or miss > 0)
                self.assertEqual(bool(why), want_reason, f"判定 {why}")
                self.assertEqual(ran != "skip", want_reason, f"更新 {ran}")

    @staticmethod
    def libidx(chain, n):
        """手写 lib.idx（graphics/nvn/lib_pack_core.inc 头注）：48 字节头 + 1 个分片 16 字节 + 记录 24 × n"""
        return b"S2ALIB\0\0" + (1).to_bytes(4, "little") + n.to_bytes(4, "little") + (1).to_bytes(4, "little") + bytes(4) + chain.encode().ljust(12, b"\0") + bytes(12) + bytes(16) + bytes(24 * n)

    def empty_rebuild(self, cv):
        """重编出空库（runtime_only_lib 的形态）：runtime_only.txt + 空表 + b-<链>/lib.idx 0 条"""
        d = Path(self.tmp.name) / "empty/shaders/direct"
        (d / f"b-{cv}").mkdir(parents=True); (d / f"b-{cv}/lib.idx").write_bytes(self.libidx(cv, 0))
        (d / "keys.tsv").write_text(""); (d / "shader_map.tsv").write_text(""); (d / "runtime_only.txt").write_text("本款离线直连库为空（离线 0 支），运行时首遇现编\n直连库失败：离线翻译 0 支成功\n")
        return d

    def test_empty_rebuild_keeps_valid_old_lib(self):
        """D-P744（12-02）：玩家点「更新这款」，因 shaderMiss 重编，出的是空库 → 原来整份换掉了资源包里 1.8 GB 的好库（手机解包清掉旧文件，之后全部现编）。
        改后：旧库对当前链有效 → 不换（'kept'）、资源包与清单原样、报 direct_kept_previous、记本版 builtBy（shaderMiss 这条原因随之消掉，不每次推都重编）。
        反例：旧库链号不是本引擎的（宿主会拒载）→ 照换成这次的空库（'updated'）。期望手写"""
        cv = "0be3f28548fd"
        shutil.rmtree(self.pack / "shaders/direct/b-old")
        (self.pack / f"shaders/direct/b-{cv}").mkdir(); (self.pack / f"shaders/direct/b-{cv}/lib.idx").write_bytes(self.libidx(cv, 2))
        (self.pack / "shaders/direct/shader_map.tsv").write_text("m\n")
        self.info["ios"].update(dmshChain=cv, builtBy={"version": "0.5.8", "display": "0.5.8"})
        diags = []; self.c.diagnostic = lambda msg, code=None, severity=None, **k: diags.append((code, msg))
        before_idx = (self.pack / f"shaders/direct/b-{cv}/lib.idx").read_bytes(); before_index = (self.pack / "index.tsv").read_text(encoding="utf-8")
        self.assertIn("shaderMiss", self.reasons(cv, ios_miss=3))
        r, calls = self.run_rechain(chain=cv, ios_miss=3, rebuilt=self.empty_rebuild(cv))
        self.assertEqual((r, calls), ("kept", ["ios"]))
        self.assertEqual((self.pack / f"shaders/direct/b-{cv}/lib.idx").read_bytes(), before_idx)
        self.assertFalse((self.pack / "shaders/direct/runtime_only.txt").exists())
        self.assertEqual((self.pack / "index.tsv").read_text(encoding="utf-8"), before_index)
        self.assertEqual([d[0] for d in diags], ["direct_kept_previous"]); self.assertIn("沿用手机上已有的", diags[0][1]); self.assertIn("离线翻译 0 支成功", diags[0][1])
        self.assertEqual((self.info["ios"]["builtBy"], self.info["ios"]["dmshChain"], self.info["ios"]["pack"]), (self.BUILT, cv, "pid0"))
        self.assertNotIn("shaderMiss", self.reasons(cv, ios_miss=3))
        # 反例：旧库头里链号不是本引擎的 → 照换
        self.setUp(); diags.clear(); self.c.diagnostic = lambda msg, code=None, severity=None, **k: diags.append((code, msg))
        shutil.rmtree(self.pack / "shaders/direct/b-old")
        (self.pack / f"shaders/direct/b-{cv}").mkdir(); (self.pack / f"shaders/direct/b-{cv}/lib.idx").write_bytes(self.libidx("111111111111", 2))
        (self.pack / "shaders/direct/shader_map.tsv").write_text("m\n")
        self.info["ios"].update(dmshChain=cv, builtBy={"version": "0.5.8", "display": "0.5.8"})
        r, _ = self.run_rechain(chain=cv, ios_miss=3, rebuilt=self.empty_rebuild(cv))
        self.assertEqual(r, "updated"); self.assertTrue((self.pack / "shaders/direct/runtime_only.txt").is_file()); self.assertEqual(diags, [])

    def test_kept_clears_lib_reasons_until_next_engine(self):
        """#502 D-5TDG：旧库库内容代数旧（libGen）、重编出空库而沿用 → 原先只记 builtBy，libGen 还在，「建议更新」点完还在、每次更新都同样结果（玩家 4 次）。
        改后：'kept' 记 libKept = 本版、dmshChain = 当前链；判定本版不再列 libGen；下一版引擎（libKept 比当前旧）照常再列。期望手写；
        负对照：去掉 libKept（= 改前只记 builtBy）→ libGen 仍在"""
        cv = "0be3f28548fd"
        shutil.rmtree(self.pack / "shaders/direct/b-old")
        (self.pack / f"shaders/direct/b-{cv}").mkdir(); (self.pack / f"shaders/direct/b-{cv}/lib.idx").write_bytes(self.libidx(cv, 2))
        (self.pack / "shaders/direct/shader_map.tsv").write_text("m\n")
        self.info["ios"].update(dmshChain=cv, libGen=1, builtBy={"version": "0.5.8", "display": "0.5.8"})
        diags = []; self.c.diagnostic = lambda msg, code=None, severity=None, **k: diags.append((code, msg))
        self.assertEqual(self.reasons(cv), ["libGen"])
        r, _ = self.run_rechain(chain=cv, rebuilt=self.empty_rebuild(cv))
        self.assertEqual(r, "kept"); self.assertEqual([d[0] for d in diags], ["direct_kept_previous"])
        self.assertEqual((self.info["ios"]["libKept"], self.info["ios"]["dmshChain"], self.info["ios"]["libGen"]), (self.BUILT, cv, 1), "记本版 libKept、链号照实、库代数不假装更新")
        self.assertEqual(self.reasons(cv), [], "本版已沿用过：不再列 libGen（点完就消）")
        print("【负对照开始】")
        del self.info["ios"]["libKept"]
        self.assertEqual(self.reasons(cv), ["libGen"], "负对照：只记 builtBy（改前）→ libGen 还在、循环")
        self.info["ios"]["libKept"] = {"version": "0.5.8", "display": "0.5.8"}
        self.assertEqual(self.reasons(cv), ["libGen"], "下一版引擎（libKept 比当前旧）照常再列、再试")
        print("【负对照结束】")

    def test_gl_only_game_never_flagged(self):
        """走查原样：只走 GL（shaders/direct 下只有 gl/）、链号是本引擎的、记录里没有 libGen → 不标「建议更新」，更新也不动它"""
        shutil.rmtree(self.pack / "shaders/direct/b-old"); (self.pack / "shaders/direct/gl").mkdir()
        self.info["ios"].update(dmshChain="new"); del self.info["ios"]["libGen"]
        self.assertEqual(self.reasons("new"), [])
        self.assertEqual(self.run_rechain(chain="new")[0], "skip")

    def test_update_clears_every_reason_it_handles(self):
        """11-21：每个原因码「改旧 → 判成要更新」，跑一次更新（rechain_ios）→「刚更新完必须判成无需更新」。判据与更新都是真实现，只桩掉重出。期望手写"""
        import host_update
        cases = (("shader", dict(dmshChain="old"), dict(chain="new"), 0),
                 ("libGen", dict(libGen=None), dict(chain="old"), 0),
                 ("shaderMiss", dict(builtBy={"version": "0.5.8", "display": "0.5.8"}), dict(chain="old", ios_miss=3), 3))
        for code, stale, run, miss in cases:
            with self.subTest(code):
                self.setUp()
                self.info["ios"].update(stale)
                if self.info["ios"].get("libGen", 0) is None:
                    del self.info["ios"]["libGen"]
                chain = run["chain"]
                self.assertEqual(self.reasons(chain, miss), [code], "改旧：判成要更新、原因码对")
                self.assertEqual(self.run_rechain(**run)[0], "updated")
                self.assertEqual(self.reasons(chain, miss), [], "刚更新完：必须判成无需更新")

    def test_same_chain_skips(self):
        r, calls = self.run_rechain(chain="old")
        self.assertEqual((r, calls), ("skip", []))

    def test_chain_changed_rebuilds_only_shader_library(self):
        r, calls = self.run_rechain()
        self.assertEqual((r, calls), ("updated", ["ios"]))
        d = self.pack / "shaders/direct"
        self.assertEqual(sorted(p.name for p in d.iterdir()), ["b-new", "direct_lib.json", "keys.tsv", "updated_by.json"], "旧库目录整份换掉")
        by = (d / "updated_by.json").read_bytes()
        self.assertEqual(json.loads(by), {"title_id": "0100AAAA00000000", "packed_by_version": "v9.9.9", "packed_by_build": "abc123456"},
                         "记下是哪一版启动器换上的，手机起局日志按它多打一行")
        self.assertEqual((d / "b-new/lib.idx").read_bytes(), b"NEWLIB")
        self.assertEqual((self.pack / "romfs/a").read_bytes(), b"12345", "资源本体不动")
        want_rows = ["romfs/a\t5\th1", f"shaders/direct/b-new/lib.idx\t6\t{hashlib.sha256(b'NEWLIB').hexdigest()}",
                     f"shaders/direct/direct_lib.json\t{len(FULL_JSON)}\t{hashlib.sha256(FULL_JSON.encode()).hexdigest()}",
                     f"shaders/direct/keys.tsv\t3\t{hashlib.sha256(b'k2' + bytes([10])).hexdigest()}",
                     f"shaders/direct/updated_by.json\t{len(by)}\t{hashlib.sha256(by).hexdigest()}"]
        ix = (self.pack / "index.tsv").read_text(encoding="utf-8")
        self.assertEqual(ix, "".join(r + "\n" for r in want_rows))
        pid = hashlib.sha256(ix.encode()).hexdigest()
        self.assertEqual(json.loads((self.pack / "manifest.json").read_text(encoding="utf-8"))["index_sha256"], pid)
        import host_update
        self.assertEqual(self.info["ios"], {"dmshChain": "new", "pack": pid, "bfGen": sgrade_bf.BF_GEN, "shellId": "S", "libGen": host_update.LIB_GEN, "builtBy": self.BUILT})
        self.assertFalse((self.pack / "shaders/.direct-old").exists() or (self.pack / "shaders/.direct-new").exists(), "不留临时目录")

    def test_rebuild_gets_the_packs_seed_table(self):
        """12-25：重编要拿到被换掉那份库的种子表（资源包 shaders/direct/pso_manifest.tsv），并进新表来源（sgrade_bf.seed_extra）"""
        self.run_rechain()
        self.assertEqual(self.old_seed, self.pack / "shaders/direct/pso_manifest.tsv")

    def test_same_chain_old_lib_generation_rebuilds(self):
        # 期望（手写）：链号相同但记录里没有 libGen（0.5.x 出的库，不带客体输入）→ 照样只重编着色器库、记上当前代数；代数已是当前的 → 跳过（上面那条）
        import host_update
        del self.info["ios"]["libGen"]
        r, calls = self.run_rechain(chain="old")
        self.assertEqual((r, calls), ("updated", ["ios"]))
        self.assertEqual((self.info["ios"]["dmshChain"], self.info["ios"]["libGen"]), ("old", host_update.LIB_GEN))

    def test_shader_miss_on_old_build_rebuilds(self):
        # 期望（手写，#1756）：链号、代数都是当前的，但手机上现场翻译过 3 支包里没有的着色器、库是 0.5.8 出的（本版 9.9.9）
        #   → 只重编着色器库、记本版 builtBy（「建议更新」的 shaderMiss 随之消掉）；链号不变
        self.info["ios"]["builtBy"] = {"version": "0.5.8", "display": "0.5.8"}
        r, calls = self.run_rechain(chain="old", ios_miss=3)
        self.assertEqual((r, calls), ("updated", ["ios"]))
        self.assertEqual((self.info["ios"]["dmshChain"], self.info["ios"]["builtBy"]), ("old", self.BUILT))

    def stale_miss(self):
        """shaderMiss 的记录（链号、代数是当前的；库是 0.5.8 出的、手机现编过 3 支）：包里的库照样能开局的原因"""
        self.info["ios"]["builtBy"] = {"version": "0.5.8", "display": "0.5.8"}

    def test_push_with_loadable_lib_goes_background(self):
        """装机重编（12-07）：推到 iPhone、原因只有包里的库照样开局的那几条（这里 shaderMiss）→ 不当场重编：起后台进程、这次照推包里的库。
        期望手写：返回 'background'、没调重出、起了一次后台、资源包与记录原样"""
        self.stale_miss()
        before = (self.pack / "index.tsv").read_text(encoding="utf-8"); rec = dict(self.info["ios"])
        r, calls = self.run_rechain(chain="old", ios_miss=3, mode="push")
        self.assertEqual((r, calls, self.spawned), ("background", [], ["0100AAAA00000000"]))
        self.assertEqual((self.pack / "shaders/direct/b-old/lib.idx").read_bytes(), b"OLD")
        self.assertEqual(((self.pack / "index.tsv").read_text(encoding="utf-8"), self.info["ios"]), (before, rec))

    def test_push_on_test_chain_skips_background(self):
        """12-16 维护者：内部真机测试链（S2A_TEST_CHAIN=1）同一情形（推到 iPhone、只有 shaderMiss）不起后台重编（原先每次部署都在重活锁外起一支）。
        期望手写：返回 'testChain'、没调重出、一次后台都没起、资源包与记录原样；同一份记录去掉环境变量（玩家路径）照旧起后台一次"""
        self.stale_miss()
        before = (self.pack / "index.tsv").read_text(encoding="utf-8"); rec = dict(self.info["ios"])
        with patch.dict(os.environ, {"S2A_TEST_CHAIN": "1"}):
            r, calls = self.run_rechain(chain="old", ios_miss=3, mode="push")
        self.assertEqual((r, calls, self.spawned), ("testChain", [], []))
        self.assertEqual((self.pack / "shaders/direct/b-old/lib.idx").read_bytes(), b"OLD")
        self.assertEqual(((self.pack / "index.tsv").read_text(encoding="utf-8"), self.info["ios"]), (before, rec))
        with patch.dict(os.environ, {}, clear=False):
            os.environ.pop("S2A_TEST_CHAIN", None)
            r, calls = self.run_rechain(chain="old", ios_miss=3, mode="push")
        self.assertEqual((r, calls, self.spawned), ("background", [], ["0100AAAA00000000"]))

    def test_push_with_chain_change_rebuilds_now(self):
        """反例：链号变了（shader，手机按 b-<链> 找库，旧库目录对不上）、库代数旧了（libGen）→ 推送照旧当场重编，不起后台。期望手写"""
        for label, chain in (("shader", "new"), ("libGen", "old")):
            with self.subTest(label):
                self.setUp(); self.spawned = []
                if label == "libGen":
                    del self.info["ios"]["libGen"]
                r, calls = self.run_rechain(chain=chain, mode="push")
                self.assertEqual((r, calls, self.spawned), ("updated", ["ios"], []))

    def reimport(self, snap):
        """测试链每局重导原包：资源包与记录回到重编前（缓存在私有目录，不动）"""
        shutil.rmtree(self.pack); shutil.copytree(snap / "pack", self.pack)
        self.info["ios"] = json.loads((snap / "ios.json").read_text(encoding="utf-8"))

    def test_same_engine_same_pack_uses_cache(self):
        """装机重编（12-07）：重编结果进持久缓存。重导同一份原包、同一版引擎再推 → 'cached'，不重出，换上的库、清单、记录与第一次重编完逐字节相同；
        换一棵引擎树、出库三项没变（builtBy 提交号不同）→ 照用缓存；出库三项变了（翻译器指纹不同）→ 缓存不认，照常重编。期望手写（第一次重编完的状态就是期望）"""
        snap = Path(self.tmp.name) / "snap"; shutil.copytree(self.pack, snap / "pack")
        self.stale_miss(); (snap / "ios.json").write_text(json.dumps(self.info["ios"]), encoding="utf-8")
        self.assertEqual(self.run_rechain(chain="old", ios_miss=3), ("updated", ["ios"]))
        first = ((self.pack / "index.tsv").read_text(encoding="utf-8"), dict(self.info["ios"]))
        for mode in ("now", "push"):
            with self.subTest(mode):
                self.reimport(snap); self.spawned = []
                self.assertEqual(self.run_rechain(chain="old", ios_miss=3, mode=mode), ("cached", []))
                self.assertEqual(sorted(p.name for p in (self.pack / "shaders/direct").iterdir()), ["b-new", "direct_lib.json", "keys.tsv", "updated_by.json"])
                self.assertEqual((self.pack / "shaders/direct/b-new/lib.idx").read_bytes(), b"NEWLIB")
                self.assertEqual(((self.pack / "index.tsv").read_text(encoding="utf-8"), self.info["ios"], self.spawned), (*first, []))
        self.reimport(snap)
        with patch.object(self, "BUILT", {"version": "9.9.9", "display": "9.9.9-dev+abc"}):
            self.assertEqual(self.run_rechain(chain="old", ios_miss=3, mode="push"), ("cached", []), "换树、出库三项没变：照用缓存")
        self.reimport(snap); self.new = Path(self.tmp.name) / "built2/shaders/direct"
        (self.new / "b-new").mkdir(parents=True); (self.new / "b-new/lib.idx").write_bytes(b"NEWLIB2"); (self.new / "keys.tsv").write_text("k2\n"); (self.new / "direct_lib.json").write_text(FULL_JSON)
        with patch.object(self, "ENGINE_ID", "xfp2 lock1 in1"):
            self.assertEqual(self.run_rechain(chain="old", ios_miss=3, mode="push")[0], "background", "翻译器指纹变了：缓存不认，推送转后台重编")
            self.assertEqual(self.run_rechain(chain="old", ios_miss=3), ("updated", ["ios"]))
        self.assertEqual((self.pack / "shaders/direct/b-new/lib.idx").read_bytes(), b"NEWLIB2")

    def next_release(self, meta, only=None):
        """旧版重编出一份计数为 meta 的库、留在缓存里（旧版不核就存）→ 重导同一份原包、换下一版启动器点「更新这款」，重编会得到 FULL2 → (结果, 换上的库)"""
        self.setUp(); snap = Path(self.tmp.name) / "snap"; shutil.copytree(self.pack, snap / "pack")
        self.stale_miss(); (snap / "ios.json").write_text(json.dumps(self.info["ios"]), encoding="utf-8")
        (self.new / "direct_lib.json").write_text(meta)
        if only:
            (self.new / "runtime_only.txt").write_text("离线 0 支\n")
        with patch.object(sgrade_bf, "extract_complete", lambda d: True):
            self.assertEqual(self.run_rechain(chain="old", ios_miss=3, cur="0.8.2")[0], "updated")
        self.assertTrue((Path(self.tmp.name) / sgrade_bf.CACHE / "0100AAAA00000000/key").is_file())
        self.reimport(snap); self.new = Path(self.tmp.name) / "built2/shaders/direct"
        (self.new / "b-new").mkdir(parents=True); (self.new / "b-new/lib.idx").write_bytes(b"FULL2"); (self.new / "keys.tsv").write_text("k2\n"); (self.new / "direct_lib.json").write_text(FULL_JSON)
        r, calls = self.run_rechain(chain="old", ios_miss=3, cur="0.8.4")
        return r, calls, (self.pack / "shaders/direct/b-new/lib.idx").read_bytes()

    def test_incomplete_cache_is_rebuilt_complete_one_kept(self):
        """12-14 实测：0.8.2 重编出的残缺库（应有 115 支、只有 3 支）留在缓存里，0.8.3 点「更新这款」10 秒就报完成、换上的还是 3 支，再也不提示。
        残缺的（丢一路、漏了几处、0 支、读不到计数）→ 不认、重编；完整的换一版启动器照样直接换上，不重编。期望手写"""
        miss = ("updated", ["ios"], b"FULL2")
        for what, meta in (("丢一路抽取", LOST_JSON), ("写明漏了 2 处", json.dumps(dict(built=113, extract_lost=2, merge=dict(direct=3, s2arm=113)))),
                           ("0 支", json.dumps(dict(built=0, merge=dict(direct=0, s2arm=0)))), ("写明没漏但 0 支", json.dumps(dict(built=0, extract_lost=0, merge=dict(direct=0, s2arm=0)))), ("读不到计数", "")):
            with self.subTest(what):
                self.assertEqual(self.next_release(meta), miss)
        hit = ("cached", [], b"NEWLIB")
        for what, meta in (("旧版出的完整库", FULL_JSON), ("写明没漏、那一路本来就 0 支", json.dumps(dict(built=3, extract_lost=0, merge=dict(direct=3, s2arm=0))))):
            with self.subTest(what):
                self.assertEqual(self.next_release(meta), hit)
        with patch("core.pkg_srcs", lambda: types.SimpleNamespace(keep_previous=lambda new, prev: False)):   # 运行时现编空库
            self.assertEqual(self.next_release(FULL_JSON, only=True), miss)

    def test_incomplete_rebuild_is_installed_not_cached(self):
        """这次重编没抽全：照常换上（'updated'），不写缓存；抽全的那次写。期望手写"""
        for meta, cached in ((LOST_JSON, False), (json.dumps(dict(built=113, extract_lost=2)), False), (FULL_JSON, True), (json.dumps(dict(built=115, extract_lost=0)), True)):
            for mode in ("now", "bg"):
                with self.subTest(meta, mode=mode):
                    self.setUp(); self.stale_miss(); (self.new / "direct_lib.json").write_text(meta)
                    self.assertEqual(self.run_rechain(chain="old", ios_miss=3, mode=mode), ("updated", ["ios"]))
                    self.assertEqual((self.pack / "shaders/direct/b-new/lib.idx").read_bytes(), b"NEWLIB")
                    self.assertEqual((Path(self.tmp.name) / sgrade_bf.CACHE / "0100AAAA00000000/key").is_file(), cached)

    def test_no_engine_id_rebuilds_without_cache(self):
        """引擎出库三项算不出（engine_lib_id → None）：照常重编换上（'updated'），不写缓存。期望手写"""
        self.stale_miss()
        with patch.object(self, "ENGINE_ID", None):
            self.assertEqual(self.run_rechain(chain="old", ios_miss=3), ("updated", ["ios"]))
        self.assertEqual((self.pack / "shaders/direct/b-new/lib.idx").read_bytes(), b"NEWLIB")
        self.assertFalse((Path(self.tmp.name) / sgrade_bf.CACHE).exists())

    def test_background_rebuild_installs_unless_pack_changed(self):
        """后台进程（mode=bg）：重编进缓存再换进资源包（'updated'）；重编期间资源包换了（重新出包：原库印章不同）→ 不换（'skip'），缓存留着。期望手写"""
        self.stale_miss()
        r, calls = self.run_rechain(chain="old", ios_miss=3, mode="bg")
        self.assertEqual((r, calls), ("updated", ["ios"]))
        self.assertEqual((self.pack / "shaders/direct/b-new/lib.idx").read_bytes(), b"NEWLIB")
        self.setUp(); self.stale_miss()
        def build(c, gid, s, plat, work, **k):   # 重编期间玩家重新出包：键表变了
            (self.pack / "shaders/direct/keys.tsv").write_text("other\n"); return self.new
        with patch.object(sgrade_bf, "rebuild", build):
            r = self.run_rechain(chain="old", ios_miss=3, mode="bg", stub_rebuild=False)[0]
        self.assertEqual(r, "skip")
        self.assertEqual((self.pack / "shaders/direct/b-old/lib.idx").read_bytes(), b"OLD")
        self.assertEqual((Path(self.tmp.name) / sgrade_bf.CACHE / "0100AAAA00000000/direct/b-new/lib.idx").read_bytes(), b"NEWLIB")

    def test_shader_miss_on_current_build_skips(self):
        # 期望手写：现场翻译过、但库已是本版出的（9.9.9）→ 重编也补不上（出包流程的事），不重编
        self.info["ios"]["builtBy"] = dict(self.BUILT)
        self.assertEqual(self.run_rechain(chain="old", ios_miss=3), ("skip", []))

    def test_no_miss_old_build_skips(self):
        # 期望手写：库是旧版出的、但手机上没现场翻译过（0 支）→ 不重编（不因版本旧白跑几十分钟）
        self.info["ios"]["builtBy"] = {"version": "0.5.8", "display": "0.5.8"}
        self.assertEqual(self.run_rechain(chain="old", ios_miss=0), ("skip", []))

    def test_no_material_unavailable_and_untouched(self):
        before = (self.pack / "index.tsv").read_text(encoding="utf-8")
        r, calls = self.run_rechain(src=False)
        self.assertEqual((r, calls), ("no_source", []))   # #1961：没原料与没装工具分开返回
        self.assertEqual((self.pack / "index.tsv").read_text(encoding="utf-8"), before)
        self.assertEqual(self.info["ios"]["dmshChain"], "old", "没重编就不记新链号（「建议更新」照旧提示）")

    def lost_pipelines(self, version="0.8.3"):
        """链号、代数都对、带配对表、一份随包基础管线都没有的包"""
        d = self.pack / "shaders/direct"
        (d / "shader_pairs.tsv").write_text("v\tf\n", encoding="utf-8")
        self.info["ios"].update(dmshChain="new", builtBy={"version": version, "display": version})
        return d

    def test_only_pipelines_lost_fills_without_rebuild(self):
        """期望手写：原因只有 basePipelines → 不重编库（rebuild 不被调）、库文件与别的清单行不变，只多出 pipelines.ios26 的两份；点完不再列。
        反例：0.8.4 起出的包、已带管线的包、没有配对表的包都不列"""
        d = self.lost_pipelines(); lib = (d / "b-old/lib.idx").read_bytes(); before = (self.pack / "index.tsv").read_text(encoding="utf-8")
        self.assertEqual(self.reasons("new"), ["basePipelines"])
        def fake(c, gid, direct, work):
            self.assertEqual((Path(direct) / "b-old/lib.idx").read_bytes(), lib)
            out = Path(direct) / "pipelines.ios26"; out.mkdir()
            (out / "p01.mtl4archive.lzfse").write_bytes(b"AAAA"); (out / "0a.metalarchive").write_bytes(b"BB")
            return ["pipelines.ios26"]
        with patch.object(sgrade_bf, "pipelines", fake), patch.object(sgrade_bf, "_metal_here", lambda c: True), patch.object(sgrade_bf, "_scratch", lambda c, g: self.tmp.name):
            self.assertEqual(self.run_rechain(), ("updated", []))
        self.assertEqual((d / "b-old/lib.idx").read_bytes(), lib)
        after = (self.pack / "index.tsv").read_text(encoding="utf-8")
        self.assertTrue(after.startswith(before))
        self.assertEqual([l.split("\t")[:2] for l in after[len(before):].splitlines()],
                         [["shaders/direct/pipelines.ios26/0a.metalarchive", "2"], ["shaders/direct/pipelines.ios26/p01.mtl4archive.lzfse", "4"]])
        self.assertEqual(self.info["ios"]["pack"], json.loads((self.pack / "manifest.json").read_text(encoding="utf-8"))["index_sha256"])
        self.assertEqual(self.reasons("new"), [])
        del self.info["ios"]["pipesTried"]
        self.assertEqual(self.reasons("new"), [], "已带管线的包不列")
        shutil.rmtree(d / "pipelines.ios26"); self.assertEqual(self.reasons("new"), ["basePipelines"])
        self.lost_pipelines("0.8.4"); self.assertEqual(self.reasons("new"), [], "0.8.4 起出的包不列")
        self.lost_pipelines(); (d / "shader_pairs.tsv").unlink(); self.assertEqual(self.reasons("new"), [], "没有配对表")

    def test_pipelines_unavailable(self):
        """工具没装 → no_tools、什么都不记（装好再补）；工具出不了 → kept、资源包不动、记过一次不再列；推送时先推现有的、后台补"""
        self.lost_pipelines(); before = (self.pack / "index.tsv").read_text(encoding="utf-8")
        with patch.object(sgrade_bf, "pipelines", lambda *a: []), patch.object(sgrade_bf, "_scratch", lambda c, g: self.tmp.name):
            self.assertEqual(self.run_rechain(mode="push"), ("background", []))
            with patch.object(sgrade_bf, "_metal_here", lambda c: False):
                self.assertEqual(self.run_rechain(), ("no_tools", []))
            self.assertEqual(self.reasons("new"), ["basePipelines"])
            with patch.object(sgrade_bf, "_metal_here", lambda c: True):
                self.assertEqual(self.run_rechain(), ("kept", []))
        self.assertEqual(self.reasons("new"), [])
        self.assertEqual((self.pack / "index.tsv").read_text(encoding="utf-8"), before)

    def test_windows_without_metal_unavailable_and_untouched(self):
        # 期望手写：Windows 没装 Metal 开发工具时重出给 None（同 Windows 出包不带着色器库）→ 'unavailable'、资源包与链号都不动，推送照常（调用方记一行）
        before = (self.pack / "index.tsv").read_text(encoding="utf-8")
        with patch.object(sgrade_bf, "rebuild", lambda *a, **k: None), patch("host_update.engine_compat", lambda c: dict(hostAbi=1, dmshChain="new")), \
                patch("host_update.shader_misses", lambda c, g: dict(ios=0, mac=0)), \
                patch.object(sgrade_bf.layout, "game_info", lambda c, g: self.info), patch.object(sgrade_bf.layout, "ios_pack", lambda c, g: self.pack), \
                patch.object(sgrade_bf, "ios_inputs", lambda c, g, w: (Path(w) / "root", "game.img")):
            r = sgrade_bf.rechain_ios(self.c, "0100AAAA00000000")
        self.assertEqual(r, "no_tools")
        self.assertEqual((self.pack / "index.tsv").read_text(encoding="utf-8"), before)
        self.assertEqual(self.info["ios"]["dmshChain"], "old")

    def test_incomplete_rebuild_raises_and_keeps_old(self):
        bad = Path(self.tmp.name) / "bad/shaders/direct"; bad.mkdir(parents=True)
        with self.assertRaises(Failure):
            self.run_rechain(rebuilt=bad)
        self.assertTrue((self.pack / "shaders/direct/b-old/lib.idx").is_file(), "重编不完整不动旧库")


class MacRebuildCache(unittest.TestCase):
    """11-21：Mac 重编（「更新这款」/ 推送时补库）的阶段子进程用这款出包时的直连缓存（library.direct_cache_dir），不落回工具缓存默认位置；
    游戏在外接盘时那份在游戏文件夹的 direct-cache/。原先作业层只在出包作业里设 S2A_DIRECT_CACHE，更新时整份重编"""
    def test_stages_get_this_games_direct_cache(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp); src = t / "src"; src.mkdir(); envs = []
            done = t / "cur"; lib = done / "shaders/direct/b-new"; lib.mkdir(parents=True); (lib / "lib.idx").write_bytes(b"L"); (done / "shaders/direct/keys.tsv").write_text("k\n")
            c = types.SimpleNamespace(engine=str(t), logs=str(t / "logs"), task="t", env=lambda: {}, emit=lambda *a, **k: None,
                                      run=lambda args, log, env, **k: envs.append(env.get("S2A_DIRECT_CACHE")))
            ext = t / "外接盘" / "游戏" / "direct-cache"
            with patch.object(sgrade_bf, "WIN", False), patch.object(sgrade_bf, "_clone", lambda c, a, b: Path(b).mkdir(parents=True)), \
                    patch("layout.set_current", lambda *a, **k: None), patch("layout.current_root", lambda c, p: done), \
                    patch("library.direct_cache_dir", lambda c, g: ext), patch("ipa.pso_targets", lambda c, tgt: ([], 0, "")), patch("patches.seed_sources", lambda c, g, old=None: None):
                sgrade_bf.rebuild(c, "0100aaaa00000000", src, "ios", t / "w")
            self.assertEqual(envs, [str(ext)] * len(sgrade_bf.STAGES))


class MacRebuildPsoTargets(unittest.TestCase):
    """12-06：iPhone 重编（「更新这款」/ 推送时补库）的阶段子进程带随包管线目标 S2A_PSO_PAIRS，同出包 ipa.pso_targets → pso_env。
    原先 c.env() 清掉 S2A_*、发版引擎没有我方真机表，direct_cpso 推不出架构，重编出的库没有 pipelines.ios*。
    期望手写：配对过一台 applegpu_g18p / iOS 27 → 每一步都是 "applegpu_g18p:27"（pack/pso_targets.tsv 里 ios 27 g18p 是「出」）；Mac 重编（plat macos）不设"""
    def run_rebuild(self, plat):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp); src = t / "src"; src.mkdir(); envs = []
            done = t / "cur"; lib = done / "shaders/direct/b-new"; lib.mkdir(parents=True); (lib / "lib.idx").write_bytes(b"L"); (done / "shaders/direct/keys.tsv").write_text("k\n")
            c = types.SimpleNamespace(engine=str(t), logs=str(t / "logs"), task="t", env=lambda: {}, emit=lambda *a, **k: None,
                                      run=lambda args, log, env, **k: envs.append(env.get("S2A_PSO_PAIRS")))
            with patch.object(sgrade_bf, "WIN", False), patch.object(sgrade_bf, "_clone", lambda c, a, b: Path(b).mkdir(parents=True)), \
                    patch("layout.set_current", lambda *a, **k: None), patch("layout.current_root", lambda c, p: done), \
                    patch("library.direct_cache_dir", lambda c, g: t / "dcache" / g), \
                    patch("ipa.pso_targets", lambda c, tgt: ([{"gpuArch": "applegpu_g18p", "os": 27}], 0, "paired")), patch("patches.seed_sources", lambda c, g, old=None: None):
                sgrade_bf.rebuild(c, "0100aaaa00000000", src, plat, t / "w")
            return envs

    def test_ios_stages_get_device_pairs(self):
        self.assertEqual(self.run_rebuild("ios"), ["applegpu_g18p:27"] * len(sgrade_bf.STAGES))

    def test_mac_stages_untouched(self):
        self.assertEqual(self.run_rebuild("macos"), [None] * len(sgrade_bf.STAGES))


class RebuildSeedSources(unittest.TestCase):
    """12-06：重编（「更新这款」/ 推送时补库）的阶段子进程带管线种子的额外来源 S2A_PSO_SOURCES_EXTRA，同出包 patches.seed_sources。
    原先只有出包作业设它，重编时种子阶段出空表、只在种子里的对不出基础管线。期望手写：私有目录 community-cache/games/<程序号大写>/pso/ 里有一张 .tsv →
    iPhone、Mac 每一步都是这个目录；没有这张表 → 不设（None）"""
    def run_rebuild(self, plat, cloud):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp); src = t / "src"; src.mkdir(); envs = []
            done = t / "cur"; lib = done / "shaders/direct/b-new"; lib.mkdir(parents=True); (lib / "lib.idx").write_bytes(b"L"); (done / "shaders/direct/keys.tsv").write_text("k\n")
            pso = t / "priv/community-cache/games/0100AAAA00000000/pso"
            if cloud: pso.mkdir(parents=True); (pso / "cloud.tsv").write_text("S\ta\tb\n")
            c = types.SimpleNamespace(engine=str(t), logs=str(t / "logs"), task="t", private=str(t / "priv"), env=lambda: {}, emit=lambda *a, **k: None,
                                      run=lambda args, log, env, **k: envs.append(env.get("S2A_PSO_SOURCES_EXTRA")))
            with patch.object(sgrade_bf, "WIN", False), patch.object(sgrade_bf, "_clone", lambda c, a, b: Path(b).mkdir(parents=True)), \
                    patch("layout.set_current", lambda *a, **k: None), patch("layout.current_root", lambda c, p: done), \
                    patch("layout.path", lambda c, g, *a, **k: t / "no-seen"), \
                    patch("library.direct_cache_dir", lambda c, g: t / "dcache" / g), patch("ipa.pso_targets", lambda c, tgt: ([], 0, "")):
                sgrade_bf.rebuild(c, "0100aaaa00000000", src, plat, t / "w")
            return envs, str(pso)

    def test_cloud_seed_reaches_every_stage(self):
        for plat in ("ios", "macos"):
            with self.subTest(plat=plat):
                envs, want = self.run_rebuild(plat, True)
                self.assertEqual(envs, [want] * len(sgrade_bf.STAGES))

    def test_no_seed_leaves_it_unset(self):
        self.assertEqual(self.run_rebuild("ios", False)[0], [None] * len(sgrade_bf.STAGES))


REPO = Path(sgrade_bf.__file__).resolve().parents[2]
SEED_FIXTURE = REPO / "graphics/nvn/games/01006F8002326000/pso_manifest.tsv"   # 仓库里一份真种子表（S 417、R 546、C 2 行，R 行 432 字节键）


def seed_rows(text):
    """种子表里要建的行（去掉注释、空行）→ 集合"""
    return {l for l in text.splitlines() if l and not l.startswith("#")}


class RebuildSeedOnlyGrows(unittest.TestCase):
    """12-25 普查：「更新这款」重编后随包种子表骤降（一款开放世界游戏 iPad 52066 → 0 行；iPhone 10037 → 0）。原因：重编的种子阶段只认这台电脑上的来源
    （本机 pso_seed/、手机拉回的 seen、已缓存的云端种子），云端种子只有出包 / 推送补表才去取，旧库里那张表也不带。修后两样分开证：
    ① 云端种子缓存空、下载站有这款 → 重编前刷新，新表行 = 下载站那份的行；② 缓存空、下载站也取不到、旧表在 → 新表行 = 旧表的行。
    期望不跑被测实现算：用一份真种子表当来源，键表按它自己的键手写（每条都对得上库），所以新表应恰好是这份表的全部行（集合相等）。
    种子阶段跑真的 run_knowledge.py + pso_seed.py，环境取重编交给 direct_seed 阶段的那一份（其余阶段桩掉）"""
    GID = "01006F8002326000"

    def keys_of(self, text):
        keys = set()
        for l in text.splitlines():
            c = l.split("\t")
            if c[0] in ("S", "C") and len(c) >= 2:
                keys.add(c[1][:16])
            elif c[0] == "R" and len(c) >= 2:
                b = bytes.fromhex(c[1])
                keys.update(x.split(b"\0", 1)[0].decode()[:16] for x in (b[:24], b[24:48]) if x[0])
        return keys

    def generated(self, *, old, cloud):
        """old：旧库里有没有种子表；cloud：下载站这款的种子原文（None = 取不到）。私有目录的云端种子缓存一律是空的。→ 重编出的种子表文本"""
        text = SEED_FIXTURE.read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp); src = t / "src"; src.mkdir(); envs = {}
            done = t / "cur"; lib = done / "shaders/direct/b-new"; lib.mkdir(parents=True); (lib / "lib.idx").write_bytes(b"L")
            keys = done / "shaders/direct/keys.tsv"; keys.write_text("".join(k + "\n" for k in sorted(self.keys_of(text))))
            oldp = t / "pack/shaders/direct/pso_manifest.tsv"
            if old:
                oldp.parent.mkdir(parents=True); oldp.write_text(text, encoding="utf-8")
            c = types.SimpleNamespace(engine=str(t), logs=str(t / "logs"), task="t", private=str(t / "priv"), env=lambda: {}, emit=lambda *a, **k: None,
                                      run=lambda args, log, env, **k: envs.setdefault(Path(str(args[1])).stem, dict(env)))
            with patch.object(sgrade_bf, "WIN", False), patch.object(sgrade_bf, "_clone", lambda c, a, b: Path(b).mkdir(parents=True)), \
                    patch("layout.set_current", lambda *a, **k: None), patch("layout.current_root", lambda c, p: done), \
                    patch("layout.path", lambda c, g, *a, **k: t / "no-seen"), \
                    patch("library.direct_cache_dir", lambda c, g: t / "dcache" / g), patch("ipa.pso_targets", lambda c, tgt: ([], 0, "")), \
                    patch("patches.pso_text", lambda c, g, src=None: cloud):
                sgrade_bf.rebuild(c, self.GID, src, "ios", t / "w", old_manifest=oldp)
            env = dict(os.environ, S2A_PSO_SOURCES=str(t / "no-local-seed"))   # 本机 pso_seed/ 没有这款
            extra = envs["stage_direct_seed"].get("S2A_PSO_SOURCES_EXTRA")
            if extra:
                env["S2A_PSO_SOURCES_EXTRA"] = extra
            else:
                env.pop("S2A_PSO_SOURCES_EXTRA", None)
            py = [sys.executable, "-X", "utf8"]
            subprocess.run(py + [str(REPO / "graphics/tools/direct/run_knowledge.py"), str(t / "k"), self.GID], env=env, check=True, capture_output=True)
            sk = subprocess.run(py + [str(REPO / "graphics/tools/direct/pso_layout.py"), "skey-size"], check=True, capture_output=True, text=True).stdout.strip()
            out = t / "new_manifest.tsv"
            subprocess.run(py + [str(REPO / "graphics/tools/direct/pso_seed.py"), str(out), str(keys), str(done / "shaders/direct/shader_map.tsv"), sk,
                                 str(t / "k/seen.tsv")], env=env, check=True, capture_output=True)
            return out.read_text(encoding="utf-8")

    def test_fixture_is_what_we_think(self):
        rows = seed_rows(SEED_FIXTURE.read_text(encoding="utf-8"))
        self.assertEqual(sum(1 for r in rows if r.startswith("R\t")), 546)
        self.assertEqual(len(rows), 965)

    def test_cloud_seed_is_fetched_before_rebuild(self):
        """①：缓存空、旧表不在、下载站有 → 新表 = 下载站那份。负对照（去掉 seed_extra 里的 pso_refresh）：新表空"""
        want = seed_rows(SEED_FIXTURE.read_text(encoding="utf-8"))
        self.assertEqual(seed_rows(self.generated(old=False, cloud=SEED_FIXTURE.read_bytes())), want)

    def test_old_seed_table_is_kept(self):
        """②：缓存空、下载站取不到、旧表在 → 新表 = 旧表。负对照（seed_extra 不带旧表）：新表空"""
        want = seed_rows(SEED_FIXTURE.read_text(encoding="utf-8"))
        self.assertEqual(seed_rows(self.generated(old=True, cloud=None)), want)

    def test_nothing_anywhere_stays_empty(self):
        """来源全没有：新表只有表头（不凭空造行）"""
        self.assertEqual(seed_rows(self.generated(old=False, cloud=None)), set())


class MacRebuildProgress(unittest.TestCase):
    """D-QPGF：Mac 重出（STAGES 逐步跑阶段脚本）每步之前报一次「已完成几步 / 共几步」，最后报满。期望按 STAGES 手算：0/5 → 第 1 步 → 1/5 → … → 第 5 步 → 5/5"""
    def test_reports_step_counts_between_stages(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp); src = t / "src"; src.mkdir(); seq = []
            done = t / "cur"; lib = done / "shaders/direct/b-new"; lib.mkdir(parents=True); (lib / "lib.idx").write_bytes(b"L"); (done / "shaders/direct/keys.tsv").write_text("k\n")
            c = types.SimpleNamespace(engine=str(t), logs=str(t / "logs"), task="t", env=lambda: {},
                                      emit=lambda kind, msg="", **k: seq.append((kind, k.get("done"), k.get("total"))) if kind == "progress" else None,
                                      run=lambda args, log, env, **k: seq.append(("run", Path(str(args[1])).name)))
            with patch.object(sgrade_bf, "WIN", False), patch.object(sgrade_bf, "_clone", lambda c, a, b: Path(b).mkdir(parents=True)), \
                    patch("layout.set_current", lambda *a, **k: None), patch("layout.current_root", lambda c, p: done), \
                    patch("library.direct_cache_dir", lambda c, g: t / "dcache" / g), patch("ipa.pso_targets", lambda c, tgt: ([], 0, "")), patch("patches.seed_sources", lambda c, g, old=None: None):
                sgrade_bf.rebuild(c, "0100aaaa00000000", src, "ios", t / "w")
            n = len(sgrade_bf.STAGES)
            want = []
            for i, (st, _) in enumerate(sgrade_bf.STAGES):
                want += [("progress", i, n), ("run", f"stage_{st}.sh")]
            want.append(("progress", n, n))
            self.assertEqual(seq, want)


class WindowsRebuildTests(unittest.TestCase):
    """Windows 重出直连库（_rebuild_win）：另起进程跑 Windows 出包的直连库那一步（oneclick_win.direct），环境用作业层的（c.env）＋ iOS 平台 ＋ 这款的直连缓存。期望按方案手写"""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(); self.addCleanup(self.tmp.cleanup)
        t = Path(self.tmp.name)
        self.root = t / "src"; (self.root / "exefs").mkdir(parents=True)
        (self.root / "shaders/direct/b-old").mkdir(parents=True); (self.root / "extract").mkdir()   # 旧库与旧抽取：重出前要清掉
        self.seen = {}; self.metal = True
        def run(args, log, env, cwd=None, **k):
            root, work, tid = Path(args[-3]), Path(args[-2]), args[-1]
            self.seen.update(code=args[args.index("-c") + 1], root=root, tid=tid, env=env, cwd=cwd, stale=[p for p in ("shaders/direct", "extract") if (root / p).exists()])
            out = work / "direct"
            if self.metal:
                (out / "b-new").mkdir(parents=True); (out / "b-new/lib.idx").write_bytes(b"L"); (out / "keys.tsv").write_text("k\n")
            (work / "direct_result.txt").write_text(str(out) if self.metal else "", encoding="utf-8")
        self.c = types.SimpleNamespace(engine=str(t / "eng"), logs=str(t / "logs"), task="t", env=lambda: {"S2A_PREBUILT_TOOLS": "pre"}, run=run)

    def rebuild(self):
        with patch.object(sgrade_bf, "WIN", True), patch.object(sgrade_bf, "_win_profile", lambda c, root: self.seen.setdefault("profile", Path(root))), \
                patch("patches.seed_sources", lambda c, g, old=None: None), patch("patches.pso_refresh", lambda c, g: False), \
                patch("library.direct_cache_dir", lambda c, g: Path(self.tmp.name) / "dcache" / g), \
                patch.object(sgrade_bf, "pipelines", lambda c, g, direct, work: self.seen.update(pipelines=Path(direct))):
            return sgrade_bf.rebuild(self.c, "0100aaaa00000000", self.root, "ios", Path(self.tmp.name) / "w")

    def test_runs_windows_direct_step_in_job_env(self):
        out = self.rebuild()
        self.assertEqual(sgrade_bf.lib_dir(out).name, "b-new")
        self.assertIn("ow.direct(", self.seen["code"])
        self.assertEqual((self.seen["root"], self.seen["tid"], self.seen["cwd"]), (self.root, "0100AAAA00000000", self.c.engine))
        self.assertEqual(self.seen["profile"], self.root, "先补配置档")
        self.assertEqual(self.seen["pipelines"], out, "新库要接着出随包管线（原先这条路没有，换上的库一份都没有）")
        self.assertEqual(self.seen["stale"], [], "旧库 / 旧抽取不带进重出")
        env = self.seen["env"]
        self.assertEqual((env["S2A_PREBUILT_TOOLS"], env["S2A_PACK_PLAT"], env["S2A_DIRECT_CACHE"]),
                         ("pre", "ios", str(Path(self.tmp.name) / "dcache" / "0100aaaa00000000")), "作业层环境（随包预编件）＋ iOS ＋ 这款出包时的直连缓存")

    def test_seed_sources_reach_windows_step(self):
        """12-25：Windows 重编同样把种子额外来源（seed_extra：本机 seen / 云端种子 / 旧种子表）交给出库进程。原先这条路不设，重编出的种子表只有本机 pso_seed/ 那份"""
        with patch("patches.seed_sources", lambda c, g, old=None: "S1" + os.pathsep + "S2"):
            with patch.object(sgrade_bf, "WIN", True), patch.object(sgrade_bf, "_win_profile", lambda c, root: None), patch("patches.pso_refresh", lambda c, g: False), \
                    patch("library.direct_cache_dir", lambda c, g: Path(self.tmp.name) / "dcache" / g), patch.object(sgrade_bf, "pipelines", lambda *a: None):
                sgrade_bf.rebuild(self.c, "0100aaaa00000000", self.root, "ios", Path(self.tmp.name) / "w")
        self.assertEqual(self.seen["env"].get("S2A_PSO_SOURCES_EXTRA"), "S1" + os.pathsep + "S2")

    def test_no_metal_gives_none(self):
        self.metal = False
        self.assertIsNone(self.rebuild())

    def test_success_keeps_direct_logs(self):
        """#502 D-5TDG：重编出空库、沿用旧库这条成功路径，空库原因只在工作目录的 *.log 里（抽取日志末行），原先只在失败时拷、诊断包看不到。
        期望：成功也拷进 <logs>/<任务>/win-direct/，内容原样。负对照：改前的写法（只在 except Failure 里拷）此处不会有这个文件"""
        run0 = self.c.run
        def run(args, log, env, cwd=None, **k):
            work = Path(args[-2]); work.mkdir(parents=True, exist_ok=True)
            (work / "direct_lib.log").write_text("🟡 离线 0 支、运行时首遇现编（直连库失败：Unreal 着色器存档抽不出）\n", encoding="utf-8")
            run0(args, log, env, cwd=cwd, **k)
        self.c.run = run
        self.assertIsNotNone(self.rebuild())
        kept = Path(self.c.logs) / "t" / "win-direct" / "direct_lib.log"
        self.assertIn("Unreal 着色器存档抽不出", kept.read_text(encoding="utf-8"))

    def test_stalled_step_is_retried_once(self):
        """#3170：重编卡住（看门狗停掉、日志里有它那句）→ 自动再试一次就成；两次都卡 → 上抛；不是卡住的失败 → 不重试。
        第二次开跑前上一次的半截（工作目录、旧抽取）要清掉，第一次的日志另留一份"""
        run0, red = self.c.run, "【红】无进展看门狗：direct_lib.py 600 秒没有任何进展\n"
        for stalls, line, want in ((1, red, 2), (2, red, 2), (1, "🔴 出库失败 rc=1\n", 1)):
            with self.subTest(stalls=stalls, line=line):
                calls, said = [], []
                def run(args, log, env, cwd=None, **k):
                    root, work = Path(args[-3]), Path(args[-2])
                    calls.append((str(args[3]).endswith("nostall.py"), (work / "half").exists(), (root / "extract").exists()))
                    if len(calls) <= stalls:
                        (work / "half").write_text("x"); (root / "extract").mkdir()
                        (work / "direct_lib.log").write_text(line, encoding="utf-8")
                        raise sgrade_bf.Failure("更新失败（退出码 1）")
                    run0(args, log, env, cwd=cwd, **k)
                self.c.run, self.c.emit = run, lambda *a, **k: said.append(a)
                if stalls == 1 and want == 2:
                    self.assertEqual(sgrade_bf.lib_dir(self.rebuild()).name, "b-new")
                    self.assertIn("无进展看门狗", (Path(self.c.logs) / "t/sgbf_stalled_direct_lib.log").read_text(encoding="utf-8"))
                else:
                    with self.assertRaises(sgrade_bf.Failure):
                        self.rebuild()
                self.assertEqual(calls, [(True, False, False)] * want, "每次都套看门狗、都从干净目录开始")
                self.assertEqual(len(said), want - 1)

    def test_stalled_profile_step_is_retried_and_named(self):
        """重编前读配置档那几步原先没有任何时限：卡住 → 停掉再试一次，还卡就报是哪个脚本。用真的看门狗跑真进程"""
        eng = Path(self.tmp.name) / "eng"; (eng / "tools").mkdir(parents=True); (eng / "graphics/nvn/tools").mkdir(parents=True)
        (eng / "tools/nostall.py").write_bytes((Path(sgrade_bf.__file__).resolve().parents[2] / "tools/nostall.py").read_bytes())
        mark = Path(self.tmp.name) / "ran"
        for hang, ok in ((1, True), (9, False)):
            with self.subTest(hang=hang):
                mark.write_text("")
                (eng / "graphics/nvn/tools/gfx_api.py").write_text(
                    f"import time, pathlib\np = pathlib.Path({str(mark)!r})\np.write_text(p.read_text() + 'x')\n"
                    f"if len(p.read_text()) <= {hang}: time.sleep(600)\nprint('gl\\tx')\n", encoding="utf-8")
                said = []; self.c.emit = lambda *a, **k: said.append(a); self.c.env = lambda: dict(os.environ, S2A_NOSTALL_POLL="0.5")
                with patch.object(sgrade_bf, "STALL_S", 3):
                    if ok:
                        sgrade_bf._win_profile(self.c, self.root)
                    else:
                        with self.assertRaisesRegex(sgrade_bf.Failure, "gfx_api.py 退出 124"):
                            sgrade_bf._win_profile(self.c, self.root)
                self.assertEqual((len(mark.read_text()), len(said)), (2, 1), "一共跑两次、说一次")

    def test_failure_keeps_direct_lib_log(self):
        # D-Z2VA：直连库那一步失败时，它的日志 direct_lib.log 写在临时工作目录里（oneclick_win.Run.sh），随临时目录删掉、诊断包里没有，定不了崩因。
        #   期望：失败照旧上抛，工作目录下的 *.log 拷进本任务的日志目录 <logs>/<任务>/win-direct/
        def run(args, log, env, cwd=None, **k):
            work = Path(args[-2]); work.mkdir(parents=True, exist_ok=True)
            (work / "direct_lib.log").write_text("🔴 出库失败 rc=1：Unhandled exception. X\n", encoding="utf-8")
            raise sgrade_bf.Failure("更新失败（退出码 1）")
        self.c.run = run
        with self.assertRaises(sgrade_bf.Failure):
            self.rebuild()
        kept = Path(self.c.logs) / "t" / "win-direct" / "direct_lib.log"
        self.assertIn("Unhandled exception. X", kept.read_text(encoding="utf-8"))

if __name__ == "__main__":
    unittest.main()


class WinDirectTemp(unittest.TestCase):
    """#2590 / D-N5HQ：Windows「更新这款」重编直连库（_rebuild_win 起的 WIN_DIRECT 脚本）编库临时文件要跟工作目录走，不落系统盘 %TEMP%。
    真跑 WIN_DIRECT（oneclick_win.direct 换成记下当时 TMP / TEMP / TMPDIR 的桩），期望手写：三者都 = <工作目录>/tmp，且目录已建；
    负对照（脚本里没有 work_temp 那行）：三者仍是调用方给的原值"""
    def run_script(self, script, work, tmp0):
        import subprocess, sys
        repo = Path(__file__).resolve().parents[3]
        probe = ("import os, json, sys\nfrom pathlib import Path\nfrom pack.orch import oneclick_win as ow\n"
                 "def fake(run, root, plat, j, tid):\n"
                 "    Path(sys.argv[2], 'env.json').write_text(json.dumps({k: os.environ.get(k) for k in ('TMP', 'TEMP', 'TMPDIR')}))\n"
                 "    return None\n"
                 "ow.direct = fake\n"
                 "ow.host_decoder_gate = ow.glslc_gate = lambda run, x: None\n") + script   # 两道解包后判定不归本例管（WinDirectDecoder 测）
        env = dict(os.environ, TMP=tmp0, TEMP=tmp0, TMPDIR=tmp0)
        env.pop('S2A_KEEP_SYSTEM_TEMP', None)
        subprocess.run([sys.executable, '-c', probe, str(work / 'root'), str(work), '0100F2C0115B6000'], cwd=repo, env=env, check=True)
        return json.loads((work / 'env.json').read_text())

    def test_work_temp_before_direct(self):
        # 非 Windows 建在 /tmp 下（12-12）：沙箱临时目录很深时 <工作目录>/tmp 超过 unix 套接字路径上限，work_temp 有意改用 /tmp/s2a-t… 短路径，
        #   期望「临时目录在工作目录下」就随跑它的机器的临时目录深浅变红（门禁沙箱下稳定红）；本例只验「设到工作目录」这一条，路径要短
        with tempfile.TemporaryDirectory(dir=None if os.name == "nt" else "/tmp") as t:
            work = Path(t).resolve() / 'w'; work.mkdir(); (work / 'root').mkdir(); tmp0 = str(Path(t) / 'systemp')
            got = self.run_script(sgrade_bf.WIN_DIRECT, work, tmp0)
            want = str(work / 'tmp')
            self.assertEqual(got, {'TMP': want, 'TEMP': want, 'TMPDIR': want}, '编库临时目录要在工作目录下（不落系统 Temp）')
            self.assertTrue((work / 'tmp').is_dir())
            print('【负对照开始】')
            old = sgrade_bf.WIN_DIRECT.replace('ow.work_temp(work)', 'pass')   # 负对照：改前的脚本
            self.assertNotEqual(old, sgrade_bf.WIN_DIRECT)
            (work / 'env.json').unlink()
            self.assertEqual(self.run_script(old, work, tmp0), {'TMP': tmp0, 'TEMP': tmp0, 'TMPDIR': tmp0}, '负对照：不设就沿用调用方的系统 Temp')
            print('【负对照结束】')


class WinDirectDecoder(unittest.TestCase):
    """#502 D-5TDG：Windows「更新这款」重编直连库（WIN_DIRECT）要过一键出包解包后同样的两道判定（oneclick_win.host_decoder_gate / glslc_gate），
    原先没有：Oodle 压缩的 Unreal 款抽取读不了 pak、1 秒退 3 出空库、沿用旧库，「建议更新」点完还在。
    真跑 WIN_DIRECT：产物根 romfs 里放一个旧版尾部的 Unreal pak（host_decoder 判「要游戏解码器」，同 tests/host_decoder_test.py ⑧ 的 pak_v4），
    gamedec 换成返回固定路径的桩、glslc_gate 换成记下参数的桩、direct 换成记下当时环境的桩。期望手写：
    direct 起来时 DM_OODLE_HOST = 桩给的 gamedec 路径、DM_OODLE_MODULES = 产物根，glslc_gate 收到的也是产物根；
    负对照（改前的脚本，没有两道判定那行）：DM_OODLE_HOST / DM_OODLE_MODULES 都没设，glslc_gate 没被调"""
    PAK_V4 = b"\0" * 64 + b"\0" + struct.pack("<IIQQ", 0x5A6F12E1, 4, 0, 0) + b"\0" * 20   # Unreal pak 旧版尾部：加密 u8、魔数、版本 4、索引偏移 / 长、SHA-1

    def run_script(self, script, work, root, exe):
        import subprocess, sys
        repo = Path(__file__).resolve().parents[3]
        probe = ("import os, json, sys\nfrom pathlib import Path\nfrom pack.orch import oneclick_win as ow\n"
                 f"ow.gamedec = lambda run: Path({str(exe)!r})\n"
                 "seen = []\n"
                 "ow.glslc_gate = lambda run, x: seen.append(str(x))\n"
                 "def fake(run, root, plat, j, tid):\n"
                 "    Path(sys.argv[2], 'env.json').write_text(json.dumps(dict({k: os.environ.get(k) for k in ('DM_OODLE_HOST', 'DM_OODLE_MODULES')}, glslc=seen)))\n"
                 "    return None\n"
                 "ow.direct = fake\n") + script
        env = {k: v for k, v in os.environ.items() if k not in ("DM_OODLE_HOST", "DM_OODLE_MODULES", "DM_GLSLC_HOST")}
        subprocess.run([sys.executable, "-c", probe, str(root), str(work), "0100606026F12000"], cwd=repo, env=env, check=True)
        return json.loads((work / "env.json").read_text())

    def test_decoder_gate_before_direct(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t).resolve(); work, root, exe = t / "w", t / "root", t / "bin" / "gamedec.exe"
            work.mkdir(); (root / "romfs/J/Paks").mkdir(parents=True); (root / "romfs/J/Paks/p.pak").write_bytes(self.PAK_V4)
            got = self.run_script(sgrade_bf.WIN_DIRECT, work, root, exe)
            self.assertEqual(got, {"DM_OODLE_HOST": str(exe), "DM_OODLE_MODULES": str(root), "glslc": [str(root)]},
                             "重编直连库前要按产物根判出游戏解码器并设好，GLSLC 那道也要过")
            print("【负对照开始】")
            old = sgrade_bf.WIN_DIRECT.replace("run = ow.Run(work)\now.host_decoder_gate(run, root); ow.glslc_gate(run, root)\nout = ow.direct(run,",
                                               "out = ow.direct(ow.Run(work),")   # 改前的脚本
            self.assertNotEqual(old, sgrade_bf.WIN_DIRECT)
            (work / "env.json").unlink()
            self.assertEqual(self.run_script(old, work, root, exe), {"DM_OODLE_HOST": None, "DM_OODLE_MODULES": None, "glslc": []},
                             "负对照：改前的脚本不判游戏解码器，抽取读不了 Oodle pak")
            print("【负对照结束】")


class BackgroundRequestTest(unittest.TestCase):
    """后台重建请求（rebuild_background → lib_rebuild_bg.py）要带上作业环境找随包工具用的字段（#3091）。期望手写：
    作业请求里有 resources（随包资源目录）→ 后台请求原样带上；作业自己的操作名不带；gameId 按本款大写"""
    def test_request_carries_resources(self):
        with tempfile.TemporaryDirectory() as t:
            c = types.SimpleNamespace(r={"schema": 1, "resources": "D:/S2Arm/Launcher", "libraryId": "lib-1", "operation": "installUpdate"},
                                      private=Path(t) / "priv", library=Path(t) / "lib", engine=Path(t) / "eng")
            with patch("subprocess.Popen") as po:
                sgrade_bf.rebuild_background(c, "0100aaaa00000000")
            req = json.loads((Path(t) / "priv" / sgrade_bf.CACHE / "0100AAAA00000000.request.json").read_text(encoding="utf-8"))
            self.assertEqual(req.get("resources"), "D:/S2Arm/Launcher", "后台请求带上随包资源目录（没带 Windows 找不到随包预编件）")
            self.assertEqual(req["gameId"], "0100AAAA00000000")
            self.assertNotIn("operation", req, "作业自己的操作名不带进后台请求")
            self.assertTrue(po.called)
