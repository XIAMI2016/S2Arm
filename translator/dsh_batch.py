#!/usr/bin/env python3
# 出包每键改写的 C# 常驻批量进程（graphics/tools/direct/dsh/batch，S2A.Dsh；11-01 dsh 收敛到 C#）：从仓库源码按需编到 <仓库>/build/dsh_batch（dotnet 增量编，文件锁），
#   给出调用命令与工具指纹（翻译器指纹 xfp = S2A.Dsh 全部源码 + Ryujinx 着色器翻译器逐文件摘要，加批量进程自己的源码摘要；进 dmsh_build.py 每支着色器的缓存键）。
#   get() 先看环境变量 DSH_BATCH_CMD / DSH_BATCH_FP：dmsh_par.py 在父进程编一次、交给各分片，分片不再各自 dotnet build（18 片排队增量编要一两分钟）
import hashlib, json, os, re, shutil, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import xlock   # 跨平台文件锁（Windows 出包机，#1100 W6）
DSH = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '../graphics/tools/direct/dsh'))
OUT = os.path.normpath(os.path.join(DSH, '../../../../build/dsh_batch'))


REPO = os.path.normpath(os.path.join(DSH, '../../../..'))
PROPS = {'Nx': os.path.join(REPO, 'graphics/nvn') + '/', 'Ryu': os.path.join(REPO, 'compat/tree/src') + '/'}   # S2A.Dsh.csproj 里路径用到的两个属性（同值）


def src_files(proj):   # src_digest 读的文件集（手机出包子集清单 pack/onphone/subset_manifest.py 按它收，同一个函数，新加的源文件不会漏）
    # 工程按内容的摘要：ProjectReference 闭包里每个工程目录的全部文件（除 bin / obj / __pycache__ 与 .pyc / 点文件）+ 工程目录外单列的 Compile / DshXfpInput 文件 + 上层 Directory.Build.props
    #   重编按它判、不信时间戳（11-02 gate-host 时钟被手设慢 16 小时：旧 obj 时间戳落在将来，dotnet 增量把新源码当成旧的不重编，nxgal_fp_test 跑到旧 dll）
    #   __pycache__ / .pyc 不是源码：12-04 0.7.0 候选 Mac App 里 vklib/ 下有发版时 import dsh_vklib 顺手生成的 .pyc，摘要收进去后与写进内置件的 .src_digest
    #   对不上，玩家机判「内置 dsh_vklib 不符」、安卓包不带直连库；玩家机上任何不带 -B 的 python 一跑也会同样生出 .pyc
    seen, files, todo = set(), set(), [os.path.normpath(proj)]
    while todo:
        p = todo.pop(); d = os.path.dirname(p)
        if p in seen: continue
        seen.add(p)
        for top, dirs, names in os.walk(d):
            dirs[:] = [x for x in dirs if x not in ('bin', 'obj', '__pycache__') and not x.startswith('.')]
            files.update(os.path.join(top, n) for n in names if not n.startswith('.') and not n.endswith('.pyc'))
        up = d
        while up.startswith(REPO) and up != REPO:
            up = os.path.dirname(up); b = os.path.join(up, 'Directory.Build.props')
            if os.path.isfile(b): files.add(b)
        text = open(p, encoding='utf-8').read()
        for v in re.findall(r'>(\$\((?:Nx|Ryu)\)[^<;*]+)</', text):   # 属性值里单列的文件（如 DshChainHeader = dmsh_chain.h，生成 DshChain.g.cs 时读）
            f = os.path.normpath(re.sub(r'\$\((\w+)\)', lambda m: PROPS[m.group(1)], v))
            if os.path.isfile(f): files.add(f)
        for kind, inc in re.findall(r'<(ProjectReference|Compile|DshXfpInput)\s+Include="([^"]+)"', text):
            for one in inc.split(';'):
                one = re.sub(r'\$\((\w+)\)', lambda m: PROPS.get(m.group(1), m.group(0)), one).replace('\\', '/')
                if '*' in one or '$(' in one or '@(' in one: continue   # 通配的都在已整目录收的工程目录里
                f = os.path.normpath(os.path.join(d, one))
                # 设备端出包环境不带 compat（裁剪），闭包里缺的工程跳过——环境包里的 .src_digest
                #   由 android/builder/prebuilt_vklib.sh 按同一裁剪集、同一函数算出，两边文件集相同才相等；桌面树工程都在，结果不变
                if kind == 'ProjectReference' and os.path.isfile(f): todo.append(f)
                elif os.path.isfile(f): files.add(f)
    return files


def src_digest(proj):
    h = hashlib.sha256()
    for f in sorted(src_files(proj)):
        h.update(os.path.relpath(f, REPO).encode() + b'\0' + hashlib.sha256(open(f, 'rb').read()).digest())
    return h.hexdigest()


def _dotnet():  # 本机的 dotnet 命令（源码树现编用；发版件是原生单文件、不经它）
    return os.environ.get("DOTNET") or (
        os.path.expanduser("~/.dotnet/dotnet")
        if os.path.exists(os.path.expanduser("~/.dotnet/dotnet"))
        else shutil.which("dotnet")
    )


INPROC = 'in-process'   # 手机（App 内出包）：预编的 dsh_batch 就是 App 里的进程内库 s2a_nx_unpack（导出 s2a_dsh_build_main），没有可执行文件可起


def _prebuilt_dir():   # 预编件记录目录 <S2A_PREBUILT_TOOLS>/dsh_batch（Mac / Windows 发版：内置程序旁写 .src_digest / .xfp；手机：随件记录）
    d = os.environ.get('S2A_PREBUILT_TOOLS')
    return os.path.join(d, 'dsh_batch') if d else None


_CHECK_CACHE: dict = {}   # S2A_PREBUILT_TOOLS 值 → check_prebuilt_digest 结果；整个进程只算一次摘要

def check_prebuilt_digest():
    """开头预检：<S2A_PREBUILT_TOOLS>/dsh_batch/.src_digest 是否与本树摘要一致。
    按 S2A_PREBUILT_TOOLS 值缓存，整个进程只算一次；后续 prebuilt() / prebuilt_xfp() 隐式享用同一份已验摘要。
    返回 dict:
      ok(bool)、kind('ok'|'missing'|'mismatch')、
      computed(str 64 字符摘要)、recorded(str|None)、prebuilt_dir(str|None)。
    S2A_PREBUILT_TOOLS 未设时 ok=True、kind='ok'、其余 None。
    """
    pb = os.environ.get('S2A_PREBUILT_TOOLS')
    if not pb:
        return {'ok': True, 'kind': 'ok', 'computed': None, 'recorded': None, 'prebuilt_dir': None}
    if pb in _CHECK_CACHE:
        return _CHECK_CACHE[pb]
    p = _prebuilt_dir()   # <S2A_PREBUILT_TOOLS>/dsh_batch
    computed = src_digest(os.path.join(DSH, 'batch', 'dsh_batch.csproj'))
    stamp = os.path.join(p, '.src_digest')
    try:
        recorded = open(stamp).read().strip()
    except OSError:
        r = {'ok': False, 'kind': 'missing', 'computed': computed, 'recorded': None, 'prebuilt_dir': p}
        _CHECK_CACHE[pb] = r; return r
    if recorded != computed:
        r = {'ok': False, 'kind': 'mismatch', 'computed': computed, 'recorded': recorded, 'prebuilt_dir': p}
        _CHECK_CACHE[pb] = r; return r
    r = {'ok': True, 'kind': 'ok', 'computed': computed, 'recorded': recorded, 'prebuilt_dir': p}
    _CHECK_CACHE[pb] = r; return r


def prebuilt(
    dg,
):  # 启动器内置的一份（launchers/macos/bundle_engine.py 发版时编进 <App>/…/Binaries/Prepare/dsh_batch，并写下按 App 内源码算的摘要）：摘要相同才用，不同（源码被改过）不用。
    #   → 内置件程序的路径：Mac / Windows 发版都是 NativeAOT 单文件（直接执行、不要 .NET 运行时；Windows 是 dsh_batch.exe，launchers/windows/bundle_prepare_win.py）
    #   手机：同一份摘要判据，只是那份预编件是进程内库（见 INPROC）。
    #   摘要判据只走 check_prebuilt_digest（唯一的判断处）：这里读它的缓存结果，不自己重读 .src_digest。
    p = _prebuilt_dir()
    if not p: return None
    if dg is None: return None   # 防御：没给摘要就没得比（调用方都给 src_digest() 的结果或 None）
    c = check_prebuilt_digest()   # 结果按 S2A_PREBUILT_TOOLS 缓存，整进程只算一次
    if c['kind'] != 'ok' or c['computed'] != dg:   # 摘要不符 / 记录不在 / 与调用方给的摘要不同 → 都不用内置件
        return None
    if os.environ.get('S2A_ONPHONE_INPROC') == '1':
        return INPROC
    for name in ("dsh_batch.exe", "dsh_batch"):
        f = os.path.join(p, name)
        if os.path.isfile(f):
            return f
    return None


def prebuilt_xfp():  # 启动器内置的 dsh_batch 在用（与 prebuilt() 同一判据：App 内源码摘要相同）时，发版按 App 内源码算好的翻译器指纹（bundle_engine.py 写的 .xfp，
    #   dmsh_chain.py --xfp 现算，非内置程序自报）；不在用 / 没记 → None。dmsh_chain.tree_xfp 用它：玩家机不带 .NET（预编件全为原生单文件）、没有 SDK，
    #   dotnet msbuild 展不开 DshXfpInput 清单（11-06 直连库印章核对）；源码树里内置件不在用时 build() 本就要 SDK 现编，照常现算。
    #   摘要判据只经 prebuilt()（它读 check_prebuilt_digest 的缓存），这里不再独立算 src_digest。
    if not os.environ.get("S2A_PREBUILT_TOOLS"):
        return None
    # 只问「内置件在不在用」：直接读缓存结果，不再单独算摘要
    c = check_prebuilt_digest()
    if c['kind'] != 'ok':
        return None
    try:
        x = open(os.path.join(_prebuilt_dir(), ".xfp")).read().strip()
    except OSError:
        return None
    return x if re.fullmatch(r"[0-9a-f]{16}", x) else None


_BUILD_ERR = re.compile(r'^\s*(?P<src>.*?)\s*:\s*(?P<err>(?:fatal )?error [A-Z]{2,}\d+:.*?)(?:\s+\[[^\]]*\])?\s*$')


def build_fail_line(text, n=4):
    """dotnet build 失败输出 → 一行原因（12-25 direct_profile_test：报红只截末尾 800 字、再被取最后一行，NU1301 原文丢了，只剩「Time Elapsed」）。
    取 MSBuild / NuGet / 编译器的「error XX1234:」行，源文件只留文件名（玩家诊断脱敏会把路径一直抹到行尾）、去掉行尾「[工程路径]」与重复（失败汇总会再列一遍），
    至多 n 条、行间「 ⏎ 」；一条都没有 → 原样末尾 800 字压成一行"""
    seen, out = set(), []
    for l in (text or '').splitlines():
        m = _BUILD_ERR.match(l)
        if not m: continue
        src = os.path.basename(m['src'].replace('\\', '/'))
        err = re.sub(r'(error [A-Z]{2,}\d+:)\s+', r'\1 ', m['err'].strip())
        x = f'{src}: {err}' if src else err
        if x not in seen: seen.add(x); out.append(x)
    if out: return ' ⏎ '.join(out[:n]) + (f' ⏎ …另 {len(out) - n} 条' if len(out) > n else '')
    return ' ⏎ '.join(l.strip() for l in (text or '').strip()[-800:].splitlines() if l.strip())


def build():
    proj = os.path.join(DSH, "batch", "dsh_batch.csproj")
    dg = src_digest(proj)
    out = prebuilt(
        dg
    )  # 11-06 维护者「玩家体验至上」：玩家首次出包不再现编（Spare-host 约 25 秒 CPU）
    if out == INPROC:   # 手机：预编件是进程内库，没有命令行可起（调用方应经 pack/onphone/shader_build.py 的 Runner）
        sys.exit("[RED] 手机出包里 dsh_batch 是进程内库（s2a_nx_unpack 的 s2a_dsh_build_main），起不了命令行：改经 pack/onphone/shader_build.py 调用")
    if out is None:
        if os.environ.get("S2A_PREBUILT_TOOLS"):
            # App 里摘要不符 / 预编件缺 = App 装坏了（engine.json 逐文件封存的快照与预编件本是一对）：玩家机不现编、也没有 SDK（同 services/prebuilt_lib.sh 的口径），报重新安装
            sys.exit(
                "[RED] App 内置的直连批量进程（Prepare/dsh_batch）缺失或与引擎源码不符：请重新安装完整的 S2Arm（开发机要用本树源码现编就 unset S2A_PREBUILT_TOOLS）"
            )
        dn = _dotnet()
        if not dn:
            sys.exit(
                "[RED] no dotnet (DOTNET=…): the per-key rewrite is the C# S2A.Dsh batch process"
            )
        out = OUT; os.makedirs(OUT, exist_ok=True); stamp = os.path.join(OUT, '.src_digest')
        with xlock.held(os.path.join(OUT, '.lock')):   # 单测编 dsh_cmp（graphics/tools/direct/tests/dshfn.py）拿同一把锁：两边都编 S2A.Dsh 工程、共用它的 obj/（xlock：Mac flock / Windows msvcrt，同 #1100 W6）
            last = open(stamp).read().strip() if os.path.exists(stamp) else ''
            # 源码摘要与上次编成时相同、产物在 → 不再调 dotnet build（无改动的增量编也要起 MSBuild 几秒；11-06 出包速度线：refresh 快路预热之后直连库那次直接用）
            r = subprocess.CompletedProcess([], 0) if dg == last and os.path.isfile(os.path.join(OUT, 'dsh_batch.dll')) else subprocess.run([dn, 'build', proj, '-c', 'Release', '-o', OUT, '-nodeReuse:false', '-v', 'q', '-p:UseSharedCompilation=false', *([] if dg == last else ['--no-incremental'])],
                               capture_output=True, text=True)   # 源内容和上次编出这份产物时不同 → 全量重编（含引用工程）
            if not r.returncode: open(stamp, 'w').write(dg + '\n')
        if r.returncode:
            sys.exit("[RED] dsh_batch does not build: " + build_fail_line(r.stdout + r.stderr))
        cmd = [dn, os.path.join(out, "dsh_batch.dll")]
    else:   # 发版件（Mac / Windows）都是 NativeAOT 单文件，直接执行
        cmd = [out]
    x = subprocess.run([*cmd, "--xfp"], capture_output=True, text=True).stdout.strip()
    if not re.fullmatch(r"[0-9a-f]{16}", x):
        sys.exit("[RED] dsh_batch --xfp gave " + repr(x))
    return cmd, x + " " + hashlib.sha256(
        open(os.path.join(DSH, "batch", "Program.cs"), "rb").read()
    ).hexdigest()[:16]


def get():   # → (command, tool fingerprint)
    if os.environ.get('DSH_BATCH_CMD') and os.environ.get('DSH_BATCH_FP'): return json.loads(os.environ['DSH_BATCH_CMD']), os.environ['DSH_BATCH_FP']
    return build()


def export(env):   # 编一次，写进给子进程的环境
    cmd, fp = get(); env['DSH_BATCH_CMD'] = json.dumps(cmd); env['DSH_BATCH_FP'] = fp
    return env


def admitted(cmd, argv):   # 整份出库（build）经内存 + 核数准入（tools/mem_admit.sh dsh <键> --cores <-j>）：谁起的都过同一本账；其余子命令（单测的 --unity / --libpack 等小活）照原样
    if not argv or argv[0] != 'build' or os.environ.get('S2A_MEM_ADMIT') == '0' or sys.platform == 'win32': return cmd + argv   # Windows（Windows 出包机道）：mem_admit.sh 靠 flock / ps，不在 Windows 上，按调用方给的 -j 跑
    a = dict(zip(argv[1:], argv[2:]))   # 每个参数 → 它后面那个（取 --game / -j 的值）
    key = os.environ.get('S2A_MEM_KEY') or a.get('--game') or 'dsh_batch'   # S2A_MEM_KEY：pack/refresh.sh 给款名，与运行区实测表历来的键一致
    admit = os.path.normpath(os.path.join(DSH, '../../../../tools/mem_admit.sh'))
    # 排队期间 mem_admit 至少每 S2A_MEM_SAY_S（缺省 300）秒往 stderr 写一行【排队】：direct_lib.py 把它重定向进 build.log，外层 nostall.py（600 秒无进展）按日志在长算进展，不会把排队当挂死
    return ['bash', admit, 'dsh', key, '--cores', a.get('-j', '1'), '--', *cmd, *argv]


# Windows 上批量进程异常退出时补一行说明进 build.log（诊断 D-K8NM 等 12 份：windows/0.6.4～0.6.13 出库退出码 4294967295、build.log 死在「读表 / 键摘要」之后
#   一个字都没留，看不出是被谁以 -1 结束、本机代码 exit(-1)、栈溢出还是内存不够）。写退出码的十六进制与常见含义、死的那一刻可用物理内存。正常退出码（0～255）不写
WIN_EXIT = {0xC0000005: '访问违例：本机代码读写了不该碰的内存', 0xC00000FD: '栈溢出', 0xC0000409: '栈缓冲区越界 / 快速失败',
            0xC0000017: '内存不足（提交失败）', 0xE0434352: '.NET 未处理异常（上面应有异常栈）', 0x80131623: '.NET 主动快速失败（FailFast）',
            0xC000013A: '被 Ctrl+C / 关窗打断', 0xFFFFFFFF: '退出码 -1：被别的进程以 -1 结束，或本机代码自己 exit(-1)'}


def abnormal(rc): return rc < 0 or rc > 255   # Windows 的进程退出码是 32 位：崩溃 / 被结束的都在 0～255 之外


def exit_note(rc, avail_mb=None, total_mb=None):
    u = rc & 0xFFFFFFFF
    mem = f'；此刻可用物理内存 {avail_mb} MB / 共 {total_mb} MB' if avail_mb is not None else ''
    return f'[RED] dsh_batch 异常退出：退出码 {rc}（0x{u:08X}，{WIN_EXIT.get(u, "未登记的退出码")}）{mem}'


def win_mem_mb():   # → (可用, 总量) MB；取不到 (None, None)
    try:
        import ctypes
        class MS(ctypes.Structure):
            _fields_ = [('dwLength', ctypes.c_ulong), ('dwMemoryLoad', ctypes.c_ulong), ('ullTotalPhys', ctypes.c_ulonglong), ('ullAvailPhys', ctypes.c_ulonglong),
                        ('ullTotalPageFile', ctypes.c_ulonglong), ('ullAvailPageFile', ctypes.c_ulonglong), ('ullTotalVirtual', ctypes.c_ulonglong),
                        ('ullAvailVirtual', ctypes.c_ulonglong), ('ullAvailExtendedVirtual', ctypes.c_ulonglong)]
        m = MS(); m.dwLength = ctypes.sizeof(MS)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)): return m.ullAvailPhys >> 20, m.ullTotalPhys >> 20
    except Exception: pass
    return None, None


if __name__ == '__main__':   # 入口：python3 dsh_batch.py <dsh_batch 参数…>（按需编，再以这些参数执行；如 build（direct_lib.py）/ --unity share / --libpack pack，见 Build.cs / Unity.cs / LibPack.cs 文件头）
    if sys.argv[1:] == ['--src-digest']: print(src_digest(os.path.join(DSH, 'batch', 'dsh_batch.csproj'))); sys.exit(0)   # 发版打包按 App 内这份源码写内置件的摘要（bundle_engine.py）
    cmd, _ = get()
    run = admitted(cmd, sys.argv[1:])
    if sys.platform == 'win32':   # Windows 的 execv 是新起进程、本进程先退，调用方拿不到退出码
        rc = subprocess.run(run).returncode
        if abnormal(rc): print(exit_note(rc, *win_mem_mb()), file=sys.stderr, flush=True)
        sys.exit(rc)
    os.execvp(run[0], run)
