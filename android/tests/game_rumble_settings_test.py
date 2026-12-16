#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""震动强度档位（按款 0..5，同 iOS S2ARumbleLevel）的安卓这一层：真 GameRumbleSettings / GameRumble，Android 边界与 JNI 换成离线替身。
核：
- 起局：这款存的档位交给原生（没存过 = 2「标准」）；程序号不合规按 2；一个进程只交一次；
- 四指菜单六档：勾上现在那一档；选了别的当场交给原生、存下来、试震；选同一档不交不存、照样试震；选「标准」删文件；
  试震：原生说能震才在 0.3 秒后停，说不能震就不排停；
- 接线：MainActivity 在起局 try 里交档位（紧跟游戏音量那一处，起宿主之前）；四指菜单只在游戏局有「震动强度」这一行，
  这一行亮不亮只看原生 NativeBridge.rumbleOutlet()（与游戏震动选出口同一份规则），没有马达会震时变灰（动作为 null），
  Java 不另写一份规则；NativeBridge 声明的四个 JNI 都在 phone_feedback.c 实现；
  试震走 rumble_submit，不改游戏自己记的左右两路（g_pair）。
负对照（各自红在点名那一项）：起局不交原生；选同一档也存；菜单行不变灰；试震改走 s2a_pad_set_rumble_pair；
  菜单行改回 Java 自己按两个开关判亮暗。
没跑真机：试震手感、各档差别由维护方在真机上验。倍率与振幅换算见 rumble_level_reference_test.py / phone_feedback_test.c。
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ANDROID = Path(__file__).resolve().parents[1]
REPO = ANDROID.parent
JAVA = ANDROID / 'app/src/main/java/org/s2arm/android'

STUBS = {
'android/content/Context.java': '''package android.content; public class Context { public java.io.File files;
 public java.io.File getFilesDir(){return files;}
 public String getString(int id,Object... a){return "resource:"+id+(a.length==0?"":java.util.Arrays.toString(a));}}''',
'android/content/Intent.java': '''package android.content; public class Intent {public java.util.Map<String,String> m=new java.util.HashMap<>(); public Intent putExtra(String k,String v){m.put(k,v);return this;} public String getStringExtra(String k){return m.get(k);}}''',
'android/content/DialogInterface.java': '''package android.content; public class DialogInterface { public boolean dismissed; public interface OnClickListener { void onClick(DialogInterface d,int which); } public void dismiss(){dismissed=true;} }''',
'android/app/Activity.java': '''package android.app; public class Activity extends android.content.Context {}''',
'android/app/AlertDialog.java': '''package android.app; public class AlertDialog extends android.content.DialogInterface {
 public static CharSequence[] items; public static int checked; public static android.content.DialogInterface.OnClickListener choose; public static int shown;
 public static class Builder { public Builder(Activity a){} public Builder setTitle(int i){return this;}
  public Builder setSingleChoiceItems(CharSequence[] x,int c,android.content.DialogInterface.OnClickListener l){items=x;checked=c;choose=l;return this;}
  public Builder setNegativeButton(int i,Object l){return this;} public AlertDialog show(){shown++;return new AlertDialog();} } }''',
'android/os/Looper.java': '''package android.os; public class Looper { public static Looper getMainLooper(){return new Looper();} }''',
'android/os/Handler.java': '''package android.os; public class Handler { public static java.util.List<Runnable> posted=new java.util.ArrayList<>(); public static java.util.List<Long> delays=new java.util.ArrayList<>();
 public Handler(Looper l){} public boolean postDelayed(Runnable r,long ms){posted.add(r);delays.add(ms);return true;} }''',
'android/widget/Toast.java': '''package android.widget; public class Toast { public static final int LENGTH_LONG=1; public static Toast makeText(android.content.Context c,int r,int d){return new Toast();} public void show(){} }''',
'android/util/Log.java': '''package android.util; public class Log {public static int i(String a,String b){return 0;} public static int w(String a,String b,Throwable t){return 0;} }''',
'android/R.java': '''package android; public class R {public static class string {public static final int cancel=2;}}''',
'org/s2arm/android/R.java': '''package org.s2arm.android; public class R {public static class string {public static final int rumble_strength=20, rumble_strength_item=21,
 rumble_level_0=30, rumble_level_1=31, rumble_level_2=32, rumble_level_3=33, rumble_level_4=34, rumble_level_5=35, rumble_strength_save_failed=22;}}''',
'org/s2arm/android/GameActivity.java': '''package org.s2arm.android; final class GameActivity { static final String TITLE_EXTRA="org.s2arm.android.TITLE"; }''',
'org/s2arm/android/NativeBridge.java': '''package org.s2arm.android; final class NativeBridge { static java.util.List<Integer> levels=new java.util.ArrayList<>(); static boolean canPreview=true; static int previews, stops;
 static void setRumbleLevel(int l){levels.add(l);} static boolean previewRumble(){previews++;return canPreview;} static void stopRumblePreview(){stops++;} }''',
}

PROBE = r'''package org.s2arm.android;
import android.app.*; import android.content.*; import android.os.Handler; import java.io.File; import java.nio.file.*;
public final class Probe {
  static int checks;
  static void eq(Object got,Object want,String what){checks++; if(!java.util.Objects.equals(got,want)) throw new AssertionError(what+": got "+got+" want "+want);}
  static Intent game(String id){Intent i=new Intent(); if(id!=null) i.putExtra(GameActivity.TITLE_EXTRA,id); return i;}
  static void reset(){ try{ java.lang.reflect.Field f=GameRumbleSettings.class.getDeclaredField("applied"); f.setAccessible(true); f.setBoolean(null,false);}catch(Exception e){throw new RuntimeException(e);} NativeBridge.levels.clear(); }
  public static void main(String[] a) throws Exception {
    File dir=Files.createTempDirectory("s2a-rumble-probe").toFile(); Activity act=new Activity(); act.files=dir; String id="0100ABCD00000001";
    // 起局：没存过交「标准」2；一个进程只交一次
    reset(); GameRumbleSettings.apply(act, game(id)); eq(NativeBridge.levels.toString(), "[2]", "never set: native gets standard");
    GameRumble.write(dir,id,5); GameRumbleSettings.apply(act, game(id)); eq(NativeBridge.levels.toString(), "[2]", "second apply in the same process: nothing");
    reset(); GameRumbleSettings.apply(act, game(id)); eq(NativeBridge.levels.toString(), "[5]", "saved 5: native gets 5");
    reset(); GameRumbleSettings.apply(act, game("../../x")); eq(NativeBridge.levels.toString(), "[2]", "bad title: standard");
    // 四指菜单六档：勾上现在那一档（5），选「弱」0 → 当场交原生、存、试震，0.3 秒后停
    NativeBridge.levels.clear(); GameRumbleSettings.showInGame(act,id);
    eq(AlertDialog.items.length, 6, "six levels"); eq(String.valueOf(AlertDialog.items[5]), "resource:35", "Max blast is listed"); eq(AlertDialog.checked, 5, "current level checked");
    DialogInterface d=new DialogInterface(); AlertDialog.choose.onClick(d,0);
    eq(d.dismissed, true, "dialog closes"); eq(NativeBridge.levels.toString(), "[0]", "live: native gets 0"); eq(GameRumble.read(dir,id), 0, "stored 0");
    eq(NativeBridge.previews, 1, "preview after a change"); eq(Handler.delays.toString(), "[300]", "preview stops after 0.3 s");
    Handler.posted.get(0).run(); eq(NativeBridge.stops, 1, "preview stopped");
    // 选同一档：不交不存，照样试震
    GameRumbleSettings.showInGame(act,id); AlertDialog.choose.onClick(new DialogInterface(),0);
    eq(NativeBridge.levels.size(), 1, "same level: native untouched"); eq(NativeBridge.previews, 2, "same level: still previews");
    // 原生说不能震（没有出口）：不排停
    NativeBridge.canPreview=false; GameRumbleSettings.preview(); eq(Handler.posted.size(), 2, "no output: no stop scheduled");
    NativeBridge.canPreview=true;
    // 选「标准」：交原生 2、删文件
    GameRumbleSettings.showInGame(act,id); AlertDialog.choose.onClick(new DialogInterface(),2);
    eq(NativeBridge.levels.get(NativeBridge.levels.size()-1), 2, "back to standard"); eq(new File(dir,"game_rumble/"+id).exists(), false, "standard deletes the file");
    // 菜单那一行的字
    eq(GameRumbleSettings.item(act,id), "resource:21[resource:32]", "menu row shows Standard");
    GameRumble.write(dir,id,5); eq(GameRumbleSettings.item(act,id), "resource:21[resource:35]", "menu row shows Max blast");
    System.out.println("PROBE PASS "+checks);
  }
}'''


def compile_and_run(java_overrides=None):
    with tempfile.TemporaryDirectory() as t:
        t = Path(t)
        src = t / 'src'
        for rel, body in STUBS.items():
            p = src / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(body, encoding='utf-8')
        pkg = src / 'org/s2arm/android'
        for name in ('GameRumble.java', 'GameRumbleSettings.java'):
            body = (java_overrides or {}).get(name) or (JAVA / name).read_text(encoding='utf-8')
            (pkg / name).write_text(body, encoding='utf-8')
        (pkg / 'Probe.java').write_text(PROBE, encoding='utf-8')
        out = t / 'out'
        javac = subprocess.run(['javac', '-encoding', 'UTF-8', '-d', str(out), *[str(p) for p in src.rglob('*.java')]], capture_output=True, text=True)
        if javac.returncode:
            return javac.returncode, javac.stdout + javac.stderr
        run = subprocess.run(['java', '-cp', str(out), 'org.s2arm.android.Probe'], capture_output=True, text=True)
        return run.returncode, run.stdout + run.stderr


MAIN = 'android/app/src/main/java/org/s2arm/android/MainActivity.java'
BRIDGE = 'android/app/src/main/java/org/s2arm/android/NativeBridge.java'
FEEDBACK = 'android/native/phone_feedback.c'
WIRED = [MAIN, BRIDGE, FEEDBACK]


def read(rel):
    return (REPO / rel).read_text(encoding='utf-8')


def wiring(sources):
    bad = []
    main = sources[MAIN]
    vol = main.find('GameVolumeSettings.apply(this, getIntent());')
    rum = main.find('GameRumbleSettings.apply(this, getIntent());')
    host = main.find('NativeBridge.createGame()')
    if rum < 0:
        bad.append('MainActivity hands the level over at start')
    elif not (0 <= vol < rum and (host < 0 or rum < host)):
        bad.append('level handed over next to the game volume, before the host is created')
    menu = main[main.find('private void showTouchMenu()'):]
    menu = menu[:menu.find('\n    }\n')]
    row = re.search(r'if \(gameMode\) \{[^{}]*震动强度[^\n]*\n(.*?)\n        \}\n', menu, re.S)
    body = row.group(1) if row else ''
    if 'GameRumbleSettings.item(this, titleId)' not in body or 'GameRumbleSettings.showInGame(this, titleId)' not in body:
        bad.append('four-finger menu has the rumble strength row, game mode only')
    if 'actions.add(canRumble ? () -> GameRumbleSettings.showInGame(this, titleId) : null);' not in body:
        bad.append('row greyed out when no motor can rumble')
    if 'boolean canRumble = NativeBridge.rumbleOutlet() != 0;' not in body or re.search(r'hasVibrator\(\)|hasMotor\(\)|\.rumble\(\)', body):
        bad.append('row lit by the native outlet, no second rule in Java')
    bridge = sources[BRIDGE]
    for decl in ('static native void setRumbleLevel(int level);', 'static native boolean previewRumble();', 'static native void stopRumblePreview();',
                 'static native int rumbleOutlet();'):
        if decl not in bridge:
            bad.append('NativeBridge declares ' + decl.split('(')[0].split()[-1])
    fb = sources[FEEDBACK]
    for name in ('setRumbleLevel', 'previewRumble', 'stopRumblePreview', 'rumbleOutlet'):
        if 'Java_org_s2arm_android_NativeBridge_' + name + '(' not in fb:
            bad.append('phone_feedback.c implements ' + name)
    pv = fb[fb.find('Java_org_s2arm_android_NativeBridge_previewRumble('):]
    pv = pv[:pv.find('\n}\n')]
    if 'rumble_submit(session, v);' not in pv or 's2a_pad_set_rumble_pair' in pv:
        bad.append("preview leaves the game's own pair alone")
    return bad


class GameRumbleSettingsTest(unittest.TestCase):
    def test_settings_probe(self):
        rc, out = compile_and_run()
        self.assertEqual(rc, 0, out)
        self.assertIn('PROBE PASS', out)

    def test_wiring(self):
        self.assertEqual(wiring({k: read(k) for k in WIRED}), [])

    def test_negative_controls(self):
        print('【负对照开始】')
        settings = (JAVA / 'GameRumbleSettings.java').read_text(encoding='utf-8')
        # 一：起局不交原生
        broken = settings.replace('        NativeBridge.setRumbleLevel(level);\n', '')
        self.assertNotEqual(broken, settings)
        rc, out = compile_and_run({'GameRumbleSettings.java': broken})
        self.assertNotEqual(rc, 0)
        self.assertIn('never set: native gets standard', out)
        print('负对照·预期：负对照一（起局不交原生）：红在「never set: native gets standard」')
        # 二：选同一档也交原生、也存
        broken = settings.replace('                if (which != current) {', '                if (true) {')
        self.assertNotEqual(broken, settings)
        rc, out = compile_and_run({'GameRumbleSettings.java': broken})
        self.assertNotEqual(rc, 0)
        self.assertIn('same level: native untouched', out)
        print('负对照·预期：负对照二（选同一档也交）：红在「same level: native untouched」')
        sources = {k: read(k) for k in WIRED}
        # 三：菜单行不变灰
        s = dict(sources)
        s[MAIN] = s[MAIN].replace('actions.add(canRumble ? () -> GameRumbleSettings.showInGame(this, titleId) : null);',
                                  'actions.add(() -> GameRumbleSettings.showInGame(this, titleId));')
        self.assertEqual(wiring(s), ['row greyed out when no motor can rumble'])
        print('负对照·预期：负对照三（菜单行不变灰）：红在「row greyed out when no motor can rumble」')
        # 四：试震改走游戏那条提交（会改掉游戏自己记的左右两路）
        s = dict(sources)
        s[FEEDBACK] = s[FEEDBACK].replace('    rumble_submit(session, v);\n    return JNI_TRUE;', '    s2a_pad_set_rumble_pair(session, v);\n    return JNI_TRUE;')
        self.assertNotEqual(s[FEEDBACK], sources[FEEDBACK])
        self.assertEqual(wiring(s), ["preview leaves the game's own pair alone"])
        print('负对照·预期：负对照四（试震改走 s2a_pad_set_rumble_pair）：红在「preview leaves the game\'s own pair alone」')
        # 五：菜单行改回 Java 自己按两个开关判亮暗（手柄有马达但关着时会亮着却不震）
        s = dict(sources)
        s[MAIN] = s[MAIN].replace('boolean canRumble = NativeBridge.rumbleOutlet() != 0;',
                                  'boolean canRumble = (phoneFeedback != null && phoneFeedback.hasVibrator() && phoneFeedback.rumble())\n'
                                  '                    || (padFeedback != null && padFeedback.hasMotor() && padFeedback.rumble());')
        self.assertNotEqual(s[MAIN], sources[MAIN])
        self.assertEqual(wiring(s), ['row lit by the native outlet, no second rule in Java'])
        print('负对照·预期：负对照五（菜单行 Java 自判亮暗）：红在「row lit by the native outlet, no second rule in Java」')
        print('【负对照结束】')


if __name__ == '__main__':
    sys.exit(0 if unittest.main(exit=False, verbosity=1).result.wasSuccessful() else 1)
