# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 被 source：把机型能力模拟层接在已设好的校验层之后（离驱动更近，校验层看到的是模拟后的能力）。
# 设了 VK_LAYER_PATH 时加载器不认 VK_ADD_LAYER_PATH / VK_LOADER_LAYERS_ENABLE，只能拼在这两个变量里；谁重设它们，谁就得在后面再引一次本文件。
# 没设 S2A_VK_PROFILE_LAYER_DIR（不是模拟机型档）时什么都不做；重复引用不重复挂。
if [ -n "${S2A_VK_PROFILE_LAYER_DIR:-}" ]; then
    case ":${VK_INSTANCE_LAYERS:-}:" in
        *:VK_LAYER_KHRONOS_profiles:*) ;;
        *) export VK_LAYER_PATH="${VK_LAYER_PATH:+$VK_LAYER_PATH:}$S2A_VK_PROFILE_LAYER_DIR"
           export VK_INSTANCE_LAYERS="${VK_INSTANCE_LAYERS:+$VK_INSTANCE_LAYERS:}VK_LAYER_KHRONOS_profiles" ;;
    esac
fi
