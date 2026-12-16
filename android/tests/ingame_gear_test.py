#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""游戏内菜单入口按 iOS 补齐（读源码与资源核，不跑真机、不渲染布局）：
- 齿轮 + 报修两颗钮（iOS vpad.m _gear / _reportBtn）：只在游戏局、运行库载入后建，压在虚拟手柄上、加载页下；
  齿轮开 showTouchMenu，报修开 ReportDialog.show，导出 / 保存两条退路与游戏库同一份（DiagnosticExportFlow，不复制）；
  同一套样式：36 见方、黑 45% 底、圆角 18、间隔 8；位置跟窗口安全区（系统栏 + 挖孔）。
- 淡出同 iOS wakeGear：显示时 0.9，3 秒后 0.4 秒淡到 0.35，点一下回 0.9。
- 手柄长按「+」（KEYCODE_BUTTON_START）1.5 秒开同一个菜单（iOS diag.m s2a_diag_menu_hold）：按下照常发给游戏，抬起前取消计时。
- 编辑按键位置期间收起两颗钮，结束后回来（iOS layoutSubviews：hidden = _editing）。
- 无障碍名走资源（齿轮新加 ingame_settings，报修复用 report_title），values 与 values-zh 都有。
期望值按 iOS 的数值手写（0.9 / 0.35 / 3 s / 0.4 s / 1.5 s / 黑 45% / 18 / 36 / 8），不从被测代码推。
负对照：每条各改坏一次，必须红在对应那一条。
"""
from pathlib import Path
import re
import sys
import unittest
import xml.etree.ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parent))
from app_ui_wiring_test import body, code  # noqa: E402  同一套源码切片工具

ANDROID = Path(__file__).resolve().parents[1]
JAVA = ANDROID / 'app/src/main/java/org/s2arm/android'
RES = ANDROID / 'app/src/main/res'
FILES = {
    'main': JAVA / 'MainActivity.java',
    'buttons': JAVA / 'InGameButtons.java',
    'flow': JAVA / 'DiagnosticExportFlow.java',
    'library': JAVA / 'LibraryActivity.java',
    'touchpad': JAVA / 'TouchPadView.java',
    'en': RES / 'values/strings.xml',
    'zh': RES / 'values-zh/strings.xml',
}

# iOS 的数值（ios/vpad.m wakeGear / initWithFrame / layoutSubviews，ios/diag.m s2a_diag_menu_hold），手写
SHOWN, IDLE, IDLE_AFTER_MS, FADE_MS = 0.9, 0.35, 3000, 400
HOLD_MS = 1500
BLACK_45 = round(0.45 * 255)   # 115 = 0x73
CORNER, SIZE, GAP = 18, 36, 8


def num(text, name):
    m = re.search(r'\b%s = (0x[0-9A-Fa-f]+|[0-9.]+)[fL]?\b' % name, text)
    if not m:
        return None
    v = m.group(1)
    return int(v, 16) if v.startswith('0x') else float(v)


def strings(xml):
    return {n.attrib['name']: n.text or '' for n in ET.fromstring(xml).findall('string')}


def problems(src):
    bad = []

    def need(ok, what):
        if not ok:
            bad.append(what)

    main, btn, flow, lib = src['main'], src['buttons'], src['flow'], src['library']
    create = body(main, 'public void onCreate(Bundle state)')

    # —— 1. 两颗钮存在、接线 ——
    loaded = create[create.index('if (runtimeLoaded) {'):]
    built = 'ingameButtons = new InGameButtons(this, this::showTouchMenu, this::showReport);'
    need(re.search(r'if \(gameMode\) \{[^}]*' + re.escape(built), loaded) is not None and create.count('new InGameButtons(') == 1,
         'buttons: built only in game mode with the runtime loaded, gear -> showTouchMenu, report -> showReport')
    pad_at, add_at, load_at = create.find('root.addView(touchPad,'), create.find('root.addView(ingameButtons,'), create.find('root.addView(loadPage,')
    need(-1 < pad_at < add_at < load_at, 'buttons: above the touch pad, below the load page')
    need('android.view.Gravity.TOP | android.view.Gravity.START' in create[add_at:add_at + 300], 'buttons: top-left corner')
    need(re.search(r'addView\(button\(context, Glyph\.GEAR, R\.string\.\w+, openMenu\)\);', btn) is not None
         and re.search(r'View report = button\(context, Glyph\.REPORT, R\.string\.\w+, openReport\);', btn) is not None
         and re.search(r'addView\(report, gap\);', btn) is not None,
         'buttons: the gear first, the report button right of it, each opening its own action')
    need('b.setOnClickListener(v -> { wake(); open.run(); });' in body(btn, 'private View button('), 'buttons: a tap wakes and opens')
    report = body(main, 'private void showReport()')
    need('ReportDialog.show(this, () -> exportDiagnostics(false), () -> exportDiagnostics(true));' in report,
         'buttons: report opens ReportDialog.show with export / save')
    game_export, lib_export = body(main, 'private void exportDiagnostics(boolean saveToFile)'), body(lib, 'private void exportDiagnostics(Button button, boolean saveToFile)')
    need('DiagnosticExportFlow.export(this, saveToFile, SAVE_DIAGNOSTICS,' in game_export and 'DiagnosticExportFlow.export(this, saveToFile, SAVE_DIAGNOSTICS,' in lib_export
         and 'DiagnosticExport.run(' not in code(main) + code(lib) and 'DiagnosticExport.run(app)' in flow,
         'buttons: export / save shared with the library (DiagnosticExportFlow), not a copy')
    result = body(main, 'protected void onActivityResult(')
    need('if (request == SAVE_DIAGNOSTICS) {' in result and 'DiagnosticExportFlow.save(this, data.getData(), name, this::toast);' in result,
         'buttons: Save to file comes back to the shared save')
    # 同一套样式（iOS：黑 45% 底、圆角 18、36 见方、间隔 8，两颗共用）
    need(num(btn, 'BACKGROUND') is not None and (int(num(btn, 'BACKGROUND')) >> 24) == BLACK_45 and (int(num(btn, 'BACKGROUND')) & 0xFFFFFF) == 0,
         'style: black 45% background')
    need(num(btn, 'CORNER_DP') == CORNER and num(btn, 'SIZE_DP') == SIZE and num(btn, 'GAP_DP') == GAP, 'style: corner 18, size 36, gap 8')
    make = body(btn, 'private View button(')
    need(btn.count('setBackground(') == 1 and 'b.setBackground(bg);' in make and 'bg.setColor(BACKGROUND);' in make
         and 'bg.setCornerRadius(CORNER_DP * dp);' in make, 'style: both buttons from one button() with the same background')
    # 安全区
    insets = create[create.index('root.setOnApplyWindowInsetsListener('):]
    need('android.view.WindowInsets.Type.displayCutout()' in insets and 'ingameButtons.setInsets(windowInsets[0], windowInsets[1]);' in insets,
         'safe area: the buttons follow system bars and cutouts')
    place = body(btn, 'void setInsets(int left, int top)')
    need('lp.leftMargin = left + inset;' in place and 'lp.topMargin = top + inset;' in place, 'safe area: margins = inset + system inset')

    # —— 2. 淡出 0.9 → 3 s → 0.4 s → 0.35 ——
    need(num(btn, 'SHOWN_ALPHA') == SHOWN and num(btn, 'IDLE_ALPHA') == IDLE, 'fade: 0.9 shown, 0.35 idle')
    need(num(btn, 'IDLE_AFTER_MS') == IDLE_AFTER_MS and num(btn, 'FADE_MS') == FADE_MS, 'fade: after 3 s, over 0.4 s')
    wake = body(btn, 'void wake()')
    need('setAlpha(SHOWN_ALPHA);' in wake and 'postDelayed(idle, IDLE_AFTER_MS);' in wake and 'removeCallbacks(idle);' in wake
         and 'animate().cancel();' in wake, 'fade: wake restores 0.9 and restarts the 3 s timer')
    need('private final Runnable idle = () -> animate().alpha(IDLE_ALPHA).setDuration(FADE_MS);' in btn, 'fade: the timer fades to 0.35 over 0.4 s')
    need('wake();' in body(btn, 'InGameButtons(Context context,'), 'fade: starts visible (wake on creation)')

    # —— 3. 手柄长按「+」1.5 s ——
    need(num(src['touchpad'], 'MENU_HOLD_MS') == HOLD_MS, 'start hold: 1.5 s (MENU_HOLD_MS)')
    need('private final Runnable startHold = this::showTouchMenu;' in main, 'start hold: opens showTouchMenu')
    dispatch = body(main, 'public boolean dispatchKeyEvent(KeyEvent event)')
    need('case KeyEvent.KEYCODE_BUTTON_START: bit = 10; break;' in dispatch, 'start hold: + still reaches the game')
    watch_at, send_at = dispatch.find('if (event.getKeyCode() == KeyEvent.KEYCODE_BUTTON_START) watchStartHold(event);'), dispatch.find('pad.button(bit,')
    need(-1 < watch_at < send_at and 'return' not in dispatch[watch_at:send_at], 'start hold: watched without swallowing the press')
    hold = body(main, 'private void watchStartHold(KeyEvent event)')
    need(re.search(r'event\.getAction\(\) == KeyEvent\.ACTION_DOWN && event\.getRepeatCount\(\) == 0\) \{\s*root\.removeCallbacks\(startHold\);\s*'
                   r'root\.postDelayed\(startHold, TouchPadView\.MENU_HOLD_MS\);', hold) is not None,
         'start hold: the first down starts the 1.5 s timer')
    need(re.search(r'event\.getAction\(\) == KeyEvent\.ACTION_UP\) \{\s*root\.removeCallbacks\(startHold\);', hold) is not None,
         'start hold: release before 1.5 s cancels')
    need('root.removeCallbacks(startHold);' in body(main, 'private void clearInput()'), 'start hold: lost focus / pause cancels')

    # —— 4. 编辑时收起 ——
    need('ingameButtons.setShown(false);' in body(main, 'private void beginTouchEdit()'), 'editing: hidden while editing')
    need('ingameButtons.setShown(true);' in body(main, 'private void endTouchEdit()'), 'editing: back after editing')
    shown = body(btn, 'void setShown(boolean shown)')
    need('setVisibility(shown ? VISIBLE : GONE);' in shown and 'if (shown) wake();' in shown, 'editing: setShown hides / shows and wakes')

    # —— 5. 文案走资源 ——
    en, zh = strings(src['en']), strings(src['zh'])
    labels = re.findall(r'button\(context, Glyph\.\w+, R\.string\.(\w+),', btn)
    need(len(labels) == 2 and all(en.get(k) and zh.get(k) for k in labels), 'strings: both accessibility names in values and values-zh: %s' % labels)
    need(not re.findall(r'"((?:[^"\\]|\\.)*)"', code(btn)), 'strings: no hard-coded text in InGameButtons')
    return bad


class InGameGearTest(unittest.TestCase):
    def sources(self):
        return {k: p.read_text(encoding='utf-8') for k, p in FILES.items()}

    def test_wiring(self):
        self.assertEqual(problems(self.sources()), [])
        print('in-game gear: gear -> showTouchMenu, report -> ReportDialog.show (shared export / save); one style (black 45%%, r18, 36, gap 8); '
              'safe area; fade 0.9 -> 3 s -> 0.4 s -> 0.35; + held %d ms opens the menu, release cancels; hidden while editing; strings in en + zh' % HOLD_MS)

    def test_negative_controls(self):
        print('【负对照开始】', flush=True)   # 变异按设计红的输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(lambda: print('【负对照结束】', flush=True))
        for key, old, new, want in [
            # 1. 存在与接线
            ('main', '            if (gameMode) {   // 屏上的菜单入口', '            if (true) {   // 屏上的菜单入口', 'buttons: built only in game mode'),
            ('main', 'new InGameButtons(this, this::showTouchMenu, this::showReport)', 'new InGameButtons(this, this::showReport, this::showTouchMenu)',
             'buttons: built only in game mode'),
            ('main', 'ReportDialog.show(this, () -> exportDiagnostics(false), () -> exportDiagnostics(true));', 'showTouchMenu();',
             'buttons: report opens ReportDialog.show'),
            ('buttons', 'b.setOnClickListener(v -> { wake(); open.run(); });', 'b.setOnClickListener(v -> wake());', 'buttons: a tap wakes and opens'),
            ('main', '        DiagnosticExportFlow.export(this, saveToFile, SAVE_DIAGNOSTICS, new DiagnosticExportFlow.Host() {\n            @Override public void busy(boolean busy) { }',
             '        java.nio.file.Path copy = null; try { copy = DiagnosticExport.run(getApplicationContext()); } catch (java.io.IOException e) { }\n'
             '        DiagnosticExportFlow.export(this, saveToFile, 0, new DiagnosticExportFlow.Host() {\n            @Override public void busy(boolean busy) { }',
             'buttons: export / save shared with the library'),
            ('buttons', 'BACKGROUND = 0x73000000', 'BACKGROUND = 0x80000000', 'style: black 45% background'),
            ('buttons', 'CORNER_DP = 18', 'CORNER_DP = 8', 'style: corner 18'),
            ('main', '            if (ingameButtons != null) ingameButtons.setInsets(windowInsets[0], windowInsets[1]);\n', '',
             'safe area: the buttons follow system bars and cutouts'),
            # 2. 淡出
            ('buttons', 'IDLE_ALPHA = 0.35f', 'IDLE_ALPHA = 0.5f', 'fade: 0.9 shown, 0.35 idle'),
            ('buttons', 'SHOWN_ALPHA = 0.9f', 'SHOWN_ALPHA = 1f', 'fade: 0.9 shown, 0.35 idle'),
            ('buttons', 'IDLE_AFTER_MS = 3000', 'IDLE_AFTER_MS = 5000', 'fade: after 3 s, over 0.4 s'),
            ('buttons', 'FADE_MS = 400', 'FADE_MS = 250', 'fade: after 3 s, over 0.4 s'),
            ('buttons', '        postDelayed(idle, IDLE_AFTER_MS);\n', '', 'fade: wake restores 0.9 and restarts the 3 s timer'),
            # 3. 长按「+」
            ('touchpad', 'MENU_HOLD_MS = 1500', 'MENU_HOLD_MS = 1000', 'start hold: 1.5 s'),
            ('main', '        if (event.getKeyCode() == KeyEvent.KEYCODE_BUTTON_START) watchStartHold(event);\n', '',
             'start hold: watched without swallowing the press'),
            ('main', '        if (event.getKeyCode() == KeyEvent.KEYCODE_BUTTON_START) watchStartHold(event);\n',
             '        if (event.getKeyCode() == KeyEvent.KEYCODE_BUTTON_START) { watchStartHold(event); return true; }\n',
             'start hold: watched without swallowing the press'),
            ('main', '            root.postDelayed(startHold, TouchPadView.MENU_HOLD_MS);', '            root.post(startHold);',
             'start hold: the first down starts the 1.5 s timer'),
            ('main', '        } else if (event.getAction() == KeyEvent.ACTION_UP) {\n            root.removeCallbacks(startHold);',
             '        } else if (event.getAction() == KeyEvent.ACTION_UP) {\n            Log.i("S2Arm", "+ up");',
             'start hold: release before 1.5 s cancels'),
            # 4. 编辑
            ('main', '        if (ingameButtons != null) ingameButtons.setShown(false);', '', 'editing: hidden while editing'),
            ('main', '        if (ingameButtons != null) ingameButtons.setShown(true);', '', 'editing: back after editing'),
            # 5. 文案
            ('zh', '    <string name="ingame_settings">设置</string>\n', '', 'strings: both accessibility names'),
        ]:
            with self.subTest(mutant=key + ': ' + (new or old).strip()[:60]):
                src = self.sources()
                self.assertEqual(src[key].count(old), 1, old)
                src[key] = src[key].replace(old, new)
                bad = problems(src)
                hit = [b for b in bad if b.startswith(want)]
                self.assertTrue(hit, '%s: not red at %r; got %s' % ((new or old).strip(), want, bad))
                print('  %s → %s' % ((new or old).strip()[:60], hit[0]), flush=True)


if __name__ == '__main__':
    unittest.main()
