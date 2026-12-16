#!/usr/bin/env python3
"""macOS ARM64 authored APK-memory loader fixtures, not Android/guest execution."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import resource
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[4]
HERE = Path(__file__).resolve().parent
HOST_ANDROID_COMPAT = HERE / "host_android_compat.h"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--cc", default=os.environ.get("CC", "clang"))
    args = parser.parse_args()
    if platform.system() != "Darwin" or platform.machine() not in ("arm64", "aarch64"):
        parser.error("this fixture requires macOS ARM64 and actual Apple TSD; it is not Bionic")
    out = args.out.resolve()
    if out == ROOT or ROOT in out.parents:
        parser.error("--out must be outside the source checkout")
    out.mkdir(parents=True, exist_ok=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    # 运行时现场改写（nro_nso.c / nro_rewrite.c + 真改写器静态库，runtime/src/s2a_sha256.c 算摘要）同 Runtime.cmake 的游戏目标
    rewrite_sources = [ROOT / "android/native/nro_nso.c", ROOT / "android/native/nro_rewrite.c", ROOT / "runtime/src/s2a_sha256.c"]
    sources = [ROOT / "runtime/src/loader.c", ROOT / "android/native/module.c",
               ROOT / "runtime/src/gate.c", ROOT / "runtime/src/widen.c", ROOT / "runtime/src/cpatch.c", HERE / "loader_mem_test.c", ROOT / "runtime/src/nrodefer.c",
               *rewrite_sources, ROOT / "platform/apple/plat_apple.c", ROOT / "runtime/src/snapsw.c"]   # snapsw.c：loader.c 调即时存档开关 s2a_snap_mode（真实实现，缺省关）
    inputs = sources + [ROOT / "runtime/src/native.h", ROOT / "runtime/src/loader.h",
                        ROOT / "runtime/include/s2a_native.h", ROOT / "platform/plat.h",
                        ROOT / "android/native/module.h", ROOT / "android/native/nro_nso.h", ROOT / "runtime/include/s2a_nro_rt.h",
                        ROOT / "runtime/rewriter/rewriter.c", ROOT / "runtime/rewriter/rewriter.h",
                        ROOT / "android/tests/synth_nro.py", HOST_ANDROID_COMPAT,
                        Path(__file__).resolve()]
    hashes = {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs}
    records = []

    def run(command, name, expected=0, env=None, timeout=30):
        result = subprocess.run(list(map(str, command)), capture_output=True, text=True, timeout=timeout,
                                env=None if env is None else dict(os.environ, **env))
        (out / (name + ".log")).write_text(result.stdout + result.stderr)
        records.append({"name": name, "command": list(map(str, command)),
                        "exit": result.returncode, "expected_exit": expected})
        (out / "results.json").write_text(json.dumps({"source": hashes, "records": records,
            "scope": "authored bytes, actual mapper/loader/relocations, Apple TSD; no Android/guest execution"}, indent=2) + "\n")
        if result.returncode != expected:
            raise RuntimeError(f"{name}: got {result.returncode}, expected {expected}; see {out / (name + '.log')}")
        return result.stdout + result.stderr

    flags = [args.cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
             "-DS2A_UNIT_TEST", "-ffunction-sections", "-fdata-sections",
             "-I" + str(ROOT), "-I" + str(ROOT / "runtime/src"), "-I" + str(ROOT / "runtime/include")]
    # 真改写器静态库（runtime/rewriter 的 CMake，钉版依赖按 pack/rewriter.py 同一顺序找），指纹同 core-link/Runtime.cmake
    sys.path.insert(0, str(ROOT / "pack"))
    import rewriter as pack_rewriter
    rw_build = out / "rewriter-lib"
    run(["cmake", "-S", ROOT / "runtime/rewriter", "-B", rw_build, "-DCMAKE_BUILD_TYPE=Release",
         "-DS2A_REWRITER_DEPS=" + str(pack_rewriter.dependency_dir())], "rewriter-configure", timeout=300)
    run(["cmake", "--build", rw_build, "--target", "s2a_rewriter", "--parallel", "4"], "rewriter-build", timeout=900)
    rw_libs = [rw_build / "libs2a_rewriter.a"]   # Capstone 是对象库，目标文件已并进这份静态库
    rw_id = hashlib.sha256((hashlib.sha256((ROOT / "runtime/rewriter/rewriter.c").read_bytes()).hexdigest()
                            + hashlib.sha256((ROOT / "runtime/rewriter/rewriter.h").read_bytes()).hexdigest()).encode()).hexdigest()[:16]

    def cflags(source):
        # Only the platform adapter uses the real Apple branch; everything under
        # test is the Android APK-memory loader branch and authored endpoints.
        defines = [] if source == sources[-1] else ["-D__ANDROID__"]
        # loader.c runs as the Android branch on macOS, where __APPLE__ is also
        # defined: its Apple-only session reset touches the desktop window
        # cursor, which the Android branch does not declare, and the Apple boot
        # helpers are unused on this path. The compat header supplies the two
        # inert fixture symbols; only the unused-function warning is relaxed
        # for this hybrid translation unit.
        if source.name == "loader.c":
            defines += ["-include", str(HOST_ANDROID_COMPAT), "-Wno-unused-function"]
        if source.name == "nro_rewrite.c":
            defines += ["-I" + str(ROOT / "runtime/rewriter"), "-I" + str(ROOT / "android/native"), f'-DS2A_REWRITER_ID="{rw_id}"']
        return flags + defines

    objects = []
    for index, source in enumerate(sources):
        obj = out / (str(index) + ".o")
        run(cflags(source) + ["-c", source, "-o", obj], "compile-" + str(index))
        objects.append(obj)
    binary = out / "loader-memory"
    run([args.cc, *objects, *rw_libs, "-Wl,-dead_strip", "-pthread", "-o", binary], "link")
    nro = out / "synth.nro"
    run([sys.executable, ROOT / "android/tests/synth_nro.py", nro], "synth-nro")
    passing = ("widen", "widen-policy", "cpatch", "wsp", "wsp-off", "valid", "missing", "weak", "empty-gates", "tail-gate", "zero-bias", "nro")
    rejected = ("cpatch-rejected", "cpatch-nul", "widen-overlap", "widen-malformed", "widen-rejected", "nonzero-bias", "apple", "wrong", "missing-abi", "bad-abi", "duplicate-abi", "bad-gates",
                "outside-gate", "ro-gate", "trailing-gate", "missing-sidecar", "hash-rejected", "nul-fixups",
                "long-fixups", "duplicate-name", "load-twice", "duplicate-gate")
    for name in passing + rejected:
        log = run([binary, name], name, 0 if name in passing else -6)
        if name == "nro":
            assert "PASS actual Android NRO map + rebind + reset" in log
        elif name in passing:
            assert "PASS actual memory-only loader" in log
            if name == "wsp":
                assert "wsp: slot=0x8 present_aspect=2.3333 screen_w=1920 needs_docked=1 S2A_DOCKED=1 expected 0x8/2.3333/1920/1/1" in log, log
                assert "运行模式：开着社区宽屏补丁，按主机模式跑（补丁只改主机档渲染宽高；原 S2A_DOCKED=未设）" in log, log
        else:
            assert "FATAL" in log, (name, "must reject at actual production admission")
    # 运行时现场改写三例（同一缓存根依次跑：新做 → 新进程命中缓存 → 缓存坏了删掉重做）；缓存根在 --out 里、每次重建
    def rt_files(tag):
        files = out / ("files-" + tag)
        shutil.rmtree(files, ignore_errors=True)
        files.mkdir()
        return files

    rt_env = dict(S2A_TEST_NRO=str(nro), S2A_TEST_FILES=str(rt_files("rt")))
    rt_cases = (("nro-rt", "PASS Android NRO rewritten in place + mapped + reset"),
                ("nro-rt-cached", "PASS Android NRO cache hit without rewrite"),
                ("nro-rt-corrupt", "PASS Android NRO corrupt cache deleted + rebuilt"))
    for name, mark in rt_cases:
        log = run([binary, name], name, 0, env=rt_env)
        assert mark in log, (name, "PASS line missing")
    first = (out / "nro-rt.log").read_text()
    assert "NroMap 1 → NroKeep 3 → NroMap 0" in first, "nro-rt：LoadNro 序列应为 1 → 3 → 0"
    assert first.count("缓存未命中，改写") == 1 and "命中缓存，改写" not in first, "nro-rt：恰好一行现场改写（缓存未命中 + 耗时），再映射不另打命中行"
    cached = (out / "nro-rt-cached.log").read_text()
    assert "命中缓存，改写 0 ms" in cached and "缓存未命中" not in cached, "nro-rt-cached：只命中缓存、不改写"
    corrupt = (out / "nro-rt-corrupt.log").read_text()
    assert "整份删掉重做" in corrupt and "缓存未命中，改写" in corrupt, "nro-rt-corrupt：先报坏了删掉，再现场改写"
    # 负对照（期望值按语义手写）：NRO 路径改回修前的三种样子，nro 用例必须红（assert 中止 = -6）；
    #   社区满屏补丁在读面上的四处接线（装载喂真屏画幅、装模块前交补丁表、装模块前跟补丁切主机档、宽屏门读面判补丁优先）各撤一处，wsp 用例必须红
    print("【负对照开始】", flush=True)
    mutants = [
        ("nro-no-reset", ROOT / "android/native/module.c",
         "if (lo < copy_hi) memcpy(base + lo, raw + lo, (size_t)(copy_hi - lo));", "(void)copy_hi;", "nro"),
        ("nro-empty-patch", ROOT / "android/native/module.c",
         "(uint64_t)l->patch_off > size)", "(uint64_t)l->patch_off >= size)", "nro"),
        ("nro-unsupported", ROOT / "runtime/src/loader.c",
         "#if defined(__OHOS__)\n    (void)sha; (void)size; (void)bss; (void)base;",
         "#if defined(__OHOS__) || defined(__ANDROID__)\n    (void)sha; (void)size; (void)bss; (void)base;", "nro"),
        ("wsp-aspect-unwired", ROOT / "runtime/src/cpatch.c",
         "        if (!(A > 0)) A = s2a_android_screen_aspect();\n", "\n", "wsp"),
        ("wsp-source-unwired", ROOT / "runtime/src/loader.c",
         "    s2a_cpatch_ws_source(cpatch_rc == ENOENT ? NULL : cpatch.bytes, cpatch_rc == ENOENT ? 0 : cpatch.length);\n", "\n", "wsp"),
        ("wsp-docked-unwired", ROOT / "runtime/src/loader.c",
         "s2a_cpatch_docked_follow(s2a_cpatch_ws_source_needs_docked()); }\n", "(void)s2a_cpatch_docked_follow; (void)s2a_cpatch_ws_source_needs_docked; }\n", "wsp"),
        ("wsp-yield-unwired", ROOT / "runtime/src/widen.c",
         "    if (g_android_source) { y = s2a_cpatch_ws_source_enabled(); if (y < 0) return 0; } else\n", "\n", "wsp"),
    ]
    mutants = [(tag, path, old, new, case, None) for tag, path, old, new, case in mutants] + [
        # 去掉现场改写那一步：交来的字节不改写、照旧回 1 → 再映射仍是 1（LoadNro 回到失败）
        ("nro-rt-no-rewrite", ROOT / "runtime/src/loader.c",
         "return s2a_nro_rt_build(sha, data, size) ? 1 : 3;", "return 1;", "nro-rt", "fresh"),
        # 读缓存不核产物摘要：坏了的缓存被照装 → corrupt 用例必须红
        ("nro-rt-no-verify", ROOT / "android/native/nro_rewrite.c",
         "if (strcmp(h, want)) {", "if (strcmp(h, want) && 0) {", "nro-rt-corrupt", "built"),
    ]
    for tag, path, old, new, case, cache in mutants:
        text = path.read_text()
        assert text.count(old) == 1, (tag, "negative control anchor moved")
        mutated = out / (tag + "-" + path.name)
        mutated.write_text(text.replace(old, new))
        objs = []
        for index, source in enumerate(sources):
            if source != path:
                objs.append(out / (str(index) + ".o"))
                continue
            obj = out / (tag + ".o")
            run(cflags(source) + ["-I" + str(source.parent), "-c", mutated, "-o", obj], "compile-" + tag)
            objs.append(obj)
        bad = out / ("loader-" + tag)
        run([args.cc, *objs, *rw_libs, "-Wl,-dead_strip", "-pthread", "-o", bad], "link-" + tag)
        env = None
        if cache:
            env = dict(S2A_TEST_NRO=str(nro), S2A_TEST_FILES=str(rt_files(tag)))
            if cache == "built":   # 缓存先由未改的二进制做好，再让改过的去读
                run([binary, "nro-rt"], tag + "-prepare", 0, env=env)
        log = run([bad, case], tag, -6, env=env)
        if tag == "nro-rt-no-rewrite":   # LoadNro 回到失败：交了字节也没改写，再映射仍是 1
            assert "NroMap 1 → NroKeep 1 → NroMap 1" in log, (tag, "LoadNro should stay at rc=1")
    print("【负对照结束】", flush=True)
    assert hashes == {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs}
    print(f"PASS {len(passing) + len(rejected)} authored APK-memory loader cases + {len(rt_cases)} in-place NRO rewrite cases"
          f" ({len(mutants)} negative controls red); no Android/guest execution")


if __name__ == "__main__":
    main()
