"""启动器出安卓包（pack/jobs/android_export.py、pack/targets/android/adapter.py）：开关缺省开（0.7.0 Beta）、关着不碰 adb、出包编排只在开关开时认安卓、
adb devices 输出解析；两件套（<名字>.s2arm + <名字>.img，格式同 iOS）的形状与配对、作业回报字段、随包模式不要 .NET SDK、推到手机的失败原因与命令顺序。
期望值都按接口约定手写（s2arm.json 字段、host_abi、资源包号 = 原始资源各行的 sha256），不跑被测实现推导；每条判据带负对照（把实现改坏一处，同一判据要红）。"""
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import struct
import sys
import tarfile
import shutil
import tempfile
import threading
import types
import unittest
from unittest import mock

JOBS = Path(__file__).resolve().parents[1]
ROOT = JOBS.parents[1]
sys.path.insert(0, str(JOBS))
import downstream as ds
sys.path.insert(0, str(ROOT))
import android_export  # noqa: E402
import export_plan  # noqa: E402
import milestones as ms  # noqa: E402


def job_attrs(test):
    """整单进度（milestones 发计划 / 进段 / 记历史）要的几样，真 Context 都有：锁、事件、私有目录（本机历史写在这里）"""
    tmp = tempfile.TemporaryDirectory()
    test.addCleanup(tmp.cleanup)
    return dict(guard=threading.RLock(), emit=lambda *a, **k: None, private=Path(tmp.name))


class SwitchTests(unittest.TestCase):
    def test_default_on(self):
        self.assertTrue(android_export.ON_BY_DEFAULT, "安卓出包缺省开：12-04 维护者定 0.7.0 开放（Beta）")
        for v, want in (("", True), ("1", True), ("0", False), ("yes", True)):
            with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": v}):
                self.assertEqual(android_export.enabled(), want, repr(v))
        with mock.patch.dict(os.environ, clear=False):
            os.environ.pop("S2A_ANDROID_EXPORT", None)
            self.assertTrue(android_export.enabled())

    def test_off_reports_disabled_without_adb(self):
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "0"}), \
                mock.patch.object(android_export, "fetch_adb", side_effect=AssertionError("关着不该碰 adb")):
            self.assertEqual(android_export.devices_job(None), dict(enabled=False, adb=None, devices=[]))

    def test_off_build_refused(self):
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "0"}):
            with self.assertRaises(android_export.Failure) as raised:
                android_export.build_job(None)
            self.assertEqual(raised.exception.code, "android_disabled")

    def test_export_plan_supports_android_only_when_on(self):
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "0"}):
            self.assertFalse(export_plan.supported("android"))
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}):
            self.assertTrue(export_plan.supported("android"))
        self.assertEqual(export_plan.OPERATION["android"], "android")
        self.assertIn("installSerial", export_plan.CHILD_KEYS_DROPPED, "父请求的序列号不能漏给苹果平台的子作业")


class BannerTests(unittest.TestCase):
    def test_build_passes_library_banner(self):
        # 出包向游戏库要这款的横图（library.banner_for_export：缺了先等 / 补抓，#2913）：给了路径就交给安卓出包（S2A_ANDROID_BANNER），没有就不交
        import library
        with tempfile.TemporaryDirectory() as tmp:
            banner = Path(tmp) / "banner.jpg"
            c = mock.Mock(engine=Path(tmp), r={"gameId": "0100000000ABCDEF"}, library=Path(tmp), **job_attrs(self))
            c.catalog.return_value = {"games": []}
            seen, asked = [], []
            answers = iter([None, banner])
            fake = mock.Mock(build=lambda c, extra_env=None, on_line=None: seen.append(dict(extra_env)) or {})
            real_path = android_export.layout.path   # layout 是共用模块：只把查横图那一次换成 banner，别的调用仍走真的
            def layout_path(c, gid, *parts, **kw):
                return banner if parts == ("banner.jpg",) else real_path(c, gid, *parts, **kw)
            with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), \
                    mock.patch.dict(sys.modules, {"pack.targets.android": mock.Mock(adapter=fake), "pack.targets.android.adapter": fake}), \
                    mock.patch.object(android_export, "engine_dir", return_value=None), \
                    mock.patch.object(library, "banner_for_export", lambda c_, gid: asked.append((c_, gid)) or next(answers)), \
                    mock.patch.object(ds, "chosen", lambda c, g: ""):   # 这条测横图：这单没选下游方案
                android_export.build_job(c)
                android_export.build_job(c)
            self.assertEqual(asked, [(c, "0100000000ABCDEF")] * 2)
            self.assertNotIn("S2A_ANDROID_BANNER", seen[0])
            self.assertEqual(seen[1]["S2A_ANDROID_BANNER"], str(banner))

ADB_TROUBLE = [   # (fetch_adb 的行为, list_devices 的行为, 期望 adb 字段, 期望 adbError.code)：按接口约定手写
    (android_export.Failure("下载安卓调试工具（adb）失败", code="adb_download_failed"), None, None, "adb_download_failed"),
    ("adb", android_export.Failure("adb devices 失败：x", code="adb_failed"), "adb", "adb_failed"),
    ("adb", OSError(8, "Exec format error"), "adb", "adb_failed"),
    (android_export.filelock.Busy({}), None, None, "adb_failed"),
]


def adb_trouble_problems(job):
    """adb 出各种错时 devices_job 的判据 → 不符的条目；空 = 合格（作业不失败、enabled=True、devices=[]、adbError 码与上屏句）"""
    bad = []
    for fetch, listing, adb, code in ADB_TROUBLE:
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), \
                mock.patch.object(android_export, "fetch_adb", **({"side_effect": fetch} if isinstance(fetch, BaseException) else {"return_value": fetch})), \
                mock.patch.object(android_export, "list_devices", side_effect=listing):
            try:
                got = job(None)
            except Exception as e:
                bad.append(f"{code}: 作业失败 {type(e).__name__}")
                continue
        err = got.get("adbError") or {}
        if (got.get("enabled"), got.get("devices"), got.get("adb"), err.get("code"), bool(err.get("message"))) != (True, [], adb, code, True):
            bad.append(f"{code}: {got}")
    return bad


class DevicesTests(unittest.TestCase):
    def test_parse_adb_devices(self):
        out = ("List of devices attached\n"
               "10AF4N00TA002NC        device usb:1-1 product:PD2454 model:V2454A device:PD2454 transport_id:1\n"
               "emulator-5554          unauthorized transport_id:2\n"
               "192.168.1.9:5555       offline product:x model:Pixel_8 device:shiba\n\n")
        done = mock.Mock(returncode=0, stdout=out, stderr="")
        with mock.patch.object(android_export.subprocess, "run", return_value=done):
            self.assertEqual(android_export.list_devices("adb"), [
                dict(serial="10AF4N00TA002NC", state="device", model="V2454A"),
                dict(serial="emulator-5554", state="unauthorized", model=""),
                dict(serial="192.168.1.9:5555", state="offline", model="Pixel 8")])

    def test_sdk_adb_preferred_over_download(self):
        with tempfile.TemporaryDirectory() as tmp:
            adb = Path(tmp) / "platform-tools" / android_export.ADB_EXE
            adb.parent.mkdir()
            adb.write_text("")
            with mock.patch.dict(os.environ, {"ANDROID_HOME": tmp}), \
                    mock.patch.object(android_export, "toolchain_dir", return_value=Path(tmp) / "none"), \
                    mock.patch.object(android_export.urllib.request, "urlopen", side_effect=AssertionError("SDK 里有就不下载")):
                self.assertEqual(android_export.fetch_adb(), adb)

    def test_adb_trouble_still_reports_enabled(self):
        """出两件套不用 adb：adb 下载失败 / adb devices 报错 / adb 起不来 / 锁等超时，作业都不失败，照回 enabled=True、devices=[]，原因进 adbError"""
        self.assertEqual(adb_trouble_problems(android_export.devices_job), [])
        # adb 正常：没有 adbError 键
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), mock.patch.object(android_export, "fetch_adb", return_value="adb"), \
                mock.patch.object(android_export, "list_devices", return_value=[dict(serial="S", state="device", model="M")]):
            self.assertEqual(android_export.devices_job(None), dict(enabled=True, adb="adb", devices=[dict(serial="S", state="device", model="M")]))

    def test_negative_control_old_devices_job_is_caught(self):
        print('【负对照开始】', flush=True)   # 按设计红的反证输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(print, '【负对照结束】', flush=True)
        def old(c):   # 改前的写法：adb 一出错整个作业失败，连 enabled 都不回
            adb = android_export.fetch_adb(c)
            return dict(enabled=True, adb=str(adb), devices=android_export.list_devices(adb))
        self.assertEqual(len(adb_trouble_problems(old)), len(ADB_TROUBLE))

    def test_engine_dir_from_bundle(self):
        with tempfile.TemporaryDirectory() as tmp:
            c = mock.Mock(engine=tmp)
            self.assertIsNone(android_export.engine_dir(c))
            d = Path(tmp) / "Binaries/Android/engine"
            d.mkdir(parents=True)
            (d / "engine.json").write_text("{}")   # 旧的每款组装模板清单：不再认
            self.assertIsNone(android_export.engine_dir(c))
            (d / "identity.json").write_text("{}")
            self.assertEqual(android_export.engine_dir(c), d)


GID = "0100000000ABCDEF"
NAME = "Fixture Game"
MODULE = b"\x7fmodule" * 1000
RAW = {"exefs/main.npdm": b"npdm" * 9, "ctl/control.nacp": b"nacp" * 50, "aoc.tsv": b"aoc\n"}   # 进 .img 的游戏原始资源
DERIVED = {"s2a_caps.tsv": b"plat\tandroid\n", "icon.jpg": b"\xff\xd8jpg", "exefs/addr_need.tsv": b"need\n",
           "shaders/direct/b-x-vk/lib.idx": b"lib"}   # 照旧按文件进 .s2arm 的 pack/
PROGRAM = {"modules/main.patched.bin": MODULE, "modules/main.fixups.tsv": b"# TARGET\tandroid\n", "modules/nro/a.patched.bin": b"nro"}
def tiny_std(name, payload):
    """按标准 RomFS 公开格式手写的最小镜像（同 tests/img_test.py ⑯）：根目录 + 一个文件（头 0x50、目录 / 文件哈希表与元数据、数据区 0x200 起）"""
    nm = name.encode(); nmp = nm + b"\0" * (-len(nm) % 4)
    dmeta = struct.pack("<6I", 0, 0xFFFFFFFF, 0xFFFFFFFF, 0, 0xFFFFFFFF, 0)
    fmeta = struct.pack("<IIQQII", 0, 0xFFFFFFFF, 0, len(payload), 0xFFFFFFFF, len(nm)) + nmp
    dho, dmo = 0x50, 0x54; fho = dmo + len(dmeta); fmo = fho + 4; data = 0x200
    b = struct.pack("<10Q", 0x50, dho, 4, dmo, len(dmeta), fho, 4, fmo, len(fmeta), data) + struct.pack("<I", 0) + dmeta + struct.pack("<I", 0) + fmeta
    return b + b"\0" * (data - len(b)) + payload


# make_pack 包里的 RomFS 行：产物根没有 RomFS（不跑 romfs_index），这行核「不列进 index、不进 .s2arm」。12-07 起产物根没有 RomFS 时 pack/img.py write 取资源包里这份
#   原版镜像写 RomFS 段（adoptProduct 收的程序件根同形），所以要是合法的标准 RomFS（原先假字节 b"std-romfs-image" 只因不读才没事）
ROMFS = {"romfs.std": tiny_std("data.bin", b"std-romfs-image")}
REWRITE_ABI = "android-sp-safe-v1"   # 安卓改写约定（make_pack.REWRITE_ABI / BootContract.REWRITE_ABI），手机导入按 s2arm.json rewriter_id 严格比对


def zstd_decompress(data):
    try:
        from compression import zstd
        return zstd.decompress(data)
    except ImportError:
        import zstandard
        return zstandard.ZstdDecompressor().decompressobj().decompress(data)


def fake_make_pack(out):
    """make_pack 输出同形的包：index.tsv 列全部文件（含 modules/），game-build-artifact.json 在 index 外"""
    rows = []
    for rel, data in sorted({**RAW, **DERIVED, **PROGRAM, **ROMFS}.items()):
        (out / rel).parent.mkdir(parents=True, exist_ok=True)
        (out / rel).write_bytes(data)
        rows.append(f"{rel}\t{len(data)}\t{hashlib.sha256(data).hexdigest()}\n")
    (out / "index.tsv").write_text("".join(rows))
    (out / "game-build-artifact.json").write_text(json.dumps({"titleId": GID, "rewriteAbi": REWRITE_ABI, "romfs": "romfs.std",
                                                              "modules": [{"name": "main", "source": "revision", "image": "modules/main.patched.bin"}]}))
    (out / "manifest.json").write_text("{}")


def two_piece_problems(folder):
    """两件套形状的判据（期望按接口约定手写）→ 不符的条目列表；空 = 合格"""
    bad = []
    names = sorted(p.name for p in Path(folder).iterdir())
    if names != [NAME + ".img", NAME + ".s2arm"]:
        return [f"文件夹里应只有 <名字>.s2arm + <名字>.img，实为 {names}"]
    raw = zstd_decompress((Path(folder) / (NAME + ".s2arm")).read_bytes())
    with tarfile.open(fileobj=io.BytesIO(raw), format=tarfile.USTAR_FORMAT) as t:
        members = t.getmembers()
        files = {m.name: t.extractfile(m).read() for m in members}
    if members[0].name != "s2arm.json":
        bad.append("第一个条目不是 s2arm.json")
    head = json.loads(files["s2arm.json"])
    for key, want in (("format", "s2arm"), ("schema", 1), ("title_id", GID), ("name", NAME), ("host_abi", "android-arm64"),
                      ("signer", None), ("image", "main.patched.bin"), ("image_sha256", hashlib.sha256(MODULE).hexdigest()),
                      ("source_sha256", hashlib.sha256(MODULE).hexdigest()), ("chain", "c1"), ("rewriter_id", REWRITE_ABI)):
        if head.get(key) != want:
            bad.append(f"s2arm.json {key} = {head.get(key)!r}，应为 {want!r}")
    if head.get("bytes") != sum(len(v) for k, v in files.items() if k != "s2arm.json"):
        bad.append("s2arm.json bytes 不等于其余条目字节合计")
    want_members = {"program/catalogue.json", *("program/" + k[len("modules/"):] for k in PROGRAM), *("pack/" + k for k in DERIVED),
                    "pack/index.tsv", "pack/manifest.json", "pack/game-build-artifact.json"}
    if set(files) - {"s2arm.json"} != want_members:
        bad.append(f".s2arm 条目不对：多 {sorted(set(files) - {'s2arm.json'} - want_members)}，少 {sorted(want_members - set(files))}")
    cat = json.loads(files.get("program/catalogue.json", b"{}"))
    if (cat.get("host_abi"), cat.get("team"), cat.get("title_id")) != ("android-arm64", None, GID):
        bad.append(f"catalogue.json host_abi / team / title_id 不对：{cat}")
    # 资源包号：清单 index_sha256 = pack/index.tsv 的 sha256（iOS 同口径）；.img 头资源包号 = 原始资源各行（按路径排序）的 sha256，
    #   pack/index.tsv 的 game.img 行第 3 列与它相同（手机配对读这一列，pack_apply.c idx_img_pid）
    index = files.get("pack/index.tsv", b"")
    if head.get("pack") != hashlib.sha256(index).hexdigest():
        bad.append("s2arm.json pack 不等于 pack/index.tsv 的 sha256")
    if json.loads(files.get("pack/manifest.json", b"{}")).get("index_sha256") != head.get("pack"):
        bad.append("s2arm.json pack 不等于 pack/manifest.json index_sha256")
    img = (Path(folder) / (NAME + ".img")).read_bytes()
    pid = img[32:96].rstrip(b"\0").decode()
    # 资源包号同 iOS（pack/img.py image_id）：派生件以外各行（含 RomFS 行）按 index 顺序的 sha256
    want_pid = hashlib.sha256("".join(f"{k}\t{len(v)}\t{hashlib.sha256(v).hexdigest()}\n" for k, v in sorted({**RAW, **ROMFS}.items())).encode()).hexdigest()
    if img[:8] != b"S2AIMG01" or struct.unpack_from("<I", img, 8)[0] != 1 or img[16:32].decode() != GID:
        bad.append(".img 头不是 IMG v1 / 游戏号不对")
    if pid != want_pid:
        bad.append(f".img 头资源包号 {pid} 不是原始资源各行的 sha256 {want_pid}")
    row = next((l.split("\t") for l in index.decode().splitlines() if l.startswith("game.img\t")), None)
    if not row or row[2] != pid or int(row[1]) != len(img):
        bad.append("pack/index.tsv 的 game.img 行不是「game.img、.img 字节数、.img 头资源包号」")
    # index.tsv 列手机版本目录里的全部文件：modules/（program/ 落过去）、从 .img 解出的原始资源、派生件，各带字节数与 sha256；RomFS 行不列（在 game.img 里）
    lines = set(index.decode().splitlines())
    want_rows = {f"{k}\t{len(v)}\t{hashlib.sha256(v).hexdigest()}" for k, v in {**PROGRAM, **RAW, **DERIVED}.items()} | {f"game.img\t{len(img)}\t{pid}"}
    if lines != want_rows:
        bad.append(f"pack/index.tsv 行不对：多 {sorted(lines - want_rows)}，少 {sorted(want_rows - lines)}")
    manifest = json.loads(files.get("pack/manifest.json", b"{}"))
    artifact = json.loads(files.get("pack/game-build-artifact.json", b"{}"))
    if (manifest.get("version"), artifact.get("romfs"), artifact.get("contentRoot")) != (2, "game.img", "sha256-" + hashlib.sha256(index).hexdigest()):
        bad.append(f"manifest 版本 / artifact romfs / contentRoot 不对：{manifest.get('version')} {artifact.get('romfs')} {artifact.get('contentRoot')}")
    for rel, data in {**RAW, **ROMFS}.items():   # 包里的 RomFS 镜像进 .img 的 RomFS 段（12-07：产物根没有 RomFS 时 img.write 取它，原先这种形态出的 .img 没有 RomFS 段）
        if data not in img:
            bad.append(f".img 里没有原始资源 {rel}")
    for rel, data in {**DERIVED, **PROGRAM}.items():
        if data in img:
            bad.append(f"派生件 / 程序 {rel} 不该进 .img")
    for rel in {**RAW, **PROGRAM, **ROMFS}:
        if "pack/" + rel in files:
            bad.append(f"{rel} 不该进 .s2arm 的 pack/（原始资源在 .img 里，模块在 program/）")
    return bad


class TwoPieceTests(unittest.TestCase):
    """adapter.build 全程（oneclick 换成替身：照 package.py 的 split_program + pack/img.py convert 出交付目录）→ 两件套与作业回报"""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name).resolve()   # 作业层按真实路径比对（macOS 临时目录在 /private 下）
        self.library = self.base / "library"
        self.library.mkdir()
        self.product = self.base / "product"   # 产物根：没有 RomFS（不跑 romfs_index），只要 unpack.tsv 认游戏号
        self.product.mkdir()
        (self.product / "unpack.tsv").write_text(f"title_id\t{GID}\n")
        from pack.targets.android import adapter, package
        self.adapter, self.package = adapter, package

    def context(self, **request):
        runs = []
        events = {}

        def run(cmd, log, env=None, cwd=None, on_line=None):
            runs.append(dict(cmd=[str(x) for x in cmd], env=dict(env or {}), on_line=on_line))
            out = Path(str(cmd[cmd.index("--out") + 1]))
            delivery = out / self.package.DELIVERY
            made = self.base / "made"
            made.mkdir()
            fake_make_pack(made)
            delivery.mkdir(parents=True)
            modules = self.package.split_program(made, delivery / "program")
            os.replace(made, delivery / "pack")
            self.package.image_pack(self.package.load_img(), self.product, delivery / "pack", modules)
            Path(str(cmd[cmd.index("--events") + 1])).write_text(json.dumps(dict(ev="result", ok=True, program=str(delivery / "program"), pack=str(delivery / "pack"))) + "\n")
        private = self.base / "private"
        private.mkdir(exist_ok=True)
        c = types.SimpleNamespace(library=self.library, private=private, task="t1", keys=self.base / "keys", engine=ROOT,
                                  r=dict(gameId=GID, **request), lock=lambda _: contextlib.nullcontext(), begin=lambda *_: None,
                                  catalog=lambda: {"games": [{"id": GID, "name": NAME, "display": "1.0.0"}]},
                                  fonts_dir=lambda: self.base, env=lambda: {"PATH": os.defpath}, run=run, runs=runs, events=events)
        return c

    def build(self, c, module=None, **kw):
        import library
        import core
        with mock.patch.object(library, "require_game"), mock.patch.object(library, "selected_packages", return_value=[]), \
                self.shared_extract(), \
                mock.patch("host_update.engine_compat", return_value=dict(hostAbi=3, dmshChain="c1")), \
                mock.patch.object(core, "packed_by", return_value={"packed_by_version": "v0.7.0", "packed_by_build": "abcdef012"}), \
                mock.patch("ipa.dotnet_sdk", return_value=(self.base, self.base / "dotnet")):
            return (module or self.adapter).build(c, **kw)

    @contextlib.contextmanager
    def shared_extract(self):
        """共用解包（build.ensure_extract）与查补丁（patches.prepare）换成替身：解包目录 = <临时>/extract；prepare 记下调用、照真实现的样子往 env 写补丁索引目录"""
        self.prepared = []
        def prepare(c, game, extraction, env, target="mac"):
            self.prepared.append((game["id"], str(extraction), target))
            env["S2A_CPATCH_DIRS"] = "/idx/widescreen"
        with mock.patch("build.ensure_extract", return_value=self.base / "extract"), mock.patch("patches.prepare", side_effect=prepare):
            yield

    def test_two_piece_shape_pairing_and_result_fields(self):
        result = self.build(self.context())
        folder = self.library / "Android" / GID
        self.assertEqual(set(result), {"target", "s2arm", "img", "folder", "outputBytes"})
        self.assertEqual(result["target"], "android")
        self.assertEqual((result["s2arm"], result["img"], result["folder"]),
                         (str(folder / (NAME + ".s2arm")), str(folder / (NAME + ".img")), str(folder)))
        self.assertEqual(result["outputBytes"], (folder / (NAME + ".s2arm")).stat().st_size + (folder / (NAME + ".img")).stat().st_size)
        self.assertEqual(two_piece_problems(folder), [])

    def test_on_line_reaches_oneclick(self):
        """作业层给的逐行认行器（milestones.OneclickLines）原样交给一键出包（c.run 的 on_line）：不交，整单进度从头到尾停在解包"""
        sink = lambda text: None
        c = self.context()
        self.build(c, on_line=sink)
        self.assertIs(c.runs[-1]["on_line"], sink)

    def test_negative_control_on_line_dropped_is_caught(self):
        print('【负对照开始】', flush=True)   # 按设计红的反证输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(print, '【负对照结束】', flush=True)
        src = Path(self.adapter.__file__).read_text(encoding="utf-8")
        self.assertEqual(src.count(", on_line=on_line)"), 2)   # Mac / Windows 两个分支
        old = types.ModuleType("adapter_without_on_line")   # 改前：一键出包输出没人认
        old.__file__ = self.adapter.__file__
        exec(compile(src.replace(", on_line=on_line)", ")"), self.adapter.__file__, "exec"), old.__dict__)
        c = self.context()
        self.build(c, old, on_line=lambda text: None)
        self.assertIsNone(c.runs[-1]["on_line"])

    def failing_context(self, tail):
        """一键出包非 0 退出：替身照 core.run 的样子把输出写进日志、抛 tool_exit（原因原文 = 红行）"""
        c = self.context()

        def run(cmd, log, env=None, cwd=None, on_line=None):
            Path(log).write_text("[13:55:02] 开始：安卓出包\n" + tail + "\n", encoding="utf-8")
            import core
            raise core.Failure("打安卓包失败（退出码 1）：" + tail.splitlines()[-1], code="tool_exit")
        c.run = run
        return c

    def test_pack_failure_classified_like_ios(self):
        """D-N69N（Windows 0.7.3）：安卓出包写满盘，红行「[Errno 28] No space left on device」，作业码却是笼统的 tool_exit，
        玩家看不到「磁盘空间不够」；iPhone 出包同样的失败经 ipa.oneclick_failure 归成 disk_full。安卓同走这一条"""
        c = self.failing_context("【红】android.log：rc=1；【红】Android 出包失败：[Errno 28] No space left on device")
        with self.assertRaises(android_export.Failure) as raised:
            self.build(c)
        self.assertEqual(raised.exception.code, "disk_full")
        self.assertIn("Errno 28", raised.exception.internal or "")   # 红行原文留在诊断里（复制错误摘要带走）

    def test_negative_control_unclassified_pack_failure_is_caught(self):
        print('【负对照开始】', flush=True)
        self.addCleanup(print, '【负对照结束】', flush=True)
        src = Path(self.adapter.__file__).read_text(encoding="utf-8")
        guard = "if error.code != 'tool_exit':"
        self.assertEqual(src.count(guard), 1)
        old = types.ModuleType("adapter_without_cause")   # 改前：tool_exit 原样抛
        old.__file__ = self.adapter.__file__
        exec(compile(src.replace(guard, "if True:"), self.adapter.__file__, "exec"), old.__dict__)
        c = self.failing_context("【红】Android 出包失败：[Errno 28] No space left on device")
        with self.assertRaises(android_export.Failure) as raised:
            self.build(c, old)
        self.assertEqual(raised.exception.code, "tool_exit")

    def stage_log_context(self):
        """一键出包失败前在 --out 下写 light.log（Windows Run.sh 的位置）与 roots/.failed/ 下的改写日志"""
        c = self.context()
        self.red = "【红】编排中止：[WinError 1] Invalid function."
        self.stack = '  File "pack/orch/roots.py", line 120, in _junction\n'

        def run(cmd, log, env=None, cwd=None, on_line=None):
            out = Path(str(cmd[cmd.index("--out") + 1]))
            (out / "roots" / ".failed").mkdir(parents=True)
            (out / "light.log").write_text(self.stack + self.red + "\n", encoding="utf-8")
            (out / "roots" / ".failed" / "m.rewrite.log").write_text("x\n", encoding="utf-8")
            Path(log).write_text("【红】light.log：rc=1；" + self.red + "\n", encoding="utf-8")
            import core
            raise core.Failure("打安卓包失败（退出码 1）：" + self.red, code="tool_exit")
        c.run = run
        return c

    def test_failed_pack_stage_logs_reach_diagnostics(self):
        """D-H965（Windows 0.8.3）：安卓轻阶段 rc=1，诊断包里只有「编排中止：[WinError 1]」一句，调用栈在 <游戏库>/Android/<款>/light.log，
        诊断只收私有日志目录。期望：失败后 logs/<任务>-stages/ 里有 light.log（原文含栈）和 .failed 下的改写日志"""
        c = self.stage_log_context()
        with self.assertRaises(android_export.Failure):
            self.build(c)
        kept = c.private / "logs" / "t1-stages"
        self.assertEqual((kept / "light.log").read_text(encoding="utf-8"), self.stack + self.red + "\n")
        self.assertEqual((kept / "m.rewrite.log").read_text(encoding="utf-8"), "x\n")

    def test_negative_control_stage_logs_not_kept_is_caught(self):
        print('【负对照开始】', flush=True)
        self.addCleanup(print, '【负对照结束】', flush=True)
        src = Path(self.adapter.__file__).read_text(encoding="utf-8")
        call = "copy_stage_logs([out, out / 'roots' / '.failed'], c.private / 'logs' / (c.task + '-stages'))"
        self.assertEqual(src.count(call), 1)
        old = types.ModuleType("adapter_without_stage_logs")   # 改前：失败不拷
        old.__file__ = self.adapter.__file__
        exec(compile(src.replace(call, "pass"), self.adapter.__file__, "exec"), old.__dict__)
        c = self.stage_log_context()
        with self.assertRaises(android_export.Failure):
            self.build(c, old)
        self.assertFalse((c.private / "logs" / "t1-stages" / "light.log").exists())

    def test_patches_prepared_like_ios_and_reach_oneclick(self):
        """同 iPhone 出包：解包后调 patches.prepare（target = android，按 S 级优化勾选），它写进 env 的补丁索引原样交给一键出包；一键出包从共用解包目录往下（--from-extract）。
        期望手写：prepare 调一次、参数 (程序号, 解包目录, android)；oneclick 的 env 带 S2A_CPATCH_DIRS=/idx/widescreen、命令带 --from-extract <解包目录>"""
        c = self.context()
        self.build(c)
        extract = str(self.base / "extract")
        self.assertEqual(self.prepared, [(GID, extract, "android")])
        self.assertEqual(len(c.runs), 1)
        cmd = c.runs[0]["cmd"]
        self.assertEqual(cmd[cmd.index("--from-extract") + 1], extract)
        self.assertEqual(c.runs[0]["env"].get("S2A_CPATCH_DIRS"), "/idx/widescreen")
        # 负对照：撤掉 prepare 那一行（修前的安卓出包）→ 补丁索引到不了一键出包
        print('【负对照开始】', flush=True)   # 按设计红的反证输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(print, '【负对照结束】', flush=True)
        src = Path(self.adapter.__file__).read_text(encoding="utf-8")
        line = "            patches.prepare(c, game, extraction, env, target='android')\n"
        self.assertEqual(src.count(line), 1)
        old = types.ModuleType("adapter_without_prepare")
        old.__file__ = self.adapter.__file__
        exec(compile(src.replace(line, ""), self.adapter.__file__, "exec"), old.__dict__)
        c2 = self.context()
        with mock.patch.object(old, "deliver", return_value=(Path(os.devnull), Path(os.devnull))):
            self.build(c2, old)
        self.assertEqual(self.prepared, [])
        self.assertIsNone(c2.runs[0]["env"].get("S2A_CPATCH_DIRS"))

    def test_negative_controls_make_the_shape_check_red(self):
        print('【负对照开始】', flush=True)   # 按设计红的反证输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(print, '【负对照结束】', flush=True)
        # 负对照 1：派生件不留在外面（convert 只用 iOS 的 KEEP）→ 能力表 / 封面进了 .img、.s2arm 的 pack/ 少了它们
        with mock.patch.object(self.package, "DERIVED", ()):
            self.build(self.context())
        problems = two_piece_problems(self.library / "Android" / GID)
        self.assertTrue(any("不该进 .img" in p for p in problems), problems)
        # 负对照 2：host_abi 照抄 iOS 的约定号 → 判据红
        (self.library / "Android" / GID).joinpath(NAME + ".s2arm").unlink()
        with mock.patch.object(self.adapter, "HOST_ABI", 3):
            self.build(self.context())
        problems = two_piece_problems(self.library / "Android" / GID)
        self.assertTrue(any("host_abi" in p for p in problems), problems)
        # 负对照 3：交付目录没清 / 文件夹里多出别的东西 → 「只两个文件」红
        (self.library / "Android" / GID / "game.apk").write_bytes(b"old")
        self.assertTrue(two_piece_problems(self.library / "Android" / GID))

    def test_packaged_build_needs_no_dotnet_sdk(self):
        """随包模式（请求带 engineBundle）、本机没有 .NET SDK：不报 dotnet_sdk_missing，子进程环境也不塞 DOTNET / DOTNET_ROOT"""
        def attempt(module, c):
            import library
            with mock.patch.object(library, "require_game"), mock.patch.object(library, "selected_packages", return_value=[]), \
                    self.shared_extract(), mock.patch("ipa.dotnet_sdk", return_value=(None, None)), \
                    mock.patch("toolchain.reader", return_value=Path("/App/Binaries/Reader/nx_unpack")), \
                    mock.patch.object(module, "deliver", return_value=(Path(os.devnull), Path(os.devnull))):
                try:
                    module.build(c)
                except android_export.Failure as e:
                    return e.code
            return "ok"
        c = self.context(engineBundle=True)
        self.assertEqual(attempt(self.adapter, c), "ok")
        self.assertEqual(len(c.runs), 1)
        self.assertNotIn("DOTNET", c.runs[0]["env"])
        self.assertNotIn("DOTNET_ROOT", c.runs[0]["env"])
        if sys.platform == "darwin":   # Mac 自带读取器交给 oneclick.sh（同 iPhone 出包）：它见到 S2A_PREBUILT_TOOLS + S2A_NX_UNPACK 就不找 .NET SDK
            self.assertEqual(c.runs[0]["env"].get("S2A_NX_UNPACK"), "/App/Binaries/Reader/nx_unpack")
        self.assertEqual(attempt(self.adapter, self.context()), "dotnet_sdk_missing" if os.name != "nt" else "ok")   # 源码树开发构建照旧要 SDK
        # 负对照：判法恢复成旧的（不看 engineBundle，只要 SDK）→ 随包模式也报 dotnet_sdk_missing
        print('【负对照开始】', flush=True)   # 按设计红的反证输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(print, '【负对照结束】', flush=True)
        src = Path(self.adapter.__file__).read_text(encoding="utf-8")
        new = "packaged = os.name == 'nt' or bool(c.r.get('engineBundle')) or bool(env.get('S2A_PREBUILT_TOOLS'))"
        self.assertEqual(src.count(new), 1)
        old = types.ModuleType("adapter_old_dotnet_rule")
        old.__file__ = self.adapter.__file__
        exec(compile(src.replace(new, "packaged = os.name == 'nt'"), self.adapter.__file__, "exec"), old.__dict__)
        self.assertEqual(attempt(old, self.context(engineBundle=True)), "dotnet_sdk_missing" if os.name != "nt" else "ok")


    def test_linux_bundle_runs_python_orchestration(self):
        """Linux 随包运行时（作业环境里有 S2A_PREBUILT_TOOLS，core.Context.env 的 Linux 分支给）：同 Windows 走 pack/orch/oneclick_win.py 的 Python 编排，
        不落到 Mac 的 oneclick.sh、不要 .NET SDK、不塞 Mac 自带读取器；字体 / 密钥经 S2A_FONTS / S2A_KEYS 交下去。期望手写"""
        class LinuxSys:
            platform = "linux"
            def __getattr__(self, key): return getattr(sys, key)
        def attempt(module, c, sdk=(None, None)):
            import library
            with mock.patch.object(library, "require_game"), mock.patch.object(library, "selected_packages", return_value=[]), \
                    self.shared_extract(), mock.patch("ipa.dotnet_sdk", return_value=sdk), \
                    mock.patch("toolchain.reader", side_effect=AssertionError("Linux 不取 Mac 自带读取器")), \
                    mock.patch.object(module, "sys", LinuxSys()), \
                    mock.patch.object(module, "deliver", return_value=(Path(os.devnull), Path(os.devnull))):
                try:
                    module.build(c)
                except android_export.Failure as e:
                    return e.code
            return "ok"
        def context():
            c = self.context()
            c.env = lambda: {"PATH": os.defpath, "S2A_PREBUILT_TOOLS": "/opt/S2Arm/Engine/Binaries/Prepare"}
            return c
        c = context()
        self.assertEqual(attempt(self.adapter, c), "ok")
        cmd, env = c.runs[0]["cmd"], c.runs[0]["env"]
        self.assertEqual(cmd[3:5], ["-m", "pack.orch.oneclick_win"])
        self.assertFalse([x for x in cmd if x.endswith("oneclick.sh")])
        self.assertEqual((env.get("S2A_FONTS"), env.get("S2A_KEYS")), (str(self.base), str(self.base / "keys")))
        self.assertNotIn("DOTNET", env); self.assertNotIn("S2A_NX_UNPACK", env)
        # 负对照：改前的分支（只有 Windows 走 Python 编排、Linux 不算随包）→ Linux 上要 .NET SDK；给了 SDK 也落到 oneclick.sh
        print('【负对照开始】', flush=True)   # 按设计红的反证输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(print, '【负对照结束】', flush=True)
        src = Path(self.adapter.__file__).read_text(encoding="utf-8")
        rule = " or bool(env.get('S2A_PREBUILT_TOOLS'))"
        branch = "if os.name == 'nt' or sys.platform.startswith('linux'):"
        self.assertEqual((src.count(rule), src.count(branch)), (1, 1))
        old = types.ModuleType("adapter_before_linux")
        old.__file__ = self.adapter.__file__
        exec(compile(src.replace(rule, "").replace(branch, "if os.name == 'nt':"), self.adapter.__file__, "exec"), old.__dict__)
        self.assertEqual(attempt(old, context()), "dotnet_sdk_missing")
        __import__("shutil").rmtree(self.library / "Android")   # 替身一键出包每次新建交付目录：清掉上一回的
        c2 = context()
        self.assertEqual(attempt(old, c2, sdk=(self.base, self.base / "dotnet")), "ok")
        self.assertTrue(c2.runs[0]["cmd"][1].endswith("oneclick.sh"))


REASON_CASES = [   # (adb 原文, pm path 查到通用 App 没有, 期望原因)：按接口约定手写
    ("error: device unauthorized.\nThis adb server's $ADB_VENDOR_KEYS is not set", False, "unauthorized"),
    ("error: device offline", True, "offline"),
    ("adb: device 'R5CT' not found", True, "offline"),
    ("error: no devices/emulators found", False, "offline"),
    ("adb: error: failed to copy 'a.img' to '/sdcard/…': remote couldn't create file: No space left on device", True, "storage"),
    ("write failed: ENOSPC", True, "storage"),
    ("手机空间不足", True, "storage"),
    ("adb 没有进展：push 连续 300 秒没写进去，手机上停在 2048 KiB（/sdcard/x）\nerror: device offline", True, "stalled"),   # 主动停下的原因在前
    ("", False, "app_missing"),
    ("package:/data/app/x/base.apk", False, "app_missing"),
    ("adb: error: failed to copy: Permission denied", True, "other"),
    ("", True, "other"),
]


def reason_mismatches(fn):
    return [(text, found, want, fn(text, found)) for text, found, want in REASON_CASES if fn(text, found) != want]


class InstallReasonTests(unittest.TestCase):
    def test_five_reasons_from_adb_text(self):
        self.assertEqual(reason_mismatches(android_export.install_reason), [])
        self.assertEqual(set(android_export.INSTALL_REASONS), {want for _, _, want in REASON_CASES} | {"adb_missing"})   # adb_missing 由 build_job 直接给

    def test_negative_control_wrong_classifier_is_caught(self):
        print('【负对照开始】', flush=True)   # 按设计红的反证输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(print, '【负对照结束】', flush=True)
        self.assertTrue(reason_mismatches(lambda text, app_found=True: "other"))   # 一律 other：五种分不出
        self.assertTrue(reason_mismatches(lambda text, app_found=True: "app_missing" if not app_found else android_export.install_reason(text)))   # 未授权排在缺 App 后面：错


class PushTests(unittest.TestCase):
    def setUp(self):
        self.calls = []
        self.answers = {}

    def fake_run(self, cmd, **kw):   # 照真 adb：shell 后的参数空格拼接、手机 sh 再拆，记手机上拿到的那一列
        import shlex
        cmd = [str(x) for x in cmd]
        if cmd[3] == "shell":
            cmd = cmd[:4] + shlex.split(" ".join(cmd[4:]))
        self.calls.append(cmd[3:])
        key = cmd[3] if cmd[3] != "shell" else cmd[4]
        rc, out = self.answers.get(key, (0, ""))
        return mock.Mock(returncode=rc, stdout=out, stderr="")

    def push(self):
        with mock.patch.object(android_export.subprocess, "run", side_effect=self.fake_run):
            android_export.push_to_phone("adb", "SER1", Path("/lib/G/名字.s2arm"), Path("/lib/G/名字.img"), Path("/lib/G"))

    def test_app_missing_pushes_nothing(self):
        self.answers["pm"] = (1, "")
        with self.assertRaises(android_export.Failure) as raised:
            self.push()
        self.assertEqual(raised.exception.code, "android_install_failed")
        self.assertEqual(raised.exception.facts, dict(reason="app_missing", serial="SER1", s2arm="/lib/G/名字.s2arm", img="/lib/G/名字.img", folder="/lib/G"))
        self.assertEqual(len(self.calls), 1)   # 只查了 pm path：不推、不拉起


class ResumablePushTests(unittest.TestCase):
    """#2909：大文件推送断了从手机上已写到的字节续，不整份重来；写完之前导入文件夹里只有隐藏的 .part，App 看不到半截。
    假 adb = 内存里的手机文件系统：shell 认 pm / mkdir / stat / dd|head|sha256sum / truncate / rm / mv / monkey，exec-in 认「cat >> 路径」。
    flips：每次 exec-in 把它收到的第几个字节悄悄写坏（None = 不坏），模拟玩家遇到的「推完了但内容不对」。
    期望值全按本地字节直接算（最终文件 == 本地字节、累计送出字节数），不复述实现。"""
    INBOX = "/sdcard/Android/media/org.s2arm.android/放这里导入"

    def setUp(self):
        import hashlib, tempfile
        self.hashlib = hashlib
        self.tmp = Path(tempfile.mkdtemp(prefix="push2909-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.img = self.tmp / "名字.img"
        self.s2arm = self.tmp / "名字.s2arm"
        self.img.write_bytes(bytes((i * 7 + 3) % 251 for i in range(3_000_000)))
        self.s2arm.write_bytes(bytes((i * 11 + 5) % 241 for i in range(700_000)))
        self.fs = {}             # 手机路径 → bytearray
        self.sent = 0            # exec-in 累计收到的字节
        self.drops = []          # 每次 exec-in：收满这么多字节后断开（None = 不断）；用完照常
        self.flips = []          # 每次 exec-in：把这一次收到的第几个字节写坏（None = 不坏）；用完照常
        self.final_seen_early = []
        self.cut_text = "adb: error: 65544-byte write failed: Undefined error: 0"
        self.calls = []
        self.dead = None         # exec-in 累计收满这么多字节后再也写不进去、也不报错（#3175 玩家的样子）
        self.sync_ok = True      # adb push 这条路通不通（接到 .part 上的字节也计进 sent）
        self.append_error = ""   # 手机上往 .part 接的那条 cat 报的错
        self.chunk = mock.patch.object(android_export, "PUSH_CHUNK", 1 << 20)
        self.chunk.start(); self.addCleanup(self.chunk.stop)
        self.clock = 1000.0      # 假钟：只有 sleep 让它走，等多久不用真等
        for name, fake in (("sleep", self.fake_sleep), ("monotonic", lambda: self.clock)):
            p = mock.patch.object(android_export.time, name, side_effect=fake)
            p.start(); self.addCleanup(p.stop)
        self.freeze = None       # (推到手机上这么多字节时停住, 停多少秒)：停住期间写入一个字节都进不去，adb 不报错、退 0（#3175 的样子）
        self.thaw = None         # 停到假钟的这一刻
        self.blind = 0           # 假钟走到这一刻之前，手机上的大小读不出来
        self.blind_text = "stat: Transport endpoint is not connected"   # 读不出来时的原文
        self.phone_says = "rc=0"   # 手机上那条写入留下的原文
        self.said = []
        self.slow = None         # (写到手机上这么多字节时停住, 停到假钟的哪一刻)：真机的样子——电脑上的 adb 全收下就退出，手机那头还没写完、进程也还在
        self.pending = []        # 还压着没写进手机的 [.part 路径, 字节]
        self.stopped = 0         # 停掉手机上旧写入的次数（真停到了一条才算）

    def fake_sleep(self, seconds):
        self.clock += seconds

    def frozen(self):
        return self.thaw is not None and self.clock < self.thaw

    def part_name(self, local):
        st = local.stat()
        return f"{self.INBOX}/.{local.name}.{st.st_size}-{int(st.st_mtime)}.part"

    def fake_run(self, cmd, **kw):
        import shlex
        cmd = [str(x) for x in cmd]
        verb = cmd[3]
        self.calls.append(verb if verb != "shell" else "shell:" + cmd[4].split()[0])
        if verb == "wait-for-device":
            return mock.Mock(returncode=0, stdout="", stderr="")
        if verb == "push":
            if not self.sync_ok:
                return mock.Mock(returncode=1, stdout="", stderr=self.cut_text)
            self.fs[cmd[5]] = bytearray(Path(cmd[4]).read_bytes())
            return mock.Mock(returncode=0, stdout="1 file pushed\n", stderr="")
        assert verb == "shell", cmd
        line = " ".join(cmd[4:])
        if self.pending and self.clock >= self.slow[1]:   # 手机缓过来：压着的照样写进去
            self.fs[self.pending[0]].extend(self.pending[1]); self.pending = []
        pid, log = android_export.PHONE_PID, android_export.PHONE_LOG
        if cmd[4].startswith("p=$(cat " + pid):
            assert f"grep -q {pid} /proc/$p/cmdline" in line and "kill -9 $(pgrep -P $p) $p;" in line and line.endswith("rm -f " + pid), line
            self.stopped += bool(self.pending); self.pending = []
            return mock.Mock(returncode=0, stdout="", stderr="")
        if line == f"cat {log} 2>/dev/null":   # 写完退出才有退出码
            return mock.Mock(returncode=0, stdout="" if self.pending else self.phone_says + "\n", stderr="")
        wrap = (f"echo $$ > {pid}; ", f"; r=$?; rm -f {pid}; exit $r")
        if cmd[4].startswith(wrap[0]):
            assert cmd[4].endswith(wrap[1]), line
            cmd[4] = cmd[4][len(wrap[0]):-len(wrap[1])]
        if cmd[4].startswith("cat ") and " >> " in cmd[4]:   # cat 片段 >> .part
            src, to = cmd[4][4:].split(" >> ")
            if self.append_error:
                return mock.Mock(returncode=1, stdout="", stderr=self.append_error)
            if not self.frozen():
                b = self.fs[shlex.split(src)[0]]
                self.fs.setdefault(shlex.split(to)[0], bytearray()).extend(b); self.sent += len(b)
            return mock.Mock(returncode=0, stdout="", stderr="")
        argv = [w for w in shlex.split(line) if not w.startswith("2>")]   # 照手机 sh：重定向不是参数
        out, rc = "", 0
        if argv[0] == "pm":
            out = "package:/data/app/org.s2arm.android/base.apk\n"
        elif argv[0] in ("mkdir", "monkey"):
            pass
        elif argv[0] == "cat":    # cat PHONE_LOG; rm -f PHONE_LOG
            assert argv[1] == android_export.PHONE_LOG, line
            out = self.phone_says + "\n"
        elif argv[0] == "stat" and self.clock < self.blind:
            out, rc = self.blind_text + "\n", 1
        elif argv[0] == "stat":
            f = self.fs.get(argv[-1]); out, rc = (f"{len(f)}\n", 0) if f is not None else ("stat: No such file or directory\n", 1)
        elif argv[0] == "dd":     # dd if=路径 bs=1048576 skip=K | head -c N | sha256sum
            opt = dict(w.split("=", 1) for w in argv[1:4])
            assert opt["bs"] == "1048576" and argv[4:7] == ["|", "head", "-c"] and argv[8:] == ["|", "sha256sum"], line
            off, n = int(opt["skip"]) << 20, int(argv[7])
            out = self.hashlib.sha256(bytes(self.fs.get(opt["if"], b"")[off:off + n])).hexdigest() + "  -\n"
        elif argv[0] == "truncate":   # truncate -s N 路径
            assert argv[1] == "-s", line
            del self.fs[argv[3]][int(argv[2]):]
        elif argv[0] == "rm":
            for path in argv[2:]:
                self.fs.pop(path, None)
        elif argv[0] == "ls":     # ls -a 目录
            out = "".join(k.rsplit("/", 1)[1] + "\n" for k in self.fs if k.rsplit("/", 1)[0] == argv[-1])
        elif argv[0] == "mv":
            self.fs[argv[-1]] = self.fs.pop(argv[-2])
        else:
            raise AssertionError("假 adb 不认：" + line)
        return mock.Mock(returncode=rc, stdout=out, stderr="")

    def fake_popen(self, cmd, **kw):
        import shlex
        cmd = [str(x) for x in cmd]
        if cmd[3] == "push":   # adb_watch 起的：输出写进给它的文件
            r = self.fake_run(cmd)
            kw["stdout"].write((r.stdout + r.stderr).encode())
            return mock.Mock(returncode=r.returncode, wait=lambda timeout=None: r.returncode, poll=lambda: r.returncode)
        assert cmd[3] == "exec-in", cmd
        # 照手机 sh 认原串：重定向符必须是没加引号的 >>（'>>' 在 sh 里是文件名，cat 会去读它、什么也不写）；exec-in 不回传远端退出码
        raw = cmd[4]
        pid = android_export.PHONE_PID
        head, tail = f"echo $$ > {pid}; {{ cat >> ", '; echo "rc=$?" >&2; } 2>' + android_export.PHONE_LOG + f"; rm -f {pid}"
        argv = shlex.split(raw[len(head):-len(tail)]) if raw.startswith(head) and raw.endswith(tail) else []
        if len(argv) != 1:
            self.calls.append("exec-in")
            return mock.Mock(stdin=io.BytesIO(), communicate=lambda timeout=None: ("", None), returncode=0, wait=lambda timeout=None: 0, kill=lambda: None)
        path = argv[0]
        test = self
        limit = self.drops.pop(0) if self.drops else None
        flip = self.flips.pop(0) if self.flips else None
        self.calls.append("exec-in")

        class Sink:
            def __init__(self):
                self.got = 0
                self.cut = False
                self.closed = False
            def write(self, b):
                if self.cut:
                    raise BrokenPipeError()
                if test.dead is not None and test.sent >= test.dead:
                    return len(b)   # 照收、什么也没落进手机、也不报错
                if limit is not None and self.got + len(b) > limit:
                    b = b[:limit - self.got]; self.cut = True
                if test.freeze and test.thaw is None and len(test.fs.get(path, b"")) + len(b) >= test.freeze[0]:
                    b = b[:test.freeze[0] - len(test.fs.get(path, b""))]; test.thaw = test.clock + test.freeze[1]
                elif test.frozen():
                    return len(b)   # adb 照收，手机上没写进去
                if test.slow and (test.pending or len(test.fs.get(path, b"")) + len(b) > test.slow[0]) and test.clock < test.slow[1]:
                    if not test.pending:
                        n = test.slow[0] - len(test.fs.get(path, b""))
                        test.fs.setdefault(path, bytearray()).extend(b[:n]); test.pending = [path, bytearray()]; test.sent += n; b = b[n:]
                    test.pending[1].extend(b); test.sent += len(b)
                    return len(b)
                if flip is not None and self.got <= flip < self.got + len(b):
                    b = bytearray(b); b[flip - self.got] ^= 0xff
                test.fs.setdefault(path, bytearray()).extend(b); self.got += len(b); test.sent += len(b)
                for name in (test.img.name, test.s2arm.name):   # 推送途中导入文件夹里不该出现正式名
                    if f"{test.INBOX}/{name}" in test.fs and len(test.fs[f"{test.INBOX}/{name}"]) < (test.img if name.endswith(".img") else test.s2arm).stat().st_size:
                        test.final_seen_early.append(name)
                if self.cut:
                    raise BrokenPipeError()
                return len(b)
            def flush(self):
                if self.closed:
                    raise ValueError("flush of closed file")
                if self.cut:
                    raise BrokenPipeError()
            def close(self):
                self.closed = True

        sink = Sink()

        def communicate(timeout=None):
            # 照 Python 3.12 及以前（应用内置 3.12.16 实测）的 Popen._communicate：不看 stdin 关没关，先冲刷（只吞 BrokenPipeError）再关
            try:
                sink.flush()
            except BrokenPipeError:
                pass
            sink.close()
            return (self.cut_text if sink.cut else ""), None

        proc = mock.Mock()
        proc.stdin = sink
        proc.communicate = communicate
        type(proc).returncode = property(lambda _s: 1 if sink.cut else 0)
        proc.wait = lambda timeout=None: 1 if sink.cut else 0
        proc.kill = lambda: None
        return proc

    def push(self, **kw):
        with mock.patch.object(android_export.subprocess, "run", side_effect=self.fake_run), \
                mock.patch.object(android_export.subprocess, "Popen", side_effect=self.fake_popen):
            android_export.push_to_phone("adb", "SER1", self.s2arm, self.img, self.tmp, say=self.said.append, **kw)

    def assert_landed(self):
        self.assertEqual(bytes(self.fs[f"{self.INBOX}/名字.img"]), self.img.read_bytes())
        self.assertEqual(bytes(self.fs[f"{self.INBOX}/名字.s2arm"]), self.s2arm.read_bytes())
        self.assertEqual([k for k in self.fs if k.endswith(".part")], [])
        self.assertEqual(self.final_seen_early, [])

    def test_push_reports_verified_bytes_progress(self):
        # #3081：推送要报进度（已核对上的字节 / 两个文件合计）。期望（手写，块 1 MiB = 1048576）：
        #   .img 3 000 000 字节 → 1048576、2097152、3000000；再 .s2arm 700 000 字节 → 3000000 + 700000 = 3700000；总数恒为 3700000
        seen = []
        with mock.patch.object(android_export.subprocess, "run", side_effect=self.fake_run), \
                mock.patch.object(android_export.subprocess, "Popen", side_effect=self.fake_popen):
            android_export.push_to_phone("adb", "SER1", self.s2arm, self.img, self.tmp, progress=lambda d, t: seen.append((d, t)))
        self.assert_landed()
        self.assertEqual(seen, [(1048576, 3700000), (2097152, 3700000), (3000000, 3700000), (3700000, 3700000)])

    def test_clean_push_lands_both_and_starts_app_last(self):
        self.push()
        self.assert_landed()
        self.assertEqual(self.sent, 3_700_000)
        self.assertEqual(self.calls[-1], "shell:monkey")

    def test_drop_mid_chunk_resumes_without_resending(self):
        # 第 1 块收 300 000 字节就断（有进展：直接接着送）；第 3 次一个字节没进（等设备重连再试）；第 4 次断在 10 字节
        # 照样落成，累计送出 = 两个文件总长（断过的不重送）
        self.drops = [300_000, None, 0, 10]
        self.push()
        self.assert_landed()
        self.assertEqual(self.sent, 3_700_000)
        self.assertEqual(self.calls.count("wait-for-device"), 1)

    def test_unreadable_local_file_is_named_and_not_retried(self):
        # #3147：.img 没有读权限时原先重试 5 轮后报「adb 推送没有进展」。期望：一次就停，原因里有文件名和 PermissionError，不等设备重连
        real = open

        def deny(path, *a, **k):
            if str(path) == str(self.img):
                raise PermissionError(13, "Permission denied", str(path))
            return real(path, *a, **k)
        with mock.patch.object(android_export, "open", deny, create=True), self.assertRaises(android_export.Failure) as got:
            self.push()
        self.assertEqual(got.exception.code, "android_install_failed")
        self.assertIn("PermissionError", got.exception.internal)
        self.assertIn("名字.img", got.exception.internal)
        self.assertEqual(self.calls.count("exec-in"), 1)
        self.assertEqual(self.calls.count("wait-for-device"), 0)

    def test_part_from_earlier_run_is_resumed(self):
        have = self.img.read_bytes()[:1_234_567]
        self.fs[self.part_name(self.img)] = bytearray(have)
        self.push()
        self.assert_landed()
        self.assertEqual(self.sent, 3_700_000 - 1_234_567)

    def test_silent_corruption_repushes_only_that_chunk(self):
        # 第 2 次 exec-in（.img 先推；第 2 次是 .img 的第 1 块）写坏它收到的第 5 个字节、adb 照报成功：
        # 这一块（1 MiB）重推一次，其余不重送 → 累计 = 两文件总长 + 1 048 576
        self.flips = [None, 5]
        self.push()
        self.assert_landed()
        self.assertEqual(self.sent, 3_700_000 + 1_048_576)

    def test_corrupt_chunk_inside_earlier_part_is_repushed(self):
        # 上次留下的 .part 有 2 500 000 字节，坏在中间（第 1 块里的 1 500 000，不在末尾）：第 0 块核对上留着，
        # 从第 1 块起点 1 048 576 重推 → .img 送 3 000 000 − 1 048 576，加 .s2arm 700 000
        have = bytearray(self.img.read_bytes()[:2_500_000]); have[1_500_000] ^= 0xff
        self.fs[self.part_name(self.img)] = have
        self.push()
        self.assert_landed()
        self.assertEqual(self.sent, 3_000_000 - 1_048_576 + 700_000)

    def test_persistent_corruption_gives_up_without_landing(self):
        # 每次都写坏：同一块连续 PUSH_BAD 次对不上就放弃，正式名不落地、不拉起 App
        self.flips = [0] * 50
        with self.assertRaises(android_export.Failure) as raised:
            self.push()
        self.assertEqual(raised.exception.code, "android_install_failed")
        self.assertIn("校验不一致", raised.exception.internal)
        self.assertNotIn("shell:monkey", self.calls)
        self.assertEqual([k for k in self.fs if not k.endswith(".part")], [])
        self.assertEqual(self.calls.count("exec-in"), android_export.PUSH_BAD)

    def test_stale_or_corrupt_parts_are_dropped(self):
        stale = f"{self.INBOX}/.名字.img.999-1.part"            # 换过源文件留下的
        self.fs[stale] = bytearray(b"x" * 500)
        bad = bytearray(self.img.read_bytes()[:2_000_000]); bad[-1] ^= 0xff   # 同源但尾巴对不上
        self.fs[self.part_name(self.img)] = bad
        self.fs[f"{self.INBOX}/名字.img"] = bytearray(b"half")    # 旧版本推断留下的半截正式名
        self.push()
        self.assertNotIn(stale, self.fs)
        # 同源 .part 2 000 000 字节、坏在最后一个字节（第 1 块里）：第 0 块核对上留着；第 1 块先补满（97 152）再核，
        # 对不上截回 1 048 576 重推整块，再推剩下的 902 848；加 .s2arm 700 000
        self.assertEqual(self.sent, 97_152 + 1_048_576 + 902_848 + 700_000)
        self.assertEqual(bytes(self.fs[f"{self.INBOX}/名字.img"]), self.img.read_bytes())

    def test_no_space_reason_and_facts(self):
        self.drops, self.sync_ok = [0] * 500, False
        self.cut_text = "cat: xwrite: No space left on device"
        with self.assertRaises(android_export.Failure) as raised:
            self.push()
        self.assertEqual((raised.exception.code, raised.exception.facts["reason"]), ("android_install_failed", "storage"))
        self.assertEqual(set(raised.exception.facts), {"reason", "serial", "s2arm", "img", "folder"})

    def test_silent_dead_exec_in_switches_to_push(self):
        # #3175：推到一半 exec-in 再也写不进去、又不报错。期望：换 adb push 传余下的，两个文件逐字节落地，
        #   手机和电脑上都不留片段；累计送出 = 两个文件总长（不重送）
        import tempfile
        self.dead = 1 << 20
        with mock.patch.object(tempfile, "tempdir", str(self.tmp)):
            self.push()
        self.assert_landed()
        self.assertEqual(self.sent, 3_700_000)
        self.assertEqual(sorted(self.fs), sorted([f"{self.INBOX}/名字.img", f"{self.INBOX}/名字.s2arm"]))
        self.assertEqual(list(self.tmp.glob("s2a-push-*")), [])
        self.assertEqual(self.calls.count("exec-in"), 3)   # 第一块、第二块没写进去、第二个文件开头各一次：换过去以后不再每块先撞一次坏的

    def test_exec_in_dead_from_the_first_byte_switches_and_says_so(self):
        # 第一条路从头到尾 0 字节。期望：换 adb push 推完、逐字节一致；日志写明换到哪条、从第几字节接、为什么
        import contextlib
        self.dead = 0
        log = io.StringIO()
        with contextlib.redirect_stderr(log):
            self.push()
        self.assert_landed()
        self.assertEqual(self.sent, 3_700_000)
        text = log.getvalue()
        for word in ("改走 adb push", "从第 0 字节接着传", "推送停住：", "手机写入：rc=0"):
            self.assertIn(word, text)

    def test_both_ways_dead_leaves_only_the_resumable_part(self):
        # 两条路都不通。期望：报手机端原文；手机上没有正式名的文件、没有片段，只留 App 不认的 .part（下次从那里接）；电脑上也不留片段
        import tempfile
        self.dead, self.append_error = 1 << 20, "cat: xwrite: I/O error"
        with mock.patch.object(tempfile, "tempdir", str(self.tmp)), self.assertRaises(android_export.Failure) as raised:
            self.push()
        self.assertIn("cat: xwrite: I/O error", raised.exception.internal)
        self.assertEqual(list(self.fs), [self.part_name(self.img)])
        self.assertEqual(list(self.tmp.glob("s2a-push-*")), [])

    def test_full_computer_disk_is_not_blamed_on_the_package(self):
        # 换另一条路时电脑上放不下片段（盘满）。期望：报的是放不下，不是「读不了电脑上的 xx.img」
        self.dead = 1 << 20

        class Full(io.BytesIO):
            def flush(self): raise OSError(28, "No space left on device")
            def detach(self): return io.BytesIO()

        def fdopen(fd, *_a, **_k):
            os.close(fd)
            return Full()
        with mock.patch.object(android_export.os, "fdopen", fdopen), self.assertRaises(android_export.Failure) as raised:
            self.push()
        self.assertIn("电脑上放不下", raised.exception.internal)
        self.assertNotIn("读不了电脑上的", raised.exception.internal)
        self.assertEqual(raised.exception.facts["reason"], "stalled")   # 不能说成手机空间不足

    def test_dead_append_reports_phone_text(self):
        # 两条路都接不上：报手机那头的原话
        self.dead, self.append_error = 1 << 20, "sh: can't create .part: Permission denied"
        with self.assertRaises(android_export.Failure) as raised:
            self.push()
        self.assertIn("Permission denied", raised.exception.internal)
        self.assertEqual(raised.exception.facts["reason"], "stalled")
        self.assertNotIn("shell:monkey", self.calls)

    def test_no_progress_gives_up_with_adb_text(self):
        self.drops, self.sync_ok = [0] * 500, False
        with self.assertRaises(android_export.Failure) as raised:
            self.push()
        self.assertEqual(raised.exception.code, "android_install_failed")
        self.assertIn("65544-byte write failed", raised.exception.internal)
        self.assertNotIn("shell:monkey", self.calls)
        self.assertNotIn(f"{self.INBOX}/名字.img", self.fs)
        self.assertGreaterEqual(self.clock - 1000, 300)   # 等满 300 秒没变大才放弃
        self.assertLess(self.clock - 1000, 330)

    def test_phone_stops_for_a_minute_then_the_push_finishes(self):
        # #3175：推到 1 500 000 字节手机停 60 秒，adb 不报错。期望：自己接着推完、一个字节不重送；界面各说一次「在等」「恢复了」
        self.freeze = (1_500_000, 60)
        self.push()
        self.assert_landed()
        self.assertEqual(len(self.said), 2, self.said)
        self.assertIn("正在等", self.said[0]); self.assertIn("恢复了", self.said[1])
        self.assertGreaterEqual(self.clock - 1000, 60)
        self.assertLess(self.clock - 1000, 80)
        self.assertEqual(self.sent, 3_700_000)

    def test_phone_still_writing_is_waited_for_not_doubled(self):
        # vivo 实测的样子：adb 0 秒就收完，手机停 45 秒后自己接着写。期望：等它写完，不另起一条、一个字节不重送；界面说过在等
        self.slow = (1_500_000, self.clock + 45)
        self.push()
        self.assert_landed()
        self.assertEqual((self.sent, self.stopped), (3_700_000, 0))
        self.assertEqual(len(self.said), 2, self.said)

    def test_stuck_writer_is_stopped_before_resuming(self):
        # 同上但停 200 秒。期望：60 秒没变大就停掉手机上那条旧写入再接着推——不停的话它恢复后会把压着的数据插进后面的块
        self.slow = (1_500_000, self.clock + 200)
        real = self.fake_popen

        def popen(cmd, **kw):
            self.assertEqual(self.pending, [], "旧的写入还在，又起了一条")
            return real(cmd, **kw)
        self.fake_popen = popen
        self.push()
        self.assert_landed()
        self.assertGreaterEqual(self.stopped, 1)

    def unplug(self, seconds, text="adb: device 'SER1' not found"):
        """推到 200 万字节时停住，同时手机上的大小读不出来，seconds 秒后一起恢复 → [(从停住算起第几秒, 界面那句)]"""
        self.freeze = (2_000_000, seconds); self.blind_text = text; t0 = self.clock; shown = []
        real = self.fake_run
        def run(cmd, **kw):
            if self.thaw is not None and not self.blind:
                self.blind = self.thaw
            return real(cmd, **kw)
        with mock.patch.object(self, "fake_run", run), mock.patch.object(self, "said", mock.Mock(append=lambda x: shown.append((self.clock - t0, x)))):
            self.assertIsNone(self.push())
        self.assertEqual(bytes(self.fs[f"{self.INBOX}/{self.img.name}"]), self.img.read_bytes())
        return shown

    def test_unplugged_phone_asks_to_replug(self):
        """adb 一直找不到手机：约 20 秒起改说要重新插线（只说一次），插回来接着推完"""
        shown = self.unplug(90)
        asks = [t for t, x in shown if x == "手机断开了，请拔下数据线重新插上"]
        self.assertEqual(len(asks), 1, shown); self.assertTrue(15 <= asks[0] <= 25, shown)
        self.assertEqual(shown[-1][1], "手机恢复了，正在接着传")

    def test_replug_hint_only_when_phone_is_missing(self):
        """十来秒就认回来的、手机还连着只是读不出来的，都不叫人拔线"""
        for seconds, text in ((10, "adb: device 'SER1' not found"), (90, "stat: Transport endpoint is not connected")):
            with self.subTest(seconds=seconds, text=text):
                self.fs, self.thaw, self.blind = {}, None, 0
                self.assertFalse([x for _, x in self.unplug(seconds, text) if "拔下" in x])

    def test_phone_that_never_recovers_reports_what_the_phone_said(self):
        self.freeze = (1_500_000, 10 ** 9)
        self.phone_says = "cat: xwrite: Transport endpoint is not connected\nrc=1"
        with self.assertRaises(android_export.Failure) as raised:
            self.push()
        self.assertEqual((raised.exception.code, raised.exception.facts["reason"]), ("android_install_failed", "stalled"))
        for word in ("Transport endpoint is not connected rc=1", "1500000", "没有报错"):
            self.assertIn(word, raised.exception.internal)
        self.assertGreaterEqual(self.clock - 1000, 300)
        self.assertLess(self.clock - 1000, 330)
        self.assertNotIn("shell:monkey", self.calls)

    def test_cancel_while_waiting_stops_at_once(self):
        # 停住后玩家点「取消」：作业的取消检查在报进度那一下抛出。期望：一轮之内停下，不等满 300 秒
        class Cancelled(Exception): pass
        self.freeze = (1_500_000, 10 ** 9)

        def progress(done, total):
            if self.frozen():
                raise Cancelled()
        with self.assertRaises(Cancelled):
            self.push(progress=progress)
        self.assertLess(self.clock - 1000, 10)

    def test_unreadable_size_never_appends_from_the_start(self):
        # 上次留下 2 500 000 字节，开头 40 秒读不到大小。期望：等读到了从 2 500 000 接，不当成 0 从头往后追加
        self.fs[self.part_name(self.img)] = bytearray(self.img.read_bytes()[:2_500_000])
        self.blind = self.clock + 40
        self.push()
        self.assert_landed()
        self.assertEqual(self.sent, 3_700_000 - 2_500_000)

    def test_part_deleted_midway_is_sent_again_from_the_start(self):
        # 停住期间手机上那份被删。期望：整份重来，最后逐字节一致（第一份的 1 500 000 白送）
        self.freeze = (1_500_000, 12)
        real = self.fake_sleep

        def sleep(seconds):
            real(seconds)
            self.fs.pop(self.part_name(self.img), None) if not getattr(self, "gone", False) else None
            self.gone = True
        android_export.time.sleep.side_effect = sleep
        self.push()
        self.assert_landed()
        self.assertTrue(any("重新传" in x for x in self.said), self.said)   # 进度会退回去，界面要说清


@unittest.skipIf(os.name == "nt", "替身用 sh 执行手机上那条命令")
class PushOverRealPipeTests(unittest.TestCase):
    """推送真起子进程：替身 adb 把手机上那条写入原样交给真 sh（路径换到临时目录），别的几条自己答"""
    STUB = """#!%s
import hashlib, os, re, shlex, subprocess, sys, time
root = os.environ["PHONE"]
verb, cmd = sys.argv[3], " ".join(sys.argv[4:])
if verb == "wait-for-device": sys.exit(0)
here = lambda t: t.replace("/sdcard", root + "/sdcard").replace("/data/local/tmp", root + "/tmp")
if verb == "exec-in":
    mark = root + "/stuck"
    if os.environ.get("STUCK") and not os.path.exists(mark):
        open(mark, "w").close()
        time.sleep(120)      # 一个字节都不收
    sys.exit(subprocess.call(["sh", "-c", here(cmd)], stdout=subprocess.DEVNULL))
if verb == "push": sys.exit(subprocess.call(["cp", sys.argv[4], here(sys.argv[5])]))
if cmd.startswith("cat ") and " >> " in cmd: sys.exit(subprocess.call(["sh", "-c", here(cmd)]))
w = [here(x) for x in shlex.split(cmd.replace("2>&1", "").replace("2>/dev/null", ""))]
if w[0] == "stat":
    if not os.path.exists(w[-1]): print("stat: No such file or directory"); sys.exit(1)
    print(os.path.getsize(w[-1]))
elif w[0] == "dd":
    with open(w[1][3:], "rb") as f:
        f.seek(int(w[3][5:]) << 20); print(hashlib.sha256(f.read(int(w[7]))).hexdigest(), "-")
else: sys.exit(subprocess.call(["sh", "-c", here(cmd)]))
"""

    def setUp(self):
        import tempfile
        t = tempfile.TemporaryDirectory(); self.addCleanup(t.cleanup); self.d = Path(t.name)
        self.inbox = self.d / "phone/sdcard/in"; self.inbox.mkdir(parents=True); (self.d / "phone/tmp").mkdir()
        self.adb = self.d / "adb"; self.adb.write_text(self.STUB % sys.executable); self.adb.chmod(0o755)
        self.src = self.d / "game.img"; self.src.write_bytes(bytes(i * 7 % 251 for i in range(2_500_000)))

    def go(self, **env):
        import time
        with mock.patch.dict(os.environ, dict(PHONE=str(self.d / "phone"), **env)), mock.patch.object(android_export, "PUSH_CHUNK", 1 << 20), \
                mock.patch.object(android_export, "FEED_QUIET", 1.5), mock.patch.object(android_export, "PUSH_RETRY", 0.1), \
                mock.patch.object(android_export, "QUIET", 6):
            t0 = time.monotonic()
            return android_export.push_resumable(self.adb, "S", self.src, "/sdcard/in/game.img"), time.monotonic() - t0

    def test_adb_that_stops_taking_data_is_cut_and_resumed(self):
        # 第一条 adb 一个字节都不收：写管道会卡住。期望：到时停掉它、重起一条推完，不等它自己醒（120 秒）
        text, took = self.go(STUCK="1")
        self.assertIsNone(text)
        self.assertEqual((self.inbox / "game.img").read_bytes(), self.src.read_bytes())
        self.assertLess(took, 60)

    def test_error_and_exit_code_come_back_from_the_phone(self):
        # .part 的位置是个文件夹：手机上的写入必定失败。期望：原文里有 sh 的报错和非 0 的退出码
        st = self.src.stat()
        (self.inbox / f".game.img.{st.st_size}-{int(st.st_mtime)}.part").mkdir()
        with mock.patch.object(android_export, "_remote_size", return_value=(0, "0")):
            text, _ = self.go()
        self.assertTrue(text.startswith(android_export.STALLED), text)
        self.assertRegex(text.lower(), r"directory")
        self.assertRegex(text, r"rc=[1-9]")


class BuildJobTests(unittest.TestCase):
    def test_result_fields_and_optional_push(self):
        made = dict(target="android", s2arm="/l/A/G/n.s2arm", img="/l/A/G/n.img", folder="/l/A/G", outputBytes=9)
        from pack.targets.android import adapter
        for serial in (None, "SER1"):
            c = types.SimpleNamespace(r=dict(installSerial=serial) if serial else {}, engine=ROOT, begin=lambda *_: None,
                                      library=Path("/nonexistent"), catalog=lambda: {"games": []}, **job_attrs(self))
            with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), mock.patch.object(adapter, "build", return_value=dict(made)), \
                    mock.patch.object(android_export, "fetch_adb", return_value="adb"), \
                    mock.patch.object(android_export, "push_to_phone") as push, \
                    mock.patch.object(android_export.layout, "path", return_value=Path("/nonexistent/banner.jpg")):   # 横图另测（BannerTests）
                result = android_export.build_job(c)
            self.assertEqual(result, dict(made, installedSerial=serial))
            if serial:
                push.assert_called_once_with("adb", "SER1", made["s2arm"], made["img"], made["folder"], progress=mock.ANY, say=mock.ANY)
            else:
                push.assert_not_called()


def adb_missing_problems(job, test):
    """带 installSerial、adb 下载失败：判据 → 不符的条目；空 = 合格。
    两件套照出（adapter.build 跑过）、报 android_install_failed、reason=adb_missing、facts 带两个文件路径、没去推"""
    made = dict(target="android", s2arm="/l/A/G/n.s2arm", img="/l/A/G/n.img", folder="/l/A/G", outputBytes=9)
    from pack.targets.android import adapter
    c = types.SimpleNamespace(r=dict(installSerial="SER1"), engine=ROOT, begin=lambda *_: None,
                              library=Path("/nonexistent"), catalog=lambda: {"games": []}, **job_attrs(test))
    bad = []
    with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), mock.patch.object(adapter, "build", return_value=dict(made)) as build, \
            mock.patch.object(android_export, "fetch_adb", side_effect=android_export.Failure("下载失败", code="adb_download_failed")), \
            mock.patch.object(android_export, "push_to_phone") as push, \
            mock.patch.object(android_export.layout, "path", return_value=Path("/nonexistent/banner.jpg")):
        try:
            job(c)
            bad.append("没报失败")
        except android_export.Failure as e:
            if e.code != "android_install_failed":
                bad.append(f"码是 {e.code}")
            if e.facts != dict(reason="adb_missing", serial="SER1", s2arm=made["s2arm"], img=made["img"], folder=made["folder"]):
                bad.append(f"facts 不对：{e.facts}")
        if not build.called:
            bad.append("两件套没出")
        if push.called:
            bad.append("没有 adb 还去推")
    return bad


class AdbMissingTests(unittest.TestCase):
    def test_adb_missing_still_builds_and_reports_push_failure(self):
        self.assertEqual(adb_missing_problems(android_export.build_job, self), [])

    def test_negative_control_fetch_before_build_is_caught(self):
        print('【负对照开始】', flush=True)   # 按设计红的反证输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(print, '【负对照结束】', flush=True)
        src = Path(android_export.__file__).read_text(encoding="utf-8")
        new = '        result = adapter.build(c, extra_env=extra, on_line=lines)   # 两件套照出'
        self.assertEqual(src.count(new), 1)
        old = types.ModuleType("android_export_old_fetch_first")   # 改前：出包前先 fetch_adb
        old.__file__ = android_export.__file__
        exec(compile(src.replace(new, '        fetch_adb(c)\n' + new), android_export.__file__, "exec"), old.__dict__)
        with mock.patch.object(old, "fetch_adb", side_effect=android_export.Failure("下载失败", code="adb_download_failed")):
            problems = adb_missing_problems(old.build_job, self)
        self.assertIn("两件套没出", problems)
        self.assertTrue(any(p.startswith("码是 adb_download_failed") for p in problems), problems)



class ReuseTests(unittest.TestCase):
    """「推到手机」重推（12-04）：上次出的两件套在、输入与游戏库这一款对得上 → 只推送（adapter.build 不跑）；
    任一项变了（选中的原件版本、S 级优化开关、出包版本、.img 被动过、记录没了）或这次不推（纯导出）→ 照常整单出。期望按约定手写"""
    GID = "0100000000ABCDEF"

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.lib = Path(self.tmp.name)
        self.game = {"id": self.GID, "name": "N", "packages": [
            {"type": "base", "titleId": self.GID, "version": 0, "sha256": "a" * 64, "size": 10},
            {"type": "update", "titleId": self.GID[:-3] + "800", "version": 65536, "sha256": "b" * 64, "size": 5}]}
        self.builds = 0

    def tearDown(self):
        self.tmp.cleanup()

    def fake_build(self, c, extra_env=None, on_line=None):
        self.builds += 1
        out = self.lib / "Android" / self.GID
        out.mkdir(parents=True, exist_ok=True)
        (out / "N.s2arm").write_bytes(b"s2arm %d" % self.builds)
        (out / "N.img").write_bytes(b"img %d" % self.builds)
        return dict(target="android", s2arm=str(out / "N.s2arm"), img=str(out / "N.img"), folder=str(out), outputBytes=1)

    def job(self, serial="SER1", sgrade=None, packed=("1.0", "abc")):
        from pack.targets.android import adapter
        r = dict(gameId=self.GID)
        if serial:
            r["installSerial"] = serial
        if sgrade is not None:
            r["sgrade"] = sgrade
        c = types.SimpleNamespace(r=r, engine=ROOT, library=self.lib, begin=lambda *_: None, catalog=lambda: {"games": [self.game]},
                                  **job_attrs(self))
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), mock.patch.object(adapter, "build", side_effect=self.fake_build), \
                mock.patch.object(android_export, "fetch_adb", return_value="adb"), \
                mock.patch.object(android_export, "push_to_phone") as push, \
                mock.patch.object(android_export, "engine_dir", return_value=None), \
                mock.patch("core.packed_by", return_value=dict(packed_by_version=packed[0], packed_by_build=packed[1])), \
                mock.patch("library.banner_for_export", lambda c, gid: None), \
                mock.patch.object(android_export.layout, "path", return_value=Path("/nonexistent/banner.jpg")):
            result = android_export.build_job(c)
        return result, push

    def test_repush_only_pushes(self):
        first, _ = self.job()
        self.assertEqual(self.builds, 1)
        again, push = self.job()
        self.assertEqual(self.builds, 1, "产物对得上还整单重出了")
        self.assertTrue(again.get("reused"))
        push.assert_called_once_with("adb", "SER1", first["s2arm"], first["img"], first["folder"], progress=mock.ANY, say=mock.ANY)
        self.assertEqual({k: again[k] for k in ("s2arm", "img", "folder", "installedSerial")},
                         {k: first[k] for k in ("s2arm", "img", "folder", "installedSerial")})

    def test_negative_controls_rebuild(self):
        """每一项变了都要重出（同一判据：builds 加 1、没有 reused）"""
        self.job()
        cases = []
        def changed(name, before=lambda: None, **kw):
            before()
            n = self.builds
            r, _ = self.job(**kw)
            cases.append((name, self.builds == n + 1 and not r.get("reused")))
        changed("更新版本变了", lambda: self.game["packages"][1].update(version=131072))
        changed("S 级优化取消", sgrade=False)
        changed("出包版本变了", packed=("1.1", "def"))
        changed(".img 被动过（修改时间变）", lambda: os.utime(self.lib / "Android" / self.GID / "N.img", ns=(1, 1)))
        changed("记录被删", lambda: (self.lib / "Android" / self.GID / android_export.RECEIPT).unlink())
        changed(".s2arm 被删", lambda: (self.lib / "Android" / self.GID / "N.s2arm").unlink())
        n = self.builds
        self.job(serial=None)
        cases.append(("纯导出（不推）照常出", self.builds == n + 1))
        r, _ = self.job()
        cases.append(("各项回到一致后：又只推送", r.get("reused") is True))
        self.assertEqual([name for name, ok in cases if not ok], [])

    def test_inputs_unavailable_never_reuse(self):
        """取不到输入（游戏库里没这款）→ 不复用、不记"""
        self.job()
        self.game["id"] = "0100000000000000"
        n = self.builds
        r, _ = self.job()
        self.assertEqual((self.builds, r.get("reused")), (n + 1, None))



class CatalogStatusTests(unittest.TestCase):
    """游戏库目录的安卓状态（catalog_status，12-05）：没出过 → None；出过 → 两件套路径 + 出包版本 + update 原因码。
    期望按约定手写：原因码只有 game / launcher / engine 三种；两件套被动过 / 删掉 / 记录没了 → None（当没出过）"""
    SHARED = dict(packedBy=dict(packed_by_version="1.0", packed_by_build="abc"), engine="")
    GID = ReuseTests.GID
    setUp, tearDown, fake_build, job = ReuseTests.setUp, ReuseTests.tearDown, ReuseTests.fake_build, ReuseTests.job   # 借出包替身，不重跑 ReuseTests 的用例

    def status(self, shared=SHARED):
        c = types.SimpleNamespace(library=self.lib)
        return android_export.catalog_status(c, self.game, shared)

    def test_never_packed(self):
        self.assertIsNone(self.status())

    def test_packed_fields(self):
        self.job(serial=None)
        out = self.lib / "Android" / self.GID
        got = self.status()
        self.assertEqual({k: got[k] for k in ("s2arm", "img", "folder", "packedBy", "update")},
                         dict(s2arm=str(out / "N.s2arm"), img=str(out / "N.img"), folder=str(out),
                              packedBy=dict(packed_by_version="1.0", packed_by_build="abc"), update=[]))
        self.assertEqual(got["at"], os.stat(out / "N.s2arm").st_mtime_ns // 1_000_000_000)

    def test_update_reasons(self):
        """每变一项只多出对应的原因码；回到一致后为空"""
        self.job(serial=None)
        out = self.lib / "Android" / self.GID
        cases = [("不变", self.status(), [])]
        cases.append(("出包版本变了", self.status(dict(self.SHARED, packedBy=dict(packed_by_version="1.1", packed_by_build="def"))), ["launcher"]))
        cases.append(("预编引擎变了", self.status(dict(self.SHARED, engine="e" * 64)), ["engine"]))
        cases.append(("共用身份取不到：不判 launcher / engine", self.status(None), []))
        self.game["packages"][1]["version"] = 131072
        cases.append(("更新版本变了", self.status(), ["game"]))
        cases.append(("三项都变", self.status(dict(packedBy={}, engine="e")), ["game", "launcher", "engine"]))
        self.game["packages"][1]["version"] = 65536
        cases.append(("改回来", self.status(), []))
        self.assertEqual([(n, got["update"]) for n, got, want in cases if got is None or got["update"] != want], [])
        self.assertTrue((out / android_export.RECEIPT).is_file())

    def test_gone_or_touched_is_none(self):
        out = self.lib / "Android" / self.GID
        cases = []
        for name, act in (("动过 .img", lambda: os.utime(out / "N.img", ns=(1, 1))),
                          ("删了 .s2arm", lambda: (out / "N.s2arm").unlink()),
                          ("记录没了", lambda: (out / android_export.RECEIPT).unlink())):
            self.job(serial=None)
            ok_before = self.status() is not None
            act()
            cases.append((name, ok_before and self.status() is None))
        self.assertEqual([n for n, ok in cases if not ok], [])


class PhoneGamesTests(unittest.TestCase):
    """手机总控台（12-05）：phone_games 读手机上 媒体目录/games/<程序号>/game.img 的 IMG 头比资源包号。期望按约定手写"""
    A, B, C = "0100000000000A00", "0100000000000B00", "0100000000000C00"

    @staticmethod
    def head(gid, pid):   # pack/img.py HDR：<8sII16s64s5Q
        return struct.pack("<8sII16s64s5Q", b"S2AIMG01", 1, 0, gid.encode(), pid.encode(), 0, 0, 0, 0, 0)

    def adb(self, installed=True, blocks=None, version="0.7.1"):
        def fake(adb, serial, *args, timeout=600):
            cmd = " ".join(map(str, args))
            if "pm path" in cmd:
                return (0, "package:/data/app/base.apk\n") if installed else (1, "")
            if "dumpsys package" in cmd:
                return 0, f"    versionCode=7001 minSdk=34\n    versionName={version}\n"
            if "game.img" in cmd:
                out = ""
                for name, data in blocks or []:
                    out += f"== /sdcard/Android/media/org.s2arm.android/games/{name}/\n"
                    out += "".join(f" {b:02x}" + ("\n" if i % 16 == 15 else "") for i, b in enumerate(data)) + "\n"
                return 0, out
            raise AssertionError(cmd)
        return fake

    def test_not_installed(self):
        with mock.patch.object(android_export, "_adb", side_effect=self.adb(installed=False)):
            self.assertEqual(android_export.phone_games("adb", "S", {}), dict(appInstalled=False, appVersion=None, games=[]))

    def test_games_against_library(self):
        library = {self.A: dict(name="甲", packId="p" * 64, packedBy=dict(packed_by_version="0.7.1")),
                   self.B: dict(name="乙", packId="q" * 64, packedBy=dict(packed_by_version="0.7.0")),
                   self.C: dict(name="丙", packId=None, packedBy=None)}
        blocks = [(self.A.lower(), self.head(self.A, "p" * 64)), (self.B, self.head(self.B, "x" * 64)),
                  (self.C, self.head(self.C, "y" * 64)), ("notagame", self.head(self.A, "p" * 64)),
                  ("0100000000000D00", b"not an image" * 20), ("*", b"")]
        with mock.patch.object(android_export, "_adb", side_effect=self.adb(blocks=blocks)):
            got = android_export.phone_games("adb", "S", library)
        self.assertEqual(got, dict(appInstalled=True, appVersion="0.7.1", games=[
            dict(gameId=self.A, name="甲", packId="p" * 64, matchesLibrary=True, packedBy=dict(packed_by_version="0.7.1")),
            dict(gameId=self.B, name="乙", packId="x" * 64, matchesLibrary=False, packedBy=None),
            dict(gameId=self.C, name="丙", packId="y" * 64, matchesLibrary=None, packedBy=None)]))

    def test_img_pack_id(self):
        self.assertEqual(android_export.img_pack_id(self.head(self.A, "abc")), "abc")
        self.assertIsNone(android_export.img_pack_id(b"S2AIMG01" + b"\0" * 10))
        self.assertIsNone(android_export.img_pack_id(b"NOTIMG01" + b"\0" * 200))

    def test_devices_job_games_only_when_asked(self):
        c = types.SimpleNamespace(r=dict(games=True), catalog=lambda: {"games": []})
        devs = [dict(serial="S1", state="device", model="m"), dict(serial="S2", state="unauthorized", model="n")]
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), mock.patch.object(android_export, "fetch_adb", return_value="adb"), \
                mock.patch.object(android_export, "list_devices", side_effect=lambda _: [dict(d) for d in devs]), \
                mock.patch.object(android_export, "phone_games", return_value=dict(appInstalled=True, appVersion="v", games=[])) as pg:
            got = android_export.devices_job(c)
            pg.assert_called_once_with("adb", "S1", {})   # 没连好的手机不去读
            self.assertEqual(got["devices"][0]["appInstalled"], True); self.assertNotIn("games", got["devices"][1])
            c.r = {}
            self.assertEqual(android_export.devices_job(c)["devices"], devs)   # 不带 games：形状不变


class ProgressTests(unittest.TestCase):
    """整单进度（12-05：出安卓包从头到尾 0%、只写「正在准备出包…」）：与打 iPhone 包同一套里程碑——开工发安卓计划、进解包，
    一键出包逐行输出经 adapter.build 的 on_line 切段，推到手机前进「推到手机」，成功记本机历史（kind = 计划名，体积按选中原件 sha256 去重求和）。
    样例行与期望段序手写（行序同 test_oneclick_lines.py）"""
    GID = ReuseTests.GID
    MADE_SIZE_GB = 4.0   # 原件 3 GB + 更新 1 GB；同一 sha256 的重复项只算一次

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.lib = Path(tmp.name)
        self.game = {"id": self.GID, "name": "N", "packages": [
            {"type": "base", "titleId": self.GID, "version": 0, "sha256": "a" * 64, "size": 3_000_000_000},
            {"type": "update", "titleId": self.GID[:-3] + "800", "version": 65536, "sha256": "b" * 64, "size": 1_000_000_000}]}
        self.attrs = job_attrs(self)

    def job(self, lines=(), serial=None, module=None):
        """跑一单 build_job（adapter.build 换成替身：把样例行逐行交给 on_line，再出两件套）→ (发过的计划, 进过的段, 推送时所在的段, 本机历史末行)"""
        module = module or android_export
        from pack.targets.android import adapter
        plans = []

        def fake_build(c, extra_env=None, on_line=None):
            for t in lines:
                if on_line:
                    on_line(t)
            out = self.lib / "Android" / self.GID
            out.mkdir(parents=True, exist_ok=True)
            (out / "N.s2arm").write_bytes(b"s2arm")
            (out / "N.img").write_bytes(b"img")
            return dict(target="android", s2arm=str(out / "N.s2arm"), img=str(out / "N.img"), folder=str(out), outputBytes=1)
        r = dict(gameId=self.GID, **({"installSerial": serial} if serial else {}))
        c = types.SimpleNamespace(r=r, engine=ROOT, library=self.lib, begin=lambda *_: None, catalog=lambda: {"games": [self.game]},
                                  **dict(self.attrs, emit=lambda kind, *a, **k: plans.append([m["id"] for m in k["milestones"]]) if kind == "plan" else None))
        pushed_at = []
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), mock.patch.object(adapter, "build", side_effect=fake_build), \
                mock.patch.object(module, "fetch_adb", return_value="adb"), \
                mock.patch.object(module, "push_to_phone", side_effect=lambda *a, **k: pushed_at.append(c.milestone)), \
                mock.patch.object(module, "engine_dir", return_value=None), \
                mock.patch("core.packed_by", return_value=dict(packed_by_version="1.0", packed_by_build="abc")), \
                mock.patch.object(module.layout, "path", return_value=Path("/nonexistent/banner.jpg")), \
                mock.patch.object(ms, "enter", wraps=ms.enter) as enter:
            module.build_job(c)
        rows = (self.attrs["private"] / "stats" / "prepare.jsonl").read_text().splitlines()
        return plans, [call.args[1] for call in enter.call_args_list], pushed_at, json.loads(rows[-1])

    def test_mac_lines(self):
        from test_oneclick_lines import ANALYZE, MAC_ANDROID_TAIL, MAC_HEAD
        plans, entered, pushed_at, row = self.job(MAC_HEAD + MAC_ANDROID_TAIL)
        self.assertEqual(plans, [["unpack", "refresh", *ANALYZE, "direct", "android"]])
        self.assertEqual(entered, ["unpack", "refresh", "android"])   # 产物根里没有直连临时版本：不进编译着色器库，也不卡住
        self.assertEqual(pushed_at, [])
        self.assertEqual((row["kind"], row["size_gb"], row["gameId"], sorted(row["seconds"])),
                         ("android_dual", self.MADE_SIZE_GB, self.GID, ["android", "refresh", "unpack"]))

    def test_mac_lines_with_phone(self):
        from test_oneclick_lines import ANALYZE, MAC_ANDROID_TAIL, MAC_HEAD
        plans, entered, pushed_at, row = self.job(MAC_HEAD + MAC_ANDROID_TAIL, serial="SER1")
        self.assertEqual(plans, [["unpack", "refresh", *ANALYZE, "direct", "android", "push"]])
        self.assertEqual(entered, ["unpack", "refresh", "android", "push"])
        self.assertEqual(pushed_at, ["push"])   # 推之前已进「推到手机」
        self.assertEqual(row["kind"], "android_push")

    def test_windows_lines(self):
        from test_oneclick_lines import win_android_lines
        plans, entered, pushed_at, row = self.job(win_android_lines(), serial="SER1")
        self.assertEqual(entered, ["unpack", "refresh", "direct", "android", "push"])
        self.assertEqual(row["kind"], "android_push")

    def test_repush_only_plan(self):
        from test_oneclick_lines import win_android_lines
        self.job(win_android_lines(), serial="SER1")
        plans, entered, pushed_at, row = self.job(win_android_lines(), serial="SER1")   # 两件套没变：只推
        self.assertEqual((plans, entered, pushed_at, row["kind"]), ([["push"]], ["push"], ["push"], "android_repush"))

    def test_negative_controls(self):
        """改回旧样子（不把认行器交给 adapter.build / 不发计划 / 删掉 Windows 安卓步名）→ 上面的判据各自变红"""
        from test_oneclick_lines import MAC_ANDROID_TAIL, MAC_HEAD, win_android_lines
        print('【负对照开始】', flush=True)   # 按设计红的反证输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(print, '【负对照结束】', flush=True)
        src = Path(android_export.__file__).read_text(encoding="utf-8")

        def mutant(name, old, new):
            self.assertEqual(src.count(old), 1, old)
            m = types.ModuleType(name)
            m.__file__ = android_export.__file__
            exec(compile(src.replace(old, new), android_export.__file__, "exec"), m.__dict__)
            return m
        no_line = mutant("android_export_no_on_line", "extra_env=extra, on_line=lines)", "extra_env=extra)")
        _, entered, _, _ = self.job(MAC_HEAD + MAC_ANDROID_TAIL, serial="SER1", module=no_line)
        self.assertEqual(entered, ["unpack", "push"], "不交认行器：一键出包期间一段都不进")
        no_plan = mutant("android_export_no_plan", '    ms.plan(c, size_gb, "android_push" if serial else "android_dual")\n', "")
        plans, _, _, row = self.job(MAC_HEAD + MAC_ANDROID_TAIL, module=no_plan)   # 不推：不走「两件套没变只推」那条路
        self.assertEqual((plans, row["kind"]), ([], "build"), "没发计划：界面没有分段，记历史的 kind 也不是安卓计划")
        with mock.patch.dict(ms.WIN_MILESTONES, android=()), mock.patch.dict(ms.WIN_START_MILESTONES, android=()):
            _, entered, _, _ = self.job(win_android_lines())
        self.assertEqual(entered, ["unpack"], "删掉安卓步名表：Windows 一键出包期间一段都不进")


class AdbShellQuoteTests(unittest.TestCase):
    """_adb 的 shell 参数：adb 把 shell 后面的参数用空格拼成一条交给手机 sh 再拆。按真 adb 语义（拼接后 shlex.split）核手机上拿到的参数，
    带空格的路径必须还是一个参数（12-09 vivo：「D2R Mobile」被拆成两段，ls / stat 落空、rm -rf 落到别的目录）；单个命令串原样交出（手写脚本）"""
    def phone_argv(self, *args):
        import shlex
        seen = []
        def run(argv, **kw):
            seen.append(argv)
            return types.SimpleNamespace(returncode=0, stdout="", stderr="")
        with mock.patch.object(android_export.subprocess, "run", run):
            android_export._adb("/usr/bin/adb", "S1", *args)
        argv = seen[0]
        self.assertEqual(argv[:4], ["/usr/bin/adb", "-s", "S1", "shell"])
        return shlex.split(" ".join(argv[4:]))

    def test_path_with_space_stays_one_argument(self):
        self.assertEqual(self.phone_argv("shell", "rm", "-rf", "/sdcard/Download/S2X/D2R Mobile/android"),
                         ["rm", "-rf", "/sdcard/Download/S2X/D2R Mobile/android"])

    def test_shell_metacharacters_are_not_interpreted(self):
        self.assertEqual(self.phone_argv("shell", "ls", "-1", "/sdcard/a b/$(id);*"), ["ls", "-1", "/sdcard/a b/$(id);*"])

    def test_single_command_string_passes_through(self):
        self.assertEqual(self.phone_argv("shell", 'for d in /x/*/; do echo "$d"; done'),
                         ["for", "d", "in", "/x/*/;", "do", "echo", "$d;", "done"])


if __name__ == "__main__":
    unittest.main()


class DownstreamRouteTests(unittest.TestCase):
    """玩家选了深度优化方案、方案登记了安卓：安卓这一单只走下游做包工具（downstream.build_android），不跑 adapter.build；
    没选方案 / 方案没登记安卓 → 照原版一键出包"""
    TITLE = "0100726014352000"

    def ctx(self):
        c = mock.Mock(engine=ROOT, r={"gameId": self.TITLE}, library=Path("/tmp/none"), **job_attrs(self))
        c.catalog.return_value = dict(games=[dict(id=self.TITLE)])
        return c

    def scheme(self):
        return dict(id="demo", name="Demo", repo="o/demo", license="MIT", titleIds=[self.TITLE], needs={}, bundle=dict(tag="v1", commit="c" * 40, sha256="", urls=[]),
                    targets=dict(android=dict(tool="t.py", hosts=["mac"], package="p", apk=dict(urls=[], sha256="a" * 64, tag="v1"))), copy={})

    def test_selected_scheme_skips_adapter_build(self):
        import downstream
        import milestones as ms
        calls = {}
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), \
             mock.patch.object(downstream, "requested", lambda c, g, plat=None: self.scheme()), \
             mock.patch.object(downstream, "hosts", lambda s, plat="ios": ["mac", "windows"]), \
             mock.patch.object(downstream, "build_android", lambda c, g, s, **k: calls.update(build=True, keep=k.get("keep_input")) or dict(outputPath="/o", downstream={})), \
             mock.patch.object(downstream, "install_android", lambda c, serial, rec: calls.update(install=serial) or dict(installedSerial=serial)), \
             mock.patch.object(downstream, "release_android_input", lambda rec: None), \
             mock.patch.object(android_export, "_size_gb", lambda c, g: 1.0), \
             mock.patch.object(ms, "record", lambda *a, **k: None), \
             mock.patch("pack.targets.android.adapter.build", side_effect=AssertionError("不该跑一键出包")):
            android_export.build_job(self.ctx())
        self.assertTrue(calls.get("build")); self.assertNotIn("install", calls)   # 没带 installSerial：只出包不装机

    def test_selected_scheme_with_serial_installs_after_build(self):
        import downstream
        import milestones as ms
        calls = {}
        c = self.ctx(); c.r["installSerial"] = "SERIAL9"
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), \
             mock.patch.object(downstream, "requested", lambda c, g, plat=None: self.scheme()), \
             mock.patch.object(downstream, "hosts", lambda s, plat="ios": ["mac", "windows"]), \
             mock.patch.object(downstream, "build_android", lambda c, g, s, **k: calls.update(keep=k.get("keep_input")) or dict(outputPath="/o", downstream={"x": 1})), \
             mock.patch.object(downstream, "install_android", lambda c, serial, rec: calls.update(install=serial) or dict(installedSerial=serial)), \
             mock.patch.object(downstream, "release_android_input", lambda rec: calls.update(released=rec)), \
             mock.patch.object(android_export, "_size_gb", lambda c, g: 1.0), \
             mock.patch.object(ms, "enter", lambda c, mid: None), \
             mock.patch.object(ms, "record", lambda *a, **k: None), \
             mock.patch("pack.targets.android.adapter.build", side_effect=AssertionError("不该跑一键出包")):
            r = android_export.build_job(c)
        self.assertEqual(calls.get("install"), "SERIAL9")
        self.assertTrue(calls.get("keep"), "要装机就得留住展开的 RomFS（data 从那里推）")
        self.assertEqual(r["installedSerial"], "SERIAL9")

    def test_no_scheme_keeps_the_original_route(self):
        import downstream
        import milestones as ms
        built = []
        c = self.ctx()
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), \
             mock.patch.object(downstream, "requested", lambda c, g, plat=None: None), \
             mock.patch.object(downstream, "build_android", side_effect=AssertionError("没选方案不该走下游")), \
             mock.patch.object(android_export, "export_inputs", lambda c, extra: None), \
             mock.patch("library.banner_for_export", lambda c, gid: None), \
             mock.patch.object(android_export, "_size_gb", lambda c, gid: 0.0), \
             mock.patch.object(ms, "plan", lambda *a, **k: None), mock.patch.object(ms, "enter", lambda *a, **k: None), mock.patch.object(ms, "record", lambda *a, **k: None), \
             mock.patch("pack.targets.android.adapter.build", lambda c, **k: built.append(1) or dict(target="android", s2arm="/s.s2arm", img="/s.img", folder="/f", outputBytes=1)):
            android_export.build_job(c)
        self.assertEqual(built, [1])

    def test_scheme_without_android_target_keeps_the_original_route(self):
        import downstream
        import milestones as ms
        built = []
        c = self.ctx()
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), \
             mock.patch.object(downstream, "requested", lambda c, g, plat=None: dict(self.scheme(), targets=dict(ios=dict(tool="t.py")))), \
             mock.patch.object(downstream, "build_android", side_effect=AssertionError("方案没登记安卓不该走下游")), \
             mock.patch.object(android_export, "export_inputs", lambda c, extra: None), \
             mock.patch("library.banner_for_export", lambda c, gid: None), \
             mock.patch.object(android_export, "_size_gb", lambda c, gid: 0.0), \
             mock.patch.object(ms, "plan", lambda *a, **k: None), mock.patch.object(ms, "enter", lambda *a, **k: None), mock.patch.object(ms, "record", lambda *a, **k: None), \
             mock.patch("pack.targets.android.adapter.build", lambda c, **k: built.append(1) or dict(target="android", s2arm="/s.s2arm", img="/s.img", folder="/f", outputBytes=1)):
            android_export.build_job(c)
        self.assertEqual(built, [1])

    def test_host_that_cannot_build_it_keeps_the_original_route(self):
        """玩家选了下游方案、这台电脑出不了它的安卓版：照原版出（原先开工前就报错停下）"""
        import downstream
        import milestones as ms
        built = []
        c = self.ctx()
        c.r["scheme"] = "d2r-mobile"
        s = dict(self.scheme(), id="d2r-mobile")
        with mock.patch.dict(os.environ, {"S2A_ANDROID_EXPORT": "1"}), \
             mock.patch.object(downstream, "HOST", "windows"), mock.patch.object(downstream, "match", lambda g, schemes=None, c=None: s), \
             mock.patch.object(downstream, "hosts", lambda s, plat="ios": ["mac"]), \
             mock.patch.object(downstream, "build_android", side_effect=AssertionError("这台电脑出不了")), \
             mock.patch.object(android_export, "export_inputs", lambda c, extra: None), \
             mock.patch("library.banner_for_export", lambda c, gid: None), \
             mock.patch.object(android_export, "_size_gb", lambda c, gid: 0.0), \
             mock.patch.object(ms, "plan", lambda *a, **k: None), mock.patch.object(ms, "enter", lambda *a, **k: None), mock.patch.object(ms, "record", lambda *a, **k: None), \
             mock.patch("pack.targets.android.adapter.build", lambda c, **k: built.append(1) or dict(target="android", s2arm="/s.s2arm", img="/s.img", folder="/f", outputBytes=1)):
            android_export.build_job(c)
        self.assertEqual(built, [1])