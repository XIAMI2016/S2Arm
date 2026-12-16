# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""lz4.block.decompress(data, uncompressed_size=N)：同 python-lz4 的块解压口径（解出长度必须正好 N，否则抛 LZ4BlockError）"""
import ctypes
import os


class LZ4BlockError(Exception):
    pass


_F = []


def _fn():
    if not _F:
        p = os.environ.get("S2A_LZ4_LIB")
        if not p:
            raise ImportError("S2A_LZ4_LIB 没设：不知道去哪个库找 LZ4_decompress_safe")
        f = ctypes.CDLL(p).LZ4_decompress_safe
        f.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
        f.restype = ctypes.c_int
        _F.append(f)
    return _F[0]


def decompress(source, uncompressed_size=-1, return_bytearray=False, dict=None):  # noqa: A002 —— 与 python-lz4 同名参数
    if dict is not None or uncompressed_size is None or uncompressed_size < 0:
        raise LZ4BlockError("替身只支持给定 uncompressed_size、不带字典的块解压")
    src = bytes(source)
    dst = ctypes.create_string_buffer(uncompressed_size)
    n = _fn()(src, dst, len(src), uncompressed_size)
    if n != uncompressed_size:
        raise LZ4BlockError(f"LZ4 块解压失败：返回 {n}，应为 {uncompressed_size}")
    return bytearray(dst.raw) if return_bytearray else dst.raw
