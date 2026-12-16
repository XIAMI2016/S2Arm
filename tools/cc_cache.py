#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""编译 + 链接命令的进程内目标文件复用（变异测试提速，12-03）。

变异测试一个进程里对同一组源文件编几十次可执行文件，每次只有被改的那一份不同（gs_replay 9 次 × 16 份不变源文件）。
run(cmd) 把「cc … a.c b.c … -o exe」拆成逐个源文件编译 + 一次链接：同一编译参数 + 同一源文件内容 + 同一组头文件内容
编出的目标文件相同，按（参数, 源路径, cwd, env）找条目，条目记着 -MD 依赖表里实际读过的全部文件与内容摘要，全部一致才复用；
改 .c 或改头文件拷贝的变异都会重编（头文件在键里，变异不会拿到旧目标文件）。
「cc … -c a.c -o a.o」单个编译也走同一套（12-12：变异测试多半自己逐个 -c 再链，原先只认编译 + 链接一条命令，接不上）。
跨进程（12-12，android［replay］27 个变异测试各自从头编同一批 rp_*.c / t_nvn_replay.c）：设了 S2A_CC_CACHE_DIR 时条目另落在该目录
（键目录 / 依赖摘要命名的 .o + .json，先落临时名再 os.replace，并行进程同写同一条也只是后者覆盖同内容），同一局里各测试互相复用；
目录由调用方（android/test.sh）按局给、随局删，不跨局留存。没设只在本进程内有效，退出整目录删掉。
S2A_CC_CACHE_OFF=1 关闭（原样 subprocess.run，对照用）。别的命令原样交 subprocess.run。
"""
import json
import atexit
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

SOURCE_SUFFIXES = ('.c', '.m')
VALUE_FLAGS = {'-o', '-include', '-imacros', '-isystem', '-iquote', '-idirafter', '-x', '-MF', '-MT', '-MQ',
               '-I', '-D', '-U', '-L', '-framework', '-arch', '-target', '-isysroot'}
_CACHE = {}       # 键 → [条目 {deps: [(路径, 摘要)], obj, out, err}]
_HASH = {}        # (路径, mtime_ns, size) → 摘要
_DIR = None
STATS = {'hit': 0, 'miss': 0, 'shared_hit': 0}
# 进键的环境变量：只收会改编译结果的（整份 os.environ 带 PWD / 随机值，跨进程永远对不上）
ENV_KEYS = ('PATH', 'CPATH', 'C_INCLUDE_PATH', 'OBJC_INCLUDE_PATH', 'SDKROOT', 'MACOSX_DEPLOYMENT_TARGET',
            'IPHONEOS_DEPLOYMENT_TARGET', 'COMPILER_PATH', 'GCC_EXEC_PREFIX', 'SOURCE_DATE_EPOCH', 'CCACHE_DISABLE')


def _digest(path):
    try:
        st = os.stat(path)
    except OSError:
        return None
    k = (path, st.st_mtime_ns, st.st_size)
    if k not in _HASH:
        with open(path, 'rb') as f:
            _HASH[k] = hashlib.sha256(f.read()).hexdigest()
    return _HASH[k]


def _deps(depfile):
    text = Path(depfile).read_text(errors='replace').replace('\\\n', ' ')
    paths = re.findall(r'(?:\\[ \t]|\S)+', text.partition(':')[2])
    return [re.sub(r'\\([ \t])', r'\1', path) for path in paths if path != '\\']


def _dir():
    global _DIR
    if _DIR is None:
        _DIR = tempfile.mkdtemp(prefix='cc-cache-')
        atexit.register(shutil.rmtree, _DIR, True)
    return _DIR


def compile_obj(base, src, cwd=None, env=None, timeout=None):
    """base = 编译参数（含编译器，不含 -c / -o / 源文件）；返回 (目标文件, CompletedProcess)。命中时 CompletedProcess 带首次编译的输出。"""
    e = env if env is not None else os.environ
    key = (tuple(base), str(Path(cwd or '.', src).resolve()), str(Path(cwd or '.').resolve()), tuple((k, e.get(k)) for k in ENV_KEYS))
    for ent in _CACHE.get(key, ()):
        if all(_digest(d) == h for d, h in ent['deps']):
            STATS['hit'] += 1
            return ent['obj'], _done(base, ent)
    kdir = _shared_dir(key)
    ent = _shared_get(kdir)
    if ent:
        STATS['shared_hit'] += 1
        _CACHE.setdefault(key, []).append(ent)
        return ent['obj'], _done(base, ent)
    STATS['miss'] += 1
    obj = os.path.join(_dir(), f'{sum(len(v) for v in _CACHE.values()):05d}-{Path(src).stem}.o')
    r = subprocess.run(list(base) + ['-MD', '-MF', obj[:-2] + '.d', '-c', str(src), '-o', obj],
                       capture_output=True, text=True, cwd=cwd, env=env, timeout=timeout)
    if r.returncode == 0:
        deps = [str(Path(cwd or '.', d).resolve()) for d in _deps(obj[:-2] + '.d')]
        if deps:
            ent = {'deps': [(d, _digest(d)) for d in deps], 'obj': obj, 'out': r.stdout, 'err': r.stderr}
            _CACHE.setdefault(key, []).append(ent)
            if kdir:
                _shared_put(kdir, ent)
            r.s2a_deps = deps
            _ccdeps(obj, deps)
    return obj, r


def _done(base, ent):
    r = subprocess.CompletedProcess(base, 0, ent['out'], ent['err'])
    r.s2a_deps = [d for d, _ in ent['deps']]   # 命中不跑编译器也照样带出依赖表（调用方要 -MD 时照写 .d）
    _ccdeps(ent['obj'], r.s2a_deps)
    return r


_NDEP = [0]


def _ccdeps(obj, deps):
    """门禁按构建依赖学键（android/tools/ccdeps，12-12）：设了 S2A_CCDEPS_DIR 时每次编译（真编或命中）各写一份 .d 进去，
    唯一名、绝对路径。真编也要写：本模块自己带 -MD -MF，ccdeps 包装见到 -MD 就不另写"""
    d = os.environ.get('S2A_CCDEPS_DIR')
    if not d or not deps:
        return
    _NDEP[0] += 1
    try:
        os.makedirs(d, exist_ok=True)
        _write_dep(os.path.join(d, f'{os.getpid()}-cc_cache{_NDEP[0]}.d'), obj, deps, None)
    except OSError:
        pass


def _write_dep(path, target, deps, cwd):
    """按 -MD 的样写依赖表（路径里的空格转义）；命中与真编译写出的一样"""
    esc = lambda x: x.replace(' ', '\\ ')
    Path(cwd or '.', path).write_text(esc(target) + ': ' + ' \\\n  '.join(esc(d) for d in deps) + '\n', encoding='utf-8')


def _dep_flags(cmd):
    """调用方要的依赖表：(要不要, -MF 路径)；-MD / -MMD 都按全量写（多列系统头文件只会让依赖更宽）"""
    md = any(a in ('-MD', '-MMD') for a in cmd[1:])
    mf = next((cmd[i + 1] for i, a in enumerate(cmd[:-1]) if a == '-MF'), None)
    return md, mf


def _stats_line():
    """退出时往共享目录 stats.tsv 记一行：脚本名、进程内命中、共享命中、真编译（一行一次 write，并行进程不交错）"""
    root = os.environ.get('S2A_CC_CACHE_DIR')
    if root and sum(STATS.values()):
        try:
            with open(os.path.join(root, 'stats.tsv'), 'a', encoding='utf-8') as f:
                f.write(f"{Path(sys.argv[0]).name}\t{STATS['hit']}\t{STATS['shared_hit']}\t{STATS['miss']}\n")
        except OSError:
            pass


atexit.register(_stats_line)


def _shared_dir(key):
    """S2A_CC_CACHE_DIR 下这把键的目录（没设回 None）"""
    root = os.environ.get('S2A_CC_CACHE_DIR')
    if not root or os.environ.get('S2A_CC_CACHE_OFF') == '1':
        return None
    return os.path.join(root, hashlib.sha256(repr(key).encode()).hexdigest())


def _shared_get(kdir):
    """键目录里依赖摘要全部对得上的那条；.json 最后落盘，有 .json 就有完整 .o"""
    if not kdir:
        return None
    try:
        names = [n for n in os.listdir(kdir) if n.endswith('.json')]
    except OSError:
        return None
    for n in names:
        try:
            with open(os.path.join(kdir, n), encoding='utf-8') as f:
                ent = json.load(f)
        except (OSError, ValueError):
            continue
        if all(_digest(d) == h for d, h in ent['deps']):
            ent['obj'] = os.path.join(kdir, n[:-5] + '.o')
            return ent
    return None


def _shared_put(kdir, ent):
    """先 .o 后 .json，各自临时名 + os.replace；写不成只是下次不命中"""
    name = hashlib.sha256(repr(ent['deps']).encode()).hexdigest()[:24]
    try:
        os.makedirs(kdir, exist_ok=True)
        for suf, write in (('.o', lambda p: shutil.copyfile(ent['obj'], p)),
                           ('.json', lambda p: Path(p).write_text(json.dumps({k: ent[k] for k in ('deps', 'out', 'err')}), encoding='utf-8'))):
            tmp = os.path.join(kdir, f'.{name}{suf}.{os.getpid()}.tmp')
            write(tmp)
            os.replace(tmp, os.path.join(kdir, name + suf))
    except OSError:
        pass


def _split_c(cmd):
    """「cc … -c a.c -o a.o」→ (源, 输出, 编译参数)；不是这种单个编译回 None。-MD / -MMD / -MF 不进参数，由 run 照写依赖表"""
    if '-c' not in cmd[1:] or any(a in ('-E', '-S', '-fsyntax-only', '-M', '-MM', '-MT', '-MQ', '-') for a in cmd[1:]):
        return None
    base, src, out, i = [cmd[0]], None, None, 1
    while i < len(cmd):
        a = cmd[i]
        if a == '-o':
            out = cmd[i + 1]; i += 2; continue
        if a in VALUE_FLAGS:
            base += [a, cmd[i + 1]]; i += 2; continue
        if a == '-MF':
            i += 2; continue
        if a in ('-c', '-MD', '-MMD'):
            i += 1; continue
        if not a.startswith('-') and a.endswith(SOURCE_SUFFIXES):
            if src is not None:
                return None
            src = a
        else:
            base.append(a)
        i += 1
    return (src, out, base) if src and out else None


def _split(cmd):
    """「编译 + 链接」命令 → (源文件下标表, 编译参数)；不是这种命令回 None"""
    if any(a in ('-c', '-E', '-S', '-fsyntax-only', '-M', '-MM', '-MT', '-MQ', '-shared') for a in cmd[1:]):
        return None
    srcs, base, i, has_out = [], [cmd[0]], 1, False
    while i < len(cmd):
        a = cmd[i]
        if a in ('-o', '-MF'):
            has_out = has_out or a == '-o'; i += 2; continue
        if a in ('-MD', '-MMD'):
            i += 1; continue
        if a in ('-L', '-framework'):
            i += 2; continue
        if a in VALUE_FLAGS:
            base += [a, cmd[i + 1]]; i += 2; continue
        if not a.startswith('-') and a.endswith(SOURCE_SUFFIXES):
            srcs.append(i)
        elif not (a.startswith(('-l', '-L', '-Wl,')) or a in ('-rdynamic', '-static')):
            base.append(a)
        i += 1
    return (srcs, base) if srcs and has_out else None


def run(cmd, *, check=False, capture_output=False, text=None, timeout=None, cwd=None, env=None, **kw):
    """subprocess.run 的替身，专管「源文件 → 可执行文件」的 cc 命令；其他命令与 S2A_CC_CACHE_OFF=1 原样转交"""
    cmd = [str(a) for a in cmd]
    off = os.environ.get('S2A_CC_CACHE_OFF') == '1'
    one = None if off else _split_c(cmd)
    if one is not None:
        src, out, base = one
        obj, r = compile_obj(base, src, cwd=cwd, env=env, timeout=timeout)
        if r.returncode == 0:
            shutil.copyfile(obj, os.path.join(cwd or '.', out))
            md, mf = _dep_flags(cmd)
            if md:
                _write_dep(mf or os.path.splitext(out)[0] + '.d', out, getattr(r, 's2a_deps', []), cwd)
        if not capture_output:
            sys.stdout.write(r.stdout); sys.stderr.write(r.stderr)
        if check and r.returncode:
            raise subprocess.CalledProcessError(r.returncode, cmd, r.stdout, r.stderr)
        return subprocess.CompletedProcess(cmd, r.returncode, r.stdout if text else r.stdout.encode(), r.stderr if text else r.stderr.encode())
    sp = None if off else _split(cmd)
    if sp is None:
        return subprocess.run(cmd, check=check, capture_output=capture_output, text=text, timeout=timeout, cwd=cwd, env=env, **kw)
    srcs, base = sp
    md, mf = _dep_flags(cmd)
    link, outs, errs, alldeps = list(cmd), [], [], []
    for i in srcs:
        obj, r = compile_obj(base, cmd[i], cwd=cwd, env=env, timeout=timeout)
        outs.append(r.stdout); errs.append(r.stderr)
        if r.returncode:
            o, e = ''.join(outs), ''.join(errs)
            if not capture_output:
                sys.stdout.write(o); sys.stderr.write(e)
            if check: raise subprocess.CalledProcessError(r.returncode, cmd, o, e)
            return subprocess.CompletedProcess(cmd, r.returncode, o if text else o.encode(), e if text else e.encode())
        link[i] = obj
        alldeps += [d for d in getattr(r, 's2a_deps', []) if d not in alldeps]
    if md:
        drop = {i for i, a in enumerate(link) if a in ('-MD', '-MMD')} | {j for i, a in enumerate(link[:-1]) if a == '-MF' for j in (i, i + 1)}
        link = [a for i, a in enumerate(link) if i not in drop]
    r = subprocess.run(link, capture_output=True, text=True, timeout=timeout, cwd=cwd, env=env)
    if md and r.returncode == 0:
        exe = link[link.index('-o') + 1]
        _write_dep(mf or exe + '.d', exe, alldeps, cwd)
    o, e = ''.join(outs) + r.stdout, ''.join(errs) + r.stderr
    if not capture_output:
        sys.stdout.write(o); sys.stderr.write(e)
    if check and r.returncode:
        raise subprocess.CalledProcessError(r.returncode, cmd, o, e)
    return subprocess.CompletedProcess(cmd, r.returncode, o if text else o.encode(), e if text else e.encode())
