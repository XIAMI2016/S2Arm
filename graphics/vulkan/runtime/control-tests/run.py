#!/usr/bin/env python3
# 单跑约 90 秒；验收十连约 15 分钟（android/tests/gate_not_default.tsv），门禁只跑一次
# 门禁输入：compat/tree/src/Ryujinx.Graphics.Vulkan/ compat/tree/src/Ryujinx.Graphics.Gpu/ compat/tree/src/Ryujinx.Graphics.GAL/ compat/tree/src/Ryujinx.Graphics.Shader/ compat/tree/src/Ryujinx.Common/ compat/tree/src/Spv.Generator/ compat/tree/Directory.Packages.props compat/tree/global.json graphics/vulkan/harness_deps.py
"""Compile actual GPU sources and Runtime against controlled platform boundaries, offline."""
import argparse
import hashlib
import json
import os
import platform
from pathlib import Path
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
import harness_deps  # noqa: E402  不给依赖 / 输出目录时离线现编、建临时目录（graphics/vulkan/harness_deps.py）
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', '..', 'tools'))
import dotnet_timeout  # noqa: E402  # dotnet build-class time limits start once the same-tree C# lock is held

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--dotnet', type=Path)
parser.add_argument('--dependencies', type=Path)
parser.add_argument('--gpu-source', type=Path, default=Path(__file__).resolve().parents[4] / 'compat/tree/src/Ryujinx.Graphics.Gpu')
parser.add_argument('--output', type=Path)
parser.add_argument('--fifo-source', type=Path)
parser.add_argument('--admission-probe', action='store_true', help='Instrument the accepted/pre-publication boundary only in the isolated copy')
parser.add_argument('--runtime-source', type=Path, default=Path(__file__).resolve().parents[1] / 'AndroidVulkanRuntime.cs')
args = harness_deps.complete(parser.parse_args(), 'dependencies', 'output', 'control')
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=False)
src = out / 'gpu-source'
shutil.copytree(args.gpu_source, src, ignore=shutil.ignore_patterns('bin', 'obj'))
if args.fifo_source:
    shutil.copy2(args.fifo_source, src / 'Engine/GPFifo/GPFifoDevice.cs')
shutil.copy2(args.runtime_source, out / 'AndroidVulkanRuntime.cs')
if args.admission_probe:
    runtime = out / 'AndroidVulkanRuntime.cs'
    source = runtime.read_text()
    marker = '            change = new BackingChange {'
    if source.count(marker) != 1:
        raise SystemExit('Admission boundary changed; inspect before probing.')
    source = source.replace(marker, '            RuntimeChecks.AdmissionProbe(); // isolated test-only scheduling probe\n' + marker)
    runtime.write_text(source)

(out / 'input-sha256.json').write_text(json.dumps({str(p.relative_to(out)): hashlib.sha256(p.read_bytes()).hexdigest()
    for p in sorted(out.rglob('*.cs'))}, indent=2) + '\n')
config = out / 'NuGet.Config'
config.write_text('<configuration><packageSources><clear /></packageSources></configuration>')
project = ET.Element('Project', Sdk='Microsoft.NET.Sdk')
props = ET.SubElement(project, 'PropertyGroup')
for name, value in {'TargetFramework': 'net10.0', 'AssemblyName': 'Ryujinx.Graphics.Gpu',
                    'AllowUnsafeBlocks': 'true', 'LangVersion': 'preview', 'EnableDefaultCompileItems': 'false'}.items():
    ET.SubElement(props, name).text = value
items = ET.SubElement(project, 'ItemGroup')
ET.SubElement(items, 'Compile', Include=str(src / '**/*.cs'))
for name in ['Ryujinx.Cpu', 'Ryujinx.Graphics.Device', 'Ryujinx.Graphics.GAL', 'Ryujinx.Common',
             'Ryujinx.Graphics.Texture', 'Ryujinx.Graphics.Shader', 'Ryujinx.Memory',
             'Microsoft.IO.RecyclableMemoryStream', 'Ryujinx.Graphics.Vulkan']:
    dep = args.dependencies / (name + '.dll')
    if not dep.is_file():
        raise SystemExit('Missing actual dependency: ' + str(dep))
    ET.SubElement(items, 'Reference', Include=str(dep))
producer = out / 'Gpu.csproj'
ET.ElementTree(project).write(producer, encoding='unicode')

def run(command, log, env=None):
    with (out / log).open('w') as stream:
        result = subprocess.run([str(arg) for arg in command], stdout=stream, stderr=subprocess.STDOUT, **dotnet_timeout.kw(command, 150, env))
    if result.returncode:
        print((out / log).read_text())
        raise SystemExit(result.returncode)

run([args.dotnet, 'build', producer, '--configfile', config, '-v:q'], 'gpu-build.log')
gpu = out / 'bin/Debug/net10.0/Ryujinx.Graphics.Gpu.dll'
run([args.dotnet, 'build', Path(__file__).with_name('Control.Tests.csproj'), '--configfile', config, '-v:q',
     '-p:ArtifactsPath=' + str(out / 'tests'), '-p:GpuAssembly=' + str(gpu),
     '-p:RuntimeSource=' + str(out / 'AndroidVulkanRuntime.cs'), '-p:Dependencies=' + str(args.dependencies)], 'consumer-build.log')
# Build the complete production lease and native authority for managed contract tests.
libdir = out / 'native'; libdir.mkdir()
suffix = '.dylib' if platform.system() == 'Darwin' else '.so'
native = Path(__file__).resolve().parents[4] / 'android/native'
run([os.environ.get('CC', 'cc'), '-shared', '-fPIC', '-pthread', '-std=gnu11',
     '-I' + str(native), Path(__file__).with_name('backing_test.c'),
     '-o', libdir / ('libs2a_backing_test' + suffix)], 'native-build.log')
run([os.environ.get('CC', 'cc'), '-shared', '-fPIC', Path(__file__).with_name('capacity_stub.c'),
     '-o', libdir / ('libs2arm_android' + suffix)], 'capacity-stub-build.log')
test_inputs = list(Path(__file__).parent.glob('*.cs')) + [Path(__file__).with_name('backing_test.c'), Path(__file__).with_name('capacity_stub.c'),
    native/'wsi_lease.c', native/'wsi_lease.h', native/'backing_wait.h',
    native.parent/'core-link/runtime-tests/writers-gate/backing_test.h']
(out/'test-input-sha256.json').write_text(json.dumps({str(p.resolve()):hashlib.sha256(p.read_bytes()).hexdigest() for p in test_inputs},indent=2)+'\n')
for key in ['LD_LIBRARY_PATH', 'DYLD_LIBRARY_PATH']:
    os.environ[key] = str(libdir) + (':' + os.environ[key] if os.environ.get(key) else '')
run([args.dotnet, out / 'tests/bin/Control.Tests/debug/Control.Tests.dll'], 'test.log',
    dict(os.environ, S2A_TEST_ADMISSION_PROBE='1') if args.admission_probe else None)
print((out / 'test.log').read_text(), end='')
# 12-15 门禁洞：退出 0 还要见到测试程序自己的两行 PASS（单线程部分 + 拆线程部分，各自断言数 > 0）；0 用例 / Main 前退出原先判过
if not args.admission_probe:
    import re
    log = (out / 'test.log').read_text()
    if not (re.search(r'^PASS: [1-9][0-9]* production Runtime backing handshake assertions', log, re.M)
            and re.search(r'^PASS: [1-9][0-9]* threaded-renderer assertions', log, re.M)):
        print('【红】Control.Tests 退出 0 但没有两行收尾 PASS（production Runtime backing handshake / threaded-renderer）——用例没跑到或提前退出')
        raise SystemExit(1)
