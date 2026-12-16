#!/usr/bin/env python3
"""契约：凡 NativeAOT 发布（PublishAot=true）、把服务层 S2A.Services 作为导出入口（UnmanagedEntryPointsAssembly，即承载金手指的进程镜像）的工程，都要带 services/aot/rd.xml（RdXmlFile）。
rd.xml 点名金手指编译器（Ryujinx.HLE.HOS.Tamper，InstructionHelper.Create 按宽度 MakeGenericType）现造的泛型实例；
AOT 只生成编译期见过的组合，漏带这份就在真机编金手指时报 missing native code（#3025：安卓工程漏了这一行，金手指全部「指令有误」）。
期望手写：仓库里引用 S2A.Services 的 AOT 工程（iOS services/aot、安卓 android/cs/aot、鸿蒙 ohos/cs）每一个都有一条 RdXmlFile 指向 services/aot/rd.xml。"""
import pathlib, re, sys
root = pathlib.Path(__file__).resolve().parents[1]
rd = (root / 'services/aot/rd.xml').resolve()
bad, seen = [], []
for p in sorted(root.rglob('*.csproj')):
    if any(part in ('build', 'bin', 'obj', 'node_modules') for part in p.parts): continue
    s = p.read_text(encoding='utf-8', errors='replace')
    if not re.search(r'<PublishAot>\s*true\s*</PublishAot>', s) or not re.search(r'<UnmanagedEntryPointsAssembly\s+Include="S2A\.Services"', s): continue
    seen.append(str(p.relative_to(root)))
    ok = False
    for inc in re.findall(r'<RdXmlFile\s+Include="([^"]+)"', s):
        cand = inc.replace('$(RepoRoot)', str(root) + '/').replace('$(MSBuildThisFileDirectory)', str(p.parent) + '/')
        q = pathlib.Path(cand) if pathlib.Path(cand).is_absolute() else p.parent / cand
        if q.resolve() == rd: ok = True
    if not ok: bad.append(str(p.relative_to(root)))
print('导出服务层的 AOT 工程：' + '、'.join(seen))
if len(seen) < 3: print('【红】找到的工程不足 3 个（iOS / 安卓 / 鸿蒙），扫描口径坏了'); sys.exit(1)
if bad: print('【红】没带 services/aot/rd.xml：' + '、'.join(bad)); sys.exit(1)
print(f'PASS: {len(seen)} 个导出服务层的 AOT 工程都带金手指泛型指令 rd.xml')
