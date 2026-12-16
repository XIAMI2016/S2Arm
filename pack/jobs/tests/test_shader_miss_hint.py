# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""0.6.0 着色器覆盖度并进「建议重新出包」（pack/jobs/host_update.py shader_hint / built_older / update_hints / phone_overview；install.pull_shader_counts）。
游戏库与设备记录是真的（library.setup + layout），当前启动器版本用替身给定（0.6.0），期望按写进去的计数与 builtBy 手写。"""
import json
import sys
import types
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import core  # noqa: E402
import host_update  # noqa: E402
import install  # noqa: E402
import layout  # noqa: E402
import program_pack  # noqa: E402
import rewrite_refresh  # noqa: E402
import tests.test_jobs as tj  # noqa: E402
from tests.jobcase import ios_fixture  # noqa: E402

A, B = "0100000000010000", "0100000000020000"
OK = dict(rewriterId="RID", hostAbi=2, dmshChain="chain1", libGen=host_update.LIB_GEN)


class ShaderMissHint(unittest.TestCase):
    setUp = tj.JobsTests.setUp; tearDown = tj.JobsTests.tearDown

    def fixture(self):
        ios_fixture(self.c, A, compat=dict(OK, builtBy=dict(version="0.5.4")))   # 旧版打的
        ios_fixture(self.c, B, compat=dict(OK, builtBy=dict(version="0.6.0")))   # 当前版打的
        self.c.catalog = lambda: {"games": [{"id": A, "name": "甲"}, {"id": B, "name": "乙"}]}

    def run_hints(self, version="0.6.0"):
        with patch.object(core, "release_version", lambda e: version), \
                patch.object(rewrite_refresh, "rewriter_id", lambda c: "RID"), patch.object(host_update, "engine_compat", lambda c: dict(hostAbi=2, dmshChain="chain1")), \
                patch.object(host_update, "ios_direct_lib", lambda c, g: True):
            return {g["gameId"]: g["reasons"] for g in host_update.update_hints(self.c)["games"]}

    def test_counts_and_build_version(self):
        self.fixture()
        self.assertEqual(self.run_hints(), {}, "没有现场翻译计数：不标")
        layout.save_device(self.c, "PHONE-1", dict(shaderFallback={A: dict(count=12), B: dict(count=40)}))
        self.assertEqual(self.run_hints(), {A: ["shaderMiss"]}, "A 旧包且有计数 → 标；B 已是当前版打的 → 重出也没用，不标")

    def test_runtime_only_gap_from_older_build(self):
        """#2158：旧版出包时抽取缺口留下的空直连库（shaders/direct/runtime_only.txt，离线 0 支）→ shaderGap；本版出的空库不标（本版重抽也是 0 支，标了点不掉）；
        有库的旧包不因它标。反证（手跑核过）：去掉 ios_lib_reasons 里 shaderGap 那两行 → A 不标、本例红"""
        self.fixture()
        C = "0100000000030000"
        _, pc = ios_fixture(self.c, C, compat=dict(OK, builtBy=dict(version="0.5.4")))   # 旧版打的、有库
        self.c.catalog = lambda: {"games": [{"id": g, "name": g} for g in (A, B, C)]}
        for g in (A, B):
            gap = Path(layout.ios_pack(self.c, g)) / "shaders/direct"; gap.mkdir(parents=True, exist_ok=True)
            (gap / "runtime_only.txt").write_text("本款离线直连库为空（离线 0 支），运行时首遇现编\n直连库失败：Unreal 着色器存档抽不出\n")
        self.assertEqual(self.run_hints(), {A: ["shaderGap"]}, "A 旧版空库 → 标；B 本版空库、C 旧版有库 → 不标")

    def test_lost_extraction_from_older_build(self):
        """12-13：0.8.0–0.8.2 在 Windows 上出的包，S2Arm 抽取整步作废、库里只有直连抽取的几支（随包 direct_lib.json：direct 3、s2arm 0）→ 标「重新出包」；
        两路都有的、本版出的、没有计数的 → 不标。计数照实测的坏包 / 好包手写。
        12-14：记着 0.8.3 的也可能是残缺库（0.8.3 更新时换上了旧版缓存里的那份），到 0.8.4 要标；0.8.4 重编后仍是 0 支的（本来就没有）→ 不再标"""
        C, D = "0100000000030000", "0100000000040000"
        for g, v in ((A, "0.8.2"), (B, "0.8.3"), (C, "0.8.2"), (D, "0.8.0")): ios_fixture(self.c, g, compat=dict(OK, builtBy=dict(version=v)))
        self.c.catalog = lambda: {"games": [{"id": g, "name": g} for g in (A, B, C, D)]}
        for g, n in ((A, 0), (B, 0), (C, 115)):
            d = Path(layout.ios_pack(self.c, g)) / "shaders/direct"; d.mkdir(parents=True, exist_ok=True)
            (d / "direct_lib.json").write_text(json.dumps(dict(built=3, merge=dict(direct=3, s2arm=n))))
        with patch.object(host_update, "WINDOWS", True):
            self.assertEqual(self.run_hints("0.8.3"), {A: ["shaderGap"]})
            self.assertEqual(self.run_hints("0.8.4"), {A: ["shaderGap"], B: ["shaderGap"]}, "记着 0.8.3 的残缺库：0.8.4 要再提示一次")
            ios_fixture(self.c, B, compat=dict(OK, builtBy=dict(version="0.8.4")))
            self.assertEqual(self.run_hints("0.8.5"), {A: ["shaderGap"]}, "0.8.4 已重编过、仍是 0 支：那就是正常包，以后都不标")
        with patch.object(host_update, "WINDOWS", False):
            self.assertEqual(self.run_hints("0.8.3"), {}, "同样的计数，不是 Windows → 不标：那里 S2Arm 抽取本来就是 0 支的款是正常包")

    def test_no_built_by_counts_as_old(self):
        ios_fixture(self.c, A, compat=OK)   # 这条判据之前出的包：没有 builtBy
        self.c.catalog = lambda: {"games": [{"id": A, "name": "甲"}]}
        layout.save_device(self.c, "PHONE-1", dict(shaderFallback={A: dict(count=1)}))
        self.assertEqual(self.run_hints(), {A: ["shaderMiss"]})

    def test_mac_counter_from_library_temp(self):
        self.fixture()
        mac = layout.image_mac(self.c, B); mac.mkdir(parents=True, exist_ok=True)
        (mac / "manifest.json").write_text(json.dumps(dict(builtBy=dict(version="0.5.0"), libGen=host_update.LIB_GEN)))
        t = Path(self.c.library) / "temp" / B; t.mkdir(parents=True)
        (t / host_update.SHADER_FALLBACK).write_text(json.dumps(dict(count=5, at=1, app="0.5.0")))
        self.assertEqual(self.run_hints(), {B: ["shaderMiss"]}, "Mac 局现场翻译过、Mac 运行版本是旧版打的 → 标")

    def test_mac_only_game_gets_no_phone_hint(self):
        """#1712：只在 Mac 出包、从没打过 iPhone 包的款（没有 game.json ios 记录）——「更新这款」是推到 iPhone，不该弹。
        即使 Mac 运行版本是旧代数、旧版打的、Mac 局现场翻译过，也不标"""
        self.c.catalog = lambda: {"games": [{"id": A, "name": "甲"}]}
        mac = layout.image_mac(self.c, A); mac.mkdir(parents=True, exist_ok=True)
        (mac / "manifest.json").write_text(json.dumps(dict(builtBy=dict(version="0.5.0"), libGen=0)))
        t = Path(self.c.library) / "temp" / A; t.mkdir(parents=True)
        (t / host_update.SHADER_FALLBACK).write_text(json.dumps(dict(count=5, at=1, app="0.5.0")))
        self.assertEqual(layout.program_info(self.c, A), {}, "前提：这款没有 iPhone 程序记录")
        self.assertEqual(self.run_hints(), {}, "没推过手机的款不弹手机提示")

    def test_overview_uses_this_phone_count(self):
        self.fixture()
        layout.save_device(self.c, "PHONE-1", dict(shellId="S", games={A: dict(program=dict(sha="s", host_abi=2, rewriter_id="RID"), pack="P")},
                                                   shaderFallback={A: dict(count=3)}))
        layout.save_device(self.c, "PHONE-2", dict(shellId="S", games={A: dict(program=dict(sha="s", host_abi=2, rewriter_id="RID"), pack="P")}))
        with patch.object(core, "release_version", lambda e: "0.6.0"), \
                patch.object(rewrite_refresh, "rewriter_id", lambda c: "RID"), patch.object(host_update, "engine_compat", lambda c: dict(hostAbi=2, dmshChain="chain1")), \
                patch.object(host_update, "ios_direct_lib", lambda c, g: True):
            ph = {p["device"]: {g["gameId"]: g for g in p["games"]} for p in host_update.phone_overview(self.c)["phones"]}
        self.assertEqual(ph["PHONE-1"][A], dict(gameId=A, state="suggested", reasons=["shaderMiss"]))
        self.assertEqual(ph["PHONE-2"][A]["state"], "latest", "另一台没现场翻译过：不标")

    def test_built_by_written_at_pack_time(self):
        with patch.object(core, "release_version", lambda e: "0.6.0"), patch.object(core, "display_version", lambda e: "v0.6.0"):
            self.assertEqual(host_update.built_by(self.c), dict(version="0.6.0", display="v0.6.0"))

    def test_pull_counts_from_phone(self):
        files = {f"{install.game_docs(A)}/{host_update.SHADER_FALLBACK}": json.dumps(dict(count=7, at=9, app="0.6.0")).encode()}
        class Cl:
            def get(self, rel, dst):
                if rel in files:
                    Path(dst).write_bytes(files[rel]); return True
                return False
        ph = types.SimpleNamespace(key="PHONE-1", client=lambda w: Cl())
        with patch.object(install, "trace", lambda *a, **k: None):
            got = install.pull_shader_counts(self.c, ph, [A.lower(), B])
        self.assertEqual(got, {A: dict(count=7, at=9, app="0.6.0")}, "手机上没有的款不记")
        self.assertEqual(layout.load_device(self.c, "PHONE-1")["shaderFallback"], {A: dict(count=7, at=9, app="0.6.0")})


if __name__ == "__main__":
    unittest.main()
