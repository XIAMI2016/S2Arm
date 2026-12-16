#!/usr/bin/env python3
"""rp_exec.c 前缀走 / skip_defer 契约的点变异负对照：每个变异体撤掉一处，t_rp_prefix 必须红在指定标记。
源码树不动：变异体复制到 build/ 下重编（编译命令与 runtime/tests/mk/nvn_replay.mk 的 native-test-rp_prefix 同款）。
用法：python3 graphics/nvn/tests/rp_prefix_mutation_test.py"""
import pathlib
import shutil
import subprocess
import sys
import tempfile
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / 'tools'))
import cc_cache  # noqa: E402

REPO = pathlib.Path(__file__).resolve().parents[3]
CORE = ['graphics/nvn/replay/' + x for x in (
    'rp_exec.c', 'rp_copy_t2b.c', 'rp_clear_tex.c', 'rp_draw_tex.c', 'rp_state.c', 'rp_entry.c', 'rp_res.c', 'rp_buf.c',
    'rp_pass.c', 'rp_present.c', 'rp_draw.c', 'rp_split.c', 'nvn_unimpl.c')]
CORE += ['graphics/nvn/gfx/nvn/nvn_tex.c', 'graphics/nvn/gfx/tex/nvn_deswizzle.c']
TEST = ['graphics/nvn/tests/t_rp_prefix.c', 'graphics/nvn/tests/nvn_clear_view_unused.c']
FLAGS = ['-O1', '-g', '-std=c11', '-D_DEFAULT_SOURCE', '-DS2A_TEST_TS_ALLOC', '-DS2A_GPU_LAND_TEST', '-DS2A_TEST_TREG_SCRUB', '-DS2A_RP_PREFIX_TEST',
         '-Wall', '-Wextra', '-Wno-unused-parameter',
         '-I.', '-Igraphics/nvn/gfx/nvn', '-Igraphics/nvn/gfx/nvn/include', '-Igraphics/nvn/gfx/tex', '-Igraphics/nvn/replay']

# Darwin 的 ld64 不接受未定义弱引用：按源码登记（弱链接[replay]）逐个放行（与 native-test-nvn_* 同款）
WEAK = subprocess.run([sys.executable, str(REPO / 'tools/weak_link_decl.py'), 'flags', 'replay'],
                      check=True, capture_output=True, text=True).stdout.split() if sys.platform == 'darwin' else []

MUTANTS = [
    ('前缀走漏掉条件渲染注记', 'if (s2a_nvn_render_cond()) rc_note(ad, t == NVN_COUNTER_TYPE_TIMESTAMP || t == NVN_COUNTER_TYPE_TIMESTAMP_TOP);\n                break; }',
     'if (0) rc_note(ad, 1);\n                break; }', 'RED P2-rc'),
    ('skip_defer 漏跳事件登记（回写账翻倍）', 'if (g_exec_skip_defer) break;   // 并行录制者：事件回写登记已由前缀走按流序做过',
     'if (0) break;   // 变异：不跳', 'RED P3-sub'),
    ('前缀走漏掉段栅栏发布', 'memcpy(&s, a, 8); fsync_defer(s); break; }',   # 前缀走登记待发布，提交交后端后统一发布（rp_exec.c fsync_defer）
     'memcpy(&s, a, 8); if (0) fsync_defer(s); break; }', 'RED P5-fence'),
]


def build(work: pathlib.Path, exec_src: pathlib.Path, out: pathlib.Path, werror: bool):
    srcs = [str(exec_src) if p == 'graphics/nvn/replay/rp_exec.c' else p for p in CORE]
    cmd = ['cc', *FLAGS, *(['-Werror'] if werror else ['-w']), '-o', str(out), *TEST, *srcs, *WEAK, '-lm']
    return cc_cache.run(cmd, cwd=work, capture_output=True, text=True)   # 不变的源文件本进程内只编一次（tools/cc_cache.py）


def main() -> int:
    fails = []
    with tempfile.TemporaryDirectory(prefix='rp_prefix_mut_') as td:
        work = pathlib.Path(td)
        base = work / 'rp_exec_base.c'
        shutil.copy(REPO / 'graphics/nvn/replay/rp_exec.c', base)
        bin_base = work / 't_base'
        r = build(REPO, base, bin_base, True)
        if r.returncode:
            print('RED 本体编译失败', r.stderr[-800:])
            return 1
        r = subprocess.run([str(bin_base)], capture_output=True, text=True, cwd=REPO)
        if r.returncode or '0 项红' not in r.stdout:
            print('RED 本体未全绿：', r.stdout.strip()[-200:])
            return 1
        print('本体全绿：', [l for l in r.stdout.splitlines() if '项检查' in l][-1])
        print('【负对照开始】')

        for i, (why, old, new, expect) in enumerate(MUTANTS):
            mut = work / f'rp_exec_mut{i}.c'
            text = (REPO / 'graphics/nvn/replay/rp_exec.c').read_text(encoding='utf-8')
            if text.count(old) != 1:
                fails.append(f'{why}：变异锚点不唯一或缺失（出现 {text.count(old)} 次）')
                continue
            mut.write_text(text.replace(old, new), encoding='utf-8')
            bin_mut = work / f't_mut{i}'
            r = build(REPO, mut, bin_mut, False)
            if r.returncode:
                fails.append(f'{why}：变异体编译失败（编译失败不算有效的红）')
                continue
            r = subprocess.run([str(bin_mut)], capture_output=True, text=True, cwd=REPO)
            if r.returncode == 0 or expect not in r.stdout:
                fails.append(f'{why}：期望 {expect}，实得退出 {r.returncode} / 输出 {r.stdout.strip()[-160:]}')
            else:
                print(f'变异{i} 红在 {expect}（{why}）')
    if fails:
        for f in fails:
            print('RED', f)
        return 1
    print('【负对照结束】')
    print(f'rp_prefix_mutation：{len(MUTANTS)} 个变异体全部红在指定断言')
    return 0


if __name__ == '__main__':
    sys.exit(main())
