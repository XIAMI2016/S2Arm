#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""核一个 Linux 成品里 iPhone 包和安卓包两套件齐不齐：python3 check_bundle.py <解开的 AppImage 或组装目录>

0.8.3 的 AppImage 漏了安卓那套（android/ 与 dsh_vklib），界面上能勾安卓、一出就失败，发出去才知道。
封包前（bundle_linux.py）核一遍组装目录，封好后（linux-appimage.yml）再解开成品核一遍；缺一件退出码 1，不产附件。只用标准库，发布关口在别的机器上也能直接跑。
"""
import os
import sys
from pathlib import Path

PREPARE = "Engine/Binaries/Prepare/"
# (相对路径, 是什么, 要不要能执行)
COMMON = (
    ("S2Arm", "启动器", True), ("AppRun", "启动脚本", True), ("version.txt", "版本号（没有它就不提示更新）", False),
    ("Runtime/s2arm_env.sh", "随包运行时", False), ("Runtime/python/bin/python3", "随包 Python", True), ("Engine/engine.json", "引擎清单", False),
    ("Runtime/ca/cacert.pem", "证书包", False), ("Runtime/tools/7z", "7z", True), (PREPARE + "prepare.json", "预编件清单", False),
    (PREPARE + "Tzdata/output", "时区", None), ("Fonts", "字体", None),
)
IPHONE = (
    ("Shell/manifest.json", "iOS 预编壳", False), (PREPARE + "dsh_batch/dsh_batch", "Metal 出库工具", True), ("Runtime/tools/ipsw", "ipsw", True),
    (PREPARE + "rcodesign/rcodesign", "开发者证书签名工具", True), ("ThirdParty/Impactor/plumesign-linux-x86_64", "登录与签名工具", True),
    ("ThirdParty/usbmuxd/bin/usbmuxd", "usbmuxd", True), ("darling/bin/darling-run", "Darling", True), ("darling/proot", "proot", True),
)
ANDROID = (
    ("Engine/android/tools/make_pack.py", "安卓出包脚本", False), (PREPARE + "dsh_vklib/dsh_vklib", "安卓直连库工具", True),
    ("Engine/Binaries/Android/engine/identity.json", "安卓通用 App 编译器身份", False),
)


def missing(root):
    """缺的件：["iPhone 包：…", …]；齐了返回空表"""
    root, out = Path(root), []
    for kind, items in (("两种包都要", COMMON), ("iPhone 包", IPHONE), ("安卓包", ANDROID)):
        for rel, what, runs in items:
            path = root / rel
            if runs is None:
                bad = "" if path.is_dir() and any(path.iterdir()) else "没有或是空的"
            elif not path.is_file() or path.stat().st_size == 0:
                bad = "没有或是空的"
            else:
                bad = "没有执行权限" if runs and not os.access(path, os.X_OK) else ""
            if bad:
                out.append(f"{kind}：{what}（{rel}）{bad}")
    return out


def main(argv):
    if len(argv) != 1:
        raise SystemExit(__doc__)
    if not Path(argv[0]).is_dir():
        raise SystemExit(f"【红】没有这个目录：{argv[0]}")
    lost = missing(argv[0])
    for line in lost:
        print(f"【红】成品缺件 · {line}")
    total = len(COMMON) + len(IPHONE) + len(ANDROID)
    print(f"{'✗' if lost else '✅'} 成品两套件：核 {total} 件，缺 {len(lost)} 件")
    return 1 if lost else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
