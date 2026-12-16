#!/bin/bash
# 门禁覆盖：graphics/nvn/tools/nso_image.py graphics/nvn/tools/lz4blk.py graphics/nvn/tools/nso_syms.py graphics/nvn/games/profile_guess.py pack/fn_match.py tools/addr_need.py graphics/widen/scan/wide_scan.py
# NSO 映像共用加载器（按段现读）：手拼 NSO 三段 + bss 映像逐字节、S2A_LZ4_LIB 直解、五个调用方同映像、64 MiB 段加载峰值 ≤ 映像 + 1 MiB（旧写法反证 ≥ 2.5 倍，标记在 .py 里）、坏输入报红。退出 0 = 全过
set -u
H=$(cd "$(dirname "$0")" && pwd)
timeout 300 python3 "$H/nso_image_test.py"
