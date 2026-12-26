#!/usr/bin/env python3
"""池表同步按页拷（rp_gmem.h gm_dirty_runs / gm_sync）。安卓提交线程剖面 gm_sync 占 34.65%：判「要不要重拷」用全局写代号，
任何一处写都让所有热片整片重拷。改为只拷脏页与回放自写页，且先布防后读。

期望全部手算（页 0x1000，片 [0x10800, 0x13800)：P0=[0x10800,0x11000) P1=[0x11000,0x12000) P2=[0x12000,0x13000) P3=[0x13000,0x13800)）：
① 脏 {P1,P3} → 两段 [0x11000,0x12000) [0x13000,0x13800)
② 脏 {P0,P1} → 一段 [0x10800,0x12000)（首页截到片起点）
③ 全不脏 → 0 段
④ 全脏 → 一段 [0x10800,0x13800)
⑤ 脏 {P0,P2}、上限 1 段 → -1（退整片）
⑥ 片恰好一整页 [0x20000,0x21000) 且脏 → [0x20000,0x21000)
⑦ 结构：gm_sync 的 CPU 分支里整片判据不含 rp_cpu_write_gen / rp_buf_epoch（cpu_gen / buf_gen），含 nvn_dirty_tracking_unreliable，首次按片判（继承片不算首次）；gm_prepare 先继承再首次同步；
   布防 nvn_dirty_protect_armed 在 gm_copy_run 与 rp_cpu_peek 之前；GPU 在途分支按片版本、回放自写和脏页判定，先布防、再解析镜像
⑧ 负对照：段尾取法改成 rhi = hi（不管本页脏不脏）→ ① 红；把布防挪到拷贝之后 → ⑦ 红
"""
import re, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
HDR = ROOT / "graphics/nvn/replay/rp_gmem.h"

bad = 0
def ck(what, ok):
    global bad
    print(("✓ " if ok else "✗ ") + what); bad += not ok

def func(src):
    m = re.search(r"typedef int \(\*gm_dirty_fn\).*?\nstatic int gm_dirty_runs\(.*?\n}\n", src, re.S)
    return m.group(0) if m else None

DRIVER = r"""
#include <stdint.h>
#include <stdio.h>
%s
static unsigned mask;
static int dirty(uint64_t lo, uint64_t n, const void *ctx) { (void)n; (void)ctx; return (mask >> ((lo - 0x10000) / 0x1000)) & 1; }
static void show(const char *k, uint64_t a, uint64_t size, unsigned m, int max) {
    uint64_t lo[8], hi[8]; mask = m; int n = gm_dirty_runs(a, size, 0x1000, dirty, NULL, lo, hi, max);
    printf("%%s %%d", k, n); for (int i = 0; i < n; i++) printf(" %%llx-%%llx", (unsigned long long)lo[i], (unsigned long long)hi[i]); printf("\n");
}
int main(void) {
    show("1", 0x10800, 0x3000, 0x2 | 0x8, 8);
    show("2", 0x10800, 0x3000, 0x1 | 0x2, 8);
    show("3", 0x10800, 0x3000, 0, 8);
    show("4", 0x10800, 0x3000, 0xF, 8);
    show("5", 0x10800, 0x3000, 0x1 | 0x4, 1);
    show("6", 0x20000, 0x1000, 0x10000, 8);
    return 0;
}
"""
WANT = {"1": "2 11000-12000 13000-13800", "2": "1 10800-12000", "3": "0", "4": "1 10800-13800", "5": "-1", "6": "1 20000-21000"}

def run(fsrc):
    with tempfile.TemporaryDirectory() as td:
        t = Path(td); (t / "d.c").write_text(DRIVER % fsrc)
        cc = subprocess.run(["cc", "-O1", "-o", str(t / "d"), str(t / "d.c")], capture_output=True, text=True)
        if cc.returncode: print(cc.stderr); return None
        out = subprocess.run([str(t / "d")], capture_output=True, text=True, timeout=30).stdout
        return {l.split(" ", 1)[0]: l.split(" ", 1)[1] for l in out.splitlines()}

def structure(src):
    m = re.search(r"static const char \*gm_sync\(.*?\n}\n", src, re.S)
    if not m: return ["找不到 gm_sync"]
    body = m.group(0); errs = []
    gpu = body[body.index("uint64_t a = v->r.cpu"):body.index("} else {")]
    if not re.search(r"const int global = fallback && [^;]*gen == s->buf_gen && cpu_gen == s->cpu_gen;", gpu):
        errs.append("无片版本回退必须核对全局代号")
    if re.search(r"const int refresh = [^;]*!ver", gpu): errs.append("片版本缺失不能强制作废镜像页")
    for guard in ("rp_buf_gpu_pending_gmem(", "ver == v->gpu_ver", "rp_write_touched(", "nvn_dirty_since("):
        if guard not in gpu: errs.append(f"GPU 在途分支缺 {guard}")
    if not 0 <= gpu.find("nvn_dirty_protect_armed(src") < gpu.rfind("continue;") < gpu.find("rp_pass_flush(c)") < gpu.find("rp_buf_copy_gmem("):
        errs.append("GPU 在途分支没有先布防再切遍、解析镜像")
    cpu = body[body.index("} else {"):]
    fm = re.search(r"int full = ([^;]*);", cpu)
    if not fm: errs.append("CPU 分支没有 full 判据")
    else:
        if re.search(r"cpu_gen|buf_gen|rp_cpu_write_gen|rp_buf_epoch|v->gpu", fm.group(1)): errs.append("不能因全局代号或曾有在途写重传整片")
        unrel_ok = "nvn_dirty_tracking_unreliable()" in fm.group(1) or (re.search(r"\bunrel\b", fm.group(1)) and "unrel = nvn_dirty_tracking_unreliable()" in cpu)
        if not unrel_ok: errs.append("整片判据缺写跟踪不可靠")
        if not re.search(r"\bpf\b", fm.group(1)) or "pf = first && !v->inherit" not in cpu: errs.append("首次没按片判（继承片要按非首次）")
    arm = cpu.find("nvn_dirty_protect_armed(src")
    for k in ("if (!full && !nr)", "gm_copy_run(", "rp_cpu_peek("):
        i = cpu.find(k)
        if arm < 0 or i < 0 or i < arm: errs.append(f"{k} 不在布防之后")
    pm = re.search(r"static const char \*gm_prepare\(.*?\n}\n", src, re.S)
    if not pm or not re.search(r"gm_inherit\(c, s, prev\);\n    const char \*why = gm_sync\(c, s, 1, writes\);", pm.group(0)): errs.append("gm_prepare 没在首次同步前继承上一槽")
    return errs

src = HDR.read_text()
f = func(src); ck("抽出 gm_dirty_runs", f is not None)
r = run(f) if f else None
ck("编译并跑起", r is not None)
if r:
    for k, w in WANT.items(): ck(f"例 {k}：期望「{w}」读到「{r.get(k)}」", r.get(k) == w)
e = structure(src); ck("⑦ 结构：" + ("；".join(e) if e else "整片不看全局代号、含不可靠回退、先布防后读、GPU 在途分支按片判"), not e)
print("【负对照开始】", flush=True)
mf, n = re.subn(r"rhi\[nr\] = d \? hi : lo;", "rhi[nr] = hi;", f or "")
ck("负对照一生成", n == 1)
mr = run(mf) if n == 1 else None
ck(f"⑧ 负对照一：段尾恒取 hi → 例 1 红（变异体读到「{mr and mr.get('1')}」）", mr is not None and mr.get("1") != WANT["1"])
arm_line = "            v->unarmed = !nvn_dirty_protect_armed || !nvn_dirty_protect_armed(src, (size_t)size);\n"
ms = src.replace(arm_line, "", 1)
ms = ms.replace("    // 只发布入口快照", arm_line + "    // 只发布入口快照", 1)
ck(f"⑧ 负对照二：布防挪到拷贝之后 → ⑦ 红", ms != src and ms.count(arm_line) == 1 and bool(structure(ms)))
print("【负对照结束】", flush=True)
print("全部通过" if not bad else f"有 {bad} 项红")
sys.exit(1 if bad else 0)
