#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Step 2D10-B1 回放侧点变异负控（含常规 + ASan/UBSan + 5 组精确点变异；缓存公共 .o 加速执行）。"""

import concurrent.futures
import os
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
WEAK_DECL = REPO / "tools" / "weak_link_decl.py"

REPLAY_SRCS = [
    "graphics/nvn/tests/t_bind_dq_headroom.c",
    "graphics/nvn/tests/nvn_clear_view_unused.c",
    "graphics/nvn/replay/rp_exec.c",
    "graphics/nvn/replay/rp_copy_t2b.c",
    "graphics/nvn/replay/rp_clear_tex.c",
    "graphics/nvn/replay/rp_draw_tex.c",
    "graphics/nvn/replay/rp_state.c",
    "graphics/nvn/replay/rp_entry.c",
    "graphics/nvn/replay/rp_res.c",
    "graphics/nvn/replay/rp_buf.c",
    "graphics/nvn/replay/rp_pass.c",
    "graphics/nvn/replay/rp_present.c",
    "graphics/nvn/replay/rp_draw.c",
    "graphics/nvn/replay/rp_split.c",
    "graphics/nvn/replay/nvn_unimpl.c",
    "graphics/nvn/gfx/nvn/nvn_tex.c",
    "graphics/nvn/gfx/tex/nvn_deswizzle.c",
]

INCLUDES = [
    ".",
    "graphics/nvn/gfx/nvn",
    "graphics/nvn/gfx/nvn/include",
    "graphics/nvn/gfx/tex",
    "graphics/nvn/replay",
]

MUTATIONS = [
    (
        "M1-ubf-cap-stays-256",
        "graphics/nvn/replay/rp_draw.c",
        'if (!g_ubf_cap) g_ubf_cap = nvn_plat_flag("nvk_bind_dq_headroom", 1) ? UBF_N : UBF_N_BASE;',
        "if (!g_ubf_cap) g_ubf_cap = UBF_N_BASE;",
        "rp_draw_test_ubf_cap() == 1024",
    ),
    (
        "M2-skip-c1-page-touch",
        "graphics/nvn/replay/rp_draw.c",
        "for (uint64_t o = 0; o < C1_PREWARM_TOUCH_BYTES; o += 4096) p[o] = 0;   // 每 4 KiB 轻触 1 字节，提前落物理页",
        "(void)p;   // mutated: skip page touch",
        "touched_pages == 256",
    ),
    (
        "M3-c1-prewarm-oom-poisons-flag",
        "graphics/nvn/replay/rp_draw.c",
        "return 0;   // 预热期 OOM 不占零表名额，绘制期恢复后照常懒建",
        "{ g_c1_nslab = c1_slab_cap(); for (int i = 0; i < g_c1_nslab; i++) g_c1_slabs[i].used = C1_SLAB_BYTES; return 0; }",   # 预热 OOM 把零表名额占满：绘制期不再建块
        "g_buf_creates == creates_oom + 1",
    ),
    (
        "M4-drop-ubf-steal-frame-project",
        "graphics/nvn/replay/rp_exec.c",
        "case RP_PERF_UBO_FILL_STEAL_N: return RP_FR_UBF_STEAL_N;   // 帧内 UBO 异步填充代拷次数（伴随行「长帧绑定DQ：」，不进主行合计）",
        "/* mutated: drop steal_n projection */",
        "g_hitch_dq_last_steal_n == 7",
    ),
    (
        "M5-drop-normal-frame-dq-reset",
        "graphics/nvn/replay/rp_present.c",
        "nvn_gpu_hitch_dq_take(NULL, 0, 0, 0, 0);   // 正常帧清零后端帧级 DQ/staging 增量，不滞留到下一长帧",
        "/* mutated: drop normal-frame reset */",
        "g_hitch_dq_fmt0_calls == 1",
    ),
]


def weak_flags() -> list[str]:
    out = subprocess.check_output(
        [sys.executable, str(WEAK_DECL), "flags", "replay"],
        cwd=REPO,
        text=True,
    )
    return out.split()


def base_cflags(extra: list[str]) -> list[str]:
    flags = [
        "-O2",
        "-g",
        "-std=c11",
        "-D_DEFAULT_SOURCE",
        "-DS2A_TEST_BIND_DQ_HEADROOM",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-unused-parameter",
        *extra,
    ]
    for inc in INCLUDES:
        flags.extend(["-I", str(REPO / inc)])
    return flags


def compile_obj(cc: str, src: Path, obj: Path, cflags: list[str]) -> None:
    res = subprocess.run([cc, *cflags, "-c", str(src), "-o", str(obj)], cwd=REPO, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"compile failed {src}:\n{res.stdout}{res.stderr}")


def compile_all_objs(cc: str, tmp: Path, tag: str, cflags: list[str]) -> dict[str, Path]:
    objs: dict[str, Path] = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
        futs = {}
        for idx, rel in enumerate(REPLAY_SRCS):
            obj = tmp / f"{tag}_{idx}.o"
            objs[rel] = obj
            futs[ex.submit(compile_obj, cc, REPO / rel, obj, cflags)] = rel
        for f in futs:
            f.result()
    return objs


def link_and_run(cc: str, bin_path: Path, objs: list[Path], extra_ldflags: list[str], wflags: list[str]) -> tuple[int, str]:
    cmd = [cc, *[str(o) for o in objs], *extra_ldflags, *wflags, "-lpthread", "-lm", "-o", str(bin_path)]
    res = subprocess.run(cmd, cwd=REPO, capture_output=True, text=True)
    if res.returncode != 0:
        return res.returncode, res.stdout + res.stderr
    run = subprocess.run([str(bin_path)], cwd=REPO, capture_output=True, text=True, timeout=30)
    return run.returncode, run.stdout + run.stderr


def main() -> int:
    cc = os.environ.get("CC", "cc")
    wflags = weak_flags() if sys.platform == "darwin" else []   # 弱符号放行参数只有 macOS 的 ld64 认，GNU ld 不认（Linux 上报 -r and -pie）
    with tempfile.TemporaryDirectory(prefix="s2a-bind-dq-mut-") as td:
        tmp = Path(td)
        norm_cflags = base_cflags([])
        norm_objs = compile_all_objs(cc, tmp, "norm", norm_cflags)

        # 1) 常规正控
        rc, out = link_and_run(cc, tmp / "bin_normal", [norm_objs[r] for r in REPLAY_SRCS], [], wflags)
        if rc != 0 or "0 项红" not in out:
            print(f"【红】正控失败 (rc={rc}):\n{out}", file=sys.stderr)
            return 1
        print(f"正控 PASS：{out.strip().splitlines()[-1]}")

        # 2) ASan + UBSan 正控
        asan_flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        asan_objs = compile_all_objs(cc, tmp, "asan", base_cflags(asan_flags))
        rc, out = link_and_run(cc, tmp / "bin_asan", [asan_objs[r] for r in REPLAY_SRCS], asan_flags, wflags)
        if rc != 0 or "0 项红" not in out:
            print(f"【红】ASan/UBSan 正控失败 (rc={rc}):\n{out}", file=sys.stderr)
            return 1
        print(f"ASan/UBSan PASS：{out.strip().splitlines()[-1]}")

        # 3) 5 组精确点变异负控（仅重编被变异的单个 .c）
        print("【负对照开始】bind_dq_headroom：5 组回放侧点变异，每项必须精准拦截")
        for mid, rel, old, new, expect in MUTATIONS:
            src_path = REPO / rel
            text = src_path.read_text(encoding="utf-8")
            if text.count(old) != 1:
                print(f"【红】{mid} 锚点数量异常：{text.count(old)} ({rel})", file=sys.stderr)
                return 1
            mut_file = tmp / f"{mid}_{src_path.name}"
            mut_file.write_text(text.replace(old, new, 1), encoding="utf-8")
            mut_obj = tmp / f"{mid}.o"
            compile_obj(cc, mut_file, mut_obj, norm_cflags)
            objs = [mut_obj if r == rel else norm_objs[r] for r in REPLAY_SRCS]
            rc, out = link_and_run(cc, tmp / f"bin_{mid}", objs, [], wflags)
            if rc == 0 or expect not in out:
                print(
                    f"【红】负控 {mid} 未按预期拦截 (rc={rc}, expect={expect!r}):\n{out}",
                    file=sys.stderr,
                )
                return 1
            print(f"负控 {mid} PASS（精确命中 {expect}）")
        print("【负对照结束】bind_dq_headroom 5 组点变异全部精准拦截")

    print("✓ Step 2D10-B1 回放侧正控 + ASan/UBSan + 5 组变异负控全绿")
    return 0


if __name__ == "__main__":
    sys.exit(main())
