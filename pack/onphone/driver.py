#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""App 内出包实验驱动（iOS 不能 fork / exec）：一个进程里把一款游戏从原件跑到「未签名程序包」（pack/jobs/program_pack.py build 的产物形态：
S2AImages-<游戏号>.dylib + Games/<游戏号>/ + meta.json，外加未签名形态的 catalogue.json），全程不起任何子进程——
启动先 inproc.ban_subprocess()，之后任何一处想起进程当场抛 SubprocessBanned。

最小流水（对应 pack/oneclick/oneclick.sh 的 iOS 目标，只取程序包要的步骤；bash 编排段改写成这里的 Python，原来起进程的地方改成 ctypes / 进程内跑脚本）：
  1 认游戏   nx_unpack --inspect（库）每个原件 → pack/source_pick.py（进程内）
  2 存档身份 pack/save_identity.py --inspect（进程内）
  3 解包     nx_unpack 完整解包（库）→ <输出>/extract
  4 播种     同 pack/seed_root.sh：exefs / romfs(.std) / aoc / ctl/control.nacp / icon.jpg / unpack.tsv 进产物根（tools/clonedir.py 进程内）；systemdata/ 克隆随 App 的模板
  5 改写     同 pack/stage_rewrite.sh 的产物部分：逐款表 / 地址需求 / NRO 转换 / 宽屏候选扫描 / 各模块改写（改写器库，多线程）/ 降级汇总 / 导出表 / 驱动模块 / 通用帧率表 / 界面布局覆盖层
  6 能力清单 同 pack/stage_caps.sh → pack/gen_caps.sh：tools/caps_policy.py decide（进程内）写 s2a_caps.tsv / s2a_caps.all.tsv
  6b 推导临时档 同 pack/orch/stages.py _direct_profile：pack/direct_profile_stage.py（进程内）→ <产物根>/direct-profile/<键> + direct_profile.json（仓内有档的款不写）
  7a 着色器抽取 同 pack/stage_extract.sh：s2a_nx_extract_main（nx_unpack 库，ctypes）→ <产物根>/extract；DM_GAMES_DIR 取选中档的上一级
  7b 着色器出库 同 pack/stage_direct.sh：pack/onphone/shader_build.py（进程内；dsh 出库入口在 nx_unpack 库）→ <产物根>/shaders/direct
  7 程序件   存档身份核进产物根（同 pack/ipa_tail.py）+ library.kit_files 取件（同 save_container_kit）
  8 程序包   pack/ship_ext.py program（进程内；镜像包 ios/embed.py 纯 Python 写 Mach-O）+ meta.json / catalogue.json（同 program_pack.build / catalogue）
不做（与程序包无关或手机上另有兜底，逐项判定见 pack/onphone/parity.tsv）：追加内容阶段 / RomFS 索引 / 资源包、宽屏自动出表、社区补丁、多程序合集、签名。
6b / 7a / 7b 与手机 phone_pack.py 的 profile / shaderextract / shaderbuild 三段调同一批函数（selected_profile / direct_profile / shader_extract / shader_build）。

用法：driver.py <源包文件夹> --out <输出目录> --shell <壳目录> (--libs <放两个原生库的目录> | --nxu-lib <库> --rw-lib <库>) [--keys <prod.keys>] [--engine-json <引擎清单>] [--jobs N]
  --nxu-lib / --rw-lib：两个库各自的路径（手机上是 App 包里 Frameworks/<名>.framework/<名>），盖过 --libs 下的缺省文件名
  --engine-json：发布快照的 engine.json（手机 App 内置引擎带它）；给了就按它填 packed_by_*，不给就不写这两项（开发树要 git 现算 = 起进程）
  --shader-lib：Mac 上的 Metal 侧实现（ios/onphone_pack_shader.m 编的 dylib），全局加载后同手机上「App 里链着」一样按 host 用；不给 = 管线段不出、dsh 没有编译回调走 D 失效兜底"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import sys
import time

HERE = Path(__file__).resolve().parent
R = HERE.parent.parent
sys.path.insert(0, str(R))
sys.path.insert(1, str(HERE))   # 同目录的 shader_build 等按顶层模块名导入（同 phone_pack）；python -I 不把脚本目录放进 sys.path
from pack.onphone import inproc  # noqa: E402
import os as _pw_os, sys as _pw_sys; _pw_sys.path.append(_pw_os.path.join(_pw_os.path.dirname(_pw_os.path.abspath(__file__)), '..', '..', 'tools')); from pool_workers import cores  # noqa: E402  核数 / 进程池路数唯一来源（tools/pool_workers.py，#1332）

T0 = time.monotonic()
LAPS = []


class Red(Exception):
    pass


def say(msg):
    print(f"[{time.monotonic() - T0:7.2f}s] {msg}", flush=True)


class lap:
    def __init__(self, name):
        self.name = name

    def __enter__(self):
        self.t = time.monotonic()
        inproc.mark(f"py:{self.name}")
        say(f"▶ {self.name}")

    def __exit__(self, *exc):
        dt = time.monotonic() - self.t
        LAPS.append((self.name, dt, exc[0] is None))
        say(f"  {self.name}{'完成' if exc[0] is None else '失败'}，{dt:.2f} 秒")
        say(f"  {self.name}{inproc.settle()}")


def py(script, *args, **kw):
    return inproc.run_py(R / script, list(args), **kw)


def tail(path, n=1):
    try:
        return " ".join(Path(path).read_text(encoding="utf-8", errors="replace").strip().splitlines()[-n:])[:300]
    except OSError:
        return ""


def build_id(main):
    """main NSO 头 0x40 起 16 字节（同 xxd -s 0x40 -l 16 -p）"""
    with open(main, "rb") as f:
        f.seek(0x40)
        return f.read(16).hex()


def npdm_pid(npdm):
    d = Path(npdm).read_bytes()
    a = struct.unpack_from("<I", d, 0x70)[0]
    assert d[a:a + 4] == b"ACI0"
    return "%016X" % struct.unpack_from("<Q", d, a + 0x10)[0]


def clone(src, dst):
    """单文件克隆（APFS clonefile，手机同样可用）；不支持就普通拷贝"""
    import ctypes
    libc = ctypes.CDLL(None, use_errno=True)
    Path(dst).parent.mkdir(parents=True, exist_ok=True)
    if hasattr(libc, "clonefile") and libc.clonefile(os.fsencode(src), os.fsencode(dst), 0) == 0:
        return
    shutil.copyfile(src, dst)


# ---------- 1 认游戏 ----------
def pick(nat, src, keys, tmp):
    files = sorted(str(p) for p in walk_sources(src))
    if not files:
        raise Red(f"{src} 下没有 .nsp / .xci / .nsz / .xcz")
    with open(tmp / "idx", "w", encoding="utf-8") as idx:
        for i, f in enumerate(files, 1):
            rc = nat.nx_unpack([keys, "--inspect", f], tmp / f"i{i}.json", tmp / f"i{i}.err")
            if rc:
                say(f"🟡 读不出内容清单，跳过：{f}（{tail(tmp / f'i{i}.err')}）")
                (tmp / f"i{i}.json").unlink()
            idx.write(f"{i}\t{f}\n")
    rc, out = py("pack/source_pick.py", tmp, env={"S2A_WANT_TID": ""})
    if rc:
        raise Red("认游戏失败（pack/source_pick.py）")
    lines = out.splitlines()
    return lines[0], lines[1], lines[2], lines[3], lines[4:]


def walk_sources(src):
    """同 find -L <源> -maxdepth 4 -type f，按扩展名不分大小写"""
    base = len(Path(src).parts)
    for d, dirs, names in os.walk(src, followlinks=True):
        if len(Path(d).parts) - base >= 4:
            dirs[:] = []
        for n in names:
            p = Path(d) / n
            if n.lower().endswith((".nsp", ".xci", ".nsz", ".xcz")) and p.is_file():
                yield p


# ---------- 4 播种（同 pack/seed_root.sh 的苹果私有根路径，S2A_SEED_AOC=1） ----------
def seed(x, w):
    if w.exists():
        shutil.rmtree(w)
    w.mkdir(parents=True)
    sys.path.insert(0, str(R / "graphics/nvn/tools")); import romfs_list   # noqa: E402
    for d in ("exefs", "romfs", "systemdata", "upd", "rt_shaders", "html", "aoc"):   # 同 pack/seed_root.sh SEED_DIRS + aoc；html = 离线网页
        s = x / d
        if s.is_dir():
            if any(e.symlink for e in romfs_list.scan(s, stat_entries=False).entries):   # 目录遍历一律经 romfs_list（romfs_walk_lint）
                raise Red(f"{s} 里有软链，不播")
            rc, out = py("tools/clonedir.py", s.resolve(), w / d, stderr="stdout")
            if rc:
                raise Red(f"克隆 {d} 失败：{out.strip()[-200:]}")
    if (x / "romfs.std").is_file() and not (x / "romfs").is_dir():
        clone(x / "romfs.std", w / "romfs.std")
    for rel in ("aoc.tsv", "ctl/control.nacp", "icon.jpg", "unpack.tsv"):
        if (x / rel).is_file():
            clone(x / rel, w / rel)
    # 系统数据（12-12）：服务层的共享字体 / 时区 / Mii、屏蔽词只认游戏数据的 systemdata/（services/S2A.Services/Host.cs）。解包结果没有就克隆随 App 的模板
    #   （出壳时 pack/onphone/stage_ios.sh 用 pack/onphone/sysdata_template.sh 做好，在 App 的 onphone/systemdata；S2A_ONPHONE_SYSDATA 可换，单测用）。
    #   原先这里不放，手机出的包用共享字体的款开局即崩（「共享字体：缺系统数据 FontStandard」）
    if not (w / "systemdata").is_dir():
        tpl = Path(os.environ.get("S2A_ONPHONE_SYSDATA") or R.parent / "systemdata")
        if (tpl / "fonts").is_dir():
            rc, out = py("tools/clonedir.py", tpl.resolve(), w / "systemdata", stderr="stdout")
            if rc:
                raise Red(f"克隆系统数据模板失败：{out.strip()[-200:]}")
            say(f"系统数据：克隆随 App 的模板 {tpl}（字体 {len(list((w / 'systemdata/fonts').glob('*.bfttf')))} 个）")
        else:
            say(f"【黄】系统数据：没有随 App 的模板（{tpl}），包里没有 systemdata/，用共享字体 / 时区的游戏会缺系统数据")
    (w / "seed.txt").write_text(f"src={x}\ntag=onphone\nat={time.strftime('%F %T')}\n")


# ---------- 5 改写（同 pack/stage_rewrite.sh 产物部分；只算键 / 同键跳过、社区补丁、补丁包 [code] 段不在本实验） ----------
def per_game_missing():
    """随 App 的仓库子集漏带了哪几类按款数据表（subset_manifest.py PER_GAME）。漏带时取表处只看到「文件不在」，与「这款没有表」分不开，所以单独核"""
    from pack.onphone import subset_manifest
    return subset_manifest.per_game_missing(R)


def rewrite(nat, g, w, jobs):
    log = {}
    bid = build_id(w / "exefs/main")
    pid = npdm_pid(w / "exefs/main.npdm")
    tb = os.environ.get("S2A_WIDEN_DIR") or str(R / "graphics/widen/tables")
    sys.path.insert(0, str(R / "pack"))
    for d in per_game_missing():
        say(f"【红】随 App 的出包工具里没有按款数据表（{d}）：这一类的修复 / 配置进不了任何一款的包，照常继续出包")
    import pkg_srcs   # 选表规则一处（auto_pkg.sh list 调的就是它）
    en = pkg_srcs.widen_list(g, bid)
    vr = ""
    vt = Path(tb) / "verified.tsv"
    if vt.is_file():
        for l in vt.read_text(encoding="utf-8").splitlines():
            c = l.split("\t")
            if l and not l.startswith("#") and len(c) >= 4 and c[0].upper() == pid and c[1].lower() == bid and c[3].lower() == "apple":
                vr = l
                break
    if vr and not en:
        say(f"【黄】{g} 在宽屏已验证名单但仓库没有它依赖的宽屏表，按满屏关出包")
        vr = ""
    ad = w.parent / "rw_tmp"
    shutil.rmtree(ad, ignore_errors=True)
    ad.mkdir()
    rc, fmo = py("pack/fn_match.py", "tables", pid, w / "exefs/main", ad / "fn_match")
    if rc:
        raise Red("逐款表：pack/fn_match.py 失败")
    rows = dict(l.split("\t", 1) for l in fmo.splitlines() if "\t" in l)
    ft = None if rows.get("fps", "-") == "-" else rows["fps"]
    xt = None if rows.get("fix", "-") == "-" else rows["fix"]
    if ft and os.environ.get("S2A_CAPS_OWN") != "1":   # 只有 build / speed 行（至少一行 speed）的实时步长表才进缺省口径
        s = b = False
        for l in Path(ft).read_text(encoding="utf-8").splitlines():
            f = l.split("#", 1)[0].split()
            if f:
                s |= f[0] == "speed"
                b |= f[0] not in ("speed", "build")
        if not (s and not b):
            ft = None
    log["tables"] = {"缺陷修补表": bool(xt), "帧率表": bool(ft), "宽屏启用表": len(en)}
    say("  按款表：" + "、".join(f"{k} {v if type(v) is int else '有' if v else '无'}" for k, v in log["tables"].items()))
    an = ad / "addr_need.tsv"
    rc, ak = py("tools/addr_need.py", bid, an, "--npdm", w / "exefs/main.npdm", "--key", "--main", w / "exefs/main", stderr=ad / "log")
    if rc:
        raise Red(f"地址需求失败：{tail(ad / 'log', 3)}")
    say("  地址需求：" + " ".join(l.replace("\t", " ") for l in an.read_text(encoding="utf-8").splitlines() if re.match(r"(别名区GB|普通堆MB|别名区上限)", l)))
    os.environ["S2A_REWRITE_SPIN"] = os.environ.get("S2A_REWRITE_SPIN", "1")
    for pat in ("*.code_patch.tsv", "*.patched.bin", "*.fixups.tsv", "*.gates.tsv", "*.sites.tsv", "*.gaps.tsv", "*.npdm", "*.widen.tsv"):
        for p in w.glob(pat):
            p.unlink()
    t = time.monotonic()
    rc, _ = py("runtime/rewriter/nro_to_nso.py", w / "romfs", w / "nroexe", stdout=w / "nro_to_nso.log", stderr="stdout")
    log["nro_to_nso"] = time.monotonic() - t
    if rc:
        raise Red(f"转 romfs 里的 NRO 失败（{tail(w / 'nro_to_nso.log')}）")
    if (w / "nroexe/nro_modules.tsv").is_file():
        os.replace(w / "nroexe/nro_modules.tsv", w / "nro_modules.tsv")
    t = time.monotonic()
    # 扫描器缺省按核数开 multiprocessing 进程池（fork），手机上起不了进程：J=1 走它自带的本进程顺序路（与并行结果逐字节相同，wide_scan.py _parts）
    rc, _ = py("graphics/widen/scan/wide_scan.py", w / "exefs", "--tsv", w / "widen_sites.tsv", stdout=w / "widen_scan.log", stderr="stdout", env={"J": "1", "S2A_JOBS": "1"})
    log["wide_scan"] = time.monotonic() - t
    if rc:
        raise Red(f"宽屏候选扫描失败（{tail(w / 'widen_scan.log')}）")
    for f in en:
        shutil.copy(f, w)
    if vr:
        (w / "widen_verified.tsv").write_text(vr + "\n")
    if ft:
        shutil.copy(ft, w / "fps.tsv")
        os.environ["S2A_FPS_TSV"] = str(w / "fps.tsv")
    else:
        os.environ.pop("S2A_FPS_TSV", None)
    if xt:
        os.environ["S2A_FIX_TSV"] = xt
    else:
        os.environ.pop("S2A_FIX_TSV", None)
    for k in ("S2A_CODE_PATCH", "S2A_CODE_BUILD", "S2A_CPATCH_TSV"):
        os.environ.pop(k, None)
    mods = [f for f in sorted((w / "exefs").iterdir()) if f.is_file() and re.fullmatch(r"main|sdk|subsdk[0-9]", f.name)]
    mods += sorted((w / "nroexe").glob("nro*")) if (w / "nroexe").is_dir() else []
    t = time.monotonic()

    def one(f):
        m = f.name
        t1 = time.monotonic()
        rc = nat.rewrite([f, w, m, w / "widen_sites.tsv"], w / f"{m}.rewrite.log")
        return m, rc, time.monotonic() - t1

    with inproc.peak(f"原生改写（{jobs} 路并行）"), concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        res = list(ex.map(one, mods))
    log["modules"] = {m: round(dt, 2) for m, _, dt in res}
    log["rewrite_wall"] = time.monotonic() - t
    for m, rc, _ in res:
        if rc == 3 and (w / f"{m}.patched.bin").is_file():
            continue
        if rc:
            raise Red(f"改写 {m} 失败（rc={rc}：{tail(w / f'{m}.rewrite.log')}）")
    rc, out = py("pack/rewrite_degrade.py", w, g, stderr="stdout")
    if rc:
        raise Red("写降级汇总失败")
    shutil.copyfile(w / "exefs/main.npdm", w / "main.npdm")
    shutil.copyfile(an, w / "addr_need.tsv")
    shutil.copyfile(ad / "log", w / "addr_need.log")
    rc, _ = py("tools/nro_exports.py", w / "romfs", w / "nro_exports.tsv", stdout=w / "nro_exports.log", stderr="stdout")
    if rc:
        raise Red(f"读 romfs/nro 导出表失败（{tail(w / 'nro_exports.log')}）")
    rc, _ = py("graphics/nvn/games/profile_guess.py", "--gpu-drivers", w / "exefs", stdout=w / "gpu_drivers.tsv", stderr=w / "gpu_drivers.log")
    if rc:
        raise Red(f"判 GPU 驱动模块失败（{tail(w / 'gpu_drivers.log')}）")
    fw = 1
    if not ft:
        fw, _ = py("tools/fps_warehouse.py", w, bid, stdout=w / "fps_warehouse.log", stderr="stdout", env={"S2A_CPATCH_DIRS": os.environ.get("S2A_CPATCH_DIRS", "")})
    if not ft and fw != 0:
        fg, _ = py("tools/fps_generic.py", w, bid, stdout=w / "fps_generic.log", stderr="stdout")
        if fg == 2:
            say(f"【黄】{g} 通用帧率表输入读不出，按原生帧率出包")
    shutil.rmtree(w / "nroexe", ignore_errors=True)
    shutil.rmtree(ad, ignore_errors=True)
    uilayout(w, nat.rw._name)
    say(f"  改写 {len(res)} 个模块：" + "，".join(f"{m} rc={rc} {dt:.1f}s" for m, rc, dt in res))
    return log


# ---------- 5b 界面布局（同 pack/stage_uilayout.sh / pack/orch/stages.py _uilayout：覆盖层 ui_overlay/romfs + 清单 ui_overlay.tsv，屏宽同缺省 2346） ----------
def uilayout(w, lib):
    """加宽后不拉伸的整画布界面底加宽到屏幕宽。生成器在本进程里跑（S2A_UILYT_LIB）；个别包读不出只打黄、用成功的那些，宽屏不挡出包。→ 覆盖的文件数"""
    sys.path.insert(0, str(R / "graphics/nvn/tools")); import romfs_list   # noqa: E402
    layer = w / "ui_overlay"
    shutil.rmtree(layer, ignore_errors=True)
    if not any(romfs_list.is_dir(w / "romfs" / d) for d in ("Layout", "UI", "Pack")):
        return 0
    rc, _ = py("graphics/widen/scan/ui_lyt.py", w / "romfs", layer / "romfs", "2346", stdout=w / "ui_lyt.log", stderr="stdout", env={"S2A_UILYT_LIB": str(lib), "NXFMT_YAZ0LIB": str(lib)})
    names = sorted((Path(d) / n).relative_to(layer / "romfs").as_posix() for d, _, fs in romfs_list.walk(layer / "romfs") for n in fs) if layer.is_dir() else []
    if rc:
        say(f"【黄】界面布局有包没处理成，用成功的 {len(names)} 个（{tail(w / 'ui_lyt.log')}）")
    (w / "ui_overlay.tsv").write_text("".join(n + "\n" for n in names), encoding="utf-8")
    say(f"  界面布局：覆盖 {len(names)} 个文件；{tail(w / 'ui_lyt.log')}")
    return len(names)


# ---------- 6 能力清单（同 pack/gen_caps.sh --both） ----------
CAPS_HEAD = {"": "发布包：60 帧默认开、强信号才关；满屏默认关、真机验过或有补丁才开（tools/caps_policy.py）",
             "--all-caps": "--all-caps 出包：有来源即开、不看强信号"}


def caps(w):
    rc, lines = py("tools/caps_policy.py", "decide", R, w, "--both", "--target", "apple")
    rows = [l.split("\t") for l in lines.split("\n") if l != ""]
    if rc or len(rows) != 2 or any(not r[0] for r in rows):
        raise Red(f"能力开关判定失败（tools/caps_policy.py decide，rc={rc}、{len(rows)} 行）")
    for (mode, out), r in zip((("", "s2a_caps.tsv"), ("--all-caps", "s2a_caps.all.tsv")), rows):
        f, fr, wv, wr, fd = (r + [""] * 5)[:5]
        txt = (f"plat\tapple\n# 包内能力清单（{CAPS_HEAD[mode]}）\n# 格式：<能力>\\t<值>\\t# <原因>（1 = 开，0 = 显式关）；优先级：启动环境 > Settings.bundle（用户改过的设置）> 本文件\n"
               f"widen\t{wv}\t# {wr}\nfps60\t{f}\t# {fr}\ndirect\t1\t# 直连可用\ngyro\t1\t# 宿主通用能力\nhaptics\t1\t# 宿主通用能力\n")
        if (fd or "0") == "1":
            txt += "fps60_display\t1\t# 引擎通用：放开出图间隔（全引擎，同局 A/B 判红才关）\n"
        (w / out).write_text(txt, encoding="utf-8")


# ---------- 6b 推导临时档 / 7a 着色器抽取 / 7b 着色器出库（手机 phone_pack.py 的 profile / shaderextract / shaderbuild 三段调的就是这几个函数） ----------
def selected_profile(w):
    """本款出库用的配置档（只读）：同 pack/stage_extract.sh 的取档——Vulkan / OpenGL 款没有 NVN 配置档、配置推导不支持本款（退出码 3，直连缺口），返回 None
    （Mac 上这两种抽取 / 直连库阶段都跳过，refresh 打黄走通用）；其余返回 pack/direct_profile_stage.py --selected 的结果（profile = 选中档的绝对路径）。
    推导款（source = generated）要先跑过 direct_profile()；没跑过 --selected 报红（configuration phase has not prepared a profile）"""
    rc, api = py("graphics/nvn/tools/gfx_api.py", w / "exefs", stderr="stdout")
    if rc:
        raise Red(f"判图形接口失败（graphics/nvn/tools/gfx_api.py）：{api.strip()[-200:]}")
    if api.split("\t")[0].strip() in ("vulkan", "gl"):
        return None
    err = w.parent / "logs" / "direct_profile.err"
    err.parent.mkdir(parents=True, exist_ok=True)
    rc, _ = py("pack/direct_profile_stage.py", w, "--key", stderr=err)
    if rc == 3:
        return None
    if rc:
        raise Red(f"直连配置阶段拒绝（pack/direct_profile_stage.py --key）：{tail(err)}")
    rc, out = py("pack/direct_profile_stage.py", w, "--selected", stderr=err)
    if rc:
        raise Red(f"取配置档失败（pack/direct_profile_stage.py --selected）：{tail(err)}")
    return json.loads(out)


def direct_profile(w):
    """推导临时档：同 pack/orch/stages.py Stages._direct_profile（Mac 编排）——同一个 pack/direct_profile_stage.py、同参数、同产物位置
    （<产物根>/direct-profile/<键>，键 = --key 的 key）、同一份 <产物根>/direct_profile.json（profile / DM_GAMES_DIR 相对产物根、键排序、末尾换行）；
    仓内已有档的款（source ≠ generated）不写，选档交给 direct_profile_stage.py 自己（同 Mac）。
    Mac 编排另对推导出的文本做 canonical_text（CRLF → LF），那是给 Windows 的：这里写出的本来就是 LF。→ selected_profile(w)"""
    rc, api = py("graphics/nvn/tools/gfx_api.py", w / "exefs", stderr="stdout")
    if rc:
        raise Red(f"判图形接口失败（graphics/nvn/tools/gfx_api.py）：{api.strip()[-200:]}")
    kind = api.split("\t")[0].strip()
    if kind in ("vulkan", "gl"):
        say(f"  {kind} 款：不用 NVN 直连配置档，着色器抽取 / 出库跳过")
        return None
    err = w.parent / "logs" / "direct_profile.err"
    err.parent.mkdir(parents=True, exist_ok=True)
    rc, meta = py("pack/direct_profile_stage.py", w, "--key", stderr=err)
    if rc == 3:
        say(f"【黄】直连缺口：配置推导不支持本款（{tail(err)}）；着色器抽取 / 出库跳过")
        return None
    if rc:
        raise Red(f"直连配置阶段拒绝（pack/direct_profile_stage.py --key）：{tail(err)}")
    plan = json.loads(meta)
    if plan["source"] == "generated":
        rc, res = py("pack/direct_profile_stage.py", w, "--out", w / "direct-profile" / plan["key"], stderr=err)
        if rc:
            raise Red(f"推导临时档失败（pack/direct_profile_stage.py --out）：{tail(err)}")
        data = json.loads(res)
        data["profile"] = Path(data["profile"]).resolve().relative_to(w.resolve()).as_posix()
        data["DM_GAMES_DIR"] = Path(data["profile"]).parent.as_posix()
        (w / "direct_profile.json").write_text(json.dumps(data, ensure_ascii=False, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
    sel = selected_profile(w)
    say(f"  配置档：{sel['source']}，{sel['profile']}")
    return sel


def _red_line(log, rc):
    """失败原因：日志里最后一条红行优先，没有取最后一行非空（同 ExtractOrch 的 Why）"""
    try:
        lines = Path(log).read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        lines = []
    w = next((l for l in reversed(lines) if "[RED]" in l or "【红】" in l), None) or next((l for l in reversed(lines) if l.strip()), "")
    w = w.replace("[RED] ", "").removeprefix("【红】") or f"退出码 {rc}"
    return w if len(w) <= 200 else w[:200] + "…"


def shader_extract(nat, w, tid, log, progress=None, check=None):
    """着色器抽取：同 pack/stage_extract.sh——DM_GAMES_DIR = 选中档的上一级、DM_GAMES_FIRST=1、DM_GAME = 程序号；
    S2A_REPO = 仓库根（C# ShaderSplit 没有隐含的仓内档目录，给了才搜 graphics/nvn/games）。输出 <产物根>/extract（同 extract.py）。
    抽取经 ctypes 调 s2a_nx_extract_main（Native.nx_extract）。→ 0 成功 / 2 取消 / None 本款不抽（见 selected_profile）；其余抛 Red"""
    sel = selected_profile(w)
    if sel is None:
        say("  本款没有 NVN 配置档可用（Vulkan / OpenGL 款或直连缺口）：不抽")
        return None
    env = dict(DM_GAME=tid.upper(), DM_GAMES_DIR=str(Path(sel["profile"]).parent), DM_GAMES_FIRST="1", S2A_REPO=str(R))
    saved = {k: os.environ.get(k) for k in env}
    os.environ.update(env)
    try:
        Path(log).parent.mkdir(parents=True, exist_ok=True)
        say(f"  着色器抽取：{w} → {w / 'extract'}（程序号 {env['DM_GAME']}，配置档目录 {env['DM_GAMES_DIR']}）")
        rc = nat.nx_extract([w, w / "extract"], log, progress, check)
    finally:
        for k, v in saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
    if rc in (0, 2):
        return rc
    if rc == 3:   # 只有直连用的几份抽不出：同 pack/stage_extract.sh——原因写进 extract/direct_gap.txt、报黄、照常出包（出库段见标记出运行时现编空直连库）
        try:
            gap = next((l[l.index("直连库失败："):] for l in reversed(Path(log).read_text(encoding="utf-8", errors="replace").splitlines()) if "直连库失败：" in l), "")
        except OSError:
            gap = ""
        gap = (gap or "直连库失败：抽取退 3 没写原因")[:260]
        (w / "extract").mkdir(parents=True, exist_ok=True)
        (w / "extract" / "direct_gap.txt").write_text(gap + "\n", encoding="utf-8", newline="\n")
        say(f"【黄】抽取缺口：{gap}；本款离线直连库为空，运行时首遇现编（照常出包）")
        return 0
    raise Red(f"着色器抽取失败（退出码 {rc}，日志 {log}）：{_red_line(log, rc)}")


def shader_build(nat, w, out, shader="host"):
    """着色器出库与预编：pack/onphone/shader_build.py 进程内跑（inproc.run_py），环境同 pack/stage_direct.sh 调 direct_lib.py——
    DM_GAMES_DIR = 选中档的上一级、DM_GAMES_FIRST=1；dsh 出库入口 s2a_dsh_build_main 在 nx_unpack 同一个库里（--dsh）。
    shader：Metal 侧实现（host = 本进程里链着的：手机上是 App 本身，Mac 上是 --shader-lib 预先全局加载的那份）。→ None 本款不出；失败抛 Red"""
    sel = selected_profile(w)
    if sel is None:
        say("  本款没有 NVN 配置档可用：不出直连库")
        return None
    direct = w / "shaders" / "direct"
    logs = out / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    direct.mkdir(parents=True, exist_ok=True)
    gap = w / "extract" / "direct_gap.txt"
    if gap.is_file() and gap.stat().st_size:   # 抽取缺口：同 pack/stage_direct.sh——出运行时现编空直连库，不跑 direct_lib.py
        sys.path.insert(0, str(R / "translator"))
        import dmsh_chain   # 链号同 pack/stage_direct.sh 的 CV（dmsh_chain.version()），进程内取
        rc, _ = py("graphics/tools/direct/runtime_only_lib.py", direct, dmsh_chain.version(), npdm_pid(w / "exefs/main.npdm"), "auto", gap, Path(sel["profile"]) / "game.tsv",
                   stdout=logs / "shader_build.log", stderr="stdout")
        if rc:
            raise Red(f"出运行时现编空直连库失败（退出码 {rc}）：{tail(logs / 'shader_build.log')}")
        say(f"  🟡 离线 0 支、运行时首遇现编（{gap.read_text(encoding='utf-8').strip()[:200]}）")
        return 0
    env = {"DM_GAMES_DIR": str(Path(sel["profile"]).parent), "DM_GAMES_FIRST": "1"}
    rc, _ = inproc.run_py(HERE / "shader_build.py", [w, direct, "--work", out / "shaderbuild", "--dsh", nat.nxu_path, "--shader", shader],
                          stdout=logs / "shader_build.log", stderr="stdout", env=env)
    if rc:
        raise Red(f"着色器出库失败（退出码 {rc}）：{tail(logs / 'shader_build.log')}")
    say("  " + tail(logs / "shader_build.log", 3))
    return 0


def shader_build_summary(w, out):
    """段 7 的结论与降级原因（phone_pack.py shaderbuild 交回宿主；只读盘上产物，App 被杀后续跑也读得到）：
    空库 / 运行时现编库的所有分支（抽取缺口、D 路不可用、离线一支都翻不了……）最后都经 graphics/tools/direct/runtime_only_lib.py
    写 <直连库>/runtime_only.txt：首行是固定说明，第二行起是 direct_gap.txt 的原因原文——取原因原文首行作 degrade。
    正常出库：基础管线进装完后台编清单 X/N（逐对编在装完后，ios/onphone_pack_shader.m s2a_onphone_pipelines_bg_run）与是否到达 dsx 取 shader_build.py 写的 <out>/shaderbuild/stats.json。
    → {"verdict": {items, flags, zero_why}[, "degrade": 原因]}（verdict 格式见 ios/onphone_verdict.h）"""
    direct = Path(w) / "shaders" / "direct"
    nfiles = sum(1 for f in direct.rglob("*") if f.is_file()) if direct.is_dir() else 0
    ro = direct / "runtime_only.txt"
    if ro.is_file():
        lines = [l.strip() for l in ro.read_text(encoding="utf-8", errors="replace").splitlines() if l.strip()]
        why = (lines[1] if len(lines) > 1 else (lines[0] if lines else "")) or "runtime_only.txt 没写原因"
        return {"degrade": why[:300], "verdict": {"items": [["基础管线进装完后台编清单", 0, 0], ["输出文件", nfiles]], "flags": ["没到 dsx"], "zero_why": why[:300]}}
    try:
        st = json.loads((Path(out) / "shaderbuild" / "stats.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        st = None
    if st is None:
        why = "没出直连库（本款没有 NVN 配置档：Vulkan / OpenGL 款或配置推导不支持）" if not nfiles else "出库统计 stats.json 读不出"
        return {"degrade": why, "verdict": {"items": [["基础管线进装完后台编清单", 0, 0], ["输出文件", nfiles]], "flags": ["没到 dsx"], "zero_why": why}}
    base = ["基础管线进装完后台编清单", int(st.get("base_ok", 0)), int(st.get("base_n", 0))]
    dsx = "到达 dsx" if st.get("dsx") else "没到 dsx"
    if not base[2] and st.get("cover") and not st.get("seed"):   # 单阶段程序的款：配对表全是覆盖对（不出，base_pipelines.table_pairs）、种子表没有对——清单是 0 合法，结论以出库文件为准
        return {"verdict": {"items": [["输出文件", nfiles], base], "flags": [dsx, f"配对表 {st['cover']} 行全是单阶段程序的覆盖对、种子表没有对：基础管线不出"],
                            "zero_why": "出库退 0 但直连库目录里没有文件"}}
    return {"verdict": {"items": [base, ["输出文件", nfiles]], "flags": [dsx], "zero_why": str(st.get("why0", ""))}}


# ---------- 8 程序包（同 program_pack.build + catalogue 的未签名形态） ----------
def program(gid, kit, shell, dest, engine_json):
    sys.path.insert(0, str(R / "pack/jobs"))
    sys.path.insert(1, str(R / "pack"))   # rewriter.py 在 pack/：原先靠段 4 rewrite() 在同一进程里先加过，段 5 以后被杀再续跑时没跑段 4，打包报 No module named 'rewriter'（12-11 实机xres）
    import program_pack, host_update, rewriter
    gid = gid.upper()
    if dest.exists():
        shutil.rmtree(dest)
    if engine_json:   # 发布快照（App 内置引擎）的壳编号读 engine.json（pack/shell/manifest.py current_id）；开发树那支要 git 现算 = 起进程
        from pack.shell import manifest
        sid = json.loads(Path(engine_json).read_text(encoding="utf-8"))["shellId"]
        manifest.current_id = lambda platform=None: sid
    err = Path(dest).parent / "program.err"   # 标准错误单收一份：失败原因（调用栈末行）在这里，标准输出只有结果行
    rc, out = py("pack/ship_ext.py", "program", "--shell", shell, "--root", kit, "--out", dest, stderr=err)
    print(err.read_text(encoding="utf-8", errors="replace"), end="", file=sys.stderr)
    if rc:
        raise Red(f"ship_ext.py program 失败：{tail(err, 2) or out.strip()[-300:]}")
    got = json.loads(out.strip().splitlines()[-1])
    if got.get("gid") != gid:
        raise Red(f"程序件的程序号是 {got.get('gid')}，不是 {gid}")
    chain = re.search(r'^#define DMSH_CHAIN "([0-9a-f]+)"', (R / "graphics/nvn/gfx/nvn/dmsh_chain.h").read_text(), re.M).group(1)
    # rewrite_refresh.rewriter_id 起进程跑 rewriter.py source 再哈希它的输出（带换行）：这里直接调同一个函数
    info = dict(host_abi=host_update.HOST_ABI, chain=chain, rewriter_id=hashlib.sha256((rewriter.source_digest() + "\n").encode()).hexdigest()[:16])
    packed = {}
    if engine_json:
        e = json.loads(Path(engine_json).read_text(encoding="utf-8"))
        packed = {k: v for k, v in (("packed_by_version", e.get("displayVersion")), ("packed_by_build", (e.get("commit") or "")[:9])) if v}
    meta = dict(info, name=got.get("name", ""), names=got.get("names") or {}, display_version=got.get("display_version", ""),
                image_sha256=program_pack._sha(dest / program_pack.image_name(gid)), **packed)
    (dest / program_pack.META).write_text(json.dumps(meta, ensure_ascii=False), encoding="utf-8")
    cat = program_pack.catalogue(gid, meta, dest / program_pack.image_name(gid), team="")
    (dest / "catalogue.unsigned.json").write_text(json.dumps(cat, ensure_ascii=False, indent=1), encoding="utf-8")
    return meta


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("--out", required=True)
    ap.add_argument("--shell", required=True)
    ap.add_argument("--libs")
    ap.add_argument("--nxu-lib")
    ap.add_argument("--rw-lib")
    ap.add_argument("--keys", default=str(Path.home() / ".switch/prod.keys"))
    ap.add_argument("--engine-json")
    ap.add_argument("--jobs", type=int, default=None)   # 缺省按本机核数（tools/pool_workers.cores，S2A_NCPU 可覆盖）
    ap.add_argument("--shader-lib")
    a = ap.parse_args()
    from pack.onphone.phone_pack import phone_run_root
    phone_run_root()   # 运行根同手机（App 的 HOME 根下不可写）：Mac 上走这条入口也落到 Library/Caches
    inproc.ban_subprocess()
    say("已禁用全部起子进程入口（subprocess / os.fork / exec* / spawn* / posix_spawn* / system / popen）")
    if not ((a.nxu_lib and a.rw_lib) or a.libs):
        ap.error("要 --libs，或同时给 --nxu-lib 与 --rw-lib")
    nxu = a.nxu_lib or Path(a.libs) / "s2a_nx_unpack.dylib"
    rwl = a.rw_lib or Path(a.libs) / "libs2a_rewrite.dylib"
    nat = inproc.Native(nxu, rwl)
    # 预编件同源预检放在整单开头、任何重活之前（D1）：判断只在 shader_build.preflight_prebuilt 一处
    import shader_build as SB
    SB.prebuilt_env()
    why = SB.preflight_prebuilt()
    if why:
        raise SystemExit(f"🔴 {why}")
    os.environ.setdefault("S2A_LZ4_LIB", os.fspath(rwl))   # 手机上没有 python-lz4：pack/onphone/pyshim/lz4 走改写器库里编进的 LZ4
    say(f"原生库：{nat.rw.s2a_rewrite_version().decode()}")
    if a.shader_lib:   # 全局加载：dsh 按 dlsym(RTLD_DEFAULT) 取编译回调、shader_build.py 按 host 找 Metal 侧实现（手机上两者都在 App 本身里）
        import ctypes
        ctypes.CDLL(os.fspath(Path(a.shader_lib).resolve()), mode=ctypes.RTLD_GLOBAL)
        say(f"Metal 侧实现：{a.shader_lib}（全局加载）")
    out = Path(a.out).resolve()
    (out / "logs").mkdir(parents=True, exist_ok=True)
    tmp = out / "tmp"
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir()
    detail = {}
    ok = False
    try:
        with lap("认游戏"):
            tid, gname, gver, note, sel = pick(nat, Path(a.src), a.keys, tmp)
            g = next((l.split("\t")[1] for l in (R / "pack/oneclick/titles.tsv").read_text(encoding="utf-8").splitlines()
                      if l.split("\t")[0] == tid and "\t" in l), "t" + tid.lower())
            say(f"  认出：{gname}（{gver}，{tid}，款 {g}）；{note}；用 {len(sel)} 个包")
        with lap("存档身份"):
            rc, _ = py("pack/save_identity.py", "--inspect", tmp, "--title-id", tid, "--output", out / "save-identity.json")
            if rc:
                raise Red("存档游戏身份生成失败")
        x = out / "extract"
        with lap("解包"):
            shutil.rmtree(x.with_suffix(".tmp"), ignore_errors=True)
            rc = nat.nx_unpack([a.keys, x.with_suffix(".tmp"), "--aoc-index", f"--title-id={tid}", *sel], out / "logs/unpack.log")
            if rc:
                raise Red(f"解包失败：{tail(out / 'logs/unpack.log')}")
            shutil.rmtree(x, ignore_errors=True)
            os.replace(x.with_suffix(".tmp"), x)
            say("  " + tail(out / "logs/unpack.log"))
        w = out / "root"
        with lap("播种"):
            seed(x, w)
        with lap("改写"):
            detail["rewrite"] = rewrite(nat, g, w, a.jobs or cores())
        with lap("能力清单"):
            caps(w)
        with lap("推导临时档"):
            direct_profile(w)
        with lap("着色器抽取"):
            shader_extract(nat, w, tid, out / "logs" / "shader_extract.log")
        with lap("着色器出库"):
            shader_build(nat, w, out)
        kit = out / "kit"
        with lap("程序件"):
            rc, o = py("pack/save_identity.py", "--check", out / "save-identity.json", "--output", w / "save-identity.json", stderr="stdout")
            if rc:
                raise Red(f"存档游戏身份校验失败：{o[-200:]}")
            sys.path.insert(0, str(R / "pack/jobs"))
            from library import kit_files
            shutil.rmtree(kit, ignore_errors=True)
            for rel, p in kit_files(w):
                (kit / rel).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(p, kit / rel)
        with lap("程序包"):
            meta = program(tid, kit, a.shell, out / "package", a.engine_json)
            say(f"  程序包 {out / 'package'}：{json.dumps(meta, ensure_ascii=False)}")
        ok = True
    except Red as e:
        say(f"🔴 {e}")
    finally:
        total = time.monotonic() - T0
        summary = dict(ok=ok, total_s=round(total, 2), laps=[(n, round(t, 2), k) for n, t, k in LAPS], detail=detail,
                       subprocess_attempts=inproc.ATTEMPTS)
        (out / "summary.json").write_text(json.dumps(summary, ensure_ascii=False, indent=1), encoding="utf-8")
        say(f"{'🟢' if ok else '🔴'} 合计 {total:.2f} 秒；拦下的起进程尝试 {len(inproc.ATTEMPTS)} 次")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
