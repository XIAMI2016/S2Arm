#!/usr/bin/env python3
# 门禁覆盖：graphics/tools/direct/cs_pipelines.py graphics/tools/direct/base_pipelines.py
# cs_pipelines.single_fn_lib：从整段 metallib 逐字节切出单函数库（随包 / 计算管线交给 metal-tt 的库，12-09 起不再经 metallib 重包：
#   Xcode 27.1 的 metallib 把模块里的 producer 串改成自己的版本，HASH 随之变，设备按原 HASH 查归档就不命中，校验不过又全退回整段库）。
# 期望按构造写死、不跑被测实现：本测试自己按 metallib 排布拼一个三函数库，再用同一个拼法拼「只含第 i 个函数、偏移全 0」的库，
#   切出来的必须与它逐字节相同（HASH、名字、模块字节、该函数那一片公开 / 私有元数据都原样，文件头里的长度与各区段偏移重算）。
import hashlib, os, struct, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from cs_pipelines import single_fn_lib, lib_functions

PREFIX = b'MTLB' + bytes.fromhex('010002000800008212000000')   # 魔数 + 版本 / 平台字段（12 字节），切出来原样保留

def tag(t, v): return t + struct.pack('<H', len(v)) + v

def build(fns):
    """fns：[(名字, 公开元数据, 私有元数据, 模块)] → metallib 字节（各函数按次序紧排，OFFT = 各自在三个区段里的起点）"""
    ents, po, qo, mo = [], 0, 0, 0
    for name, pub, prv, mod in fns:
        body = (tag(b'NAME', name.encode() + b'\0') + tag(b'TYPE', b'\x01') + tag(b'HASH', hashlib.sha256(mod).digest())
                + tag(b'MDSZ', struct.pack('<Q', len(mod))) + tag(b'OFFT', struct.pack('<3Q', po, qo, mo)) + tag(b'VERS', bytes.fromhex('0200070003000200')) + b'ENDT')
        ents.append(struct.pack('<I', 4 + len(body)) + body); po += len(pub); qo += len(prv); mo += len(mod)
    fl = struct.pack('<I', len(fns)) + b''.join(ents); gap = b'ENDTENDT'
    pub = b''.join(f[1] for f in fns); prv = b''.join(f[2] for f in fns); bc = b''.join(f[3] for f in fns)
    o_pub = 88 + len(fl) + len(gap); o_prv = o_pub + len(pub); o_bc = o_prv + len(prv); total = o_bc + len(bc)
    return PREFIX + struct.pack('<Q', total) + struct.pack('<8Q', 88, len(fl), o_pub, len(pub), o_prv, len(prv), o_bc, len(bc)) + fl + gap + pub + prv + bc

fns = [(f'fn{i}', b'PUB%d' % i * (i + 2), b'\x04\x00\x00\x00ENDT' + b'P%d' % i, os.urandom(100 + 37 * i)) for i in range(3)]
whole = build(fns); bad = 0
def ck(name, ok):
    global bad; bad += not ok; print(('✓ ' if ok else '✗ ') + name)

for i, f in enumerate(fns):
    got = single_fn_lib(whole, f[0])
    ck(f'① 切出 {f[0]}（第 {i + 1} / 3 个）与按构造拼的单函数库逐字节相同', got == build([f]))
    h, o, sz = lib_functions(got)[f[0]]
    ck(f'② {f[0]} 切出后 HASH = 原 HASH、模块字节不变', h == hashlib.sha256(f[3]).hexdigest() and got[o:o + sz] == f[3])
for name, b, want in (('库里没有的函数', whole, 'fn9'), ('模块被改过（HASH 对不上）', whole[:-1] + bytes([whole[-1] ^ 1]), 'fn2'), ('不是 metallib', b'XXXX' + whole[4:], 'fn0')):
    try: single_fn_lib(b, want); ck(f'③ {name} → ValueError', False)
    except ValueError: ck(f'③ {name} → ValueError', True)
print(f't_single_fn_lib：{bad} 项失败'); sys.exit(1 if bad else 0)
