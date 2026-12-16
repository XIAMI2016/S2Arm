# SPDX-License-Identifier: Apache-2.0
import os
from pathlib import Path
import subprocess
import sys
import json
import tempfile
import unittest


def negctl(case):
    """反证那段的输出包进负对照标记（tools/test_wired_lint.py：门禁红步摘要据此剔除按设计红出的行）"""
    print('【负对照开始】', flush=True)
    case.addCleanup(print, '【负对照结束】', flush=True)

ROOT = Path(__file__).resolve().parents[3]
XCRUN = ROOT / "tools/darling-metal/xcrun"


def _system_root() -> str:
    """客体里看宿主根目录的前缀，直接读脚本里的 SYSTEM_ROOT（同一份定义，不在用例里另写一遍）"""
    import importlib.machinery, importlib.util
    loader = importlib.machinery.SourceFileLoader("darling_xcrun", str(XCRUN))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
    loader.exec_module(module)
    return module.SYSTEM_ROOT


class DarlingShim(unittest.TestCase):
    def test_reports_sdk_version(self):
        result = subprocess.run([str(XCRUN), "-sdk", "iphoneos", "--show-sdk-version"], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0)
        self.assertRegex(result.stdout.strip(), r"^\d+\.\d+$")

    def test_maps_absolute_paths_through_system_root(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            (root / "bin").mkdir()
            (root / "bin/metal").write_text("", encoding="utf-8")
            launcher = root / "bin/darling-run"
            launcher.write_text("#!/usr/bin/env python3\nimport json,sys\nprint(json.dumps(sys.argv[1:]))\n", encoding="utf-8")
            launcher.chmod(0o755)
            (root / "libexec/darling").mkdir(parents=True)
            env = dict(os.environ, S2A_METAL_TOOLCHAIN=str(root), S2A_DARLING_INSTALL=str(root), S2A_DARLING_ROOT=str(root / "libexec/darling"), S2A_DARLING_HOME=str(root / "guest-home"))
            env.pop("S2A_DARLING_PROOT", None)
            result = subprocess.run([str(XCRUN), "-sdk", "iphoneos", "metal", "-c", str(root / "x.metal"), "-o", str(root / "x.air")],
                                    capture_output=True, text=True, env=env)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(_system_root() + str(root / "x.metal"), result.stdout)
            self.assertIn(_system_root() + str(root / "x.air"), result.stdout)
            self.assertIn(str(root / "bin/metal"), result.stdout)
            self.assertIn("--root", result.stdout)

    def test_resolves_symlinks_before_mapping(self):
        """客体里解不开指向宿主绝对路径的软链：源文件、产物、HOME 经软链给进来时，交给工具的是真路径"""
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            env = self._fake(root)
            (root / "real").mkdir()
            (root / "link").symlink_to(root / "real")
            (root / "real/x.metal").write_text("", encoding="utf-8")
            argv = self._metal_argv(root, env, "-c", str(root / "link/x.metal"), "-o", str(root / "link/x.air"))
            self.assertIn(_system_root() + str(root / "real/x.metal"), argv)
            self.assertEqual(argv[argv.index("-o") + 1], _system_root() + str(root / "real/x.air"))
            (root / "bin/darling-run").write_text("#!/usr/bin/env python3\nimport json,os\nprint(json.dumps([os.environ['HOME']]))\n", encoding="utf-8")
            argv = self._metal_argv(root, dict(env, S2A_DARLING_HOME=str(root / "link/home")), "-c", str(root / "real/x.metal"))
            self.assertEqual(argv, [_system_root() + str(root / "real/home")])

    def _fake(self, root: Path) -> dict:
        """假 Darling：darling-run 打印收到的参数，并把参数里客体路径指向的管线脚本内容原样打出（去掉 SYSTEM_ROOT 前缀读宿主文件）"""
        (root / "bin").mkdir()
        for tool in ("metal", "air-tt"):
            (root / "bin" / tool).write_text("", encoding="utf-8")
        (root / "bin/metal-tt").symlink_to("air-tt")
        launcher = root / "bin/darling-run"
        launcher.write_text("#!/usr/bin/env python3\nimport json,sys\nsr=%r\nprint(json.dumps(sys.argv[1:]))\n"
                            "for a in sys.argv[1:]:\n    if a.endswith('-json') and a.startswith(sr): print(open(a[len(sr):]).read())\n" % _system_root(),
                            encoding="utf-8")
        launcher.chmod(0o755)
        (root / "libexec/darling").mkdir(parents=True)
        env = dict(os.environ, S2A_METAL_TOOLCHAIN=str(root), S2A_DARLING_INSTALL=str(root), S2A_DARLING_ROOT=str(root / "libexec/darling"),
                   S2A_DARLING_HOME=str(root / "guest-home"))
        env.pop("S2A_DARLING_PROOT", None)
        return env

    def _metal_argv(self, root: Path, env: dict, *args: str) -> list[str]:
        """跑一次 metal（假 Darling 只把收到的参数打成 JSON），返回 map 之后的参数表"""
        result = subprocess.run([str(XCRUN), "-sdk", "macosx", "metal", *args], capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout.strip().splitlines()[-1])

    def test_metal_gets_a_minimal_sdk(self):
        """前端没有 SDK 就不把 SDK 版本写进 AIR（随包归档少 SDK Version 段、与 Mac 产物对不上）：垫片要给一份最小的"""
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            env = self._fake(root)
            argv = self._metal_argv(root, env, "-mmacosx-version-min=27.0", "-c", str(root / "x.metal"), "-o", str(root / "x.air"))
            self.assertIn("-isysroot", argv)
            sdk = argv[argv.index("-isysroot") + 1]
            self.assertTrue(sdk.startswith(_system_root()), sdk)
            self.assertTrue(sdk.endswith("/sdk/MacOSX.sdk"), sdk)
            settings = json.loads((Path(sdk[len(_system_root()):]) / "SDKSettings.json").read_text(encoding="utf-8"))
            self.assertEqual(settings, {"Version": "27.0", "MaximumDeploymentTarget": "27.0.99"})

    def test_metal_keeps_the_callers_isysroot(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            env = self._fake(root)
            own = root / "own"; (own / "MacOSX.sdk").mkdir(parents=True)
            argv = self._metal_argv(root, env, "-isysroot", str(own / "MacOSX.sdk"), "-mmacosx-version-min=26.0", "-c", str(root / "x.metal"))
            self.assertEqual(argv.count("-isysroot"), 1)
            self.assertEqual(argv[argv.index("-isysroot") + 1], _system_root() + str(own / "MacOSX.sdk"))
            self.assertFalse((root / "sdk").exists())

    def test_sdk_version_follows_the_deployment_target(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            env = self._fake(root)
            argv = self._metal_argv(root, env, "-mmacosx-version-min=26.0", "-c", str(root / "x.metal"))
            sdk = Path(argv[argv.index("-isysroot") + 1][len(_system_root()):])
            self.assertIn('"Version": "26.0"', (sdk / "SDKSettings.json").read_text(encoding="utf-8"))

    def test_find_hands_out_a_runnable_entry(self):
        """xcrun -f metal-tt 交出的是指回本垫片的入口（调用方按路径直接执行；工具链里是 Mach-O，Linux 上直接执行报 Exec format error）"""
        negctl(self)
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            env = self._fake(root)
            found = subprocess.run([str(XCRUN), "-sdk", "macosx", "-f", "metal-tt"], capture_output=True, text=True, env=env)
            self.assertEqual(found.returncode, 0, found.stderr)
            entry = Path(found.stdout.strip())
            self.assertEqual(entry, root / "guest-home/entry/metal-tt")
            self.assertEqual(entry.resolve(), XCRUN.resolve())
            # 入口直接执行 = 经 Darling 起工具链里的同名工具
            ran = subprocess.run([str(entry), "-version"], capture_output=True, text=True, env=env)
            self.assertEqual(ran.returncode, 0, ran.stderr)
            self.assertIn(str(root / "bin/metal-tt"), ran.stdout)
            # 负对照：工具链里没有的工具照旧报错，不交入口
            missing = subprocess.run([str(XCRUN), "-sdk", "macosx", "-f", "metallib"], capture_output=True, text=True, env=env)
            self.assertNotEqual(missing.returncode, 0)

    def test_maps_paths_inside_pipeline_scripts(self):
        """metal-tt 管线脚本里 libraries 的 path 是宿主路径：客体里看到的副本要带 SYSTEM_ROOT；别的字段不动；用完副本删掉"""
        import json
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            env = self._fake(root)
            script = root / "p.mtl4-json"
            lib = root / "m.metallib"
            script.write_text(json.dumps({"libraries": [{"label": "LV", "path": str(lib)}], "name": str(lib)}), encoding="utf-8")
            ran = subprocess.run([str(XCRUN), "metal-tt", "-arch", "applegpu_g15d", str(script), "-o", str(root / "p.bin")],
                                 capture_output=True, text=True, env=env)
            self.assertEqual(ran.returncode, 0, ran.stderr)
            seen = json.loads(ran.stdout.splitlines()[1])
            self.assertEqual(seen["libraries"][0]["path"], _system_root() + str(lib))
            self.assertEqual(seen["name"], str(lib))
            self.assertEqual(json.loads(script.read_text(encoding="utf-8"))["libraries"][0]["path"], str(lib))   # 原件不动
            self.assertEqual(sorted(p.name for p in root.glob("*-json")), ["p.mtl4-json"])   # 副本已删


if __name__ == "__main__":
    unittest.main()
