#!/usr/bin/env python3
"""tools/compat_list.py 单测：期望按规则手写，不跑被测实现推期望。"""
import importlib.util, pathlib, subprocess, sys, unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('compat_list', ROOT / 'tools/compat_list.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
H = '程序号\t平台\t机型\t系统\tApp版本\t日期\t帧率\t判据\n'


class T(unittest.TestCase):
    def test_latest_per_title_platform(self):
        src = H + ('0100A00019DE0000\tiPhone\tiPhone18,2\t-\t0.7.4\t2026-12-09\t59.3\t截图：游玩画面\n'
                   '0100A00019DE0000\tiPhone\tiPhone18,2\t-\t0.7.3\t2026-12-01\t30.0\t截图：游玩画面\n'   # 旧局写在后面：按行序覆盖会错留它
                   '01007E3006DDA000\t安卓\tvivo V2454A\t安卓 16\t开发版\t2026-12-08\t-\t截图：游玩画面\n')
        md = m.render(src)
        self.assertIn('共 2 款（iPhone 1 款；安卓 1 款）。', md)
        self.assertIn('| 程序号 | iPhone | 安卓 |', md)
        self.assertIn('| 0100A00019DE0000 | 能进游戏 · 2026-12-09 · iPhone18,2 · 0.7.4 · 约 59.3 帧 | — |', md)
        self.assertNotIn('2026-12-01', md)
        self.assertIn('| 01007E3006DDA000 | — | 能进游戏 · 2026-12-08 · vivo V2454A（安卓 16） · 开发版 · - |', md)
        self.assertNotIn('鸿蒙', md.split('共 2 款')[1])   # 表里没出现的平台不出列

    def test_rejects_non_screenshot_evidence(self):
        with self.assertRaisesRegex(ValueError, '截图'):
            m.render(H + '0100A00019DE0000\tiPhone\tiPhone18,2\t-\t0.7.4\t2026-12-09\t60\t日志行：出帧\n')

    def test_rejects_bad_id_platform_header(self):
        for bad in ['0100a00019de0000\tiPhone\tx\t-\tv\t2026-12-09\t-\t截图：游玩画面\n',
                    '0100A00019DE0000\tWindows\tx\t-\tv\t2026-12-09\t-\t截图：游玩画面\n']:
            with self.assertRaises(ValueError): m.render(H + bad)
        with self.assertRaisesRegex(ValueError, '表头'):
            m.render('程序号\t平台\n')

    def test_repo_doc_in_sync(self):
        r = subprocess.run([sys.executable, str(ROOT / 'tools/compat_list.py'), '--check'], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == '__main__':
    unittest.main()
