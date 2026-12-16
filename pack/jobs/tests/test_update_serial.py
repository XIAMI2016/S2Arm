# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""「更新这款」一单一单做（pack/jobs/install.py update_game，12-09 #2875）：Windows 3 分钟点 15 次（9 款）起了 10 个 worker、45 个 python
抢同一个游戏库，metal 排队超过 180 秒整款失败。期望手写：
  ① 同时点 15 次（9 款，其中 6 次是重复点同一款）：同一时刻真正在干活（重编）的只有 1 单（并发上限 1）；
  ② 重复点的 6 次当场失败，原句「这款已在更新中…」，码 library_busy（可重试、可恢复），不起第二单；
  ③ 9 款各更新一次、全部成功（后点的排队，不报库忙）"""
import threading
import time
import unittest
from pathlib import Path
from unittest import mock
import tempfile

from jobcase import fake_context
import install
import host_update

GIDS = ["01000000000%05X" % i for i in range(9)]
CLICKS = GIDS + GIDS[:6]   # 15 次：9 款各一次 + 前 6 款各重复一次


class UpdateSerialTests(unittest.TestCase):
    def test_fifteen_clicks_run_one_at_a_time(self):
        root = Path(tempfile.mkdtemp(prefix="upd."))
        (root / "library").mkdir(parents=True)
        active, peak, ran, lock = [0], [0], [], threading.Lock()
        # 6 次重复点都已当场失败才放第一单做完（12-12 定因门禁机偶发红：机器忙时某次重复点晚到 > 0.15 秒，同款第一单已做完、
        #   这款的锁已放，按产品语义它该当新一单再做一次——ran 里那款出现两次。期望写的是「同时点」，就让 15 次都先到锁前再放行）
        dup_done, nfail = threading.Event(), [0]
        def heavy(c, gid, game_page=False):   # 重编着色器库的替身：记同时在干活的单数
            if not dup_done.wait(30): dup_done.set()   # 等不到就放行、照常判（不叠 9 × 30 秒）
            with lock:
                active[0] += 1; peak[0] = max(peak[0], active[0])
            time.sleep(0.15)
            with lock:
                active[0] -= 1; ran.append(gid)
        results, start = [None] * len(CLICKS), threading.Barrier(len(CLICKS))
        def click(i, gid):
            c = fake_context(root, r=dict(gameId=gid), begin=lambda *a, **k: None)
            start.wait()
            try:
                results[i] = ("ok", install.update_game(c))
            except install.Failure as e:
                results[i] = ("fail", e)
                with lock:
                    nfail[0] += 1
                    if nfail[0] == len(CLICKS) - len(GIDS): dup_done.set()
        with mock.patch.object(install, "ios_pack", lambda c, g: Path("/p")), mock.patch.object(install, "refresh_local", heavy), \
                mock.patch.object(install, "update_mac_lib", lambda c, g: None), mock.patch.object(host_update, "game_reasons", lambda c, g: []):
            ts = [threading.Thread(target=click, args=(i, g)) for i, g in enumerate(CLICKS)]
            for t in ts: t.start()
            for t in ts: t.join(60)
        oks = [r for r in results if r and r[0] == "ok"]
        fails = [r[1] for r in results if r and r[0] == "fail"]
        self.assertEqual(peak[0], 1, "同一时刻只有 1 单在重编")
        self.assertEqual(sorted(ran), sorted(GIDS), "9 款各更新一次")
        self.assertEqual(len(oks), 9)
        self.assertEqual(len(fails), 6, "重复点的 6 次当场失败")
        for e in fails:
            self.assertEqual(str(e), "这款已在更新中：等它做完就好，不用再点。")
            self.assertEqual(getattr(e, "code", None), "library_busy")


    def test_update_selected_without_device_updates_on_computer(self):
        # 12-09 #2875：「更新所选」设备没连上原先整单失败（device_not_connected）。期望手写：
        #   设备没连上 → 所选 2 款各在电脑上更新一次（顺序同所选）、作业成功、local = True，一条黄字 device_offline_local 写「所选 2 款」；
        #   续推（resume）照旧要设备、照报原码；多台没选哪台（device_required）不是「没连上」，照报
        root = Path(tempfile.mkdtemp(prefix="upd."))
        (root / "library").mkdir(parents=True)
        done = []
        def offline(c):
            raise install.Failure("这台电脑的设备服务里没看到 iPhone / iPad", code="device_not_connected")
        with mock.patch.object(install, "ios_pack", lambda c, g: Path("/p")), mock.patch.object(install, "chosen_layout", lambda c, g: "container"), \
                mock.patch.object(install, "push_phone", offline), mock.patch.object(install, "packer_phone_lock", lambda c: __import__("contextlib").nullcontext()), \
                mock.patch.object(install, "refresh_local", lambda c, g, game_page=False: done.append(g)), mock.patch.object(install, "update_mac_lib", lambda c, g: None):
            c = fake_context(root, r=dict(gameIds=[GIDS[1].lower(), GIDS[0]], device="UDID1"), begin=lambda *a, **k: None)
            r = install.push_selected(c)
            self.assertEqual(done, [GIDS[1], GIDS[0]])
            self.assertEqual(r["local"], True)
            self.assertEqual([r_["gameId"] for r_ in r["games"] if r_["ok"]], [GIDS[1], GIDS[0]])
            offs = [d for d in c.diagnostics if d["code"] == "device_offline_local"]
            self.assertEqual(len(offs), 1)
            self.assertEqual(offs[0]["severity"], "warning")
            self.assertIn("所选 2 款已在电脑上更新好", offs[0]["message"])
            c2 = fake_context(root, r=dict(resume=True, device="UDID1"), begin=lambda *a, **k: None)
            (c2.private).mkdir(parents=True, exist_ok=True)
            (c2.private / install.PUSH_SELECTED).write_text('{"games": ["%s"], "done": [], "device": "UDID1"}' % GIDS[0])
            with self.assertRaises(install.Failure) as e:
                install.push_selected(c2)
            self.assertEqual(e.exception.code, "device_not_connected", "续推照旧要设备")
        def many(c):
            raise install.Failure("连着好几台", code="device_required")
        with mock.patch.object(install, "chosen_layout", lambda c, g: "container"), mock.patch.object(install, "push_phone", many), \
                mock.patch.object(install, "packer_phone_lock", lambda c: __import__("contextlib").nullcontext()):
            with self.assertRaises(install.Failure) as e:
                install.push_selected(fake_context(root, r=dict(gameIds=[GIDS[0]]), begin=lambda *a, **k: None))
            self.assertEqual(e.exception.code, "device_required")


if __name__ == "__main__":
    unittest.main()
