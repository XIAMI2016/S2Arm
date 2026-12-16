#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""App 界面语言（同 iOS「界面语言」）的安卓这一层：真 UiLanguageSettings / UiLanguage，Android 边界换成离线替身。
核：
- 套语言：跟随系统原样返回 context；选过语言就叠一层「只含语言」的覆盖配置（不复制整份配置，转屏 / 换尺寸照系统走），
  进程缺省语言跟着变（游戏语言「跟随系统」读 LocaleList.getDefault()，所以跟着界面语言走，同 iOS）；
  进程内只取一次：起来以后再改文件，这个进程照旧（重开 App 才生效，同 iOS）；
- 选择框：七项、勾上存着的那一项；选别的存下来、弹「重开 App 后生效」、回调；选同一项不存不弹；
- 接线：Application 和每个直接继承 Activity / Service 的类都在 attachBaseContext 里套（GameActivity 继承 MainActivity）；
  清单登记 S2ArmApplication；不声明 localeConfig、不调 LocaleManager / setApplicationLocales（当场切语言会重建游戏局）；
  入口在游戏库「App」栏、下面一句常驻的「重开 App 后生效」；四指菜单不放；BootSpecSource 照旧读 LocaleList.getDefault()。
负对照（各自红在点名那一项）：PackActivity 漏套；覆盖配置复制整份系统配置；不按进程只取一次；清单声明 localeConfig。
没跑真机：切语言、重开后两个进程的文字、游戏「跟随系统」跟着变由维护方在真机上验。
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
MANIFEST = ANDROID / 'app/src/main/AndroidManifest.xml'

STUBS = {
'android/os/LocaleList.java': '''package android.os; public final class LocaleList { private static LocaleList dflt=new LocaleList(java.util.Locale.ENGLISH); final java.util.Locale[] l;
 public LocaleList(java.util.Locale... l){this.l=l;} public java.util.Locale get(int i){return l[i];} public static LocaleList getDefault(){return dflt;} public static void setDefault(LocaleList x){dflt=x;}
 @Override public boolean equals(Object o){return o instanceof LocaleList && java.util.Arrays.equals(l,((LocaleList)o).l);} @Override public int hashCode(){return java.util.Arrays.hashCode(l);} }''',
'android/content/res/Configuration.java': '''package android.content.res; public class Configuration { public boolean copied; public android.os.LocaleList locales;
 public Configuration(){} public Configuration(Configuration o){copied=true; locales=o==null?null:o.locales;} public void setLocales(android.os.LocaleList x){locales=x;} }''',
'android/content/res/Resources.java': '''package android.content.res; public class Resources { public Configuration getConfiguration(){Configuration c=new Configuration(); c.setLocales(new android.os.LocaleList(java.util.Locale.ENGLISH)); return c;} }''',
'android/content/Context.java': '''package android.content; public class Context { public java.io.File files; public android.content.res.Configuration made; public Context parent;
 public java.io.File getFilesDir(){return files;} public android.content.res.Resources getResources(){return new android.content.res.Resources();}
 public Context createConfigurationContext(android.content.res.Configuration c){Context x=new Context(); x.files=files; x.made=c; x.parent=this; return x;}
 public String getString(int id,Object... a){return "resource:"+id+(a.length==0?"":java.util.Arrays.toString(a));}}''',
'android/content/DialogInterface.java': '''package android.content; public class DialogInterface { public boolean dismissed; public interface OnClickListener { void onClick(DialogInterface d,int which); } public void dismiss(){dismissed=true;} }''',
'android/app/Activity.java': '''package android.app; public class Activity extends android.content.Context {}''',
'android/app/AlertDialog.java': '''package android.app; public class AlertDialog extends android.content.DialogInterface {
 public static java.util.List<String> shown=new java.util.ArrayList<>(); public static CharSequence[] items; public static int checked; public static android.content.DialogInterface.OnClickListener choose;
 public static class Builder { String d=""; public Builder(Activity a){} public Builder setTitle(int i){d+="title:"+i;return this;} public Builder setMessage(int i){d+=" message:"+i;return this;}
  public Builder setSingleChoiceItems(CharSequence[] x,int c,android.content.DialogInterface.OnClickListener l){items=x;checked=c;choose=l;d+=" choice";return this;}
  public Builder setPositiveButton(int i,Object l){d+=" ok:"+i;return this;} public Builder setNegativeButton(int i,Object l){d+=" cancel:"+i;return this;}
  public AlertDialog show(){shown.add(d);return new AlertDialog();} } }''',
'android/widget/Toast.java': '''package android.widget; public class Toast { public static final int LENGTH_LONG=1; public static Toast makeText(android.content.Context c,int r,int d){return new Toast();} public void show(){} }''',
'android/util/Log.java': '''package android.util; public class Log {public static int i(String a,String b){return 0;} public static int w(String a,String b,Throwable t){return 0;} }''',
'android/R.java': '''package android; public class R {public static class string {public static final int cancel=2;}}''',
'org/s2arm/android/R.java': '''package org.s2arm.android; public class R {public static class string {public static final int ui_language=40, ui_language_item=41, ui_language_restart=42, ui_language_save_failed=43,
 ui_language_system=50, ui_language_zh_hans=51, ui_language_zh_hant=52, ui_language_en=53, ui_language_ja=54, ui_language_es=55, ui_language_fr=56, game_language_got_it=60;}}''',
}

PROBE = r'''package org.s2arm.android;
import android.app.*; import android.content.*; import android.os.LocaleList; import java.io.File; import java.nio.file.*; import java.util.Locale;
public final class Probe {
  static int checks;
  static void eq(Object got,Object want,String what){checks++; if(!java.util.Objects.equals(got,want)) throw new AssertionError(what+": got "+got+" want "+want);}
  static void reset(){ try{ java.lang.reflect.Field f=UiLanguageSettings.class.getDeclaredField("startValue"); f.setAccessible(true); f.set(null,null);}catch(Exception e){throw new RuntimeException(e);} }
  public static void main(String[] a) throws Exception {
    File dir=Files.createTempDirectory("s2a-ui-probe").toFile(); Activity base=new Activity(); base.files=dir;
    Locale before=Locale.getDefault();
    // 跟随系统：原样返回，缺省语言不动
    reset(); eq(UiLanguageSettings.wrap(base)==base, true, "system: same context"); eq(Locale.getDefault(), before, "system: default locale untouched");
    // 选了繁中：叠一层只含语言的覆盖配置，进程缺省语言跟着变
    reset(); UiLanguage.write(dir,"zh-Hant");
    Context w=UiLanguageSettings.wrap(base);
    eq(w!=base && w.parent==base, true, "chosen: wrapped context");
    eq(w.made.copied, false, "override carries only the locale, not a copy of the whole configuration");
    eq(w.made.locales.get(0).toLanguageTag(), "zh-Hant", "override locale");
    eq(Locale.getDefault().toLanguageTag(), "zh-Hant", "process default locale follows (game follow-system language)");
    eq(LocaleList.getDefault().get(0).toLanguageTag(), "zh-Hant", "LocaleList default follows (BootSpecSource reads it)");
    // 进程内只取一次：起来以后改成日文，这个进程照旧繁中
    UiLanguage.write(dir,"ja");
    eq(UiLanguageSettings.wrap(base).made.locales.get(0).toLanguageTag(), "zh-Hant", "same process keeps its start-up language");
    // 选择框：勾上存着的（日文 = 第 5 项），选简中 → 存、弹重开提示、回调
    int[] changed={0}; AlertDialog.shown.clear();
    UiLanguageSettings.show(base, ()->changed[0]++);
    eq(AlertDialog.items.length, 7, "seven choices"); eq(String.valueOf(AlertDialog.items[0]), "resource:50", "first is follow system"); eq(AlertDialog.checked, 4, "stored choice checked");
    DialogInterface d=new DialogInterface(); AlertDialog.choose.onClick(d,1);
    eq(d.dismissed, true, "dialog closes"); eq(UiLanguage.read(dir), "zh-Hans", "stored zh-Hans"); eq(changed[0], 1, "changed callback");
    eq(AlertDialog.shown.get(AlertDialog.shown.size()-1).contains("message:42"), true, "restart hint shown after a change");
    // 选同一项：不存不弹
    int alerts=AlertDialog.shown.size(); UiLanguageSettings.show(base, ()->changed[0]++); AlertDialog.choose.onClick(new DialogInterface(),1);
    eq(changed[0], 1, "same choice: no callback"); eq(AlertDialog.shown.size(), alerts+1, "same choice: no restart hint");
    // 选回跟随系统：删文件
    UiLanguageSettings.show(base, ()->changed[0]++); AlertDialog.choose.onClick(new DialogInterface(),0);
    eq(new File(dir,"ui_language").exists(), false, "follow system deletes the file");
    // 那一行的字写存着的选择
    eq(UiLanguageSettings.item(base), "resource:41[resource:50]", "row shows follow system");
    UiLanguage.write(dir,"fr"); eq(UiLanguageSettings.item(base), "resource:41[resource:56]", "row shows Français");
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
        for name in ('UiLanguage.java', 'UiLanguageSettings.java'):
            body = (java_overrides or {}).get(name) or (JAVA / name).read_text(encoding='utf-8')
            (pkg / name).write_text(body, encoding='utf-8')
        (pkg / 'Probe.java').write_text(PROBE, encoding='utf-8')
        out = t / 'out'
        javac = subprocess.run(['javac', '-encoding', 'UTF-8', '-d', str(out), *[str(p) for p in src.rglob('*.java')]], capture_output=True, text=True)
        if javac.returncode:
            return javac.returncode, javac.stdout + javac.stderr
        run = subprocess.run(['java', '-cp', str(out), 'org.s2arm.android.Probe'], capture_output=True, text=True)
        return run.returncode, run.stdout + run.stderr


WRAP = 'super.attachBaseContext(UiLanguageSettings.wrap(base));'


def code(text):
    """去掉 // 与 /* */ 注释（注释里讲「为什么不用 LocaleManager」之类不算调用）。"""
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def wiring(sources, manifest):
    """sources = {类名: 源码}（app 里全部 .java）；返回不满足的项。"""
    bad = []
    for name, text in sorted(sources.items()):
        if re.search(r'\bclass ' + name + r'\s+extends\s+(Activity|Service|Application)\b', text) and WRAP not in text:
            bad.append(name + ' applies the interface language')
    if 'S2ArmApplication' not in sources or WRAP not in sources['S2ArmApplication']:
        bad.append('S2ArmApplication applies the interface language')
    if not re.search(r'<application android:name="\.S2ArmApplication"', manifest):
        bad.append('manifest registers S2ArmApplication')
    if 'localeConfig' in manifest:
        bad.append('no localeConfig (no system app-language page)')
    if any(re.search(r'setApplicationLocales|LocaleManager', code(t)) for t in sources.values()):
        bad.append('no LocaleManager / setApplicationLocales (live switch would recreate the game)')
    lib = sources.get('LibraryActivity', '')
    if not re.search(r'Button uiLanguage = new Button\(this\);\s*uiLanguage\.setText\(UiLanguageSettings\.item\(this\)\);\s*'
                     r'uiLanguage\.setOnClickListener\(v -> UiLanguageSettings\.show\(this, \(\) -> uiLanguage\.setText\(UiLanguageSettings\.item\(this\)\)\)\);\s*'
                     r'appSection\.addView\(uiLanguage\);', lib):
        bad.append('library App section has the interface language row')
    if not re.search(r'uiLanguageNote\.setText\(R\.string\.ui_language_restart\);.*?appSection\.addView\(uiLanguageNote\);', lib, re.S):
        bad.append('row carries the reopen-the-app hint')
    if 'UiLanguageSettings' in code(sources.get('MainActivity', '')).replace(WRAP, ''):
        bad.append('not in the four-finger menu')
    if 'UiLanguage.country(locale, android.content.res.Resources.getSystem()' not in sources.get('BootSpecSource', ''):
        bad.append('game region stays the phone\'s, not the interface language\'s')
    if 'LocaleList.getDefault().get(0)' not in sources.get('BootSpecSource', ''):
        bad.append('game follow-system language reads LocaleList.getDefault()')
    return bad


def app_sources():
    return {p.stem: p.read_text(encoding='utf-8') for p in JAVA.glob('*.java')}


class UiLanguageSettingsTest(unittest.TestCase):
    def test_settings_probe(self):
        rc, out = compile_and_run()
        self.assertEqual(rc, 0, out)
        self.assertIn('PROBE PASS', out)

    def test_wiring(self):
        self.assertEqual(wiring(app_sources(), MANIFEST.read_text(encoding='utf-8')), [])

    def test_negative_controls(self):
        print('【负对照开始】')
        sources, manifest = app_sources(), MANIFEST.read_text(encoding='utf-8')
        # 一：PackActivity 漏套
        s = dict(sources)
        s['PackActivity'] = s['PackActivity'].replace(WRAP, 'super.attachBaseContext(base);')
        self.assertEqual(wiring(s, manifest), ['PackActivity applies the interface language'])
        print('负对照一（PackActivity 漏套）：红在「PackActivity applies the interface language」')
        # 二：覆盖配置复制整份系统配置（会把转屏 / 尺寸也钉死）
        settings = (JAVA / 'UiLanguageSettings.java').read_text(encoding='utf-8')
        broken = settings.replace('Configuration only = new Configuration();', 'Configuration only = new Configuration(base.getResources().getConfiguration());')
        self.assertNotEqual(broken, settings)
        rc, out = compile_and_run({'UiLanguageSettings.java': broken})
        self.assertNotEqual(rc, 0)
        self.assertIn('override carries only the locale', out)
        print('负对照二（复制整份配置）：红在「override carries only the locale」')
        # 三：不按进程只取一次（每次现读文件）
        broken = settings.replace('if (startValue == null) startValue = UiLanguage.read(base.getFilesDir());', 'startValue = UiLanguage.read(base.getFilesDir());')
        self.assertNotEqual(broken, settings)
        rc, out = compile_and_run({'UiLanguageSettings.java': broken})
        self.assertNotEqual(rc, 0)
        self.assertIn('same process keeps its start-up language', out)
        print('负对照三（不按进程只取一次）：红在「same process keeps its start-up language」')
        # 四：清单声明 localeConfig
        m = manifest.replace('<application android:name=".S2ArmApplication"', '<application android:name=".S2ArmApplication" android:localeConfig="@xml/locales_config"')
        self.assertEqual(wiring(sources, m), ['no localeConfig (no system app-language page)'])
        print('负对照四（声明 localeConfig）：红在「no localeConfig」')
        print('【负对照结束】')


if __name__ == '__main__':
    sys.exit(0 if unittest.main(exit=False, verbosity=1).result.wasSuccessful() else 1)
