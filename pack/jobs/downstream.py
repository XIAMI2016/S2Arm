"""下游深度方案（登记表 pack/downstream/schemes.json）：某款游戏有下游项目做的专门移植时，玩家确认后出包的最后一步改用它的做包工具，
导入、解包、签名、装机、推资源仍走 S2Arm 原流程。

做法跟着下游走、不在 S2Arm 里另起一套：下游项目自己适配 S2Arm（只用 S2Arm 随包的 Python / spirv-cross / .NET 运行时；
认 S2Arm 的解包目录；做包时顺带出 S2Arm 格式的资源包；App 认 S2A_PACK_APPLY_ONLY）。S2Arm 这边只做三件事：
  1. 认程序号 → 读库时附上方案、能不能选与原因（启动器据此弹确认页）；玩家的选择记在这款文件夹 downstream.json。
  2. 出包：开工就在后台下载登记的「下游包件」（挂 s2arm.com 的一个 zip：下游源码 + 壳 + 预编翻译工具 + bundle.json），同时照常共用解包；
     两边都好了调包件里的做包工具，出安装包 + S2Arm 资源包，记下下游的标签与提交（两边版本可追溯）。
  3. 装机：独立 App（自己的包名，不进 S2Arm 多款容器）用玩家 Apple ID 签、装，资源包用 S2Arm 的推送（install.push_pack）推进去。
唯一不让选的情况是物理上做不出来：下游按某一版游戏程序逐字节改写，导入的更新不是那一版就做不出。原因与办法写给玩家看。
玩家选「仍用原版方案」照原版出（请求不带 scheme），这里一行不碰。
"""
from __future__ import annotations

import hashlib
import json
import re
import os
from pathlib import Path
import plistlib
import shlex
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import zipfile

from core import Failure, atomic, contained, read, make_dirs

REGISTRY = Path(__file__).resolve().parents[1] / "downstream" / "schemes.json"   # 源码树里作业代码就在 pack/jobs 下时的位置（单测 / 开发）


# 只有付费开发者团队签得出的权限（#897；同 devcert.py WANT 的「付费账号才有」）
PAID_ONLY_ENTITLEMENTS = ("com.apple.developer.kernel.extended-virtual-addressing",)


def install_entitlements(target, team):
    """装下游 App 要申请的权限：方案登记的那几项，免费个人团队去掉只有付费团队才有的（#897）"""
    return [k for k in target.get("entitlements", []) if not (team.get("free", True) and k in PAID_ONLY_ENTITLEMENTS)]

def registry(c=None):
    """登记表按请求的引擎目录取（同其余作业模块读仓库数据的口径 c.engine / …）：引擎快照里是 Engine/pack/downstream/schemes.json"""
    engine = getattr(c, "engine", None) if c is not None else None
    return Path(engine) / "pack" / "downstream" / "schemes.json" if engine else REGISTRY
HOST_NAMES = dict(mac="Mac", windows="Windows", linux="Linux")   # 登记表 hosts 认的电脑 → 界面上的叫法
REQUIRED = ("id", "name", "repo", "license", "titleIds", "needs", "bundle", "targets", "copy")
CHOICE = "downstream.json"   # 这款文件夹里记玩家的选择：{"scheme": 方案 id 或 ""（原版）, "at": 时刻}


class SchemeError(ValueError):
    pass


# ---------- 登记表 ----------

def load(path=None, c=None):
    """读登记表 → {方案 id: 方案}。读不了（文件缺 / 坏）= 当没有下游方案、打一行黄，导入与出包照常走（反防御：不为附加功能挡掉所有游戏）；
    缺字段、程序号格式不对、同一程序号登记两次抛 SchemeError（登记表是仓库文件，内容坏了是开发错误，单测拦）"""
    try:
        data = json.loads(Path(path or registry(c)).read_text(encoding="utf-8"))
    except (OSError, ValueError) as e:
        print(f"【黄】下游方案登记表读不了，按没有下游方案处理：{e}", file=sys.stderr)
        return {}
    if data.get("schema") != 1:
        raise SchemeError("下游方案登记表 schema 不是 1")  # 非玩家句
    out, seen = {}, {}
    for s in data.get("schemes", []):
        miss = [k for k in REQUIRED if k not in s]
        if miss:
            raise SchemeError(f"下游方案 {s.get('id', '?')} 缺字段：{'、'.join(miss)}")  # 非玩家句
        if any(not isinstance(v, dict) or not isinstance(v.get("updateVersion"), int)
               or not re.fullmatch(r"[0-9a-fA-F]{32}", str(v.get("mainBuildId", "0" * 32))) for v in (s["needs"].get("versions") or [])):
            raise SchemeError(f"下游方案 {s['id']} 的 needs.versions 每项要写整数 updateVersion，mainBuildId 写 32 位十六进制")  # 非玩家句
        if any(not isinstance(r, dict) or not re.fullmatch(r"[0-9a-fA-F]{32}", str(r.get("mainBuildId", "")))
               or not re.fullmatch(r"v\d+(\.\d+)*", str(r.get("before", ""))) for r in (s["bundle"].get("rebuild") or [])):
            raise SchemeError(f"下游方案 {s['id']} 的 bundle.rebuild 每项要写 32 位十六进制 mainBuildId 和形如 v2.3.8 的 before")  # 非玩家句
        if len(s["bundle"].get("commit", "")) != 40:
            raise SchemeError(f"下游方案 {s['id']} 的提交号要写全 40 位")  # 非玩家句
        for plat, t in (s["targets"] or {}).items():
            # 平台登记（ios / android）：做包工具、能在哪些电脑上出包、安卓的包名与 APK 都是给作业层直接用的，写坏了必须当下拦下
            if not isinstance(t, dict) or not isinstance(t.get("tool"), str) or not t["tool"].strip():
                raise SchemeError(f"下游方案 {s['id']} 的 targets.{plat} 要写 tool（做包工具的路径）")  # 非玩家句
            hs = t.get("hosts") or ["mac"]
            if not isinstance(hs, list) or any(h not in HOST_NAMES for h in hs):
                raise SchemeError(f"下游方案 {s['id']} 的 targets.{plat}.hosts 每项只能是 {' / '.join(HOST_NAMES)}")  # 非玩家句
            if "package" in t and (not isinstance(t["package"], str) or not t["package"].strip()):
                raise SchemeError(f"下游方案 {s['id']} 的 targets.{plat}.package 不能为空")  # 非玩家句
            apk = t.get("apk")
            if apk is not None:
                if not isinstance(apk, dict) or not re.fullmatch(r"[0-9a-fA-F]{64}", str(apk.get("sha256", ""))):
                    raise SchemeError(f"下游方案 {s['id']} 的 targets.{plat}.apk 要写 64 位十六进制 sha256")  # 非玩家句
                if not re.fullmatch(r"v\d+(\.\d+)*", str(apk.get("tag", ""))):
                    raise SchemeError(f"下游方案 {s['id']} 的 targets.{plat}.apk.tag 要写形如 v2.3.8 的版本")  # 非玩家句
                if not isinstance(apk.get("urls"), list) or not apk["urls"]:
                    raise SchemeError(f"下游方案 {s['id']} 的 targets.{plat}.apk.urls 不能为空")  # 非玩家句
                if not t.get("package"):
                    raise SchemeError(f"下游方案 {s['id']} 的 targets.{plat} 要装 APK 就要写 package（手机上的包名）")  # 非玩家句
        for t in s["titleIds"]:
            t = t.upper()
            if len(t) != 16 or any(ch not in "0123456789ABCDEF" for ch in t):
                raise SchemeError(f"下游方案 {s['id']} 的程序号格式不对：{t}")  # 非玩家句
            if t in seen:
                raise SchemeError(f"程序号 {t} 登记了两个下游方案：{seen[t]}、{s['id']}")  # 非玩家句
            seen[t] = s["id"]
        if s["id"] in out:
            raise SchemeError(f"下游方案 id 重复：{s['id']}")  # 非玩家句
        out[s["id"]] = s
    return out


def match(game, schemes=None, c=None):
    """这款游戏命中的下游方案；没有返回 None"""
    gid = (game.get("id") or "").upper()
    for s in (load(c=c) if schemes is None else schemes).values():
        if gid in (t.upper() for t in s["titleIds"]):
            return s
    return None


# ---------- 能不能选 ----------

def _selected(game):
    from space_rule import selected_packages
    return selected_packages(game)


def update_of(game):
    ups = [p for p in _selected(game) if p.get("type") == "update"]
    return max(ups, key=lambda p: p["version"]) if ups else None


HOST = "windows" if os.name == "nt" else "mac" if sys.platform == "darwin" else "linux"   # 原先 Linux 也算 mac：玩家选得了下游方案，到做包那步才失败


PLATFORMS = ("ios", "android")   # 登记表 targets 认的平台：ios = iPhone / iPad 的独立 App 与导入包，android = 安卓的独立 APK 与导入包


def target(scheme, plat="ios"):
    """这个平台的登记（做包工具、能在哪些电脑上出包、安卓的包名与 APK）；没登记 → 空 dict（那个平台照原版方案出）"""
    return (scheme.get("targets") or {}).get(plat) or {}


def hosts(scheme, plat="ios"):
    """这个平台能在哪些电脑上出包：登记表 targets.<plat>.hosts（mac / windows / linux）；没写 = 只有 mac（下游做包工具要在这台电脑上跑，
    Windows 上能不能跑由下游包件决定，下游声明了才放开，#1272）"""
    return target(scheme, plat).get("hosts") or ["mac"]


def versions(scheme):
    """下游支持的游戏版本：needs.versions = [{updateVersion, updateDisplay, mainBuildId（main 构建号，32 位十六进制）}…]；空 = 不限版本。
    12-02 D2R-Mobile v2.3.7 起一个包件同时支持 1.0.34.0 / 1.0.35.0（原先 needs 只能写一版）"""
    return (scheme.get("needs") or {}).get("versions") or []


def displays(scheme):
    """支持的版本按登记顺序连成一句（提示语、导出说明用），如「1.0.34.0 / 1.0.35.0」"""
    return " / ".join(v.get("updateDisplay") or f"v{v['updateVersion']}" for v in versions(scheme))


def eligibility(scheme, game, lang="zh", host=None, plat="ios"):
    """(能选, 原因)。① 这台电脑出不了这个平台的下游包（登记表 targets.<plat>.hosts 没有本机平台）；② 下游按某一版程序逐字节改写，别的版本做不出来：
    原因写清只支持哪一版、现在是哪一版、怎么办（lang = zh / en）。plat 缺省 ios（确认页与读库按 iPhone 的登记判）
    """
    if (host or HOST) not in hosts(scheme, plat):
        names = [HOST_NAMES[h] for h in hosts(scheme, plat)]
        if lang == "en":
            return False, f"{scheme['name']} can be built on {' / '.join(names)} only for now; use S2Arm there to choose it"
        return False, f"{scheme['name']} 目前只能在 {' / '.join(names)} 上出包：用 {' / '.join(names)} 版 S2Arm 才能选它"  # 非玩家句
    vs = versions(scheme)
    if not vs:
        return True, ""
    want = displays(scheme)
    up = update_of(game)
    if up and any(up["version"] == v["updateVersion"] for v in vs):
        return True, ""
    have = (up.get("display") or "v%d" % up["version"]) if up else ""
    if lang == "en":
        now = f"you imported {have}" if up else "you have not imported an update"
        return False, f"{scheme['name']} supports update {want} only, and {now}. Import update {want} to choose it"
    return False, f"{scheme['name']} 只支持 {want} 更新，{f'你导入的是 {have}' if up else '你还没导入更新'}。导入 {want} 更新后可选"  # 非玩家句


def here(scheme):
    """这个方案在这台电脑上能出哪些平台（登记了、hosts 里有本机）"""
    return [p for p in sorted(scheme["targets"]) if HOST in hosts(scheme, p)]


def _judged(scheme):
    """「能不能选」按哪个平台判：这台电脑能出的头一个；一个都出不了就拿登记的头一个，原因里会说要用哪种电脑"""
    return (here(scheme) or sorted(scheme["targets"]) or ["ios"])[0]


def describe(c, game, schemes=None):
    """读库时附在每款游戏上的 downstream 字段（没命中 → None）：方案、能不能选与原因、登记了哪些平台、终端、确认页文案、玩家上次的选择（None = 没选过，第一次导出弹确认页）。
    「能不能选」按本机能出的平台判（两个平台都登记时看 iPhone 那份：确认页上推荐按钮只有一个，版本要求两个平台共用）"""
    s = match(game, schemes, c)
    if not s:
        return None
    plat = _judged(s)
    ok, why = eligibility(s, game, plat=plat)
    choice = read(_choice_path(c, game["id"], create=False), None)
    return dict(id=s["id"], name=s["name"], repo=s["repo"], tag=s["bundle"]["tag"], commit=s["bundle"]["commit"], license=s["license"],
                targets=sorted(s["targets"]), here=here(s), eligible=ok, reason=dict(zh=why, en=eligibility(s, game, "en", plat=plat)[1]), copy=s["copy"],   # 界面按语言挑
                choice=choice.get("scheme") if isinstance(choice, dict) else None)


def _choice_path(c, gid, create=True):
    import layout
    return layout.path(c, gid, CHOICE, create=create)


def set_choice(c):
    """作业 downstreamChoice：记玩家对这款的选择（scheme = 方案 id；"" = 仍用原版）。只记，不出包"""
    gid = (c.r.get("gameId") or "").upper()
    want = c.r.get("scheme") or ""
    game = next((g for g in c.catalog()["games"] if g["id"].upper() == gid), None)
    if not game:
        raise Failure("游戏库里没有这款游戏。")
    if want:
        s = requested(c, game)
        ok, why = eligibility(s, game, plat=_judged(s))
        if not ok:
            raise Failure(why, code="downstream_ineligible")
    atomic(_choice_path(c, gid), dict(scheme=want, at=time.time()))
    return dict(gameId=gid, scheme=want)


def chosen(c, gid):
    """这款玩家记下的方案 id（这款文件夹 downstream.json；"" = 没选过或选了原版）。出包 / 装机按它分流，出包编排按它把 scheme 传进子作业"""
    rec = read(_choice_path(c, gid, create=False), None) if gid else None
    return (rec.get("scheme") or "") if isinstance(rec, dict) else ""


def requested(c, game, plat=None):
    """这一单走不走下游：请求带 scheme 键就按它（"" = 原版）；不带就按玩家在确认页记下的选择（这款文件夹 downstream.json）。
    这样各个前端（两版 Mac 启动器、出包编排的子作业、s2armctl）只管弹确认页记选择，出包 / 装机请求不用各自加字段。→ 方案或 None（原版）。
    plat = 这一单出哪个平台：选择是按款记的、一次管两个平台，而方案可能只有一个平台能在这台电脑上出（例如 Linux 只出得了安卓那份）——
    出不了的那个平台照原版出，并说明白，不拿去做到一半再失败"""
    if "scheme" in c.r:
        want = c.r.get("scheme") or ""
    else:
        want = chosen(c, game.get("id", ""))
    if not want:
        return None
    s = match(game, c=c)
    if not s and not load(c=c):   # 登记表读不了：当没有下游方案，按原版出包（load 已打黄）
        return None
    if not s or s["id"] != want:
        raise Failure("这款游戏没有这个下游方案。", code="job_failed")
    if plat and target(s, plat) and HOST not in hosts(s, plat):
        c.emit("message", f"{s['name']} 的{dict(ios='iPhone 版', android='安卓版')[plat]}在这台电脑上出不了，这次按原版方案处理")  # 非玩家句
        return None
    return s


# ---------- 下游包件（一边出包一边下载） ----------

def file_sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


# 自家镜像（维护者 12-12：国内直连 GitHub 常读超时）：登记了 SHA-256 的下载项先试 <镜像>/<SHA-256>，取不到再按登记的地址逐个试；
#   发版流程把登记表里每一项按 SHA-256 灌进镜像（以后新加的项不用逐个补地址）。按 SHA-256 核，镜像里放的不对照样不用
MIRROR = os.environ.get("S2A_DOWNSTREAM_MIRROR", "https://dl.s2arm.com/mirror/")


def fetch_order(urls, sha):
    """下载尝试顺序：镜像（有 SHA-256 才有）试一遍在最前，登记的地址各试两遍（核不上 / 断了重下一遍）"""
    m = MIRROR + sha if MIRROR and isinstance(sha, str) and re.fullmatch(r"[0-9a-f]{64}", sha) else None
    return ([m] if m else []) + [u for u in urls if u != m for _ in (1, 2)]


def bundle_dir(c, scheme):
    b = scheme["bundle"]
    return contained(c.private, c.private / "downstream" / scheme["id"] / b["sha256"][:16])


def fetch_bundle(c, scheme, progress=None):
    """下载并解开登记的下游包件 → 解开的目录（里面 bundle.json、shell.zip、src/）。已解开且核过就直接用。
    逐个地址试，下完核 SHA-256，核不上不用；bundle.json 的提交号必须是登记的那个（两边版本可追溯）"""
    b = scheme["bundle"]
    if not b.get("sha256") or not b.get("urls"):
        raise Failure(f"{scheme['name']} 的包件还没上线，现在只能用原版方案出包。", code="download_failed")
    root = bundle_dir(c, scheme)
    ok = root / ".ok"
    if ok.is_file() and ok.read_text().strip() == b["sha256"]:
        return root
    make_dirs(root)
    z = root.parent / (b["sha256"][:16] + ".zip")
    # 维护者 11-17（玩家判断不了的我们替他判）：核不上不装坏的那份，自动重下一遍；重下还不对才报。
    #   SHA 不对：每个地址最多下两遍；内容（提交号 / shell.zip / src/）和登记的不一致：删掉这份、整件再下一遍
    for attempt in (1, 2):
        last = ""
        if not (z.is_file() and file_sha256(z) == b["sha256"]):
            z.unlink(missing_ok=True)
            for url in fetch_order(b["urls"], b["sha256"]):
                part = z.with_suffix(".part")
                try:
                    with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "S2Arm"}), timeout=60) as r, open(part, "wb") as f:
                        total, done = int(r.headers.get("Content-Length") or 0), 0
                        for chunk in iter(lambda: r.read(1 << 20), b""):
                            f.write(chunk); done += len(chunk)
                            if progress and total:
                                progress(done, total)
                    if file_sha256(part) != b["sha256"]:
                        last = "校验不对"; part.unlink(missing_ok=True); continue  # 非玩家句
                    os.replace(part, z); break
                except OSError as e:   # urllib 的网络错误都是 OSError 子类
                    last = str(e); part.unlink(missing_ok=True)
            else:
                raise Failure(f"{scheme['name']} 的包件下载不下来：{last}。检查网络后再点一次。", code="download_failed")
        tmp = Path(tempfile.mkdtemp(prefix="x-", dir=root.parent))
        try:
            with zipfile.ZipFile(z) as zf:
                zf.extractall(tmp)
            info = read(tmp / "bundle.json", {})
            if info.get("commit") != b["commit"] or not (tmp / "shell.zip").is_file() or not (tmp / "src").is_dir():
                z.unlink(missing_ok=True)   # 不留这份：下次也不会再用它
                if attempt == 1:
                    continue
                raise Failure(f"{scheme['name']} 的包件内容和登记的不一致（提交 {str(info.get('commit'))[:12]}），重新下载后还是不对：没有用它。", code="download_failed")
            shutil.rmtree(root, ignore_errors=True)
            os.replace(tmp, root)
            ok.write_text(b["sha256"])
            return root
        except zipfile.BadZipFile:
            z.unlink(missing_ok=True)
            if attempt == 2:
                raise Failure(f"{scheme['name']} 的包件解不开，重新下载后还是不对：没有用它。", code="download_failed")
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    return root


class BundleFetch:
    """开工时起：后台下载包件，与解包并行；join() 取结果（失败原样抛）"""

    def __init__(self, c, scheme):
        self.c, self.scheme, self.result, self.error = c, scheme, None, None
        self.thread = threading.Thread(target=self._run, daemon=True)

    def _run(self):
        try:
            self.result = fetch_bundle(self.c, self.scheme)
        except BaseException as e:   # 交给 join 在主线程原样抛
            self.error = e

    def start(self):
        self.thread.start(); return self

    def join(self):
        self.thread.join()
        if self.error:
            raise self.error
        return self.result


# ---------- 出 iPhone 包 ----------

def main_build_id(extraction):
    """解包出的 exefs/main 的构建号：NSO 头 0x40 起 16 字节（同 rewrite_refresh / fn_match 的读法），32 位小写十六进制；没有 main 返回 None"""
    f = Path(extraction) / "exefs" / "main"
    if not f.is_file():
        return None
    with open(f, "rb") as h:
        h.seek(0x40)
        return h.read(16).hex()


def _check_exefs(scheme, extraction):
    """解包出的 main 构建号要等于登记的某一版（同下游做包工具认版本的口径：它按 main 构建号选平移表、不认的拒收）；一版都对不上才停"""
    vs = [v for v in versions(scheme) if v.get("mainBuildId")]
    if not vs or (main_build_id(extraction) or "") in {v["mainBuildId"].lower() for v in vs}:
        return
    disp = displays(scheme)
    raise Failure(f"解包出的游戏程序不是 {scheme['name']} 支持的版本{f'（{disp}）' if disp else ''}，做不出来。"  # 非玩家句
                  f"导入 {disp or '对应版本的'} 更新后再导出。", code="downstream_ineligible")  # 非玩家句


def _downstream_input(c, extraction, work):
    """给下游做包工具的游戏目录（#1570）：下游工具按逐文件的 exefs/ + romfs/（或 ExeFS/ + RomFS/）读游戏。0.5.7 起共用解包不落散文件，
    RomFS 是单个标准镜像 romfs.std（或 0.6.0 一款一份的 game.img），工具找不到 RomFS/data/build_manifest.psv、退出 1。
    有 romfs/ 真目录 → 原样交解包目录；只有镜像 → 在 work 下搭一个输入目录：解包目录里别的东西（exefs/、ctl/ 等）逐文件硬链接进去，
    romfs/ 从镜像逐文件展开（macOS / Windows 都没有区间克隆，只能真写一份；工具跑完由调用方删）。→ (交给工具的目录, 要删的展开目录或 None)"""
    ex = Path(extraction)
    if (ex / "romfs").is_dir():
        return ex, None
    std, img = ex / "romfs.std", ex / "game.img"
    if not std.is_file() and not img.is_file():
        return ex, None   # 没有 RomFS：照交，缺什么由工具自己报
    from onerom import _romfs_img
    m = _romfs_img(c)
    rom = m.RomfsImage(std) if std.is_file() else m.RomfsImage.in_img(str(img))
    view = Path(work) / "downstream-input"
    if view.exists() or view.is_symlink():
        import layout
        layout.remove_tree(view)
    make_dirs(view, exist_ok=False)
    def link(a, b):   # 硬链接（同卷不另占盘；Windows 普通用户建不了软链、硬链接可以），建不了退成复制
        try:
            os.link(a, b)
        except OSError:
            shutil.copy2(a, b)
    for p in ex.iterdir():
        if p.name in ("romfs", "romfs.std", "game.img"):
            continue
        if p.is_dir():
            shutil.copytree(p, view / p.name, copy_function=link)
        else:
            link(p, view / p.name)
    romfs = view / "romfs"
    files = rom.files()
    total, done = sum(size for _, size in files.values()), 0
    c.emit("message", "正在把游戏资源镜像展开成下游工具要的逐文件目录")  # 非玩家句
    for d in rom.dirs():
        make_dirs(contained(romfs, romfs / d) if d else romfs)
    for rel, (_, size) in files.items():
        c.check()
        dst = contained(romfs, romfs / rel)
        make_dirs(dst.parent)
        with rom.open(rel) as src, open(dst, "wb") as out:
            shutil.copyfileobj(src, out, 1 << 22)
        done += size
        c.progress(done, total)
    return view, romfs


def work_dir(out, scheme):
    """下游做包工具的工作目录（DM_ROOT）：跨出包复用、工具自己按「文件在不在」跳步。工具里放的东西（翻译器等）随包件版本变，
    换了包件还留着上一版放的那份就会用错（#1915：框架依赖版翻译器没有 .NET 时 rc 131、被报成「嵌入为空」）。
    所以目录归属某一份包件：.bundle 记它的 SHA-256，对不上（或没记、是旧版留下的）就整个清掉重建；同一份包件照旧复用"""
    work, sha = out / "work", scheme["bundle"]["sha256"]
    mark = work / ".bundle"
    if (work.exists() or work.is_symlink()) and not (mark.is_file() and mark.read_text().strip() == sha):
        import layout
        layout.remove_tree(work)
    make_dirs(work)
    mark.write_text(sha)
    return work


def out_dir(c, gid, scheme):
    import layout
    return layout.path(c, gid, "downstream", scheme["id"])


def build_ios(c, game, scheme):
    """走下游方案出 iPhone 包：后台下包件 ‖ 共用解包 → 核程序版本 → 包件里的做包工具（S2Arm 自带的 Python）→ 安装包 + S2Arm 资源包 → 记版本"""
    t = scheme["targets"].get("ios")
    if not t:
        raise Failure(f"{scheme['name']} 没登记 iPhone / iPad。", code="job_failed")
    # 不按导入更新的版本号预先拦（预检清单 #63）：解包后 _check_exefs 按程序字节核是不是那一版，真不对才停（界面上的 eligibility 只当提示）
    from build import ensure_extract
    import milestones as ms
    gid = game["id"].upper()
    out = out_dir(c, gid, scheme)
    logs = c.private / "logs" / c.task
    make_dirs(logs)
    fetch = BundleFetch(c, scheme).start()
    ms.plan(c, sum(p.get("size", 0) for p in {p["sha256"]: p for p in _selected(game)}.values()) / 1e9, "ipa_downstream")
    extraction = ensure_extract(c, game, _selected(game), c.env(), logs)   # 进「解包」里程碑；包件同时在后台下
    _check_exefs(scheme, extraction)
    bundle = fetch.join()
    ms.enter(c, "ipa")
    ipa = out / f"{scheme['id']}.ipa"
    pack = out / f"{scheme['id']}资源包"  # 非玩家句
    ipa.unlink(missing_ok=True)
    work = work_dir(out, scheme)
    env = dict(c.env(), DM_ROOT=str(work), D2RM_S2ARM_PACK=str(pack), PYTHONUTF8="1")
    game_dir, expanded = _downstream_input(c, extraction, work)
    try:
        c.run([sys.executable, bundle / "src" / t["tool"], bundle / "shell.zip", game_dir, ipa], logs / "downstream-ios.log", env)
    finally:
        if expanded is not None:
            shutil.rmtree(game_dir, ignore_errors=True)   # 展开的 RomFS 是一整份游戏资源：做完就删
    if not ipa.is_file() or not (pack / "manifest.json").is_file():
        raise Failure(f"{scheme['name']} 做包结束了，但没写出安装包或资源包，请查看日志。", code="package_failed")
    info = read(bundle / "bundle.json", {})
    record = dict(scheme=scheme["id"], name=scheme["name"], repo=scheme["repo"], tag=info.get("tag"), commit=info.get("commit"),
                  product=info.get("product"), mainBuildId=main_build_id(extraction), ipa=str(ipa), pack=str(pack), ipaSha256=file_sha256(ipa), at=time.time())
    atomic(out / "record.json", record)
    return dict(outputPath=str(out), ipa=str(ipa), ipaBytes=ipa.stat().st_size, downstream=record, graphicsMode="downstream")


# ---------- 装到 iPhone ----------

def last_record(c, gid, scheme, plat="ios"):
    """这个平台上次出的包（ios = record.json、android = record-android.json；两个平台的产物不同，记录分开存）"""
    import layout
    rec = read(layout.path(c, gid, "downstream", scheme["id"], _record_name(plat), create=False), None)
    if not isinstance(rec, dict):
        return None
    if plat == "ios":
        return rec if Path(rec.get("ipa") or "").is_file() and Path(rec.get("pack") or "").is_dir() else None
    return rec if Path(rec.get("androidDir") or "").is_dir() and Path(rec.get("apk") or "").is_file() else None


def _record_name(plat):
    return {"ios": "record.json", "android": "record-android.json"}.get(plat, f"record-{plat}.json")


def need_record(c, gid, scheme, plat="ios"):
    """装机 / 导出用的出包记录。没出过 → 说先导出；是产物不同的旧版包件出的（12-01 v2.3.4 → v2.3.6：iOS 壳和导入包新旧不通用）→ 不悄悄拿旧件，
    以 downstream_old_package 停下问玩家：仍装旧版（带 acceptOldPackage 重发，照装这套旧 ipa + 旧资源包，它们是同一次出的、手机上照常能玩）或去导出新版。
    安卓的 APK 与导入包是另一对产物（record-android.json），新旧口径相同：按产物代号判、命中 rebuild 就问。
    认得出的风险让玩家确认后继续（11-11 原则），不替他拒"""
    rec = last_record(c, gid, scheme, plat)
    if not rec:
        raise Failure(f"这款还没用 {scheme['name']} 出过安卓包：先导出安卓包。" if plat == "android"
                      else f"这款还没用 {scheme['name']} 出过 iPhone 包：先导出 iPhone 包。", code="job_failed")
    # 按产物代号判新旧（12-02 v2.3.7：包件提交号变了，但 1.0.34 的产物与 v2.3.6 逐字节相同、代号仍是 3.3.94012-r46）：
    #   出包记录里的 product 等于登记表 bundle.product 就是同一套产物，照装不问；记录或登记表没写代号时退回按提交号比
    same = (rec.get("product") == scheme["bundle"]["product"]) if rec.get("product") and scheme["bundle"].get("product") \
        else rec.get("commit") == scheme["bundle"]["commit"]
    if (not same or must_rebuild(rec, scheme)) and c.r.get("acceptOldPackage") is not True:
        raise Failure(f"这个 iPhone 包是 {scheme['name']} {rec.get('tag') or '?'} 出的，新版是 {scheme['bundle']['tag']}，旧包和新版不通用。", code="downstream_old_package")
    return rec


def _tag_key(tag):
    m = re.fullmatch(r"v(\d+(?:\.\d+)*)", str(tag or ""))
    return tuple(int(x) for x in m.group(1).split(".")) if m else None


def must_rebuild(rec, scheme):
    """产物代号相同、但这个游戏版本上旧包有已知问题要重出（12-03 D2R-Mobile v2.3.8：1.0.35.0 上 12 处地址没换算、玩几分钟会崩，修在宿主里，
    生成内容逐字节没变、代号仍 r46；升代号会让所有玩家无谓重做导入包）：登记 bundle.rebuild = [{mainBuildId, before}…]，
    出包记录的游戏构建号命中、且出它的包件版本早于 before → 要重出，走 downstream_old_package 确认页。
    边界：12-03 前的出包记录没存构建号，命中不了，照旧按「代号相同直接装」；记录里的版本号认不出（不是 vX.Y.Z）当作更早"""
    bid = str(rec.get("mainBuildId") or "").lower()
    if not bid:
        return False
    for r in scheme["bundle"].get("rebuild") or []:
        if r["mainBuildId"].lower() == bid:
            have = _tag_key(rec.get("tag"))
            if have is None or have < _tag_key(r["before"]):
                return True
    return False


def bundle_id(scheme, team):
    return f"io.s2arm.ds.{scheme['id']}.{team.lower()}"


def install_ios(c, game, scheme):
    """独立 App 装到 iPhone（Windows 见 install_ios_win，入参与返回同形）：改包名 → 按登记的权限申请描述文件、用玩家 Apple ID 签 → devicectl 覆盖装（存档在 App 里，不卸载）
    → 资源包用 S2Arm 的推送推进去，传完即装好（App 第一次打开时自己解开）"""
    if os.name == "nt":
        return install_ios_win(c, game, scheme)
    import install as inst
    from diag import devicectl
    t = scheme["targets"]["ios"]
    gid = game["id"].upper()
    rec = need_record(c, gid, scheme)
    c.begin("找签名账号与 iPhone", 1, 4)
    team = inst.pick_team(inst.xcode_teams(c.env()), c.r.get("teamId"))
    dev = inst.phone(c)
    udid = inst.udid_of(c, dev["id"])
    bid = bundle_id(scheme, team["id"])
    stage = Path(tempfile.mkdtemp(prefix="s2a-ds-install-", dir=c.private))
    log = c.private / "logs" / (c.task + "-install.log")
    try:
        r = subprocess.run(["/usr/bin/ditto", "-x", "-k", rec["ipa"], str(stage)], capture_output=True, text=True)
        app = next((p for p in (stage / "Payload").glob("*.app") if p.is_dir()), None)
        if r.returncode or not app:
            raise Failure("解不开 iPhone 包：" + (r.stderr.strip()[-200:] or rec["ipa"]), code="job_failed")  # 非玩家句
        info = app / "Info.plist"
        pl = inst.bundle_mod(c).set_bundle_id(plistlib.loads(info.read_bytes()), bid)   # 包名连同后台任务标识前缀一起换（出壳按旧包名写的 <包名>.onphonepack.*）
        if c.r.get("displayName"):   # 可选：主屏显示名（手测时与手机上同名的别的包区分开）；缺省用下游包自己的
            pl["CFBundleDisplayName"] = str(c.r["displayName"])[:30]
        info.write_bytes(plistlib.dumps(pl))
        ents = stage / "app.entitlements"
        # #897：免费个人团队签不了「扩展虚拟寻址」，带上它 Xcode 直接拒建描述文件（「Personal development teams … do not support the Extended Virtual Addressing
        #   capability」）。同 pack/dev_sign.py NEED / devcert.py WANT 的口径：免费团队只申请提高内存上限，付费团队才带扩展寻址（下游壳缺它只是地址窗口小一点，上游同样摘掉）
        ents.write_bytes(plistlib.dumps({k: True for k in install_entitlements(t, team)}))
        c.begin("用你的 Apple ID 签名", 2, 4)
        try:
            c.run(["bash", c.engine / "pack/ensure_profile.sh", bid, team["id"], ents] + ([udid] if udid else []), log)
            c.run([sys.executable, c.engine / "pack/dev_sign.py", app, bid, team["id"], ents], log)
        except Failure as e:
            if e.code != "tool_exit":
                raise
            from errors import tool_reason
            raise Failure("签名没成：" + tool_reason(log), code=inst.classify(log.read_text(errors="replace")[-8000:] if log.is_file() else "")) from e  # 非玩家句
        c.begin("装到 iPhone", 3, 4)
        rc, _, err = devicectl(c, "device", "install", "app", "--device", dev["id"], str(app), timeout=1800)
        if rc:
            raise Failure("装不上 iPhone：" + (err.strip()[-2000:] or f"devicectl 退出 {rc}"), code=inst.classify(err, default="device_install_failed"))  # 非玩家句
    finally:
        shutil.rmtree(stage, ignore_errors=True)
    c.begin("把游戏资源推进 iPhone（只推变了的文件；第一次要几分钟）", 4, 4)
    files, size = inst.push_pack(c, dev["id"], bid, Path(rec["pack"]), udid=udid)   # 单款 App：文档根 Documents；传完即装好，App 第一次打开时自己解开（不由电脑拉起）
    record = dict(rec, installed=dict(at=time.time(), device=dev["name"], bundleId=bid, team=team["name"], free=team["free"]))
    atomic(out_dir(c, gid, scheme) / "record.json", record)
    # openToFinish：两端完成页写「已传到 iPhone，打开会自动完成安装」，并照常提示第一次打开前信任开发者（免费账号）
    return dict(bundleId=bid, device=dev["name"], team=team["name"], free=team["free"], packFiles=files, packBytes=size, downstream=record, openToFinish=True)


# ---------- 出安卓包 ----------

DATA_SUFFIXES = (".data", ".data.holes", ".build.config")   # 手机上 GameDir/data 要的：18 个 .data + .build.config（有 .data.holes 一起带）
ANDROID_REMOTE = "/sdcard/Download/S2X/D2R Mobile"   # 下游安卓 App 读资源的固定位置（docs/ANDROID.zh-CN.md 第二步）  # 非玩家句


def apk_cache(c, scheme):
    """安卓 APK 的下载缓存（文件名带登记的 sha256 前 16 位）：已有且核得上直接用；否则逐个地址下、每个地址最多两遍，核不上不用"""
    a = target(scheme, "android").get("apk") or {}
    if not a.get("sha256") or not a.get("urls"):
        raise Failure(f"{scheme['name']} 的安卓 App 还没登记，现在只能用原版方案出安卓包。", code="download_failed")
    root = contained(c.private, c.private / "downstream" / scheme["id"] / "apk")
    p = root / f"{scheme['id']}-{a['sha256'][:16]}.apk"
    if p.is_file() and file_sha256(p) == a["sha256"]:
        return p
    make_dirs(root)
    last = ""
    for url in [u for u in a["urls"] for _ in (1, 2)]:
        part = p.with_suffix(".part")
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "S2Arm"}), timeout=120) as r, open(part, "wb") as f:
                for chunk in iter(lambda: r.read(1 << 20), b""):
                    f.write(chunk)
        except OSError as e:   # urllib 的网络错误都是 OSError 子类
            last = str(e); part.unlink(missing_ok=True)
            print(f"安卓 App 下载失败：{url}：{last}", file=sys.stderr)  # 非玩家句
            continue
        if file_sha256(part) == a["sha256"]:
            os.replace(part, p)
            print(f"安卓 App 已下载：{url}", file=sys.stderr)  # 非玩家句
            return p
        last = "校验不对"; part.unlink(missing_ok=True)  # 非玩家句
        print(f"安卓 App 下载校验不对：{url}", file=sys.stderr)  # 非玩家句
    raise Failure(f"{scheme['name']} 的安卓 App 下载不下来：{last}。检查网络后再点一次。", code="download_failed")


def build_android(c, game, scheme, keep_input=False):
    """走下游方案出安卓导入包（与 build_ios 同框架）：后台下包件 ‖ 共用解包 → 核程序版本 → 包件里的安卓做包工具
    （S2Arm 自带的 Python；--shell 用壳 zip 里预编的翻译工具与贴图库，作业机不装 .NET / clang）→ <out>/android/
    → 另下登记的 APK 并核 sha256 → 记这份成对产物（record-android.json）。
    keep_input：接着要装到手机时留住在 work 下展开的 RomFS（data 从这里推），装机完由 release_android_input 删"""
    t = target(scheme, "android")
    if not t:
        raise Failure(f"{scheme['name']} 没登记安卓。", code="job_failed")
    from build import ensure_extract
    import milestones as ms
    gid = game["id"].upper()
    out = out_dir(c, gid, scheme)
    logs = c.private / "logs" / c.task
    make_dirs(logs)
    fetch = BundleFetch(c, scheme).start()
    kind = "android_downstream_push" if keep_input else "android_downstream"   # 要装机的那一单多一步「推到手机」
    ms.plan(c, sum(p.get("size", 0) for p in {p["sha256"]: p for p in _selected(game)}.values()) / 1e9, kind)
    extraction = ensure_extract(c, game, _selected(game), c.env(), logs)   # 进「解包」里程碑；包件同时在后台下
    _check_exefs(scheme, extraction)
    bundle = fetch.join()
    ms.enter(c, "android")
    work = work_dir(out, scheme)
    env = dict(c.env(), DM_ROOT=str(work), PYTHONUTF8="1")
    game_dir, expanded = _downstream_input(c, extraction, work)
    data = Path(game_dir) / "romfs" / "data"   # 手机上要的那份游戏资源（18 个 .data + .build.config）
    android = out / "android"
    if android.exists() or android.is_symlink():
        import layout
        layout.remove_tree(android)   # 上一版导入包不清掉会混进新包、一起推到手机
    try:
        c.run([sys.executable, bundle / "src" / t["tool"], "--shell", bundle / "shell.zip", game_dir, out],
              logs / "downstream-android.log", env)
    finally:
        if expanded is not None and not keep_input:
            shutil.rmtree(game_dir, ignore_errors=True)   # 展开的 RomFS 是一整份游戏资源：不装机就做完删
    if not (android / "pack_info.txt").is_file():
        raise Failure(f"{scheme['name']} 做包结束了，但没写出导入包，请查看日志。", code="package_failed")  # 非玩家句
    apk = apk_cache(c, scheme)
    info = read(bundle / "bundle.json", {})
    record = dict(scheme=scheme["id"], name=scheme["name"], repo=scheme["repo"], tag=info.get("tag"), commit=info.get("commit"),
                  product=info.get("product"), mainBuildId=main_build_id(extraction), gameId=gid, package=t["package"],
                  androidDir=str(android), dataDir=str(data), apk=str(apk), apkSha256=t["apk"]["sha256"],
                  inputDir=str(game_dir) if expanded is not None else None, at=time.time())
    atomic(out / "record-android.json", record)
    size = sum(f.stat().st_size for f in android.rglob("*") if f.is_file())
    return dict(outputPath=str(out), androidDir=str(android), apk=str(apk), androidBytes=size, downstream=record, graphicsMode="downstream")


def release_android_input(record):
    """删掉出包时在 work 下展开的 RomFS（装机用完就该走；5.6 GB）"""
    d = (record or {}).get("inputDir")
    if d and Path(d).is_dir():
        import layout
        layout.remove_tree(Path(d))


def stale_family(pushed, on_phone):
    """手机 data 目录里要删的旧文件：本次推了 X.data、手机上却有本次不推的 X.data.holes（旧的剔零区段表会被套到新文件上）。
    只认纯文件名（含 / 的不认，不递归），别的扩展名、存档、本次没推的 .data 一概不动。按文件名排序返回"""
    push = set(pushed)
    return sorted(n for n in set(on_phone) if "/" not in n and n not in push
                  and n.endswith(".data.holes") and n[:-len(".holes")] in push)


def install_android(c, serial, record):
    """装到安卓手机：① adb install -r 登记的那份 APK ② 把游戏资源推到 Download/S2X/D2R Mobile/data/（先删手机上这次没有的同类旧文件；同名同大小跳过）
    ③ 先删手机上的旧导入包再推 <out>/android/ ④ 替玩家打开「所有文件访问」（失败只打黄，App 自己会引导授权）⑤ 拉起 App。
    APK 报 INSTALL_FAILED_UPDATE_INCOMPATIBLE（手机上装着同包名、别人签的版本）：记具名失败停下，绝不自动卸载——存档在 App 里，卸载就没了"""
    import android_export as ax
    pkg, apk = record["package"], Path(record["apk"])
    android, data = Path(record["androidDir"]), Path(record.get("dataDir") or "")
    adb = ax.fetch_adb(c)
    def fail(text, code="android_install_failed", reason=None):
        raise Failure("安卓 App 已出好，装到手机没成功。", code=code, internal=str(text)[:200] + str(text)[200:][-600:],
                      facts=dict(reason=reason or ax.install_reason(str(text)), serial=serial, package=pkg))
    def sh(*argv, timeout=60):   # adb shell 把后面的参数用空格拼成一条命令交给手机上的 sh 再拆：整条先按 shell 规则引好，
        #   「D2R Mobile」这类带空格的路径才是一个参数（12-09 vivo：不引时 ls / stat 落空、旧 .holes 清不掉、rm -rf 落到 S2X/D2R 上）
        return ax._adb(adb, serial, "shell", shlex.join(argv), timeout=timeout)
    c.begin("装安卓 App", 1, 4)
    rc, text = ax.adb_watch(adb, serial, "install", "-r", str(apk), limit=ax.install_limit(apk))
    if rc:
        if "INSTALL_FAILED_UPDATE_INCOMPATIBLE" in text or "signatures do not match" in text:
            raise Failure(f"手机上装着同一个包名、别的签名的 {record.get('name') or 'App'}，装不上。"
                          f"先打开它在 App 里备份存档，再从手机设置里卸载那个版本，然后点「重新推到手机」。",
                          code="android_signature_conflict", internal=text[-600:],
                          facts=dict(reason="signature_conflict", serial=serial, package=pkg))
        fail(text)
    c.begin("推游戏资源（只推手机上还没有的；第一次要几分钟）", 2, 4)
    files = sorted(p for p in data.iterdir() if p.is_file() and p.name.endswith(DATA_SUFFIXES)) if data.is_dir() else []
    if not files:
        raise Failure("解包目录里没有游戏资源（RomFS/data），装不了：重新导出安卓包。", code="package_failed")  # 非玩家句
    sh("mkdir", "-p", f"{ANDROID_REMOTE}/data", timeout=60)
    # 先删手机上与本次清单同族、但本次不推的旧文件（12-09 vivo：10-18 旧导入留下 .data.holes 剔零区段表，这次推完整 .data 不带它，
    #   App 拿旧区段表套新文件，起局校验「剔零档案长度与区段表不符」直接中止）。删在玩家共享目录里，所以收得很窄：
    #   只在本次推送的这一个 data 目录、不递归（stale_family 只认纯文件名）；同族 = 本次推了 X.data、手机上多出来的 X.data.holes；
    #   本次没推的 .data、.build.config、存档、未知扩展名、子目录一律不动。每次删除写一行日志列出文件名
    rc, text = sh("ls", "-1", f"{ANDROID_REMOTE}/data", timeout=60)
    stale = stale_family([f.name for f in files], text.split() if rc == 0 else [])
    if stale:
        print(f"【黄】清掉手机 {ANDROID_REMOTE}/data 里与本次资源同族的旧文件 {len(stale)} 个：{'、'.join(stale)}", file=sys.stderr)  # 非玩家句
    for name in stale:
        rc2, t2 = sh("rm", "-f", f"{ANDROID_REMOTE}/data/{name}", timeout=60)
        if rc2:
            fail(t2)
    for f in files:
        size = f.stat().st_size
        rc, text = sh("stat", "-c", "%s", f"{ANDROID_REMOTE}/data/{f.name}", timeout=60)
        if rc == 0 and text.strip().isdigit() and int(text.strip()) == size:   # 手机上这份大小一样：跳过
            continue
        rc, text = ax.adb_watch(adb, serial, "push", str(f), f"{ANDROID_REMOTE}/data/{f.name}", grows=f"{ANDROID_REMOTE}/data/{f.name}")
        if rc:
            fail(text)
    c.begin("推导入包（先删掉手机上的旧导入包）", 3, 4)
    rc, text = sh("rm", "-rf", f"{ANDROID_REMOTE}/android", timeout=120)
    if rc:
        fail(text)
    rc, text = ax.adb_watch(adb, serial, "push", str(android), f"{ANDROID_REMOTE}/", grows=f"{ANDROID_REMOTE}/android")
    if rc:
        fail(text)
    c.begin("拉起 App", 4, 4)
    rc, text = sh("appops", "set", "--uid", pkg, "MANAGE_EXTERNAL_STORAGE", "allow", timeout=60)
    if rc:   # 替玩家打开「所有文件访问」：这一步失败不停，App 第一次打开时自己会整屏提示、跳系统设置
        print(f"【黄】没替玩家打开「所有文件访问」（App 自己会引导授权）：{text.strip()[:200]}", file=sys.stderr)  # 非玩家句
    rc, text = sh("monkey", "-p", pkg, "-c", "android.intent.category.LAUNCHER", "1", timeout=60)
    if rc:
        fail(text)
    out = out_dir(c, record["gameId"], {"id": record["scheme"]})
    saved = dict(record, installed=dict(at=time.time(), serial=serial, package=pkg))
    atomic(out / _record_name("android"), saved)
    return dict(installedSerial=serial, package=pkg, downstream=saved)


# ---------- 导出自签包（#2329）----------
# 下游独立 App 的资源不在包里：S2Arm 装机时推进 App 的「文稿」。自己签名装（AltStore / SideStore）时由玩家经「文件」App 把资源文件夹放进去，
#   App 找资源的第 ② 条认「文稿」下 4 层以内直接放着档案文件的目录（D2R-Mobile dm/ios/Sources/main.m romfs_locate；App 开了文件共享 UIFileSharingEnabled）。
EXPORT_TEXT = {
    "zh": dict(
        title="{app} — 自己签名安装（{scheme} 方案的独立 App）",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        h_how="【怎么装】",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        s1="1. 用 AltStore / SideStore 打开 {ipa} 安装（它们用你自己的 Apple ID 签名）。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        s2="2. 装好后先打开一次「{app}」。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        s3="3. 把这个文件夹里的「{data}」文件夹整个拷进 iPhone「文件」App →「我的 iPhone」→「{app}」（隔空投送、或电脑上访达 / iTunes 的文件共享都行）。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        s4="4. 回到「{app}」，它找到资源后就进游戏。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        h_need="【要求】",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        need="iOS 26 及以上；游戏只支持 {upd} 更新；免费 Apple ID 同时最多 3 个自己签的 App；资源约 {size}，手机要留出这么多空间。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        alt="不想自己签名：手机用数据线连上电脑，在 S2Arm 的「导出…」里勾上这台设备，签名、安装、拷资源一步完成。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
    ),
    "en": dict(
        title="{app} — self-sign install (standalone app of the {scheme} route)",
        h_how="HOW TO INSTALL",
        s1="1. Open {ipa} with AltStore / SideStore to install it (they sign it with your own Apple ID).",
        s2="2. Open “{app}” once after installing.",
        s3="3. Copy the whole “{data}” folder from this folder into the iPhone Files app → On My iPhone → “{app}” (AirDrop, or file sharing in Finder / iTunes).",
        s4="4. Go back to “{app}”; it starts the game once it finds the data.",
        h_need="REQUIREMENTS",
        need="iOS 26 or later; the game supports update {upd} only; a free Apple ID can have at most 3 self-signed apps at a time; the data is about {size}, so leave that much free space on the phone.",
        alt="Don’t want to sign it yourself: connect the phone with a cable, open Export… in S2Arm and tick this device; signing, installing and copying the data happen in one go.",
    ),
    "ja": dict(
        title="{app} — 自分で署名してインストール（{scheme} の独立アプリ）",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        h_how="【インストール方法】",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        s1="1. AltStore / SideStore で {ipa} を開いてインストールします（ご自身の Apple ID で署名されます）。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        s2="2. インストール後、「{app}」を一度開きます。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        s3="3. このフォルダの「{data}」フォルダを丸ごと、iPhone の「ファイル」App →「このiPhone内」→「{app}」にコピーします（AirDrop、または Mac の Finder / iTunes のファイル共有）。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        s4="4. 「{app}」に戻ると、データを見つけてゲームが始まります。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        h_need="【必要なもの】",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        need="iOS 26 以降。ゲームは {upd} アップデートのみ対応。無料の Apple ID では自分で署名したアプリは同時に 3 つまで。データは約 {size} あるので、その分の空き容量を確保してください。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
        alt="自分で署名しない場合：iPhone をケーブルでつなぎ、S2Arm の「書き出す…」でこのデバイスにチェックを入れると、署名・インストール・データのコピーが一度に済みます。",  # 非玩家句（README / 下一步按界面语言直接写，各语种同一处）
    ),
    "es": dict(
        title="{app}: instalación con firma propia (app independiente de {scheme})",
        h_how="CÓMO INSTALAR",
        s1="1. Abre {ipa} con AltStore / SideStore para instalarla (la firman con tu propio Apple ID).",
        s2="2. Abre «{app}» una vez después de instalarla.",
        s3="3. Copia la carpeta «{data}» completa de esta carpeta a la app Archivos del iPhone → En mi iPhone → «{app}» (con AirDrop o con el uso compartido de archivos de Finder / iTunes).",
        s4="4. Vuelve a «{app}»; empieza el juego cuando encuentra los datos.",
        h_need="REQUISITOS",
        need="iOS 26 o posterior; el juego solo admite la actualización {upd}; un Apple ID gratuito permite como máximo 3 apps firmadas por ti a la vez; los datos ocupan unos {size}, deja ese espacio libre en el teléfono.",
        alt="Si no quieres firmarla tú: conecta el teléfono con un cable, abre Exportar… en S2Arm y marca este dispositivo; la firma, la instalación y la copia de datos se hacen de una vez.",
    ),
    "fr": dict(
        title="{app} — installation signée par vous (app distincte de {scheme})",
        h_how="INSTALLATION",
        s1="1. Ouvrez {ipa} avec AltStore / SideStore pour l’installer (ils la signent avec votre propre identifiant Apple).",
        s2="2. Ouvrez « {app} » une fois après l’installation.",
        s3="3. Copiez tout le dossier « {data} » de ce dossier dans l’app Fichiers de l’iPhone → Sur mon iPhone → « {app} » (AirDrop, ou partage de fichiers dans le Finder / iTunes).",
        s4="4. Revenez dans « {app} » : le jeu démarre dès qu’il trouve les données.",
        h_need="CONFIGURATION REQUISE",
        need="iOS 26 ou ultérieur ; le jeu ne prend en charge que la mise à jour {upd} ; un identifiant Apple gratuit permet au plus 3 apps signées par vous à la fois ; les données font environ {size}, gardez cet espace libre sur le téléphone.",
        alt="Pour ne pas signer vous-même : branchez le téléphone avec un câble, ouvrez Exporter… dans S2Arm et cochez cet appareil ; signature, installation et copie des données se font en une fois.",
    ),
}


def _gb(n):
    return f"{n / 1e9:.1f} GB"


def export_steps(lang, **kw):
    """成功页「下一步」与 README 的步骤（按界面语言，同 app_folder.lang_of 五选一）→ [句子]"""
    import app_folder
    t = EXPORT_TEXT[lang if lang in EXPORT_TEXT else app_folder.lang_of(lang)]
    return [t[k].format(**kw) for k in ("s1", "s2", "s3", "s4")]


def export_readme(lang, **kw):
    import app_folder
    lang = lang if lang in EXPORT_TEXT else app_folder.lang_of(lang)
    t = EXPORT_TEXT[lang]
    body = [t["title"], "", t["h_how"], *export_steps(lang, **kw), "", t["h_need"], t["need"], "", t["alt"]]
    if lang != "en":   # 非英文的末尾附英文一份，方便玩家转给别人（同 app_folder.readme_text）
        e = EXPORT_TEXT["en"]
        body += ["", "----", e["title"], "", e["h_how"], *export_steps("en", **kw), "", e["h_need"], e["need"]]
    return "\n".join(line.format(**kw) for line in body) + "\n"


def _link_tree(src, dst):
    """src 目录下的文件按相对路径硬链接到 dst（同盘不另占空间）；建不了硬链接（跨盘 / 文件系统不支持）的复制。→ (文件数, 字节数, 有没有复制)"""
    n = size = 0; copied = False
    for f in sorted(Path(src).rglob("*")):
        if not f.is_file():
            continue
        to = Path(dst) / f.relative_to(src)
        make_dirs(to.parent)
        to.unlink(missing_ok=True)
        try:
            os.link(f, to)
        except OSError:
            shutil.copy2(f, to); copied = True
        n += 1; size += f.stat().st_size
    return n, size, copied


def _entitle_adhoc(c, app, ents, log):
    """把要申请的权限 ad-hoc 签进主程序（自签工具按已有签名里的权限去申请）：Mac 用系统 codesign，Windows 用随包 rcodesign（adhoc_entitle）"""
    if os.name == "nt":
        return adhoc_entitle(c, app, ents, log)
    ent = Path(app).parent / "downstream.entitlements"
    ent.write_bytes(plistlib.dumps({k: True for k in ents}))
    c.run(["/usr/bin/codesign", "-f", "-s", "-", "--entitlements", str(ent), str(app)], log)


def export_ios(c, game, scheme):
    """「导出」按下游独立 App 出（不连手机，#2329）：产物进这款的游戏文件夹（同 install.export_app）——
    ① 下游 ipa 里的 App ad-hoc 签进要申请的权限（按免费团队：自签工具多用免费 Apple ID），包名不改（自签工具按自己的账号改）
    ② 资源包里的档案（<资源包>/data）硬链接成旁边的「<主屏名> Resources/data」，玩家经「文件」App 把这个文件夹放进 App ③ 按界面语言的说明。→ 结果页要的字段（同 export_app）"""
    import app_folder
    import install as inst
    gid = game["id"].upper()
    rec = need_record(c, gid, scheme)
    data = Path(rec["pack"]) / "data"
    if not data.is_dir() or not any(data.iterdir()):
        print(f"export_ios: {data} 不在或是空的", file=sys.stderr)
        raise Failure(f"{scheme['name']} 的资源包不完整：重新导出 iPhone 包。", code="package_failed")
    folder, _, _ = inst.app_meta(c, gid)
    folder = Path(folder); make_dirs(folder)
    log = c.private / "logs" / (c.task + "-export.log")
    make_dirs(log.parent)
    c.begin("写进 App 要申请的权限", 1, 3)
    stage = Path(tempfile.mkdtemp(prefix="s2a-ds-export-", dir=c.private))
    try:
        with zipfile.ZipFile(rec["ipa"]) as z:
            z.extractall(stage)
        app = next((p for p in (stage / "Payload").glob("*.app") if p.is_dir()), None)
        if not app:
            raise Failure("解不开 iPhone 包：" + rec["ipa"], code="job_failed")  # 非玩家句
        pl = plistlib.loads((app / "Info.plist").read_bytes())
        name = str(pl.get("CFBundleDisplayName") or pl.get("CFBundleName") or scheme["name"])   # 主屏名 = 「文件」App 里这个 App 的文件夹名
        _entitle_adhoc(c, app, install_entitlements(scheme["targets"]["ios"], {"free": True}), log)
        ipa = folder / f"{scheme['name']}.ipa"
        tmp = folder / f".{ipa.name}.{os.getpid()}.partial"
        _zip_payload(stage, tmp)
        os.replace(tmp, ipa)
    finally:
        shutil.rmtree(stage, ignore_errors=True)
    c.begin("放好游戏资源（同盘不另占空间）", 2, 3)
    # 摆成下游 App 的标准摆法「<主屏名> Resources/data/<档案>」（D2R-Mobile：Documents/D2R Mobile Resources/data/…，同名优先找、data 原样用，不用 App 再挪）
    res = folder / f"{name} Resources"
    shutil.rmtree(res, ignore_errors=True)
    files, size, copied = _link_tree(data, res / "data")
    c.begin("写说明", 3, 3)
    lang = app_folder.lang_of(c.r.get("uiLanguage"))
    upd = displays(scheme)
    kw = dict(app=name, ipa=ipa.name, data=res.name, scheme=scheme["name"], size=_gb(size), upd=upd)
    readme = folder / app_folder.README["zh" if lang == "zh" else "en"]
    readme.write_text(export_readme(lang, **kw), encoding="utf-8-sig" if os.name == "nt" else "utf-8")
    for other in app_folder.README.values():
        if other != readme.name:
            (folder / other).unlink(missing_ok=True)
    return dict(appName=name, gameFolder=str(folder), ipaPath=str(ipa), ipaBytes=ipa.stat().st_size, readmePath=str(readme),
                resourcePath=str(res), resourceBytes=size, resourceFiles=files, resourceLinked=not copied, signMode="external",
                nextSteps=export_steps(lang, **kw), exported=True, layout="standalone", games=[gid], downstream=rec,
                signedWith=dict(mode="none", name="", team=None))


def adhoc_entitle(c, app, ents, log):
    """Windows：plumesign 没有指定权限的参数，按主程序已有签名里的权限去申请（S2Arm 壳同此：出壳时 ad-hoc 签进 pack/app.entitlements）。
    下游壳不带签名：先用随包 rcodesign（pack/jobs/devcert.py rcodesign_path）把这几项 ad-hoc 签进去，再交 plumesign 用 Apple ID 签"""
    import devcert
    ent = Path(app).parent / "downstream.entitlements"
    ent.write_bytes(plistlib.dumps({k: True for k in ents}))
    eargs, ecwd = devcert.rcodesign_ents(ent)   # Windows 盘符：-e 按第一个冒号拆（D-J7CH），只传文件名
    c.run([devcert.rcodesign_path(c), "sign", *eargs, str(Path(app).resolve())], log, cwd=ecwd)


def _zip_payload(stage, out):
    """stage/Payload → out（.ipa）：plumesign 只对 .ipa 输入给 -o 签好的包（install_win 从它读实际包名）"""
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for f in sorted((stage / "Payload").rglob("*")):
            z.write(f, f.relative_to(stage).as_posix())


def install_ios_win(c, game, scheme):
    """Windows 版独立 App 装机（同 install_ios 的入参与返回）：Impactor 当前账号定包名 → rcodesign ad-hoc 签进权限 → plumesign 用 Apple ID 签名装机
    （pack/orch/install_win.py，同容器装机）→ 资源包用 S2Arm 的推送（install_win.push_pack，s2a-devpush）推进去，传完即装好（App 第一次打开时自己解开）。
    Windows 读不出账号是不是付费团队：权限按免费团队申请（只要提高内存上限，同 S2Arm 容器在 Windows 上的口径）"""
    import argparse
    import install as inst
    t = scheme["targets"]["ios"]
    gid = game["id"].upper()
    rec = need_record(c, gid, scheme)
    c.begin("找签名账号与 iPhone", 1, 4)
    W = inst.win_install_mod(c)
    b = W.impactor.bundled(c.r.get("resources")) or {}
    exe = W.plumesign_path(b.get("plumesign"))
    if W.impactor.select_only_account(exe):   # 只存了一个 Apple ID 却没选中（D-ZM37）：先选上，包名与签名都认选中的那个（同 WinPhone.install）
        c.emit("message", "Impactor 里存着一个 Apple ID 但没选中，已替你选上")
    team = W.impactor.selected_team()
    if not team:
        raise Failure("读不到 Impactor 当前选中的 Apple ID：在 Impactor 里登录并选中你的 Apple ID 后再装。", code="apple_not_signed_in")
    udid = inst.win_udid(c, W)
    bid = bundle_id(scheme, team)
    log = c.private / "logs" / (c.task + "-install.log")
    make_dirs(log.parent)
    stage = Path(tempfile.mkdtemp(prefix="s2a-ds-install-", dir=c.private))
    try:
        try:
            with zipfile.ZipFile(rec["ipa"]) as z:
                z.extractall(stage)
        except (OSError, zipfile.BadZipFile) as e:
            raise Failure(f"解不开 iPhone 包：{e}", code="job_failed") from e  # 非玩家句
        app = next((p for p in (stage / "Payload").glob("*.app") if p.is_dir()), None)
        if not app:
            raise Failure("解不开 iPhone 包：" + rec["ipa"], code="job_failed")  # 非玩家句
        c.begin("写进 App 要申请的权限", 2, 4)
        adhoc_entitle(c, app, install_entitlements(t, {"free": True}), log)
        ipa = stage / f"{scheme['id']}.ipa"
        _zip_payload(stage, ipa)
        c.begin("签名并装到 iPhone（Impactor 官方命令行 plumesign）", 3, 4)
        name = str(c.r["displayName"])[:30] if c.r.get("displayName") else None
        ns = argparse.Namespace(ipa=str(ipa), udid=udid, name=name, plumesign=b.get("plumesign"), log=str(log), bundle=bid)
        try:
            bid = W.install_app(ns, say=lambda m: inst.win_say(c, m))
        except W.Fail as e:
            raise inst.win_install_failure(e, c) from e
    finally:
        shutil.rmtree(stage, ignore_errors=True)
    c.begin("把游戏资源推进 iPhone（只推变了的文件；第一次要几分钟）", 4, 4)
    devpush = c.engine / "Binaries/Prepare/devpush" / ("s2a-devpush.exe" if os.name == "nt" else "s2a-devpush")
    try:   # 单款 App：文档根 Documents、不起 App 解包（同 Mac install_ios 的 push_pack 口径）
        files, size = W.push_pack(udid, bid, rec["pack"], str(devpush) if devpush.is_file() else None, accept_low_space=c.r.get("acceptLowSpace") is True,
                                  say=lambda m: c.emit("message", m), progress=lambda d, tot, k, n: inst.push_progress(c, d, tot, k, n),
                                  stage=lambda nm, d=None, tot=None: inst.push_stage(c, nm, d, tot))
    except W.Fail as e:
        raise Failure(str(e), code=e.err or "resource_transfer_failed") from e
    record = dict(rec, installed=dict(at=time.time(), device=udid, bundleId=bid, team=team))
    atomic(out_dir(c, gid, scheme) / "record.json", record)
    return dict(bundleId=bid, device=udid, team=team, packFiles=files, packBytes=size, downstream=record, openToFinish=True)
