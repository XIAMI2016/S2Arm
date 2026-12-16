#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# Offline Linux container shared by shader cases and Android Vulkan contracts.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
nr() { echo "Vulkan 测试环境未就绪：$*；请显式运行 bash tests/vulkan/prepare.sh" >&2; exit 75; }
source "$here/image.sh"
command -v python3 >/dev/null || nr "缺 python3"
command -v docker >/dev/null || nr "缺 docker"
s2a_vulkan_image "$here" || nr "镜像源身份不可读"
s2a_vulkan_engine
# macOS 走 colima：虚拟机闲置时本机巡查会停掉它（固定占宿主 6 GB），这里每次都调一遍：没起就现起，在跑就只刷新闲置标记（tools/colima_up.sh）
if [ "$(uname -s)" = Darwin ]; then
  command -v colima >/dev/null || nr "缺 colima"
  source "$repo/tools/colima_up.sh" || nr "缺 tools/colima_up.sh"; s2a_colima_up || nr "colima 起不来：$S2A_COLIMA_WHY"
fi
"${S2A_VULKAN_ENGINE[@]}" info >/dev/null 2>&1 || nr "Docker/colima 未运行"
label=$("${S2A_VULKAN_ENGINE[@]}" image inspect --format '{{index .Config.Labels "org.s2arm.vulkan.source"}}' "$S2A_VULKAN_IMAGE" 2>/dev/null) || nr "尚未准备 $S2A_VULKAN_IMAGE"
[ "$label" = "$S2A_VULKAN_SOURCE" ] || nr "镜像来源标签不匹配"
image=$("${S2A_VULKAN_ENGINE[@]}" image inspect --format '{{.Id}}' "$S2A_VULKAN_IMAGE" 2>/dev/null) || nr "镜像身份不可读"
case "$image" in sha256:*) ;; *) nr "镜像 ID 无效" ;; esac
# Linked worktrees have a .git file pointing outside the bind mount. Read only
# HEAD on the host; do not mount its git config, credential helpers or home.
head=$(git -C "$repo" rev-parse --verify HEAD) || { echo "cannot read source HEAD" >&2; exit 1; }
case "$head" in *[!0-9a-f]*|"") echo "invalid source HEAD" >&2; exit 1 ;; esac
[ "${#head}" = 40 ] || { echo "invalid source HEAD length" >&2; exit 1; }
# Use the inspected immutable image ID, not a mutable tag between inspect/run.
# 持久缓存目录挂到 /cache（shader_cases 编好的翻译器按输入摘要缓存，tests/shader_cases/run.py build_key；11-05 不稳定项 #12/#13）
cache=${S2A_VULKAN_CACHE:-$HOME/Library/Caches/s2a_vulkan}
mkdir -p "$cache" || nr "缓存目录 $cache 建不了"
# 身份标签（只留身份、不拦）：发起者 S2A_OWNER、本脚本 pid、源目录、源 HEAD；机器上的巡查据此点名谁起的容器
# 容器内存封顶（--memory 与 --memory-swap 相同 = 不许换页）：不封顶时一个容器能吃满整个 colima 虚拟机，再拖宿主换页。
# 缺省 4g（colima 虚拟机缺省 6 GiB，留给虚拟机内核与 dockerd）；S2A_VULKAN_MEM 可调
mem=${S2A_VULKAN_MEM:-4g}
case "$mem" in *[!0-9kmgKMG]*|"") nr "S2A_VULKAN_MEM=${mem} 不是 docker 内存写法（如 4g）" ;; esac
"${S2A_VULKAN_ENGINE[@]}" run --platform linux/amd64 --rm --pull=never --network=none --memory "$mem" --memory-swap "$mem" \
  --env "S2A_TEST_SOURCE_HEAD=$head" --env "S2A_VULKAN_IMAGE_ID=$image" --env S2A_VULKAN_CACHE=/cache \
  --env "S2A_VK_BACKEND_SRC=${S2A_VK_BACKEND_SRC:-}" --env "S2A_VK_PART=${S2A_VK_PART:-}" \
  --label "org.s2arm.owner=${S2A_OWNER:-}" --label "org.s2arm.pid=$$" --label "org.s2arm.src=$repo" --label "org.s2arm.head=$head" \
  --user "$(id -u):$(id -g)" --mount "type=bind,source=$repo,target=/src" --mount "type=bind,source=$cache,target=/cache" \
  --workdir /src "$image" "$@"
rc=$?
case "$rc" in 125|126|127) nr "容器启动失败 rc=$rc" ;;
  137) echo "【红】容器 rc=137：被 SIGKILL，用量超过内存封顶 ${mem} 时内核就这样杀；确实需要更多就调大 S2A_VULKAN_MEM（并核 colima 虚拟机内存够不够）" >&2; exit 137 ;;
  *) exit "$rc" ;; esac
