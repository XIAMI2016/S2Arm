#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# Keep child-test failures distinct from Docker's reserved launch exit codes.
s2a_vulkan_result() {
  case "$1" in
    0) ;;
    125|126|127) echo "Vulkan test failed with reserved process rc=$1" >&2; return 1 ;;
    *) return "$1" ;;
  esac
  # 负对照段（「【负对照开始】」…「【负对照结束】」，tools/test_wired_lint.py 的约定）里是按设计红出的反证输出：不算校验报错
  #   （12-11 standalone/imageless-fb.sh 负控用 grep -m 1 核预期 VUID，那行打进了整套日志，整套被这里判红）。没收尾的段到文件尾都不算
  if awk '/【负对照开始】/{n=1;next} /【负对照结束】/{n=0;next} !n' "$2" | grep -qE 'Validation Error|VUID-'; then
    echo "Vulkan validation reported an error" >&2
    return 1
  fi
}
