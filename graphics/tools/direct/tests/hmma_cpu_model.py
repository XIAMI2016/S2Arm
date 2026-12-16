#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：graphics/tools/direct/tests/hmma_equivalence.py 用它给 HMMA 读回逐位对拍（不跑被测着色器，按 PTX 规格独立算）
# CPU 参照（不跑被测实现）：PTX mma.m16n8k16 f16 片段布局 + 逐项 FP32 FMA（按 k 0..15 顺序）+ 最后 RNE 打包 FP16
import math, struct
from fractions import Fraction

def _round(fr, mant, emin, emax):
    """有理数 → 指定二进制浮点格式（mant 位有效数，含隐含位；emin 最小正规指数）按就近偶数舍入，溢出给 inf。返回 Python float。"""
    if fr == 0: return 0.0
    s = -1 if fr < 0 else 1; x = abs(fr)
    e = math.floor(math.log2(x.numerator) - math.log2(x.denominator))
    while Fraction(2) ** e > x: e -= 1
    while Fraction(2) ** (e + 1) <= x: e += 1
    e = max(e, emin)                       # 次正规：量子固定在 2^(emin - mant + 1)
    q = Fraction(2) ** (e - mant + 1)
    n = x / q; fl = n.numerator // n.denominator; rem = n - fl
    if rem > Fraction(1, 2) or (rem == Fraction(1, 2) and fl % 2): fl += 1
    v = fl * q
    if v >= Fraction(2) ** (emax + 1): return s * math.inf
    return s * float(v)

def f32(fr): return _round(fr, 24, -126, 127)
def f16_bits(x):
    if math.isnan(x): return 0x7e00
    if math.isinf(x): return 0xfc00 if x < 0 else 0x7c00
    if x == 0: return 0x8000 if math.copysign(1, x) < 0 else 0
    v = _round(Fraction(x), 11, -14, 15)
    if math.isinf(v): return 0xfc00 if v < 0 else 0x7c00
    return struct.unpack('<H', struct.pack('<e', v))[0]
def h2f(h): return struct.unpack('<e', struct.pack('<H', h & 0xffff))[0]

def fma32(a, b, c):
    if not all(math.isfinite(v) for v in (a, b, c)):
        r = a * b + c                      # 非有限：IEEE 语义（双精度同样给出 inf / nan）
        return r
    ex = Fraction(a) * Fraction(b) + Fraction(c)
    if ex == 0: return a * b + c           # 精确为零：符号按 IEEE（双精度算出的 ±0）
    return f32(ex)

def hmma(lanes):
    """lanes[L] = (A0..A3, B0, B1, C0, C1) 打包字 → 每条 lane 的 (D0, D1)"""
    A = [[0.0] * 16 for _ in range(16)]; B = [[0.0] * 8 for _ in range(16)]; C = [[0.0] * 8 for _ in range(16)]
    for L, w in enumerate(lanes):
        g, t = L >> 2, L & 3
        for r in range(4):
            row, k = g + 8 * (r & 1), 2 * t + 8 * (r >> 1)
            A[row][k], A[row][k + 1] = h2f(w[r]), h2f(w[r] >> 16)
        for r in range(2):
            k = 2 * t + 8 * r
            B[k][g], B[k + 1][g] = h2f(w[4 + r]), h2f(w[4 + r] >> 16)
        for r in range(2):
            row = g + 8 * r
            C[row][2 * t], C[row][2 * t + 1] = h2f(w[6 + r]), h2f(w[6 + r] >> 16)
    out = []
    for L in range(32):
        g, t = L >> 2, L & 3; words = []
        for r in range(2):
            row = g + 8 * r; halves = []
            for j in range(2):
                col = 2 * t + j; acc = C[row][col]
                for k in range(16): acc = fma32(A[row][k], B[k][col], acc)
                halves.append(f16_bits(acc))
            words.append(halves[0] | halves[1] << 16)
        out.append(tuple(words))
    return out

ZERO, ONE, MIN, MAX, NMAX, INF, NINF, NAN = 0, 0x3c00, 0x0001, 0x7bff, 0xfbff, 0x7c00, 0xfc00, 0x7e55
def pair(lo, hi): return lo | hi << 16
def ph(x, y): return f16_bits(float(x)) | f16_bits(float(y)) << 16

def fixture_lanes(case):
    """与 hmma_equivalence.py FIXTURE 的 GLSL 同一组输入（测试数据，不是被测实现）"""
    lanes = []
    for lane in range(32):
        t = lane & 3; a = b = a_hi = b_hi = ZERO
        if case == 0: a = pair(MIN, MIN | 0x8000); b = pair(ONE, ONE | 0x8000)
        elif case == 1:
            if t == 0: a = pair(MAX, MAX); b = pair(MAX, ZERO)
            if t == 1: a = pair(NMAX, ONE); b = pair(MAX, ONE)
        elif case == 2:
            if t == 0: a = pair(MAX, MAX); b = pair(ONE, ONE)
            if t == 1: a = pair(NMAX, ZERO); b = pair(ONE, ZERO)
        elif case == 3:
            if t == 0: a = pair(INF, ZERO); b = pair(ONE if (lane & 4) == 0 else 0xbc00, ZERO)
        elif case == 4:
            if t == 0: a = pair(NAN, ZERO); b = pair(ONE, ZERO)
        else:
            a = ph(1 + (lane >> 2), 1 + t); b = ph(2 + (lane >> 2), 2 + t)
            a_hi = ph(2 + (lane >> 2), 3 + t); b_hi = ph(1 + (lane >> 2), 3 + t)
        lanes.append((a, a, a_hi, a_hi, b, b_hi, 0, 0))
    return lanes

def expected(case):
    """→ 64 个打包字（与读回缓冲 data[2L], data[2L+1] 同序）"""
    return [w for d in hmma(fixture_lanes(case)) for w in d]

def same(got, want):
    """逐位相同；NaN 半字只要求同为 NaN（载荷 / 符号实现可选）"""
    for s in (0, 16):
        g, w = got >> s & 0xffff, want >> s & 0xffff
        gn, wn = (g & 0x7fff) > 0x7c00, (w & 0x7fff) > 0x7c00
        if gn or wn:
            if not (gn and wn): return False
        elif g != w: return False
    return True
