# SPDX-License-Identifier: Apache-2.0
"""Linux 作业层：作业环境只用随包运行时（launchers/linux/bundle_runtime_linux.py：Runtime/{python/bin, zstd, s2arm_env.sh}）、
预编件在引擎 Binaries/Prepare，读取器取预编 nx_unpack。期望按随包布局手写，不跑被测实现推；每条带负对照。"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import types
import unittest
from unittest.mock import patch

JOBS = Path(__file__).resolve().parents[1]
ROOT = JOBS.parents[1]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(JOBS))
import core
import toolchain
import jobcase
from launchers.linux import bundle_runtime_linux

ENV_SCRIPT = ROOT / "launchers/linux/s2arm_env.sh"


class SysView:
    """只给被测模块看的 sys：platform 换成给定值，其余转给真 sys（不改全进程的 sys.platform）"""
    def __init__(self, platform):
        self.platform = platform

    def __getattr__(self, key):
        return getattr(sys, key)


def negctl(case):
    """反证那段的输出包进负对照标记（tools/test_wired_lint.py：门禁红步摘要据此剔除按设计红出的行）"""
    print('【负对照开始】', flush=True)
    case.addCleanup(print, '【负对照结束】', flush=True)


def script_runtime_dirs(text):
    """s2arm_env.sh 的 PATH 行里随包运行时下的目录（$S2A_RUNTIME/<目录>），按出现顺序"""
    line = next(l for l in text.splitlines() if l.startswith('export PATH='))
    return [p[len("$S2A_RUNTIME/"):] for p in line[len('export PATH="'):-1].split(":") if p.startswith("$S2A_RUNTIME/")]


class RuntimeEnv(unittest.TestCase):
    def test_values(self):
        env = core.linux_runtime_env("/opt/S2Arm/Runtime", "/opt/S2Arm/Engine")
        self.assertEqual(env, dict(PATH="/opt/S2Arm/Runtime/python/bin:/opt/S2Arm/Runtime/tools:/opt/S2Arm/Runtime/zstd:/usr/bin:/bin:/usr/sbin:/sbin",
                                   S2A_BASH="/bin/bash", PYTHONUTF8="1", LC_ALL="C.UTF-8",
                                   S2A_PREBUILT_TOOLS="/opt/S2Arm/Engine/Binaries/Prepare"))

    def test_bundled_spirv_cross_first(self):
        # 出 iPhone 包的引擎带预编 spirv-cross 命令行（launchers/linux/bundle_prepare_linux.py）：同 s2arm_env.sh，放 PATH 最前
        with tempfile.TemporaryDirectory() as t:
            eng = Path(t, "Engine"); (eng / "Binaries/Prepare/spvc/cli/bin").mkdir(parents=True)
            env = core.linux_runtime_env(Path(t, "Runtime"), eng)
            self.assertEqual(env["PATH"].split(os.pathsep)[:2], [str(eng / "Binaries/Prepare/spvc/cli/bin"), str(Path(t, "Runtime/python/bin"))])
            negctl(self)
            # 负对照：引擎没带→ PATH 照旧以随包 python 开头
            self.assertEqual(core.linux_runtime_env(Path(t, "Runtime"), Path(t, "无"))["PATH"].split(os.pathsep)[0], str(Path(t, "Runtime/python/bin")))

    def test_same_path_as_env_script(self):
        # 作业环境（core.linux_runtime_env）与随包 s2arm_env.sh（启动器起作业先 source）同一份随包目录：两处各写一遍，这里核一致
        self.assertEqual(script_runtime_dirs(ENV_SCRIPT.read_text(encoding="utf-8")), ["python/bin", "tools", "zstd"])
        self.assertEqual(core.LINUX_RUNTIME_PATH, ["python/bin", "tools", "zstd"])
        negctl(self)
        # 负对照：脚本少放一个目录 → 比对红
        bad = 'export PATH="$S2A_RUNTIME/python/bin:$S2A_RUNTIME/zstd:$PATH"\n'
        self.assertNotEqual(script_runtime_dirs(bad), core.LINUX_RUNTIME_PATH)

    @unittest.skipIf(os.name == "nt", "要 /bin/sh")
    def test_env_script_really_runs(self):
        """照启动器的起法（EnvironmentProbe.Arguments 的 /bin/sh 那支）source 一次：路径都从 Runtime 推，PATH 最前是随包 python / zstd。期望手写"""
        with tempfile.TemporaryDirectory() as t:
            app = Path(t, "S2 Arm 应用").resolve(); (app / "Runtime").mkdir(parents=True)
            (app / "Runtime/s2arm_env.sh").write_text(ENV_SCRIPT.read_text(encoding="utf-8"), encoding="utf-8")
            p = subprocess.run(["/bin/sh", "-c", '. "$S2A_UI_RUNTIME/s2arm_env.sh" && printf "%s\\n" "$S2A_ENGINE" "$S2A_FONTS" "$S2A_BASH" "$PYTHONNOUSERSITE" "${PYTHONHOME:-无}" "$PATH"'],
                               capture_output=True, text=True, env={"PATH": "/usr/bin:/bin", "PYTHONHOME": "/elsewhere", "S2A_UI_RUNTIME": str(app / "Runtime")})
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stdout.splitlines(), [str(app / "Engine"), str(app / "Fonts"), "/bin/bash", "1", "无",
                                                 f"{app}/Runtime/python/bin:{app}/Runtime/tools:{app}/Runtime/zstd:{app}/Engine/tools/darling-metal:/usr/bin:/bin"])


class BundledPython(unittest.TestCase):
    def bundle(self, version):
        run = subprocess.run
        version_info = tuple(map(int, version.split(".")))

        def run_probe(args, **kwargs):
            _, isolated, command, script, prefix, *pins = args
            fixture = f"import sys; sys.version_info = {version_info!r}; sys.version = {version!r}; sys.prefix = {prefix!r}; "
            return run([sys.executable, isolated, command, fixture + script, prefix, *pins], **kwargs)

        with tempfile.TemporaryDirectory() as t:
            root = Path(t, "install")
            (root / "bin").mkdir(parents=True)
            (root / "bin/python3").touch()
            rt = Path(t, "Runtime")
            rt.mkdir()
            versions = {}
            with patch.object(bundle_runtime_linux, "pins", return_value=[]), patch.object(subprocess, "run", side_effect=run_probe):
                bundle_runtime_linux.python(rt, root, versions)
            return versions["python"]

    def test_rejects_python_3_11_9(self):
        with self.assertRaisesRegex(SystemExit, r"Python 3\.11\.9（要 ≥ 3\.12）"):
            self.bundle("3.11.9")

    def test_accepts_python_3_12_and_later(self):
        for version in ("3.12.0", "3.13.1"):
            with self.subTest(version=version):
                self.assertEqual(self.bundle(version), version)


class ContextEnv(unittest.TestCase):
    """Context.env()：Linux 上 resources/Runtime 有 s2arm_env.sh → 随包运行时环境（预编件在引擎里）；没有 → 照旧源码树环境（不设预编件）"""
    def env(self, root, platform, with_script=True):
        res = root / "app"; (res / "Runtime").mkdir(parents=True, exist_ok=True)
        if with_script:
            (res / "Runtime/s2arm_env.sh").write_text("", encoding="utf-8")
        c = jobcase.fake_context(root, r={"resources": str(res)}, default_developer=None)
        with patch.object(core, "sys", SysView(platform)):
            return core.Context.env(c), res

    def test_linux_bundle(self):
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            env, res = self.env(root, "linux")
            self.assertEqual(env["S2A_PREBUILT_TOOLS"], str(root / "engine/Binaries/Prepare"))
            self.assertEqual(env["PATH"].split(os.pathsep)[:3], [str(res / "Runtime/python/bin"), str(res / "Runtime/tools"), str(res / "Runtime/zstd")])
            self.assertEqual(env["S2A_BASH"], "/bin/bash")
            negctl(self)
            # 负对照：没有 s2arm_env.sh（源码树）/ 不是 Linux（Mac 上同样布局）→ 不走随包分支、不设预编件
            for platform, script in (("linux", False), ("darwin", True)):
                with self.subTest(platform=platform, script=script):
                    other, _ = self.env(Path(t, platform + str(script)), platform, script)
                    self.assertNotIn("S2A_PREBUILT_TOOLS", other)


class Reader(unittest.TestCase):
    """Linux 发版同 Windows 只带预编 nx_unpack（launchers/linux/bundle_prepare_linux.py）：在就用；不在（源码树）照 Mac 往下走内置件 / 现编，不报 Windows 杀毒那句"""
    def setUp(self):
        self.t = Path(tempfile.mkdtemp()); self.addCleanup(lambda: __import__("shutil").rmtree(self.t, ignore_errors=True))
        self.diags = []
        self.c = types.SimpleNamespace(engine=self.t, diagnostic=lambda message, **kw: self.diags.append(dict(kw, message=message)))
        self.d = self.t / "Binaries/Prepare/nx_unpack"; self.d.mkdir(parents=True)
        fake = types.SimpleNamespace(nx_unpack_id=lambda: "abc123abc123")
        mods = patch.dict(sys.modules, {"pack.orch.oneclick_win": fake, "pack.orch": types.SimpleNamespace(oneclick_win=fake)})
        mods.start(); self.addCleanup(mods.stop)

    def test_prebuilt_used(self):
        (self.d / "nx_unpack").write_bytes(b"x"); (self.d / ".src_digest").write_text("abc123abc123\n")
        with patch.object(toolchain, "sys", SysView("linux")):
            self.assertEqual(toolchain.reader(self.c), self.d / "nx_unpack")
        self.assertEqual(self.diags, [])
        negctl(self)
        # 负对照：改前（只认 Windows）在 Linux 上不认预编件，落到 Mac 的内置件取法
        with patch.object(toolchain, "sys", SysView("darwin")), patch("embedded.artifact", return_value=Path("/mac/Reader")):
            self.assertEqual(toolchain.reader(self.c), Path("/mac/Reader/nx_unpack"))

    def test_missing_falls_through_not_windows_failure(self):
        with patch.object(toolchain, "sys", SysView("linux")), patch("embedded.artifact", return_value=Path("/bundled/Reader")):
            self.assertEqual(toolchain.reader(self.c), Path("/bundled/Reader/nx_unpack"))


class DarlingCarry(unittest.TestCase):
    """core.carry_darling：Context.env() 清掉 S2A_* 后，导出编排起的子作业、iPhone 出包起的 oneclick_win 都要把随包 Darling 的整组配置带回（给 xcrun）。
    期望按 tools/darling-metal/xcrun 与 oneclick_win._linux_metal_ready 读的变量手写，环境取自真跑一遍随包 s2arm_env.sh"""
    NEED = ("S2A_DARLING_INSTALL", "S2A_DARLING_ROOT", "S2A_DARLING_PROOT", "S2A_DARLING_GUEST", "S2A_DARLING_BIND",
            "S2A_METAL_TOOLCHAIN", "S2A_METAL_SHIM", "S2A_METAL_BACKEND")

    def test_bundled_darling_env_carried(self):
        with tempfile.TemporaryDirectory() as t:
            r = Path(t)
            (r / "Runtime").mkdir(); (r / "Engine").mkdir(); (r / "darling/bin").mkdir(parents=True)
            for exe in ("darling/bin/darling-run", "darling/proot"):
                (r / exe).write_text("#!/bin/sh\n"); (r / exe).chmod(0o755)
            script = ENV_SCRIPT
            clean = {"PATH": "/usr/bin:/bin", "HOME": t, "S2A_UI_RUNTIME": str(r / "Runtime"), "S2A_UI_ENGINE": str(r / "Engine")}
            out = subprocess.run(["/bin/sh", "-c", f'. "{script}" && env -0'], env=clean, capture_output=True, check=True).stdout
            job = dict(kv.split("=", 1) for kv in out.decode().split("\0") if "=" in kv)
            env = core.carry_darling({"PATH": "/x"}, job)
            self.assertEqual(env["S2A_DARLING_INSTALL"], str(r / "darling"))
            self.assertEqual(env["S2A_DARLING_GUEST"], "/opt/s2arm-darling")
            self.assertEqual([k for k in self.NEED if k not in env], [])
            self.assertEqual(env["PATH"], "/x")
            self.assertFalse([k for k in env if k.startswith("S2A_") and not k.startswith(("S2A_DARLING_", "S2A_METAL_"))])
            negctl(self)
            # 负对照：改前的名单带不回安装前缀与挂载点，_linux_metal_ready 落到 ~/.local/share/S2Arm/darling、判没装
            old = ("S2A_METAL_BACKEND", "S2A_METAL_TOOLCHAIN", "S2A_METAL_SHIM",
                   "S2A_DARLING_SERVER", "S2A_DARLING_ROOT", "S2A_DARLING_PROOT", "S2A_DARLING_BIND")
            self.assertEqual([k for k in self.NEED if k not in old], ["S2A_DARLING_INSTALL", "S2A_DARLING_GUEST"])


if __name__ == "__main__":
    unittest.main()
