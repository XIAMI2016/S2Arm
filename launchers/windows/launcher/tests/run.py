#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Offline host gate. Dependencies must already exist in the caller's NuGet cache."""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from xml.etree import ElementTree
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', '..', 'tools'))
import dotnet_timeout  # noqa: E402  # dotnet build-class time limits start once the same-tree C# lock is held

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent


def run(args, env, *, ok=True, cwd=ROOT):
    result = subprocess.run(args, cwd=cwd, text=True, encoding="utf-8",
                            errors="replace", stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            **dotnet_timeout.kw(args, 180, env))
    print(result.stdout, end="", flush=True)
    if ok and result.returncode:
        raise RuntimeError(f"host command exited {result.returncode}")
    return result


def copy_protocol_fixture(target):
    repo = ROOT.parents[2]
    launcher = target / ROOT.relative_to(repo)
    for folder in ("Protocol", "Protocol.Tests"):
        shutil.copytree(ROOT / folder, launcher / folder,
                        ignore=shutil.ignore_patterns("bin", "obj"))
    project = launcher / "Protocol.Tests/Protocol.Tests.csproj"
    for item in ElementTree.parse(project).iterfind(".//None[@Include]"):
        source = (ROOT / "Protocol.Tests" / item.attrib["Include"]).resolve()
        relative = source.relative_to(repo)
        dest = target / relative
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, dest)
    shared = Path("launchers/shared/experience.v1.json")
    (target / shared).parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(repo / shared, target / shared)
    for name in ("Directory.Build.props", "Directory.Build.rsp"):
        shutil.copy2(repo / name, target / name)
    return project


def run_negative_controls(dotnet, cache, env, controls):
    with tempfile.TemporaryDirectory(prefix="s2arm-ui-negative-") as temporary:
        target = Path(temporary).resolve()
        project = copy_protocol_fixture(target)
        restore = [dotnet, "restore", str(project), "--source", str(cache), "-p:NuGetAudit=false"]
        build = [dotnet, "build", str(project), "--no-restore", "--disable-build-servers",
                 "-p:UseSharedCompilation=false"]
        execute = [dotnet, "run", "--project", str(project), "--no-build"]
        if run(restore, env, ok=False, cwd=target).returncode:
            raise RuntimeError("negative-control baseline restore failed")
        if run(build, env, ok=False, cwd=target).returncode:
            raise RuntimeError("negative-control baseline build failed")
        if run(execute, env, ok=False, cwd=target).returncode:
            raise RuntimeError("negative-control baseline assertions failed")
        print("negative-control baseline: PASS", flush=True)
        for name, relative, before, after, expected, windows_only in controls:
            if windows_only and os.name != "nt":
                print(f"negative {name}: NOT RUN (requires Windows)")
                continue
            source = project.parent.parent / relative
            original = source.read_text(encoding="utf-8")
            if original.count(before) != 1:
                raise RuntimeError(f"negative {name}: target not found exactly once in {relative}")
            try:
                source.write_text(original.replace(before, after), encoding="utf-8")
                if run(build, env, ok=False, cwd=target).returncode:
                    raise RuntimeError(f"negative {name}: mutant build failed; expected assertion: {expected}")
                negative = run(execute, env, ok=False, cwd=target)
                if negative.returncode == 0:
                    raise RuntimeError(f"negative {name}: mutant passed; expected assertion: {expected}")
                if expected not in negative.stdout:
                    raise RuntimeError(f"negative {name}: mutant failed at an unexpected point; expected assertion: {expected}")
                print(f"negative {name}: RED ({expected})", flush=True)
            finally:
                source.write_text(original, encoding="utf-8")


NEGATIVE_CONTROLS = (
    ("HasAction always visible", "Protocol/EnvironmentReport.cs",
     "public bool HasAction => !string.IsNullOrWhiteSpace(Action);", "public bool HasAction => true;",
     "ok has no action", False),
    ("official URL discarded", "Protocol/EnvironmentReport.cs",
     "OfficialUrl(item),", "null,",
     "backend official URL retained separately", False),
    ("configured shell discarded", "Protocol/EnvironmentProbe.cs",
     '["shell"] = Path.GetFullPath(paths.Shell)', '["shell"] = ""',
     "AssertionError: configured shell reaches backend", True),
    ("tools outside Engine", "Protocol/EnvironmentProbe.cs",
     'Path.Combine(paths.Engine, "Binaries", "Prepare")',
     'Path.Combine(AppContext.BaseDirectory, "Binaries", "Prepare")',
     "selected Engine snapshot owns prepared tools", True),
    ("launcher items treated as nested text", "Protocol/SharedText.cs",
     "ReadLauncher(launcher);", 'Flatten(launcher, "");',
     "shared Chinese text", False),
    ("job exit ignored", "Protocol/PackJobClient.cs",
     "if (exitCode != (Result.State", "if (exitCode == int.MinValue && exitCode != (Result.State",
     "successful result cannot hide failed process exit", False),
    ("selected library paths discarded", "Protocol/LibraryJobClient.cs",
     'payload["paths"] = selectedPaths;', 'payload["paths"] = Array.Empty<string>();',
     "AssertionError: original paths reach job request", True),
    ("library ID restricted to UUID", "Protocol/LibraryJobResult.cs",
     "return new(Path.GetFullPath(folder), id);",
     'if (!Guid.TryParse(id, out _)) throw new LibraryProtocolException("UUID-only id"); '
     "return new(Path.GetFullPath(folder), id);",
     "backend library id is opaque", False),
)


def main():
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser()
    parser.add_argument("--negative-controls", action="store_true")
    args = parser.parse_args()
    dotnet = os.environ.get("S2A_DOTNET") or shutil.which("dotnet")
    if not dotnet:
        print("missing .NET 10 SDK; prepare dependencies before the offline gate", file=sys.stderr)
        return 75
    env = dict(os.environ, DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1")
    if os.name == "nt":
        env["S2A_TEST_PYTHON"] = sys.executable
        env["S2A_TEST_ENGINE"] = str(ROOT.parents[2])
    cache = Path(env.get("NUGET_PACKAGES", str(Path.home() / ".nuget/packages")))
    cache.mkdir(parents=True, exist_ok=True)
    projects = [HERE / "../Protocol.Tests/Protocol.Tests.csproj", HERE / "../App/S2Arm.csproj"]
    try:
        for project in projects:
            # A local-only source plus disabled network audit makes gate restoration offline.
            restore = run([dotnet, "restore", str(project), "--source", str(cache),
                           "-p:NuGetAudit=false", "--disable-parallel"], env, ok=False)
            if restore.returncode:
                print("OFFLINE DEPENDENCIES NOT READY: run a normal restore before the gate", file=sys.stderr)
                return 75
            run([dotnet, "build", str(project), "--no-restore", "--disable-build-servers",
                 "-p:UseSharedCompilation=false", "--configuration", "Release", "--verbosity", "minimal"], env)
        run([dotnet, "run", "--project", str(projects[0]), "--no-build", "--configuration", "Release"], env)
        # 引导页点设置键（玩家反馈闪退：没连库时读证书 → 渲染 → 再读的无限递归、栈溢出）：无头窗口按真实点击路径点一次，
        #   栈溢出抓不住、进程直接退出，所以核退出码 0 + 末行「✓」（UI.Snapshots/SettingsProbe.cs）
        probe = HERE / "../UI.Snapshots/UI.Snapshots.csproj"
        if run([dotnet, "restore", str(probe), "--source", str(cache), "-p:NuGetAudit=false", "--disable-parallel"], env, ok=False).returncode:
            print("OFFLINE DEPENDENCIES NOT READY: run a normal restore before the gate", file=sys.stderr)
            return 75
        run([dotnet, "build", str(probe), "--no-restore", "--disable-build-servers",
             "-p:UseSharedCompilation=false", "--configuration", "Release", "--verbosity", "minimal"], env)
        with tempfile.TemporaryDirectory(prefix="s2arm-settings-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--settings-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 引导状态下点设置键" not in out.stdout:
                raise RuntimeError("settings probe did not report success")
        # 顶栏「故障报修」（11-13）：各页 / 各引导状态下顶栏最右都有这个键（UI.Snapshots/ReportProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-report-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--report-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 各页顶栏故障报修键" not in out.stdout:
                raise RuntimeError("report probe did not report success")
        # 出包页打开哪一款（玩家反馈：A 在出包时点 B 的出包进的是 A 的页面；UI.Snapshots/BuildRouteProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-build-route-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--build-route-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 出包页打开哪一款" not in out.stdout:
                raise RuntimeError("build route probe did not report success")
        # 控制口 /dismiss（s2armctl dismiss）关得掉新功能大窗 / 更新弹窗（UI.Snapshots/DismissProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-dismiss-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--dismiss-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 控制口 dismiss 关弹窗" not in out.stdout:
                raise RuntimeError("dismiss probe did not report success")
        # 装机前清单按钮落点（11-19 落点契约，同 Mac：action 唯一来源、POST /install-action、state.presented；UI.Snapshots/InstallActionProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-install-action-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--install-action-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 装机前清单按钮落点" not in out.stdout:
                raise RuntimeError("install action probe did not report success")
        # 装机卡片「详细过程」点开后不被进度事件刷新收起（D-237B；UI.Snapshots/DetailsProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-details-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--details-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 装机卡片详细过程点开后不被进度刷新收起" not in out.stdout:
                raise RuntimeError("details probe did not report success")
        # 首位 S2Arm 总控台窄窗 / 英文不被裁、页顶不写长编号（0.6.2 前端走查；UI.Snapshots/ConsoleProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-console-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--console-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 总控台窄窗 / 英文不裁、页顶不写长编号、出法没读回不先画错" not in out.stdout:
                raise RuntimeError("console probe did not report success")
        # 游戏库「更新 / 导出」两件事（0.6.4 改版：大卡三态、导出确认页设备行与默认不勾、开始后起的单、逐台结果；UI.Snapshots/UpdateExportProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-update-export-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--update-export-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 更新 / 导出两件事" not in out.stdout:
                raise RuntimeError("update/export probe did not report success")
        # D-97FT：坏封面只让那一格用占位图；设置框没画出来时环境检查路径不变空（UI.Snapshots/CoverProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-cover-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--cover-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 坏封面与没画出的设置框" not in out.stdout:
                raise RuntimeError("cover probe did not report success")
        # #2191：出包客户端抛 catch 列表之外的异常，收尾照样先撤作业登记、按钮不永远灰（UI.Snapshots/EndJobProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-endjob-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--endjob-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 出包异常收尾撤登记" not in out.stdout:
                raise RuntimeError("endjob probe did not report success")
        # #3081：控制口 /build 作业没起来回 409（原先先回 ok）、自动更新连败退避 2→30 分钟（UI.Snapshots/ControlBuildProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-control-build-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--control-build-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 控制口出包回执与自动更新退避" not in out.stdout:
                raise RuntimeError("control build probe did not report success")
        # #2191：出包时只挡正在出的那一款，别的款的金手指 / 删除 / 移动照常（UI.Snapshots/PackMutexProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-pack-mutex-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--pack-mutex-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 出包只挡正在出的那款" not in out.stdout:
                raise RuntimeError("pack mutex probe did not report success")
        # 推游戏遇到手机上旧 App（#1842）：phone_app_outdated 走通用确认「仍然继续」、不兼容的不是确认码（UI.Snapshots/ConfirmProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-confirm-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--confirm-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 推游戏遇到旧 App 的确认页" not in out.stdout:
                raise RuntimeError("confirm probe did not report success")
        # 欢迎页缺 Metal 不堵门：第 1 步打勾、Metal 只提示，放密钥 / 下一步照出（UI.Snapshots/WelcomeMetalProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-welcome-metal-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--welcome-metal-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 欢迎页缺 Metal 不堵门" not in out.stdout:
                raise RuntimeError("welcome metal probe did not report success")
        # 出苹果包缺 Metal：开工前提示安装（没有放行按钮）、去安装回欢迎页、装好接着出（12-15 #3235，UI.Snapshots/MetalInstallProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-metal-install-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--metal-install-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 缺 Metal 提示安装、装好接着出" not in out.stdout:
                raise RuntimeError("metal install probe did not report success")
        # 安卓入口：游戏库「导出…」/ 欢迎页「下一步」进出包页、批量出包安卓一栏与结果行（UI.Snapshots/AndroidEntryProbe.cs）
        with tempfile.TemporaryDirectory(prefix="s2arm-android-entry-probe-") as temporary:
            out = run([dotnet, "run", "--project", str(probe), "--no-build", "--configuration", "Release", "--",
                       "--android-entry-probe", str(Path(temporary) / "out"), "--data-root=" + str(Path(temporary) / "data")], env)
            if "✓ 安卓入口" not in out.stdout:
                raise RuntimeError("android entry probe did not report success")
        if args.negative_controls:
            run_negative_controls(dotnet, cache, env, NEGATIVE_CONTROLS)

        print("launcher host gate: PASS; actual Windows UI/publish and device acceptance are separate")
        return 0
    except (RuntimeError, OSError, subprocess.TimeoutExpired) as error:
        print(str(error), file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
