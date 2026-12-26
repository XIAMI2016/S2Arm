#!/usr/bin/env python3
"""字体源下载的限流退避（make_open_fonts.py 用；不依赖 fontTools，单测 tests/open_fonts_fetch_retry_test.sh 直接测）"""
import email.utils
import os
import sys
import time
import urllib.error
import urllib.request

# 限流退避：托管 CI 机访问 raw.githubusercontent.com 常被 429 限流。429 / 503 按 Retry-After（秒或 HTTP 日期）等，
#   没给就 5、10、20、40、80 秒指数退避，单次等待封顶 RETRY_CAP_S；重试 RETRY_N 次仍不行 → 打固定一行「字体源下载被限流」退 1
#   （发版前的红表检查按这行认出是环境问题）。别的 HTTP 错误照旧直接失败，不重试
RETRY_N = int(os.environ.get("S2A_OPENFONTS_RETRY_N") or 6)
RETRY_CAP_S = 300
RETRY_CODES = (429, 503)


def retry_after_s(value, attempt: int, now=None) -> float:
    """Retry-After 头 → 该等的秒数；没给 / 认不出 → 指数退避 5 × 2^attempt；都封顶 RETRY_CAP_S"""
    wait = None
    if value:
        v = value.strip()
        if v.isdigit():
            wait = float(v)
        else:
            try:
                wait = email.utils.parsedate_to_datetime(v).timestamp() - (now if now is not None else time.time())
            except (TypeError, ValueError):
                wait = None
    if wait is None:
        wait = 5.0 * (2**attempt)
    return max(0.0, min(wait, RETRY_CAP_S))


def download(url: str, opener=None, sleep=None) -> bytes:
    opener = opener or (lambda u: urllib.request.urlopen(u, timeout=120))
    sleep = sleep or time.sleep
    for attempt in range(RETRY_N + 1):
        try:
            with opener(url) as r:
                return r.read()
        except urllib.error.HTTPError as e:
            if e.code not in RETRY_CODES:
                raise
            if attempt == RETRY_N:
                sys.exit(f"🔴 字体源下载被限流（HTTP {e.code}，重试 {RETRY_N} 次仍不行）：{url}")
            w = retry_after_s(e.headers.get("Retry-After") if e.headers else None, attempt)
            print(f"  HTTP {e.code}，{w:.0f} 秒后重试（第 {attempt + 1}/{RETRY_N} 次）", flush=True)
            sleep(w)
    raise AssertionError("unreachable")
