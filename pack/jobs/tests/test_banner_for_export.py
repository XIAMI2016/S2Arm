"""出包前补横图（#2913，library.banner_for_export）：横图是导入后后台抓的，导入后马上出包会赶在它前面、包里永远是方图标。
出包前这款缺横图、商店也没给过定论时：后台那一轮在查就等它（store-meta 锁，有上限），还缺就当场抓这一款；
等不到 / 商店 7 天内给过「没有」/ 已有横图 / 关了联网，都不抓、不挡出包。期望按约定手写，不调被测函数求期望。"""
import os
from pathlib import Path
import threading
import time
from types import SimpleNamespace
import unittest
from unittest import mock

from jobcase import JobCase

import filelock
import layout
import library
from core import atomic

A = "0100AAAA00000000"


class BannerForExport(JobCase):
    def setUp(self):
        super().setUp()
        self.calls = []
        self.dir = layout.game_dir(self.c, A)

    def catalog(self, **extra):
        atomic(self.c.library / "catalog.json", dict(schema=1, games=[dict(id=A, name="Alpha", **extra)]))

    def fetch(self, ok=True):
        def fetch_banner(gid, dest):
            self.calls.append(gid)
            if ok:
                Path(dest).write_bytes(b"store-jpg")
            return ok, ""
        return SimpleNamespace(fetch_banner=fetch_banner, store_name=lambda gid: "Alpha", settled=lambda gid: True)

    def run_it(self, fetch, wait=5.0, env="1"):
        with mock.patch.object(library, "engine_tool", lambda c, name: fetch), mock.patch.dict(os.environ, {"S2A_BANNER_FETCH": env}):
            return library.banner_for_export(self.c, A, wait=wait)

    def test_missing_and_unsettled_fetches_now(self):
        # 导入后马上出包、后台还没抓到：当场抓这一款，返回写进这款文件夹的横图
        self.catalog()
        got = self.run_it(self.fetch())
        self.assertEqual(self.calls, [A])
        self.assertEqual(got, self.dir / "banner.jpg")
        self.assertEqual(got.read_bytes(), b"store-jpg")

    def test_waits_for_background_round(self):
        # 后台那一轮正拿着 store-meta 锁在查：等它放锁，它写好的横图直接用，不再抓
        self.catalog()
        held, release = threading.Event(), threading.Event()
        def background():
            with filelock.held(self.c.library / ".store-meta.lock", holder=dict(taskId="store-meta", pid=os.getpid())):
                held.set()
                time.sleep(0.5)
                (self.dir / "banner.jpg").write_bytes(b"bg-jpg")
                c = library.read(self.c.library / "catalog.json", {})
                c["games"][0].update(storeSettled=time.time(), storeLogic=library.STORE_LOGIC, englishName="Alpha")
                atomic(self.c.library / "catalog.json", c)
        t = threading.Thread(target=background); t.start(); held.wait(5)
        got = self.run_it(self.fetch())
        t.join()
        self.assertEqual(self.calls, [], "后台已抓到还又抓了一次")
        self.assertEqual(got.read_bytes(), b"bg-jpg")

    def test_lock_timeout_exports_without_banner(self):
        # 后台迟迟不放锁：等到上限就照出（返回 None、不抛），不挡出包
        self.catalog()
        held, done = threading.Event(), threading.Event()
        def background():
            with filelock.held(self.c.library / ".store-meta.lock", holder=dict(taskId="store-meta", pid=os.getpid())):
                held.set(); done.wait(10)
        t = threading.Thread(target=background); t.start(); held.wait(5)
        t0 = time.monotonic()
        try:
            got = self.run_it(self.fetch(), wait=0.5)
        finally:
            done.set(); t.join()
        self.assertIsNone(got)
        self.assertEqual(self.calls, [])
        self.assertLess(time.monotonic() - t0, 4.0)

    def test_settled_recently_does_not_fetch(self):
        # 商店 7 天内给过定论（这款没有横图）：不再联网，出包不变慢
        self.catalog(storeSettled=time.time() - 60, storeLogic=library.STORE_LOGIC, englishName="Alpha")
        self.assertIsNone(self.run_it(self.fetch()))
        self.assertEqual(self.calls, [])

    def test_settled_does_not_wait_for_busy_lock(self):
        # 商店给过定论、后台正在查别的款（锁被占）：这款不用等那把锁，出包当场往下走
        self.catalog(storeSettled=time.time() - 60, storeLogic=library.STORE_LOGIC, englishName="Alpha")
        held, done = threading.Event(), threading.Event()
        def background():
            with filelock.held(self.c.library / ".store-meta.lock", holder=dict(taskId="store-meta", pid=os.getpid())):
                held.set(); done.wait(10)
        t = threading.Thread(target=background); t.start(); held.wait(5)
        t0 = time.monotonic()
        try:
            got = self.run_it(self.fetch(), wait=3.0)
        finally:
            done.set(); t.join()
        self.assertIsNone(got)
        self.assertLess(time.monotonic() - t0, 1.0, "定论过的款还在等后台的锁")

    def test_existing_banner_no_fetch(self):
        self.catalog()
        (self.dir / "banner.jpg").write_bytes(b"old")
        self.assertEqual(self.run_it(self.fetch()).read_bytes(), b"old")
        self.assertEqual(self.calls, [])

    def test_fetch_disabled(self):
        self.catalog()
        self.assertIsNone(self.run_it(self.fetch(), env="0"))
        self.assertEqual(self.calls, [])

    def test_store_has_none_exports_without(self):
        # 当场抓也没有（断网 / 商店没有）：照出
        self.catalog()
        self.assertIsNone(self.run_it(self.fetch(ok=False)))
        self.assertEqual(self.calls, [A])


if __name__ == "__main__":
    unittest.main()
