#!/bin/bash
# 门禁覆盖：compat/tree/src/Ryujinx.Graphics.Shader/Translation/Optimizations/* translator/dmsh_xlate/* translator/dmsh_xlate_bin/* tests/dmsh_guarded_handle_test.sh
# 守卫条件下拼成的贴图句柄要还原成具体槽（约 3 秒）：bash tests/dmsh_guarded_handle_test.sh [dmsh_xlate.dll]
# 编译器把「if (P) { h = c2[贴图字]; h |= c2[采样器字]; 取样(h) }」拆成几段各带 @P 的指令，h 的寄存器在 P 外还装着别的值；SSA 后读处的 h 隔着几层 phi。
#   原先只比最上一层条件，追不到就退成整池数组（贴图池 2^20 + 采样器池 2^12）；GuardedValue 按支配关系 + 分支条件追到唯一来源。
# 合成片元着色器（Maxwell 编码按 compat/tree Decoders/InstTable.cs、InstDecoders.cs 手拼，期望按程序语义手推，不跑被测实现）：
#   ① 写、拼、读都在 @P，中间 @!P 又拿同一个寄存器装别的值 → 恰一张：c2 的字 23 与字 86 拼成的槽，数组 1
#   ② 写在 @(A && !B) 下，读处先跳过 B、再 @A            → 同上（条件要拆与 / 非才对得上）
#   ③ 反例：写在 @A 下、读在 @B 下（两个无关条件）       → 旧值到得了读处，必须照旧整池
#   ④ 反例：写在 @A 下、读处无条件                       → 同上
#   ⑤ 反例：循环里条件每圈重算，上一圈的真不能拿来排除这一圈的来源 → 第二圈起读到的是改写过的值，必须照旧整池
# 旧代码反证：传改动前的 dmsh_xlate.dll，①② 必红，③④⑤ 照常通。
set -u; H=$(cd "$(dirname "$0")/.." && pwd); PY=${S2A_PY:-$HOME/.s2arm/venv/bin/python3}
[ -x "$PY" ] || PY=$(command -v python3) || { echo "dmsh_guarded_handle_test：缺 Python，环境未就绪（退出 75）"; exit 75; }
DN=${DOTNET:-$HOME/.dotnet/dotnet}; [ -x "$DN" ] || DN=$(command -v dotnet) || { echo "dmsh_guarded_handle_test：缺 dotnet，环境未就绪（退出 75）"; exit 75; }
DLL=${1:-$H/translator/dmsh_xlate_bin/dmsh_xlate.dll}
T=$(mktemp -d "${TMPDIR:-/tmp}/t_guarded_handle.XXXXXX"); trap 'rm -rf "$T"' EXIT
"$PY" - "$T" "$DN" "$DLL" <<'PYEOF'
import json, os, struct, subprocess, sys
T, DN, DLL = sys.argv[1:4]
PT = 7
SCHED = 0x001F8000FC0007E0
EXIT = 0xE30000000007000F
EQ, NE = 2, 5
def cb(slot, word): return (slot << 34) | (word << 20)
def movc(rd, slot, word): return (0b0100110010011 << 51) | (0xF << 39) | cb(slot, word) | (PT << 16) | rd
def orc(rd, ra, slot, word): return (0b0100110001000 << 51) | (PT << 48) | (1 << 41) | cb(slot, word) | (PT << 16) | (ra << 8) | rd
def iadd32i(rd, ra, imm): return (0b0001110 << 57) | ((imm & 0xFFFFFFFF) << 20) | (PT << 16) | (ra << 8) | rd
def mov32i(rd, imm): return (0b000000010000 << 52) | ((imm & 0xFFFFFFFF) << 20) | (PT << 16) | (0xF << 12) | rd
def isetpc(pd, ra, cmp, slot, word): return (0b010010110110 << 52) | (cmp << 49) | (PT << 39) | cb(slot, word) | (PT << 16) | (ra << 8) | (pd << 3) | PT
def and_not(pd, pa, pb): return (0b0101000010010 << 51) | (PT << 39) | (pb << 29) | (1 << 32) | (PT << 16) | (pa << 12) | (pd << 3) | PT   # pd = pa && !pb
def texb(rd, ra, rb): return (0b1101111010 << 54) | (PT << 51) | (0xF << 31) | (2 << 28) | (rb << 20) | (PT << 16) | (ra << 8) | rd   # 2D、写 RGBA
def at(p, op, inv=False): return (op & ~(0xF << 16)) | (p << 16) | (int(inv) << 19)   # @P / @!P
def frag(ops):
    """ops：指令字、标签名、(谓词, 取反, 标签名) 的跳转；每 3 条前插一条调度字，跳转偏移从下一条指令起算"""
    words, labels = [], {}
    for op in ops + [EXIT]:
        if isinstance(op, str): labels[op] = len(words)
        else: words.append(op)
    addr = lambda i: (i // 3) * 32 + 8 + (i % 3) * 8
    words = [w if isinstance(w, int) else
             (0b111000100100 << 52) | (((addr(labels[w[2]]) - addr(i) - 8) & 0xFFFFFF) << 20) | (int(w[1]) << 19) | (w[0] << 16) | 0xF for i, w in enumerate(words)]
    words += [EXIT] * (-len(words) % 3)
    sph = bytearray(0x50)
    struct.pack_into('<I', sph, 0, 2 | (3 << 5) | (5 << 10))   # SPH v3、片元
    struct.pack_into('<I', sph, 72, 0xF)                        # 目标 0 写 RGBA（R0..R3）
    return bytes(sph) + b''.join(struct.pack('<4Q', SCHED, *words[i:i + 3]) for i in range(0, len(words), 3))
# R5 = 判断用的值，R4 先装一个追不到槽的旧值，R6 / R7 坐标；P0 = A，P1 = B
head = [movc(5, 3, 1), isetpc(0, 5, EQ, 3, 2), isetpc(1, 5, NE, 3, 3), movc(4, 3, 0), iadd32i(4, 4, 0x10), mov32i(0, 0), mov32i(1, 0), mov32i(2, 0), mov32i(3, 0), mov32i(6, 0), mov32i(7, 0)]
def build(p): return [at(p, movc(4, 2, 23)), at(p, iadd32i(6, 5, 1)), at(p, orc(4, 4, 2, 86)), at(p, iadd32i(7, 5, 2))]   # 中间夹别的 @P 指令，同实物
cases = {
    'same':     frag(head + build(0) + [at(0, movc(4, 3, 0), True), at(0, iadd32i(4, 4, 0x20), True), at(0, texb(0, 6, 4))]),
    'compound': frag(head + [and_not(2, 0, 1)] + build(2) + [(1, False, 'out'), at(0, texb(0, 6, 4)), 'out']),
    'other':    frag(head + build(0) + [at(1, texb(0, 6, 4))]),
    'always':   frag(head + build(0) + [texb(0, 6, 4)]),
    'loop':     frag(head + [movc(4, 2, 23), orc(4, 4, 2, 86), mov32i(8, 0), 'top', isetpc(0, 8, EQ, 3, 2), at(0, texb(0, 6, 4), True),
                             movc(4, 3, 0), iadd32i(4, 4, 0x10), iadd32i(8, 8, 1), (0, False, 'top')]),
}
jobs = []
for k, b in cases.items():
    p = os.path.join(T, k + '.bin'); open(p, 'wb').write(b)
    jobs.append({'key': k, 'stage': 'fs', 'code': p, 'tex': {}, 'img': {}, 'attr': {}, 'fout': {}, 'c1': '', 'debug': False})
json.dump(jobs, open(os.path.join(T, 'jobs.json'), 'w'))
r = subprocess.run([DN, DLL, os.path.join(T, 'jobs.json'), os.path.join(T, 'o')], capture_output=True, text=True)
bad = n = 0
def ck(ok, what):
    global bad, n
    n += 1; bad += 0 if ok else 1; print(('✓ ' if ok else '不通 ') + what)
ck(r.returncode == 0, f'{len(cases)} 例都翻译成功（rc={r.returncode}，{(r.stdout + r.stderr).strip()[-200:]}）')
def textures(k):
    try: return sorted((t['cbuf_slot'], t['handle'], t['array']) for t in json.load(open(os.path.join(T, 'o', k + '.res.json')))['textures'])
    except OSError: return None
# 分离贴图 / 采样器句柄：槽 = 贴图槽 | (采样器槽 + 1) << 16，字 = 贴图字 | 采样器字 << 14 | 1 << 28（TextureHandle.PackSlots / PackOffsets）
SLOT = [(2 | 3 << 16, 23 | 86 << 14 | 1 << 28, 1)]
for k, what in (('same', '① 同一条件写、拼、读，另一条路改过同一寄存器'), ('compound', '② 写在 A && !B 下、读处先跳过 B 再判 A')):
    ck(textures(k) == SLOT, f'{what}：恰一张具体槽 {SLOT}（实得 {textures(k)}）')
for k, what in (('other', '③ 读在无关条件下'), ('always', '④ 读处无条件'), ('loop', '⑤ 循环里条件每圈重算')):
    got = textures(k)
    ck(got is not None and sorted(t[2] for t in got) == [1 << 12, 1 << 20], f'{what}：照旧整池（贴图池 2^20 + 采样器池 2^12，实得 {got}）')
print(f'dmsh_guarded_handle_test：{n - bad}/{n} 通')
sys.exit(1 if bad else 0)
PYEOF
