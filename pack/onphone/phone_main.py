# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""手机出包探针的 Python 入口（ios/onphone_probe.m 用嵌入的 CPython 以 Py_BytesMain 跑它；Mac 上同样可跑，用来核 App 资源里那份仓库子集）：
  phone_main.py --log <日志> -- <driver.py 的参数…>
先把标准输出 / 错误改写进 <日志>（手机上进程的 fd 1/2 没人看），打解释器自检（版本、平台、几个要用的扩展模块、lz4 替身解一个已知块），
再把 pyshim（lz4 替身）放到 sys.path 最前、以 __main__ 跑 driver.py。退出码 = driver 的退出码；自检失败 = 3。"""
import faulthandler
import os
from pathlib import Path
import runpy
import sys
import time

HERE = Path(__file__).resolve().parent


def main():
    a = sys.argv[1:]
    if len(a) < 3 or a[0] != "--log" or a[2] != "--":
        print("用法：phone_main.py --log <日志> -- <driver 参数…>", file=sys.stderr)
        return 2
    log = open(a[1], "a", encoding="utf-8", buffering=1)
    sys.stdout = sys.stderr = log
    faulthandler.enable(log)
    t = time.monotonic()
    print(f"== phone_main {time.strftime('%F %T')}：Python {sys.version.split()[0]}，平台 {sys.platform}，executable {sys.executable}，prefix {sys.prefix}", flush=True)
    sys.path.insert(0, str(HERE / "pyshim"))
    sys.path.insert(1, str(HERE.parent.parent))
    try:
        import concurrent.futures, ctypes, hashlib, json, plistlib, struct, zlib  # noqa: F401,E401 —— 流水要用的扩展模块都能导入
        import lz4.block
        from pack.onphone import inproc
        print(f"自检：lz4 取的是 {lz4.block.__file__}（应为 pyshim 替身；解压用改写器库里的 LZ4，库路径 driver 加载改写器库时设）", flush=True)
        print(f"自检：zlib {zlib.ZLIB_VERSION}、hashlib sha256 {hashlib.sha256(b'').hexdigest()[:8]}、ctypes 可用；{time.monotonic() - t:.2f} 秒", flush=True)
    except BaseException as e:   # noqa: BLE001 —— 自检失败原样记进日志
        import traceback
        traceback.print_exc()
        print(f"🔴 解释器自检失败：{e!r}", flush=True)
        return 3
    inproc.mark("py:自检完成")
    driver = HERE / "driver.py"
    sys.argv = [str(driver), *a[3:]]
    try:
        runpy.run_path(str(driver), run_name="__main__")
        rc = 0
    except SystemExit as e:
        rc = e.code if isinstance(e.code, int) else (0 if e.code is None else 1)
    print(f"== phone_main 结束：driver 退出码 {rc}", flush=True)
    return rc


if __name__ == "__main__":
    sys.exit(main())
