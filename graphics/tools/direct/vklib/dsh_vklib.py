#!/usr/bin/env python3
# 出包 Vulkan 库工具 dsh_vklib 的启动器（#783 接线，取法同 translator/dsh_batch.py）：
#   发版（启动器给 S2A_PREBUILT_TOOLS）用随包预编的 NativeAOT 单文件 <S2A_PREBUILT_TOOLS>/dsh_vklib/dsh_vklib[.exe]，按 App 内源码摘要相同才用（同 dsh_batch.prebuilt）；
#     给了 S2A_PREBUILT_TOOLS 却没有摘要相同的内置件 = App 装坏了：报红要重装，不现编（玩家机没有 .NET SDK；同 dsh_batch 口径）。
#     12-04 起随包（Windows launchers/windows/bundle_prepare_win.py、Mac launchers/macos/bundle_engine.py）：原先只预编 dsh_batch，
#     玩家 Windows 机出安卓包时这里要 bash + .NET SDK 现编，必失败、安卓包从来不带直连库。
#   开发机（没给 S2A_PREBUILT_TOOLS）：从仓库源码按需编 S2A.DshVkLib 到 <仓库>/build/dsh_vklib（dotnet 增量编）。dotnet：类 Unix 用安卓构建同一份 SDK
#     （android/cs/build.sh --print-dotnet：S2A_ANDROID_DOTNET → 私有固定 SDK），Windows 用本机 dotnet（DOTNET / PATH；build.sh 不支持 Windows 宿主）。
#   拿 dsh_batch 同一把锁 build/dsh_batch/.lock（两边都编 S2A.Dsh 工程、共用它的 obj/）；锁用 translator/xlock（Mac / Linux flock、Windows msvcrt）。
#   python3 dsh_vklib.py fp                       → 打印 Vulkan 侧指纹的源码部分 VkFp.V（pack/stage_direct.sh 安卓目标进键）：内置件在用时读发版写下的 .vkfpv，
#                                                    开发机 dotnet msbuild -t:VkFpPrint（只求值不编）
#   python3 dsh_vklib.py build <dsh_vklib 参数…>  → 取到可执行的 dsh_vklib 再以这些参数执行（--pkg / --profile / --out / --dsx / [--work]）
#   python3 dsh_vklib.py --src-digest             → 本工程按内容的摘要（发版写内置件 .src_digest，dsh_batch.src_digest 同一函数）
# 本文件在 vklib/ 下，改它 VkFp 就变（VkFp.targets 收 vklib/ 全部文件）。
import os, re, shutil, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__)); ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..', '..'))
PROJ = os.path.join(HERE, 'S2A.DshVkLib.csproj'); OUT = os.path.join(ROOT, 'build', 'dsh_vklib')
LOCK = os.path.join(ROOT, 'build', 'dsh_batch', '.lock')
sys.path.insert(0, os.path.join(ROOT, 'translator'))
import xlock   # noqa: E402  跨平台文件锁
import dsh_batch   # noqa: E402  src_digest：工程按内容的摘要（同一函数，不另写一份）
NAMES = ('dsh_vklib.exe', 'dsh_vklib')


def red(msg):
    sys.exit('[RED] ' + msg)


def src_digest():
    return dsh_batch.src_digest(PROJ)


def prebuilt():
    """随包内置件 → (可执行文件, 目录)；没给 S2A_PREBUILT_TOOLS / 摘要不同 / 文件缺 → None"""
    d = os.environ.get('S2A_PREBUILT_TOOLS')
    if not d: return None
    p = os.path.join(d, 'dsh_vklib')
    try: same = open(os.path.join(p, '.src_digest'), encoding='utf-8').read().strip() == src_digest()
    except OSError: return None
    if not same: return None
    exe = next((os.path.join(p, n) for n in NAMES if os.path.isfile(os.path.join(p, n))), None)
    return (exe, p) if exe else None


def need_prebuilt():
    """发版（给了 S2A_PREBUILT_TOOLS）一定要内置件：没有就报红要重装，不退回现编（玩家机没有 .NET SDK，现编只会在更深处失败）"""
    pb = prebuilt()
    if pb is None and os.environ.get('S2A_PREBUILT_TOOLS'):
        red('App 内置的 Vulkan 库工具（Prepare/dsh_vklib）缺失或与引擎源码不符：请重新安装完整的 S2Arm（开发机要用本树源码现编就 unset S2A_PREBUILT_TOOLS）')
    return pb


def dotnet():
    if os.name == 'nt':   # android/cs/build.sh 不支持 Windows 宿主：用本机 dotnet（开发机 / 发版机有 SDK）
        dn = os.environ.get('DOTNET') or shutil.which('dotnet')
        if not dn: red('no dotnet on PATH (DOTNET=…): building dsh_vklib from source needs the .NET SDK')
    else:
        r = subprocess.run(['bash', os.path.join(ROOT, 'android', 'cs', 'build.sh'), '--print-dotnet'], capture_output=True, text=True)
        out = r.stdout.strip().splitlines()
        if r.returncode or not out or not os.access(out[-1], os.X_OK):
            red('no .NET SDK from the Android build (android/cs/build.sh --print-dotnet): ' + (r.stdout + r.stderr).strip()[-400:])
        dn = out[-1]
    os.environ.update(DOTNET_CLI_TELEMETRY_OPTOUT='1', DOTNET_NOLOGO='1', DOTNET_SYSTEM_GLOBALIZATION_INVARIANT='1')   # 同 build.sh：安卓构建镜像没有 ICU
    return dn


def fp_source(dotnet_exe=None):
    """VkFp.V 从源码现算（dotnet msbuild -t:VkFpPrint，只求值不编）：开发机与发版打包用。
    dotnet_exe：发版打包已有一份在用 SDK 时传进来（Linux 发版容器里编预编件那份），不另走安卓构建的钉版引导。只求值，不产生产物。"""
    r = subprocess.run([dotnet_exe or dotnet(), 'msbuild', PROJ, '-t:VkFpPrint', '-nologo'], capture_output=True, text=True)
    m = re.search(r'^\s*VKFP=([0-9a-f]{16})\s*$', r.stdout, re.M)
    if r.returncode or not m: red('VkFpPrint gave no fingerprint: ' + (r.stdout + r.stderr).strip()[-400:])
    return m.group(1)


def fp():
    pb = need_prebuilt()
    if pb:
        try: v = open(os.path.join(pb[1], '.vkfpv'), encoding='utf-8').read().strip()
        except OSError: v = ''
        if not re.fullmatch(r'[0-9a-f]{16}', v): red('App 内置的 Vulkan 库工具缺 .vkfpv（发版没写全）：请重新安装完整的 S2Arm')
        return v
    return fp_source()


def build():
    pb = need_prebuilt()
    if pb: return [pb[0]]
    dn = dotnet(); os.makedirs(os.path.dirname(LOCK), exist_ok=True)
    with xlock.held(LOCK):
        r = subprocess.run([dn, 'build', PROJ, '-c', 'Release', '-o', OUT, '-nodeReuse:false', '-v', 'q', '-p:UseSharedCompilation=false'], capture_output=True, text=True)
    if r.returncode: red('dsh_vklib does not build: ' + dsh_batch.build_fail_line(r.stdout + r.stderr))
    return [dn, os.path.join(OUT, 'dsh_vklib.dll')]


if __name__ == '__main__':
    if sys.argv[1:] == ['fp']:
        print(fp())
    elif sys.argv[1:] == ['--src-digest']:
        print(src_digest())
    elif sys.argv[1:2] == ['build']:
        cmd = build() + sys.argv[2:]
        sys.exit(subprocess.run(cmd).returncode)   # 不用 execv：Windows 的 execv 是新起进程、本进程先退，调用方拿不到退出码（同 dsh_batch.py）
    else:
        sys.exit('usage: dsh_vklib.py fp | build <dsh_vklib args…> | --src-digest')
