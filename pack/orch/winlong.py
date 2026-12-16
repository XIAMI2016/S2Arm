"""Windows 长路径（玩家反馈 Hades II：[WinError 206] 文件名或扩展名太长）。

系统要开 LongPathsEnabled 才认 260 字符以上的普通路径，玩家机上多半没开、改它又要管理员权限。
这里给文件操作的路径参数一律加上 \\\\?\\ 前缀（Windows 官方的长路径写法，不需要系统设置；规则见 long_path）。
只在 Windows 生效。入口：pack.orch 包导入时、作业主程序、子 Python 进程的 sitecustomize（pack/orch/site）。
"""
from __future__ import annotations

import builtins
import io
import ntpath
import os
import stat
import struct

_done = False
# DOS 设备名（不分大小写，扩展名与结尾空格不算）：\\\\?\\ 下它们是普通文件名，open("nul", "w") 会真建出一个叫 nul 的文件
_DEVICES = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"} | {f"{p}{n}" for p in ("COM", "LPT") for n in "123456789\u00b9\u00b2\u00b3"}


def long_path(path):
    """绝对或相对路径 → \\\\?\\ 形式（UNC 用 \\\\?\\UNC\\）；非路径参数（文件描述符、None、bytes）、空串、设备名、已是 \\\\?\\ / \\\\.\\ 的原样返回。
    不按长度设门槛（#2883：玩家 148 字符的目录报 WinError 206，原先 240 以下不加前缀）：ntpath.abspath 在 Windows 上就是 GetFullPathNameW，
    与系统处理普通路径时的规整（盘符相对、..、/ 换 \\、末尾点和空格）是同一步，加前缀后只少了 MAX_PATH 那道长度检查"""
    try:
        s = os.fspath(path)
    except TypeError:
        return path
    if not isinstance(s, str) or not s or s.replace("/", "\\").startswith(("\\\\?\\", "\\\\.\\")):
        return path
    if ntpath.basename(s.rstrip("\\/")).split(".")[0].rstrip(" ").upper() in _DEVICES:
        return path
    full = ntpath.abspath(s)
    if full.startswith(("\\\\?\\", "\\\\.\\")):   # Windows 上 abspath("nul") 之类本身就给设备路径
        return path
    return "\\\\?\\UNC\\" + full[2:] if full.startswith("\\\\") else "\\\\?\\" + full


class _Entry:
    """目录项：路径按调用方给的写法，其余照原 DirEntry（前缀只在系统调用里用，调用方拿到带前缀的路径后 relative_to 比不上，#138）"""
    __slots__ = ("_entry", "path", "name")

    def __init__(self, entry, path):
        self._entry, self.path, self.name = entry, path, entry.name

    def __getattr__(self, name):
        return getattr(self._entry, name)

    def __fspath__(self):
        return self.path


class _Scan:
    def __init__(self, entries, parent):
        self._entries, self._parent = entries, parent

    def __iter__(self):
        return self

    def __next__(self):
        entry = next(self._entries)
        return _Entry(entry, ntpath.join(self._parent, entry.name))

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        self._entries.close()


def _wrap_scandir(module):
    original = module.scandir

    def scandir(path="."):
        converted = long_path(path)
        return original(path) if converted is path else _Scan(original(converted), os.fspath(path))

    scandir.__doc__ = original.__doc__
    module.scandir = scandir


def _name_paths(error, paths):
    """系统调用报错没带路径时，补上这次调用的路径参数（调用方给的写法，不是补了长路径前缀的那份）。
    #df9fd6：_winapi.CopyFile2（shutil.copy2 的 Windows 路径）报 WinError 112「磁盘空间不足」不带文件名，失败归因只能去量日志所在的盘
    （库盘还剩 226.7 GB）、不采信盘满，玩家看到「未归类」；补上源 / 目标之后，归因按点名的路径量到真正写满的那块盘"""
    if error.filename is not None:
        return
    names = [os.fspath(p) for p in paths if isinstance(p, (str, bytes, os.PathLike))]
    if names:
        error.filename = names[0]
        if len(names) > 1:
            error.filename2 = names[1]


def _wrap(module, name, count):
    original = getattr(module, name, None)
    if original is None:
        return
    def wrapper(*args, **kwargs):
        converted = [long_path(a) if i < count else a for i, a in enumerate(args)]
        try:
            return original(*converted, **kwargs)
        except OSError as e:
            _name_paths(e, args[:count])
            raise
    wrapper.__name__ = name
    wrapper.__doc__ = original.__doc__
    setattr(module, name, wrapper)


def _wrap_mkdir(module):
    """os.mkdir：路径同 _wrap；mode 0o700 换成 0o777，权限按上级目录继承（#3147 D-VBP2）。
    CPython 3.12.4 起 Windows 上 mkdir(0o700)（tempfile.mkdtemp / TemporaryDirectory 就这样建）给目录设不继承的 ACL：只有 SYSTEM、管理员组、属主能进，
    里面的文件带着它、改名到成品目录也不变。以管理员身份运行时属主是管理员组，之后普通身份就读不了：.img 推不到手机、各阶段缓存打不开。
    要保密的目录都在用户自己的配置目录下，按上级继承已经只有本人能进（同 pack/jobs/core.py make_dirs）"""
    _wrap(module, "mkdir", 1)
    wrapped = module.mkdir

    def mkdir(path, mode=0o777, *args, **kwargs):
        return wrapped(path, 0o777 if mode == 0o700 else mode, *args, **kwargs)

    mkdir.__doc__ = wrapped.__doc__
    module.mkdir = mkdir


_TARGET_LONG = 240   # 软链目标原样存进链接：只有绝对且超长的才非加前缀不可（CreateSymbolicLinkW 的目标同受 MAX_PATH 限制）


def _wrap_symlink(module):
    """os.symlink(目标, 链接)：链接路径同 _wrap；目标是存进链接的字符串、不是这次要访问的路径——相对目标（#461 之前的 v1）要原样保持相对
    （pack/jobs/library.py 按 readlink 原样复制链接），绝对目标只在超长时加前缀（同 #2883 之前的规则，读的一侧 roots.link_target 会剥前缀）"""
    original = module.symlink

    def symlink(src, dst, *args, **kwargs):
        s = os.fspath(src) if isinstance(src, (str, os.PathLike)) else src
        target = long_path(src) if isinstance(s, str) and len(s) >= _TARGET_LONG and ntpath.isabs(s) else src
        try:
            return original(target, long_path(dst), *args, **kwargs)
        except OSError as e:
            _name_paths(e, [src, dst])
            raise

    symlink.__doc__ = original.__doc__
    module.symlink = symlink


def _open_keep_attrs(path, flags):
    """open(..., 'w') 的打开方式：不截断地打开（OPEN_ALWAYS）再截成 0 字节，结果同「新建并覆盖」。
    #2665：Windows 上 O_CREAT|O_TRUNC 就是 CREATE_ALWAYS，目标已存在且带隐藏 / 系统属性时一律拒写（Errno 13）；
    路由器 / NAS 的 Samba 共享缺省把点开头的文件都标成隐藏，产物根放在共享上时改写 .root_base 等记录文件每次都被拒。
    OPEN_ALWAYS + 截断没有这条限制，文件原有属性照留"""
    if flags & os.O_CREAT and flags & os.O_TRUNC:
        fd = os.open(path, flags & ~os.O_TRUNC, 0o666)
        try:
            os.ftruncate(fd, 0)
        except BaseException:
            os.close(fd)
            raise
        return fd
    return os.open(path, flags, 0o666)


def _wrap_open(module):
    """内置 open：长路径前缀同 _wrap；写模式（w）没给 opener 时用 _open_keep_attrs，覆盖隐藏文件不被拒"""
    original = module.open

    def open(file, mode="r", *args, **kwargs):
        converted = long_path(file)
        if "w" in mode and "opener" not in kwargs and len(args) < 6 and not isinstance(file, int):
            kwargs["opener"] = _open_keep_attrs
        try:
            return original(converted, mode, *args, **kwargs)
        except OSError as e:
            _name_paths(e, [file])
            raise

    open.__doc__ = original.__doc__
    module.open = open


def parse_table(text):
    rows = []
    for line in (text or "").splitlines():
        long, sep, short = line.partition("\t")
        if sep and long and short:
            rows.append((ntpath.normcase(long).rstrip("\\"), long.rstrip("\\"), short.rstrip("\\")))
    return sorted(rows, key=lambda r: -len(r[0]))


def to_short(path, table):
    """长路径（含 \\\\?\\ 前缀写法）落在某个工作区下 → 换成短路径；否则原样"""
    if not isinstance(path, str) or not table:
        return path
    bare = path[4:] if path.startswith("\\\\?\\") and not path.startswith("\\\\?\\UNC\\") else path
    low = ntpath.normcase(bare)
    for key, _, short in table:
        if low == key or low.startswith(key + "\\"):
            return short + bare[len(key):]
    return path


def _strict_short_root_fallback(path, table):
    """Return an existing path through an app-owned short-root junction, else None.

    Strict ``realpath`` normally requires a final path from the volume driver. Some mounted
    volumes reject that query with ERROR_UNRECOGNIZED_VOLUME even though stat/listing work. Only
    trust the lexical short path when it is rooted at one of our recorded junctions, that root is
    still a reparse point, every remaining component exists and is not another reparse point,
    and the final target can be stat'ed. This retains strict existence and containment semantics.
    """
    try:
        path = os.fspath(path)
    except TypeError:
        return None
    if not isinstance(path, str):
        return None
    bare = path[4:] if path.startswith("\\\\?\\") and not path.startswith("\\\\?\\UNC\\") else path
    absolute = ntpath.abspath(bare)
    folded = ntpath.normcase(absolute)
    for _, _, short in table:
        alias = ntpath.abspath(short).rstrip("\\")
        key = ntpath.normcase(alias)
        if folded != key and not folded.startswith(key + "\\"):
            continue
        try:
            info = os.lstat(alias)
        except OSError:
            return None
        reparse = getattr(info, "st_file_attributes", 0) & getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0x400)
        if not reparse:
            return None
        isjunction = getattr(os.path, "isjunction", None)
        try:
            if isjunction is None or not isjunction(alias):
                return None
        except OSError:
            return None
        current = alias
        suffix = absolute[len(alias):].lstrip("\\")
        for part in suffix.split("\\") if suffix else ():
            current = ntpath.join(current, part)
            try:
                info = os.lstat(current)
            except FileNotFoundError:
                raise
            except OSError:
                return None
            reparse = getattr(info, "st_file_attributes", 0) & getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0x400)
            if reparse:
                return None
        os.stat(absolute)  # strict resolve must still reject a missing / unreadable final target
        return absolute
    return None


def _wrap_realpath():
    """工作区走短根（pack/orch/shortroot.py）时，realpath / Path.resolve 把目录联接展开成长路径后再换回短路径，否则和短路径比 relative_to 会失败（同 #138）"""
    original = ntpath.realpath

    def realpath(path, **kwargs):
        try:
            result = original(path, **kwargs)
        except OSError as error:
            # 不严格模式（缺省）下 Python 只吞几种「解析不了」的错误码（ntpath._getfinalpathname_nonstrict 的 allowed_winerror），
            #   有的盘的驱动（内存盘 / 虚拟盘 / 网盘挂载）取最终路径回 WinError 6「控制代码无效」，整个出包停在轻阶段（#1582 D-AHTT，4 次）。
            #   非严格按文档语义退回规整后的绝对路径；严格模式仅对已登记且仍有效的任务短 junction 处理 WinError 1005
            if kwargs.get("strict"):
                if getattr(error, "winerror", None) == 1005:
                    fallback = _strict_short_root_fallback(path, parse_table(os.environ.get("S2A_SHORT_ROOTS")))
                    if fallback is not None:
                        return fallback
                raise
            result = ntpath.abspath(path)
        text = os.environ.get("S2A_SHORT_ROOTS")
        if not text or not isinstance(result, str):
            return result
        return to_short(result, parse_table(text))

    realpath.__doc__ = original.__doc__
    realpath.long = original   # 判卷（ReFS 克隆）要真实路径：入口在系统盘，目标可能在别的盘
    ntpath.realpath = realpath


def reparse_buffer(target):
    """目录联接的重解析数据（Windows REPARSE_DATA_BUFFER 挂载点版）：替换名 \\\\??\\<目标> 和显示名 <目标> 各带一个宽字符结尾"""
    sub, shown = ("\\??\\" + target).encode("utf-16-le", "surrogatepass"), target.encode("utf-16-le", "surrogatepass")
    data = struct.pack("<HHHH", 0, len(sub), len(sub) + 2, len(shown)) + sub + b"\0\0" + shown + b"\0\0"
    return struct.pack("<IHH", 0xA0000003, len(data), 0) + data


def create_junction(target, link):
    """建目录联接，顶替 _winapi.CreateJunction：系统没开 LongPathsEnabled 时它对 260 字符以上的目标报 WinError 3，给目标加 \\\\?\\ 又写出访问时报 WinError 123 的非法联接"""
    import ctypes as C
    from ctypes import wintypes as W
    bare = ntpath.abspath(target[4:] if target.startswith("\\\\?\\") else target)
    if not os.path.isdir(long_path(bare)):
        raise FileNotFoundError(3, "联接目标不存在", bare)
    k = C.WinDLL("kernel32", use_last_error=True)
    k.CreateFileW.restype = W.HANDLE
    k.CreateFileW.argtypes = (W.LPCWSTR, W.DWORD, W.DWORD, C.c_void_p, W.DWORD, W.DWORD, W.HANDLE)
    k.DeviceIoControl.argtypes = (W.HANDLE, W.DWORD, C.c_char_p, W.DWORD, C.c_void_p, W.DWORD, C.POINTER(W.DWORD), C.c_void_p)
    k.CloseHandle.argtypes = (W.HANDLE,)
    path = long_path(ntpath.abspath(link))
    os.mkdir(path)
    h = k.CreateFileW(path, 0x40000000, 0, None, 3, 0x02000000 | 0x00200000, None)   # GENERIC_WRITE, OPEN_EXISTING, BACKUP_SEMANTICS | OPEN_REPARSE_POINT
    ok = h != W.HANDLE(-1).value
    err = 0 if ok else C.get_last_error()
    if ok:
        data = reparse_buffer(bare); done = W.DWORD()
        ok = bool(k.DeviceIoControl(h, 0x000900A4, data, len(data), None, 0, C.byref(done), None))   # FSCTL_SET_REPARSE_POINT
        err = 0 if ok else C.get_last_error()
        k.CloseHandle(h)
    if not ok:
        os.rmdir(path)
        raise C.WinError(err)


def install():
    global _done
    if _done or os.name != "nt":
        return
    _done = True
    for name in ("stat", "lstat", "open", "rmdir", "unlink", "remove", "listdir", "chmod", "utime", "readlink", "truncate", "access"):
        _wrap(os, name, 1)
    _wrap_mkdir(os)
    _wrap_scandir(os)
    for name in ("rename", "replace", "link"):
        _wrap(os, name, 2)
    _wrap_symlink(os)
    for name in ("exists", "lexists", "isfile", "isdir", "islink", "getsize", "getmtime", "getatime", "getctime", "isjunction"):
        _wrap(os.path, name, 1)
    _wrap_open(builtins)
    io.open = builtins.open
    import _winapi
    _wrap(_winapi, "CopyFile2", 2)
    _winapi.CreateJunction = create_junction
    _wrap_realpath()
