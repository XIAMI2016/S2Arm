# SPDX-License-Identifier: Apache-2.0
"""Linux 启动器「准备这台电脑」的只读检查（Windows 的 winenv.py 那一份的 Linux 版）。

只看宿主，不下载、不安装、不改设置。iPhone 包和安卓包同一份报告：Darling / Metal 工具链缺了只提示，其余照旧按缺就挡。
输出结构同 winenv.py（schema / ready / checks[]：id、name、status、message、source、code、action、url、blocking），启动器的 EnvironmentReport 照读。

  python3 pack/jobs/linuxenv.py --json --request request.json
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
ZSTD_WANT = "1.5.7"
APPLE_DOWNLOAD = "https://developer.apple.com/download/all/?q=metal%20toolchain"


def _text(value) -> str:
    return str(value)


def _item(id: str, name: str, status: str, message: str, *, source: str, code=None,
          action=None, url=None, blocking=None, detected=None) -> dict:
    return {
        "id": id,
        "name": name,
        "status": status,
        "message": _text(message),
        "source": _text(source),
        "code": code,
        "action": action,
        "url": url,
        "blocking": bool(status != "ok" if blocking is None else blocking),
        "detected": detected,
    }


_METAL_TOOLCHAIN = None


def _metal():
    """Metal 工具链目录与版本的唯一来源 pack/metal/toolchain.py（作业层在 pack/jobs，它在上一级）：按文件路径加载，
    同 core._pkg_srcs——Mac 应用照 python -B -I 起作业层，引擎根不在 sys.path 里，不能顶层 from pack.metal import"""
    global _METAL_TOOLCHAIN
    if _METAL_TOOLCHAIN is None:
        import importlib.util
        spec = importlib.util.spec_from_file_location("s2a_metal_toolchain", Path(__file__).resolve().parents[1] / "metal/toolchain.py")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        _METAL_TOOLCHAIN = mod
    return _METAL_TOOLCHAIN


def _toolchain() -> Path:
    return _metal().default_root()


def _darling() -> str | None:
    install = Path(os.environ.get("S2A_DARLING_INSTALL") or Path.home() / ".local/share/S2Arm/darling")
    launcher = install / "bin/darling-run"
    if launcher.is_file() and (install / "libexec/darling").is_dir():
        return str(launcher)
    return shutil.which("darling-run")


def _free_bytes(path: Path) -> int:
    probe = path
    while not probe.exists() and probe != probe.parent:
        probe = probe.parent
    try:
        return shutil.disk_usage(probe).free
    except OSError:
        return 0


def _fonts() -> Path | None:
    value = os.environ.get("S2A_FONTS")
    return Path(value) if value else None


def _check(request: dict) -> list[dict]:
    checks: list[dict] = []
    system = platform.system()
    machine = platform.machine()
    checks.append(_item(
        "host", "Linux 64 位宿主",
        "ok" if system == "Linux" and machine in ("x86_64", "amd64") else "mismatch",
        f"{system} / {machine}（随包预编的工具只有 x86_64 Linux 版）",
        source="platform", code=None if system == "Linux" and machine in ("x86_64", "amd64") else "host_mismatch",
        blocking=True))

    good_python = sys.version_info >= (3, 12)
    checks.append(_item(
        "python", "Python", "ok" if good_python else "mismatch",
        f"{platform.python_version()}（要 ≥ 3.12）", source="sys.version", blocking=True))

    # Darling / Metal 只管 iPhone、iPad、Apple TV 包的离线着色器，安卓包完全不用：环境检查只提示、不挡（同 Windows winenv.py 的 IPA_ONLY）；
    #   点出这类包时启动器提示先装、装好接着出，作业层开工前再核（oneclick_win.metal_gate，12-15 #3235）
    darling = _darling()
    checks.append(_item(
        "darling", "Darling（运行 Apple Metal 工具）",
        "ok" if darling else "missing",
        f"{darling}" if darling else "没找到 darling-run（bin/darling-run + libexec/darling）；缺它出的 iPhone 包不带离线着色器",
        source="S2A_DARLING_INSTALL / PATH", code=None if darling else "tool_missing",
        action=None if darling else "安装 Linux 版的 Darling standalone（AppImage 自带）",
        blocking=False, detected=darling))

    root = _toolchain()
    bad = _metal().mismatches(root)
    ready_metal = not bad
    checks.append(_item(
        "metal", "Apple Metal 工具链",
        "ok" if ready_metal else "missing",
        f"{root}" if ready_metal else f"{root} 里的 metal / air-lld 不是 MetalToolchain {_metal().VERSION}（{'、'.join(bad)}）；需要重新下载",
        source="S2A_METAL_TOOLCHAIN", code=None if ready_metal else "tool_missing",
        action=None if ready_metal else "在设置里点“下载并安装离线着色器”，自动下载",
        url=None if ready_metal else APPLE_DOWNLOAD,
        blocking=False, detected=str(root)))

    shell = Path(request.get("shell") or os.environ.get("S2A_SHELL") or "")
    shell_ok = bool(shell) and (shell / "manifest.json").is_file() and (shell / "root").is_dir()
    checks.append(_item(
        "shell", "预编 iOS 壳", "ok" if shell_ok else "missing",
        str(shell) if shell_ok else "没有 manifest.json / root/；需要随应用带的 Shell/",
        source="request.shell / S2A_SHELL", code=None if shell_ok else "tool_missing",
        blocking=True, detected=str(shell) if shell else None))

    fonts = _fonts()
    bfttf = sorted(fonts.glob("*.bfttf")) if fonts and fonts.is_dir() else []
    checks.append(_item(
        "fonts", "共享字体", "ok" if len(bfttf) == 7 else "missing",
        f"{len(bfttf)} 份 .bfttf（要 7 份）", source="S2A_FONTS", blocking=True))

    zstd = shutil.which("zstd")
    version = ""
    if zstd:
        try:
            version = subprocess.run([zstd, "--version"], capture_output=True, text=True, timeout=10).stdout.strip()
        except (OSError, subprocess.TimeoutExpired):
            version = ""
    checks.append(_item(
        "zstd", "zstd 命令行", "ok" if version and re.search(rf"\bv{re.escape(ZSTD_WANT)}\b", version) else "mismatch",
        version or "PATH 上没有 zstd", source="PATH", blocking=False))

    target = Path(request.get("targetDir") or "")
    if target:
        free = _free_bytes(target)
        need = int(request.get("requiredFreeBytes") or 0)
        status = "ok"
        if need and free < need:
            status = "mismatch"
        checks.append(_item(
            "disk", "磁盘空间", status,
            f"可用 {free} 字节" + (f"，需要 {need} 字节" if need else ""),
            source="shutil.disk_usage", code=None if status == "ok" else "disk_full",
            blocking=bool(need and free < need)))
    return checks


def check(request: dict) -> dict:
    checks = _check(request)
    return {"schema": 1, "ready": all(c["status"] == "ok" for c in checks if c["blocking"]), "checks": checks}


def _request(path: str) -> dict:
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    if not isinstance(data, dict) or data.get("schema", 1) != 1:
        raise ValueError("unsupported request schema")
    return data


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--request")
    args = parser.parse_args(argv)
    try:
        request = _request(args.request) if args.request else {}
        report = check(request)
    except (OSError, ValueError, json.JSONDecodeError) as error:
        report = {"schema": 1, "ready": False, "checks": [],
                  "error": {"code": "invalid_request", "message": str(error)}}
        print(json.dumps(report, ensure_ascii=False))
        return 2
    print(json.dumps(report, ensure_ascii=False))
    return 0 if report["ready"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
