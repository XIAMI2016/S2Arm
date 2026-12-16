#!/usr/bin/env python3
# 单键超封顶按源码大小记 metal 内存（graphics/tools/direct/dsh/batch/Build.cs Metal.WeightMb / TakeBudget，12-10）：
#   dsh_batch --metal-lanes 走真实的 Init → LiveLanes → Widen → 并发 Compile；PATH 前面放假 xcrun，编一支时在计数目录里放一个文件、
#   记下此刻目录里有几个（= 同时在编的 metal 进程数）；
#   等到目录里到过期望的支数（最多等 20 秒，到不了就照实数判红），再睡 0.4 秒让多开的也露出来，然后删。期望在本文件里按规则手算（不调被测实现）：
#     预算 B = 空闲 ÷ 2；路数 L = min(核数, 1 + (B − 峰值) ÷ p90)（至少 1）；
#     一支源码 S 字节、超过编批库封顶 0.5 MB 的单键：估值 E = max(峰值, ⌈S ÷ 2^20 × 600⌉) MB；同时在编至多 min(L, max(1, B ÷ E)) 支。
#   例子用一款动作冒险大作最大那支键的大小 9,316,805 字节（12-10 实测单独编 maxrss 1754 MB；源码本身是游戏内容不进仓库，这里按同样字节数造）。
#   ① Windows 常数（峰值 128 / p90 96）、空闲 8 GB、16 核：L = 16、E = 5331 → 同时 1 支（修前 16 支 × 1.75 GB 远超 4 GB 预算）
#   ② 同上、空闲 24000 MB：B = 12000 → 同时 2 支
#   ③ 普通小支（0.1 MB，封顶以内）照旧开满 L 路：空闲 8 GB、4 核 → 同时 4 支（行为不变）
#   每例另核「同时在编 × 估值 ≤ 预算，或只有 1 支」。负对照（本脚本内置）：把 dsh/batch 拷一份、WeightMb 改回一律按 p90（撤掉单键估算），编出来再跑 ① ②：同时在编回到 L 路（期望按 L 手算），说明判据测得出这次改动
import atexit, math, os, shutil, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '../../../../translator')); import dsh_batch
CMD, _ = dsh_batch.get()
fails = []
def check(cond, msg):
    print(('  ✓ ' if cond else '  ✗ ') + msg)
    if not cond: fails.append(msg)

FAKE = r'''#!/bin/sh
out=; prev=; for a in "$@"; do [ "$prev" = -o ] && out=$a; prev=$a; done
case " $* " in
  *" --version "*) echo "Apple metal version 32023.999 (fake)"; exit 0;;
  *" --show-sdk-version "*) echo 99.0; exit 0;;
  *" --show-sdk-build-version "*) echo FAKE1; exit 0;;
  *s2a_probe*) printf x > "$out"; exit 0;;
  *" metallib "*) printf lib > "$out"; exit 0;;
esac
f="$LANES_DIR/run.$$"; : > "$f"; ls "$LANES_DIR" | grep -c '^run\.' >> "$LANES_DIR/../seen.txt"
[ "$(ls "$LANES_DIR" | grep -c '^run\.')" -lt "$LANES_WANT" ] || : > "$LANES_DIR/../full"
i=0; while [ ! -e "$LANES_DIR/../full" ] && [ $i -lt 200 ]; do sleep 0.1; i=$((i + 1)); done
sleep 0.4; rm -f "$f"; printf air > "$out"; exit 0
'''
KEY = 9316805
def run(avail, jobs, peak, p90, n, size, lanes, cmd=None):   # lanes：期望同时在编几支（假 xcrun 等到这么多支才放行）
    with tempfile.TemporaryDirectory() as t:
        b = os.path.join(t, 'bin'); os.makedirs(b); x = os.path.join(b, 'xcrun'); open(x, 'w').write(FAKE); os.chmod(x, 0o755)
        ld = os.path.join(t, 'lanes', 'cnt'); os.makedirs(ld); w = os.path.join(t, 'work'); os.makedirs(w)
        env = dict(os.environ, PATH=b + os.pathsep + os.environ['PATH'], LANES_DIR=ld, LANES_WANT=str(lanes), S2A_METAL_PCH='0', S2A_MEM_AVAIL_MB=str(avail), S2A_JOBS=str(jobs),
                   S2A_DIRECT_METAL_PEAK_MB=str(peak), S2A_DIRECT_METAL_P90_MB=str(p90))
        for k in ('DMSH_UNITY_BATCH_MB', 'S2A_DIRECT_METAL_KEY_MB_PER_MB'): env.pop(k, None)
        p = subprocess.run([*(cmd or CMD), '--metal-lanes', w, str(n), str(size)], capture_output=True, text=True, env=env, timeout=300)
        seen = [int(l) for l in open(os.path.join(t, 'lanes', 'seen.txt')).read().split()] if os.path.exists(os.path.join(t, 'lanes', 'seen.txt')) else []
        return p.returncode, (max(seen) if seen else 0), len(seen), p.stdout + p.stderr

def want(avail, jobs, peak, p90, size):
    B = avail // 2; L = max(1, min(jobs, 1 + max(0, B - peak) // p90))
    if size <= (1 << 20) // 2: return B, L, p90, L
    E = max(peak, math.ceil(size / (1 << 20) * 600))
    return B, L, E, min(L, max(1, B // E))

for tag, avail, jobs, peak, p90, n, size in [('①', 8192, 16, 128, 96, 6, KEY), ('②', 24000, 16, 128, 96, 6, KEY), ('③', 8192, 4, 128, 96, 12, 100000)]:
    B, L, E, w_ = want(avail, jobs, peak, p90, size)
    rc, mx, cnt, tail = run(avail, jobs, peak, p90, n, size, w_)
    check(rc == 0 and cnt == n, f'{tag} 空闲 {avail} MB、{jobs} 核、源码 {size} 字节 × {n} 支：编了 {cnt} 支、退出 {rc}（期望 {n} 支、0）；{tail.strip()[-160:] if rc else ""}')
    check(mx == w_, f'{tag} 同时在编 {mx} 支（期望 min(路数 {L}, 预算 {B} ÷ 估值 {E}) = {w_}）')
    check(mx <= 1 or mx * E <= B, f'{tag} 同时在编 × 估值 = {mx * E} MB ≤ 预算 {B} MB（或只有 1 支）')
    if tag != '③': check(f'lanes {L} budget {B} weight {E}' in tail, f'{tag} 工具报的路数 / 预算 / 估值 = {L} / {B} / {E}（{[l for l in tail.splitlines() if l.startswith("lanes ")]}）')
# 负对照：撤掉单键估算的编法。拷 dsh/batch 到它旁边（工程引用 ../S2A.Dsh.csproj 照样找得到），只改 WeightMb 的返回，
#   编进临时目录；编 S2A.Dsh 共用的 obj/ 与正常编 dsh_batch 拿同一把锁（translator/dsh_batch.py build）
print('【负对照开始】', flush=True)
BATCH = os.path.join(dsh_batch.DSH, 'batch'); neg_src = os.path.join(dsh_batch.DSH, f'.neg_batch_{os.getpid()}'); neg_out = tempfile.mkdtemp(prefix='t_mkl_neg_')
atexit.register(lambda: (shutil.rmtree(neg_src, True), shutil.rmtree(neg_out, True)))
shutil.copytree(BATCH, neg_src, ignore=shutil.ignore_patterns('bin', 'obj'))
bp = os.path.join(neg_src, 'Build.cs'); src = open(bp, encoding='utf-8').read()
o = '        return Math.Max(peak, (long)Math.Ceiling(bytes / 1048576.0 * per));\n'
check(src.count(o) == 1, '负对照改写点（WeightMb 单键估算那一行）命中 1 处')
open(bp, 'w', encoding='utf-8').write(src.replace(o, '        return p90;   // 负对照：撤掉单键估算\n'))
dn = dsh_batch._dotnet()
with dsh_batch.xlock.held(os.path.join(dsh_batch.OUT, '.lock')):
    b = subprocess.run([dn, 'build', os.path.join(neg_src, 'dsh_batch.csproj'), '-c', 'Release', '-o', neg_out, '-nodeReuse:false', '-p:UseSharedCompilation=false', '-v', 'q', '-nologo'],
                       capture_output=True, text=True, timeout=1200)
check(b.returncode == 0, f'负对照编得出来（{(b.stdout + b.stderr).strip()[-300:] if b.returncode else "退出 0"}）')
if b.returncode == 0:
    for tag, avail, jobs, peak, p90, n, size in [('①', 8192, 16, 128, 96, 6, KEY), ('②', 24000, 16, 128, 96, 6, KEY)]:
        B, L, E, w_ = want(avail, jobs, peak, p90, size)
        rc, mx, cnt, tail = run(avail, jobs, peak, p90, n, size, min(L, n), cmd=[dn, os.path.join(neg_out, 'dsh_batch.dll')])
        check(rc == 0 and mx == min(L, n) and mx != w_, f'负对照 {tag}：撤掉单键估算后同时在编 {mx} 支（期望回到 min(L {L}, 支数 {n}) = {min(L, n)}，不等于改后的 {w_}）')
print('【负对照结束】', flush=True)
print(f'{"✗" if fails else "✓"} t_metal_key_lanes：{len(fails)} 处不符')
sys.exit(1 if fails else 0)
