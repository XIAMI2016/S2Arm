#!/usr/bin/env python3
"""Method-boundary regression, not an Android lifecycle simulator.
Extracts the actual production stop/intent/callback methods unchanged.
The controlled task queue records the 10-second fallback; native stop only records admission.
Expected ordering follows ae9a79bb5 (merged by #907): keep Surface alive for native teardown.
Normal-stop expectations follow a9de257f1: normal completion may clear attempt state, destruction must not.
Session marker (#528 item 15, LastSession): a clean end writes "end" before native teardown (the native graceful
shutdown deletes it at its last step); runtime error stops, destruction and host-zero stops leave it alone; only a
live game session writes fg / bg. MainActivity must keep handing native its files dir (configureGpuDriver).
Only stop/finish control intents are in scope; launch selection is deliberately rejected by the fixture.
Android task scheduling, WSI revoke and real native shutdown require device validation.
"""
import argparse
from pathlib import Path
import subprocess
import shutil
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
import org.s2arm.android.BackExitGuard;
class ParentActivity {
    boolean finishing;
    android.content.Intent baseIntent = new android.content.Intent();
    static List<String> events = new ArrayList<>();
    void finishAndRemoveTask() { finishing = true; events.add("task_finishing"); }
    void finish() { finishing = true; events.add("activity_finish"); }
    android.content.Intent getIntent() { return baseIntent; }
    protected void onNewIntent(android.content.Intent intent) { }
    protected void onDestroy() { }
}
class android {
    static class os {
        static class Bundle extends HashMap<String,Object> { }
        static class Looper { static Looper getMainLooper() { return new Looper(); } }
        static class SystemClock {
            static long nowMs = 1000L;
            static long elapsedRealtime() { return nowMs; }
        }
        static class Process {
            static int myPid() { return 42; }
            static void killProcess(int pid) { ParentActivity.events.add("process_kill"); }
        }
        static class Handler {
            Handler(Looper looper) { }
            void postDelayed(Runnable action, long delay) {
                ExitOrderFixture.check(delay == 10000, "fallback must wait ten seconds");
                ExitOrderFixture.deferred.add(action); ParentActivity.events.add("fallback_queued");
            }
            void removeCallbacks(Runnable action) { }
        }
    }
    static class view { static class View { static final int VISIBLE=0; } }
    static class content {
        static class Intent {
            final Map<String,Object> extras = new HashMap<>();
            Intent put(String key, Object value) { extras.put(key,value); return this; }
            boolean hasExtra(String key) { return extras.containsKey(key); }
            boolean getBooleanExtra(String key, boolean fallback) {
                return extras.containsKey(key) ? (Boolean)extras.get(key) : fallback;
            }
            int getIntExtra(String key, int fallback) {
                return extras.containsKey(key) ? (Integer)extras.get(key) : fallback;
            }
            String getStringExtra(String key) { return (String)extras.get(key); }
            android.os.Bundle getExtras() {
                android.os.Bundle bundle = new android.os.Bundle(); bundle.putAll(extras); return bundle;
            }
            void removeExtra(String key) { extras.remove(key); }
        }
    }
    static class widget {
        static class Toast {
            static final int LENGTH_SHORT=0, LENGTH_LONG=1;
            static int shown, cancelled;
            static Toast makeText(Object activity,String text,int duration) { return new Toast(); }
            static Toast makeText(Object activity,int resId,int duration) { return new Toast(); }
            void show() { ++shown; }
            void cancel() { ++cancelled; }
        }
    }
}
public class ExitOrderFixture extends ParentActivity {
    static class R { static class string { static final int game_back_confirm = 1; } }
    static ExitOrderFixture current;
    static List<Runnable> deferred = new ArrayList<>();
    boolean runtimeLoaded=true;
    int coldVulkanChoice;
    static final String VULKAN_DIRECT_EXTRA="vulkan";
    static final String MIRROR_EXTRA="s2arm.mirror";
    static final Set<String> CONTROL_EXTRAS=Set.of("s2arm.finish", DebugEnvironment.EXTRA, GameActivity.ICON_RESUME_EXTRA);
    static class BuildConfig { static final boolean DEBUG=true; }
    static class DebugEnvironment { static final String EXTRA="s2arm.debug_env"; }
    // 调试入口两道门（DebugGate.java）：生产 onCreate / onNewIntent 第一步剥调试参数。本夹具测方法边界，按「门开着」桩成不剥
    static class DebugGate { static int scrub(android.content.Intent intent) { return 0; } }
    static class DebugStopForward { static boolean forwardStop(Object context, android.content.Intent intent) { return false; } }   // 调试收局转发：本夹具不测它，按「没转」桩
    Object gameBackCallback;
    BackExitGuard backExitGuard = new BackExitGuard();
    android.widget.Toast backExitToast;
    Surface surface=new Surface(), panel=new Surface();
    Probe lifecycleProbe=new Probe(); Runnable lifecycleSample=() -> {};
    Runnable playtimeTick=() -> {};   // 游玩时间 10 秒落盘（stopGame 先停它再落盘）
    FrameRate frameRate=new FrameRate(); Keyboard hostKeyboard=new Keyboard(); Keyboard legacyTextInput=new Keyboard();   // #1611 onPause 新加 legacyTextInput.pause()（11-06 main 安卓钩子红，合入运维线补桩）
    GameAudioFocus gameAudioFocus=null;   // #1658 onPause/onResume 新加 gameAudioFocus.pause()/resume()（11-07 main 安卓钩子红，合入运维线补桩）
    android.os.Handler saveAtomicProbe=new android.os.Handler(android.os.Looper.getMainLooper());
    Runnable saveAtomicSample=() -> {};   // 存档原子提交判定：onStop 前 removeCallbacks（#473 补桩）
    DguardNotice dguardNotice=null;       // #473 onDestroy 新加 dguardNotice.pause()（安全网提示桩）
    Library library=new Library();
    static class Surface { void setKeepScreenOn(boolean value) { } void setVisibility(int value) { } }
    static class Probe { void removeCallbacks(Runnable r) { } }
    static class FrameRate { void setResumed(boolean value) { } }
    static class Keyboard { void pause() { } }
    static class GameAudioFocus { void pause() { } void resume() { } }
    static class DguardNotice { void pause() { } void resume() { } void show(String d) { } }
    static class GameSessionService {
        static boolean ended;
        static void end() { ended = true; }
    }
    static class Library { void close() { events.add("library_close"); } }
    static class Build { static class VERSION { static final int SDK_INT=33; } }
    static class Dispatcher { void unregisterOnBackInvokedCallback(Object cb) { } }
    Dispatcher getOnBackInvokedDispatcher() { return new Dispatcher(); }
    static class GameResume {
        static final String EXTRA="resume";
        static void clear(Object directory) throws java.io.IOException { }
    }
    static class RuntimeLibrary {
        static final String EXTRA="runtime";
        static boolean isLaunch(Set<String> keys,Set<String> control) {
            if (!control.containsAll(keys)) throw new AssertionError("fixture only supports control intents");
            return false;
        }
    }
    static class Loaded {
        boolean selectedBy(String requested) { throw new AssertionError("not a launch fixture"); }
        String line() { return "fixture"; }
    }
    Object getCacheDir() { return null; }
    void gameLifecycle(String state) { }
    void maybeExportShaderCache(String reason) { }
    String requestedRuntime(android.content.Intent intent) { return null; }
    void consoleModeFromIntent(android.content.Intent intent,boolean cold) { }
    int vulkanChoice(android.content.Intent intent,int fallback) { return fallback; }
    void updateFrameRate(android.content.Intent intent) { }
    boolean gameMode=true, gameStopping;
    long host=7;
    Session gameSession;
    TouchPad touchPad=new TouchPad();
    Text status=new Text();
    InputManager inputManager=new InputManager();
    static class Spec { String sessionId="fixture"; }
    static class Session { Spec spec=new Spec(); void stop() { events.add("session_stop"); } }
    static class TouchPad { void setGameTouchEnabled(boolean enabled) { } boolean editing() { return false; } }
    void endTouchEdit() { }
    void loadTouchLayout() { }
    static class Text { String text=""; void setTextColor(int color) { } void setText(String value) { text=value; } }
    static class InputManager { void unregisterInputDeviceListener(Object listener) { } }
    static class Log { static void e(String tag,String text,Throwable error) { } static void e(String tag,String text) { } static void i(String tag,String text) { } }
    static class NativeBridge {
        static Loaded loaded() { return new Loaded(); }
        static int stops,destroys,debugRequests;
        static boolean lastNormal;
        static void stopGame(long host,String why,boolean normal) {
            lastNormal=normal;
            check(GameSessionService.ended, "end the game service before native teardown");
            check(!current.finishing, "native teardown must start before task finish");
            ++stops; events.add("native_stop_admitted");
        }
        static void flushPlaytime() { check(stops==0, "playtime must flush before native teardown starts"); }   // 游玩时间收局前落盘：原生收尾以 _exit 结束进程
        static void destroy(long host) { ++destroys; }
        static void clearStopListener(Object listener) { }
        static void setReleaseStall(long host,int ms) { }
        static void setStopStall(long host,int ms) { }
        static void debugRequestStop(int reason,String why) { ++debugRequests; }
        static String stopReason(int reason) { return "stop"; }
    }
    void updateTouchPad() { }
    static class LastSession {
        static final int NONE=0, FOREGROUND=1, BACKGROUND=2, ENDING=3;
        static boolean cleanStop(int reason) { return reason == 0; }   // as LastSession.cleanStop (LastSessionTest)
    }
    // onSessionStop 把认得出的停局原因换成玩家文案（PlayerError.stopText，vk_api_floor_test.sh 核原因短语）；本夹具测收局次序，桩成认不出
    static class PlayerError { static String stopText(Object context,String detail) { return null; } }
    void showFailure(String player,String debug) { }   // 认得出的停局原因上加载页（showFailure）；本夹具认不出，不会走到
    void sessionMark(int state) { events.add("mark_"+state); }
    void requestOrientation(android.content.Intent intent) { }
    // EXACT_METHODS
    static ExitOrderFixture fresh() {
        GameSessionService.ended = false;
        events.clear(); deferred.clear(); NativeBridge.stops=NativeBridge.destroys=NativeBridge.debugRequests=0;
        android.widget.Toast.shown=android.widget.Toast.cancelled=0;
        android.os.SystemClock.nowMs=1000L;
        return current=new ExitOrderFixture();
    }
    static void check(boolean value,String message) {
        if (!value) throw new AssertionError(message+"; events="+events);
    }
    public static void main(String[] args) {
        ExitOrderFixture cold=fresh();
        cold.baseIntent.put("s2arm.finish",true);
        // Actual onCreate calls this same method after host creation, before queued game admission.
        cold.requestDebugLifecycle(cold.getIntent());
        check(events.equals(List.of("mark_3","native_stop_admitted","fallback_queued")),
            "cold finish must mark the session end, then admit native exit before scheduling fallback");
        check(!cold.getIntent().hasExtra("s2arm.finish"),"cold finish extra must be consumed");
        check(cold.gameStopping && cold.host==7 && NativeBridge.lastNormal,"stop must latch admission without freeing host");

        ExitOrderFixture live=fresh(); live.gameSession=new Session();
        android.content.Intent command=new android.content.Intent().put("s2arm.finish",true);
        live.onNewIntent(command);
        check(events.equals(List.of("mark_3","session_stop","native_stop_admitted","fallback_queued")),
            "live intent must mark the session end, fence session then admit native exit without detaching");
        check(!command.hasExtra("s2arm.finish"),"incoming terminal extra must be consumed");
        live.onNewIntent(new android.content.Intent().put("s2arm.finish",true));
        check(NativeBridge.stops==1 && deferred.size()==1 && NativeBridge.lastNormal, "duplicate command must not re-admit or schedule twice");
        check(!live.finishing, "fallback must not run synchronously");
        deferred.remove(0).run();
        check(live.finishing && events.get(events.size()-1).equals("task_finishing"), "fallback must finish task");
        live.onDestroy(); // Explicit later callback; no assumption that Android invokes it synchronously.
        check(NativeBridge.stops==1 && NativeBridge.destroys==0 && live.host==0 && NativeBridge.lastNormal,
            "later destroy/duplicate command must not repeat cleanup or free native owner");

        ExitOrderFixture envChange=fresh(); envChange.gameSession=new Session();
        envChange.onNewIntent(new android.content.Intent().put(DebugEnvironment.EXTRA,"S2A_TEST=secret"));
        check(envChange.status.text.equals("Debug environment requires a fresh process"),
            "live environment change must be refused without echoing values");
        check(envChange.host==7 && !envChange.gameStopping && events.isEmpty(),
            "refused environment change must not replace or retire the running identity");

        ExitOrderFixture hostStop=fresh(); hostStop.gameSession=new Session();
        hostStop.onSessionStop(3,"fixture");
        check(events.equals(List.of("session_stop","native_stop_admitted","fallback_queued")),
            "HostApi error stop must use the same native-first ordering and keep the session marker");
        check(NativeBridge.lastNormal, "game stop callback is a normal session end");
        ExitOrderFixture hostExit=fresh(); hostExit.gameSession=new Session();
        hostExit.onSessionStop(0,"");
        check(events.equals(List.of("mark_3","session_stop","native_stop_admitted","fallback_queued")) && NativeBridge.lastNormal,
            "the game asking to exit is a clean end: marker set to end before native teardown");
        for (int reason : new int[]{1,2}) {
            ExitOrderFixture errorStop=fresh(); errorStop.gameSession=new Session();
            errorStop.onSessionStop(reason,"");
            check(events.stream().noneMatch(e -> e.startsWith("mark_")), "runtime error stop "+reason+" must keep the session marker");
        }
        ExitOrderFixture noHostClean=fresh(); noHostClean.host=0;
        noHostClean.stopGame("no host", true);
        check(events.stream().noneMatch(e -> e.startsWith("mark_")), "without a native host there is no marker and no native shutdown to confirm end");

        ExitOrderFixture absentHost=fresh(); absentHost.host=0;
        absentHost.stopGame("no host", false);
        check(events.equals(List.of("fallback_queued")) && NativeBridge.stops==0,
            "no native owner must still schedule fallback");
        deferred.remove(0).run();
        check(absentHost.finishing, "host-zero fallback completes task");

        ExitOrderFixture destroyed=fresh(); destroyed.gameSession=new Session();
        destroyed.onDestroy();
        check(events.equals(List.of("session_stop","native_stop_admitted","fallback_queued","library_close"))
                && destroyed.host==0 && NativeBridge.destroys==0 && !NativeBridge.lastNormal, "destroy admits native stop before closing library");
        ExitOrderFixture game=fresh(); game=new GameActivity(); current=game; game.host=0;
        game.stopGame("no host game", false);
        check(events.equals(List.of("process_kill","fallback_queued")), "host-zero game process requests termination");

        ExitOrderFixture resume=fresh(); resume.gameSession=new Session();
        resume.onNewIntent(new android.content.Intent().put(GameActivity.ICON_RESUME_EXTRA,true));
        check(events.isEmpty() && NativeBridge.stops==0 && !resume.gameStopping,
            "icon resume control intent must keep the session untouched (#1474: not a launch)");
        ExitOrderFixture diagnostic=fresh(); diagnostic.gameMode=false;
        diagnostic.requestDebugLifecycle(new android.content.Intent().put("s2arm.finish",true));
        check(events.equals(List.of("activity_finish")) && NativeBridge.stops==0,
            "diagnostic finish path must remain an Activity finish");
        ExitOrderFixture marking=fresh();
        marking.markSession(true); marking.markSession(false);
        check(events.equals(List.of("mark_1","mark_2")), "a live game session marks fg on resume and bg on pause");
        ExitOrderFixture stoppingMark=fresh(); stoppingMark.gameStopping=true; stoppingMark.markSession(false);
        check(events.isEmpty(), "a stopping session must not rewrite the marker");
        ExitOrderFixture noHostMark=fresh(); noHostMark.host=0; noHostMark.markSession(true);
        check(events.isEmpty(), "no native host means no session to mark");
        ExitOrderFixture noRuntimeMark=fresh(); noRuntimeMark.runtimeLoaded=false; noRuntimeMark.markSession(true);
        check(events.isEmpty(), "a rejected runtime has no session to mark");
        ExitOrderFixture diagnosticMark=fresh(); diagnosticMark.gameMode=false; diagnosticMark.markSession(true);
        check(events.isEmpty(), "the diagnostic app never marks a game session");

        // 游戏内返回键防误触：2 秒内连按两次才收局；首次/超时只弹 Toast；收局中忽略
        ExitOrderFixture back=fresh(); back.gameSession=new Session();
        android.os.SystemClock.nowMs=1000L;
        back.onGameBack();
        check(NativeBridge.stops==0 && !back.gameStopping && events.isEmpty() && android.widget.Toast.shown==1,
            "first back press must show toast without stopping game");
        android.os.SystemClock.nowMs=1000L + BackExitGuard.WINDOW_MS + 1L;
        back.onGameBack();
        check(NativeBridge.stops==0 && !back.gameStopping && events.isEmpty()
                && android.widget.Toast.shown==2 && android.widget.Toast.cancelled==1,
            "back press after confirm window must re-arm and show toast without stopping game");
        android.os.SystemClock.nowMs=1000L + BackExitGuard.WINDOW_MS + 1001L;
        back.onGameBack();
        check(NativeBridge.stops==1 && back.gameStopping && NativeBridge.lastNormal
                && android.widget.Toast.cancelled==2
                && events.equals(List.of("mark_3","session_stop","native_stop_admitted","fallback_queued")),
            "second back press within window must cancel toast and stop game cleanly");
        int toastBefore=android.widget.Toast.shown;
        back.onGameBack();
        check(NativeBridge.stops==1 && android.widget.Toast.shown==toastBefore,
            "back press while already stopping must be ignored");

        System.out.println("PASS: double-back exit guard: first/expired back shows toast only, second within window stops cleanly, ignored while stopping");
        System.out.println("PASS: session marker: clean ends write end before native teardown, error/destroy/host-zero stops leave it, only live sessions write fg/bg");
        System.out.println("PASS: cold/live/callback native-first ordering and ten-second fallback, consumed control, deferred destroy idempotence, host-zero and diagnostic paths");
        System.out.println("BOUNDARY: actual source methods, fake Android task/native boundaries; no Android scheduling or GPU/cleanup proof");
    }
}
class GameActivity extends ExitOrderFixture { static final String TITLE_EXTRA="title"; static final String ICON_RESUME_EXTRA="s2arm.icon_resume"; static final String SWITCH_EXTRA="org.s2arm.android.SWITCH_GAME"; }
'''


# Exercise the production service callbacks with independently scheduled start delivery.
# The SDK-facing notification and Binder calls are replaced by recorded boundary events.
SERVICE_FIXTURE = r'''
class ServiceFixture {
    static final int STOP_FOREGROUND_REMOVE=1, START_NOT_STICKY=2;
    static final int NOTIFICATION=1;
    static class ServiceInfo { static final int FOREGROUND_SERVICE_TYPE_SPECIAL_USE=0x40000000; }
    static class Build { static class VERSION { static int SDK_INT=34; } }
    static class Log { static void w(String tag, String message, Throwable e) {} }
    static class Intent { Intent(Context c, Class<?> service) {} }
    static class Context {
        int requests;
        void startForegroundService(Intent ignored) { requests++; }
    }
    int promotions, legacyPromotions, removals, stops;
    boolean denied;
    Object notification() { return new Object(); }
    void startForeground(int id, Object notice, int type) {
        if (denied) throw new SecurityException();
        if (Build.VERSION.SDK_INT < 34) throw new NoSuchFieldError("FOREGROUND_SERVICE_TYPE_SPECIAL_USE before API 34");
        promotions++;
    }
    void startForeground(int id, Object notice) {   // API 30–33: type from the manifest
        if (denied) throw new SecurityException();
        legacyPromotions++;
    }
    void stopForeground(int mode) { removals++; }
    void stopSelf() { stops++; }
    public void onDestroy() {}
}
class GameSessionService extends ServiceFixture {
    private static boolean playing;
    private static GameSessionService active;
    // SERVICE_METHODS
    static void check(boolean ok, String detail) { if (!ok) throw new AssertionError(detail); }
    public static void main(String[] args) {
        Context context = new Context();
        GameSessionService service = new GameSessionService();
        begin(context);
        begin(context);
        check(context.requests == 1, "one promotion request per game");
        check(service.onStartCommand(null, 0, 1) == START_NOT_STICKY, "no session restart on kill");
        check(service.promotions == 1 && service.stops == 0, "retain service while game is active");
        end();
        end();
        check(service.removals == 1 && service.stops == 1, "remove notification and stop only once");
        begin(context);
        end();
        GameSessionService late = new GameSessionService();
        late.onStartCommand(null, 0, 2);
        check(late.promotions == 1 && late.removals == 1 && late.stops == 1, "retire late promotion");
        begin(context);
        GameSessionService denied = new GameSessionService();
        denied.denied = true;
        denied.onStartCommand(null, 0, 3);
        check(denied.stops == 1 && denied.promotions == 0, "stop rejected service");
        begin(context);
        check(context.requests == 4, "next game may retry after a rejected promotion");
        end();
        // API 30–33: two-argument promotion; API 34+ keeps the specialUse call
        Build.VERSION.SDK_INT = 33;
        begin(context);
        GameSessionService old = new GameSessionService();
        old.onStartCommand(null, 0, 4);
        check(old.legacyPromotions == 1 && old.promotions == 0 && old.stops == 0, "API 33 promotes with the two-argument call");
        end();
        Build.VERSION.SDK_INT = 34;
        begin(context);
        GameSessionService current = new GameSessionService();
        current.onStartCommand(null, 0, 5);
        check(current.promotions == 1 && current.legacyPromotions == 0, "API 34 promotes with the specialUse type");
        end();
        System.out.println("PASS: service lifetime, duplicate start/stop, late delivery, rejected promotion, API 33 / 34 promotion");
    }
}
'''


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--source',type=Path,default=Path(__file__).resolve().parents[1]/'app/src/main/java/org/s2arm/android/MainActivity.java')
    p.add_argument('--out',type=Path)
    p.add_argument('--javac',default=shutil.which('javac') or 'javac')
    p.add_argument('--java',default=shutil.which('java') or 'java')
    a=p.parse_args()
    signatures=['private void stopGame(String why, boolean normal)',
        'private void stopGame(String why, boolean normal, boolean cleanEnd)',
        'private void markSession(boolean foreground)',
        'private void requestDebugLifecycle(android.content.Intent intent)',
        'protected void onNewIntent(android.content.Intent intent)',
        'public void onSessionStop(int reason, String detail)',
        'protected void onDestroy()',
        'private void onGameBack()']
    actual=a.source.read_text()
    # 会话标记（#528 第 15 项）：原生收尾删 end 用的 files 目录只从这次调用来（lifecycle_android.c）；删掉或换参数，每次正常退局库页都会误报
    if actual.count('NativeBridge.configureGpuDriver(getFilesDir().getAbsolutePath(),') != 1:
        raise SystemExit('MainActivity must hand native its files dir via configureGpuDriver(getFilesDir()...) exactly once (session marker end cleanup)')
    # #2920：手柄来源的返回键在 dispatchKeyEvent 里截下（吞掉或当 B），不落到 super 变成「返回」进退出确认
    dispatch=method(actual,'public boolean dispatchKeyEvent(KeyEvent event)')
    if 'case KeyEvent.KEYCODE_BACK:' not in dispatch or 'BackExitGuard.padBackBit(' not in dispatch:
        raise SystemExit('dispatchKeyEvent must intercept controller KEYCODE_BACK via BackExitGuard.padBackBit (gamepad B must not exit the game)')
    methods='\n'.join(method(actual,s) for s in signatures)
    with tempfile.TemporaryDirectory(prefix='s2a-exit-order-') as temp:
        return run(a, methods, a.out or Path(temp))


def run(a, methods, out):
    a.out = out
    a.out.mkdir(parents=True,exist_ok=True)
    harness=a.out/'ExitOrderFixture.java'
    harness.write_text(SCAFFOLD.replace('// EXACT_METHODS',methods))
    source = a.source.with_name('GameSessionService.java').read_text()
    signatures = ['static void begin(', 'static void end()', 'private void finishSession()',
                  'public int onStartCommand(', 'public void onDestroy()']
    callbacks = '\n'.join(method(source, signature) for signature in signatures)
    service = a.out/'ServiceFixture.java'
    service.write_text(SERVICE_FIXTURE.replace('// SERVICE_METHODS', callbacks))
    guard = a.source.parent/'BackExitGuard.java'
    subprocess.run([a.javac,'-d',str(a.out),str(guard),str(harness),str(service)],check=True)
    subprocess.run([a.java,'-cp',str(a.out),'GameSessionService'],check=True)
    return subprocess.run([a.java,'-cp',str(a.out),'ExitOrderFixture']).returncode


if __name__=='__main__':
    raise SystemExit(main())
