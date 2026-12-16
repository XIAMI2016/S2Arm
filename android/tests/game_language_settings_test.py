#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""游戏库「游戏语言」（按款选）的安卓这一层：真 GameLanguageSettings / GameLanguages / BootSpec，Android 边界换成离线替身。
核：
- 存值：选了存枚举名、跟随系统删键（同 iOS removeObjectForKey）、认不出的当跟随系统；
- 起局快照：跟随系统 / 没选过不往 intent 里放；选过放这款的值（别的款的不放）；
- :game 进程：intent 带了才设 S2A_SYSTEM_LANGUAGE、记下标签，BootSpec 的语言标签换成选的那种（过 BootSpec 的语言校验）；
  没带 / 认不出两样都不动；一个进程只设一次；
- 支持哪些语言读这款内容目录的 ctl/control.nacp；没有这个文件 = 不知道；程序号对不上报错；
- 选语言的框：列「跟随系统」+ 支持的（已选的留着），选别的存、弹「下次打开生效」、回调；选同一项不存不弹；
  「这款不支持 X，起局用 Y」按手机第一个系统语言的标签算（BootSpecSource.user 同一条路）；
- 接线：MainActivity 在 onCreate 的起局 try 里设（失败显示 Startup failed），在起宿主、调试环境通道之前，也在 onResume 让游戏库建 BootSpec 之前；游戏库建好 BootSpec 立刻换标签、在建会话之前；GameActivity.launch 带快照；
  库页面板打开时读支持表、按钮点开选语言的框。
没跑真机、没渲染布局、不证 libc 环境变量本身（Os.setenv 是替身）。宿主那一侧（ExplicitSystemLanguage、Host.Language）见
core-runtime/tests/GameLanguageBootTests.cs，标签与 SystemLocale.Map 逐个对见 game_language_reference_test.py。
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ANDROID = Path(__file__).resolve().parents[1]
JAVA = ANDROID / 'app/src/main/java/org/s2arm/android'

STUBS = {
'android/content/SharedPreferences.java': '''package android.content; public class SharedPreferences { public java.util.Map<String,String> data=new java.util.HashMap<>(); public int writes;
 public String getString(String k,String d){return data.getOrDefault(k,d);} public SharedPreferences edit(){return this;}
 public SharedPreferences putString(String k,String v){data.put(k,v);return this;} public SharedPreferences remove(String k){data.remove(k);return this;} public void apply(){writes++;} }''',
'android/content/Context.java': '''package android.content; public class Context {public static final int MODE_PRIVATE=0; public java.util.Map<String,SharedPreferences> prefs=new java.util.HashMap<>(); public java.io.File files;
 public SharedPreferences getSharedPreferences(String n,int m){return prefs.computeIfAbsent(n,k->new SharedPreferences());} public java.io.File getFilesDir(){return files;}
 public String getString(int id,Object... a){return "resource:"+id+(a.length==0?"":java.util.Arrays.toString(a));}}''',
'android/content/Intent.java': '''package android.content; public class Intent {public java.util.Map<String,String> m=new java.util.HashMap<>(); public Intent putExtra(String k,String v){m.put(k,v);return this;} public boolean hasExtra(String k){return m.containsKey(k);} public String getStringExtra(String k){return m.get(k);}}''',
'android/content/DialogInterface.java': '''package android.content; public class DialogInterface { public boolean dismissed; public interface OnClickListener { void onClick(DialogInterface d,int which); } public void dismiss(){dismissed=true;} }''',
'android/app/Activity.java': '''package android.app; public class Activity extends android.content.Context {}''',
'android/app/AlertDialog.java': '''package android.app; public class AlertDialog extends android.content.DialogInterface {
 public static java.util.List<String> shown=new java.util.ArrayList<>(); public static CharSequence[] items; public static int checked; public static android.content.DialogInterface.OnClickListener choose;
 public static class Builder { String d=""; public Builder(Activity a){} public Builder setTitle(int i){d+="title:"+i;return this;} public Builder setMessage(int i){d+=" message:"+i;return this;}
  public Builder setSingleChoiceItems(CharSequence[] x,int c,android.content.DialogInterface.OnClickListener l){items=x;checked=c;choose=l;d+=" choice";return this;}
  public Builder setPositiveButton(int i,Object l){d+=" ok:"+i;return this;} public Builder setNegativeButton(int i,Object l){d+=" cancel:"+i;return this;}
  public AlertDialog show(){shown.add(d);return new AlertDialog();} } }''',
'android/system/ErrnoException.java': '''package android.system; public class ErrnoException extends Exception {}''',
'android/system/Os.java': '''package android.system; public class Os {public static java.util.Map<String,String> env=new java.util.HashMap<>(); public static int sets; public static void setenv(String k,String v,boolean b)throws ErrnoException{env.put(k,v);sets++;}}''',
'android/util/Log.java': '''package android.util; public class Log {public static int i(String a,String b){return 0;} }''',
'android/R.java': '''package android; public class R {public static class string {public static final int cancel=2;}}''',
'org/s2arm/android/BootSpecSource.java': '''package org.s2arm.android; final class BootSpecSource { static String tag="zh-Hans-CN"; static int calls;
 static void user(BootSpec spec){calls++; spec.user.language=spec.language(tag);} }''',
# BootContract：只留 BootSpec / GameLanguageSettings.supported 用到的形状
'org/s2arm/android/BootContract.java': '''package org.s2arm.android; final class BootContract {
 static final class BadGame extends Exception { BadGame(String m){super(m);} }
 static final class Game { final String titleId, contentRoot, revisionDir, artifact, artifactSha256, inPlaceRoot;
  Game(String t,String inPlace,String revisionDir){titleId=t;contentRoot=null;this.revisionDir=revisionDir;artifact=null;artifactSha256=null;inPlaceRoot=inPlace;}
  java.io.File contentDir(java.io.File gameRoot){return inPlaceRoot!=null?new java.io.File(inPlaceRoot):new java.io.File(gameRoot,revisionDir);} }
 static Game next; static java.io.File opened;
 static Game open(java.io.File root) throws BadGame { opened=root; if(next==null) throw new BadGame("no game"); return next; } }''',
}

PROBE = r'''package org.s2arm.android;
import android.app.*; import android.content.*; import java.nio.file.*; import java.util.*;
public class LanguageProbe {
 static int checks;
 static void ck(boolean ok,String why){checks++;if(!ok)throw new AssertionError(why);}
 static void reset() throws Exception {for(String f:new String[]{"applied","bootTag"}){java.lang.reflect.Field x=GameLanguageSettings.class.getDeclaredField(f);x.setAccessible(true);x.set(null,f.equals("applied")?(Object)false:null);}
  android.system.Os.env.clear();android.system.Os.sets=0;}
 static String booted(){BootSpec s=new BootSpec(); BootSpecSource.user(s); GameLanguageSettings.applyTo(s); return s.user.language;}
 static byte[] nacp(long flag){byte[] b=new byte[0x4000];for(int i=0;i<4;i++)b[0x302C+i]=(byte)(flag>>>(8*i));return b;}
 public static void main(String[] a) throws Exception {
  Path tmp=Files.createTempDirectory("s2a-game-language");
  Activity act=new Activity(); act.files=tmp.toFile();
  SharedPreferences prefs=act.getSharedPreferences("game_language",0);
  String T="0100152000022000", U="0100000000010000";
  // 存值
  ck(GameLanguageSettings.saved(act,T).equals("system"),"never chosen = system");
  GameLanguageSettings.save(act,T,"Japanese"); ck("Japanese".equals(prefs.data.get(T)),"chosen stored as enum name");
  GameLanguageSettings.save(act,T,"system"); ck(!prefs.data.containsKey(T),"system removes the key");
  GameLanguageSettings.save(act,T,"Klingon"); ck(!prefs.data.containsKey(T),"unknown removes the key");
  prefs.data.put(T,"Klingon"); ck(GameLanguageSettings.saved(act,T).equals("system"),"unknown stored = system"); prefs.data.remove(T);
  ck(GameLanguageSettings.saved(act,null).equals("system"),"no title = system");
  // 起局快照
  Intent i=new Intent(); GameLanguageSettings.copyToLaunch(act,i,T); ck(!i.hasExtra(GameLanguageSettings.EXTRA),"never chosen: no extra");
  prefs.data.put(U,"French"); i=new Intent(); GameLanguageSettings.copyToLaunch(act,i,T); ck(!i.hasExtra(GameLanguageSettings.EXTRA),"another game's choice is not carried");
  prefs.data.put(T,"LatinAmericanSpanish"); i=new Intent(); GameLanguageSettings.copyToLaunch(act,i,T); ck("LatinAmericanSpanish".equals(i.getStringExtra(GameLanguageSettings.EXTRA)),"chosen: this game's value carried");
  prefs.data.put(T,"Klingon"); i=new Intent(); GameLanguageSettings.copyToLaunch(act,i,T); ck(!i.hasExtra(GameLanguageSettings.EXTRA),"unknown stored: no extra");
  i=new Intent(); GameLanguageSettings.copyToLaunch(act,i,null); ck(!i.hasExtra(GameLanguageSettings.EXTRA),"no title: no extra");
  // :game 进程
  reset(); ck(booted().equals("zh-Hans-CN"),"never applied: device tag");
  reset(); GameLanguageSettings.apply(new Intent()); ck(android.system.Os.sets==0&&booted().equals("zh-Hans-CN"),"follow system: no environment, device tag");
  reset(); GameLanguageSettings.apply(null); ck(android.system.Os.sets==0&&booted().equals("zh-Hans-CN"),"null intent: untouched");
  reset(); GameLanguageSettings.apply(new Intent().putExtra(GameLanguageSettings.EXTRA,"Klingon")); ck(android.system.Os.sets==0&&booted().equals("zh-Hans-CN"),"unknown extra: untouched");
  reset(); GameLanguageSettings.apply(new Intent().putExtra(GameLanguageSettings.EXTRA,"system")); ck(android.system.Os.sets==0&&booted().equals("zh-Hans-CN"),"system extra: untouched");
  reset(); GameLanguageSettings.apply(new Intent().putExtra(GameLanguageSettings.EXTRA,"LatinAmericanSpanish"));
  ck(Map.of("S2A_SYSTEM_LANGUAGE","LatinAmericanSpanish").equals(android.system.Os.env)&&android.system.Os.sets==1,"chosen: S2A_SYSTEM_LANGUAGE = enum name only: "+android.system.Os.env);
  ck(booted().equals("es-419"),"chosen: BootSpec language tag replaced");
  GameLanguageSettings.apply(new Intent().putExtra(GameLanguageSettings.EXTRA,"Japanese"));
  ck(android.system.Os.sets==1&&booted().equals("es-419"),"apply once per process");
  // 支持表
  Path rev=Files.createDirectories(tmp.resolve("games/"+T+"/revisions/r1/ctl"));
  BootContract.next=new BootContract.Game(T,null,"revisions/r1");
  ck(GameLanguageSettings.supported(act,T).isEmpty(),"no control.nacp: unknown");
  ck(BootContract.opened.equals(new java.io.File(tmp.toFile(),"games/"+T)),"opens files/games/<title>");
  Files.write(rev.resolve("control.nacp"),nacp((1<<2)|1));
  ck(GameLanguageSettings.supported(act,T).equals(List.of("AmericanEnglish","Japanese")),"revision control.nacp read");
  Files.move(rev.resolve("control.nacp"),tmp.resolve("nacp.object")); Files.createSymbolicLink(rev.resolve("control.nacp"),tmp.resolve("nacp.object"));   // 真机导入后是指向 objects/ 的链接
  ck(GameLanguageSettings.supported(act,T).equals(List.of("AmericanEnglish","Japanese")),"revision control.nacp through a symlink");
  Path inPlace=Files.createDirectories(tmp.resolve("shared/ctl")); Files.write(inPlace.resolve("control.nacp"),nacp(1<<14));
  BootContract.next=new BootContract.Game(T,tmp.resolve("shared").toString(),"revisions/r1");
  ck(GameLanguageSettings.supported(act,T).equals(List.of("SimplifiedChinese")),"in-place root read");
  BootContract.next=new BootContract.Game(U,null,"revisions/r1");
  try{GameLanguageSettings.supported(act,T);ck(false,"identity mismatch must throw");}catch(java.io.IOException e){checks++;}
  // 选语言的框
  prefs.data.remove(T); AlertDialog.shown.clear(); int[] changed={0};
  GameLanguageSettings.show(act,T,List.of("AmericanEnglish","Japanese"),()->changed[0]++);
  ck(Arrays.asList(AlertDialog.items).equals(List.of("resource:"+R.string.game_language_system,"English (US)","日本語")),"choices: system + supported: "+Arrays.toString(AlertDialog.items));
  ck(AlertDialog.checked==0,"never chosen: system checked");
  ck(AlertDialog.shown.equals(List.of("title:"+R.string.game_language+" choice cancel:2")),"picker dialog: "+AlertDialog.shown);
  DialogInterface d=new DialogInterface(); AlertDialog.choose.onClick(d,0);
  ck(d.dismissed&&!prefs.data.containsKey(T)&&changed[0]==0&&AlertDialog.shown.size()==1,"same item: nothing saved, no notice");
  d=new DialogInterface(); AlertDialog.choose.onClick(d,2);
  ck(d.dismissed&&"Japanese".equals(prefs.data.get(T))&&changed[0]==1,"pick Japanese: saved, callback");
  ck(AlertDialog.shown.get(1).equals("title:"+R.string.game_language+" message:"+R.string.game_language_restart+" ok:"+R.string.game_language_got_it),"restart notice: "+AlertDialog.shown);
  prefs.data.put(T,"French"); GameLanguageSettings.show(act,T,List.of("AmericanEnglish","Japanese"),()->changed[0]++);
  ck(AlertDialog.items.length==4&&"Français".equals(AlertDialog.items[3])&&AlertDialog.checked==3,"current unsupported choice kept and checked");
  AlertDialog.choose.onClick(new DialogInterface(),0); ck(!prefs.data.containsKey(T)&&changed[0]==2,"pick system: key removed");
  GameLanguageSettings.show(act,T,List.of(),()->{}); ck(AlertDialog.items.length==19,"unknown support: all 19");
  // 那一行提示：跟随系统按 BootSpecSource.user 的标签（手机第一个系统语言）
  BootSpecSource.tag="zh-Hans-CN"; int before=BootSpecSource.calls;
  ck(("resource:"+R.string.game_language_fallback+"[简体中文, English (US)]").equals(GameLanguageSettings.note(act,T,List.of("AmericanEnglish","Japanese"))),"follow zh, game en/ja: note");
  ck(BootSpecSource.calls==before+1,"note reads the boot path's tag");
  ck(GameLanguageSettings.note(act,T,List.of("SimplifiedChinese"))==null,"supported: no note");
  ck(GameLanguageSettings.note(act,T,List.of())==null,"unknown: no note");
  prefs.data.put(T,"Korean"); ck(("resource:"+R.string.game_language_fallback+"[한국어, 日本語]").equals(GameLanguageSettings.note(act,T,List.of("Japanese"))),"chosen ko, game ja only: note");
  BootSpecSource.tag="xx"; prefs.data.remove(T); ck(GameLanguageSettings.note(act,T,List.of("AmericanEnglish"))==null,"unknown device language = American English: no note");
  System.out.println("game language settings checks="+checks);
 }
}'''


def r_stub():
    ids = set(re.findall(r'R\.string\.(\w+)', (JAVA / 'GameLanguageSettings.java').read_text(encoding='utf-8')))
    return 'package org.s2arm.android; public class R {public static class string {' + ''.join(
        'public static final int %s=%d;' % (key, n + 100) for n, key in enumerate(sorted(ids))) + '}}'


class GameLanguageSettingsTest(unittest.TestCase):
    def run_probe(self, mutation=None):
        source = (JAVA / 'GameLanguageSettings.java').read_text(encoding='utf-8')
        if mutation:
            self.assertEqual(source.count(mutation[0]), 1, mutation[0])
            source = source.replace(*mutation)
        stubs = dict(STUBS)
        stubs['org/s2arm/android/R.java'] = r_stub()
        stubs['org/s2arm/android/GameLanguageSettings.java'] = source
        for name in ('GameLanguages.java', 'BootSpec.java'):
            stubs['org/s2arm/android/' + name] = (JAVA / name).read_text(encoding='utf-8')
        stubs['org/s2arm/android/LanguageProbe.java'] = PROBE
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for rel, text in stubs.items():
                path = root / 'src' / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding='utf-8')
            sources = [str(p) for p in (root / 'src').rglob('*.java')]
            subprocess.run(['javac', '-encoding', 'UTF-8', '-d', str(root / 'out')] + sources, check=True)
            return subprocess.run(['java', '-cp', str(root / 'out'), 'org.s2arm.android.LanguageProbe'], text=True, capture_output=True)

    def test_probe(self):
        run = self.run_probe()
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        print(run.stdout.strip())

    def test_wiring(self):
        main = (JAVA / 'MainActivity.java').read_text(encoding='utf-8')
        self.assertEqual(main.count('GameLanguageSettings.'), 1)
        apply = main.index('GameLanguageSettings.apply(getIntent());')
        create = main.index('    @Override public void onCreate(Bundle state) {')
        resume = main.index('    @Override protected void onResume()')
        guarded = main.rindex('        try {', create, apply)
        self.assertLess(create, apply, 'MainActivity: set in onCreate')
        self.assertLess(apply, main.index('} catch (LinkageError | RuntimeException e) {', guarded), 'MainActivity: inside the startup try (a failure shows Startup failed)')
        self.assertLess(main.index('CommunityPatchSettings.apply(getIntent());'), apply, 'MainActivity: next to the patch switches, in the game-mode block')
        self.assertLess(apply, main.index('DebugEnvironment.parse('), 'MainActivity: the debug environment channel still comes after')
        self.assertLess(apply, main.index('NativeBridge.createGame()'), 'MainActivity: set before the host starts')
        # 这一局的 BootSpec 由 GameLibrary.scanImports 起头去建：MainActivity 只在 onResume 里调（onCreate 之后）
        calls = [m.start() for m in re.finditer(r'library\.scanImports\(', main)]
        self.assertTrue(calls and all(c > resume for c in calls) and resume > apply, 'MainActivity: scanImports (which builds the BootSpec) only after onCreate')
        library = (JAVA / 'GameLibrary.java').read_text(encoding='utf-8')
        self.assertRegex(library, r'BootSpec spec = BootSpecSource\.build\(context, gamesDir, boot\);\n\s*GameLanguageSettings\.applyTo\(spec\);',
                         'GameLibrary: the tag is replaced right after the BootSpec is built')
        self.assertLess(library.index('GameLanguageSettings.applyTo(spec);'), library.index('GameSession.load(spec,'), 'GameLibrary: before the session freezes it')
        game = (JAVA / 'GameActivity.java').read_text(encoding='utf-8')
        launch = game[game.index('static Intent launch('):]
        launch = launch[:launch.index('\n    }')]
        self.assertIn('GameLanguageSettings.copyToLaunch(context, intent, titleId);', launch)
        self.assertLess(launch.index('if (options != null'), launch.index('GameLanguageSettings.copyToLaunch'), 'GameActivity.launch: snapshot after the caller options')
        lib = (JAVA / 'LibraryActivity.java').read_text(encoding='utf-8')
        opened = lib[lib.index('private void openMods(String titleId)'):lib.index('private void loadPatches(')]
        self.assertIn('loadLanguages(titleId);', opened)
        self.assertIn('GameLanguageSettings.show(this, titleId, languageSupported, () -> showLanguageNote(titleId))', lib)
        self.assertIn('supported = GameLanguageSettings.supported(app, titleId);', lib)
        print('game language wiring: MainActivity onCreate try apply → onResume scanImports → GameLibrary applyTo → GameSession.load; GameActivity.launch snapshot; library panel')

    def test_negative_controls(self):
        print('【负对照开始】', flush=True)   # 变异按设计红的输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(lambda: print('【负对照结束】', flush=True))
        for old, new, want in [
            ('        if (applied) return;\n', '', 'apply once per process'),                                                              # 每次都设
            ('if (bootTag != null) spec.user.language = spec.language(bootTag);', '', 'chosen: BootSpec language tag replaced'),        # 不换标签
            ('if (!GameLanguages.SYSTEM.equals(value)) intent.putExtra(EXTRA, value);', 'intent.putExtra(EXTRA, value);',
             'never chosen: no extra'),                                                                                                  # 跟随系统也放
            ('if (GameLanguages.SYSTEM.equals(v)) preferences(context).edit().remove(titleId).apply();\n        else ', '',
             'system removes the key'),                                                                                                  # 跟随系统存成 system
            ('                if (which == selected) return;\n', '', 'same item: nothing saved, no notice'),                            # 选同一项也弹
        ]:
            with self.subTest(mutant=new or old.strip()):
                run = self.run_probe((old, new))
                self.assertNotEqual(run.returncode, 0, old)
                # 要红在想证的那一条断言上：别的崩溃不算按设计红
                self.assertIn('java.lang.AssertionError: ' + want, run.stderr, old)
                print('  %s → %s' % (old.strip().splitlines()[0], want), flush=True)


if __name__ == '__main__':
    unittest.main()
