#!/usr/bin/env python3
"""Android game package: the 资源包 v2 data directory (pack/pack.py format) plus the
Android-rewritten modules, all under one index.

  make_pack.py <out dir> --root <product root> [--force]
  make_pack.py <out dir> --synthetic [--force]             a test package with no game data

An existing <out dir> is replaced only when it is a package (manifest.json version 2 next to
index.tsv); anything else is refused unless --force, so a mistyped path never deletes a
product root or game data.

Layout = what pack/ipa.sh packs (exefs/main.npdm, romfs/, romfs.s2aidx, ctl/control.nacp,
systemdata/, aoc.tsv, aoc/, shaders/) + modules/: <module>.patched.bin / .fixups.tsv /
.gates.tsv (/ .widen.tsv) from runtime/rewriter with S2A_TARGET=android, main.npdm and the
widen tables. index.tsv lists every file as path<TAB>bytes<TAB>sha256; game-build-artifact.json
(A0 v1, android/contracts; contentRoot = sha256-<index hash>) sits beside it, outside
the index it names; manifest.json ({"version": 2, files, total, index_sha256}) is written last,
so its presence means complete. ctl/control.nacp is required (the artifact's title id).
pack/pack.py writes the same format but clones files with macOS clonefile; this copies.
Rewriting uses the shared host C CLI (pack/rewriter.py); the Python rewriter was removed 10-31.
Game files, keys and firmware never go into the repository: packages are built from the
player's own dumps (pack/nx_unpack) and stay outside it."""
import argparse, datetime, hashlib, importlib.util, json, os, re, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, HERE)   # filecopy.py / direct_library.py 与本脚本同目录；测试用 importlib 从路径载入本脚本时 sys.path 里没有它们
from filecopy import copy_file   # noqa: E402
from game_resource_rows import GameResourceRows   # noqa: E402
import direct_library   # noqa: E402  F5.2：图形描述的文件清单与离线库校验只有这一份实现
sys.path.insert(0, os.path.join(REPO, 'tools'))
from module_order import load_order   # noqa: E402  Horizon 装载序（main → subsdk0..N → sdk）：排序规则只有这一份
from progress import Ticker   # noqa: E402  出包进度协议（S2A_PROGRESS）的写端

COPY_STAGE = '打包游戏资源'   # 拷资源 + 算摘要的字节计数；package.py 开头按同名先报 0（整单进度按本步各计数平均，后出现的计数要先占位）
REWRITE_STAGE = '改写游戏程序（字节）'   # 改写各模块的字节计数（（字节）结尾 = 界面按字节显示）；package.py 开头同样先报 0
MODULES = ['main', 'sdk'] + [f'subsdk{i}' for i in range(10)]
REWRITE_ABI = 'android-sp-safe-v1'   # nothing stashed below sp (fixups "# REWRITE_ABI"); BootContract requires it
RUNTIME_VERSION = '0.1.0'
# 直连（NVN->Vulkan）产物：requiredFeatures 里唯一允许出现的能力，descriptor 位置由 BootContract 固定。
GRAPHICS_FEATURE = 'org.s2arm.graphics.v1'
GRAPHICS_MANIFEST = direct_library.DESCRIPTOR_REL
DIRECT_ABI = 1                      # native/direct/s2a_direct.h S2A_DIRECT_ABI


def load_graphics(path):
    """Read and check a graphics.v1.json; the rules live in direct_library.load_descriptor, the
    one implementation shared with the offline library producer, game_apk.py and the tests.
    Returns the summary the packer needs; `files` is the exact file list that must appear in the
    written index with the same bytes. The packer still invents no field: profile hashes,
    translatorClosure and file lists come from the direct pipeline that built it."""
    try:
        descriptor = direct_library.load_descriptor(path)
    except direct_library.LibraryError as error:
        sys.exit(f'graphics descriptor {path}: {error}')
    if descriptor['direct_abi'] != DIRECT_ABI:
        sys.exit(f'graphics descriptor {path}: directABI {descriptor["direct_abi"]} is not {DIRECT_ABI}')
    return descriptor



def rewrite_command():
    """The C rewriter, built and selected the same way as the production refresh pipeline (the Python rewriter was removed 10-31)."""
    spec = importlib.util.spec_from_file_location('android_pack_rewriter', os.path.join(REPO, 'pack/rewriter.py'))
    selector = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(selector)
    try:
        selector.backend()
        return [str(selector.c_path())]
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        sys.exit('【红】Android 改写器：' + str(error))


# --consume 下软链进资源包的原始游戏输入（GB 级、image_pack 写进 game.img 后即删）；其余一律实拷
RAW_LINK = ('romfs.std', 'romfs/', 'aoc/')


def validate_module(directory, name, diagnostics=False):
    """Reject incomplete/wrong-platform output before replacing any old package."""
    required = ['patched.bin', 'fixups.tsv', 'gates.tsv']
    if diagnostics:
        required += ['sites.tsv', 'gaps.tsv']
    for suffix in required:
        path = Path(directory) / f'{name}.{suffix}'
        if path.is_symlink() or not path.is_file() or (suffix == 'patched.bin' and not path.stat().st_size):
            sys.exit(f'【红】module {name}: missing/invalid {suffix}')
    h = fixups_header(os.path.join(directory, name + '.fixups.tsv'))
    if h.get('TARGET') != 'android' or h.get('REWRITE_ABI') != REWRITE_ABI:
        sys.exit(f'【红】module {name}: expected TARGET android / REWRITE_ABI {REWRITE_ABI} '
                 f'(actual: TARGET={h.get("TARGET")} REWRITE_ABI={h.get("REWRITE_ABI")})')
    try:
        bias = int(h.get('LOAD_BIAS', '0'), 16)
    except ValueError:
        sys.exit(f'【红】module {name}: invalid LOAD_BIAS')
    if bias % 0x1000 or bias >= 0x4000:   # 数据与代码段末页共页时的装载偏置（同苹果，android/native/module.c 认）：4 KB 整数倍、小于一页
        sys.exit(f'【红】module {name}: invalid LOAD_BIAS {bias:#x}')
    build = h.get('BUILD_ID', '').lower()
    if build and not re.fullmatch(r'[0-9a-f]{32}|[0-9a-f]{40}', build):
        sys.exit(f'【红】module {name}: invalid BUILD_ID')
    return h


def module_gaps(directory, name):
    with open(os.path.join(directory, name + '.gaps.tsv'), encoding='utf-8') as stream:
        return any(line.strip() and not line.startswith('#') for line in stream)


def gap_kinds(directory, name):
    """<模块>.gaps.tsv → {类别: 处数}（第 2 列是类别，同 pack/rewrite_degrade.py）；没有表为空"""
    path = os.path.join(directory, name + '.gaps.tsv')
    kinds = {}
    if os.path.isfile(path):
        with open(path, encoding='utf-8', errors='replace') as stream:
            for line in stream:
                if line.startswith('#') or '\t' not in line:
                    continue
                kind = line.split('\t')[1]
                kinds[kind] = kinds.get(kind, 0) + 1
    return kinds


def degrade_line(gaps):
    """降级继续（同 iOS pack/stage_rewrite.sh:14 / pack/rewrite_degrade.py）：{模块: {类别: 处数}} → 一行【黄】；没有缺口为 None"""
    kinds = {}
    for per in gaps.values():
        for kind, count in per.items():
            kinds[kind] = kinds.get(kind, 0) + count
    total = sum(kinds.values())
    if not total:
        return None
    return (f'【黄】改写降级继续：没改写的缺口 {total} 处（{"、".join(f"{k} {c}" for k, c in sorted(kinds.items()))}；'
            f'模块 {" ".join(sorted(m for m, per in gaps.items() if per))}），缺口点保持原指令，玩到用到它们的地方可能出错')


def android_widen_enabled(exefs):
    """Read the same per-product Android capability manifest that enters the package."""
    caps = Path(exefs).parent / 's2a_caps.tsv'
    try:
        lines = caps.read_text(encoding='utf-8').splitlines()
    except (OSError, UnicodeError) as error:
        sys.exit(f'【红】无法读取 Android 能力清单 {caps}: {error}')
    if not lines or lines[0].split('\t')[:2] != ['plat', 'android']:
        sys.exit('【红】s2a_caps.tsv 不是安卓清单')
    rows = [line.split('\t') for line in lines[1:] if line.split('\t', 1)[0] == 'widen']
    if len(rows) != 1 or len(rows[0]) < 2 or rows[0][1] not in ('0', '1'):
        sys.exit('【红】Android 能力清单 widen 缺失、重复或值无效')
    return rows[0][1] == '1'


# 仓内随码的社区补丁索引（同下载来的索引目录格式：INDEX.tsv + 补丁文件，pack/cpatch.py scan 读；目录名 gfx = 画面类，安卓运行时缺省开、玩家可关）。
#   只有表里有行的程序号才加进本款的索引目录，别的款与原先逐字节相同
BUILTIN_CPATCH = os.path.join(REPO, 'android', 'cpatch', 'gfx')


def builtin_cpatch_programs(index_dir=BUILTIN_CPATCH):
    """仓内索引里有行的程序号前 13 位（同 pack/cpatch.py scan 的比法：含更新 / 追加内容的号）"""
    path = os.path.join(index_dir, 'INDEX.tsv')
    if not os.path.isfile(path):
        return set()
    with open(path, encoding='utf-8') as f:
        rows = f.read().splitlines()
    head = rows[0].split('\t') if rows else []
    if 'title_id' not in head:
        sys.exit(f'【红】仓内社区补丁索引缺 title_id 列：{path}')
    at = head.index('title_id')
    return {r.split('\t')[at].upper()[:13] for r in rows[1:] if r.strip() and len(r.split('\t')) > at}


def community_patches(exefs, builtin=BUILTIN_CPATCH):
    """本款的社区补丁（#48 D2）：(索引目录, 缺省开的编号) 或 None（不打）。打不打、缺省开哪些与苹果改写阶段同一份判断
    （pack/orch/stages.py community_selection：有索引目录（出包作业 patches.prepare 按 S 级优化勾选给 S2A_CPATCH_DIRS）且 S2A_CPATCH 不是 none 就打；
    11-12 维护者：查到的全部进包，10-30 的 S2A_COMMUNITY_PATCHES=1 门槛作废，苹果早已撤，安卓同口径）。
    仓内索引（BUILTIN_CPATCH）有本款的行就追加进索引目录，同样受 S2A_CPATCH=none（出包页取消 S 级优化）管"""
    if os.environ.get('S2A_CPATCH') == 'none':
        return None   # 出包页取消了 S 级优化：不读 exefs 身份，与原先逐字节相同
    builtin_programs = builtin_cpatch_programs(builtin)
    if not os.environ.get('S2A_CPATCH_DIRS') and not builtin_programs:
        return None   # 没有补丁索引：不读 exefs 身份，与原先逐字节相同
    try:
        raw = (Path(exefs) / 'main').read_bytes()[:0x60]
        npdm = (Path(exefs) / 'main.npdm').read_bytes()
        aci = struct.unpack_from('<I', npdm, 0x70)[0]
        if raw[:4] != b'NSO0' or npdm[aci:aci + 4] != b'ACI0':
            raise ValueError('exefs/main 或 main.npdm 无效')
        pid = f'{struct.unpack_from("<Q", npdm, aci + 0x10)[0]:016X}'
        env = dict(os.environ)
        if pid[:13] in builtin_programs:
            env['S2A_CPATCH_DIRS'] = os.pathsep.join([p for p in env.get('S2A_CPATCH_DIRS', '').split(os.pathsep) if p] + [builtin])
        if not env.get('S2A_CPATCH_DIRS'):
            return None   # 仓内索引没有本款、作业也没给索引：同原先不打（不落到本机配置的整库目录）
        if REPO not in sys.path:
            sys.path.insert(0, REPO)
        from pack.orch import stages
        dirs, selection, on = stages.community_selection(env, pid, raw[0x40:0x50].hex())
    except (OSError, ValueError, struct.error) as error:
        if not os.environ.get('S2A_CPATCH_DIRS'):
            return None   # 作业没给索引，只是看仓内索引有没有本款：认不出身份就是没有，同原先不打、不拦出包
        sys.exit('【红】社区补丁选择读不出：' + str(error))
    return ([str(d) for d in dirs], selection) if on else None


class RewriteBytes:
    """改写进度（出包进度协议）：每改完一个模块按它的字节数报。总数 = 模块字节 × 轮数，轮数先按「1 轮 + 有社区补丁再 1 轮」估；
    社区补丁剔了重来多出的轮把总数加一轮（已完成只增不减），改写结束报满（社区补丁 plan 没出行、少跑一轮时同样报满）"""
    def __init__(self, exefs, rounds):
        self.per = sum(os.path.getsize(os.path.join(exefs, m)) for m in MODULES if os.path.isfile(os.path.join(exefs, m)))
        self.rounds, self.calls = rounds, 0
        self.tk = Ticker(REWRITE_STAGE, self.per * rounds, every=0)   # 每改完一个模块都写一行：一轮只有几个模块，限频会把它们并进同一秒

    def round(self):
        self.calls += 1
        if self.calls > self.rounds:
            self.rounds = self.calls
            self.tk = Ticker(REWRITE_STAGE, self.per * self.rounds, every=0, done=self.tk.done)

    def finish(self):
        self.tk.step(self.tk.total - self.tk.done)


_GAME_TABLES = {}


def game_tables(root, work, repo=REPO):
    """这款的逐款表 → (游戏缺陷修补表 | None, 帧率表 | None)，同桌面出包 pack/orch/stages.py rewrite_plan 的规则、从本引擎仓库取：
    pack/fn_match.py tables（本构建号精确表 runtime/{fix,fps}/<前 16 位>.tsv 优先，没有按 match/<程序号>.tsv 的函数指纹展开进 work）；
    帧率表只收实时步长表（fn_match.step_only），内部对照口径 S2A_CAPS_OWN=1 才收带改指令的我方表；仓库没有时用产物根自己出的 fps.tsv
    （出包阶段按名定位出的通用帧率表等）。repo 只供单测换表来源（挑表代码始终是本引擎的 pack/fn_match.py）。12-11：原先修补表从仓库取、步长表只认产物根，产物根早于步长表出的款（一款动作冒险游戏 #2248）
    修补打进程序、步长表没随包 → 游戏改读的槽一直是 0，低帧率照样按帧推进、慢动作。同一主程序只挑一次（随包与改写用同一份）"""
    exefs = Path(root, 'exefs')
    main, npdm = exefs / 'main', exefs / 'main.npdm'
    if not main.is_file():
        return None, None
    key = (main.resolve(), os.path.abspath(work), os.path.abspath(repo))
    if key not in _GAME_TABLES:
        pid = ''
        raw = npdm.read_bytes() if npdm.is_file() else b''
        aci = struct.unpack_from('<I', raw, 0x70)[0] if len(raw) >= 0x74 else -1
        if 0 <= aci and len(raw) >= aci + 0x18 and raw[aci:aci + 4] == b'ACI0':   # 头不全 / 不是 NPDM（合成夹具）：没有程序号，只认精确表
            pid = f'{struct.unpack_from("<Q", raw, aci + 0x10)[0]:016X}'
        # 按文件路径载入（同 pack/jobs/rewrite_refresh.py _fn_match）：不把 pack/ 放进 sys.path，那里的 pack.py 会顶替 pack 包、后面 import pack.orch 失败
        spec = importlib.util.spec_from_file_location('s2a_fn_match', os.path.join(REPO, 'pack', 'fn_match.py'))
        fn_match = importlib.util.module_from_spec(spec); spec.loader.exec_module(fn_match)
        try:
            fix, fps, log = fn_match.tables(pid, main, Path(work) / 'fn_match', repo)
        except fn_match.MatchError as error:
            sys.exit(f'【红】逐款表：{error}')
        for line in log:
            print(line, file=sys.stderr)
        fps = fps if fps and (os.environ.get('S2A_CAPS_OWN') == '1' or fn_match.step_only(fps)) else None
        if fps is None and Path(root, 'fps.tsv').is_file():
            fps = Path(root, 'fps.tsv')
        _GAME_TABLES[key] = (fix, fps)
    return _GAME_TABLES[key]


def rewrite(exefs, staging):
    """Rewrite with explicit Android semantics; never fall back after C failure.
    Returns the loader table of community patches (cpatch.tsv next to staging) or None."""
    widen_enabled = android_widen_enabled(exefs)
    os.makedirs(staging, exist_ok=True)
    if list(Path(staging).glob('*.widen.tsv')):
        sys.exit('【红】Android 改写目录包含残留宽屏点表')
    # 帧率表（#48 D2）只认产物根自己的 fps.tsv（refresh 改写阶段放进来，同 iOS pack/orch/stages.py），不从环境继承：
    #   改写器按它打的读槽指令要 runtime/src/fps.c 往键页槽里写值（槽没人写游戏就读到 0），所以交给改写器的必须是
    #   同一份随包进游戏数据根、由 fps.c 起局读的表（entries_from_root 收 fps.tsv；android/native/runtime/runtime.c 起表）
    # 社区补丁行（S2A_CPATCH_TSV）同理不从环境继承：只交本次按安卓改写器出的那份（下面 cpatch 轮），它和进包的 cpatch.tsv 是同一次 plan 出的
    env = {k: v for k, v in os.environ.items() if k not in ('S2A_FPS_TSV', 'S2A_CPATCH_TSV', 'S2A_FIX_TSV')}
    # 修补表与步长表同一处取（game_tables）：修补表常让游戏改读步长表写的槽（#2248），只打修补、不随包步长表 = 槽一直是 0、修补空转
    fix_table, fps_table = game_tables(os.path.dirname(exefs), os.path.dirname(staging))
    if fps_table:
        env['S2A_FPS_TSV'] = str(fps_table)
    if fix_table:
        env['S2A_FIX_TSV'] = str(fix_table)
    env.update(S2A_TARGET='android',
               # 自旋闸缺省开，同 iOS 出包（pack/stage_rewrite.sh）与重改写（pack/jobs/rewrite_refresh.py）；运行时 S2A_SPIN=0 可关
               S2A_REWRITE_SPIN=os.environ.get('S2A_REWRITE_SPIN', '1'),
               S2A_SDK_ADDR_CUT=os.environ.get('S2A_SDK_ADDR_CUT', '1'))
    command = rewrite_command()
    community = community_patches(exefs)
    progress = RewriteBytes(exefs, 2 if community else 1)
    # widen=0 不扫描也不传点表；启用时临时点表保活到所有模块改写完成。
    with tempfile.TemporaryDirectory(prefix='s2a-widen-sites-') as tmp:
        sites = None
        if widen_enabled:
            sites = os.path.join(tmp, 'widen_sites.tsv')
            try:
                scan = subprocess.run([os.environ.get('PY', sys.executable), os.path.join(REPO, 'graphics/widen/scan/wide_scan.py'),
                                       exefs, '--tsv', sites], env=env, capture_output=True, text=True)
            except OSError as error:
                sys.exit(f'【红】宽屏候选扫描无法启动: {error}')
            if scan.returncode:
                sys.exit(f'【红】宽屏候选扫描失败 ({scan.returncode}): '
                         f'{(scan.stdout + scan.stderr).strip().splitlines()[-1:]}')
            try:
                path = Path(sites)
                if path.is_symlink() or not path.is_file():
                    raise ValueError('未输出常规点表')
                lines = path.read_text(encoding='utf-8').splitlines()
                if not lines or lines[0] != '模块\t偏移\t种类\t证据':
                    raise ValueError('点表格式无效')
            except (OSError, UnicodeError, ValueError) as error:
                sys.exit(f'【红】宽屏候选扫描结果无效: {error}')
        # 社区补丁工作目录（cpatch.py plan / prune 的「产物根」）：exefs、我方帧率表、宽屏点表与每轮的改写点 / 缺口表
        work = os.path.join(tmp, 'cpatch') if community else None
        if work:
            os.makedirs(work)
            if os.name == 'nt':   # Windows 普通用户建符号链接要特权（WinError 1314）；目录联接不要，cpatch 只读这份 exefs（同 pack/orch/oneclick_win.py junction）
                import _winapi
                _winapi.CreateJunction(os.path.abspath(exefs), os.path.join(work, 'exefs'))
            else:
                os.symlink(os.path.abspath(exefs), os.path.join(work, 'exefs'))
            if fps_table:
                shutil.copy2(fps_table, os.path.join(work, 'fps.tsv'))
            if sites:
                shutil.copy2(sites, os.path.join(work, 'widen_sites.tsv'))

        gaps = {}   # 最后一轮改写各模块的缺口 {模块: {类别: 处数}}：降级继续的汇总（每轮重记）

        def degrade(m):
            """有缺口（退出码 3）的模块降级继续（同 iOS pack/stage_rewrite.sh:14，v0.3.1 拿不准不停）：缺口点保持原指令、照常进包；
            退出码 3 却没出产物（补丁区放不下 / 丢自旋回边）做不下去，照旧报红"""
            if not os.path.isfile(os.path.join(staging, m + '.patched.bin')):
                sys.exit(f'【红】改写 {m}：这款有程序代码需要的改写空间超过了能放下的上限，出不了包')
            validate_module(staging, m)

        def rewrite_all(rows=None):
            """全部模块改写一遍；有缺口（退出码 3）照出：不带社区补丁行时当场降级继续；rows = 社区补丁行时先交 cpatch.py prune 认领，
            剔不掉的再由 rewrite_community 降级。返回 (改写了的模块, 有缺口的模块)"""
            run_env = dict(env, S2A_CPATCH_TSV=rows) if rows else env
            done, gapped = [], []
            progress.round()
            gaps.clear()
            for m in MODULES:
                src = os.path.join(exefs, m)
                if not os.path.isfile(src):
                    continue
                try:
                    r = subprocess.run(command + [src, staging, m] + ([sites] if sites is not None else []), env=run_env, capture_output=True, text=True)
                except OSError as error:
                    sys.exit(f'【红】rewrite of {m} could not start: {error}')
                if r.returncode not in (0, 3):   # 3 = 有缺口、产物照出：下面降级或交社区补丁剔
                    sys.exit(f'【红】rewrite of {m} failed ({r.returncode}): '
                             f'{(r.stdout + r.stderr).strip().splitlines()[-1:]}')
                tail = (r.stdout + r.stderr).strip().splitlines()
                if tail:
                    print(f'rewrite {m}: {tail[-1]}')
                if r.returncode == 3 and not module_gaps(staging, m):
                    sys.exit(f'【红】rewrite of {m} returned gaps without a gap table')
                gaps[m] = gap_kinds(staging, m)
                if r.returncode == 3 and rows:   # 社区补丁轮：缺口表交 prune，剔得掉就下一轮重出，剔不掉的降级
                    gapped.append(m)
                elif r.returncode == 3:
                    degrade(m)
                    done.append(m)
                else:
                    validate_module(staging, m, diagnostics=True)
                    done.append(m)
                for diag in ('sites.tsv', 'gaps.tsv'):
                    path = os.path.join(staging, f'{m}.{diag}')
                    if work and os.path.isfile(path):
                        shutil.copy2(path, os.path.join(work, f'{m}.{diag}'))
                    if os.path.lexists(path):
                        os.remove(path)
                progress.tk.step(os.path.getsize(src))
            return done, gapped

        done, _ = rewrite_all()
        table = None
        if community:
            # 表随模块进 modules/（同宽屏表、同苹果模块目录的 cpatch.tsv）：APK 起局经同一资源读面验签读它（runtime/src/loader.c）
            table = rewrite_community(work, community, rewrite_all, staging, degrade)
        if 'main' not in done:
            sys.exit(f'no exefs/main in {exefs}')
        line = degrade_line(gaps)
        if line:
            print(line)
        rewrite_nros(os.path.join(os.path.dirname(os.path.abspath(exefs)), 'romfs'), os.path.join(staging, NRO_DIR), command, env, tmp)
        progress.finish()
    shutil.copy2(os.path.join(exefs, 'main.npdm'), os.path.join(staging, 'main.npdm'))
    return table


NRO_DIR = 'nro'   # 包内 modules/nro/：游戏运行中经 nn::ro 装的 NRO 子模块（不是起局模块，不进 artifact.modules）
NRO_TABLE = 'nro_modules.tsv'


def rewrite_nros(romfs, out_dir, command, env, tmp):
    """NRO 子模块（同苹果 pack/stage_rewrite.sh:165-183）：romfs 里的 NRO 经 runtime/rewriter/nro_to_nso.py 转 NSO（nro0、nro1…），
    用与 exefs 同一条改写命令、同一套安卓环境改写进 <out_dir>，写 <out_dir>/nro_modules.tsv。
    表的前 4 列同苹果（名、整份 NRO 的 SHA-256、NRO 大小、bss，运行时 runtime/src/loader.c 按 SHA-256 查），其后逐个列改写产物
    patched.bin / fixups.tsv / gates.tsv 的 SHA-256 与字节数：安卓准入（GameSession.java）只读这张表登记期望哈希、读到时再验，
    不在起局时整份算几百个 NRO（一款大型对战游戏 764 个）。一份改写失败不挡整包：跳过、打【黄】，游戏真装它时运行时回「包里没有」。"""
    if not os.path.isdir(romfs):
        return
    nroexe = os.path.join(tmp, 'nroexe')
    r = subprocess.run([os.environ.get('PY', sys.executable), os.path.join(REPO, 'runtime/rewriter/nro_to_nso.py'), romfs, nroexe],
                       capture_output=True, text=True)
    for line in (r.stdout + r.stderr).splitlines():
        if '【黄】' in line or '【红】' in line:
            print(line)
    if r.returncode:
        sys.exit(f'【红】NRO 转换失败 ({r.returncode}): {(r.stdout + r.stderr).strip().splitlines()[-1:]}')
    table = os.path.join(nroexe, NRO_TABLE)
    if not os.path.isfile(table):
        return   # 本款没有 NRO
    rows, skipped = [], 0
    os.makedirs(out_dir, exist_ok=True)
    for line in open(table, encoding='utf-8'):
        if not line.strip() or line.startswith('#'):
            continue
        cols = line.rstrip('\n').split('\t')
        name = cols[0]
        try:
            rr = subprocess.run(command + [os.path.join(nroexe, name), out_dir, name], env=env, capture_output=True, text=True)
        except OSError as error:
            sys.exit(f'【红】rewrite of {name} could not start: {error}')
        for diag in ('sites.tsv', 'gaps.tsv'):
            path = os.path.join(out_dir, f'{name}.{diag}')
            if os.path.lexists(path):
                os.remove(path)
        if rr.returncode:
            print(f'【黄】NRO {name}（{cols[4] if len(cols) > 4 else "?"}）改写失败 ({rr.returncode})，不进包：'
                  f'{(rr.stdout + rr.stderr).strip().splitlines()[-1:]}')
            for suffix in ('patched.bin', 'fixups.tsv', 'gates.tsv', 'widen.tsv'):
                path = os.path.join(out_dir, f'{name}.{suffix}')
                if os.path.lexists(path):
                    os.remove(path)
            skipped += 1
            continue
        validate_module(out_dir, name)
        widen = os.path.join(out_dir, name + '.widen.tsv')
        if os.path.lexists(widen):
            os.remove(widen)   # 宽屏点表只给 exefs 模块（同苹果宽屏扫描只扫 exefs）
        files = []
        for suffix in ('patched.bin', 'fixups.tsv', 'gates.tsv'):
            path = os.path.join(out_dir, f'{name}.{suffix}')
            with open(path, 'rb') as f:
                files += [hashlib.sha256(f.read()).hexdigest(), str(os.path.getsize(path))]
        rows.append('\t'.join(cols[:4] + files) + '\n')
    if not rows:
        return
    with open(os.path.join(out_dir, NRO_TABLE), 'w', encoding='utf-8', newline='\n') as f:
        f.write('# 名\tNRO SHA-256\tNRO 大小\tbss\tpatched.bin SHA-256\t字节\tfixups.tsv SHA-256\t字节\tgates.tsv SHA-256\t字节\n' + ''.join(rows))
    print(f'NRO 子模块：{len(rows)} 个改写进包' + (f'，{skipped} 个改写失败未进包' if skipped else ''))


CHEAT_SHIP = 'cheat-src.'   # 随包金手指原文的文件名前缀（pack/cpatch.py / runtime/src/cpatch.c 同名常量）
CHEAT_LIST = 'cheat-src.list'   # 安卓的名单（读面不能列目录）
CHEAT_NAME = re.compile(r'[A-Za-z0-9_-][A-Za-z0-9._-]{0,199}')   # 读面认的原文件名（android/native/game_asset_names.h cheat_src_asset_name）


def ship_cheats(work, out_dir):
    """随包金手指原文进安卓包（同苹果 ship_ext 把产物根的 cheat-src.* 拷进 App）：同一次 cpatch.py plan 写在产物根的 cheat-src.<原文件名>
    放进 modules/，另写名单 cheat-src.list（# 表头，每行「原文件名<TAB>SHA-256<TAB>字节」）。安卓起局只有验签读面、不能列目录：
    运行时 runtime/src/cpatch.c s2a_cheats_seed_source 按名单读；名单和原文随 modules/ 进包签名索引，读面按索引验签。
    名字不合读面规则的不带，说一句。回带了几份"""
    for old in os.listdir(out_dir):
        if old.startswith(CHEAT_SHIP):
            os.remove(os.path.join(out_dir, old))
    rows, skipped = [], []
    for name in sorted(os.listdir(work)):
        src = os.path.join(work, name)
        if not name.startswith(CHEAT_SHIP) or name == CHEAT_LIST or not os.path.isfile(src):
            continue
        original = name[len(CHEAT_SHIP):]
        if original == 'list' or not CHEAT_NAME.fullmatch(original):
            skipped.append(original)
            continue
        data = Path(src).read_bytes()
        shutil.copy2(src, os.path.join(out_dir, name))
        rows.append(f'{original}\t{hashlib.sha256(data).hexdigest()}\t{len(data)}\n')
    if skipped:
        print('金手指原文：名字不合读面规则，不进包：' + '、'.join(skipped))
    if rows:
        with open(os.path.join(out_dir, CHEAT_LIST), 'w', encoding='utf-8', newline='\n') as f:
            f.write('# 原文件名\tSHA-256\t字节\n' + ''.join(rows))
        print(f'金手指原文：{len(rows)} 份随包')
    return len(rows)


def rewrite_community(work, community, rewrite_all, out_dir, degrade):
    """社区补丁轮（同 pack/stage_rewrite.sh / pack/orch/stages.py，按安卓改写器的缺口剔）：先按不带补丁的改写点出表，再带补丁行改写；
    补丁造成的缺口剔掉那份重来；别的缺口（及剔满 6 轮还剩的）同 iOS 降级继续（degrade）。返回进包的装载器表 <out_dir>/cpatch.tsv，没有一份进包 = None"""
    dirs, selection = community
    py = os.environ.get('PY', sys.executable)
    script = os.path.join(REPO, 'pack/cpatch.py')
    open(os.path.join(work, 'cpatch_excluded.tsv'), 'w').close()

    def run(*argv, allowed=(0,)):
        r = subprocess.run([py, script, *argv], capture_output=True, text=True)
        with open(os.path.join(work, 'cpatch_plan.log'), 'a', encoding='utf-8') as log:
            log.write(r.stderr)
        if r.returncode not in allowed:
            sys.exit(f'【红】社区补丁 {argv[0]} 出错 ({r.returncode}): {(r.stdout + r.stderr).strip().splitlines()[-1:]}')
        return r.returncode

    rows = os.path.join(work, 'cpatch_rows.tsv')
    gapped = []
    for round_ in range(6):
        run('plan', work, selection.removeprefix('none'), *dirs)
        if not os.path.isfile(rows) or not os.path.getsize(rows):
            # 没有要改代码的补丁（只有数据补丁、一份都没匹配上，或带补丁的那几份都被剔了）：终稿是不带补丁行的改写。
            #   剔光以后上一轮带补丁行的产物还在 staging 里（含被剔那份的双路字和缺口），重改一遍
            if round_:
                _, gapped = rewrite_all()   # 不带补丁行：有缺口的已当场降级，这里不再重复
            break
        _, gapped = rewrite_all(rows)
        if run('prune', work, allowed=(0, 10)) == 10:
            continue
        break
    for m in gapped:   # 剩下的是补丁以外的缺口（或剔满 6 轮）：降级继续（同 iOS pack/stage_rewrite.sh 社区补丁轮之后）
        degrade(m)
    ship_cheats(work, out_dir)   # 随包金手指原文：plan 跑了就带上，与补丁行进不进包无关
    table = os.path.join(work, 'cpatch.tsv')
    with open(table, encoding='utf-8') as f:
        n = sum(1 for line in f if line.strip()) - 1
    with open(os.path.join(work, 'cpatch_plan.log'), encoding='utf-8', errors='replace') as f:
        skipped = sum(1 for line in f if line.startswith('不收'))
    print(f'社区补丁：{n} 份进包，不收 {skipped} 份')
    if n <= 0:
        return None
    out = os.path.join(out_dir, 'cpatch.tsv')
    shutil.copy2(table, out)
    return out


def recaps(root, table, out_dir):
    """苹果改写阶段把社区补丁表写进产物根、能力阶段（pack/orch/stages.py _caps → tools/caps_policy.py decide）随后按它判 widen / fps60；
    安卓的表由上面的改写（rewrite_community）出、不在产物根，刷新时的能力阶段看不到补丁（满屏原因写成「没有社区满屏补丁」、帧率补丁的 A/B 结论用不上）。
    这里用同一个判定、同一份格式（--cpatch 交进包的那张表）重出安卓清单，写 <out_dir>/s2a_caps.tsv 代替产物根那份进包，返回它的路径。
    满屏的值决定了上面扫不扫宽屏点：重判后不许变（按社区补丁只会改原因、不改值），变了报红不出包"""
    if REPO not in sys.path:
        sys.path.insert(0, REPO)
    from pack.orch import stages
    r = subprocess.run([sys.executable, os.path.join(REPO, 'tools/caps_policy.py'), 'decide', os.environ.get('S2A_CAPS_REPO') or REPO, root,
                        '--both', '--target', 'android', '--cpatch', table], capture_output=True, text=True)
    if r.returncode:
        sys.exit('【红】安卓能力清单按社区补丁表重判失败：' + (r.stderr.strip() or r.stdout.strip())[-500:])
    try:
        content = dict(stages.Stages.caps_tables(r.stdout, 'android'))['s2a_caps.tsv']
    except stages.StageError as error:
        sys.exit('【红】安卓能力清单按社区补丁表重判的结果不认：' + str(error))
    def widen(text):
        return next((line.split('\t')[1] for line in text.splitlines() if line.startswith('widen\t')), None)
    with open(os.path.join(root, 's2a_caps.tsv'), encoding='utf-8', errors='replace') as f:
        before = widen(f.read())
    if widen(content) != before:
        sys.exit(f'【红】能力清单按社区补丁表重判后满屏值 {before} → {widen(content)}：宽屏点已按旧值改写，不出包')
    out = os.path.join(out_dir, 's2a_caps.tsv')
    with open(out, 'w', encoding='utf-8', newline='\n') as f:   # 进包：Windows 上也写 LF，同 caps_policy 出的那份
        f.write(content)
    print('能力清单：按进包的社区补丁表重判 ' + ' / '.join(l for l in content.splitlines() if l.startswith(('widen\t', 'fps60\t'))))
    return out


def stage_address_requirements(root, staging):
    """The shared v2 collector on the root's own main: static recognition only, no tables, no host logs."""
    root = Path(root)
    main = root / 'exefs/main'
    try:
        raw = main.read_bytes()
        if len(raw) < 0x50 or raw[:4] != b'NSO0':
            raise ValueError('exefs/main 不是 NSO')
    except (OSError, ValueError) as error:
        sys.exit('【红】Android 地址需求采集失败：' + str(error))
    destination = Path(staging) / 'addr_need.tsv'
    command = [os.environ.get('PY', sys.executable), os.path.join(REPO, 'tools/addr_need.py'),
               raw[0x40:0x50].hex(), str(destination), '--npdm', str(root / 'exefs/main.npdm'), '--main', str(main)]
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode:
        sys.exit('【红】Android 地址需求采集失败：' + (result.stderr or result.stdout).strip())
    return str(destination)


def stage_system_data(root, staging, sysdata=None):
    """Consume system data already prepared in the product root by refresh."""
    del staging
    if sysdata:
        sys.exit('【红】Android 打包只读取产品根 systemdata；请先通过 refresh 的 sysdata 阶段导入')
    existing = Path(root) / 'systemdata'
    result = subprocess.run([sys.executable, os.path.join(REPO, 'pack/sysdata_synth.py'), '--ids'],
                            capture_output=True, text=True)
    if result.returncode:
        sys.exit('【红】无法读取共用系统数据要求：' + result.stderr.strip())
    ids = result.stdout.split()
    if not ids or any(not re.fullmatch(r'[0-9A-F]{16}', sid) for sid in ids):
        sys.exit('【红】共用系统数据要求为空或格式无效')
    def has_payload(path):
        if path.is_symlink() or not path.is_dir():
            return False
        payload = False
        for directory, dirs, files in os.walk(path):
            for name in dirs + files:
                item = Path(directory) / name
                if item.is_symlink() or not (item.is_dir() or item.is_file()):
                    return False
            payload |= any(name != '.DS_Store' and not name.startswith('._') for name in files)
        return payload
    missing = [sid for sid in ids if not has_payload(existing / sid)]
    if missing:
        sys.exit('【红】产品根缺少已准备的系统数据：' + ', '.join(missing) + '；请先运行 refresh 的 sysdata 阶段')
    return str(existing)


def romfs_image(root):
    """产物根的 RomFS 是镜像形态：romfs/ 目录不在、旁边是标准 RomFS 镜像 romfs.std（普通文件）"""
    return not os.path.isdir(os.path.join(root, 'romfs')) and os.path.isfile(os.path.join(root, 'romfs.std'))


def game_resource_entries(root, staging, sysdata=None):
    """Choose the external game payload independently of shader and module generation."""
    # RomFS 两种形态（约定同 graphics/nvn/tools/romfs_list.py、服务层 Application.cs StdOf / OpenStd）：romfs/ 目录，
    #   或目录不在、只有标准 RomFS 镜像 romfs.std（出包缺省不落散文件，8fe66d7fe）——镜像整份进包，起局时服务层直接读它
    image = romfs_image(root)
    need = [('exefs/main.npdm', 'exefs/main.npdm'), ('romfs.std', 'romfs.std') if image else ('romfs', 'romfs'), ('ctl/control.nacp', 'ctl/control.nacp')]
    for _, rel in need:
        if not os.path.exists(os.path.join(root, rel)):
            sys.exit(f'{root} has no {rel}')
    system_data = stage_system_data(root, staging, sysdata)
    out = [(name, os.path.join(root, rel)) for name, rel in need]
    overlay = os.path.join(root, 'ui_overlay', 'romfs')
    if os.path.isdir(overlay):   # 界面布局覆盖层（pack/orch/stages.py _uilayout）：同 pack/pkg_srcs.py，同包内路径后者优先（romfs.s2aidx 按覆盖层大小建）
        # 镜像形态没有 romfs/ 可叠：覆盖层原样放 ui_overlay/romfs/，服务层 OpenStd(镜像, <游戏目录>/ui_overlay/romfs) 同路径读覆盖那份
        out.append(('ui_overlay/romfs' if image else 'romfs', overlay))
    # s2a_caps.tsv: the per-game capability list (fullscreen / 60 fps on unless a strong signal; rewrite stage writes it into the
    # product root for every platform) -- runtime.c applies it from the game data dir before loading modules, like iOS / Mac
    # fps.tsv：60 帧表与改写器读的是同一份（rewrite()），fps.c 从游戏数据根读（#48 D2）
    # icon.jpg（解包时从控制分区 icon_*.dat 取）/ banner.jpg（电脑端商店横图）：游戏库封面，与 iOS 同一份来源（S2ArmShellHostModel / pack/jobs/library.py 封面三级）
    for name in ('romfs.s2aidx', 'systemdata', 'aoc.tsv', 'aoc', 's2a_caps.tsv', 'fps.tsv', 'icon.jpg', 'banner.jpg'):
        if name == 'systemdata':
            if system_data:
                out.append((name, system_data))
        elif name == 's2a_caps.tsv':
            caps_path = os.path.join(root, name)
            # F7 #1574（#996 防重演）：安卓包只收安卓头清单（refresh 走 S2A_PACK_PLAT=android → stage_caps.sh 首行写 plat<TAB>android）。
            #   苹果产物根的清单（plat apple 或没有 plat 行的老格式）混进安卓包、或压根没出清单 = 苹果口径 / 没有口径的能力结论进了安卓 → 红，不出包
            if not os.path.exists(caps_path):
                sys.exit('【红】产物根没有 s2a_caps.tsv：安卓包必须带安卓能力清单；先按 S2A_PACK_PLAT=android 跑 pack/refresh.sh 出清单')
            with open(caps_path, encoding='utf-8', errors='replace') as caps_file:
                if caps_file.readline().rstrip('\n').split('\t')[:2] != ['plat', 'android']:
                    sys.exit('【红】s2a_caps.tsv 不是安卓清单（首行要 plat\\tandroid）：可能混进了苹果产物根的清单；'
                             '先按 S2A_PACK_PLAT=android 跑 pack/refresh.sh 出安卓清单')
            out.append((name, caps_path))
        elif name == 'fps.tsv':   # 随包的与交改写器的是同一份（game_tables）
            fps_table = game_tables(root, os.path.dirname(staging))[1]
            if fps_table:
                out.append((name, os.fspath(fps_table)))
        elif os.path.exists(os.path.join(root, name)):
            out.append((name, os.path.join(root, name)))
        elif name == 'banner.jpg' and os.path.isfile(os.environ.get('S2A_ANDROID_BANNER', '')):
            # 产物根里没有横图时，用启动器交来的游戏库商店横图（pack/jobs/android_export.py → S2A_ANDROID_BANNER，同 iOS 的 --banner）
            out.append((name, os.environ['S2A_ANDROID_BANNER']))
    return out


def entries_from_root(root, staging, sysdata=None, direct_vulkan=False, game_entries=None):
    """(pack path, source) pairs, as pack/ipa.sh chooses them, plus modules/."""
    out = game_resource_entries(root, staging, sysdata) if game_entries is None else list(game_entries)
    shaders = os.path.join(root, 'shaders')
    if os.path.isdir(shaders):
        if os.environ.get('S2A_ANDROID_SKIP_APPLE_ARTIFACTS') == '1':
            # Preserve the Android direct offline library only; do not bundle Metal outputs.
            direct = os.path.join(shaders, 'vulkan', 'direct')
            if os.path.isdir(direct): out.append(('shaders/vulkan/direct', direct))
            # #1434 新图形层读的离线库（LibPack，nvk_shader.c → libpack_vk.c）在 shaders/direct/b-<链>-vk/：只收 Vulkan 版，
            #   同目录下 Apple 的 Metal 库不进安卓包。原先只收上面那份描述文件式的旧库，出库成功也到不了手机（11-13 奥日 11052 个程序全现编）
            libs = os.path.join(shaders, 'direct')
            if os.path.isdir(libs):
                out += [(f'shaders/direct/{n}', os.path.join(libs, n)) for n in sorted(os.listdir(libs))
                        if n.startswith('b-') and n.endswith('-vk') and os.path.isdir(os.path.join(libs, n))]
                out += [(f'shaders/direct/{n}', os.path.join(libs, n)) for n in ('shader_pairs.tsv', 'pso_manifest.tsv', 'pso_late.tsv')
                        if os.path.isfile(os.path.join(libs, n))]
                # 首局预热种子不从产物根收（旧产物根里可能还留着 warm-vk/）：出包时 pack/targets/android/package.py warm_seed 现收进资源包
        else:
            out += [(f'shaders/{n}', os.path.join(shaders, n)) for n in sorted(os.listdir(shaders)) if n != 'work']
    # 社区补丁装载器表（#48 D2）：本次按安卓改写器出的那份已写进 staging（随下面的 modules/ 进包）；产物根里苹果改写阶段留下的 cpatch.tsv 不进安卓包
    table = rewrite(os.path.join(root, 'exefs'), staging)
    if table:   # 能力清单要按进包的社区补丁表判（同苹果：改写阶段先出 cpatch.tsv、能力阶段后判）；安卓的表这里才出，出完重判一次
        caps = recaps(root, table, os.path.dirname(staging))
        out = [(name, caps if name == 's2a_caps.tsv' else src) for name, src in out]
    # Reuse the Apple NRO export survey, not replacement SDK implementations.
    nro_table = os.path.join(os.path.dirname(staging), 'nro_exports.tsv')
    result = subprocess.run([sys.executable, os.path.join(REPO, 'tools/nro_exports.py'),
                             os.path.join(root, 'romfs'), nro_table], capture_output=True, text=True)
    if result.returncode:
        sys.exit('【红】NRO导出表生成失败：' + result.stderr.strip() + result.stdout.strip())
    if os.path.isfile(nro_table):
        out.append(('nro_exports.tsv', nro_table))
    if direct_vulkan:
        from vulkan_modules import replaced_modules
        replaced = replaced_modules(os.path.join(root, 'exefs'))
        with open(os.path.join(staging, 'direct-vulkan.txt'), 'w', encoding='ascii') as f:
            f.write('S2ARM_VULKAN_DIRECT_V1\n' + ''.join(n + '\n' for n in replaced))
        # modules/ is removed from the external resource package after binding
        # signed APK assets. Keep an indexed data copy for cold-start selection.
        out.append(('direct-vulkan.txt', os.path.join(staging, 'direct-vulkan.txt')))
        print('Vulkan direct candidate: retain all signed modules; direct load excludes ' + ', '.join(replaced))
    requirements = stage_address_requirements(root, staging)
    out.append(('exefs/addr_need.tsv', requirements))
    for t in sorted(os.listdir(root)):   # widescreen tables travel with the modules (runtime/src/widen.c reads them there)
        if t.startswith(('widen_enable', 'widen_full', 'widen_verified')):
            if t == 'widen_verified.tsv':
                # F7：验证标记带平台列，只收含安卓行的那份；苹果行（或老的 5 列行）不是安卓验证 → 不进包
                with open(os.path.join(root, t), encoding='utf-8', errors='replace') as vf:
                    if not any(len(c) > 3 and c[3].strip().lower() == 'android'
                               for c in (line.split('\t') for line in vf)
                               if c[0].strip() and not c[0].startswith('#')):
                        continue
            shutil.copy2(os.path.join(root, t), os.path.join(staging, t))
    out.append(('modules', staging))
    return out


def synthetic_root(tmp):
    """A product root with no game data: the rewrite self-test module as main, a two-file
    romfs and a minimal NACP (title 0x0100000000ABCDEF, "S2Arm synthetic", version 0.1)."""
    root = os.path.join(tmp, 'root')
    # Synthetic fixtures explicitly prepare their own synthetic system data.
    system = os.path.join(root, 'systemdata')
    os.makedirs(system)
    ids = subprocess.run([sys.executable, os.path.join(REPO, 'pack/sysdata_synth.py'), '--ids'],
                         capture_output=True, text=True, check=True).stdout.split()
    for sid in ids:
        subprocess.run([sys.executable, os.path.join(REPO, 'pack/sysdata_synth.py'), sid,
                        os.path.join(system, sid)], check=True, capture_output=True)
    # Synthetic input has no game capability claims, but must satisfy the Android manifest contract.
    with open(os.path.join(root, 's2a_caps.tsv'), 'w') as f:
        f.write('plat\tandroid\n')
    os.makedirs(os.path.join(root, 'exefs'))
    with open(os.path.join(root, 'unpack.tsv'), 'w') as f:
        f.write('title_id\t0100000000ABCDEF\ndisplay_version\t0.1\n')
    # S2A_SYNTHETIC_SDK=1：合成模块额外导出运行时要求的 7 个 SDK 入口（直连链路探针要走到 managed 侧）。
    nso = [os.environ.get('PY', sys.executable), os.path.join(HERE, 'selftest_nso.py'),
           os.path.join(root, 'exefs', 'main')]
    if os.environ.get('S2A_SYNTHETIC_SDK') == '1':
        nso.append('--sdk-entries')
    subprocess.run(nso, check=True)
    with open(os.path.join(root, 'exefs', 'main.npdm'), 'wb') as f:
        meta = bytearray(0x98); meta[:4] = b'META'
        struct.pack_into('<I', meta, 0x70, 0x80)
        meta[0x80:0x84] = b'ACI0'
        struct.pack_into('<Q', meta, 0x90, 0x0100000000ABCDEF)
        f.write(meta)
    os.makedirs(os.path.join(root, 'romfs', 'data'))
    with open(os.path.join(root, 'romfs', 'readme.txt'), 'w') as f:
        f.write('S2Arm synthetic package: no game data.\n')
    with open(os.path.join(root, 'romfs', 'data', 'blob.bin'), 'wb') as f:
        f.write(bytes(range(256)) * 64)
    nacp = bytearray(0x4000)
    nacp[0:15] = b'S2Arm synthetic'                 # title entry 0 (American English) name
    nacp[0x200:0x205] = b'S2Arm'                     # its publisher
    struct.pack_into('<Q', nacp, 0x3038, 0x0100000000ABCDEF)   # presence group id = application id
    nacp[0x3060:0x3063] = b'0.1'                     # display version
    os.makedirs(os.path.join(root, 'ctl'))
    with open(os.path.join(root, 'ctl', 'control.nacp'), 'wb') as f:
        f.write(nacp)
    synthetic_caps(root)
    return root


def synthetic_caps(root):
    """Give a synthetic product root its Android capability list the way refresh does
    (pack/gen_caps.sh with S2A_PACK_PLAT=android), so test roots meet the same packing
    precondition as real ones instead of each fixture hand-writing a copy."""
    result = subprocess.run(['bash', os.path.join(REPO, 'pack/gen_caps.sh'), 'synthetic', root,
                             os.path.join(root, 's2a_caps.tsv')],
                            env=dict(os.environ, S2A_PACK_PLAT='android', S2A_CAPS_TARGET='android'),
                            capture_output=True, text=True)
    if result.returncode:
        sys.exit('【红】合成产物根能力清单生成失败（pack/gen_caps.sh）：' + (result.stdout + result.stderr).strip())


def is_pack(path):
    """A directory this tool (or pack/pack.py) wrote: a version 2 manifest beside index.tsv."""
    try:
        with open(os.path.join(path, 'manifest.json')) as f:
            manifest = json.load(f)
    except (OSError, ValueError):
        return False
    return (isinstance(manifest, dict) and manifest.get('version') == 2
            and os.path.isfile(os.path.join(path, 'index.tsv')))


def check_output(out, force):
    """Exit unless out is absent, a package, or --force was given."""
    if os.path.lexists(out) and not (force or (os.path.isdir(out) and not os.path.islink(out) and is_pack(out))):
        sys.exit(f'{out} exists and is not a package (no version 2 manifest.json + index.tsv); '
                 'pick another output, or pass --force to replace it')


def flatten_entries(entries):
    files = []
    for name, src in entries:
        if os.path.isfile(src):
            files.append((name, src))
            continue
        for d, ds, fs in os.walk(src):
            ds.sort()
            for f in sorted(fs):
                if f == '.DS_Store' or f.startswith('._'):
                    continue
                p = os.path.join(d, f)
                rel = name + '/' + os.path.relpath(p, src).replace(os.sep, '/')
                if '\t' in rel or '\n' in rel:
                    sys.exit(f'path with a tab / newline cannot go into index.tsv: {rel!r}')
                files.append((rel, p))
    # 同包内路径后给的源优先、位置不变（界面布局覆盖层叠在 romfs/ 上，同 pack/pack.py）
    pos = {}
    for i, (rel, src) in enumerate(files):
        if rel in pos:
            files[pos[rel]] = (rel, src)
            files[i] = None
        else:
            pos[rel] = i
    return [f for f in files if f is not None]


def take_romfs(src, out):
    # 一键出包专用：只接同一临时根下 product → pack，复用版本交接的同卷、独占与链接检查。
    # 后续 describe 仍逐项核包内真文件；img.write 可直接从 pack/romfs.std 取原版。
    scratch = os.environ.get('S2A_ANDROID_SCRATCH')
    if not scratch or os.environ.get('S2A_VULKAN_PROFILE') or os.environ.get('S2A_CONSUME'):
        return False
    scratch = Path(scratch)
    if Path(src) != scratch / 'product/romfs.std' or Path(out) != scratch / 'pack':
        return False
    if REPO not in sys.path:
        sys.path.insert(0, REPO)
    from pack.orch.roots import Roots
    return Roots(scratch, scratch=scratch).handoff(scratch / 'product', Path(out))


def write_pack(out, entries, force=False, graphics=None, static_cache=None, packed=None):
    # main 的替换前准入：旧包只有在所有模块都通过硬件/ABI 校验后才删除。
    for name, source in entries:
        if name == 'modules':
            images = sorted(Path(source).glob('*.patched.bin'))
            if not any(p.name == 'main.patched.bin' for p in images):
                sys.exit('【红】package has no modules/main.patched.bin')
            for image in images:
                validate_module(source, image.name[:-len('.patched.bin')])
    if os.path.lexists(out):
        check_output(out, force)
    files = flatten_entries(entries)
    layer = None
    if static_cache is not None:
        import ast
        import inspect

        directory, selections = static_cache
        selector = [ast.dump(ast.parse(inspect.getsource(fn))) for fn in
                    (game_resource_entries, stage_system_data, romfs_image, flatten_entries)]
        selected = dict(flatten_entries(selections))
        effective = [(name, src) for name, src in files if selected.get(name) == src]
        layer = GameResourceRows(directory, effective, selector)
    if os.path.lexists(out):
        if os.path.isdir(out) and not os.path.islink(out):
            shutil.rmtree(out)
        else:
            os.remove(out)
    os.makedirs(out)
    rows = []
    total = 0
    # 字节计数：拷贝和算摘要各计一遍（拷贝拷完报一次；算摘要按 4 MB 一块报：4 GB 的 RomFS 镜像算摘要要几秒）；缓存命中的不算摘要、不计
    cached = [layer is not None and layer.tracked(rel, src) and layer.hit for rel, src in files]
    tk = Ticker(COPY_STAGE, sum(os.path.getsize(src) * (1 if hit else 2) for (_, src), hit in zip(files, cached)))
    for (rel, src), hit in zip(files, cached):
        dst = os.path.join(out, rel)
        # copy_file gives a private copy (APFS/FICLONE where available). On a hit
        # hash provenance is the unchanged, previously verified source identity.
        # link：out 刚整个新建、源是已提交的产物根 / 本次暂存，两边此后都不原地改写——--consume 下软链过去，不再把原始资源整份多拷一遍（filecopy）；
        #   只链要写进 game.img、写完即腾的大块原始输入（RAW_LINK）；派生件照拷：modules/ 要整个挪成 program/（split_program 只认真文件），
        #   shaders/ 直连库由 direct_library.py 逐个核「必须是普通文件」（防软链指到包外的库、哈希照样对得上）
        if rel == 'romfs.std' and layer is None and not force and take_romfs(src, out):
            tk.step(os.path.getsize(dst))
        else:
            copy_file(src, dst, progress=tk.step, link=rel.startswith(RAW_LINK))
        size = os.path.getsize(dst)
        tracked = layer is not None and layer.tracked(rel, src)
        if hit:
            expected_size, digest = layer.rows[rel]
            if size != expected_size:
                raise ValueError('游戏资源复制后长度与缓存不符')
        else:
            h = hashlib.sha256()
            with open(dst, 'rb') as a:
                for chunk in iter(lambda: a.read(1 << 22), b''):
                    h.update(chunk)
                    tk.step(len(chunk))
            digest = h.hexdigest()
            if tracked:
                layer.rows[rel] = [size, digest]
        total += size
        rows.append((rel, size, digest))
    if layer is not None:
        layer.finish()
        print(f'游戏资源索引缓存：{"命中" if layer.hit else "已封存"} {len(layer.rows)} 行')
    _seal(out, rows, graphics, packed)
    return len(files), total


def _seal(out, rows, graphics=None, packed=None):
    """index.tsv → game-build-artifact.json →（直连描述符核对）→ manifest.json（最后写：有它 = 完整包）。
    write_pack 与 attach_graphics 共用这一份收尾。"""
    index = ''.join(f'{rel}\t{size}\t{digest}\n' for rel, size, digest in rows)
    total = sum(size for _, size, _ in rows)
    with open(os.path.join(out, 'index.tsv'), 'w', newline='\n') as f:
        f.write(index)
    index_sha = hashlib.sha256(index.encode()).hexdigest()
    write_artifact(out, index_sha, len(rows), total, graphics, packed)
    if graphics is not None:
        # 描述里列出的每个文件都必须真的进了 index 且字节/摘要相符，也不能有未列出的文件：
        # 之前 files[] 只验“是数组”，于是手写描述可以和包内容完全脱节。
        try:
            direct_library.verify_pack_files(out, graphics, rows)
        except direct_library.LibraryError as error:
            sys.exit(str(error))
    with open(os.path.join(out, 'manifest.json.tmp'), 'w') as f:   # last: a manifest means a complete pack
        json.dump({'version': 2, 'files': len(rows), 'total': total, 'index_sha256': index_sha}, f, indent=1)
    os.replace(os.path.join(out, 'manifest.json.tmp'), os.path.join(out, 'manifest.json'))


def attach_graphics(out, descriptor_path, packed=None):
    """一遍出包（12-05）：把直连描述符挂到刚出好的包上，不再为它整包重出一遍。
    描述符在 shaders/ 下，不进 gameContentRoot（direct_library.index_content_root 去掉 shaders/ 与 modules/ 行），
    所以先出包、再从这份包算描述符、再挂上，与「带 --direct-graphics 再出一遍」逐字节相同：
    描述符那一行本来就排在 index 末尾（entries 最后追加），其余行、模块、派生件都不动。
    原先两遍 make_pack 把改写跑两遍、4 GB 原始资源拷两遍、算两遍摘要。"""
    graphics = load_graphics(descriptor_path)
    manifest_path = os.path.join(out, 'manifest.json')
    try:
        with open(manifest_path, encoding='utf-8') as f:
            manifest = json.load(f)
        with open(os.path.join(out, 'index.tsv'), 'rb') as f:
            raw = f.read()
    except (OSError, ValueError) as error:
        sys.exit(f'【红】挂直连描述符：{out} 不是完整的包（{error}）')
    if manifest.get('version') != 2 or hashlib.sha256(raw).hexdigest() != manifest.get('index_sha256'):
        sys.exit(f'【红】挂直连描述符：{out} 的 index.tsv 与 manifest.json 对不上')
    rows = []
    for line in raw.decode('utf-8').splitlines():
        rel, size, digest = line.split('\t')
        rows.append((rel, int(size), digest))
    if any(rel == GRAPHICS_MANIFEST for rel, _, _ in rows):
        sys.exit(f'【红】挂直连描述符：{out} 已经带 {GRAPHICS_MANIFEST}')
    os.remove(manifest_path)   # 先撤「完整」标记：中途失败的包不会被当成完整包
    dst = os.path.join(out, GRAPHICS_MANIFEST)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    copy_file(descriptor_path, dst)
    with open(dst, 'rb') as f:
        data = f.read()
    rows.append((GRAPHICS_MANIFEST, len(data), hashlib.sha256(data).hexdigest()))
    _seal(out, rows, graphics, packed)
    return len(rows), sum(size for _, size, _ in rows)


# 改写器按兜底点 / 远跳逐条写的「# 键<TAB>列…」表行（runtime/rewriter/rewriter.c trap_rows / FAR）：键本来就重复、值是多列，
# 由 runtime/src/loader.c 按 TRAP_SITES / FAR_JUMPS 计数读。同 android/native/module.c 与 BootContract.REPEATED_ROWS，不进表头查重。
REPEATED_ROWS = frozenset(('TRAP', 'FAR'))


def fixups_header(path):
    """The single-valued '# KEY<TAB>value' lines a fixups.tsv starts with (REPEATED_ROWS are table rows, skipped)."""
    out = {}
    with open(path, encoding='utf-8') as f:
        for line in f:
            if not line.startswith('# '):
                break
            key, _, value = line[2:].rstrip('\n').partition('\t')
            if not _ or key in out:
                sys.exit(f'【红】invalid/duplicate fixups header {key}')
            if key in REPEATED_ROWS:
                continue
            out[key] = value
    return out


def identity_mismatch_red(out, nacp_id):
    """出包期身份交叉核（玩家帖：程序和元数据来自不同区域的拼装转包，装上后起局被身份校验以 -104 拦下）。
    exefs/main.npdm 的 ACI0 程序号与 ctl/control.nacp 0x3038 的应用号对不上，只打一行【红】说清哪个号来自哪一层，
    出包照常（不因校验不过就拒绝：起局那道身份校验照旧拦，这里只是把原因提前、讲明白）。读不出 NPDM 就不比。"""
    try:
        npdm = Path(out, 'exefs', 'main.npdm').read_bytes()
        aci = struct.unpack_from('<I', npdm, 0x70)[0]
        if npdm[:4] != b'META' or npdm[aci:aci + 4] != b'ACI0':
            return
        npdm_id = struct.unpack_from('<Q', npdm, aci + 0x10)[0]
    except (OSError, struct.error):
        return
    if npdm_id != nacp_id:
        print(f'【红】程序号对不上：程序本体 exefs/main.npdm（ACI0）是 {npdm_id:016X}，元数据 ctl/control.nacp（0x3038）是 {nacp_id:016X}。'
              '这份源的程序和元数据来自不同区域 / 版本（拼装过的转包），装上后起局会被身份校验拦下（-104）。'
              '换一份同区域、没拼装过的原件重新出包；本包照常出完。', file=sys.stderr, flush=True)


def write_artifact(out, index_sha, files, total, graphics=None, packed=None):
    """game-build-artifact.json (A0 v1, android/contracts) beside manifest.json: what the
    device installer checks before activating the package, and what BootContract reads at launch.
    It names index.tsv's hash, so it is not listed in index.tsv itself. contentRoot is that hash."""
    with open(os.path.join(out, 'ctl', 'control.nacp'), 'rb') as f:
        nacp = f.read()
    if len(nacp) < 0x3040 or not struct.unpack_from('<Q', nacp, 0x3038)[0]:
        sys.exit('ctl/control.nacp has no application id')
    identity_mismatch_red(out, struct.unpack_from('<Q', nacp, 0x3038)[0])
    # modules 顺序 = 装载顺序（BootContract → load_modules_from_source → loader.c 全局符号解析），按 Horizon 序写：
    # main → subsdk0..N（数字序）→ sdk；字母序会让 subsdk 里和 sdk 重名的符号错绑到 sdk。
    modules = []
    # Path.glob 只把 pattern 段当模式、基路径按字面量走：out 带 [ ] 等元字符时
    # glob.glob(join(out, …)) 会把目录名当字符类 → 静默零匹配 → modules:[] 出包（qa-169163 实测）。
    for name in load_order(p.name[:-len('.patched.bin')]
                           for p in Path(out, 'modules').glob('*.patched.bin')):
        h = validate_module(os.path.join(out, 'modules'), name)
        m = {'name': name, 'source': 'revision', 'image': f'modules/{name}.patched.bin',
             'fixups': f'modules/{name}.fixups.tsv', 'gates': f'modules/{name}.gates.tsv', 'target': 'android'}
        if os.path.isfile(os.path.join(out, 'modules', name + '.widen.tsv')):
            m['widen'] = f'modules/{name}.widen.tsv'
        build = h.get('BUILD_ID', '').lower()
        if build:
            m['buildId'] = build
        modules.append(m)
    # SOURCE_DATE_EPOCH keeps the artifact (and its hash) reproducible across identical builds.
    stamp = datetime.datetime.fromtimestamp(int(os.environ.get('SOURCE_DATE_EPOCH', '0')) or datetime.datetime.now().timestamp(),
                                            datetime.timezone.utc)
    artifact = {
        'version': 1, 'titleId': f'{struct.unpack_from("<Q", nacp, 0x3038)[0]:016X}', 'contentRoot': 'sha256-' + index_sha,
        'target': 'android', 'guestAbi': 'aarch64', 'rewriteAbi': REWRITE_ABI,
        'runtime': {'version': RUNTIME_VERSION, 'backend': 'vulkan'},
        'package': {'manifest': 'manifest.json', 'indexSha256': index_sha, 'files': files, 'bytes': total},
        'npdm': 'exefs/main.npdm', 'control': 'ctl/control.nacp', 'modules': modules,
        'romfs': 'romfs.std' if os.path.isfile(os.path.join(out, 'romfs.std')) else 'romfs',   # 镜像形态（romfs_image）：启动校验按文件核
        'createdAt': stamp.isoformat(timespec='seconds').replace('+00:00', 'Z'),
        'toolchain': {'rewriter': f'runtime/rewriter@{REWRITE_ABI}', 'packer': 'android/tools/make_pack.py@1'},
    }
    # 出包版本（12-03，同 iOS 程序包清单 packed_by_version / packed_by_build）：记在出包这一刻，起局日志「出包版本」一行读它；没给的项不写
    artifact.update({k: v for k, v in (packed or {}).items() if v})
    for key, rel in (('systemData', 'systemdata'), ('shaders', 'shaders')):
        if os.path.isdir(os.path.join(out, rel)):
            artifact[key] = rel
    if os.path.isfile(os.path.join(out, 'aoc.tsv')) and os.path.isdir(os.path.join(out, 'aoc')):
        artifact['aoc'] = {'index': 'aoc.tsv', 'root': 'aoc'}
    if graphics is not None:
        # 只有图形这一项可选能力由本仓实现；requiredFeatures 里出现别的名字，BootContract 会拒绝整个包。
        if graphics['title_id'] != artifact['titleId']:
            sys.exit(f"graphics descriptor titleId {graphics['title_id']} != package {artifact['titleId']}")
        descriptor = os.path.join(out, GRAPHICS_MANIFEST)
        if not os.path.isfile(descriptor):
            sys.exit(f'graphics descriptor was not packed at {GRAPHICS_MANIFEST}')
        with open(descriptor, 'rb') as f:
            packed = f.read()
        if len(packed) != graphics['bytes'] or hashlib.sha256(packed).hexdigest() != graphics['sha256']:
            sys.exit('packed graphics descriptor does not match the input bytes')
        artifact['requiredFeatures'] = [GRAPHICS_FEATURE]
        artifact['extensions'] = {GRAPHICS_FEATURE: {'manifest': GRAPHICS_MANIFEST,
                                                    'sha256': graphics['sha256'],
                                                    'bytes': graphics['bytes']}}
    with open(os.path.join(out, 'game-build-artifact.json'), 'w', encoding='utf-8', newline='\n') as f:
        json.dump(artifact, f, ensure_ascii=False, indent=1)
        f.write('\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('out')
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--root')
    source.add_argument('--synthetic', action='store_true')
    source.add_argument('--attach-graphics', metavar='DESCRIPTOR',
                        help='挂直连描述符到 out 这份刚出好的包（一遍出包：先出包、再从它算描述符、再挂上；见 attach_graphics）')
    parser.add_argument('--sysdata', help='unsupported here; pass player system data to refresh')
    parser.add_argument('--game-resource-cache', type=Path, help='memo of verified static game index rows')
    parser.add_argument('--game-resource-root', type=Path,
                        help='original frozen game input for a separate extract/direct result root')
    parser.add_argument('--force', action='store_true')
    parser.add_argument('--direct-vulkan', action='store_true', help='experimental direct Vulkan module-selection descriptor')
    parser.add_argument('--direct-graphics', metavar='DESCRIPTOR',
                        help='graphics.v1.json from the direct pipeline: packs it at ' + GRAPHICS_MANIFEST +
                             ' and declares requiredFeatures [' + GRAPHICS_FEATURE + ']')
    parser.add_argument('--packed-by-version', default='', help='出包版本：启动器界面版本字（pack/jobs/core.display_version）')
    parser.add_argument('--packed-by-build', default='', help='出包版本：引擎提交号前 9 位（pack/jobs/core.engine_commit）')
    args = parser.parse_args()
    if args.attach_graphics:
        if args.direct_graphics or args.direct_vulkan or args.game_resource_cache or args.force:
            parser.error('--attach-graphics only takes the pack and the packed-by stamp')
        n, total = attach_graphics(os.path.abspath(args.out), args.attach_graphics,
                                   packed=dict(packed_by_version=args.packed_by_version, packed_by_build=args.packed_by_build))
        print(f'{n} files, {total} bytes: {os.path.abspath(args.out)}（已挂直连描述符）')
        return
    if args.sysdata:
        parser.error('--sysdata must be supplied to refresh; make_pack reads the prepared product root')
    if args.game_resource_root and (args.synthetic or not args.game_resource_cache):
        parser.error('--game-resource-root requires --root and --game-resource-cache')
    if args.synthetic and args.direct_vulkan:
        parser.error('--direct-vulkan requires a real Vulkan product root')
    out = os.path.abspath(args.out)
    check_output(out, args.force)   # before any rewriting, so a wrong path fails at once
    if args.root:
        for source_dir in (args.root,):
            if not source_dir:
                continue
            src, dst = os.path.realpath(source_dir), os.path.realpath(out)
            try:
                overlap = os.path.commonpath((src, dst)) in (src, dst)
            except ValueError:  # different Windows drives cannot overlap
                overlap = False
            if overlap:
                parser.error('output must not overlap the product root')
    graphics = load_graphics(args.direct_graphics) if args.direct_graphics else None
    with tempfile.TemporaryDirectory() as tmp:
        root = args.root if args.root else synthetic_root(tmp)
        if graphics is not None and os.path.isfile(os.path.join(root, GRAPHICS_MANIFEST)):
            parser.error(f'{GRAPHICS_MANIFEST} already exists under the product root; '
                         'keep one source: pass it with --direct-graphics instead')
        staging = os.path.join(tmp, 'modules')
        game_entries = None
        cache = None
        if args.game_resource_cache:
            game = args.game_resource_root.resolve(strict=True) if args.game_resource_root else Path(root).resolve()
            prepared = Path(root).resolve()
            cache_dir = args.game_resource_cache.resolve()
            if any(cache_dir == item or cache_dir.is_relative_to(item) or item.is_relative_to(cache_dir)
                   for item in (game, prepared, Path(out).resolve())):
                parser.error('game resource cache must be separate from the inputs and output')
            if game != prepared:
                # Extract/direct run on a derivative of the game input. Their
                # output can replace shaders, but never the game identity.
                for rel in ('ctl/control.nacp', 'exefs/main.npdm', 'exefs/main'):
                    if (game / rel).read_bytes() != (prepared / rel).read_bytes():
                        parser.error('game resource root does not belong to the prepared root')
            game_entries = game_resource_entries(os.fspath(game), staging, '' if args.synthetic else args.sysdata)
            cache = cache_dir, game_entries
        entries = entries_from_root(root, staging, '' if args.synthetic else args.sysdata,
                                    args.direct_vulkan, game_entries=game_entries)
        if graphics is not None:
            entries.append((GRAPHICS_MANIFEST, args.direct_graphics))
        n, total = write_pack(out, entries, args.force, graphics, static_cache=cache,
                              packed=dict(packed_by_version=args.packed_by_version, packed_by_build=args.packed_by_build))
    print(f'{n} files, {total} bytes: {out}')


if __name__ == '__main__':
    main()
