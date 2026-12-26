#!/usr/bin/env python3
"""池表新槽继承上一槽（rp_gmem.h gm_inherit）：换提交时不再把所有热片整片从游戏内存重取。

期望全部手算。上一槽（片号 1..5，offset 0 = 冷片）：
  p1 g0x1000 c0xA000 0x100 @0x100（未布防）  p2 g0x2000 c0xB000 0x200 @0x200  p3 g0x3000 c0xC000 0x100 冷
  p4 g0x4000 c0xD000 0x100 @0x400  p5 g0x6000 c0xF000 0x100 @0x500
新槽：v1 g0x1000 同 @0x100  v2 g0x2000 同 @0x200  v3 g0x3000 同范围 @0x400（上一槽是冷片）
      v4 g0x4000 c0xE000（cpu 不同）@0x500  v5 g0x5000（上一槽没有）@0x600  v6 g0x6000 同 @0x700
① 继承 v1 v2 v6 共 3 片；v1 的未布防随上一槽 = 1
② GPU 拷贝两次：0x100→0x100 长 0x300（v1、v2 两边都连续，并成一次）；0x500→0x700 长 0x100
③ 拷贝前 rp_pass_flush 恰一次
④ 新槽的戳（dirty / wmark / mapping / buf_gen / cpu_gen）= 上一槽的；上一槽的栅栏延到新槽的栅栏
⑤ prev == s → 0 片、不拷；prev 为空 → 0 片
⑥ 负对照：删掉「上一槽栅栏延到本次」→ ④ 红；把并段条件改成恒不并 → ② 红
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
    for pat in (r"enum \{\n    GM_ENTRIES.*?static uint64_t gm_serial;\n", r"static int gm_same\(.*?\n}\n",
                r"enum \{ GMS_CALL.*?GMS_N \};\nstatic uint64_t gms\[GMS_N\], gms_at;\n", r"static int gm_inherit\(.*?\n}\n"):
        m = re.search(pat, src, re.S)
        if not m: return None
        out.append(m.group(0))
    return "\n".join(out)

DRIVER = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
struct rp_pool_range { uint64_t guest, cpu, bytes; };
typedef struct buf_s *nvn_gpu_buf; typedef void *nvn_gpu_cmd;
#include <pthread.h>
struct rp_gm_span { uint64_t lo, hi, seq, reg; nvn_gpu_buf buf; int unaligned; };
struct rp_gm_spans { struct rp_gm_span *v; int n, cap; };
static int nflush, ncp; static uint64_t cps[16][3];
static void rp_pass_flush(nvn_gpu_cmd c) { (void)c; nflush++; }
static void nvn_gpu_copy_buf(nvn_gpu_cmd c, nvn_gpu_buf s, uint64_t so, nvn_gpu_buf d, uint64_t dof, uint64_t n) { (void)c; (void)s; (void)d; cps[ncp][0] = so; cps[ncp][1] = dof; cps[ncp][2] = n; ncp++; }
@BODY@
static struct gm_piece P(uint64_t g, uint64_t c, uint64_t b, uint32_t off) { struct gm_piece v = {0}; v.r = (struct rp_pool_range){g, c, b}; v.offset = off; return v; }
int main(void) {
    static struct gm_piece pp[8], sp[8];
    struct gm_slot prev = {0}, s = {0};
    prev.buf = (nvn_gpu_buf)1; s.buf = (nvn_gpu_buf)2; prev.pieces = pp; s.pieces = sp;
    pp[1] = P(0x1000, 0xA000, 0x100, 0x100); pp[1].unarmed = 1; pp[2] = P(0x2000, 0xB000, 0x200, 0x200);
    pp[3] = P(0x3000, 0xC000, 0x100, 0); pp[4] = P(0x4000, 0xD000, 0x100, 0x400); pp[5] = P(0x6000, 0xF000, 0x100, 0x500); prev.count = 5;
    sp[1] = P(0x1000, 0xA000, 0x100, 0x100); sp[2] = P(0x2000, 0xB000, 0x200, 0x200); sp[3] = P(0x3000, 0xC000, 0x100, 0x400);
    sp[4] = P(0x4000, 0xE000, 0x100, 0x500); sp[5] = P(0x5000, 0x10000, 0x100, 0x600); sp[6] = P(0x6000, 0xF000, 0x100, 0x700); s.count = 6;
    prev.dirty = 11; prev.wmark = 22; prev.mapping = 33; prev.buf_gen = 44; prev.cpu_gen = 55; prev.fence = 7; s.fence = 99;
    int n = gm_inherit(NULL, &s, &prev);
    printf("n %d\ninh", n); for (int j = 1; j <= 6; j++) printf(" %d", sp[j].inherit); printf("\nun1 %d\nflush %d\ncp", sp[1].unarmed, nflush);
    for (int i = 0; i < ncp; i++) printf(" %llx>%llx/%llx", (unsigned long long)cps[i][0], (unsigned long long)cps[i][1], (unsigned long long)cps[i][2]);
    printf("\nst %llu %llu %llu %llu %llu\nfence %llu\n", (unsigned long long)s.dirty, (unsigned long long)s.wmark, (unsigned long long)s.mapping,
           (unsigned long long)s.buf_gen, (unsigned long long)s.cpu_gen, (unsigned long long)prev.fence);
    ncp = 0; printf("self %d %d\n", gm_inherit(NULL, &s, &s), ncp);
    printf("null %d %d\n", gm_inherit(NULL, &s, NULL), ncp);
    return 0;
}
"""
WANT = {"n": "3", "inh": "1 1 0 0 0 1", "un1": "1", "flush": "1", "cp": "100>100/300 500>700/100",
        "st": "11 22 33 44 55", "fence": "99", "self": "0 0", "null": "0 0"}

def run(body):
    with tempfile.TemporaryDirectory() as td:
        t = Path(td); (t / "d.c").write_text(DRIVER.replace("@BODY@", body))
        cc = subprocess.run(["cc", "-O1", "-o", str(t / "d"), str(t / "d.c")], capture_output=True, text=True)
        if cc.returncode: print(cc.stderr[-2000:]); return None
        out = subprocess.run([str(t / "d")], capture_output=True, text=True, timeout=30).stdout
        return {l.split(" ", 1)[0]: (l.split(" ", 1)[1] if " " in l else "") for l in out.splitlines()}

src = HDR.read_text(); body = parts(src)
ck("从 rp_gmem.h 抽出结构与 gm_inherit", body is not None)
r = run(body) if body else None
ck("编译并跑起", r is not None)
if r:
    for k, w in WANT.items(): ck(f"{k}：期望「{w}」读到「{r.get(k)}」", r.get(k) == w)
print("【负对照开始】", flush=True)
m1, n1 = re.subn(r"\n        prev->fence = s->fence;", "", body or "")
r1 = run(m1) if n1 == 1 else None
ck(f"⑥ 负对照一：删栅栏延长 → fence 红（变异体读到「{r1 and r1.get('fence')}」）", r1 is not None and r1.get("fence") != WANT["fence"])
m2, n2 = re.subn(r"if \(rl && rs \+ rl == pv->offset && rd \+ rl == v->offset\)", "if (0)", body or "")
r2 = run(m2) if n2 == 1 else None
ck(f"⑥ 负对照二：恒不并段 → cp 红（变异体读到「{r2 and r2.get('cp')}」）", r2 is not None and r2.get("cp") != WANT["cp"])
print("【负对照结束】", flush=True)
print("全部通过" if not bad else f"有 {bad} 项红")
sys.exit(1 if bad else 0)
