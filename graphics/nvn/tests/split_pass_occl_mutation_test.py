#!/usr/bin/env python3
"""用回放宿主夹具拦住通道中间交段（遮挡计数）的 3 类回退：不清 g_occ_cur、mid_done 丢槽、seg_cut 漏推 g_occ_base。"""
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools"))
import cc_cache  # noqa: E402

EXEC_SRC = "graphics/nvn/replay/rp_exec.c"


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"变异锚点应恰有一处：{old}")
    return source.replace(old, new)


def mut_keep_occ_cur(source):
    source = replace_once(
        source,
        "void rp_occl_pass_opened(int declared) { g_occ_pass = declared; g_occ_cur = -1; }",
        "void rp_occl_pass_opened(int declared) { g_occ_pass = declared; }",
    )
    source = replace_once(
        source,
        "void rp_occl_pass_closed(void) { g_occ_pass = 0; g_occ_cur = -1; }",
        "void rp_occl_pass_closed(void) { g_occ_pass = 0; }",
    )
    return replace_once(
        source,
        "g_occ_base = g_occ_next; g_occ_cur = -1; g_seg_serial++;",
        "g_occ_base = g_occ_next; g_seg_serial++;",
    )


def mut_drop_mid_oc(source):
    return replace_once(
        source,
        "if (m && m->s->oc && d->occlusion) { for (uint32_t i = 0; i < d->nocclusion && m->base + i < 2048; i++) m->s->oc[m->base + i] = d->occlusion[i];",
        "if (0 && m && m->s->oc && d->occlusion) { for (uint32_t i = 0; i < d->nocclusion && m->base + i < 2048; i++) m->s->oc[m->base + i] = d->occlusion[i];",
    )


def mut_skip_occ_base(source):
    return replace_once(
        source,
        "g_occ_base = g_occ_next; g_occ_cur = -1; g_seg_serial++;",
        "g_occ_cur = -1; g_seg_serial++;",
    )


def main(compiler):
    if compiler.count(EXEC_SRC) != 1:
        raise ValueError("编译参数应恰含一处 rp_exec.c")
    source = pathlib.Path(EXEC_SRC).read_text(encoding="utf-8")
    must_fail = {"rep[0] == 20u * K", "rep[0] == (uint64_t)ndraws * K"}
    cases = (
        ("不清 g_occ_cur", mut_keep_occ_cur(source), must_fail),
        ("mid_done 不写 oc", mut_drop_mid_oc(source), must_fail),
        ("seg_cut 不推 g_occ_base", mut_skip_occ_base(source), must_fail),
    )
    with tempfile.TemporaryDirectory(prefix="split-pass-occl-") as directory:
        work = pathlib.Path(directory)
        for i, (name, mutant, required) in enumerate(cases):
            src = work / f"rp_exec_{i}.c"
            exe = work / f"split_pass_occl_{i}"
            src.write_text(mutant, encoding="utf-8")
            command = [str(src) if arg == EXEC_SRC else arg for arg in compiler]
            cc_cache.run([*command, "-o", str(exe)], check=True, timeout=120)
            result = subprocess.run([str(exe), "--split-pass-occl"], stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, timeout=15)
            failures = {line.split("  ", 1)[1] for line in result.stdout.splitlines()
                        if line.startswith("【红】") and "  " in line}
            if result.returncode != 1 or not required <= failures:
                print(result.stdout, end="")
                raise RuntimeError(f"{name}：退出码={result.returncode} 或失败断言不符：{failures}")
            print(f"【负对照开始】{name}")
            print(result.stdout, end="")
            print("【负对照结束】")
    print(f"PASS: 通道中间交段（遮挡）{len(cases)} 个宿主变异在指定断言失败")


if __name__ == "__main__":
    if len(sys.argv) < 3 or sys.argv[1] != "--":
        sys.exit("用法：split_pass_occl_mutation_test.py -- <回放宿主单测编译命令（不含 -o）>")
    main(sys.argv[2:])
