#!/bin/bash
# 字体源下载限流退避（pack/fonts/fetch_retry.py；公开 CI 下 raw.githubusercontent.com 返回 HTTP 429 整个作业红）。期望手写：
#   等待秒数：Retry-After「7」→ 7；没给 → 第 0 / 1 / 3 次 5 / 10 / 40；「9999」→ 封顶 300；HTTP 日期比现在晚 30 秒 → 30；认不出的「abc」第 1 次 → 10
#   下载：先两次 429（Retry-After 2）再成功 → 拿到内容、等了 [2, 2]；404 → 原样抛出、一次都不等；一直 429、重试 2 次 → 退出，
#   信息里有「字体源下载被限流」（发版前红表检查认这行），等了 2 次
set -u; H=$(cd "$(dirname "$0")/.." && pwd)
S2A_OPENFONTS_RETRY_N=2 "${S2A_PY:-python3}" - "$H/pack/fonts" <<'PY'
import email.message, email.utils, io, sys, urllib.error
sys.path.insert(0, sys.argv[1]); import fetch_retry as fr
bad = 0
def ck(name, want, got):
    global bad
    if want == got: print(f"通 {name}")
    else: print(f"不通 {name}：期望 {want!r}，真结果 {got!r}"); bad = 1
ck("Retry-After 7 → 7", 7.0, fr.retry_after_s("7", 0))
ck("没给、第 0 次 → 5", 5.0, fr.retry_after_s(None, 0))
ck("没给、第 1 次 → 10", 10.0, fr.retry_after_s("", 1))
ck("没给、第 3 次 → 40", 40.0, fr.retry_after_s(None, 3))
ck("9999 → 封顶 300", 300.0, fr.retry_after_s("9999", 0))
ck("HTTP 日期晚 30 秒 → 30", 30.0, round(fr.retry_after_s(email.utils.formatdate(1000030, usegmt=True), 0, now=1000000)))
ck("认不出 abc、第 1 次 → 10", 10.0, fr.retry_after_s("abc", 1))
def err(code, ra=None):
    h = email.message.Message()
    if ra: h["Retry-After"] = ra
    return urllib.error.HTTPError("u", code, "x", h, io.BytesIO(b""))
def opener(seq):
    it = iter(seq)
    def op(u):
        x = next(it)
        if isinstance(x, Exception): raise x
        return io.BytesIO(x)
    return op
waits = []
ck("两次 429 后成功 → 内容", b"ok", fr.download("u", opener([err(429, "2"), err(429, "2"), b"ok"]), waits.append))
ck("两次 429 后成功 → 等了 [2, 2]", [2.0, 2.0], waits)
waits = []
try:
    fr.download("u", opener([err(404)]), waits.append); got = "没抛"
except urllib.error.HTTPError as e:
    got = e.code
ck("404 → 原样抛出", 404, got); ck("404 → 一次都不等", [], waits)
waits = []
try:
    fr.download("u", opener([err(429)] * 5), waits.append); got = "没退"
except SystemExit as e:
    got = "字体源下载被限流" in str(e.code)
ck("一直 429 → 退出、信息有「字体源下载被限流」", True, got); ck("一直 429 → 等了 2 次", 2, len(waits))
sys.exit(bad)
PY
