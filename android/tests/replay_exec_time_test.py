#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""回放计时宿主单测的驱动（C 侧见 replay_exec_time_test.c）。

C 文件把 graphics/nvn/replay/rp_exec.c 整个编进自己的 TU（被测的就是生产源；测试在 include 前定义
S2A_RP_EXEC_TEST_CLOCK 把 now_ns 换成虚拟钟），所以编译命令里不能再列 rp_exec.c，否则符号重复。

跑两遍，任一遍非 0 即失败：
  · 缺省：nvk_exec_tm 关（生产缺省），验帧级「回放耗时」、绘制笔数与长帧归因分项（分项各记一次、
    分项和 ≤ 帧回放、三层 OP_CALL 嵌套不重复、取走即清零、长帧行格式）；
  · tm：再打开逐命令计时，另验 g_op_ns[OP_CALL] 只记递归自身开销、不含子列表。
另有攒批的负对照：rp_exec.c 的变异副本（count_flush / count_feed 不用传入的 R）编进同一夹具，
缺省档必须红在「两会话攒批」的断言上。源码树不动。
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
CC = shutil.which('cc') or shutil.which('clang')
INCLUDES = [REPO, REPO / 'graphics/nvn/gfx/nvn', REPO / 'graphics/nvn/gfx/nvn/include',
            REPO / 'graphics/nvn/gfx/tex', REPO / 'graphics/nvn/replay']


WRAPPER = r"""#define S2A_RP_EXEC_TEST_COUNT_EXIT 1
#define main regression_main
#include "SOURCE_C"
#undef main
static unsigned count_exit_calls, count_exit_pending;
void s2a_rp_test_count_exit(uint32_t pending) { count_exit_calls++; count_exit_pending = pending; CHECK(pending == 0); }
// #1266 private validation prototype: missing batch symbol, same timing draw stub.
static uint32_t batch_n, batch_calls;
static nvn_gpu_cmd batch_cmd;
// 每次成批提交记下落到哪个段、几笔、首笔记录（两会话用例按顺序核）。
static struct { nvn_gpu_cmd c; uint32_t n; const void *rec; } batch_log[8];
static unsigned batch_log_n;
void rp_draw_count_batch(nvn_gpu_cmd c, const p_draw *dr, const p_draw_idx *di,
                         const void *rec, uint32_t n, uint64_t stride) {
    (void)stride; batch_n = n; batch_calls++; batch_cmd = c;
    if (batch_log_n < 8) { batch_log[batch_log_n].c = c; batch_log[batch_log_n].n = n; batch_log[batch_log_n].rec = rec; }
    batch_log_n++;
    rp_draw(c, dr, di, rec);
}

static void put_count(uint8_t *b, int seq) {
    p_draw d = {0}; d.prim=3; d.ind=0x1000u+(uint64_t)seq*16u;
    d.mdi_cnt=0x9000; d.mdi_i=seq; d.count=seq+1;
    put_hdr(b, OP_DRAW, 8+sizeof d); memcpy(b+8,&d,sizeof d);
}
static void check_count1266(void) {
    enum { N=8+sizeof(p_draw) };
    uint8_t a[N*2+16]={0}, b[N*2+8]={0};
    put_count(a,0);put_count(a+N,1);put_hdr(a+2*N,OP_JUMP,16);
    const uint8_t *target=b;memcpy(a+2*N+8,&target,8);
    put_count(b,2);put_count(b+N,3);put_end(b+2*N);
    batch_calls=0;batch_n=0;exec_list(a, &replay_poll_each_record);
    CHECK(batch_calls==1);CHECK(batch_n==4);
    uint8_t endcase[N+8]={0};put_count(endcase,0);put_end(endcase+N);
    count_exit_calls=0;batch_calls=0;exec_list(endcase, &replay_poll_each_record);CHECK(batch_calls==1);CHECK(batch_n==1);CHECK(count_exit_calls==1);CHECK(count_exit_pending==0);
    put_hdr(endcase+N,OP_END,7);count_exit_calls=0;batch_calls=0;exec_list(endcase, &replay_poll_each_record);CHECK(count_exit_calls==1);CHECK(count_exit_pending==0);
    CHECK(batch_calls==1);CHECK(batch_n==1);CHECK(!strcmp(g_unimpl_name,"bad_record"));
    count_exit_calls=0;batch_calls=0;exec_list(NULL, &replay_poll_each_record);CHECK(batch_calls==0);CHECK(count_exit_calls==1);CHECK(count_exit_pending==0);
    // Prefix is submitted before a state command; later nonzero records are not re-grouped.
    uint8_t statecase[N*3+16]={0};put_count(statecase,0);put_count(statecase+N,1);
    put_work(statecase+2*N,OP_UPDATE_UB);put_count(statecase+2*N+8,2);put_end(statecase+3*N+8);
    batch_calls=0;exec_list(statecase, &replay_poll_each_record);CHECK(batch_calls==1);CHECK(batch_n==2);
    // 1024 is the immediate submission boundary; the following nonzero record does not open a group.
    uint8_t *limit=calloc(1025*N+8,1);CHECK(limit!=NULL);
    if(limit) { for(int i=0;i<1025;i++)put_count(limit+i*N,i);put_end(limit+1025*N);
        batch_calls=0;exec_list(limit, &replay_poll_each_record);CHECK(batch_calls==1);CHECK(batch_n==1024);free(limit); }
    // Real render-enable records: submit prefix, skip a draw, resume with a new zero sequence.
    enum { R=8+sizeof(p_render_cond) };
    uint8_t cond[N*3+R*2+8]={0};p_render_cond off={3,0,0},on={2,0,0};
    put_count(cond,0);put_hdr(cond+N,OP_RENDER_COND,R);memcpy(cond+N+8,&off,sizeof off);
    put_count(cond+N+R,0);put_hdr(cond+2*N+R,OP_RENDER_COND,R);memcpy(cond+2*N+R+8,&on,sizeof on);
    put_count(cond+2*N+2*R,0);put_end(cond+3*N+2*R);
    batch_calls=0;exec_list(cond, &replay_poll_each_record);CHECK(batch_calls==2);CHECK(batch_n==1);CHECK(g_rc_skip==0);
    // Direct state of production grouping helper, separate from exec_list exit observations.
    struct rp_count_group group={0};p_draw d={0};d.prim=3;d.ind=0x1000;d.mdi_cnt=0x9000;
    struct rp_rec owner={.cmd=(nvn_gpu_cmd)(void *)&group};
    batch_calls=0;
    count_flush(NULL,&group,0);CHECK(batch_calls==0);
    count_feed(&owner,&group,&d,NULL,NULL,0);CHECK(group.n==1);
    count_flush(&owner,&group,0);CHECK(group.n==0);CHECK(batch_cmd==owner.cmd);
}


// 两个会话各有一份录制上下文，交替攒批、交替提交：每批只落到传入的 R 的段上，笔数各算各的。
// 本线程装着的上下文（rp_rec_cur）换成第三份，读了它（或缓存了别的会话的 R）就会落错段。
#define SESS_CHECK(c) do { if (!(c)) printf("【红】两会话攒批 "); CHECK(c); } while (0)
static void check_count_two_sessions(void) {
    struct rp_count_group ga = {0}, gb = {0};
    static int cmd_a, cmd_b, cmd_x;
    struct rp_rec ra = {.cmd = (nvn_gpu_cmd)(void *)&cmd_a}, rb = {.cmd = (nvn_gpu_cmd)(void *)&cmd_b};
    struct rp_rec rx = {.cmd = (nvn_gpu_cmd)(void *)&cmd_x};
    struct rp_rec *const saved = rp_rec_cur;
    rp_rec_cur = &rx;
    p_draw a[4] = {{0}}, b[4] = {{0}};
    for (int i = 0; i < 4; i++) {   // 同一个间接计数缓冲上连续的 4 条，步长 16
        a[i].prim = 3; a[i].mdi_cnt = 0xa000; a[i].ind = 0x1000u + 16u * (uint64_t)i;
        b[i].prim = 3; b[i].mdi_cnt = 0xb000; b[i].ind = 0x5000u + 16u * (uint64_t)i;
    }
    batch_log_n = 0;
    a[0].mdi_i = 0; count_feed(&ra, &ga, &a[0], NULL, &a[0], 0);
    a[1].mdi_i = 1; count_feed(&ra, &ga, &a[1], NULL, &a[1], 0);
    b[0].mdi_i = 0; count_feed(&rb, &gb, &b[0], NULL, &b[0], 0);
    b[1].mdi_i = 1; count_feed(&rb, &gb, &b[1], NULL, &b[1], 0);
    b[2].mdi_i = 2; count_feed(&rb, &gb, &b[2], NULL, &b[2], 0);
    a[2].mdi_i = 2; count_feed(&ra, &ga, &a[2], NULL, &a[2], 0);
    SESS_CHECK(batch_log_n == 0); SESS_CHECK(ga.n == 3); SESS_CHECK(gb.n == 3);
    count_flush(&rb, &gb, 0);                                       // 第 1 批：B 的 3 笔
    a[3].mdi_i = 0; count_feed(&ra, &ga, &a[3], NULL, &a[3], 0);   // 序号回 0：count_feed 内部先交 A 的 3 笔（第 2 批），再起新组
    b[3].mdi_i = 0; count_feed(&rb, &gb, &b[3], NULL, &b[3], 0);
    count_flush(&ra, &ga, 0);                                       // 第 3 批：A 的 1 笔
    count_flush(&rb, &gb, 0);                                       // 第 4 批：B 的 1 笔
    rp_rec_cur = saved;
    SESS_CHECK(batch_log_n == 4); SESS_CHECK(ga.n == 0); SESS_CHECK(gb.n == 0);
    SESS_CHECK(batch_log[0].c == rb.cmd); SESS_CHECK(batch_log[0].n == 3); SESS_CHECK(batch_log[0].rec == &b[0]);
    SESS_CHECK(batch_log[1].c == ra.cmd); SESS_CHECK(batch_log[1].n == 3); SESS_CHECK(batch_log[1].rec == &a[0]);
    SESS_CHECK(batch_log[2].c == ra.cmd); SESS_CHECK(batch_log[2].n == 1); SESS_CHECK(batch_log[2].rec == &a[3]);
    SESS_CHECK(batch_log[3].c == rb.cmd); SESS_CHECK(batch_log[3].n == 1); SESS_CHECK(batch_log[3].rec == &b[3]);
}


int main(int argc, char **argv) {
    int rc=regression_main(argc,argv); if(rc) return rc;
    check_count_two_sessions();
    check_count1266();
    printf("count-group exit checks: %d checks, %d failures\n", g_checks,g_fail);
    return g_fail ? 1 : 0;
}
"""


EXEC_C = REPO / 'graphics/nvn/replay/rp_exec.c'
FLUSH_HEAD = 'static void count_flush(struct rp_rec *R, struct rp_count_group *g, int tm) {\n    if (!g->n) return;\n'
FEED_HEAD = '    (void)tm;\n    int ix = di != NULL;\n'
# 每个变异体只让攒批不用调用者传入的录制上下文；期望红在两会话用例上。
MUTANTS = [
    ('count_flush 改读本线程的 rp_rec_cur', FLUSH_HEAD, FLUSH_HEAD + '    R = rp_rec_cur;\n'),
    ('count_feed 改读本线程的 rp_rec_cur', FEED_HEAD, '    (void)tm; R = rp_rec_cur;\n    int ix = di != NULL;\n'),
    ('count_flush 缓存首个会话的 R 复用', FLUSH_HEAD,
     FLUSH_HEAD + '    { static struct rp_rec *seen; if (!seen) seen = R; R = seen; }\n'),
]
SESS_RED = '【红】两会话攒批'


def build(td, name, source_c):
    binary = Path(td) / name
    wrapper = Path(td) / f'{name}_wrapper.c'
    wrapper.write_text(WRAPPER.replace('SOURCE_C', str(source_c)))
    cmd = [CC, '-std=c11', '-D_DEFAULT_SOURCE', '-Wall', '-Wextra', '-Werror']
    for directory in INCLUDES:
        cmd += ['-I', str(directory)]
    # 同 native-test-nvn_replay：Darwin 的 ld64 不接受未定义弱引用，按源码登记（弱链接[replay]）逐个放行，强符号漏了照样红
    weak = subprocess.check_output([sys.executable, str(REPO / 'tools/weak_link_decl.py'), 'flags', 'replay'],
                                   text=True, cwd=REPO).split() if sys.platform == 'darwin' else []
    cmd += [str(wrapper), str(REPO / 'graphics/nvn/replay/rp_split.c'), *weak, '-lm', '-o', str(binary)]   # rp_exec.c 引用的 rp_split 不是弱链接，必须单独编进来
    subprocess.run(cmd, check=True, cwd=REPO)
    return binary


def main():
    if not CC:
        print('【红】找不到 C 编译器（cc / clang）；不跳过', file=sys.stderr)
        return 1
    with tempfile.TemporaryDirectory(prefix='replay-exec-time-') as td:
        binary = build(td, 'replay_exec_time_test', HERE / 'replay_exec_time_test.c')
        for args in ([], ['tm']):
            r = subprocess.run([str(binary), *args], text=True, capture_output=True, timeout=60)
            sys.stdout.write(r.stdout)
            if r.returncode:
                print(f'【红】replay_exec_time_test {" ".join(args) or "(缺省)"} 返回 {r.returncode}', file=sys.stderr)
                return r.returncode
        exec_src = EXEC_C.read_text(encoding='utf-8')
        test_src = (HERE / 'replay_exec_time_test.c').read_text(encoding='utf-8')
        include = '#include "../../graphics/nvn/replay/rp_exec.c"'
        if test_src.count(include) != 1:
            print('【红】replay_exec_time_test.c 里找不到唯一的 rp_exec.c 包含行', file=sys.stderr)
            return 1
        print('【负对照开始】', flush=True)
        for i, (why, old, new) in enumerate(MUTANTS):
            if exec_src.count(old) != 1:
                print(f'【红】变异锚点不唯一或缺失：{why}', file=sys.stderr)
                return 1
            mut_exec = Path(td) / f'rp_exec_mut{i}.c'
            mut_exec.write_text(exec_src.replace(old, new), encoding='utf-8')
            mut_test = Path(td) / f'replay_exec_time_mut{i}.c'
            mut_test.write_text(test_src.replace(include, f'#include "{mut_exec}"'), encoding='utf-8')
            r = subprocess.run([str(build(td, f'mut{i}', mut_test))], text=True, capture_output=True, timeout=60)
            if r.returncode == 0 or SESS_RED not in r.stdout:
                print(f'【红】负对照没红在两会话攒批：{why}（退出 {r.returncode}）\n{r.stdout[-1500:]}', file=sys.stderr)
                return 1
            print(f'负对照 {i} 红在两会话攒批（{why}）：' + '；'.join(l.strip() for l in r.stdout.splitlines() if SESS_RED in l)[:300])
        print('【负对照结束】')
    print('✓ replay_exec_time：三层 OP_CALL 嵌套帧级账只记一次 / 不随层数放大 / 坏记录不漏计 / OP_CALL 只记本层开销；'
          '长帧归因分项各记一次、分项和 ≤ 回放、三层嵌套不重复、取走即清零、长帧行格式；'
          f'两会话攒批各落各段，{len(MUTANTS)} 个负对照全红')
    return 0


if __name__ == '__main__':
    sys.exit(main())
