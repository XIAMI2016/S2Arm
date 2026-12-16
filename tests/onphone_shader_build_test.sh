#!/bin/bash
# 门禁覆盖：ios/onphone_pack_shader.m ios/onphone_pack_shader.h pack/onphone/shader_build.py tests/onphone_shader_build_test.sh
# App 内 Metal 着色器出库（D 路库字节 + C 路管线归档）的实现自测：bash tests/onphone_shader_build_test.sh（Mac，约 10 秒）
#   这一段不做进程内编排全流程（那要一款游戏的产物根，跑法见 pack/onphone/shader_build.py 文件头），只核 C 侧四件事：
#   ① 源码存件目录口：s2a_onphone_shader_capture_msl 设的目录经 s2a_onphone_shader_capture_dir 原样取回（dsh 出库开头取，按库字节 sha256 存件），
#      NULL 关掉；编译回调自己不再存件（存件在 dsh 的 Metal.KeepSrc，tests/onphone_bp_src_test.py 核）
#   ② 基础管线：给一对真实 MSL 出 .mtl4archive.lzfse，文件名 = p + sha256("<顶点键>_b\t<片元键>_b\t<拉取入口>") 前 40 位（设备 hybrid_pkg_name 同式）
#   ③ 首查预热对：s2a_warm.metallib + s2a_warm.mtl4archive.lzfse 都在；库里两个函数（s2a_warm_v、s2a_warm_f）都在，且以这个库的两个函数按设备
#      hybrid_pkg_warm 同一描述（unspec、采样 1）查归档查得中（12-11：原先库只编了顶点那段、没有 s2a_warm_f，设备每局「预热对没起作用」，只核文件在没拦住）
#   ④ 反证：编不过的 MSL 返回非 0 且 err 有原文（不静默成功）
#   ⑤ 片元库缓存：两对共用一段片元源码（批库形态：一段源码两个片元函数），第二对用缓存的库也出成；
#      第二对的归档以 D 路库字节（newLibraryWithData，设备读法）按 build_pipeline_pair 同一描述查得中：缓存的库不改归档里的函数
#   ⑦ 装完后台编（s2a_onphone_pipelines_bg_run）：清单 4 对 = 已有输出 1、可编 2（其中 1 对在种子 R 行里）、缺源码 1 →
#      退 0、bg_stats {n 4, seed_first 1, built 2, had 1, nosrc 1, fail 0}、两对文件出现、种子那对先编（修改时间早）、.bg/ 删掉；再调一次退 1（没有清单）；
#      进度行 bg_progress.tsv：首行 0/4、末行 4/4（出包进度协议，阶段「装完后台编·基础管线」）
#   ⑧ 让路（出包在跑时停下）：同一张 2 对清单、1 路——yield 一上来就要让 → 退 4、一对没编、不写 bg_stats、.bg/ 留着；
#      yield 第 1 问放行、第 2 问起要让 → 退 4、编成 1 对；再不让路跑一遍 → 退 0、编成 1、已有 1、.bg/ 删掉（续跑接得上）
#   ⑨ 换包（同一路径换成另一份：装库 / 推送 / 重装）：编到一半把目录挪走、原路径放一份新包（只有清单）——
#      开编前就换 → 退 5、新包清单原样、新包里没有统计也没有产物；编完 1 对后换 → 退 5、那 1 对落在旧的那份里、新包原样
#   ⑫ 顶点库按最近使用淘汰（LRU，上限按源码字节 S2A_BG_VS_CACHE_BYTES）：1 路、上限放得下 2 份，A B A C A → 编 3 次、D E D F E → 4 次（FIFO / 满了清空 / 不淘汰都对不上）
#   ⑪ bg_stats 的 step 分步计时：⑩ 那 8 对——建管线、归档各计 8 次，顶点 / 片元源码各一份、库各编 1–3 次（按路），四项微秒 > 0
#   ⑬ 编译约定：出包编库与后台编基础管线的库都按 Mac 出包 iOS 链的约定编（Metal 3.2、relaxed 数学）：源码里 #if 守卫，版本或数学模式不对就编不过
#   ⑩ 同一片元的长清单（单阶段程序的款，每个顶点配同一个覆盖片元）：8 对共用一段片元源码、S2A_BG_LANES=3 → bg_stats lanes 3、编成 8（原先按片元切只 1 个单元、只开 1 路）
# 期望手写（不取自被测实现的输出）：文件名按设备同一公式另算；压缩件解压后前 4 字节应是归档魔数。
set -u
H=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d)
bad=0
trap 'rm -rf "$T"' EXIT
ck() { if eval "$2"; then echo "通 $1"; else echo "不通 $1"; bad=1; fi; }

clang -dynamiclib -O1 -fobjc-arc "$H/ios/onphone_pack_shader.m" -framework Metal -framework Foundation -lcompression \
    -o "$T/libshader.dylib" 2> "$T/clang.log" || { echo "红 编不出 onphone_pack_shader.m："; cat "$T/clang.log"; exit 1; }

cat > "$T/t.py" <<'PY'
import ctypes, hashlib, os, sys
L = ctypes.CDLL(sys.argv[1])
T = sys.argv[2]
c = ctypes.c_char_p
n = ctypes.c_size_t
VF = (b'#include <metal_stdlib>\nusing namespace metal;\n'
      b'vertex float4 main0_d(uint i [[vertex_id]]) { return float4(0, 0, 0, 1); }\n')
FF = (b'#include <metal_stdlib>\nusing namespace metal;\n'
      b'fragment float4 main0() { return float4(0); }\n')
BAD = b'#include <metal_stdlib>\nthis is not msl\n'

L.s2a_onphone_shader_compile_cb_get.restype = ctypes.c_void_p
CB = ctypes.CFUNCTYPE(ctypes.c_int, c, n, c, n, c, n)(L.s2a_onphone_shader_compile_cb_get())
L.s2a_onphone_shader_capture_msl.argtypes = [c]
L.s2a_onphone_shader_capture_dir.restype = c
L.s2a_onphone_build_base_pipeline.argtypes = [c, c, c, n, c, n, c, c, c, c, n, c, n]
L.s2a_onphone_build_base_pipeline.restype = ctypes.c_int
L.s2a_onphone_build_warm_pair.argtypes = [c, c, n]
L.s2a_onphone_build_warm_pair.restype = ctypes.c_int

def compile_(src, name):
    err = ctypes.create_string_buffer(1024)
    out = os.path.join(T, 'd-1', name + '.metallib')
    os.makedirs(os.path.dirname(out), exist_ok=True)
    rc = CB(src, len(src), out.encode(), ctypes.c_size_t(len(out) + 1), err, ctypes.c_size_t(len(err)))
    return rc, err.value.decode(errors='replace'), out

cap = os.path.join(T, 'cap')
os.makedirs(cap, exist_ok=True)
L.s2a_onphone_shader_capture_msl(cap.encode())
VK, FK = '0123456789ABCDEF', 'FEDCBA9876543210'

# ① 存件目录口
print('capdir_set', L.s2a_onphone_shader_capture_dir() == cap.encode())
rc1, _, _ = compile_(VF, VK + '_bp')
rc2, _, _ = compile_(FF, FK + '_b')
print('cb_no_capture', rc1, rc2, os.listdir(cap) == [])
L.s2a_onphone_shader_capture_msl(None)
print('capdir_off', L.s2a_onphone_shader_capture_dir() is None)
L.s2a_onphone_shader_capture_msl(cap.encode())
print('capdir_reset', L.s2a_onphone_shader_capture_dir() == cap.encode())
L.s2a_onphone_shader_capture_msl(None)

# ② 基础管线
pd = os.path.join(T, 'pipelines.ios26')
os.makedirs(pd, exist_ok=True)
err = ctypes.create_string_buffer(1024)
nm = ctypes.create_string_buffer(256)
prc = L.s2a_onphone_build_base_pipeline(VK.encode(), FK.encode(), VF, len(VF), FF, len(FF),
                                        b'main0_d', b'main0', pd.encode(), nm, ctypes.c_size_t(len(nm)), err, ctypes.c_size_t(len(err)))
want = 'p' + hashlib.sha256(f'{VK}_b\t{FK}_b\tmain0_d'.encode()).hexdigest()[:40] + '.mtl4archive.lzfse'
print('pair_rc', prc, err.value.decode(errors='replace')[:200])
print('pair_name', nm.value.decode() == want, nm.value.decode(), want)
print('pair_file', os.path.isfile(os.path.join(pd, want)))
print('pair_raw_gone', not os.path.exists(os.path.join(pd, want[:-6])))

# ③ 预热对
werr = ctypes.create_string_buffer(1024)
wrc = L.s2a_onphone_build_warm_pair(pd.encode(), werr, ctypes.c_size_t(len(werr)))
print('warm_rc', wrc, werr.value.decode(errors='replace')[:200])
print('warm_lib', os.path.isfile(os.path.join(pd, 's2a_warm.metallib')))
print('warm_arc', os.path.isfile(os.path.join(pd, 's2a_warm.mtl4archive.lzfse')))
if os.path.isfile(os.path.join(pd, 's2a_warm.mtl4archive.lzfse')):   # 设备读法：解压成原样归档，交给 t_base_pipelines 探针查
    lcw = ctypes.CDLL('/usr/lib/libcompression.dylib'); lcw.compression_decode_buffer.restype = ctypes.c_size_t
    lcw.compression_decode_buffer.argtypes = [c, n, c, n, c, n]
    zw = open(os.path.join(pd, 's2a_warm.mtl4archive.lzfse'), 'rb').read(); obw = ctypes.create_string_buffer(len(zw) * 20 + 65536)
    kw = lcw.compression_decode_buffer(obw, len(obw), zw, len(zw), None, 0x801)
    open(os.path.join(T, 'warm.mtl4archive'), 'wb').write(obw.raw[:kw])
    print('warm_probe_args', os.path.join(T, 'warm.mtl4archive'), os.path.join(pd, 's2a_warm.metallib'))

# ④ 反证：编不过
brc, berr, _ = compile_(BAD, 'X_b')
print('bad_rc', brc != 0, berr[:80])

# ⑬ 编译约定同 Mac 出包 iOS 链（-mios-version-min=18.0 即 Metal 3.2、-fmetal-math-mode=relaxed）：版本不是 3.2 或开着快速数学，源码里的 #error 让它编不过
GUARD = b'#if __METAL_VERSION__ != 320\n#error language version is not Metal 3.2\n#endif\n#ifdef __FAST_MATH__\n#error fast math is on\n#endif\n'
crc, cerr, _ = compile_(GUARD + FF, 'conv_b')
print('conv_rc', crc, cerr[:160])
cd = os.path.join(T, 'pipelines.conv')
os.makedirs(cd, exist_ok=True)
cerr2 = ctypes.create_string_buffer(1024)
cnm = ctypes.create_string_buffer(256)
crc2 = L.s2a_onphone_build_base_pipeline(VK.encode(), FK.encode(), GUARD + VF, len(GUARD + VF), GUARD + FF, len(GUARD + FF),
                                         b'main0_d', b'main0', cd.encode(), cnm, ctypes.c_size_t(len(cnm)), cerr2, ctypes.c_size_t(len(cerr2)))
print('conv_pair_rc', crc2, cerr2.value.decode(errors='replace')[:160])

# ⑤ 片元库缓存：同一段片元源码（两个片元函数）配同一顶点出两对
F2 = (b'#include <metal_stdlib>\nusing namespace metal;\n'
      b'fragment float4 sAA_main0() { return float4(1); }\nfragment float4 sBB_main0() { return float4(0.5); }\n')
K2A, K2B = 'AAAAAAAAAAAAAAAA', 'BBBBBBBBBBBBBBBB'
names = []
for fk, fn in ((K2A, b'sAA_main0'), (K2B, b'sBB_main0')):
    e2 = ctypes.create_string_buffer(1024); n2 = ctypes.create_string_buffer(256)
    r2 = L.s2a_onphone_build_base_pipeline(VK.encode(), fk.encode(), VF, len(VF), F2, len(F2), b'main0_d', fn, pd.encode(),
                                           n2, ctypes.c_size_t(len(n2)), e2, ctypes.c_size_t(len(e2)))
    names.append((r2, n2.value.decode(), e2.value.decode(errors='replace')[:120]))
L.s2a_onphone_build_base_pipeline_end()
w2 = ['p' + hashlib.sha256(f'{VK}_b\t{fk}_b\tmain0_d'.encode()).hexdigest()[:40] + '.mtl4archive.lzfse' for fk in (K2A, K2B)]
print('cache_pairs', [x[0] for x in names] == [0, 0] and [x[1] for x in names] == w2 and all(os.path.isfile(os.path.join(pd, x)) for x in w2), names)
# 设备读法查第二对：库 = D 路字节（编译回调写的 metallib），归档解压成原样
_, _, vlib = compile_(VF, 'v_lib')
_, _, flib = compile_(F2, 'f_lib')
_, _, flib1 = compile_(FF, 'f_lib1')
print('probe1_libs', vlib, flib1)
lc0 = ctypes.CDLL('/usr/lib/libcompression.dylib')
lc0.compression_decode_buffer.restype = ctypes.c_size_t
lc0.compression_decode_buffer.argtypes = [c, n, c, n, c, n]
z = open(os.path.join(pd, w2[1]), 'rb').read()
ob = ctypes.create_string_buffer(len(z) * 20 + 65536)
k = lc0.compression_decode_buffer(ob, len(ob), z, len(z), None, 0x801)
open(os.path.join(T, 'b2.mtl4archive'), 'wb').write(ob.raw[:k])
print('probe_args', os.path.join(T, 'b2.mtl4archive'), vlib, flib)

# ⑦ 装完后台编：清单 4 对，期望按手写计数
import json, shutil, time
bd = os.path.join(T, 'bgt', 'pipelines.ios26'); src = os.path.join(bd, '.bg', 'src'); os.makedirs(src)
sh = lambda b: hashlib.sha256(b).hexdigest()
for b in (VF, FF, F2): open(os.path.join(src, sh(b) + '.metal'), 'wb').write(b)
KC = 'CCCCCCCCCCCCCCCC'
rows = [(VK, FK, 'main0_d', 'main0', sh(VF), sh(FF)), (VK, K2A, 'main0_d', 'sAA_main0', sh(VF), sh(F2)),
        (VK, K2B, 'main0_d', 'sBB_main0', sh(VF), sh(F2)), (VK, KC, 'main0_d', 'main0', sh(VF), '0' * 64)]
open(os.path.join(bd, '.bg', 'plan.tsv'), 'w').write('# 表头\n' + ''.join('\t'.join(r) + '\n' for r in rows))
shutil.copy(os.path.join(pd, want), os.path.join(bd, want))   # 第一对已有输出
sd = os.path.join(T, 'bgt', 'wire'); os.makedirs(sd)
pad = lambda k: (k + '_b').encode().ljust(24, b'\0')
open(os.path.join(sd, 'pso_user.tsv'), 'w').write('S\tX\nR\t' + (pad(VK) + pad(K2B) + b'\1' * 40).hex() + '\nQ\tunknown\n')
YF = ctypes.CFUNCTYPE(ctypes.c_int)
# 1 路：「种子先编」判的是领取顺序；多路时各单元并行编，落盘先后不定（d4ca7035e 起同片元的对也切成单单元，按 mtime 判会偶发红）。多路由 ⑩ 管
os.environ['S2A_BG_LANES'] = '1'
L.s2a_onphone_pipelines_bg_run.argtypes = [c, c, YF, c, n]
sm = ctypes.create_string_buffer(2048)
os.environ['S2A_BG_LANES'] = '1'   # 「种子先编」按修改时间先后判：多路并行时两对同时编、谁先写完不定（12-10 编得快了以后 4 次红 2 次），只开 1 路判的才是领取顺序
brc = L.s2a_onphone_pipelines_bg_run(bd.encode(), sd.encode(), YF(), sm, ctypes.c_size_t(len(sm)))
del os.environ['S2A_BG_LANES']
print('bg_rc', brc, sm.value.decode(errors='replace')[:300])
st = json.load(open(os.path.join(bd, 'bg_stats.json')))
print('bg_stats', {k: st[k] for k in ('n', 'seed_first', 'built', 'had', 'nosrc', 'fail')} == {'n': 4, 'seed_first': 1, 'built': 2, 'had': 1, 'nosrc': 1, 'fail': 0}, st)
fa, fb = (os.path.join(bd, 'p' + hashlib.sha256(f'{VK}_b\t{k}_b\tmain0_d'.encode()).hexdigest()[:40] + '.mtl4archive.lzfse') for k in (K2A, K2B))
print('bg_files', os.path.isfile(fa) and os.path.isfile(fb))
print('bg_seed_first', os.path.isfile(fa) and os.path.isfile(fb) and os.stat(fb).st_mtime_ns < os.stat(fa).st_mtime_ns)
print('bg_gone', not os.path.exists(os.path.join(bd, '.bg')))
pl = [l.split('\t') for l in open(os.path.join(bd, 'bg_progress.tsv'), encoding='utf-8').read().splitlines()]
print('bg_prog', len(pl) >= 2 and all(len(r) == 4 and r[1] == '装完后台编·基础管线' and r[3] == '4' for r in pl) and pl[0][2] == '0' and pl[-1][2] == '4', pl)
print('bg_again', L.s2a_onphone_pipelines_bg_run(bd.encode(), sd.encode(), YF(), sm, ctypes.c_size_t(len(sm))))

# ⑧ 让路：2 对清单（共用片元源码 F2），1 路
os.environ['S2A_BG_LANES'] = '1'
yd = os.path.join(T, 'bgy', 'pipelines.ios26'); ys = os.path.join(yd, '.bg', 'src'); os.makedirs(ys)
for b in (VF, F2): open(os.path.join(ys, sh(b) + '.metal'), 'wb').write(b)
open(os.path.join(yd, '.bg', 'plan.tsv'), 'w').write('# 表头\n' + ''.join('\t'.join(r) + '\n' for r in rows[1:3]))
yout = lambda: sorted(x for x in os.listdir(yd) if x.endswith('.mtl4archive.lzfse'))
r1 = L.s2a_onphone_pipelines_bg_run(yd.encode(), None, YF(lambda: 1), sm, ctypes.c_size_t(len(sm)))
print('yield_all', r1 == 4 and yout() == [] and not os.path.exists(os.path.join(yd, 'bg_stats.json')) and os.path.isfile(os.path.join(yd, '.bg', 'plan.tsv')), r1, sm.value.decode(errors='replace')[:200])
asked = [0]
def once():
    asked[0] += 1
    return 0 if asked[0] == 1 else 1
r2 = L.s2a_onphone_pipelines_bg_run(yd.encode(), None, YF(once), sm, ctypes.c_size_t(len(sm)))
print('yield_after1', r2 == 4 and len(yout()) == 1 and not os.path.exists(os.path.join(yd, 'bg_stats.json')) and os.path.isfile(os.path.join(yd, '.bg', 'plan.tsv')), r2, yout())
r3 = L.s2a_onphone_pipelines_bg_run(yd.encode(), None, YF(), sm, ctypes.c_size_t(len(sm)))
st3 = json.load(open(os.path.join(yd, 'bg_stats.json'))) if os.path.isfile(os.path.join(yd, 'bg_stats.json')) else {}
print('yield_resume', r3 == 0 and len(yout()) == 2 and {k: st3.get(k) for k in ('n', 'built', 'had', 'nosrc', 'fail')} == {'n': 2, 'built': 1, 'had': 1, 'nosrc': 0, 'fail': 0} and not os.path.exists(os.path.join(yd, '.bg')), r3, st3)

# ⑨ 换包：每对编之前要问一次 yield，借它在第 k 问时把目录换掉（换后照常放行，看实现自己认不认得出包换了）
NEWPLAN = '# 新包的清单\n'
def swap_case(tag, at):
    d = os.path.join(T, 'bgs_' + tag, 'pipelines.ios26'); s_ = os.path.join(d, '.bg', 'src'); os.makedirs(s_)
    for b in (VF, F2): open(os.path.join(s_, sh(b) + '.metal'), 'wb').write(b)
    open(os.path.join(d, '.bg', 'plan.tsv'), 'w').write('# 表头\n' + ''.join('\t'.join(r) + '\n' for r in rows[1:3]))
    old = d + '.old'; k = [0]
    def hook():
        k[0] += 1
        if k[0] == at:
            os.rename(d, old); os.makedirs(os.path.join(d, '.bg')); open(os.path.join(d, '.bg', 'plan.tsv'), 'w').write(NEWPLAN)
        return 0
    rc = L.s2a_onphone_pipelines_bg_run(d.encode(), None, YF(hook), sm, ctypes.c_size_t(len(sm)))
    arcs = lambda x: sorted(f for f in os.listdir(x) if f.endswith('.mtl4archive.lzfse')) if os.path.isdir(x) else []
    new_ok = open(os.path.join(d, '.bg', 'plan.tsv')).read() == NEWPLAN if os.path.isfile(os.path.join(d, '.bg', 'plan.tsv')) else False
    return rc, new_ok, os.path.exists(os.path.join(d, 'bg_stats.json')), arcs(d), arcs(old), sm.value.decode(errors='replace')[:200]
a = swap_case('a', 1)
print('swap_before', a[0] == 5 and a[1] and not a[2] and a[3] == [] and a[4] == [], a)
b = swap_case('b', 2)
print('swap_after1', b[0] == 5 and b[1] and not b[2] and b[3] == [] and len(b[4]) == 1, b)
# ⑩ 同一片元的长清单也要多路（单阶段程序的款：每个顶点着色器配同一个覆盖片元，12-09 真机 4021 对只开 1 路）：8 对共用片元 F2、指定 3 路 → 3 路、8 对全编成
os.environ['S2A_BG_LANES'] = '3'
md = os.path.join(T, 'bgm', 'pipelines.ios26'); os.makedirs(os.path.join(md, '.bg', 'src'))
for b in (VF, F2): open(os.path.join(md, '.bg', 'src', sh(b) + '.metal'), 'wb').write(b)
mrows = [('%016X' % (0xA0 + i), K2A, 'main0_d', 'sAA_main0', sh(VF), sh(F2)) for i in range(8)]
open(os.path.join(md, '.bg', 'plan.tsv'), 'w').write('# 表头\n' + ''.join('\t'.join(r) + '\n' for r in mrows))
rm = L.s2a_onphone_pipelines_bg_run(md.encode(), None, YF(), sm, ctypes.c_size_t(len(sm)))
sm_ = json.load(open(os.path.join(md, 'bg_stats.json'))) if os.path.isfile(os.path.join(md, 'bg_stats.json')) else {}
print('one_frag_lanes', rm == 0 and sm_.get('lanes') == 3 and sm_.get('built') == 8 and sm_.get('fail') == 0, rm, {k: sm_.get(k) for k in ('lanes', 'built', 'fail', 'n')})
del os.environ['S2A_BG_LANES']
# ⑪ 分步计时（12-10）：8 对全编成 → 建管线、归档各计 8 次、微秒 > 0；顶点 / 片元源码各只有一份，库各编 1–3 次（每路片元单槽；顶点缓存各路共用，两路同时缺可各编一次）
stp = sm_.get('step') or {}
print('step_time', stp.get('pso_n') == 8 and stp.get('archive_n') == 8 and 1 <= stp.get('vs_lib_n', 0) <= 3 and 1 <= stp.get('fs_lib_n', 0) <= 3
      and all(stp.get(k, 0) > 0 for k in ('vs_lib_us', 'fs_lib_us', 'pso_us', 'archive_us')), stp)
# ⑫ 顶点库按最近使用淘汰（12-10）：1 路、上限 = 2.5 份源码字节（放得下 2 份），同一片元，顶点源码按序列编，看 step.vs_lib_n：
#   A B A C A → 3（FIFO / 满了清空都是 4）；再换一组 D E D F E → 4（不淘汰——旧代码上限 256 份——是 3）
os.environ['S2A_BG_LANES'] = '1'
def lru_run(tag, seq):
    vs = {c: VF + ('\n// pad %s\n' % c).encode() for c in sorted(set(seq))}
    os.environ['S2A_BG_VS_CACHE_BYTES'] = str(int(len(next(iter(vs.values()))) * 2.5))
    d = os.path.join(T, 'lru_' + tag, 'pipelines.ios26'); os.makedirs(os.path.join(d, '.bg', 'src'))
    for b in list(vs.values()) + [F2]: open(os.path.join(d, '.bg', 'src', sh(b) + '.metal'), 'wb').write(b)
    rr = [('%016X' % (0xC0 + 16 * ord(tag) + i), K2A, 'main0_d', 'sAA_main0', sh(vs[c]), sh(F2)) for i, c in enumerate(seq)]
    open(os.path.join(d, '.bg', 'plan.tsv'), 'w').write('# 表头\n' + ''.join('\t'.join(r) + '\n' for r in rr))
    r = L.s2a_onphone_pipelines_bg_run(d.encode(), None, YF(), sm, ctypes.c_size_t(len(sm)))
    st = json.load(open(os.path.join(d, 'bg_stats.json'))) if os.path.isfile(os.path.join(d, 'bg_stats.json')) else {}
    return r, st.get('built'), (st.get('step') or {}).get('vs_lib_n')
l1, l2 = lru_run('a', 'ABACA'), lru_run('b', 'DEDFE')
print('vs_lru', l1 == (0, 5, 3) and l2 == (0, 5, 4), l1, l2)
del os.environ['S2A_BG_LANES'], os.environ['S2A_BG_VS_CACHE_BYTES']

# 压缩件解压后应是归档（前 4 字节不是 lzfse 流的块头，而是解开的归档）
lc = ctypes.CDLL('/usr/lib/libcompression.dylib')
lc.compression_decode_buffer.restype = ctypes.c_size_t
lc.compression_decode_buffer.argtypes = [c, n, c, n, c, n]
raw = open(os.path.join(pd, want), 'rb').read()
out = ctypes.create_string_buffer(len(raw) * 20 + 65536)
got = lc.compression_decode_buffer(out, len(out), raw, len(raw), None, 0x801)
print('arc_head', got > 0, out.raw[:8].hex())
PY

out=$(python3 -I "$T/t.py" "$T/libshader.dylib" "$T" 2>&1) || { echo "红 自测脚本异常："; echo "$out"; exit 1; }
echo "$out" | sed 's/^/    /'

ck "① 存件目录设了取得回" "grep -qx 'capdir_set True' <<< \"$out\""
ck "① 编译回调自己不存件" "grep -qx 'cb_no_capture 0 0 True' <<< \"$out\""
ck "① 存件目录关掉取回空" "grep -qx 'capdir_off True' <<< \"$out\""
ck "① 存件目录关后再设取得回" "grep -qx 'capdir_reset True' <<< \"$out\""
ck "② 基础管线出成" "grep -qx 'pair_rc 0 ' <<< \"$out\""
ck "② 文件名同设备公式" "grep -qx 'pair_name True .*' <<< \"$out\""
ck "② 归档在、原样不留" "grep -qx 'pair_file True' <<< \"$out\" && grep -qx 'pair_raw_gone True' <<< \"$out\""
ck "③ 预热对库与归档都在" "grep -qx 'warm_rc 0 ' <<< \"$out\" && grep -qx 'warm_lib True' <<< \"$out\" && grep -qx 'warm_arc True' <<< \"$out\""
ck "④ 反证：编不过返回非 0 且有原文" "grep -qx 'bad_rc True .*' <<< \"$out\""
ck "⑬ 编译约定：出包编库是 Metal 3.2、relaxed 数学（同 Mac 出包 iOS 链）" "grep -qx 'conv_rc 0 ' <<< \"$out\""
ck "⑬ 编译约定：后台编基础管线的顶点 / 片元库同一约定" "grep -qx 'conv_pair_rc 0 ' <<< \"$out\""
ck "② 压缩件解压得出归档字节" "grep -qx 'arc_head True .*' <<< \"$out\""
ck "⑤ 共用片元源码两对都出成（第二对用缓存的库）" "grep -q '^cache_pairs True' <<< \"$out\""
ck "⑦ 后台编退 0" "grep -q '^bg_rc 0 ' <<< \"$out\""
ck "⑦ 后台编计数 n4 种子在前1 编成2 已有1 缺源码1 编不成0" "grep -q '^bg_stats True' <<< \"$out\""
ck "⑦ 两对归档出现" "grep -qx 'bg_files True' <<< \"$out\""
ck "⑦ 种子里的对先编" "grep -qx 'bg_seed_first True' <<< \"$out\""
ck "⑦ 走完删 .bg/" "grep -qx 'bg_gone True' <<< \"$out\""
ck "⑦ 进度行：bg_progress.tsv 首行 0/4、末行 4/4，同出包进度协议" "grep -q '^bg_prog True' <<< \"$out\""
ck "⑦ 再调没有清单退 1" "grep -qx 'bg_again 1' <<< \"$out\""
ck "⑧ 一上来就让路：退 4、没编、不写 bg_stats、清单留着" "grep -q '^yield_all True' <<< \"$out\""
ck "⑧ 编 1 对后让路：退 4、出 1 对、清单留着" "grep -q '^yield_after1 True' <<< \"$out\""
ck "⑧ 不让路再跑：退 0、编成 1 已有 1、删 .bg/" "grep -q '^yield_resume True' <<< \"$out\""
ck "⑨ 开编前换包：退 5、新包清单原样、新包无统计无产物" "grep -q '^swap_before True' <<< \"$out\""
ck "⑨ 编完 1 对后换包：退 5、那对落在旧的那份、新包原样" "grep -q '^swap_after1 True' <<< \"$out\""
ck "⑩ 同一片元的 8 对清单指定 3 路：开 3 路、8 对全编成" "grep -q '^one_frag_lanes True' <<< \"$out\""
ck "⑪ bg_stats 分步计时：建管线 / 归档各 8 次、顶点 / 片元库各 1–3 次、四项微秒 > 0" "grep -q '^step_time True' <<< \"$out\""
ck "⑫ 顶点库按最近使用淘汰：A B A C A 编 3 次、D E D F E 编 4 次（上限放得下 2 份）" "grep -q '^vs_lru True' <<< \"$out\""
cat > "$T/probe.m" <<'M'
// 查归档：库按 D 路字节 newLibraryWithData 载入（设备读法），描述同 build_pipeline_pair（只给两个函数描述）
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
static id<MTLLibrary> load(id<MTLDevice> d, const char *p) { NSData *b = [NSData dataWithContentsOfFile:@(p)]; NSError *e = nil;
    return b ? [d newLibraryWithData:dispatch_data_create(b.bytes, b.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&e] : nil; }
int main(int c, char **v) { @autoreleasepool { if (@available(macOS 26.0, *)) {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil;
    id<MTL4Archive> ar = [d newArchiveWithURL:[NSURL fileURLWithPath:@(v[1])] error:&e];
    MTL4LibraryFunctionDescriptor *vf = [MTL4LibraryFunctionDescriptor new], *ff = [MTL4LibraryFunctionDescriptor new];
    vf.library = load(d, v[2]); vf.name = @(v[3]); ff.library = load(d, v[4]); ff.name = @(v[5]);
    MTL4RenderPipelineDescriptor *p = [MTL4RenderPipelineDescriptor new]; p.vertexFunctionDescriptor = vf; p.fragmentFunctionDescriptor = ff;
    printf("hit=%d\n", ar && vf.library && ff.library && [ar newRenderPipelineStateWithDescriptor:p error:&e] != nil); return 0; } return 2; } }
M
clang -fobjc-arc -framework Metal -framework Foundation "$T/probe.m" -o "$T/probe" 2> "$T/probe.log" || cat "$T/probe.log"
read -r _ arc vl fl <<< "$(grep '^probe_args ' <<< "$out")"
read -r _ vl1 fl1 <<< "$(grep '^probe1_libs ' <<< "$out")"
clang -fobjc-arc -O1 -o "$T/t_bp" "$H/graphics/tools/direct/tests/t_base_pipelines.m" -framework Metal -framework Foundation 2> "$T/cc_bp.log" || { echo "红 编 t_base_pipelines 失败："; cat "$T/cc_bp.log"; bad=1; }
hit=$("$T/t_bp" "$arc" "$vl" main0_d "$fl" sBB_main0 u 1 2>&1)
echo "    以 D 路库字节查第二对（unspec）：$hit"
ck "⑤ 第二对（缓存的片元库）归档以 D 路库字节查得中" "grep -qx 'hit=1 spec=.*' <<< \"$hit\""
read -r _ warc wlib <<< "$(grep '^warm_probe_args ' <<< "$out")"
whit=$("$T/t_bp" "${warc:-none}" "${wlib:-none}" s2a_warm_v "${wlib:-none}" s2a_warm_f u 1 2>&1)
echo "    预热对（库里两个函数、unspec 采样 1，同设备 hybrid_pkg_warm）：$whit"
ck "③ 预热库里两个函数都在、以它们查预热归档查得中" "grep -qx 'hit=1 spec=.*' <<< \"$whit\""
# ⑥ 建时 unspec / 查时 unspec 命中（后续项 1 的核心判据）：解压第一对归档，用 t_base_pipelines 探针以 unspec 描述查；负对照：附件 0 留空、1–7 写 Invalid（非 unspec）查不中
want1=$(awk '/^pair_name / {print $3}' <<< "$out")   # shell 层拿第一对归档名（pair_name <bool> <name> <want>，第三列）
clang -fobjc-arc -O1 -o "$T/t_bp" "$H/graphics/tools/direct/tests/t_base_pipelines.m" -framework Metal -framework Foundation 2> "$T/cc_bp.log" || { echo "红 编 t_base_pipelines 失败："; cat "$T/cc_bp.log"; bad=1; }
python3 -I -c "
import ctypes, sys
lc=ctypes.CDLL('/usr/lib/libcompression.dylib')
lc.compression_decode_buffer.restype=ctypes.c_size_t
lc.compression_decode_buffer.argtypes=[ctypes.c_char_p,ctypes.c_size_t,ctypes.c_char_p,ctypes.c_size_t,ctypes.c_char_p,ctypes.c_size_t]
z=open(sys.argv[1],'rb').read(); ob=ctypes.create_string_buffer(len(z)*20+65536)
k=lc.compression_decode_buffer(ob,len(ob),z,len(z),None,0x801); open(sys.argv[2],'wb').write(ob.raw[:k])
" "$T/pipelines.ios26/$want1" "$T/p1.mtl4archive"
hit_u=$("$T/t_bp" "$T/p1.mtl4archive" "$vl1" main0_d "$fl1" main0 u 1 2>&1)
echo "    建时 unspec / 查时 unspec：$hit_u"
ck "⑥ 建时 unspec / 查时 unspec 查中（正）" "grep -qx 'hit=1 spec=.*' <<< \"$hit_u\""
echo "【负对照开始】"
hit_i=$("$T/t_bp" "$T/p1.mtl4archive" "$vl1" main0_d "$fl1" main0 i 1 2>&1)
echo "    建时 unspec / 查时 non-unspec（负对照）：${hit_i}"
ck "⑥ 建时 unspec / 查时 non-unspec 查不中（负）" "grep -qx 'hit=0 spec=-' <<< \"$hit_i\""
echo "【负对照结束】"
[ "$bad" = 0 ] && echo "🟢 onphone shader build $(grep -c "^ck " "$0") 项全通" || echo "🔴 有不通的项"
exit "$bad"
