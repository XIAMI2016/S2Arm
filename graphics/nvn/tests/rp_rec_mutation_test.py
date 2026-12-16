#!/usr/bin/env python3
"""录制上下文隔离守卫的负对照：install 忽略传入的上下文（所有 worker 落回缺省）时，t_rp_rec 必须红在 RED C1-iso；
去掉 skip_defer 的 worker 守卫时必须红在 RED C4-guard。
源码树不动：变异体复制到 build/ 下重编（编译命令与 runtime/tests/mk/nvn_replay.mk 的 native-test-rp_rec 同款）。
用法：python3 graphics/nvn/tests/rp_rec_mutation_test.py"""
import pathlib
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'tools'))
import cc_cache  # noqa: E402  同一局各变异测试共享不变源的目标文件（tools/cc_cache.py，S2A_CC_CACHE_DIR）
CORE = ['graphics/nvn/replay/' + x for x in (
    'rp_exec.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c',
    'rp_pass.c', 'rp_present.c', 'rp_draw.c', 'rp_split.c', 'nvn_unimpl.c')]
CORE += ['graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
TEST = ['graphics/nvn/tests/t_rp_rec.c', 'graphics/nvn/tests/nvn_clear_view_unused.c']
FLAGS = ['-O1', '-g', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB',
         '-Wall', '-Wextra', '-Wno-unused-parameter',
         '-I.', '-Igraphics/nvn/gfx/nvn', '-Igraphics/nvn/gfx/nvn/include', '-Igraphics/nvn/gfx/tex', '-Igraphics/nvn/replay']
WEAK = subprocess.run([sys.executable, str(REPO / 'tools/weak_link_decl.py'), 'flags', 'replay'],
                      check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []

MUTANTS = [
    ('install 忽略传入上下文（所有录制落回缺省实例）', 'graphics/nvn/replay/rp_draw.c',
     'struct rp_rec *rp_rec_install(struct rp_rec *r) { struct rp_rec *o = rp_rec_cur; rp_rec_cur = r ? r : &g_rec_def; return o; }',
     'struct rp_rec *rp_rec_install(struct rp_rec *r) { struct rp_rec *o = rp_rec_cur; (void)r; rp_rec_cur = &g_rec_def; return o; }',
     'RED C1-iso'),
    ('去掉 skip_defer 的 worker 守卫（缺省实例上也能设）', 'graphics/nvn/replay/rp_exec.c',
     '    if (!rp_rec_on_default()) return;\n    char b[200];',
     '    return;\n    char b[200];',
     'RED C4-guard'),
]


def build(out, target=None, mut_src=None):
    srcs = [str(mut_src) if p == target else p for p in CORE]
    cmd = ['cc', *FLAGS, '-w', '-o', str(out), *TEST, *srcs, *WEAK, '-lm']
    return cc_cache.run(cmd, cwd=REPO, capture_output=True, text=True)


def main() -> int:
    fails = []
    with tempfile.TemporaryDirectory(prefix='rp_rec_mut_') as td:
        work = pathlib.Path(td)
        bin_base = work / 't_base'
        r = build(bin_base)
        if r.returncode:
            print('RED 本体编译失败', r.stderr[-400:])
            return 1
        r = subprocess.run([str(bin_base)], capture_output=True, text=True, cwd=REPO)
        if r.returncode or '0 项红' not in r.stdout:
            print('RED 本体未全绿：', r.stdout.strip()[-200:])
            return 1
        print('本体全绿：', [l for l in r.stdout.splitlines() if '项检查' in l][-1])
        print('【负对照开始】')
        for i, (why, target, old, new, expect) in enumerate(MUTANTS):
            text = (REPO / target).read_text(encoding='utf-8')
            if text.count(old) != 1:
                fails.append(f'{why}：锚点不唯一或缺失')
                continue
            mut = work / f'mut{i}_{pathlib.Path(target).name}'
            mut.write_text(text.replace(old, new), encoding='utf-8')
            bin_mut = work / f't_mut{i}'
            r = build(bin_mut, target, mut)
            if r.returncode:
                fails.append(f'{why}：变异体编译失败（编译失败不算有效的红）')
                continue
            r = subprocess.run([str(bin_mut)], capture_output=True, text=True, cwd=REPO)
            if r.returncode == 0 or expect not in r.stdout:
                fails.append(f'{why}：期望 {expect}，实得退出 {r.returncode} / 输出 {r.stdout.strip()[-160:]}')
            else:
                print(f'变异{i} 红在 {expect}（{why}）')
        print('【负对照结束】')
    if fails:
        for f in fails:
            print('RED', f)
        return 1
    print(f'rp_rec_mutation：{len(MUTANTS)} 个变异体全部红在指定断言')
    return 0


if __name__ == '__main__':
    sys.exit(main())
