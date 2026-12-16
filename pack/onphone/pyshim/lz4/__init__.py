# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""python-lz4 的最小替身（App 内出包：iOS 上没有 python-lz4 的 C 扩展）：只给出包流水用到的 lz4.block.decompress，
底下 ctypes 调改写器库（libs2a_rewrite / s2a_rewrite.framework）里静态编进的 LZ4_decompress_safe。
库路径取环境变量 S2A_LZ4_LIB（driver.py 加载改写器库后设成同一个文件）。只在 pack/onphone/phone_main.py 把 pyshim 放进 sys.path 时生效。"""
