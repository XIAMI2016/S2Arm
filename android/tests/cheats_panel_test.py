#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""金手指面板的接线（读源码核，不跑真机、不渲染布局）：
- 原生：bridge.cpp 的 configureCheats 只在游戏包里干活，宿主建好后拒（EBUSY），只收绝对路径，先设 S2A_CHEATS_DIR 再登记金手指宿主；
  mainBuildId 回 s2a_main_build_id；NativeBridge 声明了这两个；共用 loader.c 的 s2a_cheats_dir 仍读 S2A_CHEATS_DIR、没登记回空串。
- :game：MainActivity 在 onCreate 的起局 try、游戏局那一块里登记（紧跟游戏语言），在调试环境通道、起宿主之前；四指菜单只在游戏局且登记过时有「金手指」；
  选文件的请求号不撞别的；导入走 Cheats.importFile。
- 目录：CheatsPanel.dir 是这款 state 目录（GameSession.stateDir，同 GameMods.modsDir 那一层）下的 cheats/。
- 状态：CheatsPanel.STATUS 的键 = 服务层 Cheats.cs 会写进 status.txt 的全部状态 = iOS cheat_status_text 的键。
- 范围（维护方定的）：游戏库不加入口；不做分享上传（面板与纯逻辑里没有网络地址）。
负对照：每处各改坏一次，必须红在对应那一条。
"""
from pathlib import Path
import re
import unittest

ANDROID = Path(__file__).resolve().parents[1]
REPO = ANDROID.parent
JAVA = ANDROID / 'app/src/main/java/org/s2arm/android'
FILES = {
    'bridge': ANDROID / 'native/bridge.cpp',
    'native': JAVA / 'NativeBridge.java',
    'main': JAVA / 'MainActivity.java',
    'panel': JAVA / 'CheatsPanel.java',
    'cheats': JAVA / 'Cheats.java',
    'mods': JAVA / 'GameMods.java',
    'session': JAVA / 'GameSession.java',
    'library': JAVA / 'LibraryActivity.java',
    'service': REPO / 'services/S2A.Services/Cheats.cs',
    'ios': REPO / 'ios/vpad_cheats.m',
    'loader': REPO / 'runtime/src/loader.c',
}


def body(text, start):
    """start 起到花括号配平为止（Java / C 源码；字符串、字符、注释里的括号不算）。"""
    i = text.index(start)
    k = text.index('{', i)
    depth = 0
    while k < len(text):
        c = text[k]
        if text.startswith('//', k):
            k = text.index('\n', k)
            continue
        if c in '"\'':
            k += 1
            while text[k] != c:
                k += 2 if text[k] == '\\' else 1
        elif c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return text[i:k + 1]
        k += 1
    raise AssertionError('unbalanced ' + start)


def problems(src):
    """所有接线检查；回没过的那几条（空 = 全过）。"""
    bad = []
    def need(ok, what):
        if not ok:
            bad.append(what)

    # 原生
    b = src['bridge']
    cfg = body(b, 'Java_org_s2arm_android_NativeBridge_configureCheats(')
    game = cfg[:cfg.index('#else')] if '#else' in cfg else ''
    need('#ifdef S2A_ANDROID_GAME_RUNTIME' in cfg and 'return ENOSYS;' in cfg[cfg.index('#else'):] if '#else' in cfg else False,
         'configureCheats: game runtime only, ENOSYS elsewhere')
    need('if (g_game_host) return EBUSY;' in game, 'configureCheats: refused once the host exists')
    need("chars[0] == '/'" in game, 'configureCheats: absolute path only')
    need('setenv("S2A_CHEATS_DIR"' in game and 's2a_cheats_host_enable();' in game
         and game.index('setenv("S2A_CHEATS_DIR"') < game.index('s2a_cheats_host_enable();') and 'if (rc == 0) s2a_cheats_host_enable();' in game,
         'configureCheats: S2A_CHEATS_DIR set, then the host registered only on success')
    need('s2a_main_build_id()' in body(b, 'Java_org_s2arm_android_NativeBridge_mainBuildId('), 'mainBuildId: s2a_main_build_id')
    n = src['native']
    need('static native int configureCheats(String dir);' in n and 'static native String mainBuildId();' in n, 'NativeBridge declares both natives')
    loader = body(src['loader'], 'const char *s2a_cheats_dir(void)')
    need('getenv("S2A_CHEATS_DIR")' in loader and 'if (!atomic_load(&g_cheats_host)) return "";' in loader, 'loader.c: S2A_CHEATS_DIR, empty until registered')

    # :game
    m = src['main']
    create = body(m, '@Override public void onCreate(Bundle state)')
    at = create.find('cheatsDir = CheatsPanel.configure(getFilesDir(), getIntent().getStringExtra(GameActivity.TITLE_EXTRA));')
    need(at >= 0, 'MainActivity.onCreate registers cheats')
    if at >= 0:
        guarded = create.rfind('        try {', 0, at)
        need(guarded >= 0 and at < create.index('} catch (LinkageError | RuntimeException e) {', guarded), 'registration inside the startup try')
        need(create.rfind('if (gameMode) {', 0, at) > create.rfind('}\n', 0, create.rfind('if (gameMode) {', 0, at)) and
             create.index('GameLanguageSettings.apply(getIntent());') < at, 'registration in the game-mode block, after the game language')
        need(at < create.index('DebugEnvironment.parse(') and at < create.index('NativeBridge.createGame()'), 'registration before the debug channel and the host')
    menu = body(m, 'private void showTouchMenu()')
    need(re.search(r'if \(gameMode && cheatsDir != null\) \{[^}]*R\.string\.cheats_title\)\); actions\.add\(this::showCheats\);', menu) is not None,
         'four-finger menu: cheats item only in game mode after registration')
    codes = {int(v) for v in re.findall(r'(?:PICK_PACKAGE|PICK_TOUCH_LAYOUT|EXPORT_TOUCH_LAYOUT) = (\d+)', m)}
    pick = re.search(r'static final int PICK = (\d+);', src['panel'])
    need(pick is not None and int(pick.group(1)) not in codes and len(codes) == 3, 'picker request code is distinct')
    result = body(m, 'protected void onActivityResult(')
    need('if (request == CheatsPanel.PICK) {' in result and 'importCheats(picked);' in result, 'activity result: picked files imported')
    need('Cheats.importFile(dir, name, resolver.openInputStream(uri))' in body(m, 'private void importCheats('), 'import goes through Cheats.importFile')

    # 目录：同 mods/ 那一层
    p = src['panel']
    need('return new File(GameSession.stateDir(privateRoot, titleId), DIR);' in p and 'static final String DIR = GameSession.CHEATS_DIR;' in p and 'static final String CHEATS_DIR = "cheats";' in src['session']
         and 'return new File(GameSession.stateDir(privateRoot, titleId), DIR);' in src['mods'], 'cheats/ sits next to mods/ in the state directory')

    # 状态
    service = set(re.findall(r'Status = "([^"]+)"', src['service'])) | set(re.findall(r'"(改代码，[^"]+)"', src['service']))
    service |= set(re.findall(r'Status != "([^"]+)"', src['service']))
    ios = set(re.findall(r'@"([^"]+)": S2AL\(@"cheats\.status\.', src['ios']))
    android = set(re.findall(r'STATUS\.put\("([^"]+)", R\.string\.cheats_status_', p))
    need(service and service <= android, 'every status the service writes has a string: missing %s' % sorted(service - android))
    need(android == ios, 'status map = iOS cheat_status_text: %s' % sorted(android ^ ios))

    # 范围
    need('Cheats' not in src['library'] and 'cheats_' not in src['library'], 'library page has no cheats entry')
    need(not re.search(r'https?://', p + src['cheats']), 'no network in the panel or its logic (no share upload)')
    return bad


class CheatsPanelTest(unittest.TestCase):
    def sources(self):
        return {k: p.read_text(encoding='utf-8') for k, p in FILES.items()}

    def test_wiring(self):
        self.assertEqual(problems(self.sources()), [])
        print('cheats wiring: JNI configureCheats / mainBuildId; MainActivity onCreate try → before host; four-finger menu; picker; '
              'cheats/ next to mods/; status map = Cheats.cs = iOS; no library entry, no upload')

    def test_negative_controls(self):
        print('【负对照开始】', flush=True)   # 变异按设计红的输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(lambda: print('【负对照结束】', flush=True))
        for key, old, new, want in [
            ('bridge', '    if (g_game_host) return EBUSY;\n    const char *chars', '    const char *chars', 'configureCheats: refused once the host exists'),
            ('bridge', '    if (rc == 0) s2a_cheats_host_enable();', '    s2a_cheats_host_enable();', 'configureCheats: S2A_CHEATS_DIR set, then the host registered only on success'),
            ('main', '                cheatsDir = CheatsPanel.configure(getFilesDir(), getIntent().getStringExtra(GameActivity.TITLE_EXTRA));\n', '',
             'MainActivity.onCreate registers cheats'),
            ('main', 'if (gameMode && cheatsDir != null) {   //', 'if (cheatsDir != null) {   //', 'four-finger menu: cheats item only in game mode after registration'),
            ('panel', 'static final int PICK = 4;', 'static final int PICK = 2;', 'picker request code is distinct'),
            ('panel', '        STATUS.put("游戏未装载", R.string.cheats_status_game_not_loaded);\n', '', 'every status the service writes has a string'),
            ('panel', 'new File(GameSession.stateDir(privateRoot, titleId), DIR)', 'new File(privateRoot, DIR)', 'cheats/ sits next to mods/ in the state directory'),
            ('library', 'final class LibraryActivity', '/* Cheats */ final class LibraryActivity', 'library page has no cheats entry'),
        ]:
            with self.subTest(mutant=key + ': ' + (new or old).strip()[:50]):
                src = self.sources()
                self.assertEqual(src[key].count(old), 1, old)
                src[key] = src[key].replace(old, new)
                bad = problems(src)
                hit = [b for b in bad if b.startswith(want)]
                self.assertTrue(hit, '%s: not red at %r; got %s' % (new or old.strip(), want, bad))
                print('  %s → %s' % ((new or old).strip()[:60], hit[0]), flush=True)


if __name__ == '__main__':
    unittest.main()
