#!/usr/bin/env python3
# 门禁覆盖：graphics/tools/direct/cs_pipelines.py graphics/tools/direct/base_pipelines.py
# Windows 出包机绕开 metal-tt 的查询锁（12-14）：头一份 metal-tt 与直调各出一次、内容相同，其余的直接起翻译器。假工具包照真的布局（bin/ 外壳 + metal/<版本>/bin 真工具），每起一次记一行。
# 期望手写（4 份、1 或 2 个架构）：
#   ① 布局对、字节相同 → metal-tt 1 次；翻译器 4 × 架构数 次，两架构时 air-lipo 4 次；4 份都与 metal-tt 出的相同
#   ② 打包器出的字节不同 → 头一份比出来就不直调：metal-tt 4 次、翻译器 1 次，4 份都是 metal-tt 的字节
#   ③ 工具包里没有 metal/<版本>/bin → metal-tt 4 次、翻译器 0 次
#   ④ 第 3 份翻译器失败 → 只有它交回 metal-tt：metal-tt 2 次，4 份齐
#   ⑤ metal-tt 说这个目标不支持（工具级）→ 一次都不直调、后面的不再起
#   ⑥ 改名时先到的那份正被读着（Windows 拒绝覆盖）→ 用先到的、临时件不留；目标不在还被拒（真没权限）→ 照抛
#   ⑦ 内容比对：只差随机临时名 specialize-xxxxxx.metallib 和 UUID、目录表条目随 UUID 换位 → 同；代码差一个字节、长度不同 → 不同
import os, sys, tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import cs_pipelines as cs

FAKE = '''#!%s
import os, sys
n = os.path.basename(sys.argv[0])[:-4]; a = sys.argv[1:]; m = os.environ["MODE"]
open(os.environ["CALLS"], "a").write(n + chr(10))
out = a[a.index("-output" if n == "air-lipo" else "-o") + 1]
arch = [a[i + 1] for i, x in enumerate(a) if x == "-arch"]
src = lambda: open(next(x for x in a if x.endswith(".mtlp-json"))).read()
if n == "metal-tt":
    if m == "unsupported": print("error: Architectures not supported for deployment target"); sys.exit(1)
    r = "P(" + "+".join(x + ":" + src() for x in arch) + ")"
elif n == "applegpu-nt":
    if m == "nt3" and src() == "s3": sys.exit(1)
    r = arch[0] + ":" + src()
elif n == "air-lipo": r = "+".join(open(x).read() for x in a[a.index("-create") + 1:a.index("-output")])
else: r = ("X(" if m == "differ" else "P(") + open(a[0]).read() + ")"
open(out, "w").write(r)
''' % sys.executable
bad = 0


def case(name, mode, archs, want, layout=True):
    global bad
    with tempfile.TemporaryDirectory() as t:
        t = Path(os.path.realpath(t)) / 'Two Words'; work = t / 'w'; work.mkdir(parents=True); calls = t / 'calls'; calls.touch()
        tools = [t / 'kit/bin/metal-tt.exe'] + ([t / f'kit/metal/1/bin/{n}.exe' for n in ('applegpu-nt', 'air-lipo', 'air-pack')] if layout else [])
        for p in tools: p.parent.mkdir(parents=True, exist_ok=True); p.write_text(FAKE); p.chmod(0o755)
        cs.WIN = True; cs._DIRECT.clear(); cs.TOOL_STOP.clear(); cs.TOOL_WHY.clear(); made = []
        for i in range(1, 5):
            (work / f'{i}.mtlp-json').write_text(f's{i}')
            rc, _ = cs.run_tt([str(tools[0])] + [x for a in archs for x in ('-arch', a)] + ['-ios-version-min', '26.0', str(work / f'{i}.mtlp-json'), '-o', str(work / f'{i}.bin')],
                              dict(os.environ, MODE=mode, CALLS=str(calls)), work / f'{i}.log')
            made.append(rc == 0 and (work / f'{i}.bin').read_text() == 'P(' + '+'.join(f'{a}:s{i}' for a in archs) + ')')
        c = calls.read_text().split(); got = (sum(made), *(c.count(n) for n in ('metal-tt', 'applegpu-nt', 'air-lipo')))
        left = [p.name for p in work.iterdir() if '.nt' in p.name or p.suffix in ('.fat', '.probe')]
        ok = got == want and not left; bad += not ok
        print(f'{"✓" if ok else "✗"} {name}：出对 {got[0]} / 4 份，metal-tt {got[1]} 次、翻译器 {got[2]} 次、air-lipo {got[3]} 次（期望 {want}）' + (f'，残留 {left}' if left else ''))


case('① 一个架构', 'ok', ('g18p',), (4, 1, 4, 0))
case('① 两个架构', 'ok', ('g18p', 'g17p'), (4, 1, 8, 4))
case('② 字节不同 → 不直调', 'differ', ('g18p',), (4, 4, 1, 0))
case('③ 认不出布局 → 不直调', 'ok', ('g18p',), (4, 4, 0, 0), layout=False)
case('④ 第 3 份翻译器失败 → 那份交回 metal-tt', 'nt3', ('g18p',), (4, 2, 4, 0))
case('⑤ 目标不支持 → 不直调、不再起', 'unsupported', ('g18p',), (0, 1, 0, 0))
with tempfile.TemporaryDirectory() as t:
    t = Path(t); (t / 'a').write_text('new'); (t / 'd').write_text('old'); real = os.replace

    def deny(a, b): raise PermissionError(13, 'in use')
    os.replace = deny
    try:
        cs.put_same(t / 'a', t / 'd'); ok = (t / 'd').read_text() == 'old' and not (t / 'a').exists()
        (t / 'a').write_text('new')
        try: cs.put_same(t / 'a', t / 'none'); ok = False
        except PermissionError: pass
    finally: os.replace = real
    bad += not ok; print(('✓' if ok else '✗') + ' ⑥ 改名撞上正被读的同名件')
E1, E2 = b'\x11' * 8, b'\x22' * 8   # 目录表里两条的偏移：UUID 排序变了条目就换位
def lib(u, v, name, code=b'CODECODE', swap=False):
    t = [u + E1, v + E2]
    return b'\x1b\0\0\0\x18\0\0\0' + u + b''.join(t[::-1] if swap else t) + code + b'..UUID\x10\0' + v + b'ENDTNAME' + name
A = lib(b'a' * 16, b'b' * 16, b'specialize-0d7ba1.metallib')
got = [cs.tt_core(A) == cs.tt_core(x) for x in (lib(b'c' * 16, b'd\n' * 8, b'specialize-ace33a.metallib', swap=True), lib(b'a' * 16, b'b' * 16, b'specialize-0d7ba1.metallib', b'CODECODF'), A + b'x')]
bad += got != [True, False, False]; print(f'{"✓" if got == [True, False, False] else "✗"} ⑦ 内容比对 {got}（期望 [True, False, False]）')
print(f't_pipelines_direct：{bad} 项失败'); sys.exit(1 if bad else 0)
