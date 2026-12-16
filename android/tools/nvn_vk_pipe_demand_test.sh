#!/usr/bin/env bash
# 首用管线后台构建（android/native/nvn/nvn_vk_pipe_demand.c）宿主集成测：fake 建管线驱动后台线程。
# 覆盖 kick→PENDING→建→READY、二次命中、失败→FAILED、仅着色器不同不串管线（P0 回归）、停局有界、
# 急活插队/原地升档、提交线程原地接管（claim）、多 worker 并发与部分超时停局回收。无 GPU。
# 负对照（S2A_DEMAND_NEG=no_urgent|no_claim|single_worker）：把对应一处改成典型错误写法后编，期望红。
set -euo pipefail
repo="$(cd "$(dirname "$0")/../.." && pwd)"
cc="${CC:-cc}"
tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
demand="$repo/android/native/nvn/nvn_vk_pipe_demand.c"
case "${S2A_DEMAND_NEG:-}" in
    '') ;;
    no_urgent)
        python3 - "$demand" "$tmp/nvn_vk_pipe_demand.c" \
            'int h = uqn > 0 ? q_pop_locked(uq, &uqh, &uqn) : q_pop_locked(q, &qh, &qn);' \
            'int h = qn > 0 ? q_pop_locked(q, &qh, &qn) : q_pop_locked(uq, &uqh, &uqn);' <<'PY'
import sys; src, dst, a, b = sys.argv[1:]; s = open(src).read()
if s.count(a) != 1: raise SystemExit('负对照锚点变了：' + a)
open(dst, 'w').write(s.replace(a, b))
PY
        demand="$tmp/nvn_vk_pipe_demand.c" ;;
    no_claim)
        python3 - "$demand" "$tmp/nvn_vk_pipe_demand.c" \
            'if (h < 0) return 1;' \
            'if (h < 0 || 1) return 1;' <<'PY'
import sys; src, dst, a, b = sys.argv[1:]; s = open(src).read()
if s.count(a) != 1: raise SystemExit('负对照锚点变了：' + a)
open(dst, 'w').write(s.replace(a, b))
PY
        demand="$tmp/nvn_vk_pipe_demand.c" ;;
    single_worker)
        python3 - "$demand" "$tmp/nvn_vk_pipe_demand.c" \
            'return n < 1 ? 1 : (n > NVK_DEMAND_MAX_WORKERS ? NVK_DEMAND_MAX_WORKERS : n);' \
            'return (void)n, 1;' <<'PY'
import sys; src, dst, a, b = sys.argv[1:]; s = open(src).read()
if s.count(a) != 1: raise SystemExit('负对照锚点变了：' + a)
open(dst, 'w').write(s.replace(a, b))
PY
        demand="$tmp/nvn_vk_pipe_demand.c" ;;
    *) echo "未知负对照 $S2A_DEMAND_NEG" >&2; exit 2 ;;
esac
incs=(-I "$repo/android/tests/vkhost" -I "$repo/android/tests/hostvk" -I "$repo/android/native" \
      -I "$repo/android/native/direct" -I "$repo/android/native/nvn" -I "$repo/runtime/include" \
      -I "$repo/graphics/nvn/gfx/nvn" -I "$repo/graphics/nvn/gfx/nvn/include" -I "$repo/graphics/nvn/gfx/tex" \
      -I "$repo/graphics/nvn/third_party/vulkan-headers/include" -I "$repo/graphics/nvn/replay")
srcs=("$repo/android/tests/nvn_vk_pipe_demand_test.c" "$demand" "$repo/android/native/nvn/nvn_pipe_pend.c")
# s2a_fu_rt_reset 是弱引用（nvn_first_use.c，本测不链）：ELF 认未定义弱符号，苹果 ld 要逐个放行
weak=(); [ "$(uname -s)" = Darwin ] && read -r -a weak <<< "$(python3 "$repo/tools/weak_link_decl.py" flags pipedemand)"   # 清单从源码登记生成（nvn_vk_pipe_demand.c「弱链接[pipedemand]」）
"$cc" -std=gnu11 -DS2A_NVN_PIPE_DEMAND_TEST=1 -O1 -g -pthread -Wall -Wextra -Werror "${incs[@]}" -o "$tmp/t" "${srcs[@]}" "${weak[@]}"
if [ -n "${S2A_DEMAND_NEG:-}" ]; then   # 负对照按设计红：反证输出包进标记（门禁红步摘要靠它剔除），退出码照原样
    echo '【负对照开始】'; rc=0; "$tmp/t" || rc=$?; echo '【负对照结束】'
    [ "$rc" = 0 ] || exit "$rc"
else
    "$tmp/t"
fi
if [ -z "${S2A_DEMAND_NEG:-}" ]; then
    "$cc" -std=gnu11 -DS2A_NVN_PIPE_DEMAND_TEST=1 -O1 -g -pthread -fsanitize=address -fno-omit-frame-pointer "${incs[@]}" -o "$tmp/ta" "${srcs[@]}" "${weak[@]}"
    leak=1; [ "$(uname -s)" = Darwin ] && leak=0   # 苹果的 ASan 不支持泄漏检测（设 1 直接中止）
    ASAN_OPTIONS=detect_leaks=$leak "$tmp/ta"
    echo "demand: GREEN + ASan clean (ok)"
else
    echo "demand: GREEN（负对照 ${S2A_DEMAND_NEG}）"
fi
