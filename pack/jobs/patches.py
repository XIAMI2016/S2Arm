"""社区补丁与金手指（帧率 / 画幅 / 画面 / 金手指，11-12 维护者：「库里的金手指、帧率、画幅都是经过验证的，玩家想用就给他打开，崩了再恢复不打开不就行」）：
出包时（解包之后、改写之前，各模块真构建号已知）向我们的下载站要这一款的统一包，条目写进私有缓存，生成 pack/cpatch.py 认的 INDEX.tsv，
交改写阶段 S2A_CPATCH_DIRS 编成「双路 + 槽」进包；金手指交 pack/jobs/cheats.py 写进金手指一栏。全部列出、全部默认关，玩家在「启动设置」里开。
  · 统一包（11-13 维护者：由我们的下载站分发、长期跟踪上游，上线后 README 致谢与来源说明）：我方 tools/patch_pack.py 从各上游整理，
    dl.s2arm.com/patches/v2/index.json（在册的包与 sha256）+ g/<程序号>.json.gz（这款的）+ b/<主程序构建号前 16 位>.json.gz（只认构建号的）。
    条目字节与上游原文件一致（编号按内容算），带来源库 / 提交号 / 原路径 / 作者 / 许可。
  · 本地优先、云端兜底（11-13 维护者）：启动器自带完整快照（<资源>/CommunityPatches/patches-v2.tar）；每次出包现取云端清单，
    只比这一款的包，本地没有 / 旧了就增量下这一个；云端取不到就用本地。来源可换：S2A_PATCH_BASE（目录或网址）、S2A_PATCH_SNAPSHOT（快照文件）。
  · 管线种子（11-13 维护者定：我方真跑记下的与外部公开清单、按程序号取；11-29 起单独成 g/<程序号>.pso.tsv.gz，清单键 g/<程序号>.pso，不再放统一包条目）：不进改写阶段，
    落到私有缓存 games/<程序号>/pso/cloud.tsv，交 S2A_PSO_SOURCES_EXTRA 给管线种子阶段（graphics/tools/direct/run_knowledge.py 排在本机来源之后），
    出成随包 pso_manifest.tsv，首局加载页后台预建；别的版本的行按本包直连库的键滤掉（pso_seed.py）。
  · 任何一步失败都静默跳过（记 stderr），不挡出包。仓库与安装包不放补丁字节。"""
from __future__ import annotations

from core import make_dirs
import base64
import gzip
import hashlib
import json
import os
import re
import sys
import threading
import time
import urllib.request
import zlib
from pathlib import Path

BASE = "https://dl.s2arm.com/patches/v2"
TIMEOUT = 10
MAX_BYTES = 64 << 20   # 防异常的安全阀（同 ios/cloud_seed.m kMaxBytes）：原先 4 MB，11-29 0400486024DEC000 / 0100F2C0115B6000的统一包超过、整包被拒
UA = "S2Arm-patches"
FIELDS = {"fps": "target_fps", "widescreen": "aspect", "gfx": "dir", "other": None}   # other：认不出是画面的（声音 / 玩法等，tools/patch_index.py）


def module_bids(exefs):
    """解包目录 exefs 里各模块（main / sdk / subsdk*）的构建号（大写全长十六进制，NSO 头 0x40 起 32 字节）"""
    out = {}
    for f in sorted(os.listdir(exefs)) if os.path.isdir(exefs) else []:
        p = os.path.join(exefs, f)
        if f.endswith(".npdm") or f == "rtld" or not os.path.isfile(p):
            continue
        with open(p, "rb") as h:
            if h.read(4) != b"NSO0":
                continue
            h.seek(0x40)
            out[f] = h.read(32).hex().upper()
    return out


def _get(url, tick=None):
    """tick：每收到一段就以收到的字节数调一次（提前下载报字节进度，Prefetch）；它有 size 时先以这次要收的字节数（Content-Length，没有 = 0）调一次"""
    if url.startswith("/") or url.startswith("file:"):
        data = Path(url[5:] if url.startswith("file:") else url).read_bytes()
        if tick:
            getattr(tick, "size", lambda n: None)(len(data)); tick(len(data))
        return data
    # 要压缩传输（12-05 Windows 出包机所在网络：清单 index.json 原样 824 KB 要 5.7 秒，压缩后 318 KB 2.2 秒）；解压同样封 MAX_BYTES
    req = urllib.request.Request(url, headers={"User-Agent": UA, "Accept-Encoding": "gzip"})
    with urllib.request.urlopen(req, timeout=TIMEOUT) as r:
        if tick is None:
            data = r.read(MAX_BYTES + 1)
        else:
            getattr(tick, "size", lambda n: None)(int(r.headers.get("Content-Length") or 0))
            parts, got = [], 0
            while got <= MAX_BYTES:
                part = r.read(min(64 << 10, MAX_BYTES + 1 - got))
                if not part:
                    break
                parts.append(part); got += len(part); tick(len(part))
            data = b"".join(parts)
        if (r.headers.get("Content-Encoding") or "").strip().lower() == "gzip":
            data = zlib.decompressobj(16 + zlib.MAX_WBITS).decompress(data, MAX_BYTES + 1)
    if len(data) > MAX_BYTES:
        raise ValueError("太大")  # 非玩家句
    return data


def lzma_error():
    import lzma
    return lzma.LZMAError


def _base():
    return (os.environ.get("S2A_PATCH_BASE") or BASE).rstrip("/")


def _snapshot_path(c):
    """随启动器安装的完整快照（11-13 维护者：补丁库随启动器装在本地、云端兜底）：<启动器资源>/CommunityPatches/patches-v2.tar
    （launchers/macos/build_app.py、launchers/windows/bundle_win.py 经 tools/patch_pack.py stage_snapshot 放进去）；S2A_PATCH_SNAPSHOT 可指别处（单测）"""
    e = os.environ.get("S2A_PATCH_SNAPSHOT")
    if e:
        return Path(e)
    r = getattr(c, "r", None) or {}
    d = Path(r.get("resources") or c.private) / "CommunityPatches"
    return d / "patches-v3.tar" if (d / "patches-v3.tar").is_file() else d / "patches-v2.tar"   # 0.5.0 起随包是 v3（分块 xz），老安装是 v2


def _snapshot(c):
    """→ (清单 bundles, 取包函数) ；没有快照 / 读不了 = ({}, None)。
    取包函数自己按快照清单核内容，核不过回 None：v2（tar 里各包是 .json.gz）核 gz 的 sha256、回 gz 字节；
    v3（tools/patch_pack.py to_v3：包原文按约 1 MB 一块拼起来 xz 压，安装包小 11 MB）核原文的 raw_sha256、回原文。bundle 两种都认"""
    import tarfile
    p = _snapshot_path(c)
    if not p.is_file():
        return {}, None
    try:
        with tarfile.open(p) as t:
            index = json.load(t.extractfile("index.json"))
    except (OSError, KeyError, ValueError, tarfile.TarError) as e:
        print(f"补丁：本地快照读不了（{type(e).__name__}），只用云端", file=sys.stderr)
        return {}, None
    bundles = index.get("bundles", {})
    def fetch(key):   # 每次取包开一次、用完即关（不让快照句柄挂到进程结束）
        meta = bundles.get(key) or {}
        try:
            with tarfile.open(p) as t:
                if index.get("schema") == 3:
                    import lzma
                    blk = lzma.decompress(t.extractfile(f"blk/{meta['block']:04d}.xz").read())
                    data, want = blk[meta["off"]:meta["off"] + meta["len"]], meta.get("raw_sha256")
                else:
                    data, want = t.extractfile(_file(key, meta)).read(), meta.get("sha256")
        except (OSError, KeyError, ValueError, tarfile.TarError, lzma_error()):
            return None
        return data if want and hashlib.sha256(data).hexdigest() == want else None
    return bundles, fetch


def cloud_manifest(tick=None):
    """云端清单（每次出包现取，同下载站 index.json）→ bundles；取不到 = None（离线 / 下载站不通：只用本地）。tick 同 _get"""
    try:
        d = json.loads(_get(_base() + "/index.json") if tick is None else _get(_base() + "/index.json", tick))
        return d.get("bundles", {}) if d.get("schema") == 2 else None
    except Exception as e:
        print(f"补丁清单：云端没取到（{type(e).__name__}），用本地", file=sys.stderr)
        return None


def _file(key, meta):
    """包在下载站 / 快照里的文件名：清单条目写了 file 的用它（管线种子 g/<程序号>.pso → g/<程序号>.pso.tsv.gz），否则 <键>.json.gz"""
    return (meta or {}).get("file") or key + ".json.gz"


def bundle(c, key, cloud, snap, snap_get):
    """这一款的一个统一包 → 条目列表（bundle_bytes 取字节、这里解 JSON）"""
    data = bundle_bytes(c, key, cloud, snap, snap_get)
    if data is None:
        return []
    try:   # 增量缓存 / 云端 / v2 快照给 gz，v3 快照给原文
        return json.loads(gzip.decompress(data) if data[:2] == b"\x1f\x8b" else data).get("items", [])
    except (OSError, ValueError):
        return []


def bundle_bytes(c, key, cloud, snap, snap_get, tick=None):
    """这一款的一个包的字节（gz 或 v3 快照给的原文）；没有 = None。本地优先、云端兜底（11-13 维护者）：
      云端取得到：以云端清单为准——本地（之前增量下过的 / 随启动器装的快照）有同 sha256 的直接用，没有才下这一个包（增量），下好存进私有缓存；
                  云端清单里已经没有这个包（上游删了）= 不用；
      云端取不到 / 云端有更新但这个包没下下来：用本地已有的（增量下过的优先，其次快照）。核不过 sha256 的一律不用"""
    cache = Path(c.private) / "community-cache" / "v2"
    name = _file(key, (cloud or {}).get(key) or (snap or {}).get(key))
    p = cache / name
    have = p.read_bytes() if p.is_file() else None
    if cloud is not None:
        want = (cloud.get(key) or {}).get("sha256")
        if not want:
            return None
        data = None
        if have is not None and hashlib.sha256(have).hexdigest() == want:
            data = have
        elif snap_get and (snap.get(key) or {}).get("sha256") == want:
            data = snap_get(key)
        else:
            try:
                got = _get(f"{_base()}/{name}") if tick is None else _get(f"{_base()}/{name}", tick)
            except Exception as e:
                print(f"补丁：{key} 没取到（{type(e).__name__}）", file=sys.stderr)
                got = None
            if got is not None and hashlib.sha256(got).hexdigest() == want:
                make_dirs(p.parent); p.write_bytes(got); data = got
                print(f"补丁：{key} 云端有更新，已增量下载（{len(got)} 字节）", file=sys.stderr)
            elif got is not None:
                print(f"补丁：{key} 内容与云端清单不符，不收", file=sys.stderr)
        if data is None:   # 云端有更新却没下下来（断网 / 下载站不通 / 内容不符）：退回本地已有的（增量下过的 > 随启动器装的快照），不因为下不到更新就一条都不打（11-14 维护者：内置补丁库优先）
            data = _local(have, snap, snap_get, key)
    else:
        data = _local(have, snap, snap_get, key)
    return data


def pso_text(c, gid, src=None):
    """这款的云端管线种子（下载站 g/<程序号>.pso.tsv.gz：全部种子拼成的一份 pso_user.tsv 格式文本，tools/patch_pack.py 出；清单键 g/<程序号>.pso）→ 原文字节；没有 = None。
    11-29 起种子不再放统一包 JSON 的 kind = pso 条目里（手机整份解开 119 MB、峰值 432 MB），只认这一种"""
    key = f"g/{gid.upper()}.pso"
    cloud, snap, snap_get = src or sources(c)
    data = bundle_bytes(c, key, cloud, snap, snap_get)
    try:
        return gzip.decompress(data) if data and data[:2] == b"\x1f\x8b" else data
    except (OSError, EOFError):
        print(f"补丁：{key} 解不开，不收", file=sys.stderr)
        return None


def _local(have, snap, snap_get, key):
    """本地已有的这个包：增量下过的（私有缓存）> 随启动器装的快照（核过快照清单里的 sha256）；都没有 = None"""
    if have is not None:
        return have
    # 快照的取包函数自己按快照清单核过内容（v2 核 gz、v3 核原文），这里不再按 gz 的 sha256 重核
    return snap_get(key) if snap_get and (snap.get(key) or {}).get("sha256") else None


_MANIFEST = {}


def manifest():
    """云端清单，按下载站地址只取一次（取不到的 None 也记下，不再白等超时）；每次出包从 prepare 开头重取一次（那里先清掉）。
    12-05 Windows 出包机实测：一次出包的 prepare 里取了四次（金手指、统一包、补丁记号的 _has_fpsl、version_key 各一次），每次 4–10 秒，
    解包读满后整体停了 30 秒；界面那时写着「校验合并结果并写入缓存」，校验与写缓存本身只用 0.2 秒"""
    base = _base()
    if base not in _MANIFEST:
        _MANIFEST[base] = cloud_manifest()
    return _MANIFEST[base]


def version_key(c, gid, main_bid=""):
    """这款在补丁库里的包版本（老游戏补 S 级优化的记号用，pack/jobs/rewrite_refresh.py sgrade_key）：按程序号的包 + 按主程序构建号的包各自的 sha256
    （云端清单优先，取不到用随启动器装的快照）。云端清单一个进程只取一次（manifest，一次更新核几十款不重复请求）"""
    cloud = manifest()
    snap, _ = _snapshot(c)
    keys = [f"g/{gid.upper()}"] + ([f"b/{main_bid[:16].upper()}"] if len(main_bid) >= 16 else [])
    src = cloud if cloud is not None else snap
    return hashlib.sha256("|".join(f"{k}={(src.get(k) or {}).get('sha256', '')}" for k in keys).encode()).hexdigest()[:12]


def sources(c):
    """（云端清单, 快照清单, 快照取包函数）：一次出包取一次，统一包与管线种子共用（不重复请求下载站清单）"""
    return (manifest(),) + _snapshot(c)


def items_for(c, gid, main_bid, src=None):
    """这款的条目：按程序号的包 + 按主程序构建号的包（没写程序号、只认构建号的；sdk 等公共模块不按它认：各游戏同一份二进制，
    按它认会串款，11-12 实测暗黑 3 的 sdk 认上古惑狼赛车的帧率补丁）。每条核内容 sha256，对不上的不收"""
    keys = [f"g/{gid.upper()}"] + ([f"b/{main_bid[:16].upper()}"] if len(main_bid) >= 16 else [])
    cloud, snap, snap_get = src or sources(c)
    out = []
    for k in keys:
        for it in bundle(c, k, cloud, snap, snap_get):
            try:
                data = base64.b64decode(it.get("data", ""), validate=True)
            except ValueError:
                continue
            if hashlib.sha256(data).hexdigest() == it.get("sha256"):
                out.append((it, data))
    return out


def cheat_rows(c, gid, bids):
    """这款的金手指（各金手指库与补丁库附带的 cheats/<构建号>.txt）：→ [(构建号前 16 位, 文本, 来源库, 作者, 许可, 原路径)]；bids 空 = 各版本都取"""
    main = next(iter(bids), "") if bids else ""
    out = []
    for it, data in items_for(c, gid, main):
        if it.get("kind") != "cheat" or not it.get("bids"):
            continue
        bid = it["bids"][0][:16].upper()
        if bids and bid not in bids:
            continue
        src = it.get("source") or {}
        out.append((bid, data.decode("utf-8", "replace"), src.get("repo", ""), it.get("author", ""), it.get("license", ""), src.get("path", "")))
    return out


def fetch(c, game, exefs, target="mac"):
    """→ 交 S2A_CPATCH_DIRS 的索引目录列表：统一包的各类索引（index_dirs）+ 玩家导入的 mod 代码补丁；什么都没取到 = []"""
    dirs = index_dirs(c, game, exefs, target)
    import mods   # 玩家导入的 mod 带的代码补丁（11-15 维护者：出包 / S 级升级时编进程序，运行时跟 mod 开关走）
    md = mods.code_index(c, game)
    if md:
        dirs.append(md)
        print(f"补丁：{game['id'].upper()} 玩家导入的 mod 代码补丁一并编入（{md}）", file=sys.stderr)
    return dirs


MOBILE = ("ios", "android")   # 手机包：社区补丁按 iPhone 口径过滤（index_dirs）
QUALITY = Path(__file__).resolve().parents[1] / "patch_quality.tsv"   # 社区补丁质量表（pack/patch_quality.tsv）：真机画面不对、标「不纳入」的补丁


def rejected():
    """质量表里结论为「不纳入」的补丁 → {sha256 前 16 位: 理由}；没有这张表 = 空（不是错）"""
    out = {}
    if QUALITY.is_file():
        for line in QUALITY.read_text(encoding="utf-8").splitlines():
            f = line.split("\t")
            if line.startswith("#") or len(f) < 4 or f[0] == "sha16":
                continue
            if f[2].strip() == "不纳入":  # 非玩家句（质量表取值，不是给玩家看的话）
                out[f[0].strip().lower()[:16]] = f[3].strip()
    return out


def index_dirs(c, game, exefs, target="mac"):
    """统一包这一款的条目 → 交 S2A_CPATCH_DIRS 的索引目录列表（每类一个：fps / widescreen / gfx）；什么都没取到 = []。
    c 只用 private（缓存根）与 r（启动器资源目录，取随包快照；没有 = 只用云端）：维护方出包机道（pack/orch/oneclick_win.py --patches）不带作业层也能调。
    target = "ios" / "android"（手机包，MOBILE）时画面类（gfx）只带降负载的（条目 dir = load，tools/patch_index.py gfx_dir：关后处理 / 降阴影 / ≤720p 等；11-16 维护者拍板，
    取代 11-13「画面补丁 iOS 不进包」；安卓与 iOS 同口径）。提画质与认不出的照旧不带：多是主机模式分辨率（1080p / 4K 底座），手机上用不着、可能被系统杀。
    和满屏补丁改同一处时满屏优先（pack/cpatch.py plan 排序：画面类最后占位，落选的在结果页写「和别的补丁改同一处」）"""
    gid = game["id"].upper()
    cache = Path(c.private) / "community-cache"
    bids = module_bids(exefs)
    src = sources(c)
    rows = [x for x in items_for(c, gid, bids.get("main", ""), src) if x[0].get("kind") != "cheat"] if bids else []   # 金手指走 pack/jobs/cheats.py
    rows = [x for x in rows if x[0].get("kind") != "pso"]   # 统一包里旧的管线种子条目不用：种子只认 g/<程序号>.pso.tsv.gz（pso_text）
    bad = rejected()   # 质量表「不纳入」：整份不进索引（出包不打、启动器补丁列表也不列），这款落到满屏来源的下一档
    for it, _ in [x for x in rows if (x[0].get("sha256") or "").lower()[:16] in bad]:
        print(f"补丁：{gid} 不纳入 {it.get('sha256', '')[:16]}（质量表：{bad[it['sha256'].lower()[:16]][:60]}）", file=sys.stderr)
    rows = [x for x in rows if (x[0].get("sha256") or "").lower()[:16] not in bad]
    pso_write(cache / "games" / gid / "pso", pso_text(c, gid, src))
    if target in MOBILE:
        rows = [x for x in rows if (x[0].get("cat") if x[0].get("cat") in FIELDS else "other") != "other"
                and (x[0].get("cat") != "gfx" or x[0].get("dir") == "load")]   # iPhone 不打其它类；画面类只打降负载的
    out = {}
    for it, data in rows:
        cat = it.get("cat") if it.get("cat") in FIELDS else "other"   # 认不出的类别按其它（不默认开），不当画面
        # 在索引目录之内（pack/cpatch.py 拒收逃出索引目录的路径）；按内容哈希分目录、只留原文件名（IPS / FPSLocker 靠文件名认构建号）——
        #   照上游原路径摆会撞 Windows 260 字符路径上限（11-12 Windows 出包机实测：上游路径带游戏名与长目录名）
        name = os.path.basename(it.get("name") or "") or "patch"
        local = cache / "games" / gid / cat / "files" / it["sha256"][:12] / name
        if not (local.is_file() and local.read_bytes() == data):
            make_dirs(local.parent)
            local.write_bytes(data)
        out.setdefault(cat, []).append((it, local))
    dirs = []
    for cat, got in sorted(out.items()):
        d = cache / "games" / gid / cat
        make_dirs(d)
        col = FIELDS[cat]
        # origin：上游原路径（本机缓存按哈希分目录、路径里不再有画幅写法；pack/cpatch.py adapt_families 按它认「同一模板按画幅生成的一族」）
        head = ["game", "title_id", "path", "type", "source", "license", "in_pack", "sha256"] + ([col] if col else []) + ["origin"]
        lines = ["\t".join(head)]
        for it, local in got:
            src = it.get("source") or {}
            vals = ["", gid, Path(os.path.relpath(local, d)).as_posix(), it["kind"], src.get("repo", ""), it.get("license", ""), "yes", it["sha256"]] + ([it.get(col, "")] if col else []) \
                + [src.get("repo", "") + "/" + src.get("path", "") + ("/" + src["member"] if src.get("member") else "")]
            lines.append("\t".join(str(v).replace("\t", " ") for v in vals))
        (d / "INDEX.tsv").write_text("\n".join(lines) + "\n", encoding="utf-8")
        dirs.append(str(d))
    if rows:
        print(f"补丁：{gid} 统一包 {len(rows)} 份（{'、'.join(f'{k} {len(v)}' for k, v in sorted(out.items()))}）", file=sys.stderr)
    return dirs


def pso_write(d, text):
    """云端管线种子原文 → d/cloud.tsv；每次整目录重写（上游撤掉的种子不留旧文件）"""
    import shutil
    shutil.rmtree(d, ignore_errors=True)
    if text:
        make_dirs(d)
        (d / "cloud.tsv").write_bytes(text)
        print(f"补丁：管线种子 {len(text)} 字节", file=sys.stderr)


def pso_dir(c, game):
    """fetch 落下的这款管线种子目录；没有种子 = None"""
    d = Path(c.private) / "community-cache" / "games" / game["id"].upper() / "pso"
    return str(d) if d.is_dir() and any(d.glob("*.tsv")) else None


def pso_refresh(c, gid):
    """只刷新这款的云端管线种子缓存（pso_dir；同 index_dirs 里 pso_text → pso_write 那一步，不取别的补丁）→ 取到并写了 = True。
    「更新这款」重编着色器库前调（sgrade_bf.rebuild）：原先只有出包 / 推送前补表（seed_refresh 经 fetch）才写这个缓存，这台电脑没出过这款、
    清过缓存时重编出的种子表没有云端那份（12-25 普查：一款开放世界游戏 iPad 52066 行 → 0）。取不到（离线、下载站没有这款）不动已有缓存"""
    text = pso_text(c, gid)
    if not text:
        return False
    pso_write(Path(c.private) / "community-cache" / "games" / gid.upper() / "pso", text)
    return True


def seed_sources(c, game, old=None):
    """交给管线种子阶段的额外来源（S2A_PSO_SOURCES_EXTRA，系统分隔符，graphics/tools/direct/run_knowledge.py 排在本机 pso_seed/ 之后、按这里的先后）：
    ① 玩家自己 iPhone 上真跑见过的（装机前 install.pull_seen 拉回的 games/<程序号>/seen/*.tsv，同 pso_user.tsv 格式；11-20：原先只给两段式热键用，
       重新出包时这些管线不进种子，玩过的场景照旧首遇现编）② 云端统一包里这款的管线种子（pso_dir）
    ③ old：重出种子表时被换掉的那张旧表（pso_manifest.tsv 文件；不存在就不带），排最后。重出（「更新这款」重编库、推送前补表）要带上它，
       种子表才只多不少：旧表的行多来自当时的云端种子 / 别的机器，这台电脑未必还有那些来源；设备上的 pso_user.tsv 又不记随包表里已有的行
       （graphics/nvn/gfx/nvn/nvn_mtl.m pso_user_seen_load 把随包表算进已见），旧表不带过来，这些管线就哪儿都没有了。
       对不上新库键的行由 pso_seed.py 照常滤掉。都没有 = None"""
    import layout
    out = []
    seen = layout.path(c, game["id"].upper(), "seen", create=False)
    if seen.is_dir() and any(seen.glob("*.tsv")):
        out.append(str(seen))
    cloud = pso_dir(c, game)
    if cloud:
        out.append(cloud)
    if old and Path(old).is_file():
        out.append(str(old))
    return os.pathsep.join(out) or None


def packed_mark(c, gid, exefs):
    """这次出包带进改写的补丁记号，交付时写进这款的记录（iPhone game.json ios、Mac 清单），与更新 / 起局比的是同一个键：
    不记的话刚出完包第一次推手机、第一次起局都判「要补 S 级优化」，按同一份补丁整款再改写一遍。
    按查库这一刻算：出包几十分钟里补丁库或金手指变了，记号对不上、照常补。查库没成 / 玩家取消了不记；算不出 = 不记（同以前）"""
    import rewrite_refresh as rr
    try:
        bid = (module_bids(exefs).get("main") or "")[:16].upper()
        return dict(gid=gid, sgradeKey=rr.sgrade_key(c, gid, rr.rewriter_id(c), bid), mainBid=bid) if len(bid) == 16 else None
    except Exception as e:   # 记号是附加：算不出不挡出包（同 prepare 的查库）
        print(f"【黄】补丁记号没算出来，装机时会再核一遍：{type(e).__name__}: {e}", file=sys.stderr)
        return None


def packed(c, gid):
    """prepare 记的这一款的补丁记号（packed_mark）；不是这一款 / 没有 = 空"""
    m = getattr(c, "sgrade_packed", None)
    return m if isinstance(m, dict) and m.get("gid") == gid.upper() else {}


PREFETCH = "下载社区补丁（字节）"  # 非玩家句（进度协议的计数名；（字节）结尾 = 按字节显示，core.emit_stage_counter）


def _download_size(c, key, cloud, snap):
    """bundle_bytes 会不会去下这个包、下多少字节（云端清单的 size）：本地缓存或快照里已有同 sha256 的 / 云端没有这个包 / 云端取不到 → 0。判法同 bundle_bytes"""
    meta = (cloud or {}).get(key) or {}
    want = meta.get("sha256")
    if cloud is None or not want:
        return 0
    p = Path(c.private) / "community-cache" / "v2" / _file(key, meta)
    if p.is_file() and hashlib.sha256(p.read_bytes()).hexdigest() == want:
        return 0
    return 0 if ((snap or {}).get(key) or {}).get("sha256") == want else int(meta.get("size") or 0)


class Prefetch:
    """解包的同时在后台取云端清单、下这款要用的包（12-05：Windows 出包机约 150 KB/s，解包读满后这些下载要停 15 秒，整体进度不动）。
    要哪些包与 prepare 完全相同：按程序号的 g/<程序号>、管线种子 g/<程序号>.pso、按主程序构建号的 b/<构建号前 16 位>。
    清单只要下载站地址，解包一开始就取；构建号要等解包写出 exefs/main（NSO 头 0x40，同 module_bids；exefs 在资源分区之前解出，实测解包开头 0.1 秒内就有，
    取清单要一两秒）。拿到构建号再一起下三个包：要下多少字节一次定下来，只用一个字节计数（中途换总数或接第二个计数，整体进度会停住等它追上）。
    只是把 bundle_bytes 提前调一遍：下的、存的、核 sha256 的、打的字都同 prepare 原来那样，下载结果与出包产物不变；之后 prepare 走的是同一份私有缓存。
    下载进度按出包进度协议写「下载社区补丁（字节） 已收 / 总数」：总数先是清单本身的字节数（响应头 Content-Length，收到响应头就有，一般在解包读满之前），
    清单解开后加上要下的这几个包的 size（云端清单里的），总数只变这一次、已收只增不减。作业层读到就并进整单进度（overall.py ③）：
    计数要在解包计数满之前出现，整体进度才会在解包读满后接着走（后出现的计数从 0 起，平均值掉下去，要等它追上来）。
    出错只记一行、不抛：prepare 照原样再查一遍，原有的报错和黄字一个不少。作业取消或 stop() 后在下一段数据 / 下一个包之前停"""
    def __init__(self, c, game, extraction, progress=None):
        self.c, self.gid, self.main = c, game["id"].upper(), Path(extraction) / "exefs" / "main"
        self.progress = progress
        self.halt = threading.Event()
        self.thread = threading.Thread(target=self._run, name="patches-prefetch", daemon=True)
        self.thread.start()

    def stopped(self):
        return self.halt.is_set() or bool(getattr(self.c, "cancelled", False))

    def _bid(self):
        while not self.stopped():
            try:
                with open(self.main, "rb") as f:
                    head = f.read(0x60)
                if len(head) == 0x60 and head[:4] == b"NSO0":
                    return head[0x40:0x48].hex().upper()
            except OSError:
                pass
            self.halt.wait(0.2)
        return ""

    def _run(self):
        try:
            tick = _Bytes(self) if self.progress else None   # 起跑就报（清单部分先按估值），见 _Bytes
            _MANIFEST[_base()] = cloud_manifest(tick)   # 这次出包现取一次云端清单（同 prepare 原来开头那样），后面 prepare 共用（manifest）
            cloud = _MANIFEST[_base()]
            if tick:
                tick.manifest_done(cloud is not None)
            snap, snap_get = _snapshot(self.c)
            bid = self._bid()
            keys = [f"g/{self.gid}", f"g/{self.gid}.pso"] + ([f"b/{bid}"] if bid else [])
            if tick:
                tick.size(sum(_download_size(self.c, k, cloud, snap) for k in keys), last=True)
            # 几个包同时下（各开一条连接）：下载站单条连接限速，Windows 出包机实测三个文件串行 13.6–16.6 秒、同时下 5.1–5.5 秒。
            #   各包写各自的缓存文件，互不相干；包的字节数上面已按清单记进总数，这里只记收到的
            from concurrent.futures import ThreadPoolExecutor
            with ThreadPoolExecutor(max_workers=len(keys)) as pool:
                for f in [pool.submit(bundle_bytes, self.c, k, cloud, snap, snap_get, tick and tick.got) for k in keys if not self.stopped()]:
                    f.result()
            if tick:
                tick.finish()
        except Exception as e:   # 提前下载只是省时间：出错 prepare 照原样再查
            print(f"补丁：解包时提前下载没做完（{type(e).__name__}: {e}），接着照常查库", file=sys.stderr)

    def stop(self):
        self.halt.set()


    def wait(self, c, progress=None):
        """等后台下完：每 0.5 秒查一次取消；有进度文件就接着读（解包已结束，没人读它了），整体进度按下载字节照常走"""
        pos = os.path.getsize(progress) if progress and os.path.exists(progress) else 0
        try:
            while self.thread.is_alive():
                if hasattr(c, "check"):
                    c.check()   # 取消：抛出，下面 finally 叫停后台
                self.thread.join(0.5)
                if progress and hasattr(c, "stage_progress"):
                    pos = c.stage_progress(progress, pos)
            if progress and hasattr(c, "stage_progress"):
                c.stage_progress(progress, pos, final=True)
        finally:
            self.stop()


MANIFEST_GUESS = 317624   # 清单估值的兜底：12-05 Windows 出包机 curl --compressed 实收 index.json 317624 字节（压缩后约 318 KB）；之后按上一次实收（MANIFEST_BYTES）


def _manifest_bytes_file(c):
    return Path(c.private) / "community-cache" / "manifest-bytes.txt"   # 上一次出包取清单的实收字节数（给下一次当估值）


class _Bytes:
    """Prefetch 的字节计数（出包进度协议，tools/progress.py Ticker 写）。后台一起跑就报（解包计数满之前就得在：整体进度按本步各计数平均，
    后出现的计数从 0 起，平均值掉下去要等它追上——12-05 Windows 实机清单 5–9 秒才收完，解包段整体停 9.6 秒）：
      ① 起跑：清单部分先按估值报 0/估值（上一次出包的实收字节，没有记录用 MANIFEST_GUESS）；
      ② 收到响应头有 Content-Length：清单部分换成它（替换，不累加）；
      ③ 收清单时按实收往前走；实收到了 / 超过清单部分的总数先不报（不报满，后面还要加包），等清单收完再按实收抬；
      ④ 清单收完（manifest_done）：清单部分 = 实收，再加上要下的各包字节（size(n, last=True)），之后照常报到满；实收写回缓存给下一次。
    总数只在 ②④ 变，已完成只增不减。什么都没下到（清单取不到、也没包要下）：按起跑时报的总数报满，计数不悬着"""
    def __init__(self, pre):
        import importlib.util
        spec = importlib.util.spec_from_file_location("_s2a_progress", Path(pre.c.engine) / "tools" / "progress.py")
        self.mod = importlib.util.module_from_spec(spec); spec.loader.exec_module(self.mod)
        self.pre, self.done, self.last = pre, 0, False
        self.lock = threading.Lock()   # 几个包同时下，各线程都来记
        try:
            guess = int(_manifest_bytes_file(pre.c).read_text().strip())
        except (OSError, ValueError):
            guess = 0
        self.manifest = guess if guess > 0 else MANIFEST_GUESS   # 清单部分的总数（估值 → Content-Length → 实收）
        self.packs = 0
        self.ticker = self._new()

    def _new(self):
        return self.mod.Ticker(PREFETCH, self.manifest + self.packs, done=self.done, path=self.pre.progress)

    def size(self, n, last=False):
        """last=False：清单的 Content-Length（替换估值）；last=True：清单已收完，n = 要下的各包字节"""
        with self.lock:
            if not last:
                if n > 0 and n != self.manifest:
                    self.manifest = max(n, self.done)
                    self.ticker = self._new()
                return
            self.last, self.packs = True, max(n, 0)
            if self.manifest + self.packs <= 0:
                return
            self.ticker = self._new()
            self.ticker.update(self.done)

    def manifest_done(self, ok):
        """清单收完：清单部分 = 实收；取到了就把实收写回缓存（下一次出包的估值）"""
        with self.lock:
            got = self.done
        if ok and got > 0:
            try:
                p = _manifest_bytes_file(self.pre.c)
                make_dirs(p.parent)
                p.write_text(f"{got}\n", encoding="utf-8")
            except OSError:
                pass
        with self.lock:
            if got > 0:
                self.manifest = got
            elif not ok:   # 清单没取到、一个字节没收：清单部分算 0（不硬撑估值）
                self.manifest = 0

    def finish(self):
        """后台跑完：计数没报满（什么都没下到）就按当时的总数报满，不悬在半路"""
        with self.lock:
            if self.manifest + self.packs <= 0:
                self.manifest = max(self.ticker.total, 1)
                self.done = self.manifest
                self.ticker = self._new()

    def __call__(self, n):
        self.got(n)

    def got(self, n):
        if self.pre.stopped():
            raise InterruptedError("出包已取消")  # 非玩家句
        with self.lock:
            self.done += n
            # 收清单时实收到了 / 超过清单部分的总数：先不报（报了就是「收满」，后面加上包的字节又得倒回去），清单收完再按实收抬总数（manifest_done）
            if self.last or self.done < self.manifest:
                self.ticker.update(self.done)


def start_prefetch(c, game, extraction, env):
    """出包作业解包一开始调（build.ensure_extract prefetch=True）：起 Prefetch 记在 c 上，prepare 开头等它。出包页取消了 S 级优化 → 不下（prepare 也不查库）"""
    if ((getattr(c, "r", None) or {}).get("sgrade") is False):
        return None
    c.patch_prefetch = Prefetch(c, game, extraction, (env or {}).get("S2A_PROGRESS"))
    return c.patch_prefetch


def prepare(c, game, extraction, env, target="mac"):
    """出包作业在解包之后、改写之前调（build.prepare：Mac / ipa.build：target="ios" / 安卓 pack/targets/android/adapter.build：target="android"）：金手指与补丁都按真构建号查库，结果交改写阶段的环境变量。
    出包页「S 级优化（Beta）」取消勾选（请求 sgrade = false，v0.4.0 维护者：缺省勾上、玩家可取消）= 这次出包不带社区补丁与金手指（原生方案）：
    不查库、改写阶段整体不编（S2A_CPATCH=none，pack/stage_rewrite.sh 也不再从本机补丁库目录兜底）；管线种子不是社区补丁，照带"""
    off = (getattr(c, "r", None) or {}).get("sgrade") is False
    c.sgrade_packed = None
    pre = getattr(c, "patch_prefetch", None)
    if pre is not None:   # 解包时已在后台取了清单、下了包（Prefetch）：等它做完，下面金手指、统一包、补丁记号都用它取的那份清单与缓存
        c.patch_prefetch = None
        pre.wait(c, (env or {}).get("S2A_PROGRESS"))
    else:
        _MANIFEST.pop(_base(), None)   # 这次出包现取一次云端清单，下面金手指、统一包、补丁记号共用（manifest）
    try:   # 记下这款这次出包的选择：老游戏补 S 级优化（pack/jobs/rewrite_refresh.py）按它决定补不补
        import layout
        layout.update_info(c, game["id"].upper(), sgradeOff=off)
    except Exception:
        pass
    if off:
        env["S2A_CPATCH"] = "none"; env.pop("S2A_CPATCH_DIRS", None); env.pop("S2A_CHEATS_DIRS", None)
        seed = seed_sources(c, game)
        if seed:
            env["S2A_PSO_SOURCES_EXTRA"] = seed
        print("补丁：出包页取消了 S 级优化，这次不带社区补丁与金手指", file=sys.stderr)
        return
    import cheats
    try:
        cheats.fetch(c, game)
        d = cheats.cheats_dir(c, game["id"].upper(), create=False)
        import layout
        if any(f.name not in cheats.SKIP for f in layout.entries(d, "*.txt")):   # 不算 exFAT 的 ._<名>.txt 附属文件
            env["S2A_CHEATS_DIRS"] = str(d)
        dirs = fetch(c, game, os.path.join(str(extraction), "exefs"), target)
        seed = seed_sources(c, game)
        if seed:
            env["S2A_PSO_SOURCES_EXTRA"] = seed
    except Exception as e:   # 查库是附加：任何意外都不挡出包
        print(f"【黄】金手指 / 补丁查库出错，这次不带：{type(e).__name__}: {e}", file=sys.stderr)
        return
    c.sgrade_packed = packed_mark(c, game["id"].upper(), os.path.join(str(extraction), "exefs"))
    if dirs:
        env["S2A_CPATCH_DIRS"] = os.pathsep.join([x for x in env.get("S2A_CPATCH_DIRS", "").split(os.pathsep) if x] + dirs)   # Windows 路径带盘符冒号：按系统分隔符


# 补丁打入结果（11-14 维护者：哪些打上了、哪些没打上和为什么，出包 / 升级的结果页都要列；不影响出包成败）。
#   读产物根里编译器自己的记录（pack/cpatch.py plan / prune）：cpatch.tsv = 最终打进去的；cpatch_plan.log 的「收 / 不收 / 移植不了」行与
#   cpatch_excluded.tsv（改写器缺口剔掉的）= 没打上的及原因。原因翻成玩家看得懂的话；本来就不该打的（版本不对、同画幅已收另一份、本款有我方帧率表）不算失败、不列
_WHY = (   # (原因里出现的字样, 给玩家的话)；None = 不算失败
    (("没写构建号",), "result.why.nobid"),  # 非玩家句（#1321：金手指文件没写构建号，出包核不了版本、不编进包；要告诉玩家，pack/cpatch.py scan_cheats）
    (("FPSLocker 配置不支持",), "result.why.unsupported"),  # 非玩家句（pack/cpatch.py：FPSLocker 配置里有 S2Arm 还不支持的写法，#934）
    (("mod 构建号对不上",), "result.why.version"),  # 非玩家句（玩家自己导入的 mod 是别的版本的：要告诉玩家，pack/cpatch.py scan mod_miss）
    (("版本不对", "同画幅", "我方帧率表"), None),  # 非玩家句
    (("与 ", "改同一处"), "result.why.conflict"),  # 非玩家句
    (("超出模块映像", "不在可写数据区", "代码段末页", "原值不符", "数据格式", "不配套", "位表", "不认"), "result.why.mismatch"),  # 非玩家句
    (("改写器", "我方改写点", "填充区", "不翻译", "跳转", "解不出", "落点"), "result.why.translate"),  # 非玩家句
    (("挂满", "64 份", "用尽"), "result.why.full"),  # 非玩家句
    (("移植不了",), "result.why.port"),  # 非玩家句
)


def _why(text):
    for keys, say in _WHY:
        if say is None and any(k in text for k in keys):
            return None
        if say == "result.why.conflict" and "改同一处" in text:  # 非玩家句
            return say
        if say not in (None, "result.why.conflict") and any(k in text for k in keys):
            return say
    return "result.why.mismatch"


def _cat_of(uid, cat=""):
    k = uid.split(":", 1)[0]
    return {"wsauto": "widescreen", "widescreen": "widescreen", "fps": "fps", "gfx": "gfx", "cheat": "cheat", "mod": "mod", "other": "other"}.get(k) or (cat if cat in CATS else "gfx")


def outcome(root):
    """产物根（出包工作目录 / 升级时的改写工作目录）→ {applied: [{id, cat, name}], failed: [{id, cat, name, why, detail}], cheats: 随包金手指条数}；
    金手指不逐条进 applied（一款几十条，结果页只写「金手指 N 条，默认关」）：条数按随包原文 cheat-src.*（大多数只改内存、不进补丁表）数；
    why 是文案键（launchers/shared/experience.v1.json result.why.*），detail 是编译器原话（诊断用）。没出过补丁表 = 两张空表"""
    root = Path(root)
    applied, fam = [], set()
    tsv = root / "cpatch.tsv"
    for line in (tsv.read_text(encoding="utf-8", errors="replace").splitlines()[1:] if tsv.is_file() else []):
        col = line.split("\t")
        if len(col) < 5:
            continue
        uid = col[0]
        key = uid.rsplit(":", 1)[0] if uid.startswith("wsauto:") else uid   # 自适应画幅一族的宽 / 窄两份算一份
        if key not in fam and not uid.startswith("cheat:"):
            fam.add(key); applied.append(dict(id=key, cat=_cat_of(uid, col[3]), name=col[4]))
        fam.add(key)
    names, failed = {}, {}
    log = root / "cpatch_plan.log"
    lines = log.read_text(encoding="utf-8", errors="replace").splitlines() if log.is_file() else []
    ex = root / "cpatch_excluded.tsv"
    lines += [f"不收\t{l}" for l in (ex.read_text(encoding="utf-8", errors="replace").splitlines() if ex.is_file() else []) if "\t" in l]  # 非玩家句
    for line in lines:
        col = line.split("\t")
        if col[0] == "收" and len(col) >= 4:  # 非玩家句
            names[col[1]] = col[3]
    for line in lines:
        col = line.split("\t")
        if col[0] == "不收" and len(col) >= 5:  # 非玩家句
            uid, name, text = col[1], col[3], col[4]
        elif col[0] == "不收" and len(col) == 3:   # 改写器缺口（prune / cpatch_excluded.tsv）：名字取它当初「收」的那一行  # 非玩家句
            uid, text = col[1], col[2]; name = names.get(uid, uid)
        elif col[0] == "移植不了" and len(col) >= 5:  # 非玩家句
            uid, name, text = col[1], col[3], "移植不了：" + col[4]  # 非玩家句
        else:
            continue
        say = _why(text)
        if say is not None:
            failed[uid] = dict(id=uid, cat=_cat_of(uid), name=name, why=say, detail=text[:200])
    got = {a["id"] for a in applied}
    has_ws = any(a["cat"] == "widescreen" for a in applied)
    out = [f for u, f in failed.items() if u not in got and (u.rsplit(":", 1)[0] if u.startswith("wsauto:") else u) not in got
           and not (has_ws and f["why"] == "result.why.port")]   # 别的满屏已打上：移植不了的那几份不算没打上
    import cheats as cheat_lib
    cheats = 0
    for f in sorted(root.glob("cheat-src.*")):   # Atmosphere 原文：同 pack/jobs/cheats.py parse 的切段口径（文件头标题行没有代码、不算；{主代码} 不算）
        cheats += sum(1 for _, master, _, _ in cheat_lib.parse(f.read_text(encoding="utf-8", errors="replace"))[1] if not master)
    return dict(applied=applied, failed=out, cheats=cheats)


def record(c, gid, target, root, error=""):
    """这一端（mac / ios）这次补丁打入的结果记进 game.json sgradeResult（出包 / 升级结果页、之后的游戏库都读它）；
    error = 整款没打成（改写器在这款上出错等），给玩家说「不匹配，补丁打入失败」"""
    import layout
    res = dict(outcome(root) if root else dict(applied=[], failed=[], cheats=0), at=int(time.time()))
    if error:
        res["error"] = error[:300]
    info = layout.game_info(c, gid)
    allr = dict(info.get("sgradeResult") or {}, **{target: res})
    layout.update_info(c, gid, sgradeResult=allr)
    return res


def remember(c, gid, res):
    """这次作业里各款的补丁打入结果（升级 / 装机作业收尾放进结果，前端结果页列）"""
    c.__dict__.setdefault("sgrade_results", {})[gid.upper()] = res
    return res


def results(c):
    return dict(getattr(c, "sgrade_results", {}) or {})


def boost(c, game, image, result=None):
    """出包结果里「这次自动配好了什么」（完成页的 S 级加强动效与清单，11-12 维护者：「补丁自动打入，玩家开不开是玩家的事，咱都给配置好」）：
    → {cheats: 这个版本能开的金手指条数, fps / widescreen / gfx: 编进包的社区补丁份数}；全是 0 = 没配到，不播。
    result（record 记的这次打入结果）给了：再带 applied / failed（逐条名字；没打上的带原因文案键），完成页列「没打上」（11-14）"""
    import cheats
    out = dict(cheats=sum(1 for it in cheats.listing(c, game)["items"] if it["ok"]), fps=0, widescreen=0, gfx=0)
    import layout
    tsv = next((p for p in (Path(image) / "cpatch.tsv", layout.ios_kit(c, game["id"]) / "cpatch.tsv") if p.is_file()), None)   # Mac 运行版本根 / iPhone 程序件（ship_ext 拷进去的）
    seen = set()
    for line in (tsv.read_text(encoding="utf-8", errors="replace").splitlines()[1:] if tsv else []):
        uid = line.split("\t", 1)[0]
        kind = uid.split(":", 1)[0]
        if kind == "wsauto":   # 自适应画幅一族的宽 / 窄两份算一份宽屏
            kind, uid = "widescreen", uid.rsplit(":", 1)[0]
        if kind in ("fps", "widescreen", "gfx") and uid not in seen:
            seen.add(uid); out[kind] += 1
    if result:
        out.update(applied=result.get("applied", []), failed=result.get("failed", []), **({"error": result["error"]} if result.get("error") else {}))
    return out


VERSION_RE = re.compile(r"(?<![\d.])v?(\d+\.\d+(?:\.\d+){0,2})(?!\d|\.\d)")   # 后面可跟 .pchtxt（按版本号起的文件名），不能跟 .数字
CATS = ("widescreen", "fps", "gfx", "cheat")


def _version_label(it):
    """条目上游路径里写的游戏版本号（1.3.0 / v1.0.4 这类；补丁库按版本分目录或按版本起文件名）；看不出 = ''"""
    src = it.get("source") or {}
    found = VERSION_RE.findall("/".join(x for x in (src.get("path", ""), src.get("member", ""), it.get("name", "")) if x))
    return found[-1] if found else ""


def match(c):
    """出包页「S 级优化（Beta）」（11-13 维护者）：这款在补丁库里命中了什么 → {build, exact: {类: 条数}, others: [{version, cats}], total}。
    build = 实际运行的主程序构建号前 16 位（解过包才知道；没解过 = ''，exact 为空，出包时再自动匹配，完成页 boost 列实际打进去的）；
    exact = 这个版本命中的各类条数（帧率 / 满屏 / 画面 / 金手指；按构建号精确对，同 pack/cpatch.py）；
    others = 只命中游戏、版本不同的：按上游路径里的版本号归并、各支持哪几类（只告知，不给勾选：版本不对补丁原字节核不上、一个字节都不写）。
    读本地补丁库、云端增量同出包（items_for）"""
    import community
    gid = (c.r.get("gameId") or "").upper()
    game = community.game_of(c, gid)
    import cheats
    build = cheats.main_build(c, game)
    version = display_version(c, game) if build else ""
    exact, others, foreign_ws = {k: 0 for k in CATS}, {}, False
    for it, _ in items_for(c, gid, build):
        if it.get("kind") == "pso":   # 管线种子不是玩家可选的补丁，不列
            continue
        cat = it.get("cat") if it.get("cat") in CATS else "gfx"
        bids = [b.upper() for b in it.get("bids") or []]
        if build and any(bid_hit(build, b) for b in bids):
            exact[cat] += 1
        else:
            foreign_ws |= cat == "widescreen"
            v = _version_label(it)   # 看不出版本号的不列（构建号对玩家没意义）
            if v:
                others.setdefault(v, set()).add(cat)
    # 满屏跨版本（11-13 维护者「画幅补丁扩大泛化性」，pack/cpatch.py scan 末尾 port_writes）：这份主程序没有同版本的满屏补丁时，出包会把同款别的版本的满屏补丁
    #   按原指令移植过来，移植成的打入。所以别的版本的满屏补丁不算「不会打入」：单列 port（出包时尝试移植的那几版），others 里去掉满屏这一类（帧率 / 画面 / 金手指才要版本对上）
    # 没解过包（build 空）不知道玩家是哪一版：所有满屏补丁都会被算成「别的版本」，卡片就会把同版本的说成「尝试移植」（v0.4.0 候选：游戏 1.4.0、补丁 1.4.0，卡片写
    #   「补丁库里是 1.4.0 版的，出包时尝试移植」）。解过包才判移植；没解过时满屏照常留在各版本清单里
    port = bool(build) and foreign_ws and not exact["widescreen"]
    key = lambda kv: [int(x) if x.isdigit() else 0 for x in re.split(r"[.]", kv[0])]
    port_versions = [v for v, cs in sorted(others.items(), key=key) if "widescreen" in cs] if port else []
    if port:
        others = {v: cs - {"widescreen"} for v, cs in others.items() if cs - {"widescreen"}}
    import mods   # 玩家导入的 mod 带的代码补丁（11-15 维护者「打包页增加 mod 导入，S 级优化又升级了」）：出包时一并编进去，单列一类 mod（不参与补丁库版本比对，出包时按构建号对得上的才打）
    exact["mod"] = sum(m["code"] for m in mods.listing(c, game))
    return dict(build=build, version=version, exact=exact, total=sum(exact.values()), port=port, portVersions=port_versions, ownWiden=own_widen(c, gid, build),
                others=[dict(version=v, cats=[k for k in CATS if k in cs]) for v, cs in sorted(others.items(), key=key)])


def own_widen(c, gid, build):
    """这一版在宽屏已验证名单（graphics/widen/tables/verified.tsv，程序号 + main 构建号 + apple）→ 没有社区满屏补丁时用我方通用满屏（维护者 11-15「两者合成一套」）。
    build = 主程序构建号（前 16 位即可，按前缀对）；没解过包 = False"""
    if not build:
        return False
    try:
        text = (Path(c.engine) / "graphics/widen/tables/verified.tsv").read_text(encoding="utf-8")
    except (OSError, AttributeError, TypeError):
        return False
    b = build.lower()[:16]
    return any(f[0].upper() == gid.upper() and f[1].lower().startswith(b) and f[3].lower() == "apple"
               for f in (l.split("\t") for l in text.splitlines() if l.strip() and not l.startswith("#")) if len(f) >= 4)


def display_version(c, game):   # 解包目录删了：退回游戏库记的版本（catalog version，同游戏库卡片）
    """这款解过包的显示版本号（共用解包目录 unpack.tsv 的 display_version，带更新的款是更新后的版本）；读不到 = ''。
    出包页「S 级优化」写明补丁对应哪个版本用（11-14 维护者：让玩家知道版本对上才打入）"""
    from core import Failure
    try:
        from build import shared_dir
        for line in (shared_dir(c, game) / "extract/unpack.tsv").read_text(encoding="utf-8").splitlines():
            k, _, v = line.partition("\t")
            if k == "display_version" and v.strip():
                return v.strip()
    except (OSError, ImportError, UnicodeDecodeError, Failure):
        pass
    # 旧版库（11-10 前出包）catalog 顶层没记 version / display：按包列表取实际跑的版本（有更新取最新更新），同游戏库卡片
    import community
    return str(game.get("version") or game.get("display") or community._version(game) or "").lstrip("vV")


def bid_hit(build16, theirs):
    """条目构建号与这款主程序构建号前 16 位对得上（补丁写全长或前 16 位，去尾 0 后至少 16 位，同 pack/cpatch.py bid_match 的口径）"""
    t = theirs.upper().rstrip("0")
    t = t if len(t) >= 16 else theirs.upper()[:16]
    return t[:16] == build16.upper()[:16]
