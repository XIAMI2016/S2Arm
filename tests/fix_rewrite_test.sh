#!/bin/bash
# 游戏缺陷修补表单测（S2A_FIX_TSV → runtime/rewriter/rewriter.c fix_rows，合成 NSO 同 tests/fps_rewrite_test.sh，约 10 秒）：bash tests/fix_rewrite_test.sh
# 合成模块代码段 0x100 起：ldr x8,[x0] = 0xf9400008、ldr x1,[x8] = 0xf9400101、br x1 = 0xd61f0020、ret（期望按 AArch64 编码手算，不跑被测实现）
# ① 表 c main 0x100 word f9400008 d65f03c0：产物 0x100 = ret（0xd65f03c0），0x104 / 0x108 原样，改写日志有「游戏缺陷修补」行，0 缺口、退出码 0
# ② 原字写错（deadbeef）：0x100 原样、记缺口 fix、退出码 3
# ③ 别的模块（sdk）的行：不碰 main（0x100 原样、0 缺口、退出码 0）
# ④ 不给表：产物与 ③ 逐字节相同（没有修补行 = 改写产物不变）
# ⑤ veneer 行（奥日 2 全局表加可重入锁，体字 = pack/fn_match.py LOCK_BODY）：c main 104 veneer f9400101 <取锁体字> bl:10c <放锁体字>：0x104 原位改成 B 跳板，
#   跳板逐条是 adrp x16,键页 / sub x16,x16,#0x10 / mrs x17,tpidrro_el0 / ldr x9,[x16] / cmp x9,x17 / b.ne 跳板+0x28 / ldr w9,[x16,#8] / add w9,w9,#1 /
#   str w9,[x16,#8] / cbz xzr,跳板+0x40 / sevl / wfe / ldaxr x9,[x16] / cbnz x9,跳板+0x2c / stxr w10,x17,[x16] / cbnz w10,跳板+0x30 / bl 0x10c /
#   adrp x16,键页 / sub x16,x16,#0x10 / ldr w9,[x16,#8] / cbz w9,跳板+0x60 / sub w9,w9,#1 / str w9,[x16,#8] / cbz xzr,跳板+0x64 / stlr xzr,[x16] / b 0x108
#   （体字按 AArch64 编码手算），日志有「游戏缺陷修补：main+0x104 跳板」、0 缺口、退出码 0；S2A_TARGET=android 时第 3 条是 mrs x17,tpidr_el0（d53bd051）
# ⑥ veneer 行原字写错（deadbeef）：0x104 原样、记缺口 fix、退出码 3
# ⑦ 可重入锁真执行（只在 arm64 上跑，别的架构打「跳过」）：另一个合成模块 0x100 stp x29,x30 / bl 0x110 / ldp / ret，0x110 ldr x16,[x0] / br x16，
#   0x104 包同一把锁（bl:110），tests/fix_lock_run.c 把产物映射进来从 C 调：同线程在锁里再进三层 → 进回调 4 次、最里层锁 = 本线程且层数 3、
#   出来锁 0 层 0、不卡；4 线程各 20 万次（每 1000 次锁里重入一次）→ 重叠 0、计数 800800、锁 0 层 0；判据对照：同一模块不加锁（体字只有 bl:110）重叠 > 0
set -u; H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT; bad=0
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }
PY=${S2A_PY:-$HOME/.s2arm/venv/bin/python3}; [ -x "$PY" ] || PY=python3
REW=${REW:-$(python3 "$H/pack/rewriter.py" c-path 2>/dev/null | tail -1)}; [ -x "$REW" ] || { echo "不通 取不到 C 改写器（python3 pack/rewriter.py c-path）"; exit 1; }
mkdir -p "$T/exefs" "$T/exefs2"
cat > "$T/gen.py" <<'EOF'
import struct, sys
code = [int(x, 16) for x in sys.argv[2].split()] if len(sys.argv) > 2 else [0xf9400008, 0xf9400101, 0xd61f0020, 0xd65f03c0]
text = bytearray(0x1000); struct.pack_into('<II', text, 0, 0x14000040, 0x1000); struct.pack_into('<%dI' % len(code), text, 0x100, *code)
ro = bytearray(0x1000); EH, EF = 0x100, 0x200
struct.pack_into('<4sIIIii', ro, 0, b'MOD0', 0, 0, 0, EH, EH + 0x20)
struct.pack_into('<BBBBiIii', ro, EH, 1, 0x1B, 0x03, 0x3B, (0x1000 + EF) - (0x1000 + EH + 4), 1, 0x100 - (0x1000 + EH), (0x1000 + EF + 0x18) - (0x1000 + EH))
cie = struct.pack('<II', 0x14, 0) + bytes([1]) + b'zR\0' + bytes([4, 0x78, 30, 1, 0x1B]) + bytes(7)
ro[EF:EF + 0x18] = cie; f = 0x1000 + EF + 0x18
struct.pack_into('<IIii', ro, EF + 0x18, 0x10, (f + 4) - (0x1000 + EF), 0x100 - (f + 8), 4 * len(code))
text, ro, data = bytes(text), bytes(ro), bytes(0x1000)
h = bytearray(0x100); h[:4] = b'NSO0'; fo = 0x100
for k, (mo, seg) in enumerate(((0, text), (0x1000, ro), (0x2000, data))):
    struct.pack_into('<III', h, 0x10 + 0x10 * k, fo + 0x1000 * k, mo, len(seg)); struct.pack_into('<I', h, 0x60 + 4 * k, len(seg))
h[0x40:0x50] = bytes(range(16))
open(sys.argv[1], 'wb').write(bytes(h) + text + ro + data)
EOF
$PY "$T/gen.py" "$T/exefs/main"
$PY "$T/gen.py" "$T/exefs2/main" "a9bf7bfd 94000003 a8c17bfd d65f03c0 f9400010 d61f0200"
w() { $PY -c "import struct,sys; b=open(sys.argv[1],'rb').read(); print(' '.join('%08x' % struct.unpack_from('<I', b, a)[0] for a in (0x100, 0x104, 0x108)))" "$1/main.patched.bin"; }
gaps() { local c; c=$(grep -vc '^#' "$1/main.gaps.tsv" 2>/dev/null); echo "${c:-0}"; }
run() { mkdir -p "$T/$1"; if [ -n "$2" ]; then S2A_FIX_TSV="$2" "$REW" "$T/exefs/main" "$T/$1" main > "$T/$1.log" 2>&1; else env -u S2A_FIX_TSV "$REW" "$T/exefs/main" "$T/$1" main > "$T/$1.log" 2>&1; fi; echo $?; }
printf 'c\tmain\t100\tword\tf9400008\td65f03c0\t# release → ret\n' > "$T/ok.tsv"
printf 'c\tmain\t100\tword\tdeadbeef\td65f03c0\n' > "$T/bad.tsv"
printf 'c\tsdk\t100\tword\tf9400008\td65f03c0\n' > "$T/other.tsv"
r1=$(run ok "$T/ok.tsv"); w1=$(w "$T/ok")
ck "① 0x100 改成 ret、其余原样、日志有修补行、0 缺口、退出码 0（实：${w1}，缺口 $(gaps "$T/ok")，rc ${r1}）" '[ "${w1}" = "d65f03c0 f9400101 d61f0020" ] && grep -q "游戏缺陷修补：main+0x100 f9400008 → d65f03c0" "$T/ok.log" && [ "$(gaps "$T/ok")" = 0 ] && [ "${r1}" = 0 ]'
r2=$(run bad "$T/bad.tsv"); w2=$(w "$T/bad")
ck "② 原字写错：0x100 原样、记缺口 fix、退出码 3（实：${w2}，rc ${r2}）" '[ "${w2}" = "f9400008 f9400101 d61f0020" ] && grep -q "fix" "$T/bad/main.gaps.tsv" && [ "${r2}" = 3 ]'
r3=$(run other "$T/other.tsv"); w3=$(w "$T/other")
ck "③ 别的模块的行不碰 main（实：${w3}，缺口 $(gaps "$T/other")，rc ${r3}）" '[ "${w3}" = "f9400008 f9400101 d61f0020" ] && [ "$(gaps "$T/other")" = 0 ] && [ "${r3}" = 0 ]'
LOCK_ON='adrp:x16 d1004210 tid:x17 f9400209 eb11013f 540000a1 b9400a09 11000529 b9000a09 b40000ff d50320bf d503205f c85ffe09 b5ffffc9 c80a7e11 35ffffaa'
LOCK_OFF='adrp:x16 d1004210 b9400a09 34000089 51000529 b9000a09 b400005f c89ffe1f'
LOCK="${LOCK_ON} bl:10c ${LOCK_OFF}"
printf 'c\tmain\t104\tveneer\tf9400101\t%s\t# 加锁调用\n' "$LOCK" | tr ' ' '\t' > "$T/ven.tsv"
printf 'c\tmain\t104\tveneer\tdeadbeef\t%s\n' "$LOCK" | tr ' ' '\t' > "$T/venbad.tsv"
r5=$(run ven "$T/ven.tsv")
g5=$($PY - "$T/ven" <<'EOF5'
import struct, sys
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
d = sys.argv[1]; key = next(int(l.split('\t')[1], 16) for l in open(d + '/main.fixups.tsv') if l.startswith('# KEY_PAGE_OFF\t'))
b = open(d + '/main.patched.bin', 'rb').read(); md = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
w, = struct.unpack_from('<I', b, 0x104); assert w >> 26 == 0b000101, f'0x104 不是 B：{w:#x}'
imm = w & 0x3ffffff; t = 0x104 + 4 * (imm - (1 << 26) if imm >> 25 else imm)
def norm(i):
    s = f'{i.mnemonic} {i.op_str}'.strip().replace(f'#{key:#x}', '#键页')
    if i.mnemonic in ('cbnz', 'cbz'): r, a = i.op_str.split(', #'); s = f'{i.mnemonic} {r}, 跳板+{int(a, 16) - t:#x}'
    if i.mnemonic == 'b.ne': s = f'b.ne 跳板+{int(i.op_str[1:], 16) - t:#x}'
    return s
print(';'.join(norm(i) for i in md.disasm(b[t:t + 104], t)))
EOF5
)
want5='adrp x16, #键页;sub x16, x16, #0x10;mrs x17, tpidrro_el0;ldr x9, [x16];cmp x9, x17;b.ne 跳板+0x28;ldr w9, [x16, #8];add w9, w9, #1;str w9, [x16, #8];cbz xzr, 跳板+0x40;sevl;wfe;ldaxr x9, [x16];cbnz x9, 跳板+0x2c;stxr w10, x17, [x16];cbnz w10, 跳板+0x30;bl #0x10c;adrp x16, #键页;sub x16, x16, #0x10;ldr w9, [x16, #8];cbz w9, 跳板+0x60;sub w9, w9, #1;str w9, [x16, #8];cbz xzr, 跳板+0x64;stlr xzr, [x16];b #0x108'
ck "⑤ veneer 行：0x104 改成 B 跳板、跳板逐条如期、日志有修补行、0 缺口、退出码 0（实：${g5}，缺口 $(gaps "$T/ven")，rc ${r5}）" '[ "${g5}" = "${want5}" ] && grep -q "游戏缺陷修补：main+0x104 跳板" "$T/ven.log" && [ "$(gaps "$T/ven")" = 0 ] && [ "${r5}" = 0 ]'
r6=$(run venbad "$T/venbad.tsv"); w6=$(w "$T/venbad")
ck "⑥ veneer 原字写错：0x104 原样、记缺口 fix、退出码 3（实：${w6}，rc ${r6}）" '[ "${w6}" = "f9400008 f9400101 d61f0020" ] && grep -q "fix" "$T/venbad/main.gaps.tsv" && [ "${r6}" = 3 ]'
mkdir -p "$T/ven_a"; S2A_TARGET=android S2A_FIX_TSV="$T/ven.tsv" "$REW" "$T/exefs/main" "$T/ven_a" main > "$T/ven_a.log" 2>&1
w5a=$($PY -c "import struct,sys; b=open(sys.argv[1],'rb').read(); w=struct.unpack_from('<I',b,0x104)[0]; i=w&0x3ffffff; t=0x104+4*(i-(1<<26) if i>>25 else i); print('%08x' % struct.unpack_from('<I',b,t+8)[0])" "$T/ven_a/main.patched.bin" 2>&1)
ck "⑤ 安卓目标：跳板第 3 条是 mrs x17, tpidr_el0（实：${w5a}）" '[ "${w5a}" = d53bd051 ]'
if [ "$(uname -m)" = arm64 ] || [ "$(uname -m)" = aarch64 ]; then
  cc -O1 -o "$T/flr" "$H/tests/fix_lock_run.c" -lpthread
  printf 'c\tmain\t104\tveneer\t94000003\t%s\n' "${LOCK_ON} bl:110 ${LOCK_OFF}" | tr ' ' '\t' > "$T/lk.tsv"
  printf 'c\tmain\t104\tveneer\t94000003\tbl:110\n' > "$T/nolk.tsv"
  for k in lk nolk; do mkdir -p "$T/$k"; S2A_FIX_TSV="$T/$k.tsv" "$REW" "$T/exefs2/main" "$T/$k" main > "$T/$k.log" 2>&1; done
  o7a=$("$T/flr" "$T/lk/main.patched.bin" "$T/lk/main.fixups.tsv" reent); r7a=$?
  ck "⑦ 同线程重入三层：进回调 4 次、最里层锁=本线程且层数 3、出来锁 0 层 0、不卡（实：${o7a}，rc ${r7a}）" '[ "${o7a}" = "进回调 4 次，最里层锁=本线程且层数 3：是，出来后锁 0 层 0" ] && [ "${r7a}" = 0 ]'
  o7b=$("$T/flr" "$T/lk/main.patched.bin" "$T/lk/main.fixups.tsv" mutex)
  ck "⑦ 4 线程各 20 万次、锁里间或重入：重叠 0、计数 800800、锁 0 层 0（实：${o7b}）" '[ "${o7b}" = "重叠 0 计数 800800 锁 0 层 0" ]'
  o7c=$("$T/flr" "$T/nolk/main.patched.bin" "$T/nolk/main.fixups.tsv" mutex)
  ck "⑦ 判据对照：不加锁时重叠 > 0（实：${o7c}）" '[[ "${o7c}" =~ ^重叠\ ([1-9][0-9]*)\  ]]'
else
  echo "跳过 ⑦ 可重入锁真执行（本机 $(uname -m) 不是 arm64）"
fi
r4=$(run none ""); 
ck "④ 不给表：产物与 ③ 逐字节相同（rc ${r4}）" '[ "${r4}" = 0 ] && cmp -s "$T/none/main.patched.bin" "$T/other/main.patched.bin"'
[ $bad = 0 ] && echo "✓ fix_rewrite_test" || { echo "✗ fix_rewrite_test"; exit 1; }
