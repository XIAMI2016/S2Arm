#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# 门禁手动：要一份编好的 Darling 安装前缀（.github/workflows/linux-appimage.yml 编完 Darling 后跑；本地指 S2A_DARLING_TEST_INSTALL）
"""随包 Darling 的两处守卫（launchers/linux/darling-patches/mldr-commpage-fixed.patch、sigexc-fatal-self.patch），
对一份已经编好、装在编译前缀下能直接跑的 Darling 验：

  S2A_DARLING_TEST_INSTALL=/opt/s2arm-darling python3 tests/darling_guard_test.py

1. commpage 被初始栈占住：Darwin 代码按固定地址 0x7fffffe00000 读 commpage（libsystem_malloc 起动时拿物理 CPU 数做除数）。
   旧 mldr 只给地址提示，被 Linux 初始栈占住时 commpage 悄悄落到别处，客体读到 0、整数除零。这里关掉地址随机化
   （setarch -R），用环境变量的长度把初始栈底一页一页往下推，扫过 commpage 那一页：每一档都只许正常跑完（退 7），
   或者具名报错退 71；不许除零、不许卡住，并且至少有一档真撞上了（退 71）。
2. 重来：地址被占且布局随机时 mldr 重新 exec 自己，总共最多 3 次。测试钩子 __mldr_test_commpage_busy=<n> 让前 n 次
   当作被占：1、2 次后照常跑完，3 次具名报错；重来用的环境变量不漏给客体；darling-run 直接起的和客体里再起的子进程都验。
3. 致命信号：客体收到默认动作是终止的信号要当场自己死，不能把信号发给整个进程组（darlingserver 和父进程同组），
   也不能卡在等 darlingserver 回复上。客体 sh 里起子 sh 自发 SIGFPE：子进程死于 SIGFPE（父 sh 看到 136），
   父 sh 和 darlingserver 照常跑完，跑完后会话里不剩任何进程。

S2A_DARLING_TEST_INSTALL 不设、不是 Linux、或没有 setarch 时退 75（环境未就绪）。
"""
import os
import platform
import re
import resource
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

INSTALL = os.environ.get("S2A_DARLING_TEST_INSTALL", "")
COMMPAGE = 0x7fffffe00000
PAGE = 4096
TIMEOUT = 30
NAMED = "commpage address"


def _preexec():
    os.setsid()
    soft, hard = resource.getrlimit(resource.RLIMIT_STACK)
    want = 64 << 20
    if hard != resource.RLIM_INFINITY and hard < want:
        want = hard
    resource.setrlimit(resource.RLIMIT_STACK, (want, hard))


def _session_left(sid):
    """会话 sid 里还活着的进程（pid → comm）"""
    left = {}
    for d in os.listdir("/proc"):
        if not d.isdigit():
            continue
        try:
            with open(f"/proc/{d}/stat") as f:
                stat = f.read()
            with open(f"/proc/{d}/comm") as f:
                comm = f.read().strip()
        except OSError:
            continue
        fields = stat[stat.rindex(")") + 2:].split()
        if fields[0] != "Z" and int(fields[3]) == sid:
            left[int(d)] = comm
    return left


class Run:
    def __init__(self, rc, signaled, out, hung, left):
        self.rc, self.signaled, self.out, self.hung, self.left = rc, signaled, out, hung, left

    def __repr__(self):
        return f"rc={self.rc} signaled={self.signaled} hung={self.hung} left={self.left} out={self.out[-300:]!r}"


def darling(script, env_extra=None, fixed=False):
    """在 Darling 里跑 /bin/sh -c script；fixed=True 时关地址随机化。返回 darling-run 的结局与跑完后会话里剩下的进程。"""
    home = tempfile.mkdtemp(prefix="dg_home_")
    try:
        env = {"PATH": "/usr/bin:/bin", "HOME": home, "TMPDIR": home}
        env.update(env_extra or {})
        cmd = [f"{INSTALL}/bin/darling-run", "--root", f"{INSTALL}/libexec/darling", "/bin/sh", "-c", script]
        if fixed:
            cmd = ["setarch", "-R", *cmd]
        p = subprocess.Popen(cmd, env=env, preexec_fn=_preexec, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        hung = False
        try:
            out, _ = p.communicate(timeout=TIMEOUT)
        except subprocess.TimeoutExpired:
            hung = True
            out = ""
        left = {}
        for _ in range(50):          # 进程收尾要一点时间：最多等 5 秒
            left = _session_left(p.pid)
            if not left:
                break
            time.sleep(0.1)
        if hung or left:           # 按 pid 收：会话里剩下的每一个（含组长）
            if hung:
                left = _session_left(p.pid) or left
                p.kill()
            for pid in left:
                try:
                    os.kill(pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            if hung:
                out, _ = p.communicate()
        rc = p.returncode
        return Run(rc if rc is None or rc >= 0 else None, -rc if rc is not None and rc < 0 else 0, out, hung, left)
    finally:
        shutil.rmtree(home, ignore_errors=True)


def native_stack_bottom(env):
    m = subprocess.run(["setarch", "-R", "cat", "/proc/self/maps"], env=env, preexec_fn=_preexec,
                       capture_output=True, text=True, check=True).stdout
    for line in m.splitlines():
        if line.endswith("[stack]"):
            return int(line.split("-")[0], 16)
    raise AssertionError("cat /proc/self/maps 里没有 [stack]")


def pad_env(total):
    """总长 total 字节的若干个环境变量（单个 < 128 KiB 的 MAX_ARG_STRLEN）"""
    n, rest = divmod(total, 100000)
    env = {f"S2A_DG_PAD{i}": "x" * 100000 for i in range(n)}
    env["S2A_DG_PADZ"] = "x" * rest
    return env


class CommpageTaken(unittest.TestCase):
    def test_fixed_layout_scan(self):
        """关随机化，初始栈底逐页扫过 commpage：只许退 7 / 具名退 71，至少一档撞上"""
        base = {"PATH": "/usr/bin:/bin"}
        total = 1_700_000
        for _ in range(64):     # 原生对照：找到让初始栈底刚好落在 commpage 那页的环境长度
            bottom = native_stack_bottom({**base, **pad_env(total)})
            if bottom <= COMMPAGE:
                break
            total += max(PAGE, (bottom - COMMPAGE) // 2 // PAGE * PAGE)
        else:
            self.fail("环境变量加到 %d 字节初始栈底还在 commpage 之上" % total)
        while native_stack_bottom({**base, **pad_env(total - PAGE)}) <= COMMPAGE:
            total -= PAGE
        hit = 0
        seen = []
        for k in range(-8, 9):      # 客体进程的 argv / 环境比 cat 多几百字节：前后各扫 8 页
            r = darling("exit 7", pad_env(total + k * PAGE), fixed=True)
            seen.append((k, r))
            self.assertFalse(r.hung, f"第 {k} 档卡住：{r}")
            self.assertEqual(r.left, {}, f"第 {k} 档跑完会话里还剩进程：{r}")
            self.assertIn(r.rc, (7, 71), f"第 {k} 档期望退 7 或具名退 71：{r}")
            if r.rc == 71:
                self.assertIn(NAMED, r.out, f"第 {k} 档退 71 但没有具名原因：{r}")
                self.assertIn("address randomization is off", r.out)
                hit += 1
        self.assertGreater(hit, 0, f"扫了 17 档一档都没撞上 commpage（判据失效）：{seen}")
        self.assertLess(hit, 17, f"17 档全撞上，没有对照：{seen}")


class CommpageRetry(unittest.TestCase):
    def test_retry_then_run(self):
        for n in (1, 2):
            r = darling('echo "try=${__mldr_commpage_try-unset} busy=${__mldr_test_commpage_busy-unset}"; exit 7',
                        {"__mldr_test_commpage_busy": str(n)})
            self.assertEqual((r.rc, r.hung, r.left), (7, False, {}), f"前 {n} 次被占应重来后跑完：{r}")
            self.assertIn("try=unset busy=unset", r.out, f"重来用的环境变量漏给了客体：{r}")

    def test_retry_in_guest_child(self):
        """客体里再起的子进程（metal-tt 起 applegpu-nt 那条路：Darling 自己的 execve，argv[0] 带「!原路径」）同样重来 / 具名报错"""
        r = darling('for n in 1 2 3; do __mldr_test_commpage_busy=$n /bin/sh -c "exit 7"; echo "n=$n child=$?"; done; exit 5')
        self.assertEqual((r.rc, r.hung, r.left), (5, False, {}), f"父 sh 应照常跑完：{r}")
        for want in ("n=1 child=7", "n=2 child=7", "n=3 child=71"):
            self.assertIn(want, r.out, f"子进程期望 {want}：{r}")
        self.assertRegex(r.out, re.escape(NAMED) + r".*after 3 attempt\(s\)")

    def test_give_up_named(self):
        r = darling("exit 7", {"__mldr_test_commpage_busy": "3"})
        self.assertEqual((r.rc, r.hung, r.left), (71, False, {}), f"3 次都被占应具名退 71：{r}")
        self.assertRegex(r.out, re.escape(NAMED) + r".*after 3 attempt\(s\)")


class FatalSignal(unittest.TestCase):
    def test_fpe_kills_only_self(self):
        r = darling('sh -c "kill -FPE \\$\\$; sleep 5"; echo "child=$?"; exit 7')
        self.assertFalse(r.hung, f"卡住：{r}")
        self.assertEqual(r.left, {}, f"跑完会话里还剩进程（孤儿）：{r}")
        self.assertEqual(r.signaled, 0, f"darling-run / darlingserver 被信号打死（信号发给了整个进程组）：{r}")
        self.assertIn("child=136", r.out, f"子进程应死于 SIGFPE（128+8）：{r}")
        self.assertEqual(r.rc, 7, f"父 sh 应照常跑完退 7：{r}")


if __name__ == "__main__":
    if platform.system() != "Linux" or not INSTALL or not shutil.which("setarch"):
        print("跳过：要 Linux + setarch + S2A_DARLING_TEST_INSTALL（编好的 Darling 安装前缀）")
        sys.exit(75)
    if not os.access(f"{INSTALL}/bin/darling-run", os.X_OK):
        print(f"S2A_DARLING_TEST_INSTALL={INSTALL} 下没有 bin/darling-run")
        sys.exit(1)
    unittest.main(verbosity=2)
