#!/usr/bin/env python3
# 管线种子表零配置生成单测（graphics/tools/direct/pso_seed.py，手造库键表 / 着色器表 / 两份真跑来源，约 1 秒）：期望行序按规则手写
#   库键 a b c d f；着色器表里计算着色器 c、f 在库里，e 不在库里；R 行字节数按 64 造（真的是 pso_skey 的字节数，这里只核长度规则）
#   来源一（文件）：S a、R(a, b)、R(a, x：x 不在库里)、R(长度不对)、C c、S a（重复）、一行认不出
#   来源二（目录，两个 .tsv + 一个别的文件）：R(a, b)（与来源一重复）、R(d, 无片元)、S z（不在库里）；另一份只有表头
#   期望：S a / R(a, b) / C c / R(d)——来源先后、各自行序、去重；库里其余计算着色器（f）不补（11-02 怪猎 6232 个只用 33–52）
#   反证：没有任何来源、或来源里一行可用的都没有 → 种子表空（玩家冷包里没跑过的款：首帧不等、用到再编）
import os, subprocess, sys, tempfile
H = os.path.dirname(os.path.abspath(__file__)); PS = os.path.join(H, '..', 'pso_seed.py')
A, B, C, D, E, F, X, Z = (f'{i:016x}' for i in (0xa, 0xb, 0xc, 0xd, 0xe, 0xf, 0x99, 0x77))
n = bad = 0
def ck(name, ok):
    global n, bad
    n += 1; bad += 0 if ok else 1; print(('✓ ' if ok else '✗ ') + name)
def rkey(vs, fs, nbytes=64, tag=0):   # pso_skey：vs[24] fs[24] 键名（以 0 结尾）+ 其余状态字节
    b = (vs + '_b').encode().ljust(24, b'\0') + ((fs + '_b').encode() if fs else b'').ljust(24, b'\0')
    return (b + bytes([tag]) * (nbytes - len(b))).hex()
with tempfile.TemporaryDirectory() as t:
    p = lambda *a: os.path.join(t, *a)
    open(p('keys.tsv'), 'w').write(''.join(k + '\n' for k in (A, B, C, D, F)))
    open(p('shader_map.tsv'), 'w').write('# map\n' + ''.join(f'x.bin\t{i}\t{st}\t{k}\t/p\n' for i, (st, k) in enumerate([('vertex', A), ('pixel', B), ('compute', C), ('compute', E), ('compute', F)])))
    RAB, RAX, RD = rkey(A, B), rkey(A, X), rkey(D, '', tag=7)
    open(p('src1.tsv'), 'w').write(f'# user list\nS\t{A}_b\t0\nR\t{RAB}\nR\t{RAX}\nR\t{RAB}00\nC\t{C}_b\nS\t{A}_b\t0\nQ\tjunk\n')
    os.makedirs(p('dev')); open(p('dev', 'phone1.tsv'), 'w').write(f'R\t{RAB}\nR\t{RD}\nS\t{Z}_b\t4\n'); open(p('dev', 'phone2.tsv'), 'w').write('# empty\n'); open(p('dev', 'notes.txt'), 'w').write(f'S\t{B}_b\t4\n')
    run = lambda *src: subprocess.run([sys.executable, PS, p('out.tsv'), p('keys.tsv'), p('shader_map.tsv'), '64', *src], capture_output=True, text=True)
    rows = lambda: [l.rstrip('\n') for l in open(p('out.tsv')) if not l.startswith('#')]
    r = run(p('src1.tsv'), p('dev'), p('missing.tsv'))
    want = [f'S\t{A}_b\t0', f'R\t{RAB}', f'C\t{C}_b', f'R\t{RD}']
    ck(f'合并行序 = S a / R(a,b) / C c / R(d)，库里其余计算着色器 f 不补（退出 {r.returncode}，得 {len(rows())} 行）', r.returncode == 0 and rows() == want)
    ck('R 行里片元不在库里、长度不对的不进；不在库里的 S 不进；目录里非 .tsv 不读', RAX not in ''.join(rows()) and f'{Z}_b' not in ''.join(rows()) and f'S\t{B}_b\t4' not in rows())
    ck(f'汇总行报来源与可用行数（{r.stdout.strip()[:160]}）', 'S 1 / R 2 / C 1' in r.stdout and '只收真跑见过的' in r.stdout and 'src1.tsv 3/7 行可用' in r.stdout and 'phone1.tsv 1/3 行可用' in r.stdout)
    ck('表头两行（注明生成器与「行序 = 首用序」）', open(p('out.tsv')).read().count('\n#') == 1 and 'pso_seed.py' in open(p('out.tsv')).read())
    # 网格行（M）：只从 --m-rows / 环境变量来源取，放在头 M_AFTER 条图形 / 计算行之后；不补齐行被补齐行挤掉、键不在库里的不收
    RM = lambda ms, fs, tag=0: rkey(ms, fs, tag=tag)
    M1, M2, MX = f'M\t{RM(A, B, 1)}\t-\t0', f'M\t{RM(D, B, 2)}\t-\t0', f'M\t{RM(X, B)}\t-\t0'
    env0 = {k: v for k, v in os.environ.items() if k not in ('S2A_PSO_SOURCES', 'S2A_PSO_SOURCES_EXTRA')}
    many = [f'R\t{rkey(A, B, tag=i % 250)}\n' for i in range(250)]   # 250 条不同的 R
    open(p('r.tsv'), 'w').write(''.join(many)); open(p('m.tsv'), 'w').write(''.join(f'{l}\n' for l in (M1, M2, MX)))
    sub = lambda *src, **e: subprocess.run([sys.executable, PS, p('out.tsv'), p('keys.tsv'), p('shader_map.tsv'), '64', *src], capture_output=True, text=True, env={**env0, **e})
    r = sub(p('r.tsv'), p('m.tsv'))
    ck(f'网格行：250 条 R 不到 1000 → M 排在全部 R 之后（退出 {r.returncode}）', r.returncode == 0 and rows()[-2:] == [M1, M2] and rows()[:250] == [l.rstrip() for l in many])
    open(p('r2.tsv'), 'w').write(''.join(f'R\t{rkey(A, B, tag=i % 256)}{i:02x}\n' if False else f'C\t{C}_b\t{i:x}\n' for i in range(1500)))   # 1500 条 C（采样位不同）
    r = sub(p('r2.tsv'), p('m.tsv'))
    ck(f'网格行：1500 条计算行 → M 排在第 1000 条之后（下标 1000、1001；得 {[rows().index(x) for x in (M1, M2)] if M1 in rows() else "无"}）', rows().index(M1) == 1000 and rows().index(M2) == 1001)
    nm = lambda: sum(l.startswith('M\t') for l in rows())
    r = sub(p('r.tsv'), S2A_PSO_SOURCES=p('m.tsv'))
    ck(f'没有 game.tsv（取不到程序号）→ 不取 M 行（得 {nm()}）', r.returncode == 0 and nm() == 0)
    open(p('game.tsv'), 'w').write('# x\nprogram_id\t0100ABCD00001000\n')
    r = sub(p('r.tsv'), S2A_PSO_SOURCES=p('m.tsv'))
    ck(f'来源 = run_knowledge.default_sources：S2A_PSO_SOURCES 给了 → 取它的 M 行 2 条（{nm()}）、R 照旧 250', nm() == 2 and sum(l.startswith('R\t') for l in rows()) == 250)
    r = sub(p('r.tsv'), S2A_PSO_SOURCES_EXTRA=p('m.tsv'))
    ck(f'只有 EXTRA → 取到 2 条（{nm()}）', nm() == 2)
    os.makedirs(p('run', 's2arm', 'pso_seed', '0100ABCD00001000')); open(p('run', 's2arm', 'pso_seed', '0100ABCD00001000', 'm.tsv'), 'w').write(open(p('m.tsv')).read())
    r = sub(p('r.tsv'), S2A_RUN_ROOT=p('run'))
    ck(f'两个变量都没给 → 取本机 pso_seed/<程序号>（同快照推导那套，{nm()} 条）', nm() == 2)
    r = sub(p('r.tsv'), S2A_RUN_ROOT=p('empty'))
    ck('反证：本机那处也没有 → 0 条', nm() == 0)
    os.unlink(p('game.tsv'))
    r = subprocess.run([sys.executable, PS, '--m-rows', p('mout.tsv'), 'X', p('m.tsv'), p('r.tsv')], capture_output=True, text=True, env=env0)
    ck(f'--m-rows：只出 M 行、按来源先后去重（3 行；退出 {r.returncode}）', r.returncode == 0 and open(p('mout.tsv')).read().splitlines() == [M1, M2, MX])
    r = sub(p('r.tsv'))
    ck('反证：来源没有 M 行 → 一条 M 都没有', not any(l.startswith('M\t') for l in rows()))
    r = run()
    ck(f'反证：没有来源 → 种子表空（{rows()}）', r.returncode == 0 and rows() == [] and '没有真跑来源' in r.stdout)
    r = run(p('dev', 'phone2.tsv'))
    ck(f'反证：来源只有表头（一行可用的都没有）→ 同没有来源，种子表空（{rows()}）', r.returncode == 0 and rows() == [] and '没有真跑来源' in r.stdout)
    # 几何着色器模拟的库名（11-05 Switch Sports 菜单转场）：<键>_bgv（顶点）、<键>_bg<数字>（第 i 段几何）与 <键>_b 同一个键 → 收；键不在库里的照旧不收（后缀合不合法只由宿主 lp_kind_of 判，这里不判：a_bx 进表、宿主预热当过期跳过，见 t_nvn_warm_geo ②）
    rg = lambda vs, fs: (vs.encode().ljust(24, b'\0') + fs.encode().ljust(24, b'\0') + bytes(16)).hex()
    RG = rg(f'{A}_bgv', f'{B}_b')
    open(p('geo.tsv'), 'w').write(f'R\t{RG}\nS\t{A}_bgv\t0\nS\t{D}_bg3\t2\nS\t{X}_bgv\t0\nS\t{A}_bx\t0\nS\t{A}_\t2\nR\t{rg(f"{X}_bgv", f"{B}_b")}\n')
    r = run(p('geo.tsv'))
    ck(f'几何变体：R(a_bgv, b) / S a_bgv / S d_bg3 / S a_bx 收；x_bgv（不在库里）、R(x_bgv, b)、短名 a_ 不收（得 {rows()}）', r.returncode == 0 and rows() == [f'R\t{RG}', f'S\t{A}_bgv\t0', f'S\t{D}_bg3\t2', f'S\t{A}_bx\t0'])
    # 只装库的 S 行挪末尾（11-07 卡顿线）：S d（顶点，键不在任何 R 行里）排在 R(a,b) 前 → 挪到最后；S a（R 里用到）、S d_bg3（几何阶段）、C c 原位
    open(p('lib.tsv'), 'w').write(f'S\t{D}_b\t0\nS\t{A}_b\t0\nS\t{D}_bg3\t2\nR\t{RAB}\nC\t{C}_b\nS\t{F}_b\t1\n')
    r = run(p('lib.tsv'))
    ck(f'只装库的 S d / S f 挪到末尾、保持原相对顺序；S a、几何 S d_bg3、R、C 原序（得 {rows()}；{r.stdout.strip()[:80]}）',
       r.returncode == 0 and rows() == [f'S\t{A}_b\t0', f'S\t{D}_bg3\t2', f'R\t{RAB}', f'C\t{C}_b', f'S\t{D}_b\t0', f'S\t{F}_b\t1'] and '只装库的 S 行 2 挪到末尾' in r.stdout)
    # 网格管线 M 行（11-13 开局发白根修②）：顶点位置是网格键，第 2 列任务键（「-」= 无），第 3 列补齐掩码。期望（按规则手写）：M(a 网格, b 片元, 无任务) 与 M(d, b, 任务 f) 收；
    #   任务键 x 不在库里的、网格键 x 不在库里的、长度不对的不收；收下的 M 行用到的键 a、d、b 算「建管线用到」，S a 不挪到末尾；统计行带 M 2
    MAB, MDB = rkey(A, B), rkey(D, B, tag=3)
    open(p('mesh.tsv'), 'w').write(f'S\t{A}_b\t0\nM\t{MAB}\t-\t0\nM\t{MDB}\t{F}_b\t0\nM\t{MAB}\t{X}_b\t0\nM\t{rkey(X, B)}\t-\t0\nM\t{MAB}00\t-\t0\n')
    r = run(p('mesh.tsv'))
    ck(f'M 行：键都在库里的两行收、S a 不挪到末尾；任务键 / 网格键不在库里、长度不对的不收（得 {rows()}；{r.stdout.strip()[:80]}）',
       r.returncode == 0 and rows() == [f'S\t{A}_b\t0', f'M\t{MAB}\t-\t0', f'M\t{MDB}\t{F}_b\t0'] and '/ M 2' in r.stdout)
    # 同一对既有补齐行又有不补齐行（D-75KF：网格没写片元读的 user(locn5)，不补齐那条被拒过）：期望（按规则手写）不补齐的 M(a,b,-,0) 丢掉、补齐的 M(a,b,-,20) 留；
    #   另一对 M(d,b,f,0) 没有补齐行、照收；同网格同片元但任务键不同的 M(a,b,f,0) 不算同一对、照收
    open(p('meshpad.tsv'), 'w').write(f'M\t{MAB}\t-\t0\nM\t{MAB}\t-\t20\nM\t{MDB}\t{F}_b\t0\nM\t{MAB}\t{F}_b\t0\n')
    r = run(p('meshpad.tsv'))
    ck(f'M 行：同对有补齐行时不补齐那行丢掉，别的对 / 任务键不同的照收（得 {rows()}）',
       r.returncode == 0 and rows() == [f'M\t{MAB}\t-\t20', f'M\t{MDB}\t{F}_b\t0', f'M\t{MAB}\t{F}_b\t0'])
# 键换代（11-20）：来源是第 1 代旧键，keys.tsv 同目录的 key_alias.tsv「旧键<TAB>新键」把它们换成本包第 2 代键再按库键滤。期望（按规则手写）：
#   别名 O1→a、O2→b、O3→c；来源 S O1 / R(O1,O2) / C O3 / R(a,b)（新键直接写的，换算后与第二行重复）/ R(O9,b)（O9 不在别名表）
#   → S a / R(a,b) / C c，R(O9,b) 不收，读数「旧键经别名换成本包键 3 行，别名表 3 条」；反证：同样来源去掉别名表 → 种子表空
with tempfile.TemporaryDirectory() as t:
    p = lambda *a: os.path.join(t, *a)
    O1, O2, O3, O9 = (f'{i:016x}' for i in (0x1001, 0x1002, 0x1003, 0x1009))
    open(p('keys.tsv'), 'w').write(''.join(k + '\n' for k in (A, B, C)))
    open(p('shader_map.tsv'), 'w').write('# map\n')
    open(p('key_alias.tsv'), 'w').write(f'# old\tnew\n{O1}\t{A}\n{O2}\t{B}\n{O3}\t{C}\n')
    open(p('old.tsv'), 'w').write(f'S\t{O1}_b\t0\nR\t{rkey(O1, O2)}\nC\t{O3}_b\nR\t{rkey(A, B)}\nR\t{rkey(O9, B)}\n')
    run = lambda *src: subprocess.run([sys.executable, PS, p('out.tsv'), p('keys.tsv'), p('shader_map.tsv'), '64', *src], capture_output=True, text=True)
    rows = lambda: [l.rstrip('\n') for l in open(p('out.tsv')) if not l.startswith('#')]
    r = run(p('old.tsv'))
    ck(f'旧键经别名换算后命中：S a / R(a,b) / C c、重复去掉、O9 不收（得 {rows()}；{r.stdout.strip()[:120]}）',
       r.returncode == 0 and rows() == [f'S\t{A}_b\t0', f'R\t{rkey(A, B)}', f'C\t{C}_b'] and '旧键经别名换成本包键 3 行，别名表 3 条' in r.stdout)
    os.remove(p('key_alias.tsv')); r = run(p('old.tsv'))
    ck(f'反证：没有别名表 → 旧键一条都对不上，只剩新键写的 R(a,b)（得 {rows()}）', r.returncode == 0 and rows() == [f'R\t{rkey(A, B)}'])
# 附件格式（D-HA7S：外部公开清单的 R 行颜色附件 0 = Depth32Float，Metal 建管线当场中止）：真长度（432 字节）的键，按 MTLPixelFormat 原值手写期望：
#   R(a,b) 颜色 0 = 80（BGRA8Unorm）、深度 252 → 收；颜色 0 = 252 → 不收；颜色 0 = 80、深度 = 80 → 不收；颜色 0 = 80、模板 252（不带模板）→ 不收；
#   M(a,b,-) 颜色 0 = 252 → 不收；颜色 0 = 0、深度 260（Depth32Float_Stencil8）、模板 260 → 收。读数「附件格式不合法丢掉 4 行」
import json, struct
LAY = json.load(open(os.path.join(H, '..', 'pso_layout.json'), encoding='utf-8'))
def fkey(c0, d, st):
    b = bytearray(bytes.fromhex(rkey(A, B, nbytes=LAY['skey_size'])))
    struct.pack_into('<I', b, LAY['cfmt'], c0); struct.pack_into('<I', b, LAY['dfmt'], d); struct.pack_into('<I', b, LAY['sfmt'], st); return b.hex()
with tempfile.TemporaryDirectory() as t:
    p = lambda *a: os.path.join(t, *a)
    open(p('keys.tsv'), 'w').write(''.join(k + '\n' for k in (A, B))); open(p('shader_map.tsv'), 'w').write('# map\n')
    ok1, ok2 = fkey(80, 252, 0), fkey(0, 260, 260)
    open(p('fmt.tsv'), 'w').write(f'R\t{ok1}\nR\t{fkey(252, 0, 0)}\nR\t{fkey(80, 80, 0)}\nR\t{fkey(80, 0, 252)}\nM\t{fkey(252, 0, 0)}\t-\t0\nM\t{ok2}\t-\t0\n')
    r = subprocess.run([sys.executable, PS, p('out.tsv'), p('keys.tsv'), p('shader_map.tsv'), str(LAY['skey_size']), p('fmt.tsv')], capture_output=True, text=True)
    got = [l.rstrip('\n') for l in open(p('out.tsv')) if not l.startswith('#')] if r.returncode == 0 else r.stderr[-300:]
    ck(f'附件格式：颜色槽深度格式 / 深度槽非深度 / 模板槽非模板的 4 行不收，合法 2 行收（得 {len(got)} 行；{r.stdout.strip()[-120:]}）',
       r.returncode == 0 and got == [f'R\t{ok1}', f'M\t{ok2}\t-\t0'] and '附件格式不合法丢掉 4 行' in r.stdout and '【黄】管线种子表：附件格式不合法' in r.stdout)
# 图层版（12-10，nvn_pso_skey.h PSO_SKEY_LAYER = vs_stage 最高位，pso_skey 第 48 字节）：电脑出包合种子这条路上，带这一位的 R 行要原样进随包清单——
#   经别名换代也只换前 48 字节的键名、这一位不动；与同键普通版是两行（预热按它分别建普通版 / 图层版）。期望按规则手写：
#   来源 R(O1,O2) 图层位 + R(a,b) 普通 → 别名 O1→a、O2→b → 收 R(a,b) 图层位、R(a,b) 普通 两行，第一行第 48 字节 = 0x80
def lay(h): b = bytearray(bytes.fromhex(h)); b[48] |= 0x80; return b.hex()
with tempfile.TemporaryDirectory() as t:
    p = lambda *a: os.path.join(t, *a)
    O1, O2 = (f'{i:016x}' for i in (0x1001, 0x1002))
    open(p('keys.tsv'), 'w').write(''.join(k + '\n' for k in (A, B)))
    open(p('shader_map.tsv'), 'w').write('# map\n')
    open(p('key_alias.tsv'), 'w').write(f'# old\tnew\n{O1}\t{A}\n{O2}\t{B}\n')
    open(p('lay.tsv'), 'w').write(f'R\t{lay(rkey(O1, O2))}\nR\t{rkey(A, B)}\n')
    r = subprocess.run([sys.executable, PS, p('out.tsv'), p('keys.tsv'), p('shader_map.tsv'), '64', p('lay.tsv')], capture_output=True, text=True)
    got = [l.rstrip('\n') for l in open(p('out.tsv')) if not l.startswith('#')] if r.returncode == 0 else r.stderr[-300:]
    ck(f'图层版 R 行经别名换代后图层位还在、与同键普通版各一行（得 {got}）',
       r.returncode == 0 and got == [f'R\t{lay(rkey(A, B))}', f'R\t{rkey(A, B)}'] and bytes.fromhex(got[0].split('\t')[1])[48] == 0x80)
# 开局标记 F 行（12-10，nvn_mtl.m warm_front_apply）：键同 R 行核格式与库键、第 3 列帧号；只留本表有同键 R 行的（R 行在它后面出现也认），同键取最小帧号，放在表末（只装库的 S 行之后）
#   来源：F(a,b) 40（R 在后一行）、R(a,b)、F(a,b) 7（另一局）、F(d) 3（本表没有 R(d)）、F(a,x) 1（片元不在库里）、F(长度不对) 1、F(a,b) 没帧号、S d（只装库）
#   → 期望 R(a,b) / S d / F(a,b) 7
with tempfile.TemporaryDirectory() as t:
    p = lambda *a: os.path.join(t, *a)
    open(p('keys.tsv'), 'w').write(''.join(k + '\n' for k in (A, B, D))); open(p('shader_map.tsv'), 'w').write('# map\n')
    RAB, RD, RAX = rkey(A, B), rkey(D, '', tag=7), rkey(A, X)
    open(p('f.tsv'), 'w').write(f'F\t{RAB}\t40\nR\t{RAB}\nF\t{RAB}\t7\nF\t{RD}\t3\nF\t{RAX}\t1\nF\t{RAB}00\t1\nF\t{RAB}\nS\t{D}_b\t0\n')
    r = subprocess.run([sys.executable, PS, p('out.tsv'), p('keys.tsv'), p('shader_map.tsv'), '64', p('f.tsv')], capture_output=True, text=True)
    got = [l.rstrip('\n') for l in open(p('out.tsv')) if not l.startswith('#')] if r.returncode == 0 else r.stderr[-300:]
    ck(f'F 行：只留有同键 R 行的、同键取最小帧号、放表末（得 {got if isinstance(got, str) else len(got)} 行；{r.stdout.strip()[:90]}）',
       r.returncode == 0 and got == [f'R\t{RAB}', f'S\t{D}_b\t0', f'F\t{RAB}\t7'] and 'F（开局标记）1' in r.stdout)
print(f't_pso_seed：{n} 项，失败 {bad}')
sys.exit(1 if bad else 0)
