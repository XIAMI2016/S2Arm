# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""进程内执行（App 内出包实验，iOS 不能 fork / exec）：
  ban_subprocess()  把起子进程的全部入口（subprocess.Popen、_posixsubprocess.fork_exec、os.system / popen / fork / forkpty / exec* / spawn* / posix_spawn*）
                    换成直接抛 SubprocessBanned 的函数：流水里任何一处还想起进程，当场炸、不静默绕过。
  run_py(script, args, ...)  在本进程里按 __main__ 跑一个仓库脚本（runpy），参数 / 环境 / 当前目录 / 标准输出按调用临时换、跑完复原 → (退出码, 标准输出文本)。
                    脚本自己 sys.exit(n) 记 n；SubprocessBanned 原样抛出（证明失败，不吞）；其余异常记退出码 1、调用栈写进标准错误。
                    改的是进程级全局（sys.argv / sys.stdout / os.environ / cwd），所以串行（一把锁）。
  Native            两个原生库的 ctypes 封装：nx_unpack（NativeAOT 导出 s2a_nx_unpack_main，同库还有着色器抽取 s2a_nx_extract_main）、改写器（导出 s2a_rewrite_cli，可多线程并发）。
  CHECK             检查点钩子（手机出包正式流水 phone_pack.py 设成调宿主 s2a_onphone_pack_py_check：暂停时阻塞、取消时抛异常）：
                    run_py 每次跑脚本、Native 每次调原生库前调一次；None（缺省，探针 / Mac 上）不做任何事。
  peak(name)        子步峰值：进入时把本进程 phys_footprint 的区间峰值清零，退出时读回 → PEAKS（settle 报本段前三）；嵌套时只记最外层。
  settle()          段间归还内存并读数：Python gc + .NET 整堆压实回收（s2a_nx_gc_trim）+ malloc 归还空闲页 → 「段末常驻 X MB（…）」一行（phys_footprint，同 iOS 内存账）。
  mark(name)        手机出包探针（ios/onphone_probe.m）的分段标记：宿主导出 s2a_onphone_probe_mark 就调它（按段记 phys_footprint 峰值），Mac 上没有即空操作。"""
from __future__ import annotations

import contextlib
import ctypes
import io
import os
import runpy
import sys
import threading
import traceback


class SubprocessBanned(RuntimeError):
    pass


ATTEMPTS = []   # 被拦下的起进程尝试（入口名, 参数摘要）：流水结束时报数，应为 0


def ban_subprocess():
    import subprocess
    try:   # iOS 的 CPython 没有这个模块（导入即 ModuleNotFoundError「Unsupported platform」）：本来就起不了子进程，不用拦
        import _posixsubprocess
    except ImportError:
        _posixsubprocess = None

    def banned(name):
        def f(*a, **k):
            ATTEMPTS.append((name, repr(a[:2])[:300]))
            raise SubprocessBanned(f"禁止起子进程：{name}{repr(a[:1])[:200]}")
        return f

    class Popen:   # subprocess.run / call / check_output 都经 subprocess 模块里的 Popen 名字
        def __init__(self, *a, **k):
            banned("subprocess.Popen")(*a, **k)

    subprocess.Popen = Popen
    if _posixsubprocess is not None:
        _posixsubprocess.fork_exec = banned("_posixsubprocess.fork_exec")
    for n in ("system", "popen", "fork", "forkpty", "posix_spawn", "posix_spawnp",
              "execv", "execve", "execl", "execle", "execlp", "execlpe", "execvp", "execvpe",
              "spawnv", "spawnve", "spawnvp", "spawnvpe", "spawnl", "spawnle", "spawnlp", "spawnlpe"):
        if hasattr(os, n):
            setattr(os, n, banned("os." + n))


_LOCK = threading.RLock()
CHECK = None


def run_py(script, args, *, stdout=None, stderr=None, env=None, cwd=None):
    """script：脚本路径；args：参数（不含脚本名）；stdout / stderr：None = 收进返回值 / 写调用方的流，
    或文件路径（覆盖写）；env：临时改的环境（值 None = 删掉）。→ (退出码, 收到的标准输出文本)"""
    script = os.fspath(script)
    if CHECK:
        CHECK()
    with _LOCK, peak(os.path.basename(script)):
        saved_argv, saved_path, saved_cwd = sys.argv[:], sys.path[:], os.getcwd()
        saved_env = {k: os.environ.get(k) for k in (env or {})}
        cap = io.StringIO()
        with contextlib.ExitStack() as st:
            out = cap if stdout is None else st.enter_context(open(stdout, "w", encoding="utf-8"))
            err = sys.stderr if stderr is None else (out if stderr == "stdout" else st.enter_context(open(stderr, "w", encoding="utf-8")))
            st.enter_context(contextlib.redirect_stdout(out))
            st.enter_context(contextlib.redirect_stderr(err))
            try:
                for k, v in (env or {}).items():
                    if v is None:
                        os.environ.pop(k, None)
                    else:
                        os.environ[k] = str(v)
                if cwd:
                    os.chdir(cwd)
                sys.argv = [script, *map(os.fspath, args)]
                sys.path.insert(0, os.path.dirname(os.path.abspath(script)))   # 同 python3 <脚本>：脚本所在目录在搜索路径首位
                try:
                    runpy.run_path(script, run_name="__main__")
                    rc = 0
                except SystemExit as e:
                    c = e.code
                    if c is None:
                        rc = 0
                    elif isinstance(c, int):
                        rc = c
                    else:
                        print(c, file=sys.stderr)
                        rc = 1
                except SubprocessBanned:
                    raise
                except BaseException:   # noqa: BLE001 —— 脚本内异常：同解释器退出码 1、调用栈进标准错误
                    traceback.print_exc()
                    rc = 1
                sys.stdout.flush()
                sys.stderr.flush()
            finally:
                sys.argv, sys.path[:] = saved_argv, saved_path
                os.chdir(saved_cwd)
                for k, v in saved_env.items():
                    if v is None:
                        os.environ.pop(k, None)
                    else:
                        os.environ[k] = v
        return rc, cap.getvalue()


_SELF = []


def _self():
    """本进程已载入符号的句柄（dlopen(NULL)）；拿不到 → None，之后取符号是 AttributeError，各调用处原有的 except 照样接住。
    Windows 上 ctypes.CDLL 必须给库名，CDLL(None) 抛 TypeError（不是 OSError）：12-11 电脑出 iOS 包在组装预编壳时 embed.py 进程内跑、
    peak() 进出各调一次，TypeError 直接抛穿，整单「预编壳组装失败」"""
    if not _SELF:
        try:
            _SELF.append(ctypes.CDLL(None))
        except (OSError, TypeError):
            _SELF.append(None)
    return _SELF[0]


_MARK = []


def mark(name):
    if not _MARK:
        try:
            _MARK.append(getattr(_self(), "s2a_onphone_probe_mark"))
            _MARK[0].argtypes = [ctypes.c_char_p]
        except (OSError, AttributeError):
            _MARK.append(None)
    if _MARK[0]:
        _MARK[0](name.encode())


def _argv(args):
    b = [os.fsencode(os.fspath(a)) for a in args]
    return len(b), (ctypes.c_char_p * len(b))(*b)


_NAT = None


PEAKS = []   # 本段各子步 (名字, 区间峰值 MB, 进入时 MB)：settle() 报前三后清空
_PEAK_DEPTH = threading.local()


def _ri(i):
    """rusage_info_v4 第 i 个 u64（9 = phys_footprint、35 = interval_max_phys_footprint）→ MB；拿不到 → None"""
    try:
        buf = (ctypes.c_uint64 * 40)()
        if _self().proc_pid_rusage(os.getpid(), 4, ctypes.byref(buf)) != 0:
            return None
        return buf[i] >> 20
    except (OSError, AttributeError):
        return None


@contextlib.contextmanager
def peak(name):
    """子步（进程内脚本 / 原生调用 / 一批并行改写）的 phys_footprint 峰值：proc_reset_footprint_interval 清零区间峰值，退出时读 interval_max。
    找「哪一步把全单水位抬上去」用：Apple 平台 malloc 释放的大块留着复用、不还给系统，段末常驻 ≈ 前面子步峰值的最高水位"""
    d = getattr(_PEAK_DEPTH, "n", 0)
    if d:
        yield; return
    _PEAK_DEPTH.n = 1
    try:
        try:
            _self().proc_reset_footprint_interval(os.getpid())
        except (OSError, AttributeError):
            pass
        a = _ri(9)
        yield
    finally:
        _PEAK_DEPTH.n = 0
        b = _ri(35)
        if b is not None:
            PEAKS.append((name, b, a))


def footprint_mb():
    """本进程 phys_footprint（MB，iOS 按它记 App 的内存账、超了就杀）：proc_pid_rusage(RUSAGE_INFO_V4) 的 ri_phys_footprint；拿不到（非 Apple 平台）→ None"""
    try:
        buf = (ctypes.c_uint64 * 64)()
        if _self().proc_pid_rusage(os.getpid(), 4, ctypes.byref(buf)) != 0:
            return None
        return buf[9] >> 20   # rusage_info_v4：uuid 16 字节（2 个 u64）后依次 user / system / pkg_idle / interrupt / pageins / wired / resident / phys_footprint
    except (OSError, AttributeError):
        return None


class _MallocStats(ctypes.Structure):
    _fields_ = [("blocks_in_use", ctypes.c_uint), ("size_in_use", ctypes.c_size_t), ("max_size_in_use", ctypes.c_size_t), ("size_allocated", ctypes.c_size_t)]


def _malloc_relief():
    """Apple malloc：把各区里已释放、还留着备用的页还给系统（malloc_zone_pressure_relief，iOS 收到内存警告时系统也调它）→ (还了多少 MB, 此刻在用 MB)；非 Apple → (None, None)"""
    try:
        libc = _self()
        libc.malloc_zone_pressure_relief.restype = ctypes.c_size_t
        libc.malloc_zone_pressure_relief.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
        rel = libc.malloc_zone_pressure_relief(None, 0)
        ms = _MallocStats(); libc.malloc_zone_statistics(None, ctypes.byref(ms))
        return rel >> 20, ms.size_in_use >> 20
    except (OSError, AttributeError):
        return None, None


def settle():
    """段结束：Python 回收、.NET 整堆压实回收并归还空闲段、malloc 归还空闲页，然后读常驻 → 一行读数（调用方打印）。
    原先段与段之间什么都不还：前一段的峰值一直算在 App 的内存账上（12-09 苹果真机：着色器抽取段末 2.1 GB，下一段一开工就分配失败）"""
    import gc
    gc.collect()
    heap = None
    if _NAT is not None:
        with _NAT._nxu_lock:   # 同库静态状态：不与 nx_unpack / 抽取 / 出库并发
            fn = _NAT.nxu.s2a_nx_gc_trim
            fn.restype = ctypes.c_int64
            heap = fn() >> 20
    rel, used = _malloc_relief()
    fp = footprint_mb()
    na = lambda v, d: d if v is None else v
    top = "、".join(f"{n} {b} MB（进入时 {na(a, '?')}）" for n, b, a in sorted(PEAKS, key=lambda x: -x[1])[:3])
    PEAKS.clear()
    return (f"段末常驻 {na(fp, '读不到')} MB（.NET 托管堆 {na(heap, '没载入')} MB、malloc 在用 {na(used, '读不到')} MB；"
            f"本次还给系统 {na(rel, '读不到')} MB）；本段子步峰值前三：{top or '无'}")


class Native:
    def __init__(self, nx_unpack_lib, rewrite_lib):
        self.nxu = ctypes.CDLL(os.fspath(nx_unpack_lib))
        self.nxu.s2a_nx_unpack_main.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p), ctypes.c_char_p, ctypes.c_char_p]
        self.nxu.s2a_nx_unpack_main.restype = ctypes.c_int
        self.nxu_path = os.fspath(nx_unpack_lib)   # 着色器出库（shader_build.py --dsh）用同一个库：dsh 出库入口 s2a_dsh_build_main 编在这里
        self.rw = ctypes.CDLL(os.fspath(rewrite_lib))
        self.rw.s2a_rewrite_cli.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p), ctypes.c_char_p]
        self.rw.s2a_rewrite_cli.restype = ctypes.c_int
        self.rw.s2a_rewrite_version.restype = ctypes.c_char_p
        self._nxu_lock = threading.Lock()
        global _NAT
        _NAT = self   # settle() 用：段间叫 .NET 归还内存

    def nx_unpack(self, args, out_path, err_path=None):
        """同命令行 nx_unpack <args…>（不含程序名）；标准输出 / 错误写文件（库里按 Console.SetOut 换，见 CApi.cs）→ 退出码。不可并发（库内静态状态）"""
        if CHECK:
            CHECK()
        n, arr = _argv(args)
        with self._nxu_lock, peak(f"nx_unpack {os.fspath(args[0]) if args else ''}"[:60]):
            return self.nxu.s2a_nx_unpack_main(n, arr, os.fsencode(os.fspath(out_path)), os.fsencode(os.fspath(err_path or out_path)))

    PROGRESS = ctypes.CFUNCTYPE(None, ctypes.c_double, ctypes.c_void_p)
    CHECKCB = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p)

    def nx_extract(self, args, log_path, progress=None, check=None):
        """着色器抽取 s2a_nx_extract_main（pack/onphone/nx_unpack_lib/ExtractApi.cs）：args 同 graphics/tools/direct/extract.py（<产物根> <输出目录>），
        环境按进程环境读（调用方先设 DM_GAME / DM_GAMES_DIR / DM_GAMES_FIRST / S2A_REPO）；progress(f)：段内比例；check() → 非 0 = 取消（停在步与步之间）。
        → 退出码（0 成功 / 1 失败 / 2 取消 / 3 只直连用的几份出不来）。不可与 nx_unpack 并发（同库静态状态）"""
        if CHECK:
            CHECK()
        fn = self.nxu.s2a_nx_extract_main
        fn.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p), ctypes.c_char_p, self.PROGRESS, self.CHECKCB, ctypes.c_void_p]
        fn.restype = ctypes.c_int
        p = self.PROGRESS((lambda f, _c: progress(f)) if progress else (lambda f, _c: None))
        c = self.CHECKCB((lambda _c: 1 if check() else 0) if check else (lambda _c: 0))
        n, arr = _argv(args)
        with self._nxu_lock, peak("着色器抽取（原生）"):
            return fn(n, arr, os.fsencode(os.fspath(log_path)), p, c, None)

    def rewrite(self, args, log_path):
        """同命令行 s2a-rewrite <NSO> <输出目录> <模块名> [宽屏表]；日志写 log_path → 退出码。可多线程并发（不同模块）"""
        if CHECK:
            CHECK()
        n, arr = _argv(["s2a-rewrite", *args])
        return self.rw.s2a_rewrite_cli(n, arr, os.fsencode(os.fspath(log_path)))
