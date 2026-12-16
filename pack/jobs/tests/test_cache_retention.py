"""Q15: production cleanup on original, non-game directory fixtures."""
import os
os.environ.setdefault("S2A_BANNER_FETCH", "0")   # 同 jobcase.py：作业开始时 layout.ensure 会起脱离作业的商店查询子进程，往 library/ 写；测试收尾删临时目录时它还在写 → Directory not empty（11-10 负载下偶发）
import sys
import tempfile
import unittest
import jobcase  # noqa: E402（作业上下文替身统一工厂 jobcase.fake_context）
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import layout
import library


class CacheRootsTests(unittest.TestCase):
    """trim(cache_roots=…)：缓存根经软链放在别处时，按 private 推的固定布局带链接、整根不扫（unscannedRoots 1、删 0）；
    传真实路径就扫得到，按同一规则回收最冷的、最近 3 款不动。期望手写"""
    def test_symlinked_root_needs_cache_roots(self):
        import os, time
        import cache_retention
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            real = d / 'ext/s2arm_run/cache'
            paths = []
            for i in range(4):
                store = real / f'direct/{i:016X}/store'
                p = store / 'dshb/aa' / ('aa' + 'f' * 62 + '.e')
                p.parent.mkdir(parents=True); p.write_bytes(b'x' * 1000)
                old = time.time() - 7200 - i * 100
                os.utime(p, (old, old)); os.utime(store, (old, old))
                paths.append(p)
            priv = d / 'priv'; (priv / 'run/s2arm').mkdir(parents=True)
            os.symlink(real, priv / 'run/s2arm/cache')
            r = cache_retention.trim(priv, min_free_bytes=1 << 30, free_bytes=lambda: 0)
            self.assertEqual((r['unscannedRoots'] >= 1, r['removedEntries']), (True, 0))   # 带链接：整根不扫
            r = cache_retention.trim(d / 'ext/s2arm_run', min_free_bytes=1 << 30, free_bytes=lambda: (1 << 40) if not paths[3].exists() else 0,
                                     cache_roots=((real / 'direct', 'direct'),))
            self.assertEqual(r['removedEntries'], 1)
            self.assertFalse(paths[3].exists())                 # 最冷的一款回收
            self.assertTrue(all(p.exists() for p in paths[:3]))  # 最近 3 款不动


class CompilerRetentionTests(unittest.TestCase):
    def _preflight_fixture(self, root):
        import os
        import time
        c = jobcase.fake_context(root, private=root / 'private', work_root=root / 'private', library=root / 'library', emit=lambda *a, **k: None, warnings=[],
                                 catalog=lambda: {'games': []})   # 没有别的款留着解包可让
        c.diagnostic = lambda *a, **k: c.warnings.append((a, k))
        c.library.mkdir()
        paths = []
        for i in range(4):
            platform = c.private / f'run/s2arm/cache/direct/{i:016X}/store'
            path = platform / 'dshb/aa' / ('aa' + 'f' * 62 + '.e')
            path.parent.mkdir(parents=True)
            path.write_bytes(b'original synthetic cold payload')
            old = time.time() - 7200 - i * 100
            os.utime(path, (old, old))
            os.utime(platform, (old, old))
            paths.append(path)
        game = {'id': '0000000000000000', 'packages': []}
        return c, paths, game

    def test_preflight_reclaims_fourth_title_to_actual_need(self):
        from unittest.mock import patch
        import cache_retention
        with tempfile.TemporaryDirectory() as directory:
            c, paths, game = self._preflight_fixture(Path(directory))
            def usage(path):
                return SimpleNamespace(free=(12 if paths[3].exists() else 30) << 30)
            with patch.object(library, 'selected_packages', return_value=[{'sha256': 'synthetic', 'size': 4 << 30}]), \
                 patch.object(library, 'volume_format', lambda path: ''), \
                 patch('shutil.disk_usage', side_effect=usage):   # 卷格式固定为读不到：期望按能克隆手算，不随门禁机真实盘（Linux ext4 会多算一份）
                budget = library.check_pack_space(c, game, compiler_policy=cache_retention.retention_policy())
            # 4 GiB × 1.1 × 2（解包 + 单文件镜像）+ 15 GB，独立手算
            self.assertEqual(budget['compilerMinFreeBytes'], (4 << 30) * 11 // 10 + 15_000_000_000)
            self.assertTrue(all(p.exists() for p in paths[:3]))
            self.assertFalse(paths[3].exists())

    def test_preflight_still_full_reports_logical_cache_and_clear_action(self):
        from unittest.mock import patch
        import cache_retention
        from core import Failure
        with tempfile.TemporaryDirectory() as directory:
            c, paths, game = self._preflight_fixture(Path(directory))
            with patch.object(library, 'selected_packages', return_value=[{'sha256': 'synthetic', 'size': 4 << 30}]), \
                 patch('shutil.disk_usage', return_value=SimpleNamespace(free=12 << 30)):
                library.check_pack_space(c, game, compiler_policy=cache_retention.retention_policy())   # 11-14 不许堵门：不拦，只记警告
            [(args, kw)] = c.warnings
            self.assertEqual((kw.get('code'), kw.get('severity')), ('disk_full', 'warning'))
            self.assertNotIn('逻辑字节', args[0])   # 玩家提示不露内部词
            self.assertTrue(all(p.exists() for p in paths[:3]))
            self.assertFalse(paths[3].exists())

    def test_preflight_does_not_evict_for_another_volume(self):
        from unittest.mock import patch
        import cache_retention
        from core import Failure
        with tempfile.TemporaryDirectory() as directory:
            c, paths, game = self._preflight_fixture(Path(directory))
            real_stat = Path.stat
            def stat(path, *args, **kwargs):
                info = real_stat(path, *args, **kwargs)
                if path == c.library:
                    # 只把设备号换成另一个卷，其余照真的：Python 3.12 的 Path.is_dir() 还经 Path.stat() 读 st_mode
                    # （3.13 起不经过），只给 st_dev 的替身在 3.12 上报 AttributeError: no attribute 'st_mode'
                    fields = list(info)
                    fields[2] = info.st_dev + 1   # os.stat_result 次序：st_mode, st_ino, st_dev, …
                    return os.stat_result(fields)
                return info
            budget = {'volumes': [{'role': 'library', 'needBytes': 18 << 30,
                                   'freeBytes': 12 << 30, 'enough': False}]}
            with patch.object(library, 'space_budget', return_value=budget), \
                 patch.object(Path, 'stat', stat), \
                 patch('shutil.disk_usage', return_value=SimpleNamespace(free=1 << 30)):
                library.check_pack_space(c, game, compiler_policy=cache_retention.retention_policy())   # 不拦，只记警告
            self.assertTrue(all(p.exists() for p in paths), 'another volume cannot reclaim this cache volume')

    def test_success_cleanup_keeps_compiler_inputs(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            c = jobcase.fake_context(root, private=root / 'private', work_root=root / 'private', library=root / 'library')
            files = [c.private / 'cache/air/ios/aa' / ('a' * 64 + '.air'),
                     c.private / 'cache/pso/bb' / ('b' * 64 + '.bin'),
                     c.private / 'run/gal_dl_cache/ios/cc' / ('c' * 64 + '.metallib')]
            for p in files:
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(b'original synthetic compiler cache')
            c.library.mkdir()
            scratch = layout.ios_work(c, '0100000000000000') / 'extract/synthetic'   # 这款文件夹的出包工作目录 build/ios
            scratch.parent.mkdir(parents=True)
            scratch.write_bytes(b'discard')
            library.prune_build(c, '0100000000000000')
            self.assertEqual([p.read_bytes() for p in files if p.exists()],
                             [b'original synthetic compiler cache'] * 3)
            self.assertFalse(scratch.exists())

    def test_success_keeps_direct_store_and_removes_only_transients(self):
        # S2Arm 10-31: the direct cache is store/ (shard files) + logs/; the former per-key trees ios/ and mac/ are the old layout, cleared like work/
        with tempfile.TemporaryDirectory() as directory:
            c = jobcase.fake_context(directory, private=Path(directory) / 'private', work_root=Path(directory) / 'private', library=Path(directory) / 'library')
            gid = '0100000000000000'
            direct = c.private / 'run/s2arm/cache/direct' / gid
            kept = [direct / 'store/dshb/aa' / ('aa' + '0' * 62 + '.e'), direct / 'logs/build.log', direct / 'future-format/unknown',
                    direct / ('mac.stage.' + str(__import__('os').getpid())) / 'active']
            gone = [direct / 'work/log', direct / 'merged/pkg/input', direct / 'ios.stage.2147483647/partial',
                    direct / 'ios/b-123456789abc/batch.metallib', direct / 'mac/cas/unity/ios/aa' / ('a' * 64 + '.metallib')]
            for path in kept + gone:
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b'original synthetic payload')
            library.prune_build(c, gid)
            self.assertTrue(all(p.exists() for p in kept))
            self.assertEqual([p.read_bytes() for p in kept], [b'original synthetic payload'] * len(kept))
            self.assertTrue(all(not p.exists() for p in gone))
            library.prune_build(c, gid, retain_compiler=False)
            self.assertFalse(direct.exists(), 'explicit clear preserves full-clear semantics')

    def test_prune_keeps_romfs_store_and_delete_removes_read_only_store(self):
        # 11-03 pack/roots.sh：现行版本的 romfs 指向 roots/.romfs_store/<款>/<身份>（整棵只读）。成功后清理只删旧版本、不删存储；删除游戏能删掉只读存储
        import os
        from unittest.mock import patch
        with tempfile.TemporaryDirectory() as directory:
            c = jobcase.fake_context(directory, private=Path(directory) / 'private', work_root=Path(directory) / 'private', library=Path(directory) / 'library', begin=lambda *a, **k: None)
            gid = '0100000000000000'
            c.library.mkdir()
            roots = layout.ios_work(c, gid) / 'roots'
            ident = roots / '.romfs_store/g/s0-1'
            (ident / 'sub').mkdir(parents=True)
            (ident / 'sub/a.bin').write_bytes(b'original synthetic romfs')
            for name in ('g@new', 'g@old'):
                (roots / name).mkdir()
                (roots / name / 'romfs').symlink_to('../.romfs_store/g/s0-1')
            (roots / 'g@现行').write_text('g@new' + '\n')
            for p in (ident / 'sub/a.bin', ident / 'sub', ident):
                os.chmod(p, 0o555 if p.is_dir() else 0o444)
            pack = layout.image_ios(c, gid) / 'pack'; pack.mkdir(parents=True); (pack / 'manifest.json').write_text('{}')   # 老玩家：有资源包没容器件，现行产物根要留着
            library.prune_build(c, gid)
            self.assertFalse((roots / 'g@old').exists())
            self.assertEqual((roots / 'g@现行').read_text(), 'g@new\n')
            self.assertEqual((roots / 'g@new/romfs/sub/a.bin').read_bytes(), b'original synthetic romfs')
            with patch.object(library, 'game_caches', return_value=[]):
                library._rm(c, c.library, layout.find_game(c, gid))
            self.assertFalse(roots.exists())

    def test_transient_links_cannot_delete_retained_platforms_or_other_title(self):
        from unittest.mock import patch
        for name in ('work', 'merged', 'ios.stage.12345'):
            for destination in ('store', 'logs', '../0100000000000001/store'):
                with self.subTest(name=name, destination=destination), tempfile.TemporaryDirectory() as directory:
                    c = jobcase.fake_context(directory, private=Path(directory) / 'private', work_root=Path(directory) / 'private', library=Path(directory) / 'library')
                    direct = c.private / 'run/s2arm/cache/direct/0100000000000000'
                    direct.mkdir(parents=True)
                    target = direct / destination
                    target.mkdir(parents=True, exist_ok=True)
                    payload = target / 'retained.metallib'
                    payload.write_bytes(b'never delete retained payload')
                    link = direct / name
                    link.symlink_to(destination, target_is_directory=True)
                    # Only mock a nonexistent stage PID; no process is signalled.
                    with patch.object(library.os, 'kill', side_effect=ProcessLookupError):
                        library.prune_build(c, '0100000000000000')
                    self.assertTrue(payload.exists())
                    self.assertEqual(payload.read_bytes(), b'never delete retained payload')
                    self.assertTrue(link.is_symlink())

    def test_link_replacement_after_selection_is_rechecked_at_deletion(self):
        with tempfile.TemporaryDirectory() as directory:
            c = jobcase.fake_context(directory, private=Path(directory) / 'private', work_root=Path(directory) / 'private', library=Path(directory) / 'library')
            direct = c.private / 'run/s2arm/cache/direct/0100000000000000'
            work = direct / 'work'
            work.mkdir(parents=True)
            selected = library.direct_transients(c, direct)
            self.assertIn(work, selected)
            target = direct / 'store'
            target.mkdir()
            payload = target / 'retained.metallib'
            payload.write_bytes(b'keep')
            work.rmdir()
            work.symlink_to('store', target_is_directory=True)
            self.assertFalse(library._rm_direct_transient(c, direct, work))
            self.assertTrue(payload.exists())
            self.assertEqual(payload.read_bytes(), b'keep')
            self.assertTrue(work.is_symlink())


class BudgetTests(unittest.TestCase):
    NOW = 20000

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.private = Path(self.tmp.name) / 'private'

    def put(self, relative, data=b'1234', age=7200):
        import os
        p = self.private / relative
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
        os.utime(p, (self.NOW - age, self.NOW - age))
        return p

    def trim(self, free=0, readings=None, **kwargs):
        from cache_retention import trim
        oracle = iter(readings) if readings is not None else None
        return trim(self.private, min_free_bytes=1, now=self.NOW,
                    free_bytes=(lambda: next(oracle)) if oracle else (lambda: free), **kwargs)

    def test_low_disk_evicts_oldest_and_stops_when_real_free_reaches_floor(self):
        air = self.put('cache/air/ios/aa/' + 'a' * 64 + '.air', age=9000)
        pso = self.put('cache/pso/bb/' + 'b' * 64 + '.bin', age=8000)
        dl = self.put('run/gal_dl_cache/macos/cc/' + 'c' * 64 + '.metallib', age=7000)
        result = self.trim(readings=[0, 1])
        self.assertFalse(air.exists())
        self.assertEqual(pso.read_bytes(), b'1234')
        self.assertEqual(dl.read_bytes(), b'1234')
        self.assertEqual((result['observedBytes'], result['retainedBytes'], result['removedBytes']), (12, 8, 4))
        self.assertEqual((result['removedEntries'], result['pressureRemaining']), (1, False))
        self.assertEqual(self.trim(free=1)['removedEntries'], 0)

    def test_skip_scan_when_free_leaves_everything_and_refreshes_current_title(self):
        # 期望手写（11-16 出包收尾不全量扫）：盘余量 5 ≥ 底线 1 → 不扫（scanned False、字节统计 None）、一个文件都不动、
        #   本款直连仓 store 的修改时间刷成 NOW；盘余量 0 < 底线 → 照旧扫描并删最旧的（同上一条用例）
        gid = '0100000000010000'
        air = self.put('cache/air/ios/aa/' + 'a' * 64 + '.air', age=9000)
        store = self.private / 'run/s2arm/cache/direct' / gid / 'store'
        store.mkdir(parents=True)
        os.utime(store, (self.NOW - 50000, self.NOW - 50000))
        result = self.trim(free=5, current_gid=gid, skip_scan_when_free=True)
        self.assertEqual((result['scanned'], result['observedBytes'], result['retainedBytes'], result['removedEntries']), (False, None, None, 0))
        self.assertEqual((result['accountingComplete'], result['pressureRemaining'], result['freeBytes']), (True, False, 5))
        self.assertTrue(air.exists())
        self.assertEqual(int(store.stat().st_mtime), int(self.NOW))
        low = self.trim(readings=[0, 0, 1], current_gid=gid, skip_scan_when_free=True)   # 快路径先读一次盘余量（0，不够）
        self.assertTrue(low['scanned'])
        self.assertFalse(air.exists())
        self.assertEqual(low['removedEntries'], 1)

    def test_hot_future_temporary_and_unknown_are_retained_above_budget(self):
        files = [self.put('cache/air/ios/aa/' + 'a' * 64 + '.air', age=3599),
                 self.put('cache/pso/bb/' + 'b' * 64 + '.bin', age=-1),
                 self.put('cache/pso/cc/' + 'c' * 64 + '.bin.123.tmp'),
                 self.put('cache/air/future/aa/' + 'a' * 64 + '.air'),
                 self.put('cache/air/ios/ff/' + 'a' * 64 + '.air'),
                 self.put('cache/pso/bb/readme')]
        result = self.trim(0)
        self.assertTrue(all(p.exists() for p in files))
        self.assertEqual(result['removedEntries'], 0)
        self.assertEqual(result['retainedBytes'], 24)

    def test_batch_layouts_are_eligible_but_unrelated_payloads_are_not(self):
        air = self.put('cache/air/ios/uaa/' + 'a' * 64 + '.air')
        dl = self.put('run/gal_dl_cache/macos/bbb/' + 'b' * 64 + '.metallib')
        unknown = self.put('cache/pso/cc/extra/' + 'c' * 64 + '.bin')
        result = self.trim(0)
        self.assertFalse(air.exists())
        self.assertFalse(dl.exists())
        self.assertTrue(unknown.exists())
        self.assertEqual(result['retainedBytes'], 4)

    def test_symlinks_never_followed_or_removed(self):
        outside = Path(self.tmp.name) / 'outside'
        outside.mkdir()
        target = outside / ('a' * 64 + '.air')
        target.write_bytes(b'outside')
        root = self.private / 'cache/air'
        root.mkdir(parents=True)
        (root / 'ios').symlink_to(outside, target_is_directory=True)
        (self.private / 'cache/pso').symlink_to(outside, target_is_directory=True)
        (root / 'link').symlink_to(target)
        self.assertEqual(self.trim(0)['removedEntries'], 0)
        self.assertEqual(target.read_bytes(), b'outside')
        self.assertTrue((root / 'link').is_symlink())

    def test_refresh_between_scan_and_unlink_is_retained(self):
        from unittest.mock import patch
        import os
        p = self.put('cache/pso/aa/' + 'a' * 64 + '.bin')
        real_lstat = Path.lstat
        calls = []
        def refreshing_lstat(path):
            if path == p:
                calls.append(path)
                if len(calls) == 2:
                    os.utime(p, (self.NOW, self.NOW))
            return real_lstat(path)
        with patch.object(Path, 'lstat', refreshing_lstat):
            result = self.trim(0)
        self.assertTrue(p.exists(), 'refreshed completed entry must survive trimming')
        self.assertEqual(p.read_bytes(), b'1234')
        self.assertEqual(p.stat().st_mtime, self.NOW)
        self.assertEqual(result['changedEntries'], 1)
        self.assertEqual(result['removedEntries'], 0)

    def direct(self, gid, kind='unity', key='a', age=7200):   # one entry file of the title's store (C# dsh_batch build: store/dshb/<two hex>/<sha256>.e; kind: what it holds, for the reader)
        import os
        p = self.put('run/s2arm/cache/direct/' + gid + '/store/dshb/' + key * 2 + '/' + key * 64 + '.e', age=age)
        base = self.private / 'run/s2arm/cache/direct' / gid / 'store'
        os.utime(base, (self.NOW - age, self.NOW - age))
        return p

    # ---- 12-11 编译缓存容量预算（维护者定：合计封顶，超了按最久没用整款淘汰；在出的和最近几款不动；盘余量底线照旧兜底）----
    #   P = 一个条目实际占的块（按本机文件系统量，测试环境事实，不调被测实现）；期望全按 P 手算，盘余量一律给足（不走余量那条路）
    def _titles(self, n=5):
        gids = ['01000000000000%02X' % i for i in range(n)]
        files = {g: [self.direct(g, key='a', age=9000 - 200 * i), self.direct(g, key='b', age=9000 - 200 * i)] for i, g in enumerate(gids)}
        import os
        return gids, files, os.stat(files[gids[0]][0]).st_blocks * 512 or os.stat(files[gids[0]][0]).st_size

    def test_budget_evicts_least_recent_title_whole(self):
        # 5 款 × 2 条 = 10P，预算 9P：删 1 条就够，但整款淘汰 → 最久没用那款 2 条都删，剩 8P；别的款不动
        gids, files, P = self._titles()
        result = self.trim(free=1 << 40, budget_bytes=9 * P)
        self.assertFalse(any(p.exists() for p in files[gids[0]]))
        self.assertTrue(all(p.exists() for g in gids[1:] for p in files[g]))
        self.assertEqual((result['removedEntries'], result['physicalBytes'], result['overBudget']), (2, 8 * P, False))

    def test_budget_never_evicts_current_or_recent_titles(self):
        # 预算 1P（远超）：在出的这款（最旧的 gids[0]）与最近用过的凑满 keep_titles=3 款（gids[0]、gids[4]、gids[3]）不动；gids[1]、gids[2] 整款删
        gids, files, P = self._titles()
        result = self.trim(free=1 << 40, budget_bytes=P, current_gid=gids[0], keep_titles=3)
        for g in (gids[0], gids[3], gids[4]):
            self.assertTrue(all(p.exists() for p in files[g]), g)
        for g in (gids[1], gids[2]):
            self.assertFalse(any(p.exists() for p in files[g]), g)
        self.assertEqual((result['removedEntries'], result['overBudget']), (4, True))   # 受保护的 6P 仍超 1P：报超、不再删

    def test_under_budget_and_free_disk_touch_nothing(self):
        gids, files, P = self._titles()
        result = self.trim(free=1 << 40, budget_bytes=100 * P)
        self.assertTrue(all(p.exists() for g in gids for p in files[g]))
        self.assertEqual((result['removedEntries'], result['overBudget']), (0, False))

    def test_end_of_build_skip_scan_respects_budget_marker(self):
        # 出包收尾快路：上次全量扫记下的合计 + 余量（BUDGET_HEADROOM_BYTES）不超预算才不扫；接近 / 超了就照常全量扫、淘汰
        import json
        from cache_retention import BUDGET_HEADROOM_BYTES, TOTAL_MARKER
        gids, files, P = self._titles()
        marker = self.private.joinpath(*TOTAL_MARKER); marker.parent.mkdir(parents=True, exist_ok=True)
        budget = BUDGET_HEADROOM_BYTES + 9 * P
        marker.write_text(json.dumps(dict(retainedBytes=0)))
        quick = self.trim(free=1 << 40, budget_bytes=budget, skip_scan_when_free=True)
        self.assertEqual((quick['scanned'], quick['removedEntries']), (False, 0))
        marker.write_text(json.dumps(dict(retainedBytes=10 * P)))
        full = self.trim(free=1 << 40, budget_bytes=9 * P, skip_scan_when_free=True)
        self.assertEqual((full['scanned'], full['removedEntries']), (True, 2))
        self.assertEqual(json.loads(marker.read_text())['retainedBytes'], 8 * P)   # 扫完记下新的合计

    def test_older_direct_cas_is_eligible_only_beyond_kept_titles(self):
        a = self.direct('0100000000000000', age=9000)
        b = self.direct('0100000000000001', kind='metallib', key='b', age=8000)
        generic = self.put('cache/pso/cc/' + 'c' * 64 + '.bin', age=7000)
        unknown = self.put('run/s2arm/cache/direct/0100000000000000/work/log', data=b'not compiler bytes')
        result = self.trim(readings=[0, 1], keep_titles=1)
        self.assertEqual((result['observedBytes'], result['removedBytes']), (12, 4))
        self.assertFalse(a.exists())
        self.assertTrue(b.exists() and generic.exists() and unknown.exists())

    def test_direct_layout_entries_and_former_shards(self):
        # 11-01: an entry is store/dshb/<its first two hex>/<sha256>.e; a former Python store shard store/<two hex>.pack has no reader and is reclaimable;
        # an entry filed under the wrong subdirectory, or with another name, is not an entry of this producer and stays
        import os
        base = 'run/s2arm/cache/direct/0100000000000000/store/'
        entry = self.put(base + 'dshb/ab/ab' + '0' * 62 + '.e')
        cpso = self.put(base + 'cpso/ab/ab' + '3' * 62 + '.e')   # compute pipeline archive cache (graphics/tools/direct/cs_pipelines.py), same layout
        shard = self.put(base + 'cd.pack')
        misfiled = self.put(base + 'dshb/ef/ab' + '1' * 62 + '.e')
        other = self.put(base + 'dshb/ab/ab' + '2' * 62 + '.metallib')
        os.utime(self.private / base, (1, 1))
        newer = self.direct('0100000000000001', key='c', age=-1)   # the newer title holds the single protected slot
        result = self.trim(0, keep_titles=1)
        self.assertFalse(entry.exists() or shard.exists() or cpso.exists())
        self.assertTrue(misfiled.exists() and other.exists() and newer.exists())
        self.assertEqual(result['removedEntries'], 3)

    def test_successful_title_is_hot_even_when_dmsh_did_not_touch_entries(self):
        from cache_retention import trim
        gid = '0100000000000000'
        p = self.direct(gid)
        before = p.stat().st_mtime
        result = trim(self.private, min_free_bytes=1, free_bytes=lambda: 0, keep_titles=1, now=self.NOW, current_gid=gid)
        self.assertTrue(p.exists())
        self.assertEqual(p.stat().st_mtime, before)
        self.assertEqual(result['retainedBytes'], 4)
        # A newer title occupies the single protected slot; previous title still
        # has its one-hour safety window on top of recent-title protection.
        self.direct('0100000000000001', key='b', age=-1)
        result = trim(self.private, min_free_bytes=1, free_bytes=lambda: 0, keep_titles=1, now=self.NOW + 3599)
        self.assertTrue(p.exists())
        result = trim(self.private, min_free_bytes=1, free_bytes=lambda: 0, keep_titles=1, now=self.NOW + 3600)
        self.assertFalse(p.exists())

    def test_current_title_touch_works_without_nofollow_utime(self):
        # Windows 的 Python：os.utime 不在 os.supports_follow_symlinks 里，带 follow_symlinks=False 抛 NotImplementedError
        #   （v0.3.0 候选 Windows 出 iPhone 包在这里必红）。模拟这种平台：本款的 store 照样记成刚用过（mtime = now），不抛
        from unittest import mock
        from cache_retention import trim
        gid = '0100000000000000'
        self.direct(gid)
        real = os.utime
        def windows_utime(path, times=None, *, follow_symlinks=True, **kw):
            if not follow_symlinks:
                raise NotImplementedError('utime: follow_symlinks unavailable on this platform')
            return real(path, times, **kw)
        with mock.patch.object(os, 'utime', windows_utime), mock.patch.object(os, 'supports_follow_symlinks', set()):
            trim(self.private, min_free_bytes=1, free_bytes=lambda: 0, keep_titles=1, now=self.NOW + 7, current_gid=gid)
        stores = [p for p in Path(self.private).rglob('store') if p.parent.name == gid]
        self.assertTrue(stores, 'fixture: 本款有 store 目录')
        self.assertEqual(stores[0].stat().st_mtime, self.NOW + 7)

    def test_direct_unknown_store_file_is_counted_but_not_evicted(self):
        import os
        base = self.private / 'run/s2arm/cache/direct/0100000000000000/store'
        p = self.put(str(base.relative_to(self.private)) + '/dshb/aa/' + 'a' * 64 + '.e.tmp123.4')   # an entry being written (Store.Put: temporary file, then rename): not an entry
        os.utime(base, (1, 1))
        result = self.trim(0)
        self.assertEqual(result['observedBytes'], 4)
        self.assertEqual(result['retainedBytes'], 4)
        self.assertTrue(p.exists())

    def test_unreadable_root_and_nested_directory_are_explicitly_incomplete(self):
        import os
        from unittest.mock import patch
        p = self.put('cache/pso/aa/' + 'a' * 64 + '.bin')
        real_scandir = os.scandir
        for blocked in (self.private / 'cache/pso', p.parent):
            with self.subTest(blocked=blocked):
                def denied(path):
                    if Path(path) == blocked:
                        raise PermissionError(13, 'synthetic scan refusal', str(path))
                    return real_scandir(path)
                with patch.object(os, 'scandir', denied):
                    result = self.trim(100)
                self.assertFalse(result['accountingComplete'])
                self.assertEqual(result['unscannedRoots'], 1)
                self.assertEqual(result['scanErrors'], 1)
                self.assertEqual(result['errors'][0]['errno'], 13)
                self.assertEqual(p.read_bytes(), b'1234')

    def test_stat_errors_are_retained_and_reported(self):
        from unittest.mock import patch
        p = self.put('cache/pso/aa/' + 'a' * 64 + '.bin')
        real_lstat = Path.lstat
        for blocked in (self.private / 'cache', p.parent, p):
            with self.subTest(blocked=blocked):
                def denied(path):
                    if path == blocked:
                        raise PermissionError(13, 'synthetic stat refusal', str(path))
                    return real_lstat(path)
                with patch.object(Path, 'lstat', denied):
                    result = self.trim(0)
                self.assertFalse(result['accountingComplete'])
                self.assertGreaterEqual(result['scanErrors'], 1)
                self.assertEqual(p.read_bytes(), b'1234')

    def test_eviction_error_preserves_payload_and_is_not_hidden(self):
        from unittest.mock import patch
        p = self.put('cache/pso/aa/' + 'a' * 64 + '.bin')
        real_unlink = Path.unlink
        def denied(path, *args, **kwargs):
            if path == p:
                raise PermissionError(13, 'synthetic eviction refusal', str(path))
            return real_unlink(path, *args, **kwargs)
        with patch.object(Path, 'unlink', denied):
            result = self.trim(0)
        self.assertEqual(p.read_bytes(), b'1234')
        self.assertEqual((result['removedEntries'], result['evictionErrors'], result['retainedBytes']), (0, 1, 4))
        self.assertEqual(result['errors'], [dict(operation='evict', errno=13, path=str(p.relative_to(self.private)))])

    def test_environment_policy_is_explicit_and_old_byte_limit_is_not_a_trigger(self):
        import os
        from unittest.mock import patch
        from cache_retention import retention_policy, KEEP_TITLES, MIN_FREE_BYTES, BUDGET_BYTES
        # 旧的逻辑字节上限变量（S2A_COMPILER_CACHE_MAX_BYTES）仍不认；12-11 起有容量预算 budget_bytes（缺省 20 GiB，按实际占的块算）
        with patch.dict(os.environ, {'S2A_COMPILER_CACHE_MAX_BYTES': '0'}, clear=True):
            self.assertEqual(retention_policy(), dict(keep_titles=KEEP_TITLES, min_free_bytes=MIN_FREE_BYTES, budget_bytes=BUDGET_BYTES))
        with patch.dict(os.environ, {'S2A_COMPILER_CACHE_KEEP_TITLES': '5', 'S2A_COMPILER_CACHE_MIN_FREE_BYTES': '0', 'S2A_COMPILER_CACHE_BUDGET_BYTES': '0'}):
            self.assertEqual(retention_policy(), dict(keep_titles=5, min_free_bytes=0, budget_bytes=0))
        for name, values in [('S2A_COMPILER_CACHE_KEEP_TITLES', ['', '0', '-1', '1.0']),
                             ('S2A_COMPILER_CACHE_MIN_FREE_BYTES', ['', '-1', '1GiB']),
                             ('S2A_COMPILER_CACHE_BUDGET_BYTES', ['', '-1', '20GiB'])]:
            for value in values:
                with self.subTest(name=name, value=value), patch.dict(os.environ, {name: value}), self.assertRaises(ValueError):
                    retention_policy()

    def test_invalid_policy_rejected_before_touching_files(self):
        from cache_retention import trim
        for value in (-1, True, 0.5, '8'):
            with self.subTest(value=value), self.assertRaises(ValueError):
                trim(self.private, min_free_bytes=value)

    def test_recent_two_large_sparse_titles_stay_whole_after_hot_window(self):
        from cache_retention import trim
        paths = [self.direct('0100000000000000', age=9000),
                 self.direct('0100000000000001', key='b', age=8000)]
        import os
        for p in paths:
            with p.open('r+b') as f:
                f.truncate(9 * 1024**3)
            os.utime(p, (1, 1))
        for free in (0, 100 * 1024**3):
            result = trim(self.private, now=self.NOW, free_bytes=lambda: free)
            self.assertEqual(len(result['protectedTitles']), 2)
            self.assertEqual(result['removedEntries'], 0)
            self.assertEqual([p.stat().st_size for p in paths], [9 * 1024**3] * 2)

    def test_low_disk_never_sacrifices_latest_three_titles(self):
        paths = [self.direct(f'{n:016X}', key=hex(n)[2:], age=10000-n) for n in range(1, 5)]
        result = self.trim(0)
        self.assertFalse(paths[0].exists())
        self.assertTrue(all(p.exists() for p in paths[1:]))
        self.assertEqual(result['protectedTitles'], [f'{n:016X}' for n in (2, 3, 4)])
        self.assertTrue(result['pressureRemaining'], 'do not claim logical unlink reclaimed physical space')
        self.assertEqual(result['freeBytes'], 0)

    def test_sufficient_free_space_never_trims_cold_old_titles(self):
        paths = [self.direct(f'{n:016X}', key=hex(n)[2:], age=10000-n) for n in range(1, 5)]
        result = self.trim(1)
        self.assertTrue(all(p.exists() for p in paths))
        self.assertEqual(result['removedEntries'], 0)

    def test_unknown_disk_free_is_reported_and_never_causes_deletion(self):
        from cache_retention import trim
        p = self.put('cache/pso/aa/' + 'a' * 64 + '.bin')
        def unavailable():
            raise OSError(5, 'synthetic disk reading failure')
        result = trim(self.private, now=self.NOW, free_bytes=unavailable)
        self.assertTrue(p.exists())
        self.assertFalse(result['accountingComplete'])
        self.assertEqual(result['diskErrors'], 1)
        self.assertIsNone(result['pressureRemaining'])


class ExecutionLockTests(unittest.TestCase):
    def test_ipa_uses_existing_library_execution_lock_and_releases_on_failure(self):
        from unittest.mock import patch
        from core import Context, Failure
        import contextlib
        import io
        import ipa
        with tempfile.TemporaryDirectory() as directory, contextlib.redirect_stdout(io.StringIO()):
            root = Path(directory)
            request = dict(schema=1, taskId='cache-lock', operation='setup',
                           engineDir=str(Path(__file__).resolve().parents[3]),
                           privateRoot=str(root / 'private'), library=str(root / 'library'))
            c = Context(request)
            c.r['libraryId'] = library.setup(c)['libraryId']
            other = Context(dict(c.r, taskId='other'))
            other.lock_wait = 0.3   # 排队上限调短（同 test_filelock / test_probe_jobs 的 0.3 秒口径）：这里核的是「锁被占 → 报忙、不动东西」，不是等满产品缺省 30 秒（11-14 门禁提速：原先每例白等 30 秒）
            def fail_while_locked(actual):
                self.assertIs(actual, c)
                with self.assertRaises(Failure):
                    with other.lock('execution'):
                        self.fail('concurrent library execution entered')
                raise RuntimeError('synthetic build failure')
            with patch.object(ipa, '_build', fail_while_locked):
                with self.assertRaisesRegex(RuntimeError, 'synthetic build failure'):
                    ipa.build(c)
            with other.lock('execution'):
                pass


if __name__ == '__main__':
    unittest.main()
