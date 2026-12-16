#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Linux 启动器发版组装（同 launchers/windows/bundle_win.py）：一份目录 / 一个 AppImage，iPhone 包和安卓包都能出，玩家机不装开发工具。
在 x86_64 Linux 出包机上（二进制件先由 build_portable.sh 在低 glibc 容器里编好，运行时由 bundle_runtime_linux.py 出）：
  S2A_ANDROID_ENGINE_DIR=<安卓预编引擎目录> python3 launchers/linux/bundle_linux.py <目标> \\
      --portable <build_portable.sh 的输出目录> --runtime <Runtime 目录> --shell <iOS 预编壳目录> --darling <Darling standalone 安装前缀> \\
      --tzdata <时区目录> --fonts <字体目录> [--appimage <输出.AppImage> --appimage-runtime <静态 type2 runtime>]
S2A_ANDROID_ENGINE_DIR（android/tools/engine_template.py 出的目录，同 Windows 发版）必给：不给引擎快照就不收 android/，
勾安卓出包会停在「取不到安卓改写 ABI」（0.8.3 的 AppImage 就是这样）。
产物（<目标> 不许已存在）：
  S2Arm + Avalonia 原生库  启动器：与 Windows 同一个工程 launchers/windows/launcher/App/S2Arm.csproj，不另存一份 Linux 工程
  Engine/                 引擎快照（同 Windows：bundle_engine.snapshot_files 挑仓库文件）+ Binaries/Prepare（预编件 + Tzdata + rcodesign）
                          + Binaries/Android/engine（安卓通用 App 编译器身份）+ engine.json
  Runtime/                随包运行时（bundle_runtime_linux.py：Python、zstd、s2arm_env.sh、许可）+ ca/（证书兜底）+ tools/（ipsw、7z：设置里一键装 Metal 工具链用）
  Shell/                  iOS 预编壳（与 Mac / Windows 同一份）
  Fonts/                  开源共享字体 7 份 .bfttf
  darling/                Darling standalone（跑 Apple 的 Metal 命令行；Apple 工具链本身不随包）
  ThirdParty/             Impactor/plumesign-linux-x86_64、usbmuxd/
  CommunityPatches/       社区补丁与金手指本地库快照（同 Windows）
  AppRun                  入口：起 S2Arm；第一个参数是 s2armctl 时改跑命令行客户端（AppImage 里没法直接点里面的文件）
  s2armctl、s2armctl.py、skill/   给玩家的 AI 用的命令行客户端与手册（同 Windows）
启动器作业请求：resources=<目标>、engineDir=<目标>/Engine（同 Windows）。时区、字体、壳作为输入给进来，这里核对后收入。
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "launchers/windows"))
sys.path.insert(0, str(ROOT / "launchers/macos"))
import bundle_engine   # noqa: E402  文件挑选 / 源码指纹 / engine.json 写法只此一份
import bundle_win   # noqa: E402  引擎快照（单提交 Git 库算 git 值）、壳号核对与 Windows 同一个函数
sys.path.insert(0, str(ROOT / "launchers/linux"))
import check_bundle   # noqa: E402
sys.path.insert(0, str(ROOT / "pack/jobs"))
import devcert   # noqa: E402
import impactor   # noqa: E402

# 界面进程不 source s2arm_env.sh：那里的 LC_ALL=C.UTF-8 会让中文系统首启变英文界面，随包 python 的 PATH 也会漏给界面拉起的外部程序；
#   作业照旧各自 source（EnvironmentProbe），界面只要知道 Runtime 在哪、能找到一键下载用的 ipsw / 7z
APPRUN = """#!/bin/sh
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ "${1:-}" = s2armctl ]; then shift; exec "$HERE/s2armctl" "$@"; fi
export S2A_APPIMAGE_DIR="$HERE"
export S2A_UI_RUNTIME="$HERE/Runtime"
export PATH="$HERE/Runtime/tools:$PATH"
exec "$HERE/S2Arm" "$@"
"""
S2ARMCTL = '#!/bin/sh\nHERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)\nexec "$HERE/Runtime/python/bin/python3" -X utf8 -B -I "$HERE/s2armctl.py" "$@"\n'


def say(m): print(m, flush=True)


def executable(source, target):
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, target)
    target.chmod(0o755)


def launcher_icon(target: Path) -> None:
    """桌面 / 任务栏图标：AppImage 规范认根目录 .DirIcon，桌面菜单认 hicolor 里的 s2arm.png；.desktop 的 Icon=s2arm 与
    StartupWMClass=S2Arm 对上窗口的 WM_CLASS（Avalonia 用程序集名）。原先只有根目录一张 S2Arm.png，AppImageLauncher 报
    「No icons found at usr/share/icons」、装进菜单后是通用图标（12-07 玩家反馈）。"""
    source = ROOT / "launchers/macos/Branding/AppIcon-macOS-1024.png"   # 透明圆角版：Linux 桌面不给图标套形状
    if not source.is_file():
        return
    data = source.read_bytes()
    (target / "S2Arm.png").write_bytes(data)
    (target / ".DirIcon").write_bytes(data)
    # 多种尺寸：AppImageLauncher 只导出它找得到的那一档，菜单 / Dock 取 16–256，只放 1024 有些桌面会当没有图标
    for size in (16, 32, 48, 64, 128, 256, 512, 1024):
        icons = target / f"usr/share/icons/hicolor/{size}x{size}/apps"
        icons.mkdir(parents=True, exist_ok=True)
        out = icons / "s2arm.png"
        if size == 1024:
            out.write_bytes(data)
            continue
        made = False
        for tool, args in (
            ("convert", [str(source), "-resize", f"{size}x{size}", str(out)]),
            ("magick", [str(source), "-resize", f"{size}x{size}", str(out)]),
            ("ffmpeg", ["-v", "error", "-y", "-i", str(source), "-vf", f"scale={size}:{size}", "-frames:v", "1", str(out)]),
        ):
            if shutil.which(tool) and subprocess.run([tool, *args], capture_output=True).returncode == 0 and out.is_file():
                made = True
                break
        if not made:   # 构建机没有缩放工具：放 1024 那份，桌面自己缩
            out.write_bytes(data)
    (target / "S2Arm.desktop").write_text(
        "[Desktop Entry]\nType=Application\nName=S2Arm\nComment=S2Arm (Linux x86_64)\nExec=S2Arm\nIcon=s2arm\nTerminal=false\n"
        "Categories=Utility;\nStartupWMClass=S2Arm\n", encoding="utf-8")


def version():
    """启动器 /help、覆盖更新都读 <安装目录>/version.txt：与 build_portable.sh 编进启动器的、workflow 给 AppImage 起名的同一个口径——
    全部 v* tag 里版本最大的（发版 tag 不一定在 main 的祖先链上，git describe 会取到旧版）"""
    tags = subprocess.check_output(["git", "-C", str(ROOT), "tag", "--list", "v*", "--sort=-v:refname"], text=True).split()
    tag = tags[0] if tags else ""
    match = re.fullmatch(r"v?(\d+\.\d+\.\d+(?:-[0-9A-Za-z]+(?:\.[0-9A-Za-z]+)*)?)", tag)
    if not match:
        raise SystemExit(f"【红】最近的 tag {tag} 不是 vX.Y.Z（或测试版 vX.Y.Z-test.N），发版前要先打 tag")
    return match[1]


def check_inputs(portable, runtime, shell, tzdata, fonts, darling):
    """先核齐再动手：缺一样就有一种包出不来，不出半成品"""
    for path, what in ((portable / "launcher/S2Arm", "启动器"), (portable / "Prepare/Binaries/Prepare/prepare.json", "预编件"),
                       (portable / "Prepare/Binaries/Prepare/dsh_vklib/dsh_vklib", "安卓直连库工具"), (portable / "Prepare/Binaries/Prepare/dsh_batch/dsh_batch", "Metal 出库工具"),
                       (portable / "impactor" / impactor.PLUMESIGN_LINUX, "plumesign"), (portable / "usbmuxd/bin/usbmuxd", "usbmuxd"),
                       (portable / "ca/cacert.pem", "证书包"), (portable / "tools/ipsw", "ipsw"), (portable / "tools/7z", "7z"),
                       (runtime / "s2arm_env.sh", "随包运行时"), (shell / "manifest.json", "iOS 预编壳"), (darling / "bin/darling-run", "Darling")):
        if not path.is_file():
            raise SystemExit(f"【红】缺{what}：{path}")
    if not (tzdata / "output").is_dir() or not any((tzdata / "output").iterdir()):
        raise SystemExit(f"【红】时区目录 {tzdata} 要有非空 output/（services/systemdata/make_tzdata.sh --bundle-to 出）")
    n = len(list(fonts.glob("*.bfttf")))
    if n != 7:
        raise SystemExit(f"【红】字体目录 {fonts} 要有 7 份 .bfttf（现 {n} 份；pack/fonts/make_open_fonts.py 出）")
    if not os.environ.get(bundle_engine.ANDROID_ENGINE_ENV):
        raise SystemExit(f"【红】没给 {bundle_engine.ANDROID_ENGINE_ENV}：引擎快照不收 android/，勾安卓一款也出不了（android/tools/engine_template.py 出的目录）")


def copy_darling(source, target):
    darling = target / "darling"
    darling.mkdir()
    source_root = source / "root"
    if not source_root.is_dir():
        source_root = source / "libexec/darling"
    for item in source.iterdir():
        if item in (source / "root", source / "libexec"):
            continue
        destination = darling / item.name
        shutil.copytree(item, destination, symlinks=True) if item.is_dir() else shutil.copy2(item, destination)
    if source_root.is_dir():
        # Darling 自己的布局：<安装前缀>/libexec/darling 是基础系统。
        destination = darling / "libexec/darling"
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(source_root, destination, symlinks=True)
    else:
        raise SystemExit(f"【红】{source} has no root/ or libexec/darling")
    if not (darling / "bin/darling-run").is_file():
        raise SystemExit(f"【红】{source} has no bin/darling-run (Darling standalone launcher)")
    if not (darling / "proot").is_file():
        raise SystemExit(f"【红】{source} 没有 proot：AppImage 每次挂载点不同，缺它 Darling 前缀失效、出不了离线着色器")
    # The guest home may hold ~/.cache/clang/ModuleCache from a build-machine test run; never ship it.
    guest_home = darling / "libexec/darling/home"
    if guest_home.is_dir():
        for cache in list(guest_home.glob("*/.cache")) + list(guest_home.glob(".cache")):
            shutil.rmtree(cache, ignore_errors=True)
            say(f"[组装] 清掉构建机的 Darling 缓存：{cache.relative_to(darling)}")
        for entry in guest_home.iterdir():
            if entry.is_dir():
                shutil.rmtree(entry, ignore_errors=True)
            else:
                entry.unlink(missing_ok=True)
        guest_home.chmod(0o755)
    # Container-mode `darling` is setuid; AppImages mount nosuid and S2Arm only uses darling-run.
    setuid = darling / "bin/darling"
    if setuid.exists():
        setuid.unlink()


def bundle(target, portable, runtime, shell, tzdata, fonts, darling):
    target = Path(target).resolve()
    if target.exists():
        raise SystemExit(f"【红】{target} 已存在：换个空目标，不混旧件")
    portable, runtime, shell, tzdata, fonts, darling = (Path(p).resolve() for p in (portable, runtime, shell, tzdata, fonts, darling))
    check_inputs(portable, runtime, shell, tzdata, fonts, darling)
    bundle_win.check_shells(shell)
    ver = version()

    say("[组装] 启动器")
    shutil.copytree(portable / "launcher", target, symlinks=True, ignore=shutil.ignore_patterns("*.dbg", "*.pdb"))
    (target / "version.txt").write_text(ver + "\n", encoding="ascii")
    for shared in target.glob("*.so"):
        shared.chmod(shared.stat().st_mode | 0o111)
    launcher_icon(target)
    (target / "licenses").mkdir(exist_ok=True)
    shutil.copy2(ROOT / "launchers/linux/third_party/appimage-runtime/LICENSE", target / "licenses/LICENSE-AppImage-type2-runtime-MIT.txt")

    engine = target / "Engine"
    fingerprint = bundle_engine.source_fingerprint(ROOT)
    say(f"[组装] 引擎快照：{bundle_win.snapshot(engine)} 个文件")
    shutil.copytree(portable / "Prepare/Binaries/Prepare", engine / "Binaries/Prepare", symlinks=True)
    bundle_engine.bundle_android_engine(engine); say("[组装] 安卓通用 App 编译器身份 → Engine/Binaries/Android/engine/identity.json")
    shutil.copytree(tzdata, engine / "Binaries/Prepare/Tzdata")
    # 开发者证书签名工具（同 Mac / Windows：官方发布件，版本 / SHA-256 钉在 pack/jobs/devcert.py，不符拒打；#3161）
    say(f"[组装] rcodesign ← {devcert.fetch_rcodesign(engine / 'Binaries/Prepare/rcodesign', 'linux')}")
    say(f"[组装] engine.json：{bundle_engine.seal_snapshot(engine, fingerprint)[:16]}")

    say("[组装] Runtime / Shell / Fonts")
    shutil.copytree(runtime, target / "Runtime", symlinks=True)
    (target / "Runtime/ca").mkdir()
    shutil.copy2(portable / "ca/cacert.pem", target / "Runtime/ca/cacert.pem")
    for name in ("ipsw", "7z"):
        executable(portable / "tools" / name, target / "Runtime/tools" / name)
    shutil.copytree(portable / "tools/licenses", target / "Runtime/tools/licenses")
    shutil.copytree(shell, target / "Shell", symlinks=True)
    (target / "Fonts").mkdir()
    for f in sorted(fonts.glob("*.bfttf")):
        shutil.copy2(f, target / "Fonts" / f.name)

    shutil.copytree(portable / "usbmuxd", target / "ThirdParty/usbmuxd", symlinks=True)
    # 登录、签名都走 plumesign 命令行（pack/jobs/apple_login.py、pack/orch/install_win.py），不随包 Impactor 的 AppImage。
    #   plumesign 由 build_portable.sh 从钉住的源码现编：来源靠钉源码保证，不钉二进制摘要（自编不可重复），摘要照记进日志
    sign = portable / "impactor" / impactor.PLUMESIGN_LINUX
    say(f"[组装] plumesign ← SHA-256 {hashlib.sha256(sign.read_bytes()).hexdigest()}")
    executable(sign, target / "ThirdParty/Impactor" / impactor.PLUMESIGN_LINUX)
    for lic in ("LICENSE-Impactor-MIT.txt", "LICENSE-apple-codesign-MPL-2.0.txt"):
        shutil.copy2(ROOT / "launchers/windows/third_party/impactor" / lic, target / "ThirdParty/Impactor" / lic)
    say("[组装] Darling"); copy_darling(darling, target)

    sys.path.insert(0, str(ROOT / "tools")); import patch_pack
    why = patch_pack.stage_snapshot(str(target / "CommunityPatches"))
    say("[组装] 社区补丁快照：" + ("已放进 CommunityPatches" if not why else f"🟡 {why}，本版启动器不带本地补丁库"))
    for name, text in (("AppRun", APPRUN), ("s2armctl", S2ARMCTL)):
        (target / name).write_text(text, encoding="utf-8"); (target / name).chmod(0o755)
    shutil.copy2(ROOT / "launchers/macos/s2armctl.py", target / "s2armctl.py")   # 同 bundle_win.py：客户端、手册只此一份
    (target / "skill/s2arm-operator").mkdir(parents=True)
    shutil.copy2(ROOT / "launchers/macos/skill/s2arm-operator/SKILL.md", target / "skill/s2arm-operator/SKILL.md")
    check_rcodesign(target)
    lost = check_bundle.missing(target)
    if lost:
        raise SystemExit("【红】组装出来缺件，拒打：\n  " + "\n  ".join(lost))
    size = sum(p.stat().st_size for p in target.rglob("*") if p.is_file() and not p.is_symlink())
    say(f"🟢 Linux 启动器目录 → {target}（{size / 2**30:.2f} GB，版本 {ver}）")
    return target


def check_rcodesign(target: Path) -> None:
    """封包前核签名工具在不在包里：缺了玩家导不了开发者证书，0.8.0 / 0.8.1 就这样漏了两版没人发现（#3161）"""
    d = target / "Engine/Binaries/Prepare/rcodesign"
    exe, lic = d / "rcodesign", d / "LICENSE-apple-codesign-MPL-2.0.txt"
    if not exe.is_file() or not os.access(exe, os.X_OK) or not lic.is_file():
        raise SystemExit(f"【红】包里缺签名工具 rcodesign 或它的许可（{d}）：玩家导入不了开发者证书，拒打")


def appimage(target, output, runtime):
    tool = shutil.which("appimagetool") or shutil.which("appimagetool-x86_64.AppImage")
    if not tool:
        raise SystemExit("【红】没有 appimagetool：目录已组装好，装上后用它再打包")
    subprocess.run([tool, *(["--runtime-file", str(Path(runtime).resolve())] if runtime else []), str(target), str(output)],
                   check=True, env=dict(os.environ, ARCH="x86_64"))
    say(f"🟢 AppImage → {output}（{Path(output).stat().st_size / 2**20:.0f} MB）")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("target")
    ap.add_argument("--portable", required=True, help="build_portable.sh 的输出目录（launcher、Prepare、impactor、usbmuxd、ca、tools）")
    ap.add_argument("--runtime", required=True, help="bundle_runtime_linux.py 出的 Runtime 目录")
    for name in ("--shell", "--tzdata", "--fonts", "--darling"):
        ap.add_argument(name, required=True)
    ap.add_argument("--appimage", help="再打成这个 AppImage")
    ap.add_argument("--appimage-runtime", help="静态 AppImage type2 runtime：自带 FUSE，不要求宿主 libfuse2")
    a = ap.parse_args(argv)
    target = bundle(a.target, a.portable, a.runtime, a.shell, a.tzdata, a.fonts, a.darling)
    if a.appimage:
        appimage(target, a.appimage, a.appimage_runtime)
    return 0


if __name__ == "__main__":
    sys.exit(main())
