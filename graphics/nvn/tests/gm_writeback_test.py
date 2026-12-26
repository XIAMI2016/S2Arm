#!/usr/bin/env python3
"""池表写回（rp_gmem.h gm_writeback）：GPU 经池表写过的片，完成后按页落回游戏内存的宿主地址。

期望全部手算。页 0x1000。宿主内存 mem 4 页；片的 GPU 地址 0x80000000（≠ 宿主地址，真机常态）。
槽缓冲里片 1 = mem 4 页的镜像（写日志位 1），GPU 改了第 0 页 +5（0x5a）与第 2 页 +9（0x6b）；
同步之后 CPU 写过第 2 页（脏页戳之后），并把第 2 页 +100 改成 0x33。片 2 = 另一块 mem2 1 页，没置写日志位，镜像里改了 +1。
① 第 0 页 GPU 的写落到宿主 mem[5] = 0x5a，写的地址全在 mem 内（没写 GPU 地址）
② 第 2 页 CPU 同步后写过：跳过，mem[2*PG+100] 仍 0x33，mem[2*PG+9] 仍 0（GPU 的写不落），跳过计数 1
③ 第 1、3 页镜像与游戏内存相同：不拷；总共落 1 段
④ 片 2 没置写日志位：mem2[1] 仍 0
⑤ 片 1 未布防：不看脏页戳，整片比对后落（第 2 页也落）：mem[2*PG+9] = 0x6b，盲拷计数 1
⑥ ok = 0（提交失败）：什么都不落
⑦ 片 1 有底本（同步时的客体，全 0），第 2 页同步后脏：逐字认。GPU 的 +8 字（0x6b 在 +9）照落，CPU 写的 +100 仍 0x33，底本 +9 前移成 0x6b
⑧ 同 ⑦，另有一段 [0, 8) 是同步之后落地的 GPU 写、又被 CPU 改回原值：槽里 +5 的 0x5a 是旧值，与底本比不出来，按区间让开，mem[5] 仍 0
⑨ 有底本但落地日志不全：没脏的第 0 页照落；脏的第 2 页认不出先后，整页跳过，跳过计数 1；再加上未布防则整片不落
⑩ 收集之后、落笔之前又有新落地（区间 [0, 8)）：重算让开的区间，mem[5] 仍 0，第 2 页照落
⑪ 负对照：写回地址换成 r.guest → ① 红；去掉脏页判断 → ② 红；不比底本 → ⑦ 红；不让开区间 → ⑧ 红
"""
import re, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
HDR = ROOT / "graphics/nvn/replay/rp_gmem.h"
bad = 0
def ck(what, ok):
    global bad
    print(("✓ " if ok else "✗ ") + what); bad += not ok

def parts(src):
    out = []
    for pat in (r"enum \{\n    GM_ENTRIES.*?static uint64_t gm_serial;\n",
                r"enum \{ GMW_PIECE.*?static _Atomic uint64_t gmw\[GMW_N\];[^\n]*\n",
                r"static int gm_find\(.*?\nstatic uint64_t gm_diff\(.*?\n}\n",
                r"static void gm_forget\(.*?\nstatic void gm_free\(.*?\n}\n",
                r"static void gm_wb_done\(.*?\n}\n",
                r"int nvn_gpu_buf_invalidate_cpu\(.*?\nstatic void gm_writeback\(.*?\n}\n"):
        m = re.search(pat, src, re.S)
        if not m: return None
        out.append(m.group(0))
    return "\n".join(out)

DRIVER = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
struct rp_pool_range { uint64_t guest, cpu, bytes; };
typedef struct buf_s *nvn_gpu_buf;
#include <pthread.h>
struct rp_gm_span { uint64_t lo, hi, seq, reg; nvn_gpu_buf buf; int unaligned; };
struct rp_gm_spans { struct rp_gm_span *v; int n, cap; };
enum { NVN_PLAT_LOG_INFO = 1 };
enum { PG = 0x1000 };
static _Alignas(4096) uint8_t mem[4 * PG], mem2[PG];
static uint8_t *slotbuf;
static uint64_t dirty_lo, dirty_hi;   // 同步之后 CPU 写过的宿主范围
static int stray, copies, unrel;
static void nvn_plat_log(int l, const char *c, const char *m) { (void)l; (void)c; (void)m; }
static uint8_t *nvn_gpu_buf_cpu(nvn_gpu_buf b) { (void)b; return slotbuf; }
static size_t nvn_dirty_page_size(void) { return PG; }
static int nvn_dirty_tracking_unreliable(void) { return unrel; }
static int nvn_dirty_since(const void *p, size_t n, uint64_t st) { uint64_t a = (uintptr_t)p; (void)st; return a < dirty_hi && a + n > dirty_lo; }
static int inside(uint64_t a, uint64_t n) {
    return (a >= (uintptr_t)mem && a + n <= (uintptr_t)mem + sizeof mem) || (a >= (uintptr_t)mem2 && a + n <= (uintptr_t)mem2 + sizeof mem2);
}
static int rp_pool_find(uint64_t a, uint64_t n, const uint8_t **m, uint64_t *s) { (void)s; if (m) *m = (const uint8_t *)(uintptr_t)a; return inside(a, n); }
static uintptr_t rp_buf_gmem_pool(const void *mem, int create) { (void)create; return (uintptr_t)mem; }
static void *rp_rw_ptr(void *p, size_t n) { if (!inside((uintptr_t)p, n)) { stray++; return slotbuf; } return p; }
static void rp_rw_copy(void *d, const void *s, size_t n) { if (!inside((uintptr_t)d, n)) { stray++; return; } memcpy(d, s, n); copies++; }
// 落地日志替身：第 late 次写回之前才出现的一段（0 = 一开始就在），land_hi 为 0 = 没有
static uint64_t land_lo, land_hi, log_seq; static int late, log_rc = 1;
static int rp_gm_span_add(struct rp_gm_spans *x, uint64_t lo, uint64_t hi, uint64_t seq) {
    if (x->n == x->cap) { x->cap = x->cap ? x->cap * 2 : 4; x->v = realloc(x->v, (size_t)x->cap * sizeof *x->v); }
    x->v[x->n++] = (struct rp_gm_span){.lo = lo, .hi = hi, .seq = seq}; return 1;
}
static void rp_gm_span_merge(struct rp_gm_spans *x) { (void)x; }   // 每例至多一段
static int rp_buf_gmem_spans(struct rp_gm_spans *wr, struct rp_gm_spans *old, uint64_t since, uint64_t floor, uint64_t *seq) {
    (void)since; (void)floor; if (wr) old->n = 0; *seq = log_seq;
    if (land_hi && !late) rp_gm_span_add(old, land_lo, land_hi, log_seq);
    return log_rc;
}
static uint64_t rp_buf_gmem_put(uint64_t a, const void *src, uint64_t n, uint64_t seen) {
    if (late) { late = 0; log_seq++; }
    if (log_seq > seen) return 0;
    rp_rw_copy((void *)(uintptr_t)a, src, n); return n;
}
@BODY@
int nvn_gpu_buf_invalidate_cpu(nvn_gpu_buf b, uint64_t o, uint64_t n) { (void)b; (void)o; (void)n; return 1; }
static struct gm_piece pieces[4];
static void setup(void) {
    memset(mem, 0, sizeof mem); memset(mem2, 0, sizeof mem2);
    memset(slotbuf, 0, GM_HEADER + 5 * PG);
    pieces[1] = (struct gm_piece){ .r = {0x80000000ull, (uintptr_t)mem, sizeof mem}, .offset = GM_HEADER, .pool_id = (uintptr_t)mem };
    pieces[2] = (struct gm_piece){ .r = {0x90000000ull, (uintptr_t)mem2, sizeof mem2}, .offset = GM_HEADER + 4 * PG, .pool_id = (uintptr_t)mem2 };
    slotbuf[GM_LOG] = 1u << 1;                          // 片 1 置写日志位
    slotbuf[GM_HEADER + 5] = 0x5a;                      // GPU 写第 0 页
    slotbuf[GM_HEADER + 2 * PG + 9] = 0x6b;             // GPU 写第 2 页
    slotbuf[GM_HEADER + 4 * PG + 1] = 0x77;             // 片 2 镜像变了但没置位
    mem[2 * PG + 100] = 0x33;                           // CPU 同步之后写第 2 页
    dirty_lo = (uintptr_t)mem + 2 * PG; dirty_hi = dirty_lo + PG;
    stray = copies = 0; for (int k = 0; k < GMW_N; k++) gmw[k] = 0;
}
int main(void) {
    slotbuf = calloc(1, GM_HEADER + 5 * PG);
    struct gm_slot s = {0}; s.buf = (nvn_gpu_buf)1; s.pieces = pieces; s.count = 2; s.used = GM_HEADER + 5 * PG;
    gm_keep = &s;
    setup(); gm_writeback(&s, 1);
    printf("a %d %d %d\n", mem[5], stray, copies);
    printf("b %d %d %llu\n", mem[2 * PG + 100], mem[2 * PG + 9], (unsigned long long)gmw[GMW_SKIP]);
    printf("c %llu\n", (unsigned long long)gmw[GMW_PAGE]);
    printf("d %d\n", mem2[1]);
    setup(); pieces[1].unarmed = 1; gm_writeback(&s, 1); pieces[1].unarmed = 0;
    printf("e %d %llu %d\n", mem[2 * PG + 9], (unsigned long long)gmw[GMW_BLIND], mem[5]);
    setup(); gm_writeback(&s, 0);
    printf("f %d %d %d\n", mem[5], mem[2 * PG + 9], copies);
    struct gm_base *b = calloc(1, sizeof *b + sizeof mem); b->refs = 1;
    setup(); pieces[1].base = b; gm_writeback(&s, 1);
    printf("g %d %d %d %d\n", mem[5], mem[2 * PG + 9], mem[2 * PG + 100], b->data[2 * PG + 9]);
    memset(b->data, 0, sizeof mem); land_lo = (uintptr_t)mem; land_hi = land_lo + 8;
    setup(); pieces[1].base = b; gm_writeback(&s, 1);
    printf("h %d %d %d\n", mem[5], mem[2 * PG + 9], mem[2 * PG + 100]);
    memset(b->data, 0, sizeof mem); land_hi = 0; log_rc = 2;
    setup(); pieces[1].base = b; gm_writeback(&s, 1);
    printf("i %d %d %llu ", mem[5], mem[2 * PG + 9], (unsigned long long)gmw[GMW_SKIP]);
    setup(); pieces[1].base = b; pieces[1].unarmed = 1; gm_writeback(&s, 1); pieces[1].unarmed = 0;
    printf("%d %d\n", mem[5], copies);
    memset(b->data, 0, sizeof mem); log_rc = 1; land_hi = land_lo + 8; late = 1;
    setup(); pieces[1].base = b; gm_writeback(&s, 1);
    printf("j %d %d\n", mem[5], mem[2 * PG + 9]);
    return 0;
}
"""
WANT = {"a": "90 0 1", "b": "51 0 1", "c": "1", "d": "0", "e": "107 1 90", "f": "0 0 0",
        "g": "90 107 51 107", "h": "0 107 51", "i": "90 0 1 0 0", "j": "0 107"}

def run(body):
    with tempfile.TemporaryDirectory() as td:
        t = Path(td); (t / "d.c").write_text(DRIVER.replace("@BODY@", body))
        cc = subprocess.run(["cc", "-O1", "-Wall", "-o", str(t / "d"), str(t / "d.c")], capture_output=True, text=True)
        if cc.returncode: print(cc.stderr[-2000:]); return None
        out = subprocess.run([str(t / "d")], capture_output=True, text=True, timeout=30).stdout
        return {l.split(" ", 1)[0]: (l.split(" ", 1)[1] if " " in l else "") for l in out.splitlines()}

src = HDR.read_text(); body = parts(src)
ck("从 rp_gmem.h 抽出结构、写回计数与 gm_writeback", body is not None)
r = run(body) if body else None
ck("编译并跑起", r is not None)
names = {"a": "① GPU 写落到宿主地址、没写 GPU 地址", "b": "② 同步后 CPU 写过的页跳过、计数 1", "c": "③ 相同页不拷、共落 1 段",
         "d": "④ 没置写日志位的片不落", "e": "⑤ 未布防片整片比对后落、盲拷计数 1", "f": "⑥ 提交失败什么都不落",
         "g": "⑦ 有底本：同页的 GPU store 落、CPU 写留", "h": "⑧ 落地过的区间按区间让开，不比值",
         "i": "⑨ 落地日志不全：脏页跳过，未布防整片不落", "j": "⑩ 落笔前新落地：重算后让开"}
for k, what in names.items():
    got = r.get(k) if r else None
    ck(f"{what}：期望 {WANT[k]} → 真结果 {got}", got == WANT[k])

# ⑪ 负对照：每个变异必须红在对应断言上
def mutant(pat, rep, key):
    global bad
    m, n = re.subn(pat, rep, body or "")
    if n != 1: ck(f"负对照锚点命中 1 处（{key}）：真结果 {n}", False); return
    rr = run(m)
    ck(f"负对照（{key}）红在对应断言：期望 ≠ {WANT[key]} → 真结果 {rr.get(key) if rr else None}", rr is not None and rr.get(key) != WANT[key])
print("【负对照开始】")
mutant(r"const uint64_t a = v->r\.cpu,", "const uint64_t a = v->r.guest,", "a")
mutant(r"if \(!blind && nvn_dirty_since\(", "if (0 && nvn_dirty_since(", "b")
mutant(r"while \(k < n && old && memcmp\(now \+ k, old \+ k, 4\)\)", "while (0)", "g")
mutant(r"if \(in\) \{ lo = e; continue; \}\n        const uint8_t \*now = rp_rw_ptr", "(void)in;\n        const uint8_t *now = rp_rw_ptr", "h")
print("【负对照结束】")

print(f"gm_writeback_test：{'通过' if not bad else f'{bad} 项红'}")
sys.exit(1 if bad else 0)
