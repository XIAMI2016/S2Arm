#!/usr/bin/env python3
# 【负对照开始】下面的变异体按设计跑红；反证输出到【负对照结束】为止
# 【负对照结束】
"""程序自带常量段（C1）持久缓冲（rp_draw.c c1_buf_get，Wave P1）的点变异：
每个变异体在 build/ 下的副本里只重编 rp_draw.c 再链接，源码树不动。
  · t_c1_persist：同一程序第二次起复用同一块缓冲（顶点/片元各一块、互不串），换程序不串槽，会话收尾各 release 一次。
  · 负对照：重复插表 / 失败不回退 / 硬帽失效 / 会话收尾不换代 / 永久回退还分配，五种都必须红；
    失效判据两条腿：签名不判内容、换源指针不失效（合起来不弱于原槽表的 (src, len, 内容) 判据）；1,024 程序 × 5 轮只建一块 slab。
用法：python3 c1_persist_mutation_test.py
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tools'))
import cc_cache  # noqa: E402  同一局各变异测试共享不变源的目标文件（tools/cc_cache.py，S2A_CC_CACHE_DIR）
OUT = ROOT / 'build/c1-persist-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
SRC = 'graphics/nvn/replay/rp_draw.c'

CAP = '    if (g_c1_nslab >= c1_slab_cap()) return 0;'
FALLBACK = '''    for (int k = 0; k < RP_PROG_STAGES; k++) if (p->c1_state[k] != 1 && (pg->c1_ok >> k & 1) && pg->c1[k] && pg->c1_len[k]) p->c1_state[k] = 2;
    if (!slc_get_x(c, (uint64_t)(uintptr_t)pg ^ sig, ((uint64_t)(st + 1) << 60) | n, pg->c1[st], sl, 1)) return 0;'''
DRAW = 'g_gdraws == 1 && g_fb[1][0].u.b.buf == &g_arena_buf'

mutations = [
    ('已经落位的程序每次访问都重拷 slab', [('    if (state == 1 && p->c1_sig[st] == sig && p->c1_src[st] == pg->c1[st]) {', '    if (0 && state == 1 && p->c1_sig[st] == sig && p->c1_src[st] == pg->c1[st]) {')],
     'rp_test_c1_slab_creates() == c1'),
    ('建不出来也不回退', [(FALLBACK, '    (void)0;   // 变异：不回退 slc_get_x')], (DRAW, 'g_fb[1][0].u.b.off + 2304 <= sizeof g_arena')),
    ('硬帽失效（满了还建）', [(CAP, '    /* 变异：不判硬帽 */')], DRAW),
    ('结构体拷贝后换同首尾的 c1 不失效', [('if (state == 1 && p->c1_sig[st] == sig && p->c1_src[st] == pg->c1[st])', 'if (state == 1 && p->c1_sig[st] == sig)')],
     'memcmp(s1.buf->cpu + s1.off, b, LEN)'),
    ('会话收尾不换代', [('    if (p->c1_epoch != ep) c1_prog_reset(p, ep);', '    if (0) c1_prog_reset(p, ep);')],
     ('q.c1_epoch != rp_test_c1_epoch()', 'memcmp(s1.buf->cpu + s1.off, c1, LEN)', ' 0')),
    ('永久回退后还尝试分配', [('    if (state == 2 && p->c1_sig[st] == sig && p->c1_src[st] == pg->c1[st]) {', '    if (0 && state == 2 && p->c1_sig[st] == sig && p->c1_src[st] == pg->c1[st]) {')],
     'rp_test_c1_slab_tries() == t0'),
    # 失效判据两条腿：内容（t_c1_sig_content）与来源指针（上面「换同首尾的 c1」变异，t_c1_src_identity / t_c1_sig_ptr 抓）
    ('签名不判内容（同指针改内容沿用旧 slab）', [('    if (state == 1 && p->c1_sig[st] == sig && p->c1_src[st] == pg->c1[st]) {', '    if (state == 1 && p->c1_src[st] == pg->c1[st]) {')],
     '!memcmp(sc1.buf->cpu + sc1.off, c1, LEN)'),
]

others = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
          *('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
          'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
objs = []


def run(name, code):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / 'rp_draw.c'; src.write_text(code, encoding='utf-8')
    o = d / 'rp_draw.o'
    cc_cache.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    cc_cache.run([CC, *objs, str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180)


def main():
    for x in others:
        o = OUT / ('obj_%s.o' % Path(x).stem)
        cc_cache.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
        objs.append(str(o))
    src = (ROOT / SRC).read_text(encoding='utf-8')
    pos = run('positive', src)
    if pos.returncode:
        red_exit('正对照没过', pos)
    print('正对照：', [l for l in pos.stdout.splitlines() if '项检查' in l][-1:], flush=True)
    for i, (name, edits, want) in enumerate(mutations):
        code = src
        for old, new in edits:
            assert code.count(old) == 1, (name, '变异锚点', old[:60])
            code = code.replace(old, new)
        r = run('m%d' % i, code)
        out = r.stdout + r.stderr
        if r.returncode == 0:
            raise SystemExit(name + '：变异体居然通过了')
        wants = (want,) if isinstance(want, str) else tuple(want)
        seen = next((w for w in wants if w in out), None)
        if seen is None:
            reds = [l for l in out.splitlines() if '【红】' in l]
            raise SystemExit('%s：红在别处，期望含 %r\n%s' % (name, wants, '\n'.join(reds[:6])))
        print('  %s：已拦住（红在「%s」）' % (name, seen), flush=True)
    print('PASS: C1 持久缓冲共 %d 个变异体全部被单测拦住' % len(mutations))


main()
