#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""逐个撤回稀疏回放保护。必须由对应断言报红，编译失败、崩溃或别处失败都不算。"""
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools"))
import cc_cache  # noqa: E402

SP = "rp_sparse.inc"
RES = "rp_res.c"
BUF = "rp_buf.c"
HEAP = "nvn_vk_sparse_heap.h"
PROTECT = "        if (protect) nvn_sparse_protect(t->pool, r->addr + a->off, a->size);"
COPY = "        nvn_sparse_copy(t->pool, tmp + a->off, r->addr + a->off, a->size);"
CASES = [
    (SP, "(!fmt_compressed(t->d.format) && t->L.size <= SPARSE_TEX_MAX)", "0", "!rp_sparse_rt_blocked(&t) && rp_view_for_attach"),
    (SP, "dirty = gland_hash(tmp, r.size) != e->cpu_hash;", "dirty = 1;", "g_nup == 2 && rp_test_sparse_gpu(&t, NULL) == 1"),
    (SP, "if (sub != g_sp_sub)", "if (sub != g_sp_sub || g_sp_spent)", "== g && nbind == 1 && g_nup == 1"),
    (SP, "q->mapped = e->mapped;", "q->mapped = 0;", "g_nup == 4 && nbind == 16"),
    (SP, "idx = s->cursor", "idx = 0", "g_up[i].y == 512*sub"),
    (SP, "q->mapped = q->upload = 0;", "q->mapped = 0;", "g && nbind == 3 && g_nup == 3"),
    (SP, "if (heap_full && !resident && !e->mapped)", "if (0)", "updates == 1 && g_nup == 4"),
    (RES, "if (!x && rejected == tl->sparse_epoch) tl->sparse_retry++;", "if (!x && rejected == tl->sparse_epoch) tl->sparse_epoch++;", 'a && !a->views[3] && !nvn_unimpl_count("sparse", "pool_slot")'),
    (RES, "g_rtls.sparse_retry = retry;", "(void)retry;", "g_gdraws == draws + 10 && g_pool_bind_n == 10"),
    (RES, "p->retry = set->stamp;", "p->retry.pending = 0;", "table && table->views[3] && nbind == 1"),
    (RES, "p->retry.returned != sp_return_gen()", "0", "table && table->views[3] && nbind == 1"),
    (RES, "p->retry.mapping != nvn_sparse_gen()", "0", 'a && a->views[3] && !nvn_unimpl_count("sparse", "pool_slot")'),
    (RES, "p->retry.sub != rp_sub_serial()", "0", "table && table->views[2] && !!table->views[3] == real"),
    (SP, "if (result == SP_POOL_GONE) g_rtls.sparse_epoch++;", "", 'nvn_unimpl_count("sparse", "pool_slot") == 1 &&'),
    (SP, "s->oom && s->oom_returns != returned", "0", "updates == staged + 1 && nbind == before + released"),
    (SP, "!remap && !wake && s->oom_gen == gen", "!remap && s->oom_gen == gen", "updates == staged + 1 && nbind == before + released"),
    (SP, "if (!resident && (focus ? !targeted : r.size > budget))", "if (targeted && r.size > budget) goto done;\n            if (!resident && (focus ? !targeted : r.size > budget))", 'rp_test_sparse_gpu(&d, NULL) == 1 && !nvn_unimpl_count("sparse", "copy_budget")'),
    (HEAP, "atomic_fetch_add_explicit(&sp_returns, 1, memory_order_relaxed);", "", "nvn_gpu_sparse_return_gen() == returned + 1"),
    (HEAP, "*exhausted = rc == VK_ERROR_OUT_OF_DEVICE_MEMORY || rc == VK_ERROR_OUT_OF_HOST_MEMORY;", "*exhausted = 0;", "b.groups->n == 3 && sp.blocks == 1"),
    (HEAP, "*exhausted = rc == VK_ERROR_OUT_OF_DEVICE_MEMORY || rc == VK_ERROR_OUT_OF_HOST_MEMORY;", "*exhausted = 1;", "tiles, 4) != NVN_GPU_OK && !b.groups"),
    (SP, "if (result.code == NVN_GPU_E_UNSUPPORTED || result.code == NVN_GPU_E_ARG) return 0;", "return 0;", 'table && table->views[3] && nbind == 1'),
    (SP, "current_gen != gen && sp_plan_changed(s, t, plan, seq)", "current_gen != gen && (1 || sp_plan_changed(s, t, plan, seq))", "== g && race_maps == 3 && g_nup == 1"),
    (SP, "if (phys && rp_pool_find(phys, r->size, NULL, NULL))", "if (phys)", "g_spc.copy_calls == copies"),
    (SP, "first = (uint64_t)base + r->zoffset", "first = (uint64_t)base", "rp_test_sparse_gpu(&t, NULL) == (1u << 4)"),
    (SP, "y = r->yoffset / s->th", "y = 0", "rp_test_sparse_gpu(&t, NULL) == (1u << 4)"),
    (SP, "y*s->th < (uint32_t)r->yoffset+r->height", "y*s->th <= (uint32_t)r->yoffset+r->height", "rp_test_sparse_gpu(&t, NULL) == (1u << 4)"),
    (BUF, "gs = copy_tex(s, c, sl, sz0, &sr, 0)", "gs = rp_tex_resolve_plain(s, c)", "g_nct == 1 && nbind == 1 && binds[0].layer"),
    ("rp_copy_t2b.c", "rp_copy_sparse(t) ? rp_tex_resolve_copy(t, c, lv, l0, &o->r, 0) : ", "", "g_ntb == 1 && nbind == 1 && binds[0].layer"),
    (BUF, "if (!blit_ready(c, s, sl, sz0, &sr, d, dl, dz0, &dr)) return;", "", "g_nbl == 1 && rp_test_sparse_gpu"),
    (RES, 'if (x->tiles) { nvn_unimpl("sparse", "whole_image_zero", t); return; }', "", "!whole_zero && nvn_unimpl_count"),
    (RES, 'if (x && x->tiles) { nvn_unimpl("sparse", "whole_image_write", t); return; }', "", 'nvn_unimpl_count("sparse", "whole_image_write")'),
    (RES, "!(t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) &&\n           (!t->pool", "1 &&\n           (!t->pool", "!rp_test_dense_paths(&control)"),
    (RES, "!(t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) &&\n           !fmt_depth", "1 &&\n           !fmt_depth", "!rp_test_dense_paths(&control)"),
    (SP, "if (nvn_gpu_cmd_record_ok && !nvn_gpu_cmd_record_ok(c)) return 0;", "", "!gen && g_nup == 1"),
    (SP, "else if (nvn_gpu_cmd_record_ok && !nvn_gpu_cmd_record_ok(c))", "else if (((void)c, 0))", 'nvn_unimpl_count("sparse", "copy_failed")'),
    (SP, "if (!q->overwrite) e->state = SP_DIRTY_CPU;", "e->state = SP_DIRTY_CPU;", "== 1 && gen == old"),
    (SP, "e->state = SP_DIRTY_CPU; s->pending = SP_RECHECK;", "e->state = SP_DIRTY_CPU; s->pending = SP_DELAYED;", "g_nup == 1 && !g_cap[0].nz"),
    (SP, "if (e->state != SP_GPU_WRITTEN) {", "if (1) {", "g_spc.copy_calls == before + 1"),
    (SP, PROTECT + "\n" + COPY, COPY + "\n" + PROTECT, "!early_copy && g_nup == 2"),
    (RES, "tl->res_volatile = 1;   // 视图缓存", "tl->res_volatile = 0;   // 视图缓存", "!rp_view_track_end(&tr)"),
]
for unit, expr, check in [
    ("rp_clear_tex.c", "t", '"clear") == 1'),
    ("rp_draw_tex.c", "rt->color[0]", '"draw") == 1'),
    ("rp_draw_tex.c", "rt->depth", '"draw") == 1'),
    ("rp_pass.c", "P.rt.color[i]", '"attachment") == 2'),
    ("rp_pass.c", "P.rt.depth", '"attachment") == 2'),
]:
    before = f"rp_sparse_rt_blocked({expr})"
    if unit == "rp_pass.c":
        CASES.append((unit, f"if ({before})", f"if (rp_sparse_blocked({expr}))", '"clear") == 2'))
        before = ("blocked |= " if "color" in expr else "blocked = ") + before
    CASES.append((unit, before, before.replace("rp_sparse_rt_blocked", "rp_sparse_blocked"), check))


def main(command):
    root = pathlib.Path("graphics/nvn/replay")
    missed = []
    print("【负对照开始】逐个撤回稀疏回放保护", flush=True)
    with tempfile.TemporaryDirectory(prefix="sparse-core-") as tmp:
        for i, (unit, before, after, expected) in enumerate(CASES, 1):
            path = pathlib.Path("android/native/nvn") if unit == HEAP else root
            text = (path / unit).read_text()
            if text.count(before) != 1:
                raise ValueError(f"{unit} 变异锚点应恰有一处 {before}")
            work = pathlib.Path(tmp) / str(i)
            work.mkdir()
            (work / unit).write_text(text.replace(before, after))
            if unit == SP:
                unit = RES
                (work / unit).write_bytes((root / unit).read_bytes())
            if unit == HEAP:
                test = "nvn_vk_sparse_heap_test.c"
                build = [*command[:command.index("-DS2A_TEST_SPARSE_CORE")], "-std=c11", "-Wall", "-Wextra",
                         "-Werror", "-pthread", f"-I{work}", "-Iandroid/tests/vkhost", "-Iandroid/native/nvn",
                         "-Iandroid/native/direct", "-Igraphics/nvn/gfx/nvn", "-Igraphics/nvn/gfx/nvn/include",
                         "-Igraphics/nvn/third_party/vulkan-headers/include", f"android/tests/{test}"]
            else:
                test = "t_nvn_sparse_core.c"
                if command.count(str(root / unit)) != 1:
                    raise ValueError(f"编译参数须包含一份 {unit}")
                build = [str(work / unit) if x == str(root / unit) else x for x in command]
            exe = work / "test"
            cc_cache.run([*build, "-o", str(exe)], check=True, timeout=180)
            run = subprocess.run([str(exe)], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
            hit = next((line for line in run.stdout.splitlines() if line.startswith("【红】") and
                        test + ":" in line and expected in line), None)
            if run.returncode != 1 or not hit:
                print(run.stdout[-1800:])
                missed.append(f"变异 {i} 未命中预期断言 {expected}")
                continue
            print(f"负对照 {i} {hit.split('  ', 1)[-1]}", flush=True)
    print("【负对照结束】", flush=True)
    if missed:
        raise RuntimeError("\n".join(missed))
    print(f"✓ 稀疏回放 {len(CASES)} 个变异均命中指定断言")


if __name__ == "__main__":
    if len(sys.argv) < 3 or sys.argv[1] != "--":
        sys.exit("需要 -- 和不含输出路径的单测编译命令")
    main(sys.argv[2:])
