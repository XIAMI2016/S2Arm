#!/usr/bin/env python3
"""Vulkan 受控宿主回归（graphics/vulkan/runtime/*-tests/run.py、graphics/vulkan/wsi/tests/*.py）共用的依赖准备：调用方没给预构建 DLL 目录时，
用仓库里的工程离线现编一份（12-09：这些回归原先都要手传 --deps，门禁机没有固定的依赖目录，只能手动跑、没有门禁）。

  现编：compat/tree/src/Ryujinx.Graphics.Vulkan + Ryujinx.Graphics.Gpu + services/S2A.Services 三个工程（各回归要的 Common / GAL / Shader / Spv.Generator / Silk.NET.* /
    Gommon / Cpu / Device / Texture / Memory / RecyclableMemoryStream / HLE / S2A.* 全在这三个工程的引用闭包里）合编进 <仓库根>/build/<名>/，
    编出的 DLL 平铺到 build/<名>/deps。SDK 按 compat/tree/global.json 定（在 compat/tree 下起 dotnet）；包源清空、只用本机 NuGet 缓存，不联网。
  环境缺件（没有 dotnet、离线缓存没有要的包）→ 打一行「环境未就绪：缺 X」退 75（门禁记没跑，不记红）；源码编不过 → 打编译错误退 1（红）。
用法：python3 graphics/vulkan/harness_deps.py <名>   （打出 deps 目录）；各回归 import 后调 dotnet() / deps()。
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools'))
import dotnet_timeout  # noqa: E402  # dotnet build-class time limits start once the same-tree C# lock is held

REPO = Path(__file__).resolve().parents[2]
PROJECTS = ('compat/tree/src/Ryujinx.Graphics.Vulkan/Ryujinx.Graphics.Vulkan.csproj',
            'compat/tree/src/Ryujinx.Graphics.Gpu/Ryujinx.Graphics.Gpu.csproj',
            'services/S2A.Services/S2A.Services.csproj')   # control-tests 的 Control.Tests.csproj 在给定依赖目录时要 S2A.* / Ryujinx.HLE（无参时它直接引这个工程）
NO_SOURCES = '<configuration><packageSources><clear /></packageSources></configuration>\n'


def not_ready(what):
    print(f'环境未就绪：缺 {what}', flush=True)
    sys.exit(75)


def dotnet(given=None):
    """调用方给的 > 环境 DOTNET > ~/.dotnet/dotnet > PATH 上的 dotnet；都没有 = 环境未就绪"""
    for c in (given, os.environ.get('DOTNET'), Path.home() / '.dotnet/dotnet', shutil.which('dotnet')):
        if c and Path(c).is_file() and os.access(c, os.X_OK):
            return Path(c).resolve()
    not_ready('dotnet SDK（~/.dotnet/dotnet 或 PATH 上的 dotnet）')


def deps(name, dn=None):
    """离线现编三个工程，返回平铺 DLL 的 build/<名>/deps"""
    dn = dotnet(dn)
    base = REPO / 'build' / name
    out = base / 'deps'
    base.mkdir(parents=True, exist_ok=True)
    (base / 'NuGet.Config').write_text(NO_SOURCES)
    sln = base / 'deps.slnx'
    sln.write_text('<Solution>\n' + ''.join(f'  <Project Path="{REPO / p}" />\n' for p in PROJECTS) + '</Solution>\n')
    cmd = [str(dn), 'build', str(sln), '-c', 'Release', '--artifacts-path', str(base / 'artifacts'), '-nologo', '-v', 'q',
           '-p:RestoreConfigFile=' + str(base / 'NuGet.Config'), '-p:NuGetAudit=false', '-p:GeneratePackageOnBuild=false',
           '-p:CopyLocalLockFileAssemblies=true']   # 库工程缺省不把包里的 DLL 拷进输出（Silk.NET.* / Gommon / RecyclableMemoryStream 各回归都要）
    env = dict(os.environ, MSBUILDDISABLENODEREUSE='1', DOTNET_CLI_TELEMETRY_OPTOUT='1', DOTNET_NOLOGO='1')
    try:
        r = subprocess.run(cmd, cwd=REPO / 'compat/tree', capture_output=True, text=True, stdin=subprocess.DEVNULL, **dotnet_timeout.kw(cmd, 900, env))
    except subprocess.TimeoutExpired:
        print(f'依赖现编超时（900 秒）：{" ".join(cmd)}', flush=True)
        sys.exit(1)
    log = r.stdout + r.stderr
    (base / 'build.log').write_text(log)
    missing = sorted(set(re.findall(r'error NU110[1-3]: [^\n]*?(?:package|包) ?\'?([\w.]+)', log)))
    if r.returncode and (missing or re.search(r'error NU1301|A compatible \.NET SDK was not found|requested SDK version', log)):
        not_ready('NuGet 离线缓存里的包 ' + ' '.join(missing) if missing else
                  'compat/tree/global.json 指定的 .NET SDK 或 NuGet 离线缓存（见 ' + str(base / 'build.log') + '）')
    if r.returncode:
        errs = sorted(set(re.findall(r'[^\s]+\.cs\(\d+,\d+\): error \w+: [^\[\n]+', log)))
        print(f'依赖现编失败（rc={r.returncode}，源码编不过，不是环境问题）：' + ('；'.join(errs[:3]) or log[-600:]), flush=True)
        sys.exit(1)
    if out.exists():
        shutil.rmtree(out)
    out.mkdir()
    n = 0
    for b in sorted((base / 'artifacts' / 'bin').glob('*/release')):
        for dll in b.glob('*.dll'):
            if not (out / dll.name).exists():
                shutil.copyfile(dll, out / dll.name)
                n += 1
    if not n:
        print(f'依赖现编报通过，却在 {base / "artifacts/bin"} 下没找到 DLL', flush=True)
        sys.exit(1)
    return out


def complete(a, dep_attr, out_attr, name, dotnet_attr='dotnet', dotnet_type=Path):
    """各回归 parse_args 之后调：没给 dotnet 就按 dotnet() 找；没给依赖目录就离线现编（build/vulkan_harness_deps，各回归共用一份）；
    没给输出目录就在仓库外新建临时目录（各回归要求输出不在源码 / 依赖树里、且事先不存在）。dotnet_type：该回归 --dotnet 的类型（str 的会把命令行写进 JSON）"""
    if getattr(a, dotnet_attr) is None:
        setattr(a, dotnet_attr, dotnet_type(dotnet()))
    if dep_attr and getattr(a, dep_attr) is None:
        setattr(a, dep_attr, deps('vulkan_harness_deps', getattr(a, dotnet_attr)))
    elif dep_attr:
        setattr(a, dep_attr, Path(getattr(a, dep_attr)).resolve())   # 各回归把依赖路径写进生成的工程，相对路径在别的目录下解析不到
    if getattr(a, out_attr) is None:
        setattr(a, out_attr, Path(tempfile.mkdtemp(prefix=f's2a-{name}-')) / 'out')
    return a


if __name__ == '__main__':
    print(deps(sys.argv[1] if len(sys.argv) > 1 else 'vulkan_harness_deps'))
