#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档逐个执行 standalone/*.sh，也可单跑 --canon-plan。
# Exercise the installed seed reader and receipt logic with a fake driver.
set -euo pipefail
cd "$(dirname "$0")/../../../.."
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
awk '/^static void lp_warm_marker\(/{keep=1}
     /^void nvk_shader_driver_cache_saved\(/{keep=0}
     keep' android/native/gfx_plat/nvk_shader.c > "$d/marker.inc"
# Test the production link, padding and reflection branches with one failed allocation.
awk '/^static int spv_io_locations\(/{keep=1}
     /^void nvn_vk_program_free\(/{keep=0}
     keep' android/native/nvn/nvn_vk_program_result.c > "$d/link.inc"
awk '/^    uint64_t miss = 0;/{keep=1}
     /^    if \(stages & 0x18u\)/{if (keep) exit}
     keep' android/native/gfx_plat/nvk_shader.c > "$d/build.inc"
# Include the combination up to the driver call. The fake driver accepts valid rewritten code.
awk '/^static uint32_t float_blend_nan_slots\(/{slots=1}
     /^static nvn_gpu_rc float_blend_nan_module\(/{slots=0}
     slots' android/native/nvn/backend_vulkan.c > "$d/slots.inc"
awk '/^static nvn_gpu_rc late_depth_module\(/{module=1}
     module && /struct nvk_nan_spv nan =/{keep=1}
     keep && /if \(result <= 0\)/{error=1}
     error && /} else \{[[:space:]]*$/{print "}"; exit}
     keep' android/native/nvn/backend_vulkan.c > "$d/variant.inc"
spirv-as --target-env vulkan1.1 android/tests/vk/shaders/libpack_vsdepth_remap.vert.spvasm -o "$d/v.spv"
"${GLSLC:-glslc}" --target-env=vulkan1.1 android/tests/vk/shaders/libpack_link_pad.frag -o "$d/f.spv"
flags=()
if [[ -n ${SANITIZE:-} ]]; then flags+=("-fsanitize=$SANITIZE" -fno-omit-frame-pointer -fno-sanitize-recover=all); fi
"${CC:-cc}" -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function ${flags[@]+"${flags[@]}"} \
    -I"$d" -Iandroid/native -Iandroid/native/gfx_plat -Igraphics/nvn/replay -Igraphics/nvn/gfx/nvn \
    -Igraphics/nvn/gfx/nvn/include -Iruntime/include -Iruntime/src android/tests/canon_plan_test.c \
    runtime/src/s2a_sha256.c android/native/direct/program_cache.c -pthread -o "$d/test"
"$d/test" "$d"
