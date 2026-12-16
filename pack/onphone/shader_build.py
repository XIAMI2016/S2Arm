#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""手机出包「着色器出库与预编」段（宿主段号 S2A_OPP_SHADER_BUILD）的进程内编排。

一段里做两件事（设计页 12-08 的 ②③⑤⑥ + ⑦⑧）：
  出库：驱动 graphics/tools/direct/direct_lib.py 的同一套流程（合并抽取 → 配对表 / 变体请求表 → 翻译编译调度 → 库容器 → 收表 → 换进输出目录）。
        手机上不能起子进程，direct_lib.py 的三处子进程调用点（起进程、拷贝、后台删）换成：
          起进程 = 本文件按命令分派——Python 脚本走 inproc.run_py（同一脚本、同一参数、同一退出码），
                   dsh_batch build 走原生入口 s2a_dsh_build_main（翻译与调度在 NativeAOT 里，Metal 编译回调进 App）；
          拷贝 = APFS clonefile（不支持就普通拷贝）；后台删 = 后台线程删。
        出库逻辑本身一行不抄：direct_lib.Lib.main() 原样跑，产出的表与 Mac 同流程逐字节相同（库字节与归档字节除外）。
  预编：按 base_pipelines.py 同一描述（拉取顶点 + 片元、8 附件 Unspec、无顶点描述、采样 1、alpha 关、拓扑未指定）
        逐对建基础管线归档，再出首查预热对——Metal 4 建管线要库源码，不能从库字节载入，所以出库时 dsh 把每份 iOS 库的 MSL
        按库字节 sha256 存一份（<存件目录>/<sha256>.metal，见 ios/onphone_pack_shader.h 的 s2a_onphone_shader_capture_msl）；
        这一段从库容器读出顶点（拉取库段）与片元（库段，常是整段批库）的字节、算 sha256 取回同一份源码，函数名照 plan 给的（已含 fn_prefix）。

D 路（私有 serializeToURL:error:）不可用：出包前探测一次，失效就按设计页 §4 走「运行时现编空直连库」——库段不写、其余照出、
打具名日志 onphonePack.shader.dFallback（触发点 / 键数 / 首个报错原文）、退出码 0，不挡出包；管线段不受影响（C 路独立）。

用法（Mac 上可整段跑，手机上是 phone_pack.py 的一个段）：
  shader_build.py <产物根> <输出目录> [--dsh host|库路径] [--shader host|库路径] [--osv N] [--work DIR]
  退出码 0 = 出成（含 D 失效兜底）；1 = 基础设施出错；3 = 内容缺口（同 direct_lib.py）。
"""
from __future__ import annotations

import ctypes
import hashlib
import json
import os
import platform
import shutil
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
R = HERE.parent.parent
sys.path.insert(0, str(R))
sys.path.insert(0, str(R / "graphics" / "tools" / "direct"))

from pack.onphone import inproc  # noqa: E402

import direct_lib  # noqa: E402
import base_pipelines as bp  # noqa: E402

T0 = time.monotonic()

# 进度（宿主经 ctypes 给的两把钩子；Mac 上没有，空操作）
_SUB = []
_FRAC = []


def _hooks():
    if not _SUB:
        try:
            host = ctypes.CDLL(None)
            s = host.s2a_onphone_pack_py_sub
            s.argtypes = [ctypes.c_char_p, ctypes.c_double, ctypes.c_double]
            f = host.s2a_onphone_pack_py_frac
            f.argtypes = [ctypes.c_double]
            _SUB.append(s)
            _FRAC.append(f)
        except (OSError, AttributeError):
            _SUB.append(None)
            _FRAC.append(None)
    return _SUB[0], _FRAC[0]


def sub(label, lo, hi):
    print(f"[{time.strftime('%T')}]   · {label}", flush=True)
    s, _ = _hooks()
    if s:
        s(label.encode(), lo, hi)


def frac(f):
    _, x = _hooks()
    if x:
        x(f)


def say(msg):
    print(f"[着色器出库] {msg}", flush=True)


def fail_detail(log_path):
    """出库失败的原因原文（12-12）：本段输出（手机上 = driver / phone_pack 给 inproc.run_py 的 stdout 文件 logs/shader_build.log，direct_lib 的报红行、
    dsh 异常行都在里面）与本段工作日志里最后一条报红行，接在「出库失败，退出码 N」后面——这一句就是段失败原因，进宿主日志、完成页与诊断包；
    原先只有退出码，玩家和我们都看不到为什么。找不到报红行 = 不加；读不了 = 不加"""
    lines = []
    for p in (getattr(sys.stdout, "name", None), log_path):
        if not isinstance(p, str) or not os.path.isfile(p):
            continue
        try:
            sys.stdout.flush()
            lines += [l.strip() for l in Path(p).read_text(encoding="utf-8", errors="replace").splitlines() if l.strip()]
        except OSError:
            pass
    red = [l for l in lines if (l.startswith("🔴") or "[RED]" in l or "【红】" in l or "🔴" in l) and "出库失败，退出码" not in l]
    return f"：{red[-1][:600]}" if red else ""


def dfall(trigger, keys, err, log_path=""):
    line = f"[onphonePack.shader.dFallback] 触发点={trigger} 键数={keys} 首个报错={str(err).replace(chr(10), ' ')[:300]}"
    print(line, flush=True)
    try:
        host = ctypes.CDLL(None)
        fn = host.s2a_onphone_shader_dfallback          # App 里链进本进程就有；Mac 上没有，只留文件那行
        fn.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p]
        fn(trigger.encode(), int(keys), str(err).encode())
    except (OSError, AttributeError):
        pass
    if log_path:
        try:
            with open(log_path, "a", encoding="utf-8") as f:
                f.write(line + "\n")
        except OSError:
            pass


# ---- 原生库封装 ----
class Dsh:
    """dsh 的 C 入口（s2a_dsh_build_main：与 dsh_batch build 同参数面，argv 同 dsh_batch.py 的 sys.argv[1:]）。
    s2a_dsh_check 给 D 路能力：它在 Metal 侧实现里（ios/onphone_pack_shader.m；手机上是 App 本身，Mac 上是全局加载的那份），不在 dsh 库，按全局符号取；
    s2a_dsh_set_metal_cb 把 App 的 Metal 编译回调接进去。"""

    def __init__(self, where):
        self.lib = ctypes.CDLL(None) if where == "host" else ctypes.CDLL(where)
        if not hasattr(self.lib, "s2a_dsh_build_main"):
            raise RuntimeError(f"{where} 里没有 s2a_dsh_build_main（dsh 的 NativeAOT 入口还没链进来）")
        self.lib.s2a_dsh_build_main.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p), ctypes.c_char_p, ctypes.c_char_p]
        self.lib.s2a_dsh_build_main.restype = ctypes.c_int
        self._ident()
        self._wire_metal_cb()

    def _ident(self):
        """金属编译器的实际身份（dshb-d 1 / <RID>）放进环境：出库前核工具（dmsh_chain.py --build-env）拿它当 metal_macosx / metal_iphoneos 的实际值——
        设备上没有 xcrun 可问。取不到就不设，那边照现有逻辑报 missing 点名"""
        try:
            fn = self.lib.s2a_dsh_metal_ident
            fn.argtypes = [ctypes.c_char_p, ctypes.c_int]
            fn.restype = ctypes.c_int
            b = ctypes.create_string_buffer(256)
            if fn(b, len(b)) > 0:
                os.environ["S2A_METAL_IDENT"] = b.value.decode("utf-8", "replace")
        except (OSError, AttributeError):
            pass

    def _wire_metal_cb(self):
        """App 里同时有 dsh 的注册口与 Metal 编译实现，就接上；Mac 上（stub 走子进程）没有，跳过"""
        try:
            host = ctypes.CDLL(None)
            get = host.s2a_onphone_shader_compile_cb_get
            get.restype = ctypes.c_void_p
            host.s2a_dsh_set_metal_cb.argtypes = [ctypes.c_void_p]
            host.s2a_dsh_set_metal_cb(ctypes.c_void_p(get()))
        except (OSError, AttributeError):
            return

    def check(self, probe):
        fn = ctypes.CDLL(None).s2a_dsh_check   # 取不到抛 AttributeError：build_lib 接住按 D 路不可用兜底（具名日志），不在初始化时崩
        fn.argtypes = [ctypes.c_char_p]
        fn.restype = ctypes.c_int
        return fn(str(probe).encode())

    def build(self, args, log, err):
        b = [str(a).encode() for a in args]
        arr = (ctypes.c_char_p * len(b))(*b) if b else None
        return self.lib.s2a_dsh_build_main(len(b), arr, str(log).encode(), str(err).encode())


class Shader:
    """App 内的 Metal 侧实现（ios/onphone_pack_shader.m）：基础管线归档 + 预热对"""
    __slots__ = ("lib",)

    def __init__(self, where):
        self.lib = ctypes.CDLL(None) if where == "host" else ctypes.CDLL(where)
        c = ctypes.c_char_p
        n = ctypes.c_size_t
        self.lib.s2a_onphone_build_base_pipeline.argtypes = [c, c, c, n, c, n, c, c, c, c, n, c, n]
        self.lib.s2a_onphone_build_base_pipeline.restype = ctypes.c_int
        self.lib.s2a_onphone_build_warm_pair.argtypes = [c, c, n]
        self.lib.s2a_onphone_build_warm_pair.restype = ctypes.c_int

    def capture(self, d):
        """设源码存件目录 d：dsh 出库时把每份 iOS 库的 MSL 存成 d/<sha256(库字节)>.metal（Metal 4 建管线只能从源码来）；None = 关掉"""
        try:
            fn = self.lib.s2a_onphone_shader_capture_msl
        except AttributeError:
            return False
        fn.argtypes = [ctypes.c_char_p]
        fn(None if d is None else str(d).encode())
        return True

    def pair(self, vs_key, fs_key, vs_src, fs_src, pull_entry, fs_entry, out_dir):
        e = ctypes.create_string_buffer(1024)
        name = ctypes.create_string_buffer(256)
        args = [x.encode() if isinstance(x, str) else x for x in (vs_key, fs_key, vs_src, len(vs_src), fs_src, len(fs_src), pull_entry, fs_entry, out_dir, name, len(name), e, len(e))]
        rc = self.lib.s2a_onphone_build_base_pipeline(*args)
        return rc, (name.value.decode() if rc == 0 else ""), e.value.decode(errors="replace")

    def pair_end(self):
        """放掉片元库缓存（s2a_onphone_build_base_pipeline 按片元源码单槽缓存）"""
        self.lib.s2a_onphone_build_base_pipeline_end()

    def warm(self, out_dir):
        e = ctypes.create_string_buffer(1024)
        rc = self.lib.s2a_onphone_build_warm_pair(str(out_dir).encode(), e, len(e))
        return rc, e.value.decode(errors="replace")


# ---- 进程内跑命令行 ----
class Runner:
    """direct_lib.run / copy_tree / copy_file / rm_bg 的进程内替身；命令面与 Mac 完全一致，只换执行方式"""

    def __init__(self, dsh, work):
        self.dsh = dsh
        self.work = Path(work)
        self.d_fail = ""      # 非空 = D 路不可用（出包前探测到的原因）
        self.dsx_hit = False  # 真的带着 --dsx 进了 dsh 原生出库（段结论行「到达 dsx」，driver.shader_build_summary 读 stats.json）
        self.code_seq = 0

    # -- 起进程 --
    def __call__(self, cmd, log=None, mode="w", env=None, cwd=None, capture=False, err=None):
        cmd = [str(c) for c in cmd]
        if any(os.path.basename(c) == "nostall.py" for c in cmd) and "--" in cmd:   # 无进展看门狗只是 Mac 的起进程外套
            cmd = cmd[cmd.index("--") + 1:]
        direct_lib.run.err = ""
        try:
            if len(cmd) >= 2 and os.path.basename(cmd[1]) == "dsh_batch.py":
                return self._dsh(cmd[2:], log, env, capture)
            if len(cmd) >= 3 and cmd[1] == "-c":
                return self._code(cmd[2], log, capture, env, cwd)
            if len(cmd) >= 2 and cmd[1].endswith(".py"):
                return self._py(cmd[1], cmd[2:], log, capture, env, cwd, err)
            raise RuntimeError(f"手机出包不该起原生进程：{cmd[0]} {' '.join(cmd[1:])[:160]}")
        finally:
            pass

    def _py(self, script, args, log, capture, env, cwd, err=None):
        """同 run()：给了 log 就标准输出与错误都进它；capture 取标准输出、标准错误照转（给了 err 就再留一份到那里）"""
        if log is not None:
            self._seq()
            return inproc.run_py(script, args, stdout=log, stderr="stdout", env=env, cwd=cwd)[0]
        rc, text = inproc.run_py(script, args, stderr=err or None, env=env, cwd=cwd)
        if capture:
            return rc, text.replace("\r\n", "\n").rstrip("\n")
        sys.stdout.write(text)
        sys.stdout.flush()
        return rc

    def _code(self, code, log, capture, env, cwd):
        """同 python -c：片段写成临时脚本再按脚本跑（inproc.run_py 的语义）；
        搜索路径按 -c 的规矩补当前目录（子片段里有 import 同目录模块的，如 dmsh_chain / spvc_inproc）"""
        self._seq()
        p = self.work / f"_c{self.code_seq}.py"
        add = str(Path(cwd) if cwd else Path.cwd())
        p.write_text(f"import sys; sys.path.insert(0, {add!r})\n" + code, encoding="utf-8")
        try:
            return self._py(str(p), [], log, capture, env, cwd)
        finally:
            try:
                p.unlink()
            except OSError:
                pass

    def _seq(self):
        self.code_seq += 1

    def _dsh(self, args, log, env, capture=False):
        """dsh_batch build → 原生入口。--no-mac 固定（手机只编 iOS 库）；D 路不可用就当场抛，direct_lib 接住走空直连库"""
        if self.d_fail and (not args or args[0] != "--metal-probe"):
            raise direct_lib.MetalUnavailable(self.d_fail)   # 试编（--metal-probe）照常放过去：D 死了也还要把表出完，兜底在后面
        if self.d_fail:
            return (0, "") if capture else 0   # D 路不可用：没有可试编的东西（编译一律走回调），直接算过
        args = [a for a in args]
        if "--no-mac" not in args:
            args.append("--no-mac")
        log = log or str(self.work / "build.log")
        # 错误流与标准输出写同一份（12-12：原先单写 build.err，没人读——出库抛异常（「[RED] 直连出库出错：…」整份原文）只进了这份，
        #   direct_lib 报红读的是 log 末尾，玩家 / 宿主日志只剩「出库失败，退出码 1」，作业目录一删原文就没了）。DshApi.BuildMain 同路径共用一个写入器
        err = log
        saved = {k: os.environ.get(k) for k in (env or {})}
        try:
            for k, v in (env or {}).items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = str(v)
            Path(err).parent.mkdir(parents=True, exist_ok=True)
            argv = list(args)   # 照 direct_lib 给的原样：build 子命令 / 试编（--metal-probe）都在里面
            with open(log, "w", encoding="utf-8") as lf:
                lf.write(f"[着色器出库] dsh 原生入口：{' '.join(argv)[:400]}\n")
                lf.flush()
                rc = self.dsh.build(argv, log, err)
            if "--dsx" in argv:
                self.dsx_hit = True
            try:
                tail = Path(log).read_text(encoding="utf-8", errors="replace")
            except OSError:
                tail = ""
            if "D 失效" in tail:   # dsh 自己判出 D 路失效（回调返回 2 / 读回失败）：按设计页 §4 兜底
                raise direct_lib.MetalUnavailable(_d_reason(tail))
            return (rc, tail.rstrip("\n")) if capture else rc   # 同 run()：capture 取标准输出（这里就是日志全文），否则只给退出码
        finally:
            for k, v in saved.items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v

    # -- 拷贝 / 后台删 --
    @staticmethod
    def clone(a, b):
        a, b = str(a), str(b)
        if os.path.isdir(a):
            shutil.copytree(a, b, dirs_exist_ok=True)
            return
        Path(b).parent.mkdir(parents=True, exist_ok=True)
        try:
            libc = ctypes.CDLL(None, use_errno=True)
            if getattr(libc, "clonefile", None) and libc.clonefile(os.fsencode(a), os.fsencode(b), 0) == 0:
                return
        except OSError:
            pass
        shutil.copyfile(a, b)

    @staticmethod
    def rm_bg(p):
        threading.Thread(target=lambda: shutil.rmtree(p, ignore_errors=True), daemon=True).start()


def _d_reason(text):
    for l in reversed(text.splitlines()):
        if "D 失效" in l:
            return l.split("：", 1)[-1][:300]
    return "dsh 报 D 路失效"


# ---- 出库 ----
def build_lib(root, out, runner, log_path):
    probe = Path(runner.work) / "d_probe.metallib"
    runner.d_fail = ""
    if runner.dsh is None:
        runner.d_fail = "没有 dsh 入口"
    else:
        try:
            ok = runner.dsh.check(probe)
        except Exception as e:   # noqa: BLE001 —— 探测本身出错也按不可用算（不让出包停在探测上）
            ok = 0
            runner.d_fail = f"s2a_dsh_check 出错：{type(e).__name__}: {e}"
        if not ok and not runner.d_fail:
            runner.d_fail = "s2a_dsh_check 不通过（serializeToURL:error: 不可用或探针写不出）"
        if runner.d_fail:
            dfall("check", 0, runner.d_fail, log_path)
    if runner.d_fail:
        say(f"🟡 D 路不可用：{runner.d_fail}；库段不写，走运行时现编空直连库（不挡出包）")
    else:
        say("D 路可用")
    direct_lib.RUN_IMPL = runner
    direct_lib.CLONE = runner.clone
    direct_lib.BG_RM = runner.rm_bg
    return direct_lib.main([str(root), str(out)])


def need_gpu(on):
    """声明接下来这一步要不要 GPU（宿主 ios/onphone_pack.m s2a_onphone_pack_py_gpu）；要时随即过一次检查点（inproc.CHECK：在后台就停着等回前台，取消抛异常）。
    Mac / 旧宿主没有这个入口：空操作"""
    try:
        fn = ctypes.CDLL(None).s2a_onphone_pack_py_gpu
    except AttributeError:
        return
    fn.argtypes = [ctypes.c_int]
    fn(1 if on else 0)
    chk = getattr(sys.modules.get("inproc"), "CHECK", None)
    if on and chk:
        chk()


# ---- 预编：基础管线 + 首查预热对 ----
def build_pipelines(out, osv, shader, log_path, capture_dir):
    direct = Path(out)
    pdir = direct / f"pipelines.ios{osv}"
    pdir.mkdir(parents=True, exist_ok=True)
    jobs, src = [], {}
    try:   # 空直连库（D 失效兜底）那份容器是最小形态，读法对不上：照旧出预热对，逐对基础管线跳过
        lib = bp.container(direct)
        pairs, src = bp.read_pairs(direct)
        jobs, left = bp.plan(lib, pairs)
        skip = "、".join(f"{k} {n}" for k, n in left.items() if n) or "无"
        say(f"基础管线：着色器对 {len(pairs)} 对（{'、'.join(f'{k} {n}' for k, n in src.items())}；跳过：{skip}）")
    except (SystemExit, ValueError, OSError, KeyError) as e:
        say(f"🟡 库容器读不出（{str(e)[:160]}）：逐对基础管线不出，只出首查预热对")
    cap = Path(capture_dir) if capture_dir else None
    sha = {}   # 库段位置 → sha256（批库一段被上百个键共用：同一段只读一次、只算一次）

    def seg(k, kind):
        loc = lib.records[int(k, 16), kind][1:]
        if loc not in sha:
            sha[loc] = hashlib.sha256(lib.read(int(k, 16), kind)).hexdigest()
        return sha[loc]
    rows = sorted(((seg(f, bp.K_B), seg(v, bp.K_BP), v, f, entry, fname) for v, f, entry, fname in jobs), key=lambda r: (r[0], r[1]))   # 片元库段在外、段内按顶点库段：片元单槽每段编一次，顶点 LRU 连着命中（ios/onphone_pack_shader.m 顶点库缓存注释）
    # 逐对基础管线不在出包里编：清单 + 要用的 MSL 源码写进 <pdir>/.bg/，随资源包装进游戏库，
    #   装完由 App 后台逐对编（ios/onphone_pack_shader.m s2a_onphone_pipelines_bg_run：已有输出跳过、可续，种子里的对先编）。
    #   缺源码的对不进清单，计数报出（设备照旧首遇后台现建）
    bg = pdir / ".bg"
    shutil.rmtree(bg, ignore_errors=True)
    (bg / "src").mkdir(parents=True)
    nosrc, plan, lack_n = set(), [], 0
    for fh, vh, v, f, entry, fname in rows:
        lack = [h for h in (vh, fh) if cap is None or not (cap / f"{h}.metal").is_file()]
        if lack:
            lack_n += 1
            nosrc.update(lack)
            continue
        plan.append((v, f, entry, fname, vh, fh))
    for h in sorted({r[4] for r in plan} | {r[5] for r in plan}):
        shutil.move(str(cap / f"{h}.metal"), str(bg / "src" / f"{h}.metal"))
    tmp = bg / "plan.tsv.tmp"
    tmp.write_text("# 顶点键\t片元键\t拉取入口\t片元入口\t顶点源码 sha256\t片元源码 sha256（ios/onphone_pack_shader.m s2a_onphone_pipelines_bg_run 读）\n"
                   + "".join("\t".join(r) + "\n" for r in plan), encoding="utf-8")
    tmp.rename(bg / "plan.tsv")
    if nosrc:
        say(f"🟡 库段字节没有对应源码：{lack_n} 对、涉及 {len(nosrc)} 段库（首段 sha256 {sorted(nosrc)[0]}）——"
            "源码存件只在 dsh 每返回一份库时写，老缓存条目（入仓时还不带源码）经批成员索引取用的批库没有源码")
    if not plan:
        shutil.rmtree(bg, ignore_errors=True)
    src_mb = sum(f.stat().st_size for f in (bg / "src").glob("*.metal")) / 1048576 if plan else 0
    # 首查预热对（设备开局把它付掉）
    need_gpu(True)   # 首查预热要建管线：iPhone 后台不能往 GPU 交活，宿主在后台就停在检查点等回前台（段 7 其余部分后台照跑）
    try:
        wrc, werr = shader.warm(str(pdir))
    finally:
        need_gpu(False)
    if wrc != 0:
        say(f"🟡 首查预热对没出成：{werr[:200]}")
    say(f"基础管线装完后台编：清单 {len(plan)}/{len(jobs)} 对（缺源码 {lack_n}），源码 {src_mb:.1f} MB → {pdir.name}/.bg；首查预热对 {'1 份' if wrc == 0 else '没出'}")
    return len(plan), len(jobs), src


def phone_dsx():
    """直连翻译库 libdsx（出库 --dsx，direct_lib.py 读 DSX_LIB）：同 pack/stage_direct.sh 的内置工具口径——调用方给了 DSX_LIB 就用给的，
    否则取 <S2A_PREBUILT_TOOLS>/dsx/libdsx.dylib（手机上是暂存 pack/onphone/stage_ios.sh 用同一份 graphics/dsx 源码编的 iOS 真机切片）。
    身份由出库程序按 --dsx 那份算（graphics/tools/direct/dsh/batch/Store.cs ToolLib.Fp，进 Build.cs 工具指纹），与 Mac / 启动器同一算法。
    → None 已就位；取不到 → 点名的报红文字（不退回 direct_lib.py 的缺省 <仓库>/build/dsx/libdsx.dylib：App 里没有这份，开发机上则是 Mac 库）"""
    if os.environ.get("DSX_LIB"):
        return None
    pb = os.environ.get("S2A_PREBUILT_TOOLS")
    p = os.path.join(pb, "dsx", "libdsx.dylib") if pb else None
    if p and os.path.isfile(p):
        os.environ["DSX_LIB"] = p
        return None
    return (f"手机出包：直连翻译库 libdsx 取不到（{p or 'S2A_PREBUILT_TOOLS 未设'}{' 不在' if p else ''}）："
            "暂存要用 pack/onphone/stage_ios.sh 把 iOS 切片编进 prebuilt/dsx/libdsx.dylib，或由调用方给 DSX_LIB")


def prebuilt_env():
    """手机（App 内出包）口径的预编件环境：工具身份全取随件记录（S2A_ONPHONE_INPROC），预编件目录 = App 里随仓库子集带的 prebuilt/；
    调用方已指定就不改。整单开头的预检（phone_pack identify / driver main）与本段 main 用同一份设定。"""
    os.environ.setdefault("S2A_ONPHONE_INPROC", "1")
    if (R / "prebuilt").is_dir():
        os.environ.setdefault("S2A_PREBUILT_TOOLS", str(R / "prebuilt"))


def preflight_prebuilt():
    """出包开头的预编件同源核对，在任何重活（翻译、编库）之前调用。
    S2A_PREBUILT_TOOLS 未设时直接通过（Mac 源码树路径，不核预编件）。
    核的件及顺序：
      1. dsh_batch .src_digest——不在/不符时立即报（根本原因是整个预编目录需要重暂存）；
      2. dsh_batch .xfp 在不在；
      3. libdsx.dylib 在不在（phone_dsx 核的那份）；
      4. spvc .src_digest 在不在 / 是否不同源；
      5. libspvc_cli.dylib 在不在。
    第 1 步报红直接返回；第 2–5 步全部检完，所有问题一次性报出，「不在」与「不符」按件具名。
    结果缓存在 dsh_batch._CHECK_CACHE，后续 prebuilt() / prebuilt_xfp() 读同一份，不重算。
    返回 None 表示通过；返回报红文字表示失败（调用方 say + return 1）。
    """
    sys.path.insert(0, str(R / "translator"))
    import dsh_batch, spvc_inproc
    pb = os.environ.get('S2A_PREBUILT_TOOLS')
    if not pb:
        return None   # Mac 源码树路径，不核预编件
    c = dsh_batch.check_prebuilt_digest()
    if not c['ok']:
        pb_dir = c['prebuilt_dir'] or (pb + '/dsh_batch')
        if c['kind'] == 'missing':
            return (f"手机出包预检失败：dsh_batch .src_digest 不在（{pb_dir}/.src_digest）——"
                    f"S2A_PREBUILT_TOOLS={pb} 目录里没有摘要记录，"
                    f"本树摘要 {(c['computed'] or '')[:16]}…；"
                    "请用本树源码重出壳 / 重暂存（pack/onphone/stage_ios.sh）")
        return (f"手机出包预检失败：dsh_batch 预编件与本树源码不同源——"
                f"S2A_PREBUILT_TOOLS={pb}，"
                f"记录摘要 {(c['recorded'] or '')[:16]}… ≠ 本树摘要 {(c['computed'] or '')[:16]}…；"
                "请用本树源码重出壳 / 重暂存（pack/onphone/stage_ios.sh）")
    # dsh_batch .src_digest 通过，接着核其余件
    errs = []
    pb_dir = c['prebuilt_dir']
    # dsh_batch .xfp
    xfp_path = os.path.join(pb_dir, '.xfp') if pb_dir else None
    if not xfp_path or not os.path.isfile(xfp_path):
        errs.append(f"dsh_batch .xfp 不在（{xfp_path}）")
    # libdsx.dylib
    dsx_path = os.path.join(pb, 'dsx', 'libdsx.dylib')
    if not os.path.isfile(dsx_path):
        errs.append(f"libdsx.dylib 不在（{dsx_path}）")
    # spvc .src_digest
    spvc_dir = os.path.join(pb, 'spvc')
    spvc_stamp = os.path.join(spvc_dir, '.src_digest')
    spvc_lib = os.path.join(spvc_dir, 'libspvc_cli.dylib')
    try:
        recorded_spvc = open(spvc_stamp).read().strip()
    except OSError:
        errs.append(f"spvc .src_digest 不在（{spvc_stamp}）")
        recorded_spvc = None
    if recorded_spvc is not None:
        expected_spvc = spvc_inproc.prebuilt_id()
        if recorded_spvc != expected_spvc:
            errs.append(f"spvc 预编件与本树源码不同源（记录 {recorded_spvc[:16]}… ≠ 本树 {expected_spvc[:16]}…）")
    # libspvc_cli.dylib
    if not os.path.isfile(spvc_lib):
        errs.append(f"libspvc_cli.dylib 不在（{spvc_lib}）")
    if not errs:
        return None
    return (f"手机出包预检失败：{'；'.join(errs)}——"
            f"S2A_PREBUILT_TOOLS={pb}，请用本树源码重出壳 / 重暂存（pack/onphone/stage_ios.sh）")


def main(argv):
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("root")
    ap.add_argument("out")
    ap.add_argument("--dsh", default=None, help="host = App 里链进来的 dsh 入口；否则是库路径（Mac 测试用 stub）")
    ap.add_argument("--shader", default="host", help="host = App 里链进来的 Metal 侧实现；否则是库路径")
    ap.add_argument("--osv", type=int, default=None, help="pipelines.ios<版本> 的版本号；缺省取本机系统大版本")
    ap.add_argument("--work", default=None, help="临时目录（缺省在输出目录旁边）")
    ap.add_argument("--no-pipelines", action="store_true")
    a = ap.parse_args(argv)

    out = Path(a.out)
    work = Path(a.work) if a.work else out.parent / (out.name + ".shaderbuild")
    work.mkdir(parents=True, exist_ok=True)
    log_path = str(work / "shader_build.log")
    stats = work / "stats.json"   # 段结论（driver.shader_build_summary）：上一次的先删，免得续跑读到旧数
    stats.unlink(missing_ok=True)
    os.environ.setdefault("S2A_DIRECT_TARGETS", "ios")
    # 手机（App 内出包）口径：工具身份全取随件记录（translator/dmsh_chain.py tools_now 的 S2A_ONPHONE_INPROC 支），不起 dotnet / which / xcrun。
    #   预编件记录目录 = App 里随仓库子集带的 prebuilt/（出壳 / 暂存时写好 dsh_batch/.src_digest、.xfp 与 spvc/）；调用方已指定就不改
    prebuilt_env()
    # ── 预编件同源预检：整单开头已核过一次（phone_pack identify / driver main），结果按目录缓存；
    #   这里再调一次是给「App 被杀后从本段续跑」那条路（续跑不经过开头），判断仍只在 preflight_prebuilt 一处 ──
    why_pre = preflight_prebuilt()
    if why_pre:
        say(f"🔴 {why_pre}")
        return 1
    why = phone_dsx()
    if why:
        say(f"🔴 {why}")
        return 1

    dsh = Dsh(a.dsh) if a.dsh else None
    runner = Runner(dsh, work)
    runner.dsh = dsh

    shader = None
    try:
        shader = Shader(a.shader)
    except (OSError, AttributeError) as e:
        if a.shader != "host":
            raise
        say(f"🟡 本进程里没有 Metal 侧实现（{e}）：管线段不出，只出库")

    cap = work / "msl"
    if shader is not None:
        shutil.rmtree(cap, ignore_errors=True)
        cap.mkdir(parents=True, exist_ok=True)
        if not shader.capture(cap):   # 存件目录交给 Metal 侧实现记着，dsh 出库开头从那里取（pack/onphone/nx_unpack_lib/DshApi.cs）
            say("🟡 这份 Metal 侧实现没有源码存件口：基础管线只能出预热对（设备首遇照旧后台现建）")
            cap = None

    rc = build_lib(a.root, a.out, runner, log_path)
    if rc != 0:
        say(f"🔴 出库失败，退出码 {rc}{fail_detail(log_path)}")
        return rc
    base_ok, base_n, why0, src = 0, 0, "", {}
    if shader is not None and not a.no_pipelines:
        sub("基础管线归档", 0.99, 1.0)   # 段内最后 1%：出库那 99% 由宿主按各计数器的时间占比折（ios/onphone_verdict.m s2a_opp_s7_frac）
        osv = a.osv if a.osv else _osv()
        base_ok, base_n, src = build_pipelines(a.out, osv, shader, log_path, cap)   # base_ok = 进装完后台编清单的对数；src：对的来源计数（含跳过的覆盖对）
        if not base_n:
            why0 = "库容器里没有可出的基础管线着色器对（见 shader_build.log「基础管线」行）"
        elif not base_ok:
            why0 = "基础管线一对也没进后台编清单：全部缺源码（见 shader_build.log「库段字节没有对应源码」行）"
        if cap is not None:
            shutil.rmtree(cap, ignore_errors=True)   # 源码存件是这一段的临时品
    else:
        why0 = "本进程里没有 Metal 侧实现，管线段不出" if shader is None else "调用方给了 --no-pipelines"
    stats.write_text(json.dumps({"base_ok": base_ok, "base_n": base_n, "dsx": runner.dsx_hit, "why0": why0,
                                 "cover": src.get("覆盖对（单阶段程序，不出）", 0), "seed": src.get("只在种子", 0) + src.get("两边都有", 0)}, ensure_ascii=False), encoding="utf-8")
    say(f"完成，用时 {time.monotonic() - T0:.1f} 秒")
    return 0


def _osv():
    """本机系统大版本（pipelines.ios<版本> 的目录名：设备按自己的大版本取）。
    Mac 上取 platform.mac_ver；手机上 mac_ver 给的可能是内核版本，改问 NSProcessInfo 的 operatingSystemVersionString"""
    try:
        v = int((platform.mac_ver()[0] or "0").split(".")[0])
    except (ValueError, IndexError):
        v = 0
    if v >= 20:   # Darwin 20 起 mac_ver 与 iOS 大版本基本同步；手机上取到 0 / 异常小的值时下面再问一遍
        return v
    try:
        import re
        objc = ctypes.CDLL("/usr/lib/libobjc.A.dylib")
        objc.objc_getClass.restype = ctypes.c_void_p
        objc.objc_getClass.argtypes = [ctypes.c_char_p]
        objc.sel_registerName.restype = ctypes.c_void_p
        objc.sel_registerName.argtypes = [ctypes.c_char_p]
        send = objc.objc_msgSend
        send.restype = ctypes.c_void_p
        send.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        cls = objc.objc_getClass(b"NSProcessInfo")
        pi = send(cls, objc.sel_registerName(b"processInfo"))
        st = send(pi, objc.sel_registerName(b"operatingSystemVersionString"))
        u8 = objc.objc_msgSend
        u8.restype = ctypes.c_char_p
        u8.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        txt = (u8(st, objc.sel_registerName(b"UTF8String")) or b"").decode(errors="replace")
        m = re.search(r"(\d+)\.", txt)
        return int(m.group(1)) if m else v
    except (OSError, AttributeError, ValueError):
        return v


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
