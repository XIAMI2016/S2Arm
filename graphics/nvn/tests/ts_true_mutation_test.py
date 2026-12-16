#!/usr/bin/env python3
"""报告时刻的真先后（rp_exec.c nvk_ts_true）的负对照：正对照整套必须绿；每个变异体拿掉一条成立条件或改坏结果，必须红。
帧尾那条按定义推 0，「i < ts_last_i」换成「<=」是等价的，不列；改成按段尾推（帧尾那条就动了）列。
用法：python3 ts_true_mutation_test.py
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
OUT = ROOT / 'build/ts-true-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')
RES = 'graphics/nvn/replay/rp_exec.c'

mutations = [
    ('前后两条差为 0（不推）', [('if (ok) t = rp_gap_report_tick(t, act, s2a_guest_tick_hz());', '')]),
    ('帧尾那条也动（按段尾推）', [('ts_last = s->p[i].ts->values[s->p[i].slot].dev_ns; ts_last_i = i;', 'ts_last = d->gpu_t1; ts_last_i = i;'), ('i < ts_last_i)', 'i <= ts_last_i)')]),
    ('段间空也算活', [('rp_gap_active(&g_gap, s->frame, v->dev_ns, ts_last, &act);', '(rp_gap_active(&g_gap, s->frame, v->dev_ns, ts_last, &act) && ((act = ts_last - v->dev_ns), 1));')]),
    ('有校准扩展也走', [('const int dev = !(caps.caps & NVN_GPU_CAP_REPORT_TIMESTAMP) && ', 'const int dev = ')]),
    ('设备没有时间戳也走', [('&& (caps.caps & NVN_GPU_CAP_REPORT_TS_DEVICE)\n', '\n')]),
    ('开关 nvk_ts_true 关了也走（鸿蒙缺省关）', [('&& nvn_plat_flag("nvk_ts_true", 1);', ';')]),
    ('开关缺省改成关（非鸿蒙应开）', [('nvn_plat_flag("nvk_ts_true", 1)', 'nvn_plat_flag("nvk_ts_true", 0)')]),
    ('没就绪的条也用', [('v && v->dev_valid && rp_gap_active', 'v && rp_gap_active')]),
    ('最后一条没就绪就往前找', [('.dev_valid) break;', '.dev_valid) continue;')]),
    ('写回后不减在途', [('if (s->p[i].tracked) { s->p[i].tracked = 0; rpend_done(s->p[i].report); }\n                continue;', 'continue;'), ('if (s->p[i].tracked) rpend_done(s->p[i].report);   // 没执行', 'if (0) rpend_done(s->p[i].report);   // 没执行')]),
    ('失败的提交不减在途', [('if (s->p[i].tracked) rpend_done(s->p[i].report);   // 没执行', 'if (0) rpend_done(s->p[i].report);   // 没执行')]),
    ('不等', [('while (!(ok = rpend_find(a, 0) < 0) && mono_cond_wait_until', 'while (0 && mono_cond_wait_until')]),
    ('报故障也推', [('if (d->status == NVN_GPU_DONE_OK && d->time_kind', 'if (d->time_kind')]),
]
# 校准时刻在中切段就定了，逐项核对段内和跨提交用例的失败断言。
gap_mutations = [
    ('早期报告倒扣末段空等', 'idle = s->p[i].ts->gap_ns;', 'idle = gap_ns;', 'rec[0][0] == 1000000'),
    ('校准报告未扣空等', 'idle = s->p[i].ts->gap_ns;', 'idle = 0;', 'rec[1][0] == 1080800'),
    ('扣空等后引入倒序', '&& tick < prev->tick)', '&& 0)', 'rec[1][0] == 1000000'),
    ('校准失败后仍扣空等', 'uint64_t idle = 0;', 'uint64_t idle = gap_ns;', 'rec[1][0] == g_tick'),
    ('前条回落漏记', 'if (timestamp && s->p[i].calibrated) {',
     'if (timestamp && s->p[i].calibrated && s->p[i].ts && s->p[i].ts->values[s->p[i].slot].valid) {', 'second[0] == first[0]'),
    ('缺段计时漏记', 't->frame = frame;', 'if (d->time_kind == NVN_GPU_TIME_DEVICE) t->frame = frame;', 'second[0] == 576000'),
    ('原始逆序也钳位', 'raw >= prev->raw && ', '', 'second[0] == 364800'),
]
srcs = ['graphics/nvn/tests/t_nvn_replay.c', 'graphics/nvn/tests/nvn_clear_view_unused.c',
        *('graphics/nvn/replay/' + x for x in ('rp_exec.c', 'rp_split.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_draw.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c', 'rp_pass.c', 'rp_present.c', 'nvn_unimpl.c')),
        'graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
flags = ['-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB',
         *('-I' + str(ROOT / x) for x in ('.', 'graphics/nvn/gfx/nvn', 'graphics/nvn/gfx/nvn/include', 'graphics/nvn/gfx/tex', 'graphics/nvn/replay'))]
link = subprocess.run([sys.executable, str(ROOT / 'tools/weak_link_decl.py'), 'flags', 'replay'], check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []
objs = {}


def obj(x):
    o = OUT / ('obj_%s.o' % Path(x).stem)
    cc_cache.run([CC, *flags, '-Werror', '-c', str(ROOT / x), '-o', str(o)], check=True, cwd=ROOT)
    return str(o)


def run(name, target, code, env=None):
    d = OUT / name
    shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    src = d / Path(target).name; src.write_text(code, encoding='utf-8')
    o = d / (Path(target).stem + '.o')
    cc_cache.run([CC, *flags, *(['-Werror'] if name == 'positive' else ['-w']), '-c', str(src), '-o', str(o)], check=True, cwd=ROOT)
    exe = d / 't'
    cc_cache.run([CC, *(v for k, v in objs.items() if k != target), str(o), *link, '-lm', '-o', str(exe)], check=True, cwd=ROOT)
    return subprocess.run([str(exe), str(ROOT / 'docs/直连_Vulkan回放接线表.tsv')], capture_output=True, text=True, cwd=ROOT, timeout=180, env={**os.environ, **(env or {})})


def main():
    for x in srcs:
        objs[x] = obj(x)
    base = (ROOT / RES).read_text(encoding='utf-8')
    pos = run('positive', RES, base)
    if pos.returncode:
        red_exit('正对照没过', pos)
    print('正对照：全绿', flush=True)
    print('【负对照开始】', flush=True)
    for i, (name, reps) in enumerate(mutations):
        code = base
        for old, new in reps:
            assert code.count(old) == 1, (name, '变异锚点', old)
            code = code.replace(old, new)
        r = run('m%d' % i, RES, code)
        if r.returncode != 1 or 'ts_true ' not in r.stdout and 'g_ts_calls' not in r.stdout and 'g_rs_' not in r.stdout and ' d[' not in r.stdout:
            raise SystemExit(name + '：变异体没有让 ts_true / 等写回 用例变红')
        print('  %s：已拦住' % name, flush=True)
    for i, (name, old, new, expected) in enumerate(gap_mutations):
        assert base.count(old) == 1, (name, '变异锚点', old)
        r = run('gap%d' % i, RES, base.replace(old, new))
        if r.returncode != 1 or expected not in r.stdout:
            raise SystemExit(f'{name}：变异体没有命中 {expected}')
        print(f'  {name}：已拦住（{expected}）', flush=True)
    print('【负对照结束】', flush=True)
    print('PASS: 报告时刻真先后与校准扣空等共 %d 个变异体全部被单测拦住' % (len(mutations) + len(gap_mutations)))


main()
