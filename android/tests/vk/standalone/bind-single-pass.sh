#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# 门禁间接：android/tests/vk/run.sh 默认逐个执行 standalone/*.sh，也可用 --bind-single-pass 单跑。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
cd "$repo"
mkdir -p build
out=build/vk-bind-single-pass; rm -rf "$out"; mkdir -p "$out"   # 固定目录：生成的源在这里编，随机目录名会进编译缓存的键，每档都重编
trap 'rm -rf "$out"' EXIT
tier=${1:-candidate}
python3 - "$out" "$tier" <<'PY'
from pathlib import Path
import os
import sys

out, tier = Path(sys.argv[1]), sys.argv[2]
base = Path(os.environ.get("S2A_TEST_BIND_SOURCE", "android/native/nvn/backend_vulkan.c")).read_text()

def replace(code, old, new):
    if code.count(old) != 1:
        raise SystemExit(f"绑定测试锚点缺失或重复：{old}")
    return code.replace(old, new)

def instrument(code):
    tex = "static struct nvn_gpu_tex_s *bind_tex_of(const nvn_gpu_binding *b) {"
    code = replace(code, tex, "static unsigned g_test_bind_layout, g_test_bind_tex, g_test_bind_copies;\n"
                   + tex + "\n    g_test_bind_tex++;")
    start = code.index("void nvn_gpu_bind(")
    end = code.index("\n// 测试读数", start)
    bind = code[start:end]
    layout = "        const nvn_gpu_layout_ent *e ="
    bind = replace(bind, layout, "        g_test_bind_layout++;\n" + layout)
    copies = "        c->binds[st][count].b = b[i];" if tier == "baseline" else "        c->binds[st][i].b = b[i];"
    bind = replace(bind, copies, "        g_test_bind_copies++;\n" + copies)
    return code[:start] + bind + code[end:]

(out / "bind_subject.inc").write_text(instrument(base))
if tier == "candidate":
    cases = (
        ("repeat", "const int reuse = c->bind_pipe[st]", "const int reuse = 0 && c->bind_pipe[st]"),
        ("released", " && c->bind_rel_gen[st] == rel_gen", ""),
        ("pipeline", "c->bind_pipe[st] == p && c->refseen", "c->refseen"),
        ("pool-conflict", "if (c->pool_active && next->ent < 64", "if (0 && c->pool_active && next->ent < 64"),
        ("dynamic-low", "c->binds[st][i].b.u.b.off = next->u.b.off;", "(void)next;"),
        ("shrink", "if (same_layout) for (uint32_t i = n;", "if (0 && same_layout) for (uint32_t i = n;"),
        ("partial-failure", "    if (!rc_is(c->sticky, NVN_GPU_OK)) return;\n    c->nbinds[st] = n;",
         "    c->nbinds[st] = n;"),
    )
    for name, old, new in cases:
        case = out / name
        case.mkdir()
        (case / "bind_subject.inc").write_text(instrument(replace(base, old, new)))
PY
inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do inc+=("-I$d"); done
build() {
    cc -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-parameter -ffunction-sections -fdata-sections \
        -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "-I$1" "${inc[@]}" android/tests/vk/t_bind_single_pass.c \
        -Wl,--gc-sections -lvulkan -lpthread -lm -o "$1/test"
}
build "$out"
if [ "$tier" = baseline ]; then
    rc=0
    "$out/test" > "$out/red.log" 2>&1 || rc=$?
    cat "$out/red.log"
    test "$rc" = 1
    grep -Fx 'RED repeat' "$out/red.log"
else
    "$out/test"
    echo '【负对照开始】'
    for case in "$out"/*/; do
        [ -d "$case" ] || continue
        build "$case"
        rc=0
        "$case/test" > "$case/red.log" 2>&1 || rc=$?
        name=$(basename "$case")
        if [ "$rc" != 1 ] || ! grep -Fxq "RED $name" "$case/red.log"; then
            cat "$case/red.log"
            exit 1
        fi
        printf '变异 %s 命中对应断言\n' "$name"
    done
    echo '【负对照结束】'
    echo '✓ t_bind_single_pass：正例与 7 个变异全过'
fi
