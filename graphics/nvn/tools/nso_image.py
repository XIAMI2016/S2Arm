"""NSO → 内存映像（仓库 Python 读 NSO 段的共用加载器；wide_scan / fn_match / addr_need / profile_guess / nso_syms 都走这里）。

按段现读：只读 0x100 字节头，映像一次分配到位，各段从文件 readinto 一个复用的压缩缓冲、再直接解进映像对应位置（lz4blk.lz4_block_into），
不整份读文件、不逐段新建 bytes 再拼、不在末尾 bytes(img) 再复制一份。手机出包是一个常驻进程，Apple malloc 释放的大块不还给系统，
所以峰值就是之后各段的常驻底：原先一次加载同时活着「整份文件 + 每段解压临时 + 映像 + bytes 副本」，现在只有「映像 + 最大的一段压缩数据」。

ZBIC（标志 0x80，22.0.0 起）照旧整份交 tools/nso_plain.py 规整（要起 nx_unpack 子进程，只在 Mac / 出包机上；手机解包段已规整过，走不到）。

用法：from nso_image import load;  img, h = load(path, bss=False)
  img：bytearray，长度 = 末段内存偏移 + 末段大小（bss=True 再加 bss 大小）；h：Header（flags、segs[(文件偏移, 内存偏移, 大小, 压缩大小)]、build_id 32 字节、bss）。
不是 NSO 抛 NotNso（ValueError）；截断 / 解压长度不对抛 ValueError。"""
import io
import os
import struct
import sys
from collections import namedtuple

from lz4blk import lz4_block_into

ZBIC = 0x80
Header = namedtuple("Header", "flags segs build_id bss")


class NotNso(ValueError):
    pass


def _plain(raw, name):
    tools = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools"))
    if tools not in sys.path:
        sys.path.insert(0, tools)
    from nso_plain import plain
    return plain(raw, name)


def header(b):
    if len(b) < 0x100 or bytes(b[:4]) != b"NSO0":
        raise NotNso("不是 NSO")
    csz = struct.unpack_from("<III", b, 0x60)
    segs = tuple(struct.unpack_from("<III", b, 0x10 + 0x10 * i) + (csz[i],) for i in range(3))
    return Header(struct.unpack_from("<I", b, 0xC)[0], segs, bytes(b[0x40:0x60]), struct.unpack_from("<I", b, 0x3C)[0])


def _readinto(f, buf, n, what):
    mv, got = memoryview(buf)[:n], 0
    while got < n:
        k = f.readinto(mv[got:])
        if not k:
            raise ValueError(f"NSO {what} 截断：读到 {got} 字节，应为 {n}")
        got += k


def load(path, bss=False):
    f = open(path, "rb")
    try:
        h = header(f.read(0x100))
        if h.flags & ZBIC:
            f.seek(0)
            raw = _plain(f.read(), str(path))
            f.close()
            f = io.BytesIO(raw)
            h = header(raw[:0x100])
        img = bytearray(h.segs[2][1] + h.segs[2][2] + (h.bss if bss else 0))
        comp = [csz for i, (_, _, _, csz) in enumerate(h.segs) if h.flags >> i & 1]
        buf = bytearray(max(comp)) if comp else None   # 各压缩段复用同一块
        for i, (fo, mo, sz, csz) in enumerate(h.segs):
            f.seek(fo)
            if h.flags >> i & 1:
                _readinto(f, buf, csz, f"段 {i}")
                lz4_block_into(memoryview(buf)[:csz], img, mo, sz)
            else:
                _readinto(f, memoryview(img)[mo:mo + sz], sz, f"段 {i}")
        return img, h
    finally:
        f.close()
