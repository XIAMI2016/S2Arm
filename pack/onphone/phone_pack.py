# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""手机出包正式流水的 Python 段（ios/onphone_pack.m 编排；探针入口 phone_main.py 的正式版）。
  phone_pack.py --log <日志> --nxu-lib <库> --rw-lib <库>
宿主用嵌入的 CPython 以 Py_BytesMain 在一个 16 MB 栈的线程里跑它：自检（同 phone_main）→ 禁起子进程 → 加载两个原生库 → 循环：
  s2a_onphone_pack_py_wait() 取一个段请求（JSON：stage / job / srcs / keys / progress / shell / engine）→ 跑这一段 → s2a_onphone_pack_py_done(退出码, 结果 JSON)。
  退出码 0 成功 / 1 失败（结果里 why = 真实原因）/ 2 取消。解释器一个进程只起一次，所以常驻不退。
段（各段都从段开头重做、可重入：App 被杀后从没完成的段重跑）：
  identify 认游戏   nx_unpack --inspect（玩家选的每个文件各一次）→ pack/source_pick.py；结果 gid / name / version 交回宿主，并写 <job>/ctx.json 给后面的段
  saveid   存档身份 pack/save_identity.py --inspect
  unpack   解包     nx_unpack 完整解包 → out/extract（库按 S2A_PROGRESS 报「解包·资源镜像（MB）」，宿主读进度文件推进度条）
  rewrite  改写     播种（重新克隆产物根，所以可重入）→ driver.rewrite（逐款表 / 宽屏扫描 / 各模块改写…）→ driver.caps（能力清单）
  profile  推导临时档  driver.direct_profile（同 Mac 编排 pack/orch/stages.py _direct_profile：同一个 pack/direct_profile_stage.py、同参数、同产物位置）
  shaderextract 着色器抽取  driver.shader_extract（ctypes 调 nx_unpack 库的 s2a_nx_extract_main；DM_GAMES_DIR 取上一段选中的档）
  shaderbuild   着色器出库  driver.shader_build（pack/onphone/shader_build.py 进程内；DM_GAMES_DIR 同上）
  kit      程序件   同 driver：存档身份核进产物根 + library.kit_files 取件
  package  程序包   driver.program（ship_ext.py program + meta / 未签名清单）
检查点：inproc.CHECK = 调宿主 s2a_onphone_pack_py_check（暂停时阻塞，取消返回 1 → 这里抛 Cancelled）；inproc.run_py / Native 每次跑脚本、调原生库前都过一次。
壳清单：手机上没有出壳时的 manifest.json（它记的是 App 包自己的指纹，放不进 App 包），ship_ext.py program 只要随包表，
  所以把 pack.shell.manifest 的 load / verify / require 换成按 App 自己的信息（<job>/engine.json）给出的结果；随包表用 App 包里那份 S2AShell.tables。"""
import faulthandler
import json
import os
from pathlib import Path
import re
import shutil
import sys
import threading
import time
import traceback

HERE = Path(__file__).resolve().parent
R = HERE.parent.parent


class Cancelled(Exception):
    pass


def phone_run_root():
    """运行根（S2A_RUN_ROOT：直连缓存、管线种子等按它落盘，缺省 ~/.s2arm/run）在手机上改到 <HOME>/Library/Caches/S2Arm/run：
    iOS 的 HOME 是 App 数据目录根，根下不让建目录（.s2arm 报 Operation not permitted），能写的是 Library / Documents / tmp。
    外面显式给了就不动；给的是相对路径就按 HOME 展开（真机验收经 devicectl 起 App 时只知道容器里的相对位置：数据容器的绝对路径
    换壳会变、外面拿不到，tests/真机契约.md §1）。要在导入 driver 之前调：有的模块导入时就按它算好路径。"""
    home = os.path.expanduser("~")
    r = os.environ.get("S2A_RUN_ROOT")
    os.environ["S2A_RUN_ROOT"] = os.path.join(home, r) if r else os.path.join(home, "Library", "Caches", "S2Arm", "run")



def phone_pso_sources(tid):
    """本机这一款的跑局来源交 S2A_PSO_SOURCES（graphics/tools/direct/run_knowledge.default_sources 读）：真跑记下的管线 pso_user.tsv 在前、
    下载的云端种子 pso_cloud.tsv 在后（首用序），出库的跑局知识快照由它们出配对表 P 行与种子表 R 行。单阶段程序款（UE 等）的真实顶点 / 片元配对
    只有这条来源（配对表里它们只有覆盖对，基础管线不出，graphics/tools/direct/base_pipelines.table_pairs）。
    位置同宿主（graphics/nvn/gfx/nvn/nvn_mtl.m pso_user_path、ios/cloud_seed.m）：多款容器 Documents/games/<号>/wire/<号>/，单款包 Documents/wire/<号>/，号大写。
    两份都没有 → 不设（照旧 <运行根>/s2arm/pso_seed/<号>）；外面显式给了不动。Mac 出包不读 Documents（同一提交同一份来源出同一个键），这里是手机自己的出包"""
    if os.environ.get("S2A_PSO_SOURCES"):
        return
    t, docs = tid.upper(), os.path.join(os.path.expanduser("~"), "Documents")
    got = [p for w in (os.path.join(docs, "games", t, "wire", t), os.path.join(docs, "wire", t))
           for p in (os.path.join(w, "pso_user.tsv"), os.path.join(w, "pso_cloud.tsv")) if os.path.isfile(p)]
    if got:
        os.environ["S2A_PSO_SOURCES"] = os.pathsep.join(got)


def main():
    a = sys.argv[1:]
    opt = dict(zip(a[0::2], a[1::2]))
    log = open(opt["--log"], "a", encoding="utf-8", buffering=1)
    sys.stdout = sys.stderr = log
    faulthandler.enable(log)
    print(f"== phone_pack {time.strftime('%F %T')}：Python {sys.version.split()[0]}，平台 {sys.platform}，executable {sys.executable}", flush=True)
    phone_run_root()
    sys.path.insert(0, str(HERE / "pyshim"))
    sys.path.insert(1, str(R))
    sys.path.insert(2, str(HERE))
    try:
        import ctypes
        # Python ≥ 1 MB 的块改走 mmap、释放即还（ios/onphone_pymem.m）：malloc 留着释放块不还，段末常驻会一路叠到前面子步峰值的高水位
        if ctypes.CDLL(None).s2a_onphone_pymem_install() < 0:
            raise RuntimeError("s2a_onphone_pymem_install：进程里取不到 PyMem_GetAllocator")
        import lz4.block  # noqa: F401
        from pack.onphone import inproc
        import driver as D
    except BaseException as e:   # noqa: BLE001 —— 自检失败原样记进日志，返回 3（宿主判 Python 退出、段报失败）
        traceback.print_exc()
        print(f"🔴 解释器自检失败：{e!r}", flush=True)
        return 3
    host = ctypes.CDLL(None)
    wait = host.s2a_onphone_pack_py_wait
    wait.restype = ctypes.c_char_p
    done = host.s2a_onphone_pack_py_done
    done.argtypes = [ctypes.c_int, ctypes.c_char_p]
    check = host.s2a_onphone_pack_py_check
    check.restype = ctypes.c_int
    sub_c = host.s2a_onphone_pack_py_sub
    sub_c.argtypes = [ctypes.c_char_p, ctypes.c_double, ctypes.c_double]
    frac_c = host.s2a_onphone_pack_py_frac
    frac_c.argtypes = [ctypes.c_double]

    def chk():
        if check():
            raise Cancelled()

    def sub(label, lo, hi):
        chk()
        print(f"[{time.strftime('%T')}]   · {label}", flush=True)
        sub_c(label.encode(), lo, hi)

    inproc.CHECK = chk
    inproc.ban_subprocess()
    nat = inproc.Native(opt["--nxu-lib"], opt["--rw-lib"])
    os.environ.setdefault("S2A_LZ4_LIB", opt["--rw-lib"])
    print(f"原生库：{nat.rw.s2a_rewrite_version().decode()}；起进程入口已全部禁用", flush=True)
    st = Stages(D, inproc, nat, sub, frac_c, chk, lambda: check() != 0)
    while True:
        raw = wait()
        if raw is None:
            break
        req = json.loads(raw)
        t = time.monotonic()
        print(f"[{time.strftime('%T')}] ▶ 段 {req['stage']}", flush=True)
        rc, res = 0, {}
        try:
            os.environ["S2A_PROGRESS"] = req["progress"]
            res = getattr(st, req["stage"])(req) or {}
        except Cancelled:
            rc, res = 2, {"why": "cancelled"}
        except D.Red as e:
            rc, res = 1, {"why": str(e)}
        except inproc.SubprocessBanned as e:
            rc, res = 1, {"why": str(e)}
        except BaseException as e:   # noqa: BLE001 —— 段内任何异常都交回宿主当失败原因，解释器留着等下一单
            traceback.print_exc()
            rc, res = 1, {"why": f"{type(e).__name__}: {e}"[:600]}
        print(f"[{time.strftime('%T')}] ■ 段 {req['stage']} 退出码 {rc}，{time.monotonic() - t:.2f} 秒 {json.dumps(res, ensure_ascii=False)[:400]}", flush=True)
        print(f"[{time.strftime('%T')}]   段 {req['stage']} {inproc.settle()}", flush=True)
        done(rc, json.dumps(res, ensure_ascii=False).encode())
    return 0


# driver.rewrite 里各个进程内脚本 → 段内比例区间（顺序同 driver.rewrite；模块改写那段按完成的模块数推进）
REWRITE_STEPS = {
    "pack/fn_match.py": ("逐款表", 0.04, 0.06),
    "tools/addr_need.py": ("地址需求", 0.06, 0.08),
    "runtime/rewriter/nro_to_nso.py": ("转 NRO", 0.08, 0.12),
    "graphics/widen/scan/wide_scan.py": ("宽屏候选扫描", 0.12, 0.40),
    "pack/rewrite_degrade.py": ("降级汇总", 0.86, 0.88),
    "tools/nro_exports.py": ("导出表", 0.88, 0.90),
    "graphics/nvn/games/profile_guess.py": ("驱动模块", 0.90, 0.92),
    "tools/fps_warehouse.py": ("帧率表", 0.92, 0.95),
    "tools/fps_generic.py": ("通用帧率表", 0.95, 0.96),
    "graphics/widen/scan/ui_lyt.py": ("界面布局", 0.96, 0.98),
}


def _nfiles(p):
    p = Path(p)
    return sum(1 for f in p.rglob("*") if f.is_file()) if p.is_dir() else (1 if p.is_file() else 0)


def multi_program_flags(x):
    """多程序合集（解包写的 unpack.tsv 有 programs 行）手机上只出序号 0 那支：进结论行说清楚，不让玩家以为菜单里另几支也在包里"""
    f = x / "unpack.tsv"
    m = re.search(r"^programs\t(\d+)$", f.read_text(encoding="utf-8"), re.M) if f.is_file() else None
    return [f"【黄】这款是 {m[1]} 支程序的合集，手机上只出第 1 支，另外几支进不去：要全部请用电脑出包"] if m and int(m[1]) > 1 else []


def pick_why(files):
    """source_pick.py 判不出时给玩家的话（它的原话说的是电脑端的文件夹与命令行参数，原文留在本单日志）：点名哪个文件是什么"""
    kind = {"base": "本体", "update": "更新", "dlc": "DLC"}
    each = "；".join(f"{n}：" + ("、".join(sorted({f"{x.get('name') or x['baseId']} 的{kind.get(x['type'], x['type'])}" for x in pk})) or "里面没有游戏") for n, pk in files)
    bases = {x["baseId"]: x for _, pk in files for x in pk if x["type"] == "base"}
    if not bases:
        return f"选的文件里没有游戏本体，要把本体一起选上。{each}"
    if len(bases) > 1:
        return f"一次只能出一款，选的文件里有 {len(bases)} 款游戏的本体，重新只选要出的那款。{each}"
    b = next(iter(bases.values()))
    return f"{b.get('name') or b['baseId']} 是 32 位程序，S2Arm 只支持 64 位的" if b.get("guestIsa") not in (None, "aarch64") else f"认不出这款游戏，原因见出包日志。{each}"


def _v(items, zero_why="", flags=()):
    """段结论（宿主 s2a_opp_verdict 出结论行，格式见 ios/onphone_verdict.h）：items[0] 是主要产物 [名, 数(, 总数)]"""
    return {"items": [list(i) for i in items], "flags": list(flags), "zero_why": zero_why}


class Stages:
    def __init__(self, D, inproc, nat, sub, frac, chk, poll):
        self.D, self.inproc, self.nat, self.sub, self.frac, self.chk = D, inproc, nat, sub, frac, chk
        self.poll = poll   # 原生库回调里用的检查点：暂停时阻塞，取消返回 True（不抛异常：异常穿不过 C 回调）
        self._patch_shell_manifest()

    @staticmethod
    def _patch_shell_manifest():
        from pack.shell import manifest
        manifest.load = lambda m: {"details": json.loads(Path(m).read_text(encoding="utf-8"))["details"]}
        manifest.verify = lambda root, m: manifest.load(m)
        manifest.require = lambda m, want: None

    @staticmethod
    def _paths(req):
        j = Path(req["job"])
        return j, j / "out", j / "tmp"

    def _ctx(self, req):
        try:
            return json.loads((Path(req["job"]) / "ctx.json").read_text(encoding="utf-8"))
        except (OSError, ValueError) as e:
            raise self.D.Red(f"上一段的结果读不出（ctx.json：{e}），从头再出一次") from e

    def identify(self, req):
        D, nat = self.D, self.nat
        # 整单第一段：预编件同源预检放在任何重活之前（D1：不同源要等段 7 跑完翻译编库才报红，白跑几十分钟）
        import shader_build as SB
        SB.prebuilt_env()
        why = SB.preflight_prebuilt()
        if why:
            raise D.Red(why)
        j, out, tmp = self._paths(req)
        (out / "logs").mkdir(parents=True, exist_ok=True)
        shutil.rmtree(tmp, ignore_errors=True)
        tmp.mkdir()
        srcs = req["srcs"]
        for i, src in enumerate(srcs, 1):
            self.sub("读内容清单", 0.8 * (i - 1) / len(srcs), 0.8 * i / len(srcs))
            rc = nat.nx_unpack([req["keys"], "--inspect", src], tmp / f"i{i}.json", tmp / f"i{i}.err")
            if rc:
                raise D.Red(f"读不出 {Path(src).name} 的内容清单：{D.tail(tmp / f'i{i}.err')}")
        (tmp / "idx").write_text("".join(f"{i}\t{src}\n" for i, src in enumerate(srcs, 1)), encoding="utf-8")
        self.sub("选包", 0.8, 1.0)
        rc, o = D.py("pack/source_pick.py", tmp, env={"S2A_WANT_TID": ""})
        if rc:
            raise D.Red(pick_why([(Path(src).name, json.loads((tmp / f"i{i}.json").read_text(encoding="utf-8"))["packages"]) for i, src in enumerate(srcs, 1)]))
        lines = o.splitlines()
        tid, gname, gver, note, sel = lines[0], lines[1], lines[2], lines[3], lines[4:]
        g = next((l.split("\t")[1] for l in (R / "pack/oneclick/titles.tsv").read_text(encoding="utf-8").splitlines()
                  if "\t" in l and l.split("\t")[0] == tid), "t" + tid.lower())
        unused = [Path(s).name for s in srcs if s not in sel]
        D.say(f"  认出：{gname}（{gver}，{tid}，款 {g}）；{note}；选了 {len(srcs)} 个文件、用 {len(sel)} 个" + (f"；不是这款的：{'、'.join(unused)}" if unused else ""))
        ctx = dict(tid=tid, name=gname, version=gver, g=g, sel=[srcs.index(s) for s in sel])   # 存第几个、不存路径：续跑时同一个文件的路径可能变了
        (j / "ctx.json").write_text(json.dumps(ctx, ensure_ascii=False), encoding="utf-8")
        return dict(gid=tid.upper(), name=gname, version=gver, unused=unused, verdict=_v([("选中的包", len(sel))], "pack/source_pick.py 没选出包"))

    def saveid(self, req):
        j, out, tmp = self._paths(req)
        c = self._ctx(req)
        self.sub("存档身份", 0.0, 1.0)
        rc, _ = self.D.py("pack/save_identity.py", "--inspect", tmp, "--title-id", c["tid"], "--output", out / "save-identity.json")
        if rc:
            raise self.D.Red("存档游戏身份生成失败（pack/save_identity.py）")
        return {"verdict": _v([("存档身份文件", _nfiles(out / "save-identity.json"))], "pack/save_identity.py 退 0 但没写 save-identity.json")}

    def unpack(self, req):
        D = self.D
        j, out, _ = self._paths(req)
        c = self._ctx(req)
        x = out / "extract"
        shutil.rmtree(x.with_suffix(".tmp"), ignore_errors=True)
        self.sub("解包", 0.0, 1.0)   # 段内进度由 nx_unpack 写进度文件（解包·资源镜像（MB））
        rc = self.nat.nx_unpack([req["keys"], x.with_suffix(".tmp"), "--aoc-index", f"--title-id={c['tid']}", *(req["srcs"][i] for i in c["sel"])], out / "logs/unpack.log")
        if rc:
            raise D.Red(f"解包失败：{D.tail(out / 'logs/unpack.log')}")
        self.chk()
        shutil.rmtree(x, ignore_errors=True)
        os.replace(x.with_suffix(".tmp"), x)
        D.say("  " + D.tail(out / "logs/unpack.log"))
        return {"verdict": _v([("解出文件", _nfiles(x))], f"nx_unpack 退 0 但 extract 是空的（{D.tail(out / 'logs/unpack.log')}）", multi_program_flags(x))}

    def rewrite(self, req):
        D, inproc = self.D, self.inproc
        j, out, _ = self._paths(req)
        c = self._ctx(req)
        w = out / "root"
        self.sub("播种", 0.0, 0.04)
        D.seed(out / "extract", w)
        real_py, real_rw = D.py, self.nat.rewrite
        state = {"mods": 0, "done": 0}
        lock = threading.Lock()

        def py(script, *a, **k):   # 按脚本名报分步（driver.rewrite 内部各步）
            st = REWRITE_STEPS.get(str(script))
            if st:
                self.sub(*st)
            return real_py(script, *a, **k)

        def rewrite_mod(args, log):   # 各模块改写（多线程）：按完成数推进 40%–86%
            with lock:
                first = not state["mods"]
                if first:
                    state["mods"] = sum(1 for f in (w / "exefs").iterdir() if f.is_file() and re.fullmatch(r"main|sdk|subsdk[0-9]", f.name)) \
                        + (len(list((w / "nroexe").glob("nro*"))) if (w / "nroexe").is_dir() else 0)   # 同 driver.rewrite 的模块清单
            if first:
                self.sub(f"改写各模块（{state['mods']} 个）", 0.40, 0.86)
            rc = real_rw(args, log)
            with lock:
                state["done"] += 1
                f = min(1.0, state["done"] / max(1, state["mods"]))
            self.frac(f)
            return rc

        D.py, self.nat.rewrite = py, rewrite_mod
        try:
            sys.path.append(str(R / "tools")); from pool_workers import cores   # 核数唯一取法（tools/pool_workers.py，随包清单里有；S2A_NCPU 可覆盖）
            log = D.rewrite(self.nat, c["g"], w, cores())
        finally:
            D.py, self.nat.rewrite = real_py, real_rw
        self.sub("能力清单", 0.98, 1.0)
        D.caps(w)
        return {"verdict": _v([("改写模块", state["done"], state["mods"])], "exefs 里没有 main / sdk / subsdk 模块、也没有 NRO，改写一个模块也没跑",
                              [f"【红】随 App 的出包工具缺按款数据表 {d}" for d in D.per_game_missing()]   # 进出包日志的结论行（py.log 里那行玩家诊断不一定看）
                              + [f"{k} {v if type(v) is int else '有' if v else '无'}" for k, v in log["tables"].items()])}

    def kit(self, req):
        D = self.D
        j, out, _ = self._paths(req)
        w, kit = out / "root", out / "kit"
        self.sub("存档身份核进产物根", 0.0, 0.3)
        rc, o = D.py("pack/save_identity.py", "--check", out / "save-identity.json", "--output", w / "save-identity.json", stderr="stdout")
        if rc:
            raise D.Red(f"存档游戏身份校验失败：{o[-200:]}")
        self.sub("取件", 0.3, 1.0)
        sys.path.insert(0, str(R / "pack/jobs"))
        from library import kit_files
        shutil.rmtree(kit, ignore_errors=True)
        files = list(kit_files(w))
        for i, (rel, p) in enumerate(files, 1):
            (kit / rel).parent.mkdir(parents=True, exist_ok=True)
            D.clone(p, kit / rel)
            self.frac(i / max(1, len(files)))
        return {"verdict": _v([("程序件", len(files))], "library.kit_files 从产物根取不出程序件")}

    def profile(self, req):
        """推导临时档（driver.direct_profile）：写 <产物根>/direct-profile/<键> 与 direct_profile.json（仓内有档的款不写）"""
        j, out, _ = self._paths(req)
        self.sub("推导临时档", 0.0, 1.0)
        sel = self.D.direct_profile(out / "root")
        return {"no_shaders": not sel, "verdict": _v([("配置档", 1 if sel else 0)], "没有可用的 NVN 直连配置档（Vulkan / OpenGL 款或配置推导不支持本款，原因见上面一行）：着色器抽取 / 出库跳过")}

    def shaderextract(self, req):
        """着色器抽取（driver.shader_extract）：<产物根>/extract；段内进度与检查点经原生库回调"""
        j, out, _ = self._paths(req)
        c = self._ctx(req)
        self.sub("着色器抽取", 0.0, 1.0)
        rc = self.D.shader_extract(self.nat, out / "root", c["tid"], out / "logs" / "shader_extract.log", self.frac, self.poll)
        if rc == 2:
            raise Cancelled()
        gap = out / "root" / "extract" / "direct_gap.txt"
        gw = gap.read_text(encoding="utf-8", errors="replace").strip().splitlines()[0] if gap.is_file() and gap.stat().st_size else ""
        why = gw or ("本款没有 NVN 配置档可用，不抽" if rc is None else "抽取退 0 但 extract 是空的")
        return {"no_shaders": bool(gw), "verdict": _v([("抽取文件", _nfiles(out / "root" / "extract") - (1 if gw else 0))], why, ["抽取缺口"] if gw else [])}

    def shaderbuild(self, req):
        """着色器出库与预编（driver.shader_build → pack/onphone/shader_build.py）：库容器 + 各表 + 基础管线归档 + 首查预热对，写进产物根 shaders/direct。"""
        j, out, _ = self._paths(req)
        self.sub("着色器出库与预编", 0.0, 1.0)   # 段内进度由 shader_build.py 经宿主钩子写
        phone_pso_sources(self._ctx(req)["tid"])   # 本机真跑记录 + 云端种子进跑局知识快照
        self.D.shader_build(self.nat, out / "root", out)
        r = self.D.shader_build_summary(out / "root", out)   # degrade（走空库的具名原因）交回宿主：完成页黄条 + host.log
        if r.get("degrade"):
            self.D.say(f"【黄】本次没有预编，首次游玩会卡顿：{r['degrade']}")
        return r

    def package(self, req):
        D = self.D
        j, out, _ = self._paths(req)
        c = self._ctx(req)
        self.sub("程序包", 0.0, 1.0)
        shell = Path(req["shell"])
        eng = json.loads(Path(req["engine"]).read_text(encoding="utf-8"))
        (shell / "manifest.json").write_text(json.dumps({"details": {"shellId": eng.get("shellId", ""), "chain": ""}}), encoding="utf-8")
        meta = D.program(c["tid"], out / "kit", shell, out / "package", req["engine"])
        D.say(f"  程序包 {out / 'package'}：{json.dumps(meta, ensure_ascii=False)}")
        return {"verdict": _v([("程序包文件", _nfiles(out / "package"))], "ship_ext.py program 退 0 但 package 是空的")}


if __name__ == "__main__":
    sys.exit(main())
