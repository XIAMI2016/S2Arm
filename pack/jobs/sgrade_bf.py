# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""S 级优化升级补「可读瓦片版」着色器（_bf，#1152）：老包的直连库出自旧翻译器，缺 _bf，片上读取走不了、每帧整张快照（010074F013262000 Mac ④ 70800 次 / GPU 10.37 → 7.70 ms）。

可读瓦片版代数 BF_GEN：翻译器每扩一次 _bf 覆盖面（新包会多出旧包没有的 _bf）就 +1。出包时记进 game.json ios.bfGen / Mac 运行版本 manifest.json bfGen；
低于本引擎的 = 要补。补法 = 按出包同一套阶段（pack/stage_direct_profile.sh → stage_extract.sh → stage_direct.sh → stage_direct_seed.sh → stage_direct_cpso.sh）整份重出直连库，进临时目录：
  翻译缓存键含翻译器指纹，必全未命中、要重翻；Metal 编译缓存按 MSL 内容寻址，没变的着色器多数命中。
  Mac：Mac 运行版本本身就是一份产物根（romfs / exefs / extract / 改写产物都在），克隆成临时产物根重出，新库整份换进运行版本。
  iPhone：从游戏库取材建临时产物根——game.img 标准 RomFS 段（原样 RomFS）+ 追加内容条目 + original-exefs（没有就借同款 Mac 运行版本的 exefs）；
    没有 game.img 时，旧版出包的散文件形态（.pack/romfs/ + index.tsv）同样取材，romfs/ 只做目录链接不拷；
    再没有就整份借同款 Mac 运行版本；都没有 → 「需要原件」（返回 None，调用方点名，不静默）。重出后 overlay(旧库, 新库) 出覆盖层 <库目录>/bf/
    （宿主 graphics/nvn/lib_pack.inc lp_pick 同键同种类先取覆盖层），加进资源包清单；「更新 iPhone」按机上清单只推变了的文件（010074F013262000 约 160 MB），主容器不动不推。"""
from __future__ import annotations

import errno
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import layout
from core import Failure, make_dirs, packed_by

BF_GEN = 1   # 1：#1152（d34f14298）片元自算 NDC→uv、_bf 输出上限 8、容样本掩码成员、认单行块 return
WIN = os.name == "nt"   # Windows 重出走 Windows 出包的直连库那一步（_rebuild_win），Mac 走 bash 阶段脚本链（STAGES）
STAGES = (("direct_profile", ["--require-consumer"]), ("extract", []), ("direct", []), ("direct_seed", []), ("direct_cpso", []))
SEED_MANIFEST = "shaders/direct/pso_manifest.tsv"   # 库目录里的管线种子表（pack/stage_direct_seed.sh 出）：重编时旧的一份并进新表来源（seed_extra）


def stale(gen):
    try:
        return int(gen or 0) < BF_GEN
    except (TypeError, ValueError):
        return True


def lib_dir(direct):
    """shaders/direct 下的库目录 b-<链>（只认一份；没有 / 多份 → None）"""
    ds = [d for d in Path(direct).glob("b-*") if d.is_dir() and not d.name.endswith("-vk") and (d / "lib.idx").is_file()]
    return ds[0] if len(ds) == 1 else None


def _scratch(c, gid):
    import library   # 局部导入：library 也会用到本模块
    return library.scratch_root(c, gid)


def _clone(c, src, dst):
    """产物根形态目录克隆进临时产物根。RomFS 镜像 romfs.std 不交给 clonedir（它跟随软链、克隆不了就整份拷，exFAT 上每次 16 GB）：
    跳过它，再按 pack/share_std.py share 放进去——能克隆就克隆，不能就软链到真实文件并写身份记录（后面各阶段 root_begin 照这条软链走，同 roots.sh）"""
    std = Path(src) / "romfs.std"
    has = std.is_file()
    if std.is_symlink() and not has:
        raise Failure(f"产物根的 romfs.std 是断了的软链（指向 {os.readlink(std)}）：共用解包已被删掉，要重新出包")  # 非玩家句
    r = subprocess.run([sys.executable, "-X", "utf8", str(Path(c.engine) / "tools/clonedir.py"), str(src), str(dst), *(["romfs.std"] if has else [])],
                       capture_output=True, text=True)
    if r.returncode:
        raise Failure("克隆产物根失败：" + (r.stderr.strip().splitlines() or ["无输出"])[-1][:200])  # 非玩家句
    if has:
        layout.share_std(c).share(str(std), str(Path(dst) / "romfs.std"))


def seed_extra(c, gid, old_manifest, work):
    """重编时交种子阶段的额外来源（S2A_PSO_SOURCES_EXTRA）：同出包的 patches.seed_sources，另加两样，重编后的种子表只多不少（12-25 普查：
    「更新这款」后一款开放世界游戏 iPad 52066 → 0 行、另一款 iPhone 10037 → 0，开局边玩边编、长帧）：
    ① 先刷新这款的云端管线种子（patches.pso_refresh）：原先这条路不取，缓存里没有就没有；取不到照常重编（附加来源，不挡更新）
    ② 被换掉的那份库里的种子表 old_manifest（拷进 work 留快照：后台重编期间资源包可能被别的作业换掉）"""
    import patches
    try:
        patches.pso_refresh(c, gid)
    except Exception as e:
        print(f"【黄】{gid} 云端管线种子没刷新，按本机已有的：{type(e).__name__}: {str(e)[:160]}", file=sys.stderr)  # 非玩家句
    keep = None
    if old_manifest and Path(old_manifest).is_file():
        keep = Path(work) / "old-seed" / "pso_manifest.tsv"
        make_dirs(keep.parent)
        shutil.copyfile(old_manifest, keep)
    return patches.seed_sources(c, {"id": gid}, keep)


def rebuild(c, gid, src_root, plat, work, old_manifest=None):
    """src_root（产物根形态的目录）克隆进临时产物根，按出包同一套阶段重出直连库 → 新的 shaders/direct 目录（在 work 里）。
    plat：macos / ios（S2A_PACK_PLAT：Mac 版只出 Mac 库、iPhone 只出 iOS 库）。Windows：_rebuild_win（这台电脑没装 Metal 开发工具 → None）。
    old_manifest：要被换掉的那份库里的种子表（pso_manifest.tsv），并进新种子表的来源（seed_extra）"""
    seed = seed_extra(c, gid, old_manifest, work)
    if WIN:
        new = _rebuild_win(c, gid, src_root, work, seed)
        if new is not None and plat == "ios":
            pipelines(c, gid, new, Path(work) / "pipe")
        return new
    work = Path(work); roots = work / "roots"; make_dirs(roots, exist_ok=False)
    tag = f"{gid}@sgbf"
    _clone(c, src_root, roots / tag)
    for stale_out in ("shaders/direct", ".stage_direct", ".stage_direct_seed", ".stage_direct_cpso"):   # 旧库与它的阶段键不带进来：键对得上会被当成「已是本树」跳过
        p = roots / tag / stale_out
        layout.remove_tree(p) if p.is_dir() else p.unlink(missing_ok=True)
    layout.set_current(c, roots, gid, tag)
    env = c.env()
    # 直连缓存用这款出包时那份（library.direct_cache_dir，同 _rebuild_win）：Metal 编译结果与批成员索引按内容寻址，翻译器改了没变的支整批沿用旧库。
    #   作业层只在出包作业（build / ipa）里给子进程设它，「更新这款」/ 推送时补库的作业拿不到，direct_lib 落回工具缓存下的默认位置；
    #   游戏放外接盘时出包用的是游戏文件夹里的 direct-cache/，更新时一支都命中不了、整份重编（11-21）
    import library
    env.update(S2A_ROOTS=str(roots), S2A_ROOTS_SHARED=str(work / "never-shared"), S2A_ROOTS_PRIV=str(work / "roots-private"), S2A_PACK_PLAT=plat,
               S2A_DIRECT_CACHE=str(library.direct_cache_dir(c, gid)))
    if plat == "ios":
        # 随包管线（计算 / 基础）的目标设备，同出包（ipa.pso_targets：连着 / 配对过的那几台，都没有 = 常见机型表）。作业层 c.env() 清掉了全部 S2A_* 变量，
        #   发版引擎又不带我方真机表：不补这一项，direct_cpso 推不出目标架构只打黄、新库没有 pipelines.ios*，换进资源包后连原先那份也一起没了（12-06 读码 + 实测 archs.py 退 2）
        import ipa
        for k, v in ipa.pso_env(ipa.pso_targets(c, None)[0]).items():
            env.setdefault(k, v)
    # 管线种子的额外来源（seed_extra：同出包的 patches.seed_sources + 刷新的云端种子 + 旧种子表，交 S2A_PSO_SOURCES_EXTRA）：原先只有出包作业经
    #   patches 设它，重编时种子阶段没有来源、出空表，随包基础管线只剩配对表那部分（12-06 一款开放世界游戏：种子 28129 行 → 0，基础管线 13403 → 12708 对）
    if seed:
        env.setdefault("S2A_PSO_SOURCES_EXTRA", seed)
    logs = Path(c.logs) / c.task; make_dirs(logs)
    # 步与步之间报「已完成几步 / 共几步」（D-QPGF，Mac 0.6.4：更新这款重编着色器 247 秒停在第一步、done / total 一直空，按钮一直「更新中 0%」）：
    #   没有分段计划的作业按本段计数插值整单进度（pack/jobs/overall.py），只增不减；步内工具自己写的 S2A_PROGRESS 计数照常上报
    n = len(STAGES)
    for i, (st, extra) in enumerate(STAGES):
        c.emit("progress", done=i, total=n)
        c.run(["bash", Path(c.engine) / f"pack/stage_{st}.sh", gid, *extra], logs / f"sgbf_{st}.log", env)
    c.emit("progress", done=n, total=n)
    cur = layout.current_root(c, roots / (gid + layout.CURRENT))
    new = cur / "shaders/direct" if cur is not None else None
    if new is None or not (new / "keys.tsv").is_file() or lib_dir(new) is None:
        raise Failure("重出的直连着色器库不完整")  # 非玩家句
    return new


STALL_S = 900   # 「更新这款」重编这条路的无进展上限（秒）：比里面各步自己的 600 秒长，里面的先判、说得更细


def _watched(c, limit, watch, cmd):
    """命令外面套无进展看门狗（tools/nostall.py）：CPU、磁盘读写、输出都不动满 limit 秒就停掉整棵进程树、退 124，日志里写明停的时候还有哪些进程"""
    return [sys.executable, "-X", "utf8", str(Path(c.engine) / "tools/nostall.py"), *(x for w in watch for x in ("--watch", str(w))), str(limit), "--", *map(str, cmd)]


def _stalled(paths):
    """这几份日志里看门狗写的那句（【红】无进展看门狗：…）；没有 → None"""
    for p in paths:
        try:
            got = [ln.strip() for ln in Path(p).read_text(encoding="utf-8", errors="replace").splitlines() if "【红】无进展看门狗：" in ln]   # 非玩家句：在日志里找看门狗那行用的标记
        except OSError:
            continue
        if got:
            return got[-1]
    return None


def _win_profile(c, root):
    """Windows 重出前的配置档，同 pack/stage_direct_profile.sh（Mac 每次重出也重跑这一段）：Vulkan / OpenGL 款不用 NVN 配置档；
    零配置推导的款写进产物根 direct-profile/<键>/ 与 direct_profile.json（direct() 按它取 DM_GAMES_DIR），手写档的款不写；最后 --selected 核一遍"""
    eng, root = Path(c.engine), Path(root)
    def py(*args):
        for left in (1, 0):   # 卡住（退 124）：停掉、再试一次，第二次还卡就报是哪一步
            r = subprocess.run(_watched(c, STALL_S, (), [sys.executable, "-X", "utf8", *map(str, args)]), cwd=eng, env=c.env(), capture_output=True, text=True, encoding="utf-8", errors="replace")
            if r.returncode != 124 or not left:
                break
            c.emit("message", f"读着色器配置档（{Path(str(args[0])).name}）卡住了，已停掉，自动再试一次")  # 非玩家句
        if r.returncode:
            raise Failure(f"着色器配置档没准备好（{Path(str(args[0])).name} 退出 {r.returncode}）：" + ((r.stderr or r.stdout).strip().splitlines() or ["无输出"])[-1][:200])  # 非玩家句
        return r.stdout
    api = py(eng / "graphics/nvn/tools/gfx_api.py", root / "exefs").split("\t", 1)[0].strip()
    if api in ("vulkan", "gl"):
        return
    meta = json.loads(py(eng / "pack/direct_profile_stage.py", root, "--key"))
    if meta.get("source") == "generated":
        d = json.loads(py(eng / "pack/direct_profile_stage.py", root, "--out", root / "direct-profile" / meta["key"]))
        d["profile"] = Path(d["profile"]).resolve().relative_to(root.resolve()).as_posix()
        d["DM_GAMES_DIR"] = Path(d["profile"]).parent.as_posix()
        (root / "direct_profile.json").write_text(json.dumps(d, ensure_ascii=False, sort_keys=True) + "\n", encoding="utf-8")
    py(eng / "pack/direct_profile_stage.py", root, "--selected")


# 随包管线（计算 + 基础）：同一键出包那一步（oneclick_win.cpso），写进直连库目录的 pipelines.ios<大版本>/
PIPELINES = """import sys
from pathlib import Path
from pack.orch import oneclick_win as ow
work = Path(sys.argv[1])
ow.work_temp(work)
ow.cpso(ow.Run(work), Path(sys.argv[2]), ow.cores(), sys.argv[3])
"""


def pipelines(c, gid, direct, work):
    """给直连库目录 direct 出 iPhone 的随包管线，目标设备同出包（ipa.pso_targets）→ 出了哪几份（pipelines.ios<大版本> 目录名）。出不了不抛错（首次遇到的画面现编，同出包）。
    12-13：Windows 上「更新这款」重编着色器库那条路原先没有这一步，换上的新库不带随包管线，原来那份也一起没了"""
    import ipa, library
    direct, work = Path(direct), Path(work); make_dirs(work)
    env = c.env()
    env.update(S2A_PACK_PLAT="ios", S2A_TARGET="ios", S2A_PY=sys.executable, S2A_DIRECT_CACHE=str(library.direct_cache_dir(c, gid)))
    for k, v in ipa.pso_env(ipa.pso_targets(c, None)[0]).items():
        env.setdefault(k, v)
    logs = Path(c.logs) / c.task; make_dirs(logs)
    try:
        c.run([sys.executable, "-X", "utf8", "-c", PIPELINES, str(work), str(direct), gid.upper()], logs / "sgbf_pipelines.log", env, cwd=c.engine)
    except Failure as e:
        c.emit("message", f"{gid}：随包管线这次没出：{e}")  # 非玩家句
    return sorted(p.name for p in direct.glob("pipelines*") if any(p.glob("p*.mtl4archive*")))


# WIN_DIRECT 先调 ow.work_temp(work)：编库临时文件（dsh_batch 的 spill / side，大款几十 GB）跟工作目录走、不落系统盘 %TEMP%（#2590：只有一键出包的 main 设过，「更新这款」这条入口漏了）
# 再过一键出包解包后同样的两道（oneclick_win main：host_decoder_gate / glslc_gate）：要游戏自带解码器（Oodle / LZ5）的款设 DM_OODLE_HOST / DM_OODLE_MODULES，
#   运行时 GLSLC 款设 DM_GLSLC_HOST。#502 D-5TDG：「更新这款」这条入口原先没有这两道，Oodle 压缩的 Unreal 款抽取 1 秒退 3、出空库、沿用旧库，「建议更新」点完还在
WIN_DIRECT = """import os, sys
from pathlib import Path
from pack.orch import oneclick_win as ow
root, work, tid = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
ow.work_temp(work)
run = ow.Run(work)
ow.host_decoder_gate(run, root); ow.glslc_gate(run, root)
out = ow.direct(run, root, "ios", os.cpu_count() or 4, tid)
(work / "direct_result.txt").write_text(str(out) if out else "", encoding="utf-8")
"""


def _rebuild_win(c, gid, src_root, work, seed=None):
    """Windows 重出直连库：同 Windows 出 iOS 包的直连库那一步（oneclick_win.direct：原生 Python 跑 graphics/tools/direct/direct_lib.py，没有现成抽取就当场抽，
    Metal for Windows 编）。照出包作业那样另起进程、用作业层的环境（c.env：随包预编件 S2A_PREBUILT_TOOLS 等；作业进程自己的环境里没有）＋ iOS 平台。
    输入是 ios_inputs 建的产物根形态目录（临时目录，就地补配置档）。直连缓存用这款出包时那份（library.direct_cache_dir：Metal 编译结果按内容寻址，
    没变的着色器多数命中）。→ 新的 shaders/direct 目录；这台电脑没装 Metal 开发工具 → None（同 Windows 出包：不带着色器库）"""
    import library
    root, work = Path(src_root), Path(work) / "win"
    def clean():
        for p in (root / "shaders/direct", root / "extract", work):   # 旧库 / 旧抽取不带进来：按本引擎重抽重翻；work：上一次卡住留下的半截
            layout.remove_tree(p) if p.is_dir() else p.unlink(missing_ok=True)
        make_dirs(work)
    clean()
    _win_profile(c, root)
    env = c.env()
    env.update(S2A_PACK_PLAT="ios", S2A_TARGET="ios", S2A_PY=sys.executable, S2A_DIRECT_CACHE=str(library.direct_cache_dir(c, gid)))
    if seed:   # 管线种子额外来源（seed_extra）：同 Mac 重编；原先这条路不设，Windows「更新这款」重编出的种子表只有本机 pso_seed/ 那份
        env["S2A_PSO_SOURCES_EXTRA"] = seed
    logs = Path(c.logs) / c.task; make_dirs(logs)
    cmd = _watched(c, STALL_S, (work, work / "direct_lib.log", root), [sys.executable, "-X", "utf8", "-c", WIN_DIRECT, root, work, gid.upper()])
    def go(log):
        c.run(cmd, logs / log, env, cwd=c.engine, on_line=__import__("milestones").ShaderNotes(c))
    try:
        try:
            go("sgbf_win_direct.log")
        except Failure:
            # 12-14 #3170：一位玩家「更新这款」卡了近 2 小时，自己重启几次才好。卡住的停掉后自动再来一次（编好的在直连缓存里，不从头编）；别的失败照旧上抛
            why = _stalled((work / "direct_lib.log", logs / "sgbf_win_direct.log"))
            if not why:
                raise
            for p in sorted(work.glob("*.log")):   # 第一次停在哪的日志另留一份，不被第二次盖掉
                shutil.copyfile(p, logs / f"sgbf_stalled_{p.name}")
            c.emit("message", f"{gid}：重编着色器卡住了，已停掉，自动再试一次。{why}")  # 非玩家句
            clean()
            go("sgbf_win_direct_retry.log")
    finally:
        # D-Z2VA：直连库那一步的日志（direct_lib.log 等，oneclick_win.Run.sh 写在工作目录下）随临时目录删掉、诊断包里没有，定不了崩因：拷进本任务日志目录。
        #   #502 D-5TDG：成功路径也拷——重编出空库、沿用旧库时，空库原因（抽取日志末行「直连库失败：…」）只在这些日志里，原先诊断包看不到
        keep = logs / "win-direct"
        for p in sorted(work.glob("*.log")):
            if p.is_file() and p.stat().st_size <= 8 << 20:
                keep.mkdir(exist_ok=True)
                shutil.copyfile(p, keep / p.name)
    got = (work / "direct_result.txt").read_text(encoding="utf-8").strip() if (work / "direct_result.txt").is_file() else None
    if got is None:
        raise Failure("重出直连着色器库的进程没交回结果")  # 非玩家句
    if not got:
        return None
    out = Path(got)
    if not (out / "keys.tsv").is_file() or lib_dir(out) is None:
        raise Failure("重出的直连着色器库不完整")  # 非玩家句
    return out


# ---- Mac ----

def mac_due(c, gid, manifest, runtime):
    """Mac 运行版本（runtime 目录、清单 manifest）的直连库要不要重出（「建议更新」里 Mac 那份的原因都要能被它消掉，同 rechain_ios 对 iPhone 那份）：
    _bf 代数旧 / 库内容代数（host_update.LIB_GEN）旧 / 现场翻译过库里没有的着色器且库是旧版启动器出的（shaderMiss）/
    有之后的翻译器修复要补（xlateFix，清单 mac 那一档）"""
    import host_update
    return stale(manifest.get("bfGen")) or host_update.lib_stale(manifest.get("libGen")) \
        or (host_update.built_older(c, manifest.get("builtBy")) and host_update.shader_misses(c, gid)["mac"] > 0) \
        or host_update.mac_xlate_fix(c, gid, manifest, runtime)


def gfx_api(c, root):
    """这款主画面用哪种图形接口（出包分流的唯一判法 graphics/nvn/tools/gfx_api.py，看 <root>/exefs）→ nvn / vulkan / gl / arm32 / unknown。
    判不了（脚本出错、没有 exefs）→ unknown：调用方照旧按 NVN 走，不猜"""
    try:
        r = subprocess.run([sys.executable, "-X", "utf8", str(Path(c.engine) / "graphics/nvn/tools/gfx_api.py"), str(Path(root) / "exefs")],
                           capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120)
    except (OSError, subprocess.SubprocessError):
        return "unknown"
    return (r.stdout.split("\t", 1)[0].strip() or "unknown") if r.returncode in (0, 3) else "unknown"


def upgrade_mac(c, gid, runtime, hold=None):
    """Mac 运行版本补 _bf / 库内容代数：整份重出直连库换进运行版本（运行版本自带全部输入，不用原件）→ True = 换了。不用重出（mac_due）/ 这次放弃 → False。
    11-21：原先只看、只写 bfGen，库内容代数（libGen）旧的 Mac 那份重出不了、也不记，「建议更新」点了永远消不掉；现在三项（mac_due）都认，换完记本版 libGen / builtBy
    hold（同 rewrite_refresh.refresh_mac）：重出只读运行版本、在锁外做；换库与改清单前进 hold()，它 yield False（玩家正在开始游戏）就整款放弃、
      不记代数，下次再补。不给 hold = 调用方已持锁"""
    import tempfile
    from core import read
    runtime = Path(runtime)
    manifest = read(runtime / "manifest.json", {})
    if not isinstance(manifest.get("files"), dict) or not mac_due(c, gid, manifest, runtime):
        return False
    if not (runtime / "shaders/direct/keys.tsv").is_file() or not _has_romfs(runtime):
        return False   # 不是直连包 / 没有 RomFS：没有可补的
    if gfx_api(c, runtime) in ("vulkan", "gl"):
        # D-RAKK（mac/0.6.5，0100CD801CE5E000）：Vulkan / OpenGL 款没有 NVN Metal 直连库（运行版本里只有空的直连目录），重出必然「不完整」，
        #   原先每点一次「更新这款」整单失败、「建议更新」永远消不掉。不重出，记本版代数（库本来就没有可补的），判定随之消掉（同 iPhone 那份 ios_direct_lib）
        import contextlib, host_update
        from core import atomic
        with (hold() if hold else contextlib.nullcontext(True)) as free:
            if free:
                atomic(runtime / "manifest.json", dict(read(runtime / "manifest.json", {}), bfGen=BF_GEN, libGen=host_update.LIB_GEN, builtBy=host_update.built_by(c)))
        return False
    c.emit("message", "正在给这款重出着色器库（补上片上读取用的着色器，资源不动；首次要几分钟到几十分钟）")
    # 运行版本的 RomFS 是 game.img（0.6.0 一款一份资源，pack/jobs/onerom.py）：重出要产物根形态的 romfs.std，同 iPhone 那条（ios_inputs）从 RomFS 段拷出一份，补完删掉
    std = runtime / "romfs.std"
    made = not _std_or_dir(runtime) and (runtime / "game.img").is_file()
    if made:
        h = _img(c).header(str(runtime / "game.img"))
        with open(runtime / "game.img", "rb") as f:
            _copy_range(f, h["romfs"][0], h["romfs"][1], std)
    try:
        with tempfile.TemporaryDirectory(dir=_scratch(c, gid)) as tmp:
            return _upgrade_mac(c, gid, runtime, hold, Path(tmp))
    finally:
        if made:
            std.unlink(missing_ok=True)


def _upgrade_mac(c, gid, runtime, hold, tmp):
    """upgrade_mac 的重出与换库（tmp：重出用的临时目录）"""
    import contextlib
    from core import atomic, read
    new = rebuild(c, gid, runtime, "macos", tmp, old_manifest=runtime / SEED_MANIFEST)
    stage = runtime / "shaders/direct.sgbf"; old = runtime / "shaders/direct.sgbf-old"
    for p in (stage, old):
        shutil.rmtree(p, ignore_errors=True)
    shutil.copytree(new, stage, copy_function=_clone_file)
    with (hold() if hold else contextlib.nullcontext(True)) as free:
        if not free:
            shutil.rmtree(stage, ignore_errors=True)
            return False
        manifest = read(runtime / "manifest.json", {})   # 锁里再读一次：重出期间别的作业可能改过清单（refresh_mac 补程序）
        os.replace(runtime / "shaders/direct", old)
        try:
            os.replace(stage, runtime / "shaders/direct")
        except OSError:
            os.replace(old, runtime / "shaders/direct")   # 换不上：旧库原样回位
            raise
        files = {k: v for k, v in manifest["files"].items() if not k.startswith("shaders/direct/")}
        for rel, size in _lib_files(runtime):
            files[rel] = [size, ""]   # 同 build.snapshot：只记大小
        import host_update
        manifest = {k: v for k, v in manifest.items() if k != "xlateFp"}   # 出这份新库的翻译器指纹：读得到才记，旧值不留（同 iPhone 那份）
        atomic(runtime / "manifest.json", dict(manifest, files=files, bfGen=BF_GEN, libGen=host_update.LIB_GEN, builtBy=host_update.built_by(c),
                                               **host_update.xfp_mark(runtime / "shaders/direct")))
    shutil.rmtree(old, ignore_errors=True)
    return True


def _lib_files(runtime):
    """运行版本里直连库目录的文件 → [(相对运行版本的路径, 字节)]（单列一个函数，只看库目录）"""
    base = Path(runtime)
    return [(p.relative_to(base).as_posix(), p.stat().st_size) for p in sorted((base / "shaders/direct").rglob("*")) if p.is_file()]


def _clone_file(src, dst):
    """同卷 APFS 克隆（不占新空间），不行就普通拷贝"""
    if sys.platform == "darwin":
        import ctypes
        libc = ctypes.CDLL("libc.dylib", use_errno=True)
        if libc.clonefile(os.fsencode(src), os.fsencode(dst), 0) == 0:
            return dst
    return shutil.copy2(src, dst)


# ---- iPhone ----

def ios_inputs(c, gid, work):
    """iPhone 款的重出原料 → (产物根形态目录, 来处 game.img / romfs / mac) 或 (None, 'none')。见文件头的取材顺序"""
    import sgrade
    img = _img(c)
    pack, kit = layout.ios_pack(c, gid), layout.ios_kit(c, gid)
    mac = layout.image_mac(c, gid, create=False)
    exefs = sgrade.saved_program(c, gid) or ((mac / "exefs") if (mac / "exefs/main").is_file() and (mac / "exefs/main.npdm").is_file() else None)
    gimg = pack / "game.img"
    if img.img_exists(str(gimg)) and exefs is not None:   # 真 game.img，或收资源包时只写的虚拟描述 game.img.v（pack/img.py VIRTUAL）
        root = Path(work) / "src"
        h = img.header(str(gimg))
        make_dirs(root, exist_ok=False)
        src, _ = img.romfs_source(str(gimg))
        with img.open_img(str(gimg)) as f:
            # 标准 RomFS 段原样拷成产物根的镜像 romfs.std（段内偏移相对段首，拷出来就是独立的标准 RomFS），不再展开成几十万个散文件；
            #   虚拟 IMG 的 RomFS 段本来就是一个独立的 romfs.std：同卷克隆过来，不拷；克隆不了（exFAT）就软链并写身份记录（pack/share_std.py），同样不拷
            if h["romfs"][1] and src != str(gimg):
                _clone_file(src, root / "romfs.std") if WIN else layout.share_std(c).share(src, str(root / "romfs.std"))   # Windows 建软链要权限：照旧
            elif h["romfs"][1]:
                _copy_range(f, h["romfs"][0], h["romfs"][1], root / "romfs.std")
            else:
                (root / "romfs").mkdir()
            for rel, off, size in img.entries(str(gimg)):   # 追加内容等其余条目（aoc/… 与 aoc.tsv）原样放回产物根
                if rel.startswith("aoc/") or rel == "aoc.tsv":
                    _copy_range(f, off, size, root / rel)
        shutil.copytree(exefs, root / "exefs")
        for d in ("ctl", "systemdata"):
            if (pack / d).is_dir():
                shutil.copytree(pack / d, root / d)
        for p in kit.iterdir():   # 配置推导的输入与改写产物（运行时 GLSLC 款抽取要读 main.fixups.tsv）
            if p.is_file() and (p.name.startswith("direct") or p.suffix in (".tsv", ".bin")):
                shutil.copyfile(p, root / p.name)
        if (kit / "direct-profile").is_dir():
            shutil.copytree(kit / "direct-profile", root / "direct-profile")
        return root, "game.img"
    if (pack / "romfs").is_dir() and (pack / "index.tsv").is_file() and exefs is not None:
        # 旧版出包（约 11-20 前）留下的散文件形态：.pack/romfs/ 原目录树 + index.tsv（#1961：被当成「没原料」，误报「游戏文件不在了」）。
        # romfs/ 有几 GB：只做目录链接、不拷；重出各阶段只读 romfs/，临时目录删掉时 rmtree 只删链接、不进原目录
        root = Path(work) / "src"
        make_dirs(root, exist_ok=False)
        _link_dir(pack / "romfs", root / "romfs")
        if (pack / "aoc").is_dir():
            _link_dir(pack / "aoc", root / "aoc")
        if (pack / "aoc.tsv").is_file():
            shutil.copyfile(pack / "aoc.tsv", root / "aoc.tsv")
        shutil.copytree(exefs, root / "exefs")
        for d in ("ctl", "systemdata"):
            if (pack / d).is_dir():
                shutil.copytree(pack / d, root / d)
        for p in kit.iterdir() if kit.is_dir() else ():
            if p.is_file() and (p.name.startswith("direct") or p.suffix in (".tsv", ".bin")):
                shutil.copyfile(p, root / p.name)
        if (kit / "direct-profile").is_dir():
            shutil.copytree(kit / "direct-profile", root / "direct-profile")
        return root, "romfs"
    if _has_romfs(mac) and (mac / "exefs/main").is_file():
        return mac, "mac"
    return None, "none"


def _link_dir(src, dst):
    """只读引用一个大目录：符号链接；Windows 没有建符号链接的权限时退成目录联接（junction，不要权限，rmtree 同样只删联接）"""
    try:
        os.symlink(src, dst, target_is_directory=True)
    except OSError:
        if not WIN:
            raise
        import _winapi
        _winapi.CreateJunction(str(src), str(dst))


def _mount_of(path):
    p = os.path.realpath(path)
    while not os.path.ismount(p) and os.path.dirname(p) != p:
        p = os.path.dirname(p)
    return p


def _copy_range(f, off, size, dst):
    """game.img 里的一段拷成独立文件。不预检空间（不许堵门：物理上做得下就做）；写满了当场报缺多少、哪块盘、哪个文件，并删掉写了一半的文件。
    12-15：一款 16 GB RomFS 的游戏在 exFAT 上「更新 iPhone 程序」这里写满，原先只有英文原句、半截文件留在盘上"""
    make_dirs(dst.parent)
    f.seek(off)
    left = size
    try:
        with open(dst, "wb") as g:
            while left:
                b = f.read(min(left, 1 << 22))
                if not b:
                    raise Failure(f"game.img 截短：{dst.name} 少 {left} 字节")  # 非玩家句
                g.write(b); left -= len(b)
    except BaseException as e:
        Path(dst).unlink(missing_ok=True)   # 写了一半的文件一律删掉：盘满、截短、被取消都不留半截
        if isinstance(e, OSError) and e.errno in (errno.ENOSPC, errno.EDQUOT):
            disk = _mount_of(dst.parent)
            free = shutil.disk_usage(dst.parent).free
            raise Failure(f"磁盘空间不足：把游戏资源拷成 {dst.name}（共 {size / 1e9:.1f} GB）时写满了，还差约 {left / 1e9:.1f} GB。"
                          f"所在的盘是 {disk}，现在剩 {free / 1e9:.1f} GB（写了一半的文件已删掉）。腾出空间后重试即可。",
                          code="disk_full", internal=f"_copy_range ENOSPC {dst} size={size} left={left} free={free}") from e
        raise


def _img(c):
    """pack/img.py（不在作业层目录里；作业层别处起子进程调它，这里要读它的格式函数 header / entries / std_files）"""
    import importlib.util
    spec = importlib.util.spec_from_file_location("s2a_pack_img", Path(c.engine) / "pack/img.py")
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
    return m


def _std_or_dir(root):
    """产物根形态的 RomFS：散文件目录 romfs/，或镜像 romfs.std（标准 RomFS，与 romfs/ 同级）"""
    return (Path(root) / "romfs").is_dir() or (Path(root) / "romfs.std").is_file()


def _has_romfs(root):
    """目录有 RomFS：产物根形态（_std_or_dir），或 Mac 运行版本的 game.img（0.6.0 一款一份资源，用时拷出 RomFS 段）。
    romfs.std 是断了的软链（共用解包被删）→ 报红点名，不当「没有 RomFS」悄悄跳过"""
    std = Path(root) / "romfs.std"
    if std.is_symlink() and not std.is_file():
        raise Failure(f"{std} 是断了的软链（指向 {os.readlink(std)}）：共用解包已被删掉，要重新出包")  # 非玩家句
    return _std_or_dir(root) or (Path(root) / "game.img").is_file()


def overlay(c, old_lib, new_lib, out):
    """dsh_batch --libpack overlay：只收旧库缺的 _bf 与配套反射 → True = 出了覆盖层（out 目录）；没有要补的 → False"""
    r = subprocess.run([sys.executable, "-X", "utf8", str(Path(c.engine) / "translator/dsh_batch.py"), "--libpack", "overlay", str(old_lib), str(new_lib), str(out)],
                       cwd=c.engine, env=c.env(), capture_output=True, text=True)
    if r.returncode:
        raise Failure("生成着色器覆盖层失败：" + ((r.stderr or r.stdout).strip().splitlines() or ["无输出"])[-1][:200])  # 非玩家句
    return Path(out).is_dir()


def add_to_pack(pack, prefix, rels):
    """资源包清单（pack/pack.py 格式：index.tsv 路径 / 字节 / SHA-256，manifest.json index_sha256）里 prefix 下的旧行换成 rels 这些文件，重写清单 → 新 index_sha256"""
    pack = Path(pack)
    rows = [l.split("\t") for l in (pack / "index.tsv").read_text(encoding="utf-8").splitlines() if l]
    keep = [r for r in rows if not r[0].startswith(prefix)]
    for rel in rels:
        p = pack / rel; h = hashlib.sha256()
        with open(p, "rb") as f:
            for b in iter(lambda: f.read(1 << 22), b""):
                h.update(b)
        keep.append([rel, str(p.stat().st_size), h.hexdigest()])
    ix = "".join("\t".join(r) + "\n" for r in keep)
    (pack / "index.tsv.tmp").write_text(ix, encoding="utf-8", newline="\n"); os.replace(pack / "index.tsv.tmp", pack / "index.tsv")
    m = json.loads((pack / "manifest.json").read_text(encoding="utf-8"))
    m.update(files=len(keep), total=sum(int(r[1]) for r in keep), index_sha256=hashlib.sha256(ix.encode()).hexdigest())
    (pack / "manifest.json.tmp").write_text(json.dumps(m, indent=1), encoding="utf-8"); os.replace(pack / "manifest.json.tmp", pack / "manifest.json")
    return m["index_sha256"]


def upgrade_ios(c, gid):
    """iPhone 款补 _bf → 'skip'（代数已是本引擎的）| 'unavailable'（取不到原料：要原件）| 'none'（重出后没有要补的）| 'updated'（覆盖层已进资源包）"""
    import tempfile
    side = layout.game_info(c, gid).get("ios") or {}
    if not stale(side.get("bfGen")):
        return "skip"
    pack = layout.ios_pack(c, gid)
    old = lib_dir(pack / "shaders/direct")
    if old is None:
        return "skip"   # 不是直连包
    with tempfile.TemporaryDirectory(dir=_scratch(c, gid)) as tmp:
        src, where = ios_inputs(c, gid, Path(tmp))
        if src is None:
            return "unavailable"
        c.emit("message", f"{gid}：正在重出着色器库补上片上读取用的着色器（原料取自 {where}；首次要几分钟到几十分钟，资源只推新增的）")  # 非玩家句
        new = rebuild(c, gid, src, "ios", Path(tmp) / "w", old_manifest=Path(pack) / SEED_MANIFEST)
        if new is None:   # Windows 没装 Metal 开发工具：这次不补、不记代数，装好后下次再补（调用方接住 Failure 照常装机）
            raise Failure("这台电脑没装 Metal 开发工具，片上读取用的着色器这次没补上")  # 非玩家句
        nl = lib_dir(new)
        if nl is None:
            raise Failure(f"重出着色器库没产出库目录（资源包里是 {old.name}）")  # 非玩家句
        if nl.name != old.name:   # 维护者 11-17：校验不过不再整个拒绝——只影响这款，黄字说清后照常补
            c.diagnostic(f"重出的库链版本 {nl.name} 与资源包 {old.name} 不同，照常补上；这款游戏里画面出问题时重新出包", code="job_failed", severity="warning")  # 非玩家句
        out = Path(tmp) / "bf"
        got = overlay(c, old, nl, out)
        dst = old / "bf"
        shutil.rmtree(dst, ignore_errors=True)
        rels = []
        if got:
            shutil.copytree(out, dst)
            rels = [p.relative_to(pack).as_posix() for p in sorted(dst.rglob("*")) if p.is_file()]
        pid = add_to_pack(pack, dst.relative_to(pack).as_posix() + "/", rels)
    layout.update_info(c, gid, ios={**side, "bfGen": BF_GEN, "pack": pid})
    return "updated" if rels else "none"


# 只有这几条原因时，资源包里现有的库照样能开局：手机按库目录 b-<链> 找库（graphics/nvn/gfx/nvn/nvn_mtl.m g_msl_dir），包内库的翻译器指纹和本版不同照常加载
#   （指纹只挡设备上的兜底目录 fb_json_current；旧翻译器出的计算核另由 cps_retrans 后台重译）。链号变了（shader）库目录对不上、
#   库代数旧了（libGen）缺设备要用的内容：这两条推旧库开不了局或画面错，照旧推前重编
BG_REASONS = frozenset(("xlateFix", "shaderMiss", "shaderGap", "basePipelines"))
CACHE = "direct-lib-cache"   # 私有目录下：<游戏号>/key + <游戏号>/direct/（重编出的 shaders/direct），每款只留最近一份


def _cache_dir(c, gid):
    return Path(c.private) / CACHE / gid.upper()


def engine_lib_id(c, gid):
    """本引擎会给这款出什么样的库：印章那三项（translator/dmsh_chain.py：翻译器指纹 tree_xfp、工具锁摘要 lock_fp、这款配置的输入摘要 inputs，
    同 stamp_mismatch 认「这份库是谁出的」）。按款的配置跑引擎里的 dmsh_chain（约 1 秒）；没有这款的配置 → 输入记 -；算不出 → None（不进缓存，照常重编）"""
    code = ("import sys; sys.path.insert(0, sys.argv[1]); import dmsh_chain as d\n"
            "try: i = d.inputs(d.load_game())\n"
            "except SystemExit: i = '-'\n"
            "print(d.tree_xfp(), d.lock_fp(), i)")
    try:
        r = subprocess.run([sys.executable, "-I", "-X", "utf8", "-B", "-c", code, str(Path(c.engine) / "translator")], capture_output=True, text=True,
                           env=dict(c.env(), DM_GAME=gid.upper()), timeout=120)
    except (OSError, subprocess.SubprocessError):
        return None
    out = r.stdout.split()
    return " ".join(out) if r.returncode == 0 and len(out) == 3 else None


def cache_key(c, gid, direct, want):
    """重编结果的键：同链同代数、引擎出库的印章三项相同（engine_lib_id）、同一份原库（印章 inputs.tsv + 键表 keys.tsv，认游戏内容）重编出的库相同。
    印章三项只管「怎么翻」，管不到「抽全了没有」：抽没抽全由 extract_complete 在存、取两头各核一遍，不进键（完整的库换一版启动器照用，不重编）。
    不认提交号：换一棵引擎树、翻译器与配置没动，缓存照用（测试链每局一棵树）。引擎三项算不出 → None"""
    import host_update
    eid = engine_lib_id(c, gid)
    if eid is None:
        return None
    h = hashlib.sha256(json.dumps([gid.upper(), eid, (want or {}).get("dmshChain"), host_update.LIB_GEN, BF_GEN, *(["pipelines"] if WIN else [])]).encode())   # Windows：12-13 之前重编的不带随包管线，不再用
    lib = lib_dir(direct)
    for p in ((lib / "inputs.tsv") if lib else None, Path(direct) / "keys.tsv"):
        h.update(b"\0" + (p.read_bytes() if p is not None and p.is_file() else b""))
    return h.hexdigest()[:32]


def extract_complete(direct):
    """这份重编结果是不是抽全了着色器的（随库 direct_lib.json）。没抽全的不进缓存、缓存里已有的不认，照常重编：
    12-14 实测，0.8.2 在 Windows 上丢一路抽取、重编出的残缺库进了缓存，0.8.3 算出同一个键直接换上，应有 115 支仍是 3 支，记成本版后再也不提示。
    离线 0 支（运行时现编空库）、读不到计数 = 没抽全。0.8.4 起出库时写明漏了几处（extract_lost）；更早的没有这一项，按 S2Arm 抽取 0 支认那一路整步作废
      （真的本来就 0 支的款会多重编一次，重编出的带 extract_lost，之后照用）"""
    direct = Path(direct)
    if (direct / "runtime_only.txt").is_file():
        return False
    try:
        j = json.loads((direct / "direct_lib.json").read_text(encoding="utf-8"))
        return j["built"] > 0 and (j["extract_lost"] == 0 if "extract_lost" in j else j["merge"]["s2arm"] > 0)
    except (OSError, ValueError, KeyError, TypeError):
        return False


def _cache_get(c, gid, key):
    d = _cache_dir(c, gid)
    try:
        return d / "direct" if (d / "key").read_text(encoding="utf-8").strip() == key and lib_dir(d / "direct") and extract_complete(d / "direct") else None
    except OSError:
        return None


def _cache_put(c, gid, key, new):
    """新库目录 new 挪进缓存（同卷改名、跨卷拷）→ 缓存里的库目录；这款原有的一份换掉"""
    d = _cache_dir(c, gid); tmp, old = d.with_name(d.name + ".new"), d.with_name(d.name + ".old")
    for p in (tmp, old):
        shutil.rmtree(p, ignore_errors=True)
    make_dirs(tmp)
    shutil.move(str(new), str(tmp / "direct"))
    (tmp / "key").write_text(key, encoding="utf-8")
    if d.exists():
        os.replace(d, old)
    os.replace(tmp, d)
    shutil.rmtree(old, ignore_errors=True)
    return d / "direct"


def _metal_here(c):
    """这台电脑能不能离线编随包管线：Windows 看 Metal 开发工具在不在、Linux 看 Darling 与 Metal 工具链备没备好（都按作业环境，同出包子进程）；Mac 由出包阶段自己报"""
    from ipa import LINUX
    if not (WIN or LINUX):
        return True
    code = "from pack.orch import oneclick_win as ow; import sys; sys.exit(0 if (ow.metal_exe().is_file() if ow.WIN else ow._linux_metal_ready()) else 3)"
    return subprocess.run([sys.executable, "-X", "utf8", "-c", code], cwd=c.engine, env=c.env(), capture_output=True).returncode == 0


def fill_pipelines(c, gid, mode="now"):
    """只缺随包基础管线的包（host_update.pipelines_lost）：库不动、App 不动，只补 shaders/direct/pipelines.ios*/ 并改资源包清单，推送时只多推这几份。
    → 'updated' | 'kept'（这台电脑的工具出不了，没有可补的）| 'no_tools'（没装 Metal 开发工具，装好再试）| 'skip'（补的时候资源包换过了）。
    补过一次就记 pipesTried，不再提示：出不了的原因（工具不认要装的系统版本）再点一次也一样"""
    import host_update
    import tempfile
    if not _metal_here(c):
        return "no_tools"
    pack = Path(layout.ios_pack(c, gid)); direct = pack / "shaders/direct"
    was = (layout.game_info(c, gid).get("ios") or {}).get("pack")
    c.emit("message", f"{gid}：包里没有随包基础管线，正在补（着色器库和 App 不重做）")  # 非玩家句
    with tempfile.TemporaryDirectory(dir=_scratch(c, gid)) as tmp:
        view = Path(tmp) / "direct"; view.mkdir()   # 库目录只读联接过来、表拷过来：出管线要往库旁边写
        _link_dir(lib_dir(direct), view / lib_dir(direct).name)
        for p in direct.iterdir():
            if p.is_file():
                shutil.copyfile(p, view / p.name)
        got = pipelines(c, gid, view, Path(tmp) / "w")
        with _install_lock(c, gid, mode):
            side = layout.game_info(c, gid).get("ios") or {}
            if side.get("pack") != was:
                return "skip"
            rec = {**side, "pipesTried": host_update.built_by(c)}
            if got:
                for name in got:
                    shutil.rmtree(direct / name, ignore_errors=True)
                    shutil.copytree(view / name, direct / name)
                rels = [p.relative_to(pack).as_posix() for n in got for p in sorted((direct / n).rglob("*")) if p.is_file()]
                rec["pack"] = add_to_pack(pack, "shaders/direct/pipelines", rels)
            layout.update_info(c, gid, ios=rec)
    return "updated" if got else "kept"


LIB_UPDATED_BY = "updated_by.json"   # shaders/direct/ 下：换上这份库的启动器版本（core.packed_by 两项）


def _install_lib(c, gid, side, want, new):
    """库目录 new 整份换掉资源包里的 shaders/direct（克隆，new 留着），改资源包清单，记新链号 / 代数 / builtBy / 翻译器指纹"""
    import host_update
    pack = Path(layout.ios_pack(c, gid))
    direct = pack / "shaders/direct"
    staged, old = pack / "shaders/.direct-new", pack / "shaders/.direct-old"
    for d in (staged, old):
        shutil.rmtree(d, ignore_errors=True)
    shutil.copytree(new, staged, copy_function=_clone_file)   # 同卷克隆、跨卷拷；缓存那份留着，下次重导同一份原包还要用
    # 这份库是哪一版启动器换上的：程序没变就不重推程序包（一份 1 GB 级），手机日志的「出包版本」仍是出程序的旧版本，看不出库已更新；
    #   记在库目录里跟着变了的着色器一起推，手机起局日志多打一行（launchctx.c s2a_lib_version_line）
    (staged / LIB_UPDATED_BY).write_text(json.dumps(dict(title_id=gid.upper(), **packed_by(c.engine)), ensure_ascii=False), encoding="utf-8")
    os.replace(direct, old)
    os.replace(staged, direct)
    shutil.rmtree(old, ignore_errors=True)
    rels = [p.relative_to(pack).as_posix() for p in sorted(direct.rglob("*")) if p.is_file()]
    pid = add_to_pack(pack, "shaders/direct/", rels)
    rec = {**side, "dmshChain": want["dmshChain"], "bfGen": BF_GEN, "libGen": host_update.LIB_GEN, "pack": pid, "builtBy": host_update.built_by(c)}
    rec.pop("xlateFp", None)   # 出这份新库的翻译器指纹（翻译器修复清单按它定位置）：读得到才记，旧值不留
    rec.update(host_update.xfp_mark(direct))
    layout.update_info(c, gid, ios=rec)


def rechain_ios(c, gid, mode="now"):
    """0.6.0 通用壳（11-17 维护者定）：着色器链（直连库链号，game.json ios.dmshChain）和本引擎不同、或库内容代数（ios.libGen）旧了 → 只重编这款的着色器库，不重出整款。
    原料同 upgrade_ios（ios_inputs：游戏库里的 game.img；没有就借同款 Mac 运行版本；都没有才要原件），按出包同一套阶段重出（rebuild），
    新库（b-<新链>）整份换掉资源包里的 shaders/direct，改资源包清单（add_to_pack），记新链号与本代 _bf（整份重出已含）。
    资源包号随之变，推送按机上清单只推变了的文件。
    重编结果进持久缓存（私有目录 direct-lib-cache/<号>，键 cache_key）：同一版引擎再遇到同一份原库（测试链每局重导原包、玩家重新添加同一个包）直接换上，不再重编。
    mode：now = 调用方拿着程序锁、当场重编（「更新这款」、导出）；
          push = 「推到 iPhone」（install.push_game）：原因都在 BG_REASONS 里（包里的库照样开局）就不等，起后台进程重编（lib_rebuild_bg.py）、
                 这次照推包里的库，编好后台换库再推一次变了的文件；链号 / 代数变了照旧当场重编；
          bg = 后台进程：重编时不拿程序锁（推送、别的作业照常），换库那一下才拿。
    → 'skip'（链号已是本引擎的 / 读不到本引擎链号 / 不是直连包）| 'no_source'（游戏库里没有重编的原料，也没有 Mac 版可借）|
      'no_tools'（这台电脑没装 Metal 开发工具）| 'kept'（重编出空库、旧库对当前链仍有效：不换，D-P744）| 'cached'（缓存里的换上了）|
      'background'（交给后台进程了）| 'testChain'（内部真机测试链：本该起后台重编的情形不起，照推包里的库）| 'updated'。做不了的两种调用方分开说（#1961：前者要重新出包 / 重新添加原件，后者要装工具），都不挡推送"""
    import host_update
    import tempfile
    want = host_update.engine_compat(c)
    side = layout.game_info(c, gid).get("ios") or {}
    # 库内容代数（host_update.LIB_GEN）旧了也重编：链号没变、库里却缺了设备要用的内容（0.5.x 出的库不带客体输入，同链号）
    # 手机上现场翻译过包里没有的着色器、库又是旧版启动器出的（「建议更新」原因 shaderMiss）也重编：同链号同代数，本版出包能多覆盖；
    #   原先只认链号 / 代数，玩家点「更新这款」推完提示照旧（#1756）。重编后记本版 builtBy，这条原因随之消掉
    why = host_update.ios_lib_reasons(c, gid, side, want)
    if not why:
        return "skip"   # 「建议更新」不会为这款的 iPhone 着色器库标原因（链号 / 代数都对、没漏、或不是直连包）：同一个判据，判定和更新不各算各的
    pack = Path(layout.ios_pack(c, gid))
    direct = pack / "shaders/direct"
    # 键要读原库印章与键表：缓存里有这款才算（推送不为没缓存过的款多读文件）；后台进程总要算，换库前比对资源包期间换没换
    key = cache_key(c, gid, direct, want) if mode == "bg" or (_cache_dir(c, gid) / "key").is_file() else None
    hit = _cache_get(c, gid, key) if key else None
    if hit is not None and mode != "bg":
        c.emit("message", f"{gid}：用这一版引擎上次重编好的着色器库，不再重编")  # 非玩家句
        _install_lib(c, gid, side, want, hit)
        return "cached"
    if mode == "push" and set(why) <= BG_REASONS:
        if os.environ.get("S2A_TEST_CHAIN") == "1":
            # 内部真机测试链（12-16 维护者）：每局重导原包、库换不进下一局，后台重编的产物测试链用不上；原先照起，
            #   每条线每次部署都在重活锁外脱离会话跑一支整款重编（抽取、glslc 离线、资源输入键）。测试链这里不起，照推包里的库；玩家路径不变
            c.emit("message", f"{gid}：内部真机测试链，照推包里现有的着色器库，不起后台重编（{'、'.join(why)}）")  # 非玩家句
            return "testChain"
        rebuild_background(c, gid)
        c.emit("message", f"{gid}：先推包里现有的着色器库开局（{'、'.join(why)}），新库在后台重编，编好再推一次变了的文件")  # 非玩家句
        return "background"
    if why == ["basePipelines"]:
        return fill_pipelines(c, gid, mode)
    if hit is None:
        with tempfile.TemporaryDirectory(dir=_scratch(c, gid)) as tmp:
            src, where = ios_inputs(c, gid, Path(tmp))
            if src is None:
                c.emit("message", f"{gid}：着色器链更新了，但游戏库里没有 game.img 或散文件形态的资源、也没有 Mac 版可借：这次没重编着色器库")  # 非玩家句
                return "no_source"
            c.emit("message", f"{gid}：着色器链更新了，正在用{where}重编这款的着色器库（不重出整款；首次要几分钟到几十分钟）")  # 非玩家句
            new = rebuild(c, gid, src, "ios", Path(tmp) / "w", old_manifest=pack / SEED_MANIFEST)
            if new is None:   # Windows 没装 Metal 开发工具（同 Windows 出包不带着色器库）：照推旧库，游戏里首次遇到的画面现编
                c.emit("message", f"{gid}：着色器链更新了，但这台电脑没装 Metal 开发工具：这次没重编着色器库（在「准备这台电脑」装好后再推一次就换上新库）")  # 非玩家句
                return "no_tools"
            if lib_dir(new) is None:
                raise Failure("重编的直连着色器库不完整")  # 非玩家句
            from core import pkg_srcs, runtime_only_why
            if pkg_srcs().keep_previous(new, direct):
                # D-P744（12-02）：重编出的是空库（离线 0 支），资源包里的旧库对当前链仍有效 → 不换（换了手机解包会把旧库当旧文件清掉、之后全部现编）。
                #   记本版 builtBy：同一原因不再每次推送都重编一遍（下一版引擎 builtBy 变旧，会再试）；链号 / 代数照旧（库没换）
                why = runtime_only_why(new)
                c.diagnostic("这次没能更新着色器库，沿用手机上已有的" + (f"（{why}）" if why else ""), code="direct_kept_previous", severity="warning")  # 非玩家句
                # #502 D-5TDG：只记 builtBy 时，判定里的 libGen / xlateFix / shader 这次做不掉、点完还在（违反 host_update.ios_lib_reasons「判定列出的，更新一定会做」）。
                #   另记 libKept = 本版：本版已重编过、得空库而沿用（旧库对当前链有效，链号照实记当前链），判定这一版不再为库内容列原因，下一版引擎再试
                bb = host_update.built_by(c)
                with _install_lock(c, gid, mode):
                    layout.update_info(c, gid, ios={**(layout.game_info(c, gid).get("ios") or {}), "dmshChain": want["dmshChain"], "builtBy": bb, "libKept": bb})
                return "kept"
            key = key or cache_key(c, gid, direct, want)
            if key is None or not extract_complete(new):   # 引擎三项算不出、这次没抽全：不进缓存，直接换上这次重编的
                with _install_lock(c, gid, mode):
                    if mode == "bg" and key is not None and cache_key(c, gid, direct, want) != key:   # 同下：重编期间资源包换了，不换
                        return "skip"
                    _install_lib(c, gid, layout.game_info(c, gid).get("ios") or {}, want, new)
                return "updated"
            hit = _cache_put(c, gid, key, new)
    with _install_lock(c, gid, mode):
        side = layout.game_info(c, gid).get("ios") or {}
        if mode == "bg" and cache_key(c, gid, direct, want) != key:   # 后台重编期间资源包换了（重新出包 / 重导）：这份不是它的，留在缓存里不换
            return "skip"
        _install_lib(c, gid, side, want, hit)
    return "updated"


def _install_lock(c, gid, mode):
    """换库那一下的程序锁：now / push 调用方已拿着；后台进程这时才拿"""
    import contextlib
    if mode != "bg":
        return contextlib.nullcontext()
    import ipa
    return ipa.program_locks(c, [gid])


BG_SCRIPT = "lib_rebuild_bg.py"
# resources：随包资源目录（启动器目录）。作业环境（core.Context.env）按它找随包 Runtime（Windows s2arm_env.cmd → 随包预编件 S2A_PREBUILT_TOOLS）；
#   原先没带，后台重建在 Windows 上找不到随包 dsx.dll、退去用 clang 现编，没装 clang 就 FileNotFoundError，记成「沿用旧库、离线 0 支」（#3091，同 #3081 ⑤ 缺 resources 一类）
BG_FIELDS = ("schema", "privateRoot", "library", "libraryId", "engineDir", "engineBundle", "shellDir", "uiLanguage", "device", "resources")


def rebuild_background(c, gid):
    """起脱离本作业的后台进程（lib_rebuild_bg.py，同 library.store_meta_background 的起法）：重编这款的 iPhone 着色器库进缓存、换进资源包，
    再按本作业的设备推一次（作业 install，只推变了的文件）。同一款同一时刻只跑一个（进程里拿 direct-lib-cache/<号>.lock，拿不到就退）。
    起不来（系统拒绝）→ False：这次照推包里的库，下次推送再试"""
    import subprocess
    gid = gid.upper()
    root = Path(c.private) / CACHE
    make_dirs(root)
    req = {k: c.r[k] for k in BG_FIELDS if c.r.get(k) is not None}
    req.update(schema=req.get("schema", 1), privateRoot=str(c.private), library=str(c.library), engineDir=str(c.engine), gameId=gid)
    rp = root / f"{gid}.request.json"
    rp.write_text(json.dumps(req, ensure_ascii=False), encoding="utf-8")
    args = [sys.executable, "-I", "-X", "utf8", "-B", str(Path(__file__).with_name(BG_SCRIPT)), str(rp)]
    common = dict(stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, close_fds=True)
    try:
        if WIN:
            flags = 0x00000200 | 0x08000000   # CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW
            try:
                subprocess.Popen(args, creationflags=flags | 0x01000000, **common)   # CREATE_BREAKAWAY_FROM_JOB：作业结束不带走它
            except OSError:
                subprocess.Popen(args, creationflags=flags, **common)
        else:
            subprocess.Popen(args, start_new_session=True, **common)
        return True
    except OSError:
        return False

def due(c, gid):
    """iPhone 款要不要补 _bf（install.sgrade_pending 用）：代数低于本引擎、这一代没因缺原料试过、资源包是直连包"""
    side = layout.game_info(c, gid).get("ios") or {}
    if not stale(side.get("bfGen")) or side.get("bfMissing") == BF_GEN:
        return False
    try:
        return lib_dir(layout.ios_pack(c, gid) / "shaders/direct") is not None
    except OSError:
        return False
