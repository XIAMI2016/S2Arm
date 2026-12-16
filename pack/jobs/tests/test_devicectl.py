"""devicectl 调用（pack/jobs/diag.py）单测（从 test_error_recovery.py 拆出，10-26；夹具 jobcase.JobCase）。"""
import subprocess
import unittest
from unittest.mock import patch

from jobcase import JobCase


class DevicectlTests(JobCase):
    def test_devicectl_uses_installed_coredevice_not_xcode_wrapper(self):
        # Xcode 的 usr/bin/devicectl 是包装脚本，CoreDevice 版本对不上就跑 xcodebuild -runFirstLaunch 弹管理员密码框（10-26 Spare-host 启动器里每次卡 60 秒）：
        #   直接调已装 CoreDevice 框架里的 devicectl，xcrun 一次都不碰；框架不在 → 退 127、给能照做的提示，同样不碰 xcrun
        import diag
        fw = self.root / "CoreDevice"; (fw / "Resources/bin").mkdir(parents=True)
        tool = fw / "Resources/bin/devicectl"
        tool.write_text('#!/bin/sh\nfor a; do o=$a; done\necho \'{"result":{"devices":[]}}\' > "$o"\necho "$@" > "$(dirname "$0")/called"\n')
        tool.chmod(0o755)
        bindir = self.root / "fakebin"; bindir.mkdir()
        (bindir / "xcrun").write_text(f'#!/bin/sh\ntouch "{self.root}/xcrun-called"\nexit 1\n'); (bindir / "xcrun").chmod(0o755)
        env = dict(self.c.env(), PATH=f"{bindir}:/usr/bin:/bin")
        with patch.object(diag, "COREDEVICE", fw), patch.object(self.c, "env", return_value=env):
            rc, data, _ = diag.devicectl(self.c, "list", "devices", timeout=10)
        self.assertEqual((rc, data), (0, {"result": {"devices": []}}))
        self.assertTrue((fw / "Resources/bin/called").read_text().startswith("list devices --json-output"))
        with patch.object(diag, "COREDEVICE", self.root / "missing"), patch.object(self.c, "env", return_value=env):
            rc, data, err = diag.devicectl(self.c, "list", "devices", timeout=10)
        self.assertEqual((rc, data, err), (127, {}, diag.NO_COREDEVICE))
        self.assertFalse((self.root / "xcrun-called").exists())

    def test_devicectl_logs_start_and_end_with_elapsed(self):
        # 12-09 调用级打点：每次调用开始 / 结束各一行进 stderr（带时刻、子命令前三个参数、用时、退出码），不进结果、不改返回值。
        #   假 devicectl 睡 1.2 秒退 5：结束行用时 ≥ 1.2、退出 5；返回值照旧 (5, {...}, …)
        import contextlib, io, re, diag
        fw = self.root / "CoreDevice"; (fw / "Resources/bin").mkdir(parents=True)
        tool = fw / "Resources/bin/devicectl"
        tool.write_text('#!/bin/sh\nfor a; do o=$a; done\necho \'{"ok":1}\' > "$o"\nsleep 1.2\nexit 5\n'); tool.chmod(0o755)
        buf = io.StringIO()
        with patch.object(diag, "COREDEVICE", fw), contextlib.redirect_stderr(buf):
            rc, data, _ = diag.devicectl(self.c, "device", "install", "app", "--device", "X", "/a.app", timeout=30)
        self.assertEqual((rc, data), (5, {"ok": 1}))
        lines = buf.getvalue().splitlines()
        self.assertEqual(len(lines), 2, lines)
        self.assertRegex(lines[0], r"^\[devicectl\] \d\d:\d\d:\d\d 开始 device install app（超时 30 秒）$")
        m = re.fullmatch(r"\[devicectl\] \d\d:\d\d:\d\d 结束 device install app：([0-9.]+) 秒，退出 5", lines[1])
        self.assertIsNotNone(m, lines[1]); self.assertGreaterEqual(float(m.group(1)), 1.2)

    def test_devicectl_does_not_trigger_component_install_on_version_mismatch(self):
        # 模拟用户机「所选 Xcode 期望的 CoreDevice 版本 ≠ 已装的」（10-26 Spare-host：Xcode 27.1 要 651.13.5、装的是 642.16）：
        #   Xcode 的 usr/bin/devicectl 包装脚本这时先跑 xcodebuild -runFirstLaunch（装组件、弹管理员密码框，启动器里卡满 60 秒）。
        #   夹具照 Xcode 27.1 包装脚本的判法搭一个假 Xcode（xcrun 解析到它的 usr/bin/devicectl、版本不符就调 xcodebuild -runFirstLaunch），
        #   新代码直接调已装框架里的 devicectl：xcodebuild 一次都没被调；旧代码（xcrun devicectl）会走到 -runFirstLaunch
        import diag
        fw = self.root / "CoreDevice"; (fw / "Resources/bin").mkdir(parents=True)
        (fw / "Resources/Info.plist").write_text('<?xml version="1.0"?><plist version="1.0"><dict><key>CFBundleVersion</key><string>642.16</string></dict></plist>')
        tool = fw / "Resources/bin/devicectl"
        tool.write_text('#!/bin/sh\nfor a; do o=$a; done\necho \'{"result":{"devices":[]}}\' > "$o"\n'); tool.chmod(0o755)
        xcode = self.root / "Xcode-27.1.app/Contents/Developer"; (xcode / "usr/bin").mkdir(parents=True)
        (xcode / "usr/bin/xcodebuild").write_text(f'#!/bin/sh\necho "$@" >> "{self.root}/xcodebuild-called"\n'); (xcode / "usr/bin/xcodebuild").chmod(0o755)
        (xcode / "usr/bin/devicectl").write_text(   # 同 Xcode 27.1 的包装脚本：版本不符 → xcodebuild -runFirstLaunch → exec 框架里的 devicectl
            # 判法照原脚本，写成 /bin/sh + sed 读版本号：原样的 zsh + /usr/libexec/PlistBuddy 只有 macOS 有（Linux 门禁连夹具自证都起不来）
            '#!/bin/sh\nEXPECTED_VERSION="651.13.5"\n'
            f'CURRENT_VERSION="$(sed -n "s:.*<key>CFBundleVersion</key><string>\\(.*\\)</string>.*:\\1:p" "{fw}/Resources/Info.plist")"\n'
            'if [ "${EXPECTED_VERSION}" != "${CURRENT_VERSION}" ]; then "${DEVELOPER_DIR}/usr/bin/xcodebuild" -runFirstLaunch; fi\n'
            f'exec "{fw}/Resources/bin/devicectl" "$@"\n')
        (xcode / "usr/bin/devicectl").chmod(0o755)
        bindir = self.root / "fakebin"; bindir.mkdir()
        (bindir / "xcrun").write_text('#!/bin/sh\nt=$1; shift; exec "$DEVELOPER_DIR/usr/bin/$t" "$@"\n'); (bindir / "xcrun").chmod(0o755)
        # 包装脚本用 /bin/sh，不读跑测人的 ~/.zshenv（11-28 zsh 版夹具被其中 export 的 DEVELOPER_DIR 换成真 Xcode，自证红、还真调了一次 xcodebuild -runFirstLaunch）
        env = dict(self.c.env(), PATH=f"{bindir}:/usr/bin:/bin", DEVELOPER_DIR=str(xcode))
        # 夹具自证：经 xcrun 走 Xcode 包装脚本（旧代码的路）确实会调 -runFirstLaunch
        subprocess.run(["xcrun", "devicectl", "list", "devices", "--json-output", str(self.root / "probe.json")], env=env, capture_output=True, timeout=20)
        self.assertEqual((self.root / "xcodebuild-called").read_text().split(), ["-runFirstLaunch"])
        (self.root / "xcodebuild-called").unlink()
        with patch.object(diag, "COREDEVICE", fw), patch.object(self.c, "env", return_value=env):
            rc, data, _ = diag.devicectl(self.c, "list", "devices", timeout=10)
        self.assertEqual((rc, data), (0, {"result": {"devices": []}}))
        self.assertFalse((self.root / "xcodebuild-called").exists())


    def test_devicectl_reports_full_disk(self):
        # 玩家 Mac 磁盘满（截图 [Errno 28]）：结果文件建不出 → 不再冒 OSError；devicectl 自己报没空间 → 不再混成「问不出设备」。
        #   两种都回 DEVICECTL_NOSPACE（28），调用方据此说「Mac 空间不够」；别的失败照旧原样返回退出码
        import errno, tempfile
        import diag
        fw = self.root / "CoreDevice"; (fw / "Resources/bin").mkdir(parents=True)
        tool = fw / "Resources/bin/devicectl"
        tool.write_text('#!/bin/sh\necho "$DCTL_ERR" >&2\nexit "$DCTL_RC"\n'); tool.chmod(0o755)
        def full(*a, **k): raise OSError(errno.ENOSPC, "No space left on device")
        with patch.object(diag, "COREDEVICE", fw), patch.object(tempfile, "NamedTemporaryFile", full):
            rc, data, err = diag.devicectl(self.c, "device", "info", "apps", timeout=10)
        self.assertEqual((rc, data), (28, {})); self.assertIn("磁盘满", err)
        for msg, want in (("ERROR: The operation couldn’t be completed. No space left on device (NSPOSIXErrorDomain error 28.)", 28),
                          ("ERROR: Error Domain=NSCocoaErrorDomain Code=640 \"There isn’t enough space\"", 28),
                          ("ERROR: The device has not been unlocked recently", 1)):
            env = dict(self.c.env(), DCTL_ERR=msg, DCTL_RC="1")
            with patch.object(diag, "COREDEVICE", fw), patch.object(self.c, "env", return_value=env):
                rc, _, err = diag.devicectl(self.c, "device", "info", "apps", timeout=10)
            self.assertEqual(rc, want, msg); self.assertEqual(err, msg)


if __name__ == "__main__":
    unittest.main()
