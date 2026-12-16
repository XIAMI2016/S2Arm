"""下游深度方案（pack/jobs/downstream.py + pack/downstream/schemes.json）：登记表、命中、能不能选与原因、包件下载核对、程序版本核对。
期望值按规格直接写出（不调被测实现算期望）；不联网（包件用 file:// 地址）。"""
import hashlib
import io
import json
import os
from pathlib import Path
import plistlib
import shlex
import sys
import tempfile
import time
import unittest
import unittest.mock
import zipfile

JOBS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(JOBS))
import downstream as ds
from core import Failure

TITLE = "0100726014352000"
COMMIT = "c" * 40


class FakeContext:
    def __init__(self, private, request=None):
        self.private, self.r = Path(private), request or {}

    def lock(self, *a, **k):   # 装机类作业的手机锁（ipa.phone_lock）
        import contextlib
        return contextlib.nullcontext()


def game(*updates, gid=TITLE):
    pk = [dict(type="base", version=0, titleId=gid, sha256="b", display="1.0.0")]
    pk += [dict(type="update", version=v, titleId=gid[:13] + "800", sha256=f"u{v}", display=d) for v, d in updates]
    return dict(id=gid, name="x", packages=pk)


def scheme(**over):
    s = dict(id="demo", name="Demo", repo="o/demo", license="MIT", titleIds=["0100000000010000"], needs={}, targets={},
             bundle=dict(tag="v1", commit=COMMIT, urls=[], sha256=""), copy=dict(zh=dict(title="t")))
    s.update(over)
    return s


def write_registry(d, schemes):
    p = Path(d) / "schemes.json"
    p.write_text(json.dumps(dict(schema=1, schemes=schemes)), encoding="utf-8")
    return p


class RegistryTest(unittest.TestCase):
    def test_free_team_drops_paid_only_entitlements(self):
        # #897：期望按规则手写——免费个人团队只申请提高内存上限，付费团队两项都带；不知道团队类型按免费（宁可少申请、装得上）
        t = {"entitlements": ["com.apple.developer.kernel.increased-memory-limit", "com.apple.developer.kernel.extended-virtual-addressing"]}
        self.assertEqual(ds.install_entitlements(t, {"free": True}), ["com.apple.developer.kernel.increased-memory-limit"])
        self.assertEqual(ds.install_entitlements(t, {"free": False}), t["entitlements"])
        self.assertEqual(ds.install_entitlements(t, {}), ["com.apple.developer.kernel.increased-memory-limit"])
        self.assertEqual(ds.install_entitlements({}, {"free": False}), [])

    def test_real_registry_loads_and_matches_title(self):
        schemes = ds.load()
        s = ds.match(dict(id=TITLE.lower()), schemes)   # 程序号大小写不敏感
        self.assertEqual(s["id"], "d2r-mobile")
        self.assertIsNone(ds.match(dict(id="01006F8002326000"), schemes))

    def test_real_registry_bundle_is_consistent(self):
        # 换下游版本时 tag / 网址 / 摘要一起改（d2r-mobile #299 换 v2.3.4）：每个网址都指本 tag，下载站在前、GitHub 在后，摘要与提交号格式对
        b = ds.load()["d2r-mobile"]["bundle"]
        self.assertTrue(all(f"/{b['tag']}/" in u for u in b["urls"]), b["urls"])
        self.assertEqual([u.split("/")[2] for u in b["urls"]], ["dl.s2arm.com", "github.com"])
        self.assertRegex(b["sha256"], r"^[0-9a-f]{64}$")
        self.assertRegex(b["commit"], r"^[0-9a-f]{40}$")
        self.assertRegex(b["product"], r"^[0-9.]+-r[0-9]+$")   # 产物代号：旧包确认页按它判新旧（12-02 v2.3.7）

    def test_real_registry_supports_both_updates(self):
        # 12-02 v2.3.7：同一包件支持 1.0.34.0 与 1.0.35.0，各自登记 main 构建号（同下游 port_addr.py）
        vs = ds.load()["d2r-mobile"]["needs"]["versions"]
        self.assertEqual([(v["updateVersion"], v["updateDisplay"]) for v in vs], [(2228224, "1.0.34.0"), (2293760, "1.0.35.0")])
        self.assertEqual([v["mainBuildId"] for v in vs], ["db0507f36b84200ac05f75d76ed5026f", "721f42ea94fe5f6f1af00ba3836032a8"])

    def test_version_without_number_is_a_registry_error(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "schemes.json"
            for bad in (dict(updateDisplay="1.0.35.0"), dict(updateVersion=2293760, mainBuildId="721f42ea")):
                p.write_text(json.dumps(dict(schema=1, schemes=[scheme(needs=dict(versions=[bad]))])), encoding="utf-8")
                with self.subTest(bad=bad), self.assertRaises(ds.SchemeError):
                    ds.load(p)

    def test_registry_text_has_no_game_name(self):
        # 公开仓文字不写游戏名：界面上的游戏名取玩家自己游戏包里的；登记表只写程序号与方案名
        text = ds.REGISTRY.read_text(encoding="utf-8")
        for word in ("暗黑", "Diablo", "Resurrected", "狱火"):
            self.assertNotIn(word, text)

    def test_rejects_bad_entries(self):
        with tempfile.TemporaryDirectory() as d:
            for bad, why in ((scheme(bundle=dict(tag="v1", commit="abc", urls=[], sha256="")), "40 位"),
                             (scheme(titleIds=["XYZ"]), "格式不对"),
                             ({k: v for k, v in scheme().items() if k != "copy"}, "缺字段")):
                with self.assertRaisesRegex(ds.SchemeError, why):
                    ds.load(write_registry(d, [bad]))
            with self.assertRaisesRegex(ds.SchemeError, "登记了两个"):
                ds.load(write_registry(d, [scheme(), scheme(id="other")]))


class AppLayoutTest(unittest.TestCase):
    """作业代码不在引擎树里（如 v0.3.3 时 App 另拷 Resources/Jobs 的布局），引擎快照在 Resources/Engine（v0.3.3 候选导入即红的根因：按本文件位置拼出 Resources/downstream）"""
    def test_registry_follows_engine_dir(self):
        with tempfile.TemporaryDirectory() as d:
            engine = Path(d) / "Engine"
            (engine / "pack/downstream").mkdir(parents=True)
            write_registry(engine / "pack/downstream", [scheme()])
            ctx = FakeContext(d); ctx.engine = engine
            self.assertEqual(ds.registry(ctx), engine / "pack/downstream/schemes.json")
            self.assertEqual(ds.match(dict(id="0100000000010000"), c=ctx)["id"], "demo")

    def test_missing_registry_means_no_scheme(self):
        with tempfile.TemporaryDirectory() as d:
            ctx = FakeContext(d); ctx.engine = Path(d) / "no-engine"
            self.assertEqual(ds.load(c=ctx), {})                                     # 缺文件：空表、不抛
            self.assertIsNone(ds.describe(ctx, dict(id=TITLE, packages=[])))         # 读库 / 导入照常（不命中下游）
            ctx.r = dict(scheme="d2r-mobile")
            self.assertIsNone(ds.requested(ctx, dict(id=TITLE)))                     # 出包也照常：按原版
            (Path(d) / "bad.json").write_text("{坏", encoding="utf-8")
            self.assertEqual(ds.load(Path(d) / "bad.json"), {})                      # 坏 JSON 同样当没有


class EngineSnapshotTest(unittest.TestCase):
    """v0.3.3 候选导入即红的回归锁：发版引擎快照（launchers/macos/bundle_engine.py，Windows bundle_win 同一份）里要有登记表，
    作业代码不在引擎树里（Resources/Jobs）、快照在 Resources/Engine 时也读得到"""
    def test_snapshot_ships_registry_and_app_layout_reads_it(self):
        import shutil, subprocess
        repo = JOBS.parents[1]
        try:
            files = subprocess.run([sys.executable, "-c", "import sys; sys.path.insert(0, 'launchers/macos'); import bundle_engine; "
                                    "print('\\n'.join(map(str, bundle_engine.snapshot_files())))"],
                                   cwd=repo, capture_output=True, text=True, check=True).stdout.split()
        except subprocess.CalledProcessError as e:
            self.fail(e.stderr[-800:])
        self.assertIn("pack/downstream/schemes.json", files)
        self.assertIn("pack/jobs/downstream.py", files)
        with tempfile.TemporaryDirectory() as d:
            res = Path(d) / "Resources"
            for rel in ("pack/downstream/schemes.json",):
                (res / "Engine" / rel).parent.mkdir(parents=True, exist_ok=True)
                shutil.copy(repo / rel, res / "Engine" / rel)
            ctx = FakeContext(d); ctx.engine = res / "Engine"
            self.assertEqual(ds.match(dict(id=TITLE), c=ctx)["id"], "d2r-mobile")


class EligibilityTest(unittest.TestCase):
    """12-02 v2.3.7：一个包件同时支持 1.0.34.0（2228224 = 34 << 16）与 1.0.35.0（2293760 = 35 << 16），登记表 needs.versions 两项"""
    s = scheme(name="D2R-Mobile", needs=dict(versions=[dict(updateVersion=2228224, updateDisplay="1.0.34.0"),
                                                      dict(updateVersion=2293760, updateDisplay="1.0.35.0")]))

    def test_each_supported_update(self):
        self.assertEqual(ds.eligibility(self.s, game((2228224, "1.0.34.0"))), (True, ""))
        self.assertEqual(ds.eligibility(self.s, game((2293760, "1.0.35.0"))), (True, ""))

    def test_other_update_says_which_and_what_to_do(self):
        self.assertEqual(ds.eligibility(self.s, game((2162688, "1.0.33.0"))),
                         (False, "D2R-Mobile 只支持 1.0.34.0 / 1.0.35.0 更新，你导入的是 1.0.33.0。导入 1.0.34.0 / 1.0.35.0 更新后可选"))

    def test_english_reason(self):
        self.assertEqual(ds.eligibility(self.s, game((2162688, "1.0.33.0")), "en"),
                         (False, "D2R-Mobile supports update 1.0.34.0 / 1.0.35.0 only, and you imported 1.0.33.0. Import update 1.0.34.0 / 1.0.35.0 to choose it"))

    def test_no_update(self):
        self.assertEqual(ds.eligibility(self.s, game()),
                         (False, "D2R-Mobile 只支持 1.0.34.0 / 1.0.35.0 更新，你还没导入更新。导入 1.0.34.0 / 1.0.35.0 更新后可选"))

    def test_newest_update_counts(self):
        self.assertEqual(ds.eligibility(self.s, game((2162688, "1.0.33.0"), (2293760, "1.0.35.0")))[0], True)
        self.assertEqual(ds.eligibility(self.s, game((2228224, "1.0.34.0"), (2359296, "1.0.36.0")))[0], False)

    def test_no_versions_means_any(self):
        self.assertEqual(ds.eligibility(scheme(), game((2162688, "1.0.33.0"))), (True, ""))


class RequestTest(unittest.TestCase):
    def stored(self, d, choice):
        p = Path(d) / "downstream.json"
        if choice is not None:
            p.write_text(json.dumps(dict(scheme=choice, at=0)), encoding="utf-8")
        return unittest.mock.patch.object(ds, "_choice_path", lambda c, gid, create=True: p)

    def test_no_scheme_and_nothing_stored_is_original_route(self):
        with tempfile.TemporaryDirectory() as d, self.stored(d, None):
            self.assertIsNone(ds.requested(FakeContext(d), dict(id=TITLE)))

    def test_stored_choice_is_used_when_request_says_nothing(self):
        # 出包编排的子作业、新版前端都不带 scheme：按玩家在确认页记下的选择走
        with tempfile.TemporaryDirectory() as d, self.stored(d, "d2r-mobile"):
            self.assertEqual(ds.requested(FakeContext(d), dict(id=TITLE))["id"], "d2r-mobile")

    def test_request_overrides_stored_choice(self):
        with tempfile.TemporaryDirectory() as d, self.stored(d, "d2r-mobile"):
            self.assertIsNone(ds.requested(FakeContext(d, dict(scheme="")), dict(id=TITLE)))

    def test_scheme_must_match_game(self):
        with self.assertRaises(Failure):
            ds.requested(FakeContext("/nonexistent", dict(scheme="d2r-mobile")), dict(id="01006F8002326000"))
        self.assertEqual(ds.requested(FakeContext("/nonexistent", dict(scheme="d2r-mobile")), dict(id=TITLE))["id"], "d2r-mobile")


class WorkDirTest(unittest.TestCase):
    """#1915：DM_ROOT 跨出包复用，换了包件还留着上一版工具放的翻译器 → 用错。工作目录归属某一份包件，换包件整个清掉"""
    def test_same_bundle_keeps_work_other_bundle_clears_it(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d) / "out"
            old = scheme(bundle=dict(tag="v2.3.1", commit=COMMIT, urls=[], sha256="a" * 64))
            new = scheme(bundle=dict(tag="v2.3.3", commit=COMMIT, urls=[], sha256="b" * 64))
            w = ds.work_dir(out, old)
            stale = w / "build/gfx/dmsh_xlate/dmsh_xlate"; stale.parent.mkdir(parents=True); stale.write_bytes(b"old")
            self.assertEqual(ds.work_dir(out, old), out / "work")
            self.assertEqual(stale.read_bytes(), b"old")                      # 同一份包件：照旧复用
            w = ds.work_dir(out, new)
            self.assertFalse(stale.exists())                                  # 换包件：上一版放的东西清掉
            self.assertEqual((w / ".bundle").read_text(), "b" * 64)

    def test_work_left_by_old_version_without_mark_is_cleared(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d) / "out"
            stale = out / "work/build/gfx/dmsh_xlate/dmsh_xlate"; stale.parent.mkdir(parents=True); stale.write_bytes(b"old")
            ds.work_dir(out, scheme(bundle=dict(tag="v1", commit=COMMIT, urls=[], sha256="c" * 64)))
            self.assertFalse(stale.exists())                                  # 修复前留下的、没记归属：清一次


def um_patch(obj, name, value):
    import unittest.mock as um
    return um.patch.object(obj, name, value)


class BundleTest(unittest.TestCase):
    def setUp(self):   # 这组用例只验登记地址的行为：关掉自家镜像（镜像另见 MirrorTest）
        self._mirror, ds.MIRROR = ds.MIRROR, ""

    def tearDown(self):
        ds.MIRROR = self._mirror

    def make(self, d, commit=COMMIT):
        z = Path(d) / "bundle.zip"
        with zipfile.ZipFile(z, "w") as zf:
            zf.writestr("bundle.json", json.dumps(dict(tag="v1", commit=commit, product="p")))
            zf.writestr("shell.zip", b"shell")
            zf.writestr("src/dm/tools/d2rm_pack.py", b"print(1)\n")
        return z, hashlib.sha256(z.read_bytes()).hexdigest()

    def test_fetch_unpacks_and_reuses(self):
        with tempfile.TemporaryDirectory() as d:
            z, sha = self.make(d)
            s = scheme(bundle=dict(tag="v1", commit=COMMIT, urls=[z.as_uri()], sha256=sha))
            c = FakeContext(Path(d) / "private"); c.private.mkdir()
            root = ds.fetch_bundle(c, s)
            self.assertEqual((root / "src/dm/tools/d2rm_pack.py").read_bytes(), b"print(1)\n")
            z.unlink()   # 第二次不再下载：已解开且核过
            self.assertEqual(ds.fetch_bundle(c, s), root)

    def test_wrong_sha_is_refused(self):
        with tempfile.TemporaryDirectory() as d:
            z, _ = self.make(d)
            s = scheme(bundle=dict(tag="v1", commit=COMMIT, urls=[z.as_uri()], sha256="0" * 64))
            c = FakeContext(Path(d) / "private"); c.private.mkdir()
            with self.assertRaises(Failure) as e:
                ds.fetch_bundle(c, s)
            self.assertEqual(e.exception.code, "download_failed")

    def test_other_commit_inside_is_refused(self):
        with tempfile.TemporaryDirectory() as d:
            z, sha = self.make(d, commit="d" * 40)
            s = scheme(bundle=dict(tag="v1", commit=COMMIT, urls=[z.as_uri()], sha256=sha))
            c = FakeContext(Path(d) / "private"); c.private.mkdir()
            with self.assertRaisesRegex(Failure, "不一致"):
                ds.fetch_bundle(c, s)

    def test_corrupt_download_is_fetched_again(self):
        """维护者 11-17（玩家判断不了的我们替他判）：下载的包件 SHA 不对 → 不用它、自动重下；重下对了就照常用。期望手写：
        第一次读到坏字节、第二次读到原样 → 照常解开，同一地址共请求 2 次"""
        import io, unittest.mock as um
        with tempfile.TemporaryDirectory() as d:
            z, sha = self.make(d)
            good = z.read_bytes(); calls = []
            class Resp(io.BytesIO):
                headers = {}
                def __enter__(self): return self
                def __exit__(self, *a): return False
            def fake(req, timeout=None):
                calls.append(req.full_url)
                return Resp(b"bad" if len(calls) == 1 else good)
            s = scheme(bundle=dict(tag="v1", commit=COMMIT, urls=["https://example.invalid/b.zip"], sha256=sha))
            c = FakeContext(Path(d) / "private"); c.private.mkdir()
            with um.patch.object(ds.urllib.request, "urlopen", fake):
                root = ds.fetch_bundle(c, s)
            self.assertEqual((root / "src/dm/tools/d2rm_pack.py").read_bytes(), b"print(1)\n")
            self.assertEqual(len(calls), 2)

    def test_other_commit_is_fetched_again_then_refused_and_not_kept(self):
        """内容和登记的不一致：删掉这份、整件重下一遍；还不对才报（说明重下过），且不留这份 zip（下次不再用它）。期望手写：请求 2 次"""
        import unittest.mock as um
        with tempfile.TemporaryDirectory() as d:
            z, sha = self.make(d, commit="d" * 40)
            s = scheme(bundle=dict(tag="v1", commit=COMMIT, urls=[z.as_uri()], sha256=sha))
            c = FakeContext(Path(d) / "private"); c.private.mkdir()
            real = ds.urllib.request.urlopen; calls = []
            with um.patch.object(ds.urllib.request, "urlopen", lambda req, timeout=None: (calls.append(1), real(req, timeout=timeout))[1]):
                with self.assertRaisesRegex(Failure, "重新下载后还是不对"):
                    ds.fetch_bundle(c, s)
            self.assertEqual(len(calls), 2)
            self.assertFalse(list((c.private / "downstream").rglob("*.zip")))

    def test_mirror_first_then_registered(self):
        """12-12 自家镜像：期望手写——① 镜像有 → 只请求镜像 1 次就用；② 镜像没有（404）→ 接着按登记地址取，共 2 次请求，照常解开"""
        import io, urllib.error, unittest.mock as um
        with tempfile.TemporaryDirectory() as d:
            z, sha = self.make(d); good = z.read_bytes()
            class Resp(io.BytesIO):
                headers = {}
                def __enter__(self): return self
                def __exit__(self, *a): return False
            for have, want in ((True, ["https://m.invalid/mirror/" + sha]), (False, ["https://m.invalid/mirror/" + sha, "https://example.invalid/b.zip"])):
                calls = []
                def fake(req, timeout=None):
                    calls.append(req.full_url)
                    if req.full_url.startswith("https://m.invalid/") and not have:
                        raise urllib.error.HTTPError(req.full_url, 404, "nf", {}, None)
                    return Resp(good)
                s = scheme(bundle=dict(tag="v1", commit=COMMIT, urls=["https://example.invalid/b.zip"], sha256=sha))
                c = FakeContext(Path(d) / f"private{have}"); c.private.mkdir()
                with um.patch.object(ds, "MIRROR", "https://m.invalid/mirror/"), um.patch.object(ds.urllib.request, "urlopen", fake):
                    root = ds.fetch_bundle(c, s)
                self.assertEqual((root / "src/dm/tools/d2rm_pack.py").read_bytes(), b"print(1)\n")
                self.assertEqual(calls, want)

    def test_fetch_order(self):
        """镜像只在登记了 64 位 SHA-256 时前置、只试一遍；登记地址各两遍；没镜像 / 没 SHA 照旧"""
        with um_patch(ds, "MIRROR", "https://m/"):
            self.assertEqual(ds.fetch_order(["a"], "e" * 64), ["https://m/" + "e" * 64, "a", "a"])
            self.assertEqual(ds.fetch_order(["a"], "短"), ["a", "a"])
        with um_patch(ds, "MIRROR", ""):
            self.assertEqual(ds.fetch_order(["a", "b"], "e" * 64), ["a", "a", "b", "b"])

    def test_unpublished_bundle_says_so(self):
        with self.assertRaisesRegex(Failure, "还没上线"):
            ds.fetch_bundle(FakeContext("/nonexistent"), scheme())


class ExefsTest(unittest.TestCase):
    """解包出的 main 构建号（NSO 头 0x40 起 16 字节）要等于登记的某一版：两版各登记构建号，任一版对上就放行，都不对就停。
    构建号按 12-02 下游 port_addr.py 的登记手写：1.0.34.0 = db0507f3…，1.0.35.0 = 721f42ea…"""
    B34, B35 = "db0507f36b84200ac05f75d76ed5026f", "721f42ea94fe5f6f1af00ba3836032a8"
    s = scheme(name="D2R-Mobile", needs=dict(versions=[dict(updateVersion=2228224, updateDisplay="1.0.34.0", mainBuildId=B34),
                                                      dict(updateVersion=2293760, updateDisplay="1.0.35.0", mainBuildId=B35.upper())]))

    def check(self, build_hex):
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / "exefs").mkdir()
            if build_hex is not None:
                (Path(d) / "exefs" / "main").write_bytes(b"NSO0" + b"\0" * 0x3c + bytes.fromhex(build_hex) + b"\0" * 16 + b"code")
            ds._check_exefs(self.s, d)

    def test_each_registered_build_passes(self):
        self.check(self.B34)
        self.check(self.B35)   # 登记表写大写也认

    def test_other_or_missing_build_stops(self):
        for build in ("00" * 16, self.B34[:-2] + "00", None):
            with self.subTest(build=build), self.assertRaises(Failure) as e:
                self.check(build)
            self.assertEqual(e.exception.code, "downstream_ineligible")
            self.assertEqual(str(e.exception), "解包出的游戏程序不是 D2R-Mobile 支持的版本（1.0.34.0 / 1.0.35.0），做不出来。导入 1.0.34.0 / 1.0.35.0 更新后再导出。")

    def test_build_id_read_from_nso_header(self):
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / "exefs").mkdir()
            (Path(d) / "exefs" / "main").write_bytes(b"\xff" * 0x40 + bytes(range(16)) + b"\xee" * 32)
            self.assertEqual(ds.main_build_id(d), "000102030405060708090a0b0c0d0e0f")


IML = "com.apple.developer.kernel.increased-memory-limit"
EVA = "com.apple.developer.kernel.extended-virtual-addressing"


class WinContext:
    """Windows 装机要用到的作业上下文：begin / emit 只记、run 记命令并在跑 rcodesign 时读下它要签进的权限文件"""
    def __init__(self, d, request=None):
        self.private, self.engine, self.task, self.r = Path(d) / "private", Path(d) / "engine", "t1", request or {}
        self.private.mkdir(parents=True)
        self.steps, self.messages, self.runs, self.ents = [], [], [], None

    def begin(self, name, i, n): self.steps.append((i, n, name))
    def emit(self, kind, m): self.messages.append(m)

    def run(self, cmd, log, env=None, cwd=None):
        self.runs.append([str(x) for x in cmd]); self.cwds = getattr(self, "cwds", []) + [cwd]
        if "-e" in self.runs[-1]:
            self.ents = plistlib.loads((Path(cwd or ".") / self.runs[-1][self.runs[-1].index("-e") + 1]).read_bytes())


class FakeWin:
    """pack/orch/install_win.py 的替身：记 install_app 收到的参数（与那时 ipa 里的文件）、push_pack 的参数"""
    class Fail(Exception):
        def __init__(self, msg, code=1, err=None):
            super().__init__(msg); self.err = err

    def __init__(self, team="ABCDE12345", fail=None):
        self.ns = self.names = self.pushed = None
        self.fail = fail
        self.impactor = unittest.mock.Mock(bundled=lambda r: {"plumesign": "plumesign.exe"}, select_only_account=lambda exe: None, selected_team=lambda: team)

    def plumesign_path(self, given): return given

    def install_app(self, ns, say=None):
        self.ns = ns
        self.names = zipfile.ZipFile(ns.ipa).namelist()
        if self.fail: raise self.fail
        return ns.bundle

    def push_pack(self, udid, bid, pack, devpush=None, **kw):
        self.pushed = dict(udid=udid, bid=bid, pack=str(pack), **kw)
        return 3, 100


class WinInstallTest(unittest.TestCase):
    """Windows 装下游独立 App（install_ios_win）：入参、返回、出包记录与 Mac 同形；签名装机 / 推送走 install_win（这里打桩）"""
    def setUp(self):
        self.d = tempfile.TemporaryDirectory(); d = Path(self.d.name)
        self.c = WinContext(d)
        self.s = scheme(targets=dict(ios=dict(tool="t.py", entitlements=[IML, EVA])))
        out = d / "lib" / "downstream" / "demo"; out.mkdir(parents=True)
        ipa = out / "demo.ipa"
        with zipfile.ZipFile(ipa, "w") as z:
            z.writestr("Payload/Demo.app/Info.plist", plistlib.dumps(dict(CFBundleIdentifier="org.demo")))
            z.writestr("Payload/Demo.app/Demo", b"bin")
        (out / "pack").mkdir(); (out / "pack" / "manifest.json").write_text("{}")
        self.rec = dict(scheme="demo", commit=COMMIT, ipa=str(ipa), pack=str(out / "pack"))   # 出包记录带出它的包件提交号（build_ios 写入）
        self.out = out
        import install as inst
        self.inst = inst

    def tearDown(self): self.d.cleanup()

    def go(self, W):
        import devcert
        with unittest.mock.patch.object(ds, "last_record", lambda c, gid, s, plat="ios": self.rec), \
             unittest.mock.patch.object(ds, "out_dir", lambda c, gid, s: self.out), \
             unittest.mock.patch.object(self.inst, "win_install_mod", lambda c: W), \
             unittest.mock.patch.object(self.inst, "win_udid", lambda c, w: "UDID1"), \
             unittest.mock.patch.object(devcert, "rcodesign_path", lambda c: "rcodesign.exe"):
            return ds.install_ios_win(self.c, dict(id="0100000000010000"), self.s)

    def test_signs_installs_and_pushes(self):
        W = FakeWin()
        r = self.go(W)
        # 包名同 Mac：io.s2arm.ds.<方案>.<小写团队号>；权限按免费团队只申请提高内存上限（扩展寻址免费团队签不了）
        self.assertEqual(W.ns.bundle, "io.s2arm.ds.demo.abcde12345")
        self.assertEqual(self.c.ents, {IML: True})
        self.assertEqual(self.c.runs[0][:3], ["rcodesign.exe", "sign", "-e"])
        self.assertTrue(self.c.runs[0][-1].endswith("Demo.app"))
        # D-J7CH：rcodesign 的 -e 是「作用范围:值」、按第一个冒号拆，Windows 盘符路径会把权限挂到「C」上（os error 3）
        #   → 只传不含冒号的文件名、在权限文件所在目录里跑；被签的 .app 传绝对路径（运行目录换了也找得到）
        e = self.c.runs[0][self.c.runs[0].index("-e") + 1]
        self.assertNotIn(":", e); self.assertEqual(e, "downstream.entitlements")
        self.assertIsNotNone(self.c.cwds[0]); self.assertTrue(Path(self.c.runs[0][-1]).is_absolute())
        self.assertIn("Payload/Demo.app/Demo", W.names)   # 交给 plumesign 的是重新打好的 .ipa
        self.assertEqual((W.ns.udid, W.ns.plumesign), ("UDID1", "plumesign.exe"))
        self.assertEqual((W.pushed["udid"], W.pushed["bid"], W.pushed["pack"]), ("UDID1", "io.s2arm.ds.demo.abcde12345", self.rec["pack"]))
        self.assertNotIn("docs", W.pushed); self.assertNotIn("apply_after", W.pushed)   # 单款 App：Documents 为根、不起 App 解包（同 Mac）
        self.assertEqual((r["bundleId"], r["packFiles"], r["packBytes"], r["openToFinish"]), ("io.s2arm.ds.demo.abcde12345", 3, 100, True))
        saved = json.loads((self.out / "record.json").read_text())
        self.assertEqual(saved["installed"]["bundleId"], "io.s2arm.ds.demo.abcde12345")
        self.assertEqual([i for i, n, _ in self.c.steps], [1, 2, 3, 4])

    def test_no_selected_account_stops_before_signing(self):
        W = FakeWin(team=None)
        with self.assertRaises(Failure) as e:
            self.go(W)
        self.assertEqual(e.exception.code, "apple_not_signed_in")
        self.assertIsNone(W.ns)

    def test_signing_failure_keeps_its_code(self):
        W = FakeWin()
        W.fail = FakeWin.Fail("签名装机失败（free_appid_limit）：Developer API error 9120", err="free_appid_limit")
        with self.assertRaises(Failure) as e:
            self.go(W)
        self.assertEqual(e.exception.code, "free_appid_limit")
        self.assertIsNone(W.pushed)

    def test_windows_dispatch(self):
        with unittest.mock.patch.object(ds.os, "name", "nt"), unittest.mock.patch.object(ds, "install_ios_win", lambda c, g, s: "win") as _:
            self.assertEqual(ds.install_ios(None, dict(id="x"), self.s), "win")


class ExportTest(unittest.TestCase):
    """导出自签包（#2329）：下游独立 App 不连手机导出 = ipa（ad-hoc 签进免费团队的权限）+ 资源档案文件夹（硬链接）+ 说明。期望按规格手写"""
    def ctx(self, d, lang="zh-Hans"):
        c = FakeContext(Path(d) / "priv", dict(gameId=TITLE, mode="export", uiLanguage=lang))
        c.task, c.steps = "t1", []
        c.begin = lambda what, i, n: c.steps.append((i, n))
        c.catalog = lambda: dict(games=[dict(id=TITLE)])
        return c

    def test_export_goes_to_export_ios(self):
        import install as inst
        with tempfile.TemporaryDirectory() as d:
            c = self.ctx(d)
            with unittest.mock.patch.object(ds, "requested", lambda c, g, plat=None: scheme()), \
                 unittest.mock.patch.object(ds, "export_ios", lambda c, g, s: ("exported", g["id"], s["id"])), \
                 unittest.mock.patch.object(ds, "install_ios", lambda *a: self.fail("导出不该去装机")):
                self.assertEqual(inst.install(c), ("exported", TITLE, "demo"))

    def record(self, d):
        out = Path(d) / "out"; (out / "pack" / "data" / "sub").mkdir(parents=True)
        (out / "pack" / "data" / "a.archive").write_bytes(b"A" * 100)
        (out / "pack" / "data" / "sub" / "b.bin").write_bytes(b"B" * 23)
        ipa = out / "demo.ipa"
        with zipfile.ZipFile(ipa, "w") as z:
            z.writestr("Payload/D.app/Info.plist", plistlib.dumps(dict(CFBundleDisplayName="Demo App", CFBundleIdentifier="com.down.demo")))
            z.writestr("Payload/D.app/D", b"\xcf\xfa\xed\xfe")
        return dict(commit=COMMIT, ipa=str(ipa), pack=str(out / "pack"))   # 当前包件出的

    def test_export_ios_outputs(self):
        import install as inst
        s = scheme(needs=dict(versions=[dict(updateVersion=2228224, updateDisplay="1.0.34.0")]), targets=dict(ios=dict(entitlements=[
            "com.apple.developer.kernel.increased-memory-limit", "com.apple.developer.kernel.extended-virtual-addressing"])))
        with tempfile.TemporaryDirectory() as d:
            c = self.ctx(d); rec = self.record(d); folder = Path(d) / "lib" / "Demo game"
            signed = []
            with unittest.mock.patch.object(ds, "last_record", lambda c, g, s, plat="ios": rec), \
                 unittest.mock.patch.object(inst, "app_meta", lambda c, g: (folder, "Demo game", "1.0")), \
                 unittest.mock.patch.object(ds, "_entitle_adhoc", lambda c, app, ents, log: signed.append((Path(app).name, list(ents)))):
                r = ds.export_ios(c, dict(id=TITLE), s)
            # ① 权限按免费团队：只申请提高内存上限（扩展虚拟寻址只有付费团队有）；签的是包里的 D.app
            self.assertEqual(signed, [("D.app", ["com.apple.developer.kernel.increased-memory-limit"])])
            ipa = folder / "Demo.ipa"
            self.assertEqual(r["ipaPath"], str(ipa))
            with zipfile.ZipFile(ipa) as z:
                self.assertIn("Payload/D.app/Info.plist", z.namelist())
            # ② 资源档案摆成下游 App 的标准摆法「<主屏名> Resources/data/」（硬链接：同一个 inode）
            res = folder / "Demo App Resources"
            src = Path(rec["pack"]) / "data"
            for rel in ("a.archive", "sub/b.bin"):
                self.assertEqual((res / "data" / rel).stat().st_ino, (src / rel).stat().st_ino, rel)
            self.assertEqual((r["resourcePath"], r["resourceFiles"], r["resourceBytes"], r["resourceLinked"]), (str(res), 2, 123, True))
            # ③ 说明：中文界面 → 「请先读我.txt」；下一步四句，第三句点名资源文件夹与主屏名（「文件」App 里的文件夹名）
            readme = (folder / "请先读我.txt").read_text(encoding="utf-8")
            for want in ("Demo.ipa", "「Demo App Resources」", "「Demo App」", "1.0.34.0", "iOS 26", "3 个"):
                self.assertIn(want, readme)
            self.assertEqual(len(r["nextSteps"]), 4)
            self.assertIn("「Demo App Resources」", r["nextSteps"][2]); self.assertIn("「Demo App」", r["nextSteps"][2])
            self.assertEqual((r["appName"], r["signMode"], r["exported"], r["layout"]), ("Demo App", "external", True, "standalone"))
            self.assertEqual(c.steps, [(1, 3), (2, 3), (3, 3)])

    def test_english_readme(self):
        import install as inst
        s = scheme(targets=dict(ios=dict(entitlements=[])))
        with tempfile.TemporaryDirectory() as d:
            c = self.ctx(d, "en"); rec = self.record(d); folder = Path(d) / "lib" / "G"
            with unittest.mock.patch.object(ds, "last_record", lambda c, g, s, plat="ios": rec), \
                 unittest.mock.patch.object(inst, "app_meta", lambda c, g: (folder, "G", "1")), \
                 unittest.mock.patch.object(ds, "_entitle_adhoc", lambda *a: None):
                r = ds.export_ios(c, dict(id=TITLE), s)
            self.assertTrue((folder / "README.txt").is_file()); self.assertFalse((folder / "请先读我.txt").exists())
            self.assertIn("“Demo App Resources”", r["nextSteps"][2])

    def test_not_built_yet(self):
        with tempfile.TemporaryDirectory() as d:
            with unittest.mock.patch.object(ds, "last_record", lambda c, g, s, plat="ios": None):
                with self.assertRaises(Failure) as e:
                    ds.export_ios(self.ctx(d), dict(id=TITLE), scheme(targets=dict(ios=dict())))
            self.assertEqual(e.exception.code, "job_failed")



class OldPackageTest(unittest.TestCase):
    """12-01 换包件 v2.3.4 → v2.3.6（iOS 壳和导入包新旧不通用）：旧包件出的包装机 / 导出不悄悄用，停在确认页 downstream_old_package；
    玩家点「仍装旧版」（acceptOldPackage）照装那套旧包，点「去导出新版」走导出页。当前包件出的照用；没出过照旧说先导出。期望按构造手写"""
    def go(self, d, rec):
        p = Path(d) / "record.json"
        if rec is not None:
            out = Path(d) / "out"; (out / "pack").mkdir(parents=True, exist_ok=True); (out / "demo.ipa").write_bytes(b"ipa")
            p.write_text(json.dumps(dict(rec, ipa=str(out / "demo.ipa"), pack=str(out / "pack"))), encoding="utf-8")
        import layout
        return unittest.mock.patch.object(layout, "path", lambda c, gid, *parts, create=True: p)

    def test_old_package_asks_first(self):
        with tempfile.TemporaryDirectory() as d, self.go(d, dict(tag="v2.3.4", commit="a" * 40)):
            with self.assertRaises(Failure) as e:
                ds.need_record(FakeContext(d), TITLE, scheme())
            self.assertEqual(e.exception.code, "downstream_old_package")
            self.assertEqual(str(e.exception), "这个 iPhone 包是 Demo v2.3.4 出的，新版是 v1，旧包和新版不通用。")

    def test_old_package_installs_once_player_accepts(self):
        with tempfile.TemporaryDirectory() as d, self.go(d, dict(tag="v2.3.4", commit="a" * 40)):
            rec = ds.need_record(FakeContext(d, dict(acceptOldPackage=True)), TITLE, scheme())
            self.assertEqual((rec["tag"], rec["commit"]), ("v2.3.4", "a" * 40))   # 照装玩家手里那套旧包，不替换成别的

    def test_current_package_is_used_without_asking(self):
        with tempfile.TemporaryDirectory() as d, self.go(d, dict(tag="v1", commit=COMMIT)):
            self.assertEqual(ds.need_record(FakeContext(d), TITLE, scheme())["commit"], COMMIT)

    def test_same_product_from_newer_bundle_installs_without_asking(self):
        """12-02 v2.3.7：包件提交号变了，但 1.0.34 的产物与 v2.3.6 逐字节相同（代号仍 3.3.94012-r46）→ 不弹「不通用」"""
        s = scheme(bundle=dict(tag="v2.3.7", commit=COMMIT, product="3.3.94012-r46", urls=[], sha256=""))
        with tempfile.TemporaryDirectory() as d, self.go(d, dict(tag="v2.3.6", commit="a" * 40, product="3.3.94012-r46")):
            self.assertEqual(ds.need_record(FakeContext(d), TITLE, s)["tag"], "v2.3.6")

    def test_other_product_still_asks(self):
        s = scheme(bundle=dict(tag="v2.3.7", commit=COMMIT, product="3.3.94012-r47", urls=[], sha256=""))
        for rec in (dict(tag="v2.3.6", commit="a" * 40, product="3.3.94012-r46"), dict(tag="v2.3.4", commit="b" * 40)):
            with self.subTest(rec=rec), tempfile.TemporaryDirectory() as d, self.go(d, rec):
                with self.assertRaises(Failure) as e:
                    ds.need_record(FakeContext(d), TITLE, s)
                self.assertEqual(e.exception.code, "downstream_old_package")

    # 12-03 D2R-Mobile v2.3.8：1.0.35.0（main 构建号 721f…）上 v2.3.7 出的包玩几分钟会崩，修在宿主、生成内容没变、代号仍 r46；
    #   登记 bundle.rebuild 点名「这个构建号、早于 v2.3.8 出的」要重出，其余照旧按代号相同直接装
    B34, B35 = "db0507f36b84200ac05f75d76ed5026f", "721f42ea94fe5f6f1af00ba3836032a8"
    V238 = dict(tag="v2.3.8", commit=COMMIT, product="3.3.94012-r46", urls=[], sha256="", rebuild=[dict(mainBuildId=B35, before="v2.3.8")])

    def rec(self, tag, bid):
        return dict(tag=tag, commit="a" * 40, product="3.3.94012-r46", mainBuildId=bid)

    def test_rebuild_listed_build_from_older_bundle_asks(self):
        with tempfile.TemporaryDirectory() as d, self.go(d, self.rec("v2.3.7", self.B35)):
            with self.assertRaises(Failure) as e:
                ds.need_record(FakeContext(d), TITLE, scheme(bundle=self.V238))
            self.assertEqual(e.exception.code, "downstream_old_package")

    def test_rebuild_other_build_installs_without_asking(self):
        with tempfile.TemporaryDirectory() as d, self.go(d, self.rec("v2.3.7", self.B34)):
            self.assertEqual(ds.need_record(FakeContext(d), TITLE, scheme(bundle=self.V238))["tag"], "v2.3.7")

    def test_rebuild_listed_build_from_fixed_bundle_installs(self):
        with tempfile.TemporaryDirectory() as d, self.go(d, self.rec("v2.3.8", self.B35)):
            self.assertEqual(ds.need_record(FakeContext(d), TITLE, scheme(bundle=self.V238))["tag"], "v2.3.8")

    def test_rebuild_old_record_without_build_id_installs(self):
        """边界：12-03 前的出包记录没存构建号，命中不了，照旧按代号相同直接装"""
        r = self.rec("v2.3.7", None); r.pop("mainBuildId")
        with tempfile.TemporaryDirectory() as d, self.go(d, r):
            self.assertEqual(ds.need_record(FakeContext(d), TITLE, scheme(bundle=self.V238))["tag"], "v2.3.7")

    def test_rebuild_player_can_still_accept_old(self):
        with tempfile.TemporaryDirectory() as d, self.go(d, self.rec("v2.3.7", self.B35)):
            self.assertEqual(ds.need_record(FakeContext(d, dict(acceptOldPackage=True)), TITLE, scheme(bundle=self.V238))["tag"], "v2.3.7")

    def test_rebuild_entries_validated(self):
        for bad in ([dict(mainBuildId="xyz", before="v2.3.8")], [dict(mainBuildId=self.B35, before="2.3.8")], ["x"]):
            with self.subTest(bad=bad), tempfile.TemporaryDirectory() as d:
                p = Path(d) / "s.json"
                p.write_text(json.dumps(dict(schema=1, schemes=[scheme(bundle=dict(self.V238, rebuild=bad))])), encoding="utf-8")
                with self.assertRaises(ds.SchemeError):
                    ds.load(p)

    def test_never_built_says_export_first(self):
        with tempfile.TemporaryDirectory() as d, self.go(d, None):
            with self.assertRaises(Failure) as e:
                ds.need_record(FakeContext(d), TITLE, scheme())
            self.assertEqual((e.exception.code, str(e.exception)), ("job_failed", "这款还没用 Demo 出过 iPhone 包：先导出 iPhone 包。"))

    def test_export_with_old_package_asks_too(self):
        with tempfile.TemporaryDirectory() as d, self.go(d, dict(tag="v2.3.4", commit="a" * 40)):
            with self.assertRaises(Failure) as e:
                ds.export_ios(FakeContext(d, dict(gameId=TITLE, mode="export")), dict(id=TITLE), scheme(targets=dict(ios=dict())))
            self.assertEqual(e.exception.code, "downstream_old_package")

    def test_confirm_page_entry(self):
        """确认页靠共享体验表通用渲染：码带 accept / accept_label / alternate，按钮文案与导出落点都在表里"""
        spec = json.loads((JOBS.parents[1] / "launchers/shared/experience.v1.json").read_text(encoding="utf-8"))
        item = next(i for i in spec["errors"]["items"] if i["code"] == "downstream_old_package")
        texts = {i["id"]: i for i in spec["launcher"]["items"]}
        self.assertEqual((item["accept"], item["alternate"]["action"]), ("acceptOldPackage", "openExport"))
        self.assertEqual(texts[item["accept_label"]]["zh-Hans"], "仍装旧版")
        self.assertEqual(texts[item["alternate"]["label"]]["zh-Hans"], "去导出新版")
        self.assertIn("openExport", spec["install_landing"]["actions"])
        import errors
        self.assertIn("downstream_old_package", errors.RECOVERY)   # 确认页上「下一步」那句


class HostTest(unittest.TestCase):
    """方案能在哪些电脑上出包（登记表 targets.ios.hosts，#1272）：本机平台不在里面 → 不能选、原因说只能在 Mac 上出"""
    def test_mac_only_scheme_on_windows(self):
        s = scheme(targets=dict(ios=dict(tool="t.py", hosts=["mac"])))
        ok, why = ds.eligibility(s, game(), host="windows")
        self.assertFalse(ok); self.assertIn("Mac", why)
        self.assertFalse(ds.eligibility(s, game(), "en", host="windows")[0])
        self.assertEqual(ds.eligibility(s, game(), host="mac"), (True, ""))

    def test_hosts_default_is_mac_only(self):
        s = scheme(targets=dict(ios=dict(tool="t.py")))
        self.assertFalse(ds.eligibility(s, game(), host="windows")[0])
        self.assertTrue(ds.eligibility(s, game(), host="mac")[0])

    def test_windows_listed_opens_it(self):
        s = scheme(targets=dict(ios=dict(tool="t.py", hosts=["mac", "windows"])))
        self.assertEqual(ds.eligibility(s, game(), host="windows"), (True, ""))

    def test_linux_is_its_own_host(self):
        # 期望手写：方案 iPhone 只登记 mac / windows、安卓登记了 linux。Linux 上能出的只有安卓；确认页按安卓判；记下的选择只管得了安卓，出 iPhone 照原版并说一句
        s = scheme(targets=dict(ios=dict(tool="t.py", hosts=["mac", "windows"]), android=dict(tool="a.py", hosts=["mac", "linux"])))
        c = unittest.mock.Mock(r=dict(scheme=s["id"]))
        with unittest.mock.patch.object(ds, "match", lambda g, schemes=None, c=None: s):
            for host, here, ios in (("linux", ["android"], False), ("windows", ["ios"], True), ("mac", ["android", "ios"], True)):
                with self.subTest(host), unittest.mock.patch.object(ds, "HOST", host):
                    c.emit.reset_mock()
                    self.assertEqual(ds.here(s), here)
                    self.assertEqual(ds.requested(c, game(), "ios") is s, ios)
                    self.assertEqual(c.emit.call_count, 0 if ios else 1)
                    self.assertEqual(ds.requested(c, game(), "android") is s, "android" in here)
                    self.assertIs(ds.requested(c, game()), s)
        self.assertEqual(ds.eligibility(s, game(), host="linux"), (False, "Demo 目前只能在 Mac / Windows 上出包：用 Mac / Windows 版 S2Arm 才能选它"))

    def test_this_computer_is_recognised(self):
        self.assertEqual(ds.HOST, {"win32": "windows", "darwin": "mac"}.get(sys.platform, "linux"))

    def test_real_registry_opens_windows(self):
        # 下游 v2.3.3 起做包不再要 C 编译器 / .NET / spirv-cross（壳里自带预编件，#1272），Windows 也能出：登记表放开
        real = ds.load()
        self.assertEqual(ds.hosts(real["d2r-mobile"]), ["mac", "windows"])


class DownstreamInput(unittest.TestCase):
    """#1570：共用解包只有 RomFS 镜像 romfs.std 时，交给下游做包工具的目录要有逐文件的 romfs/。期望手写：
    ① 只有 romfs.std → 工具拿到 work/downstream-input：exefs、ctl 里的文件是解包目录对应文件的硬链接（同 inode），romfs/ 下每个文件与镜像里逐字节相同，镜像不放进去；
    ② 解包目录本来就有 romfs/ 真目录 → 原样交解包目录、不展开；③ 两种都没有 → 原样交（缺什么由工具自己报）"""
    def setUp(self):
        from test_onerom import std_romfs
        self.d = Path(tempfile.mkdtemp()); self.addCleanup(lambda: __import__("shutil").rmtree(self.d, ignore_errors=True))
        self.ex = self.d / "extract"; (self.ex / "exefs").mkdir(parents=True); (self.ex / "ctl").mkdir()
        (self.ex / "exefs/main").write_bytes(b"MAIN")
        self.files = {"build_manifest.psv": b"psv" * 1000, "a.bin": bytes(range(256)) * 300, "empty": b""}
        self.std = std_romfs(self.files)
        c = unittest.mock.Mock(); c.engine = str(JOBS.parents[1]); self.c = c

    def test_image_is_expanded(self):
        (self.ex / "romfs.std").write_bytes(self.std)
        got, expanded = ds._downstream_input(self.c, self.ex, self.d / "work")
        self.assertEqual((got, expanded), (self.d / "work/downstream-input", self.d / "work/downstream-input/romfs"))
        self.assertEqual(sorted(p.name for p in got.iterdir()), ["ctl", "exefs", "romfs"])
        self.assertEqual(((got / "exefs/main").read_bytes(), (got / "exefs/main").stat().st_ino), (b"MAIN", (self.ex / "exefs/main").stat().st_ino))
        self.assertEqual({p.name: p.read_bytes() for p in (got / "romfs").iterdir()}, self.files)

    def test_real_romfs_dir_passes_through(self):
        (self.ex / "romfs").mkdir(); (self.ex / "romfs/x").write_bytes(b"x")
        self.assertEqual(ds._downstream_input(self.c, self.ex, self.d / "work"), (self.ex, None))
        self.assertFalse((self.d / "work").exists())

    def test_no_romfs_passes_through(self):
        self.assertEqual(ds._downstream_input(self.c, self.ex, self.d / "work"), (self.ex, None))




class AndroidRegistryTest(unittest.TestCase):
    """安卓 target 的登记：做包工具、包名、APK 的 tag / 网址 / sha256；载荷写坏了 load() 当下报具名错（作业层直接拿它装 APK，不能带病进局）"""
    def test_real_registry_registers_android(self):
        s = ds.load()["d2r-mobile"]
        t = s["targets"]["android"]
        self.assertEqual(t["tool"], "dm/tools/d2rm_android.py")
        self.assertEqual(t["hosts"], ["mac"])            # Windows 启动器至今没有下游界面（iOS 也一样），先只登记 mac
        self.assertEqual(t["package"], "com.xiaoboluo.d2r")
        self.assertEqual(t["apk"]["tag"], "v2.3.8")      # v2.3.9 只有包件；下游发布说明写「安卓装 2.3.8 的 APK」
        self.assertEqual(t["apk"]["sha256"], "6d12bd88746486b2af718efd8914b5116b98467910b0e677e078c7a5a0d46fd8")
        self.assertEqual(ds.hosts(s, "android"), ["mac"])
        self.assertEqual(ds.hosts(s, "ios"), ["mac", "windows"])   # 两个平台各按自己的 hosts 判

    def test_bad_android_entries_are_registry_errors(self):
        bad = [
            (dict(tool="t.py", package="p", apk=dict(urls=["https://x/y.apk"], sha256="abc", tag="v1")), "64 位"),
            (dict(tool="t.py", package="", apk=dict(urls=["https://x/y.apk"], sha256="a" * 64, tag="v1")), "package 不能为空"),
            (dict(tool="", hosts=["mac"]), "要写 tool"),
            (dict(tool="t.py", hosts=["bsd"]), "mac / windows / linux"),
            (dict(tool="t.py", package="p", apk=dict(urls=[], sha256="a" * 64, tag="v1")), "urls 不能为空"),
            (dict(tool="t.py", package="p", apk=dict(urls=["https://x/y.apk"], sha256="a" * 64, tag="2.3.8")), "形如 v2.3.8"),
            (dict(tool="t.py", apk=dict(urls=["https://x/y.apk"], sha256="a" * 64, tag="v1")), "要写 package"),
        ]
        for t, why in bad:
            with self.subTest(why=why), tempfile.TemporaryDirectory() as d:
                with self.assertRaisesRegex(ds.SchemeError, why):
                    ds.load(write_registry(d, [scheme(targets={"android": t})]))


class AndroidCopyTest(unittest.TestCase):
    """确认页文案：6 语言；points = 共用几条，targetPoints.ios / .android = 各平台专属；
    正文与要点都不写「原版方案会报错 / 验证失败」这类没有实测依据的话（安卓原版路线跑不跑得起来，没验过）"""
    LANGS = ("zh", "en", "ja", "es", "fr", "zh-Hant")

    def setUp(self):
        self.copy = ds.load()["d2r-mobile"]["copy"]

    def test_six_languages_and_shape(self):
        self.assertEqual(sorted(self.copy), sorted(self.LANGS))
        for lang, c in self.copy.items():
            for key in ("title", "body", "recommend", "original"):
                self.assertTrue(c.get(key), (lang, key))
            self.assertTrue(c.get("points"), lang)
            self.assertEqual(sorted(c.get("targetPoints") or {}), ["android", "ios"], lang)

    def test_common_points_are_version_support_only(self):
        for lang in self.LANGS:
            pts = self.copy[lang]["points"]
            self.assertEqual(len(pts), 1, lang)
            self.assertIn("1.0.34.0", pts[0], lang)
            self.assertIn("1.0.35.0", pts[0], lang)

    def test_platform_points_do_not_mention_the_other_phone(self):
        ios_words = ("iOS", "iPhone", "iPad", "Apple ID")
        android_words = ("安卓", "Android", "Vulkan", "显卡", "顯示卡", "GPU", "tarjeta", "carte graphique")
        for lang in self.LANGS:
            for p in self.copy[lang]["targetPoints"]["ios"]:
                self.assertFalse(any(w in p for w in android_words), (lang, p))
            for p in self.copy[lang]["targetPoints"]["android"]:
                self.assertFalse(any(w in p for w in ios_words), (lang, p))

    def test_android_points_say_what_the_player_must_do(self):
        joined = "".join(self.copy["zh"]["targetPoints"]["android"])
        for want in ("安卓 12", "Vulkan 1.1", "所有文件访问", "5.6 GB"):
            self.assertIn(want, joined)

    def test_no_unverified_failure_claims(self):
        banned = ("验证失败", "驗證失敗", "verification failed", "fail verification", "verificación",
                  "vérification", "検証に失敗", "报错", "報錯", "error message")
        for lang, c in self.copy.items():
            text = json.dumps(c, ensure_ascii=False)
            for w in banned:
                self.assertNotIn(w, text, (lang, w))


def android_scheme(**over):
    """带安卓登记的假方案（ios 也登记：两个平台各有自己的 hosts / 产物）"""
    return scheme(targets=dict(ios=dict(tool="dm/tools/d2rm_pack.py", hosts=["mac", "windows"]),
                               android=dict(tool="dm/tools/d2rm_android.py", hosts=["mac"], package="com.xiaoboluo.d2r",
                                            apk=dict(urls=["https://x/y.apk"], sha256="a" * 64, tag="v2.3.8"))), **over)


class AndroidContext:
    """跑 build_android / install_android 要的作业上下文：run 记命令（可选在出包时假造产物），begin / 里程碑只记"""
    def __init__(self, d, request=None):
        import threading
        self.private, self.r, self.task = Path(d) / "priv", request or {}, "t1"
        self.private.mkdir(parents=True)
        self.engine, self.library = JOBS.parents[1], Path(d) / "lib"
        self.guard, self.steps, self.runs, self.envs = threading.RLock(), [], [], []
        self.catalog = lambda: dict(games=[game((2293760, "1.0.35.0"))])

    def begin(self, name, i=0, n=0): self.steps.append(name)
    def emit(self, *a, **k): pass
    def progress(self, *a, **k): pass
    def check(self): pass
    def env(self): return {"PATH": "/usr/bin:/bin"}

    def run(self, cmd, log=None, env=None, cwd=None, **kw):
        self.runs.append([str(x) for x in cmd]); self.envs.append(env or {})
        return 0


class AndroidBuildTest(unittest.TestCase):
    """命中安卓方案的安卓单：只跑下游做包工具（--shell bundle/shell.zip 游戏目录 输出目录），不跑 adapter.build；
    APK 另下并核 sha256；记录成对产物（tag / commit / product / 构建号 / androidDir / dataDir）"""
    def setUp(self):
        self.d = tempfile.TemporaryDirectory(); d = Path(self.d.name)
        self.c = AndroidContext(d)
        self.ex = d / "extract"; (self.ex / "exefs").mkdir(parents=True)
        (self.ex / "exefs" / "main").write_bytes(b"NSO0" + b"\0" * 0x3c + bytes.fromhex("721f42ea94fe5f6f1af00ba3836032a8") + b"\0" * 16 + b"code")
        (self.ex / "romfs" / "data").mkdir(parents=True)
        for n in ("a.data", "b.data", ".build.config", "build_manifest.psv"):
            (self.ex / "romfs" / "data" / n).write_bytes(b"x" * 5)
        self.bundle = d / "bundle"; (self.bundle / "src/dm/tools").mkdir(parents=True)
        (self.bundle / "bundle.json").write_text(json.dumps(dict(tag="v2.3.9", commit=COMMIT, product="3.3.94012-r46")))
        (self.bundle / "shell.zip").write_bytes(b"PK")
        (self.bundle / "src/dm/tools/d2rm_android.py").write_text("print(1)\n")
        self.apk = d / "D2RMobile-android.apk"; self.apk.write_bytes(b"APK" * 100)
        self.out = d / "lib" / "downstream" / "demo"

    def tearDown(self): self.d.cleanup()

    def go(self, s=None, **kw):
        import build
        import milestones as ms
        s = s or android_scheme()
        def fake_run(cmd, log=None, env=None, cwd=None, **k):
            self.c.runs.append([str(x) for x in cmd]); self.c.envs.append(env or {})
            out = Path(cmd[-1]) / "android"   # 下游工具写出的导入包
            out.mkdir(parents=True, exist_ok=True)
            (out / "pack_info.txt").write_text("PRODUCT=3.3.94012-r46\n")
            (out / "derived.tsv").write_text("x\n")
            return 0
        with unittest.mock.patch.object(ds, "fetch_bundle", lambda c, s: self.bundle), \
             unittest.mock.patch.object(ds, "apk_cache", lambda c, s: self.apk), \
             unittest.mock.patch.object(build, "ensure_extract", lambda *a, **k: self.ex), \
             unittest.mock.patch.object(ds, "_selected", lambda g: []), \
             unittest.mock.patch.object(ms, "plan", lambda c, *a, **k: None), \
             unittest.mock.patch.object(ms, "enter", lambda c, mid: self.c.steps.append("enter:" + mid)), \
             unittest.mock.patch.object(ds, "out_dir", lambda c, gid, s: self.out), \
             unittest.mock.patch.object(self.c, "run", fake_run):
            return ds.build_android(self.c, game((2293760, "1.0.35.0")), s, **kw)

    def test_runs_downstream_tool_and_records_the_pair(self):
        r = self.go()
        self.assertEqual(len(self.c.runs), 1)
        cmd = self.c.runs[0]
        self.assertTrue(cmd[1].endswith("src/dm/tools/d2rm_android.py"), cmd)
        self.assertEqual(cmd[2], "--shell")
        self.assertTrue(cmd[3].endswith("shell.zip"))
        self.assertEqual(cmd[4], str(self.ex)); self.assertEqual(cmd[5], str(self.out))
        self.assertIn("DM_ROOT", self.c.envs[0])   # 工具的缓存与中间产物落在这款的下游工作目录
        rec = json.loads((self.out / "record-android.json").read_text())
        self.assertEqual((rec["tag"], rec["product"]), ("v2.3.9", "3.3.94012-r46"))
        self.assertEqual(rec["apkSha256"], "a" * 64)
        self.assertEqual(rec["package"], "com.xiaoboluo.d2r")
        self.assertEqual(rec["mainBuildId"], "721f42ea94fe5f6f1af00ba3836032a8")
        self.assertEqual(rec["androidDir"], str(self.out / "android"))
        self.assertEqual(rec["dataDir"], str(self.ex / "romfs" / "data"))
        self.assertEqual(r["androidDir"], str(self.out / "android"))
        self.assertIn("enter:android", self.c.steps)

    def test_no_target_means_job_failed(self):
        with self.assertRaises(Failure) as e:
            ds.build_android(self.c, game((2293760, "1.0.35.0")), scheme(targets=dict(ios=dict(tool="t.py"))))
        self.assertEqual(e.exception.code, "job_failed")

    def test_unsupported_game_build_stops_before_running_the_tool(self):
        (self.ex / "exefs" / "main").write_bytes(b"NSO0" + b"\0" * 0x3c + b"\0" * 16 + b"\0" * 16)
        s = android_scheme(needs=dict(versions=[dict(updateVersion=2293760, updateDisplay="1.0.35.0",
                                                     mainBuildId="721f42ea94fe5f6f1af00ba3836032a8")]))
        with self.assertRaises(Failure) as e:
            self.go(s)
        self.assertEqual(e.exception.code, "downstream_ineligible")
        self.assertEqual(self.c.runs, [])


class FakeAdb:
    """adb 的替身：按命令记调用顺序；stat 返回给定的大小；push 可指定哪一次失败。
    shell 照真 adb 的语义：shell 后面的参数先用空格拼成一条命令、再由手机上的 sh 按 shell 规则拆（12-09 vivo：
    「D2R Mobile」路径不加引号被拆成两段，ls / stat / rm -rf 全落空，旧替身原样收参数没抓到）。记下来的是手机 sh 拆出的那一列"""
    def __init__(self, sizes=None, fail=(), text="", listing=""):
        self.calls, self.sizes, self.fail, self.text, self.listing = [], sizes or {}, set(fail), text, listing

    def __call__(self, adb, serial, *args, timeout=600):
        args = [str(a) for a in args]
        if args[:1] == ["shell"]:
            args = ["shell", *shlex.split(" ".join(args[1:]))]
        self.calls.append(args)
        key = " ".join(args[:2])
        if key in self.fail:
            return 1, self.text or ("Failure [INSTALL_FAILED_UPDATE_INCOMPATIBLE]" if args[:1] == ["install"] else "boom")
        if args[:2] == ["shell", "stat"]:
            path = args[-1]
            return (0, str(self.sizes[path])) if path in self.sizes else (1, "")
        if args[:2] == ["shell", "ls"]:
            return 0, self.listing
        return 0, "ok"


class AndroidInstallTest(unittest.TestCase):
    """装到安卓手机的五步：① 装 APK（签名冲突 = 具名失败、绝不卸载）② 推游戏资源（手机上同名同大小跳过）
    ③ 先删手机上的旧导入包再推 ④ 打开「所有文件访问」（失败只打黄、不停）⑤ 拉起 App"""
    def setUp(self):
        self.d = tempfile.TemporaryDirectory(); d = Path(self.d.name)
        self.c = AndroidContext(d)
        self.data = d / "data"; self.data.mkdir()
        for n in ("a.data", "b.data", ".build.config", "unrelated.bin"):
            (self.data / n).write_bytes(b"x" * 7)
        self.android = d / "android"; (self.android / "out").mkdir(parents=True)
        (self.android / "out/game").write_bytes(b"g")
        self.apk = d / "app.apk"; self.apk.write_bytes(b"A")
        self.rec = dict(scheme="demo", name="Demo", gameId=TITLE, package="com.xiaoboluo.d2r", apk=str(self.apk),
                        androidDir=str(self.android), dataDir=str(self.data), apkSha256="a" * 64, tag="v2.3.8", commit=COMMIT)

    def tearDown(self): self.d.cleanup()

    def go(self, adb):
        import android_export
        with unittest.mock.patch.object(android_export, "fetch_adb", lambda c=None: Path("/usr/bin/adb")), \
             unittest.mock.patch.object(android_export, "_adb", adb), \
             unittest.mock.patch.object(android_export, "adb_watch", lambda a, s, *args, **kw: adb(a, s, *args)), \
             unittest.mock.patch.object(ds, "out_dir", lambda c, gid, s: Path(self.d.name) / "out"):
            return ds.install_android(self.c, "SERIAL1", self.rec)

    def test_five_steps_in_order(self):
        adb = FakeAdb()
        r = self.go(adb)
        verbs = [c[:2] for c in adb.calls]
        self.assertEqual(verbs[0], ["install", "-r"])
        self.assertEqual(adb.calls[1][:3], ["shell", "mkdir", "-p"])
        self.assertTrue(adb.calls[1][3].endswith("D2R Mobile/data"))
        pushed = [c for c in adb.calls if c[0] == "push"]
        self.assertEqual([Path(c[1]).name for c in pushed], [".build.config", "a.data", "b.data", "android"], "只推 18 个 .data + .build.config 一类（按文件名排序），再推导入包")
        rm = next(i for i, c in enumerate(adb.calls) if c[:3] == ["shell", "rm", "-rf"])
        android_push = next(i for i, c in enumerate(adb.calls) if c[0] == "push" and Path(c[1]).name == "android")
        self.assertLess(rm, android_push, "先删手机上旧的 android/ 再推，免得残留旧文件")
        self.assertTrue(adb.calls[rm][3].endswith("D2R Mobile/android"))
        appops = next(i for i, c in enumerate(adb.calls) if c[1] == "appops")
        monkey = next(i for i, c in enumerate(adb.calls) if c[1] == "monkey")
        self.assertLess(android_push, appops); self.assertLess(appops, monkey)
        self.assertEqual(adb.calls[appops], ["shell", "appops", "set", "--uid", "com.xiaoboluo.d2r", "MANAGE_EXTERNAL_STORAGE", "allow"])
        self.assertEqual(adb.calls[monkey][2:], ["-p", "com.xiaoboluo.d2r", "-c", "android.intent.category.LAUNCHER", "1"])
        self.assertEqual(r["package"], "com.xiaoboluo.d2r")
        saved = json.loads((Path(self.d.name) / "out/record-android.json").read_text())
        self.assertEqual(saved["installed"]["serial"], "SERIAL1")

    def test_remote_path_with_space_stays_one_argument(self):
        adb = FakeAdb(listing="a.data\nb.data.holes\n")
        with unittest.mock.patch("sys.stderr", new_callable=io.StringIO):
            self.go(adb)
        R = "/sdcard/Download/S2X/D2R Mobile"
        self.assertIn(["shell", "mkdir", "-p", f"{R}/data"], adb.calls)
        self.assertIn(["shell", "ls", "-1", f"{R}/data"], adb.calls)
        self.assertIn(["shell", "rm", "-f", f"{R}/data/b.data.holes"], adb.calls)
        self.assertIn(["shell", "rm", "-rf", f"{R}/android"], adb.calls, "删旧导入包只删 D2R Mobile/android 这一个目录（拆开会变成删 S2X/D2R 与 Mobile/android）")
        self.assertIn(["shell", "stat", "-c", "%s", f"{R}/data/a.data"], adb.calls)

    def test_same_size_on_phone_is_skipped(self):
        adb = FakeAdb(sizes={"/sdcard/Download/S2X/D2R Mobile/data/a.data": 7,
                             "/sdcard/Download/S2X/D2R Mobile/data/b.data": 6})
        self.go(adb)
        pushed = [Path(c[1]).name for c in adb.calls if c[0] == "push"]
        self.assertEqual(pushed, [".build.config", "b.data", "android"], "大小一样的那份不推；大小不一样的照推")

    def test_stale_same_kind_files_on_phone_are_removed_before_push(self):
        adb = FakeAdb(listing="a.data\nb.data.holes\nold.data\nold.data.holes\n.build.config\nsave.d2s\nnotes.txt\nsub/b.data.holes\n")
        with unittest.mock.patch("sys.stderr", new_callable=io.StringIO) as err:
            self.go(adb)
        removed = [Path(c[3]).name for c in adb.calls if c[:3] == ["shell", "rm", "-f"]]
        self.assertEqual(removed, ["b.data.holes"], "只删本次推了 b.data 却没推的 b.data.holes；存档 / 未知扩展名 / 本次没推的 old.* / 子目录原样不动")
        self.assertIn("b.data.holes", err.getvalue(), "删了哪些文件写一行日志")
        first_push = next(i for i, c in enumerate(adb.calls) if c[0] == "push")
        last_rm = max(i for i, c in enumerate(adb.calls) if c[:3] == ["shell", "rm", "-f"])
        self.assertLess(last_rm, first_push, "先清旧的再推")

    def test_nothing_stale_deletes_nothing_and_logs_nothing(self):
        adb = FakeAdb(listing="a.data\nb.data\n.build.config\nsave.d2s\nfoo.holes\n")
        with unittest.mock.patch("sys.stderr", new_callable=io.StringIO) as err:
            self.go(adb)
        self.assertFalse(any(c[:3] == ["shell", "rm", "-f"] for c in adb.calls), "存档、未知扩展名都在、没有同族旧文件：一个都不删")
        self.assertNotIn("清掉手机", err.getvalue())

    def test_signature_conflict_stops_and_never_uninstalls(self):
        adb = FakeAdb(fail={"install -r"})
        with self.assertRaises(Failure) as e:
            self.go(adb)
        self.assertEqual(e.exception.code, "android_signature_conflict")
        self.assertEqual(len(adb.calls), 1, "签名冲突当场停下：不推文件、不拉起")
        self.assertFalse(any("uninstall" in c or "pm uninstall" in " ".join(c) for c in adb.calls), "绝不自动卸载（存档在 App 里）")

    def test_appops_failure_does_not_stop(self):
        adb = FakeAdb(fail={"shell appops"})
        r = self.go(adb)
        self.assertEqual(r["package"], "com.xiaoboluo.d2r")
        self.assertTrue(any(c[1] == "monkey" for c in adb.calls), "授权失败照旧拉起 App（它自己会引导授权）")

    def test_missing_data_stops_before_install(self):
        import shutil
        shutil.rmtree(self.data); self.data.mkdir()
        (self.data / "unrelated.bin").write_bytes(b"x")
        adb = FakeAdb()
        with self.assertRaises(Failure) as e:
            self.go(adb)
        self.assertEqual(e.exception.code, "package_failed")


@unittest.skipIf(os.name == "nt", "替身是 sh 脚本")
class AndroidStallTest(unittest.TestCase):
    """装机 / 推送卡住不许无限等（真起子进程，adb 是 sh 脚本替身，手机目录 = 临时目录）。期望手写：
    install 一直不返回 / 推资源、推导入包写到一半不动 → 停下、reason=stalled、原文写清是哪一步；一直在涨的慢推送远超静默时限也照样推完"""
    STUB = '''#!/bin/sh
shift 2; verb=$1; shift
case $verb in
  shell) eval "set -- $*"
    case $1 in du) [ -e "$PHONE/$(basename "$3")" ] && echo "$(wc -c < "$PHONE/$(basename "$3")" | tr -d ' ') $3";; stat) exit 1;; esac;;
  install) [ "$HANG" = install ] && exec sleep 60; echo Success;;
  push) n=$(basename "$1"); echo x > "$PHONE/$n"
    [ "$HANG" = "$n" ] && exec sleep 60
    [ "$SLOW" = "$n" ] && for i in 1 2 3 4 5 6 7 8 9 10 11 12; do sleep 0.25; echo x >> "$PHONE/$n"; done
    echo "$n" >> "$PHONE/.pushed";;
esac
exit 0
'''

    def go(self, **env):
        import android_export as ax
        t = tempfile.TemporaryDirectory(); self.addCleanup(t.cleanup); d = Path(t.name)
        (d / "phone").mkdir(); (d / "data").mkdir(); (d / "android").mkdir()
        (d / "data/a.data").write_bytes(b"x"); (d / "android/pack_info.txt").write_text("x"); (d / "app.apk").write_bytes(b"A")
        stub = d / "adb"; stub.write_text(self.STUB); stub.chmod(0o755)
        rec = dict(scheme="demo", name="Demo", gameId=TITLE, package="p", apk=str(d / "app.apk"), androidDir=str(d / "android"), dataDir=str(d / "data"))
        P = unittest.mock.patch.object
        with P(ax, "fetch_adb", lambda c=None: stub), P(ax, "QUIET", 1.5, create=True), P(ax, "QUIET_POLL", 0.1, create=True), \
                P(ax, "install_limit", lambda apk: 1.5, create=True), P(ds, "out_dir", lambda c, gid, s: d / "out"), \
                unittest.mock.patch.dict(os.environ, dict(PHONE=str(d / "phone"), HANG="", SLOW=""), clear=False), \
                unittest.mock.patch.dict(os.environ, env):
            t0 = time.monotonic()
            try:
                ds.install_android(AndroidContext(d), "SER", rec)
                return None, time.monotonic() - t0, (d / "phone/.pushed").read_text().split()
            except Failure as e:
                return e, time.monotonic() - t0, []

    def stalled(self, hang, word):
        e, took, _ = self.go(HANG=hang)
        self.assertIsNotNone(e, f"{hang} 卡住却报成功")
        self.assertLess(took, 30, f"{hang} 卡住没停")
        self.assertEqual((e.code, e.facts["reason"]), ("android_install_failed", "stalled"))
        self.assertIn(word, e.internal)

    def test_install_that_never_returns_stops(self): self.stalled("install", "install 跑了")
    def test_data_push_that_stops_growing_stops(self): self.stalled("a.data", "push 连续")
    def test_package_push_that_stops_growing_stops(self): self.stalled("android", "push 连续")

    def test_slow_push_that_keeps_growing_is_never_cut(self):
        e, took, pushed = self.go(SLOW="a.data")
        self.assertIsNone(e, e and e.internal)
        self.assertGreater(took, 2.5, "替身没真慢下来，这条等于没测")
        self.assertEqual(pushed, ["a.data", "android"])

    def test_install_limit_grows_with_package_size(self):
        import android_export as ax
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / "x.apk"
            with open(f, "wb") as h: h.truncate(3000 << 20)   # 稀疏文件，不占盘
            self.assertEqual(ax.install_limit(f), 3600)


class InstallIosBgTaskIds(unittest.TestCase):
    """install_ios 改包名时后台任务标识前缀跟着换（直接赋 CFBundleIdentifier 留旧前缀：真机「继续处理任务注册不了」、后台只剩约 30 秒）。
    期望手写（包名按 bundle_id 规则 io.s2arm.ds.<方案>.<团队号小写>）；ditto 真解，写完 Info.plist 后 install_entitlements 处截停读盘"""
    def test_bgtask_prefix_follows_bundle_id(self):
        import types
        import install as inst
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); ipa = d / "in.ipa"
            with zipfile.ZipFile(ipa, "w") as z:
                z.writestr("Payload/D.app/Info.plist", plistlib.dumps({"CFBundleIdentifier": "com.down.demo", "CFBundleExecutable": "D",
                    "BGTaskSchedulerPermittedIdentifiers": ["com.down.demo.onphonepack.*", "other.vendor.task", "com.down.demox.y"]}))
                z.writestr("Payload/D.app/D", b"bin")
            (d / "private").mkdir()
            c = types.SimpleNamespace(engine=d / "engine", private=d / "private", task="t", r={}, begin=lambda *a: None, env=lambda: {})
            seen = {}
            class Stop(Exception): pass
            def ents(t, team):
                app = next((p for p in (d / "private").glob("s2a-ds-install-*/Payload/D.app")))
                seen["info"] = plistlib.loads((app / "Info.plist").read_bytes()); raise Stop
            P = unittest.mock.patch.object
            with P(ds, "need_record", return_value={"ipa": str(ipa)}), P(inst, "xcode_teams", return_value=[]), \
                    P(inst, "pick_team", return_value={"id": "ABCDE12345"}), P(inst, "phone", return_value={"id": "dev"}), \
                    P(inst, "udid_of", return_value="u"), P(ds, "install_entitlements", ents):
                with self.assertRaises(Stop):
                    ds.install_ios(c, {"id": TITLE}, {"id": "demo", "name": "Demo", "targets": {"ios": {}}})
            got = seen["info"]
            self.assertEqual(got["CFBundleIdentifier"], "io.s2arm.ds.demo.abcde12345")
            self.assertEqual(got["BGTaskSchedulerPermittedIdentifiers"],
                             ["io.s2arm.ds.demo.abcde12345.onphonepack.*", "other.vendor.task", "com.down.demox.y"])
            self.assertEqual(got["CFBundleExecutable"], "D")


if __name__ == "__main__":
    unittest.main()
