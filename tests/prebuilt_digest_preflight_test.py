#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""预编件同源预检单测：python3 tests/prebuilt_digest_preflight_test.py

三种情况（原有）：
  摘要不符（mismatch）：preflight_prebuilt 在编译前报红，direct_lib.main 未被调用。
  文件不在（missing）  ：报「不在」。
  同源（ok）           ：返回 None，照常通过。
新增三条：
  .xfp 缺（xfp_missing）    ：开头报红，编译 0 次。
  libdsx 缺（dsx_missing）  ：开头报红。
  预检挂在段 1 之前（early）：打桩证 direct_lib.main 未被调用（即「段 1 没跑」）。
负对照：
  把预检挪回段 7（preflight 注释掉），「段 1 没被调用」那条必须红。
  负对照必须真的红，才能证明判据不是恒通过。
期望值手写或从不依赖被测实现的独立来源取。
"""
import os
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

R = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(R))
sys.path.insert(0, str(R / "translator"))
sys.path.insert(0, str(R / "pack" / "onphone"))

import dsh_batch
import spvc_inproc

bad = 0


def ck(name, cond, detail=""):
    global bad
    tag = "通 " if cond else "不通 "
    print(tag + name + (("：" + str(detail)[:300]) if detail and not cond else ""))
    if not cond:
        bad = 1


def _clean(pb_val):
    """设置 S2A_PREBUILT_TOOLS 并清掉缓存条目，确保每个用例独立。"""
    if pb_val is None:
        os.environ.pop("S2A_PREBUILT_TOOLS", None)
    else:
        os.environ["S2A_PREBUILT_TOOLS"] = pb_val
    if pb_val in dsh_batch._CHECK_CACHE:
        del dsh_batch._CHECK_CACHE[pb_val]


def _make_full_prebuilt(root, dg_override=None):
    """在 root 下摆齐全量预编件（dsh_batch + xfp + dsx + spvc），返回路径字典。"""
    dg = dg_override if dg_override is not None else dsh_batch.src_digest(
        os.path.join(dsh_batch.DSH, "batch", "dsh_batch.csproj"))
    pb_dir = Path(root) / "dsh_batch"
    pb_dir.mkdir(parents=True)
    (pb_dir / ".src_digest").write_text(dg + "\n")
    (pb_dir / ".xfp").write_text("0123456789abcdef\n")
    dx = Path(root) / "dsx"
    dx.mkdir()
    (dx / "libdsx.dylib").write_bytes(b"\xcf\xfa\xed\xfe")
    sp = Path(root) / "spvc"
    sp.mkdir()
    (sp / ".src_digest").write_text(spvc_inproc.prebuilt_id() + "\n")
    (sp / "libspvc_cli.dylib").write_bytes(b"\xcf\xfa\xed\xfe")
    return {"pb_dir": pb_dir, "xfp": pb_dir / ".xfp", "dsx": dx / "libdsx.dylib",
            "spvc_stamp": sp / ".src_digest", "spvc_lib": sp / "libspvc_cli.dylib"}


import pack.onphone.shader_build as sb  # noqa: E402

# ───────────────────────────────────────────────
# 情况 1：摘要不符（mismatch）
# ───────────────────────────────────────────────
with tempfile.TemporaryDirectory(prefix="pf_mismatch_") as td:
    pb = td
    paths = _make_full_prebuilt(pb, dg_override="0" * 64)
    _clean(pb)
    os.environ.pop("DSX_LIB", None)

    result = sb.preflight_prebuilt()

    ck("mismatch：preflight_prebuilt 返回非 None（报红）", result is not None)
    ck("mismatch：报红文字包含「不同源」或「mismatch」相关词",
       result is not None and ("不同源" in result or "mismatch" in result.lower()))
    ck("mismatch：报红文字包含记录摘要前缀（000000000000000…）",
       result is not None and ("0" * 16) in result)
    ck("mismatch：报红文字不含「取不到」",
       result is None or "取不到" not in result)
    ck("mismatch：报红文字包含重出壳提示",
       result is not None and "stage_ios.sh" in result)

# ───────────────────────────────────────────────
# 情况 2：.src_digest 文件不在（missing）
# ───────────────────────────────────────────────
with tempfile.TemporaryDirectory(prefix="pf_missing_") as td:
    pb = td
    p = Path(pb) / "dsh_batch"
    p.mkdir()
    # 不写 .src_digest（其余件不关心，第 1 步立即报）
    _clean(pb)
    os.environ.pop("DSX_LIB", None)

    result = sb.preflight_prebuilt()

    ck("missing：preflight_prebuilt 返回非 None（报红）", result is not None)
    ck("missing：报红文字包含「不在」",
       result is not None and "不在" in result)
    ck("missing：报红文字不含「不同源」（missing ≠ mismatch）",
       result is None or "不同源" not in result)
    ck("missing：报红文字不含「取不到」",
       result is None or "取不到" not in result)

# ───────────────────────────────────────────────
# 情况 3：同源（ok）
# ───────────────────────────────────────────────
with tempfile.TemporaryDirectory(prefix="pf_ok_") as td:
    pb = td
    _make_full_prebuilt(pb)
    _clean(pb)
    os.environ.pop("DSX_LIB", None)

    result = sb.preflight_prebuilt()

    ck("ok：preflight_prebuilt 返回 None（通过）", result is None, str(result)[:200])
    result2 = sb.preflight_prebuilt()
    ck("ok：缓存生效（第二次调用结果相同）", result == result2)

# ───────────────────────────────────────────────
# 新用例 A：.xfp 缺（开头报红，direct_lib.main 调用 0 次）
# ───────────────────────────────────────────────
with tempfile.TemporaryDirectory(prefix="pf_xfp_") as td:
    pb = td
    paths = _make_full_prebuilt(pb)
    paths["xfp"].unlink()   # 删掉 .xfp
    _clean(pb)
    os.environ.pop("DSX_LIB", None)
    os.environ["S2A_ONPHONE_INPROC"] = "1"

    result_xfp = sb.preflight_prebuilt()
    ck("xfp_missing：preflight_prebuilt 返回非 None（报红）", result_xfp is not None)
    ck("xfp_missing：报红文字含「.xfp」",
       result_xfp is not None and ".xfp" in result_xfp)
    ck("xfp_missing：报红文字含「不在」",
       result_xfp is not None and "不在" in result_xfp)

    # 确认 direct_lib.main 调用 0 次（编译没启动）
    xfp_calls = []
    with patch("direct_lib.main", side_effect=lambda *a, **kw: xfp_calls.append(a) or 0):
        with tempfile.TemporaryDirectory(prefix="pf_xfp_main_") as td2:
            root = Path(td2) / "rom"; root.mkdir()
            out = Path(td2) / "lib"; out.mkdir()
            rc_xfp = sb.main([str(root), str(out)])
    ck("xfp_missing：main() 返回 1（出包前报红）", rc_xfp == 1, f"rc={rc_xfp}")
    ck("xfp_missing：direct_lib.main 调用次数 0（编译未启动）",
       len(xfp_calls) == 0, f"调用了 {len(xfp_calls)} 次")

# ───────────────────────────────────────────────
# 新用例 B：libdsx 缺（开头报红）
# ───────────────────────────────────────────────
with tempfile.TemporaryDirectory(prefix="pf_dsx_") as td:
    pb = td
    paths = _make_full_prebuilt(pb)
    paths["dsx"].unlink()   # 删掉 libdsx.dylib
    _clean(pb)
    os.environ.pop("DSX_LIB", None)
    os.environ["S2A_ONPHONE_INPROC"] = "1"

    result_dsx = sb.preflight_prebuilt()
    ck("dsx_missing：preflight_prebuilt 返回非 None（报红）", result_dsx is not None)
    ck("dsx_missing：报红文字含「libdsx.dylib」",
       result_dsx is not None and "libdsx.dylib" in result_dsx)
    ck("dsx_missing：报红文字含「不在」",
       result_dsx is not None and "不在" in result_dsx)

    dsx_calls = []
    with patch("direct_lib.main", side_effect=lambda *a, **kw: dsx_calls.append(a) or 0):
        with tempfile.TemporaryDirectory(prefix="pf_dsx_main_") as td2:
            root = Path(td2) / "rom"; root.mkdir()
            out = Path(td2) / "lib"; out.mkdir()
            rc_dsx = sb.main([str(root), str(out)])
    ck("dsx_missing：main() 返回 1", rc_dsx == 1, f"rc={rc_dsx}")
    ck("dsx_missing：direct_lib.main 调用次数 0", len(dsx_calls) == 0, f"调用了 {len(dsx_calls)} 次")

# ───────────────────────────────────────────────
# 新用例 C：预检挂在段 1 之前（段 1 = phone_dsx 未被调用）
# ───────────────────────────────────────────────
# 判据：预检挂在整单第一段（phone_pack identify）开头——mismatch 时报红、解包原生库（nx_unpack）一次都没被调
#   负对照：把预检换成恒通过，同一请求就会走到 nx_unpack（证明这条判据有区分力）
# ───────────────────────────────────────────────
import pack.onphone.phone_pack as pp  # noqa: E402
sys.modules["shader_build"] = sb   # phone_pack 里按 `import shader_build` 取，和本测试打桩的是同一个模块对象


class _Red(Exception):
    pass


class _FakeD:
    Red = _Red

    @staticmethod
    def tail(p, n=1):
        return ""


class _FakeNat:
    def __init__(self):
        self.calls = 0

    def nx_unpack(self, *a, **kw):
        self.calls += 1
        return 1   # 让 identify 在「读不出内容清单」处停下，不往下跑


def _identify(td2):
    st = object.__new__(pp.Stages)
    st.D, st.nat, st.sub = _FakeD, _FakeNat(), (lambda *a: None)
    req = {"job": str(Path(td2) / "job"), "srcs": [str(Path(td2) / "src.xci")], "keys": str(Path(td2) / "prod.keys")}
    Path(req["job"]).mkdir()
    try:
        st.identify(req)
        why = None
    except _Red as e:
        why = str(e)
    return st.nat.calls, why


with tempfile.TemporaryDirectory(prefix="pf_early_") as td:
    _make_full_prebuilt(td, dg_override="0" * 64)   # 摘要不符
    _clean(td)
    os.environ["S2A_ONPHONE_INPROC"] = "1"
    with tempfile.TemporaryDirectory(prefix="pf_early_id_") as td2:
        n, why = _identify(td2)
    ck("early：identify（整单第一段）在 mismatch 时报红", why is not None and "不同源" in why, str(why)[:200])
    ck("early：identify 报红时 nx_unpack 调用 0 次（预检在任何重活之前）", n == 0, f"调用了 {n} 次")

print("【负对照开始】")
with tempfile.TemporaryDirectory(prefix="pf_neg_late_") as td:
    _make_full_prebuilt(td, dg_override="0" * 64)
    _clean(td)
    os.environ["S2A_ONPHONE_INPROC"] = "1"
    with patch.object(sb, "preflight_prebuilt", return_value=None):
        with tempfile.TemporaryDirectory(prefix="pf_neg_late_id_") as td2:
            n_neg, why_neg = _identify(td2)
    ck("负对照（去掉开头预检）：identify 走到 nx_unpack（≥1 次）", n_neg >= 1, f"调用了 {n_neg} 次；why={str(why_neg)[:120]}")
print("【负对照结束】")

# ───────────────────────────────────────────────
# 打桩：mismatch 时 direct_lib.main 不被调用
# ───────────────────────────────────────────────
with tempfile.TemporaryDirectory(prefix="pf_stub_") as td:
    pb = td
    _make_full_prebuilt(pb, dg_override="0" * 64)
    _clean(pb)
    os.environ.pop("DSX_LIB", None)
    os.environ["S2A_ONPHONE_INPROC"] = "1"

    compile_calls = []

    with patch("direct_lib.main", side_effect=lambda *a, **kw: compile_calls.append(a) or 0):
        with tempfile.TemporaryDirectory(prefix="pf_main_") as td2:
            root = Path(td2) / "rom"; root.mkdir()
            out = Path(td2) / "lib"; out.mkdir()
            rc = sb.main([str(root), str(out)])

    ck("打桩：mismatch 时 main() 返回 1（出包前报红终止）", rc == 1, f"rc={rc}")
    ck("打桩：mismatch 时 direct_lib.main 调用次数为 0（编译未启动）",
       len(compile_calls) == 0, f"调用了 {len(compile_calls)} 次")

# ───────────────────────────────────────────────
# 负对照：移除预检后 mismatch 仍让 direct_lib.main 被调用
# ───────────────────────────────────────────────
print("【负对照开始】")
with tempfile.TemporaryDirectory(prefix="pf_neg_") as td:
    pb = td
    _make_full_prebuilt(pb, dg_override="0" * 64)
    _clean(pb)
    os.environ.pop("DSX_LIB", None)
    os.environ["S2A_ONPHONE_INPROC"] = "1"

    neg_calls = []

    with patch.object(sb, "preflight_prebuilt", return_value=None):
        with patch("direct_lib.main", side_effect=lambda *a, **kw: neg_calls.append(a) or 0):
            with tempfile.TemporaryDirectory(prefix="pf_neg_main_") as td2:
                root = Path(td2) / "rom"; root.mkdir()
                out = Path(td2) / "lib"; out.mkdir()
                rc_neg = sb.main([str(root), str(out)])

    ck("负对照：去掉预检后 direct_lib.main 被调用（mismatch 没被拦）",
       len(neg_calls) > 0, f"调用了 {len(neg_calls)} 次，rc={rc_neg}")
print("【负对照结束】")

# ───────────────────────────────────────────────
# 还原 env
# ───────────────────────────────────────────────
os.environ.pop("S2A_PREBUILT_TOOLS", None)
os.environ.pop("S2A_ONPHONE_INPROC", None)
os.environ.pop("DSX_LIB", None)

print("红" if bad else "绿")
sys.exit(bad)
