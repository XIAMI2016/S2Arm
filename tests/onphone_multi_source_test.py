#!/usr/bin/env python3
"""门禁覆盖：pack/onphone/phone_pack.py pack/source_pick.py
手机出包一次选几个文件（本体 / 更新 / DLC）：真跑 phone_pack 的认游戏与解包两段，原生库换成按文件名给内容清单的桩。
  ① 本体 + 更新 + DLC + 别的游戏的更新：用前三个、点名第四个，版本取更新的；② 续跑时文件换了位置，解包拿到的是新路径；
  ③ 没有本体、④ 两款本体：报红的话里点名每个文件是什么、不提命令行参数；⑤ 只选一个文件照旧。"""
import json, os, sys, tempfile, types, unittest
from pathlib import Path
R = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(R), str(R / "pack/onphone")]
import subprocess
import shader_build as SB
import phone_pack as PP

A, B = "01AAAAAAAAAAA000", "01BBBBBBBBBBB000"


def pkg(base, kind, ver, disp, name="", size=0):
    return dict(baseId=base, type=kind, version=ver, display=disp, name=name, contentBytes=size, guestIsa="aarch64")


INV = {"a.nsp": [pkg(A, "base", 0, "1.0.0", "甲游戏", 9 << 30)], "b.nsp": [pkg(B, "base", 0, "1.0.0", "乙游戏", 8 << 30)],
       "a_upd.nsp": [pkg(A, "update", 65536, "1.1.0", "甲游戏")], "a_dlc.nsp": [pkg(A, "dlc", 0, "")], "b_upd.nsp": [pkg(B, "update", 65536, "2.0.0", "乙游戏")]}


class Red(Exception):
    pass


class Multi(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory(); self.j = Path(self.t.name); (self.j / "out").mkdir()
        self.calls = calls = []
        pre, env = SB.preflight_prebuilt, SB.prebuilt_env
        SB.preflight_prebuilt, SB.prebuilt_env = (lambda *a: None), (lambda *a: None)
        self.addCleanup(lambda: (setattr(SB, "preflight_prebuilt", pre), setattr(SB, "prebuilt_env", env), self.t.cleanup()))

        def nx_unpack(args, out, err=None):
            args = [str(x) for x in args]; calls.append(args)
            if "--inspect" in args:
                Path(out).write_text(json.dumps({"packages": INV[Path(args[-1]).name]}), encoding="utf-8"); return 0
            Path(args[1]).mkdir(parents=True); (Path(args[1]) / "f").write_text("x"); Path(out).write_text("ok\n"); return 0

        def py(script, *a, env=None, **k):
            p = subprocess.run([sys.executable, str(R / script), *map(str, a)], env={**os.environ, **(env or {})}, capture_output=True, text=True)
            return p.returncode, p.stdout
        D = types.SimpleNamespace(py=py, Red=Red, say=lambda *a: None, tail=lambda *a: "")
        st = PP.Stages.__new__(PP.Stages)
        st.D, st.nat, st.sub, st.chk = D, types.SimpleNamespace(nx_unpack=nx_unpack), (lambda *a: None), (lambda: None)
        self.st = st

    def req(self, d, *names):
        return {"job": str(self.j), "keys": "k", "srcs": [f"{d}/{n}" for n in names]}

    def test_sorts_files_and_names_the_odd_one(self):
        r = self.st.identify(self.req("/old", "b_upd.nsp", "a_dlc.nsp", "a.nsp", "a_upd.nsp"))
        self.assertEqual((r["gid"], r["name"], r["version"], r["unused"]), (A, "甲游戏", "1.1.0", ["b_upd.nsp"]))
        self.st.unpack(self.req("/new", "b_upd.nsp", "a_dlc.nsp", "a.nsp", "a_upd.nsp"))   # 续跑：路径按这一次的
        self.assertEqual(sorted(x for x in self.calls[-1] if x.endswith(".nsp")), ["/new/a.nsp", "/new/a_dlc.nsp", "/new/a_upd.nsp"])

    def test_single_file(self):
        r = self.st.identify(self.req("/d", "a.nsp"))
        self.assertEqual((r["gid"], r["version"], r["unused"]), (A, "1.0.0", []))

    def test_no_base(self):
        with self.assertRaises(Red) as e:
            self.st.identify(self.req("/d", "a_upd.nsp", "a_dlc.nsp"))
        m = str(e.exception)
        self.assertIn("没有游戏本体", m); self.assertIn("a_upd.nsp：甲游戏 的更新", m); self.assertNotIn("--title-id", m)

    def test_two_games(self):
        with self.assertRaises(Red) as e:
            self.st.identify(self.req("/d", "a.nsp", "b.nsp"))
        m = str(e.exception)
        self.assertIn("2 款", m); self.assertIn("b.nsp：乙游戏 的本体", m)


if __name__ == "__main__":
    unittest.main()
