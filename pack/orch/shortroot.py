"""Windows 短入口：出包工作区经短路径访问，避开 MAX_PATH。
%LOCALAPPDATA%\\S2A\\j\\<4 位短号> 是一个 0 字节目录联接，指向玩家选的目录；临时文件、产物、缓存都实际落在玩家的目录里，盘根不留东西。
每个任务开始建、结束拆（成功 / 失败都拆）；被强杀的残留靠旁边的 .pid 记录识别，下次 enter 或启动器空闲时 sweep。拆除只删联接本身，绝不进目标。
短号由目标路径算出，同一目录每次相同（阶段键里的路径稳定）；已被另一个活着的任务占用就顺延，任务之间不串。
环境变量 S2A_SHORT_ROOTS（长路径<TAB>短路径，一行一对）给 winlong 和子进程：realpath 展开联接后映射回短路径；给玩家看的路径用 to_long 换回。
建不了联接（入口所在卷不是 NTFS 等）时返回 None，调用方照旧用长路径，并打一行说明原因。"""
from __future__ import annotations

import atexit
import hashlib
import ntpath
import os
import sys

from .winlong import parse_table, to_short   # noqa: F401  映射规则放 winlong：子进程的 sitecustomize 按文件路径加载它，不依赖 pack 包

ENV = "S2A_SHORT_ROOTS"
ENTRY_ENV = "S2A_SHORT_ENTRY_DIR"   # 本任务实际用的入口目录（enter 选定后写进环境，子进程与 show 照它）
ALPHABET = "0123456789abcdefghijklmnopqrstuvwxyz"


def entry_dir(env=None):
    e = env if env is not None else os.environ
    if e.get(ENTRY_ENV):
        return e[ENTRY_ENV]
    base = e.get("LOCALAPPDATA")
    return ntpath.join(base, "S2A", "j") if base else None


def entry_dirs(env=None):
    """候选入口目录：先 <LOCALAPPDATA>\\S2A\\j，隔着联接建不了目录时退到 <TEMP>\\S2A\\j（实机：某些安全软件 / 沙盒的过滤规则管着
    AppData\\Local\\S2A，隔着那里的联接建子目录报 WinError 183「已存在」、建文件却正常，出包第一步 work_temp 就失败）"""
    e = env if env is not None else os.environ
    out = []
    for d in (entry_dir(e), ntpath.join(e["TEMP"], "S2A", "j") if e.get("TEMP") else None):
        if d and ntpath.normcase(d) not in [ntpath.normcase(x) for x in out]:
            out.append(d)
    return out


def _usable(link):
    """隔着联接真能建子目录（建一个探测目录再删）"""
    probe = ntpath.join(link, f".s2a-probe-{os.getpid()}")
    try:
        os.mkdir(probe)
    except OSError:
        return False
    try:
        os.rmdir(probe)
    except OSError:
        pass
    return True


def codes(target):
    """目标路径 → 候选短号序列：第一个由路径决定，被占用时顺延"""
    n = int(hashlib.sha256(ntpath.normcase(target).encode("utf-8", "surrogatepass")).hexdigest()[:12], 16)
    size = len(ALPHABET) ** 4
    for i in range(64):
        v, s = (n + i) % size, ""
        for _ in range(4):
            v, d = divmod(v, len(ALPHABET))
            s = ALPHABET[d] + s
        yield s


def _holds(parent, path):
    """path 就是 parent 或在它下面（不分大小写、/ 当 \\）"""
    if not parent or not path:
        return False
    a, b = ntpath.normcase(parent).rstrip("\\"), ntpath.normcase(path).rstrip("\\")
    return b == a or b.startswith(a + "\\")


def group_targets(paths, avoid=None):
    """要访问的工作区 → 联接目标：同盘的取公共上级（通常是游戏库目录），一个入口够用。
    avoid = 短入口目录自己：公共上级把它包进去（游戏库设在盘根 / 用户目录，或一个路径已经是别的入口下的短路径）时不合并、各建各的——
    联接指向自己的上级，遍历顺着入口绕圈到 WinError 1921、一直走不完（Windows 单测 600 秒超时，入口 i8wr → AppData\\Local）；
    已经在入口目录下的路径（本来就短）不再套一层入口"""
    by_drive = {}
    for p in paths:
        by_drive.setdefault(ntpath.normcase(ntpath.splitdrive(p)[0]), []).append(p)
    out = []
    for g in by_drive.values():
        common = ntpath.commonpath(g) if len(g) > 1 else g[0]
        out += g if len(g) > 1 and _holds(common, avoid) else [common]
    return [t for t in dict.fromkeys(out) if not _holds(t, avoid) and not _holds(avoid, t)]


def is_network_path(path):
    """网络位置：UNC 共享，或映射成盘符的网络驱动器（NAS 游戏库，11-14）。目录联接指不过去——UNC 本来就不接受；
    映射盘的联接建得出来、一访问就 WinError 123（Windows 实机实测：游戏库在 Q:（映射 \\\\localhost\\share）上出包，短入口指向 Q:\\… 的联接里建目录失败）。
    调用方保留原路径或整份拷。只按盘符类型判（GetDriveTypeW = DRIVE_REMOTE），不碰网络"""
    try:
        drive, _ = ntpath.splitdrive(os.fspath(path))
    except TypeError:
        return False
    if drive.startswith("\\\\"):
        return True
    return len(drive) == 2 and _remote_drive(drive)


def _remote_drive(drive):
    """盘符是不是网络驱动器（单测只换它，不改 os.name）"""
    if os.name != "nt":
        return False
    import ctypes
    return ctypes.windll.kernel32.GetDriveTypeW(drive + "\\") == 4   # DRIVE_REMOTE


def junction_targets(paths, avoid=None):
    """目录联接只支持本地卷；网络位置（UNC / 映射盘）保留原路径，不能映射到坏掉的联接。avoid 见 group_targets"""
    return [target for target in group_targets(paths, avoid) if not is_network_path(target)]


def to_long(path, table):
    """短路径 → 玩家路径（界面、日志、产物里的联接目标都用它）"""
    text = str(path)
    low = ntpath.normcase(text)   # normcase：不分大小写、/ 一律当 \
    for _, long, short in table:
        key = ntpath.normcase(short)
        if low == key or low.startswith(key + "\\"):
            return long + text[len(short):]
    return text


def table_now():
    return parse_table(os.environ.get(ENV, ""))


def show(text, readlink=None):
    """给玩家看的文字里，短入口一律换回玩家路径（也给父进程：oneclick_win 结果事件里的产物路径，子进程退出入口就拆）。
    先按表换（不分大小写：Windows 路径大小写不敏感，表里与路径里的用户目录大小写可能不同）；表没覆盖到的残留入口
    （<LOCALAPPDATA>\\S2A\\j\\<短号>）按磁盘上联接的真实目标换——#1173 / 诊断#0e3bd5：结果里 ipa 还是 …\\S2A\\j\\gkam\\…，
    父进程在子进程退出、入口拆掉后按它拷 → WinError 3，出包全程跑完却报「S2Arm 自己的文件找不到了」"""
    import re
    out = str(text)
    for _, long, short in table_now():
        out = re.sub(re.escape(short), lambda m, long=long: long, out, flags=re.IGNORECASE)
    base = os.environ.get("LOCALAPPDATA")
    for root in dict.fromkeys(entry_dirs() + ([ntpath.join(base, "S2A", "j")] if base else [])):   # 本任务的入口目录、缺省位置、退到 TEMP 的位置都认
        out = _show_root(out, root, readlink)
    return out


def _show_root(out, root, readlink):
    import re
    if root and ntpath.normcase(root) in ntpath.normcase(out):
        def target(m):
            try:
                t = (readlink or os.readlink)(m.group(0))
            except (OSError, ValueError, NotImplementedError):
                return m.group(0)
            t = str(t)
            for prefix in ("\\\\?\\", "\\??\\"):
                if t.startswith(prefix):
                    t = t[len(prefix):]
            return t.rstrip("\\") or m.group(0)
        out = re.sub(re.escape(root) + r"\\[0-9a-z]{4}(?![0-9a-z])", target, out, flags=re.IGNORECASE)
    return out


def _is_ntfs(path):
    import ctypes as C
    k = C.WinDLL("kernel32", use_last_error=True)
    fs = C.create_unicode_buffer(64)
    return bool(k.GetVolumeInformationW(ntpath.splitdrive(path)[0] + "\\", None, 0, None, None, None, fs, 64)) and fs.value.upper() == "NTFS"


def _alive(pid):
    import ctypes as C
    k = C.WinDLL("kernel32", use_last_error=True)
    k.OpenProcess.restype = C.c_void_p
    k.CloseHandle.argtypes = [C.c_void_p]
    k.GetExitCodeProcess.argtypes = [C.c_void_p, C.c_void_p]
    h = k.OpenProcess(0x1000, False, pid)
    if not h:   # 打不开不等于不在：拒绝访问（5）= 进程在、只是查不了，入口照留；只有「没有这个进程」（87）才算死（审计 P2-217）
        return C.get_last_error() == 5
    code = C.c_ulong()
    ok = k.GetExitCodeProcess(h, C.byref(code))
    k.CloseHandle(h)
    return bool(ok) and code.value == 259   # STILL_ACTIVE


def _is_junction(path):
    try:
        return os.path.isjunction(path)
    except (AttributeError, OSError):
        return False


def remove_entry(link):
    """拆入口：只删联接本身（os.rmdir 对联接只删联接），绝不进目标；不是联接就不动"""
    if _is_junction(link):
        os.rmdir(link)
    try:
        os.remove(link + ".pid")
    except OSError:
        pass


def _owner(link):
    try:
        with open(link + ".pid", encoding="ascii") as f:
            return int(f.read().strip())
    except (OSError, ValueError):
        return None


def sweep(root=None, alive=_alive):
    """拆掉崩溃残留：记录的进程已不在的入口；没有 .pid 的联接也算残留；写了 .pid、联接还没建成就被杀的，进程不在就删 .pid（审计 P2-217）。
    不给 root（启动器空闲清扫）时扫所有候选入口目录——退到 TEMP 建的入口也在射程内（#2374，否则那里崩了没人清）。→ 拆了几个"""
    if root is None:
        return sum(_sweep_one(d, alive) for d in entry_dirs())
    return _sweep_one(root, alive)


def _sweep_one(root, alive):
    n = 0
    try:
        names = os.listdir(root)
    except (OSError, TypeError):
        return 0
    for name in names:
        if name.endswith(".pid"):
            link = os.path.join(root, name[:-4])
            pid = _owner(link)
            if os.path.exists(link + ".pid") and not os.path.lexists(link) and (pid is None or not alive(pid)):   # 联接那一支已连 .pid 一起拆的不重复算
                remove_entry(link)
                n += 1
            continue
        link = os.path.join(root, name)
        pid = _owner(link)
        if _is_junction(link) and (pid is None or not alive(pid)):
            remove_entry(link)
            n += 1
    return n


def remap_env(environ, long_root, short_root):
    """环境变量里指向 long_root（或它下面）的路径改成经 short_root 访问；→ 改了的变量名。
    作业层把工具缓存（<库>/tool-cache：直连 / 翻译缓存 S2A_RUN_ROOT、nxaot / vpx … 等 cache/*）用环境变量传给出包链，
    游戏库搬进深目录后这些路径过 MAX_PATH（v0.3.0 win_cases deep：直连库抽取在 <库>/tool-cache/run/s2arm/cache/direct/… 下失败）"""
    root = ntpath.normcase(ntpath.abspath(long_root)).rstrip("\\")
    changed = []
    for key, value in list(environ.items()):
        if not value or not ntpath.isabs(value):
            continue
        norm = ntpath.normcase(ntpath.abspath(value))
        if norm == root or norm.startswith(root + "\\"):
            environ[key] = short_root + ntpath.abspath(value)[len(root):]
            changed.append(key)
    return changed


# 工作区内部最深的相对路径按这个留（12-05 Windows 实机一款中型游戏整单实测：作业目录下最深 159 字符，
#   …\Android\<程序号>\roots\t<程序号>@dp-<16>\direct-profile\…\shader_map.tsv.conflicts.tsv；另留 41 余量给更深的 romfs 路径）。
DEPTH = 200
MAX_PATH = 260


def needed(paths):
    """要不要短入口：任一工作区的绝对路径加上内部最深的相对路径会到 MAX_PATH 才要。
    够短就不建——联接让每次路径操作慢约 8 倍（Windows 实机实测 isdir / isfile 5 → 39 微秒），10 路并行抽取时
    整段 18.6 → 64–100 秒（Windows 出包慢根因，12-04）；玩家游戏库多半在浅目录，原先一律走联接白白慢一倍多"""
    return any(len(ntpath.abspath(str(p))) + DEPTH >= MAX_PATH for p in paths if p)


def enter(*paths):
    """给这些工作区建短入口；→ {原路径: 短路径}，不需要（路径够短，见 needed）或建不了 → None（已打印原因）。设 S2A_SHORT_ROOTS，进程退出时拆。
    入口目录按 entry_dirs() 依次试：建好后隔着每个联接建一个探测目录，建不了就拆掉、换下一个候选目录"""
    full = [ntpath.abspath(str(p)) for p in paths if p]
    if not needed(full):
        print(f"工作区路径够短（最长 {max(map(len, full), default=0)} 字符），直接用原路径、不建短入口", file=sys.stderr)
        return None
    roots = entry_dirs()
    if not roots:
        print("【黄】没有 LOCALAPPDATA，建不了短路径入口，仍用长路径", file=sys.stderr)
        return None
    for i, root in enumerate(roots):
        got = _enter_at(root, full)
        if got is None:
            continue
        mapping, made = got
        if all(_usable(link) for link in made):
            os.environ[ENTRY_ENV] = root
            atexit.register(leave, made)
            return mapping
        for link in made:
            remove_entry(link)
        os.environ.pop(ENV, None)
        nxt = roots[i + 1] if i + 1 < len(roots) else None
        print(f"【黄】隔着短路径入口（{root}）建不了目录（安全软件 / 沙盒拦着？）" + (f"，改用 {nxt}" if nxt else "，仍用长路径"), file=sys.stderr)
    return None


def _enter_at(root, full):
    """在 root 下给 full 建入口；→ (映射, 建出的联接)，建不了 → None（已打印原因）"""
    import _winapi
    made = []
    try:
        if not _is_ntfs(root):
            print("【黄】应用数据所在卷不是 NTFS，建不了目录联接，仍用长路径", file=sys.stderr)
            return None
        os.makedirs(root, exist_ok=True)
        sweep(root)
        rows, mapping = [], {}
        for p in full:
            os.makedirs(p, exist_ok=True)
        for target in junction_targets(full, root):
            for code in codes(target):
                link = ntpath.join(root, code)
                if os.path.lexists(link):
                    continue   # 被另一个任务占用，顺延
                try:
                    with open(link + ".pid", "x", encoding="ascii") as f:
                        f.write(str(os.getpid()))
                except FileExistsError:
                    continue   # 另一个任务刚占了这个短号（或残留还活着），顺延；不让整次退回长路径（审计 P2-217）
                made.append(link)
                _winapi.CreateJunction(target, link)
                rows.append(f"{target}\t{link}")
                break
            else:
                raise OSError("短号用尽")
        table = parse_table("\n".join(rows))
        for p in full:
            mapping[p] = to_short(p, table)
    except OSError as error:
        for link in made:
            remove_entry(link)
        print(f"【黄】建不了短路径入口（{error}），仍用长路径", file=sys.stderr)
        return None
    os.environ[ENV] = "\n".join(rows)
    return mapping, made


def leave(links):
    os.environ.pop(ENV, None)
    os.environ.pop(ENTRY_ENV, None)
    for link in links:
        try:
            remove_entry(link)
        except OSError:
            pass


if __name__ == "__main__":   # 启动器空闲时扫崩溃残留：python -m pack.orch.shortroot sweep
    if sys.argv[1:] == ["sweep"]:
        print(f"拆掉残留入口 {sweep()} 个")
    else:
        sys.exit("用法：python -m pack.orch.shortroot sweep")
