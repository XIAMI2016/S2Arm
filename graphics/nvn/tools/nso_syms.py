#!/usr/bin/env python3
"""Compare the SDK surface of two Switch games: dynamic symbols of NSO modules + this repo's HLE hook names.
Usage: nso_syms.py <repo dm/host dir> <gameA ExeFS | -> <gameB ExeFS>   (A = the game the host already supports, B = the new one; - = no reference game, compare with the host hooks only)
dm/games/profile_guess.py imports it (dynsyms, host_hooks) to guess a provisional profile."""
import collections, glob, os, re, struct, sys
import nso_image   # NSO 映像共用加载器（按段现读，graphics/nvn/tools/nso_image.py）

def load(path):
    """三段解好铺成映像（含 bss）；按段现读，见 nso_image.py。返回 bytearray"""
    return nso_image.load(path, bss=True)[0]

def is_32(img):   # 32 位（aarch32）NSO：按 64 位读动态段找不到符号表 / 字符串表（dynsyms 同一判据）
    mod0 = struct.unpack_from('<I', img, 4)[0]; dyn = mod0 + struct.unpack_from('<i', img, mod0 + 4)[0]; tags = set()
    for i in range(4096):
        t = struct.unpack_from('<q', img, dyn + i * 16)[0]
        if t == 0: break
        tags.add(t)
    return not (5 in tags and 6 in tags)

def dynsyms(img):
    mod0 = struct.unpack_from('<I', img, 4)[0]
    assert img[mod0:mod0 + 4] == b'MOD0', 'no MOD0'
    dyn = mod0 + struct.unpack_from('<i', img, mod0 + 4)[0]
    def read(fmt, step):   # 动态段 → {标签: 值}（每种标签取第一项）
        tags = {}
        for i in range(4096):
            t, v = struct.unpack_from(fmt, img, dyn + i * step)
            if t == 0: break
            tags.setdefault(t, v)
        return tags
    tags = read('<qQ', 16); b32 = 6 not in tags or 5 not in tags
    if b32: tags = read('<iI', 8)   # 32 位游戏（aarch32 的 NSO：新超级马力欧兄弟 U 豪华版、怪物猎人 XX 等）：Elf32_Dyn 8 字节、Elf32_Sym 16 字节
    symtab, strtab = tags[6], tags[5]
    ent = 16 if b32 else 24
    n = struct.unpack_from('<I', img, tags[4] + 4)[0] if 4 in tags else (strtab - symtab) // ent
    out = []
    for i in range(1, n):
        if b32: name, value, size, info, other, shndx = struct.unpack_from('<IIIBBH', img, symtab + i * 16)
        else: name, info, other, shndx, value, size = struct.unpack_from('<IBBHQQ', img, symtab + i * 24)
        s = img[strtab + name:img.index(b'\0', strtab + name)].decode('latin1')
        if s: out.append((s, shndx != 0, info >> 4))
    return out

def imports(exefs, mod='main'): return {s for s, defined, _ in dynsyms(load(os.path.join(exefs, mod))) if not defined}
def exports(exefs, mod='sdk'): return {s for s, defined, bind in dynsyms(load(os.path.join(exefs, mod))) if defined and bind in (1, 2)}

def area(s):
    m = re.match(r'_ZN(?:K)?2nn(\d+)(\w+)', s)
    if m: n = int(m.group(1)); return 'nn::' + m.group(2)[:n]
    if s.startswith('nvn'): return 'nvn'
    if s.startswith('_Z'): return 'other C++'
    return 'C / libc'

def host_hooks(host, forced=True):
    """The names the host resolves imports to: HLE / HLE_FORCE hooks in dm/host/*.c and dm/gfx's (nn::vi, nv::, NVN), the libc passthrough table (hle_table.c L), the Vulkan layer (VK / VKB in dm/gfx/vk/*.m).
    forced=False leaves out the HLE_FORCE hooks: some wrap the module's own function (glslcCompile), so the module that defines it is still needed"""
    hooks = set()
    for f in glob.glob(os.path.join(host, '*.c')) + glob.glob(os.path.join(host, '../gfx/*.c')) + glob.glob(os.path.join(host, '../gfx/nvn/*.c')):
        with open(f, encoding='utf-8', errors='replace') as fh: t = fh.read()
        hooks |= set(re.findall(r'\bHLE\(\s*"([^"]+)"', t))
        if forced: hooks |= set(re.findall(r'\bHLE_FORCE(?:_BIG)?\(\s*"([^"]+)"', t))
        if os.path.basename(f) == 'hle_table.c': hooks |= set(re.findall(r'\bL\((\w+)\)', t))
    for f in glob.glob(os.path.join(host, '../gfx/vk/*.m')):
        with open(f, encoding='utf-8', errors='replace') as fh: hooks |= set(re.findall(r'^VKB?\((vk\w+),', fh.read(), re.M))
    return hooks

if __name__ == '__main__':
    host, A, B = sys.argv[1:4]
    hooks = host_hooks(host)
    ia, ib, eb = (set() if A == '-' else imports(A)), imports(B), exports(B)   # A = -: no reference game, compare with the host hooks only
    print('HLE hooks in host:', len(hooks), '| present in new game sdk exports:', len(hooks & eb))
    print('main imports: old game %d, new game %d, shared %d, new-only %d' % (len(ia), len(ib), len(ia & ib), len(ib - ia)))
    new = ib - ia
    by = collections.Counter(area(s) for s in new); allb = collections.Counter(area(s) for s in ib)
    print('\nnew game main imports by area (total / not imported by old game):')
    for k, v in allb.most_common(40): print('  %-22s %5d / %4d' % (k, v, by.get(k, 0)))
    print('\nexamples of new-only imports per area:')
    for k, _ in by.most_common(14):
        ex = sorted(s for s in new if area(s) == k)[:4]; print('  ' + k + ': ' + ', '.join(ex))
