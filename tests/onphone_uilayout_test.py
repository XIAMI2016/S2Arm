#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：graphics/widen/scan/ui_lyt.py graphics/widen/scan/yaz0enc.c graphics/tools/yaz0dec.c runtime/rewriter/capi.c pack/onphone/driver.py
"""界面布局在手机上的进程内路：python3 tests/onphone_uilayout_test.py（几秒，不要游戏；要 cc、zstd 和 Python ≥ 3.14）
  同一份合成 RomFS（四种封装：裸 SARC、Yaz0、zstd、带字典 zstd；外加包里套 Yaz0）走两条路：电脑的（起 zstd / yaz0enc 子进程、进程池）与手机的（S2A_UILYT_LIB，禁掉起子进程）。
  期望手算：画布 1280×720、屏宽 2346 → 新宽 1280 × (2346/1080) ÷ (1280/720) = 1564，每包一个纯色整画布底被改。"""
import os, shutil, struct, subprocess, sys, tempfile, unittest
from pathlib import Path

H = Path(__file__).resolve().parent.parent
TOOL = H / "graphics/widen/scan/ui_lyt.py"
WANT_W = 1564.0


def sec(magic, body): return magic + struct.pack("<I", 8 + len(body)) + body


def flyt():   # 一张 1280×720 画布，根控件 + 一个贴满的纯色图片控件（没有贴图）
    pane = lambda name, w, h: bytes(4) + name.ljust(24, b"\0") + bytes(8) + struct.pack("<8f", 0, 0, 0, 0, 0, 0, 1, 1) + struct.pack("<2f", w, h)
    lyt = sec(b"lyt1", bytes(4) + struct.pack("<4f", 1280, 720, 0, 0))
    mat = sec(b"mat1", struct.pack("<HHI", 1, 0, 16) + b"M_Base".ljust(28, b"\0") + bytes(32))
    pic = sec(b"pic1", pane(b"P_Base", 1280, 720) + bytes(16) + struct.pack("<HH", 0, 0))
    secs = [lyt, mat, sec(b"pan1", pane(b"RootPane", 1280, 720)), sec(b"pas1", b""), pic, sec(b"pae1", b"")]
    body = b"".join(secs)
    return b"FLYT" + struct.pack("<HHIIHH", 0xFEFF, 0x14, 0x09000000, 0x14 + len(body), len(secs), 0) + body


def sarc(name, data):
    nm = name.encode() + b"\0"; nm += bytes(-len(nm) % 4)
    doff = (0x14 + 0xC + 16 + 8 + len(nm) + 0xFF) & ~0xFF
    b = b"SARC" + struct.pack("<HHIIHH", 0x14, 0xFEFF, doff + len(data), doff, 0x100, 0)
    b += b"SFAT" + struct.pack("<HHI", 0xC, 1, 0x65) + struct.pack("<IIII", 1, 0x01000000, 0, len(data)) + b"SFNT" + struct.pack("<HH", 8, 0) + nm
    return b + bytes(doff - len(b)) + data


def yaz0(raw):   # 只写字面量的合法 Yaz0（与被测编码器无关）
    out = bytearray(b"Yaz0" + struct.pack(">I", len(raw)) + bytes(8))
    for k in range(0, len(raw), 8): c = raw[k:k + 8]; out.append((0xFF << (8 - len(c))) & 0xFF); out += c
    return bytes(out)


def zs(raw, d, dic=None):
    return subprocess.run(["zstd", "-qc", "-3", *(["-D", str(dic)] if dic else [])], input=raw, capture_output=True, check=True).stdout


class UiLayout(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.t = t = Path(tempfile.mkdtemp(prefix="uilyt "))
        cls.lib = t / "libcodec.dylib"   # capi.c 里那几行同一种编法（只取编解码，不要改写器的依赖）
        tail = (H / "runtime/rewriter/capi.c").read_text(encoding="utf-8").split("#pragma GCC visibility push(default)")[1]
        (t / "c.c").write_text("#pragma GCC visibility push(default)" + tail.replace("../../", str(H) + "/"), encoding="utf-8")
        subprocess.run(["cc", "-O2", "-fvisibility=hidden", "-shared", "-fPIC", "-o", str(cls.lib), str(t / "c.c")], check=True)
        r = cls.r = t / "romfs"; f = flyt(); inner = sarc("blyt/A.bflyt", f)
        for d in ("Layout", "UI", "Pack"): (r / d).mkdir(parents=True)
        (t / "s").mkdir()
        for i in range(60): (t / "s" / f"{i}").write_bytes(sarc(f"blyt/B{i}.bflyt", f + os.urandom(64)) * 2)
        subprocess.run(["zstd", "-q", "--train", *map(str, sorted((t / "s").iterdir())), "--maxdict=2048", "--dictID=77", "-o", str(t / "d.zsdic")], check=True, capture_output=True)
        (r / "Pack/ZsDic.pack.zs").write_bytes(zs(sarc("zs.zsdic", (t / "d.zsdic").read_bytes()), t))
        cls.packs = {"Layout/raw.sarc": inner, "Layout/y.szs": yaz0(inner), "UI/z.blarc.zs": zs(inner, t), "UI/dict.blarc.zs": zs(inner, t, t / "d.zsdic"),
                     "Pack/nest.pack": sarc("Layout/Common.sblarc", yaz0(inner))}
        for n, b in cls.packs.items(): (r / n).write_bytes(b)
        (r / "Layout/plain.bin").write_bytes(b"not a package")

    @classmethod
    def tearDownClass(cls): shutil.rmtree(cls.t, ignore_errors=True)

    def plain(self, b, depth=0):   # 外部工具解开 → 里面图片控件的宽
        if b[:4] == b"\x28\xb5\x2f\xfd":
            hit = [a for a in ([], ["-D", str(self.t / "d.zsdic")]) if subprocess.run(["zstd", "-dcq", *a], input=b, capture_output=True).returncode == 0]
            return self.plain(subprocess.run(["zstd", "-dcq", *hit[0]], input=b, capture_output=True, check=True).stdout)
        if b[:4] == b"Yaz0":
            sys.path.insert(0, str(H / "graphics/tools")); import nxfmt
            return self.plain(nxfmt.yaz0_decompress_py(b))
        if b"Yaz0" in b: return self.plain(b[b.index(b"Yaz0"):])
        i = b.index(b"pic1"); return struct.unpack_from("<f", b, i + 0x4C)[0]

    def run_tool(self, out, inproc):
        code = ("import runpy, subprocess, sys\n"
                + ("def ban(*a, **k): raise RuntimeError('banned')\nsubprocess.run = subprocess.Popen = ban\n" if inproc else "")
                + "sys.argv = sys.argv[1:]\nif __name__ == '__main__': runpy.run_path(sys.argv[0], run_name='__main__')\n")
        env = dict(os.environ, J="2", S2A_RUN_ROOT=str(self.t / "run"), **({"S2A_UILYT_LIB": str(self.lib), "NXFMT_YAZ0LIB": str(self.lib)} if inproc else {}))
        if not inproc: env.pop("S2A_UILYT_LIB", None)
        a = [sys.executable, "-c", code, str(TOOL)] if inproc else [sys.executable, str(TOOL)]
        return subprocess.run([*a, str(self.r), str(out), "2346"], capture_output=True, text=True, env=env)

    def test_same_as_desktop(self):
        outs = {}
        for tag, inproc in (("mac", False), ("phone", True)):
            o = self.t / tag; r = self.run_tool(o, inproc); self.assertEqual(r.returncode, 0, r.stdout[-600:] + r.stderr[-600:])
            self.assertIn("改了 5 个整画布底", r.stdout)
            outs[tag] = {p.relative_to(o).as_posix(): p.read_bytes() for p in o.rglob("*") if p.is_file()}
            self.assertEqual(sorted(outs[tag]), sorted(self.packs), tag)
            self.assertEqual({n: self.plain(b) for n, b in outs[tag].items()}, {n: WANT_W for n in self.packs}, tag)
        for n in ("Layout/raw.sarc", "Layout/y.szs", "Pack/nest.pack"): self.assertEqual(outs["mac"][n], outs["phone"][n], n)   # Yaz0 同一份编码器，逐字节相同
        self.assertEqual({n: self.plain(b) for n, b in self.packs.items()}, {n: 1280.0 for n in self.packs})   # 反证：原件是 1280，读法分得出改没改

    def test_driver_step(self):
        sys.path.insert(0, str(H)); sys.path.insert(0, str(H / "pack/onphone")); import driver as D
        w = self.t / "root"; shutil.copytree(self.r, w / "romfs")
        self.assertEqual(D.uilayout(w, self.lib), 5)
        self.assertEqual((w / "ui_overlay.tsv").read_text(encoding="utf-8").splitlines(), sorted(self.packs))
        self.assertEqual(self.plain((w / "ui_overlay/romfs/UI/dict.blarc.zs").read_bytes()), WANT_W)
        e = self.t / "none"; (e / "romfs/Model").mkdir(parents=True)
        self.assertEqual(D.uilayout(e, self.lib), 0); self.assertFalse((e / "ui_overlay").exists())


class MultiProgram(unittest.TestCase):
    def test_flag(self):
        sys.path.insert(0, str(H)); from pack.onphone import phone_pack as P
        with tempfile.TemporaryDirectory() as d:
            x = Path(d); self.assertEqual(P.multi_program_flags(x), [])
            (x / "unpack.tsv").write_text("title_id\t0100000000000000\n", encoding="utf-8"); self.assertEqual(P.multi_program_flags(x), [])
            (x / "unpack.tsv").write_text("title_id\t0100000000000000\nprograms\t2\nprogram_index\t0\n", encoding="utf-8")
            self.assertEqual(len(P.multi_program_flags(x)), 1); self.assertIn("2 支", P.multi_program_flags(x)[0])


if __name__ == "__main__":
    unittest.main()
