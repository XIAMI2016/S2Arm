"""打 iPhone 包（Mac 前端「打 iPhone 包」，维护者 10-23：测试者不用源码目录和终端）。

调同一套一键出包 pack/oneclick/oneclick.sh（应用内置引擎快照里带着）：把这款游戏在游戏库里的本体 / 更新 / DLC 克隆进一个临时文件夹
（APFS 克隆，不占盘），用玩家导入的密钥和应用自带字体，出到这款文件夹的 build/ios（工作目录），收尾把容器件与资源包放进 image/ios（kit/ + pack/），单款 ipa 不留：装机时现组 S2Arm.ipa（assemble）。
目标设备（GPU 架构 + 系统大版本）见 target.py：只用来提示地址窗口（一包通用）。
iOS 版的 C# 库要现编，需要 .NET 10 SDK（查显式环境、用户目录、PATH 和常见 Mac 安装；没有时环境检查给「一键安装」）。
进度：与 Mac 打包同一套里程碑进度条（milestones.PLANS["ipa_dual"]）：按一键出包打印的 ① / ④ 刷新 / ④ 出包 行切段，
直连库段由 DirectWatcher 看 <输出>/roots 里的直连临时版本；成功后各段实测秒数记进本机历史（下次预计用）。
"""
from __future__ import annotations
import contextlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path
from core import Failure, atomic, carry_darling, contained, display_version, read, release_version, resolve_path, make_dirs
import layout
LINUX = sys.platform.startswith('linux')


_SDK_PROBE_TIMEOUT = 3


def _dotnet_candidates():
    configured = os.environ.get('DOTNET', '')
    explicit = [shutil.which(configured) or configured] if configured else []
    explicit.extend(str(Path(os.environ[k]) / 'dotnet') for k in ('DOTNET_ROOT', 'DOTNET_ROOT_ARM64', 'DOTNET_ROOT_X64') if os.environ.get(k))
    return dict.fromkeys(Path(p).expanduser().absolute() for p in [
        *explicit, str(Path.home() / '.dotnet/dotnet'),
        *(str(Path(p) / 'dotnet') for p in os.get_exec_path() if p),
        '/opt/homebrew/bin/dotnet', '/usr/local/bin/dotnet',
        '/opt/homebrew/opt/dotnet/libexec/dotnet', '/opt/homebrew/opt/dotnet@10/libexec/dotnet',
        '/usr/local/opt/dotnet/libexec/dotnet', '/usr/local/opt/dotnet@10/libexec/dotnet',
        '/usr/local/share/dotnet/dotnet',
    ] if p)


def _sdk_requirement():
    """仓库要的 SDK：compat/tree/global.json 的 version + rollForward（tools/doctor.sh 读的是同一份）。读不到就只要 10.x。"""
    try:
        sdk = json.loads((Path(__file__).resolve().parents[2] / "compat/tree/global.json").read_text())["sdk"]
        return sdk["version"], sdk.get("rollForward", "patch")
    except (OSError, ValueError, KeyError, TypeError):
        return None


def _sdk_ok(version, req):
    """与 tools/doctor.sh 同一判法：版本按 主.次.功能段.补丁 比，预览后缀不参与；rollForward 决定能往哪个方向放宽。"""
    def t(v):
        a = v.split("-")[0].split("+")[0].split(".")
        return int(a[0]), int(a[1]), int(a[2]) // 100, int(a[2]) % 100
    try:
        have = t(version)
        if req is None:
            return have[0] == 10
        want, rf = t(req[0]), req[1]
    except (ValueError, IndexError):
        return False
    if rf in ("latestFeature", "feature"):
        return have[:2] == want[:2] and have[2:] >= want[2:]
    if rf in ("patch", "latestPatch"):
        return have[:3] == want[:3] and have[3] >= want[3]
    if rf in ("latestMinor", "minor"):
        return have[0] == want[0] and have[1:] >= want[1:]
    if rf in ("latestMajor", "major"):
        return have >= want
    return have == want


def _listed_sdks():
    """各候选 dotnet 的 --list-sdks 里的 10.x 行：(exe, 版本号, SDK 目录)"""
    # The host may be a Homebrew shell wrapper; --list-sdks supplies the actual SDK root.
    probe_env = {k: v for k, v in os.environ.items() if k != 'DOTNET_ROOT' and not k.startswith('DOTNET_ROOT_')}
    for exe in _dotnet_candidates():
        try:
            if not exe.is_file() or not os.access(exe, os.X_OK):
                continue
            result = subprocess.run([str(exe), '--list-sdks'], stdout=subprocess.PIPE,
                                    stderr=subprocess.DEVNULL, text=True, timeout=_SDK_PROBE_TIMEOUT,
                                    env=probe_env, check=False)
        except (OSError, UnicodeError, subprocess.TimeoutExpired):
            continue
        if result.returncode or len(result.stdout) > 65536:
            continue
        for line in result.stdout.splitlines():
            sdk = re.fullmatch(r'10\.\d+\.\d+(?:[-+][A-Za-z0-9.-]+)? \[([^\r\n]+)\]', line.strip())
            if sdk:
                yield exe, line.strip().split(' ', 1)[0], Path(sdk.group(1))


def dotnet_sdk():
    req = _sdk_requirement()
    for exe, version, sdk_path in _listed_sdks():
        # 版本按 compat/tree/global.json 判（10.0.1xx 编不了要 ≥10.0.403 的 Ryujinx 部分，认成「有 SDK」会到编 C# 时才失败）
        if not _sdk_ok(version, req):
            continue
        if sdk_path.is_absolute() and sdk_path.name == 'sdk' and (sdk_path / version).is_dir():
            return sdk_path.parent, exe
    return None, None


def dotnet_missing():
    """dotnet_sdk() 没找到时给人看的原因（applenv.py 与一键出包开跑自检同一句，#449）：装着 10.x 但低于 global.json 的报「太旧」，不报「没有」"""
    req = _sdk_requirement()
    old = list(dict.fromkeys(f"{version}（{exe}）" for exe, version, _ in _listed_sdks() if not _sdk_ok(version, req)))
    fix = "python3 pack/jobs/applenv.py --install dotnet（装到 ~/.dotnet，不要管理员密码）"
    if old and req:
        return f".NET SDK 版本太旧：装着 {'、'.join(old)}，要 {req[0]} 起（rollForward {req[1]}，compat/tree/global.json）：{fix}"  # 非玩家句
    return f"没有 .NET 10 SDK：{fix}"  # 非玩家句


def _iml_device_hint(c, tgt, gid):
    """E：出包第一步读设备窗口并提示（只提示，不拦截）。
    ios_ver 取目标设备系统大版本；has_iml 按签名配置判（dev/adhoc 均带 IML，pack/app.entitlements 只有 IML）；
    addr_need.tsv 在产物根里（stage_rewrite.sh 生成，若不存在不报错）。读不到设备 / 表缺失不报错不中止。
    """
    # 按请求的引擎树找（同 install.widget_mod）；引擎树里没有时才退回源码树
    iml_check_path = Path(c.engine) / "pack" / "iml_check.py"
    if not iml_check_path.is_file():
        iml_check_path = Path(__file__).resolve().parents[1] / "iml_check.py"
    if not iml_check_path.is_file():
        return
    has_iml = True   # dev 签名描述文件允许 IML = 有；adhoc 自签 app.entitlements 只带 IML = 有
    ios_ver = int(tgt.get("os") or 0)
    # 产物根里的 addr_need.tsv（stage_rewrite.sh 生成；新款第一次出包可能还没有，用 None）
    tsv = ""
    try:
        cur = layout.image_mac(c, gid, create=False)
        if cur.is_dir() and (cur / "addr_need.tsv").is_file():
            tsv = str(cur / "addr_need.tsv")
    except Exception:
        pass
    try:
        import importlib.util
        spec = importlib.util.spec_from_file_location("iml_check", iml_check_path)
        iml = importlib.util.module_from_spec(spec); spec.loader.exec_module(iml)
        need_gb_val = iml._need_gb_from_tsv(Path(tsv)) if tsv else None
        hint = iml.window_hint(ios_ver, has_iml, need_gb_val)
        c.emit(kind="iml_hint", message=hint)
    except Exception:
        pass


def bundled_shell(c):
    """随包预编壳（Windows --shell / Mac S2A_SHELL）：请求给的 shellDir > 应用资源 Shell/（发版随包，壳号与引擎相同；Mac 上 pack/shell_build.sh 出）"""
    d = Path(c.r.get("shellDir") or Path(c.r.get("resources") or c.private) / "Shell")
    if not (d / "manifest.json").is_file():
        raise Failure("这份 S2Arm 没有附带 iPhone App，没法导出或装到 iPhone。", code="tool_missing",
                      advice="下载完整版 S2Arm 覆盖安装，然后重试。")
    # 壳和引擎必须是同一版（#1043：0.3.9 → 0.3.10 应用内更新回滚不完整，Engine/engine.json 是新壳号、Shell/manifest.json 还是旧的，
    #   出包到 ship_ext 核壳编号才挂、原因看不懂）。两边都写了壳号且对不上 = 这份 S2Arm 只装了一半：开头就说清、给出路
    #   维护者 11-17：校验不过不再整个拒绝——黄字说清、照常出包（ship_ext 核壳同样只提示），出包 / 起局真失败时这条诊断还在结果里
    want = (read(Path(c.engine) / "engine.json", {}) or {}).get("shellId")
    have = ((read(d / "manifest.json", {}) or {}).get("details") or {}).get("shellId")
    if want and have and want != have:
        c.diagnostic("这份 S2Arm 没装完整：程序的两部分来自不同版本（多半是应用内更新中途失败、回滚没退干净）。"
                     "这次照常出包；出包失败或游戏起不来时，请从发布页下载最新的安装包，覆盖安装一次（游戏库、存档、密钥都在别处，不受影响）。",
                     code="engine_incomplete", severity="warning", internal=f"引擎要的壳 {want}，应用自带的壳 {have}（{d}）")  # 非玩家句（internal）
    return d


# 一键出包退 5 = 包已出好、但直连库工具出错（pack/oneclick/oneclick.sh、pack/orch/oneclick_win.py TOOL_EXIT）：出包道 / 门禁 / 普查按失败计；
#   作业层当出成——玩家完成卡只给降级表那条普通提示（不用红、不叫失败），作业结果另带 directToolError（12-21）
ONECLICK_OK = (0, 5)


def direct_tool_error(c, res, result):
    """一键出包结果事件里的 direct_tool_error（「直连库工具出错：原因」）→ 任务日志记一行（诊断包收）+ 作业结果 directToolError；没有不动。
    iPhone 的玩家提示已随降级表进 notes（collect_degrade）；安卓不读降级表，提示句取事件里的 direct_tool_hint 补进 notes（去重）"""
    te = (res or {}).get("direct_tool_error")
    if te:
        c.emit("message", f"{te}（内部按失败计：直连库没离线编出、运行时首遇现编；包照出，完成卡只给普通提示）")  # 非玩家句
        result["directToolError"] = te
        hint = res.get("direct_tool_hint")
        if hint and hint not in result.get("notes", []):
            result["notes"] = result.get("notes", []) + [hint]
    return result


def win_oneclick(c, oneclick, extraction, fonts, out, events, log, env, line, sources=(), gid=None):
    """Windows：同一个共用解包目录交给 oneclick_win（--from-extract），产物照 Mac 一键出包交付成 <款>.ipa + <款>资源包（收尾 deliver 搬进这款的 image/ios），
    结果事件里的 ipa / pack 改指交付件。sources / gid：游戏库里这款选中的原件与游戏号，一并交下去——
    共用解包目录只有序号 0 那支程序，多程序合集的其余序号要 oneclick_win 从原件解（#613：原先不给原件，多程序合集直接报「改给原件」）"""
    work = out / "work"
    # S2A_KEYS：多程序合集序号 1.. 要 oneclick_win 从原件解，用玩家导入的密钥（作业层 c.keys，同 build.py 刷新链）；
    #   不给就落回 ~/.switch/prod.keys，玩家机上没有 → 「编 App 与签名」报 prod.keys 不在（#943）
    env = dict(env, S2A_FONTS=str(fonts), S2A_KEYS=str(c.keys))
    c.run([os.sys.executable, "-X", "utf8", "-m", "pack.orch.oneclick_win", "--from-extract", extraction, "--out", work, "--target", "ios",
           "--shell", bundled_shell(c), "--events", events, *(["--title-id", gid] if gid else []), *map(str, sources)],
          log, env, cwd=c.engine, on_line=line, ok_codes=ONECLICK_OK)   # 按包起（模块里 from pack… 导入），从引擎根起
    res = oneclick_result(events) or {}
    if not res.get("ok"):
        return
    ipa, pack = Path(res["ipa"]), Path(res["pack"])
    kuan = ipa.stem
    if not ipa.is_file() and re.search(r"[\\/]S2A[\\/]j[\\/]", str(ipa), re.I):   # 回报的还是短路径入口（子进程退出时已拆）：报明确原因，不报 WinError 3（诊断#0e3bd5）
        raise Failure(f"出包已完成，但回报的 ipa 路径还在临时短路径入口下、入口已随出包进程退出拆掉，拷不到：{ipa}。请把这条报错和诊断一起发给我们。")
    shutil.copy2(ipa, out / (kuan + ".ipa"))
    c.run([os.sys.executable, c.engine / "pack/oneclick/deliver_pack.py", pack, out / (kuan + "资源包")], log, env)
    with open(events, "a", encoding="utf-8") as f:   # 末条 result 指向交付件（ipa.build 只认 out 下的包）
        f.write(json.dumps(dict(res, ipa=str(out / (kuan + ".ipa")), pack=str(out / (kuan + "资源包"))), ensure_ascii=False) + "\n")


def build(c):
    # 与 Mac prepare 共用出包锁（一次只出一个），执行锁拿共享：清缓存 / 删除等全库独占动作不与出包重叠，别的游戏照样能玩（build.produce_locks）
    from build import produce_locks
    with produce_locks(c):
        return _build(c)


def _build(c):
    from cache_retention import retention_policy, trim
    try:
        compiler_policy = retention_policy()
    except ValueError as e:
        raise Failure(str(e)) from e
    c.begin("检查游戏输入")
    gid = c.r.get("gameId") or ""
    from library import selected_packages, require_game
    game = next((g for g in c.catalog()["games"] if g["id"] == gid), None)
    if not game:
        raise Failure("游戏库里没有这款游戏。")
    require_game(c, game)
    import downstream
    scheme = downstream.requested(c, game, "ios")   # 玩家选了下游深度方案（确认页）：出包最后一步改用下游的做包工具，见 pack/jobs/downstream.py
    if scheme:
        return downstream.build_ios(c, game, scheme)
    from library import apply_location
    apply_location(c, game)   # 出包页选的存放位置（游戏库结构 v3）
    from library import check_pack_space
    space = check_pack_space(c, game, compiler_policy=compiler_policy)   # 不再暂存原件（共用解包目录 + --from-extract），没有跨卷暂存
    # 同量级下一次出包沿用现有空间预算，不把单次额外 10GiB 当完整余量。
    if isinstance(space, dict):
        compiler_policy["min_free_bytes"] = max(compiler_policy["min_free_bytes"], space["compilerMinFreeBytes"])
    # 先认目标设备、再查 SDK（单测不依赖本机装没装 .NET SDK；PR #63 作者发现）
    #   一包通用（10-30 维护者）：直连包与机型无关，目标设备可有可无（有就只用来提示地址窗口）
    tgt = None if (os.name == "nt" or LINUX) else resolve_target(c)
    # E：出包第一步读设备窗口，提示窗口大小与需求（只提示，不中止）
    if tgt: _iml_device_hint(c, tgt, gid)
    pso_tgts, pso_unknown, pso_src = pso_targets(c, tgt)   # 随包管线出给哪几台（没有就整段不出，收尾 base_pipelines_note 明说）
    # 发版应用（请求带 engineBundle）与 Windows：C# 件随发版预编（Binaries/Prepare，Mac 全为 NativeAOT 单文件）、iOS 壳随包（Resources/Shell，内含 NativeAOT C# 库），
    #   运行不要任何 .NET（Windows 侧仍带随包 .NET 运行时，另案）；只有源码树开发构建才现出壳、要外部 SDK
    packaged = os.name == "nt" or LINUX or bool(c.r.get("engineBundle"))
    home, exe = (None, None) if packaged else dotnet_sdk()
    if not exe and not packaged:
        raise Failure("打 iPhone 包需要 .NET SDK：到「设置」的环境检查里点「一键安装」，装好后再点「打 iPhone 包」。", code="dotnet_sdk_missing")
    fonts = c.fonts_dir()
    if fonts is None:
        raise Failure("应用自带的共享字体缺失，请重新安装完整应用。")
    oneclick = c.engine / ("pack/orch/oneclick_win.py" if (os.name == "nt" or LINUX) else "pack/oneclick/oneclick.sh")
    if not oneclick.is_file():
        raise Failure("应用内置引擎太旧，没有打 iPhone 包的工具，请安装最新版 S2Arm。")
    if os.name == "nt" or LINUX:   # 出 iPhone / iPad 包要的 Metal 工具：开工前（解包之前）就核，缺了当场停、告诉玩家去装（12-15 维护者 #3235：只这一种方案）
        chk_env = c.env()
        if LINUX:
            carry_darling(chk_env)   # Context.env() 清掉了 S2A_*：Darling / Metal 工具链配置要带回来，否则装好了也判成没装
        chk = subprocess.run([os.sys.executable, "-X", "utf8", str(oneclick), "--metal-check", "--target", "ios"], cwd=c.engine, env=chk_env,
                             capture_output=True, text=True, encoding="utf-8", errors="replace")
        if chk.returncode:
            raise Failure((chk.stdout or "").strip() or "需要先安装 Metal 开发工具：出 iPhone / iPad 包要用它编着色器。", code="metal_unavailable",
                          internal="开工前 Metal 核查没过（oneclick --metal-check rc=%s）：%s" % (chk.returncode, (chk.stderr or "")[-600:]))  # 非玩家句
    drop_half_consumed(c, gid)   # 上次写 IMG 边写边删到一半被打断：产物根 RomFS 残缺，先清掉整个出包工作目录再出
    out = contained(layout.root_of(c, gid), layout.ios_work(c, gid))
    make_dirs(out)
    import milestones as ms
    size_gb = sum(p.get("size", 0) for p in {p["sha256"]: p for p in selected_packages(game)}.values()) / 1e9
    ms.plan(c, size_gb, "ipa_dual")
    ms.enter(c, "unpack")
    lines = ms.OneclickLines(c, out / "roots", "ipa")   # 一键出包逐行输出 → 里程碑（与出安卓包共用）
    early = source_stage = None
    ipa_log = c.logs / (c.task + "-ipa.log")   # 失败报告认这份（早装线程也调 Context.run，会改 c.last_log）
    try:
        env = c.env()
        if LINUX:
            carry_darling(env)
        # 各平台共用解包（11-02 维护者：多平台导出平台无关阶段只做一次）：与 Mac 打包同一个 游戏库/cache/<程序号>/extract，校验快照对得上就复用，一键出包从这里往下（--from-extract）、不再自己解一遍；
        #   iPhone 还没有现行根、Mac 已有 → 克隆 Mac 的现行根起步（build.seed_from_sibling），平台无关阶段按键跳过、只出 iOS 相关的
        from build import ensure_extract, seed_from_sibling, oneclick_kuan
        logs = c.logs / c.task
        make_dirs(logs)
        extraction = ensure_extract(c, game, selected_packages(game), env, logs, prefetch=True)
        import patches   # 金手指 / 社区补丁（11-12）：解包后按真构建号查库，交改写阶段（同 build.prepare）
        patches.prepare(c, game, extraction, env, target="ios")   # iPhone 包不带画面类补丁（patches.fetch）
        env["S2A_NRO_KEPT_DIR"] = str(layout.nro_kept(c, gid))   # 运行时留下的 NRO（#8be819；装 iPhone 前从机上拉回，install.pull_kept_nros）
        try:   # 原始程序存一份到这款游戏文件夹（v0.4.0）：以后补丁库更新，「S 级优化升级」只读它、不用回原件（pack/jobs/sgrade.py）
            import sgrade
            sgrade.save_program(c, gid, Path(extraction) / "exefs")
        except OSError as e:
            c.emit("message", f"【黄】原始程序没存下（以后升级要回原件）：{e}")
        kuan = oneclick_kuan(c, gid)
        if not (os.name == "nt" or LINUX) and layout.current_root(c, out / "roots" / (kuan + layout.CURRENT)) is None:   # Windows/Linux 机上没有 Mac 包可克隆
            seed_from_sibling(c, game, out / "roots", kuan)
        # 出 iPhone 包：平台换成 iOS；.NET 只在源码树现编 C#（壳 / iOS 库）时用已确认的外部 SDK（发版应用全用随包预编，运行不要 .NET）
        for name in tuple(env):
            if name.startswith('DOTNET_ROOT_'):
                env.pop(name)
        env.update(S2A_PACK_PLAT="ios", S2A_TARGET="ios", S2A_PY=os.sys.executable)
        prev_direct = layout.ios_pack(c, gid) / "shaders/direct"   # 电脑上这款现有的 iPhone 资源包（= 手机上那份）的直连库：这次出成空库时资源包沿用它（pack/pkg_srcs.direct_src，D-P744）
        if prev_direct.is_dir():
            env["S2A_PREV_DIRECT"] = str(prev_direct)
        for k, v in pso_env(pso_tgts).items():   # 随包管线（计算 / 基础）按目标设备出（pso_targets：选的 / 连着的那台，否则配对过的全部）
            env.setdefault(k, v)
        # 存档游戏身份（和 Mac 存档作业 saves.identity 同一份）：一键出包只在「从原件出包」时自己生成，启动器走 --from-extract 一直缺，
        #   iPhone 包里没有 save-identity.json → 存档管理页报「缺少游戏身份」、iCloud 存档不同步（11-09 真机）。这里按游戏库目录写好交给它
        from saves import identity as save_identity
        identity_file = logs / "save-identity.json"
        identity_file.write_text(json.dumps(save_identity(game), ensure_ascii=False), encoding="utf-8")
        env["S2A_SAVE_IDENTITY"] = str(identity_file)
        # Mac 发版应用：随包壳（pack/ipa.sh 见 S2A_SHELL 就不现出壳）+ 应用自带读取器（同 build.py：NativeAOT 单文件，直接可执行）
        if packaged and (os.name != "nt" or LINUX):
            if LINUX:
                env["S2A_SHELL"] = str(bundled_shell(c))
            else:
                from toolchain import reader
                env.update(S2A_SHELL=str(bundled_shell(c)), S2A_NX_UNPACK=str(reader(c)))
        if exe:
            env.update(
                DOTNET=str(exe),
                DOTNET_ROOT=str(home),
                DOTNET_MULTILEVEL_LOOKUP="0",
                PATH=os.pathsep.join(dict.fromkeys([str(exe.parent), str(home), env["PATH"]])),
            )
        state = {}
        # 出包与装机重叠（installAfter，pack/jobs/early.py）：开工前认账号与设备，旁路完成且手机上已是本版通用壳就先推大头资源，与直连库编译并行
        # Windows：出完再推，不做出包期间早推；Mac Apple ID（plumesign，install.mac_plume）目前同样出完再推（早推只在证书用户上真机验过）
        import install as _inst
        if c.r.get("installAfter") and os.name != "nt" and not LINUX and not _inst.mac_plume(c):
            from early import EarlyInstall
            early = EarlyInstall(c, gid, env, out).start()
        # 交付物 / 包号 / 画面模式从一键出包的事件流取（--events，最后一条 result；10-26 照上游 --progress json），不按人读完成行的字面抠
        events = c.logs / (c.task + "-ipa.events.jsonl")
        make_dirs(events.parent); events.write_text("")   # 先清空：只认本轮写的 result
        before_milestone = getattr(c, "milestone", None)
        refresh_log = out / "logs/refresh.log"
        refresh_before = _log_identity(refresh_log)
        try:
            if os.name == "nt" or LINUX:
                from library import source_path
                win_oneclick(c, oneclick, extraction, fonts, out, events, ipa_log, env, lines,
                             sources=list(dict.fromkeys(source_path(c, p) for p in selected_packages(game))), gid=gid)
            else:
                from library import stage_sources
                source_stage = Path(tempfile.mkdtemp(prefix=".oneclick-src-", dir=out))
                stage_sources(c, selected_packages(game), source_stage)
                env["S2A_SUBPROGRAM_SOURCES"] = str(source_stage)
                c.run(["bash", oneclick, "--from-extract", extraction, "--fonts", fonts, "--out", out, "--events", events],
                      ipa_log, env, on_line=lines, ok_codes=ONECLICK_OK)
        except Failure as error:
            if error.code != "tool_exit":
                raise
            # 原始退出码由 report_failure 替换 tool_exit 时保留；超时/取消不转换。
            raise oneclick_failure(events, getattr(c, "milestone", None) if getattr(c, "milestone", None) != before_milestone else None, ipa_log, refresh_log=refresh_log, refresh_before=refresh_before) from error
        state["result"] = oneclick_result(events)
    except BaseException:
        if early:   # 出包失败：旁路还没写信号的不再早装；已在装 / 推的等它退出再交回——main 接着清理中间产物，会删它正在读的 roots/ 与 .early（审计 P1-146）
            early.core.finish()
        raise
    finally:
        lines.close()
        if source_stage is not None:
            shutil.rmtree(source_stage, ignore_errors=True)
    # 不在输出目录里按修改时间挑：目录里留着别的 / 更「新」的旧 IPA 时会把旧包当成本轮结果，配上本轮包号（#67 qidian99 反证）
    res = state.get("result") or {}
    if res.get("ok") is False:
        raise oneclick_failure(events, getattr(c, "milestone", None) if getattr(c, "milestone", None) != before_milestone else None, ipa_log, refresh_log=refresh_log, refresh_before=refresh_before)
    ipa = Path(res.get("ipa") or "")
    if not res.get("ok") or not res.get("ipa") or not ipa.is_file() or resolve_path(ipa).parent != resolve_path(out):
        raise Failure("一键出包结束了，但没报告本轮交付的 IPA（或文件不在输出目录），请查看日志。", code="package_failed")
    ms.record(c, size_gb, gameId=gid)
    # 追加内容没解出（pack/stages/aoc.sh 记产物根 aoc.log，oneclick 结果事件 aoc_missing）：本体照常出、不挡，但走同一条警告，完成页画「完成（有警告）」（审计 P1-74）
    missing = [m for m in (res.get("aoc_missing") or []) if m]
    if missing:
        c.diagnostic("追加内容 %d 份没解出，包里不含（%s）" % (len(missing), "、".join(missing[:5]) + (" 等" if len(missing) > 5 else "")), code="aoc_missing", severity="warning")
    root = product_root(c, gid)
    notes = []
    if root:
        from build import warn_offline_empty, collect_degrade
        warn_offline_empty(c, root, layout.ios_pack(c, gid) / "shaders/direct")   # 离线 0 支（#470）：照常交付，完成页带黄字；沿用了上一份库的报「沿用」
        base_pipelines_note(c, root, pso_tgts, pso_unknown, pso_src)   # 没带上随包基础管线：明说原因
        notes = collect_degrade(c, root) + no_pipelines_notes(Path(root) / "shaders/direct")   # 降级继续的玩家提示：随结果交给完成卡（v0.3.1）；清理会删产物根，先读
    # 早装先收尾再清理：清理会删它正在读的现行产物根（roots/<款>@现行 指向的版本）与 .early（审计 P1-146：直连命中缓存时出包比早装推得快）
    pre = early.finish() if early else None
    # Q15：成功清一次性中间产物，编库缓存跨次保留并按预算裁剪；失败留现场。
    c.begin("清理出包中间产物")
    pack_dir = out / (ipa.stem + "资源包")   # 同 pack/oneclick/oneclick.sh 的交付布局
    patches.record(c, gid, "ios", product_root(c, gid))   # 补丁打入结果（打上 / 没打上，完成页列；deliver 之前产物根还在，11-14）
    from library import iphone_ready
    had_iphone = iphone_ready(c, gid)   # 出包前这款就有能装的 iPhone 包（只出 Apple TV 时据此决定派生完要不要撤掉顺带出的 iPhone 交付件，#1459）
    deliver(c, gid, product_root(c, gid), pack_dir, ipa)
    finish_kit_state(c, gid)
    tv_out = None
    if c.r.get("platform") == "tvos":   # Apple TV（11-15）：同一份改写产物派生（pack/jobs/tvos.py derive），要在清解包目录之前（ASTC 预转读 romfs）
        import tvos
        tvos.derive(c, gid, extraction)
        if not had_iphone:
            drop_iphone_delivery(c, gid)
        if c.r.get("tvExport"):   # Windows（export_plan 带）：接着导出 Apple TV 安装包，完成卡给 .ipa 的位置
            tv_out = tvos.export_tv(c)
    prune_unless_follow_up(c, gid)
    cache_result = trim(c.work_root, current_gid=gid, skip_scan_when_free=True, **compiler_policy)   # 盘不紧就不全量扫（一条都不会删）
    from cache_retention import engine_installed_at, prune_tool_keys
    prune_tool_keys(c.work_root, engine_installed_at(c.engine))   # 当前引擎用不到的工具缓存旧键（NativeAOT / libvpx / opus / dav1d）
    from cache_retention import trim_build_caches
    trim_build_caches(c.work_root / "run" / "s2arm", current_gid=gid)   # 出包可重建缓存（aoc / unpack / bake / srcver）总量上限，按盘剩余算比例
    if not cache_result['accountingComplete'] or cache_result['evictionErrors'] or cache_result['diskErrors'] or cache_result['pressureRemaining']:
        c.diagnostic("编库缓存清理未完整完成：盘余量未恢复/未知或条目未能删除；扫描错误 %d，删除错误 %d，盘量错误 %d，未扫描根 %d，保护链接 %d，变化条目 %d。已完成的 IPA 保留，详见 compilerCache。" %  # 非玩家句
                     (cache_result['scanErrors'], cache_result['evictionErrors'], cache_result['diskErrors'],
                      cache_result['unscannedRoots'], cache_result['protectedLinks'], cache_result['changedEntries']),
                     code="compiler_cache_incomplete", severity="warning")
    if not cache_result.get('scanned', True):
        c.emit("message", "编库缓存：盘余量 %s 字节，不低于底线 %d 字节，不用清，没扫描。" % (cache_result['freeBytes'], cache_result['minFreeBytes']))  # 非玩家句
    else:
        c.emit("message", "编库缓存保护最近 %d 款；已观察保留 %d 字节、淘汰 %d 条；盘余量 %s 字节，底线 %d 字节，仍低于底线：%s。逻辑字节不触发裁剪。" %  # 非玩家句
               (cache_result['keepTitles'], cache_result['retainedBytes'], cache_result['removedEntries'],
                cache_result['freeBytes'], cache_result['minFreeBytes'], cache_result['pressureRemaining']))
    from library import _part_bytes
    image = layout.image_ios(c, gid)
    result = dict(compilerCache=cache_result, outputPath=str(image), ipa="", ipaBytes=0, packBytes=_part_bytes([image / layout.IOS_PACK]), buildId=res.get("build_id") or "", target=tgt, graphicsMode=res.get("graphics_mode") or "unknown",
                  boost=patches.boost(c, game, image, layout.game_info(c, gid).get("sgradeResult", {}).get("ios")), **({"notes": notes} if notes else {}))
    direct_tool_error(c, res, result)
    if tv_out:
        result.update(ipa=tv_out["ipa"], ipaBytes=tv_out["ipaBytes"], tvExport=tv_out)
    if early:   # 打完放进容器装到这台：早装推过的不再推，push_pack 按机上已解开的清单只补差量（着色器库 + 变了的小文件）
        import install as inst
        c.begin("装到 iPhone 并补推资源包（出包期间已先推 %d 个文件）" % pre.get("files", 0))
        ph = inst.mac_phone(c, early.team, early.dev, early.udid)
        done = inst.push_game(c, gid, ph, steps=False)   # 只推这一款，不装壳
        shutil.rmtree(early.dir, ignore_errors=True)
        result.update(done, outputPath=str(image), packFiles=done["packFiles"] + pre.get("files", 0), packBytes=done["packBytes"] + pre.get("bytes", 0), earlyPack=pre)
    import sizes
    sizes.refresh(c, gid)   # 每款各部分大小写回 game.json（游戏库只读不量）
    return result


def prune_unless_follow_up(c, gid):
    """出包收尾清本款解包与中间产物；请求带 followUp（同一款这次还要接着出别的平台）时先不清，留给下一个平台（pack/contracts/README.md，剃刀 M21）。返回是否清了"""
    if c.r.get("followUp") is True:
        c.emit(message="这款接着还要出别的平台：先留着解包与中间产物")
        return False
    from library import NotManaged, prune_build
    try:
        prune_build(c, gid)
    except NotManaged as error:   # 不在存放位置里的路径没碰：只记日志，不作为错误码给玩家看（包已出好）
        print(f"[s2a] 清理中间产物跳过了不在存放位置里的路径：{c.redact(str(error))}", file=sys.stderr)  # 非玩家句
        return False
    except (Failure, OSError) as error:   # #793 / #796：包已经出好，清中间产物只是收尾——游戏库在删不了文件的地方（Xbox App 管的文件夹）时
        #   原先 PermissionError 一路抛上去，出好的包被判失败；同失败收尾 clean_after_stop：记一条警告，下次空闲再清
        c.diagnostic("清理中间产物没有完成，下次空闲时会再清：" + c.redact(str(error)), code="cleanup_deferred", severity="warning")  # 非玩家句
        return False
    return True


# 出包与装机并行（11-16 维护者「出包时也能装别的游戏到 iPhone」）：两把库锁，全局取锁顺序 = 手机锁 → 各款程序锁（按游戏号排序），不会成环。
#   程序锁（.program-<游戏号>.lock）：护住这款的程序件（kit）、资源包（.pack）与 game.json 的 ios 记录——出包只在交付换件那几秒拿；
#     装机 / 导出在 refresh_ios（可能原地改别款的 kit）+ 组壳（读各款 kit）那段拿它要带的全部款；推资源包期间不拿。
#   手机锁（.phone.lock）：装机类作业（装到 iPhone / 更新 / 装回上一版 / 从手机删 / 推导出包 / 出包早装）一次一个——默认位置根的 S2Arm.ipa、
#     S2Arm.previous.ipa 全库一份、不分设备，两台手机并行会互相换掉
PROGRAM_LOCK_WAIT_S, PHONE_LOCK_WAIT_S = 1800, 7200


@contextlib.contextmanager
def program_locks(c, games):
    from core import trace
    want = sorted({str(g).upper() for g in games if g})
    with contextlib.ExitStack() as stack:
        for g in want:
            trace(c, f"拿程序锁 {g}…")
            stack.enter_context(c.lock("program-" + g, wait=PROGRAM_LOCK_WAIT_S))
            trace(c, f"拿到程序锁 {g}")
        yield
        if want: trace(c, "放程序锁 " + " ".join(want))  # 非玩家句


def phone_lock(c):
    return c.lock("phone", wait=PHONE_LOCK_WAIT_S)


CONTAINER_BUNDLE = "io.s2arm.games"   # 组装时的占位包名：Mac 装机换成团队专属的 io.s2arm.games.<团队>（install.container_bundle_id）；Windows 由 plumesign 按账号定


def standalone_bundle(gid):
    """独立 App 组装时写进包里的包名：io.s2arm.games.app.<程序号 16 位小写>，每款一个。启动器签名装机照旧改成按团队 / 描述文件的（install.app_bundle）；
    不由启动器签的（导出给 AltStore / SideStore / 别的签名工具、Apple ID 推送后留在游戏文件夹的那份）就带着它——原先各款都写占位的
    io.s2arm.games，侧载工具按同一个包名装，后装的一款顶掉前一款（也顶掉通用 S2Arm）。「app」不会是团队号（团队号是 10 位大写字母数字）"""
    return f"{CONTAINER_BUNDLE}.app.{gid.lower()}"


def finish_kit_state(c, gid):
    """出 iPhone 包收尾：iPhone 设置页的 S 级状态底料写进 kit（sgrade_state.json：版本对照 / 满屏来源 / 出包时选不打入；手机上没有补丁库，
    开关与自动关由手机本机算），再把常驻配方重存一次——它在 deliver 存配方之后才写，不重存的话缓存清掉、按配方现建的 kit 缺它，
    手机 S 级设置页没底料（11-16 Windows 实机按配方现建对比：37 / 38 同，只缺它）"""
    import programs
    import sgrade
    sgrade.write_kit_state(c, gid, layout.ios_kit(c, gid))
    programs.save_recipe(c, gid)


def deliver(c, gid, root, pack_dir, ipa):
    """出包收尾：交付件搬进这款的 image/ios（游戏库结构 v3），game.json 的 ios 记壳号、兼容判据、资源包号；单款 ipa 不留（装机现组容器）。
    先存容器件、再换资源包、最后写 game.json：中途被打断时 game.json 还是上一版的，资源包号对不上就按「变了」补推，不会少推"""
    import host_update
    from library import save_container_kit, _rm
    with program_locks(c, [gid]):
        kit = None if root is None else save_container_kit(c, gid, root)
    if kit is None:
        raise Failure("一键出包结束了，但产物根里没有组装 iPhone 版要用的文件（main.npdm），请查看日志。", code="package_failed")
    # 只写虚拟描述 game.img.v（12-09，pack/img.py VIRTUAL）：产物根的 romfs.std 硬链进资源包，推送边拼边推；原先整份重写成 game.img，
    #   一款大型 3D 游戏 26 GB、一到两分钟。RomFS 不是单个镜像 / 建不了硬链接（跨盘、exFAT）时 img.py 照旧写真 game.img
    to_img(c, gid, root, pack_dir, virtual=True)
    want = read(Path(pack_dir) / "manifest.json", {}).get("index_sha256")
    if not want:
        raise Failure(f"资源包缺清单或清单没有 index_sha256（{pack_dir}）：请重新打 iPhone 包。", code="package_failed")
    with program_locks(c, [gid]):   # 换资源包 + 记 ios：装机正在推 / 读这款时等它那段做完
        old = _swap_pack(c, gid, pack_dir, want)
    if old.exists():   # 旧包放锁后再删
        _rm(c, layout.root_of(c, gid), old)
    import onerom   # 一款一份资源（0.6.0）：这款也有 Mac 版、RomFS 是同一份 → Mac 运行版本改链到这份 game.img、删掉它的 romfs.std（出包本来就在等，玩家不多等）
    onerom.note(c, gid, onerom.dedupe(c, gid))
    Path(ipa).unlink(missing_ok=True)


def adopt_identity(root, want, shell_id):
    """收产物的身份：资源包号 + 本引擎壳号 + 收程序件要读的产物根文件（library.kit_files，同 save_container_kit 存的那份；路径、长度、内容）。
    同一身份再收一次 = 什么都不会变。按块读、边读边算：12-06 原先对产物根 rglob 全部文件、每个整读进内存再拼成一串，
    产物根里带 16 GB 的 romfs.std（收程序件根本不读它）时进程峰值 28 GB、卡在拼接里 20 分钟以上，心跳线程拿不到 GIL、作业事件停写"""
    import hashlib
    from library import kit_files
    h = hashlib.sha256(f"{want}\0{shell_id}\0".encode())
    for rel, p in kit_files(root):
        h.update(f"{rel}\0{p.stat().st_size}\0".encode())
        with open(p, "rb") as f:
            for b in iter(lambda: f.read(1 << 20), b""):
                h.update(b)
    return h.hexdigest()[:24]


def adopt_product(c):
    """作业 adoptProduct（内部真机测试链）：别处已出好的 iPhone 产物收进本游戏库，等同这款刚「打 iPhone 包」完，之后「安装 / 更新 S2Arm」「推到 iPhone」照常走。
    请求：gameId；productRoot = 产物根（顶层程序件、ctl/control.nacp、programs/<n>/，同 save_container_kit 读的那些；不需要 RomFS）；
    packDir = 资源包（manifest.json 带 index_sha256）。克隆进游戏库后和出包收尾（deliver → to_img）一样转成单一 IMG（game.img），不动来源。
    12-07：原先原样收、不转 game.img（理由「转 IMG 要产物根里的完整 RomFS」），同一款在手机上就有文件形态（romfs.std，推时现拼 romfs.img）和
    IMG 形态（game.img）两种布局，测试局在两种来源的包之间一换，15–19 GB 镜像整份重推（真机测试连续三局各推约 18 GB）。
    产物根没有 RomFS 时 pack/img.py write 取资源包里那份原版镜像 romfs.std。→ {gameId, kit, pack, packId}"""
    from library import save_container_kit, _rm
    from core import trace
    gid = str(c.r.get("gameId") or "").upper()
    root, src = Path(c.r.get("productRoot") or ""), Path(c.r.get("packDir") or "")
    want = read(src / "manifest.json", {}).get("index_sha256")
    if not want:
        raise Failure(f"资源包缺清单或清单没有 index_sha256（{src}）。", code="package_failed")  # 非玩家句
    # 同一份产物、同一引擎再收（测试链同一棵树重投）：什么都不会变，原样留着游戏库里的程序件 / 资源包 / 记录——尤其装机时已补进的 S 级优化与补丁记号。
    #   原先每次整份重收、把记录整份换掉，补丁记号丢了，装机时同一程序每局整份重改（12-03 一局 523 秒），收产物本身也几分钟
    ident = adopt_identity(root, want, current_shell_id(c))
    ios = layout.game_info(c, gid).get("ios") or {}
    # 库里那份是上次收进来转好的 IMG（adoptedPack 在）且没写坏（清单号 = 记录的 ios.pack）。不比 adoptedPack 本身：装机时按 game.img 重编着色器库会换资源包号、
    #   同步记进 ios.pack（12-07 真机：比 adoptedPack 每局都重收，把重编好的着色器库换回产物里的旧库，下一次装机又整份重编，install 596 秒）
    if (ios.get("adoptedFrom") == ident and layout.has_ios_kit(c, gid) and ios.get("adoptedPack") and ios.get("pack")
            and read(layout.ios_pack(c, gid) / "manifest.json", {}).get("index_sha256") == ios.get("pack")):
        trace(c, f"adoptProduct：同一份产物（{ident}）已收过，程序件 / 资源包 / 记录原样留着，跳过")  # 非玩家句
        return dict(gameId=gid, kit=str(layout.ios_kit(c, gid)), pack=str(layout.ios_pack(c, gid)), packId=ios["pack"], skipped=True)
    import time
    marks, t = [], time.time()
    def lap(name):   # 各步耗时记进日志（12-03 一次收资源包 11 分钟、锁里换包 8 分钟，没有分步计时，定不了卡在哪一步）
        nonlocal t
        marks.append(f"{name} {time.time() - t:.1f} 秒"); t = time.time()  # 非玩家句
    c.begin("收程序件", 1, 2)  # 非玩家句
    with program_locks(c, [gid]):
        kit = save_container_kit(c, gid, root)
    lap("收程序件")  # 非玩家句
    if kit is None:
        raise Failure(f"产物根里没有 main.npdm（{root}）。", code="package_failed")  # 非玩家句
    c.begin("收资源包", 2, 2)  # 非玩家句
    image = layout.image_ios(c, gid)
    make_dirs(image)
    tmp = image / (layout.IOS_PACK + ".adopt")
    for stale in (tmp, image / (layout.IOS_PACK + ".old")):   # 上次中途断下的残留：锁外先清，锁里只剩改名
        if stale.exists():
            _rm(c, layout.root_of(c, gid), stale)
    lap("清残留")  # 非玩家句
    # 克隆进这款文件夹（core.clone_tree：同一 APFS 卷整棵一次 clonefile、不另占盘，跨卷 / Windows 退回逐文件），再同卷换（_swap_pack 目录改名，带退避重试）。
    #   原先整份 copytree：测试链每台设备每款都多一整份资源包（11-19 一款大型开放世界游戏一份 17 GB，把内置盘写满）
    from core import clone_tree
    whole = clone_tree(src, tmp)
    lap("克隆资源包" + ("（整棵一次）" if whole else "（逐文件）"))  # 非玩家句
    if read(tmp / "manifest.json", {}).get("format") != "img":   # 已是 IMG 形态（来源本来就是出包交付件）不再转
        # 只写虚拟描述（12-09）：源镜像 romfs.std 是克隆进来的，game.img 的每段字节都已在盘上，推送边拼边推；原先整份重写成 game.img，
        #   一款大型 3D 游戏 26 GB、几分钟，测试数据盘每收一次多一整份
        to_img(c, gid, root, tmp, consume=False, virtual=True)
        want = read(tmp / "manifest.json", {}).get("index_sha256") or want
        lap("转单一 IMG（虚拟）")  # 非玩家句
    with program_locks(c, [gid]):
        old = _swap_pack(c, gid, tmp, want)
    lap("锁里换包")  # 非玩家句
    if old.exists():
        _rm(c, layout.root_of(c, gid), old)
    lap("删旧包")  # 非玩家句
    finish_kit_state(c, gid)
    layout.update_info(c, gid, ios=dict(layout.game_info(c, gid).get("ios") or {}, adoptedFrom=ident, adoptedPack=want))
    lap("记 S 级状态")  # 非玩家句
    trace(c, "adoptProduct 分段：" + "，".join(marks))  # 非玩家句
    return dict(gameId=gid, kit=str(layout.ios_kit(c, gid)), pack=str(layout.ios_pack(c, gid)), packId=want)


def adopt_mac_product(c):
    """作业 adoptMac（跨机出包 / 内部测试链）：别处出好的 macOS 产物根收进本游戏库的 image/mac，等同这款刚「打 Mac 包」完
    （起局、S 级优化、换宿主照常）。出包的不是 Mac（x86_64 Linux / Windows 一键出包 --target mac）时，用它把产物搬进来。
    请求：gameId；productRoot = 产物根（同一键出包 pkg/product 那一份：顶层程序件 + ctl/ + exefs/ + systemdata/ + shaders/direct）。
    产物根原样克隆进镜像，一个文件都不重写；manifest.json 按收进来的镜像当场量（files=snapshot，字段与 Mac 本地出包同一套），
    起局后的 missing_after_crash 按它核。宿主不在产物里：manifest 不带宿主兼容记号，起局时 host_update.choose 按本版内置宿主换上。
    同一份产物再收一次（身份相同）什么都不做。→ {gameId, image, imageKey, skipped?}"""
    import hashlib
    from core import trace
    from build import prune_runtime_extras, snapshot
    gid = str(c.r.get("gameId") or "").upper()
    root = Path(c.r.get("productRoot") or "")
    if not gid:
        raise Failure("没给游戏号。", code="package_failed")  # 非玩家句
    if not (root / "main.npdm").is_file():
        raise Failure(f"产物根里没有程序描述（{root}）。", code="package_failed")  # 非玩家句
    if not (root / "shaders/direct/keys.tsv").is_file():   # 直连库没有 / 出成 0 键：收进来也是首遇现编，不如当场说清
        raise Failure(f"产物根里没有直连着色器库（{root}）。", code="package_failed")  # 非玩家句
    game = c.game()
    image = contained(layout.root_of(c, gid), layout.image_mac(c, gid))
    ident = adopt_identity(root, "", current_shell_id(c))
    if layout.game_info(c, gid).get("adoptedMacFrom") == ident and (image / "manifest.json").is_file():
        trace(c, f"adoptMac：同一份产物（{ident}）已收过，镜像原样留着，跳过")  # 非玩家句
        return dict(gameId=gid, image=str(image), skipped=True)
    temporary, old = image.with_name("mac.partial"), image.with_name("mac.old")
    if temporary.exists():
        layout.remove_tree(temporary)
    make_dirs(temporary.parent)
    try:
        from core import clone_tree
        clone_tree(root, temporary)   # 产物根是出包机组工作根（product() 用 junction 联的）：逐文件拷时跟随软链，收进来是实体文件 / 目录
        prune_runtime_extras(temporary)
        identity = dict(schema=1, target="macos-arm64", source="foreign", productIdentity=ident,
                        engineBundleId=read(Path(c.engine) / "engine.json", {}).get("id"))
        key = hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()[:24]
        manifest = dict(identity, memoryRequirementsVersion=2,
                        memoryRequirementsSha256=(hashlib.sha256((temporary / "addr_need.tsv").read_bytes()).hexdigest()
                                                  if (temporary / "addr_need.tsv").is_file() else ""),
                        engine="S2Arm", gameId=gid, gameName=game["name"], compatibility="unverified",
                        files=snapshot(c, temporary))
        atomic(temporary / "manifest.json", manifest)
        if old.exists():
            layout.remove_tree(old)
        if image.exists():
            os.replace(image, old)
        os.replace(temporary, image)
    finally:
        if temporary.exists():
            layout.remove_tree(temporary)
    if old.exists():
        layout.remove_tree(old)
    layout.update_info(c, gid, imageKey=key, adoptedMacFrom=ident, hostFailed=[])
    return dict(gameId=gid, image=str(image), imageKey=key)


def _swap_pack(c, gid, pack_dir, want):
    """新资源包就位（锁里调）：旧包挪成 .old、新包改名就位、记 ios。→ 旧包目录（可能不在）：由调用方放锁后再删——
    删一整份资源包（上万个文件）在忙的盘上可达分钟级（12-03 真机测试链一次锁里 8 分钟），装机推送在等这把锁"""
    import host_update
    from library import _rm
    image = layout.image_ios(c, gid)
    make_dirs(image)   # 程序件改存专用文件夹（layout.program_store）后，image/ios 不再由存程序件时顺带建
    managed = layout.root_of(c, gid)
    dest, old = image / layout.IOS_PACK, image / (layout.IOS_PACK + ".old")
    if old.exists():
        _rm(c, managed, old)
    from programs import _rename_dir   # 目录改名按 #361 同一套退避重试（Windows 上杀软 / 资源管理器开着刚写完的文件时报 WinError 5 / 32，扫完会放开；#2292 这里原先一次被拒整单失败）
    if dest.exists():
        _rename_dir(c, dest, old)
    _rename_dir(c, pack_dir, dest)   # 同一款文件夹内改名（build/ios → image/ios）
    layout.hide(dest)
    if (image / layout.LEGACY_IOS_PACK).exists():   # 旧库留下的 pack/（没被 ios_pack 改过名的）：新资源包已在 .pack，旧的删掉
        _rm(c, managed, image / layout.LEGACY_IOS_PACK)
    compat = host_update.engine_compat(c) or {}
    from rewrite_refresh import game_bid, rewriter_id, tables_id   # 这次的改写产物出自哪版改写器 / 哪份逐款表：以后变了，更新手机时只核记号不同的款（rewrite_refresh.py）
    import patches
    mark = {k: v for k, v in patches.packed(c, gid).items() if k != "gid"}   # 这次出包带进改写的补丁记号（patches.packed_mark）
    import xlate_affected   # 出这份库的翻译器指纹记进兼容记录（ios.xlateFp）：以后按它对翻译器修复清单定位置
    from sgrade_bf import BF_GEN   # 这次的直连库出自本引擎翻译器：可读瓦片版代数（S 级升级按它判要不要补 _bf，pack/jobs/sgrade_bf.py）
    layout.update_info(c, gid, ios=dict(shellId=current_shell_id(c), pack=want, rewriterId=rewriter_id(c), tablesId=tables_id(c, game_bid(c, gid), gid), bfGen=BF_GEN, libGen=host_update.LIB_GEN, builtBy=host_update.built_by(c), **compat, **mark, **({"xlateFp": fp} if (fp := xlate_affected.lib_xfp(dest / "shaders/direct")) else {})))   # libGen：直连库内容代数（host_update.LIB_GEN）
    return old


def drop_iphone_delivery(c, gid):
    """只出 Apple TV（#1459）：电视包是从 iPhone 那份派生的，派生完把这次顺带交付的 iPhone 资源包与 game.json 的 ios 记录撤掉，
    游戏库不再显示「可装到 iPhone」。只在出包前这款没有 iPhone 包时调（原来就有的不动）。电视资源包里的 game.img 是硬链接、
    Mac 运行版本合并到这份 game.img 也是硬链接（onerom），删掉 iPhone 这个名字不丢数据；程序件（常驻 .programs）电视照样要用，不动"""
    from library import _rm
    image = layout.image_ios(c, gid, create=False)
    if image.is_dir():
        _rm(c, layout.root_of(c, gid), image)
    d = layout.game_dir(c, gid)
    info = read(d / layout.GAME_JSON, {})
    if "ios" in info:
        info.pop("ios")
        atomic(d / layout.GAME_JSON, info)


CONSUME_MARK = ".img_consume_inflight"   # 出包工作目录里：写 IMG 正在边写边删产物根 RomFS（#746），写成功才删


def clear_build(c, gid):
    """清掉这款整个出包工作目录（留出包日志），同出包成功的收尾；重试从解包重做"""
    from library import _build_entries, _rm
    for p in _build_entries(c, gid):
        _rm(c, layout.root_of(c, gid), p)


def drop_half_consumed(c, gid):
    """写 IMG 边写边删到一半被打断（取消、启动器被关、进程被杀，来不及走失败清理）：标记还在 = 产物根 RomFS 已删掉一部分，
    而 romfs.s2aidx 等阶段产物还按完整的列着——接着出会在写 IMG 时报「romfs.s2aidx 里的 X 不在 game.img 的 RomFS 段，也不在覆盖层」，
    或者更糟、少了文件的包照出。看到标记就清掉整个出包工作目录（解包在游戏库 cache/ 里，不在这里，不受影响），从播种重出"""
    mark = layout.ios_work(c, gid, create=False) / CONSUME_MARK
    if mark.exists():
        c.emit("message", "上次写单一 IMG 时被打断，产物根的 RomFS 已删掉一部分：清掉出包中间产物，这次从头出")
        clear_build(c, gid)


def to_img(c, gid, root, pack_dir, consume=None, virtual=False):
    """资源包就地转单一 IMG 形态（v0.3.0，pack/img.py convert）：游戏原始资源进 game.img（之后字节不变），着色器库 / 覆盖层照旧按文件。
    多程序合集的 programs/ 一并进 IMG（#1545）。转失败 = 出包失败（不交一半）。
    consume：None = 出包收尾的规矩（不接着出别的平台就边写边删产物根 RomFS）；adoptProduct 传 False（产物根是别处的来源，不动）。
    virtual：只写虚拟描述 game.img.v、不落整份 game.img（pack/img.py VIRTUAL；adoptProduct 传 True）"""
    c.begin("把游戏资源写成单一 IMG（game.img）")
    # 按作业分份（#1880）：原先所有游戏、所有作业共用一份 logs/img.log 追加写，失败摘要取它末尾 16000 字节、归因也读它，
    #   前一款写 IMG 的输出（别的游戏的路径、它当时的盘满）串进这一款的失败里。<作业号>-img.log 归这次作业：诊断包、错误摘要都按作业号收
    log = c.logs / (c.task + "-img.log")
    # 边写边删解包出来的 RomFS（#746）：出包收尾本来就清掉整个出包工作目录（prune_unless_follow_up），提前到写 IMG 时，峰值少一整份游戏大小。
    #   同一款接着还要出别的平台（followUp）要留着解包，不删；盘够放得下（library.kept_room）也不删，留给下一次出包
    if consume is None:
        from library import kept_room
        game = next((g for g in c.catalog()["games"] if g["id"] == gid), None)
        consume = c.r.get("followUp") is not True and not (game and kept_room(c, game))
    mark = layout.ios_work(c, gid) / CONSUME_MARK
    if consume:
        from library import drop_kept_mark
        drop_kept_mark(c, gid)   # 上次留下的解包这次要删掉一部分：不再算留着的
        mark.write_text(c.task, encoding="utf-8")   # 进程被杀、来不及走下面的清理时，下次出包靠它认出产物根已残缺（drop_half_consumed）
    # --work 给整个出包缓存 build/（不是 build/ios）：共用解包 build/extract 也在里面，它的 romfs.std 和产物根那份是硬链接（NTFS）/ 克隆（APFS），
    #   不删它边写边腾腾不出空间——#2164：Windows 上镜像硬链接数 2，img.py 退回从头整份拷，峰值多一整份 RomFS（25 GB），空间预检按「不另占」放行后写满盘。
    #   build/ 下这些出包成功本来整个删（prune_build），失败 / 被杀也整个清（clear_build / drop_half_consumed），提前删不丢东西
    try:   # 走 c.run：它每秒读 S2A_PROGRESS，img.py 按已写字节报进度，出包页这一步有进度条（几十 GB 要写一两分钟）
        c.run([os.sys.executable, "-X", "utf8", "pack/img.py", "convert", str(root), str(pack_dir), "--gid", gid.upper(), *(["--consume", "--work", str(layout.build_dir(c, gid))] if consume else []), *(["--virtual"] if virtual else [])],
              log, c.env(), cwd=c.engine)
    except BaseException as e:
        # 解包已删了一部分：清掉整个出包工作目录（同出包成功的收尾），重试从解包重做，不拿残缺的产物根接着出。
        #   取消（Cancelled）同样要清——原先只认 Failure，取消后重试接着用删了一半的产物根，写 IMG 报「romfs.s2aidx 里的 X 不在 RomFS 段」
        if consume:
            clear_build(c, gid)
        if not isinstance(e, Failure):
            raise
        from errors import cause_facts, classify_failure, player_words, tool_reason
        if e.code == "tool_exit":
            # 退出码留在原因里（#2295：img.py 一行没打就退，原因只剩一行工具链记录，退出码 / 是否被信号结束都丢了）。c.run 已把信号折成 128 + 信号号
            rc = getattr(c, "last_rc", None)
            sig = f"，即被信号 {rc - 128} 结束、没来得及留下输出" if isinstance(rc, int) and 128 < rc < 160 and os.name != "nt" else ""  # 非玩家句
            reason = "写单一 IMG（game.img）失败" + (f"（退出码 {rc}{sig}）" if rc is not None else "") + "：" + tool_reason(log)  # 非玩家句
        else:   # 阶段超时、输出未关闭等：c.run 自己的话就是原因，不拿日志末行盖掉
            reason = "写单一 IMG（game.img）失败：" + str(e)  # 非玩家句
        # 日志确凿根因（盘满等，errors.LOG_CAUSES）照归：原先一律 package_failed，玩家看到的是英文原句「[Errno 28] No space left on device」
        code, why = classify_failure("img", log, (reason,))
        if code == "package_failed" and re.search(r"\[Errno 13\]|\bPermissionError\b|\[WinError (?:5|32|33)\]", reason):
            # 写的都是游戏库里这款的文件（game.img、RomFS 镜像）：被拒 = 别的程序拿着 / 文件夹被保护（D-X5JB），归 permission_denied（Windows 有自己的下一步）
            code, why = "permission_denied", why + "；按原文「拒绝访问」归 permission_denied"  # 非玩家句
        if code == "package_failed":
            raise Failure(reason, code=code, internal=why) from e
        said, advice = player_words(code, log, (reason,))
        raise Failure(said, code=code, advice=advice, internal=reason + "\n" + why, facts=cause_facts(code, log)) from e
    mark.unlink(missing_ok=True)


def current_shell_id(c):
    r = subprocess.run([os.sys.executable, "-X", "utf8", "-c", "from pack.shell.manifest import current_id; print(current_id())"], cwd=c.engine, env=c.env(), capture_output=True, text=True)
    if r.returncode or not r.stdout.strip():
        raise Failure("算不出本引擎的壳编号：" + ((r.stderr or "").strip().splitlines() or ["?"])[-1], code="tool_missing")  # 非玩家句
    return r.stdout.strip()


def built_shell(c):
    """这次组容器实际用的预编壳 → (壳目录, 壳号)。壳号读这份壳 manifest 的 details.shellId（组进 ipa 的就是它），读不到才退回本树壳号：
    开发请求给了 shellDir（或发版应用里的 Shell/ 与引擎不同版）时两者会不同——回报 / 设备记录 / 兼容判断都按实际组进去的那份，
    不按树算（11-17：toShell 一直报树的壳号，手机上装的却是请求给的旧壳，排查方向错了约 5 小时）"""
    sid = current_shell_id(c)
    shell = Path(container_shell(c, sid))
    got = ((read(shell / "manifest.json", {}) or {}).get("details") or {}).get("shellId")
    return shell, (got or sid)


def container_shell(c, sid):
    """容器用的预编壳：发版（Windows / Mac 发版应用）= 应用自带 Shell/；开发树 = 本树壳编号的本机缓存 <S2A_RUN_ROOT>/s2arm/cache/shell/<壳编号>（打 iPhone 包时 pack/ipa.sh 出 / 取的同一份）"""
    if os.name == "nt" or LINUX or c.r.get("engineBundle") or c.r.get("shellDir"):
        return bundled_shell(c)
    d = Path(c.env().get("S2A_RUN_ROOT") or Path.home() / ".s2arm/run") / "s2arm/cache/shell" / sid
    if not (d / "manifest.json").is_file():
        raise Failure("本机还没有这一版的预编壳：先给这款「打 iPhone 包」（会出壳），再装到 iPhone。", code="tool_missing")
    return d


def product_root(c, gid):
    """这款的现行产物根（打包流程的工作目录）；不存在 → None"""
    from build import oneclick_kuan
    out = layout.ios_work(c, gid, create=False)
    r = out / "work/pkg/product" if (os.name == "nt" or LINUX) else layout.current_root(c, out / "roots" / (oneclick_kuan(c, gid) + layout.CURRENT))   # Windows/Linux：Python 一键出包的工作根（现行各项联接 + 直连库，oneclick_win.product）
    return resolve_path(r) if r is not None and (r / "main.npdm").is_file() else None


def usable_kit(c, gid, sid, failed=()):
    """这款的容器件能不能放进本版壳 → 路径 | None。本壳出的直接用；别的壳出的，新宿主认得它（host_update：宿主读产物约定号 + 直连链号）
    且这台手机没对本壳装回过上一版（failed）也用——只换宿主，不用重新打 iPhone 包"""
    import host_update
    kit = layout.ios_kit(c, gid)
    if not (kit / "main.npdm").is_file():
        return None
    ios = layout.program_info(c, gid)   # 游戏文件夹被删了也读得到（专用文件夹的那份）
    if ios.get("shellId") == sid:
        return resolve_path(kit)
    want = host_update.engine_compat(c)
    have = dict(hostAbi=ios.get("hostAbi", 1), dmshChain=ios.get("dmshChain", host_update.LEGACY_CHAIN))
    return resolve_path(kit) if want and have == want and sid not in failed else None


def write_container_ipa(c, app, ipa, log):
    c.run([os.sys.executable, "-X", "utf8", "-B", c.engine / "pack/app_bundle.py", "write_ipa", app, ipa], log, c.env())


def container_custom(c):
    """容器里各款的显示名和封面：改过的用玩家的；custom = False 的给原名原图，已经带着旧自定义的容器条目靠它恢复。"""
    from library import game_custom
    out = {}
    for game in c.catalog()["games"]:
        custom = game_custom(c, game["id"])
        original = layout.path(c, game["id"], "cover.jpg", create=False)
        cover = custom["cover"] or (original if original.is_file() else None)
        out[game["id"]] = dict(custom=bool(custom["name"] or custom["cover"]), name=custom["name"] or game.get("name") or "", cover=str(cover) if cover else "")
    return out


def incompatible_message(text, gid, names):
    """各款地址空间类型不一致（pack/ship_ext.py container 的红行「…装不进同一个窗口：<游戏号> 类型 <t>、…」）→ 点名手机上和这款类型不同的那几款（#1132：原先只说「删掉不兼容的那款」，玩家不知道是哪款）。
    读不出红行就退回原句。gid 为 None（只组手机上已有的几款）时按游戏库名字列出各类型分组"""
    m = re.search(r"装不进同一个窗口：(.+)", text)  # 非玩家句
    kinds = dict(re.findall(r"([0-9A-Fa-f]{16}) 类型 (\d+)", m.group(1))) if m else {}  # 非玩家句
    kinds = {g.upper(): t for g, t in kinds.items()}
    name = lambda g: "「" + names.get(g, g) + "」"
    if gid and gid.upper() in kinds:
        mine = kinds[gid.upper()]
        others = [g for g, t in kinds.items() if t != mine]
        if others:
            return (f"{name(gid.upper())}和手机上的{''.join(name(g) for g in others)}地址空间类型不同，放不进同一个 App。"
                    f"要装这款，先从 iPhone 删掉{''.join(name(g) for g in others)}再装。")
    if len(set(kinds.values())) > 1:
        groups = {}
        for g, t in kinds.items():
            groups.setdefault(t, []).append(name(g))
        return "这几款游戏地址空间类型不同，放不进同一个 App：" + " / ".join("".join(v) for v in groups.values()) + "；只能留其中一组。"  # 非玩家句
    return "这款和手机上已有的游戏地址空间类型不同，放不进同一个 App。"


def assemble(c, gid, others=(), *, failed=(), root=None, dest=None, agreed=None, standalone=False):
    """现组容器（一个 App 装多款）：本版 iPhone 壳 + 这款和 others（这台手机上已有的各款）的容器件（pack/ship_ext.py container），出 S2Arm.app + S2Arm.ipa 到 dest
    （缺省游戏库同盘临时目录，由调用方装上后再放到默认位置根）。不再在上一次的底包上加款：底包和各款镜像会不一致，且换壳时要整包重出。
    gid 为 None：只组 others（从手机删一款）。哪款放不进本壳（不是本壳出的、新宿主也不认得）就报 container_stale 点名，不装半套；
    游戏库里已删的款不再带（手机上的存档还在）。root / dest：出包重叠早装用（旁路刚完成的产物根，出到临时目录）。
    agreed：设备记录 staleAgreed（#479，{壳号: [游戏号]}）——这台手机在本版壳上同意过「这次不带」的；带不进的都在里面就不再问，照不带它们装。换了壳号重新问
    → (ipa, 全部款, 壳号)。Windows 不签（--sign none，交给 plumesign）；Mac 自签，装机时再按玩家团队重签。
    standalone：独立 App（install.put_app，只这一款）——主屏名取游戏自带标题、图标取这款的（ship_ext container --standalone）"""
    import host_update
    shell, sid = built_shell(c)
    roots = {}
    if gid:
        gid = gid.upper()
        roots[gid] = Path(root) if root else usable_kit(c, gid, sid, failed)
        if roots[gid] is None:
            raise Failure("这款的 iPhone 版不是这一版 S2Arm 出的（或还没出）：先「打 iPhone 包」，再装到 iPhone。", code="container_stale")
    in_library = {g["id"].upper() for g in c.catalog()["games"] if not g.get("hidden")}   # 从游戏库删掉的（hidden）按已删处理：不再放进容器
    stale, deleted, missing = [], [], set()
    names = {g["id"].upper(): g.get("name") or g["id"] for g in c.catalog()["games"]}
    for g in others:
        g = g.upper()
        if g in roots:
            continue
        if g not in in_library:   # 玩家已从游戏库删掉：重出不了，也不该挡住别的游戏
            deleted.append(g)
            continue
        roots[g] = usable_kit(c, g, sid, failed)
        if roots[g] is None:
            stale.append(names.get(g, g))
            if not layout.has_ios_kit(c, g):
                missing.add(g)
    stale_ids = [g for g in roots if roots[g] is None]
    agreed = {a.upper() for a in ((agreed or {}).get(sid) or [])}
    if any(g not in agreed for g in stale_ids) and c.r.get("acceptStale") is not True:   # 认得出的风险（v0.3.1 装机原则）：问玩家，确认后这次先不带它们照装，不替他拒
        # 两种原因分开说（#479）：这台电脑上根本没有它的 iPhone 版（别的电脑出的 / 删了）、有但是旧版 S2Arm 出的（新版认不得，要重新打 iPhone 包）
        #   每行一个固定句式（游戏名进 {0} 占位），界面按 Localizable.json 逐行翻
        lost = "".join("「" + names.get(g, g) + "」" for g in stale_ids if g in missing)
        old = "".join("「" + names.get(g, g) + "」" for g in stale_ids if g not in missing)
        lines = ["手机上有几款游戏这次放不进同一个 App。"] + ([f"这台电脑上没有它们的 iPhone 版：{lost}"] if lost else []) \
            + ([f"它们是旧版 S2Arm 出的 iPhone 版，新版认不得，要重新「打 iPhone 包」：{old}"] if old else []) \
            + ["确认继续的话，这次先不带它们照装，它们的存档和资源都留在手机上，之后给它们「打 iPhone 包」再装一次就回来。同意一次后，这台手机在这一版 S2Arm 上不再为它们问。"]
        raise Failure("\n".join(lines), code="container_stale", internal=" ".join(stale_ids))
    if stale:
        for g in stale_ids: roots.pop(g)
        c.diagnostic("「" + "」「".join(stale) + "」这次没放进新版 S2Arm（要按新版重新出包）；手机上的存档和资源都还在，给它们各「打 iPhone 包」再装一次就回来。",  # 非玩家句
                      code="container_stale", severity="warning")
    if deleted:
        c.diagnostic("「" + "」「".join(deleted) + "」已从游戏库删除，新版 S2Arm 里不再包含它们；手机上的存档还在。", code="job_failed", severity="warning")  # 非玩家句
    if not roots:
        raise Failure("手机上的 S2Arm 里没有别的游戏了。", code="job_failed")
    icon = c.engine / "launchers/macos/Branding/AppIcon-iOS.png"   # iPhone 用鲜艳版玻璃 S（11-13 维护者：Mac 不动，只换 iOS）；宿主永远用 S2Arm 自己的图标，不退回某款游戏的（游戏图标只进 Games/<游戏号>/）
    if not icon.is_file():
        raise Failure("这个 S2Arm 安装包不完整（缺应用图标），请重新下载 S2Arm。", code="engine_incomplete")
    out = Path(dest) if dest else Path(tempfile.mkdtemp(prefix=".container-", dir=c.library))
    make_dirs(out)
    app, ipa = out / "S2Arm.app", out / "S2Arm.ipa"
    log = c.logs / (c.task + "-container.log")
    shutil.rmtree(app, ignore_errors=True)
    (out / "custom.json").write_text(json.dumps(container_custom(c), ensure_ascii=False), encoding="utf-8")
    # 横图取游戏库那份（导入时作业层抓好，library.store_meta）：组装不联网，Mac / iPhone / Windows 读同一份
    import library
    library.banner_for_export(c, gid)   # 导入后马上出包会赶在后台抓横图前面（#2913，包里永远是方图标）：先等 / 补抓这一款，有上限、抓不到照出
    banners = {g: layout.path(c, g, "banner.jpg", create=False) for g in roots}
    banner_args = [x for g, b in banners.items() if b.is_file() for x in ("--banner", f"{g}={b}")]
    from core import trace
    trace(c, f"组容器开始：{len(roots)} 款（{' '.join(sorted(roots))}）")
    try:
        c.run([os.sys.executable, "-X", "utf8", "-B", c.engine / "pack/ship_ext.py", "container", "--shell", shell, "--out", app, "--bundle-id", standalone_bundle(gid) if standalone else CONTAINER_BUNDLE,
               "--icon", icon, "--sign", "none", "--custom", out / "custom.json", "--host-abi", str(host_update.HOST_ABI),
               "--version", release_version(c.engine), "--display-version", display_version(c.engine),
               *[x for r in roots.values() for x in ("--game", r)], *banner_args, *(["--standalone"] if standalone else [])], log, c.env())
    except Failure as e:
        text = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
        if e.code == "tool_exit" and "地址空间类型不一致" in text:  # 非玩家句
            raise Failure(incompatible_message(text, gid, names), code="container_incompatible") from e
        raise
    sign_container(c, app, log)
    write_container_ipa(c, app, ipa, log)
    trace(c, "组容器结束")
    games = [g["title_id"] for g in json.loads((app / "s2a_catalogue.json").read_text(encoding="utf-8"))["games"]]
    title_mismatch(c, gid, others, games)
    shutil.rmtree(app, ignore_errors=True)
    return ipa, games, sid


def title_mismatch(c, gid, others, games):
    """程序文件（main.npdm 的程序号）和游戏包（导入时 CNMT 的发行号）对不上：游戏文件被改过、或混进了别的游戏的程序（玩家实报）。
    维护者 11-17（玩家自己判断不了的我们替他判，不拦）：设备侧目录按程序号，容器里多出来的程序号恰好一个 → 就是这款，资源包推到程序号的位置
    （记进 c.title_alias，取资源包时 library_id 换回游戏包号），发一条 warning 说清，不再拒绝。认不出是哪个（没多出或多出不止一个）才停"""
    if not gid or gid in games:
        return
    expected = {g.upper() for g in [gid, *others] if g}
    extra = [g for g in games if g.upper() not in expected]
    if len(extra) != 1:
        raise Failure(f"这款游戏的程序文件和游戏包对不上（程序里是 {' '.join(games)}，游戏包是 {gid}），可能是游戏文件被改过或混了别的游戏。请用原版游戏文件重新导入。",
                      code="game_files_mismatch")
    c.title_alias = dict(getattr(c, "title_alias", {}) or {}, **{extra[0]: gid})
    c.diagnostic(f"这款游戏的程序号（{extra[0]}）和游戏包（{gid}）对不上，多半是游戏文件被改过；已按程序号放进设备，照常安装。玩不了时请用原版游戏文件重新导入。",
                 code="game_files_mismatch", severity="warning")


def library_id(c, g):
    """容器里的程序号 → 游戏库里这款的游戏号（title_mismatch 记过的换回去，其余原样）"""
    return (getattr(c, "title_alias", {}) or {}).get(g, g)


def assemble_shell(c, *, dest=None):
    """通用壳：只有壳的容器——本版 iPhone 壳，s2a_catalogue.json 的 games 为空，不带任何一款（各款程序包由
    「推到 iPhone」另推进手机 program/，install.push_game）。出 S2Arm.app + S2Arm.ipa 到 dest（缺省游戏库同盘临时目录）。→ (ipa, [], 壳号)；签名同 assemble"""
    import host_update
    shell, sid = built_shell(c)
    icon = c.engine / "launchers/macos/Branding/AppIcon-iOS.png"
    if not icon.is_file():
        raise Failure("这个 S2Arm 安装包不完整（缺应用图标），请重新下载 S2Arm。", code="engine_incomplete")
    out = Path(dest) if dest else Path(tempfile.mkdtemp(prefix=".container-", dir=c.library))
    make_dirs(out)
    app, ipa = out / "S2Arm.app", out / "S2Arm.ipa"
    log = c.logs / (c.task + "-container.log")
    shutil.rmtree(app, ignore_errors=True)
    c.run([os.sys.executable, "-X", "utf8", "-B", c.engine / "pack/ship_ext.py", "container", "--shell-only", "--shell", shell, "--out", app,
           "--bundle-id", CONTAINER_BUNDLE, "--icon", icon, "--sign", "none", "--host-abi", str(host_update.HOST_ABI),
           "--version", release_version(c.engine), "--display-version", display_version(c.engine)], log, c.env())
    sign_container(c, app, log)
    write_container_ipa(c, app, ipa, log)
    shutil.rmtree(app, ignore_errors=True)
    return ipa, [], sid


def ipa_games(ipa):
    """装机产物里的各款与壳号（读 ipa 里的 s2a_catalogue.json）→ ([游戏号…], 壳号)；读不了 → ([], "")"""
    try:
        with zipfile.ZipFile(ipa) as z:
            name = next(n for n in z.namelist() if re.fullmatch(r"Payload/[^/]+\.app/s2a_catalogue\.json", n))
            cat = json.loads(z.read(name).decode("utf-8"))
        return [g["title_id"] for g in cat.get("games", [])], cat.get("shell_id") or ""
    except (OSError, StopIteration, ValueError, KeyError, zipfile.BadZipFile):
        return [], ""


def sign_container(c, app, log):
    if sys.platform == "darwin":
        c.run([os.sys.executable, "-X", "utf8", "-B", c.engine / "pack/ship_ext.py", "sign", "--app", app, "--sign", "adhoc", "--bundle-id", CONTAINER_BUNDLE], log, c.env())


def drop_from_ipa(c, ipa, gid):
    """从装机产物里摘掉一款（其余各款逐字节不变、不换壳：升级后还没重出的款也能删）→ (临时 ipa, 剩下的款, 壳号)"""
    tmp = Path(tempfile.mkdtemp(prefix=".container-", dir=c.library))
    log = c.logs / (c.task + "-container.log")
    r = subprocess.run(["/usr/bin/ditto", "-x", "-k", str(ipa), str(tmp / "x")] if sys.platform == "darwin" else
                       [os.sys.executable, "-c", "import sys,zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])", str(ipa), str(tmp / "x")], capture_output=True, text=True)
    base = next((p for p in (tmp / "x" / "Payload").glob("*.app") if p.is_dir()), None)
    if r.returncode or base is None:
        shutil.rmtree(tmp, ignore_errors=True)
        raise Failure("手机上的 S2Arm 在游戏库里的那份读不了：先给手机上的游戏各「打 iPhone 包」一次，再删。", code="container_stale")
    c.run([os.sys.executable, "-X", "utf8", "-B", c.engine / "pack/ship_ext.py", "container-drop", "--base", base, "--game", gid, "--out", tmp / "S2Arm.app"], log, c.env())
    sign_container(c, tmp / "S2Arm.app", log)
    write_container_ipa(c, tmp / "S2Arm.app", tmp / "S2Arm.ipa", log)
    cat = json.loads((tmp / "S2Arm.app/s2a_catalogue.json").read_text(encoding="utf-8"))
    return tmp / "S2Arm.ipa", [g["title_id"] for g in cat["games"]], cat.get("shell_id") or ""


def commit_phone_ipa(c, ipa, sid):
    """装上之后放到默认位置根 S2Arm.ipa；换了壳就把原来那份留作 S2Arm.previous.ipa（装回上一版用），同壳直接覆盖"""
    current, previous = layout.phone_ipa(c), layout.phone_ipa(c, previous=True)
    if current.is_file() and ipa_games(current)[1] not in ("", sid):
        os.replace(current, previous)
    os.replace(ipa, current)
    if Path(ipa).parent.name.startswith(".container-"):   # assemble 缺省出到的临时目录
        shutil.rmtree(Path(ipa).parent, ignore_errors=True)


def oneclick_result(path):
    """一键出包事件流（pack/oneclick/oneclick.sh --events）的最后一条 result；没有 / 读不了给 None。坏行跳过（只认整行 JSON）"""
    result = None
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for raw in f:
                try:
                    e = json.loads(raw)
                except ValueError:
                    continue
                if isinstance(e, dict) and e.get("ev") == "result":
                    result = e
    except OSError:
        return None
    return result


DEFAULT_PAIRS = Path(__file__).resolve().parents[1] / "pso_default_pairs.tsv"


def default_pairs():
    """随引擎的常见机型表 pack/pso_default_pairs.tsv（近 30 天玩家诊断里覆盖 ≥80% 玩家的几对：架构、系统大版本、芯片名、占比）→ 设备行。
    一台设备都没见过（纯侧载导出、Windows 出包）时随包管线按它出（12-02 维护者定：导出页不加问句）"""
    out = []
    try:
        for line in DEFAULT_PAIRS.read_text(encoding="utf-8").splitlines():
            f = line.split("\t")
            if len(f) >= 3 and not line.startswith("#") and f[1].isdigit():
                out.append(dict(gpuArch=f[0], os=int(f[1]), model=f[2]))
    except OSError:
        pass
    return out


def pso_targets(c, tgt):
    """随包管线（计算 / 基础）给哪几台设备出 → (设备行, 认不出 GPU 的台数, 来源 selected | paired | default | "")。
    请求里给了 / 连着恰好一台、认出了 GPU → 就那一台；否则 = 这台电脑配对过的全部 iPhone / iPad（devicectl 记得，不在线也算，
    导出到文件夹时玩家装的一般就是它们）；一台都没有（纯侧载、Windows 没有 devicectl）→ 常见机型表 default_pairs。
    原先只认「恰好一台」，没勾设备 / 配对过几台就整段跳过（九成玩家包 0 份，12-02）"""
    if tgt and tgt.get("gpuArch"):
        return [tgt], 0, "selected"
    devs = []
    if not (os.name == "nt" or LINUX):
        import target as tg
        try:
            devs = tg.connected(c)
        except (tg.TargetError, OSError, KeyError, subprocess.SubprocessError):
            devs = []
    known = [d for d in devs if d.get("gpuArch")]
    unknown = len(devs) - len(known)
    if known:
        return known, unknown, "paired"
    dflt = default_pairs()
    return dflt, unknown, "default" if dflt else ""


def pso_env(tgts):
    """设备行 → 出包管线归档的目标对 S2A_PSO_PAIRS（pack/jobs/archs.py：逐对「架构:系统大版本」，不做全组合）。
    每台按它真实的架构 × 大版本（12-02 维护者：iOS 27 设备不认 26 目标的归档，出包按大版本分目录 pipelines.ios<大版本>/ 各出一份）；
    目标表里出不了的对（如 iOS 26 没有 A20 的 g19p）不给，免得整段报红；大版本读不到（0）的只给架构，按 SDK 大版本出。没有设备 → 空"""
    from archs import target_table
    table, pairs = target_table(), []
    for t in tgts or []:
        a = (t or {}).get("gpuArch") or ""
        if not a:
            continue
        try:
            v = int(t.get("os") or 0)
        except (TypeError, ValueError):
            v = 0
        if v <= 0:
            pairs.append(a)
        elif table.get(("ios", v, a), (0, "x"))[1] == "":
            pairs.append(f"{a}:{v}")
    return {"S2A_PSO_PAIRS": " ".join(dict.fromkeys(pairs))} if pairs else {}


NO_PIPELINES = "这款没带上随包管线：出包时没编成"


NO_OFFLINE_SHADERS = ["这款的着色器没能在出包时预编：游戏自己运行起来才生成",
                      "不用做什么，游戏照常能玩。第一次进游戏、第一次到新场景时会边玩边编，会卡一下；编过的会记住，之后就顺了。"]


def offline_shaders_empty(d):
    """Vulkan / OpenGL 款的离线着色器表只有表头（0 支）：游戏运行时才生成着色器，全部要到设备上首遇现编（D-82RV）"""
    d = Path(d)
    if (d / "keys.tsv").is_file() and (d / "keys.tsv").stat().st_size:
        return False
    tabs = [p for p in (d / "vk/vk_shaders.tsv", d / "gl/gl_shaders.tsv") if p.is_file()]
    return bool(tabs) and not any(x.strip() and not x.startswith("#") for p in tabs for x in p.read_text(encoding="utf-8", errors="replace").splitlines())


def no_pipelines_notes(d):
    """直连库目录里有 Metal 直连库、却一份随包管线都没有 → 完成页主区逐条显示的玩家提示（没出什么、有什么影响和怎么办）；别的情形 []。
    看成品本身：出包完成页与之后每次「导出到文件夹」的完成页同一口径"""
    d = Path(d)
    if offline_shaders_empty(d):
        return list(NO_OFFLINE_SHADERS)
    if (d / "runtime_only.txt").is_file() or not any(p.is_file() for p in d.glob("b-*/lib.idx") if not p.parent.name.endswith("-vk")):
        return []
    if any(any(p.glob("p*.mtl4archive*")) for p in d.glob("pipelines*")):
        return []
    import errors
    return [NO_PIPELINES, errors.RECOVERY["base_pipelines_missing"]]


PIPELINE_FAIL = ".stage_direct_cpso.fail.log"   # 产物根：出包阶段两个管线工具的 --fail-log（pack/stage_direct_cpso.sh；Windows / Linux pack/orch/oneclick_win.py cpso）


def pipeline_failures(c, root):
    """随包管线没编成的每支 / 每对完整输出（出包阶段只落失败的）→ 拷进本任务日志 <任务>-pipelines-fail.log：诊断包按任务收日志目录，
    完成页这几条提醒的「打开日志」「复制错误摘要」也指它（产物根收尾会清，诊断包不收产物根）。12-24 玩家版出包一对 metal-tt 退出 1，
    读数只剩一行「applegpu-nt command failed」，原因要靠我们的机器复现。→ 日志路径；没有失败 / 读不出 → None"""
    try:
        text = (Path(root) / PIPELINE_FAIL).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    if not text.strip():
        return None
    dest = c.logs / f"{c.task}-pipelines-fail.log"
    try:
        make_dirs(dest.parent); dest.write_text(text, encoding="utf-8")
    except OSError:
        return None
    return dest


def compute_failures(log):
    """失败原文里计算管线的段数（cs_pipelines.py fail_record 段头「=== 计算管线 <键>…」）；没有原文 → 0"""
    try:
        return sum(1 for line in Path(log).read_text(encoding="utf-8", errors="replace").splitlines() if line.startswith("=== 计算管线 ")) if log else 0   # 非玩家句
    except OSError:
        return 0


def base_pipelines_note(c, root, tgts, unknown, src="", win=None):
    """出包收尾：这款有 Metal 直连库、包里却一份随包基础管线都没有 → 完成页明说没带上、为什么（不拦出包）；
    Windows 出包机的 Metal 工具出不了某个系统大版本（12-02：Windows 出包机的 32023.850 出不了 iOS 27）→ 明说缺了哪个大版本；
    计划就是 0 对的大版本（计数文件「0 / 0」：没有可提前编的，什么都没失败、玩家也没有可做的）不提，出包日志里有一行；
    按常见机型表出的 → 明说出了哪几款、别的设备会现编。原先这一段出不了只在出包日志里打一行黄字（12-02 维护者：失败不许悄悄用旧的）"""
    d = Path(root) / "shaders/direct"
    if (d / "runtime_only.txt").is_file() or not any(p.is_file() for p in d.glob("b-*/lib.idx") if not p.parent.name.endswith("-vk")):
        return None
    have = {p.name for p in d.glob("pipelines*") if any(p.glob("p*.mtl4archive*"))}
    out, flog = [], pipeline_failures(c, root)
    cs = compute_failures(flog)
    flog = {"log": flog} if flog else {}   # 有失败原文才指过去：没有时照旧指本任务日志
    if cs:   # 计算管线没编成：基础管线计数（.stage_direct_cpso.count）只记基础管线，原先只有计算管线失败时完成页一句不提
        cs = f"这次有 {cs} 支计算管线没编成，用到它们的画面第一次遇到要手机现编"
        c.diagnostic(cs, code="base_pipelines_partial", severity="warning", **flog)
    cs = [cs] if cs else []
    win = os.name == "nt" if win is None else win
    try:
        rows = (Path(root) / ".stage_direct_cpso.count").read_text(encoding="utf-8").splitlines()
    except OSError:
        rows = []
    none = {r.split("\t")[0] for r in rows if r.split("\t")[1:] == ["0", "0"]}   # 没有可提前编的
    tool = {r.split("\t")[0] for r in rows if r.split("\t")[3:4] == ["tool"]}   # 这台的 Metal 工具不认这个系统版本（oneclick_win.cpso 记的）
    if tgts and none:
        tgts = [t for t in tgts if not {f"pipelines.ios{int(t.get('os') or 0)}", "pipelines"} & none]
        if not tgts and not have:
            return "；".join(cs) or None
    if tgts and (win or have):   # 要的系统大版本里有没出的（全没出走下面那几句）
        miss = sorted({int(t.get("os") or 0) for t in tgts} - {int(n[len("pipelines.ios"):]) for n in have if n[len("pipelines.ios"):].isdigit()} - {0}, reverse=True)
        if miss and (win or any(n.startswith("pipelines.ios") for n in have)):
            by_tool, failed = (", ".join(f"iOS {v}" for v in miss if (f"pipelines.ios{v}" in tool) == t) for t in (True, False))
            whys = [f"这次没带上 {by_tool} 的随包管线：这台电脑的 Metal 开发工具还不支持这个系统版本，这些设备首次进游戏时会现编画面、卡一会儿；要完整的随包管线，请用 Mac 或 Linux 出包"] if by_tool else []
            whys += [f"这次没带上 {failed} 的随包管线：出包时没编成"] if failed else []
            for why in whys:   # 原因只认出包阶段记下的：12-13 Windows 上路径带空格、支支没编成，原先一律说成工具版本不支持
                c.diagnostic(why, code="base_pipelines_missing", severity="warning", **flog); out.append(why)
    if have and src == "default":
        by = {}
        for t in tgts:
            by.setdefault(int(t.get("os") or 0), []).append(t.get("model") or t["gpuArch"])
        names = " · ".join(f"iOS {v}: " + ", ".join(dict.fromkeys(m)) for v, m in sorted(by.items(), reverse=True) if f"pipelines.ios{v}" in have)   # 不带中文标点：译文里原样嵌
        why = f"随包管线按常见机型出了：{names}；你的设备不在其中的话，首次遇到的画面会现编"
        c.diagnostic(why, code="base_pipelines_default", severity="warning"); out.append(why)
    part = []   # 出了但没出全的（出包阶段在产物根写 .stage_direct_cpso.count：目录名 \t 出 \t 共，base_pipelines.py --count）：12-09 一款 23 对只出 2 对，原先包里有就不提
    for row in sorted(rows):
        try:
            v, got, total = row.split("\t")[:3]; got, total = int(got), int(total)
        except ValueError:
            continue
        if 0 < got < total:
            v = v[len("pipelines."):]
            part.append(f"{'iOS ' + v[3:] if v.startswith('ios') else 'macOS ' + v[5:] if v.startswith('macos') else 'Mac'}: {got} / {total}")   # 不带中文标点：译文里原样嵌
    if part:
        why = f"这次随包管线只出了一部分（{' · '.join(part)}），没编成的画面第一次遇到要手机现编"
        c.diagnostic(why, code="base_pipelines_partial", severity="warning", **flog); out.append(why)
    if have or out:
        return "；".join(out + cs) or None
    if unknown and not tgts:
        why = "这款没带上随包管线：电脑上的 Xcode 认不出要装的设备的 GPU，请把 Xcode 更新到最新版"
    elif not tgts:
        why = "这款没带上随包管线：导出时没选要装的设备，这台电脑也没连过 iPhone / iPad"
    else:
        why = NO_PIPELINES
    c.diagnostic(why, code="base_pipelines_missing", severity="warning", **flog)
    return "；".join([why] + cs)


def resolve_target(c):
    """目标设备（只用来提示地址窗口，一包通用）：请求里给了（前端：连着的设备或玩家选的机型）就用它；没给就认连着的那一台。
    目标有什么问题都不拦出包（预检清单 #39–#42，11-13 维护者：别预先判断拦玩家）：认不出 GPU、SDK 比目标旧、读不出 SDK、
    目标芯片太老 / 系统太低——包本身照出、一包通用，能装哪台由装机那一步说；看得出的问题记一条提醒（severity warning）给玩家看"""
    import target as tg
    want = c.r.get("target") or {}
    try:
        if not want:
            devs = [d for d in tg.connected(c) if d.get("gpuArch")]
            # 连着几台同架构、同系统大版本的设备 = 同一个目标
            devs = list({(d["gpuArch"], d["os"]): d for d in devs}.values())
            if len(devs) != 1:
                return None
            want = devs[0]
        if not want.get("gpuArch"):
            # 所用 Xcode 认不出目标的 GPU（新机型比 Xcode 的设备特征库新，诊断 D-6FTP iPhone19,7）：一包通用，目标只用来提示地址窗口（读 os）
            return dict(want)
        return tg.check(want, tg.os_choices(c.env())[0])
    except tg.TargetError as e:
        if want and e.code == "target_unsupported":   # 那台设备跑不了这个包：照出，提醒一句（装到别的设备照样能用）
            c.diagnostic(str(e), code=e.code, severity="warning")
        return dict(want) or None


# 只登记 oneclick.sh 实际 lap 阶段；子步骤从各自产生错误的脚本取，不虚构事件名。
ONECLICK_PHASES = {
    "认游戏": None, "解包": "unpack", "播种": "seed",  # 非玩家句
    "刷新各阶段": None, "出包": None, "交付": None,  # 非玩家句
    "安卓出包": None,  # 非玩家句
}

# pack/ipa.sh 的 fail 前缀。只匹配外层失败原因，detail 内的同名文字不参与归因。
PACKAGE_FAILURE_PREFIXES = (
    ("签名失败", "sign"), ("自签失败", "sign"), ("签名核实", "sign"),  # 非玩家句
    ("签名里没有「提高内存上限」权限", "sign"), ("签名含私有 JIT 键", "sign"),  # 非玩家句
    ("出壳失败", "host"), ("预编壳组装失败", "host"), ("组装没产出", "host"),   # 11-04 全外置：原「make ios 失败 / 没产出」  # 非玩家句
    ("资源包失败", "seed"), ("资源包核对", "seed"),  # 非玩家句
    ("直连库不全", "seed"),   # 产物根直连库真残缺（#11：原先落成 package_failed「原因没认出来」）  # 非玩家句
)


def _log_identity(path):
    try:
        st = path.stat()
        return st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns
    except OSError:
        return None


def _new_refresh_red(path, before):
    """只读本轮刷新实际更新的日志；不把上次失败归给新任务。"""
    if path is None or _log_identity(path) == before:
        return None
    try:
        with open(path, "rb") as stream:
            stream.seek(0, 2)
            stream.seek(max(0, stream.tell() - 16000))
            lines = stream.read().decode("utf-8", errors="replace").splitlines()
        red = [line.strip() for line in lines if "【红】" in line]  # 非玩家句
        return red[-1] if red else None
    except OSError:
        return None


def _package_failure_phase(reason):
    detail = reason.removeprefix("出包失败：").strip()  # 非玩家句
    detail = re.sub(r"^【红】[^\r\n]*? 出包：", "", detail, count=1).lstrip()  # 非玩家句
    # ipa.sh.fail 会再包住 iml_check / verify 自带的红行；只剥子原因开头，保留摘要原文。
    detail = re.sub(r"^(?:【红】|🔴)\s*", "", detail, count=1)  # 非玩家句
    return next((phase for prefix, phase in PACKAGE_FAILURE_PREFIXES if detail.startswith(prefix)), None)


def oneclick_failure(events, milestone, log, *, refresh_log=None, refresh_before=None):
    from errors import cause_line, classify_failure, player_reason, player_words, refresh_stop_phase, tool_reason
    name = "未记录阶段"  # 非玩家句
    result = None
    try:
        with open(events, encoding="utf-8", errors="replace") as stream:
            for raw in stream:
                try:
                    event = json.loads(raw)
                except ValueError:
                    continue
                if not isinstance(event, dict):
                    continue
                if event.get("ev") in ("stage", "stage_begin") and isinstance(event.get("name"), str):
                    name = event["name"]
                elif event.get("ev") == "stage_end":
                    # 已完成的上一阶段不是随后未知失败的归因；显式失败结束才保留。
                    name = event["name"] if event.get("ok") is False and isinstance(event.get("name"), str) else "未记录阶段"  # 非玩家句
                if event.get("ev") == "result":
                    result = event
    except OSError:
        pass
    phase = ONECLICK_PHASES.get(name)
    reason = result.get("msg") if result and result.get("ok") is False else None
    if not isinstance(reason, str) or not reason.strip():
        reason = tool_reason(log)
    if name == "出包":
        phase = _package_failure_phase(reason)
    elif name == "刷新各阶段":  # 非玩家句
        # oneclick 会从 result.msg 滤掉「刷新停在」行；回到本轮 refresh.log 找生产方的子阶段。
        red = _new_refresh_red(refresh_log, refresh_before)
        if red and "刷新停在" in red:  # 非玩家句
            # 未登记的终止子阶段保持宽错误码，不从更早的红行或残留标签猜原因（errors.refresh_stop_phase）。
            phase = refresh_stop_phase(red)
        if red and red not in reason:
            reason += "；" + red
    # 日志确凿根因（盘满 / 缺 Metal / 缺工具）先于阶段映射；读一键出包输出尾 + 原因里点名的 refresh.log → 其红行点名的子日志（errors.gather_evidence）。
    # 本轮 refresh.log 没更新过（_log_identity 未变）就不读，旧失败不归给新任务。
    fresh_refresh = refresh_log if refresh_log is not None and _log_identity(refresh_log) not in (None, refresh_before) else None
    texts = (reason,) + ((str(fresh_refresh),) if fresh_refresh else ())
    code, why = classify_failure(phase, log, texts)
    said, advice = player_words(code, log, texts)
    cause = cause_line(fresh_refresh) if fresh_refresh else None   # 刷新里失败阶段自己的红行（带子命令原文），错误摘要按「失败原文：」取（report.build）
    more = "\n失败原文：" + cause if cause and cause not in reason else ""  # 非玩家句
    # 上屏只放玩家话术；阶段 / 红行原文 / 归因依据进 internal → 诊断 detail（「复制错误摘要」带走）
    return Failure(said, code=code, advice=advice, internal="一键出包失败（" + name + "）：" + reason + more + "\n" + why)  # 非玩家句
