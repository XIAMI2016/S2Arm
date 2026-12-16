#!/usr/bin/env python3
"""安卓出包：改写模块 + IMG 形态资源包（启动器作业层 pack/targets/android/adapter.py 再打成 .s2arm + .img，格式同 iOS）；
另留通用 App 构建（android/tools/engine_template.py）共用的 Gradle 构建与校验函数。"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import platform
import re
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import struct
import zipfile
import tempfile
import time

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT))


def sha256(path):
    h = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(4 << 20), b''):
            h.update(block)
    return h.hexdigest()


def elf_build_id(data):
    """Read one SHA-1 GNU build-id from a little-endian AArch64 ELF PT_NOTE."""
    if len(data) < 64 or data[:6] != b'\x7fELF\x02\x01' or data[16:20] != b'\x03\x00\xb7\x00':
        raise ValueError('运行时库不是 Android AArch64 ELF。')
    phoff = struct.unpack_from('<Q', data, 32)[0]
    entsize, count = struct.unpack_from('<HH', data, 54)
    if entsize < 56 or count == 0 or phoff + entsize * count > len(data):
        raise ValueError('运行时库 ELF program header 无效。')
    ids = []
    for i in range(count):
        typ, _, offset, _, _, size, _, _ = struct.unpack_from('<IIQQQQQQ', data, phoff + i * entsize)
        if typ != 4:
            continue
        if offset + size > len(data):
            raise ValueError('运行时库 ELF note 越界。')
        pos, end = offset, offset + size
        while pos + 12 <= end:
            namesz, descsz, kind = struct.unpack_from('<III', data, pos); pos += 12
            name_end = pos + namesz; desc_pos = (name_end + 3) & ~3
            desc_end = desc_pos + descsz; next_pos = (desc_end + 3) & ~3
            if next_pos > end:
                raise ValueError('运行时库 ELF note 无效。')
            if kind == 3 and data[pos:name_end] == b'GNU\0':
                ids.append(data[desc_pos:desc_end].hex())
            pos = next_pos
    if len(ids) != 1 or not re.fullmatch(r'[0-9a-f]{40}', ids[0]):
        raise ValueError('运行时库缺少唯一 GNU build-id。')
    return ids[0]


def apk_provider_build_id(apk):
    name = 'lib/arm64-v8a/libs2arm_android.so'
    try:
        with zipfile.ZipFile(apk) as archive:
            entries = [item for item in archive.infolist() if item.filename == name]
            if len(entries) != 1:
                raise ValueError('APK 缺少唯一游戏运行时库。')
            return elf_build_id(archive.read(entries[0]))
    except (OSError, zipfile.BadZipFile, EOFError) as error:
        raise ValueError('APK 运行时库无法读取。') from error


def verify_game_provider(build_source, start_ns, apk, containerized=True):
    reports = []
    for path in (build_source / 'android').rglob('core-link-*.json'):
        if path.stat().st_mtime_ns < start_ns:
            continue
        report = json.loads(path.read_text())
        if report.get('provider_role') != 'game' or report.get('provider_link_complete') is not True:
            continue
        native = Path(report['artifacts']['native_library']['path'])
        if containerized:
            try:
                relative = native.relative_to('/src')
            except ValueError as error:
                raise ValueError('运行时链接报告路径无效。') from error
            library = (build_source / relative).resolve()
        else:
            if not native.is_absolute():
                raise ValueError('运行时链接报告路径无效。')
            library = native.resolve()
        if not library.is_relative_to(build_source.resolve()) or not library.is_file() or sha256(library) != report['artifacts']['native_library']['sha256']:
            raise ValueError('运行时链接报告与本次产物不一致。')
        build_id = report['artifacts']['native_library'].get('build_id')
        if not build_id or elf_build_id(library.read_bytes()) != build_id or apk_provider_build_id(apk) != build_id:
            raise ValueError('APK 游戏运行时库与链接报告 build-id 不一致。')
        reports.append(path)
    if len(reports) != 1:
        raise ValueError('缺少本次游戏运行时链接通过的报告。')


def build_backend(env):
    """出包后端自动选（#1131，owner 定）：Docker 只留给 Linux 主机——Linux 走 docker，
    缺 docker 命令直接报红（daemon 不预检，真跑时失败报真原因）；Darwin 走 host 原生，不碰 docker；其它系统报红。
    Darwin x86_64 宿主路径未实机验证：按 owner 复审口径明确报红「未验证」，
    不放行半通状态（维护方复审 6546409619 第 6 条）。两个方向都不自动退，也没有手工开关。"""
    system = platform.system()
    if system == 'Darwin':
        machine = platform.machine()
        if machine != 'arm64':
            raise ValueError(f'安卓出包宿主原生路径未在 Darwin {machine}（Intel Mac）上实机验证：'
                             '请在 Apple Silicon Mac 或带 Docker 的 Linux 主机上构建；'
                             '该路径未验证前不提供宿主出包，也不回退 Docker。')
        return 'host'
    if system == 'Linux':
        docker = shutil.which('docker', path=env.get('PATH', os.defpath))
        if not docker:
            raise ValueError('Linux 安卓出包需要 Docker：找不到 docker 命令，请先安装并启动 Docker。')
        # 不先跑 docker info 判健康：那是一道 10 秒的预检，构建机负载高时 docker info 回得慢就把好好的 Docker 判成坏的，
        #   整单出包被拦（11-19 一台 Windows 构建机的 WSL 里 Docker 一直 active，三单都在这里被挡）。Docker 真不可用时，
        #   真正执行 docker 的那一步会报出真实原因。
        return 'docker'
    raise ValueError(f'安卓构建不支持该宿主：{system}-{platform.machine()}')


def build_parent(out, home=None, system=None):
    """源码临时树放哪：Mac 上 docker（colima / Docker Desktop）缺省只挂载家目录，输出目录在外接盘等家目录以外时，
    临时树放 ~/.cache/s2arm-android-build（10-31 合入线：--out 指到外接盘时容器挂不进源码，出包退出码 125）。
    体积大的产物（解包、资源包、APK）仍落在 --out。"""
    home = Path.home() if home is None else Path(home)
    if (platform.system() if system is None else system) != 'Darwin' or out.resolve().is_relative_to(home.resolve()):
        return out
    parent = home / '.cache/s2arm-android-build'
    parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    return parent


def apk_output(variant):
    return f'android/app/build/outputs/apk/{variant}/app-{variant}.apk'


def verify_native_optimized(build_source, variant, start_ns=0):
    """游戏原生库按优化编译：本次 CMake 生成的编译命令里 s2arm_android 的源文件都带 -O2 / -O3，正式构建还要带 -DNDEBUG。
    读构建目录里的 compile_commands.json（AGP 每个配置一份），不按配置名猜编译参数；只认本次游戏构建开始后写的
    （同 verify_game_provider：出游戏包前那次诊断用的默认调试构建也留了 .cxx/Debug，10-31 合入线误扫到它的 memory.c）。"""
    found = 0
    for commands in (build_source / 'android/app/.cxx').rglob('compile_commands.json'):
        if commands.stat().st_mtime_ns < start_ns:
            continue
        for entry in json.loads(commands.read_text()):
            command = entry.get('command') or ' '.join(entry.get('arguments', []))
            source = entry.get('file', '')
            if '/android/' not in source or 's2arm_android' not in command:
                continue
            if not source.endswith(('.c', '.cc', '.cpp', '.cxx')):
                continue   # 汇编（.S）不吃 -O，游戏模式的 -O2 只加在 C / C++ 上（10-31 调试构建误拦 selftest_gate.S）
            found += 1
            flags = command.split()
            if not any(flag in ('-O2', '-O3') for flag in flags):
                raise ValueError(f'游戏原生库未按优化编译：{entry["file"]}')
            if variant == 'release' and '-DNDEBUG' not in flags:
                raise ValueError(f'正式构建的游戏原生库没带 -DNDEBUG：{entry["file"]}')
    if not found:
        raise ValueError('找不到本次游戏原生库的编译命令（compile_commands.json），无法核实优化参数。')


def sdk_dir_from_properties(path):
    """local.properties 的 sdk.dir：多行时末行生效，值取 `=` 后整行（允许含空格，
    去掉行尾空白）；没有文件或没有 sdk.dir 行返回 None。"""
    sdk_dir = None
    if not path.is_file():
        return None
    for line in path.read_text(errors='replace').splitlines():
        m = re.match(r'\s*sdk\.dir\s*=\s*(.*)', line)
        if m:
            sdk_dir = m[1].rstrip()
    return sdk_dir


def android_sdk_home(env):
    """SDK 目录解析唯一实现（#1207 复审三条：host/hostenv.sh 也调这里，不再各自解析）：
    ANDROID_HOME → ANDROID_SDK_ROOT → android/local.properties 的 sdk.dir
    → Darwin 默认 ~/Library/Android/sdk → 其它宿主 ~/Android/Sdk。"""
    sdk = env.get('ANDROID_HOME') or env.get('ANDROID_SDK_ROOT')
    if sdk:
        return sdk
    props = Path(__file__).resolve().parents[3] / 'android/local.properties'
    sdk_dir = sdk_dir_from_properties(props)
    if sdk_dir:
        return sdk_dir
    home = Path(env.get('HOME') or str(Path.home()))
    return str(home / ('Library/Android/sdk' if platform.system() == 'Darwin' else 'Android/Sdk'))


# Host tool and cache locations are the only caller-supplied settings that the
# packaging children need. Rewrite selection, community patches, interpreter
# injection, and ambient compiler flags are deliberately not inherited.
BUILD_ENV_ALLOWED = frozenset({
    'PATH', 'HOME', 'TMPDIR', 'LANG', 'LC_ALL', 'JAVA_HOME', 'DOTNET_ROOT',
    'ANDROID_HOME', 'ANDROID_SDK_ROOT', 'ANDROID_NDK_HOME', 'ANDROID_NDK_ROOT',
    'ANDROID_USER_HOME', 'GRADLE_USER_HOME', 'NUGET_PACKAGES',
    'S2ARM_ANDROID_RELEASE_KEYSTORE',
    'S2A_ANDROID_DOTNET', 'S2A_JAVAC', 'S2A_REWRITER_DEPS', 'S2A_RUN_ROOT',
    'S2A_BUILD_CACHE', 'S2ARM_ANDROID_IMAGE', 'S2ARM_ANDROID_CACHE',
    'S2A_VULKAN_PROFILE', 'S2A_VULKAN_REFS',
    # 启动器交来的游戏库商店横图（pack/jobs/android_export.py → make_pack 收进包里的 banner.jpg）
    'S2A_ANDROID_BANNER',
    # 社区补丁 / 金手指（出包作业 pack/jobs/patches.prepare 按「S 级优化」勾选给；make_pack.community_patches → pack/orch/stages.community_selection 读，
    #   同苹果改写阶段 pack/stage_rewrite.sh）。原先不在这张表里，作业层查到的补丁到不了安卓改写，包里一份都没有
    'S2A_CPATCH_DIRS', 'S2A_CPATCH', 'S2A_CHEATS_DIRS', 'S2A_COMMUNITY_SELECT',
    # Windows 启动器随发版预编的工具（改写器等，pack/rewriter.py prebuilt_path）；开发机现编改写器用的 C 编译器 / CMake 生成器
    'S2A_PREBUILT_TOOLS', 'CC', 'CMAKE_GENERATOR',
    # 出包进度文件（tools/progress.py）：make_pack 拷资源的字节计数要写进同一份（启动器整单进度读它）
    'S2A_PROGRESS',
    # 设备端出包（安卓 App 内的 glibc 环境，没有 chroot）：rootfs 里的 python 没有 LD_LIBRARY_PATH 起不来，shasum 要 PERL5LIB，
    #   出包用的工具路径、内存读数、精简根管理（pack/roots.sh 的 S2A_ROOTS_LEAN）、直连着色器翻译库（DSX_LIB：stage_direct / direct_lib 用现成的，不在设备上编 graphics/dsx）
    #   （pylibs 不靠 PYTHONPATH：环境包里 rootfs 的 dist-packages 放 .pth，android/builder/build_payload.sh；宿主的 PYTHONPATH 照旧挡住）
    'LD_LIBRARY_PATH', 'PERL5LIB', 'S2A_PY', 'S2A_PYTHON',
    'S2A_NX_UNPACK', 'S2A_ANDROID_ENGINE', 'S2A_MEM_TOTAL_GB', 'S2A_MEM_AVAIL_MB',
    'S2A_ANDROID_DEBUG_BUILD', 'S2A_ROOTS_LEAN', 'DSX_LIB',
    #   一键出包 --consume：make_pack 把原始资源软链进资源包、不整份再拷（android/tools/filecopy.py copy_file link）
    'S2A_CONSUME',
    #   App 按手机核数与进程数上限给的核数（PackPayload.MAX_LANES；tools/cores.sh 与 tools/pool_workers.py 的唯一核数覆盖）：
    #   不放行的话 make_pack 以下的进程池按 os.cpu_count 开，App 定的路数到不了
    'S2A_NCPU',
    # Windows 子进程的系统基本变量（缺 SYSTEMROOT / TEMP 时 clang、cmake、Python 自己的 random / socket 都起不来）；macOS / Linux 上没有这些名字
    'SYSTEMROOT', 'WINDIR', 'COMSPEC', 'PATHEXT', 'TEMP', 'TMP', 'USERPROFILE', 'LOCALAPPDATA', 'APPDATA',
    'PROGRAMFILES', 'PROGRAMFILES(X86)', 'PROGRAMDATA', 'NUMBER_OF_PROCESSORS', 'PROCESSOR_ARCHITECTURE',
    # 随包 Python：模块路径已由嵌入版 ._pth 定死、不读注册表（launchers/windows/bundle_runtime_win.py module_paths），PYTHONHOME 留着无害；
    #   PYTHONNOUSERSITE 仍要（用户 site 只有它 / -s / -I 关得掉）。D-JSCG：当初滤掉 PYTHONHOME 的子进程读注册表混载玩家另装 3.12.1 的 _ctypes.pyd 崩
    'PYTHONHOME', 'PYTHONNOUSERSITE',
})


def build_environment(environ):
    env = {key: environ[key] for key in BUILD_ENV_ALLOWED if key in environ}
    env.setdefault('PATH', os.defpath)
    # 图形后端只有新回放层（nvk）：旧层（nvn_vk）已删除（#1501）
    backend = environ.get('S2ARM_ANDROID_VK_BACKEND') or 'nvk'
    if backend != 'nvk':
        raise ValueError('S2ARM_ANDROID_VK_BACKEND 只认 nvk（旧回放层 nvn_vk 已删除）：' + backend)
    env.update(S2A_REWRITE_SPIN='0', S2ARM_ANDROID_CS_SERVICES='static',
               S2A_ANDROID_SKIP_APPLE_ARTIFACTS='1', S2A_TARGET='android',
               S2ARM_ANDROID_VK_ENGINE='1', S2ARM_ANDROID_VK_BACKEND=backend,
               GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM='1',
               # 子工具输出 UTF-8（中文日志）：Windows 缺省按 cp936 解码管道，读取线程吞掉异常后 stdout 成了 None（make_pack 读改写器输出崩）
               PYTHONUTF8='1')
    # #1207 复审二轮：local.properties 被 gitignore、不进导出树——把解析出的
    #   SDK 路径显式写进构建环境，导出树里的构建与验签用同一条结论。
    env['ANDROID_HOME'] = android_sdk_home(env)
    return env


def packed_by():
    """出包版本（12-03，与 iOS 程序包清单同口径、同字段名 program_pack.PACKED_BY）：本次出包所用引擎的界面版本字与提交号前 9 位
    （pack/jobs/core.packed_by）→ {packed_by_version, packed_by_build}，取不到的项不写。记进资源包 game-build-artifact.json（make_pack），
    手机起局日志据此打「出包版本」一行（RunVersion.java）"""
    jobs = str(ROOT / 'pack/jobs')
    if jobs not in sys.path:
        sys.path.append(jobs)   # 追加而不前插：不让 pack/jobs 的模块名盖住本进程已在用的同名模块
    import core
    return core.packed_by(ROOT)


def app_version(display):
    """通用 App 的 versionName / versionCode（12-05 D-79BG：玩家在系统设置里看到的一直是写死的 0.1.0-dev）：
    versionName = 界面版本字去掉开头的 v（「v0.7.1」→「0.7.1」，开发版「v0.7.1-dev+1a2b3c4」→「0.7.1-dev+1a2b3c4」）；
    versionCode = X·1000000 + Y·1000 + Z（发版号越新越大，覆盖安装与应用商店按它判新旧）。没有版本字 → None（Gradle 用开发机缺省）"""
    m = re.match(r'v?(\d+)\.(\d+)\.(\d+)', display or '')
    if not m:
        return None
    x, y, z = (int(g) for g in m.groups())
    if y > 999 or z > 999:
        raise ValueError(f'版本字 {display} 的次版本号 / 修订号超过 999，versionCode 排不下')
    return display[1:] if display.startswith('v') else display, x * 1000000 + y * 1000 + z


def write_run_version(destination):
    """运行版本（12-03）：导出的源码树里写 build/s2a-version.properties，Gradle 编进 BuildConfig（S2A_DISPLAY_VERSION / S2A_COMMIT），
    起局日志「运行版本」一行读它；有版本字时同写 versionName / versionCode（app_version）。
    导出树没有 .git，只能在这里按引擎根（开发树 git 现算 / 发版快照读 engine.json）算好写进去"""
    v = packed_by()
    display = v.get('packed_by_version', '')
    lines = [f'displayVersion={display}', f"commit={v.get('packed_by_build', '')}"]
    app = app_version(display)
    if app:
        lines += [f'versionName={app[0]}', f'versionCode={app[1]}']
    out = destination / 'build' / 's2a-version.properties'
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text('\n'.join(lines) + '\n', encoding='ascii')


def export_sources(destination, env):
    """Build from a committed source export outside the repository checkout."""
    # 发版快照（根有 engine.json）：工作区和 HEAD 的差异只来自打包时重签名的 Mac 二进制，不是安卓构建输入；
    # archive HEAD 本来就只导出已提交内容。只在开发树上拦「改了没提交」（与 ipa.sh src_dirty 同一判据）
    if not (ROOT / 'engine.json').is_file() and subprocess.run(['git', '-C', str(ROOT), 'diff', '--quiet', 'HEAD', '--'], env=env).returncode:
        raise ValueError('引擎源码有未提交的修改，无法固定安卓构建输入。')
    destination.mkdir(mode=0o700)
    archive = destination.parent / 'source.tar'
    try:
        with archive.open('wb') as stream:
            subprocess.run(['git', '-C', str(ROOT), 'archive', '--format=tar', 'HEAD'],
                           env=env, stdout=stream, check=True)
        subprocess.run(['tar', '-xf', str(archive), '-C', str(destination)], env=env, check=True)
    finally:
        archive.unlink(missing_ok=True)
    write_run_version(destination)


def direct_vulkan_candidate(root, tools):
    """#48 P5：Vulkan 类游戏（main 导入 vk*、不导入 NVN / EGL，加载器 / 驱动模块能干净替换）出包要带 direct-vulkan.txt，
    安卓侧 s2a_vk_lib_ready / AUTO 才有判定依据；别的游戏照旧不带。判定用导出源码树里同一份 vulkan_modules.replaced_modules
    （make_pack --direct-vulkan 写描述符时也是它），返回 (是否带, 不带的原因)。读不了模块表这类意外也按「不带」处理并给出原因：
    这一步只决定加不加一个可选描述符，不能让本来出得了的包因此失败。"""
    exefs = Path(root) / 'exefs'
    if not exefs.is_dir():
        return False, ''
    spec = importlib.util.spec_from_file_location('s2a_vulkan_modules', Path(tools) / 'vulkan_modules.py')
    module = importlib.util.module_from_spec(spec)
    try:
        spec.loader.exec_module(module)
        module.replaced_modules(exefs)
    except Exception as error:   # noqa: BLE001 — 原因原样交给调用方打印
        return False, f'{type(error).__name__}: {error}'
    return True, ''


def lock_exclusive(stream):
    """出包锁（同一输出目录同时只出一单）：POSIX flock，Windows（启动器预编引擎组装路径）msvcrt 锁首字节，都是阻塞等。"""
    if os.name == 'nt':
        import msvcrt
        stream.seek(0)
        while True:
            try:
                msvcrt.locking(stream.fileno(), msvcrt.LK_LOCK, 1)
                return
            except OSError:   # LK_LOCK 只重试 10 秒，等不到抛错：接着等
                continue
    import fcntl
    fcntl.flock(stream, fcntl.LOCK_EX)


DELIVERY = 'android-delivery'   # 本轮交付（<out>/android-delivery/）：program/ = 改写模块（手机上落到版本目录 modules/），pack/ = 版本目录根的派生件 + game.img
# 资源包里照旧按文件放、不进 .img 的派生件（.s2arm 的 pack/）：iOS 那几样（pack/img.py KEEP：着色器库、覆盖层、romfs.s2aidx）之外，
#   安卓包另有能力表、帧率表、封面、改写附带的地址需求 / NRO 导出表 / Vulkan 直连名单、镜像形态的界面覆盖层。.img 只装游戏原始资源（RomFS、exefs、ctl、aoc、systemdata）
DERIVED = ('s2a_caps.tsv', 'fps.tsv', 'icon.jpg', 'banner.jpg', 'nro_exports.tsv', 'direct-vulkan.txt', 'exefs/addr_need.tsv', 'ui_overlay/')
IMAGE = 'game.img'


STEP = '打安卓包'   # 本步自己的步序计数：名字与 milestones.py android 步标签相同（overall.py ④），总数不足 20 也认
PHASES = 7          # make_pack、直连身份、describe、挂描述符、拆程序 + 预热种子、离线着色器、写 game.img
COPY_STAGE = '打包游戏资源'   # 同 android/tools/make_pack.py COPY_STAGE
REWRITE_STAGE = '改写游戏程序（字节）'   # 同 android/tools/make_pack.py REWRITE_STAGE
IMG_STAGE = '写单一 IMG'      # 同 pack/img.py build


def tree_bytes(root):
    """产物根下全部文件的字节数（跟随链接：Windows 的 RomFS 是联接）：开头先报 0 行时的总数估值，真实总数由各计数自己报"""
    return sum(os.path.getsize(os.path.join(d, n)) for d, _, ns in os.walk(root, followlinks=True) for n in ns)


def _ticker():
    """tools/progress.py 的 Ticker：按本文件所在仓加载（不经 ROOT：单测把 ROOT 换成假仓时，进度预报照样能写，也不借 img 模块）"""
    spec = importlib.util.spec_from_file_location('s2a_progress', Path(__file__).resolve().parents[3] / 'tools/progress.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.Ticker


def announce(root):
    """进本步就把这一步里会出现的计数各报一行 0：整单进度按本步各计数的平均算（pack/jobs/overall.py ③），
    后出现的计数没先占位时，前一个跑满、后一个才出现，平均值先到顶再掉下去，整体停住（12-05 第一次出安卓包「打安卓包」开头 6–15 秒不动）。
    → 步序计数（每做完一段 step）"""
    t0 = time.monotonic()
    est = max(tree_bytes(root), 1)
    print(f'进度预报：产物根 {est} 字节，估算用时 {time.monotonic() - t0:.2f} 秒')
    Ticker = _ticker()
    Ticker(REWRITE_STAGE, max(tree_bytes(Path(root) / 'exefs'), 1))
    Ticker(COPY_STAGE, est)
    Ticker(IMG_STAGE, est)
    return Ticker(STEP, PHASES, every=0)


_DIRRENAME = []


def rename_dir(src, dst):
    """目录改名：pack/orch/dirrename.py（#361 同一套，按文件路径加载、只依赖标准库）。Windows 上目录里任何一个文件有句柄开着
    （杀软 / 索引程序扫刚写完、刚读过的文件）目录改名就报 WinError 5，扫完会放开：退避重试约 1 分钟，仍被拒照实报哪个目录、怎么办；其它系统直接改名"""
    return dirrename().rename_dir(src, dst)


def dirrename():
    """pack/orch/dirrename.py 模块（载一次）"""
    if not _DIRRENAME:
        spec = importlib.util.spec_from_file_location('s2a_dirrename', Path(__file__).resolve().parents[3] / 'pack/orch/dirrename.py')
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        _DIRRENAME.append(module)
    return _DIRRENAME[0]


def load_img():
    """pack/img.py（IMG v1 的唯一实现，iOS 出包同一份），按文件路径加载"""
    spec = importlib.util.spec_from_file_location('s2a_pack_img', ROOT / 'pack/img.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _put(pack, name, text):
    tmp = pack / (name + '.tmp')
    with tmp.open('w', encoding='utf-8', newline='\n') as f:
        f.write(text)
    os.replace(tmp, pack / name)


def _bind(pack, rows, romfs=None):
    """index.tsv = rows（[(路径, 字节数, 第 3 列)]，原样顺序）写好，manifest.json（v2）与 game-build-artifact.json 的 contentRoot / package 跟着改
    （内容根 = index.tsv 的 sha256，同 make_pack）；romfs 给了就改 artifact 的 romfs。manifest 最后写：有它 = 完整"""
    index = ''.join(f'{path}\t{size}\t{third}\n' for path, size, third in rows)
    index_sha = hashlib.sha256(index.encode('utf-8')).hexdigest()
    total = sum(int(size) for _, size, _ in rows)
    artifact = json.loads((pack / 'game-build-artifact.json').read_text(encoding='utf-8'))
    artifact['contentRoot'] = 'sha256-' + index_sha
    artifact['package'] = {'manifest': 'manifest.json', 'indexSha256': index_sha, 'files': len(rows), 'bytes': total}
    if romfs:
        artifact['romfs'] = romfs
    _put(pack, 'index.tsv', index)
    _put(pack, 'game-build-artifact.json', json.dumps(artifact, ensure_ascii=False, indent=1) + '\n')
    _put(pack, 'manifest.json', json.dumps({'version': 2, 'files': len(rows), 'total': total, 'index_sha256': index_sha}, indent=1))


def split_program(pack, program):
    """make_pack 的包 → 程序 + 资源包：modules/ 里的文件整个挪成 program/（.s2arm 的 program/，手机导入落回版本目录 modules/），
    资源包 index.tsv 先去掉 modules/ 行、按路径排序（离线着色器包按这份 index 绑内容根，attach_shaders.py 核它）。挪之前逐个核模块字节与 index 一致。
    → 模块行 [(路径, 字节数, sha256)]，最后由 image_pack 写回 index.tsv"""
    pack, program = Path(pack), Path(program)
    rows = [tuple(line.split('\t')) for line in (pack / 'index.tsv').read_text(encoding='utf-8').splitlines() if line]
    modules = [r for r in rows if r[0].startswith('modules/')]
    if not any(r[0] == 'modules/main.patched.bin' for r in modules):
        raise ValueError(f'{pack} 没有 modules/main.patched.bin')
    for path, size, digest in modules:
        file = pack / path
        if file.is_symlink() or not file.is_file() or file.stat().st_size != int(size) or sha256(file) != digest:
            raise ValueError(f'{path} 与 index.tsv 不符')
    rename_dir(pack / 'modules', program)   # 刚逐个读过模块算摘要：Windows 上杀软 / 索引还开着里面文件时整目录改名报 WinError 5（#2651），按 #361 退避
    _bind(pack, sorted(r for r in rows if not r[0].startswith('modules/')))
    return modules


def image_pack(img, root, pack, modules, out=None, consume=False, work=None):
    """资源包 → 手机 A0 版本目录要的 pack/ + game.img（pack/img.py IMG v1，与 iOS 同一实现）：
    游戏原始资源（RomFS、exefs、ctl、aoc、systemdata…；派生件 img.KEEP + DERIVED 之外的行）写进 game.img，资源包号 = 这些行的 sha256（img.image_id）；
    有 romfs.s2aidx 就写 game.imgmap（同 iOS convert）。index.tsv 列版本目录里的全部文件：模块行（modules/…）+ 其余各行（原始资源由手机从 .img 解出）+
    game.imgmap + 「game.img\t字节数\t资源包号」（手机按这一行第 3 列与 .img 头配对）；RomFS 行（romfs.std / romfs/…）不列，RomFS 在 game.img 里。
    artifact 的 romfs 写 game.img。进了 .img 的原始资源文件与 RomFS 从 pack/ 删掉（.s2arm 只带派生件）。
    out：game.img 写到哪（缺省 pack/game.img；给了就直接写在那里，交付时同目录改名、不再拷一遍）。
    consume：边写边腾（pack/img.py #746：RomFS 镜像从尾往前搬、搬一块截一块，其余原始资源写进 .img 一份删一份），work 是用完即弃的出包工作目录、只删它里面的"""
    pack = Path(pack)
    keep = img.KEEP + DERIVED
    rows = [tuple(line.rstrip('\n').split('\t')) for _, line in img.pack_rows(str(pack))]
    out = Path(out) if out else pack / IMAGE
    img.write(str(root), str(pack), str(out), progress=print, keep=keep, consume=consume, work=str(work) if work else None)
    head = img.header(str(out))
    romfs_rows = [r for r in rows if r[0].startswith(('romfs/', 'romfs.')) and not r[0].startswith(img.KEEP)]
    final = list(modules) + [r for r in rows if r not in romfs_rows]
    mapped = img.write_map(str(pack), str(out))
    if mapped:
        final.append((img.MAP, str(os.path.getsize(mapped)), sha256(Path(mapped))))
    final.append((IMAGE, str(head['total']), head['pack_id']))
    for path, _, _ in rows:   # 进了 .img 的原始资源与 RomFS：.s2arm 不再带一份
        if not path.startswith(keep):
            (pack / path).unlink(missing_ok=True)
    _prune_empty_dirs(pack)
    _bind(pack, final, romfs=IMAGE)


WARM_SEED = 'shaders/direct/warm-vk'   # 宿主首局按 <revision>/shaders/direct/warm-vk/seed/ 读（android/native/nvn/nvn_vk_prog_warm.h「随包种子」）


def warm_seed(pack, root, tool):
    """随包首局预热种子：安卓真机跑局落下的预热清单（<运行根>/s2arm/vk_warm/<程序号>/ 或 S2A_VK_WARM_SOURCES，android/tools/vk_warm_seed.py
    校验、配对、按程序身份滤管线）写进资源包 shaders/direct/warm-vk/，行追加进 index.tsv（随 .s2arm 的 pack/ 落到手机版本目录）。
    出包这一刻现收：两个 MB 级文件、几秒，只由来源内容定，不进产物根、不设阶段键（Mac 一键出包与 Windows 编排都只经这里，一个产出点）。
    种子是锦上添花：没有来源 = 不带；工具出错打一行【黄】、包照常出。→ 收下的文件数"""
    out = Path(pack) / WARM_SEED
    shutil.rmtree(out, ignore_errors=True)
    try:
        spec = importlib.util.spec_from_file_location('s2a_vk_warm_seed', Path(tool) / 'vk_warm_seed.py')
        seed = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(seed)
        tid = seed.program_id(str(root))
        pick = seed.build(str(out), seed.default_sources(tid), log=print)
    except Exception as error:
        shutil.rmtree(out, ignore_errors=True)
        print(f'【黄】安卓首局预热种子这次没收（{type(error).__name__}: {error}）；包照常出，首局首遇现建')
        return 0
    if not pick:
        shutil.rmtree(out, ignore_errors=True)
        for d in (out.parent, out.parent.parent):   # build 建出的空 shaders/direct/ 不留
            if d.is_dir() and not any(d.iterdir()): d.rmdir()
        print(f'安卓首局预热种子：空（{tid} 没有安卓真机清单来源：首局首遇现建）')
        return 0
    rows = [tuple(line.split('\t')) for line in (Path(pack) / 'index.tsv').read_text(encoding='utf-8').splitlines() if line]
    rows = [r for r in rows if not r[0].startswith(WARM_SEED + '/')]
    files = sorted(p for p in out.rglob('*') if p.is_file())
    rows += [(p.relative_to(pack).as_posix(), str(p.stat().st_size), sha256(p)) for p in files]
    _bind(pack, sorted(rows))
    print('安卓首局预热种子：' + '；'.join(f'{k} 程序 {-v[0][0]} 条、管线 {v[4]} 条（程序不在的管线 {v[5]} 条不收）' for k, v in sorted(pick.items())))
    return len(files)


def _prune_empty_dirs(top):
    """输出目录里删空了的子目录（自底向上）；top 本身留着"""
    for d, _, _ in sorted(os.walk(top), key=lambda w: -len(w[0])):
        if d != str(top) and not os.listdir(d):
            os.rmdir(d)


def temporary_pack(root, out, stage, env):
    # 只给本单私有工作根。烘焙还要从工作根读 RomFS，旧布局也要让 img.orig_romfs 先核原版。
    scratch = root.parent
    if (os.name == 'nt' and os.environ.get('S2A_ANDROID_SCRATCH') == str(scratch)
            and scratch.parent == out and scratch.name.startswith('.android-roots-') and root.name == 'product'
            and not env.get('S2A_VULKAN_PROFILE') and not env.get('S2A_CONSUME')
            and (root / 'romfs.std').is_file() and not (root / 'romfs').is_dir()
            and not (root / 'ui_overlay.tsv').exists() and not os.path.lexists(scratch / 'pack')):
        env.update(S2A_ANDROID_SCRATCH=str(scratch), S2A_PACK_PLAT='android')
        return scratch / 'pack'
    return stage / 'pack'


def package(root, out, engine=None, img_dir=None, consume=False):
    """engine：预编引擎目录（android/tools/engine_template.py 产出，随启动器发版提供），只取里面的 identity.json（通用 App 里直连编译器的构建身份，
    直连描述符绑它）；没给就导出已提交源码现算（开发树）。产出 <out>/android-delivery/：program/（改写模块，手机上落到版本目录 modules/）+
    pack/（版本目录根要的派生件与 index.tsv / manifest.json / game-build-artifact.json，加上只装游戏原始资源的 game.img，见 image_pack）。
    成品两件套（.s2arm + .img）由启动器作业层打（adapter.py）。
    img_dir：game.img 直接写进这个目录（可以在另一块挂载上，如手机媒体目录；交付 adapter.deliver 在那里同目录改名），不给就在 pack/ 里。
    consume：out 是用完即弃的出包工作目录（调用方声明，同 pack/img.py convert --consume）：写 game.img 时边写边腾产物根 / 解包 / pack/ 里的原始资源"""
    root, out = Path(root).resolve(), Path(out).resolve()
    engine = Path(engine).resolve() if engine else None
    delivery = out / DELIVERY
    if out == ROOT.resolve() or out.is_relative_to(ROOT.resolve()) or root == ROOT.resolve() or root.is_relative_to(ROOT.resolve()):
        raise ValueError('游戏输入和输出必须在源码仓库之外。')
    if not root.is_dir() or root == delivery or root in delivery.parents or delivery in root.parents:
        raise ValueError('刷新产物根与交付目录不可重叠。')
    if engine and not (engine / 'identity.json').is_file():
        raise ValueError(f'预编引擎目录缺 identity.json：{engine}')
    out.mkdir(mode=0o700, parents=True, exist_ok=True)
    env = build_environment(os.environ)
    py = sys.executable
    with (out / '.android-oneclick.lock').open('a') as lock:
        lock_exclusive(lock)
        with tempfile.TemporaryDirectory(prefix='.android-build-', dir=build_parent(out)) as build_tmp, \
             tempfile.TemporaryDirectory(prefix='.android-delivery-', dir=out) as output_tmp:
            build_source = Path(build_tmp) / 'src'
            if engine:
                tool = ROOT / 'android/tools'
            else:
                export_sources(build_source, env)
                tool = build_source / 'android/tools'
            stage = Path(output_tmp)
            make_env = dict(env, PYTHONUNBUFFERED='1')
            pack = stage / 'pack' if consume else temporary_pack(root, out, stage, make_env)
            steps = announce(root)
            # 一遍出包（12-05）：make_pack 只跑一遍（改写一遍、原始资源拷一遍、摘要算一遍），describe 从这份包算描述符
            #   （刚出好的包不再整读重算摘要），再由 make_pack --attach-graphics 挂上。描述符在 shaders/ 下、不进 gameContentRoot，
            #   与原先「带 --direct-graphics 再整包出一遍」逐字节相同（android/tests/direct_pack_test.py 一遍 / 两遍对拍）。
            vulkan, why_not = direct_vulkan_candidate(root, tool)
            vulkan_flag = ['--direct-vulkan'] if vulkan else []
            stamp = packed_by()   # 出包版本：出包与挂描述符同带（挂描述符时重写 artifact）
            packed_flags = [arg for key, flag in (('packed_by_version', '--packed-by-version'), ('packed_by_build', '--packed-by-build'))
                            if stamp.get(key) for arg in (flag, stamp[key])]
            if vulkan:
                print('Vulkan 类游戏：包里带 direct-vulkan.txt（AUTO 据此判直连）。')
            elif why_not and not why_not.startswith('ValueError: direct Vulkan requires Vulkan main imports'):
                print('🟡 不带 direct-vulkan.txt（' + why_not + '）：本包照旧走通用路径。')
            # make_pack 输出不缓冲（同 python -u）：android.log 逐行实时到达，看得出改写各轮、拷贝、摘要的先后与时刻（原先块缓冲，改写到出包十几行在结束时一起到）。
            #   用环境变量不加 -u：参数表不变（调用方与单测按参数位置认 make_pack 与包目录）
            subprocess.run([py, str(tool / 'make_pack.py'), str(pack), '--root', str(root), *vulkan_flag, *packed_flags],
                           env=make_env, check=True)
            steps.step()
            if engine:
                identity = engine / 'identity.json'   # 与通用 App 里的编译器同源（engine_template.py 同一次构建写出）
            else:
                backend = build_backend(env)
                builder = build_source / ('android/docker/build.sh' if backend == 'docker' else 'android/host/build.sh')
                # 描述符的翻译闭包取本源码树编译器的构建身份（与同一提交构建的通用 App 同源同配置）。
                subprocess.run(['bash', str(builder), '--direct-identity'], env=env, check=True)
                identity = build_source / 'build/android-direct/identity.json'
            steps.step()
            descriptor = stage / 'graphics.v1.json'
            subprocess.run([py, str(tool / 'direct_library.py'), 'describe', '--pack', str(pack), '--no-byte-check',
                            '--identity', str(identity), '--descriptor', str(descriptor)], env=env, check=True)
            steps.step()
            subprocess.run([py, str(tool / 'make_pack.py'), str(pack), '--attach-graphics', str(descriptor), *packed_flags],
                           env=dict(env, PYTHONUNBUFFERED='1'), check=True)
            descriptor.unlink()
            steps.step()
            modules = split_program(pack, stage / 'program')
            warm_seed(pack, root, tool)
            steps.step()
            # 离线 Vulkan 着色器包（target.json「shaders」，#1574）：包 manifest 绑定安装 revision 的
            #   内容根（index 去 modules/ 与 shaders/ 行），要等 make_pack 写出 index 才存在，只能放在出包期；
            #   抽取 / 程序表 / S2A.ShBake / attach_shaders 全是共享流水线现成的。没有真机导出的
            #   S2A_VULKAN_PROFILE 就不出包——host 不能猜设备能力，设备端按现行口径首遇现编兜底。
            shader_profile = os.environ.get('S2A_VULKAN_PROFILE')
            if shader_profile:
                bake_out = stage / 'shader-pack'
                bake_args = [py, str(tool / 'bake_shaders.py'), str(pack),
                             '--root', str(root), '--profile', shader_profile,
                             '--out', str(bake_out)]
                for ref in os.environ.get('S2A_VULKAN_REFS', '').split():
                    bake_args += ['--ref', ref]
                spirv_val = shutil.which('spirv-val', path=env.get('PATH', os.defpath))
                if spirv_val:
                    bake_args += ['--spirv-val', spirv_val]
                subprocess.run(bake_args, env=env, check=True)
                bake_summary = json.loads((bake_out / 'bake.json').read_text(encoding='utf-8'))
                if bake_summary.get('pack'):
                    # 把离线包挂进资源包：行追加进 index、manifest 绑定的是挂前的内容根（attach_shaders.py 自己核 contentRoot）
                    subprocess.run([py, str(tool / 'attach_shaders.py'), str(pack), str(bake_summary['pack'])], env=env, check=True)
                elif bake_summary.get('reason'):
                    print('🟡 ' + str(bake_summary['reason']) + '：没出旧式离线着色器包（#1574）；直连预编库由后面的直连库阶段另出，读数看 direct_lib.log。')
                shutil.rmtree(bake_out, ignore_errors=True)
            else:
                print('🟡 未提供 S2A_VULKAN_PROFILE（真机导出的 Vulkan 翻译 profile）：'
                      '没出旧式离线着色器包（#1574）；直连预编库由后面的直连库阶段另出，读数看 direct_lib.log。')
            # 游戏原始资源进 game.img（IMG v1，与 iOS 同一实现、同一字节布局）；派生件照旧按文件留在 pack/，index.tsv 按手机版本目录重写
            steps.step()
            image = Path(img_dir).resolve() / IMAGE if img_dir else None
            if image:
                image.parent.mkdir(parents=True, exist_ok=True)
            image_pack(load_img(), root, pack, modules, out=image, consume=consume, work=out)
            if pack != stage / 'pack':
                rename_dir(pack, stage / 'pack')   # IMG 已写完，交付目录布局不变
            steps.step()
            old = out / f'.{DELIVERY}.old'
            shutil.rmtree(old, ignore_errors=True)
            if delivery.exists():
                rename_dir(delivery, old)
            rename_dir(stage, delivery)   # 本轮刚写完 game.img 等整棵交付目录：同上，Windows 上被扫着的文件会让目录改名报 WinError 5
            shutil.rmtree(old, ignore_errors=True)
    return dict(program=str(delivery / 'program'), pack=str(delivery / 'pack'), img=str(image or delivery / 'pack' / IMAGE))


TARGET_JSON = Path(__file__).resolve().parent / 'target.json'


def direct_enabled(target_json=TARGET_JSON):
    """安卓抽取 + 直连库两段跑不跑：target.json 的 direct 阶段声明 enabled 不是 false 就跑；声明读不出也跑（缺省开）。
    Mac 刷新（pack/refresh.sh 安卓段，--direct-enabled）与 Windows 编排（pack/orch/oneclick_win.py android_direct）都问这一个函数"""
    try:
        doc = json.loads(Path(target_json).read_text(encoding='utf-8'))
        return next(s for s in doc['stages'] if s['id'] == 'direct').get('enabled') is not False
    except Exception:
        return True


def refresh_plan(platform, target_json=TARGET_JSON):
    """安卓刷新阶段清单（target.json「refresh」，唯一一处）里这一端要跑的 → [{id, group, fail, chain, windows}]，按组号排（同组保持清单顺序）。
    platform：bash（pack/refresh.sh）或 windows（pack/orch/oneclick_win.py）；platforms 缺省两端都跑。清单读不出抛错（出包停：不猜阶段）"""
    doc = json.loads(Path(target_json).read_text(encoding='utf-8'))
    rows = []
    for e in doc['refresh']['stages']:
        if platform not in e.get('platforms', ('bash', 'windows')):
            continue
        if not re.fullmatch(r'[a-z_]+', e['id']) or e['fail'] not in ('red', 'yellow') or type(e['group']) is not int:
            raise ValueError(f'target.json refresh 阶段写得不对：{e}')
        rows.append(dict(id=e['id'], group=e['group'], fail=e['fail'], chain=e.get('chain', ''), windows=e.get('windows', '')))
    return sorted(rows, key=lambda r: r['group'])


def main():
    if sys.argv[1:] == ['--direct-enabled']:   # pack/refresh.sh：打 run / skip
        print('run' if direct_enabled() else 'skip')
        return 0
    if sys.argv[1:2] == ['--refresh-plan'] and len(sys.argv) == 3:   # pack/refresh.sh：每行「组号 \t 阶段 \t 失败口径 \t 链名」
        for r in refresh_plan(sys.argv[2]):
            print(f"{r['group']}\t{r['id']}\t{r['fail']}\t{r['chain']}")
        return 0
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--engine', default=os.environ.get('S2A_ANDROID_ENGINE') or None,
                        help='预编引擎目录（engine_template.py 产出，取 identity.json）；缺省读 S2A_ANDROID_ENGINE，都没有就从已提交源码现算')
    parser.add_argument('--img-dir', help='game.img 直接写进这个目录（交付时同目录改名，不再拷）；缺省写在交付目录 pack/ 里')
    parser.add_argument('--consume', action='store_true', help='--out 是用完即弃的出包工作目录：写 game.img 时边写边腾原始资源（pack/img.py #746）')
    args = parser.parse_args()
    def interrupt(_signum, _frame):
        raise InterruptedError('安卓出包已取消。')
    signal.signal(signal.SIGTERM, interrupt)
    signal.signal(signal.SIGINT, interrupt)
    try:
        result = package(args.root, args.out, args.engine, args.img_dir, args.consume)
    except subprocess.CalledProcessError as error:
        print('【红】Android 构建步骤失败，退出码 ' + str(error.returncode), file=sys.stderr)
        return 1
    except (OSError, ValueError, KeyError) as error:
        print('【红】Android 出包失败：' + str(error), file=sys.stderr)
        return 1
    except Exception as error:   # pack/img.py 的 Red（写 IMG 失败）等：同样一行红字
        print(f'【红】Android 出包失败：{type(error).__name__}: {error}', file=sys.stderr)
        return 1
    print(json.dumps(result, ensure_ascii=False))
    return 0


if __name__ == '__main__':
    sys.exit(main())
