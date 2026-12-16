#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Back-key / close regression for Android panels (method boundary, not a UI simulator).
Extracts the production LibraryActivity closePanel/togglePanel and MainActivity onGameBack unchanged,
compiles them against fake views and a fake OnBackInvokedDispatcher, and checks:
- library panel: open registers exactly one back callback and shows the scrim; back / close button / scrim
  all route to closePanel, which hides panel + scrim and unregisters; switching sections keeps it open;
  closePanel on a closed panel does nothing;
- in game: back while editing touch buttons cancels the edit (endTouchEdit + loadTouchLayout), otherwise stops;
- manifest: library, main and game activities opt in to enableOnBackInvokedCallback (Android 13+ ignores the callback without it).
Real gesture dispatch and drawing need device validation.
"""
import argparse
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


def method(source, signature):
    if source.count(signature) != 1:
        raise ValueError(f'expected exactly one production method: {signature}')
    begin = source.index(signature)
    brace = source.index('{', begin)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[begin:end]


SCAFFOLD = r'''
import java.util.*;
class android {
    static class os {
        static class Build { static class VERSION { static int SDK_INT=36; } }   // 测试改它走版本判断两边
        static class SystemClock { static long now=100000; static long elapsedRealtime() { return now; } }   // #2920 双按确认的时钟，测试拨它
    }
    static class widget {   // #2920 「再按一次退出」提示：记下弹了几次、撤了几次
        static class Toast {
            static final int LENGTH_SHORT=0; static int shown, cancelled;
            static Toast makeText(Object context, int text, int length) { return new Toast(); }
            void show() { shown++; } void cancel() { cancelled++; }
        }
    }
    static class view {
        static class View {
            static final int VISIBLE=0, GONE=8;
            int visibility=GONE;
            void setVisibility(int v) { visibility=v; }
        }
    }
    static class window {
        interface OnBackInvokedCallback { void onBackInvoked(); }
        static class OnBackInvokedDispatcher {
            static final int PRIORITY_DEFAULT=0;
            final List<OnBackInvokedCallback> stack=new ArrayList<>();
            void registerOnBackInvokedCallback(int priority, OnBackInvokedCallback cb) { stack.add(cb); }
            void unregisterOnBackInvokedCallback(OnBackInvokedCallback cb) { stack.remove(cb); }
            /** 系统返回：有登记的回调就交给最后登记的那个，否则走默认（退出本页） */
            boolean back() { if (stack.isEmpty()) return false; stack.get(stack.size()-1).onBackInvoked(); return true; }
        }
    }
}
class R { static class string { static final int game_back_confirm=1; } }
class Build extends android.os.Build {}   // MainActivity 里写的是 import 过的 Build
class ActivityBase { int defaultBacks; public void onBackPressed() { defaultBacks++; } }   // 系统缺省返回 = 退出本页
class Params { int marginEnd; void setMarginEnd(int m) { marginEnd=m; } }
class Notice { Params params; void setLayoutParams(Params p) { params=p; } }
class Shelf { String selectedId() { return "g"; } }
class TouchPad { boolean editing; boolean editing() { return editing; } }
public class PanelBackFixture {
    static class LibraryFixture extends ActivityBase {
        static final int PANEL_APP=0, PANEL_GAME=1;
        int panelShown=-1; boolean panelBackRegistered; int panelWidth=600;
        android.view.View appSection=new android.view.View(), gameSection=new android.view.View(),
            moreScroll=new android.view.View(), scrim=new android.view.View();
        Params noticeParams=new Params(); Notice notice=new Notice(); Shelf shelf=new Shelf();
        int modsOpened;
        void openMods(String id) { modsOpened++; }
        final android.window.OnBackInvokedDispatcher dispatcher=new android.window.OnBackInvokedDispatcher();
        android.window.OnBackInvokedDispatcher getOnBackInvokedDispatcher() { return dispatcher; }
        @@PANEL_BACK@@
        @@CLOSE@@
        @@TOGGLE@@
        @@LIB_BACK_PRESSED@@
    }
    static class GameFixture extends ActivityBase {
        boolean gameMode=true, gameStopping;
        final org.s2arm.android.BackExitGuard backExitGuard=new org.s2arm.android.BackExitGuard();   // 真状态机（BackExitGuard.java 同编）
        android.widget.Toast backExitToast;
        TouchPad touchPad=new TouchPad();
        List<String> events=new ArrayList<>();
        void endTouchEdit() { touchPad.editing=false; events.add("end_edit"); }
        void loadTouchLayout() { events.add("load_layout"); }
        void stopGame(String why, boolean user) { events.add("stop"); }
        @@GAME_BACK@@
        @@GAME_BACK_PRESSED@@
    }
    static int fails;
    static void check(boolean ok, String what) { if (!ok) { fails++; System.out.println("✗ " + what); } }
    static boolean shown(android.view.View v) { return v.visibility==android.view.View.VISIBLE; }
    public static void main(String[] args) {
        LibraryFixture l=new LibraryFixture();
        check(!l.dispatcher.back(), "panel closed: back is not taken (page goes back as usual)");
        l.closePanel();
        check(l.panelShown==-1 && !shown(l.moreScroll) && l.dispatcher.stack.isEmpty(), "closePanel on a closed panel does nothing");
        l.togglePanel(LibraryFixture.PANEL_APP);
        check(shown(l.moreScroll) && shown(l.scrim) && shown(l.appSection) && !shown(l.gameSection), "open app panel: panel, scrim and app section shown");
        check(l.dispatcher.stack.size()==1, "open: exactly one back callback registered");
        check(l.noticeParams.marginEnd==l.panelWidth, "open: notice leaves room for the panel");
        l.togglePanel(LibraryFixture.PANEL_GAME);
        check(shown(l.moreScroll) && shown(l.scrim) && shown(l.gameSection) && !shown(l.appSection) && l.modsOpened==1, "switch section: panel stays open on game section and reloads it");
        check(l.dispatcher.stack.size()==1, "switch section: still one back callback");
        check(l.dispatcher.back(), "back with panel open is taken by the panel");
        check(l.panelShown==-1 && !shown(l.moreScroll) && !shown(l.scrim), "back closes panel and scrim");
        check(l.dispatcher.stack.isEmpty() && !l.panelBackRegistered, "back: callback unregistered, next back leaves the page");
        check(l.noticeParams.marginEnd==0, "closed: notice gets its full width back");
        l.togglePanel(LibraryFixture.PANEL_APP); l.togglePanel(LibraryFixture.PANEL_APP);
        check(!shown(l.moreScroll) && l.dispatcher.stack.isEmpty(), "same round button again closes and unregisters");
        l.togglePanel(LibraryFixture.PANEL_APP); l.closePanel();
        check(!shown(l.moreScroll) && !shown(l.scrim) && l.dispatcher.stack.isEmpty(), "close button / scrim path (closePanel) closes and unregisters");

        GameFixture g=new GameFixture(); g.touchPad.editing=true; g.onGameBack();
        check(g.events.equals(List.of("end_edit","load_layout")), "in game, back while editing touch buttons cancels the edit only: " + g.events);
        // #2920 再按一次退出：第一下只弹提示不退；窗口（2 秒）内第二下才退、提示撤掉；过了窗口重新算第一下；已在退出中不再处理
        g.events.clear(); android.widget.Toast.shown=0; android.widget.Toast.cancelled=0; g.onGameBack();
        check(g.events.isEmpty() && android.widget.Toast.shown==1, "in game, first back when not editing only shows the prompt: " + g.events);
        android.os.SystemClock.now+=500; g.onGameBack();
        check(g.events.equals(List.of("stop")) && g.backExitToast==null && android.widget.Toast.cancelled==1, "in game, second back within the window stops the game: " + g.events);
        g.touchPad=null; g.events.clear(); android.os.SystemClock.now+=5000; g.onGameBack(); android.os.SystemClock.now+=2500; g.onGameBack();
        check(g.events.isEmpty() && android.widget.Toast.shown==3, "in game, a second back after the window starts over (prompt again, no stop): " + g.events);
        android.os.SystemClock.now+=300; g.onGameBack();
        check(g.events.equals(List.of("stop")), "in game, back without touch pad stops the game on the second press: " + g.events);
        g.events.clear(); g.gameStopping=true; g.onGameBack(); g.onGameBack();
        check(g.events.isEmpty(), "in game, back while already stopping does nothing: " + g.events);
        // API 30–33：不建回调对象、不登记；返回走 onBackPressed，面板开着先收面板，游戏里同 onGameBack
        //   （30–32 没有回调接口；33 有接口，但 activity 级 enableOnBackInvokedCallback 34 起才生效，登记了也不被调用）
        for (int api : new int[]{30, 33}) {
            android.os.Build.VERSION.SDK_INT=api;
            String at="API " + api + ": ";
            LibraryFixture o=new LibraryFixture();
            check(o.panelBack==null, at + "no OnBackInvokedCallback object is created");
            o.togglePanel(LibraryFixture.PANEL_APP);
            check(shown(o.moreScroll) && o.dispatcher.stack.isEmpty() && !o.panelBackRegistered, at + "opening the panel registers nothing");
            o.onBackPressed();
            check(o.panelShown==-1 && !shown(o.moreScroll) && o.defaultBacks==0, at + "back closes the panel and stays on the page");
            o.onBackPressed();
            check(o.defaultBacks==1, at + "back with the panel closed leaves the page");
            GameFixture g30=new GameFixture(); g30.touchPad.editing=true; g30.onBackPressed();
            check(g30.events.equals(List.of("end_edit","load_layout")) && g30.defaultBacks==0, at + "in-game back cancels the touch edit first: " + g30.events);
            g30.events.clear(); g30.onBackPressed(); android.os.SystemClock.now+=500; g30.onBackPressed();
            check(g30.events.equals(List.of("stop")) && g30.defaultBacks==0, at + "in-game back pressed twice stops the game: " + g30.events);
            g30.gameMode=false; g30.events.clear(); g30.onBackPressed();
            check(g30.events.isEmpty() && g30.defaultBacks==1, at + "outside game mode back is the default");
        }
        // API 34+：onBackPressed 不接管（返回归回调；本页声明了 enableOnBackInvokedCallback，34 起生效，系统也不调它）
        android.os.Build.VERSION.SDK_INT=34;
        LibraryFixture n=new LibraryFixture(); n.togglePanel(LibraryFixture.PANEL_APP); n.onBackPressed();
        check(n.panelShown!=-1 && n.defaultBacks==1 && n.dispatcher.stack.size()==1, "API 34: onBackPressed leaves the panel to the callback");
        GameFixture g34=new GameFixture(); g34.onBackPressed();
        check(g34.events.isEmpty() && g34.defaultBacks==1, "API 34: in-game onBackPressed is the default (callback handles back)");
        if (fails==0) System.out.println("PASS: library panel back/close-button/scrim close and unregister; in-game back cancels touch edit first; API 30/33 onBackPressed / API 34 callback");
        System.out.println("BOUNDARY: actual source methods with fake views and dispatcher; real gesture dispatch and drawing need device validation");
        System.exit(fails==0 ? 0 : 1);
    }
}
'''


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--root', default=str(Path(__file__).resolve().parents[1]))
    p.add_argument('--javac', default=shutil.which('javac') or 'javac')
    p.add_argument('--java', default=shutil.which('java') or 'java')
    a = p.parse_args()
    app = Path(a.root) / 'app/src/main'
    src = app / 'java/org/s2arm/android'
    lib = (src / 'LibraryActivity.java').read_text(encoding='utf-8')
    game = (src / 'MainActivity.java').read_text(encoding='utf-8')
    bad = []
    # 三种关法同一个入口：返回回调、「✕ 关闭」、遮罩都指向 closePanel
    field = re.search(r'private final android\.window\.OnBackInvokedCallback panelBack = [^;]+;', lib)
    if not field or 'this::closePanel' not in field.group(0):
        bad.append('panelBack callback must be this::closePanel')
    for what, pat in (('close button', r'closePanel\.setOnClickListener\(v -> closePanel\(\)\)'),
                      ('scrim', r'scrim\.setOnClickListener\(v -> closePanel\(\)\)')):
        if not re.search(pat, lib):
            bad.append(f'{what} must call closePanel()')
    manifest = (app / 'AndroidManifest.xml').read_text(encoding='utf-8')
    # 游戏实际跑在 GameActivity（:game 进程，继承 MainActivity）：只声明 MainActivity 时游戏里返回仍直接结束（12-05 vivo 实测）
    for act in ('.LibraryActivity', '.MainActivity', '.GameActivity'):
        m = re.search(r'<activity\b[^>]*android:name="' + re.escape(act) + r'"[^>]*>', manifest, re.S)
        if not m or 'android:enableOnBackInvokedCallback="true"' not in m.group(0):
            bad.append(f'{act} must declare android:enableOnBackInvokedCallback="true"')
    for b in bad:
        print('✗ ' + b)
    harness_src = (SCAFFOLD
                   .replace('@@PANEL_BACK@@', field.group(0).replace('private ', '') if field else '')
                   .replace('@@CLOSE@@', method(lib, 'private void closePanel()'))
                   .replace('@@TOGGLE@@', method(lib, 'private void togglePanel(int section)'))
                   .replace('@@GAME_BACK@@', method(game, 'private void onGameBack()'))
                   .replace('@@LIB_BACK_PRESSED@@', method(lib, '@Override public void onBackPressed()'))
                   .replace('@@GAME_BACK_PRESSED@@', method(game, '@Override public void onBackPressed()')))
    with tempfile.TemporaryDirectory(prefix='s2a-panel-back-') as temp:
        harness = Path(temp) / 'PanelBackFixture.java'
        harness.write_text(harness_src, encoding='utf-8')
        subprocess.run([a.javac, '-encoding', 'UTF-8', '-d', temp, str(harness), str(app / 'java/org/s2arm/android/BackExitGuard.java')], check=True)
        rc = subprocess.run([a.java, '-cp', temp, 'PanelBackFixture']).returncode
    return 1 if bad or rc else 0


if __name__ == '__main__':
    sys.exit(main())
