#!/usr/bin/env python3
# 门禁覆盖：graphics/tools/direct/cs_pipelines.py graphics/tools/direct/base_pipelines.py
# 随包管线没编成的每支 / 每对完整输出落盘（--fail-log，只落失败的）：读数行和出包日志只留每份最后一行的前 160 字，12-24 玩家版出包一对 metal-tt 退出 1、
#   只剩「applegpu-nt command failed」，定不了因。夹具同 t_pipelines_winpath.py（2 支顶点 × 1 支片元 + 1 支计算），假 metal-tt 按 TTMODE：
# 期望手写：
#   ① ok：两个工具都退 0，失败文件不建
#   ② pairs：metal-tt 编这两对 / 这一支时吐三行（第一行、第二行、「error: applegpu-nt command failed」）退 1，预热对照出。
#      基础管线退 3，失败文件恰 2 段，段头分别含「拉取基础管线 0000000000000001 × 0000000000000003」「… 0000000000000002 × 0000000000000003」和「退出 1」，
#      每段三行原样都在；计算管线退 3，恰 1 段，段头含「计算管线 0000000000000004」，三行都在。读数行（stderr）照旧只有最后一行、没有「第一行」
#   ③ tool：metal-tt 一律报「not supported for deployment target」（工具级，起过一次就不再起）→ 基础管线只 1 段（首查预热对那次真起了进程），
#      后面两对没起进程不逐对重记；计算管线 1 段
import contextlib, hashlib, io, json, os, struct, sys, tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import cs_pipelines as cs, base_pipelines as bp

FAKE = '''#!%s
import os, sys
a = sys.argv[1:]
if "-version" in a: print("fake 1"); sys.exit(0)
out = a[a.index("-o") + 1] if "-o" in a else None
m = os.environ.get("TTMODE", "ok")
if "metal-tt" in os.path.basename(sys.argv[0]):
    if m == "tool": print("error: Architectures not supported for deployment target"); sys.exit(1)
    if m == "pairs" and not os.path.basename(out).startswith("s2a_warm"):
        print("第一行 stdout"); print("第二行 stderr", file=sys.stderr); print("error: applegpu-nt command failed"); sys.exit(1)
open(out, "wb").write(b"made")
''' % sys.executable

def tag(t, v): return t + struct.pack('<H', len(v)) + v

def metallib(name):
    """一个函数的 metallib（排布同 t_single_fn_lib.py），不声明函数常量"""
    mod = hashlib.sha256(name.encode()).digest() * 3; pub = struct.pack('<I', 4) + b'ENDT'; prv = struct.pack('<I', 4) + b'ENDT'
    e = (tag(b'NAME', name.encode() + b'\0') + tag(b'HASH', hashlib.sha256(mod).digest()) + tag(b'MDSZ', struct.pack('<Q', len(mod))) + tag(b'OFFT', bytes(24)) + b'ENDT')
    fl = struct.pack('<II', 1, 4 + len(e)) + e; o1 = 88 + len(fl); o2 = o1 + len(pub); o3 = o2 + len(prv)
    return b'MTLB' + bytes(12) + struct.pack('<Q', o3 + len(mod)) + struct.pack('<8Q', 88, len(fl), o1, len(pub), o2, len(prv), o3, len(mod)) + fl + pub + prv + mod

def library(d):
    """2 支顶点（带拉取库）× 1 支片元 + 1 支计算的直连库（同 t_pipelines_winpath.py）"""
    recs = {}
    for k in (1, 2): recs[k, 1] = json.dumps({'entry': 'main0', 'pull': {'slot': 16, 'entry': 'main0'}}).encode(); recs[k, 55] = metallib('main0')
    recs[3, 1] = json.dumps({'entry': 'ps'}).encode(); recs[3, 0] = metallib('ps')
    recs[4, 1] = json.dumps({'entry': 'cs'}).encode(); recs[4, 0] = metallib('cs')
    blob = b''; idx = b''
    for (k, kind), v in sorted(recs.items()): idx += struct.pack('<QBBHIQ', k, kind, 0, 0, len(v), len(blob)); blob += v
    b = d / 'b-000000000001'; b.mkdir(parents=True)
    (b / 'lib.idx').write_bytes(struct.pack('<8sIII', b'S2ALIB\0\0', 1, len(recs), 1) + bytes(28) + struct.pack('<QQ', len(blob), 0) + idx); (b / 'lib.000.pak').write_bytes(blob)
    (d / 'shader_pairs.tsv').write_text(f'{1:016x}\t{3:016x}\n{2:016x}\t{3:016x}\n'); (d / 'shader_map.tsv').write_text(f'x\t0\tcompute\t{4:016x}\tx\n')

bad = 0
def ck(name, ok):
    global bad; bad += not ok; print(('✓ ' if ok else '✗ ') + name)

def run(mod, direct, out, mode, fail):
    cs.TOOL_STOP.clear(); cs.TOOL_WHY.clear(); os.environ['TTMODE'] = mode
    sys.argv = ['x', str(direct), str(out), '--plat', 'ios', '--os', '26', '--arch', 'applegpu_g18p', '-j', '2', '--fail-log', str(fail)]
    err = io.StringIO()
    with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err): rc = mod.main()
    return rc, (fail.read_text(encoding='utf-8') if fail.is_file() else None), err.getvalue()

def blocks(text):
    return [b for b in (text or '').split('\n=== ') if b.strip()]

LINES = ('第一行 stdout', '第二行 stderr', 'error: applegpu-nt command failed')
K = lambda n: f'{n:016x}'
with tempfile.TemporaryDirectory() as t:
    t = Path(os.path.realpath(t)); tools = t / 'bin'; tools.mkdir()
    for n in ('metal', 'metallib', 'metal-tt'): (tools / f'{n}.exe').write_text(FAKE); (tools / f'{n}.exe').chmod(0o755)
    tmp = t / 'tmp'; tmp.mkdir()
    os.environ.update(S2A_METAL_BIN=str(tools), TEMP=str(tmp), TMP=str(tmp), TMPDIR=str(tmp), ProgramData=str(tools)); tempfile.tempdir = None
    cs.WIN = bp.WIN = True; bp.lzfse_here = lambda: False
    for m in (cs, bp): m.tt_env = lambda *a: dict(os.environ)
    d = t / 'direct'; library(d)

    b, c = run(bp, d, t / 'o1/b', 'ok', t / 'f1b.log'), run(cs, d, t / 'o1/c', 'ok', t / 'f1c.log')
    ck(f'① 都编成：基础管线 rc={b[0]}、计算管线 rc={c[0]}（期望 0 0），失败文件 {b[1] is not None} {c[1] is not None}（期望都不建）',
       (b[0], c[0], b[1], c[1]) == (0, 0, None, None))

    b = run(bp, d, t / 'o2/b', 'pairs', t / 'f2b.log'); bb = blocks(b[1])
    heads = sorted(x.splitlines()[0] for x in bb)
    ck(f'② 基础管线 rc={b[0]}（期望 3），失败 {len(bb)} 段（期望 2）：{heads}',
       b[0] == 3 and len(bb) == 2
       and any(f'拉取基础管线 {K(1)} × {K(3)}' in h and '退出 1' in h for h in heads)
       and any(f'拉取基础管线 {K(2)} × {K(3)}' in h and '退出 1' in h for h in heads)
       and all(all(l in x for l in LINES) for x in bb))
    ck('② 读数行照旧只有最后一行（stderr 有「applegpu-nt command failed」、没有「第一行」）', 'applegpu-nt command failed' in b[2] and '第一行' not in b[2])
    c = run(cs, d, t / 'o2/c', 'pairs', t / 'f2c.log'); cb = blocks(c[1])
    ck(f'② 计算管线 rc={c[0]}（期望 3），失败 {len(cb)} 段（期望 1）：{[x.splitlines()[0] for x in cb]}',
       c[0] == 3 and len(cb) == 1 and f'计算管线 {K(4)}' in cb[0].splitlines()[0] and all(l in cb[0] for l in LINES))

    b, c = run(bp, d, t / 'o3/b', 'tool', t / 'f3b.log'), run(cs, d, t / 'o3/c', 'tool', t / 'f3c.log')
    bb, cb = blocks(b[1]), blocks(c[1])
    ck(f'③ 工具级：基础管线 rc={b[0]} {len(bb)} 段（期望 3、1 段且是首查预热对）、计算管线 rc={c[0]} {len(cb)} 段（期望 3、1 段）',
       b[0] == 3 and len(bb) == 1 and '首查预热对' in bb[0].splitlines()[0] and c[0] == 3 and len(cb) == 1)
print(f't_pipelines_faillog：{bad} 项失败'); sys.exit(1 if bad else 0)
