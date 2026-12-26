#!/usr/bin/env python3
"""Actual library/activity/installer contracts; Android and unused export have strict host stubs."""
from pathlib import Path
import subprocess
import tempfile
import textwrap
import unittest

ROOT = Path(__file__).resolve().parents[1]
JAVA = ROOT / 'app/src/main/java'
# 探针进程只防挂死：判红靠探针自己的有界等待（导入收尾每步 120 秒、回报 10 秒），给出具名原因。
# 原先外层 20 秒比探针内部的等待还短，门禁机四槽并跑时 51 项那支被外层先掐断，只剩 TimeoutExpired（12-19 main 8d07bb8b8 先红后绿）。
PROBE_HANG_GUARD = 600
GAME_LIBRARY = JAVA / 'org/s2arm/android/GameLibrary.java'
LIBRARY_ACTIVITY = JAVA / 'org/s2arm/android/LibraryActivity.java'

STUBS = {
'android/os/Parcelable.java': '''package android.os; public interface Parcelable {}''',
'android/os/ParcelFileDescriptor.java': '''package android.os; public class ParcelFileDescriptor implements java.io.Closeable {
 public int getFd(){return -1;} public long getStatSize(){return -1;} public void close(){} }''',
'android/net/LocalServerSocket.java': '''package android.net; public class LocalServerSocket implements java.io.Closeable { public LocalServerSocket(String n) throws java.io.IOException {} public LocalSocket accept() throws java.io.IOException { throw new java.io.IOException("closed"); } public void close() throws java.io.IOException {} }''',
'android/net/LocalSocket.java': '''package android.net; public class LocalSocket implements java.io.Closeable { public Credentials getPeerCredentials() { return new Credentials(); } public java.io.InputStream getInputStream() { return null; } public java.io.OutputStream getOutputStream() { return null; } public void close() throws java.io.IOException {} }''',
'android/net/Credentials.java': '''package android.net; public class Credentials { public int getUid() { return 0; } }''',
'android/net/Uri.java': '''package android.net; public class Uri implements android.os.Parcelable { public static Uri parse(String s){return new Uri();} }''',
'android/os/Build.java': '''package android.os; public class Build { public static class VERSION { public static int SDK_INT=34; } }''',
'android/annotation/SuppressLint.java': '''package android.annotation; public @interface SuppressLint { String[] value(); }''',
'android/os/Process.java': '''package android.os; public class Process {
 public static int myPid() {throw new AssertionError("save import unexpectedly called");} }''',
'android/os/Environment.java': '''package android.os; public class Environment { public static boolean allFiles=true;
 public static boolean isExternalStorageManager(){return allFiles;} public static java.io.File getExternalStorageDirectory(){return new java.io.File("/storage/emulated/0");} }''',
'android/Manifest.java': '''package android; public class Manifest { public static class permission { public static final String READ_EXTERNAL_STORAGE="android.permission.READ_EXTERNAL_STORAGE", POST_NOTIFICATIONS="android.permission.POST_NOTIFICATIONS"; } }''',
'android/provider/Settings.java': '''package android.provider; public class Settings { public static final String ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION="a", ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION="b"; }''',
'android/content/ClipboardManager.java': '''package android.content; public class ClipboardManager { public void setPrimaryClip(ClipData c){} }''',
'android/graphics/Typeface.java': '''package android.graphics; public class Typeface { public static final Typeface MONOSPACE=new Typeface(); }''',
'android/content/ClipData.java': '''package android.content; import android.net.Uri; public class ClipData {
 public static ClipData newRawUri(CharSequence label,Uri uri){throw new AssertionError("diagnostic share unexpectedly called");}
 public static ClipData newPlainText(CharSequence label,CharSequence text){return new ClipData();} }''',
'android/content/SharedPreferences.java': '''package android.content; public interface SharedPreferences {
 boolean getBoolean(String key,boolean fallback); int getInt(String key,int fallback); String getString(String key,String fallback); Editor edit();
 interface Editor { Editor putBoolean(String key,boolean value); Editor putInt(String key,int value); Editor putString(String key,String value); Editor remove(String key); void apply(); } }''',
'android/provider/OpenableColumns.java': '''package android.provider; public interface OpenableColumns { String DISPLAY_NAME="_display_name"; }''',
'android/database/Cursor.java': '''package android.database; public interface Cursor extends AutoCloseable {
 boolean moveToNext(); String getString(int i); void close(); }''',
'android/content/ContentResolver.java': '''package android.content; import android.net.Uri; import android.database.Cursor;
 public class ContentResolver { public Cursor query(Uri u,String[] c,String a,String[] b,String d){return null;}
 public java.io.InputStream openInputStream(Uri u) throws java.io.IOException {return null;}
 public android.os.ParcelFileDescriptor openFileDescriptor(Uri u,String mode) throws java.io.IOException {throw new AssertionError("mod import unexpectedly called");}
 public java.io.OutputStream openOutputStream(Uri u,String mode) throws java.io.IOException {throw new AssertionError("diagnostic save unexpectedly called");} }''',
'android/content/Context.java': '''package android.content; import java.io.File; import android.content.pm.*;
 public class Context { public static final String CLIPBOARD_SERVICE="clipboard"; public Object getSystemService(String n){return CLIPBOARD_SERVICE.equals(n)?new ClipboardManager():null;}
 public static String packageName="fixture"; public static int flags; public final File root; public Context(File root){this.root=root;}
 public File getExternalFilesDir(String s){return new File(root,"external");} public File getFilesDir(){return new File(root,"internal");}
 public File[] getExternalMediaDirs(){return new File[] {new File(root,"media")};}
 public Context getApplicationContext(){return this;} public File getCacheDir(){return new File(root,"cache");}
 public File getCodeCacheDir(){return new File(root,"code-cache");}
 public ContentResolver getContentResolver(){return new ContentResolver();} public PackageManager getPackageManager(){return new PackageManager();}
 public String getPackageName(){return packageName;} public ApplicationInfo getApplicationInfo(){ApplicationInfo a=new ApplicationInfo();a.flags=flags;return a;}
 public static final int MODE_PRIVATE=0; private static final java.util.Map<String,SharedPreferences> prefs=new java.util.HashMap<>();
 public SharedPreferences getSharedPreferences(String name,int mode){if(mode!=MODE_PRIVATE)throw new AssertionError("unexpected preference mode");
  String key=root.getAbsolutePath()+"/"+name; return prefs.computeIfAbsent(key,k->new MemoryPreferences());}
 public final String getString(int id,Object... args){if(id>=7&&id<=15||id>=113&&id<=115||id>=134&&id<=138||id>=193&&id<=197||id==9001||id>=9401&&id<=9421)return "L"+id;   // 游戏库页面文案（115：导入进度；134–138：原地使用；193–197：装好的玩家句与原地核对进度；9401–9421：App 设置面板的第三方驱动 / GPU 就绪检查行，#2926；9001：面板「✕ 关闭」）
  if(id>=100&&id<113||id>=130&&id<=133)return id==100?"PLAYER_ERR "+java.util.Arrays.toString(args):"E"+id;   // PlayerError 玩家文案（130–133：原地读取的报错）；116–118 保存诊断不许被要
  throw new AssertionError("diagnostic string unexpectedly requested");}
 private static class MemoryPreferences implements SharedPreferences {
  private final java.util.Map<String,Object> values=new java.util.HashMap<>();
  public boolean getBoolean(String key,boolean fallback){return (Boolean)values.getOrDefault(key,fallback);}
  public int getInt(String key,int fallback){return (Integer)values.getOrDefault(key,fallback);}
  public String getString(String key,String fallback){return (String)values.getOrDefault(key,fallback);}
  public SharedPreferences.Editor edit(){return new SharedPreferences.Editor(){private final java.util.Map<String,Object> staged=new java.util.HashMap<>();
   public SharedPreferences.Editor putBoolean(String key,boolean value){staged.put(key,value);return this;}
   public SharedPreferences.Editor putInt(String key,int value){staged.put(key,value);return this;}
   public SharedPreferences.Editor putString(String key,String value){staged.put(key,value);return this;}
   private final java.util.Set<String> removed=new java.util.HashSet<>();
   public SharedPreferences.Editor remove(String key){removed.add(key);return this;}
   public void apply(){values.keySet().removeAll(removed);values.putAll(staged);}
  };}
 } }''',
'android/content/pm/ApplicationInfo.java': '''package android.content.pm; public class ApplicationInfo {
 public static final int FLAG_DEBUGGABLE=2; public int flags; public String sourceDir="fixture", nativeLibraryDir=""; public String[] splitSourceDirs; }''',
'android/content/pm/PackageManager.java': '''package android.content.pm; public class PackageManager {
 public static final int GET_SIGNING_CERTIFICATES=1, PERMISSION_GRANTED=0; public PackageInfo getPackageInfo(String n,int f) throws NameNotFoundException {return new PackageInfo();}
 public static class NameNotFoundException extends Exception {} }''',
'android/content/pm/PackageInfo.java': '''package android.content.pm; public class PackageInfo {
 public SigningInfo signingInfo; public long getLongVersionCode(){return 1;} }''',
'android/content/pm/SigningInfo.java': '''package android.content.pm; public class SigningInfo {
 public Signature[] getApkContentsSigners(){return new Signature[0];} }''',
'android/content/pm/Signature.java': '''package android.content.pm; public class Signature { public byte[] toByteArray(){return new byte[0];} }''',
'android/provider/DocumentsContract.java': '''package android.provider; import android.net.Uri;
 public class DocumentsContract { public static String getTreeDocumentId(Uri u){return "";}
 public static boolean deleteDocument(android.content.ContentResolver r,Uri u) throws java.io.FileNotFoundException {throw new AssertionError("save export cleanup unexpectedly called");}
 public static Uri buildChildDocumentsUriUsingTree(Uri u,String s){return u;}
 public static Uri buildDocumentUriUsingTree(Uri u,String s){return u;}
 public static final String EXTRA_INITIAL_URI="android.provider.extra.INITIAL_URI";
 public static class Document { public static final String COLUMN_DOCUMENT_ID="id", COLUMN_DISPLAY_NAME="name", COLUMN_MIME_TYPE="type", MIME_TYPE_DIR="dir"; } }''',
'android/util/Log.java': '''package android.util; public class Log { public static final int DEBUG=3; public static int d(String a,String b){return 0;} public static boolean isLoggable(String a,int b){return false;} public static final java.util.List<String> messages=new java.util.concurrent.CopyOnWriteArrayList<>(); public static final java.util.concurrent.BlockingQueue<String> queue=new java.util.concurrent.LinkedBlockingQueue<>(); public static int i(String a,String b){messages.add(b);queue.add(b);return 0;} public static int w(String a,String b){return 0;} public static int w(String a,String b,Throwable t){return 0;} public static int e(String a,String b){messages.add(b);queue.add(b);return 0;} }''',
'android/util/DisplayMetrics.java': '''package android.util; public class DisplayMetrics { public float density=1; }''',
'android/content/res/Resources.java': '''package android.content.res; public class Resources { public android.util.DisplayMetrics getDisplayMetrics(){return new android.util.DisplayMetrics();} }''',
'android/os/Bundle.java': '''package android.os; public class Bundle {
 private final java.util.Map<String,Object> values=new java.util.HashMap<>();
 public String getString(String k){return (String)values.get(k);} public void putString(String k,String v){values.put(k,v);}
 public boolean getBoolean(String k){return Boolean.TRUE.equals(values.get(k));} public void putBoolean(String k,boolean v){values.put(k,v);} }''',
'android/content/Intent.java': '''package android.content; import android.net.Uri; import java.util.*; public class Intent {
 public static final String ACTION_OPEN_DOCUMENT_TREE="android.intent.action.OPEN_DOCUMENT_TREE", ACTION_SEND="android.intent.action.SEND", EXTRA_STREAM="android.intent.extra.STREAM";
 public static final String ACTION_OPEN_DOCUMENT="android.intent.action.OPEN_DOCUMENT", ACTION_CREATE_DOCUMENT="android.intent.action.CREATE_DOCUMENT", CATEGORY_OPENABLE="android.intent.category.OPENABLE", EXTRA_TITLE="android.intent.extra.TITLE";
 public static final String ACTION_VIEW="android.intent.action.VIEW"; public String getAction(){return null;}
 public <T> T getParcelableExtra(String k,Class<T> c){return null;} public <T extends android.os.Parcelable> T getParcelableExtra(String k){return null;}
 public static final int FLAG_GRANT_READ_URI_PERMISSION=1; private final Map<String,String> values=new HashMap<>();
 public Intent(){} public Intent(Context c,Class<?> k){} public Intent(String s){} public Intent(String s,Uri u){} public Intent(Intent i){values.putAll(i.values);}
 public Intent putExtra(String k,String v){values.put(k,v);return this;} public Intent putExtra(String k,boolean v){values.put(k,String.valueOf(v));return this;} public void removeExtra(String k){values.remove(k);}
 public String getStringExtra(String k){return values.get(k);} public boolean getBooleanExtra(String k,boolean d){Object v=values.get(k); return v instanceof Boolean?(Boolean)v:d;} public boolean hasExtra(String k){return values.containsKey(k);} public Uri getData(){return null;}
 public Intent setType(String type){throw new AssertionError("diagnostic share unexpectedly called");}
 public Intent putExtra(String key,android.os.Parcelable value){throw new AssertionError("diagnostic share unexpectedly called");}
 public Intent addFlags(int flags){throw new AssertionError("diagnostic share unexpectedly called");}
 public void setClipData(ClipData value){throw new AssertionError("diagnostic share unexpectedly called");}
 public static Intent createChooser(Intent intent,CharSequence title){throw new AssertionError("diagnostic share unexpectedly called");}
 public Intent addCategory(String category){throw new AssertionError("diagnostic save unexpectedly called");} }''',
'android/view/View.java': '''package android.view; public class View { public View(){} public View(android.content.Context c){} public void setOnClickListener(OnClickListener l){} public static final int VISIBLE=0, GONE=8; public void setBackgroundColor(int c){} public void setPadding(int a,int b,int c,int d){} private int vis; public void setVisibility(int v){vis=v;} public int getVisibility(){return vis;} public interface OnClickListener {void onClick(View v);} public void setEnabled(boolean enabled){throw new AssertionError("diagnostic export unexpectedly called");}
 private static int nextId=1; private int id; public static int generateViewId(){return nextId++;} public void setId(int v){id=v;} public int getId(){return id;}
 public Object layoutParams; public void setLayoutParams(Object p){layoutParams=p;} }''',
'android/widget/TextView.java': '''package android.widget; import android.view.View; import android.content.Context; import java.util.concurrent.*;
 public class TextView extends View { public static final BlockingQueue<String> messages=new LinkedBlockingQueue<>();
 public volatile String text; public int textId; public TextView(Context c){} public void setText(String s){text=s;messages.add(s);} public void setText(int i){textId=i;} public void setTextSize(float f){} public void setTextColor(int c){} public void setTextIsSelectable(boolean b){} public void setTypeface(android.graphics.Typeface t){} }''',
'android/widget/Button.java': '''package android.widget; import android.content.Context; import android.view.View;
 public class Button extends TextView { public Button(Context c){super(c);} public void setAllCaps(boolean b){} public void setOnClickListener(View.OnClickListener l){}
 public boolean performClick(){throw new AssertionError("button click unexpectedly performed");} }''',   # 上局提示的「故障报修…」转点 App 设置那颗钮；导入用例里不该点到
'android/widget/CompoundButton.java': '''package android.widget; import android.content.Context;
 public class CompoundButton extends Button { public interface OnCheckedChangeListener {void onCheckedChanged(CompoundButton button,boolean checked);}
 private boolean checked; private OnCheckedChangeListener listener; public CompoundButton(Context c){super(c);}
 public boolean isChecked(){return checked;} public void setChecked(boolean value){if(checked!=value){checked=value;if(listener!=null)listener.onCheckedChanged(this,value);}}
 public void setOnCheckedChangeListener(OnCheckedChangeListener value){listener=value;} }''',
'android/widget/CheckBox.java': '''package android.widget; import android.content.Context; public class CheckBox extends CompoundButton { public CheckBox(Context c){super(c);} }''',
'android/widget/LinearLayout.java': '''package android.widget; import android.content.Context; import android.view.View; public class LinearLayout extends View {
 public static final int HORIZONTAL=0, VERTICAL=1; public LinearLayout(Context c){} public void setOrientation(int x){} public void setPadding(int a,int b,int c,int d){}
 public final java.util.List<View> children=new java.util.ArrayList<>(); public void addView(View v){children.add(v);} public void addView(View v,LayoutParams p){children.add(v);v.layoutParams=p;} public void removeAllViews(){children.clear();}
 public static class LayoutParams { public final int width,height; public final float weight; public int marginEnd; public LayoutParams(int w,int h){this(w,h,0);} public LayoutParams(int w,int h,float g){width=w;height=h;weight=g;} public void setMarginEnd(int m){marginEnd=m;} } }''',
'android/widget/RadioButton.java': '''package android.widget; import android.content.Context; public class RadioButton extends CompoundButton { public RadioButton(Context c){super(c);} }''',
'android/widget/RadioGroup.java': '''package android.widget; import android.content.Context; import android.view.View;
 public class RadioGroup extends LinearLayout { public interface OnCheckedChangeListener {void onCheckedChanged(RadioGroup group,int checkedId);}
 private int checked=-1; private OnCheckedChangeListener listener; public RadioGroup(Context c){super(c);}
 public void check(int id){if(checked!=id){checked=id;if(listener!=null)listener.onCheckedChanged(this,id);}} public int getCheckedRadioButtonId(){return checked;}
 public void setOnCheckedChangeListener(OnCheckedChangeListener l){listener=l;} }''',
'android/view/Gravity.java': '''package android.view; public class Gravity { public static final int END=8388613, BOTTOM=80, CENTER=17; }''',
'android/widget/FrameLayout.java': '''package android.widget; import android.content.Context; import android.view.View; public class FrameLayout extends View {
 public static class LayoutParams { public LayoutParams(int w,int h){} public LayoutParams(int w,int h,int g){} }
 public FrameLayout(Context c){} public final java.util.List<View> children=new java.util.ArrayList<>(); public void addView(View v){children.add(v);} public void addView(View v,LayoutParams p){children.add(v);} }''',
'org/s2arm/android/LibraryShelf.java': '''package org.s2arm.android; import android.content.Context; import android.view.View; import java.io.File;
 final class LibraryShelf extends View { interface Listener { void play(String titleId); void openGameSettings(); void openControllers(); void openSettings(); void refreshImports(); void importHelp(); void packOnPhone(); void longPress(String titleId); }
 static final java.util.List<String> added=new java.util.ArrayList<>();
 static Listener listener;
 LibraryShelf(Context c,Listener l){listener=l;} void addGame(String titleId,String name,File art){added.add(titleId);} void setReady(String titleId,boolean ready){} String selectedId(){return null;} void refreshPlaytime(){}
 void select(String titleId){} void removeGame(String titleId){added.remove(titleId);} }'''
,
# 长按「删除游戏」的菜单与确认框（只编译：删除逻辑在 GameInstallTest.uninstallKeepsSaves 里测）
'android/view/ViewGroup.java': '''package android.view; public class ViewGroup extends View { }''',
'android/R.java': '''package android; public final class R { public static final class layout { public static final int simple_list_item_1=17367043, simple_spinner_item=17367048, simple_spinner_dropdown_item=17367049; } }''',
'android/widget/Toast.java': '''package android.widget; import android.content.Context; public class Toast { public static final int LENGTH_LONG=1, LENGTH_SHORT=0; public static Toast makeText(Context c,CharSequence t,int d){return new Toast();} public static Toast makeText(Context c,int id,int d){return new Toast();} public void show(){} }''',
'android/widget/AdapterView.java': '''package android.widget; import android.content.Context; import android.view.View; public abstract class AdapterView<T> extends android.view.ViewGroup {
 public interface OnItemSelectedListener { void onItemSelected(AdapterView<?> parent,View view,int position,long id); void onNothingSelected(AdapterView<?> parent); }
 public AdapterView(Context c){} }''',
'android/widget/Spinner.java': '''package android.widget; import android.content.Context; public class Spinner extends AdapterView<ListAdapter> { private int selected; public Spinner(Context c){super(c);}
 public void setAdapter(ListAdapter a){} public void setSelection(int p){selected=p;} public int getSelectedItemPosition(){return selected;} public void setOnItemSelectedListener(OnItemSelectedListener l){} }''',
'android/widget/ListAdapter.java': '''package android.widget; public interface ListAdapter { }''',
'android/widget/ArrayAdapter.java': '''package android.widget; import android.content.Context; import android.view.View; import android.view.ViewGroup;
 public class ArrayAdapter<T> implements ListAdapter { public ArrayAdapter(Context c,int res,java.util.List<T> items){}
  public static ArrayAdapter<CharSequence> createFromResource(Context c,int array,int res){return new ArrayAdapter<CharSequence>(c,res,new java.util.ArrayList<CharSequence>());} public void setDropDownViewResource(int res){}
  public boolean areAllItemsEnabled(){return true;} public boolean isEnabled(int p){return true;} public View getView(int p,View c,ViewGroup g){return new View();} }''',
# 首次进入游戏库的引导（Dialog + Canvas，另有 first_run_guide_test）：这里当作已看过，不弹
'org/s2arm/android/FirstRunGuide.java': '''package org.s2arm.android; final class FirstRunGuide {
 static FirstRunGuide showIfFirst(android.app.Activity a){return null;} void dismiss(){} }''',
'android/widget/ScrollView.java': '''package android.widget; import android.content.Context; import android.view.View; public class ScrollView extends View {
 public ScrollView(Context c){} public void addView(View v){} }''',
'android/app/Activity.java': '''package android.app; import android.content.*; import android.os.Bundle; import android.content.res.Resources; import android.view.View; import java.io.File;
 public class Activity extends Context { public static File testRoot; public static final int RESULT_OK=-1; private Intent intent=new Intent();
 public Activity(){super(testRoot);} protected void attachBaseContext(Context base){} public void onCreate(Bundle b){} protected void onResume(){} protected void onPause(){} protected void onNewIntent(Intent i){}
 protected void onActivityResult(int a,int b,Intent i){} protected void onSaveInstanceState(Bundle b){} protected void onDestroy(){} public Intent getIntent(){return intent;} public void setIntent(Intent i){intent=i;}
 public void onBackPressed(){} public Resources getResources(){return new Resources();} public void setContentView(View v){} public void startActivityForResult(Intent i,int n){}
 public final java.util.List<Intent> started=new java.util.ArrayList<>();
 public void startActivity(Intent i){started.add(i);} public void runOnUiThread(Runnable r){r.run();} public boolean isDestroyed(){return false;} public boolean isFinishing(){return false;}
 public int permissionResult=0, requests, requestCode; public String[] requestedPermissions;
 public int checkSelfPermission(String p){return permissionResult;}
 public void requestPermissions(String[] p,int r){requests++;requestedPermissions=p;requestCode=r;}
 public void onRequestPermissionsResult(int r,String[] p,int[] g){}
 public android.window.OnBackInvokedDispatcher getOnBackInvokedDispatcher(){return new android.window.OnBackInvokedDispatcher();} }''',
'android/window/OnBackInvokedCallback.java': '''package android.window; public interface OnBackInvokedCallback { void onBackInvoked(); }''',
'android/window/OnBackInvokedDispatcher.java': '''package android.window; public class OnBackInvokedDispatcher { public static final int PRIORITY_DEFAULT=0;
 public void registerOnBackInvokedCallback(int priority, OnBackInvokedCallback cb){} public void unregisterOnBackInvokedCallback(OnBackInvokedCallback cb){} }''',
'android/os/Looper.java': '''package android.os; public class Looper { public static Looper getMainLooper(){return new Looper();} }''',
'android/os/Handler.java': '''package android.os; public class Handler { public Handler(Looper l){} public boolean postDelayed(Runnable r,long ms){return true;} public void removeCallbacks(Runnable r){} }''',
'android/content/DialogInterface.java': '''package android.content; public interface DialogInterface {
 interface OnClickListener { void onClick(DialogInterface d,int which); }
 interface OnDismissListener { void onDismiss(DialogInterface d); } }''',
'android/app/AlertDialog.java': '''package android.app; import android.content.*;
 public class AlertDialog {
 public void setOnDismissListener(DialogInterface.OnDismissListener listener){throw new AssertionError("save dialog unexpectedly called");}
 public void show(){throw new AssertionError("save dialog unexpectedly called");}
 public static class Builder { public Builder(Context c){}
  public Builder setTitle(int id){return this;} public Builder setTitle(CharSequence t){return this;} public Builder setItems(CharSequence[] items,DialogInterface.OnClickListener l){return this;} public Builder setAdapter(android.widget.ListAdapter a,DialogInterface.OnClickListener l){return this;} public Builder setMessage(CharSequence m){return this;}
  public Builder setView(android.view.View v){return this;} public Builder setPositiveButton(int id,DialogInterface.OnClickListener l){return this;} public Builder setNegativeButton(int id,DialogInterface.OnClickListener l){return this;} public Builder setNeutralButton(int id,DialogInterface.OnClickListener l){return this;}
  public AlertDialog create(){throw new AssertionError("save dialog unexpectedly called");}
  public AlertDialog show(){return new AlertDialog();} } }''',
'org/s2arm/android/R.java': '''package org.s2arm.android; public class R { public static class string { public static final int panel_close=9001, gpu_driver_import=9401, gpu_driver_zip=9402, gpu_driver_folder=9403, gpu_driver_clear=9404, gpu_driver_none=9405, gpu_driver_current=9406, gpu_driver_ok=9407, gpu_driver_cleared=9408, gpu_driver_not_archive=9409, gpu_driver_too_big=9410, gpu_driver_bad=9411, gpu_driver_no_external=9412, gpu_driver_io=9413, gpu_driver_io_detail=9414, gpu_readiness_open=9415, gpu_readiness_title=9416, gpu_readiness_copy=9417, gpu_readiness_copied=9418, gpu_readiness_system=9419, gpu_readiness_empty=9420, gpu_driver_known_bad=9421, settings_toggle_fullscreen=9201, settings_fullscreen_patch_note=9202, settings_fps_title=9203, settings_fps_patch_note=9204, settings_patch_note=9205, import_game=1, fps_overlay_show=2, export_diagnostics=3, export_diagnostics_running=4, export_diagnostics_failed=5, export_diagnostics_done=6,
 library_delete=9101, library_delete_cancel=9102, library_delete_title=9103, library_delete_message=9104, library_delete_busy_playing=9105, library_delete_busy_import=9106, library_deleted=9107, library_delete_failed=9108, library_deleted_with_saves=9109, library_delete_saves=9110,
 library_game_starting=7, library_current_game=8, library_switch_title=9, library_switch_message=10, library_switch_confirm=11, library_switch_waiting=12, library_switch_timeout=13, library_launch_failed=14, library_switch_cancel=15, player_err_fmt=100, player_err_import=101, player_err_start=102, player_err_no_space=103, player_err_no_space_next=104, player_err_apk=105, player_err_apk_next=106, player_err_access=107, player_err_access_next=108, player_err_pack=109, player_err_pack_next=110, player_err_other=111, player_err_other_next=112, player_err_vulkan10=990, player_err_vulkan10_next=991, player_err_32bit=993, player_err_32bit_next=994, library_title=113, library_more=114, import_progress=115,
 save_diagnostics=116, save_diagnostics_done=117, save_diagnostics_failed=118,
 player_err_all_files=130, player_err_all_files_next=131, player_err_in_place=132, player_err_in_place_next=133,
 in_place_game=134, in_place_access_title=135, in_place_access_text=136, in_place_access_open=137, in_place_not_local=138,
 last_session_dismiss=119, scaling_filter=139, scaling_filter_note=141, ui_language_restart=9601,
 mods_title=142, mods_for_game=143, mods_no_game=144, mods_import_zip=145, mods_import_folder=146, mods_none=147, mods_item=148, mods_remove=149,
 mods_working=150, mods_imported=151, mods_failed=152, mods_err_not_archive=153, mods_err_too_many=154, mods_err_too_large=155, mods_err_no_romfs=156,
 mods_err_missing=157, mods_err_name_taken=158, mods_note_other_game=159, mods_note_exefs=160, mods_note_empty=161, mods_note=162,
 stall_off_note=163, stall_reopen=164, stall_reopen_failed=165, ldn_settings=166,
 import_save=167, import_save_select_game=168, import_save_reading=169, import_save_summary=170,
 import_save_confirm_title=171, import_save_confirm=172, import_save_access_failed=173, import_save_failed=174, import_save_done=175, import_save_pick_file=1001, import_save_pick_folder=1002, import_save_community_summary=1003, import_save_pending_done=1004, export_save=176, export_save_backup=177, export_save_running=178, export_save_ready=179, export_save_done=180, export_save_cancelled=181, export_save_none=182, export_save_dir_failed=183, export_save_select_game=184, export_save_no_backup=185, export_save_busy=186, export_save_failed=187, export_save_running_game=188, export_save_changed=189, cpatch_open=190, cpatch_load_failed=191, game_language=192,
 library_installed=193, library_updated=194, library_already_installed=195, library_registered_in_place=196, in_place_progress=197,
 mods_err_io=198, mods_err_space=9701, export_save_write_failed=199, export_save_other=200, settings_app_section=201, settings_game_section=202, report_problem=203,
 library_stale_text=9202,
 import_games=204, import_refresh=205, import_how=206, import_how_title=207, import_how_text=208, import_dismiss=209, import_running=210, import_opening=211,
 import_missing_img=212, import_missing_s2arm=213, import_pair_mismatch=214, import_format_unsupported=215, import_abi_mismatch=216, import_app_too_old=217,
 import_no_space=218, import_bad_file=219, import_failed_other=220, import_pack_too_old=221, import_no_space_need=222, import_game_running=223, import_version_mismatch=224, library_image_missing_title=225, library_image_missing_text=226, library_unusable_title=227, library_unusable_app_text=228, library_unusable_broken_text=229, odpack_entry=230, odpack_beta_note=231, fps_overlay_position=9301, fps_overlay_item_fps=9303, fps_overlay_item_memory=9304, fps_overlay_item_temperature=9305, fps_overlay_fps=9306; }
 public static class array { public static final int fps_overlay_positions=9302, scaling_filter_labels=9303; } }''',
'org/s2arm/android/NativeBridge.java': '''package org.s2arm.android; final class NativeBridge {
 static final int LIBRARY_STALE=2; static int libraryState(String revisionRoot){return 0;}
 static RuntimeLibrary loaded(){throw new AssertionError("save import unexpectedly called");}
 static void configureRunVersion(String packedLine,String runLine){}
 static void load(RuntimeLibrary runtime,String apk,String[] splits,String nativeDir) throws RuntimeLibrary.Rejected {
  throw new AssertionError("save import unexpectedly called");}
 static byte[] saveTransfer(byte[] request){throw new AssertionError("save service unexpectedly called");}
 static byte[] stageS2arm(byte[] s,byte[] i,byte[] d,String a,String r){throw new AssertionError("two-file import unexpectedly called");}
 }''',
# 游戏语言另有 GameLanguagesTest / game_language_settings_test；这里面板读支持表回「不知道」，选语言 / 起局快照不该走到
'org/s2arm/android/GameLanguageSettings.java': '''package org.s2arm.android; final class GameLanguageSettings {
 static void applyTo(BootSpec s) {}
 static java.util.List<String> supported(android.content.Context c, String t) throws java.io.IOException, BootContract.BadGame {return java.util.List.of();}
 static String note(android.content.Context c, String t, java.util.List<String> s) {return null;}
 static void show(android.app.Activity a, String t, java.util.List<String> s, Runnable r) {throw new AssertionError("game language unexpectedly opened");} }''',
# App 界面语言另有 UiLanguageTest / ui_language_settings_test；这里只套原 context、按钮上写一句，点开选择框不该走到
'org/s2arm/android/UiLanguageSettings.java': '''package org.s2arm.android; final class UiLanguageSettings {
 static android.content.Context wrap(android.content.Context base) {return base;}
 static String item(android.content.Context c) {return "language";}
 static void show(android.app.Activity a, Runnable r) {throw new AssertionError("interface language unexpectedly opened");} }''',
# 游戏音量另有 GameVolumeTest / game_volume_settings_test；这里面板只读按钮上的字，点开滑条不该走到
'org/s2arm/android/GameVolumeSettings.java': '''package org.s2arm.android; final class GameVolumeSettings {
 static String item(android.content.Context c, String t) {return "sound";}
 static void showLibrary(android.app.Activity a, String t, Runnable r) {throw new AssertionError("game volume unexpectedly opened");} }''',
# 换号后每款设置迁移另有 game_identity_prefs_test（真类、真 SharedPreferences 语义）；这里导入流程只要调用点编得过、迁了几项不判
'org/s2arm/android/GameIdentityPrefs.java': '''package org.s2arm.android; final class GameIdentityPrefs {
 static int migrate(android.content.Context c, String from, String to) {return 0;} }''',
# #528 第 13 项：社区补丁页另有 community_patch_settings_test；这里面板读表回「包里没有」，点开 / 起局快照不该走到
'org/s2arm/android/CommunityPatchSettings.java': '''package org.s2arm.android; final class CommunityPatchSettings {
 static String table(android.content.Context c, String t) throws java.io.IOException, BootContract.BadGame {return null;}
 static void show(android.app.Activity a, String t, CommunityPatches.Table x) {throw new AssertionError("community patches unexpectedly opened");}
 static void copyToLaunch(android.content.Context c, android.content.Intent i, String t) {}
 static String caps(android.content.Context c, String t) {return null;}
 static Boolean fullscreenChosen(android.content.Context c, String t) {return null;}
 static Boolean fpsChosen(android.content.Context c, String t) {return null;}
 static void setFps(android.content.Context c, String t, boolean on) {throw new AssertionError("frame rate unexpectedly toggled");}
 static String saved(android.content.Context c, String t) {return null;}
 static void setFullscreen(android.content.Context c, String t, CommunityPatches.Table x, boolean on) {throw new AssertionError("fullscreen unexpectedly toggled");} }''',
# 手柄钮的列表读系统输入设备表（只在真机上有）；导入用例里不该被点开
'org/s2arm/android/ControllerList.java': '''package org.s2arm.android; final class ControllerList { static void show(android.app.Activity a) {throw new AssertionError("controller list unexpectedly opened");} }''',
'org/s2arm/android/AndroidLdnSettings.java': '''package org.s2arm.android; final class AndroidLdnSettings { static void show(android.app.Activity a) {throw new AssertionError("LDN settings unexpectedly called");} }''',
# 故障报修页另有 android/tests/report_dialog_test.py 与 diagnostics/DiagReportTest；这里点开不该走到
'org/s2arm/android/ReportDialog.java': '''package org.s2arm.android; final class ReportDialog {
 static void show(android.app.Activity a, Runnable export, Runnable save) {throw new AssertionError("report dialog unexpectedly opened");} }''',
# These unrelated app boundaries must never be called in an import test.
'org/s2arm/android/DiagnosticExport.java': '''package org.s2arm.android; import android.content.Context; import java.io.IOException; import java.nio.file.Path;
 public class DiagnosticExport { public static Path run(Context context) throws IOException {throw new AssertionError("diagnostic export unexpectedly called");} }''',
'org/s2arm/android/DiagnosticShareProvider.java': '''package org.s2arm.android; import android.content.Context; import android.net.Uri; import java.nio.file.Path;
 public class DiagnosticShareProvider { public static Uri uri(Context context,Path path){throw new AssertionError("diagnostic share unexpectedly called");}
 public static Path directory(Context context){throw new AssertionError("diagnostic save unexpectedly called");} }''',
'org/s2arm/android/LastSessionNotice.java': '''package org.s2arm.android; import android.content.Context;
 public class LastSessionNotice { static String text(Context context,long markedAt){throw new AssertionError("last-session notice unexpectedly called");} }''',
'org/s2arm/android/GameResume.java': '''package org.s2arm.android; import java.io.File; import java.io.IOException; public class GameResume { static String activeTitle(File c){return null;}
 public static final String EXTRA="resume"; public static String requireSame(File f,int p,String t,File g) throws IOException,BootContract.BadGame{return t;} }''',
# 在手机上出包（Beta）页：库页只拿它的类开页面；真类连着前台服务与 android.system，这里不编
'org/s2arm/android/PackActivity.java': '''package org.s2arm.android; public class PackActivity {}''',
# 库页这一半的换程序重新起局（LibraryRelaunch）：真类连着加载页 MainActivity 与 ProgramRelaunch（android.system），这里不编；本测各局都不是换程序起的局
'org/s2arm/android/LibraryRelaunch.java': '''package org.s2arm.android; final class LibraryRelaunch {
 LibraryRelaunch(android.app.Activity a,android.os.Handler h,java.util.function.Consumer<String> s,java.util.function.Consumer<String> f){} void ifAsked(){} }''',
'org/s2arm/android/GameActivity.java': '''package org.s2arm.android; import android.content.*; public class GameActivity { static final String SWITCH_EXTRA="org.s2arm.android.SWITCH_GAME", NAME_EXTRA="s2arm.game_name";
 public static int runningPid(Context c){return 0;} public static Intent launch(Context c,Intent i,String t){return i.putExtra("fixture.title",t);} }''',
'org/s2arm/android/BootSpecSource.java': '''package org.s2arm.android; import java.io.*; import android.content.Context;
 public class BootSpecSource { public static BootSpec build(Context c,File f,BootContract.Game g) throws IOException {return new BootSpec();} }''',
# Only Android stat wiring is substituted: call the real fingerprint's host NIO
# fallback, retaining production install/session/fingerprint validation and receipts.
'org/s2arm/android/AndroidFileStamp.java': '''package org.s2arm.android; import java.io.*; import java.lang.reflect.*;
public class AndroidFileStamp {
 public static GameFingerprint.Stamp read(File f) throws IOException {
  try { Method m=GameFingerprint.class.getDeclaredMethod("nioStat",File.class); m.setAccessible(true);
   return (GameFingerprint.Stamp)m.invoke(null,f);
  } catch(InvocationTargetException e) { if(e.getCause() instanceof IOException)throw (IOException)e.getCause();throw new IOException(e.getCause());
  } catch(ReflectiveOperationException e) {throw new IOException(e);} }
 public static void probe(File f) throws IOException {read(f);} }''',
'org/s2arm/android/AndroidDirectorySync.java': '''package org.s2arm.android; import java.io.*;
final class AndroidDirectorySync { static void sync(File directory) throws IOException {
 GameInstall.syncDirectoryOnHost(directory);
} }''',
'org/s2arm/android/DebugGate.java': 'package org.s2arm.android; class DebugGate { static boolean enabled; static boolean open(){return enabled;} }',
# #2926 第三方驱动导入 / GPU 就绪检查：LibraryActivity 只调这些入口；真类要 org.json / ClipboardManager / android.graphics，替身环境里没有
'org/s2arm/android/GpuDriverImport.java': '''package org.s2arm.android; import android.content.Context; import android.net.Uri; import java.io.File;
final class GpuDriverImport { enum Reason { OK, NOT_ARCHIVE, TOO_MANY_FILES, TOO_LARGE, NO_META, NO_LIBRARY, NO_EXTERNAL, IO }
  static final class Result { final Reason reason; final String name, detail, warning; Result(Reason r, String n, String d, String w){reason=r; name=n; detail=d; warning=w;} }
  static String current(Context c){return null;} static String knownBadSelected(Context c){return null;} static boolean clear(Context c){return true;}
  static Result importZip(Context c, Uri u){return new Result(Reason.IO, null, null, null);} static Result importTree(Context c, Uri u){return new Result(Reason.IO, null, null, null);}
  static Result importFile(Context c, File f){return new Result(Reason.IO, null, null, null);} }''',
'org/s2arm/android/GpuReadiness.java': '''package org.s2arm.android; import android.content.Context;
final class GpuReadiness { static final class Report { boolean empty = true; } static Report build(Context c){return new Report();} static String text(Report r){return "";} }''',
'org/s2arm/android/BuildConfig.java': '''package org.s2arm.android; public class BuildConfig { public static final boolean DEBUG=false; public static final String S2A_DISPLAY_VERSION="", S2A_COMMIT=""; }''',   # 运行版本行（RunVersion）读这两项；空 = 取不到
'org/s2arm/android/ImportProbe.java': '''package org.s2arm.android;
import java.io.*; import java.nio.file.*; import java.lang.reflect.*; import java.util.concurrent.*;
public class ImportProbe {
 static int checks; static boolean refused; static String refusal;
 static void done(BlockingQueue<String> q) throws Exception { refused=false; refusal=null; long end=System.nanoTime()+TimeUnit.SECONDS.toNanos(120);
  // 收尾信号是库清单那行「Games: …」，它只进日志（不当状态发给界面）；界面队列只看拒绝原因，它先于收尾发出，收尾后再排空一遍
  while(System.nanoTime()<end){String s=q.poll(50,TimeUnit.MILLISECONDS); note(s); if(s!=null && s.startsWith("Games:") && q==android.util.Log.queue)return;
   String l=q==android.util.Log.queue?null:android.util.Log.queue.poll(); if(l!=null && l.startsWith("Games:")){for(String r;(r=q.poll())!=null;)note(r);return;}}
  throw new AssertionError("import did not finish"); }
 static void note(String s){if(s!=null && s.startsWith("PLAYER_ERR [E101")){refused=true;refusal=s;}}
 static void demand(boolean yes,String message){checks++;if(!yes)throw new AssertionError(message);}
 static void stage(Path p) throws Exception {Files.createDirectories(p.getParent()); Method m=GameInstallTest.class.getDeclaredMethod("pack",String.class);m.setAccessible(true);Files.move(((File)m.invoke(null,p.toString())).toPath(),p);}
 static boolean retained(Path p){return Files.exists(p.resolve("manifest.json"));}
 public static void main(String[] args) throws Exception {
  // 选了上一级文件夹不挡：根上有包只取根；没有就取所有含 manifest.json 的子目录，嵌在别的包里的不算；一个都没有才是空
  demand(GameLibrary.packageRoots(java.util.List.of("manifest.json","romfs/manifest.json")).equals(java.util.List.of("")),"package at the picked root");
  demand(GameLibrary.packageRoots(java.util.List.of("x.txt","g1/manifest.json","g1/romfs/manifest.json","g2/sub/manifest.json"))
      .equals(java.util.List.of("g1/","g2/sub/")),"packages found below the picked folder, nested ones skipped");
  demand(GameLibrary.packageRoots(java.util.List.of("a/b.txt")).isEmpty(),"no package anywhere");
  Path root=Paths.get(args[0]); Path imports=root.resolve("external/import"),priv=root.resolve("internal/import");
  Path own=imports.resolve("same"),privateOwn=priv.resolve("same"),other=imports.resolve("other");
  stage(own);stage(privateOwn);stage(other);
  BlockingQueue<String> q=new LinkedBlockingQueue<>();
  GameLibrary library=new GameLibrary(new android.content.Context(root.toFile()),text -> q.add(text));
  try {
   library.scanImports();done(q);
   demand(retained(own)&&retained(privateOwn)&&retained(other),"untargeted resume consumed a package");
   library.scanImports(privateOwn.toString());done(q);
   demand(!Files.exists(privateOwn),"private absolute target was not consumed");
   BootContract.Current activated=BootContract.readCurrent(root.resolve("internal/games/0100000000ABCDEF").toFile());
   File gameRoot=root.resolve("internal/games/0100000000ABCDEF").toFile();
   GameFingerprint.Reference fingerprint=GameFingerprint.currentReference(gameRoot,activated.contentRoot.substring(7));
   demand(fingerprint!=null,"explicit import lost the published fingerprint binding");
   File fingerprintTable=new File(new File(gameRoot,activated.revisionDir),fingerprint.path);
   demand(fingerprintTable.isFile()&&GamePack.sha256(Files.readAllBytes(fingerprintTable.toPath())).equals(fingerprint.sha256),"published fingerprint table hash differs from current binding");
   demand(android.util.Log.messages.contains("Game import receipt: 0100000000ABCDEF contentRoot="+activated.contentRoot+" artifactSha256="+activated.artifactSha256+" from import/same"),"successful import lost the active identity receipt");
   demand(retained(own)&&retained(other),"private import consumed external or same-name input");
   library.scanImports(privateOwn.toString());done(q);
   demand(retained(own)&&retained(other),"already consumed target consumed unrelated input");
   library.scanImports(own.toString());done(q);
   demand(!Files.exists(own)&&retained(other),"external absolute target isolation failed");
   library.scanImports();done(q);demand(retained(other),"repeated untargeted resume consumed input");
   for(String invalid:new String[]{"other",imports.resolve("x/../other").toString(),root.resolve("outside").toString(),imports.toString()}) {
    library.scanImports(invalid);done(q);demand(refused&&retained(other),"invalid target consumed other: "+invalid);
   }
   Path outside=root.resolve("outside");stage(outside);
   library.scanImports(outside.toString());done(q);demand(refused&&retained(outside),"outside-root target consumed");
   Path alias=imports.resolve("alias");Files.createSymbolicLink(alias,other.getFileName());
   library.scanImports(alias.toString());done(q);demand(refused&&retained(other)&&Files.isSymbolicLink(alias),"target symlink consumed input");
   Path linked=root.resolve("linked-import");Files.createSymbolicLink(linked,imports);
   library.scanImports(linked.resolve("other").toString());done(q);demand(refused&&retained(other),"parent symlink accepted");
   Path ancestorAlias=imports.resolve("ancestor-alias");Files.createSymbolicLink(ancestorAlias,root.resolve("external"));
   library.scanImports(ancestorAlias.resolve("import/other").toString());done(q);
   demand(refused&&retained(other),"descendant alias escaped direct-child boundary");
   Path crossVictim=priv.resolve("cross-victim");stage(crossVictim);
   Path crossAlias=imports.resolve("cross-alias");Files.createSymbolicLink(crossAlias,root.resolve("internal"));
   library.scanImports(crossAlias.resolve("import/cross-victim").toString());done(q);
   demand(refused&&retained(crossVictim),"cross-root alias escaped direct-child boundary");
   Path systemAlias=root.resolve("sdcard");Files.createSymbolicLink(systemAlias,root.resolve("external"));
   Path aliasTarget=imports.resolve("system-alias-target");stage(aliasTarget);
   library.scanImports(systemAlias.resolve("import/system-alias-target").toString());done(q);
   demand(!Files.exists(aliasTarget)&&retained(other),"trusted-root system alias not accepted or unrelated input consumed");
   Path nested=imports.resolve("nest/target");stage(nested);
   library.scanImports(nested.toString());done(q);demand(refused&&retained(nested),"non-direct child consumed");
   Path payloadLink=priv.resolve("payload-link");stage(payloadLink);Files.delete(payloadLink.resolve("romfs/readme.txt"));
   Files.createSymbolicLink(payloadLink.resolve("romfs/readme.txt"),other.resolve("romfs/readme.txt"));
   library.scanImports(payloadLink.toString());done(q);demand(refused&&retained(payloadLink)&&retained(other),"source symlink accepted or target damaged");
   Path activityRoot=root.resolve("activity"),target=activityRoot.resolve("external/import/selected"),pending=activityRoot.resolve("external/import/pending");
   stage(target);stage(pending);
   android.app.Activity.testRoot=activityRoot.toFile(); LibraryActivity activity=new LibraryActivity();
   android.content.SharedPreferences prefs=activity.getSharedPreferences("display",android.content.Context.MODE_PRIVATE);
   prefs.edit().putBoolean("fps",true).apply();
   android.content.Intent intent=new android.content.Intent().putExtra(LibraryActivity.EXTRA_IMPORT_STAGING,target.toString());
   try {
   activity.setIntent(intent);activity.onCreate(null);
   java.lang.reflect.Field fpsField=LibraryActivity.class.getDeclaredField("fpsOverlay");fpsField.setAccessible(true);
   android.widget.CheckBox fps=(android.widget.CheckBox)fpsField.get(activity);
   demand(fps.isChecked(),"saved FPS preference did not populate checkbox");
   fps.setChecked(false); demand(!prefs.getBoolean("fps",true),"checkbox change did not publish FPS preference");
   prefs.edit().putBoolean("fps",true).apply(); android.util.Log.queue.clear(); activity.onResume();done(android.util.Log.queue);
   demand(fps.isChecked(),"activity resume did not reread FPS preference");
   demand(!Files.exists(target),"activity did not import absolute target");demand(retained(pending),"activity consumed unrelated input");
   demand(intent.getStringExtra(LibraryActivity.EXTRA_IMPORT_STAGING)==null,"activity did not consume intent extra");
   android.util.Log.queue.clear(); activity.onResume();done(android.util.Log.queue);demand(retained(pending),"repeated activity resume consumed input");
   // 被拒的导入：拒绝原因留在状态行上，随后的「Games: …」库清单不能把它盖掉藏起；下次回到页面再收起。
   java.lang.reflect.Field statusField=LibraryActivity.class.getDeclaredField("status");statusField.setAccessible(true);
   android.widget.TextView status=(android.widget.TextView)statusField.get(activity);
   Path refusedTarget=activityRoot.resolve("external/import/nest/target");stage(refusedTarget);   // 不是导入目录的直接子项：拒绝
   activity.setIntent(new android.content.Intent().putExtra(LibraryActivity.EXTRA_IMPORT_STAGING,refusedTarget.toString()));
   android.util.Log.queue.clear(); activity.onResume();done(android.util.Log.queue);
   demand(status.text!=null&&status.text.startsWith("PLAYER_ERR"),"import refusal replaced on the status line: "+status.text);
   demand(status.getVisibility()==android.view.View.VISIBLE,"import refusal hidden on the status line");
   android.util.Log.queue.clear(); activity.onResume();done(android.util.Log.queue);
   demand(status.getVisibility()==android.view.View.GONE,"stale status line not cleared on the next resume");
   } finally {activity.onDestroy();}
   Path failedReceiptRoot=root.resolve("receipt-failure"),receiptTarget=failedReceiptRoot.resolve("external/import/selected");stage(receiptTarget);
   BlockingQueue<String> receiptQueue=new LinkedBlockingQueue<>();
   GameLibrary receiptLibrary=new GameLibrary(new android.content.Context(failedReceiptRoot.toFile()),text -> {
    if(text.equals("L193")) {   // 界面收到「已安装完成」（library_installed）：这时选中的包已提交，回执还没读
     try {Files.move(failedReceiptRoot.resolve("internal/games/0100000000ABCDEF/current.json"),failedReceiptRoot.resolve("committed-current.json"));}
     catch(IOException e){throw new AssertionError(e);}
    }
    receiptQueue.add(text);
   });
   try {
    android.util.Log.messages.clear();receiptLibrary.scanImports(receiptTarget.toString());done(receiptQueue);
    demand(!refused&&!Files.exists(receiptTarget)&&Files.isRegularFile(failedReceiptRoot.resolve("committed-current.json")),"receipt read failure changed committed import outcome");
    demand(android.util.Log.messages.contains("Game import receipt unavailable: 0100000000ABCDEF from import/selected"),"missing current identity did not report unavailable receipt");
   } finally {receiptLibrary.close();}
   // 原地使用：共享存储上的资源目录只登记、不复制、不消费；回执带 canonical 根（deploy_game.py --in-place 按它认结论）
   Path shared=root.resolve("shared/S2Arm/Games/game");stage(shared);
   String sharedRoot=shared.toRealPath().toString();
   android.util.Log.messages.clear();
   library.registerInPlace(shared.toFile());done(q);
   File inPlaceGame=root.resolve("internal/games/0100000000ABCDEF").toFile();
   BootContract.Game inPlaceBoot=BootContract.open(inPlaceGame);
   demand(!refused&&retained(shared)&&Files.isRegularFile(shared.resolve("romfs/readme.txt")),"in-place registration refused or consumed the folder: "+refusal);
   demand(sharedRoot.equals(inPlaceBoot.inPlaceRoot),"in-place root not recorded: "+inPlaceBoot.inPlaceRoot);
   demand(!Files.exists(inPlaceGame.toPath().resolve(inPlaceBoot.revisionDir).resolve("romfs")),"in-place content was copied into the private revision");
   demand(android.util.Log.messages.contains("Game import receipt: 0100000000ABCDEF contentRoot="+inPlaceBoot.contentRoot
       +" artifactSha256="+inPlaceBoot.artifactSha256+" from in-place "+sharedRoot),"in-place registration lost its identity receipt");
   // 选了上一级（放着几款的文件夹）：逐个直接子目录找包；一个包都没有才拒
   Files.createDirectories(root.resolve("shared/empty/sub"));
   library.registerInPlace(root.resolve("shared/empty").toFile());done(q);
   // 界面只给玩家句（导入没成 + 包不完整 + 下一步，不带原始串）；原始原因只进日志
   demand(refused&&refusal.equals("PLAYER_ERR [E101, E109, E110]"),"folder without a package not refused with the player sentence: "+refusal);
   demand(android.util.Log.messages.stream().anyMatch(m->m.startsWith("Game in-place registration refused: no game package")),"raw refusal reason missing from the log");
   library.registerInPlace(root.resolve("shared/S2Arm/Games").toFile());done(q);
   demand(!refused,"parent folder of an in-place package refused: "+refusal);
   // 没开「所有文件访问」时真失败：报错里带这个真原因（PlayerError 归 NO_ALL_FILES = E130 / E131，合 main 后的资源号）
   android.os.Environment.allFiles=false;
   library.registerInPlace(root.resolve("shared/missing").toFile());done(q);
   android.os.Environment.allFiles=true;
   demand(refused&&refusal.equals("PLAYER_ERR [E101, E130, E131]"),"missing permission not named: "+refusal);
   demand(android.util.Log.messages.stream().anyMatch(m->m.startsWith("Game in-place registration refused: All files access is off")),"missing permission not in the log");
   // 选择器树文档 id → 路径（规则照 Swap2-Native PathUtil）
   File primary=new File("/storage/emulated/0");
   demand("/storage/emulated/0/S2Arm/Games".equals(GameLibrary.inPlacePath("primary:S2Arm/Games",primary)),"primary tree path");
   demand("/storage/emulated/0".equals(GameLibrary.inPlacePath("primary:",primary)),"primary root path");
   demand("/storage/1234-ABCD/Games/x".equals(GameLibrary.inPlacePath("1234-ABCD:Games/x",primary)),"SD card tree path");
   demand("/storage/emulated/0/Download/g".equals(GameLibrary.inPlacePath("raw:/storage/emulated/0/Download/g",primary)),"raw path");
   demand("/storage/emulated/0/S2Arm/g".equals(GameLibrary.inPlacePath("primary:/storage/emulated/0/S2Arm/g",primary)),"whole path from the picker");
   demand(GameLibrary.inPlacePath("msf:123",primary)==null&&GameLibrary.inPlacePath("nocolon",primary)==null,"non-local ids give no path");
   System.out.println("PASS actual GameLibrary, LibraryActivity and GameInstall: "+checks+" checks");
  } finally {library.close();}
 }
}
''',
}

STUBS['org/s2arm/android/W2ImportProbe.java'] = r'''package org.s2arm.android;
import java.io.*; import java.nio.file.*; import java.util.concurrent.*;
public class W2ImportProbe {
 static java.util.Map<String,String> installedState(Path games) throws Exception {
  java.util.Map<String,String> state=new java.util.TreeMap<>();
  if(Files.exists(games)) try(java.util.stream.Stream<Path> paths=Files.walk(games)) {
   for(Path path:(Iterable<Path>)paths::iterator) {
    String name=games.relativize(path).toString();
    if(name.isEmpty()||name.equals(".session.lock"))continue;
    state.put(name,Files.isRegularFile(path)?GamePack.sha256(Files.readAllBytes(path)):"directory");
   }
  }
  return state;
 }
 public static void main(String[] args) throws Exception {
  int checks=0;String title="0100000000abcdef",pkg="org.s2arm.game.t"+title;
  for(String inbox:new String[]{"internal","external"}) for(int scenario=0;scenario<9;scenario++) {
   Path root=Paths.get(args[0],inbox+scenario),target=root.resolve(inbox+"/import/selected");ImportProbe.stage(target);
   String artifactPackage=pkg+".w2";
   android.content.Context.packageName=artifactPackage;android.content.Context.flags=2;DebugGate.enabled=true;
   if(scenario==1)android.content.Context.flags=0;
   if(scenario==2)DebugGate.enabled=false;
   if(scenario==3)artifactPackage="org.s2arm.game.t0100000000abcdee.w2";
   if(scenario==4)artifactPackage=pkg+".other";
   if(scenario==5)android.content.Context.packageName=pkg;
   if(scenario==6){artifactPackage=pkg;android.content.Context.packageName=pkg;android.content.Context.flags=0;DebugGate.enabled=false;}
   if(scenario==8) {
    GameInstall.install(root.resolve("internal/games").toFile(),GameInstall.directory(target.toFile()),null);
    android.content.Context.flags=0;
   }
   java.util.Map<String,String> before=installedState(root.resolve("internal/games"));
   Path artifact=target.resolve(GameInstall.ARTIFACT);
   String text=Files.readString(artifact),hash="0".repeat(64);
   String apk="\"apk\":{\"packageName\":\""+artifactPackage+"\",\"versionCode\":1,\"sha256\":\""+hash+"\",\"signingCertSha256\":\""+hash+"\",\"assetRoot\":\"game/modules\"},";
   Files.writeString(artifact,"{"+apk+text.substring(1));
   // scenario 7 在本线程直接调 importDirectory：不建 GameLibrary（构造时后台清扫持存储锁，与本线程取锁赛跑，偶发「game storage is busy」）
   BlockingQueue<String> q=new LinkedBlockingQueue<>();GameLibrary library=scenario==7?null:new GameLibrary(new android.content.Context(root.toFile()),q::add);
   try {
    if(scenario==7) {
     ImportProbe.refused=false;
     GameInstall.importDirectory(root.resolve("internal").toFile(),
      GameInstall.importDirectories(root.resolve("internal").toFile(),root.resolve("external").toFile()),target.toString(),null,
      new GameInstall.ImportListener() {
       public void installed(File source,GameInstall.Result result) { }
       public void refused(File source,Exception error) {ImportProbe.refused=true;}
      });
    } else {library.scanImports(target.toString());ImportProbe.done(q);}
    boolean accepted=scenario==0||scenario==6;
    Path game=root.resolve("internal/games/0100000000ABCDEF");
    if(accepted) {
     if(ImportProbe.refused||Files.exists(target)||!Files.isRegularFile(game.resolve("current.json")))throw new AssertionError("authorized import failed "+inbox+scenario+" "+q);
     if(!BootContract.open(game.toFile()).titleId.equals("0100000000ABCDEF"))throw new AssertionError("wrong routed title");
    } else {
     if(!ImportProbe.refused||!ImportProbe.retained(target))throw new AssertionError("unauthorized import accepted "+inbox+scenario);
     // The storage lease creates games/.session.lock; no installation-owned child may be written.
     if(!installedState(root.resolve("internal/games")).equals(before))throw new AssertionError("unauthorized artifact wrote installation state "+inbox+scenario);
    }
    checks++;
   } finally {if(library!=null)library.close();}
   try(GameStorage lease=GameStorage.acquire(root.resolve("internal").toFile(),"0100000000ABCDEF")) {checks++;}
  }
  System.out.println("PASS W2 explicit import: "+checks+" checks");
 }
}
'''

STUBS['org/s2arm/android/ReportProbe.java'] = r'''package org.s2arm.android;
import java.io.*; import java.nio.file.*; import java.util.*; import java.util.concurrent.*;
/** 导入结论回报口（GameLibrary.Report → LibraryActivity.relayReport → 电脑 deploy_game.read_report）：期望按协议手算。 */
public class ReportProbe {
 static int checks;
 static void demand(boolean yes,String message){checks++;if(!yes)throw new AssertionError(message);}
 static final class Sink implements GameLibrary.Report {
  final List<String> lines=Collections.synchronizedList(new ArrayList<>()); final CountDownLatch done=new CountDownLatch(1); int doneCalls;
  public void line(String text){lines.add(text);}
  public synchronized void done(){doneCalls++;done.countDown();}
  void await() throws InterruptedException {if(!done.await(10,TimeUnit.SECONDS))throw new AssertionError("report never finished: "+lines);}
 }
 public static void main(String[] args) throws Exception {
  Path root=Paths.get(args[0]); Path target=root.resolve("internal/import/selected"); ImportProbe.stage(target);
  GameLibrary library=new GameLibrary(new android.content.Context(root.toFile()),text -> {});
  try {
   // ① 直传导入：成功行与回执回到回报口，与 logcat 那行逐字相同；恰好收尾一次
   Sink ok=new Sink(); library.scanImports(target.toString(),ok); ok.await(); Thread.sleep(100);
   BootContract.Current now=BootContract.readCurrent(root.resolve("internal/games/0100000000ABCDEF").toFile());
   String receipt="Game import receipt: 0100000000ABCDEF contentRoot="+now.contentRoot+" artifactSha256="+now.artifactSha256+" from import/selected";
   demand(ok.lines.stream().anyMatch(l->l.startsWith("Game installed: ")&&l.endsWith(" from import/selected")),"installed line missing from report: "+ok.lines);
   demand(ok.lines.contains(receipt),"receipt missing from report: "+ok.lines);
   demand(android.util.Log.messages.contains(receipt),"receipt no longer logged as well");
   demand(ok.doneCalls==1,"done called "+ok.doneCalls+" times");
   // ② 原地登记被拒：拒绝行回到回报口，收尾一次
   Sink refused=new Sink(); library.registerInPlace(root.resolve("shared/missing").toFile(),refused); refused.await(); Thread.sleep(100);
   demand(refused.lines.stream().anyMatch(l->l.startsWith("Game in-place registration refused: ")),"in-place refusal missing from report: "+refused.lines);
   demand(refused.doneCalls==1,"in-place done called "+refused.doneCalls+" times");
   // ③ 没有回报口（玩家在手机上自己点导入）：照旧只进 logcat，不抛
   library.scanImports(target.toString()); Thread.sleep(300);
  } finally {library.close();}
  // ④ relayReport：「S 文本」逐行原样写出、DONE 收尾后返回
  BlockingQueue<String> q=new LinkedBlockingQueue<>(List.of("S a","S Game import progress: 512 / 1024 MiB","DONE"));
  ByteArrayOutputStream wire=new ByteArrayOutputStream(); LibraryActivity.relayReport(q,wire);
  demand(wire.toString("UTF-8").equals("S a\nS Game import progress: 512 / 1024 MiB\nDONE\n"),"wire bytes: "+wire);
  // ⑤ 对端断开（写抛 IOException）：不再写，但照样消费到 DONE 才返回（导入本身照常做完、队列不积压）
  BlockingQueue<String> q2=new LinkedBlockingQueue<>(List.of("S x","S y","DONE","S after"));
  int[] writes={0}; OutputStream broken=new OutputStream(){public void write(int b) throws IOException {writes[0]++;throw new IOException("peer gone");}
   public void write(byte[] b,int o,int n) throws IOException {writes[0]++;throw new IOException("peer gone");}};
  LibraryActivity.relayReport(q2,broken);
  demand(writes[0]==1,"kept writing after the peer was gone: "+writes[0]);
  demand(q2.size()==1&&"S after".equals(q2.peek()),"did not stop exactly at DONE: "+q2);
  System.out.println("PASS import report: "+checks+" checks");
 }
}
'''


STUBS['org/s2arm/android/NotificationLaunchProbe.java'] = r'''package org.s2arm.android;

import android.app.Activity;
import android.os.Bundle;
import java.nio.file.Path;

public final class NotificationLaunchProbe {
    private static final String PERMISSION = "android.permission.POST_NOTIFICATIONS";
    private static final String TITLE = "fixture-game";

    private static void check(boolean condition, String problem) {
        if (!condition) throw new AssertionError(problem);
    }

    private static LibraryActivity open(Path root, int result, Bundle state) {
        Activity.testRoot = root.toFile();
        LibraryActivity activity = new LibraryActivity();
        activity.permissionResult = result;
        activity.onCreate(state);
        return activity;
    }

    private static void launched(LibraryActivity activity) {
        check(activity.started.size() == 1
                && TITLE.equals(activity.started.get(0).getStringExtra("fixture.title")), "launch the requested game once");
    }

    public static void main(String[] args) {
        try {
            verify(Path.of(args[0]));
        } catch (AssertionError failure) {
            failure.printStackTrace();
            System.exit(1);
        }
    }

    private static void verify(Path root) {
        LibraryActivity denied = open(root.resolve("denied"), -1, null);
        check(denied.requests == 0, "opening the library must not request permission");
        LibraryShelf.listener.play(TITLE);
        check(denied.requests == 1 && denied.started.isEmpty()
                && java.util.Arrays.equals(denied.requestedPermissions, new String[]{PERMISSION}),
                "first player launch must ask for notifications before starting");
        LibraryShelf.listener.play(TITLE);
        check(denied.requests == 1 && denied.started.isEmpty(), "repeated taps must wait for the same permission result");

        int request = denied.requestCode;
        Bundle saved = new Bundle();
        denied.onSaveInstanceState(saved);
        denied.onDestroy();
        LibraryActivity restored = open(root.resolve("denied"), -1, saved);
        restored.onRequestPermissionsResult(request + 1, new String[]{PERMISSION}, new int[]{-1});
        check(restored.started.isEmpty(), "unrelated permission callback must not start the game");
        restored.onRequestPermissionsResult(request, new String[]{PERMISSION}, new int[]{-1});
        launched(restored);
        restored.onRequestPermissionsResult(request, new String[]{PERMISSION}, new int[]{-1});
        launched(restored);
        restored.onDestroy();

        LibraryActivity next = open(root.resolve("denied"), -1, null);
        LibraryShelf.listener.play(TITLE);
        check(next.requests == 0, "denial must be remembered across library instances");
        launched(next);
        next.onDestroy();

        LibraryActivity granted = open(root.resolve("grant"), -1, null);
        LibraryShelf.listener.play(TITLE);
        granted.permissionResult = 0;
        granted.onRequestPermissionsResult(granted.requestCode, new String[]{PERMISSION}, new int[]{0});
        check(granted.requests == 1, "first grant follows one permission request");
        launched(granted);
        granted.onDestroy();

        LibraryActivity alreadyGranted = open(root.resolve("already-granted"), 0, null);
        LibraryShelf.listener.play(TITLE);
        check(alreadyGranted.requests == 0, "existing permission must not interrupt launch");
        launched(alreadyGranted);
        alreadyGranted.onDestroy();
        System.out.println("PASS notification permission: ask once, grant/deny, recreation and existing grant");
    }
}
'''

class GameLibraryImportTest(unittest.TestCase):
    def run_contract(self, automatic_scan=False, missing_receipt=False, missing_fingerprint=False, w2=False, bypass_admission=False, preferences_not_published=False, library_as_status=False, probe=None, report_dropped=False):
        with tempfile.TemporaryDirectory(prefix='s2a-library-import-') as temporary:
            base = Path(temporary)
            sources = []
            for relative, content in STUBS.items():
                if preferences_not_published and relative == 'android/content/Context.java':
                    before = 'public void apply(){values.keySet().removeAll(removed);values.putAll(staged);}'
                    self.assertEqual(content.count(before), 1)
                    content = content.replace(before, 'public void apply(){}')
                path = base / 'src' / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(textwrap.dedent(content), encoding='utf-8')
                sources.append(str(path))
            library = GAME_LIBRARY
            if automatic_scan:
                # Effective negative control: restore untargeted queue traversal in a copy.
                original = 'void scanImports() { scanImports(null); }'
                replacement = ('void scanImports() { for (File inbox : importDirs) { '
                               'File[] targets = inbox.listFiles(); if (targets != null) '
                               'for (File target : targets) scanImports(target.getAbsolutePath()); } }')
                text = GAME_LIBRARY.read_text(encoding='utf-8')
                self.assertEqual(text.count(original), 1)
                library = base / 'GameLibrary.java'
                library.write_text(text.replace(original, replacement), encoding='utf-8')
            if missing_receipt:
                # Effective merge regression: retaining only the old callback loses main's receipt.
                text = GAME_LIBRARY.read_text(encoding='utf-8')
                start = text.index('                            // Preserve the deployment receipt')
                end = text.index('                        }\n                        @Override public void refused', start)
                library = base / 'GameLibrary.java'
                library.write_text(text[:start] + text[end:], encoding='utf-8')
            if library_as_status:
                # Effective negative control: send the library listing to the screen again (pre-fix behaviour: the old
                # status() helper logged the line and showed it). The log line stays: it is the probe's "import finished"
                # signal, so dropping it would time out before the status-line check this control exists for.
                text = GAME_LIBRARY.read_text(encoding='utf-8')
                original = 'Log.i("S2Arm", describe());'
                self.assertEqual(text.count(original), 1)
                library = base / 'GameLibrary.java'
                # 先上状态行、再打日志：探针等的正是这行日志，反过来就成了竞争——探针抢在清单盖住拒绝原因之前核对、第一条断言侥幸过，
                #   清单晚到再撞上「下次回到页面要收起」那条，红在别处（门禁 12-11 main 96870f3e4 先红后绿）。测试替身的 runOnUiThread 同步执行
                library.write_text(text.replace(original, '{ String listing = describe(); listener.onStatus(listing); tell(listing); }'), encoding='utf-8')
            if report_dropped:
                # Effective negative control: conclusions go only to logcat again (pre-fix behaviour).
                text = GAME_LIBRARY.read_text(encoding='utf-8')
                original = 'if (r != null) r.line(text);'
                self.assertEqual(text.count(original), 1)
                library = base / 'GameLibrary.java'
                library.write_text(text.replace(original, ''), encoding='utf-8')
            if missing_fingerprint:
                install = JAVA / 'org/s2arm/android/GameInstall.java'
                text = install.read_text(encoding='utf-8')
                original = 'fingerprint, managed);'
                self.assertEqual(text.count(original), 1)
                mutant = base / 'GameInstall.java'
                mutant.write_text(text.replace(original, 'null, managed);'), encoding='utf-8')
                sources.append(str(mutant))
            if bypass_admission:
                install = JAVA / 'org/s2arm/android/GameInstall.java'
                text = install.read_text(encoding='utf-8')
                original = 'sourceCheck.checked(directory(dir))'
                self.assertEqual(text.count(original), 1)
                mutant = base / 'GameInstall.java'
                mutant.write_text(text.replace(original, 'directory(dir)'), encoding='utf-8')
                sources.append(str(mutant))
            compiled = subprocess.run(
                ['javac', '-encoding', 'UTF-8', '-d', str(base / 'classes'), '-sourcepath', str(JAVA),
                 str(library), str(LIBRARY_ACTIVITY), str(ROOT / 'tests/GameInstallTest.java'), *sources],
                capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            return subprocess.run(
                ['java', '-Djava.io.tmpdir=' + str(base), '-cp', str(base / 'classes'),
                 probe or ('org.s2arm.android.W2ImportProbe' if w2 else 'org.s2arm.android.ImportProbe'), str(base / 'data')],
                capture_output=True, text=True, timeout=PROBE_HANG_GUARD)

    def test_player_launch_requests_notification_permission_once(self):
        result = self.run_contract(probe='org.s2arm.android.NotificationLaunchProbe')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('PASS notification permission:', result.stdout)

    def test_import_report_reaches_the_connection(self):
        # 导入结论走回报口回给电脑（不靠 logcat）：成功 / 回执 / 原地拒绝 / relayReport 线上字节 / 对端断开都按协议
        result = self.run_contract(probe='org.s2arm.android.ReportProbe')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('PASS import report:', result.stdout)

    def test_import_report_dropped_negative_control(self):
        # 负对照：结论只进 logcat、不回报口（修前的样子）→ ReportProbe 必红在「installed line missing from report」
        result = self.run_contract(probe='org.s2arm.android.ReportProbe', report_dropped=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('installed line missing from report', result.stderr)

    def test_preference_apply_negative_control(self):
        result = self.run_contract(preferences_not_published=True)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('saved FPS preference did not populate checkbox', result.stderr)

    def test_bypassed_w2_admission_negative_control(self):
        result = self.run_contract(w2=True, bypass_admission=True)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('unauthorized import accepted internal1', result.stderr)

    def test_w2_admission_before_install_writes(self):
        result = self.run_contract(w2=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('PASS W2 explicit import: 36 checks', result.stdout)

    def test_only_explicit_absolute_target_is_consumed(self):
        result = self.run_contract()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('PASS actual GameLibrary, LibraryActivity and GameInstall: 51 checks', result.stdout)

    def test_library_listing_as_status_negative_control(self):
        result = self.run_contract(library_as_status=True)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('import refusal replaced on the status line', result.stderr)

    def test_missing_fingerprint_negative_control(self):
        result = self.run_contract(missing_fingerprint=True)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('explicit import lost the published fingerprint binding', result.stderr)

    def test_missing_receipt_negative_control(self):
        result = self.run_contract(missing_receipt=True)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('successful import lost the active identity receipt', result.stderr)

    def test_automatic_scan_negative_control(self):
        result = self.run_contract(automatic_scan=True)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('untargeted resume consumed a package', result.stderr)

if __name__ == '__main__':
    unittest.main(verbosity=2)
