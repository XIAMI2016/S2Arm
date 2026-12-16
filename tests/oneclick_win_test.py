#!/usr/bin/env python3
"""Windows 一键出包（pack/orch/oneclick_win.py）与选款模块（pack/source_pick.py）单测：python3 tests/oneclick_win_test.py
期望按规则写（不跑被测实现推）：
  ① 选款：一个本体 + 更新 + DLC → 程序号、取最新更新的显示版本、选中这三个文件；两个本体大小悬殊（≥4 倍）→ 认大的、黄字点名小的；
     差不多大 → 退 1 报红；32 位 → 退 1；S2A_WANT_TID 指定不在其中 → 退 1
  ② 环境自检：--check 一行一项；缺件时退 75、该项打 ❌（这里用不存在的字体目录造缺件）；glslangValidator 版本 = glslang/build.sh 钉的才 ✅（假程序报 16.6.0 / 16.5.0 / 不在 PATH）
  ③ 工作根：不要求现行版本有旧 shaders/；只在 shaders/direct 联接本次直连库，不带旧通用着色器；早期包允许没有直连库
  ④ 播种 / 轻阶段带 S2A_SEED_AOC=1（Switch 2 导出的 DLC 只在解包目录里；11-05 Windows 出包机金刚漏播）
  ⑤ 子步骤退出码：3（内容缺口）/ 75（环境缺件，如 gamedec 编不出）原样上交，其余非 0 一律 1
  ⑥ --events（契约同 Mac 一键出包）：--from-extract 一个合成解包目录、各步打桩 → 每步一对 stage / stage_end（k 递增、ok 真）；最后一条 result：ok、ipa、pack、files（资源包文件数 2）、
     build_id / graphics_mode 取 IPA 的 Info.plist、aoc_missing 取产物根 aoc.log「追加内容缺」行；pack/jobs/ipa.py oneclick_result() 读到同一条
  ⑦ --from-extract 目录缺 unpack.tsv → 退 1、result ok 假、msg 点名，不调解包
  ⑧ 某步退 3（内容缺口）→ 该步 stage_end ok 假、result ok 假、退 3
  ⑨ 签名装机（pack/orch/install_win.py）：同一台手机 USB 与 Wi-Fi 都在 → 取 USB 的设备编号；找不到 plumesign → 退 75；
     假 plumesign 打「Installation complete」并按 -o 写出包名 a.b.TEAM 的 ipa → 推资源包用 a.b.TEAM、参数里 --udid 是设备编号不是 UDID；
     ⑨c 出包重叠：带 --install 时轻阶段后起早装、正式 ipa 出完先等早装再正式装（事件 early）；早装失败照常正式装；
         早装线程出不含着色器库的早期包（工作根不联直连库），结果带包名与文件数
     --install 的包 ipa 收尾传后缀 Win（显示名「… S2Arm Win」），不带 --install 传空；
     假 plumesign 打 -80046 退 1 → 共用错误码 login_identity_rejected、不推包
  ⑩ 推包：规则搬到两端共用的 tools/push_pack.py，单测在 tests/push_pack_test.py（11-06 合一；下面两行是原口径，仍由那边核）：
     机上待解批按完整性分：推到一半的盖掉，推完整的留着、其中文件（.pushed）不重推；没有待解批时 .pushed 不算数；机上 .incoming 有 <时刻>_<序号>.tar 残留 → 逐个用 1024 字节全零同名包覆盖、别的名字不碰；
     盖过残留或 unpack.log 末行是截短包 → 不认机上 index.tsv（上次推上去、没落地），按已应用索引（没有 = 全推）
反证：选款逻辑内嵌在 oneclick.sh 时没有 pack/source_pick.py（① 全红）。"""
import contextlib, io, json, os, re, subprocess, sys, tempfile, unittest
from pathlib import Path
from unittest.mock import patch

R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R))
from pack.orch import oneclick_win, install_win   # noqa: E402
oneclick_win.LINUX = False   # 本文件的用例按 Windows / Mac 两支写（门禁机是 Linux 也一样）；Linux 出包机的用例自己显式打开（LinuxAndroid）
# 环境自检子进程按 Windows / Mac 两支跑：门禁机是 Linux 时 oneclick_win.LINUX 为真、会走只出安卓那支，子进程里先关掉再进 main（同本文件导入后那行）
ONECLICK_NONLINUX = [sys.executable, '-X', 'utf8', '-c', 'import sys; from pack.orch import oneclick_win as o; o.LINUX = False; sys.exit(o.main())']


def pkg(t, base, name, ver=0, isa='aarch64', size=1, disp='1.0'):
    return {'type': t, 'baseId': base, 'name': name, 'version': ver, 'guestIsa': isa, 'contentBytes': size, 'display': disp}


def pick(rows, want=''):
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, 'idx'), 'w') as idx:
            for i, (f, packages) in enumerate(rows, 1):
                idx.write(f'{i}\t{f}\n'); Path(d, f'i{i}.json').write_text(json.dumps({'packages': packages}))
        p = subprocess.run([sys.executable, str(R / 'pack/source_pick.py'), d], capture_output=True, text=True, env=dict(os.environ, S2A_WANT_TID=want))
    return p.returncode, p.stdout.splitlines(), p.stderr


class Pick(unittest.TestCase):
    def test_base_update_dlc(self):
        rc, out, _ = pick([('/g/b.xci', [pkg('base', 'A' * 16, 'Game', size=10)]), ('/g/u.nsp', [pkg('update', 'A' * 16, 'Game', ver=65536, disp='1.2')]),
                           ('/g/d.nsp', [pkg('dlc', 'A' * 16, 'Game')])])
        self.assertEqual(rc, 0); self.assertEqual(out[:3], ['A' * 16, 'Game', '1.2']); self.assertEqual(sorted(out[4:]), ['/g/b.xci', '/g/d.nsp', '/g/u.nsp'])

    def test_two_bases(self):
        rc, out, err = pick([('/g/big.xci', [pkg('base', 'A' * 16, 'Main', size=100)]), ('/g/tool.nsp', [pkg('base', 'B' * 16, 'Tool', size=10)])])
        self.assertEqual((rc, out[0]), (0, 'A' * 16)); self.assertIn('Tool', err)
        rc, _, err = pick([('/g/a.xci', [pkg('base', 'A' * 16, 'A', size=10)]), ('/g/b.xci', [pkg('base', 'B' * 16, 'B', size=9)])])
        self.assertEqual(rc, 1); self.assertIn('--title-id', err)
        rc, out, _ = pick([('/g/a.xci', [pkg('base', 'A' * 16, 'A', size=10)]), ('/g/b.xci', [pkg('base', 'B' * 16, 'B', size=9)])], want='B' * 16)
        self.assertEqual((rc, out[0]), (0, 'B' * 16))

    def test_refuse(self):
        self.assertEqual(pick([('/g/a.xci', [pkg('base', 'A' * 16, 'A', isa='aarch32')])])[0], 1)
        self.assertEqual(pick([('/g/a.xci', [pkg('base', 'A' * 16, 'A')])], want='C' * 16)[0], 1)

    def read_fail(self, errname, rows=(), err='Container metadata could not be decrypted.\n【原因 container_invalid】容器格式不对：不是 xci / nsp\n', want=''):
        """rows 读得出，另有一个 /g/bad.nsp 读不出、stderr 存成 errname"""
        with tempfile.TemporaryDirectory() as d:
            n = len(rows) + 1
            with open(os.path.join(d, 'idx'), 'w') as idx:
                for i, (f, packages) in enumerate(rows, 1):
                    idx.write(f'{i}\t{f}\n'); Path(d, f'i{i}.json').write_text(json.dumps({'packages': packages}))
                idx.write(f'{n}\t/g/bad.nsp\n')
            Path(d, errname.format(n)).write_text(err, encoding='utf-8')
            p = subprocess.run([sys.executable, str(R / 'pack/source_pick.py'), d], capture_output=True, text=True, env=dict(os.environ, S2A_WANT_TID=want))
        return p.returncode, p.stderr.strip()

    def test_unreadable_says_why(self):   # D-DPDZ：唯一的安装包读不出，原先只报「本体应恰好 1 款，实际 0 款」。期望手写
        for name in ('i{}.err', 'e{}'):   # 手机 / Windows 与 Mac 一键出包各自的存法
            self.assertEqual(self.read_fail(name), (1, '🔴 安装包读不出来：bad.nsp：容器格式不对：不是 xci / nsp'))
        self.assertEqual(self.read_fail('e{}', err='first\nlast line\n'), (1, '🔴 安装包读不出来：bad.nsp：last line'))
        rc, err = self.read_fail('e{}', [('/g/u.nsp', [pkg('update', 'A' * 16, 'Game')])])   # 有更新、本体那份读不出：两样都说
        self.assertEqual(rc, 1); self.assertIn('实际 0 款', err); self.assertIn('另有读不出来的：bad.nsp：容器格式不对', err)
        self.assertEqual(self.read_fail('e{}', [('/g/b.xci', [pkg('base', 'A' * 16, 'Game')])])[0], 0)   # 本体读得出就照出

    def test_unreadable_with_title_id(self):   # #3191：启动器总会给程序号，走「指定的程序号不在」那一句，也要点名文件和原因。期望手写
        rc, err = self.read_fail('i{}.err', want='A' * 16, err='head\n【原因 header_unreadable】文件头解不开：多半是 prod.keys 不对或不完整\n')
        self.assertEqual((rc, err), (1, '🔴 指定的程序号 ' + 'A' * 16 + ' 不在这些包里的本体中（有：无）；读不出来的：bad.nsp：文件头解不开：多半是 prod.keys 不对或不完整'))
        self.assertNotIn('读不出来', pick([('/g/a.xci', [pkg('base', 'A' * 16, 'A')])], want='C' * 16)[2])   # 都读得出、只是号不对：照旧那句


class Check(unittest.TestCase):
    def test_missing_fonts_is_75(self):
        env = dict(os.environ, S2A_FONTS='/nonexistent/fonts', PYTHONUTF8='1')
        p = subprocess.run([*ONECLICK_NONLINUX, '--check', '--target', 'mac'], cwd=R, capture_output=True, text=True, env=env)
        self.assertEqual(p.returncode, 75)
        self.assertIn('❌ fonts', p.stdout)
        self.assertGreaterEqual(len([l for l in p.stdout.splitlines() if l[:1] in '✅❌']), 9)

    def test_glslang_version(self):
        want = re.search(r'^VER=([^;\s]+)', (R / 'graphics/third_party/glslang/build.sh').read_text(encoding='utf-8'), re.M).group(1)
        self.assertEqual(want, '16.6.0')   # 手写期望：Mac Homebrew glslangValidator 11-05 是 16.6.0
        with tempfile.TemporaryDirectory() as d:
            for ver, ok in (('16.6.0', True), ('16.5.0', False), (None, False)):
                b = Path(d, ver or 'none'); b.mkdir()
                if ver:
                    f = b / 'glslangValidator'; f.write_text(f'#!/bin/sh\necho "Glslang Version: 11:{ver}"\n'); f.chmod(0o755)
                env = dict(os.environ, PATH=f'{b}:/usr/bin:/bin', PYTHONUTF8='1')
                p = subprocess.run([*ONECLICK_NONLINUX, '--check', '--target', 'mac'], cwd=R, capture_output=True, text=True, env=env)
                line = [l for l in p.stdout.splitlines() if l[2:].startswith('glslang：')]
                self.assertEqual([l[:1] for l in line], ['✅' if ok else '❌'], f'{ver}：{line}')

    def test_zstd_cli_version(self):   # 布局阶段钉 1.5.7（手写期望，同 Mac Homebrew）：假 zstd 报 1.5.7 → ✅、1.5.6 → ❌（11-05 Windows 出包机 ARMS 轻阶段才报缺）
        with tempfile.TemporaryDirectory() as d:
            for ver, ok in (('1.5.7', True), ('1.5.6', False)):
                b = Path(d, ver); b.mkdir(); f = b / 'zstd'
                f.write_text(f'#!/bin/sh\necho "*** Zstandard CLI (64-bit) v{ver}, by Yann Collet ***"\n'); f.chmod(0o755)
                env = dict(os.environ, PATH=f'{b}:/usr/bin:/bin', PYTHONUTF8='1')
                p = subprocess.run([*ONECLICK_NONLINUX, '--check', '--target', 'mac'], cwd=R, capture_output=True, text=True, env=env)
                line = [l for l in p.stdout.splitlines() if l[2:].startswith('zstd-cli：')]
                self.assertEqual([l[:1] for l in line], ['✅' if ok else '❌'], f'{ver}：{line}')


class MetalPath(unittest.TestCase):
    """#120：目录选择与编译子进程必须一致；工具是原创合成脚本，不编游戏。"""
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='metal 中文 空格 ')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()   # 相对 PATH 按 os.getcwd() 补全，getcwd 给的是真实路径（Mac 的 /var → /private/var）：期望也用真实路径，单跑不靠别的用例先改过临时目录
        self.tools = self.root / 'PATH 工具'
        self.tools.mkdir()
        for tool in ('metal', 'metallib'):
            path = self.tools / (tool + '.exe')
            path.write_text(f'#!/bin/sh\nprintf "%s\\n" "fixture {tool}"\n', encoding='utf-8')
            path.chmod(0o755)
        decoy = self.root / 'other-install'
        decoy.mkdir()
        (decoy / 'metallib.exe').write_text('#!/bin/sh\nexit 99\n', encoding='utf-8')
        (decoy / 'metallib.exe').chmod(0o755)
        env = patch.dict(os.environ, {'PATH': os.pathsep.join((str(decoy), str(self.tools))), 'PATHEXT': '.EXE'}, clear=True)
        env.start()
        self.addCleanup(env.stop)

    def test_bin_from_path(self):
        self.assertEqual(oneclick_win.metal_bin(), self.tools)

    def test_relative_path_is_fixed_before_changing_working_directory(self):
        with contextlib.chdir(self.root), patch.dict(os.environ, {'PATH': self.tools.name}):
            self.assertEqual(oneclick_win.metal_bin(), self.tools)

    def test_explicit_bin_wins_path(self):
        explicit = self.root / '显式目录'
        with patch.dict(os.environ, {'S2A_METAL_BIN': str(explicit)}):
            self.assertEqual(oneclick_win.metal_bin(), explicit)

    def test_player_path_wins_bundled_job_path(self):
        # 随包 s2arm_env.cmd 把作业 PATH 换成只含随包工具、换前存进 S2A_USER_PATH（11-09 Windows 出包机：只设 PATH 的自定义安装在启动器里被忽略）
        bundled = self.root / '随包运行时'; bundled.mkdir()
        with patch.dict(os.environ, {'PATH': str(bundled), 'S2A_USER_PATH': str(self.tools)}):
            self.assertEqual(oneclick_win.metal_bin(), self.tools)

    def test_given_environ_is_used_instead_of_process_env(self):
        # 作业层在父进程按玩家环境选（core.win_metal_dir），不读当前进程环境
        explicit = self.root / '玩家显式目录'
        with patch.dict(os.environ, {'S2A_METAL_BIN': str(self.root / '进程里的')}):
            self.assertEqual(oneclick_win.metal_exe({'S2A_METAL_BIN': str(explicit)}).parent, explicit)
            self.assertEqual(oneclick_win.metal_exe({'PATH': '', 'S2A_USER_PATH': str(self.tools)}).parent, self.tools)

    def test_no_tools_uses_official_default(self):
        with patch.dict(os.environ, {'PATH': ''}):
            self.assertEqual(oneclick_win.metal_bin(), Path(r'C:\Program Files\Metal Developer Tools\bin'))

    def test_path_directory_is_not_a_compiler(self):
        (self.tools / 'metal.exe').unlink()
        (self.tools / 'metal.exe').mkdir()
        self.assertEqual(oneclick_win.metal_bin(), Path(r'C:\Program Files\Metal Developer Tools\bin'))

    def test_env_items_reports_path_install(self):
        with patch.object(oneclick_win, 'WIN', True):
            item = next(row for row in oneclick_win.env_items('mac', None) if row[0] == 'metal')
        self.assertTrue(item[1], item[2])
        self.assertIn(str(self.tools), item[2])

    @unittest.skipIf(os.name == 'nt', '合成 .exe 为 POSIX 脚本；Windows 原生编译未覆盖')
    def test_direct_exports_selected_directory_to_both_tools(self):
        repo = self.root / 'repo'
        script = repo / 'graphics/tools/direct/direct_lib.py'
        script.parent.mkdir(parents=True)
        script.write_text('''import os, subprocess, sys
b = os.environ.get('S2A_METAL_BIN') or sys.exit('S2A_METAL_BIN missing from build environment')
if b != os.environ['S2A_EXPECT_METAL_BIN']: sys.exit('S2A_METAL_BIN differs')
for t in ('metal', 'metallib'): sys.stdout.flush(); subprocess.run([os.path.join(b, t + '.exe'), '--version'], check=True)
''', encoding='utf-8')
        explicit = self.root / '显式安装'
        explicit.mkdir()
        for tool in ('metal', 'metallib'):
            path = explicit / (tool + '.exe')
            path.write_text(f'#!/bin/sh\nprintf "%s\\n" "explicit {tool}"\n', encoding='utf-8')
            path.chmod(0o755)
        cur = self.root / 'cur'
        cur.mkdir()
        for source, selected, label in (('path', self.tools, 'fixture'), ('explicit', explicit, 'explicit')):
            with self.subTest(source=source), patch.dict(os.environ, {
                'S2A_EXPECT_METAL_BIN': str(selected),
                **({'S2A_METAL_BIN': str(explicit)} if source == 'explicit' else {}),
            }), patch.object(oneclick_win, 'R', repo), patch.object(oneclick_win, 'WIN', True), \
                 patch.object(oneclick_win, 'prebuilt', return_value=self.root / 'unused.dll'), \
                 patch.object(oneclick_win, 'bash_exe', side_effect=AssertionError('直连库那一步不该再找 Git Bash')):
                run = oneclick_win.Run(self.root / source)
                try:
                    oneclick_win.direct(run, cur, 'ios', 1)
                    self.assertEqual((run.out / 'direct_lib.log').read_text().splitlines(),
                                     [f'{label} metal', f'{label} metallib'])
                finally:
                    run.timing.close()
        self.assertNotIn('S2A_METAL_BIN', os.environ, '目录只传给本次编译，不改调用者环境')

    def test_direct_without_library_returns_none(self):
        """12-05 D-SGRF：没有可抽着色器的款，直连库工具正常退出却不建输出目录 → direct 回 None（按不带直连库出包），
        不再把不存在的路径交给组工作根建联接（「联接目标不存在」）；建了目录 → 回该目录。期望手写"""
        repo = self.root / 'repo'
        script = repo / 'graphics/tools/direct/direct_lib.py'
        script.parent.mkdir(parents=True)
        script.write_text('import os, sys\nif os.environ.get("MAKE_LIB") == "1": os.makedirs(sys.argv[2])\n', encoding='utf-8')
        cur = self.root / 'cur'
        cur.mkdir()
        for make, name in (('0', 'none'), ('1', 'built')):
            env = {k: v for k, v in os.environ.items() if k not in ('S2A_DIRECT_CACHE_ROOT', 'S2A_DIRECT_CACHE')}
            env['MAKE_LIB'] = make
            with self.subTest(make=make), patch.dict(os.environ, env, clear=True), patch.object(oneclick_win, 'R', repo), \
                 patch.object(oneclick_win, 'WIN', False), patch.object(oneclick_win, 'prebuilt', return_value=self.root / 'unused.dll'):
                run = oneclick_win.Run(self.root / name)
                try:
                    got = oneclick_win.direct(run, cur, 'android', 1)
                    if make == '0':
                        self.assertIsNone(got)
                    else:
                        self.assertEqual(got, run.out / 'direct')
                        self.assertTrue(got.is_dir())
                finally:
                    run.timing.close()

    @unittest.skipIf(os.name == 'nt', 'Mac 子进程环境回归仅在 POSIX 宿主运行')
    def test_mac_does_not_export_windows_directory(self):
        repo = self.root / 'mac-repo'
        script = repo / 'graphics/tools/direct/direct_lib.py'
        script.parent.mkdir(parents=True)
        script.write_text("import os, sys\nsys.exit('S2A_METAL_BIN set' if 'S2A_METAL_BIN' in os.environ else 0)\n", encoding='utf-8')
        cur = self.root / 'cur'
        cur.mkdir()
        with patch.object(oneclick_win, 'R', repo), patch.object(oneclick_win, 'WIN', False), \
             patch.object(oneclick_win, 'prebuilt', return_value=None), \
             patch.object(oneclick_win, 'bash_exe', side_effect=AssertionError('直连库那一步不该再找 Git Bash')):
            run = oneclick_win.Run(self.root / 'mac-out')
            try:
                oneclick_win.direct(run, cur, 'mac', 1)
            finally:
                run.timing.close()


class RefreshStep(unittest.TestCase):   # 「准备资源」一步的步序计数（pack/jobs/overall.py ④）：名字同作业层里程碑标签，共几段按阶段清单数
    def test_name_matches_milestone_label(self):
        sys.path.insert(0, str(R / 'pack/jobs')); import milestones
        self.assertEqual(oneclick_win.REFRESH_STEP, dict((m[0], m[1]) for m in milestones.MILESTONES)['refresh'])
        self.assertEqual(oneclick_win.REFRESH_STEP, milestones.ANDROID_LABELS['refresh'][0])

    def test_units_and_spans(self):
        # 期望手写：iOS / Mac = 播种 1 + 八个轻阶段 8 = 9；安卓（pack/targets/android/target.json）= 播种 1 + 不在链上的 sysdata、aoc、caps、romfsidx、nacp 5
        #   + 链上 direct_lib 之前的 direct_profile 1 = 7；直连链关着就不算 direct_profile = 6。每次调用接着上一次的已做完往下报；没设 run.span 不加参数
        self.assertEqual(oneclick_win.refresh_units('ios'), 9)
        self.assertEqual(oneclick_win.refresh_units('android'), 7)
        pkg = oneclick_win.android_package()
        with patch.object(oneclick_win, 'android_package', return_value=type('P', (), {'refresh_plan': staticmethod(pkg.refresh_plan), 'direct_enabled': staticmethod(lambda: False)})):
            self.assertEqual(oneclick_win.refresh_units('android'), 6)
        run = type('Run', (), {})(); run.span = [0, 7]
        self.assertEqual([oneclick_win.step_span(run, n) for n in (1, 5, 1)],
                         [['--step-progress', '准备资源,0,7'], ['--step-progress', '准备资源,1,7'], ['--step-progress', '准备资源,6,7']])
        self.assertEqual(oneclick_win.step_span(type('Run', (), {})(), 1), [])


class RmtreeLoud(unittest.TestCase):
    """11-16 维护者：rmtree(ignore_errors=True) 遇到只读文件会静默留残留。期望手写：① 不在的目录不报错；② 只读的项（Windows 只读位 / 别处父目录无写权限）
    去掉只读后删干净；③ 还删不掉：strict 抛 OSError 且带「删不掉」和路径，非 strict 只说一句黄、不抛"""
    def test_missing_readonly_and_failure(self):
        import stat
        with tempfile.TemporaryDirectory() as t:
            oneclick_win.rmtree_loud(Path(t) / 'none')
            d = Path(t) / 'out'; (d / 'sub').mkdir(parents=True); (d / 'sub/a.bin').write_bytes(b'a')
            if os.name == 'nt':
                os.chmod(d / 'sub/a.bin', stat.S_IREAD)
            else:
                os.chmod(d / 'sub', 0o500)
            oneclick_win.rmtree_loud(d)
            self.assertFalse(d.exists())
            d.mkdir(); (d / 'keep.bin').write_bytes(b'k')
            deny = patch.object(oneclick_win.shutil, 'rmtree', side_effect=PermissionError(13, '拒绝访问', str(d)))
            with deny, patch.object(oneclick_win, 'ASIDE', None):
                with patch.object(oneclick_win.os, 'replace', side_effect=PermissionError(13, '拒绝访问')):   # 删不掉也挪不动：strict 照旧抛
                    with self.assertRaises(OSError) as cm:
                        oneclick_win.rmtree_loud(d)
                    self.assertIn('删不掉', str(cm.exception)); self.assertIn(str(d), str(cm.exception))
                err = io.StringIO()
                with contextlib.redirect_stderr(err):
                    oneclick_win.rmtree_loud(d, strict=False)
                self.assertIn('【黄】没删干净', err.getvalue()); self.assertTrue(d.exists())   # 非 strict 不挪
                err = io.StringIO()
                with contextlib.redirect_stderr(err):
                    oneclick_win.rmtree_loud(d)   # 12-15 D-WW9W：删不掉、挪得动 → 挪到同级点名目录，不抛
                moved = [q for q in Path(t).iterdir() if q.name.startswith('.s2a-stale-out-')]
                self.assertFalse(d.exists()); self.assertEqual(len(moved), 1)
                self.assertEqual((moved[0] / 'keep.bin').read_bytes(), b'k'); self.assertIn('已整个挪到', err.getvalue())
            d.mkdir(); (d / 'keep.bin').write_bytes(b'k2')
            with deny, patch.object(oneclick_win, 'ASIDE', Path(t) / 'aside'), contextlib.redirect_stderr(io.StringIO()):
                oneclick_win.rmtree_loud(d)   # 作业设了挪放处：挪进 aside/out-<时间>
            inside = list((Path(t) / 'aside').iterdir())
            self.assertFalse(d.exists()); self.assertEqual(len(inside), 1); self.assertTrue(inside[0].name.startswith('out-'))
            self.assertEqual((inside[0] / 'keep.bin').read_bytes(), b'k2')

    def test_run_clears_aside(self):
        """作业开头清上次挪开的目录（这次身份删得掉就删）"""
        with tempfile.TemporaryDirectory() as t:
            (Path(t) / '.s2a-stale/out-1').mkdir(parents=True); (Path(t) / '.s2a-stale/out-1/a.bin').write_bytes(b'a')
            with patch.object(oneclick_win, 'ASIDE', None):
                oneclick_win.Run(t)
                self.assertEqual(oneclick_win.ASIDE, Path(t) / '.s2a-stale')
            self.assertFalse((Path(t) / '.s2a-stale').exists())


class StepRc(unittest.TestCase):
    def test_passthrough(self):
        with tempfile.TemporaryDirectory() as d:
            run = oneclick_win.Run(d)
            for rc, want in ((75, 75), (3, 3), (2, 1), (1, 1)):
                with self.assertRaises(oneclick_win.Fail) as e:
                    run.sh([sys.executable, '-c', f'import sys; print("桩"); sys.exit({rc})'], 'x.log')
                self.assertEqual(e.exception.code, want, f'子步骤退 {rc}')
            run.timing.close()


class LogReason(unittest.TestCase):
    # #754：子步骤失败时原因以 Python 异常那一行开头、保住它；后面的附注（清理也失败）放得下就带上。原先取末 3 行末 300 字，附注把原异常挤掉
    def test_exception_line_kept_before_notes(self):
        tb = ('Traceback (most recent call last):\n  File "x.py", line 1, in <module>\n'
              "OSError: [WinError 145] 目录不是空的。: 'C:\\w\\v.tmp\\.romfs.intern\\arc'\n"
              + ''.join(f"（随后的清理 rename_dir(a, b) 也失败：FileExistsError(17, '当文件已存在时，无法创建该文件。')；以上面的原错误为准）\n" for _ in range(3)))
        got = oneclick_win.log_reason(tb)
        self.assertTrue(got.startswith("OSError: [WinError 145] 目录不是空的。"), got)
        self.assertIn("也失败：FileExistsError", got)

    def test_no_exception_keeps_last_three_lines(self):
        self.assertEqual(oneclick_win.log_reason("a\nb\nc\nd\n"), "b / c / d")

    def test_red_line_keeps_its_head(self):
        # D-Z2VA：直连库出库失败的红行把 .NET 异常头放在前面、build.log 末尾的调用栈放在后面，一行近 2 KB。原先取末 3 行末 300 字，
        #   玩家只看到一串「at Build.UnityFlush…」，异常类型和消息全丢。期望：取最后一条红行，开头的异常头保住，末尾的日志路径也在
        stack = ' ⏎ '.join(f'   at Frame{i}() + 0x{i:x}' for i in range(40))
        red = ('[直连库] 🔴 出库失败 rc=1：Unhandled exception. System.AggregateException: One or more errors occurred. (磁盘读错误)'
               f'：dsh_batch.py 退出码 1：{stack}（F:/c/work.stage.1/build.log）')
        got = oneclick_win.log_reason(f'[直连库] 第 1 步\n{red}\n[直连库] 收尾\n')
        self.assertTrue(got.startswith('[直连库] 🔴 出库失败 rc=1：Unhandled exception. System.AggregateException'), got)
        self.assertIn('磁盘读错误', got)
        self.assertTrue(got.endswith('build.log）'), got)
        self.assertLessEqual(len(got), 600)


class Product(unittest.TestCase):
    @unittest.skipUnless(os.name == 'nt', 'UNC product behavior is Windows-only')
    def test_unc_product_source_is_copied_not_junctioned(self):
        import _winapi
        with tempfile.TemporaryDirectory() as t:
            dst = Path(t) / 'product'
            src = r'\\server\share\games\title\roots'
            with patch.object(oneclick_win, 'WIN', True), \
                 patch.object(_winapi, 'CreateJunction') as create, \
                 patch.object(oneclick_win.shutil, 'copytree') as copytree:
                oneclick_win.junction(dst, src)
            create.assert_not_called()
            copytree.assert_called_once_with(src, dst)

    def test_links_not_copies(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); cur = t / 'ver'; (cur / 'romfs').mkdir(parents=True)
            (cur / 'pkg').mkdir(); (cur / 'romfs/a.bin').write_bytes(b'x'); (cur / 'aoc.tsv').write_text('1\n'); dl = t / 'dlib'; dl.mkdir()
            run = oneclick_win.Run(t / 'out')
            try: w = oneclick_win.product(run, cur, dl)
            finally: run.timing.close()
            self.assertTrue(os.path.islink(w / 'romfs') or os.path.isjunction(w / 'romfs'))
            self.assertEqual(os.path.realpath(w / 'shaders/direct'), os.path.realpath(dl))
            self.assertEqual(sorted(p.name for p in (w / 'shaders').iterdir()), ['direct'])
            self.assertFalse((w / 'pkg').exists()); self.assertEqual((w / 'aoc.tsv').read_text(), '1\n')
            self.assertEqual((w / 'romfs/a.bin').read_bytes(), b'x')

    def test_romfs_image_linked_not_copied(self):
        # 12-10 Linux（WSL ext4）一款 26 GB RomFS 的游戏：组工作根把现行版本的 romfs.std 当普通文件 shutil.copy2 整份实拷，出包峰值多占一份写满盘。
        #   期望手写：没有块克隆时（Linux 平台、FICLONE 报不支持）工作根里的 romfs.std 与现行版本那份是同一个文件（硬链接、链接数 2）、字节相同；
        #   别的普通文件（aoc.tsv）照旧是独立的一份
        import errno, fcntl
        from pack.orch import roots as orch_roots
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); cur = t / 'ver'; cur.mkdir()
            (cur / 'romfs.std').write_bytes(bytes(range(256)) * 9); (cur / 'aoc.tsv').write_text('1\n')
            run = oneclick_win.Run(t / 'out')
            try:
                with patch.object(orch_roots.sys, 'platform', 'linux'), patch.object(fcntl, 'ioctl', side_effect=OSError(errno.EOPNOTSUPP, 'no reflink')):
                    w = oneclick_win.product(run, cur, None)
            finally: run.timing.close()
            self.assertTrue(os.path.samefile(w / 'romfs.std', cur / 'romfs.std'))
            self.assertEqual(os.stat(cur / 'romfs.std').st_nlink, 2)
            self.assertEqual((w / 'romfs.std').read_bytes(), bytes(range(256)) * 9)
            self.assertFalse(os.path.samefile(w / 'aoc.tsv', cur / 'aoc.tsv'))

    def test_stale_generic_shaders_not_shipped(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); cur = t / 'ver'; (cur / 'shaders/gal').mkdir(parents=True)
            (cur / 'shaders/direct').mkdir(); (cur / 'shaders/old.bin').write_bytes(b'legacy')
            dl = t / 'dlib'; dl.mkdir(); (dl / 'lib.idx').write_bytes(b'direct')
            run = oneclick_win.Run(t / 'out')
            try: w = oneclick_win.product(run, cur, dl)
            finally: run.timing.close()
            self.assertEqual(sorted(p.name for p in (w / 'shaders').iterdir()), ['direct'])
            self.assertEqual((w / 'shaders/direct/lib.idx').read_bytes(), b'direct')
            self.assertTrue((cur / 'shaders/old.bin').is_file())

    def test_early_product_without_shader_directory(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); cur = t / 'ver'; (cur / 'exefs').mkdir(parents=True)
            (cur / 'exefs/main').write_bytes(b'synthetic')
            run = oneclick_win.Run(t / 'out')
            try: w = oneclick_win.product(run, cur, None)
            finally: run.timing.close()
            self.assertEqual(list((w / 'shaders').iterdir()), [])
            self.assertEqual((w / 'exefs/main').read_bytes(), b'synthetic')


class MultiProgram(unittest.TestCase):   # 多程序合集（11-06 索尼克×夏特 世代重启 ExecuteProgram(1)）：序号 1..n-1 各走完整出包、组到 <工作根>/programs/<序号>
    #   期望手写：支数 2 + Mac 目标 → 解包序号 [0, 1]、款 [t…000, t…001]、直连库输出 [direct, direct_p1]、第 2 次组根落 product/programs/1；
    #   单程序（unpack.tsv 没有 programs 行）→ 只解序号 0；iOS 目标 → 同 Mac 出全部序号、到出 ipa 为止、不打【红】
    def setUp(self):
        self.t = Path(tempfile.mkdtemp()); self.calls = []
        self.saved = {n: getattr(oneclick_win, n) for n in ('env_items', 'unpack', 'host_decoder_gate', 'glslc_gate', 'stages', 'direct', 'product', 'ipa')}
        oneclick_win.env_items = lambda target, shell: [('python', True, '')]
        def unpack(run, sources, title_id, program_index=0):
            self.calls.append(('unpack', program_index)); x = self.t / f'x{program_index}'; x.mkdir(exist_ok=True)
            (x / 'unpack.tsv').write_text(f'title_id\t0100abcd0000000{program_index}\n' + (self.multi if program_index == 0 else ''), encoding='utf-8')
            return x, f'0100ABCD0000000{program_index}', self.t / 'src'
        oneclick_win.unpack = unpack
        oneclick_win.host_decoder_gate = lambda run, x: None; oneclick_win.glslc_gate = lambda run, x: None
        def stages(run, game, x, src, own=False): self.calls.append(('stages', game)); return self.t / game
        oneclick_win.stages = stages
        def direct(run, cur, target, jobs, tid=None, name='direct'): self.calls.append(('direct', name)); return self.t / name
        oneclick_win.direct = direct
        def product(run, cur, dlib, w=None):
            w = w or self.t / 'out/pkg/product'; w.mkdir(parents=True, exist_ok=True); self.calls.append(('product', os.path.relpath(w, self.t / 'out/pkg'))); return w
        oneclick_win.product = product
        oneclick_win.ipa = lambda run, w, game, shell, bundle_id, suffix='': (_ for _ in ()).throw(AssertionError('Mac 目标不该出 ipa'))
    def tearDown(self):
        for n, f in self.saved.items(): setattr(oneclick_win, n, f)
    def test_mac_two_programs(self):
        self.multi = 'programs\t2\nprogram_index\t0\n'
        rc = oneclick_win.main(['src', '--out', str(self.t / 'out'), '--target', 'mac'])
        self.assertEqual(rc, 0)
        self.assertEqual(self.calls, [('unpack', 0), ('stages', 't0100abcd00000000'), ('direct', 'direct'), ('product', 'product'),
                                      ('unpack', 1), ('stages', 't0100abcd00000001'), ('direct', 'direct_p1'), ('product', os.path.join('product', 'programs', '1'))])
    def test_single_program(self):
        self.multi = ''
        rc = oneclick_win.main(['src', '--out', str(self.t / 'out'), '--target', 'mac'])
        self.assertEqual(rc, 0); self.assertEqual([c for c in self.calls if c[0] == 'unpack'], [('unpack', 0)])
    def test_ios_all_programs(self):   # 11-06 维护者：iPhone 是主平台，iOS 包同 Mac 带全部序号（外置镜像包 p<n>/、App programs/<n>/、资源包 programs/<n>/ 由 ship_ext / pkg_srcs 组）
        self.multi = 'programs\t2\nprogram_index\t0\n'
        oneclick_win.ipa = lambda run, w, game, shell, bundle_id, suffix='': (_ for _ in ()).throw(RuntimeError('到 ipa 为止'))
        import io, contextlib
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf), self.assertRaises(RuntimeError): oneclick_win.main(['src', '--out', str(self.t / 'out'), '--target', 'ios'])
        self.assertEqual([c for c in self.calls if c[0] in ('unpack', 'direct', 'product')],
                         [('unpack', 0), ('direct', 'direct'), ('product', 'product'), ('unpack', 1), ('direct', 'direct_p1'), ('product', os.path.join('product', 'programs', '1'))])
        self.assertNotIn('【红】多程序合集', buf.getvalue())
    def from_extract_run(self, argv):   # 共用解包目录（作业层 --from-extract）里只有序号 0
        x0 = self.t / 'shared'; x0.mkdir(exist_ok=True)
        (x0 / 'unpack.tsv').write_text('title_id\t0100abcd00000000\nprograms\t2\nprogram_index\t0\n', encoding='utf-8')
        saved, seen = oneclick_win.from_extract, {}
        oneclick_win.from_extract = lambda run, d: (x0, '0100ABCD00000000', self.t / 'nosrc')
        real_unpack = oneclick_win.unpack
        def unpack(run, sources, title_id, program_index=0): seen[program_index] = (list(sources), title_id); return real_unpack(run, sources, title_id, program_index)
        oneclick_win.unpack = unpack
        import io, contextlib
        buf = io.StringIO()
        try:
            with contextlib.redirect_stdout(buf): rc = oneclick_win.main(['--from-extract', str(x0), '--out', str(self.t / 'out'), '--target', 'mac', *argv])
        finally: oneclick_win.from_extract = saved
        return rc, seen, buf.getvalue()
    def test_from_extract_with_sources(self):   # #613：作业层把原件跟在 --from-extract 后面给 → 序号 1 从这些原件解（期望手写：序号 1 收到给的原件与游戏号、不打【红】）
        rc, seen, out = self.from_extract_run(['--title-id', '0100ABCD00000000', 'a.xci', 'b.nsp'])
        self.assertEqual((rc, seen), (0, {1: (['a.xci', 'b.nsp'], '0100ABCD00000000')}))
        self.assertNotIn('【红】', out)
    def test_from_extract_without_sources(self):   # 没给原件：照旧报红说清缺什么，不解
        rc, seen, out = self.from_extract_run([])
        self.assertNotEqual(rc, 0); self.assertEqual(seen, {}); self.assertIn('原件没一起给', out)

class SeedAoc(unittest.TestCase):   # ④ 播种与轻阶段带 S2A_SEED_AOC=1（同 oneclick.sh 私有产物根）：Switch 2 导出的 DLC 只在解包目录里
    def test_seed_env(self):
        with tempfile.TemporaryDirectory() as t:
            t = Path(t); run = oneclick_win.Run(t / 'out'); seen = {}
            def sh(args, log, env=None, ok=(0,), cwd=None): seen[log] = ((env or {}).get('S2A_SEED_AOC'), (env or {}).get('S2A_NX_UNPACK')); return 0
            run.sh = sh
            (t / 'out/roots/tx@v1').mkdir(parents=True); (t / 'out/roots/tx@现行').write_text('tx@v1\n')   # 现行指针文件
            tool = t / 'out/bin/nx_unpack_abc/nx_unpack.exe'
            with patch.object(oneclick_win, "nx_unpack", lambda r: tool):
                oneclick_win.stages(run, 'tx', t / 'x', t / 'src')
            # ⑤ 轻阶段（追加内容解包 stages._nxu）拿本单选定的同一份 nx_unpack（11-09 Windows 出包机：两处各认各的 bin 目录，身份一变轻阶段退 75）
            self.assertEqual(seen.get('seed.log'), ('1', str(tool))); self.assertEqual(seen.get('light.log'), ('1', str(tool)))


class Events(unittest.TestCase):   # ⑥ ⑦ ⑧ 机器读事件流与 --from-extract（满屏补丁线启动器后端 pack/jobs/ipa.py 直接读 result）
    def setUp(self):
        self.t = Path(tempfile.mkdtemp()); x = self.t / 'ex'; (x / 'exefs').mkdir(parents=True); (x / 'exefs/main').write_bytes(b'm')
        (x / 'unpack.tsv').write_text('title_id\t0100abcd00000000\n'); self.x = x
        cur = self.t / 'cur'; cur.mkdir(); (cur / 'aoc.log').write_text('追加内容缺\tdlc 乙.nsp\n追加内容缺\t\n其它\tx\n', encoding='utf-8'); self.cur = cur
        self.saved = {n: getattr(oneclick_win, n) for n in ('env_items', 'unpack', 'host_decoder_gate', 'stages', 'direct', 'product', 'ipa')}
        oneclick_win.env_items = lambda target, shell: [('python', True, '')]
        oneclick_win.unpack = lambda *a: self.fail('--from-extract 不该调解包')
        oneclick_win.host_decoder_gate = lambda run, x: run.step('判游戏解码器', lambda: None)
        self.own = []   # 播种搬不搬 RomFS（11-06）：--from-extract 是别人的目录，必须 own=False
        oneclick_win.stages = lambda run, game, x, src, own=False: (self.own.append(own), run.step('八个轻阶段', lambda: self.cur))[1]
        oneclick_win.direct = lambda run, cur, target, jobs, tid=None, name='direct': run.step('抽取 + 直连库', lambda: self.t / 'dlib')
        def product(run, cur, dlib, w=None):
            w = self.t / 'w'; (w / 'pkg/pack/sub').mkdir(parents=True, exist_ok=True); (w / 'pkg/pack/a.pak').write_bytes(b'1'); (w / 'pkg/pack/sub/b.pak').write_bytes(b'2'); return w
        oneclick_win.product = product
        def ipa(run, w, game, shell, bundle_id, suffix=''):
            import plistlib, zipfile
            self.suffix = suffix
            p = w / 'pkg' / f'{game}.ipa'
            with zipfile.ZipFile(p, 'w') as z: z.writestr('Payload/S2Arm.app/Info.plist', plistlib.dumps({'S2ABuildID': 'abc-12345678', 'S2AGraphicsMode': 'direct'}))
            return run.step('ipa 收尾', lambda: (p, '测试游戏'))
        oneclick_win.ipa = ipa
    def tearDown(self):
        for n, f in self.saved.items(): setattr(oneclick_win, n, f)
    def evs(self, f): return [json.loads(l) for l in open(f, encoding='utf-8')]
    def test_events_ok(self):
        ef = self.t / 'ev.jsonl'
        rc = oneclick_win.main(['--from-extract', str(self.x), '--out', str(self.t / 'out'), '--events', str(ef)])
        e = self.evs(ef); st = [x for x in e if x['ev'] == 'stage']; en = [x for x in e if x['ev'] == 'stage_end']; r = e[-1]
        self.assertEqual(rc, 0)
        self.assertEqual([x['name'] for x in st], ['判游戏解码器', '八个轻阶段', '抽取 + 直连库', '组工作根', 'ipa 收尾'][:len(st)] if oneclick_win.WIN else ['八个轻阶段', '抽取 + 直连库', '组工作根', 'ipa 收尾'])
        self.assertEqual([x['k'] for x in st], list(range(1, len(st) + 1))); self.assertTrue(all(x['ok'] for x in en)); self.assertEqual(len(st), len(en))
        self.assertTrue(all('t' in x for x in e))
        self.assertEqual((r['ev'], r['ok'], r['ipa'], r['pack'], r['files'], r['build_id'], r['graphics_mode'], r['aoc_missing']),
                         ('result', True, str(self.t / 'w/pkg/t0100abcd00000000.ipa'), str(self.t / 'w/pkg/pack'), 2, 'abc-12345678', 'direct', ['dlc 乙.nsp']))
        self.assertNotIn('graphics_reason', r)   # 只有直连（11-07）：不再有「仅通用」的原因
        sys.path.insert(0, str(R / 'pack/jobs')); import ipa as jobs_ipa
        self.assertEqual(jobs_ipa.oneclick_result(str(ef)), r)
        self.assertEqual(self.own, [False])   # --from-extract：别人的解包目录，播种不搬 RomFS
    def test_suffix(self):   # ⑨b 纯 Windows 签装（--install）的包桌面名缺省带「Win」；不签装（Windows 出包机替 Mac 出）不带；--suffix 显式给照给
        saved = oneclick_win.install; oneclick_win.install = lambda run, a, p, pk: None
        class NoEarly:
            def __init__(s, *a): pass
            def start(s): return s
            def finish(s): return ({'files': 0, 'elapsed': 0}, None)
        se = oneclick_win.Early; oneclick_win.Early = NoEarly
        try:
            oneclick_win.main(['--from-extract', str(self.x), '--out', str(self.t / 'o1')]); self.assertEqual(self.suffix, '')
            oneclick_win.main(['--from-extract', str(self.x), '--out', str(self.t / 'o2'), '--install', 'U1']); self.assertEqual(self.suffix, 'Win')
            oneclick_win.main(['--from-extract', str(self.x), '--out', str(self.t / 'o3'), '--install', 'U1', '--suffix', '']); self.assertEqual(self.suffix, '')
        finally: oneclick_win.install = saved; oneclick_win.Early = se
    def test_early_wiring(self):
        order = []
        class FakeEarly:
            def __init__(s, run, a, cur, game): order.append(('early_new', game))
            def start(s): order.append('early_start'); return s
            def finish(s): order.append('early_finish'); return (dict(bundle_id='b.T', files=7, elapsed=3), None)
        saved = oneclick_win.Early, oneclick_win.install
        oneclick_win.Early = FakeEarly; oneclick_win.install = lambda run, a, p, pk: order.append('install')
        try:
            ef = self.t / 'ev_early.jsonl'
            rc = oneclick_win.main(['--from-extract', str(self.x), '--out', str(self.t / 'oe'), '--install', 'U1', '--events', str(ef)])
        finally: oneclick_win.Early, oneclick_win.install = saved
        self.assertEqual(rc, 0)
        self.assertEqual(order, [('early_new', 't0100abcd00000000'), 'early_start', 'early_finish', 'install'])
        self.assertTrue(any(e['ev'] == 'early' and e['ok'] and e['files'] == 7 for e in self.evs(ef)))

    def test_early_fail_still_installs(self):
        order = []
        class FakeEarly:
            def __init__(s, *a): pass
            def start(s): return s
            def finish(s): return ({}, 'RuntimeError: 早期包没出成')
        saved = oneclick_win.Early, oneclick_win.install
        oneclick_win.Early = FakeEarly; oneclick_win.install = lambda run, a, p, pk: order.append('install')
        try: rc = oneclick_win.main(['--from-extract', str(self.x), '--out', str(self.t / 'of'), '--install', 'U1'])
        finally: oneclick_win.Early, oneclick_win.install = saved
        self.assertEqual((rc, order), (0, ['install']))

    def test_early_thread_builds_without_direct(self):
        import argparse as ap
        from pack.orch import install_win
        seen = {}
        cur = self.t / 'cur2'; (cur / 'shaders' / 'direct').mkdir(parents=True); (cur / 'exefs').mkdir(); (cur / 'shaders' / 'x.bin').write_bytes(b'1')
        def fake_sub(cmd, **kw):
            import subprocess as sp
            if 'ipa_tail.py' in ' '.join(map(str, cmd)):
                w = Path(cmd[cmd.index('--work') + 1]); seen['dual'] = kw['env'].get('S2A_DUAL'); seen['direct'] = (w / 'shaders' / 'direct').exists()
                (w / 'pkg' / 'pack').mkdir(parents=True); (w / 'pkg' / 'pack' / 'a.pak').write_bytes(b'1'); (w / 'pkg' / 't1.ipa').write_bytes(b'ipa')
                return sp.CompletedProcess(cmd, 0, '', '')
            return sp.CompletedProcess(cmd, 0, 'T', '')
        saved = oneclick_win.subprocess.run, install_win.run, oneclick_win.junction
        oneclick_win.product = self.saved['product']   # setUp 换了桩；早装要真的组根逻辑（不联直连库）
        oneclick_win.subprocess.run = fake_sub; install_win.run = lambda ns, say=None: seen.setdefault('ns', ns) and 'b.T'
        oneclick_win.junction = lambda dst, src: Path(dst).mkdir(parents=True, exist_ok=True)
        try:
            run = oneclick_win.Run(self.t / 'oe2')
            a = ap.Namespace(install='U1', name=None, plumesign=None, devpush=None, suffix=None, shell='S', bundle_id=None)
            r, e = oneclick_win.Early(run, a, cur, 't1').start().finish()
        finally: oneclick_win.subprocess.run, install_win.run, oneclick_win.junction = saved
        self.assertIsNone(e); self.assertEqual((seen['dual'], seen['direct']), (None, False))   # 早装件靠工作根不联直连库，不再借 S2A_DUAL=0（11-07 删）
        self.assertEqual((r['bundle_id'], r['files'], seen['ns'].udid), ('b.T', 1, 'U1'))

    def test_from_extract_bad(self):
        os.remove(self.x / 'unpack.tsv'); ef = self.t / 'ev.jsonl'
        rc = oneclick_win.main(['--from-extract', str(self.x), '--out', str(self.t / 'out'), '--events', str(ef)])
        r = self.evs(ef)[-1]
        self.assertEqual((rc, r['ev'], r['ok']), (1, 'result', False)); self.assertIn('unpack.tsv', r['msg'])
    def test_step_fail(self):
        def bad(run, cur, target, jobs, tid=None): return run.step('抽取 + 直连库', lambda: (_ for _ in ()).throw(oneclick_win.Fail('直连库出不了', 3)))
        oneclick_win.direct = bad; ef = self.t / 'ev.jsonl'
        rc = oneclick_win.main(['--from-extract', str(self.x), '--out', str(self.t / 'out'), '--events', str(ef)])
        e = self.evs(ef); end = [x for x in e if x['ev'] == 'stage_end' and x['name'] == '抽取 + 直连库']
        self.assertEqual((rc, end[0]['ok'], e[-1]['ok']), (3, False, False)); self.assertIn('直连库出不了', e[-1]['msg'])

    def test_temp_follows_work_dir(self):   # 11-06：临时文件跟工作目录走，不落系统盘 Temp。走一遍主流程，在直连库那步看子进程拿到的临时目录
        seen = {}
        def peek(run, cur, target, jobs, tid=None):
            seen['env'] = os.environ.get('TMP'); seen['py'] = tempfile.gettempdir()
            seen['child'] = subprocess.run([sys.executable, '-c', 'import tempfile; print(tempfile.gettempdir())'], capture_output=True, text=True).stdout.strip()
            raise oneclick_win.Fail('停在这', 3)
        oneclick_win.direct = peek; out = self.t / 'out_tmp'
        old = {k: os.environ.get(k) for k in ('TMP', 'TEMP', 'TMPDIR')}
        try: oneclick_win.main(['--from-extract', str(self.x), '--out', str(out)])
        finally:
            for k, v in old.items(): (os.environ.__setitem__(k, v) if v is not None else os.environ.pop(k, None))
            tempfile.tempdir = None
        want = str((out / 'tmp').resolve())
        self.assertEqual((os.path.realpath(seen['env']), os.path.realpath(seen['py']), os.path.realpath(seen['child'])), (os.path.realpath(want),) * 3)   # 12-10：路径超套接字线时 TMPDIR 是指回它的短入口

    @unittest.skipIf(os.name == 'nt', 'POSIX 套接字路径')
    def test_long_posix_temp_gets_short_entry(self):   # 12-10：TMPDIR 76–79 字时 CPython 3.14 forkserver bind 超长；期望：超线给短入口、指回工作目录 tmp，真能 bind
        import shutil, socket
        lim = 108 if sys.platform.startswith('linux') else 104
        base = Path(tempfile.mkdtemp(dir='/tmp')); old = {k: os.environ.get(k) for k in ('TMP', 'TEMP', 'TMPDIR')}
        try:
            out = base / ('d' * max(1, lim - 32 - len(str(base)) - 5)); t = Path(out.resolve()) / 'tmp'   # t 长度恰好 = 线
            got = oneclick_win.work_temp(out); e = os.environ['TMPDIR']
            self.assertEqual((len(str(t)) + 32 >= lim, len(e) + 32 < lim, os.path.realpath(e), str(got) == e), (True, True, os.path.realpath(t), True))
            d = Path(e) / 'pymp-abcdefgh'; d.mkdir(); sk = socket.socket(socket.AF_UNIX); sk.bind(str(d / 'sock-0123456789ab')); sk.close()
            self.assertTrue((t / 'pymp-abcdefgh' / 'sock-0123456789ab').exists())   # 套接字实际落在工作目录 tmp
            self.assertEqual(oneclick_win.work_temp(out), got)   # 再调同名、不换
            short = base / 's'; self.assertEqual(oneclick_win.work_temp(short), Path(short.resolve()) / 'tmp')   # 没超线不动
        finally:
            for k, v in old.items(): (os.environ.__setitem__(k, v) if v is not None else os.environ.pop(k, None))
            tempfile.tempdir = None
            if 'got' in locals() and str(got).startswith('/tmp/s2a-t'): os.unlink(got)
            shutil.rmtree(base, ignore_errors=True)

    def test_keep_system_temp(self):   # 排查开关：S2A_KEEP_SYSTEM_TEMP=1 不改环境
        old = os.environ.get('TMP'); os.environ['S2A_KEEP_SYSTEM_TEMP'] = '1'
        try: self.assertIsNone(oneclick_win.work_temp(self.t / 'k')); self.assertEqual(os.environ.get('TMP'), old)
        finally: os.environ.pop('S2A_KEEP_SYSTEM_TEMP', None)

    def test_windows_temp_root_preserves_mapped_drive(self):
        # A: 映射网络库经 Path.resolve() 会变成 UNC；Metal 只读得了映射盘路径。
        mapped = r'A:\_game\_ios\games\Absolum\build\ios'
        with patch.object(oneclick_win, 'WIN', True):
            self.assertEqual(oneclick_win._work_temp_root(mapped), mapped)

    def test_windows_temp_root_reverses_unc_to_mapped_drive(self):
        unc = r'\\192.168.50.250\Database\_game\_ios\games\Absolum\build\ios\work'
        mapped = r'A:\_game\_ios\games\Absolum\build\ios\work'
        with patch.object(oneclick_win, 'WIN', True), \
             patch.object(oneclick_win, '_mapped_network_roots', return_value=[('A:', r'\\192.168.50.250\Database')]):
            self.assertEqual(oneclick_win._work_temp_root(unc), mapped)

    def test_windows_temp_root_requires_share_boundary(self):
        unc = r'\\server\DatabaseBackup\games\x'
        with patch.object(oneclick_win, 'WIN', True), \
             patch.object(oneclick_win, '_mapped_network_roots', return_value=[('A:', r'\\server\Database')]):
            self.assertEqual(oneclick_win._work_temp_root(unc), unc)


class InstallWin(unittest.TestCase):
    def setUp(self):
        # 签名前的配对检查（#1973）问的是本机真实设备服务：其余用例一律当「已配对」，配对本身见 test_pair_*
        self._pair = install_win.has_pair_record; install_win.has_pair_record = lambda udid: True
    def tearDown(self): install_win.has_pair_record = self._pair

    def pair_case(self, record, devpush_body):
        """设备服务里有没有配对记录（True / False / OSError）+ 假 s2a-devpush → (结果或 Fail, 事件顺序, devpush 收到的参数)"""
        body = ("open(a[a.index('-o') + 1] + '.ev', 'w').close()\nprint('Installation complete!')\nz = zipfile.ZipFile(a[a.index('-o') + 1], 'w')\n"
                "z.writestr('Payload/S2Arm.app/Info.plist', b'<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>a.b.T</string></dict></plist>')\nz.close()\n")
        with tempfile.TemporaryDirectory() as d:
            ev = Path(d, 'events'); exe = self.fake(d, f"open({str(ev)!r}, 'a').write('sign\\n')\n" + body)
            dp = Path(d, 's2a-devpush'); dp.write_text(f"#!/usr/bin/env python3\nimport sys\na = sys.argv[1:]\nopen({str(ev)!r}, 'a').write('pair ' + ' '.join(a[:3]) + '\\n')\n" + devpush_body); dp.chmod(0o755)
            def rec(udid):
                if isinstance(record, Exception): raise record
                return record
            old = install_win.mux_devices, install_win.has_pair_record
            install_win.mux_devices = lambda: [('U1', 'USB', 42)]; install_win.has_pair_record = rec
            ns = self.ns(d, exe); ns.devpush = str(dp)
            try:
                try: got = install_win.install_app(ns, say=lambda m: None)
                except install_win.Fail as e: got = e
            finally: install_win.mux_devices, install_win.has_pair_record = old
            return got, (ev.read_text().split('\n')[:-1] if ev.is_file() else [])

    def test_pair_missing_record_pairs_then_signs(self):
        # #1973：设备服务里没有这台的配对记录（Windows 上 Apple Devices 没开时手机点「信任」也不会存）→ 先 s2a-devpush pair、再签名
        got, ev = self.pair_case(False, "print('pair 已配对（新）')\n")
        self.assertEqual(got, 'a.b.T')
        self.assertEqual(ev, ['pair U1 - pair', 'sign'])

    def test_pair_record_present_skips_pairing(self):
        got, ev = self.pair_case(True, "print('不该跑')\n")
        self.assertEqual((got, ev), ('a.b.T', ['sign']))

    def test_pair_refused_reports_pairing_not_signing(self):
        # 手机上点了「不信任」：报 devpush 给的原因、错误码 device_pairing_required，不再去签名（签名只会报更难懂的「没有配对文件」）
        got, ev = self.pair_case(False, "sys.stderr.write('手机上点了「不信任」：拔下数据线再插上，在弹出的框里点「信任」\\n'); sys.exit(1)\n")
        self.assertIsInstance(got, install_win.Fail)
        self.assertEqual(got.err, 'device_pairing_required')
        self.assertIn('不信任', str(got))
        self.assertEqual(ev, ['pair U1 - pair'])

    def test_pair_service_unreadable_goes_on_to_sign(self):
        # 设备服务问不了配对记录：不在这里拦，照常签名，由签名报真原因
        got, ev = self.pair_case(OSError('refused'), "print('不该跑')\n")
        self.assertEqual((got, ev), ('a.b.T', ['sign']))

    def fake(self, d, body):
        f = Path(d, 'plumesign'); f.write_text('#!/usr/bin/env python3\nimport sys, zipfile\na = sys.argv[1:]\n' + body); f.chmod(0o755); return str(f)

    def ns(self, d, exe):
        import argparse
        return argparse.Namespace(ipa=str(Path(d, 'x.ipa')), pack=str(Path(d, 'pack')), udid='U1', name='N', plumesign=exe, devpush=None, full=False,
                                  log=str(Path(d, 'p.log')))

    def test_usb_first(self):
        self.assertEqual(install_win.device_id('U1', [('U1', 'Network', 7), ('U2', 'USB', 3), ('U1', 'USB', 9)]), 9)
        self.assertEqual(install_win.device_id('U1', [('U1', 'Network', 7)]), 7)
        self.assertIsNone(install_win.device_id('U3', [('U1', 'USB', 9)]))
        # D-XHV5：设备服务与 devicectl 的编号写法不同（短横、大小写）也认同一台；空编号不匹配任何一台
        self.assertEqual(install_win.device_id('ab-cd', [('ABCD', 'USB', 5)]), 5)
        self.assertIsNone(install_win.device_id('', [('', 'USB', 5)]))

    def test_plumesign_is_never_taken_from_desktop_or_downloads(self):
        # 11-11 审查：桌面 / 下载里叫 plumesign* 的任意程序不能被拿来执行；其他档都没有时就是找不到（发版随包那份由调用方传）
        with tempfile.TemporaryDirectory() as home:
            for d in ('Desktop', 'Downloads', os.path.join('OneDrive', 'Desktop')):
                Path(home, d).mkdir(parents=True); f = Path(home, d, 'plumesign.exe' if os.name == 'nt' else 'plumesign'); f.write_text('x'); f.chmod(0o755)
            with patch.dict(os.environ, {'HOME': home, 'USERPROFILE': home, 'PATH': '', 'S2A_PLUMESIGN': ''}), \
                 patch.object(install_win.impactor, 'status', return_value={}):
                self.assertIsNone(install_win.plumesign_path())

    def test_missing_plumesign(self):
        with tempfile.TemporaryDirectory() as d:
            old = install_win.plumesign_path; install_win.plumesign_path = lambda g=None: None
            try:
                with self.assertRaises(install_win.Fail) as c: install_win.run(self.ns(d, None), say=lambda m: None)
                self.assertEqual(c.exception.code, 75)
            finally: install_win.plumesign_path = old

    def test_inherited_rust_log_does_not_hide_completion(self):
        # #585：玩家环境里 RUST_LOG=warn → info 级的「Installation complete」被压掉，装好了也判失败。假 plumesign 按 RUST_LOG 决定打不打这行
        with tempfile.TemporaryDirectory() as d:
            exe = self.fake(d, "import os\nif os.environ.get('RUST_LOG') in ('info', 'debug', 'trace'): print('INFO Installation complete')\n")
            with patch.dict(os.environ, {'RUST_LOG': 'warn'}):
                install_win.sign_install(exe, Path(d, 'x.ipa'), 7, None, Path(d, 'p.log'), Path(d, 'o.ipa'))   # 不抛 = 判成功
            self.assertIn('Installation complete', Path(d, 'p.log').read_text(encoding='utf-8'))

    def run_fake(self, body):
        with tempfile.TemporaryDirectory() as d:
            exe = self.fake(d, body); got = {}
            olds = install_win.mux_devices, install_win.push_pack
            install_win.mux_devices = lambda: [('U1', 'USB', 42)]
            install_win.push_pack = lambda udid, bid, pack, devpush=None, full=False, say=None: got.setdefault('push', [udid, bid, pack])   # 推包规则本身在 tests/push_pack_test.py
            try:
                try: return install_win.run(self.ns(d, exe), say=lambda m: None), got, Path(d, 'p.log').read_text()
                except install_win.Fail as e: return e, got, None
            finally: install_win.mux_devices, install_win.push_pack = olds

    def test_not_in_device_service_with_other_installer_signs_only_then_hands_over(self):
        # D-WFBG / D-ST8X：Mac 上手机只在同一 Wi-Fi，设备服务（usbmux）里没有；调用方给了别的装法 → plumesign 只签名（不 --register-and-install），
        #   签好的包交它装、返回签好包里的包名。期望手写
        body = ("print('args', a)\nz = zipfile.ZipFile(a[a.index('-o') + 1], 'w')\n"
                "z.writestr('Payload/S2Arm.app/Info.plist', b'<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>a.b.W</string></dict></plist>')\nz.close()\n")
        with tempfile.TemporaryDirectory() as d:
            exe = self.fake(d, body); handed = []
            old = install_win.mux_devices; install_win.mux_devices = lambda: []
            ns = self.ns(d, exe); ns.fallback_install = lambda p: handed.append(__import__("zipfile").ZipFile(p).namelist())
            try: bid = install_win.install_app(ns, say=lambda m: None)
            finally: install_win.mux_devices = old
            log = Path(d, 'p.log').read_text()
        self.assertEqual(bid, 'a.b.W')
        self.assertEqual(handed, [['Payload/S2Arm.app/Info.plist']])
        self.assertNotIn('--register-and-install', log)

    def test_target_not_listed_is_not_connected(self):
        # D-XHV5：要装的那台不在设备服务里（插着线的是另一台）→ device_not_connected，报错里写出在列的是哪台；不是「要信任电脑」
        with tempfile.TemporaryDirectory() as d:
            exe = self.fake(d, "print('should not run')\n")
            old = install_win.mux_devices
            install_win.mux_devices = lambda: [('OTHER', 'USB', 42)]
            try:
                with self.assertRaises(install_win.Fail) as e:
                    install_win.install_app(self.ns(d, exe), say=lambda m: None)
            finally:
                install_win.mux_devices = old
        self.assertEqual(e.exception.err, 'device_not_connected')
        self.assertIn('OTHER/USB', str(e.exception))

    def test_ok(self):
        body = ("print('args', a)\nprint('Installation complete!')\nz = zipfile.ZipFile(a[a.index('-o') + 1], 'w')\n"
                "z.writestr('Payload/S2Arm.app/Info.plist', b'<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>a.b.TEAM</string></dict></plist>')\nz.close()\n")
        bid, got, log = self.run_fake(body)
        self.assertEqual(bid, 'a.b.TEAM')
        self.assertEqual(got['push'][:2], ['U1', 'a.b.TEAM'])
        self.assertIn("'--udid', '42'", log); self.assertIn("'--custom-name', 'N'", log)
        self.assertNotIn("--custom-identifier", log)   # 没给包名：照旧由 plumesign 定

    def test_given_bundle_is_passed_as_custom_identifier(self):
        # 9401：调用方定的包名（和 Mac 一致的小写团队号）原样交给 plumesign，它就不再自己接大写团队号
        body = ("print('args', a)\nprint('Installation complete!')\nz = zipfile.ZipFile(a[a.index('-o') + 1], 'w')\n"
                "z.writestr('Payload/S2Arm.app/Info.plist', b'<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>io.s2arm.games.abcde12345</string></dict></plist>')\nz.close()\n")
        old_ns = self.ns
        self.ns = lambda d, exe: __import__("argparse").Namespace(**dict(vars(old_ns(d, exe)), bundle="io.s2arm.games.abcde12345"))
        try:
            bid, got, log = self.run_fake(body)
        finally:
            self.ns = old_ns
        self.assertEqual(bid, 'io.s2arm.games.abcde12345')
        self.assertIn("'--custom-identifier', 'io.s2arm.games.abcde12345'", log)

    def test_9401_retries_once_with_the_old_uppercase_spelling(self):
        # #408：Apple 包名不分大小写。这个 Apple ID 早先（0.2.1 及以前 Windows）注册过 io.s2arm.games.<大写团队号>，本机却没记录 →
        #   小写的被拒 9401 → 换大写重试一次，成功就返回大写包名；两次输出都在日志里。假 plumesign：只收大写那个
        body = ("ident = a[a.index('--custom-identifier') + 1]\nprint('try', ident)\n"
                "if ident != 'io.s2arm.games.ABCDE12345':\n"
                "    print(\"Error: Developer API error 9401 (HTTP Some(200)): An App ID with Identifier '\" + ident + \"' is not available.\"); sys.exit(1)\n"
                "print('Installation complete!')\nz = zipfile.ZipFile(a[a.index('-o') + 1], 'w')\n"
                "z.writestr('Payload/S2Arm.app/Info.plist', ('<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>' + ident + '</string></dict></plist>').encode())\nz.close()\n")
        old_ns = self.ns
        self.ns = lambda d, exe: __import__("argparse").Namespace(**dict(vars(old_ns(d, exe)), bundle="io.s2arm.games.abcde12345"))
        try:
            bid, got, log = self.run_fake(body)
        finally:
            self.ns = old_ns
        self.assertEqual(bid, 'io.s2arm.games.ABCDE12345')
        self.assertEqual(got['push'][1], 'io.s2arm.games.ABCDE12345')
        self.assertIn('try io.s2arm.games.abcde12345', log); self.assertIn('try io.s2arm.games.ABCDE12345', log)

    def test_9401_on_both_spellings_reports_app_id_taken(self):
        body = "print(\"Error: Developer API error 9401: An App ID with Identifier 'x' is not available.\")\nsys.exit(1)\n"
        old_ns = self.ns
        self.ns = lambda d, exe: __import__("argparse").Namespace(**dict(vars(old_ns(d, exe)), bundle="io.s2arm.games.abcde12345"))
        try:
            e, got, _ = self.run_fake(body)
        finally:
            self.ns = old_ns
        self.assertIsInstance(e, install_win.Fail); self.assertEqual(e.err, 'app_id_taken'); self.assertNotIn('push', got)

    def test_9401_on_widget_id_installs_without_the_widget(self):
        # 11-18 Windows 实机：这个 Apple ID 早先被不带包名签过一次，主包名被拒、扩展却注册成了 io.s2arm.games.<大写团队号>.widget，
        #   之后小写主包名 + 小写扩展永远在扩展上 9401，旧写法重试又在主包名上 9401。期望（手写）：认出被拒的是 .widget → 去掉 PlugIns/ 用同一个
        #   小写包名再签一次，装上、照常推资源；两次输出都在日志里。假 plumesign：包里有扩展就在扩展包名上 9401，没有就装好
        body = ("pkg = a[a.index('--package') + 1]; ident = a[a.index('--custom-identifier') + 1]\n"
                "has = any('/PlugIns/' in n for n in zipfile.ZipFile(pkg).namelist())\nprint('try', ident, 'widget' if has else 'nowidget')\n"
                "if has:\n"
                "    print(\"Error: Developer API error 9401 (HTTP Some(200)): An App ID with Identifier '\" + ident + \".widget' is not available.\"); sys.exit(1)\n"
                "print('Installation complete!')\nz = zipfile.ZipFile(a[a.index('-o') + 1], 'w')\n"
                "z.writestr('Payload/S2Arm.app/Info.plist', ('<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>' + ident + '</string></dict></plist>').encode())\nz.close()\n")
        old_ns = self.ns
        def ns(d, exe):
            import zipfile
            with zipfile.ZipFile(Path(d, 'w.ipa'), 'w') as z:
                z.writestr('Payload/S2Arm.app/Info.plist', b'x'); z.writestr('Payload/S2Arm.app/PlugIns/S2ArmWidget.appex/Info.plist', b'x')
            return __import__("argparse").Namespace(**dict(vars(old_ns(d, exe)), ipa=str(Path(d, 'w.ipa')), bundle="io.s2arm.games.abcde12345"))
        self.ns = ns
        try:
            bid, got, log = self.run_fake(body)
        finally:
            self.ns = old_ns
        self.assertEqual(bid, 'io.s2arm.games.abcde12345')
        self.assertEqual(got['push'][1], 'io.s2arm.games.abcde12345')
        self.assertIn('try io.s2arm.games.abcde12345 widget', log); self.assertIn('try io.s2arm.games.abcde12345 nowidget', log)
        self.assertNotIn('ABCDE12345', log)   # 不走旧写法重试

    def test_already_registered_device_signs_then_installs(self):
        # #800：Windows 设备号不带横线、苹果存的带横线，plumesign 精确比较认不出已登记的这台 → 再登记被拒 35「already exists on this team」。
        #   期望（手写）：认出这句改成只签名（命令里没有 --register-and-install / --udid）、再 device --install 装签好的包，照常推资源、回包名；
        #   两段输出都在日志里。假 plumesign：带登记参数就报 35；只签名时写出 -o；device --install 打装好
        body = ("print('args', a)\n"
                "if a[0] == 'device': print('INFO Installation complete!'); sys.exit(0)\n"
                "if '--register-and-install' in a:\n"
                "    print(\"Error: Developer API error 35 (HTTP Some(200)): A device with number '00000000-0000000000000000' already exists on this team.\"); sys.exit(1)\n"
                "z = zipfile.ZipFile(a[a.index('-o') + 1], 'w')\n"
                "z.writestr('Payload/S2Arm.app/Info.plist', b'<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>a.b.TEAM</string></dict></plist>')\nz.close()\n")
        bid, got, log = self.run_fake(body)
        self.assertEqual(bid, 'a.b.TEAM')
        self.assertEqual(got['push'][:2], ['U1', 'a.b.TEAM'])
        self.assertIn('already exists on this team', log)
        self.assertIn("'device', '--udid', '42', '--install'", log)
        second = log.split('只签名再装', 1)[1]
        self.assertIn("'sign'", second); self.assertNotIn('--register-and-install', second.split("'device'")[0])

    def test_other_sign_failure_is_not_retried(self):
        body = "print('Error: Developer API error 1100: Your session has expired.')\nsys.exit(1)\n"
        e, got, _ = self.run_fake(body)
        self.assertIsInstance(e, install_win.Fail); self.assertEqual(e.err, 'apple_session_expired'); self.assertNotIn('push', got)

    # #3fc02b 玩家原文（Windows 0.3.7，3 次上传同一句）：plumesign 取 anisette 时 DNS 解析失败
    ANISETTE_DNS = ("Error: Anisette error: Request Error error sending request for url (https://mac-ani.jkcoxson.com/v3/client_info)\n\nCaused by:\n"
                    "    0: Request Error error sending request for url (https://mac-ani.jkcoxson.com/v3/client_info)\n"
                    "    1: error sending request for url (https://mac-ani.jkcoxson.com/v3/client_info)\n    2: client error (Connect)\n    3: dns error\n"
                    "    4: 不知道这样的主机。 (os error 11001)")

    def test_signing_server_unreachable_retried_once(self):
        # 期望（手写）：第一次连不上签名服务器 → 等一下原样再签一次；第二次成了就照常推包、回包名，两次输出都在日志里
        body = ("import os\nmark = os.path.join(os.path.dirname(sys.argv[0]), 'tried')\n"
                "if not os.path.exists(mark):\n    open(mark, 'w').close(); print(%r); sys.exit(1)\n"
                "print('Installation complete!')\nz = zipfile.ZipFile(a[a.index('-o') + 1], 'w')\n"
                "z.writestr('Payload/S2Arm.app/Info.plist', b'<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>a.b.TEAM</string></dict></plist>')\nz.close()\n") % self.ANISETTE_DNS
        with patch.object(install_win, 'RETRY_WAIT', 0):
            bid, got, log = self.run_fake(body)
        self.assertEqual(bid, 'a.b.TEAM'); self.assertEqual(got['push'][:2], ['U1', 'a.b.TEAM'])
        self.assertIn('os error 11001', log); self.assertIn('连不上签名服务器：重试', log)

    def test_signing_server_unreachable_twice_reports_code(self):
        # 期望（手写）：两次都连不上 → 以 signing_server_unreachable 失败（不再是 device_install_failed），不推包
        body = "print(%r)\nsys.exit(1)\n" % self.ANISETTE_DNS
        with patch.object(install_win, 'RETRY_WAIT', 0):
            e, got, _ = self.run_fake(body)
        self.assertIsInstance(e, install_win.Fail); self.assertEqual(e.err, 'signing_server_unreachable'); self.assertNotIn('push', got)
        self.assertIn('os error 11001', str(e))

    def test_signing_server_unreachable_then_panic_keeps_code(self):
        # 诊断#3fc02b D-5A5K（Windows 0.4.0）：第一次 Anisette 连不上，重试那次 plumesign 直接 panic、输出里认不出原因。
        #   期望（手写）：仍以 signing_server_unreachable 失败（报第一次的原话），不落回 device_install_failed，不推包
        body = ("import os\nmark = os.path.join(os.path.dirname(sys.argv[0]), 'tried')\n"
                "if not os.path.exists(mark):\n    open(mark, 'w').close(); print(%r); sys.exit(1)\n"
                "print(\"thread 'main' (6788) panicked at 3rdparty/omnisette/src/remote_anisette_v3.rs:521:21:\\nexplicit panic\\n"
                "note: run with `RUST_BACKTRACE=1` environment variable to display a backtrace\"); sys.exit(101)\n") % self.ANISETTE_DNS
        with patch.object(install_win, 'RETRY_WAIT', 0):
            e, got, log = self.run_fake(body)
        self.assertIsInstance(e, install_win.Fail); self.assertEqual(e.err, 'signing_server_unreachable'); self.assertNotIn('push', got)
        self.assertNotIn('RUST_BACKTRACE', str(e)); self.assertIn('os error 11001', str(e))

    def test_legacy_case_bundle(self):
        self.assertEqual(install_win.legacy_case_bundle('io.s2arm.games.abcde12345'), 'io.s2arm.games.ABCDE12345')
        for other in (None, 'io.s2arm.games.ABCDE12345', 'io.s2arm.games.0123456789', 'io.s2arm.games.abcde12345.dev', 'a.b.c'):
            self.assertIsNone(install_win.legacy_case_bundle(other))   # 已是大写 / 纯数字没有大小写之分 / 开发后缀 / 不是容器包名：不重试

    def test_login_rejected(self):
        e, got, _ = self.run_fake("print('Error: Apple rejected -80046')\nsys.exit(1)\n")
        self.assertIsInstance(e, install_win.Fail); self.assertEqual(e.err, 'login_identity_rejected'); self.assertNotIn('push', got)




class ExfatAndroid(unittest.TestCase):
    def setUp(self):
        from pack.orch import roots
        import shutil
        self.roots = roots
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.out = Path(tmp.name)
        self.x = self.out / 'extract'
        (self.x / 'exefs').mkdir(parents=True)
        self.data = RomfsOneCopy.tiny_std('data.bin', b'payload')
        (self.x / 'romfs.std').write_bytes(self.data)
        self.enterContext(patch.dict(os.environ, S2A_PACK_PLAT='android', S2A_DUAL='0',
                                     S2A_EXFAT_HANDOFF='1', S2A_ROOTS_PLAIN='1'))
        self.enterContext(patch.object(roots, 'exfat', return_value=True, create=True))
        self.enterContext(patch.object(oneclick_win, 'WIN', True))
        self.enterContext(patch.object(roots, '_hardlink', return_value=False))
        self.enterContext(patch.object(oneclick_win, 'junction', lambda dst, src: shutil.copytree(src, dst)))

    def test_private_chain(self):
        from pack.orch import refresh
        run = oneclick_win.Run(self.out)
        self.addCleanup(run.timing.close)
        with oneclick_win.android_workspace(run, self.x):
            store = self.roots.Roots(run.scratch, scratch=run.scratch)
            cur = refresh.seed(store, 'test', self.x)
            # 两个只读阶段、一次中止重试、组工作根。输入外始终只有一份。
            for tag in ('light', 'retry', 'profile'):
                tx = store.begin('test', tag)
                self.assertEqual((tx.path / 'romfs.std').read_bytes(), self.data)
                self.assertEqual(len(list(run.scratch.rglob('romfs.std'))), 1, tag)
                if tag == 'retry':
                    tx.abort()
                    self.assertEqual((cur / 'romfs.std').read_bytes(), self.data)
                else:
                    cur = tx.commit()
            tx = store.begin('test', 'writer', own_romfs=True)
            (tx.path / 'romfs.std').write_bytes(b'private')
            self.assertEqual((cur / 'romfs.std').read_bytes(), self.data)
            tx.abort()
            w = oneclick_win.product(run, cur, None)
            self.assertEqual((w / 'romfs.std').read_bytes(), self.data)
            self.assertEqual(len(list(self.out.rglob('romfs.std'))), 2)
        self.assertEqual(list(self.out.rglob('romfs.std')), [self.x / 'romfs.std'])
        self.assertEqual((self.x / 'romfs.std').read_bytes(), self.data)

    def test_other_roots_and_pins(self):
        from pack.orch import refresh
        store = self.roots.Roots(self.out / '.android-roots-test')
        cur = refresh.seed(store, 'test', self.x)
        for name, private, pinned in [('normal', False, False), ('reader', True, True)]:
            store = self.roots.Roots(store.path, scratch=store.path if private else None)
            with patch.object(store, '_pinned', return_value=pinned):
                tx = store.begin('test', name)
                self.assertEqual((cur / 'romfs.std').read_bytes(), self.data)
                self.assertEqual((tx.path / 'romfs.std').read_bytes(), self.data)
                tx.abort()

    def test_pack_handoff(self):
        # 两次打包用同一份字节。只读阶段的最后一份交给 pack，外部输入永远不能交。
        import importlib.util
        from pack.targets.android import package
        spec = importlib.util.spec_from_file_location('android_make_pack', R / 'android/tools/make_pack.py')
        packer = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(packer)
        nacp = self.x / 'control.nacp'
        nacp.write_bytes(bytes(0x3038) + (1).to_bytes(8, 'little'))
        scratch = (self.out / '.android-roots-test').resolve()
        product = scratch / 'product'
        product.mkdir(parents=True)
        for directory in (product, self.x):
            (directory / 'unpack.tsv').write_bytes(b'title_id\t0000000000000001\n')
        expected = None
        for mode in ('external', 'bake', 'busy', 'private'):
            with self.subTest(mode=mode), patch.dict(os.environ, S2A_ANDROID_SCRATCH=str(scratch),
                                                     S2A_VULKAN_PROFILE='profile' if mode == 'bake' else ''):
                source = (self.x if mode == 'external' else product) / 'romfs.std'
                if mode != 'external': source.write_bytes(self.data)
                target = scratch / 'pack'
                with contextlib.ExitStack() as stack:
                    if mode == 'busy': stack.enter_context(patch.object(Path, 'rename', side_effect=PermissionError))
                    packer.write_pack(str(target), [('romfs.std', str(source)), ('ctl/control.nacp', str(nacp))])
                self.assertEqual((target / 'romfs.std').read_bytes(), self.data)
                self.assertEqual(source.exists(), mode != 'private', mode)
                if source.exists(): self.assertEqual(source.read_bytes(), self.data)
                raw = (target / 'index.tsv').read_bytes()
                package.image_pack(package.load_img(), source.parent, target, [])
                actual = (raw, (target / 'game.img').read_bytes(), (target / 'index.tsv').read_bytes())
                if expected is None: expected = actual
                self.assertEqual(actual, expected)
                target.rename(scratch / mode)
        self.assertEqual((self.x / 'romfs.std').read_bytes(), self.data)

    def test_failure_and_parallel_jobs(self):
        from pack.orch import refresh
        import errno
        a, b = oneclick_win.Run(self.out), oneclick_win.Run(self.out)
        self.addCleanup(a.timing.close)
        self.addCleanup(b.timing.close)
        with oneclick_win.android_workspace(a, self.x):
            first = a.scratch
            with self.assertRaises(KeyboardInterrupt), oneclick_win.android_workspace(b, self.x):
                second = b.scratch
                self.assertNotEqual(first, second)
                for job in (first, second):
                    store = self.roots.Roots(job, scratch=job)
                    cur = refresh.seed(store, 'test', self.x)
                with patch.object(store, '_shards', side_effect=OSError(errno.ENOSPC, 'full')):
                    with self.assertRaises(OSError) as error:
                        store.begin('test', 'fail')
                    self.assertEqual(error.exception.errno, errno.ENOSPC)
                self.assertEqual((cur / 'romfs.std').read_bytes(), self.data)
                self.assertEqual((store.begin('test', 'retry').commit() / 'romfs.std').read_bytes(), self.data)
                raise KeyboardInterrupt
            self.assertFalse(second.exists())
            self.assertEqual(next(first.rglob('romfs.std')).read_bytes(), self.data)
        self.assertFalse(first.exists())
        self.assertEqual((self.x / 'romfs.std').read_bytes(), self.data)

    def test_abort_rename_back_fails(self):
        """中止时镜像改名放不回去：镜像不丢、不盖住起因、工作根不出缺 RomFS 的包"""
        from pack.orch import refresh
        run = oneclick_win.Run(self.out)
        self.addCleanup(run.timing.close)
        with oneclick_win.android_workspace(run, self.x):
            store = self.roots.Roots(run.scratch, scratch=run.scratch)
            cur = refresh.seed(store, 'test', self.x)
            tx = store.begin('test', 'stage')
            err = io.StringIO()
            with patch.object(self.roots, 'rename_dir', side_effect=PermissionError(13, 'busy')), contextlib.redirect_stderr(err):
                with self.assertRaisesRegex(RuntimeError, '起因'):   # 同 stages.py 各阶段的写法：except 里 abort，再抛起因
                    try:
                        raise RuntimeError('起因')
                    except BaseException:
                        tx.abort()
                        raise
            self.assertIn('没能放回', err.getvalue())
            self.assertEqual((tx.path / 'romfs.std').read_bytes(), self.data)
            with self.assertRaisesRegex(oneclick_win.Fail, 'RomFS 镜像'):
                oneclick_win.product(run, cur, None)
        self.assertEqual((self.x / 'romfs.std').read_bytes(), self.data)

    def test_interrupt_right_after_handoff(self):
        """改名刚做完、还没返回就被打断：abort 照样放回现行版本，不随半成品一起删"""
        from pack.orch import refresh
        run = oneclick_win.Run(self.out)
        self.addCleanup(run.timing.close)
        with oneclick_win.android_workspace(run, self.x):
            store = self.roots.Roots(run.scratch, scratch=run.scratch)
            cur = refresh.seed(store, 'test', self.x)
            real = store.handoff
            def broken(source, dest):
                self.assertTrue(real(source, dest))
                raise KeyboardInterrupt
            with patch.object(store, 'handoff', broken), self.assertRaises(KeyboardInterrupt):
                store.begin('test', 'stage')
            self.assertEqual((cur / 'romfs.std').read_bytes(), self.data)

    def test_dead_work_swept(self):
        """强杀留下的临时根下一单开头清；还活着的、没有记录的、链接不碰；收尾删不掉不算失败"""
        gone = subprocess.Popen([sys.executable, '-c', ''])
        gone.wait()
        def make(name, owner):
            d = self.out / ('.android-roots-' + name)
            (d / 'test@v1').mkdir(parents=True)
            (d / 'test@v1/romfs.std').write_bytes(b'x')
            if owner is not None: (d / '.owner').write_text(owner, encoding='utf-8')
            return d
        me = self.roots.process_start(os.getpid())
        self.assertTrue(me)
        dead = make('dead', f'{gone.pid} Mon Jan  1 00:00:00 2024\n')
        reused = make('reused', f'{os.getpid()} Mon Jan  1 00:00:00 2024\n')   # 同号、起始时刻不同 = 另一个进程
        alive = make('alive', f'{os.getpid()} {me}\n')
        blank = make('blank', None)
        run = oneclick_win.Run(self.out)
        self.addCleanup(run.timing.close)
        with oneclick_win.android_workspace(run, self.x):
            self.assertEqual([d.exists() for d in (dead, reused, alive, blank)], [False, False, True, True])
            self.assertEqual((run.scratch / '.owner').read_text(encoding='utf-8'), f'{os.getpid()} {me}\n')
            mine = run.scratch
            oneclick_win.sweep_android_work(self.out)   # 另一单同时起：不清正在用的
            self.assertTrue(mine.is_dir())
        self.assertFalse(mine.exists())
        stuck = make('stuck', f'{gone.pid} Mon Jan  1 00:00:00 2024\n')
        err = io.StringIO()
        with patch.object(self.roots, 'remove_owned', side_effect=PermissionError(13, 'busy')), contextlib.redirect_stderr(err):
            oneclick_win.sweep_android_work(self.out)
        self.assertTrue(stuck.is_dir())
        self.assertIn('没删干净', err.getvalue())

    def test_opt_out(self):
        run = oneclick_win.Run(self.out)
        self.addCleanup(run.timing.close)
        for fs, flag in [(False, '1'), (True, '0')]:
            with patch.object(self.roots, 'exfat', return_value=fs), patch.dict(os.environ, S2A_EXFAT_HANDOFF=flag):
                with oneclick_win.android_workspace(run, self.x):
                    self.assertIsNone(run.scratch)


class RomfsOneCopy(unittest.TestCase):
    """12-11 出包占盘按读码定：RomFS 镜像从解包到资源包只留一份数据。一个小游戏走 iPhone 出包里碰 RomFS 的每一步——
    播种（pack/orch/refresh.py seed）→ 轻阶段换版本（pack/orch/roots.py 事务）→ 组工作根（oneclick_win.product）→ 资源包（pack/pack.py）
    → 资源包核对（pack/verify.py）→ 单文件镜像（pack/romfs_image.py）→ 虚拟 IMG（pack/img.py convert --virtual，同启动器交付）。
    期望手写：各阶段的 romfs.std 都与解包那份是同一份数据（同一 inode，或克隆共用同一物理块）；整个工作目录按「同一份数据只算一次」
    合计的字节 ≤ RomFS 镜像 + 64 KB（其余文件都是几十字节的元数据）——任何一步整份实拷都多出 1 MB、红。
    反证：pack.py 的 Linux 分支原先 shutil.copy2 整份实拷；本机上把它换回实拷时本例红（见 test_pack_py_linux_links）"""
    SIZE = 1 << 20

    @staticmethod
    def tiny_std(name, payload):   # 按标准 RomFS 公开格式手写的最小镜像（同 pack/jobs/tests/test_android_export.py tiny_std）
        import struct
        nm = name.encode(); nmp = nm + b'\0' * (-len(nm) % 4)
        dmeta = struct.pack('<6I', 0, 0xFFFFFFFF, 0xFFFFFFFF, 0, 0xFFFFFFFF, 0)
        fmeta = struct.pack('<IIQQII', 0, 0xFFFFFFFF, 0, len(payload), 0xFFFFFFFF, len(nm)) + nmp
        dho, dmo = 0x50, 0x54; fho = dmo + len(dmeta); fmo = fho + 4; data = 0x200
        b = struct.pack('<10Q', 0x50, dho, 4, dmo, len(dmeta), fho, 4, fmo, len(fmeta), data) + struct.pack('<I', 0) + dmeta + struct.pack('<I', 0) + fmeta
        return b + b'\0' * (data - len(b)) + payload

    @staticmethod
    def data_id(p):
        """同一份数据的标识：(设备, inode)；克隆（inode 不同、块共用）按第一块的物理地址认——macOS F_LOG2PHYS_EXT、Linux FIEMAP"""
        import fcntl, struct
        st = os.stat(p)
        fd = os.open(p, os.O_RDONLY)
        try:
            if sys.platform == 'darwin':
                return ('phys', st.st_dev, struct.unpack('=Iqq', fcntl.fcntl(fd, 65, struct.pack('=Iqq', 0, 4096, 0)))[2])
            if sys.platform.startswith('linux'):
                buf = bytearray(struct.pack('=QQIIII', 0, 4096, 0, 0, 1, 0) + b'\0' * 56)
                try: fcntl.ioctl(fd, 0xC020660B, buf)
                except OSError: return ('ino', st.st_dev, st.st_ino)   # 不支持 FIEMAP（tmpfs 等）：只认同一 inode
                if struct.unpack_from('=I', buf, 20)[0]: return ('phys', st.st_dev, struct.unpack_from('=Q', buf, 40)[0])
            return ('ino', st.st_dev, st.st_ino)
        finally: os.close(fd)

    def test_ios_pack_flow_keeps_one_romfs(self):
        import struct
        from pack.orch import refresh, roots as orch_roots
        payload = os.urandom(self.SIZE); std = self.tiny_std('data.bin', payload)
        with tempfile.TemporaryDirectory(prefix='s2a-onecopy-') as t:
            t = Path(t); x = t / 'extract'; (x / 'exefs').mkdir(parents=True); (x / 'ctl').mkdir()
            (x / 'exefs/main').write_bytes(b'M' * 64); (x / 'exefs/main.npdm').write_bytes(b'npdm' * 8)
            (x / 'ctl/control.nacp').write_bytes(b'nacp' * 8); (x / 'unpack.tsv').write_text('title_id\t0100aaaa00000000\n')
            (x / 'romfs.std').write_bytes(std)
            store = orch_roots.Roots(t / 'roots', shared=False)
            with patch.dict(os.environ, {'S2A_DUAL': '0'}):
                cur = refresh.seed(store, 'kuan', x)
            tx = store.begin('kuan', 'light')   # 轻阶段：新版本从现行克隆；RomFS 索引阶段写 romfs.s2aidx（格式同 pack/romfs_image.py parse_index：一个文件 data.bin）
            (tx.path / 's2a_caps.tsv').write_text('plat\tios\n')
            (tx.path / 'romfs.s2aidx').write_bytes(b'S2ARFS01' + struct.pack('<qi', self.SIZE, 1) + struct.pack('<qqii', 0, self.SIZE, 0, 8) + struct.pack('<i', 0) + b'data.bin')
            cur = tx.commit()
            run = oneclick_win.Run(t / 'out')
            try: w = oneclick_win.product(run, Path(os.path.realpath(cur)), None)
            finally: run.timing.close()
            pkg = t / 'out/pkg'; srcs = pkg / 'srcs.txt'
            sys.path.insert(0, str(R / 'pack')); import pkg_srcs; sys.path.pop(0)
            srcs.write_text(''.join(f'{a}={b}\n' for a, b in pkg_srcs.srcs(str(w))), encoding='utf-8')
            py = [sys.executable, '-X', 'utf8']
            for args in ([str(R / 'pack/pack.py'), str(pkg / 'pack.files'), '@' + str(srcs)],
                         [str(R / 'pack/verify.py'), str(pkg / 'pack.files'), '@' + str(srcs)],
                         [str(R / 'pack/romfs_image.py'), str(pkg / 'pack.files'), str(pkg / 'pack'), '--root', str(w)],
                         [str(R / 'pack/img.py'), 'convert', str(w), str(pkg / 'pack'), '--gid', '0100AAAA00000000', '--virtual']):
                p = subprocess.run(py + args, capture_output=True, text=True, encoding='utf-8')
                self.assertEqual(p.returncode, 0, f'{Path(args[0]).name}：{p.stdout[-400:]}{p.stderr[-400:]}')
                self.assertNotIn('实拷', p.stderr, Path(args[0]).name); self.assertNotIn('整份复制', p.stderr, Path(args[0]).name)
            want = self.data_id(x / 'romfs.std')
            stds = sorted(str(q.relative_to(t)) for q in t.rglob('romfs.std') if q.is_file() and not q.is_symlink())
            self.assertGreaterEqual(len(stds), 5, stds)   # 解包、两个版本根、工作根、资源包（含单文件镜像 / 虚拟 IMG 收进的那份）
            self.assertEqual([s for s in stds if self.data_id(t / s) != want], [], f'各阶段 romfs.std 都该与解包那份同一份数据（共 {stds}）')
            seen, total = set(), 0
            for q in t.rglob('*'):
                if q.is_file() and not q.is_symlink() and q.stat().st_size:   # 空文件没有数据块
                    i = self.data_id(q)
                    if i not in seen: seen.add(i); total += q.stat().st_size
            self.assertLessEqual(total, len(std) + (64 << 10), f'按同一份数据只算一次合计 {total} 字节，RomFS 镜像 {len(std)}')

    def test_pack_py_linux_links(self):
        # pack/pack.py 资源包的 Linux 分支（12-10 一款 26 GB RomFS 的游戏：原先 shutil.copy2 整份实拷）：期望手写——FICLONE 报不支持时
        #   RomFS 镜像 romfs.std 与源是同一个文件（硬链接、链接数 2），字节相同、不打「实拷」；别的文件仍是独立一份（改包里一字节源不变）
        import errno, fcntl, importlib.util
        from pack.orch import roots as orch_roots
        sp = importlib.util.spec_from_file_location('s2a_pack_py_t', R / 'pack/pack.py'); pk = importlib.util.module_from_spec(sp); sp.loader.exec_module(pk)
        with tempfile.TemporaryDirectory() as t:
            src = Path(t) / 'romfs.std'; src.write_bytes(bytes(range(256)) * 9); dst = Path(t) / 'pack.files/romfs.std'
            err = io.StringIO()
            with patch.object(pk.sys, 'platform', 'linux'), patch.object(orch_roots.sys, 'platform', 'linux'), \
                 patch.object(fcntl, 'ioctl', side_effect=OSError(errno.EOPNOTSUPP, 'no reflink')), contextlib.redirect_stderr(err):
                pk.clone(str(src), str(dst))
            self.assertTrue(os.path.samefile(src, dst)); self.assertEqual(os.stat(src).st_nlink, 2)
            self.assertEqual(dst.read_bytes(), bytes(range(256)) * 9); self.assertNotIn('实拷', err.getvalue())
            # 非 RomFS 镜像（追加内容、目录形态的 romfs 文件）照旧独立一份：核对靠包与源各自独立（改包里一字节源不变）
            other = Path(t) / 'aoc.bin'; other.write_bytes(b'aoc' * 100); odst = Path(t) / 'pack.files/aoc/aoc.bin'
            with patch.object(pk.sys, 'platform', 'linux'), patch.object(orch_roots.sys, 'platform', 'linux'), \
                 patch.object(fcntl, 'ioctl', side_effect=OSError(errno.EOPNOTSUPP, 'no reflink')), contextlib.redirect_stderr(io.StringIO()):
                pk.clone(str(other), str(odst))
            self.assertFalse(os.path.samefile(other, odst)); self.assertEqual(odst.read_bytes(), b'aoc' * 100)
            with open(odst, 'r+b') as f: f.write(b'X')
            self.assertEqual(other.read_bytes(), b'aoc' * 100)


class GlslcGate(unittest.TestCase):
    """要离线编 GLSLC：拿 gamedec（GLSLC 模式）设 DM_GLSLC_HOST，不设 S2A_GLSLC_RUNTIME_ONLY；gamedec 拿不到 → 退 75（负对照：不许降级成运行时现编）；
    不需要 / 已有宿主时不动（12-07，取代 11-08 DQB2 的跳过离线编）"""
    class Run:
        def step(self, name, f): return f()
    def go(self, why, host=None, dec='gd.exe'):
        env = {k: v for k, v in os.environ.items() if k not in ('S2A_GLSLC_RUNTIME_ONLY', 'DM_GLSLC_HOST')}
        if host: env['DM_GLSLC_HOST'] = host
        def fake_dec(run):
            if dec is None: raise oneclick_win.Fail('缺 .NET SDK', 1)
            return Path(dec)
        saved = oneclick_win.glslc_need, oneclick_win.gamedec; oneclick_win.glslc_need = lambda x: why; oneclick_win.gamedec = fake_dec
        try:
            with patch.dict(os.environ, env, clear=True):
                oneclick_win.glslc_gate(self.Run(), Path('.'))
                return os.environ.get('DM_GLSLC_HOST'), os.environ.get('S2A_GLSLC_RUNTIME_ONLY')
        finally: oneclick_win.glslc_need, oneclick_win.gamedec = saved
    def test_need_sets_gamedec_host(self): self.assertEqual(self.go('subsdk0 带 glslcCompile，认出 6 支'), ('gd.exe', None))
    def test_need_without_gamedec_is_red(self):
        with self.assertRaises(oneclick_win.Fail) as c: self.go('subsdk0 带 glslcCompile，认出 6 支', dec=None)
        self.assertEqual(c.exception.code, 75); self.assertIn('gamedec', str(c.exception)); self.assertIn('更新到最新版', str(c.exception))
    def test_not_needed(self): self.assertEqual(self.go(None), (None, None))
    def test_host_given(self): self.assertEqual(self.go('x', host='h'), ('h', None))



class PythonPins(unittest.TestCase):
    """出包自检核第三方包锁定版本（11-26 换新的 Windows 出包机：只核 Python ≥ 3.12，缺 lz4 照样全绿）。期望按 launchers/macos/requirements-runtime.txt 手写：
    capstone 5.0.7、lz4 4.4.5、numpy 2.4.2、Pillow 12.3.0、zstandard 0.25.0"""
    WANT = {'capstone': '5.0.7', 'lz4': '4.4.5', 'numpy': '2.4.2', 'pillow': '12.3.0', 'zstandard': '0.25.0'}

    def fake(self, have):
        from importlib import metadata
        def version(name):
            v = have.get(name.lower())
            if v is None:
                raise metadata.PackageNotFoundError(name)
            return v
        return patch('importlib.metadata.version', side_effect=version)

    def test_all_match(self):
        with self.fake(dict(self.WANT)):
            self.assertEqual(oneclick_win.python_pins(), [])

    def test_missing_lz4_is_red(self):
        have = dict(self.WANT); del have['lz4']
        with self.fake(have):
            self.assertEqual(oneclick_win.python_pins(), ['lz4 缺'])
            row = next(r for r in oneclick_win.env_items('mac', None) if r[0] == 'python')
        self.assertFalse(row[1], row[2])
        self.assertIn('lz4 缺', row[2])

    def test_version_mismatch_is_red(self):
        have = dict(self.WANT, numpy='2.5.1', capstone='5.0.9')
        with self.fake(have):
            self.assertEqual(oneclick_win.python_pins(), ['capstone 现有 5.0.9，要 5.0.7', 'numpy 现有 2.5.1，要 2.4.2'])


class AndroidDirect(unittest.TestCase):
    """⑪ --target android 跑的阶段只来自一处清单（pack/targets/android/target.json「refresh」，Mac pack/refresh.sh 读同一份）：
    轻阶段（不在 direct 链上的）→ direct 链按清单逐段（windows=direct_lib 的由 direct() 一次做完，其余经 pack.orch.refresh 单跑）→ 组工作根 → package.py 收工作根；
    链上一段失败打黄、后面不跑、照常出包；Vulkan 库不要 Metal；两端代码里都不写阶段名（任一端写死一个，这条断言就红）。期望手写"""
    IDS = None
    def setUp(self):
        self.t = Path(tempfile.mkdtemp()); x = self.t / 'ex'; (x / 'exefs').mkdir(parents=True); (x / 'exefs/main').write_bytes(b'm')
        (x / 'unpack.tsv').write_text('title_id\t0100abcd00000000\n'); self.x = x
        self.cur = self.t / 'cur'; self.cur.mkdir(); self.calls = []; self.fail_at = None
        names = ('env_items', 'unpack', 'host_decoder_gate', 'glslc_gate', 'stages', 'direct', 'product', 'android', 'refresh_stage', 'WIN', 'metal_exe', 'prebuilt')
        self.saved = {n: getattr(oneclick_win, n) for n in names}
        oneclick_win.env_items = lambda target, shell: [('python', True, '')]
        oneclick_win.host_decoder_gate = lambda run, x: None; oneclick_win.glslc_gate = lambda run, x: None
        oneclick_win.stages = lambda run, game, x, src, own=False: self.cur
        def direct(run, cur, target, jobs, tid=None, name='direct'):
            self.calls.append(('direct', cur.name, target))
            if self.fail_at == 'direct_lib': raise oneclick_win.Fail('direct_lib.log：rc=1；桩失败')
            return self.t / 'dlib'
        oneclick_win.direct = direct
        def refresh_stage(run, game, name):
            self.calls.append(('refresh', name))
            if self.fail_at == name: raise oneclick_win.Fail(f'{name}.log：rc=3；桩缺口', 3)
            c = self.t / ('cur-' + name); c.mkdir(exist_ok=True); return c
        oneclick_win.refresh_stage = refresh_stage
        def product(run, cur, dlib, w=None):
            self.calls.append(('product', cur.name, dlib.name if dlib else None)); w = self.t / 'w'; w.mkdir(exist_ok=True); return w
        oneclick_win.product = product
        def android(run, root):
            self.calls.append(('android', root.name)); return self.t / 'program', self.t / 'pack'
        oneclick_win.android = android
    def tearDown(self):
        for n, f in self.saved.items(): setattr(oneclick_win, n, f)
    def plan(self):
        doc = json.loads((R / 'pack/targets/android/target.json').read_text(encoding='utf-8'))
        return [e for e in doc['refresh']['stages'] if 'windows' in e.get('platforms', ('bash', 'windows'))]
    def run_main(self):
        with contextlib.redirect_stdout(io.StringIO()) as buf:
            rc = oneclick_win.main(['--from-extract', str(self.x), '--out', str(self.t / 'out'), '--target', 'android', '--events', str(self.t / 'ev.jsonl')])
        return rc, buf.getvalue()
    def test_chain_follows_the_one_list(self):
        rc, _ = self.run_main()
        chain = sorted((e for e in self.plan() if e.get('chain')), key=lambda e: e['group'])
        want, cur = [], 'cur'
        for e in chain:   # 期望从清单手推：direct_lib 的几段合成一次 direct()，其余单跑、现行换成它跑完的根
            if e.get('windows') == 'direct_lib':
                if ('direct', cur, 'android') not in want: want.append(('direct', cur, 'android'))
            else:
                want.append(('refresh', e['id'])); cur = 'cur-' + e['id']
        want += [('product', cur, 'dlib'), ('android', 'w')]
        self.assertEqual(rc, 0); self.assertEqual(self.calls, want)
        self.assertIn(('refresh', 'direct_profile'), self.calls)   # 配置推导在链上（Mac 原先缺它）
    # 12-10：缺直连库出包报红（同 iOS 直连单轨与 export_s2arm）。Linux 在 WSL 挂的 Windows 盘上出 NVN 款安卓包，直连库建临时目录失败（v9fs EINVAL）被黄口径吞掉、
    #   包照出不带库。期望手写：链里任一段失败 → 退非 0、不组包（product / android 都不调）、不打「安卓直连库没出」黄行
    def test_chain_failure_is_red_and_stops_packing(self):
        first = sorted((e for e in self.plan() if e.get('chain') and not e.get('windows')), key=lambda e: e['group'])[0]['id']
        self.fail_at = first
        rc, out = self.run_main()
        self.assertNotEqual(rc, 0)
        self.assertEqual(self.calls, [('refresh', first)])
        self.assertNotIn('🟡 安卓直连库没出', out)
    def test_direct_lib_failure_is_red(self):
        self.fail_at = 'direct_lib'
        rc, out = self.run_main()
        self.assertNotEqual(rc, 0)
        self.assertFalse([c for c in self.calls if c[0] in ('product', 'android')], self.calls)
    def test_chain_stages_are_all_red_in_the_list(self):
        self.assertEqual({e['id']: e['fail'] for e in self.plan() if e.get('chain')}, {'direct_profile': 'red', 'extract': 'red', 'direct': 'red'})
    def test_light_stages_come_from_the_list(self):
        from pack.orch.stages import LIGHT_ORDER
        want = ','.join(sorted((e['id'] for e in self.plan() if not e.get('chain')), key=LIGHT_ORDER.index))
        self.assertEqual(oneclick_win.android_light(), want)
        self.assertNotIn('uilayout', want.split(',')); self.assertNotIn('rewrite', want.split(','))
    def test_no_stage_names_written_in_either_side(self):
        """两端代码里不写清单里的阶段名：Windows 的安卓函数与 Mac refresh.sh 安卓段（任一端写死一个，这条断言就红）"""
        ids = [e['id'] for e in json.loads((R / 'pack/targets/android/target.json').read_text(encoding='utf-8'))['refresh']['stages']]
        src = (R / 'pack/orch/oneclick_win.py').read_text(encoding='utf-8')
        win = ''.join(src[src.index(f'def {f}('):].split('\ndef ', 1)[0] for f in ('android_light', 'refresh_stage', 'android_chain'))
        win += src[src.index("if a.target == 'android':   # 同 Mac"):].split('return 0', 1)[0]
        win += src[src.index('def stages('):].split('\ndef ', 1)[0]
        sh = (R / 'pack/refresh.sh').read_text(encoding='utf-8')
        sh = sh[sh.index('if [ "${S2A_PACK_PLAT:-ios}" = android ]; then'):]; sh = sh[:sh.index('\n  exit 0\nfi')]
        code_sh = '\n'.join(l.split('#', 1)[0] for l in sh.splitlines())   # 注释里说明清单在哪可以，代码里不行
        for i in ids:
            self.assertNotRegex(win, rf"['\"]{i}['\"]", f'Windows 编排写死了阶段名 {i}')
            self.assertNotRegex(code_sh, rf'stage_{i}\.sh|\b{i}\b(?![-_])', f'refresh.sh 安卓段写死了阶段名 {i}')
    def test_metal_gate_only_for_apple_targets(self):
        class Stop(Exception): pass
        oneclick_win.WIN = True; oneclick_win.metal_exe = lambda *a, **k: self.t / 'no-metal.exe'
        def prebuilt(name): raise Stop(name)
        oneclick_win.prebuilt = prebuilt
        run = oneclick_win.Run(self.t / 'o', None)
        with self.assertRaises(oneclick_win.Fail) as e:
            self.saved['direct'](run, self.cur, 'ios', 1, 'X')   # 苹果目标没 Metal：停，说去装（12-15 #3235：不再出空库 / 不带库往下走）
        self.assertIn('需要先安装 Metal 开发工具', str(e.exception))
        self.assertFalse((run.out / 'direct').exists())
        with self.assertRaises(Stop): self.saved['direct'](run, self.cur, 'android', 1, 'X')   # 安卓：过了 Metal 闸，走到取 dsx
    def test_direct_enabled_reads_target_json(self):
        import importlib.util
        spec = importlib.util.spec_from_file_location('pkg_t', R / 'pack/targets/android/package.py'); pkg = importlib.util.module_from_spec(spec); spec.loader.exec_module(pkg)
        f = self.t / 'target.json'
        f.write_text(json.dumps({'stages': [{'id': 'direct', 'enabled': False}]})); self.assertFalse(pkg.direct_enabled(f))
        f.write_text(json.dumps({'stages': [{'id': 'direct', 'enabled': True}]})); self.assertTrue(pkg.direct_enabled(f))
        self.assertTrue(pkg.direct_enabled(self.t / 'missing.json'))   # 读不出：缺省开
        self.assertTrue(pkg.direct_enabled())   # 仓库现行声明是开的


class LinuxAndroid(unittest.TestCase):
    """⑫ Linux 出包机（只出安卓）走本文件的 Python 编排：解包后同 Windows 判游戏解码器 / GLSLC（没有 Mac 宿主工具模式）；直连翻译库取预编 dsx/libdsx.so、
    没有就按 graphics/dsx/Makefile 现编 linux/libdsx.so；环境自检不核 Metal / glslang / spirv-cross（苹果离线库才用），C# 件核 dsh_vklib 不核 dsh_batch。期望手写"""
    def setUp(self):
        self.t = Path(tempfile.mkdtemp()); self.addCleanup(lambda: __import__('shutil').rmtree(self.t, ignore_errors=True))
        self.saved = {n: getattr(oneclick_win, n) for n in ('WIN', 'LINUX')}
        self.addCleanup(lambda: [setattr(oneclick_win, n, v) for n, v in self.saved.items()])

    def test_decoder_gates_run_on_linux(self):
        x = self.t / 'ex'; (x / 'exefs').mkdir(parents=True); (x / 'exefs/main').write_bytes(b'm'); (x / 'unpack.tsv').write_text('title_id\t0100abcd00000000\n')
        def run_main(win, linux):
            calls = []
            stubs = dict(WIN=win, LINUX=linux, env_items=lambda target, shell: [('python', True, '')],
                         host_decoder_gate=lambda run, x: calls.append('decoder'), glslc_gate=lambda run, x: calls.append('glslc'),
                         stages=lambda run, game, x, src, own=False: self.t, android_chain=lambda run, game, cur, jobs, tid: (cur, None),
                         product=lambda run, cur, dlib, w=None: self.t, android=lambda run, root: (self.t / 'program', self.t / 'pack'))
            with contextlib.ExitStack() as st, contextlib.redirect_stdout(io.StringIO()):
                st.enter_context(patch.dict(os.environ))   # main() 把 TMP / TEMP / TMPDIR 指到工作目录（isolate_temp）：用例结束还原，不漏给后面的用例
                st.callback(setattr, tempfile, 'tempdir', tempfile.tempdir)
                for k, v in stubs.items(): st.enter_context(patch.object(oneclick_win, k, v))
                rc = oneclick_win.main(['--from-extract', str(x), '--out', str(self.t / f'out{win}{linux}'), '--target', 'android'])
            return rc, calls
        self.assertEqual(run_main(False, True), (0, ['decoder', 'glslc']))
        print('【负对照开始】', flush=True); self.addCleanup(print, '【负对照结束】', flush=True)
        self.assertEqual(run_main(False, False), (0, []))   # 负对照：改前的判法（只认 WIN）= Mac 那支，Linux 上不判解码器

    @unittest.skipIf(os.name == 'nt', 'POSIX 子进程')
    def test_direct_uses_libdsx_so(self):
        repo = self.t / 'repo'; script = repo / 'graphics/tools/direct/direct_lib.py'; script.parent.mkdir(parents=True)
        script.write_text('import os, sys\nopen(os.path.join(os.path.dirname(sys.argv[2]), "dsx.txt"), "w").write(os.environ.get("DSX_LIB", "无"))\n', encoding='utf-8')
        cur = self.t / 'cur'; cur.mkdir()
        pre = self.t / 'Prepare/dsx/libdsx.so'
        env = {k: v for k, v in os.environ.items() if k not in ('S2A_DIRECT_CACHE_ROOT', 'S2A_DIRECT_CACHE')}
        def direct(name, linux, prebuilt):
            made = []
            real_sh = oneclick_win.Run.sh
            def sh(run, args, log, **kw):
                if args[0] == 'make': made.append([str(a) for a in args]); return 0
                return real_sh(run, args, log, **kw)
            with patch.dict(os.environ, env, clear=True), patch.object(oneclick_win, 'R', repo), patch.object(oneclick_win, 'WIN', False), \
                 patch.object(oneclick_win, 'LINUX', linux), patch.object(oneclick_win, 'prebuilt', lambda rel, ident=None: prebuilt.get(rel)), \
                 patch.object(oneclick_win.Run, 'sh', sh), contextlib.redirect_stdout(io.StringIO()):
                run = oneclick_win.Run(self.t / name)
                try: oneclick_win.direct(run, cur, 'android', 1)
                finally: run.timing.close()
            return (run.out / 'dsx.txt').read_text(), made
        self.assertEqual(direct('pre', True, {'dsx/libdsx.so': pre}), (str(pre), []))
        self.assertEqual(direct('src', True, {}), (str(repo / 'build/dsx/linux/libdsx.so'),
                                                   [['make', '-s', '-C', str(repo / 'graphics/dsx'), f'ROOT={repo}', str(repo / 'build/dsx/linux/libdsx.so')]]))
        print('【负对照开始】', flush=True); self.addCleanup(print, '【负对照结束】', flush=True)
        self.assertEqual(direct('mac', False, {'dsx/libdsx.so': pre}), ('无', []))   # 负对照：改前 Linux 走 Mac 那支，不给 DSX_LIB（直连库按 build/dsx/libdsx.dylib 找）

    def test_env_items_android_only(self):
        pre = self.t / 'Prepare'
        def names(win, linux):
            with patch.object(oneclick_win, 'WIN', win), patch.object(oneclick_win, 'LINUX', linux), patch.dict(os.environ, {'S2A_PREBUILT_TOOLS': str(pre)}):
                return {row[0]: row[2] for row in oneclick_win.env_items('android', None)}
        got = names(False, True)
        self.assertEqual(set(got) & {'metal', 'glslang', 'spirv-cross', 'clang++'}, set())
        self.assertIn('dsh_vklib', got['prebuilt-dotnet']); self.assertNotIn('dsh_batch', got['prebuilt-dotnet'])
        self.assertIn('dsx/libdsx.so', got['clang'])
        self.assertIn('官方源码编', got['zstd-cli'])
        print('【负对照开始】', flush=True); self.addCleanup(print, '【负对照结束】', flush=True)
        old = names(True, False)   # 负对照：Windows 判法（改前 Linux 只能走它或 Mac 那支）→ 苹果几项都在、核 dsh_batch 与 dsx.dll
        self.assertTrue({'metal', 'glslang', 'spirv-cross'} <= set(old))
        self.assertIn('dsh_batch', old['prebuilt-dotnet']); self.assertIn('dsx/dsx.dll', old['clang'])

if __name__ == '__main__':
    unittest.main()
