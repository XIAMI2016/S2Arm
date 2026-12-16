# SPDX-License-Identifier: Apache-2.0
"""Fetch and unpack Apple's minimal Metal shader toolchain on Linux.

The Apple binaries themselves are not redistributed by S2Arm.  This module
downloads the pinned Apple MobileAsset, verifies its SHA-256, decrypts it with
`ipsw`, and extracts only the files a shader build needs:

  bin/metal
  bin/air-lld  (bin/metallib is a symlink)
  lib/clang/<version>/include/...
  lib/clang/<version>/lib/darwin/libmetal_rt_*.a
  bin/air-tt, bin/air-nt, bin/air-pack, bin/air-lipo (metal-tt / applegpu-nt / metal-nt / metal-pack / metal-lipo are symlinks;
      metal-tt runs air-lipo beside itself to merge a multi-GPU archive),
  lib/air-nt/, lib/applegpu*-nt/ (runtime metallibs), lib/libapplegpu*-nt.dylib, lib/wrapper-nt.dylib, lib/libMTLPasses.dylib
      the pipeline-archive translator (metal-tt) and its Apple GPU backends: packs
      ship pre-built pipelines (graphics/tools/direct/cs_pipelines.py /
      base_pipelines.py), otherwise a device compiles every pipeline on first use

It is used by the Linux launcher's one-click "offline shaders" setup.  The
Metal tools are then executed through Darling (tools/darling-metal/xcrun), not
through Wine.
"""
from __future__ import annotations

import argparse
import base64
import contextlib
import errno
import hashlib
import http.client
import json
import mmap
import os
import re
from pathlib import Path
import shutil
import ssl
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

# Build 27A266a (Metal 32023.921.5): the asset Xcode 27.1 installs.  12-08 moved off 17B54 (32023.830): that one
# rejects iOS / macOS 27 deployment targets for metal-tt ("Architectures not supported for deployment target"), so
# packs for 27 devices shipped no pipeline archives; Apple ships the 27 GPU backends (lib/applegpu25-nt) from this one.
# Apple posts newer builds; S2Arm pins one so a release is reproducible.
# The shader compiler is Apple's tool.
VERSION = "27A266a"
URL = ("https://updates.cdn-apple.com/MobileAssets2026/mobileassets/022-22694/"
       "A83C2B89-364B-4954-A45C-B86E3193F828/com_apple_MobileAsset_MetalToolchain/"
       "E0AAC6EC-858D-41B2-91C3-3E653FC184CD.aar")
SHA256 = "12e44e8047ca8ace6af3ff76d2800e4c45b2e245f15c24feeb4757400ee9ef09"
# The archive key is not kept here: it is read at install time from Apple's own
# MobileAsset catalog (Pallas), the same entry the asset URL above comes from.
CATALOG_URL = "https://gdmf.apple.com/v2/assets"
CATALOG_AUDIENCE = "02d8e57e-dd1c-4090-aa50-b4ed2aef0062"  # Xcode's MetalToolchain audience
ASSET_TYPE = "com.apple.MobileAsset.MetalToolchain"
# The catalog's TLS chain ends at Apple's own root, which is not in the Mozilla / distro CA bundles that Linux
# Python uses, so the catalog request trusts exactly this public certificate
# (Apple Root CA, SHA-256 b0b1730ecbc7ff4505142c49f1295e6eda6bcaed7e2c68c5be91b5a11001f024).
APPLE_ROOT_CA = """-----BEGIN CERTIFICATE-----
MIIEuzCCA6OgAwIBAgIBAjANBgkqhkiG9w0BAQUFADBiMQswCQYDVQQGEwJVUzET
MBEGA1UEChMKQXBwbGUgSW5jLjEmMCQGA1UECxMdQXBwbGUgQ2VydGlmaWNhdGlv
biBBdXRob3JpdHkxFjAUBgNVBAMTDUFwcGxlIFJvb3QgQ0EwHhcNMDYwNDI1MjE0
MDM2WhcNMzUwMjA5MjE0MDM2WjBiMQswCQYDVQQGEwJVUzETMBEGA1UEChMKQXBw
bGUgSW5jLjEmMCQGA1UECxMdQXBwbGUgQ2VydGlmaWNhdGlvbiBBdXRob3JpdHkx
FjAUBgNVBAMTDUFwcGxlIFJvb3QgQ0EwggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAw
ggEKAoIBAQDkkakJH5HbHkdQ6wXtXnmELes2oldMVeyLGYne+Uts9QerIjAC6Bg+
+FAJ039BqJj50cpmnCRrEdCju+QbKsMflZ56DKRHi1vUFjczy8QPTc4UadHJGXL1
XQ7Vf1+b8iUDulWPTV0N8WQ1IxVLFVkds5T39pyez1C6wVhQZ48ItCD3y6wsIG9w
tj8BMIy3Q88PnT3zK0koGsj+zrW5DtleHNbLPbU6rfQPDgCSC7EhFi501TwN22IW
q6NxkkdTVcGvL0Gz+PvjcM3mo0xFfh9Ma1CWQYnEdGILEINBhzOKgbEwWOxaBDKM
aLOPHd5lc/9nXmW8Sdh2nzMUZaF3lMktAgMBAAGjggF6MIIBdjAOBgNVHQ8BAf8E
BAMCAQYwDwYDVR0TAQH/BAUwAwEB/zAdBgNVHQ4EFgQUK9BpR5R2Cf70a40uQKb3
R01/CF4wHwYDVR0jBBgwFoAUK9BpR5R2Cf70a40uQKb3R01/CF4wggERBgNVHSAE
ggEIMIIBBDCCAQAGCSqGSIb3Y2QFATCB8jAqBggrBgEFBQcCARYeaHR0cHM6Ly93
d3cuYXBwbGUuY29tL2FwcGxlY2EvMIHDBggrBgEFBQcCAjCBthqBs1JlbGlhbmNl
IG9uIHRoaXMgY2VydGlmaWNhdGUgYnkgYW55IHBhcnR5IGFzc3VtZXMgYWNjZXB0
YW5jZSBvZiB0aGUgdGhlbiBhcHBsaWNhYmxlIHN0YW5kYXJkIHRlcm1zIGFuZCBj
b25kaXRpb25zIG9mIHVzZSwgY2VydGlmaWNhdGUgcG9saWN5IGFuZCBjZXJ0aWZp
Y2F0aW9uIHByYWN0aWNlIHN0YXRlbWVudHMuMA0GCSqGSIb3DQEBBQUAA4IBAQBc
NplMLXi37Yyb3PN3m/J20ncwT8EfhYOFG5k9RzfyqZtAjizUsZAS2L70c5vu0mQP
y3lPNNiiPvl4/2vIB+x9OYOLUyDTOMSxv5pPCmv/K/xZpwUJfBdAVhEedNO3iyM7
R6PVbyTi69G3cN8PReEnyvFteO3ntRcXqNx+IjXKJdXZD9Zr1KIkIxH3oayPc4Fg
xhtbCS+SsvhESPBgOJ4V9T0mZyCKM2r3DYLP3uujL/lTaltkwGMzd/c6ByxW69oP
IQ7aunMZT7XZNn/Bh1XZp5m5MkL72NVxnn6hUrcbvZNCJBIqxw8dtk2cXmPIS4AX
UKqK1drk/NAJBzewdXUh
-----END CERTIFICATE-----
"""


class ToolchainError(RuntimeError):
    pass


def default_root() -> Path:
    value = os.environ.get("S2A_METAL_TOOLCHAIN")
    return Path(value) if value else Path.home() / ".local/share/S2Arm/metal/toolchain"


# 随包管线（metal-tt）要的件：工具链根下的相对路径（glob），与 metal / air-lld 同一份资产、同一版本。
#   只要 Apple GPU 后端，AMD / Intel 的不解（Mac 包与 iPhone 包都只给 Apple 芯片）
TRANSLATOR_FILES = ("bin/air-tt", "bin/air-nt", "bin/air-pack", "bin/air-lipo", "lib/air-nt/*", "lib/applegpu-nt/*", "lib/applegpu25-nt/*", "lib/libapplegpu*-nt.dylib", "lib/wrapper-nt.dylib", "lib/libMTLPasses.dylib")
# 同名入口：metal-tt 按调用名找 air-tt，air-tt 按 <厂商>-nt 名找翻译器、26 起的目标还要 metal-pack（都是指向本体的符号链接）
# 认件只认二进制里自带的编译器版本串，不认 version.txt：那是安装时照常量写的，手拼的混装目录也会写成钉死版本。
#   期望值实测自钉死资产（27A266a）解出的 bin/metal、air-lld、air-nt、air-pack，四件同为这一串。
FRONTEND = "metalfe-32023.921.6"
FRONTEND_FILES = ("bin/metal", "bin/air-lld")
TRANSLATOR_VERSIONED = ("bin/air-nt", "bin/air-pack")
_STAMP = re.compile(rb"metalfe-\d+(?:\.\d+)+")
LINKS = {"metallib": "air-lld", "metal-tt": "air-tt", "applegpu-nt": "air-nt", "metal-nt": "air-nt", "metal-pack": "air-pack", "metal-lipo": "air-lipo"}


def tool_version(path: Path) -> str | None:
    """件里的 metalfe-<版本> 串（不止一种就按序用逗号连）；文件不在为 None，没有串为空串"""
    path = Path(path)
    if not path.is_file():
        return None
    with path.open("rb") as handle:
        if os.fstat(handle.fileno()).st_size == 0:
            return ""
        with mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ) as data:
            return ",".join(sorted({found.decode() for found in _STAMP.findall(data)}))


def mismatches(root: Path | None = None, translator: bool = False) -> list[str]:
    """不是钉死版本的件，如 ['bin/metal=metalfe-32023.830.2']；全对为空。translator 为真时连随包管线的件一起核"""
    root = Path(root or default_root())
    out = []
    for rel in FRONTEND_FILES + (TRANSLATOR_VERSIONED if translator else ()):
        got = tool_version(root / rel)
        if got != FRONTEND:
            out.append(f"{rel}={'缺' if got is None else got or '无版本串'}")
    return out


def available(root: Path | None = None) -> bool:
    return not mismatches(root)


def translator_available(root: Path | None = None) -> bool:
    """随包管线能不能出：metal-tt 与至少一个 Apple GPU 后端都在"""
    root = Path(root or default_root())
    return ((root / "bin/air-tt").is_file() and any((root / "lib").glob("libapplegpu*-nt.dylib"))
            and not mismatches(root, translator=True))


def _run(command: list[str], **kwargs) -> subprocess.CompletedProcess:
    result = subprocess.run(command, capture_output=True, text=True, **kwargs)
    if result.returncode:
        tail = (result.stdout + result.stderr).strip().splitlines()[-4:]
        raise ToolchainError(f"{Path(command[0]).name} exited {result.returncode}: " + " / ".join(tail))
    return result


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


STALLED_TRIES = 6   # 连续这么多次一个字节都没下到才放弃；有进展就重新计


def _download(url: str, destination: Path, sha256: str, progress=None, wait=time.sleep) -> None:
    """下到 destination，断了从断点接着下；destination 已有的前半份也接着用（上次没下完、或应用中途关掉）。

    整份约 839 MB，实测连接常在几十 MB 处被断开，从头重下就一直下不完。内容对不对只看最后的 SHA-256，不符整份删掉。
    progress(已下, 总数) 每约 1 MB 调一次；接上断点时第一次就从断点报起。
    """
    stalled = 0
    while True:
        have = destination.stat().st_size if destination.exists() else 0
        headers = {"User-Agent": "S2Arm-Linux-Metal/1"}
        if have:
            headers["Range"] = f"bytes={have}-"
        start, reason, total = have, "", 0
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers=headers), timeout=60) as response:
                if have and response.status != 206:   # 对方不认断点：只能整份重来
                    have = start = 0
                length = response.headers.get("Content-Length")
                total = have + int(length) if length else 0
                with destination.open("ab" if have else "wb") as output:
                    if progress:
                        progress(have, total)
                    while chunk := response.read(1 << 20):
                        output.write(chunk)
                        have += len(chunk)
                        if progress:
                            progress(have, total)
            if not total or have >= total:
                break
            reason = f"connection closed at {have} of {total} bytes"
        except urllib.error.HTTPError as error:
            if error.code == 416:   # 断点已在文件末尾（上次下完、没来得及装）：交给 SHA-256 判
                break
            if error.code < 500 and error.code not in (408, 429):
                raise
            reason = str(error)
        except OSError as error:   # 断线、超时、解析不到域名（URLError 也是 OSError）；本机写盘的错不重试
            if error.errno in (errno.ENOSPC, errno.EDQUOT, errno.EACCES, errno.EROFS, errno.EIO):
                raise
            reason = str(error)
        except http.client.HTTPException as error:
            reason = str(error) or type(error).__name__
        now = destination.stat().st_size if destination.exists() else 0
        stalled = 0 if now > start else stalled + 1
        if stalled >= STALLED_TRIES:
            raise ToolchainError(f"download stopped at {now} bytes ({reason}); run it again to continue from there")
        wait(min(2 ** stalled, 20))
    got = _sha256(destination)
    if got != sha256:
        destination.unlink(missing_ok=True)
        raise ToolchainError(f"downloaded asset SHA-256 is {got}, expected {sha256}")


def key_from_catalog(response: str, build: str = VERSION, url: str = URL,
                     sha256: str = SHA256) -> str:
    """Return ArchiveDecryptionKey of the catalog entry for this pinned asset.

    The catalog answers with a JWT whose payload holds "Assets"; the entry must
    match the pinned build, file name and SHA-256 so a key never pairs with a
    different download.
    """
    parts = response.strip().split(".")
    if len(parts) < 2:
        raise ToolchainError("MobileAsset catalog reply is not a JWT")
    try:
        payload = json.loads(base64.urlsafe_b64decode(parts[1] + "=" * (-len(parts[1]) % 4)))
    except ValueError as error:
        raise ToolchainError(f"MobileAsset catalog reply does not decode: {error}") from None
    name = url.rsplit("/", 1)[-1]
    for asset in payload.get("Assets") or []:
        if asset.get("Build") != build or not str(asset.get("__RelativePath", "")).endswith(name):
            continue
        measured = asset.get("_Measurement-SHA256")
        if measured and base64.b64decode(measured).hex() != sha256:
            raise ToolchainError(f"catalog entry {build} has SHA-256 {base64.b64decode(measured).hex()}, expected {sha256}")
        key = asset.get("ArchiveDecryptionKey")
        if not key:
            raise ToolchainError(f"catalog entry {build} has no ArchiveDecryptionKey")
        return key
    status = payload.get("Status") or "no matching entry"
    raise ToolchainError(f"MobileAsset catalog has no {build} {name}: {status} {payload.get('Message') or ''}".rstrip())


def fetch_key(build: str = VERSION, url: str = URL, sha256: str = SHA256) -> str:
    body = json.dumps({"ClientVersion": 2, "AssetType": ASSET_TYPE,
                       "AssetAudience": CATALOG_AUDIENCE, "RequestedBuild": build}).encode()
    request = urllib.request.Request(CATALOG_URL, data=body, method="POST", headers={
        "Content-Type": "application/json", "User-Agent": "S2Arm-Linux-Metal/1"})
    try:
        context = ssl.create_default_context(cadata=APPLE_ROOT_CA)
        with urllib.request.urlopen(request, timeout=60, context=context) as response:
            text = response.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as error:
        # Pallas puts the reason in a JWT body even on 4xx.
        text = error.read().decode("utf-8", "replace")
    return key_from_catalog(text, build, url, sha256)


def _find_one(root: Path, pattern: str) -> Path:
    matches = sorted(root.glob(pattern))
    if not matches:
        raise ToolchainError(f"toolchain asset has no {pattern}")
    return matches[0]


def _extract_minimal(dmg: Path, work: Path) -> Path:
    """Extract the Metal files from the cryptex DMG; return the usr/metal/<version> directory."""
    seven = os.environ.get("S2A_7Z") or shutil.which("7z") or shutil.which("7zz")
    if not seven:
        raise ToolchainError("7z is required to unpack Apple's MetalToolchain DMG")
    out = work / "xctoolchain"
    base = "Metal.xctoolchain/usr/metal/*/"
    patterns = [
        "Metal.xctoolchain/usr/metal/current",
        base + "bin/metal",
        base + "bin/air-lld",
        # All clang resources: headers and every libmetal_rt_*/libair_rt_* for ios/osx/tvos/...
        # (extracting only libmetal_rt_osx.a makes `metal -target air64-apple-ios...` fail to open
        #  libmetal_rt_ios.a).
        base + "lib/clang/*",
        *(base + pattern for pattern in TRANSLATOR_FILES),
        "Metal.xctoolchain/ToolchainInfo.plist",
    ]
    _run([seven, "x", "-y", f"-o{out}", str(dmg), *patterns])
    return _find_one(out, "Metal.xctoolchain/usr/metal/*/bin/metal").parent.parent


def install_from_directory(source: Path, root: Path | None = None) -> Path:
    """Normalize an existing Metal.xctoolchain / toolchain directory."""
    source = Path(source)
    root = Path(root or default_root())
    version = source if (source / "bin/metal").is_file() else _find_one(source, "usr/metal/*/bin/metal").parent.parent
    if not (version / "bin/metal").is_file() or not (version / "bin/air-lld").is_file():
        raise ToolchainError(f"{source} is not a Metal toolchain (metal / air-lld missing)")
    _install(version, root)
    return root


def _install(version: Path, root: Path) -> None:
    """version = 一份 usr/metal/<版本> 布局（bin/、lib/）：照原相对路径拷进 root，同名入口按 LINKS 现建。
    先核源件版本串，不是钉死版本就整份拒装、root 里一个文件都不写"""
    bad = mismatches(version, translator=(version / "bin/air-nt").is_file())
    if bad:
        raise ToolchainError(f"{version} is not MetalToolchain {VERSION} ({FRONTEND}): {', '.join(bad)}")
    root.mkdir(parents=True, exist_ok=True)
    bin_dir = root / "bin"
    bin_dir.mkdir(parents=True, exist_ok=True)
    for pattern in ("bin/metal", "bin/air-lld", *TRANSLATOR_FILES):
        for path in sorted(version.glob(pattern)):
            if path.is_symlink() or not path.is_file():
                continue
            destination = root / path.relative_to(version)
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, destination)
            if destination.parent == bin_dir:
                destination.chmod(destination.stat().st_mode | 0o111)
    for name, target in LINKS.items():
        link = bin_dir / name
        link.unlink(missing_ok=True)
        if (bin_dir / target).is_file():
            link.symlink_to(target)
    resource = version / "lib/clang"
    if resource.is_dir():
        destination = root / "lib/clang"
        if destination.exists():
            shutil.rmtree(destination)
        shutil.copytree(resource, destination)
    (root / "version.txt").write_text(f"MetalToolchain {VERSION}\n", encoding="utf-8")


@contextlib.contextmanager
def _only_one(lock: Path):
    """同一时刻只许一个在下：两个进程往同一份断点文件后面接会写坏。进程没了锁自动放"""
    import fcntl
    with lock.open("w") as handle:
        try:
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise ToolchainError("another download of the Metal toolchain is already running") from None
        yield


def _report(minimum: float = 0.5):
    """给界面读的进度行「progress <已下> <总数>」，最多每 minimum 秒一行（首行和下完那行必出）"""
    last = [0.0]

    def progress(done: int, total: int) -> None:
        now = time.monotonic()
        if now - last[0] >= minimum or done == total:
            last[0] = now
            print(f"progress {done} {total}", flush=True)
    return progress


def install(root: Path | None = None,
            url: str = URL, sha256: str = SHA256, key: str | None = None,
            progress=None, unpacking=None) -> Path:
    root = Path(root or default_root())
    ipsw = os.environ.get("S2A_IPSW") or shutil.which("ipsw")
    if not ipsw:
        raise ToolchainError("ipsw is required to decrypt Apple's MetalToolchain asset")
    root.parent.mkdir(parents=True, exist_ok=True)
    # 下载件放在临时目录外、按内容摘要命名：断了、关了应用，下次从断点接；装好才删（解压失败也不用重下）
    asset = root.parent / f"download-{sha256[:16]}.aar"
    with _only_one(root.parent / "download.lock"):
        for stale in root.parent.glob("s2arm-metal-*"):   # 上次解压到一半被关掉留下的（拿着锁，没有别人在用）
            shutil.rmtree(stale, ignore_errors=True)
        _install_asset(root, asset, ipsw, url, sha256, key, progress, unpacking)
    return root


def _install_asset(root: Path, asset: Path, ipsw: str, url: str, sha256: str, key: str | None, progress, unpacking) -> None:
    with tempfile.TemporaryDirectory(prefix="s2arm-metal-", dir=root.parent) as temporary:
        work = Path(temporary)
        for old in root.parent.glob("download-*.aar"):   # 别的版本没下完的
            if old != asset:
                old.unlink(missing_ok=True)
        if not key:
            key = fetch_key(VERSION, url, sha256)
        _download(url, asset, sha256, progress)
        if unpacking:
            unpacking()
        _run([ipsw, "ota", "extract", str(asset), "--key-val", key, "-o", str(work / "unpack")])
        dmg = _find_one(work / "unpack", "**/*.dmg")
        _install(_extract_minimal(dmg, work), root)
        asset.unlink(missing_ok=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("command", choices=("install", "check", "path"))
    parser.add_argument("--from-directory", type=Path)
    parser.add_argument("--root", type=Path)
    parser.add_argument("--url", default=URL)
    parser.add_argument("--sha256", default=SHA256)
    parser.add_argument("--key", help="archive key; default: read from Apple's MobileAsset catalog")
    parser.add_argument("--progress", action="store_true", help="print 'progress <done> <total>' and 'unpacking' lines")
    args = parser.parse_args(argv)
    try:
        if args.command == "path":
            print(default_root() if args.root is None else args.root)
            return 0
        if args.command == "check":
            root = args.root or default_root()
            print(f"{root}: {'ok' if available(root) else 'missing'}")
            return 0 if available(root) else 1
        if args.from_directory:
            root = install_from_directory(args.from_directory, args.root)
        else:
            root = install(args.root, args.url, args.sha256, args.key, _report() if args.progress else None,
                           (lambda: print("unpacking", flush=True)) if args.progress else None)
        print(root)
        return 0
    except (ToolchainError, OSError, urllib.error.URLError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())