#!/usr/bin/env python3
"""块线性 CPU 贴图局部重传（rp_res.c upload_bl_dirty + nvn_deswizzle.c nvn_deswizzle_rect）的负对照：
正控 t_nvn_replay 全绿；六个变异（撤调用、矩形列号算错、解排横向起点算错、不比散列、重传不记散列、去掉「变的过半整张传」）每个都要让 t_tex_bl_dirty_rects 红。
编法同 android/tests/tbuf_replay_core_test.py（native-test-nvn_replay 同款）。用法：python3 graphics/nvn/tests/tex_bl_dirty_mutation_test.py"""
import os, subprocess, sys, tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(root / 'tools'))
import cc_cache  # noqa: E402  同一局各变异测试共享不变源的目标文件（tools/cc_cache.py，S2A_CC_CACHE_DIR）
out = Path(tempfile.mkdtemp(prefix='tex-bl-dirty-'))
base = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
        *('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'rp_draw.c', 'nvn_unimpl.c')),
        'graphics/nvn/gfx/nvn/nvn_tex.c']
inc = ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay')
RES, DSW = 'graphics/nvn/replay/rp_res.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c'

def run(name, res, dsw):
    exe = out / name
    weak = subprocess.check_output([sys.executable, str(root / 'tools/weak_link_decl.py'), 'flags', 'replay'], text=True, cwd=root).split() if sys.platform == 'darwin' else []
    args = [os.environ.get('CC', 'cc'), '-O2', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-Werror',
            '-iquote', str(root / 'graphics/nvn/replay'), '-iquote', str(root / 'graphics/nvn/gfx/tex'),
            *('-I' + str(root / p) for p in inc), *(str(root / p) for p in base), str(res), str(dsw), *weak, '-lm', '-o', str(exe)]
    cc_cache.run(args, check=True, cwd=root)
    return subprocess.run([str(exe), str(root / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=root)

def mutate(src, old, new, name):
    code = (root / src).read_text()
    if code.count(old) != 1: raise SystemExit(f'变异锚点变了：{name}')
    p = out / (name + '-' + Path(src).name); p.write_text(code.replace(old, new)); return p

r = run('pos', root / RES, root / DSW)
if r.returncode or '0 项红' not in r.stdout: sys.stdout.write(r.stdout[-3000:]); raise SystemExit('【红】正控没绿')
print('正控：t_nvn_replay 全绿')
M = [
    ('撤调用', RES, '                if (xc && pr < 0) pr = upload_bl_dirty(t, x, xc);', '                (void)upload_bl_dirty;'),
    ('列号算错', RES, 'const uint32_t x = (uint32_t)(c0 * cw), yy = (uint32_t)(r * rh);', 'const uint32_t x = 0, yy = (uint32_t)(r * rh);'),
    ('解排横向起点算错', DSW, 'memcpy(row + x, bl + nvn_bl_offset(x_bytes + x, y_rows + y, 0, lb, rows, th, td), n);', 'memcpy(row + x, bl + nvn_bl_offset(x, y_rows + y, 0, lb, rows, th, td), n);'),
    ('不比散列', RES, 'if (h == x->ph[k]) bits[k >> 6] &= ~(1ull << (k & 63)); else x->ph[k] = h;', 'x->ph[k] = h;'),
    ('重传不记散列', RES, 'bl_static_ok(t)) bl_ph_all(t, x); else bl_ph_drop(x);', 'bl_static_ok(t) && 0) bl_ph_all(t, x); else bl_ph_drop(x);'),
    ('不看脏的过半', RES, 'if (!ok || dirty * 2 > len) { free(L.r); return -1; }', 'if (!ok || dirty * 0 > len) { free(L.r); return -1; }'),
]
bad = 0
print('【负对照开始】', flush=True)
for name, src, old, new in M:
    p = mutate(src, old, new, name)
    r = run(name, p if src == RES else root / RES, p if src == DSW else root / DSW)
    red = r.returncode != 0 and any('【红】' in l and 't_nvn_replay.c:' in l for l in r.stdout.splitlines())
    print(f'负对照 {name}：{"红" if red else "【红】没红"}')
    bad += not red
print('【负对照结束】', flush=True)
if bad: raise SystemExit(f'【红】{bad} 个负对照没红')
print(f'PASS: 块线性局部重传：正控全绿，{len(M)} 个负对照都红')
