package org.s2arm.android;

import android.os.Build;
import android.os.Handler;
import android.view.Surface;
import java.lang.reflect.Constructor;
import java.lang.reflect.Method;

/** 接线后的红绿：真实 SystemTuning 轮询驱动投票与省电 cap（Android 边界全部由桩替代）。 */
public final class SystemTuningTest {
    private static void check(boolean value, String what) { if (!value) throw new AssertionError(what); }
    public static void main(String[] args) throws Exception {
        Class<?> type;
        try { type = Class.forName("org.s2arm.android.SystemTuning"); }
        catch (ClassNotFoundException absent) { throw new AssertionError("system tuning poller is missing", absent); }
        Constructor<?> ctor = type.getDeclaredConstructor(android.content.Context.class, Handler.class);
        ctor.setAccessible(true);
        Method attach = type.getDeclaredMethod("attach", Surface.class), start = type.getDeclaredMethod("start"),
            stop = type.getDeclaredMethod("stop"), detach = type.getDeclaredMethod("detach");
        attach.setAccessible(true); start.setAccessible(true); stop.setAccessible(true); detach.setAccessible(true);

        Build.VERSION.SDK_INT = 34;   // API 31+：GameManager 可用（现行路径）；API 30 见文末
        long[] now = {1_000_000_000L}; final long HOLD = 5_000_000_000L;
        java.lang.reflect.Field clock = Class.forName("org.s2arm.android.FrameRateVote").getDeclaredField("clock");
        clock.setAccessible(true); clock.set(null, (java.util.function.LongSupplier) () -> now[0]);
        android.content.Context context = new android.content.Context();
        Handler handler = new Handler();
        Object tuning = ctor.newInstance(context, handler);
        Surface surface = new Surface();
        attach.invoke(tuning, surface);

        // A3：登记的直连最终周期 → fps 投票；0 = 清票；去重不重复投
        NativeBridge.periodNs = 16666666;
        start.invoke(tuning);
        handler.runPending();
        check(surface.calls == 1 && Math.abs(surface.value - 60f) < 0.01f, "present period votes 60");
        handler.runPending();
        check(surface.calls == 1, "same period does not revote");
        NativeBridge.periodNs = 33333334;
        handler.runPending();
        check(surface.calls == 1, "lower period is held");
        now[0] += HOLD; handler.runPending();
        check(surface.calls == 2 && Math.abs(surface.value - 30f) < 0.01f, "capped period votes 30 after the hold");
        NativeBridge.periodNs = 0;
        handler.runPending();
        check(surface.calls == 3 && surface.value == 0f, "no presents clears vote");

        // A4：省电档 → cap true 一次；不变不重复下 JNI；回到标准档退回 false
        int calls0 = NativeBridge.capCalls;
        context.gameManager.mode = android.app.GameManager.GAME_MODE_BATTERY;
        handler.runPending();
        check(NativeBridge.cap && NativeBridge.capCalls == calls0 + 1, "battery mode sets cap once");
        handler.runPending();
        check(NativeBridge.capCalls == calls0 + 1, "unchanged mode does not rewrite cap");
        context.gameManager.mode = android.app.GameManager.GAME_MODE_STANDARD;
        handler.runPending();
        check(!NativeBridge.cap && NativeBridge.capCalls == calls0 + 2, "standard mode releases cap");

        // 运行时开关：frame_vote=0 清票；battery_cap=0 省电档也退回 false
        android.os.SystemProperties.values.put("debug.s2a.frame_vote", "0");
        NativeBridge.periodNs = 16666666;
        handler.runPending();
        check(surface.value == 0f, "frame_vote=0 clears the vote");
        // 先让省电档把 cap 打成 true，再关 battery_cap：cap 被强制退回 false 并下一次 JNI
        context.gameManager.mode = android.app.GameManager.GAME_MODE_BATTERY;
        int calls1 = NativeBridge.capCalls;
        handler.runPending();
        check(NativeBridge.cap && NativeBridge.capCalls == calls1 + 1, "battery mode caps again");
        android.os.SystemProperties.values.put("debug.s2a.battery_cap", "0");
        handler.runPending();
        check(!NativeBridge.cap && NativeBridge.capCalls == calls1 + 2, "battery_cap=0 forces cap off");
        android.os.SystemProperties.values.clear();

        // stop 后迟到的回调不采：不投票、不改 cap、不重排
        handler.runPending();
        Runnable stale = handler.pending;
        stop.invoke(tuning);
        check(handler.pending == null, "stop removes pending tick");
        int calls2 = NativeBridge.capCalls, votes = surface.calls;
        stale.run();
        check(NativeBridge.capCalls == calls2 && surface.calls == votes && handler.pending == null,
            "late callback does not sample or reschedule");

        // 恢复：再次 start 后正常采（换周期让票值变化，能看到新投票）
        context.gameManager.mode = android.app.GameManager.GAME_MODE_STANDARD;
        NativeBridge.periodNs = 33333334;
        start.invoke(tuning);
        handler.runPending();
        check(surface.calls == votes, "resume: lower period is held");
        now[0] += HOLD; handler.runPending();
        check(surface.calls == votes + 1 && Math.abs(surface.value - 30f) < 0.01f, "resume samples again");

        detach.invoke(tuning);
        check(surface.value == 0f, "detach clears the vote");

        // 标准 AOSP GameManager.setGameState 生命周期上报（API 33+）：加载中 -> 游玩中 -> 离前台，去重，异常不抛出
        Method setGameState;
        try { setGameState = type.getDeclaredMethod("setGameState", boolean.class, int.class); }
        catch (NoSuchMethodException absent) { throw new AssertionError("game state reporter is missing", absent); }
        setGameState.setAccessible(true);
        setGameState.invoke(tuning, true, android.app.GameState.MODE_NONE);
        check(context.gameManager.stateCalls == 1 && context.gameManager.lastState != null
            && context.gameManager.lastState.isLoading
            && context.gameManager.lastState.mode == android.app.GameState.MODE_NONE, "loading state reported");
        setGameState.invoke(tuning, true, android.app.GameState.MODE_NONE);
        check(context.gameManager.stateCalls == 1, "unchanged game state is deduplicated");
        setGameState.invoke(tuning, false, android.app.GameState.MODE_GAMEPLAY_UNINTERRUPTIBLE);
        check(context.gameManager.stateCalls == 2 && !context.gameManager.lastState.isLoading
            && context.gameManager.lastState.mode == android.app.GameState.MODE_GAMEPLAY_UNINTERRUPTIBLE,
            "gameplay state reported");
        setGameState.invoke(tuning, false, android.app.GameState.MODE_NONE);
        check(context.gameManager.stateCalls == 3 && !context.gameManager.lastState.isLoading
            && context.gameManager.lastState.mode == android.app.GameState.MODE_NONE,
            "background/none state reported");
        context.gameManager.throwOnSetState = true;
        setGameState.invoke(tuning, true, android.app.GameState.MODE_NONE);
        context.gameManager.throwOnSetState = false;
        // 失败的那次不应污染去重缓存，下次重试仍可上报
        setGameState.invoke(tuning, true, android.app.GameState.MODE_NONE);
        check(context.gameManager.stateCalls == 4 && context.gameManager.lastState.isLoading,
            "failed setGameState does not poison dedup cache");

        // API 30（安卓 11）：没有 GameManager / GameState，一次不查；省电档也不 cap；投票走两参 setFrameRate
        stop.invoke(tuning);
        Build.VERSION.SDK_INT = 30;
        android.content.Context eleven = new android.content.Context();
        eleven.gameManager.mode = android.app.GameManager.GAME_MODE_BATTERY;
        Handler h30 = new Handler();
        Object t30 = ctor.newInstance(eleven, h30);
        Surface s30 = new Surface();
        attach.invoke(t30, s30);
        NativeBridge.periodNs = 16666666;
        start.invoke(t30);
        h30.runPending();
        setGameState.invoke(t30, true, android.app.GameState.MODE_NONE);
        check(eleven.gameManager.queries == 0 && eleven.gameManager.stateCalls == 0, "API 30 never queries GameManager or GameState");
        check(!NativeBridge.cap, "API 30 battery mode does not cap");
        check(s30.calls == 1 && Math.abs(s30.value - 60f) < 0.01f && s30.strategy == -1, "API 30 still votes 60 (two-argument call)");
        detach.invoke(t30);
        System.out.println("system tuning poll / vote / cap / switches / stop-resume / game-state / API 30 passed");
    }
}
