#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""游戏库「社区补丁…」（#528 第 13 项）的安卓这一层：真 CommunityPatchSettings / CommunityPatches / CommunityPatchStrings，Android 边界换成离线替身。
核：
- 起局快照：没选过不往 intent 里放；选过放这款的存值（别的款的不放）；
- :game 进程设 S2A_CPATCH_ON：intent 带了才设、没带不动环境（交运行时按表缺省）、一个进程只设一次；
- 补丁页：开关初始状态按存值（没选过 = 缺省），拨一个开关马上按页面顺序写回这款的存值（真表夹具 mk8d）；
- 读表：APK 里的模块读 App 资源 <assetRoot>/<模块目录>/cpatch.tsv，否则读内容目录；包里没有 → null；程序号对不上报错；
- 接线：MainActivity 在起宿主前、调试环境通道之前设；GameActivity.launch 带快照；库页面板打开时读表、按钮点开补丁页。
没跑真机、没渲染布局、不证 libc 环境变量本身（Os.setenv 是替身）。
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ANDROID = Path(__file__).resolve().parents[1]
JAVA = ANDROID / 'app/src/main/java/org/s2arm/android'
FIXTURES = ANDROID.parent / 'runtime/tests/cpatch'

STUBS = {
'android/content/SharedPreferences.java': '''package android.content; public class SharedPreferences { public java.util.Map<String,String> data=new java.util.HashMap<>(); public int writes; public String getString(String k,String d){return data.getOrDefault(k,d);} public SharedPreferences edit(){return this;} public SharedPreferences putString(String k,String v){data.put(k,v);return this;} public void apply(){writes++;} }''',
'android/content/res/AssetManager.java': '''package android.content.res; public class AssetManager { public java.util.Map<String,String> files=new java.util.HashMap<>(); public java.util.List<String> opened=new java.util.ArrayList<>(); public java.io.InputStream open(String p) throws java.io.IOException { opened.add(p); String s=files.get(p); if(s==null) throw new java.io.FileNotFoundException(p); return new java.io.ByteArrayInputStream(s.getBytes(java.nio.charset.StandardCharsets.UTF_8)); } }''',
'android/content/res/Resources.java': '''package android.content.res; public class Resources {public static class Metrics {public float density=1;} public Metrics getDisplayMetrics(){return new Metrics();}}''',
'android/content/Context.java': '''package android.content; public class Context {public static final int MODE_PRIVATE=0; public java.util.Map<String,SharedPreferences> prefs=new java.util.HashMap<>(); public java.io.File files; public android.content.res.AssetManager assets=new android.content.res.AssetManager();
 public SharedPreferences getSharedPreferences(String n,int m){return prefs.computeIfAbsent(n,k->new SharedPreferences());} public java.io.File getFilesDir(){return files;} public android.content.res.AssetManager getAssets(){return assets;}
 public String getString(int id,Object... a){return "resource:"+id+(a.length==0?"":java.util.Arrays.toString(a));} public android.content.res.Resources getResources(){return new android.content.res.Resources();}}''',
'android/content/Intent.java': '''package android.content; public class Intent {public java.util.Map<String,String> m=new java.util.HashMap<>(); public Intent putExtra(String k,String v){m.put(k,v);return this;} public boolean hasExtra(String k){return m.containsKey(k);} public String getStringExtra(String k){return m.get(k);}}''',
'android/app/Activity.java': '''package android.app; public class Activity extends android.content.Context {}''',
'android/app/AlertDialog.java': '''package android.app; public class AlertDialog { public static android.view.View lastView; public static int lastTitle; public static class Builder { public Builder(Activity a){} public Builder setTitle(int i){lastTitle=i;return this;} public Builder setView(android.view.View v){lastView=v;return this;} public Builder setPositiveButton(int i,Object l){return this;} public AlertDialog show(){return new AlertDialog();} } }''',
'android/graphics/Typeface.java': '''package android.graphics; public class Typeface {public static final Typeface DEFAULT_BOLD=new Typeface();}''',
'android/view/View.java': '''package android.view; public class View { public void setPadding(int a,int b,int c,int d){} }''',
'android/widget/TextView.java': '''package android.widget; public class TextView extends android.view.View {public String text=""; public TextView(android.content.Context c){} public void setText(int i){text="resource:"+i;} public void setText(CharSequence s){text=s.toString();} public void setTextSize(float f){} public void setTypeface(android.graphics.Typeface t){} }''',
'android/widget/CompoundButton.java': '''package android.widget; public class CompoundButton extends TextView { public interface OnCheckedChangeListener {void onCheckedChanged(CompoundButton b,boolean on);} boolean checked; OnCheckedChangeListener l; public CompoundButton(android.content.Context c){super(c);} public void setChecked(boolean on){boolean was=checked;checked=on;if(l!=null&&was!=on)l.onCheckedChanged(this,on);} public boolean isChecked(){return checked;} public void setOnCheckedChangeListener(OnCheckedChangeListener x){l=x;} }''',
'android/widget/Switch.java': '''package android.widget; public class Switch extends CompoundButton {public Switch(android.content.Context c){super(c);}}''',
'android/widget/LinearLayout.java': '''package android.widget; public class LinearLayout extends android.view.View {public static final int VERTICAL=1; public java.util.List<android.view.View> kids=new java.util.ArrayList<>(); public LinearLayout(android.content.Context c){} public void setOrientation(int o){} public void addView(android.view.View v){kids.add(v);} }''',
'android/widget/ScrollView.java': '''package android.widget; public class ScrollView extends LinearLayout {public ScrollView(android.content.Context c){super(c);}}''',
'android/system/ErrnoException.java': '''package android.system; public class ErrnoException extends Exception {}''',
'android/system/Os.java': '''package android.system; public class Os {public static java.util.Map<String,String> env=new java.util.HashMap<>(); public static int sets; public static void setenv(String k,String v,boolean b)throws ErrnoException{env.put(k,v);sets++;}}''',
'android/util/Log.java': '''package android.util; public class Log {public static int i(String a,String b){return 0;} public static int w(String a,String b,Throwable t){return 0;} }''',
'android/R.java': '''package android; public class R {public static class string {public static final int ok=1;}}''',
# BootContract：只留 CommunityPatchSettings.table 用到的形状；open 记下打开的目录、回测试放好的 Game
'org/s2arm/android/GameSession.java': '''package org.s2arm.android; final class GameSession { static String statePath(java.io.File r, String t){return new java.io.File(r,"state/"+t).getPath();} }''',
'org/s2arm/android/BootContract.java': '''package org.s2arm.android; final class BootContract {
 static final class BadGame extends Exception { BadGame(String m){super(m);} }
 static final class Module { final String image; Module(String i){image=i;} }
 static final class Apk { final String assetRoot; Apk(String r){assetRoot=r;} }
 static final class Game { final String titleId; final java.util.List<Module> modules; final Apk apk; final String inPlaceRoot; final boolean apkModules; final String revisionDir;
  Game(String t,String image,Apk a,boolean apkModules,String inPlace,String revisionDir){titleId=t;modules=java.util.List.of(new Module(image));apk=a;this.apkModules=apkModules;inPlaceRoot=inPlace;this.revisionDir=revisionDir;}
  java.io.File contentDir(java.io.File gameRoot){return inPlaceRoot!=null?new java.io.File(inPlaceRoot):new java.io.File(gameRoot,revisionDir);}
  boolean hasApkModules(){return apkModules;} }
 static Game next; static java.io.File opened;
 static Game open(java.io.File root) throws BadGame { opened=root; if(next==null) throw new BadGame("no game"); return next; } }''',
}

PROBE = r'''package org.s2arm.android;
import android.app.*; import android.content.*; import android.widget.*; import java.nio.file.*;
public class PatchProbe {
 static int checks;
 static void ck(boolean ok,String why){checks++;if(!ok)throw new AssertionError(why);}
 static void reset() throws Exception {java.lang.reflect.Field f=CommunityPatchSettings.class.getDeclaredField("applied");f.setAccessible(true);f.setBoolean(null,false);android.system.Os.env.clear();android.system.Os.sets=0;}
 static java.util.List<Switch> switches(){java.util.List<Switch> out=new java.util.ArrayList<>();for(android.view.View v:((LinearLayout)((ScrollView)AlertDialog.lastView).kids.get(0)).kids)if(v instanceof Switch s)out.add(s);return out;}
 public static void main(String[] a) throws Exception {
  String mk8d=new String(Files.readAllBytes(Path.of(a[0],"mk8d.cpatch.tsv")),"UTF-8");
  Path tmp=Files.createTempDirectory("s2a-cpatch");
  Activity act=new Activity(); act.files=tmp.toFile();
  SharedPreferences prefs=act.getSharedPreferences("cpatch",0);
  String T="0100152000022000", U="0100000000010000";
  // 起局快照
  Intent i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck(!i.hasExtra(CommunityPatchSettings.EXTRA),"never chosen: no extra");
  prefs.data.put(U,"widescreen:x"); i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck(!i.hasExtra(CommunityPatchSettings.EXTRA),"another game's choice is not carried");
  prefs.data.put(T,"widescreen:a,gfx:b"); i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck("widescreen:a,gfx:b".equals(i.getStringExtra(CommunityPatchSettings.EXTRA)),"chosen: this game's value carried");
  prefs.data.put(T,"none"); i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck("none".equals(i.getStringExtra(CommunityPatchSettings.EXTRA)),"all off: none carried");
  i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,null); ck(!i.hasExtra(CommunityPatchSettings.EXTRA),"no title: no extra");
  // :game 进程设环境
  reset(); CommunityPatchSettings.apply(new Intent()); ck(!android.system.Os.env.containsKey("S2A_CPATCH_ON")&&android.system.Os.sets==0,"no extra: environment untouched");
  reset(); CommunityPatchSettings.apply(new Intent().putExtra(CommunityPatchSettings.EXTRA,"gfx:b")); ck("gfx:b".equals(android.system.Os.env.get("S2A_CPATCH_ON")),"extra: S2A_CPATCH_ON set");
  CommunityPatchSettings.apply(new Intent().putExtra(CommunityPatchSettings.EXTRA,"none")); ck("gfx:b".equals(android.system.Os.env.get("S2A_CPATCH_ON"))&&android.system.Os.sets==1,"apply once per process");
  reset(); CommunityPatchSettings.apply(null); ck(android.system.Os.sets==0,"null intent: untouched");
  // 补丁页：没选过 → 5 项全开；关 c552 → 写回其余 4 项（页面顺序）；再开回 → 5 项
  prefs.data.remove(T); prefs.writes=0;
  CommunityPatches.Table t=CommunityPatches.parse(mk8d);
  CommunityPatchSettings.show(act,T,t);
  ck(AlertDialog.lastTitle==R.string.cpatch_title,"dialog title cpatch_title");
  java.util.List<Switch> sw=switches(); ck(sw.size()==5,"five switches: "+sw.size());
  for(Switch s:sw) ck(s.isChecked(),"never chosen: every mk8d switch on");
  sw.get(3).setChecked(false);
  ck("widescreen:e712a07043861394,widescreen:596d8b8800ab84e6,widescreen:7851c65e30e67e48,widescreen:b26418e7dac5640e".equals(prefs.data.get(T))&&prefs.writes==1,"switch off writes the other four: "+prefs.data.get(T));
  ck(!prefs.data.containsKey("0100000000000000")&&"widescreen:x".equals(prefs.data.get(U)),"only this game's key written");
  sw.get(3).setChecked(true);
  ck("widescreen:e712a07043861394,widescreen:596d8b8800ab84e6,widescreen:7851c65e30e67e48,widescreen:c55265572777508a,widescreen:b26418e7dac5640e".equals(prefs.data.get(T)),"switch back on: five again");
  prefs.data.put(T,"widescreen:b26418e7dac5640e"); CommunityPatchSettings.show(act,T,t); sw=switches();
  ck(!sw.get(0).isChecked()&&sw.get(4).isChecked(),"saved list drives the initial states");
  sw.get(0).setChecked(true);
  ck("widescreen:e712a07043861394,widescreen:b26418e7dac5640e".equals(prefs.data.get(T)),"switch on adds to the saved list (not to the defaults): "+prefs.data.get(T));
  // 读表：APK 里的模块读 App 资源
  BootContract.next=new BootContract.Game(T,"exefs/main.patched.bin",new BootContract.Apk("game/modules"),true,null,"revisions/r1");
  act.assets.files.put("game/modules/exefs/cpatch.tsv",mk8d);
  ck(mk8d.equals(CommunityPatchSettings.table(act,T)),"apk modules: asset read");
  // #3176 帧率：没选过不带；选了带 1 / 0 并设 S2A_FPS60；选了开又被停帧救场关掉的不带（原生层认标记），删了标记又带
  SharedPreferences fr=act.getSharedPreferences("fps60",0);
  i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck(CommunityPatchSettings.fpsChosen(act,T)==null&&!i.hasExtra(CommunityPatchSettings.EXTRA_FPS60),"fps never chosen: no extra");
  reset(); CommunityPatchSettings.apply(i); ck(!android.system.Os.env.containsKey("S2A_FPS60"),"fps never chosen: S2A_FPS60 untouched");
  CommunityPatchSettings.setFps(act,T,true); ck("1".equals(fr.data.get(T))&&!fr.data.containsKey(U),"fps on: stored for this game only");
  i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck("1".equals(i.getStringExtra(CommunityPatchSettings.EXTRA_FPS60)),"fps on: carried");
  reset(); CommunityPatchSettings.apply(i); ck("1".equals(android.system.Os.env.get("S2A_FPS60")),"fps on: S2A_FPS60=1");
  java.io.File stall=StallOff.mark(act.getFilesDir(),T); Files.createDirectories(stall.getParentFile().toPath()); Files.writeString(stall.toPath(),"x");
  i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck(!i.hasExtra(CommunityPatchSettings.EXTRA_FPS60),"fps on but stall-off marked: not carried");
  Files.delete(stall.toPath()); i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck("1".equals(i.getStringExtra(CommunityPatchSettings.EXTRA_FPS60)),"mark removed: carried again");
  CommunityPatchSettings.setFps(act,T,false); i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); reset(); CommunityPatchSettings.apply(i); ck("0".equals(android.system.Os.env.get("S2A_FPS60")),"fps off: S2A_FPS60=0");
  fr.data.remove(T);
  // #2921 满屏：没选过不带；关 → S2A_WIDESCREEN=0；带补丁的款开 → 补丁铺满不带、族编号写进补丁选择；没补丁的款开 → 1 + S2A_WIDEN_VERIFIED=1；清单强信号判坏 → 不带
  SharedPreferences fs=act.getSharedPreferences("fullscreen",0);
  String wsTab="id\tmodule\tbit\tcat\tname\tlicense\tsrc\twrites\ton\nwsauto:f:w\tmain\t0\tw\tA\t\tw.pchtxt\t\t1\nwsauto:f:n\tmain\t1\tw\tA\t\tn.pchtxt\t\t1\n";
  act.assets.files.put("game/modules/exefs/cpatch.tsv",wsTab);
  CommunityPatches.Table wst=CommunityPatches.parse(wsTab);
  prefs.data.remove(T); i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck(!i.hasExtra(CommunityPatchSettings.EXTRA_WIDESCREEN)&&!i.hasExtra(CommunityPatchSettings.EXTRA),"never chosen: no full screen extra");
  CommunityPatchSettings.setFullscreen(act,T,wst,false);
  ck("0".equals(fs.data.get(T))&&"none".equals(prefs.data.get(T)),"off: choice 0 stored, family dropped from the patch list: "+prefs.data.get(T));
  i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck("0".equals(i.getStringExtra(CommunityPatchSettings.EXTRA_WIDESCREEN)),"off: S2A_WIDESCREEN=0 carried");
  reset(); CommunityPatchSettings.apply(i); ck("none".equals(android.system.Os.env.get("S2A_CPATCH_ON"))&&"0".equals(android.system.Os.env.get("S2A_WIDESCREEN"))&&!android.system.Os.env.containsKey("S2A_WIDEN_VERIFIED"),"off: patches none + S2A_WIDESCREEN=0 in :game");
  CommunityPatchSettings.setFullscreen(act,T,wst,true);
  ck("1".equals(fs.data.get(T))&&"wsauto:f".equals(prefs.data.get(T)),"on: family back in the patch list");
  i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck(!i.hasExtra(CommunityPatchSettings.EXTRA_WIDESCREEN),"on with an adaptive patch: the patch fills the screen, no widescreen extra");
  act.assets.files.put("game/modules/exefs/cpatch.tsv","id\tmodule\tbit\tcat\tname\tlicense\tsrc\twrites\ton\nwidescreen:p\tmain\t0\tw\tA\t\tp.pchtxt\t\t1\n"); prefs.data.remove(T);   // 只有普通宽屏补丁、没有 wsauto: 族（#3151）
  i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck(!i.hasExtra(CommunityPatchSettings.EXTRA_WIDESCREEN)&&!i.hasExtra(CommunityPatchSettings.EXTRA),"on with a plain widescreen patch: the patch fills the screen");
  fs.data.put(T,"0"); i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck("none".equals(i.getStringExtra(CommunityPatchSettings.EXTRA))&&"0".equals(i.getStringExtra(CommunityPatchSettings.EXTRA_WIDESCREEN)),"off stored by an older version: the widescreen patch is dropped at launch");
  fs.data.put(T,"1"); act.assets.files.put("game/modules/exefs/cpatch.tsv","id\tmodule\tbit\tcat\tname\tlicense\tsrc\twrites\ton\ngfx:p\tmain\t0\tg\tA\t\tp.pchtxt\t\t1\n");   // 没有铺满画面的补丁
  i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck("1".equals(i.getStringExtra(CommunityPatchSettings.EXTRA_WIDESCREEN)),"on without an adaptive patch: our full screen (1)");
  reset(); CommunityPatchSettings.apply(i); ck("1".equals(android.system.Os.env.get("S2A_WIDESCREEN"))&&"1".equals(android.system.Os.env.get("S2A_WIDEN_VERIFIED"))&&!android.system.Os.env.containsKey("S2A_CPATCH_ON"),"on without a patch: S2A_WIDESCREEN=1 + S2A_WIDEN_VERIFIED=1, patches untouched");
  Path content=tmp.resolve("games/"+T+"/revisions/r1"); Files.createDirectories(content); Files.writeString(content.resolve("s2a_caps.tsv"),"plat\tandroid\nwiden\t0\t# 强信号：宽屏画面坏\n");
  ck(CommunityPatches.fullscreenBlocked(CommunityPatchSettings.caps(act,T)),"caps read from the game data root");
  i=new Intent(); CommunityPatchSettings.copyToLaunch(act,i,T); ck(!i.hasExtra(CommunityPatchSettings.EXTRA_WIDESCREEN),"strong broken signal: chosen on still not carried");
  Files.delete(content.resolve("s2a_caps.tsv")); fs.data.remove(T); prefs.data.remove(T);
  ck(act.assets.opened.contains("game/modules/exefs/cpatch.tsv"),"asset path <assetRoot>/<module dir>/cpatch.tsv: "+act.assets.opened);
  ck(BootContract.opened.equals(new java.io.File(tmp.toFile(),"games/"+T)),"opens files/games/<title>");
  act.assets.files.clear(); ck(CommunityPatchSettings.table(act,T)==null,"apk without a table: null");
  // 内容目录
  Path rev=Files.createDirectories(tmp.resolve("games/"+T+"/revisions/r1/exefs"));
  BootContract.next=new BootContract.Game(T,"exefs/main.patched.bin",null,false,null,"revisions/r1");
  ck(CommunityPatchSettings.table(act,T)==null,"content dir without a table: null");
  Files.writeString(rev.resolve("cpatch.tsv"),mk8d); ck(mk8d.equals(CommunityPatchSettings.table(act,T)),"content dir: file read");
  // 真机导入后内容目录里的文件是指向 objects/ 的链接（GameInstall）：照样读得到
  String body=Files.readString(rev.resolve("cpatch.tsv")); Path obj=Files.createDirectories(tmp.resolve("games/"+T+"/objects/5e")); Files.writeString(obj.resolve("5e42"),body); Files.delete(rev.resolve("cpatch.tsv")); Files.createSymbolicLink(rev.resolve("cpatch.tsv"),rev.relativize(obj.resolve("5e42")));
  ck(body.equals(CommunityPatchSettings.table(act,T)),"content dir: symlink into objects read");
  Files.delete(rev.resolve("cpatch.tsv")); Files.createSymbolicLink(rev.resolve("cpatch.tsv"),Path.of("gone")); ck(CommunityPatchSettings.table(act,T)==null,"content dir: dangling link = no table");
  Files.delete(rev.resolve("cpatch.tsv")); Files.writeString(rev.resolve("cpatch.tsv"),body);
  Path inPlace=Files.createDirectories(tmp.resolve("shared/exefs")); Files.writeString(inPlace.resolve("cpatch.tsv"),"x");
  BootContract.next=new BootContract.Game(T,"exefs/main.patched.bin",null,false,tmp.resolve("shared").toString(),"revisions/r1");
  ck("x".equals(CommunityPatchSettings.table(act,T)),"in-place root: read there");
  BootContract.next=new BootContract.Game(U,"exefs/main.patched.bin",null,false,null,"revisions/r1");
  try{CommunityPatchSettings.table(act,T);ck(false,"identity mismatch must throw");}catch(java.io.IOException e){checks++;}
  System.out.println("patch settings checks="+checks);
 }
}'''


def r_stub():
    ids = set()
    for name in ('CommunityPatchSettings.java', 'CommunityPatchStrings.java'):
        ids |= set(re.findall(r'R\.string\.(\w+)', (JAVA / name).read_text(encoding='utf-8')))
    return 'package org.s2arm.android; public class R {public static class string {' + ''.join(
        'public static final int %s=%d;' % (key, n + 100) for n, key in enumerate(sorted(ids))) + '}}'


class CommunityPatchSettingsTest(unittest.TestCase):
    def run_probe(self, mutation=None):
        source = (JAVA / 'CommunityPatchSettings.java').read_text(encoding='utf-8')
        if mutation:
            self.assertEqual(source.count(mutation[0]), 1, mutation[0])
            source = source.replace(*mutation)
        stubs = dict(STUBS)
        stubs['org/s2arm/android/R.java'] = r_stub()
        stubs['org/s2arm/android/CommunityPatchSettings.java'] = source
        for name in ('CommunityPatches.java', 'CommunityPatchStrings.java', 'Streams.java', 'StallOff.java'):
            stubs['org/s2arm/android/' + name] = (JAVA / name).read_text(encoding='utf-8')
        stubs['android/os/Build.java'] = (ANDROID / 'tests/stubs/android/os/Build.java').read_text(encoding='utf-8')
        stubs['org/s2arm/android/PatchProbe.java'] = PROBE
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for rel, text in stubs.items():
                path = root / 'src' / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding='utf-8')
            sources = [str(p) for p in (root / 'src').rglob('*.java')]
            subprocess.run(['javac', '-encoding', 'UTF-8', '-d', str(root / 'out')] + sources, check=True)
            return subprocess.run(['java', '-cp', str(root / 'out'), 'org.s2arm.android.PatchProbe', str(FIXTURES)],
                                  text=True, capture_output=True)

    def test_probe(self):
        result = self.run_probe()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('patch settings checks=', result.stdout)
        print(result.stdout.strip())

    def test_negative_controls(self):
        for mutation in [
            ('if (value != null) intent.putExtra(EXTRA, value);', 'intent.putExtra(EXTRA, value == null ? "none" : value);'),   # 没选过也写成全关
            ('if (value != null) Os.setenv("S2A_CPATCH_ON", value, true);', 'Os.setenv("S2A_CPATCH_ON", value == null ? "none" : value, true);'),   # 没带也设
            ('if (applied) return;', ''),                                                                                       # 不止设一次
            ('CommunityPatches.set(table, saved(activity, titleId), item.ident, checked)',
             'CommunityPatches.set(table, null, item.ident, checked)'),                                                         # 拨开关时不看已存的
            ('if (fps != null && !(fps && StallOff.marked(context.getFilesDir(), titleId)))', 'if (fps != null)'),                  # 选了开就压过停帧救场
            ('if (fps != null) Os.setenv("S2A_FPS60", fps, true);', ''),                                                        # 选了帧率没设环境
            ('game.apk.assetRoot + "/" + dir + TABLE', 'dir + TABLE'),                                                          # 资源路径少了 assetRoot
        ]:
            with self.subTest(mutation=mutation[1]):
                self.assertNotEqual(self.run_probe(mutation).returncode, 0, mutation)

    def test_wiring(self):
        main = (JAVA / 'MainActivity.java').read_text(encoding='utf-8')
        call = 'CommunityPatchSettings.apply(getIntent());'
        self.assertEqual(main.count(call), 1)
        self.assertLess(main.index(call), main.index('NativeBridge.createGame()'), 'set before the host starts')
        self.assertLess(main.index(call), main.index('DebugEnvironment.parse('), 'debug environment channel still overrides')
        self.assertNotIn('CommunityPatchSettings', main[main.index('@Override protected void onNewIntent'):])
        activity = (JAVA / 'GameActivity.java').read_text(encoding='utf-8')
        self.assertIn('CommunityPatchSettings.copyToLaunch(context, intent, titleId);', activity)
        library = (JAVA / 'LibraryActivity.java').read_text(encoding='utf-8')
        self.assertIn('CommunityPatchSettings.show(this, patchesTitle, patchesTable)', library)
        open_mods = library[library.index('private void openMods(String titleId)'):library.index('private void loadPatches(String titleId)')]
        self.assertIn('loadPatches(titleId);', open_mods)
        self.assertIn('patchesButton.setVisibility(android.view.View.GONE);', open_mods, 'no game selected hides the entry')


if __name__ == '__main__':
    unittest.main()
