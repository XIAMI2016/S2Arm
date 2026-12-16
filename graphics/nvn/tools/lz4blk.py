"""LZ4 块解压（NSO 段用）：装了 python-lz4 就用它（快），没装用这里的纯 Python 解码（格式公开：字面量长度 / 匹配长度令牌 + 2 字节小端回看距离）。
10-25 #220 入列车红在 gate-host 的 direct_profile_test「No module named 'lz4'」：本机与 gate-host 的 Homebrew python3 都没装 lz4，贡献者机器也一样，所以工具不硬依赖 C 扩展。"""
import ctypes
import os


def lz4_block(src, size):
    """src 解成 size 字节；长度对不上 / 回看越界抛 ValueError"""
    try:
        import lz4.block
        return lz4.block.decompress(src, uncompressed_size=size)
    except ImportError:
        pass
    out = bytearray(); i, n = 0, len(src)
    while i < n:
        t = src[i]; i += 1; ln = t >> 4
        if ln == 15:
            while True:
                b = src[i]; i += 1; ln += b
                if b != 255: break
        out += src[i:i + ln]; i += ln
        if i >= n: break
        off = src[i] | src[i + 1] << 8; i += 2; ml = (t & 15) + 4
        if (t & 15) == 15:
            while True:
                b = src[i]; i += 1; ml += b
                if b != 255: break
        if not 0 < off <= len(out): raise ValueError(f'LZ4 块：第 {len(out)} 字节处回看距离 {off} 越界')
        st = len(out) - off
        if off >= ml: out += out[st:st + ml]
        else:
            for k in range(ml): out.append(out[st + k])
    if len(out) != size: raise ValueError(f'LZ4 块：解出 {len(out)} 字节，应为 {size}')
    return bytes(out)


_LIB = []


def lz4_block_into(src, dst, at, size):
    """src 解成 size 字节，直接写进 dst[at:at + size]（dst 是 bytearray 等可写缓冲）。
    设了 S2A_LZ4_LIB（手机：改写器库里编进的 LZ4；沙盒判官走 App 入口时同）就调 LZ4_decompress_safe 直接解进目标，不经中间 bytes；
    没设按 lz4_block 解出来再拷进去（Mac / gate 上的工具，内存不是瓶颈）。长度对不上抛 ValueError。"""
    p = os.environ.get("S2A_LZ4_LIB")
    if not p:
        dst[at:at + size] = lz4_block(bytes(src), size)
        return
    if not _LIB:
        f = ctypes.CDLL(p).LZ4_decompress_safe
        f.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
        f.restype = ctypes.c_int
        _LIB.append(f)
    if at < 0 or at + size > len(dst):
        raise ValueError(f"LZ4 块：目标区 [{at:#x}, {at + size:#x}) 越出缓冲（{len(dst):#x}）")
    # 源：bytes 取只读指针；可写缓冲（bytearray / 其 memoryview 切片）就地取址——都不复制
    sp = src if isinstance(src, bytes) else ctypes.addressof((ctypes.c_char * len(src)).from_buffer(src))   # bytes 经 c_void_p 参数直接传只读指针（不复制）
    n = _LIB[0](sp, ctypes.addressof((ctypes.c_char * size).from_buffer(dst, at)), len(src), size)
    if n != size:
        raise ValueError(f"LZ4 块：解出 {n} 字节，应为 {size}")
