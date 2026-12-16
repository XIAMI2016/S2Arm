#!/usr/bin/env python3
"""跨局首用贴图双指纹验证预算预上传（rp_tex_pre.inc）单测与变异负对照：
正控 t_nvn_tex_pre 全绿；10 项核心变异（跳过双指纹校验、撤 16KiB 门槛、撤 32MiB 预算上限、撤内存余量守卫、撤 60% 命中止损、撤 nvk_tex_pre=0 关闸、还原旧尾交换饿死、还原尾 4KiB 指纹、撤冷环退避、还原 24MiB 门槛）
每个都必须让 t_nvn_tex_pre 变红。用法：python3 graphics/nvn/tests/tex_pre_mutation_test.py"""
import os, shutil, subprocess, sys, tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[3]
out = Path(tempfile.mkdtemp(prefix='tex-pre-mut-'))
base = [
    'graphics/nvn/tests/t_nvn_tex_pre.c',
    'graphics/nvn/tests/nvn_clear_view_unused.c',
    *('graphics/nvn/replay/' + x for x in (
        'rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c',
        'rp_state.c', 'rp_entry.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'rp_draw.c', 'nvn_unimpl.c',
    )),
    'graphics/nvn/gfx/nvn/nvn_tex.c',
    'graphics/nvn/gfx/tex/nvn_deswizzle.c',
]
inc = ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay')
RES = 'graphics/nvn/replay/rp_res.c'
PRE = 'graphics/nvn/replay/rp_tex_pre.inc'

cc = os.environ.get('CC', 'cc')
cflags = [
    '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11',
    '-D_DEFAULT_SOURCE', '-Werror',
    '-iquote', str(root / 'graphics/nvn/replay'),
    '-iquote', str(root / 'graphics/nvn/gfx/tex'),
    *('-I' + str(root / p) for p in inc),
]
weak = (
    subprocess.check_output([sys.executable, str(root / 'tools/weak_link_decl.py'), 'flags', 'replay'], text=True, cwd=root).split()
    if sys.platform == 'darwin' else []
)


def compile_base_objs():
    objs = []
    procs = []
    for idx, rel in enumerate(base):
        obj = out / f'base_{idx}.o'
        objs.append(str(obj))
        p = subprocess.Popen([cc, *cflags, '-c', str(root / rel), '-o', str(obj)], cwd=root)
        procs.append((rel, p))
    for rel, p in procs:
        if p.wait() != 0:
            raise SystemExit(f'编译失败：{rel}')
    return objs


def run(name, base_objs, pre_override=None):
    exe = out / name
    work_inc = []
    res_src = root / RES
    if pre_override is not None:
        mdir = out / ('dir-' + name)
        mdir.mkdir(parents=True, exist_ok=True)
        (mdir / 'rp_tex_pre.inc').write_text(pre_override)
        for f in (root / 'graphics/nvn/replay').iterdir():
            if f.name == 'rp_tex_pre.inc':
                continue
            dst = mdir / f.name
            if not dst.exists():
                dst.symlink_to(f)
        res_src = mdir / 'rp_res.c'
        work_inc = ['-iquote', str(mdir)]
    res_obj = out / f'{name}_rp_res.o'
    subprocess.run([cc, *work_inc, *cflags, '-c', str(res_src), '-o', str(res_obj)], check=True, cwd=root)
    subprocess.run([cc, *base_objs, str(res_obj), *weak, '-lpthread', '-lm', '-o', str(exe)], check=True, cwd=root)
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=root)


try:
    base_objs = compile_base_objs()
    r = run('pos', base_objs)
    if r.returncode or '0 项红' not in r.stdout:
        sys.stdout.write(r.stdout + r.stderr)
        raise SystemExit('【红】正控 t_nvn_tex_pre 没绿')
    print(f'正控：{r.stdout.strip()}', flush=True)

    orig = (root / PRE).read_text()
    mutations = [
        ('跳双指纹校验', 'if (left && c->seen && fps[k] == c->last) {', 'if (left) {'),
        ('撤16KiB单图门槛', 'if (whi <= wlo || (whi - wlo) < TP_MIN_BYTES) return 0;', 'if (whi <= wlo) return 0;'),
        ('撤32MiB预算上限', 'for (; i < g_tp_nr && uploaded_b < TP_MB && (tp_now_ns() - t0) < budget_ns && g_tp_done_b < g_tp_cap; ) {',
         'for (; i < g_tp_nr && (tp_now_ns() - t0) < budget_ns && g_tp_done_b < g_tp_cap; ) {'),
        ('撤内存余量守卫', 'if (lim && avail < need + margin) {', 'if (0 && lim && avail < need + margin) {'),
        ('撤60%命中止损', 'if (g_tp_jb >= TP_JUDGE && g_tp_jh * 10ull < g_tp_jb * 6ull) {', 'if (0 && g_tp_jb >= TP_JUDGE && g_tp_jh * 10ull < g_tp_jb * 6ull) {'),
        ('撤mode0全关', 'if (m < 0 || m > 2) m = NVK_TEX_PRE_DEFAULT;', 'if (m <= 0 || m > 2) m = 1;'),
        ('还原旧尾交换饿死', '*out = q->buf[q->head];\n    q->head = (q->head + 1u) % q->cap;\n    q->count--;',
         'q->count--;\n    *out = q->buf[(q->head + q->count) % q->cap];'),
        ('还原尾4KiB指纹', 'uint64_t mid = (len >> 1) & ~(uint64_t)(TP_FP_SPAN - 1u);',
         'uint64_t mid = len - TP_FP_SPAN;'),
        ('撤冷环退避', 'tp_q *dst_q = c->seen ? &g_tp_q_seen\n                                      : (c->miss_streak >= TP_COLD_MISS ? &g_tp_q_cold : &g_tp_q_ring);',
         'tp_q *dst_q = c->seen ? &g_tp_q_seen : &g_tp_q_ring;'),
        ('还原24MiB门槛', '#define TP_BIG             (16ull << 20)',
         '#define TP_BIG             (24ull << 20)'),
    ]

    bad = 0
    print('【负对照开始】', flush=True)
    for idx, (name, old, new) in enumerate(mutations):
        if orig.count(old) != 1:
            raise SystemExit(f'变异锚点唯一性失效：{name} (count={orig.count(old)})')
        r = run(f'm_{idx}', base_objs, orig.replace(old, new))
        red = r.returncode != 0 and any('【红】' in l and 't_nvn_tex_pre.c:' in l for l in (r.stdout + r.stderr).splitlines())
        print(f'负对照 {name}：{"红" if red else "【红】没红"}', flush=True)
        bad += not red
    print('【负对照结束】', flush=True)
    if bad:
        raise SystemExit(f'【红】{bad} 个负对照没红')
    print(f'PASS: 跨局贴图预上传（tex_pre）：正控全绿，{len(mutations)} 个变异负对照全红')
finally:
    shutil.rmtree(out, ignore_errors=True)
