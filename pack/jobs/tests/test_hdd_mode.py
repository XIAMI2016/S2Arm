# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""外接机械盘模式：期望手写。关着不改路数、不记账；打开后扫描 1 路、直连上限公式、同卷额度、取消能停等。"""
import os
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
import hdd_mode


class HddMode(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.lib = self.tmp / "lib"
        self.lib.mkdir()
        self.private = self.tmp / "private"
        self.private.mkdir()
        self._saved = {k: os.environ.get(k) for k in list(os.environ) if k.startswith("S2A_HDD_")}

    def tearDown(self):
        for k in list(os.environ):
            if k.startswith("S2A_HDD_"):
                os.environ.pop(k, None)
        for k, v in self._saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v

    def test_off_leaves_env_and_workers(self):
        env = hdd_mode.apply_env(self.lib, self.private, {"PATH": "x"})
        self.assertNotIn("S2A_HDD_MODE", env)
        self.assertEqual(hdd_mode.scan_workers(8), 8)
        self.assertEqual(hdd_mode.charge("read", 4096), 0)

    def test_on_sets_trial_params(self):
        hdd_mode.set_enabled(self.lib, True)
        env = hdd_mode.apply_env(self.lib, self.private, {})
        self.assertEqual(env["S2A_HDD_MODE"], "1")
        self.assertEqual(env["S2A_HDD_SCAN_J"], "1")
        self.assertEqual(env["S2A_HDD_DIRECT_CAP"], "2")
        self.assertEqual(int(env["S2A_HDD_READ_BPS"]), 30 * 1024 * 1024)
        self.assertEqual(int(env["S2A_HDD_WRITE_BPS"]), 20 * 1024 * 1024)
        os.environ.update(env)
        self.assertEqual(hdd_mode.scan_workers(8), 1)
        self.assertIn("未限流：nx_unpack", hdd_mode.params_line(env))

    def test_direct_cap_is_min_of_memory_budget_and_two(self):
        # 期望不跑 cores.sh：内存算出 8 时模式上限 2；内存算出 1 时仍是 1
        self.assertEqual(min(8, hdd_mode.DIRECT_CAP), 2)
        self.assertEqual(min(1, hdd_mode.DIRECT_CAP), 1)

    def test_shared_bucket_two_clients(self):
        hdd_mode.set_enabled(self.lib, True)
        env = hdd_mode.apply_env(self.lib, self.private, {})
        os.environ.update(env)
        # 桶容量 30 MiB。先取走一整桶，下一次 1 MiB 必须等到补额
        hdd_mode.charge("read", 30 * 1024 * 1024)
        t0 = time.monotonic()
        hdd_mode.charge("read", 1 * 1024 * 1024)
        waited = time.monotonic() - t0
        self.assertGreaterEqual(waited, 0.02)

    def test_cancel_aborts_wait(self):
        hdd_mode.set_enabled(self.lib, True)
        env = hdd_mode.apply_env(self.lib, self.private, {})
        os.environ.update(env)
        hdd_mode.charge("read", 30 * 1024 * 1024)
        err = []

        def waiter():
            try:
                hdd_mode.charge("read", 8 * 1024 * 1024)
            except hdd_mode.CancelledWait as e:
                err.append(e)

        th = threading.Thread(target=waiter)
        th.start()
        time.sleep(0.05)
        hdd_mode.request_cancel(self.private)
        th.join(2)
        self.assertFalse(th.is_alive())
        self.assertEqual(len(err), 1)

    def test_cores_caps_direct_only_when_on(self):
        cores = Path(__file__).resolve().parents[3] / "tools" / "cores.sh"
        script = f"source '{cores}'; s2a_cores >/dev/null; echo $S2A_DIRECT_J/$S2A_CPU_BAKE"
        base = {"S2A_NCPU": "8", "S2A_MEM_TOTAL_GB": "8", "S2A_MEM_AVAIL_MB": "1048576",
                "S2A_CORES_QUIET": "1", "S2A_LANE_DIR": str(self.tmp / "lanes"),
                "S2A_DIRECT_METAL_PEAK_MB": "1065", "S2A_DIRECT_METAL_P90_MB": "420",
                "PATH": os.environ.get("PATH", "/usr/bin:/bin")}
        off = subprocess.check_output(["bash", "-c", script], env=base, text=True).strip()
        # 期望手算，同 tests/cores_lanes_test.sh ⑫：8 GB / 8 核 → 直连 8、重活 4
        self.assertEqual(off, "8/4")
        on_env = dict(base, S2A_HDD_MODE="1", S2A_HDD_DIRECT_CAP="2")
        on = subprocess.check_output(["bash", "-c", script], env=on_env, text=True).strip()
        self.assertEqual(on, "2/4")
        low = dict(on_env, S2A_MEM_TOTAL_GB="4")
        # 4 GB / 8 核内存只够直连 1 路，模式上限 2 不把它抬高
        self.assertEqual(subprocess.check_output(["bash", "-c", script], env=low, text=True).strip(), "1/2")

    def test_off_removes_marker(self):
        hdd_mode.set_enabled(self.lib, True)
        self.assertTrue(hdd_mode.enabled_for(self.lib))
        hdd_mode.set_enabled(self.lib, False)
        self.assertFalse(hdd_mode.enabled_for(self.lib))
        self.assertFalse(hdd_mode.marker_path(self.lib).exists())

    def test_job_without_on_reports_and_keeps_marker(self):
        # 期望手写：请求不带 on 只回报当前开关，不改文件。界面打开设置页时读这一下。
        hdd_mode.set_enabled(self.lib, True)

        class Ctx:
            library = self.lib
            private = self.private
            r = {}

        result = hdd_mode.job(Ctx())
        self.assertTrue(result["hddMode"])
        self.assertTrue(hdd_mode.enabled_for(self.lib))
        self.assertTrue(hdd_mode.marker_path(self.lib).exists())


if __name__ == "__main__":
    unittest.main()
