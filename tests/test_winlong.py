#!/usr/bin/env python3
"""Windows 长路径（pack/orch/winlong.py）。纯函数在所有平台测；真实文件操作只在 Windows 上跑"""
import contextlib
import io
import ntpath
import os
import shutil
import sys
import tempfile
import types
import unittest
from unittest.mock import patch
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from pack.orch import winlong
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import redact


class LongPathTest(unittest.TestCase):
    def test_oserror_without_path_names_call_paths(self):
        # #df9fd6：CopyFile2 报 WinError 112 不带文件名，失败归因量不到写满的那块盘。期望手写：包装后报错补上调用方给的源 / 目标（不带 \\?\ 前缀）；
        #   本来就带文件名的不动；参数是文件描述符（不是路径）不补
        import types
        def boom(*a):
            raise OSError(28, "磁盘空间不足。")
        def named(*a):
            raise OSError(28, "磁盘空间不足。", "X:\\own")
        long_src = "E:\\" + "a\\" * 130 + "f"
        mod = types.SimpleNamespace(copy=boom, stat=boom, named=named)
        winlong._wrap(mod, "copy", 2); winlong._wrap(mod, "stat", 1); winlong._wrap(mod, "named", 2)
        with self.assertRaises(OSError) as c:
            mod.copy(long_src, "C:\\out\\f")
        self.assertEqual((c.exception.filename, c.exception.filename2), (long_src, "C:\\out\\f"))
        self.assertIn("-> 'C:\\\\out\\\\f'", str(c.exception))
        with self.assertRaises(OSError) as c:
            mod.stat(7)
        self.assertIsNone(c.exception.filename)
        with self.assertRaises(OSError) as c:
            mod.named("E:\\a", "C:\\b")
        self.assertEqual((c.exception.filename, c.exception.filename2), ("X:\\own", None))

    def test_non_paths_untouched(self):
        self.assertEqual(winlong.long_path(7), 7)     # 文件描述符
        self.assertIsNone(winlong.long_path(None))
        self.assertEqual(winlong.long_path(b"C:\\a"), b"C:\\a")
        self.assertEqual(winlong.long_path(""), "")   # 空串：加了前缀会变成「当前目录」，stat("") 本该报错

    def test_every_path_prefixed(self):   # #2883：不按长度设门槛（玩家 148 字符的目录报 WinError 206）。期望手写
        self.assertEqual(winlong.long_path("C:\\a\\b.txt"), "\\\\?\\C:\\a\\b.txt")
        self.assertEqual(winlong.long_path("C:/a/../b/c.txt"), "\\\\?\\C:\\b\\c.txt")   # / 换 \\、.. 先规整（同系统对普通路径的处理）
        path = "C:\\" + "a\\" * 130 + "f.txt"
        self.assertEqual(winlong.long_path(path), "\\\\?\\" + path)
        self.assertEqual(winlong.long_path("\\\\?\\" + path), "\\\\?\\" + path)   # 不重复加
        self.assertEqual(winlong.long_path("//?/C:/x"), "//?/C:/x")
        self.assertEqual(winlong.long_path("\\\\srv\\share\\f"), "\\\\?\\UNC\\srv\\share\\f")
        if os.name == "nt":   # 相对路径按当前目录补全（Windows 上 abspath 走 GetFullPathNameW 用进程当前目录；Mac 上走 os.getcwd）
            self.assertEqual(winlong.long_path("sub\\x.bin"), "\\\\?\\" + os.getcwd() + "\\sub\\x.bin")
        else:
            with patch("os.getcwd", return_value="D:\\w"):
                self.assertEqual(winlong.long_path("sub\\x.bin"), "\\\\?\\D:\\w\\sub\\x.bin")

    def test_symlink_target_kept_as_given(self):   # 软链目标是存进链接的字符串：相对的原样（#461 之前的 v1），绝对的只在超长时加前缀；链接路径照加
        import types
        seen = []
        mod = types.SimpleNamespace(symlink=lambda s, d, *a, **k: seen.append((s, d)))
        winlong._wrap_symlink(mod)
        mod.symlink("v1", "C:\\r\\old"); mod.symlink("C:\\r\\v1", "C:\\r\\new")
        far = "C:\\" + "a\\" * 130 + "v"
        mod.symlink(far, "C:\\r\\far")
        self.assertEqual(seen, [("v1", "\\\\?\\C:\\r\\old"), ("C:\\r\\v1", "\\\\?\\C:\\r\\new"), ("\\\\?\\" + far, "\\\\?\\C:\\r\\far")])

    def test_devices_and_device_paths_untouched(self):   # \\\\?\\ 下设备名是普通文件名：open("nul", "w") 会真建出文件
        for p in ("nul", "NUL", "con", "C:\\x\\nul", "aux.txt", "COM1", "lpt9.log", "CONOUT$", "nul ", "\\\\.\\pipe\\x", "\\\\.\\nul"):
            self.assertEqual(winlong.long_path(p), p, p)
        self.assertEqual(winlong.long_path("C:\\x\\null"), "\\\\?\\C:\\x\\null")   # 只是像设备名的普通名字照加
        self.assertEqual(winlong.long_path("C:\\x\\com10"), "\\\\?\\C:\\x\\com10")

    def test_reparse_buffer_layout(self):   # 期望按 Windows REPARSE_DATA_BUFFER 挂载点版手写：替换名 8 个宽字符、显示名 4 个宽字符
        sub = "\\??\\C:\\a".encode("utf-16-le"); shown = "C:\\a".encode("utf-16-le")
        self.assertEqual(len(sub), 16); self.assertEqual(len(shown), 8)
        body = (0).to_bytes(2, "little") + (16).to_bytes(2, "little") + (18).to_bytes(2, "little") + (8).to_bytes(2, "little") + sub + b"\0\0" + shown + b"\0\0"
        self.assertEqual(winlong.reparse_buffer("C:\\a"), (0xA0000003).to_bytes(4, "little") + (36).to_bytes(2, "little") + b"\0\0" + body)

    def test_scandir_keeps_callers_path_form(self):   # #138：目录项路径带 \\?\ 前缀时，relative_to 比不上不带前缀的根
        import types
        parent = "C:\\" + "a\\" * 130 + "d"
        closed = []
        class Entries:
            def __iter__(self): return self
            def __init__(self): self.items = iter([types.SimpleNamespace(name="f.bin", path="\\\\?\\" + parent + "\\f.bin", is_dir=lambda follow_symlinks=True: False)])
            def __next__(self): return next(self.items)
            def close(self): closed.append(True)
        seen = []
        fake = types.SimpleNamespace(scandir=lambda p=".": (seen.append(p), Entries())[1])
        winlong._wrap_scandir(fake)
        with fake.scandir(parent) as it:
            entries = list(it)
        self.assertEqual(seen, ["\\\\?\\" + parent])            # 系统调用用长路径前缀
        self.assertEqual(entries[0].path, parent + "\\f.bin")      # 调用方拿到的路径没有前缀
        self.assertEqual(os.fspath(entries[0]), parent + "\\f.bin")
        self.assertEqual((entries[0].name, entries[0].is_dir()), ("f.bin", False))
        self.assertEqual(closed, [True])
        short = "C:\\a"
        fake.scandir(short)
        self.assertEqual(seen[-1], "\\\\?\\" + short)   # #2883：短路径同样加前缀（不设长度门槛）

    def test_realpath_invalid_handle_falls_back(self):
        # #1582 D-AHTT：有的盘取最终路径回 WinError 6（Python 不严格模式不吞这个码）→ 退回规整后的绝对路径；strict=True 照旧抛
        from unittest import mock
        def boom(path, **kw):
            e = OSError(6, "控制代碼無效。"); e.winerror = 6
            raise e
        saved = ntpath.realpath
        try:
            with mock.patch.object(ntpath, "realpath", boom):
                winlong._wrap_realpath()
                wrapped = ntpath.realpath
            self.assertEqual(wrapped(r"D:\lib\game\..\work\x.bin"), ntpath.abspath(r"D:\lib\work\x.bin"))
            with self.assertRaises(OSError):
                wrapped(r"D:\lib\x", strict=True)
        finally:
            ntpath.realpath = saved

    def test_short_entry_mapping(self):
        from pack.orch import shortroot as sr
        long = "R:\\" + "d" * 200 + "\\lib"
        link = "C:\\Users\\u\\AppData\\Local\\S2A\\j\\ab12"
        t = sr.parse_table(f"{long}\t{link}")
        self.assertEqual(sr.to_short(long + "\\work\\a.bin", t), link + "\\work\\a.bin")
        self.assertEqual(sr.to_short("\\\\?\\" + long + "\\x", t), link + "\\x")
        self.assertEqual(sr.to_short(long.upper() + "\\x", t), link + "\\x")
        self.assertEqual(sr.to_short(long + "2\\x", t), long + "2\\x")
        self.assertEqual(sr.to_long(link + "\\work", t), long + "\\work")
        self.assertEqual(sr.to_long("C:\\x", t), "C:\\x")

    def test_show_maps_leftover_entry_to_long_path(self):
        # #1173 / 诊断#0e3bd5：oneclick_win 结果事件里的 ipa 路径还是 …\S2A\j\gkam\…，父进程在入口拆掉后拷 → WinError 3。
        #   show 先按表换（不分大小写），表没覆盖的残留入口按联接真实目标换；读不出联接就原样
        from pack.orch import shortroot as sr
        from unittest import mock
        lib = "D:\\Games\\Lib"
        link = "C:\\Users\\Flacko\\AppData\\Local\\S2A\\j\\gkam"
        ipa = "\\s2arm\\games\\re4\\build\\ios\\work\\pkg\\t0100.ipa"
        env = {"LOCALAPPDATA": "C:\\Users\\Flacko\\AppData\\Local", sr.ENV: f"{lib}\t{link}"}
        with mock.patch.dict(os.environ, env, clear=False):
            self.assertEqual(sr.show(link + ipa), lib + ipa, "表里有：照旧换")
            self.assertEqual(sr.show(link.replace("Flacko", "flacko") + ipa), lib + ipa, "大小写不同也换")
        env2 = {"LOCALAPPDATA": "C:\\Users\\Flacko\\AppData\\Local", sr.ENV: ""}
        with mock.patch.dict(os.environ, env2, clear=False):
            seen = []
            def readlink(p):
                seen.append(p); return "\\??\\" + lib + "\\"
            self.assertEqual(sr.show(link + ipa, readlink=readlink), lib + ipa, "表没覆盖：按联接真实目标换")
            self.assertEqual(seen, [link])
            def gone(p): raise OSError(2, "gone")
            self.assertEqual(sr.show(link + ipa, readlink=gone), link + ipa, "联接读不出：原样")
            self.assertEqual(sr.show("C:\\x\\y"), "C:\\x\\y", "不相干路径不动")

    def test_remap_env_moves_tool_cache_vars_under_short_root(self):
        # v0.3.0 win_cases deep：工具缓存 <库>/tool-cache 经环境变量传给出包链，库在深目录时要一并换成短入口。期望手写
        from pack.orch import shortroot
        lib = 'T:\\deep\\' + 'p' * 200 + '\\DefaultLibrary'
        env = {'S2A_RUN_ROOT': lib + '\\tool-cache\\run', 'S2A_CS_CACHE': lib + '\\tool-cache\\cache\\nxaot',
               'S2A_PROGRESS': 'C:\\Users\\u\\AppData\\Local\\S2Arm\\logs\\t.tsv', 'PATH': 'C:\\Windows', 'X': lib + '\\tool-cachex', 'EMPTY': ''}
        changed = shortroot.remap_env(env, lib + '\\tool-cache', 'C:\\L\\S2A\\j\\ab12\\tool-cache')
        self.assertEqual(sorted(changed), ['S2A_CS_CACHE', 'S2A_RUN_ROOT'])
        self.assertEqual(env['S2A_RUN_ROOT'], 'C:\\L\\S2A\\j\\ab12\\tool-cache\\run')
        self.assertEqual(env['S2A_CS_CACHE'], 'C:\\L\\S2A\\j\\ab12\\tool-cache\\cache\\nxaot')
        self.assertEqual(env['X'], lib + '\\tool-cachex', '同名前缀的兄弟目录不动')
        self.assertTrue(env['S2A_PROGRESS'].startswith('C:\\Users'), '不在工具缓存下的不动')

    def test_short_codes_are_stable_four_chars_and_probe(self):
        from pack.orch import shortroot as sr
        a = list(sr.codes("R:\\lib"))
        self.assertEqual(a[:3], list(sr.codes("r:\\LIB"))[:3])   # 同一目录每次相同（路径不分大小写）
        self.assertTrue(all(len(c) == 4 for c in a)); self.assertEqual(len(set(a)), len(a))   # 被占用时顺延，不重复
        self.assertNotEqual(a[0], next(sr.codes("R:\\lib2")))

    def test_targets_use_common_parent_per_drive(self):
        from pack.orch import shortroot as sr
        self.assertEqual(sr.group_targets(["R:\\lib\\iPhone\\g\\work", "R:\\lib\\cache\\g\\extract"]), ["R:\\lib"])
        self.assertEqual(sorted(sr.group_targets(["R:\\lib\\w", "D:\\x"])), ["D:\\x", "R:\\lib\\w"])

    def test_target_never_holds_entry_dir(self):
        # 公共上级把短入口目录自己包进去 → 联接指向自己的上级、遍历绕圈（Windows 单测：工作区在 Temp、工具缓存已是 S2A\j\<短号> 下的短路径，
        #   公共上级 = AppData\Local → 入口 i8wr 指向 Local，WinError 1921、600 秒超时）。期望手写：不合并、各建各的；已在入口下的不再套
        from pack.orch import shortroot as sr
        local = r"R:\profile\AppData\Local"   # 应用数据目录（LOCALAPPDATA）
        j = local + r"\S2A\j"
        tmp, short = local + r"\Temp\t1\out", j + r"\zqgx\s2a_run"
        self.assertEqual(sr.group_targets([tmp, short], j), [tmp])
        lib = r"R:\profile"   # 游戏库设在用户目录：工作区与工具缓存的公共上级 = 用户目录，包住 AppData\Local\S2A\j
        work, cache = lib + r"\iPhone\g\work", lib + r"\tool-cache"
        self.assertEqual(sr.group_targets([work, cache], j), [work, cache])
        self.assertEqual(sr.group_targets([r"R:\lib\w", r"R:\lib\c"], j), [r"R:\lib"])   # 不包入口的照旧合并
        self.assertEqual(sr.junction_targets([tmp, short], j), [tmp])

    def test_unc_share_is_not_used_as_junction_target(self):
        from pack.orch import shortroot as sr
        local = r"R:\lib\iPhone\g\work"
        unc = r"\\server\share\lib\cache\g\extract"
        self.assertEqual(sorted(sr.junction_targets([local, unc])), [r"R:\lib\iPhone\g\work"])
        self.assertTrue(sr.is_network_path(unc))
        self.assertFalse(sr.is_network_path(local))

    def test_mapped_network_drive_is_not_used_as_junction_target(self):
        # NAS 映射成盘符（11-14 Windows 实机实测：联接建得出、一访问 WinError 123）：和 UNC 一样不建联接；本地盘照建
        from unittest.mock import patch
        from pack.orch import shortroot as sr
        mapped, local = r"Q:\lib\games\g\build\ios", r"R:\lib\iPhone\g\work"
        with patch.object(sr, "_remote_drive", lambda d: d.upper() == "Q:"):
            self.assertTrue(sr.is_network_path(mapped))
            self.assertFalse(sr.is_network_path(local))
            self.assertEqual(sr.junction_targets([local, mapped]), [local])

    def test_enter_keeps_unc_paths_unchanged_without_junction(self):
        import types
        from unittest.mock import Mock, patch
        from pack.orch import shortroot as sr
        unc = r"\\server\share\lib\games\title\build\ios"
        create = Mock()
        real_makedirs = sr.os.makedirs
        def local_makedirs(path, **kwargs):
            if ntpath.splitdrive(os.fspath(path))[0].startswith("\\\\"):
                return None
            return real_makedirs(path, **kwargs)
        with tempfile.TemporaryDirectory() as t, \
             patch.object(sr, "entry_dir", return_value=os.path.join(t, "j")), \
             patch.object(sr, "_is_ntfs", return_value=True), \
             patch.object(sr, "sweep", return_value=0), \
             patch.object(sr.os, "makedirs", side_effect=local_makedirs), \
             patch.dict(sys.modules, {"_winapi": types.SimpleNamespace(CreateJunction=create)}), \
             patch.object(sr, "needed", return_value=True), \
             patch.dict(os.environ, {"LOCALAPPDATA": t}, clear=False):
            got = sr.enter(unc)
            self.assertEqual(got, {ntpath.abspath(unc): ntpath.abspath(unc)})
            create.assert_not_called()

    def test_short_workspace_needs_no_junction(self):   # 12-05：路径够短不建联接（联接让路径操作慢约 8 倍）；期望按 MAX_PATH 260、内部最深 200 手算
        import types
        from unittest.mock import Mock, patch
        from pack.orch import shortroot as sr
        self.assertEqual((sr.MAX_PATH, sr.DEPTH), (260, 200))
        base = "D:\\"
        at = lambda n: base + "x" * (n - len(base))
        self.assertEqual([sr.needed([at(59)]), sr.needed([at(60)]), sr.needed([at(30), at(60)]), sr.needed([None, at(30)])],
                         [False, True, True, False])
        create = Mock()
        with patch.dict(sys.modules, {"_winapi": types.SimpleNamespace(CreateJunction=create)}), \
             patch.object(sr, "entry_dir", side_effect=AssertionError("够短时不该去建入口目录")), \
             contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertIsNone(sr.enter(r"D:\Games\S2Arm\library\Android"))   # 常见的浅目录游戏库（31 字符）
        create.assert_not_called()
        self.assertIn("够短", err.getvalue())

    def test_sweep_removes_orphan_pid_without_junction(self):   # 审计 P2-217：写了 .pid、联接没建成就被杀，残留 .pid 要被扫掉；进程还活着的不动
        from pack.orch import shortroot as sr
        with tempfile.TemporaryDirectory() as root:
            Path(root, "ab12.pid").write_text("111")
            Path(root, "cd34.pid").write_text("222")
            self.assertEqual(sr.sweep(root, alive=lambda pid: pid == 222), 1)
            self.assertEqual(sorted(os.listdir(root)), ["cd34.pid"])

    @unittest.skipUnless(os.name == "nt", "只在 Windows 上有目录联接")
    def test_junction_to_long_target_is_usable(self):   # 目标超过 240 字符：不能加 \\\\?\\，否则联接非法
        import _winapi
        with tempfile.TemporaryDirectory() as t:
            deep = t
            while len(deep) < 260: deep = os.path.join(deep, "d" * 30)
            winlong.install(); os.makedirs(deep); Path(deep, "f.txt").write_bytes(b"x")
            link = os.path.join(t, "j"); _winapi.CreateJunction(deep, link)
            self.assertEqual(Path(link, "f.txt").read_bytes(), b"x")
            os.rmdir(link)

    @unittest.skipUnless(os.name == "nt", "只在 Windows 上有目录联接")
    def test_teardown_removes_only_the_junction(self):
        import _winapi
        from pack.orch import shortroot as sr
        with tempfile.TemporaryDirectory() as t:
            target = os.path.join(t, "target"); os.makedirs(os.path.join(target, "sub"))
            Path(target, "sub", "keep.bin").write_bytes(b"x")
            os.environ["LOCALAPPDATA"], old = t, os.environ.get("LOCALAPPDATA")
            try:
                with patch.object(sr, "needed", return_value=True):   # 测联接机制本身：临时目录路径短，按 needed 本不建
                    got = sr.enter(target)
                link = next(iter(got.values()))
                self.assertTrue(os.path.isfile(os.path.join(link, "sub", "keep.bin")))
                self.assertEqual(sr.show(link + "\\sub"), target + "\\sub")
                sr.remove_entry(link)
                self.assertFalse(os.path.lexists(link)); self.assertFalse(os.path.exists(link + ".pid"))
                self.assertEqual(Path(target, "sub", "keep.bin").read_bytes(), b"x")      # 目标原样
                root = sr.entry_dir(); stale = os.path.join(root, "zzzz"); _winapi.CreateJunction(target, stale); Path(stale + ".pid").write_text("1")
                self.assertEqual(sr.sweep(root, alive=lambda pid: False), 1); self.assertFalse(os.path.lexists(stale)); self.assertTrue(os.path.isfile(os.path.join(target, "sub", "keep.bin")))
                live = os.path.join(root, "yyyy"); _winapi.CreateJunction(target, live); Path(live + ".pid").write_text("1")
                self.assertEqual(sr.sweep(root, alive=lambda pid: True), 0); self.assertTrue(os.path.lexists(live)); sr.remove_entry(live)
            finally:
                os.environ["LOCALAPPDATA"] = old or ""

    @unittest.skipUnless(os.name == "nt", "只在 Windows 上有目录联接")
    def test_enter_skips_code_held_by_pid_file(self):   # 审计 P2-217：首选短号只剩 .pid（另一任务刚占 / 活着的残留）时顺延到下一个，不整次退回长路径
        from pack.orch import shortroot as sr
        with tempfile.TemporaryDirectory() as t:
            target = os.path.join(t, "target"); os.makedirs(target)
            os.environ["LOCALAPPDATA"], old = t, os.environ.get("LOCALAPPDATA")
            try:
                root = sr.entry_dir(); os.makedirs(root, exist_ok=True)
                first, second = list(sr.codes(ntpath.abspath(target)))[:2]
                Path(root, first + ".pid").write_text(str(os.getpid()))   # 本进程活着：sweep 不扫
                with patch.object(sr, "needed", return_value=True):
                    got = sr.enter(target)
                self.assertEqual(ntpath.basename(next(iter(got.values()))), second)
                sr.remove_entry(ntpath.join(root, second)); os.remove(ntpath.join(root, first + ".pid"))
            finally:
                os.environ["LOCALAPPDATA"] = old or ""

    @unittest.skipUnless(os.name == "nt", "只在 Windows 上有 OpenProcess")
    def test_alive_treats_access_denied_as_alive(self):   # 审计 P2-217：打不开的系统进程（拒绝访问）算活着，不存在的进程号算死
        from pack.orch import shortroot as sr
        import subprocess
        out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq csrss.exe", "/FO", "CSV", "/NH"], capture_output=True, text=True).stdout
        pid = int(out.split(",")[1].strip('"'))
        self.assertTrue(sr._alive(pid))
        self.assertTrue(sr._alive(os.getpid()))
        self.assertFalse(sr._alive(0x7FFFFFF0))

    def test_redact_keeps_windows_path_length(self):
        out = redact.redact_text(r"[WinError 206] : 'C:\Users\example\a\b.txt'")
        self.assertIn("[PRIVATE_PATH len=", out)
        self.assertNotIn("example", out.split("PRIVATE_PATH")[1])
        self.assertEqual(redact.redact_text("/Users/example/a.txt"), "[PRIVATE_PATH]")   # 非 Windows 路径不变


@unittest.skipUnless(os.name == "nt", "真实文件操作只在 Windows 上跑")
class RealFilesTest(unittest.TestCase):
    def test_operations_past_260(self):
        winlong.install()
        root = tempfile.mkdtemp()
        deep = Path(root, *["d" * 30] * 10)
        self.addCleanup(shutil.rmtree, winlong.long_path(root), True)
        deep.mkdir(parents=True)
        f = deep / "file.txt"
        self.assertGreater(len(str(f)), 260)
        f.write_text("x", encoding="utf-8")
        self.assertTrue(f.exists() and f.is_file() and os.path.isfile(f))
        self.assertEqual(f.stat().st_size, 1)
        self.assertEqual([p.name for p in deep.iterdir()], ["file.txt"])
        copied = deep / "copy.txt"
        shutil.copy2(f, copied)
        self.assertEqual(copied.read_text(encoding="utf-8"), "x")
        moved = deep / "moved.txt"
        os.replace(copied, moved)
        self.assertEqual(sorted(n for _, _, names in os.walk(root) for n in names), ["file.txt", "moved.txt"])


class TempDirAclTest(unittest.TestCase):
    """#3147：管理员身份运行时 tempfile 目录里写好的 .img，改名到成品目录后普通身份读不了。期望手写：
    传给系统 mkdir 的 mode 不再是 0o700（CPython 在 Windows 上只对它设不继承的 ACL），别的 mode 原样；出来的文件权限从上级继承"""

    def test_private_mode_is_not_passed_to_windows_mkdir(self):
        seen = []
        module = types.SimpleNamespace(mkdir=lambda path, mode=0o777, **kw: seen.append((mode, kw)))
        winlong._wrap_mkdir(module)
        module.mkdir("a", 0o700); module.mkdir("a", mode=0o700); module.mkdir("a"); module.mkdir("a", 0o755, dir_fd=3)
        self.assertEqual(seen, [(0o777, {}), (0o777, {}), (0o777, {}), (0o755, {"dir_fd": 3})])

    @unittest.skipUnless(os.name == "nt", "要 Windows 的 ACL")
    def test_file_moved_out_of_temporary_directory_inherits_from_parent(self):
        import subprocess
        winlong.install()
        out = Path(tempfile.mkdtemp(prefix="acl3147-")); self.addCleanup(shutil.rmtree, out, True)
        (out / "direct").write_text("x")   # 直接写在成品目录的（.s2arm 这样写）：权限的参照
        with tempfile.TemporaryDirectory(dir=out, ignore_cleanup_errors=True) as t:
            (Path(t) / "game.img").write_text("x")
            os.replace(Path(t) / "game.img", out / "moved")
        acl = {n: subprocess.run(["icacls", str(out / n)], stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace").stdout.replace(str(out / n), "").split("\n\n")[0].split()
               for n in ("direct", "moved")}
        self.assertTrue(any("(I)" in x for x in acl["direct"]), acl)
        self.assertEqual(acl["moved"], acl["direct"])


class OverwriteHiddenTest(unittest.TestCase):
    """#2665：Samba 共享把点开头的文件标成隐藏，Windows 上 open(..., 'w') 覆盖隐藏文件被拒（Errno 13）。
    期望手写：写模式不截断地打开再截成 0 字节——内容同覆盖写，不带 O_TRUNC 打开"""

    def test_truncating_create_opens_without_trunc_then_truncates(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, ".root_base")
            Path(p).write_text("old-and-longer\n")
            seen = []
            real = os.open
            with patch.object(winlong.os, "open", lambda path, flags, mode=0o777: seen.append(flags) or real(path, flags, mode)):
                with builtins_open(p, "w", opener=winlong._open_keep_attrs) as f:
                    f.write("new\n")
            self.assertEqual(Path(p).read_text(), "new\n")
            self.assertTrue(seen and not seen[0] & os.O_TRUNC and seen[0] & os.O_CREAT)

    def test_non_truncating_flags_pass_through(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "x")
            with builtins_open(p, "x", opener=winlong._open_keep_attrs) as f:
                f.write("a")
            with builtins_open(p, "a", opener=winlong._open_keep_attrs) as f:
                f.write("b")
            self.assertEqual(Path(p).read_text(), "ab")

    @unittest.skipUnless(os.name == "nt", "要 Windows 的隐藏属性")
    def test_installed_open_overwrites_hidden_file(self):
        import subprocess
        winlong.install()
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / ".root_base"
            p.write_text("a\n")
            subprocess.run(["attrib", "+h", str(p)], check=True)
            p.write_text("b\n")
            self.assertEqual(p.read_text(), "b\n")
            self.assertTrue(os.stat(p).st_file_attributes & 0x2)   # 隐藏属性照留


def builtins_open(*args, **kwargs):
    import builtins
    return builtins.open(*args, **kwargs)


if __name__ == "__main__":
    unittest.main()
