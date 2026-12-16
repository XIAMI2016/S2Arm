#!/bin/bash
# pak 条目随机读取器单测（UePak.cs 的 Pak.Source：ReadAt / Length）：bash tests/ue_pak_source_test.sh
# 期望（按 UE pak v11 公开布局手拼，期望值就是拼进去的原文，不跑被测读取器算）：
#   一个 pak 里四种条目：① 未压缩 ② 加密未压缩（AES-256-ECB，按 16 字节对齐）③ 分块压缩（zlib、4096 字节一块、3.5 块跨块）
#   ④ 加密 + 分块压缩（单块、原长不足一块）
#   对每个条目：整块读出的字节 = 原文；读取器在任意偏移（0/1/7/15/16、块边界前后、中点、末尾）读任意长度（含跨块、跨 AES 边界）
#   的字节 = 原文同位置切片；清单里的原长 / 存储长 / 压缩方式 / 加密标志与手拼的一致。
# C# 控制台：默认用 ue_cli 的 Release 构建（S2A_UE_CLI 可指定 AOT 二进制或“dotnet <dll>”）
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); bad=0
PY=${S2A_PY:-$HOME/.s2arm/venv/bin/python3}
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
DN=${DOTNET:-$HOME/.dotnet/dotnet}
CLI=${S2A_UE_CLI:-}
if [ -z "$CLI" ]; then
  if ! "$DN" build "$H/pack/onphone/native_extract/ue_orch/ue_cli/ue_cli.csproj" -c Release -nodeReuse:false -p:UseSharedCompilation=false > "$T/build.log" 2>&1; then
    echo "不通：ue_cli 构建失败（$T/build.log）"; exit 1
  fi
  CLI="$DN $H/pack/onphone/native_extract/ue_orch/ue_cli/bin/Release/net10.0/ue_cli.dll"
fi
read -r -a CMD <<< "$CLI"

"$PY" - "$T" <<'PY'
import os, struct, sys, zlib
from Crypto.Cipher import AES
T = sys.argv[1]; os.makedirs(f'{T}/src', exist_ok=True)
KEY = bytes(range(32))
def enc(b):
    b = b + b'\0' * ((16 - len(b) % 16) % 16)
    return AES.new(KEY, AES.MODE_ECB).encrypt(b)
def fstr(s):
    b = s.encode() + b'\0'; return struct.pack('<i', len(b)) + b
def align(n): return (n + 15) & ~15

plain = bytes((i * 37 + 11) & 0xff for i in range(5000))
encraw = bytes((i * 53 + 7) & 0xff for i in range(1000))
blkraw = bytes((i * 29 + 3) & 0xff for i in range(4096 * 3 + 1234))   # 3.5 块
blkenc = bytes((i * 17 + 5) & 0xff for i in range(2000))              # 单块、不足一块
items = [('G/plain.bin', plain, 'plain'), ('G/enc.bin', encraw, 'enc'),
         ('G/blk.bin', blkraw, 'blk'), ('G/blkenc.bin', blkenc, 'blkenc')]
BS = 4096
data = b''; records = []; offs = []
for name, raw, kind in items:
    off = len(data)
    offs.append(sum(len(r) for r in records))   # 该条目在索引条目区里的字节偏移
    if kind in ('plain', 'enc'):
        payload = enc(raw) if kind == 'enc' else raw
        data += b'\0' * 53 + payload
        bits = (1 << 29) | (1 << 30) | (1 << 31) | ((1 << 22) if kind == 'enc' else 0)
        records.append(struct.pack('<III', bits, off, len(raw)))
    else:
        zs = [zlib.compress(raw[i:i + BS]) for i in range(0, len(raw), BS)]
        nblk = len(zs); bsz = BS >> 11
        payload = b''.join(enc(z) if kind == 'blkenc' else z for z in zs)
        data += b'\0' * (53 + 4 + 16 * nblk) + payload
        bits = bsz | (nblk << 6) | (1 << 23) | (1 << 29) | (1 << 30) | (1 << 31) | ((1 << 22) if kind == 'blkenc' else 0)
        records.append(struct.pack('<IIII', bits, off, len(raw), len(payload)) + b''.join(struct.pack('<I', len(z)) for z in zs))
    open(f'{T}/src/{os.path.basename(name)}', 'wb').write(raw)
# 完整目录索引：一个目录 G/，每个文件 → 条目序号
fd = struct.pack('<i', 1) + fstr('G/') + struct.pack('<i', len(items))
fd += b''.join(fstr(os.path.basename(n)) + struct.pack('<i', offs[i]) for i, (n, _, _) in enumerate(items))
fd_off = len(data); data += fd
encs = b''.join(records)
idx = fstr('../../../') + struct.pack('<iQ', len(items), 0) + struct.pack('<i', 0) + struct.pack('<iQQ', 1, fd_off, len(fd))
idx += b'\0' * 20 + struct.pack('<i', len(encs)) + encs + struct.pack('<i', 0)
io = len(data); data += idx
names = b'Zlib'.ljust(32, b'\0') + b'\0' * 128
foot = b'\0' * 16 + b'\0' + struct.pack('<IIQQ', 0x5A6F12E1, 11, io, len(idx)) + b'\0' * 20 + names
open(f'{T}/g.pak', 'wb').write(data + foot)
open(f'{T}/key.hex', 'w').write(KEY.hex())
PY
ck "手拼 pak 成功" "[ -f $T/g.pak ]"

"${CMD[@]}" pak-rnd "$T/g.pak" "$T/out" --key "$(cat "$T/key.hex")" > "$T/rnd.log" 2>&1
ck "读取器（pak-rnd）rc=0" "[ $? -eq 0 ]"

"$PY" - "$T" <<'PY'
import os, sys
T = sys.argv[1]; bad = 0
def chk(c, m):
    global bad
    print(('通 ' if c else '不通 ') + m)
    if not c: bad = 1
names = ['plain.bin', 'enc.bin', 'blk.bin', 'blkenc.bin']
raw = {n: open(f'{T}/src/{n}', 'rb').read() for n in names}
kind = {'plain.bin': ('', 0), 'enc.bin': ('', 1), 'blk.bin': ('Zlib', 0), 'blkenc.bin': ('Zlib', 1)}
lines = [l.rstrip('\n').split('\t') for l in open(f'{T}/out/index.txt')]
full = [l for l in lines if l[0] == 'full']; wins = [l for l in lines if l[0] == 'win']
chk(len(full) == 4 and len(wins) > 40, f'清单条数（整块 4、窗口 {len(wins)}）')
for l in full:
    i = int(l[1]); path = l[2]; name = os.path.basename(path); rawlen = int(l[3]); size = int(l[4]); meth = l[5]; encf = int(l[6]); sha = l[7]
    r = raw[name]; exp_meth, exp_enc = kind[name]
    chk(name == names[i], f'{name}：条目名与手拼一致（{path}）')
    chk(rawlen == len(r) and meth == exp_meth and encf == exp_enc, f'{name}：原长/方式/加密标志（{rawlen}/{meth}/{encf}）')
    got = open(f'{T}/out/full.{i}.bin', 'rb').read()
    chk(got == r, f'{name}：整块读 = 原文')
    chk(sha == __import__('hashlib').sha1(r).hexdigest(), f'{name}：整块读 SHA-1 = 原文 SHA-1')
    if exp_meth == 'Zlib':
        chk(size < rawlen, f'{name}：存储长 {size} < 原长 {rawlen}（确实是压缩条目）')
    else:
        chk(size == rawlen, f'{name}：存储长 = 原长')
for l in wins:
    i = int(l[1]); off = int(l[2]); n = int(l[3]); name = names[i]
    got = open(f'{T}/out/at.{i}.{off}.{n}.bin', 'rb').read()
    chk(got == raw[name][off:off + n], f'{name}：偏移 {off} 读 {n} 字节 = 原文切片')
print('BAD' if bad else 'OK')
sys.exit(1 if bad else 0)
PY
ck "逐条比对（整块 / 任意偏移 / 跨块）" "[ $? -eq 0 ]"
if [ $bad -ne 0 ]; then echo "有不通项（临时目录 ${T}）"; else rm -rf "$T"; fi
exit $bad
