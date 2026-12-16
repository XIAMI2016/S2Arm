# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""11-29 新候选「游戏库离线」验收：游戏库文件夹在作业中途被挪走 / 改名 / 删掉，作业层不把库根建回原处（core.make_dirs）。
期望按规则手写：三种消失方式各跑一遍——往库里建目录报 library_offline、原路径一直不存在；私有目录照常建；
建库（create_root）照常把玩家选的文件夹建出来。解内置引擎退回私有目录见 test_engine_heal（同样三种）。"""
import os
import shutil
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from jobcase import JobCase

import layout
from core import Context, Failure, make_dirs


def gone(lib, how):
    """让游戏库按 how 消失：moved = 挪进别的文件夹、renamed = 原地改名、deleted = 删掉"""
    if how == "moved":
        (lib.parent / "elsewhere").mkdir(exist_ok=True)
        os.rename(lib, lib.parent / "elsewhere" / lib.name)
    elif how == "renamed":
        os.rename(lib, lib.with_name(lib.name + " 改名"))
    else:
        shutil.rmtree(lib)


class LibraryGoneTests(JobCase):
    def test_make_dirs_never_recreates_a_vanished_library(self):
        for how in ("moved", "renamed", "deleted"):
            with self.subTest(how):
                c = Context(dict(self.request, taskId=f"gone-{how}", operation="catalog"))
                lib = c.library
                self.assertTrue(lib.is_dir())
                gone(lib, how)
                for target in (lib / "games" / "x" / "cache", layout.games_root(c, lib) / "y"):
                    with self.assertRaises(Failure) as e:
                        make_dirs(target)
                    self.assertEqual(e.exception.code, "library_offline")
                self.assertFalse(lib.exists())
                self.assertTrue(make_dirs(c.private / "cache" / how / "a").is_dir())   # 私有目录照常建
                make_dirs(lib, create_root=True)   # 建库：玩家选的文件夹，照常建出来（下一轮用例要它在）
                self.assertTrue(lib.is_dir())


    def test_unreadable_library_root_reports_offline_not_io_error(self):
        """D-4X8S：Windows 上库盘掉线（拔了的 U 盘 / 断了的映射盘），读库里文件报 WinError 433 / 55——是普通 OSError（errno 22），
        不是「文件不存在」，作业一开头读布局记录就整个失败，玩家只看到通用读写错。这里用指向自己的符号链接模拟「库根在、却读不进去」
        （读库里文件报 ELOOP，同样不是 FileNotFoundError / NotADirectoryError；os.path.isdir 判它不是目录，同掉线的盘）。
        期望（手写）：要库的作业报 library_offline；库根恢复后读库的作业照常完成"""
        lib = self.c.library
        away = lib.with_name("library-away")
        os.rename(lib, away)
        os.symlink(lib.name, lib)   # 相对链接指向自己
        with self.assertRaises(OSError) as e:
            (lib / ".s2arm-layout.json").read_bytes()
        self.assertNotIsInstance(e.exception, (FileNotFoundError, NotADirectoryError))   # 前提：确实是「读不进去」那类，不是「没有」
        _, terminal = self.worker("import", sources=[])   # 诊断里死在这一步的有 import / install / phoneKeptPull 等；catalog 是探测、不留任务记录
        self.assert_failure(terminal, "library_offline")
        os.unlink(lib); os.rename(away, lib)
        _, terminal = self.worker("catalog")
        self.assertEqual(terminal["state"], "succeeded")



class MakeDirsEquivalenceTests(JobCase):
    def test_same_tree_and_modes_as_mkdir_parents_when_roots_present(self):
        """库根都在时 make_dirs 和原来的 path.mkdir(parents=True, …) 行为逐项一样：同一组相对路径（多级、已存在的中间级、mode=0o700、
        exist_ok=False）分别在库里用 make_dirs、在库外对照目录用 mkdir(parents=True) 建，期望（手写）：两边建出的目录集合相同、
        每个目录的权限位相同（同一 umask 下）、返回值是传入的路径；exist_ok=False 对已存在的目录两边都抛 FileExistsError"""
        import stat as st
        lib = self.c.library
        ref = self.root / "对照"
        ref.mkdir()
        cases = [(("a", "b", "c"), {}), (("a", "b", "d"), {}), (("x",), {"mode": 0o700}), (("y", "z"), {"mode": 0o700}), (("a",), {})]
        for parts, kw in cases:
            got = make_dirs(lib.joinpath("等价", *parts), **kw)
            self.assertEqual(got, lib.joinpath("等价", *parts))
            ref.joinpath("等价", *parts).mkdir(parents=True, exist_ok=True, **kw)
        def tree(base):
            return {p.relative_to(base).as_posix(): st.S_IMODE(p.stat().st_mode) for p in base.rglob("*") if p.is_dir()}
        self.assertEqual(tree(lib / "等价"), tree(ref / "等价"))
        self.assertGreater(len(tree(lib / "等价")), 5)
        with self.assertRaises(FileExistsError):
            make_dirs(lib / "等价" / "a", exist_ok=False)
        with self.assertRaises(FileExistsError):
            (ref / "等价" / "a").mkdir(parents=True, exist_ok=False)
        new = make_dirs(lib / "等价" / "新" / "一级", exist_ok=False)   # 不存在时 exist_ok=False 照常建
        self.assertTrue(new.is_dir())


class SetupDoesNotRecreateTests(JobCase):
    def test_setup_on_a_vanished_known_library_reports_offline(self):
        """Windows 启动器每次打开都对记下的库走一次 setup（Mac 换库也走 setup）：记下的库被挪走 / 改名 / 删掉后再走一次 setup，
        期望（手写）：报 library_offline、原路径不被建出来——Mac 记法（preferences.json 的 library）、Windows 记法（library-location.txt）各一遍；
        玩家选一个从没记下过的新文件夹，setup 照常建出来、写库标识"""
        import json
        import library
        for how, record in (("moved", "mac"), ("renamed", "win"), ("deleted", "mac"), ("deleted", "win")):
            with self.subTest(how=how, record=record):
                lib = self.c.library
                (self.c.private / "preferences.json").unlink(missing_ok=True); (self.c.private / "library-location.txt").unlink(missing_ok=True)
                if record == "mac":
                    (self.c.private / "preferences.json").write_text(json.dumps({"library": str(lib), "libraryId": self.request["libraryId"]}), encoding="utf-8")
                else:
                    (self.c.private / "library-location.txt").write_text(str(lib), encoding="utf-8")
                self.assertTrue((lib / ".s2arm-library.json").is_file())
                gone(lib, how)
                for library_id in ("", self.request["libraryId"]):   # 前端换库时带空库号、重连时带记下的库号：两种都不建
                    c = Context(dict(self.request, taskId=f"setup-{how}-{record}-{library_id[:4]}", operation="setup", libraryId=library_id))
                    with self.assertRaises(Failure) as e:
                        library.setup(c)
                    self.assertEqual(e.exception.code, "library_offline")
                    self.assertFalse(lib.exists())
                fresh = self.root / f"新库-{how}-{record}"
                c = Context(dict(self.request, taskId=f"setup-new-{how}-{record}", operation="setup", library=str(fresh), libraryId=""))
                library.setup(c)
                self.assertTrue((fresh / ".s2arm-library.json").is_file())
                self.c = Context(dict(self.request, taskId=f"back-{how}-{record}", library=str(fresh), libraryId=read_id(fresh)))
                self.request.update(library=str(fresh), libraryId=read_id(fresh))


def read_id(lib):
    import json
    return json.loads((lib / ".s2arm-library.json").read_text(encoding="utf-8"))["id"]


class WindowsNo700(unittest.TestCase):
    """D-FNC6 / D-QDTV：Windows 上 mkdir(mode=0o700) 会设受保护 ACL（CPython 3.12.4 起），以管理员身份建的目录普通身份进不去。
    期望手写：make_dirs 在 Windows 分支不把 0o700 传下去（这里看建出来的权限位：Windows 分支 ≠ 0o700，非 Windows 分支 = 0o700）"""
    def test_mode(self):
        import core, stat as st
        t = Path(tempfile.mkdtemp()); self.addCleanup(shutil.rmtree, t, True)
        old = os.umask(0o022); self.addCleanup(os.umask, old)
        with patch.object(core, "_WINDOWS", True):
            make_dirs(t / "w", mode=0o700)
        make_dirs(t / "u", mode=0o700)
        self.assertEqual((st.S_IMODE((t / "w").stat().st_mode), st.S_IMODE((t / "u").stat().st_mode)), (0o755, 0o700))
