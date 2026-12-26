#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""外接机械盘模式：默认关。开关在游戏库旁的 .s2arm-hdd-mode，逻辑都在本文件。

打开后：散文件扫描 1 路；直连库编译不超过 2 路且仍受 cores.sh 的内存上限；
同一卷上的任务共享读 30 MiB/s、写 20 MiB/s。关闭或没有开关文件时，本模块的
charge / scan_workers 直接返回，调用方的原调度不变。
nx_unpack 自己读写，本模块管不到，任务启动时会标明未限流。
"""
from __future__ import annotations

import json
import os
from pathlib import Path
import plistlib
import subprocess
import sys
import time

MARKER = ".s2arm-hdd-mode"
READ_BPS = 30 * 1024 * 1024
WRITE_BPS = 20 * 1024 * 1024
SCAN_WORKERS = 1
DIRECT_CAP = 2
UNTHROTTLED = ("nx_unpack", "dsh", "metal")


class CancelledWait(Exception):
    """等额度时任务被取消。"""


def marker_path(library):
    return Path(library) / MARKER


def enabled_for(library):
    try:
        text = marker_path(library).read_text(encoding="utf-8").strip().splitlines()
    except OSError:
        return False
    return bool(text) and text[0].strip() == "on"


def set_enabled(library, on):
    path = marker_path(library)
    if on:
        path.write_text("on\n", encoding="utf-8")
    elif path.exists():
        path.unlink()
    return enabled_for(library)


def volume_id(path):
    """卷标识：macOS 用 VolumeUUID，读不到就用设备号。同一块盘上的路径得到同一个值。"""
    path = Path(path)
    probe = path if path.exists() else path.parent
    if sys.platform == "darwin":
        try:
            raw = subprocess.run(["/usr/sbin/diskutil", "info", "-plist", str(probe)],
                                 capture_output=True, timeout=10, check=False).stdout
            info = plistlib.loads(raw) if raw else {}
            uid = info.get("VolumeUUID") or info.get("DiskUUID")
            if uid:
                return str(uid)
        except (OSError, subprocess.TimeoutExpired, plistlib.InvalidFileException):
            pass
    try:
        return "dev-" + str(os.stat(probe).st_dev)
    except OSError:
        return "dev-unknown"


def apply_env(library, private, env):
    """作业 env() 清掉外部 S2A_* 之后调用。模式关着时不写任何变量。"""
    if not enabled_for(library):
        return env
    # 额度按库目录共享：同一库上的并发作业写同一份状态。取消文件仍在本作业 private，互不影响
    state = Path(library) / ".s2arm-hdd-state"
    state.mkdir(parents=True, exist_ok=True)
    cancel_dir = Path(private) / "hdd-mode"
    cancel_dir.mkdir(parents=True, exist_ok=True)
    env["S2A_HDD_MODE"] = "1"
    env["S2A_HDD_SCAN_J"] = str(SCAN_WORKERS)
    env["S2A_HDD_DIRECT_CAP"] = str(DIRECT_CAP)
    env["S2A_HDD_READ_BPS"] = str(READ_BPS)
    env["S2A_HDD_WRITE_BPS"] = str(WRITE_BPS)
    env["S2A_HDD_VOLUME"] = volume_id(library)
    env["S2A_HDD_STATE"] = str(state)
    env["S2A_HDD_CANCEL"] = str(cancel_dir / "cancel")
    shown = cancel_dir / "shown"
    if not shown.exists():
        shown.write_text("1\n", encoding="utf-8")
        print(params_line(env), file=sys.stderr)
    return env


def params_line(env=None):
    env = os.environ if env is None else env
    if env.get("S2A_HDD_MODE") != "1":
        return ""
    return ("外接机械盘模式：开；散文件扫描 {scan} 路；直连库最多 {direct} 路（仍受内存上限）；"
            "读 {read} MiB/s、写 {write} MiB/s；卷 {vol}；未限流：{skip}").format(
        scan=env.get("S2A_HDD_SCAN_J", SCAN_WORKERS),
        direct=env.get("S2A_HDD_DIRECT_CAP", DIRECT_CAP),
        read=int(env.get("S2A_HDD_READ_BPS", READ_BPS)) // (1024 * 1024),
        write=int(env.get("S2A_HDD_WRITE_BPS", WRITE_BPS)) // (1024 * 1024),
        vol=env.get("S2A_HDD_VOLUME", "?"),
        skip="、".join(UNTHROTTLED))


def scan_workers(default):
    if os.environ.get("S2A_HDD_MODE") == "1":
        return SCAN_WORKERS
    return default


def _cancelled():
    path = os.environ.get("S2A_HDD_CANCEL")
    return bool(path) and os.path.exists(path)


def request_cancel(private):
    state = Path(private) / "hdd-mode"
    state.mkdir(parents=True, exist_ok=True)
    (state / "cancel").write_text("1\n", encoding="utf-8")


def clear_cancel(private):
    path = Path(private) / "hdd-mode" / "cancel"
    try:
        path.unlink()
    except OSError:
        pass


def charge(kind, nbytes, path=None):
    """分块读写前申请额度。模式关着立即返回。path 只用于确认，额度按环境里的卷算。"""
    if os.environ.get("S2A_HDD_MODE") != "1" or nbytes <= 0:
        return 0
    rate = int(os.environ["S2A_HDD_READ_BPS"] if kind == "read" else os.environ["S2A_HDD_WRITE_BPS"])
    state = Path(os.environ["S2A_HDD_STATE"])
    vol = os.environ.get("S2A_HDD_VOLUME") or "dev-unknown"
    waited = _take(state, vol, kind, nbytes, rate)
    _note(state, kind, nbytes, waited)
    return waited


def _take(state, vol, kind, nbytes, rate):
    state.mkdir(parents=True, exist_ok=True)
    lock_path = state / (vol + ".lock")
    data_path = state / (vol + ".json")
    cap = rate  # 桶容量 = 1 秒额度
    waited = 0.0
    while True:
        if _cancelled():
            raise CancelledWait("外接机械盘模式等待额度时任务已取消")
        with open(lock_path, "a+") as lock:
            _flock(lock)
            now = time.monotonic()
            blob = _read_state(data_path)
            slot = blob.setdefault(kind, {"tokens": cap, "t": now})
            elapsed = max(0.0, now - float(slot["t"]))
            tokens = min(cap, float(slot["tokens"]) + elapsed * rate)
            if tokens >= nbytes or nbytes > cap and tokens >= cap:
                take = nbytes if nbytes <= cap else cap
                slot["tokens"] = tokens - take
                slot["t"] = now
                blob[kind] = slot
                _write_state(data_path, blob)
                if nbytes <= cap:
                    return waited
                nbytes -= cap
                continue
            need = (nbytes if nbytes <= cap else cap) - tokens
            slot["tokens"] = tokens
            slot["t"] = now
            blob[kind] = slot
            _write_state(data_path, blob)
        delay = min(0.2, max(0.01, need / rate))
        time.sleep(delay)
        waited += delay


def _flock(fp):
    if os.name == "nt":
        return
    import fcntl
    fcntl.flock(fp.fileno(), fcntl.LOCK_EX)


def _read_state(path):
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}


def _write_state(path, blob):
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(blob), encoding="utf-8")
    os.replace(tmp, path)


def _note(state, kind, nbytes, waited):
    log = state / "io.log"
    with open(log, "a", encoding="utf-8") as out:
        out.write(f"{time.time():.3f}\t{kind}\t{nbytes}\t{waited:.3f}\n")


def copyfileobj(src, dst, length=1024 * 1024):
    """复制分块：模式关着走原来的 shutil.copyfileobj；打开后每块先申请读、写额度。"""
    if os.environ.get("S2A_HDD_MODE") != "1":
        import shutil
        shutil.copyfileobj(src, dst, length)
        return
    while True:
        charge("read", length)
        buf = src.read(length)
        if not buf:
            return
        charge("write", len(buf))
        dst.write(buf)


def note_scan(kind, nbytes, seconds):
    if os.environ.get("S2A_HDD_MODE") != "1":
        return
    state = Path(os.environ["S2A_HDD_STATE"])
    state.mkdir(parents=True, exist_ok=True)
    with open(state / "scan.log", "a", encoding="utf-8") as out:
        out.write(f"{kind}\t{nbytes}\t{seconds:.3f}\n")


def job(c):
    """作业 hddMode：请求带 on 时打开或关闭；不带 on 只回报当前开关，不改文件。只动本库开关文件。"""
    if "on" not in c.r:
        on = enabled_for(c.library)
        return {"hddMode": on, "params": params_line() if on else "外接机械盘模式：关"}
    on = c.r.get("on") is True
    set_enabled(c.library, on)
    line = params_line(apply_env(c.library, c.private, {})) if on else "外接机械盘模式：关"
    print(line, file=sys.stderr)
    return {"hddMode": on, "params": line}


def main(argv):
    if len(argv) == 3 and argv[1] in ("on", "off"):
        set_enabled(argv[2], argv[1] == "on")
        print("on" if enabled_for(argv[2]) else "off")
        return 0
    print("usage: hdd_mode.py on|off <library>", file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
