#!/usr/bin/env python3
"""手机出包暂存的两道闸（12-08：暂存半途失败仍出了 67 个文件的残壳并报绿；换了抽取库的壳与旧壳同号）。夹具现造小文件，不要 Xcode、不含游戏数据。
① 负对照：stage_ios.sh 造一次失败（改写器库给一个不是 iOS 切片的文本文件）→ 退出非 0、<暂存目录> 不存在、也不留 <暂存目录>.part.* 残目录
② shell_build.sh 带 S2A_ONPHONE_STAGE 指向没走完的暂存（缺 .stage_ok）→ 退出 1、报【红】、不建壳目录（这一步在 make 之前，不要 Xcode）
③ stage_key：期望按「相对路径 \\0 内容 SHA-256」（链接记目标）排序后取 SHA-256 前 16 位，本文件另算；同内容两份同号；改 1 个字节、多 1 个文件、改链接目标都变号；
   .stage_ok 本身不进指纹；缺 .stage_ok → ShellError
④ 壳编号：S2A_ONPHONE_STAGE 指向内容不同的两份暂存 → current_id 不同；不设 → 与原先算法相同（只按输入表）
用法：python3 tests/test_onphone_stage_guard.py
"""
import hashlib, os, subprocess, sys, tempfile, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
def _need_git_worktree(root, why):   # 不在 git 工作树里（例如 git archive 导出的树）：具名报红退出，不静默失败一串（12-11）
    g = subprocess.run(["git", "-C", str(root), "rev-parse", "--is-inside-work-tree"], capture_output=True, text=True)
    if g.returncode != 0 or g.stdout.strip() != "true":
        print(f"【红】{Path(__file__).name}：{root} 不是 git 工作树（{(g.stderr.strip() or g.stdout.strip())[-160:]}）——本单测{why}；用 git worktree / clone 跑，别用 git archive 导出的树")
        sys.exit(1)


_need_git_worktree(ROOT, "经 pack/shell/manifest.py inputs_key 用 git ls-tree 算壳号")
sys.path.insert(0, str(ROOT))
from pack.shell import manifest  # noqa: E402


def expect_key(st):   # 期望值另算，不调被测实现
    rows = []
    for p in sorted(Path(st).rglob("*")):
        rel = p.relative_to(st).as_posix()
        if rel == ".stage_ok": continue
        if p.is_symlink(): rows.append(f"{rel}\0link\0{os.readlink(p)}")
        elif p.is_file(): rows.append(f"{rel}\0{hashlib.sha256(p.read_bytes()).hexdigest()}")
    return hashlib.sha256(("\n".join(sorted(rows)) + "\n").encode()).hexdigest()[:16]


def make_stage(d, extra=b""):
    (d / "Frameworks/a.framework").mkdir(parents=True)
    (d / "Frameworks/a.framework/a").write_bytes(b"\xcf\xfa\xed\xfe" + extra)
    (d / "onphone/s2a_py").mkdir(parents=True)
    (d / "onphone/s2a_py/x.py").write_text("print(1)\n")
    os.symlink("a", d / "Frameworks/a.framework/cur")
    (d / ".stage_ok").write_bytes(b"")
    return d


class StageGuard(unittest.TestCase):
    def setUp(self):
        self.t = Path(tempfile.mkdtemp(prefix="stgguard."))

    def test_stage_fail_leaves_nothing(self):
        print("【负对照开始】", flush=True)
        self.addCleanup(print, "【负对照结束】", flush=True)
        bogus = self.t / "not_ios.dylib"; bogus.write_text("文本，不是 iOS 切片\n")
        dest = self.t / "stage"
        r = subprocess.run(["bash", str(ROOT / "pack/onphone/stage_ios.sh"), str(dest), str(self.t / "no.xcframework"), str(bogus), str(bogus), str(self.t / "no.tsv")],
                           capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertFalse(dest.exists(), "暂存失败却留下了 <暂存目录>")
        self.assertEqual([p.name for p in self.t.iterdir() if p.name.startswith("stage.part.")], [], "暂存失败留下了 .part 残目录")

    def test_shell_build_refuses_unfinished_stage(self):
        st = self.t / "half"; (st / "Frameworks").mkdir(parents=True)   # 半途：没有 .stage_ok
        out = self.t / "shell"
        r = subprocess.run(["bash", str(ROOT / "pack/shell_build.sh"), str(out)], capture_output=True, text=True,
                           env={**os.environ, "S2A_ONPHONE_STAGE": str(st)}, timeout=60)
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("【红】", r.stdout + r.stderr)
        self.assertIn(".stage_ok", r.stdout + r.stderr)
        self.assertFalse(out.exists())

    def test_stage_key(self):
        a = make_stage(self.t / "a"); b = make_stage(self.t / "b")
        self.assertEqual(manifest.stage_key(a), expect_key(a))
        self.assertEqual(manifest.stage_key(a), manifest.stage_key(b))
        (b / "Frameworks/a.framework/a").write_bytes(b"\xcf\xfa\xed\xff")   # 改 1 个字节
        self.assertNotEqual(manifest.stage_key(a), manifest.stage_key(b)); self.assertEqual(manifest.stage_key(b), expect_key(b))
        c = make_stage(self.t / "c"); (c / "onphone/s2a_py/y.py").write_text("")   # 多 1 个文件
        self.assertNotEqual(manifest.stage_key(a), manifest.stage_key(c))
        d = make_stage(self.t / "d"); (d / "Frameworks/a.framework/cur").unlink(); os.symlink("b", d / "Frameworks/a.framework/cur")   # 链接目标变
        self.assertNotEqual(manifest.stage_key(a), manifest.stage_key(d))
        (a / ".stage_ok").write_text("内容随便")   # 标记不进指纹
        self.assertEqual(manifest.stage_key(a), manifest.stage_key(make_stage(self.t / "e")))
        (a / ".stage_ok").unlink()
        with self.assertRaises(manifest.ShellError): manifest.stage_key(a)

    def test_shell_id_follows_stage(self):
        a = make_stage(self.t / "a"); b = make_stage(self.t / "b", extra=b"x")
        env = {k: v for k, v in os.environ.items() if k != "S2A_ONPHONE_STAGE"}
        code = "import sys; sys.path.insert(0, sys.argv[1]); from pack.shell import manifest as m; print(m.current_id())"
        ids = {}
        for name, st in (("无", None), ("a", a), ("b", b)):
            e = dict(env, **({"S2A_ONPHONE_STAGE": str(st)} if st else {}))
            r = subprocess.run([sys.executable, "-c", code, str(ROOT)], capture_output=True, text=True, env=e, cwd=ROOT)
            self.assertEqual(r.returncode, 0, r.stderr); ids[name] = r.stdout.strip()
        _, ik, ch, im, sdk = manifest._defaults()   # 本进程没设 S2A_ONPHONE_STAGE
        want_plain = hashlib.sha256(f"s2a.shell.v2\0{manifest.inputs_key()}\0{ch}\0{im}\0{sdk}".encode()).hexdigest()[:16]
        self.assertEqual(ids["无"], want_plain)
        want_a = hashlib.sha256(f"s2a.shell.v2\0{hashlib.sha256(f'{manifest.inputs_key()}{chr(0)}onphone{chr(0)}{expect_key(a)}'.encode()).hexdigest()[:16]}\0{ch}\0{im}\0{sdk}".encode()).hexdigest()[:16]
        self.assertEqual(ids["a"], want_a)
        self.assertEqual(len({ids["无"], ids["a"], ids["b"]}), 3, ids)

    def test_tvos_shell_id_ignores_stage(self):
        # 0.8.1：发版出壳起缺省带暂存，Apple TV 壳不收暂存（pack/shell_build.sh tvos 时 unset）：tvOS 壳号带不带暂存必须相同，iOS 壳号必须不同
        a = make_stage(self.t / "a")
        env = {k: v for k, v in os.environ.items() if k not in ("S2A_ONPHONE_STAGE", "S2A_APPLE_OS")}
        code = "import sys; sys.path.insert(0, sys.argv[1]); from pack.shell import manifest as m; print(m.current_id(sys.argv[2]))"
        ids = {}
        for plat in ("ios", "tvos"):
            for name, st in (("无", None), ("a", a)):
                e = dict(env, **({"S2A_ONPHONE_STAGE": str(st)} if st else {}))
                r = subprocess.run([sys.executable, "-c", code, str(ROOT), plat], capture_output=True, text=True, env=e, cwd=ROOT)
                self.assertEqual(r.returncode, 0, r.stderr); ids[plat, name] = r.stdout.strip()
        self.assertEqual(ids["tvos", "无"], ids["tvos", "a"], ids)
        self.assertNotEqual(ids["ios", "无"], ids["ios", "a"], ids)

    def test_stage_key_env_same_id(self):
        # 0.8.1：Windows / Linux 组装没有暂存，只拿 Mac 算好的指纹（S2A_ONPHONE_STAGE_KEY）也要算出同一个 iOS 壳号；tvOS 不受影响；格式不对报错
        a = make_stage(self.t / "a")
        env = {k: v for k, v in os.environ.items() if k not in ("S2A_ONPHONE_STAGE", "S2A_ONPHONE_STAGE_KEY", "S2A_APPLE_OS")}
        code = "import sys; sys.path.insert(0, sys.argv[1]); from pack.shell import manifest as m; print(m.current_id(sys.argv[2]))"
        key = manifest.stage_key(a)
        def cid(plat, **extra):
            r = subprocess.run([sys.executable, "-c", code, str(ROOT), plat], capture_output=True, text=True, env=dict(env, **extra), cwd=ROOT)
            return r.returncode, r.stdout.strip(), r.stderr
        rc1, by_dir, e1 = cid("ios", S2A_ONPHONE_STAGE=str(a)); rc2, by_key, e2 = cid("ios", S2A_ONPHONE_STAGE_KEY=key); rc0, none, _ = cid("ios")
        self.assertEqual((rc1, rc2), (0, 0), e1 + e2)
        self.assertEqual(by_dir, by_key); self.assertNotEqual(by_key, none)
        self.assertEqual(cid("tvos", S2A_ONPHONE_STAGE_KEY=key)[1], cid("tvos")[1])
        rc, _, err = cid("ios", S2A_ONPHONE_STAGE_KEY="xyz")
        self.assertNotEqual(rc, 0); self.assertIn("S2A_ONPHONE_STAGE_KEY", err)


if __name__ == "__main__":
    os.environ.pop("S2A_ONPHONE_STAGE", None); os.environ.pop("S2A_ONPHONE_STAGE_KEY", None)
    unittest.main(verbosity=2)
