# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""产物根里不可变的游戏输入（RomFS 镜像 romfs.std）：克隆不了就只读引用，不整份实拷（pack/roots.sh root_share 调）。

  share_std.py share <源文件> <目标>   克隆（Mac clonefile / Linux FICLONE）→ 打印「克隆」；卷不支持克隆（exFAT、HFS+、ext4、跨卷）→
                                       目标建成指向源真实路径的绝对软链，同目录写身份记录 .romfs.std.src（真实路径、大小、修改时间），打印「软链」
  share_std.py check <版本目录>        romfs.std 是带身份记录的软链：目标还在、是普通文件、大小和修改时间同记录 → 0；否则打一行【红】写明是哪个文件、
                                       哪项变了 → 1。不是软链 / 没有记录（一键出包 --consume 的软链不写记录，见 roots.sh _root_std_link）→ 0

12-15 一位玩家（一款大型 3D 游戏，存放位置 exFAT）：Mac 上 exFAT 不能克隆、不能建硬链接，原先克隆失败退回整份复制，产物根每开一个阶段版本整拷一遍 16 GB 的
romfs.std（现行、上一版、在写的 .tmp 同时在，峰值比解包多 3 份），出包写满盘。安卓 App（--consume）12-06 起已经软链，这里补的是不设 --consume 的路。
软链的前提：源（共用解包 build/<款>/extract 里那份）出包期间不改不删。解包重做是删掉重写（新文件）；源在玩家游戏库里、不设只读，
所以每个阶段开工（root_begin）都按身份记录核一遍：断了 / 换了内容当场报红中止，不让阶段读到别的东西或空文件。
"""
import ctypes
import errno
import json
import os
import stat
import sys

REC = '.romfs.std.src'
NO_CLONE = {errno.EXDEV, errno.ENOTSUP, errno.EOPNOTSUPP, errno.EINVAL, errno.ENOTTY, errno.EPERM}


def _clone(src, dst):
    """→ True 克隆成了；False 卷不支持（调用方改软链）；别的错误照抛"""
    if sys.platform == 'darwin':
        libc = ctypes.CDLL(None, use_errno=True)
        libc.clonefile.argtypes, libc.clonefile.restype = (ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32), ctypes.c_int
        if libc.clonefile(os.fsencode(src), os.fsencode(dst), 0) == 0:
            return True
        e = ctypes.get_errno()
        if e in NO_CLONE:
            return False
        raise OSError(e, os.strerror(e), dst)
    if sys.platform.startswith('linux'):
        import fcntl
        with open(src, 'rb') as s, open(dst, 'xb') as d:
            try:
                fcntl.ioctl(d.fileno(), 0x40049409, s.fileno())   # FICLONE
                ok = True
            except OSError as e:
                if e.errno not in NO_CLONE:
                    raise
                ok = False
        if ok:
            st = os.stat(src)
            os.utime(dst, ns=(st.st_atime_ns, st.st_mtime_ns))
            return True
        os.unlink(dst)
        return False
    return False


def identity(path):
    st = os.stat(path)
    return {'size': st.st_size, 'mtime_ns': st.st_mtime_ns}


def share(src, dst):
    real = os.path.realpath(src)
    if not os.path.isfile(real):
        raise SystemExit(f'【红】romfs.std 的源 {src} 不是普通文件（解析到 {real}）')
    rec = os.path.join(os.path.dirname(dst), REC)
    for p in (dst, rec):
        if os.path.lexists(p):
            os.unlink(p)
    if _clone(real, dst):
        return '克隆'
    os.symlink(real, dst)
    with open(rec + '.tmp', 'w', encoding='utf-8') as f:
        json.dump(dict(path=real, **identity(real)), f, ensure_ascii=False)
    os.replace(rec + '.tmp', rec)
    # 不给源去写位：源在玩家看得见的游戏库里，只读会让玩家在访达里删不掉（同 roots.sh 玩家机不封 RomFS 存储）；靠 check 核身份
    return '软链'


def check(root):
    std, rec = os.path.join(root, 'romfs.std'), os.path.join(root, REC)
    if not os.path.islink(std) or not os.path.isfile(rec):
        return None
    want = json.load(open(rec, encoding='utf-8'))
    target = os.readlink(std)
    if target != want['path']:
        return f'{std} 指向 {target}，身份记录是 {want["path"]}'
    try:
        st = os.stat(target)
    except OSError as e:
        return f'{std} 指向的 {target} 不在了（{e.strerror}）：共用解包被删或改名'
    if not stat.S_ISREG(st.st_mode):
        return f'{std} 指向的 {target} 不是普通文件'
    have = identity(target)
    diff = [f'{k} 记 {want[k]}、现 {have[k]}' for k in ('size', 'mtime_ns') if want.get(k) != have[k]]
    if diff:
        return f'{std} 指向的 {target} 内容换了（{"；".join(diff)}）：共用解包被重做过'
    return None


def main(argv):
    if len(argv) == 3 and argv[0] == 'share':
        print(share(argv[1], argv[2]))
        return 0
    if len(argv) == 2 and argv[0] == 'check':
        bad = check(argv[1])
        if bad:
            print(f'【红】产物根的 romfs.std 软链失效：{bad}。要重新出包（从解包重做）')
            return 1
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
