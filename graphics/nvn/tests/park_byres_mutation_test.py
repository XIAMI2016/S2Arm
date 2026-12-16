#!/usr/bin/env python3
"""通道外操作按资源落地挂起清除（rp_pass.c rp_pass_flush_for、rp_draw.c dispatch_touch、开关 nvk_park_byres）的点变异：
每个变异体把判定放宽一处，t_nvn_replay --park-byres 必须红在点名的那几条断言上、别处不红。"""
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools"))
import cc_cache  # noqa: E402

PASS = "graphics/nvn/replay/rp_pass.c"
DRAW = "graphics/nvn/replay/rp_draw.c"


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"变异锚点应恰有一处：{old[:60]}")
    return source.replace(old, new)


# (名字, 文件, 锚点, 替换, 必须红的标记, 允许红的标记)
CASES = (
    ("一律不落地（碰到也放过）", PASS,
     "        if (touch) groups |= group;\n", "        (void)touch;\n",
     {"byres_buffer_touch_lands", "byres_image_touch_lands", "byres_buffer_op_touch_lands"},
     {"byres_buffer_touch_lands", "byres_image_touch_lands", "byres_buffer_op_touch_lands",
      "byres_virtual_phys_touch_lands", "byres_virtual_unknown_lands", "byres_alias_phys_touch_lands", "byres_alias_partial_lands"}),
    ("缓冲一侧区间不比", PASS,
     "        if (!touch && nspan > 0) touch = park_span_touch(", "        if (!touch && 0 && nspan > 0) touch = park_span_touch(",
     {"byres_buffer_touch_lands", "byres_buffer_op_touch_lands"},
     {"byres_buffer_touch_lands", "byres_buffer_op_touch_lands", "byres_virtual_phys_touch_lands", "byres_virtual_unknown_lands", "byres_alias_phys_touch_lands", "byres_alias_partial_lands"}),
    ("虚拟池目标不比背后的物理页", PASS,
     "    for (int r = 0; r < nrun; r++) if (lo < runs[r][0] + runs[r][1] && runs[r][0] < hi) return 1;\n",
     "    (void)runs; (void)nrun;\n",   # 参数照旧引用：删整行会让 -Werror,-Wunused-parameter 先把变异体编不过
     {"byres_virtual_phys_touch_lands"}, {"byres_virtual_phys_touch_lands"}),
    ("虚拟池判不出当不碰", PASS,
     "        if ((nrun = nvn_sparse_runs(t->pool, tlo, t->L.size, runs, PARK_RUNS_MAX)) < 0) return 1;",
     "        if ((nrun = nvn_sparse_runs(t->pool, tlo, t->L.size, runs, PARK_RUNS_MAX)) < 0) return 0;",
     {"byres_virtual_unknown_lands"}, {"byres_virtual_unknown_lands"}),
    ("缓冲别名不换算", PASS,
     "        if (k > 0 && park_hit(phys,", "        if (0 && park_hit(phys,",
     {"byres_alias_phys_touch_lands"}, {"byres_alias_phys_touch_lands"}),
    ("缓冲跨别名段当不碰", PASS,
     "        if (k < 0) return 1;\n        if (k > 0 && park_hit", "        if (k < 0) return 0;\n        if (k > 0 && park_hit",
     {"byres_alias_partial_lands"}, {"byres_alias_partial_lands"}),
    ("派发不列存储图像", DRAW,
     "            if (e->cls == NVN_GPU_RES_IMAGE_TBUF || e->count > 1) return -1;",
     "            if (e->cls != NVN_GPU_RES_IMAGE_TBUF) break;\n            if (e->count > 1) return -1;",
     {"byres_image_touch_lands"}, {"byres_image_touch_lands"}),
    ("认不得的来源当不碰", DRAW,
     "        default:\n            return -1;\n        }\n    }\n    return 0;\n}\nvoid rp_dispatch(",
     "        default:\n            break;\n        }\n    }\n    return 0;\n}\nvoid rp_dispatch(",
     {"byres_unknown_lands_all"}, {"byres_unknown_lands_all"}),
    ("不读开关（关着也按资源放过）", PASS,
     "|| !g_fl_byres) { rp_pass_flush(c); return; }", ") { rp_pass_flush(c); return; }",
     {"byres_flag_off_lands", "byres_barrier_flag_off_lands"}, {"byres_flag_off_lands", "byres_barrier_flag_off_lands"}),
)


def main(compiler):
    for rel in (PASS, DRAW):
        if compiler.count(rel) != 1:
            raise ValueError(f"编译参数应恰含一处 {rel}")
    sources = {rel: pathlib.Path(rel).read_text(encoding="utf-8") for rel in (PASS, DRAW)}
    with tempfile.TemporaryDirectory(prefix="park-byres-") as directory:
        work = pathlib.Path(directory)
        for i, (name, rel, old, new, required, allowed) in enumerate(CASES):
            src = work / f"m{i}_{pathlib.Path(rel).name}"
            exe = work / f"park_byres_{i}"
            src.write_text(replace_once(sources[rel], old, new), encoding="utf-8")
            command = [str(src) if arg == rel else arg for arg in compiler]
            cc_cache.run([*command, "-o", str(exe)], check=True, timeout=180)
            result = subprocess.run([str(exe), "--park-byres"], stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, timeout=30)
            reds = [line for line in result.stdout.splitlines() if line.startswith("【红】")]
            hit = {m for m in required | allowed if any(m in line for line in reds)}
            stray = [line for line in reds if not any(m in line for m in allowed)]
            if result.returncode != 1 or not required <= hit or stray:
                print(result.stdout, end="")
                raise RuntimeError(f"{name}：退出码或红的断言与预期不符（要红 {sorted(required)}，红了 {sorted(hit)}，别处红 {len(stray)} 条）")
            print(f"【负对照开始】{name}")
            print("\n".join(reds))
            print("【负对照结束】")
    print(f"PASS: 通道外操作按资源落地 {len(CASES)} 个变异全部红在点名的断言上")


if __name__ == "__main__":
    if len(sys.argv) < 3 or sys.argv[1] != "--":
        sys.exit("用法：park_byres_mutation_test.py -- <回放宿主单测编译命令（不含 -o）>")
    main(sys.argv[2:])
