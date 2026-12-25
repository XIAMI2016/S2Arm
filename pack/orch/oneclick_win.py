#!/usr/bin/env python3
"""Windows 一键出包（Windows 出包机道，11-05 维护者「大游戏在 windows 上编，不用在 Mac 上挤」）：原件 → 解包 → 八个轻阶段 → 抽取 + 直连库 → 产物，全在本机。

  python -X utf8 -m pack.orch.oneclick_win <原件目录 | Switch 2 导出目录 | .nup> --out <工作目录> [--target ios|mac|android]
         [--title-id <程序号>] [--bundle-id <包名>] [--shell <预编壳目录>] [--jobs N] [--install <手机 UDID> [--name <桌面显示名>]]
  python -X utf8 -m pack.orch.oneclick_win --check [--target ios|mac] [--shell <壳目录>]    只做环境自检（一行一项，缺件退 75）
    启动器客户端不读这里：读 pack/jobs/winenv.py --json（统一开始前检查，出包件这几项就取本文件 env_items）
  --from-extract <解包目录>（代替原件，同 Mac pack/oneclick/oneclick.sh）：跳过认包 / 解包，用已解好的目录（exefs/main、unpack.tsv、romfs、ctl、aoc），
    认游戏读 unpack.tsv、不要 prod.keys / 原件；原件目录指向不存在的路径（追加内容阶段按「本机没原件」跳过，DLC 已在解包目录里）
  --events <文件>（机器读事件流，契约同 Mac 一键出包，启动器 pack/jobs/ipa.py oneclick_result() 直接读）：每行一个 JSON，都带 ev 与 t（秒）——
    stage（k / n / name）、stage_end（name / ok / elapsed）、say（msg）、result（ok；iOS 成功带 ipa / pack / files / size / build_id / graphics_mode，
    Mac 目标带 root；都带 aoc_missing、elapsed；失败带 msg）。人读输出不变；没给就一行不写

产物（<工作目录>/）：
  extract/            解包目录（nx_unpack / ns2_dump 产物，同 Mac 一键出包）
  roots/<款>@…        产物根（pack/orch 事务布局，现行 = <款>@现行）
  direct/             直连库（iOS 或 Mac 目标，graphics/tools/direct/direct_lib.py，原生 Python 直接起各工具，不经 shell）
  pkg/                --target ios：<款>.ipa（不签名，交侧载工具签）+ pack/ 资源包 v2；--target mac：product/ = 现行版本各项联接 + shaders/direct（普查回传整棵）
  timing.tsv          每步一行「步<TAB>秒<TAB>退出码」
--install <UDID>（只 iOS 目标）：出好后接 pack/orch/install_win.py——Impactor 官方命令行 plumesign 签名 + 装机（复用玩家在 Impactor 里登过的账号），再推资源包；
  原件到手机上一条命令、不用点。桌面显示名缺省带后缀「Win」（「<游戏名> S2Arm Win」，同实验包「实验」后缀一处出；11-06 维护者：
  测试设备上和 Mac 签的同款并存时 维护者 分不清），--suffix 另给（空串 = 不带）；不带 --install（Windows 出包机替 Mac 出包）不加后缀。事件流多一行 install（ok / bundle_id / elapsed，失败带 msg / code）。
退出码：0 成功；1 失败（标准输出最后一行【红】说明停在哪一步）；3 内容缺口（直连库出不了）；75 环境缺件（--check 同口径）。
今晚实测（11-05 Windows 出包机 20 核）：旷野之息 解包 39 秒 / 轻阶段 ~260 秒 / 直连库 267 秒 / ipa 136 秒；金刚 导出整理 91 秒 / 轻阶段 ~300 秒 / 直连库 493 秒 / ipa 196 秒。
"""
import os as _pw_os, sys as _pw_sys; _pw_sys.path.append(_pw_os.path.join(_pw_os.path.dirname(_pw_os.path.abspath(__file__)), '..', '..', 'tools')); from pool_workers import cores  # noqa: E402  核数 / 进程池路数唯一来源（tools/pool_workers.py，#1332）
import argparse, glob, importlib.util, json, ntpath, os, re, shutil, stat, subprocess, sys, tempfile, time
from contextlib import contextmanager
from pathlib import Path
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
from pack.orch import shortroot   # noqa: E402
from pack.multi_program import programs_of   # noqa: E402
from pack.metal import toolchain as metal_toolchain   # noqa: E402  Metal 工具链目录与版本的唯一来源

R = Path(__file__).resolve().parents[2]
PY = sys.executable
WIN = os.name == 'nt'
LINUX = sys.platform.startswith('linux')   # Linux 与 Windows 同走本文件的 Python 编排；iPhone 包的 Metal 出库走 Darling
SRC_EXT = ('.nsp', '.xci', '.nsz', '.xcz')


RT_NAME = re.compile(r'\A[0-9a-f]{16}\.(ctl|code)\Z')
def put_rt(x, rt):
    """--rt-shaders：真机转储的着色器（DM_NVN_SHDUMP 存的 <键>.ctl / .code，游戏文件里抽不到、真机首遇只能现编的）拷进本单解包目录 x/rt_shaders/，
    播种（refresh.seed）带进产物根、直连阶段（direct_lib.py rt_dump_merge.py）并进库。只用于内部验证包：转储是游戏内容、只在本机解包目录、不分发，玩家包没有它。
    只收「<16 位小写十六进制键>.ctl / .code」且两样成对的文件，别的一律报红不收；返回支数"""
    rt = Path(rt); fs = sorted(p for p in rt.iterdir() if p.is_file()) if rt.is_dir() else None
    if fs is None: raise Fail(f'--rt-shaders {rt} 不是目录')
    bad = [p.name for p in fs if not RT_NAME.match(p.name)]
    if bad: raise Fail(f'--rt-shaders {rt} 里有不认的文件（只收 <16 位键>.ctl / .code）：{bad[:5]}')
    keys = {}
    for p in fs: keys.setdefault(p.stem, set()).add(p.suffix)
    lone = sorted(k for k, s in keys.items() if s != {'.ctl', '.code'})
    if lone: raise Fail(f'--rt-shaders {rt} 里 .ctl / .code 不成对：{lone[:5]}')
    if not keys: raise Fail(f'--rt-shaders {rt} 是空目录')
    d = Path(x) / 'rt_shaders'; d.mkdir(exist_ok=True)
    for p in fs: shutil.copyfile(p, d / p.name)
    return len(keys)


class Fail(Exception):
    def __init__(self, msg, code=1): super().__init__(msg); self.code = code


def bash_exe():
    from .bash import find_bash
    return find_bash(nt=True)


def mixed(p):   # Windows 原生 Python 与 Git Bash 都认的写法（R:/a/b）
    return str(p).replace('\\', '/')


METAL_LAYOUTS = (('bin',), ('ios', 'bin'))   # 官方安装器（NSIS）现行：<安装目录>\bin\metal.exe（转发到 metal\<版本>\bin）；早期版本：ios\bin\metal.exe
METAL_UNINSTALL = (r'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall', r'SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall')


def _reg_values():
    r"""Windows 注册表里和 Metal 有关的两类登记（非 Windows → 空）：
    paths = 现在的 PATH（HKCU\Environment + HKLM 系统环境，展开 %变量%）——启动器开着时才装的工具，进程里继承的 PATH 是旧的，要现读；
    homes = 官方安装器的卸载登记（DisplayName 以 Metal Developer Tools 开头）的安装目录：安装器不写 PATH，玩家在安装界面改了目录（装到 D 盘）时只有这里记着"""
    if not WIN:
        return [], []
    try:
        import winreg
    except ImportError:   # 单测在 Mac / Linux 上把 WIN 设成真（as_windows）时没有 winreg：当作注册表里什么都没登记
        return [], []
    paths, homes = [], []
    for hive, key in ((winreg.HKEY_CURRENT_USER, 'Environment'),
                      (winreg.HKEY_LOCAL_MACHINE, r'SYSTEM\CurrentControlSet\Control\Session Manager\Environment')):
        try:
            with winreg.OpenKey(hive, key) as k:
                paths.append(winreg.ExpandEnvironmentStrings(winreg.QueryValueEx(k, 'Path')[0]))
        except OSError:
            pass
    for hive in (winreg.HKEY_LOCAL_MACHINE, winreg.HKEY_CURRENT_USER):
        for root in METAL_UNINSTALL:
            try:
                top = winreg.OpenKey(hive, root)
            except OSError:
                continue
            with top:
                for i in range(winreg.QueryInfoKey(top)[0]):
                    try:
                        with winreg.OpenKey(top, winreg.EnumKey(top, i)) as k:
                            def val(name):
                                try: return str(winreg.QueryValueEx(k, name)[0] or '')
                                except OSError: return ''
                            if not val('DisplayName').startswith('Metal Developer Tools'):
                                continue
                            home = val('InstallLocation') or str(Path(val('UninstallString').strip().strip('"')).parent)
                            if home and home not in homes:
                                homes.append(home)
                    except OSError:
                        continue
    return paths, homes


def metal_search(environ=None, reg=None):
    """按优先级列出找 metal.exe 的每一处：[(来源, metal.exe 路径或 None, 找到?)]。显式 S2A_METAL_BIN 只列它一处（显式配置无效时不另选一份）。
    其余依次：玩家手动指定的文件夹（S2A_METAL_PICKED）→ 启动器启动时的 PATH（随包 s2arm_env.cmd 换 PATH 前存进 S2A_USER_PATH）→ 注册表里现在的 PATH（装完没重启启动器）→
    官方安装器卸载登记的安装目录（改过安装目录）→ 官方默认目录（%ProgramW6432% / %ProgramFiles%，系统不在 C 盘也认）。
    「复制错误摘要」带上这张表，玩家一贴就知道哪一处没找到。reg：单测注入 (paths, homes)"""
    e = os.environ if environ is None else environ
    configured = e.get('S2A_METAL_BIN')
    if configured:
        p = Path(configured) / 'metal.exe'
        return [('S2A_METAL_BIN', str(p), p.is_file())]
    rows = []
    picked = e.get('S2A_METAL_PICKED')   # 玩家在「准备这台电脑」里手动指定的文件夹（启动器 MetalFolder，已解析到 metal.exe 所在目录）
    if picked:
        p = Path(picked) / 'metal.exe'
        rows.append(('手动指定的文件夹', str(p), p.is_file()))
    def path_row(label, value):
        found = shutil.which('metal.exe', path=value) if value else None
        # PATH 可以含相对目录；后续编译在仓库目录运行，传给子进程前固定为绝对路径。
        rows.append((label, str(Path(found).absolute()) if found else None, bool(found)))
    path_row('启动器启动时的 PATH', e.get('S2A_USER_PATH') or e.get('PATH'))
    paths, homes = _reg_values() if reg is None else reg
    path_row('注册表里现在的 PATH', os.pathsep.join(paths))
    seen = set()
    def home_rows(label, home):
        for layout in METAL_LAYOUTS:
            p = Path(home, *layout, 'metal.exe')
            if str(p).lower() in seen:
                continue
            seen.add(str(p).lower())
            rows.append((label, str(p), p.is_file()))
    for home in homes:
        home_rows('官方安装器登记的安装目录', home)
    for var in ('ProgramW6432', 'ProgramFiles'):
        if e.get(var):
            home_rows('官方默认目录', str(Path(e[var]) / 'Metal Developer Tools'))
    home_rows('官方默认目录', r'C:\Program Files\Metal Developer Tools')
    return rows


def metal_search_text(rows):
    """给错误摘要用的一行：「来源 路径 → 有 / 没有」，没在 PATH 上的写「PATH 里没有 metal.exe」"""
    return '；'.join(f'{label}：{path} → {"有" if ok else "没有"}' if path else f'{label}：里面没有 metal.exe' for label, path, ok in rows)


def metal_exe(environ=None, reg=None):
    """Windows Metal：metal_search 里第一处找到的；都没找到 → 显式配置那份或官方默认目录（调用方照实报缺）。
    作业层（core.env）在父进程按这里选一次，显式写成子进程的 S2A_METAL_BIN"""
    rows = metal_search(environ, reg)
    for _, path, ok in rows:
        if ok:
            return Path(path)
    return Path(rows[0][1]) if rows[0][0] == 'S2A_METAL_BIN' else Path(r'C:\Program Files\Metal Developer Tools\bin') / 'metal.exe'


def metal_bin():
    return metal_exe().parent


ROMFS_EXE = 'romfs/' + ('romfs_index.exe' if WIN else 'romfs_index')   # 预编 RomFS 索引：NativeAOT 单文件（launchers/windows/bundle_prepare_win.py），玩家机不要 .NET


def dsx_rel():   # 预编直连翻译库（Windows bundle_prepare_win.py / Linux launchers/linux/bundle_prepare_linux.py）在预编目录里的相对路径；Mac 不走本文件的编排，非 Linux 照旧 dsx.dll
    return 'dsx/libdsx.so' if LINUX else 'dsx/dsx.dll'


def dsh_vklib_prebuilt():
    """预编 Vulkan 库工具（安卓直连库，graphics/tools/direct/vklib/dsh_vklib.py prebuilt：摘要同本引擎源码才认）→ 路径 | None"""
    sys.path.insert(0, str(R / 'graphics/tools/direct/vklib')); import dsh_vklib
    pb = dsh_vklib.prebuilt()
    return pb and pb[0]


def prebuilt(rel, ident=None):
    """启动器随发版预编的件（S2A_PREBUILT_TOOLS = Binaries/Prepare，launchers/windows/bundle_prepare_win.py 编；同 dsh_batch.py prebuilt 的口径）：
    文件在、且给了身份时与同目录 .src_digest 相同 → 路径；没设 / 不在 / 身份不符（引擎源码比预编件新）→ None，调用方照旧现编"""
    # 只有 Linux 发版走这条兜底（引擎目录里真随包了 Prepare）。Windows / Mac 保持「没变量就现编」：
    #   那边变量一定被作业层设上，兜底只会在开发树里命中旧件，而 ident=None 的几处只判文件在不在、不核身份
    fallback = str(R / 'Binaries/Prepare') if sys.platform.startswith('linux') else None
    d = os.environ.get('S2A_PREBUILT_TOOLS') or fallback
    if not d: return None
    p = Path(d, rel)
    if ident is not None:
        try:
            if (p.parent / '.src_digest').read_text(encoding='utf-8').strip() != ident: return None
        except OSError: return None
    return p if p.is_file() else None


PINS = R / 'launchers/macos/requirements-runtime.txt'   # 出包运行时的第三方包锁定清单：玩家 Mac（bundle_runtime.py）与 Windows（bundle_runtime_win.py）包都按它带


def python_pins():
    """锁定清单里每个包：没装 → 「名 缺」，装了版本不同 → 「名 现有 x，要 y」→ 不符的列表（空 = 全符）。
    11-26 换新的 Windows 出包机：自检只核 Python ≥ 3.12，没装 lz4 照样全绿，出包到宽屏扫描才 ModuleNotFoundError；另一台出包机装的 capstone / numpy 也比清单新、玩家包是清单版本"""
    from importlib import metadata
    bad = []
    for line in PINS.read_text(encoding='utf-8').splitlines():
        line = line.split('#', 1)[0].strip()
        if '==' not in line:
            continue
        name, want = (x.strip() for x in line.split('==', 1))
        try:
            have = metadata.version(name)
        except metadata.PackageNotFoundError:
            bad.append(f'{name} 缺'); continue
        if have != want:
            bad.append(f'{name} 现有 {have}，要 {want}')
    return bad


def env_items(target, shell):
    """环境自检：(项, 好?, 说明, 状态, 官方下载页)。只读不改、不下载；缺件写清去哪拿。
    状态：ok / missing / mismatch（有、但版本或身份不符，给了 found 为真的）；官方下载页（第 5 项）只给玩家要自己装、不能随包带的件（许可不许再分发），现无（Metal 由 winenv 核，下载页在 winenv.OFFICIAL）"""
    out = []
    def add(name, ok, why, found=False, url=None): out.append((name, bool(ok), why, 'ok' if ok else 'mismatch' if found else 'missing', url))
    pre = os.environ.get('S2A_PREBUILT_TOOLS')   # 启动器随发版预编（launchers/windows/bundle_prepare_win.py）：编译器 / 构建工具 / .NET SDK 各项改核对应预编件在不在
    bad = python_pins()
    add('python', sys.version_info >= (3, 12) and not bad,
        f'{sys.version.split()[0]}（要 ≥ 3.12）' + (f'；第三方包与锁定清单不符：{"、".join(bad)}（按 launchers/macos/requirements-runtime.txt 装同一版本，玩家 Mac / Windows 包都按它带）' if bad else ''), found=True)
    if pre:
        sys.path.insert(0, str(R / 'translator')); import dsh_batch
        try: gd = prebuilt('gamedec/' + ('gamedec.exe' if WIN else 'gamedec'), gamedec_id())
        except Fail: gd = None
        miss = [n for n, ok in (('nx_unpack', prebuilt('nx_unpack/' + ('nx_unpack.exe' if WIN else 'nx_unpack'), nx_unpack_id())), ('gamedec', gd),
                                ('romfs', prebuilt(ROMFS_EXE)),
                                (('dsh_vklib', dsh_vklib_prebuilt()) if (LINUX and target == 'android') else   # 安卓直连库是 Vulkan 库工具出；Linux iPhone 用 dsh_batch（Metal 出库）
                                 ('dsh_batch', dsh_batch.prebuilt(dsh_batch.src_digest(os.path.join(dsh_batch.DSH, 'batch', 'dsh_batch.csproj'))) and dsh_batch.prebuilt_xfp()))) if not ok]
        add('prebuilt-dotnet', not miss, f'预编 C# 件（{pre}，源码身份与本引擎相同才用）' + (f'缺或身份不符：{"、".join(miss)}' if miss else '齐'))
    else:
        add('dotnet', shutil.which('dotnet'), 'nx_unpack / RomFS 索引 / 直连出库（.NET 10 SDK）')
    if pre:
        sys.path.insert(0, str(R / 'graphics/widen/scan')); sys.path.insert(0, str(R / 'graphics/tools')); sys.path.insert(0, str(R / 'graphics/tools/shbake')); import ui_lyt, nxfmt, nxsh_extract
        miss = [n for n, ok in ((dsx_rel(), prebuilt(dsx_rel())), ('codecs/' + ui_lyt.yaz0enc_name(), ui_lyt.yaz0enc_prebuilt()),
                                ('codecs/libyaz0dec', nxfmt.prebuilt_lib()), ('codecs/libcrilayla', nxsh_extract.cri_prebuilt())) if not ok]
        add('clang', not miss, f'预编直连翻译库 dsx / Yaz0 / CRI 小库（{pre}）' + (f'缺 {"、".join(miss)}' if miss else '齐'))
    else:
        add('clang', os.environ.get('S2A_CLANG') or shutil.which('clang'), '直连翻译库 dsx / Yaz0 小库现编')
    if LINUX and target != 'android':
        # Linux 的 Metal 走 Darling + 设置里一键下载的工具链（不在随包预编件里）。
        root = metal_toolchain.default_root()
        shim = Path(os.environ.get('S2A_METAL_SHIM') or R / 'tools/darling-metal')
        install = Path(os.environ.get('S2A_DARLING_INSTALL') or Path.home() / '.local/share/S2Arm/darling')
        bad = metal_toolchain.mismatches(root)
        ok = (not bad and (shim / 'xcrun').is_file()
              and (install / 'bin/darling-run').is_file() and (install / 'libexec/darling').is_dir())
        add('metal', ok, f'Darling（{install}）+ Apple Metal Toolchain {metal_toolchain.VERSION}（{root}）' + (f'；版本不符：{"、".join(bad)}' if bad else '') + '；设置里可一键安装工具链', found=(root / 'bin/metal').is_file())
    elif not LINUX:
        metal = metal_exe()
        add('metal', metal.is_file() if WIN else True, f'Metal Developer Tools（{metal.parent}；S2A_METAL_BIN 可指定，否则查 PATH / 官方安装目录）')
    sys.path.insert(0, str(R / 'graphics/tools/shbake')); import zstd_lib
    try: zstd_lib._lib(); zok, zwhy = True, 'libzstd 已装上'
    except zstd_lib.ZstdError as e: zok, zwhy = False, f'{e}（zstd 官方发行包加进 PATH）'
    add('zstd', zok, zwhy)
    tz = os.environ.get('S2A_TZDATA_CACHE')
    add('tzdata', (R / 'Binaries/Prepare/Tzdata/output').is_dir() or (tz and Path(tz, 'output').is_dir()),
        '钉版时区离线产物（S2A_TZDATA_CACHE/output，Mac 上 services/systemdata/make_tzdata.sh 生成后带来）')
    fonts = os.environ.get('S2A_FONTS')
    add('fonts', fonts and len(glob.glob(os.path.join(glob.escape(fonts), '*.bfttf'))) == 7, '开源共享字体 7 份（S2A_FONTS，Mac 上 pack/fonts/make_open_fonts.py 生成后带来）')
    if pre:
        from pack import rewriter
        rw = rewriter.bundled()
        add('rewriter', rw, f'预编改写器（{pre}\\rewriter，源码指纹与本引擎相同才用）' + ('' if rw else '：缺或指纹不符'))
    else:
        add('rewriter-deps', os.environ.get('S2A_REWRITER_DEPS') and os.path.isdir(os.environ['S2A_REWRITER_DEPS']), '改写器固定依赖（Capstone / LZ4，S2A_REWRITER_DEPS）')
        add('cmake', shutil.which('cmake') and shutil.which('ninja'), '改写器现编（cmake + ninja）')
    # OpenGL 款 glslang / spirv-cross 只给苹果离线库用：安卓 GL 款运行时由系统驱动编（graphics/tools/direct/direct_lib.py 安卓分流不出库），Linux 的 glslangValidator 随包带（Binaries/Prepare/glslang），不核
    if not LINUX:
        # 按接口才用的工具也在起单前核（11-05 维护者：缺就报红停单，不到直连库那步才发现）：OpenGL 款要 glslangValidator，版本与 Mac（Homebrew）同、钉在 glslang/build.sh；
        #   spirv-cross 由直连库按仓库源码现编（translator/spvc_inproc.py cli，要 clang++），不另装
        gv_want = re.search(r'^VER=([^;\s]+)', (R / 'graphics/third_party/glslang/build.sh').read_text(encoding='utf-8'), re.M).group(1)
        gv = prebuilt('glslang/glslangValidator.exe') or shutil.which('glslangValidator')
        gv_have = subprocess.run([gv, '--version'], capture_output=True, text=True).stdout.splitlines()[:1] if gv else []
        add('glslang', gv_have and re.fullmatch(rf'Glslang Version: \d+:{re.escape(gv_want)}', gv_have[0].strip()),
            f'OpenGL 款直连库要 glslangValidator {gv_want}（现有：{gv_have[0].strip() if gv_have else "PATH 上没有"}；Windows 上 bash graphics/third_party/glslang/build_cli_win.sh 编，放进机器环境 PATH）', found=bool(gv_have))
        if pre:
            sys.path.insert(0, str(R / 'translator')); import spvc_inproc
            add('spirv-cross', spvc_inproc.prebuilt(spvc_inproc.LIB) and spvc_inproc.prebuilt('cli', 'bin', spvc_inproc.CLI),
                f'预编 spirv-cross 进程内库 + 命令行（{pre}\\spvc，源码身份与本引擎相同才用）')
        else:
            add('clang++', shutil.which('clang++'), '直连库现编 spirv-cross 命令行（spvc_inproc.py cli）')
    from pack.orch.stages import LAYOUT_ZSTD   # 布局阶段钉的 zstd 命令行版本（11-05 一次成功线 ty4 01009B500007C000：Windows 出包机 1.5.6，轻阶段才报「布局需要钉版zstd 1.5.7」）
    zc = shutil.which('zstd'); zv = subprocess.run([zc, '--version'], capture_output=True, text=True).stdout.strip() if zc else ''
    add('zstd-cli', re.search(rf'\bv{re.escape(LAYOUT_ZSTD)}\b', zv), f'布局阶段要 zstd 命令行 {LAYOUT_ZSTD}（现有：{zv or "PATH 上没有"}；' + (f'官方发行包 zstd-v{LAYOUT_ZSTD}-win64 放进机器环境 PATH' if WIN else f'装 zstd {LAYOUT_ZSTD}（发行版包管理器或官方源码编）') + '）', found=bool(zv))
    if target == 'ios':
        sys.path.insert(0, str(R / 'pack/shell')); import manifest
        want = manifest.current_id()
        found = bool(shell) and Path(shell, 'manifest.json').is_file()
        have = found and json.load(open(Path(shell, 'manifest.json'), encoding='utf-8'))['details']['shellId'] == want
        add('shell', have, f'预编壳 {want}（--shell 指向 <壳目录>，含 manifest.json 与 root/；Mac 上 pack/shell_build.sh 出）', found=found)
    return out


class Run:
    def __init__(self, out, events=None):
        global ASIDE
        self.scratch = None
        self.out = Path(out); self.out.mkdir(parents=True, exist_ok=True)
        ASIDE = self.out / '.s2a-stale'; rmtree_loud(ASIDE, strict=False)   # 上次挪开的删不掉的目录：这次身份能删就清掉，删不掉照说
        self.timing = open(self.out / 'timing.tsv', 'a', encoding='utf-8', newline='\n')
        self.evf = open(events, 'w', encoding='utf-8', newline='\n') if events else None; self.k = 0

    def ev(self, kind, **kw):   # 事件流一行（--events，见文件头）；没给就不写
        # 事件给界面：玩家只看到自己选的路径。show 逐字替换（文案中间的路径），to_long 再按不分大小写、不分 / \\ 换前缀
        #   （诊断#0e3bd5：result 的 ipa 路径大小写 / 分隔符和登记的短入口不一致，show 没换回，子进程退出拆了联接，父进程拷 ipa 报 WinError 3）
        tbl = shortroot.table_now()
        kw = {k: shortroot.to_long(shortroot.show(v), tbl) if isinstance(v, str) else v for k, v in kw.items()}
        if self.evf: self.evf.write(json.dumps({'ev': kind, 't': int(time.time()), **kw}, ensure_ascii=False) + '\n'); self.evf.flush()

    def say(self, msg):
        msg = shortroot.show(msg); print(msg, flush=True); self.ev('say', msg=msg)

    def step(self, name, fn):
        t = time.time(); rc = 0; self.k += 1; self.ev('stage', k=self.k, n=None, name=name)
        print(f'[{time.strftime("%H:%M:%S")}] 开始：{name}', flush=True)   # 装机作业按开头行就进这一段（pack/jobs/ipa.py win_milestone），不再等上一步收尾才切
        try: return fn()
        except Fail as e: rc = e.code; raise
        except Exception: rc = 1; raise
        finally:
            dt = time.time() - t; self.timing.write(f'{name}\t{dt:.1f}\t{rc}\n'); self.timing.flush()
            print(f'[{time.strftime("%H:%M:%S")}] {name}：{dt:.1f} 秒' + ('' if rc == 0 else f'（rc={rc}）'), flush=True)
            self.ev('stage_end', name=name, ok=rc == 0, elapsed=int(dt))

    def sh(self, args, log, env=None, ok=(0,), cwd=None):
        with open(self.out / log, 'w', encoding='utf-8', newline='\n') as f:
            p = subprocess.run(args, stdout=f, stderr=subprocess.STDOUT, env=env, cwd=cwd or R)
        if p.returncode not in ok:
            raise Fail(f'{log}：rc={p.returncode}；' + log_reason((self.out / log).read_text(encoding='utf-8', errors='replace')), p.returncode if p.returncode in (3, 75) else 1)   # 3 内容缺口 / 75 环境缺件（如缺 Git Bash、gamedec 编不出）原样上交，Windows 出包机道按 75 落回 Mac
        return p.returncode


def log_reason(text, limit=600):
    """工具日志 → 一句原因：有 Python 异常就以异常那一行（「XxxError: …」）开头、保住它，后面的附注（清理也失败之类，PEP 678 打在异常行之后）
    能放多少放多少；没有异常行照旧取末 3 行。原先一律取末 3 行的末 300 字，附注把原异常挤掉（#754：玩家报告里只剩「改名回去也失败」）"""
    lines = text.strip().splitlines()
    exc = max((i for i, l in enumerate(lines) if re.match(r'^[A-Za-z_][\w.]*(Error|Exception|Exit|Interrupt|Fail|Conflict|UnsafeRoot)\b.*', l)), default=None)
    if exc is None:
        # D-Z2VA：没有 Python 异常行时取最后一条红行（失败那一步自己写的原因：直连库「🔴 出库失败 rc=1：<.NET 异常头>：dsh_batch.py 退出码 1：<调用栈>（<日志>）」）。
        #   原先取末 3 行末 300 字，近 2 KB 的红行只剩调用栈尾巴，异常类型和消息全丢。超长时保住开头（原因）和结尾（日志路径），省中间
        red = [l.strip() for l in lines if '【红】' in l or '🔴' in l]
        if red:
            return clip(red[-1], limit)
        return ' / '.join(lines[-3:])[-300:]
    head = ' / '.join(lines[exc:])
    return head if len(head) <= limit else head[:limit] + '…'


def clip(text, limit):
    """超过 limit 字的一行：留开头约三分之二、结尾其余，中间换成「 … 」"""
    if len(text) <= limit:
        return text
    h = limit * 2 // 3
    return text[:h] + ' … ' + text[-(limit - h - 3):]


def nx_unpack_id():   # 源码身份（现编目录名与预编件 .src_digest 共用）：pack/nx_unpack 的源码 + 仓根共用编译属性 Directory.Build.props（编法在那里，改了要换件）
    import hashlib
    src = b''.join(Path(f).read_bytes() for f in sorted(glob.glob(os.path.join(glob.escape(str(R / 'pack/nx_unpack')), '*.cs')) + glob.glob(os.path.join(glob.escape(str(R / 'pack/nx_unpack')), '*.csproj'))) + [str(R / 'Directory.Build.props')])
    return hashlib.sha256(src).hexdigest()[:12]


def nx_unpack(run):
    ident = nx_unpack_id()
    pre = prebuilt('nx_unpack/' + ('nx_unpack.exe' if WIN else 'nx_unpack'), ident)
    if pre: return pre
    b = Path(os.environ.get('S2A_BIN') or run.out / 'bin') / ('nx_unpack_' + ident)
    exe = b / ('nx_unpack.exe' if WIN else 'nx_unpack')
    if not exe.is_file():
        run.sh(['dotnet', 'build', '-c', 'Release', str(R / 'pack/nx_unpack'), '-o', str(b), '-nologo', '-v', 'q'], 'nx_unpack_build.log')
    return exe


def community_patches(run, x, tid, target):
    """--patches：解包后按真构建号取这一款的社区补丁统一包与云端管线种子（pack/orch/community_env.py，Mac 道 oneclick.sh --patches 共用同一份），
    写进本进程环境交改写 / 种子阶段。11-25：维护方的 Windows 出包机道直接调本脚本，不经作业层，原先包里一条社区补丁都没有"""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import community_env   # 同目录（被别处当模块导入时脚本目录不一定在路径里）
    out, say = community_env.fetch(x, tid, target, run.out / 'community')
    os.environ.update(out)
    for s in say: run.say(s)


def from_extract(run, d):   # --from-extract：已解好的目录 → (x, 程序号, 原件目录)；原件目录指向不存在的路径（同 Mac：追加内容阶段按「本机没原件」跳过）
    x = Path(d).resolve()
    if not ((x / 'exefs' / 'main').is_file() and (x / 'unpack.tsv').is_file()): raise Fail(f'解包目录 {x} 要有 exefs/main 与 unpack.tsv（--from-extract）')
    tid = next((l.split('\t', 1)[1] for l in (x / 'unpack.tsv').read_text(encoding='utf-8').splitlines() if l.startswith('title_id\t')), '').strip().upper()
    if not re.fullmatch(r'[0-9A-F]{16}', tid): raise Fail(f'{x}/unpack.tsv 里读不出 title_id')
    return x, tid, x.parent / '.s2a-no-source'


TOOL_EXIT = 5   # 包已出好、但直连库工具出错（降级表 tool_error）：内部（出包道 / 门禁 / 普查）按失败计；作业层把 5 当出成、只给普通提示（同 pack/oneclick/oneclick.sh，12-21）


def tool_error(*roots):
    """产物根降级表（degrade.*.tsv）里的 tool_error 行（pack/stage_extract.sh、graphics/tools/direct/direct_lib.py 写）→ (说明列「直连库工具出错：原因」, 玩家提示列)；没有给 (None, None)"""
    for r in roots:
        for p in sorted(Path(r).glob('degrade.*.tsv')) if r else ():
            for line in p.read_text(encoding='utf-8', errors='replace').splitlines():
                f = line.split('\t')
                if len(f) == 5 and f[1].strip() == 'tool_error': return f[4].strip() or '直连库工具出错', f[3].strip()
    return None, None


def done_line(te):
    """收尾行的头：直连库工具出错就不打 🟢（12-21：原先工具出错照报 🟢，出包道 / 普查当成通过）"""
    return '🔴' if te else '🟢'


def done_tail(te):
    return f'；{te}（包已出好、可以玩，内部按失败计，退 {TOOL_EXIT}）' if te else ''


def aoc_missing(cur):   # 没解出的追加内容原始包文件名（产物根 aoc.log 的「追加内容缺」行，同 pack/roots.sh root_aoc_missing）
    try: return [c[1] for c in (l.split('\t') for l in (Path(cur) / 'aoc.log').read_text(encoding='utf-8', errors='replace').splitlines()) if len(c) > 1 and c[0] == '追加内容缺' and c[1]]
    except OSError: return []


def ipa_facts(p):   # 交付 IPA 的包号与画面模式（Info.plist 的 S2ABuildID / S2AGraphicsMode，ipa_tail.py 写、启动器读的同一份）
    import plistlib, zipfile
    with zipfile.ZipFile(p) as z:
        names = [n for n in z.namelist() if n.startswith('Payload/') and n.count('/') == 2 and n.endswith('.app/Info.plist')]
        if len(names) != 1: raise Fail(f'IPA 里 Payload/<App>.app/Info.plist 应恰好 1 份，实有 {len(names)} 份（{p}）')
        d = plistlib.loads(z.read(names[0]))
    if not d.get('S2AGraphicsMode'): raise Fail(f'交付的 IPA 读不出画面模式（{p}）')
    return d.get('S2ABuildID', ''), d['S2AGraphicsMode']


def drop_seed_link(x):
    """上一单播种把解包目录的 RomFS 整目录搬进了产物根、原处留的是指向存储的联接（pack/orch/refresh.py seed move_romfs）：
    重解前只删这个联接，不进去删（存储封存只读）"""
    from pack.orch.roots import is_link, remove_owned
    if is_link(x / 'romfs'): remove_owned(x / 'romfs')


def unpack(run, sources, title_id, program_index=0):
    """program_index > 0：多程序合集（一个应用里多支程序）解第 n 支到 extract_p<n>（nx_unpack --program-index，按内容自己的序号挑 Program / Control）"""
    x = run.out / ('extract' if not program_index else f'extract_p{program_index}')
    exe = run.step('编 nx_unpack', lambda: nx_unpack(run))
    env = dict(os.environ, PYTHONUTF8='1', S2A_NX_UNPACK=str(exe))
    s = Path(sources[0])
    nup = [p for p in sources if p.lower().endswith('.nup')] or (glob.glob(os.path.join(glob.escape(sources[0]), '*.nup')) if s.is_dir() else [])
    export = next((d for d in [s] + ([Path(p) for p in glob.glob(os.path.join(glob.escape(sources[0]), '*'))] if s.is_dir() else []) if (d / 'base/exefs/main.npdm').is_file()), None)
    drop_seed_link(x)
    rmtree_loud(x)
    if export is None and nup:   # Switch 2 NUP 容器：先展开成导出目录
        name = re.sub(r' \[.*$', '', Path(nup[0]).stem)
        export = run.out / 'ns2_dump' / name
        run.step('展开 NUP', lambda: run.sh([PY, '-X', 'utf8', str(R / 'pack/ns2_nup.py'), nup[0], str(export)], 'ns2_nup.log', env=env))
    if export is not None:   # Switch 2 导出目录（目录名即无控制分区时的标题：别改名）
        run.step('整理导出目录', lambda: run.sh([PY, '-X', 'utf8', str(R / 'pack/ns2_dump.py'), str(export), str(x)], 'ns2_dump.log', env=env))
        src_dir = export
    else:   # Switch 1 原件：按内容清单认款（pack/source_pick.py，与 Mac 一键出包同一份规则），本体 + 更新 + DLC 一起解
        keys = os.environ.get('S2A_KEYS') or os.path.expanduser('~/.switch/prod.keys')
        if not os.path.isfile(keys): raise Fail(f'prod.keys 不在：{keys}', 75)
        files = sorted(f for d in sources for f in ([d] if os.path.isfile(d) else glob.glob(os.path.join(glob.escape(d), '**', '*'), recursive=True)) if f.lower().endswith(SRC_EXT))
        if not files: raise Fail(f'{sources} 下没有 {"/".join(SRC_EXT)}')
        def pick():
            with tempfile.TemporaryDirectory() as t:
                with open(os.path.join(t, 'idx'), 'w', encoding='utf-8') as idx:
                    for i, f in enumerate(files, 1):
                        p = subprocess.run([str(exe), keys, '--inspect', f], capture_output=True)
                        if p.returncode == 0: Path(t, f'i{i}.json').write_bytes(p.stdout)
                        else: Path(t, f'i{i}.err').write_bytes(p.stderr)
                        idx.write(f'{i}\t{f}\n')
                p = subprocess.run([PY, '-X', 'utf8', str(R / 'pack/source_pick.py'), t], capture_output=True, text=True, encoding='utf-8', env=dict(env, S2A_WANT_TID=title_id or ''))
            if p.returncode: raise Fail('认游戏：' + p.stderr.strip()[-900:])   # 点名的文件最多 3 个、每个原因最多 300 字，留 300 字会把文件名截掉
            for l in p.stderr.splitlines(): print('   ' + l)
            lines = p.stdout.splitlines(); return lines[0], lines[4:]
        tid, sel = run.step('认游戏', pick)
        pi = [f'--program-index={program_index}'] if program_index else []
        run.step('解包' if not program_index else f'解包（序号 {program_index}）',
                 lambda: run.sh([str(exe), keys, str(x) + '.tmp', '--aoc-index', f'--title-id={tid}', *pi, *sel], 'unpack.log' if not program_index else f'unpack_p{program_index}.log'))
        os.replace(str(x) + '.tmp', x)
        src_dir = Path(sel[0]).parent
    run.step('直连版本旁注', lambda: run.sh([PY, '-X', 'utf8', str(R / 'pack/direct_profile_input.py'), str(x)], 'direct_profile_input.log', env=env))
    tid = next(l.split('\t', 1)[1] for l in (x / 'unpack.tsv').read_text(encoding='utf-8').splitlines() if l.startswith('title_id\t')).strip().upper()
    return x, tid, src_dir


GAMEDEC_SRC = ('pack/gamedec', 'compat/tree/src/ARMeilleure', 'compat/tree/src/Ryujinx.Cpu', 'compat/tree/src/Ryujinx.Memory', 'compat/tree/src/Ryujinx.Common')


def gamedec_id():   # 源码身份：gamedec 与它引用的 Ryujinx 工程按文件内容算（相对路径 + 字节，排序后摘要；跳过 bin / obj 编译产物）。
    #   现编目录名与预编件 .src_digest 共用。不用 git 树号：玩家机的引擎快照不是 git 仓库、也没装 git（11-06 启动器第 2 步干净运行时验收报 WinError 2）
    import hashlib
    h = hashlib.sha256()
    for d in GAMEDEC_SRC:
        base = R / d
        if not base.is_dir(): raise Fail(f'游戏解码器源码不全：缺 {d}', 75)
        for p in sorted(q for q in base.rglob('*') if q.is_file() and not {'bin', 'obj'} & set(q.relative_to(base).parts)):
            h.update(p.relative_to(R).as_posix().encode() + b'\0' + p.read_bytes() + b'\0')
    h.update(b'Directory.Build.props\0' + (R / 'Directory.Build.props').read_bytes() + b'\0')   # 仓根共用编译属性（编法在那里，改了要换件；同 nx_unpack_id）
    return h.hexdigest()[:12]


def gamedec(run):
    """游戏自带解码器的跨平台工具模式（pack/gamedec：ARMeilleure 在本机执行游戏 main 里的 Oodle / LZ5 解码函数，协议同 Mac 宿主工具模式）。
    按源码身份编一次，放 S2A_BIN（缺省 <输出>/bin）/gamedec_<身份>，同身份复用；启动器随发版预编的同身份一份在就直接用"""
    ident = gamedec_id()
    pre = prebuilt('gamedec/' + ('gamedec.exe' if WIN else 'gamedec'), ident)
    if pre: return pre
    b = Path(os.environ.get('S2A_BIN') or run.out / 'bin') / ('gamedec_' + ident)
    exe = b / ('gamedec.exe' if WIN else 'gamedec')
    if not exe.is_file():
        tmp = b.with_name(b.name + f'.tmp{os.getpid()}'); rmtree_loud(tmp)
        run.sh(['dotnet', 'build', '-c', 'Release', str(R / 'pack/gamedec/gamedec.csproj'), '-o', str(tmp), '-nologo', '-v', 'q'], 'gamedec_build.log', ok=(0,))
        try: tmp.rename(b)
        except OSError:   # 别的作业同时编好了同一身份：用它的
            if not exe.is_file(): raise
            rmtree_loud(tmp, strict=False)
    return exe


def host_decoder_gate(run, x):
    """要游戏自带解码器（Oodle / LZ5）的款（判法在 pack/orch/host_decoder.py，只读 RomFS / 追加内容的文件头与容器头）：解包后、轻阶段前判出，
    编好 gamedec 并设 DM_OODLE_HOST（它）/ DM_OODLE_MODULES（解包目录，游戏原样 main 在 exefs/main），后面各阶段的 OodleHost 都用它
    （11-05 维护者：Oodle / LZ5 包要在 Windows 上自己解，不长期靠 Mac；Windows 出包机对照勇者斗恶龙 XI S LZ5 400 块、一款 UE 游戏 Oodle 91 块与 Mac 宿主逐字节相同）。
    gamedec 拿不到才退 75（环境缺件，gamedec_must），Windows 出包机道落回 Mac 出包"""
    from pack.orch import host_decoder
    why = run.step('判游戏解码器', lambda: host_decoder.need([str(x / 'romfs'), *sorted(str(d) for d in (x / 'aoc').glob('*') if d.is_dir())]))
    if not why: return
    print(f'[游戏解码器] 要（{why[0]}{f" 等 {len(why)} 处" if len(why) > 1 else ""}）：用 gamedec 在本机执行游戏自带解码器', flush=True)
    exe = gamedec_must(run, '执行游戏自带的解码器（Oodle / LZ5）')
    os.environ['DM_OODLE_HOST'] = str(exe); os.environ['DM_OODLE_MODULES'] = str(x)


def gamedec_must(run, what):
    """拿 gamedec（预编件或现编，同一身份只编一次）；拿不到 → 退 75（环境缺件），原因写给玩家：缺的是哪件、怎么补齐。
    退 75 是「环境缺件」的统一口径：玩家机上就停在这里报原因；维护方的 Windows 出包机道（tools/tianyan_lane.py）见 75 才改交 Mac 出包"""
    try: return run.step('编游戏解码器', lambda: gamedec(run))
    except Fail as e:
        raise Fail(f'这款要在本机{what}，靠启动器自带的 gamedec 工具，但它不在或与引擎版本对不上、本机也编不出来（{e}）。'
                   f'补齐办法：把启动器更新到最新版（自带对应版本的 gamedec）；或装 .NET 10 SDK 后重新出包（本机现编）', 75) from None


def glslc_need(x, G=None):
    """运行时 GLSLC 款要不要出包期离线编（判据同 translator/glslc_offline.py 主流程：need() 认出定义 glslcCompile 的模块、且 main / RomFS 的 NRO 里认得出整段源码；
    认不出源码的它自己打「不需要（运行时现编）」退 0，这里同样放行）→ 原因串 | None"""
    if G is None:
        sys.path.insert(0, str(R / 'translator')); import glslc_offline as G
    img = G.nso_syms.load(str(x / 'exefs' / 'main')); nros = G.romfs_nros(str(x))
    mod, _ = G.need(str(x / 'exefs'), img, nros)
    if not mod: return None
    srcs = G.all_sources(img, nros)
    return f'{mod} 带 glslcCompile，main / RomFS 的 NRO 里认出 {len(srcs)} 支 GLSL 源码' if srcs else None


def glslc_gate(run, x):
    """运行时 GLSLC 款的出包期离线编（Windows / Linux）：gamedec 的 GLSLC 模式（pack/gamedec/Glslc.cs）用 ARMeilleure 执行游戏自带的 glslcCompile，
    协议同 Mac 宿主工具模式（runtime/src/glslc_tool.c），编出的与 Mac 逐字节相同（12-07 以撒 忏悔 59 支：Windows 出包机与 Mac 宿主 9 份输出逐字节同）。
    解包后、轻阶段前判出要编 → 拿 gamedec、设 DM_GLSLC_HOST，抽取阶段的 translator/glslc_offline.py 起它编；拿不到 → 退 75 报原因（gamedec_must），不降级成运行时现编。
    已设 DM_GLSLC_HOST（指定了宿主）就用它"""
    if os.environ.get('DM_GLSLC_HOST'): return
    why = run.step('判运行时 GLSLC', lambda: glslc_need(x))
    if not why: return
    print(f'[GLSLC] 要出包期离线编（{why}）：用 gamedec 在本机执行游戏自带的 glslcCompile', flush=True)
    os.environ['DM_GLSLC_HOST'] = str(gamedec_must(run, '用游戏自带的着色器编译器（GLSLC）离线编着色器'))


ANDROID_WORK, ANDROID_OWNER = '.android-roots-', '.owner'   # 本单临时根的名字前缀；里面记「进程号 起始时刻」


def sweep_android_work(out):
    """清掉强杀 / 断电留下的本单临时根（一份就是一整个游戏的镜像加产物根，占着盘下一单可能写不下）。
    只按记录判死：记着的进程不在了（同号的新进程起始时刻不同）才删；没有记录的不碰，启动器开局按一天没动过清（pack/jobs/library.py sweep_private_tmp）。
    还有残留子进程开着里面的文件时删不掉，说一句、下次再清，不挡这一单"""
    from pack.orch import roots
    for old in Path(out).glob(ANDROID_WORK + '*'):
        if roots.is_link(old) or not old.is_dir(): continue
        pid, _, start = roots.read(old / ANDROID_OWNER).partition(' ')
        if not pid.isdecimal() or not start or roots.process_start(int(pid)) == start: continue
        try: roots.remove_owned(old)
        except OSError as e: print(f'【黄】上次出包中断留下的临时目录没删干净（下次再清）{old}：{e}', file=sys.stderr)


@contextmanager
def android_workspace(run, x):
    # #3138：有些读取方按版本路径直接打开 romfs.std。只在本单临时根间交接播种副本，
    # 解包缓存不动；取消、失败、重试均不复用临时根。目录形态、其他卷与平台照旧。
    if WIN: sweep_android_work(run.out)
    if WIN and os.environ.get('S2A_EXFAT_HANDOFF') != '0' and (x / 'romfs.std').is_file() and not (x / 'romfs').is_dir():
        from pack.orch import roots
        if roots.exfat(run.out) and not os.environ.get('S2A_ROOT_CUR'):
            # 收尾删不掉（杀毒软件 / 索引程序开着刚写完的文件）不算这一单失败，也不盖住真正的错误：留下的下次按记录清
            with tempfile.TemporaryDirectory(dir=run.out, prefix=ANDROID_WORK, ignore_cleanup_errors=True) as tmp:
                roots.text(Path(tmp) / ANDROID_OWNER, f'{os.getpid()} {roots.process_start(os.getpid())}\n')
                run.scratch = Path(tmp).resolve()
                try:
                    yield
                finally:
                    run.scratch = None
            return
    yield


def stages(run, game, x, src_dir, own=False):
    roots = run.scratch or run.out / 'roots'
    # S2A_SEED_AOC=1：同 Mac 一键出包（pack/oneclick/oneclick.sh 私有产物根）——解包目录里的追加内容播进产物根。Switch 2 导出（ns2_dump）的 DLC 只在解包目录里、
    #   没有原件 NSP 给 aoc 阶段解，不播就整份丢（11-05 Windows 出包机金刚：导出 DLC 1 个 7270 文件 958 MB，产物根 / 资源包里都没有，直连库并集 15150 对 Mac 包 21036）
    # 轻阶段里的追加内容解包（pack/orch/stages.py _nxu）用本单选定的同一份 nx_unpack：原先它自己去 <S2A_RUN_ROOT>/s2arm/bin 找、找不到又只肯 --no-restore 现编，
    #   而本单解包步编在 run.out/bin（11-09 Windows 出包机 GRID 两单：nx_unpack 源码改了、身份变了，解包步现编成功、轻阶段退 75「离线还原资产未就绪」）。
    #   选一次（预编件 → 已编的 → 现编），显式交下去，两处不再各认各的目录
    env = dict(os.environ, PYTHONUTF8='1', S2A_GAME_SRC=str(src_dir), S2A_SEED_AOC='1', S2A_NX_UNPACK=str(nx_unpack(run)))
    if run.scratch: env.update(S2A_ANDROID_SCRATCH=str(roots), S2A_ROOTS_NO_BOOT='1')
    span = step_span(run, 1)
    run.step('播种', lambda: run.sh([PY, '-X', 'utf8', '-m', 'pack.orch.refresh', game, '--roots', str(roots), '--from-extract', str(x), *(['--move-romfs'] if own else []), '--stages', '', *span], 'seed.log', env=env))
    # RomFS 索引阶段按合同 --no-restore 编（不在阶段里悄悄下载）：新检出的代码树（Windows 出包机道按提交新建，11-05 海贼无双4 联调退 75）先在这里还原一次；
    #   包都在本机 NuGet 全局缓存里时不联网，缺包才会去源取
    proj = R / 'services/romfs_index'
    if not prebuilt(ROMFS_EXE) and not (proj / 'obj/project.assets.json').is_file():   # 用预编 RomFS 索引（stages.py 同口径）就不编、不用还原
        run.step('还原 RomFS 索引依赖', lambda: run.sh(['dotnet', 'restore', str(proj), '-nologo', '-v', 'q'], 'romfs_index_restore.log'))
    # 安卓：轻阶段取自唯一的阶段清单（pack/targets/android/target.json refresh 里不在 direct 链上、Windows 要跑的那些；Mac pack/refresh.sh 读同一份）
    names, label = ('all-light', '八个轻阶段') if os.environ.get('S2A_PACK_PLAT') != 'android' else (android_light(), '安卓轻阶段')
    from pack.orch.stages import LIGHT_ORDER
    span = step_span(run, len(LIGHT_ORDER) if names == 'all-light' else len([n for n in names.split(',') if n]))
    run.step(label, lambda: run.sh([PY, '-X', 'utf8', '-m', 'pack.orch.refresh', game, '--roots', str(roots), '--stages', names, *span], 'light.log', env=env))
    from pack.orch import current   # 现行指针文件（轻阶段刚提交过：已是指针，不会走到迁移）
    found = current.read(roots, game)
    if found is None:
        raise RuntimeError(f'{game} 轻阶段跑完后没有合规的现行（{roots}）')
    return Path(os.path.realpath(found))


def pso_sources(tid, know=None):
    """Windows 出包机道送来的跑局知识（S2A_PSO_KNOW，tools/tianyan_lane.py ensure_know）→ 本款的 S2A_PSO_SOURCES：与 Mac 我方机器 direct_lib.py PSRC 同顺序
    （wire/<程序号>/pso_user.tsv 在前、pso_seed/<程序号> 在后）。按系统分隔符（Windows「;」、别处「:」）连、路径原样（直连库与 run_knowledge.py 都是原生 Python，不再经 Git Bash 转写）"""
    know = know or os.environ.get('S2A_PSO_KNOW')
    if not know or not tid: return None
    return os.pathsep.join(f'{know}/{rel}' for rel in (f'wire/{tid.upper()}/pso_user.tsv', f'pso_seed/{tid.upper()}'))


def title_lock(path, wait=True):
    """按款的直连缓存锁（<根>/<程序号>.lock 上的文件字节锁）：进程退出 / 被杀系统即放，不留死锁。拿到 → 打开的文件；wait=False 且被别的进程拿着 → None"""
    f = open(path, 'a+b')
    while True:
        try:
            if WIN:
                import msvcrt; f.seek(0); msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl; fcntl.flock(f.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            return f
        except OSError:
            if not wait: f.close(); return None
            time.sleep(5)


def dcache_lru(run, root, tid):
    """常驻直连缓存按容量预算淘汰（tools/direct_cache_lru.py，同 Mac tools/gc.sh）：别的单正拿着锁出库的款整款不动（它读过、还没刷修改时间的条目被删就记成翻译失败）"""
    busy = [tid]
    for lk in root.glob('*.lock'):
        if lk.stem == tid: continue
        f = title_lock(lk, wait=False)
        if f: f.close()
        else: busy.append(lk.stem)
    budget = os.environ.get('S2A_DIRECT_CACHE_BUDGET_GB', '60')
    try: run.step('直连缓存淘汰', lambda: run.sh([PY, '-X', 'utf8', str(R / 'tools/direct_cache_lru.py'), str(root), '--budget-gb', budget, '--in-use', ','.join(busy)], 'dcache_lru.log'))
    except Fail as e: run.say(f'【黄】直连缓存淘汰没跑成（{e}），本单产物不受影响；缓存可能超预算')   # 淘汰是收尾附带的，不改本单结论


def _win_mem():
    """Windows GlobalMemoryStatusEx → (物理内存总量, 此刻可用：空闲 + 可回收的备用页) 字节；读不到 None"""
    import ctypes
    class MS(ctypes.Structure):
        _fields_ = [('dwLength', ctypes.c_ulong), ('dwMemoryLoad', ctypes.c_ulong)] + \
                   [(n, ctypes.c_ulonglong) for n in ('total', 'avail', 'pagefile', 'availpage', 'virt', 'availvirt', 'availext')]
    m = MS(); m.dwLength = ctypes.sizeof(MS)
    return (m.total, m.avail) if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)) and m.total else None


def mem_gb():
    """本机物理内存（GB，取整）；读不到返回 None。S2A_MEM_TOTAL_GB 可手动指定（同 tools/cores.sh）"""
    v = os.environ.get('S2A_MEM_TOTAL_GB')
    if v and v.isdigit() and int(v) > 0:
        return int(v)
    if sys.platform == 'win32':   # 按真实平台（WIN 在单测里会被打桩成 True）
        m = _win_mem()
        return int(m[0] >> 30) if m else None
    try: return int(os.sysconf('SC_PAGE_SIZE') * os.sysconf('SC_PHYS_PAGES') >> 30) or None
    except (ValueError, OSError, AttributeError): return None


def mem_avail_mb():
    """此刻可用的物理内存（MB，空闲 + 可回收的备用页）：Windows、Linux 读（Linux 取 /proc/meminfo 的 MemAvailable，同 tools/pool_workers.py；
    Mac 走 tools/cores.sh 与 mem_admit.sh）；读不到 / 别的平台 None。
    S2A_MEM_AVAIL_MB 可手动指定"""
    v = os.environ.get('S2A_MEM_AVAIL_MB')
    if v and v.isdigit() and int(v) > 0:
        return int(v)
    if sys.platform == 'linux':
        from pool_workers import available_mb
        return available_mb() or None
    if sys.platform != 'win32':
        return None
    m = _win_mem()
    return int(m[1] >> 20) if m else None


# Windows metal.exe 每个编译进程的内存（MB）：12-10 i9-13900HX / 32 GB 实测，编批库段每秒采样 1503 个已结束的 metal / metallib 进程
#   （bin\metal.exe 外壳 + metal\<版本>\bin\metal.exe 编译器同名都计入）：峰值工作集 max 93、p99 84；活过 1 秒以上的 71 个 p90 84。
#   向上取整留余量。原先沿用 Mac 的 1065 / 420，Windows 上把路数压到 1–3 路（32 线程机器空闲 2.5 GB 时只开 1 路）
WIN_METAL_PEAK_MB, WIN_METAL_P90_MB = 128, 96
# Linux（Darling 里跑 Apple 的 metal）：12-10 实测编批库段 1503 个进程 /proc VmHWM max 196、p99 136、p90 120（活过 1.5 秒的 p90 130），向上取整
LINUX_METAL_PEAK_MB, LINUX_METAL_P90_MB = 256, 160
# Mac：同 tools/cores.sh 缺省（12-10 重量 RSS 最大 189、p90 102，向上取整；原 1065 / 420 是编批库每批源码封顶 0.5 MB 之前量的）
MAC_METAL_PEAK_MB, MAC_METAL_P90_MB = 256, 128


def metal_mb():
    """(单个 metal 编译进程峰值 MB, 每路 p90 MB)：Windows、Linux、Mac 各用上面实测值"""
    if WIN: return WIN_METAL_PEAK_MB, WIN_METAL_P90_MB
    if LINUX: return LINUX_METAL_PEAK_MB, LINUX_METAL_P90_MB
    return MAC_METAL_PEAK_MB, MAC_METAL_P90_MB


def parallel(jobs, gb, avail_mb=None):
    """(抽取 / 改写这类吃内存的重活路数 S2A_CPU_BAKE, 直连库编译路数 J)：同 Mac tools/cores.sh 的口径，按内存封顶。
    #711（11-11）：原先两者都直接取 --jobs（缺省逻辑核数），16 GB / 16 核以上的 Windows 机抽取开满核数路、MemoryError。
    Windows 有提交上限（物理内存 + 页面文件），超了直接 MemoryError，不像 Mac 能靠交换区硬扛。
    预算 = 物理内存 × 3/4，和「此刻可用内存 − 1 GB」取小（执行锁读写化后玩着一款时也能出包：那局占着的内存不算进来就会开过头；
    机器空闲时可用内存比总量的 3/4 多，预算和原来一样）：
    - 重活：min(jobs, 预算 GB ÷ 1.5 GB)
    - 直连库：min(jobs, 1 + (预算 MB − dsh 主进程 1740 MB − 1 个 metal 峰值) ÷ metal p90)，metal 两个数按平台取（metal_mb）
    都至少 1；环境给了 S2A_CPU_BAKE / S2A_DIRECT_J 就用给的；内存读不到按 jobs（不拦，照旧跑）"""
    bake = direct_j = jobs
    if gb:
        budget_gb, budget_mb = gb * 3 // 4, gb * 1024 * 3 // 4
        if avail_mb is not None:
            budget_gb, budget_mb = min(budget_gb, max(0, avail_mb - 1024) // 1024), min(budget_mb, max(0, avail_mb - 1024))
        bake = min(jobs, budget_gb * 2 // 3)
        peak, p90 = metal_mb()
        direct_j = min(jobs, 1 + (budget_mb - 1740 - peak) // p90)
    env = lambda k, d: int(os.environ[k]) if os.environ.get(k, '').isdigit() and int(os.environ[k]) > 0 else d
    return max(1, env('S2A_CPU_BAKE', bake)), max(1, env('S2A_DIRECT_J', direct_j))


def linux_metal_env(env):
    """Linux 没有 xcrun：把 tools/darling-metal/xcrun 放到 PATH 最前，要调 Metal 工具的子进程（抽取 + 直连库、随包管线）都用这份环境"""
    env['S2A_METAL_BACKEND'] = 'darling'
    env['PATH'] = (os.environ.get('S2A_METAL_SHIM') or str(R / 'tools/darling-metal')) + os.pathsep + env['PATH']


def direct(run, cur, target, jobs, tid=None, name='direct'):
    """直连库。缓存：S2A_DIRECT_CACHE（整条路径）> S2A_DIRECT_CACHE_ROOT/<程序号>（常驻，按款共用，11-06 出包速度线：Windows 出包机原先每单私有、成功即删，同款再出从零翻译 + 编 Metal）
    > <工作目录>/dcache（本单私有）。常驻时同款两单按文件锁串行（日志 logs/、跑局知识快照同目录），出完把本次 logs/ 拷回 <工作目录>/dcache/logs
    （tools/tianyan_lane.py 拉 direct_fail.log / 判红日志的路径不变），再按预算淘汰"""
    out = run.out / name   # 多程序合集序号 n：direct_p<n>（sub_programs）
    metal_gate(target)   # 开头已核过（main / 作业层 --metal-check）；直调本函数的也不许没 Metal 往下走
    # 直连翻译库：启动器随发版预编的在就用（同 Mac pack/stage_direct.sh 内置 dsx/libdsx.dylib）；源码树现编（Windows dsx_win.py，Linux graphics/dsx/Makefile 的 linux/libdsx.so）
    dsx = (prebuilt(dsx_rel()) or R / ('build/dsx/win/dsx.dll' if WIN else 'build/dsx/linux/libdsx.so')) if WIN or LINUX else None
    if WIN and not prebuilt(dsx_rel()): run.step('编 dsx', lambda: run.sh([PY, '-X', 'utf8', str(R / 'graphics/dsx/dsx_win.py'), str(dsx)], 'dsx_build.log'))
    if LINUX and not prebuilt(dsx_rel()): run.step('编 dsx', lambda: run.sh(['make', '-s', '-C', str(R / 'graphics/dsx'), f'ROOT={R}', str(dsx)], 'dsx_build.log'))
    dp = cur / 'direct_profile.json'   # 配置推导阶段写的档（零配置生成的在产物根 direct-profile/<键>/，手写档在仓库 graphics/nvn/games）
    prof = json.loads(dp.read_text(encoding='utf-8')) if dp.is_file() else {}
    games = cur / prof['DM_GAMES_DIR'] if prof.get('DM_GAMES_DIR') else R / 'graphics/nvn/games'
    gb, avail = mem_gb(), mem_avail_mb(); bake, dj = parallel(jobs, gb, avail)
    run.say(f'并行度：核数 {jobs}、物理内存 {gb if gb else "读不到"} GB、此刻可用 {f"{avail / 1024:.1f} GB" if avail else "读不到"} → 抽取 / 改写 {bake} 路、直连库编译 {dj} 路')
    env = dict(os.environ, PYTHONUTF8='1', S2A_DIRECT_TARGETS=target, S2A_DIRECT_PUBLISH=target, J=str(dj), S2A_CPU_BAKE=str(bake),
               DM_GAMES_DIR=mixed(games), DM_GAMES_FIRST='1',
               S2A_PY=sys.executable, S2A_PYTHON=sys.executable)
    # Python / C# 编译器包装都读这个目录，metal 与 metallib 必须来自同一安装。
    if WIN and target != 'android': env['S2A_METAL_BIN'] = mixed(metal_bin())
    if LINUX and not WIN and target != 'android':
        linux_metal_env(env)
    if dsx: env['DSX_LIB'] = mixed(dsx)
    gv = ((prebuilt('glslang/glslangValidator') or shutil.which('glslangValidator')) if LINUX and not WIN
          else prebuilt('glslang/glslangValidator.exe'))   # OpenGL 款离线翻译（gl_shaders.py 认 GLSLANG）：预编的在、调用方没另给就用它
    if gv and 'GLSLANG' not in env: env['GLSLANG'] = mixed(gv)
    src = None if os.environ.get('S2A_PSO_SOURCES') else pso_sources(tid)
    if src: env['S2A_PSO_SOURCES'] = src
    cmd = [PY, '-X', 'utf8', mixed(R / 'graphics/tools/direct/direct_lib.py'), mixed(cur), mixed(out)]   # 原生 Python 直接起，不经 Git Bash（MSYS2 fork 模拟在部分机器起不来子进程）
    rmtree_loud(out)
    label = '抽取 + 直连库' if name == 'direct' else f'抽取 + 直连库（{name}）'; dname = 'dcache' if name == 'direct' else f'dcache_{name}'   # 多程序合集各序号的私有缓存 / 日志分开
    croot = os.environ.get('S2A_DIRECT_CACHE_ROOT') if not os.environ.get('S2A_DIRECT_CACHE') and tid else None
    if not croot:
        env['S2A_DIRECT_CACHE'] = mixed(os.environ.get('S2A_DIRECT_CACHE') or run.out / dname)
        run.step(label, lambda: run.sh(cmd, 'direct_lib.log', env=env))
        return built_lib(run, out)
    root = Path(croot); root.mkdir(parents=True, exist_ok=True); c = root / tid.upper(); env['S2A_DIRECT_CACHE'] = mixed(c)
    lk = run.step('等同款直连缓存锁', lambda: title_lock(root / f'{tid.upper()}.lock'))
    try:
        run.say(f'直连缓存（常驻）：{c}')
        try: run.step(label, lambda: run.sh(cmd, 'direct_lib.log', env=env))
        finally:
            mine = run.out / dname / 'logs'; rmtree_loud(mine); mine.mkdir(parents=True)
            for f in (c / 'logs').glob('*.log'): shutil.copy2(f, mine / f.name)
    finally: lk.close()
    # 淘汰放在放锁之后（11-16 极速出包定因：原先拿着同款锁淘汰，同款下一单白等 98 秒）：本款照旧列在「在用」里、整款不动，接手的同款单用的也是这一款
    dcache_lru(run, root, tid.upper())
    return built_lib(run, out)


SHADERS_PARTIAL = '有一部分着色器没能提前编好：'   # 作业层按这一行上完成页（pack/jobs/milestones.py ShaderNotes）
SHADERS_NONE = '这款游戏的着色器库没能编出来：'   # 安卓直连链一段失败、包照出不带库：作业层按这一行上完成页说真话（ShaderNotes → direct_none，12-23 D-784W）


def extract_lost(log):
    """直连库日志里「S2Arm 抽取没跑成（原因；…/s2x.log）」→ 原因（去掉文件路径）；没有 → ''。
    12-13：Windows 上这一路作废、一款 115 支只剩 3 支，出包照样一路绿，玩家和我们都看不出来"""
    try: text = Path(log).read_text(encoding='utf-8', errors='replace')
    except OSError: return ''
    m = re.search(r'S2Arm 抽取没跑成（(.*)；[^；\n]*s2x\.log），只用直连抽取的结果', text)
    return re.split(r""":\s*['"]""", m[1], maxsplit=1)[0].strip()[:160] if m else ''


def built_lib(run, out):
    """直连库工具跑完 → 输出目录；没出（这款没有可抽的着色器，工具正常退出却不建目录）→ None，调用方按「不带直连库」照常出包。
    12-05 D-SGRF：原先不管建没建都返回路径，组工作根拿它建联接报「联接目标不存在」，非 NVN 图形的款安卓包每次都出不了"""
    why = extract_lost(run.out / 'direct_lib.log')
    if why: run.say(f'【黄】{SHADERS_PARTIAL}{why}')
    if Path(out).is_dir():
        return out
    run.say('这款没有可出的直连库（没有可抽的着色器），不带直连库照常出包')
    run.ev('direct_skipped', reason='no_library')
    return None


def _linux_metal_ready():
    """Linux 离线着色器：Darling + Apple Metal 工具链是否就绪（s2arm_env.sh / LinuxHost 会设这些变量）。
    工具链在、但件不是钉死版本（旧版 / 手拼混装）→ 抛 Fail 写明哪件什么版本，不当「没装」静默出无着色器包；
    核过的目录写回 S2A_METAL_TOOLCHAIN，出包子进程与 xcrun 垫片只用这一份"""
    if os.environ.get('S2A_METAL_BACKEND') != 'darling':
        return False
    root = metal_toolchain.default_root()
    shim = Path(os.environ.get('S2A_METAL_SHIM') or R / 'tools/darling-metal')
    install = Path(os.environ.get('S2A_DARLING_INSTALL') or Path.home() / '.local/share/S2Arm/darling')
    launcher = install / 'bin/darling-run'
    if not ((root / 'bin/metal').is_file() and (shim / 'xcrun').is_file()
            and launcher.is_file() and (install / 'libexec/darling').is_dir()):
        return False
    bad = metal_toolchain.mismatches(root, translator=(root / 'bin/air-nt').is_file())
    if bad:
        raise Fail(f'Metal 工具链 {root} 不是钉死的 MetalToolchain {metal_toolchain.VERSION}（{metal_toolchain.FRONTEND}）：'
                   f'{"、".join(bad)}；在设置里重装离线着色器后再出包')
    os.environ['S2A_METAL_TOOLCHAIN'] = str(root)
    return True


def metal_missing(target):
    """出 iPhone / iPad 包要的 Metal 工具没就绪 → 给玩家的一句（缺什么、去哪装、装好接着出）；就绪或不出苹果包 → None。
    12-15 维护者拍板（#3235 D-BE46）：「没装 Metal 开发工具就提示用户安装」——只留这一种方案：开工前就停、不解包不白等；
      原先的「这次不带着色器库、继续往下走」（Windows 直连阶段跳过 / Linux 确认页「仍然出包」 / 4785ce29e 的运行时现编空库）全部删掉，
      那条路 12-10 起会在最后核资源包时整单失败（Windows 没装 Metal 的电脑出 iPhone 包必失败）"""
    if target == 'android':
        return None
    if WIN:
        if metal_exe().is_file(): return None
        return (f'需要先安装 Metal 开发工具：出 iPhone / iPad 包要用它编着色器（没找到 {metal_exe().parent}）。'
                '在 S2Arm「准备这台电脑」装好 Metal 开发工具，回来接着出包。')
    if LINUX:
        if _linux_metal_ready(): return None
        return ('需要先安装离线着色器（Darling + Apple Metal Toolchain）：出 iPhone / iPad 包要用它编着色器。'
                '在 S2Arm「设置 → 离线着色器」点「下载并安装离线着色器」，装好回来接着出包。')
    return None


def metal_gate(target):
    """开工前（解包之前）核 Metal 工具：缺了就停，原因写给玩家（作业层 pack/jobs/ipa.py 在自己解包之前用 --metal-check 先问同一个判据）"""
    why = metal_missing(target)
    if why: raise Fail(why)


def mac_targets():
    """目标表（pack/pso_targets.tsv）里 macOS 最新一个大版本的全部「出」架构 → (大版本, [架构])；表读不到 → (None, [])"""
    try:
        rows = [line.split('\t') for line in (R / 'pack/pso_targets.tsv').read_text(encoding='utf-8').splitlines()
                if line.strip() and not line.startswith('#')]
    except OSError:
        return None, []
    ok = [(int(r[1]), r[2]) for r in rows if r[0] == 'macos' and len(r) >= 5 and r[4] == '出' and r[1].isdigit()]
    if not ok:
        return None, []
    major = max(v for v, _ in ok)
    return major, sorted({a for v, a in ok if v == major})   # 架构去重：同版本可能有多行（表里重复登记）


def cpso(run, dlib, jobs, tid, plat='ios'):
    """随包计算管线 + 拉取基础管线（同 Mac pack/stage_direct_cpso.sh 那一段，graphics/tools/direct/cs_pipelines.py / base_pipelines.py）→ <直连库输出>/pipelines.<ios|macos><大版本>/，
    组工作根时随 shaders/direct 联进包（product）。目标对同 Mac：pack/jobs/archs.py pairs <平台> pso（作业层按选的 / 配对过的设备或常见机型表给 S2A_PSO_PAIRS）。
    Mac 包（plat='macos'，Linux / Windows 出给 Mac）：出包机看不到那台 Mac，作业层没给目标就出表里全部 macOS「架构 × 大版本」（S2A_PSO_ARCHS_ALL=1，
    宁多不缺），Mac 宿主按本机大版本取 pipelines.macos<大版本>（graphics/nvn/gfx/nvn/pso_archive.h par_bundle_dir）。
    原先 Windows 一键出包没有这一段，Windows 出的包一份随包管线都没有、首遇全靠设备现编（12-02 根因②）；Linux 出包 12-08 前同样没有。出不了照常出包：打黄、记事件，作业层完成页明说没带上"""
    fl = run.out / 'cpso.fail.log'; fl.unlink(missing_ok=True)   # 没编成的每支 / 每对完整输出（两个工具的 --fail-log，只落失败的）：组工作根时拷成 .stage_direct_cpso.fail.log，作业层收尾带进完成页和诊断包
    cnt = run.out / 'cpso.count'; cnt.unlink(missing_ok=True)   # 各大版本基础管线「出 \t 共」（base_pipelines.py --count）：组工作根时拷成 .stage_direct_cpso.count，完成页读
    if not dlib or not Path(dlib).is_dir():
        return
    penv = dict(os.environ, PYTHONUTF8='1')
    if plat == 'macos' and not any(os.environ.get(k, '').strip() for k in ('S2A_PSO_PAIRS', 'S2A_PSO_ARCHS', 'S2A_PSO_ARCHS_ALL', 'S2A_MAC_OS')):
        # 出包机不是 Mac：没有本机 GPU 可探测（archs.py 的缺省推导在本机 / 跑局机清单两条路上都要 macOS 事实），
        #   按目标表取 macOS 最新一个大版本的全部「出」架构。别的 macOS 大版本不出：每多一个大版本 / 架构，随包管线耗时线性上涨
        #   （真机实测单对单架构约 10 秒 × 这款的表：2797 对）。要覆盖别的版本 / 架构给 S2A_MAC_OS / S2A_PSO_ARCHS。
        mac_os, mac_archs = mac_targets()
        if mac_archs:
            penv.update(S2A_MAC_OS=str(mac_os), S2A_PSO_ARCHS=' '.join(mac_archs))
    p = subprocess.run([PY, '-X', 'utf8', str(R / 'pack/jobs/archs.py'), 'pairs', plat, 'pso'], capture_output=True, text=True, encoding='utf-8', errors='replace', env=penv)
    if p.returncode:
        why = (p.stderr.strip().splitlines() or ['推不出目标对'])[-1][:200]
        run.say(f'【黄】随包管线这次没出：{why}'); run.ev('cpso_skipped', reason='no_pairs'); return
    rows = [l.split('\t') for l in p.stdout.splitlines() if l.count('\t') >= 2]
    # 缓存同直连库那一步：作业层给的 S2A_DIRECT_CACHE（这款的常驻缓存）> S2A_DIRECT_CACHE_ROOT/<程序号> > 工作目录。12-13：原先不认第一个，缓存落在工作目录、
    #   出完就清，玩家每次重出都从头编（一款 5474 对的大作半小时以上）
    croot, own = os.environ.get('S2A_DIRECT_CACHE_ROOT'), os.environ.get('S2A_DIRECT_CACHE')
    cache = (Path(own) if own else Path(croot) / tid.upper() if croot and tid else run.out / 'dcache') / 'store' / 'cpso'
    env = dict(os.environ, PYTHONUTF8='1', S2A_METAL_BIN=mixed(metal_bin()))
    if LINUX and not WIN: linux_metal_env(env)
    for d in Path(dlib).glob('pipelines*'): rmtree_loud(d)
    # 按系统大版本分目录（同 Mac pack/stage_direct_cpso.sh：iOS 27 设备不认 26 目标的归档）；Metal 工具出不了的大版本（12-02 Windows 出包机上的
    #   32023.850 不认 iOS 27、不认 g19p）这一份就没有，记事件，作业层完成页按缺的大版本明说（pack/jobs/ipa.py base_pipelines_note）
    name = 'iOS' if plat == 'ios' else 'macOS'
    got, miss, broke, none = [], [], [], []   # 出了 / 工具出不了这个大版本 / 别的原因没编成 / 没有可提前编的
    for osv in sorted({int(r[1]) for r in rows}, reverse=True):
        archs = sorted({r[0] for r in rows if int(r[1]) == osv}); out = Path(dlib) / f'pipelines.{plat}{osv}'
        arg = ['--plat', plat, '--os', str(osv)] + [x for a in archs for x in ('--arch', a)] + ['--cache', mixed(cache), '--fail-log', mixed(fl), '-j', str(jobs)]
        rcs, why = [], ''
        try:
            for tool in ('cs_pipelines', 'base_pipelines'):
                log = f'{tool}_{plat}{osv}.log'
                rc = run.step(f'随包管线 {name} {osv}（{tool}）', lambda: run.sh([PY, '-X', 'utf8', mixed(R / f'graphics/tools/direct/{tool}.py'), mixed(dlib), mixed(out)] + arg
                                                                   + (['--count', mixed(cnt)] if tool == 'base_pipelines' else []),
                                                                   log, env=env, ok=(0, 3)))
                rcs.append(rc)
                if rc: why += (run.out / log).read_text(encoding='utf-8', errors='replace')
        except Fail as e:
            rcs.append(1)
            run.say(f'【黄】随包管线 {name} {osv} 这次没出：{e}')
        n = sum(1 for f in out.glob('p*.mtl4archive*')) if out.is_dir() else 0
        if n: got.append(f'{name} {osv} × {" ".join(archs)}：{n} 对' + ''.join(f'（基础管线 {r[1]} / {r[2]} 对）' for r in rows_of(cnt) if r[0] == out.name))
        else:
            rmtree_loud(out, strict=False)
            if any(rcs) and cnt.is_file():   # 计算管线没编成、基础管线 0 对：抹掉「0 / 0」那行，完成页按没编成报，不当成没有可编的
                cnt.write_text(''.join('\t'.join(r) + '\n' for r in rows_of(cnt) if r[0] != out.name or r[2] != '0'), encoding='utf-8')
            (none if not any(rcs) else miss if 'Metal 工具出不了' in why else broke).append(osv)
            if osv in miss:   # 计数行末尾记「tool」：完成页只有这一种说「Metal 开发工具版本不支持」，别的原因说没编成（ipa.base_pipelines_note）
                cnt.write_text(''.join('\t'.join(r) + '\n' for r in rows_of(cnt) if r[0] != out.name) + f'{out.name}\t0\t0\ttool\n', encoding='utf-8')
    if miss: run.ev('cpso_skipped', reason='tool', os=miss); run.say(f'【黄】随包管线 {name} {"、".join(map(str, miss))} 没出（这台的 Metal 开发工具出不了），这些系统版本的设备首次遇到的画面现编')
    if broke: run.ev('cpso_skipped', reason='failed', os=broke); run.say(f'【黄】随包管线 {name} {"、".join(map(str, broke))} 没编成（原因见 cs_pipelines / base_pipelines 日志），这些系统版本的设备首次遇到的画面现编')
    if none: run.say(f'随包管线 {name} {"、".join(map(str, none))}：这款没有可提前编的（计算着色器 0 支、认得出的顶点 + 片元对 0 对），首次遇到的画面现编')
    if got: run.say('🟢 随包管线：' + '；'.join(got))


def rows_of(p):
    """base_pipelines.py --count 写的「目录名 \t 出 \t 共」逐行 → [[目录名, 出, 共]]；没有 → []"""
    try: return [l.split('\t') for l in Path(p).read_text(encoding='utf-8').splitlines() if l.count('\t') >= 2]
    except OSError: return []


ASIDE = None   # 删不掉的目录挪到哪（本作业工作根下，Run 设）；没设就挪到同级的点名目录


def move_aside(p):
    """删不掉的目录整个改名挪开，返回新位置；挪不动返回 None。改名只要上级目录给删子项的权限，不用读得了里面（12-15 D-WW9W：
    以管理员身份出过包，Python 3.12.4+ 的 mkdtemp 建的目录只给 SYSTEM / 管理员组 / 属主，属主是管理员组；之后普通身份列不出它、删不掉，
    这一单每次出包都停在「删不掉」。Windows 实测：普通身份 rmtree 报 WinError 5，同一身份改名上级目录成功）"""
    stamp = time.strftime('%Y%m%d-%H%M%S') + f'-{os.getpid()}'
    for dst in ([ASIDE / f'{p.name}-{stamp}'] if ASIDE else []) + [p.with_name(f'.s2a-stale-{p.name}-{stamp}')]:
        try:
            dst.parent.mkdir(parents=True, exist_ok=True); os.replace(p, dst); return dst
        except OSError:
            continue
    return None


def rmtree_loud(p, strict=True):
    """删整棵目录：不在就算删完；只读文件（只读位，os.unlink 不认、报 WinError 5）先去掉只读再删；还删不掉的报出来——
    strict 抛错（之后要在原处重建的输出目录，残留会混进新产物），否则说一句黄（只是收尾清理）。原先 rmtree(ignore_errors=True) 静默留残留"""
    def retry(func, path, exc):
        error = exc if isinstance(exc, BaseException) else exc[1]
        if isinstance(error, FileNotFoundError):
            return
        if isinstance(error, PermissionError) and os.path.lexists(path) and not os.path.islink(path):
            for q in (os.path.dirname(path), path):   # Windows 是文件的只读位；别处是父目录没有写权限
                if not os.path.islink(q):
                    os.chmod(q, stat.S_IMODE(os.stat(q).st_mode) | stat.S_IWRITE | stat.S_IREAD | (stat.S_IEXEC if os.path.isdir(q) else 0))
            return func(path)
        raise error
    if not os.path.lexists(p):
        return
    try:
        if sys.version_info >= (3, 12):
            shutil.rmtree(p, onexc=retry)
        else:
            shutil.rmtree(p, onerror=retry)
    except OSError as e:
        if strict:
            # 之后要在原处重建：挪开也满足「残留不混进新产物」，这次照常出包；挪不动才停
            dst = move_aside(Path(p))
            if dst:
                print(f'【黄】{p} 删不掉（{e.strerror or e}；{getattr(e, "filename", "") or ""}），已整个挪到 {dst}，这次照常出包。'
                      f'以管理员身份出过包会留下只有管理员能删的文件：以管理员身份运行一次启动器再出包会清掉它，也可以在资源管理器里删这个目录', file=sys.stderr)
                return
            raise OSError(e.errno, f'删不掉 {p}（{e.strerror or e}；{getattr(e, "filename", "") or ""}）') from e
        print(f'【黄】没删干净 {p}：{e}', file=sys.stderr)


def junction(dst, src):
    """工作根里联到现行各项 / 直连库。游戏库所在盘建不了联接（exFAT / FAT32，v0.3.1 玩家确认过照用，pack/orch/roots.py links_supported）时整份拷过来：
    多占一份空间（空间预算已按这类盘多算），产物一样"""
    target = shortroot.to_long(src, shortroot.table_now())
    if WIN and shortroot.is_network_path(target):
        shutil.copytree(src, dst)
        return
    try:
        if WIN:   # 目标写真实长路径：短根是工作期的入口，产物里的联接要在它之外也有效；CreateJunction 不受 cmd 的长度限制
            import _winapi
            _winapi.CreateJunction(shortroot.to_long(src, shortroot.table_now()), str(dst))
        else: os.symlink(src, dst)
    except OSError:
        if os.path.lexists(dst):
            raise
        shutil.copytree(src, dst)


def product(run, cur, dlib, w=None):
    """工作根 = 现行版本各项联接（不拷、不改不可变版本）+ shaders/direct → 直连库输出；dlib=None 不联直连库（出包重叠的早期包）。w 缺省 <输出>/pkg/product（多程序合集的序号 n 组在 product/programs/<n>）"""
    w = w or (run.scratch or run.out / 'pkg') / 'product'
    if w.exists(): subprocess.run(['cmd', '/c', 'rmdir', '/s', '/q', str(w)], check=True) if WIN else shutil.rmtree(w)
    w.mkdir(parents=True)
    for e in os.listdir(cur):
        s = cur / e
        if e in ('pkg', 'shaders'): continue
        if s.is_dir(): junction(w / e, os.path.realpath(s))
        elif e == 'romfs.std':
            # RomFS 镜像（几到几十 GB、不可变）：克隆 / 硬链接，不实拷（12-10 Linux 一款写满盘）。用到才导入 pack.orch.roots：它要 graphics/ 下的 romfs_list，
            #   本模块还被 pack/jobs/winenv.py 拿来取 Metal 工具路径（metal_exe 等），Windows 原生单测的源只同步 pack / tools 等几个目录（12-11 合入后步红）
            from pack.orch import roots as orch_roots
            if run.scratch:
                store = orch_roots.Roots(run.scratch, scratch=run.scratch)
                if store.handoff(cur, w): continue
            orch_roots.copy_file(os.path.realpath(s), w / e, link_ok=True)   # RomFS 镜像（几到几十 GB、不可变）：克隆 / 硬链接，不实拷（12-10 Linux 一款写满盘）
        else: shutil.copy2(s, w / e)
    if run.scratch and not (w / 'romfs.std').is_file():   # 前面某个阶段中止时镜像没能放回现行版本（roots.Transaction.abort）：报出来，不出缺 RomFS 的包
        raise Fail('本单临时根里没有 RomFS 镜像（前面的阶段中止时没放回来），重新出包即可')
    (w / 'shaders').mkdir()
    if dlib: junction(w / 'shaders' / 'direct', dlib)
    return w


def sub_programs(run, a, x, w, src_dir):
    """多程序合集（11-06 索尼克×夏特 世代重启：主菜单 ExecuteProgram(1) 切到同包第 2 支程序）：序号 1..n-1 各当一款走完整出包
    （解包 → 轻阶段 → 抽取 + 直连库，款名 t<该支程序号>），组到 <工作根>/programs/<序号>/——与运行侧约定同结构（runtime/include/s2a_programs.h、
    services Application.ProgramDir：模块目录与游戏数据目录都在这里，Mac 产物根两者同根）。单程序款不进来"""
    n = programs_of(x)
    if n <= 1: return
    # --from-extract 的共用解包目录只有序号 0；其余序号从原件解（作业层把游戏库里的原件跟在后面一起给，#613）
    if a.from_extract and not a.source: raise Fail(f'多程序合集（{n} 支）：--from-extract 只给了序号 0 的解包目录，其余序号要从原件解，原件没一起给')
    for i in range(1, n):
        xi, tid_i, _ = unpack(run, a.source, a.title_id, i)
        if WIN or LINUX: host_decoder_gate(run, xi); glslc_gate(run, xi)
        cur_i = stages(run, 't' + tid_i.lower(), xi, src_dir)
        dlib_i = direct(run, cur_i, a.target, a.jobs, tid_i, name=f'direct_p{i}')
        (w / 'programs').mkdir(exist_ok=True)
        run.step(f'组工作根（序号 {i}）', lambda: product(run, cur_i, dlib_i, w / 'programs' / str(i)))
        run.say(f'🟢 多程序合集序号 {i}（{tid_i}）→ {w / "programs" / str(i)}')


def save_identity_args():
    """存档游戏身份（作业层 pack/jobs/ipa.py 按游戏库目录写好、经 S2A_SAVE_IDENTITY 交来）：带进包，iPhone 的存档管理 / iCloud 同步靠它认游戏（#298 同批根修）"""
    si = os.environ.get('S2A_SAVE_IDENTITY')
    return ['--save-identity', si] if si else []


# 包键首词 = 包号（Info.plist S2ABuildID，ipa_tail.py build_id）前缀：Windows 出的包一律写 win（11-25：原先写的是维护方一台出包机的名字，
#   玩家在 Windows 上出的包号也带着它，分诊把玩家报修当成内部测试）。包号只用于显示与诊断（关于本包、设置页、浮层、诊断包），
#   不参与推送续传、资源包比对和已装包更新判断，换前缀不会让已装的包被当成新包；包名（--bundle-id 缺省 io.github.s2arm.<款>）不动——它变了 iOS 就当成另一个 App
def ipa(run, w, game, shell, bundle_id, suffix=''):
    title = subprocess.run([PY, '-X', 'utf8', str(R / 'pack/display_name.py'), str(w), '--title'], capture_output=True, text=True, encoding='utf-8').stdout.strip()
    env = dict(os.environ, PYTHONUTF8='1')
    run.step('ipa 收尾', lambda: run.sh([PY, '-X', 'utf8', str(R / 'pack/ipa_tail.py'), '--work', str(w), '--game', game, '--shell', str(shell),
                                        '--bundle-id', bundle_id or f'io.github.s2arm.{game}', '--suffix', suffix, '--key', f'{"win" if WIN else ("linux" if LINUX else "mac")} {game}',
                                        '--title', title, '--sign', 'none', *save_identity_args()], 'ipa_tail.log', env=env))
    return w / 'pkg' / f'{game}.ipa', title


def Early(run, a, cur, game):
    """出包与装机重叠（--install；骨架与 Mac 启动器共用 pack/jobs/early.py 的 Overlap，11-06 两端合一。玩家等的是「出包开始 → 能玩」）：
    轻阶段完成、直连库开编时起线程：<输出>/early/product 组不联直连库的工作根 → ipa_tail 出早期包（App + 不含着色器库的资源包）
    → install_win 签名装机 + 推（tools/push_pack.py：推完整的批记 .pushed、留在机上待解）。正式包出完再装一次，推包只补差量（着色器库 + 变了的文件）。
    早装出错不判整单失败（正式安装照常整包兜底）；只写自己的日志 <输出>/early/early.log，不碰主线程的计时与事件流。→ Overlap（.start() / .finish() → (结果, 错误)）"""
    from pack.orch import install_win   # 顺带把 pack/jobs 放上模块搜索路径
    import early
    d = run.out / 'early'; log = d / 'early.log'

    def build():
        rmtree_loud(d); d.mkdir(parents=True)
        w = product(run, cur, None, d / 'product')
        title = subprocess.run([PY, '-X', 'utf8', str(R / 'pack/display_name.py'), str(w), '--title'], capture_output=True, text=True, encoding='utf-8').stdout.strip()
        suffix = a.suffix if a.suffix is not None else 'Win'
        with open(log, 'w', encoding='utf-8', newline='\n') as f:
            p = subprocess.run([PY, '-X', 'utf8', str(R / 'pack/ipa_tail.py'), '--work', str(w), '--game', game, '--shell', str(a.shell),
                                '--bundle-id', a.bundle_id or f'io.github.s2arm.{game}', '--suffix', suffix, '--key', f'win {game} early',
                                '--title', title, '--sign', 'none', *save_identity_args()], stdout=f, stderr=subprocess.STDOUT, env=dict(os.environ, PYTHONUTF8='1'), cwd=R)
        if p.returncode or not (w / 'pkg' / f'{game}.ipa').is_file(): raise RuntimeError(f'早期包没出成（ipa_tail 退 {p.returncode}，见 {log}）')
        return w

    def install(w):
        pk = w / 'pkg' / 'pack'
        ns = argparse.Namespace(ipa=str(w / 'pkg' / f'{game}.ipa'), pack=str(pk), udid=a.install, name=a.name, plumesign=a.plumesign, devpush=a.devpush,
                                full=False, log=str(d / 'plumesign.log'))
        with open(d / 'early_install.log', 'a', encoding='utf-8', newline='\n') as f:   # 签名装机 + 推包的进度行（每批速率）落盘，事后能拆早装时间线
            def say(m): f.write(f'[{time.strftime("%H:%M:%S")}] {m}\n'); f.flush()
            return dict(bundle_id=install_win.run(ns, say=say), files=sum(1 for x in pk.rglob('*') if x.is_file()))

    return early.Overlap(build, install)


def android_package():
    """pack/targets/android/package.py（按文件路径加载）：安卓刷新阶段清单 refresh_plan 与链开关 direct_enabled 只在那里定义"""
    spec = importlib.util.spec_from_file_location('s2a_android_package', R / 'pack/targets/android/package.py')
    pkg = importlib.util.module_from_spec(spec); spec.loader.exec_module(pkg)
    return pkg


def android_light():
    """安卓轻阶段：清单里 Windows 要跑、不在链上的阶段，按 pack.orch.refresh 要的先后（LIGHT_ORDER）连成 --stages 参数"""
    from pack.orch.stages import LIGHT_ORDER
    return ','.join(sorted((r['id'] for r in android_package().refresh_plan('windows') if not r['chain']), key=LIGHT_ORDER.index))


# 作业层「准备资源」里程碑的标签（pack/jobs/milestones.py）：这一步里的播种、各轻阶段、链上 direct_lib 之前的阶段串成一个「已做完几段 / 共几段」计数，
#   名字与标签相同，整单进度按它推这一步（pack/jobs/overall.py ④）。各段是黑盒（Git Bash 阶段、dotnet 索引…），没有更细的真实计数；原先这一步十几秒整体不动
REFRESH_STEP = '准备资源'  # 非玩家句


def refresh_units(target):
    """「准备资源」这一步共几段：播种 1 段 + 轻阶段各 1 段 + 安卓链上 direct_lib 之前要单跑的各 1 段（直连链关着就不跑）"""
    if target != 'android':
        from pack.orch.stages import LIGHT_ORDER
        return 1 + len(LIGHT_ORDER)
    pkg = android_package()
    pre = 0
    for r in (pkg.refresh_plan('windows') if pkg.direct_enabled() else ()):
        if r['chain'] and r['windows'] == 'direct_lib':
            break
        pre += bool(r['chain'])
    return 1 + len([n for n in android_light().split(',') if n]) + pre


def step_span(run, units):
    """下一次 pack.orch.refresh 调用要接着报的「准备资源」计数参数（--step-progress 名字,已做完,共几段）；本单没开计数（run.span 没设）→ 不加参数"""
    span = getattr(run, 'span', None)
    if not span:
        return []
    arg = ['--step-progress', f'{REFRESH_STEP},{span[0]},{span[1]}']
    span[0] += units
    return arg


def refresh_stage(run, game, name):
    """单跑一个产物根阶段（pack.orch.refresh --stages <名>）→ 跑完的现行根"""
    roots = run.scratch or run.out / 'roots'
    span = step_span(run, 1)
    env = dict(os.environ, S2A_ANDROID_SCRATCH=str(roots), S2A_ROOTS_NO_BOOT='1') if run.scratch else None
    run.step(f'安卓 {name}', lambda: run.sh([PY, '-X', 'utf8', '-m', 'pack.orch.refresh', game, '--roots', str(roots), '--stages', name, *span], f'{name}.log', env=env))
    from pack.orch import current
    return Path(os.path.realpath(current.read(roots, game)))


def android_chain(run, game, cur, jobs, tid):
    """安卓 direct 链（配置推导 → 抽取 → 直连库，出离线 Vulkan 库 shaders/direct/b-<链>-vk/）：按唯一的阶段清单逐段跑，同 Mac pack/refresh.sh 安卓段——
    标 windows=direct_lib 的几段由 direct()（同 iOS，调 graphics/tools/direct/direct_lib.py，目标 android）一次做完，其余经 pack.orch.refresh 单跑；
    跑不跑问同一个开关（package.py direct_enabled）；失败口径看 target.json：黄的一段失败打黄、后面不跑、照常出包（手机首遇现编），红的停出包（12-23 D-784W：三段回黄口径）。
    （11-19 起 Windows 安卓段一直没接这条链，Windows 出的安卓包从来不带直连库，12-04 补上）→ (现行根, 库目录或 None)"""
    pkg = android_package()
    chain = [r for r in pkg.refresh_plan('windows') if r['chain']]
    if not chain:
        return cur, None
    if not pkg.direct_enabled():
        run.say(' / '.join(r['id'] for r in chain) + ' skipped（pack/targets/android/target.json direct 阶段关着）')
        return cur, None
    dlib = None
    for r in chain:
        try:
            if r['windows'] == 'direct_lib':
                dlib = dlib or direct(run, cur, 'android', jobs, tid)
            else:
                cur = refresh_stage(run, game, r['id'])
        except Fail as e:
            if r['fail'] == 'red':
                raise
            run.say(f'🟡 {SHADERS_NONE}安卓直连库没出（{r["id"]}：{e}），接着出包')
            run.ev('direct_skipped', reason='android_' + r['id'] + '_failed')
            return cur, None
    return cur, dlib


def android(run, cur):
    """--target android：同 Mac 一键出包的安卓段（pack/oneclick/oneclick.sh）——package.py 出改写模块 + IMG 形态资源包（S2A_ANDROID_ENGINE：
    启动器随发版带的 Binaries/Android/engine，取其 identity.json；Windows 上不跑 Gradle），启动器作业层再打成 .s2arm + .img。→ (程序目录, 资源包)"""
    env = dict(os.environ, S2A_ANDROID_SCRATCH=str(run.scratch)) if run.scratch else None
    run.step('安卓出包', lambda: run.sh([PY, '-X', 'utf8', str(R / 'pack/targets/android/package.py'), '--root', str(cur), '--out', str(run.out)], 'android.log', env=env))
    try:
        delivery = json.loads((run.out / 'android.log').read_text(encoding='utf-8').strip().splitlines()[-1])
        program, res = Path(delivery['program']), Path(delivery['pack'])
    except (OSError, ValueError, KeyError, IndexError) as e:
        raise Fail(f'安卓出包没报告交付物（android.log）：{e}') from None
    if not ((program / 'main.patched.bin').is_file() and (res / 'game.img').is_file() and (res / 'manifest.json').is_file()):
        raise Fail('安卓交付不完整')
    return program, res


def install(run, a, ipa_path, pk):   # --install：签名装机 + 推资源包（pack/orch/install_win.py）
    from pack.orch import install_win
    ns = argparse.Namespace(ipa=str(ipa_path), pack=str(pk), udid=a.install, name=a.name, plumesign=a.plumesign, devpush=a.devpush, full=False,
                            log=str(run.out / 'plumesign.log'))
    t = time.time()
    try: bid = run.step('签名装机 + 推资源包', lambda: install_win.run(ns, say=run.say))
    except install_win.Fail as e:
        run.ev('install', ok=False, msg=str(e), code=e.err, elapsed=int(time.time() - t)); raise Fail(str(e), e.code)
    run.say(f'🟢 已装到 {a.install}（{bid}），资源包已推；{time.time() - t:.0f} 秒'); run.ev('install', ok=True, bundle_id=bid, elapsed=int(time.time() - t))


def share_walk_dir(out):
    """RomFS 读头清单（graphics/nvn/tools/romfs_list.py，按内容身份命名）本单各步共用一个目录：判解码器读解包目录的头、播种搬进产物根后
    caps / 配置推导按同身份直接取，不再冷读一遍（11-06 出包速度线：王国之泪 30.5 万个文件，caps 132 秒里约 119 秒是冷读头）"""
    os.environ.setdefault('S2A_ROMFS_WALK', str(Path(out).resolve() / '.romfs-walk'))


# POSIX：Python multiprocessing 的套接字落在 <TMPDIR>/pymp-<8 位>/sock-<12 位>（多 32 字），整条要短于 sun_path（Linux 108、macOS 104，含结尾 0）。
#   CPython 3.14 太长时本应退回 /tmp，但它按 sock-<8 位> 算、少算 4 字：TMPDIR 76–79 字时 Linux 起进程池（forkserver）bind 报 AF_UNIX path too long
#   （12-10 Linux 出包安卓直连抽取 0/127 失败，TMPDIR 正好 79 字）。不依赖解释器修没修：超了就给 TMPDIR 一个短入口
SUN_PATH_RESERVED, SUN_PATH_MAX = 32, (108 if sys.platform.startswith('linux') else 104)
TEMP_MAX = 200   # TMP / TEMP 的上限：超过 MAX_PATH 时 CreateProcess 的兼容性查询（BasepQueryAppCompat）在 GetTempPath 上无限循环，子进程永远起不来


def _mapped_network_roots():
    """返回当前登录会话的映射盘与 UNC 共享根；Metal 的 Windows 版不能读 UNC 源文件。"""
    if not WIN: return []
    import ctypes as C
    from ctypes import wintypes as W
    get = C.WinDLL('mpr', use_last_error=True).WNetGetConnectionW
    get.argtypes = (W.LPCWSTR, W.LPWSTR, C.POINTER(W.DWORD)); get.restype = W.DWORD
    roots = []
    for letter in 'ABCDEFGHIJKLMNOPQRSTUVWXYZ':
        size = W.DWORD(32768); remote = C.create_unicode_buffer(size.value)
        if get(letter + ':', remote, C.byref(size)) == 0:
            roots.append((letter + ':', remote.value))
    return roots


def _map_unc_to_drive(path, roots):
    """把 UNC 工作目录换回指向同一共享的已映射盘；没有匹配时保留原路径。"""
    text = os.fspath(path)
    if text.startswith('\\\\?\\UNC\\'): text = '\\\\' + text[8:]
    if not text.startswith('\\\\'): return text
    target = ntpath.normpath(text)
    key = ntpath.normcase(target)
    matches = []
    for drive, remote in roots:
        if remote.startswith('\\\\?\\UNC\\'): remote = '\\\\' + remote[8:]
        root = ntpath.normpath(remote).rstrip('\\')
        folded = ntpath.normcase(root)
        if key == folded or key.startswith(folded + '\\'):
            matches.append((len(folded), drive, target[len(root):]))
    if not matches: return text
    _, drive, suffix = max(matches)
    return ntpath.splitdrive(drive)[0].rstrip('\\') + (suffix or '\\')


def _work_temp_root(out):
    """Windows 临时目录保留或反查映射盘写法：Path.resolve()/realpath() 会将其折叠成 Metal 不支持的 UNC。"""
    if not WIN: return str(Path(out).resolve())
    path = os.fspath(out)
    if path.startswith('\\\\'): path = _map_unc_to_drive(path, _mapped_network_roots())
    return ntpath.abspath(path)


def posix_short_temp(t):
    """POSIX 临时目录短入口：/tmp/s2a-t<路径哈希 12 位> 软链到 t（文件照旧落工作盘，只有路径短）。同一路径每次同名；
    已有同名软链指向别处（旧作业留下的）就换指向；本进程退出时拆掉（仍指向 t 才拆，只删软链本身）；/tmp 下建不了入口 → 退回系统临时目录（打一行黄）"""
    import atexit, hashlib
    s = Path('/tmp') / ('s2a-t' + hashlib.sha1(str(t).encode()).hexdigest()[:12])
    try:
        if not (s.is_symlink() and os.readlink(s) == str(t)):
            if s.is_symlink(): s.unlink()
            os.symlink(str(t), str(s))
        atexit.register(lambda: s.is_symlink() and os.readlink(s) == str(t) and s.unlink())
        return s
    except OSError as e:
        print(f'【黄】临时目录路径太长（{len(str(t))} 字）且建不了 /tmp 短入口（{e}），临时文件用系统临时目录', file=sys.stderr)
        return Path('/tmp')


def work_temp(out):
    """临时文件跟工作目录走（11-06 维护者：Windows 出包机 C 盘被编库临时文件写满，时之笛出库两次失败；玩家机 C 盘常常很小）：
    本进程与全部子进程（C# 编库 Path.GetTempPath、Python tempfile、dotnet、bash）的 TMP / TEMP / TMPDIR 指到 <工作目录>/tmp，
    不再落系统盘的用户 Temp。在 main 起步时设一次，之后起的子进程都继承；S2A_KEEP_SYSTEM_TEMP=1 时保持原样（排查用）"""
    if os.environ.get('S2A_KEEP_SYSTEM_TEMP') == '1': return None
    t = Path(_work_temp_root(out)) / 'tmp'   # Windows 用词法绝对路径，避免把映射盘解析成 Metal 不支持的 UNC
    if WIN and len(str(t)) > TEMP_MAX:   # 只有建不了短入口才会走到这里：TEMP 不能超长，退回系统 Temp
        print('【黄】工作目录路径太长且建不了短路径入口，临时文件用系统 Temp', file=sys.stderr)
        return None
    t.mkdir(parents=True, exist_ok=True)
    if not WIN and len(str(t)) + SUN_PATH_RESERVED >= SUN_PATH_MAX: t = posix_short_temp(t)
    for k in ('TMP', 'TEMP', 'TMPDIR'): os.environ[k] = str(t)
    tempfile.tempdir = None   # tempfile 缓存过系统 Temp 的话重新按环境变量取
    return t


def main(argv=None):
    for s in (sys.stdout, sys.stderr):
        if hasattr(s, 'reconfigure'): s.reconfigure(encoding='utf-8')
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('source', nargs='*'); ap.add_argument('--out'); ap.add_argument('--target', choices=('ios', 'mac', 'android'), default='ios')
    ap.add_argument('--title-id'); ap.add_argument('--bundle-id'); ap.add_argument('--shell'); ap.add_argument('--jobs', type=int, default=cores())
    ap.add_argument('--check', action='store_true'); ap.add_argument('--from-extract'); ap.add_argument('--events')
    ap.add_argument('--rt-shaders', metavar='DIR')   # 内部验证包：真机转储的着色器并进解包目录（put_rt）；不给 = 不带（缺省行为不变）
    ap.add_argument('--install', metavar='UDID'); ap.add_argument('--name'); ap.add_argument('--suffix'); ap.add_argument('--plumesign'); ap.add_argument('--devpush')
    ap.add_argument('--metal-check', action='store_true')   # 只核出苹果包要的 Metal 工具：缺 → 打玩家句退 1，就绪退 0（作业层解包前先问，pack/jobs/ipa.py）
    ap.add_argument('--patches', action='store_true')   # 维护方出包机道：解包后按真构建号取统一包的社区补丁（community_patches），同启动器作业层 patches.prepare
    a = ap.parse_args(argv)
    if a.metal_check:
        why = metal_missing(a.target)
        if why: print(why)
        return 1 if why else 0
    if a.install and a.target != 'ios': ap.error('--install 只用于 --target ios')
    if a.target == 'android':   # 同 pack/oneclick/oneclick.sh：各阶段按安卓出（改写目标、出库平台），宽屏不自动跑
        os.environ.update(S2A_PACK_PLAT='android', S2A_TARGET='android', S2A_WIDEN_AUTO_RUN='0')
    items = env_items(a.target, a.shell)
    bad = [i for i in items if not i[1]]
    if a.check:
        for n, ok, why, *_ in items: print(f'{"✅" if ok else "❌"} {n}：{why}')
        return 75 if bad else 0
    if not (a.source or a.from_extract) or not a.out: ap.error('要 <原件>（或 --from-extract <解包目录>）与 --out')
    if WIN:   # 工作区走短根：之后的路径（工具参数、bash、dotnet、TEMP）都短；深路径的玩家数据目录不再踩 MAX_PATH
        # 作业层的工具缓存根（<库>/tool-cache，游戏库结构 P3 起在游戏库里）也走短根：直连 / 翻译缓存（S2A_RUN_ROOT）、cache/* 都经环境变量传下去，
        #   库在深目录时原先只有工作区短、缓存仍是长路径（v0.3.0 win_cases deep 直连库抽取失败）
        tool = os.path.dirname(os.path.abspath(os.environ['S2A_RUN_ROOT'])) if os.environ.get('S2A_RUN_ROOT') else None
        mapped = shortroot.enter(a.out, *([a.from_extract] if a.from_extract else []), *([tool] if tool else []))
        if mapped:
            a.out = mapped[os.path.abspath(a.out)]
            if a.from_extract: a.from_extract = mapped[os.path.abspath(a.from_extract)]
            # 作业层经环境变量传下来的缓存路径（S2A_RUN_ROOT、cache/*、跟着存放位置走的 S2A_DIRECT_CACHE…）落在哪个入口下就换成经它访问
            for row in os.environ.get(shortroot.ENV, '').splitlines():
                long_root, _, short_root = row.partition('\t')
                if long_root and short_root: shortroot.remap_env(os.environ, long_root, short_root)
    run = Run(a.out, a.events); t0 = time.time(); cur = None
    work_temp(run.out)
    share_walk_dir(a.out)
    # 自检只当提示、不拦（不许堵门，11-14 诊断#9478d5：一项判缺就整单退 75，什么都不做）：照做，真用到缺的那件的那步才失败、报那步的原话；
    #   出 iPhone / iPad 包的 Metal 工具例外：开工前就核（metal_gate），缺了当场停、告诉玩家去装（12-15 维护者：不再「这次不带着色器库」往下走）
    for n, _, why, *_ in bad: run.say(f'【黄】环境自检说缺 {n}：{why}（照做，到要用它的那步再看）')
    try:
        metal_gate(a.target)
        x, tid, src_dir = from_extract(run, a.from_extract) if a.from_extract else unpack(run, a.source, a.title_id)
        if a.rt_shaders:
            if a.from_extract: raise Fail('--rt-shaders 不和 --from-extract 同用（那是别人的解包目录，不往里写）：把转储放进解包目录的 rt_shaders/')
            run.say(f'现编转储 {put_rt(x, a.rt_shaders)} 支并进解包目录 rt_shaders/（内部验证包；转储是游戏内容、不分发）')
        if WIN or LINUX: host_decoder_gate(run, x); glslc_gate(run, x)   # 两处都没有 Mac 宿主工具模式：游戏解码器与 GLSLC 离线编都用 gamedec
        if a.patches: community_patches(run, x, tid, a.target)
        game = 't' + tid.lower()
        run.span = [0, refresh_units(a.target)]
        if a.target == 'android':   # 同 Mac 一键出包：抽取 + 直连库 → 工作根（shaders/direct → 库）→ package.py
            with android_workspace(run, x):
                cur = stages(run, game, x, src_dir, own=not a.from_extract)
                cur, dlib = android_chain(run, game, cur, a.jobs, tid)
                w = run.step('组工作根', lambda: product(run, cur, dlib))
                program, res = android(run, w)
                te, th = tool_error(w, cur)
                run.say(f'{done_line(te)} {tid} 安卓程序 → {program} + 资源包 {res}；合计 {time.time() - t0:.0f} 秒{done_tail(te)}')
                run.ev('result', ok=True, program=str(program), pack=str(res), aoc_missing=aoc_missing(cur), direct_tool_error=te, direct_tool_hint=th, elapsed=int(time.time() - t0))
                return TOOL_EXIT if te else 0
        cur = stages(run, game, x, src_dir, own=not a.from_extract)   # 本单自己解的包（下次解包整目录重建）：播种整目录搬 RomFS；--from-extract 是别人的目录，照旧克隆
        early = Early(run, a, cur, game).start() if a.install and a.target == 'ios' else None
        dlib = direct(run, cur, a.target, a.jobs, tid)
        if (WIN or LINUX) and a.target in ('ios', 'mac'): cpso(run, dlib, a.jobs, tid, 'ios' if a.target == 'ios' else 'macos')
        w = run.step('组工作根', lambda: product(run, cur, dlib))
        if (run.out / 'cpso.count').is_file(): shutil.copy2(run.out / 'cpso.count', w / '.stage_direct_cpso.count')   # 完成页读（pack/jobs/ipa.py base_pipelines_note）
        if (run.out / 'cpso.fail.log').is_file(): shutil.copy2(run.out / 'cpso.fail.log', w / '.stage_direct_cpso.fail.log')   # 作业层收尾拷进任务日志（pack/jobs/ipa.py pipeline_failures）
        sub_programs(run, a, x, w, src_dir)
        te, th = tool_error(w, cur)
        if a.target == 'ios':
            p, title = ipa(run, w, game, a.shell, a.bundle_id, a.suffix if a.suffix is not None else ('Win' if a.install else ''))
            bid, gm = ipa_facts(p); pk = w / 'pkg' / 'pack'; files = [f for f in pk.rglob('*') if f.is_file()]
            run.say(f'{done_line(te)} {title}（{tid}）→ {p}（{p.stat().st_size // 1048576} MB）+ 资源包 {pk}；合计 {time.time() - t0:.0f} 秒{done_tail(te)}')
            run.ev('result', ok=True, ipa=str(p), pack=str(pk), files=len(files), size=f'{(sum(f.stat().st_size for f in files) + p.stat().st_size) / 1048576:.0f}M',
                   build_id=bid, graphics_mode=gm, aoc_missing=aoc_missing(cur), direct_tool_error=te, direct_tool_hint=th, elapsed=int(time.time() - t0))
            if a.install:
                if early:
                    er, ee = early.finish()
                    if ee: run.say(f'【黄】出包期间早装没成（{ee}），正式安装整包推'); run.ev('early', ok=False, msg=f'{type(ee).__name__}: {ee}' if isinstance(ee, Exception) else str(ee))
                    else: run.say(f'出包期间已先装 App、先推 {er["files"]} 个文件（{er.get("seconds", "?")} 秒，与直连库编译并行）'); run.ev('early', ok=True, **er)
                install(run, a, p, pk)
        else:
            run.say(f'{done_line(te)} {tid} Mac 目标产物根 → {w}（含 Mac 直连库）；合计 {time.time() - t0:.0f} 秒{done_tail(te)}')
            run.ev('result', ok=True, root=str(w), aoc_missing=aoc_missing(cur), direct_tool_error=te, direct_tool_hint=th, elapsed=int(time.time() - t0))
        return TOOL_EXIT if te else 0
    except Fail as e:
        run.say(f'【红】{e}'); run.ev('result', ok=False, msg=str(e)); return e.code
    except Exception as e:   # 没想到的异常也给一条结果（同 Mac evexit），再照常抛出看栈
        run.ev('result', ok=False, msg=f'一键出包没跑完就退出了（{type(e).__name__}: {e}）'); raise


if __name__ == '__main__':
    sys.exit(main())
