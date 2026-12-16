package org.s2arm.android;

import android.view.Surface;

/** All host lifecycle calls are serialized by the Activity's main thread. */
final class NativeBridge {
    private static volatile RuntimeLibrary loaded;
    // A failed System.load or post-load verification may leave native code mapped.
    // The process cannot safely make another selection after that attempt.
    private static boolean loadAttempted;

    private NativeBridge() { }

    /**
     * The only place libs2arm_android.so is loaded (TouchInputBridge and the rest bind to it): main
     * thread, before anything calls a native method. A process keeps the library it loaded first,
     * so a later launch that selects another one is refused (cold start needed). After the load the
     * library must be the selected file and carry the JNI ABI this Java side was compiled with.
     */
    static synchronized void load(RuntimeLibrary library, String apkPath, String[] splitPaths, String nativeLibraryDir)
            throws RuntimeLibrary.Rejected {
        if (loaded == library) return;   // RuntimeLibrary.select handed back what this process runs
        if (loaded != null)
            throw new RuntimeLibrary.Rejected("this process already runs \"" + loaded.line() + "\"; cold start needed");
        if (loadAttempted)
            throw new RuntimeLibrary.Rejected("previous native library load failed; restart the process before retrying");
        loadAttempted = true;
        long start = System.nanoTime();
        if (library.override()) System.load(library.file.getAbsolutePath());
        else System.loadLibrary("s2arm_android");
        long ms = (System.nanoTime() - start) / 1_000_000;   // carries the .NET runtime in the single-library build
        RuntimeLibrary.verifyLoaded(library, loadedPath(), apkPath, splitPaths, nativeLibraryDir);
        String java = RuntimeLibrary.jniAbi(NativeBridge.class, TouchInputBridge.class), lib = jniAbi();
        if (!java.equals(lib))
            throw new RuntimeLibrary.Rejected("JNI ABI " + lib + " of the library is not this APK's " + java
                + " (native declarations changed: rebuild both)");
        loaded = library;
        android.util.Log.println(library.override() ? android.util.Log.WARN : android.util.Log.INFO, "S2Arm",
            library.line() + "; libs2arm_android.so loaded in " + ms + " ms");
    }

    /** The verified selection; null before success, including a failed mapped library. */
    static RuntimeLibrary loaded() { return loaded; }

    /** The file the dynamic linker loaded this library from (dladdr), as it recorded it. */
    private static native String loadedPath();
    /** native/jni_abi.py's hash of the native declarations the library was built against. */
    private static native String jniAbi();
    /**
     * red.log 的落盘目录：当前应用 getExternalFilesDir()（取不到 / 不可写时 Java 侧退
     * getFilesDir()）。native 只拼文件名，不写死包名（#1357）。启动加载库后调用一次。
     */
    static native int configureRedLogDir(String dir);
    /** 出包版本 / 运行版本两行（RunVersion.lines）：起局前交给原生，会话宿主日志首行后紧跟写入（12-15；原先只进 logcat）。 */
    static native void configureRunVersion(String packedLine, String runLine);
    /**
     * 直连编译诊断的根目录：当前应用 getExternalFilesDir()（外部私有目录，adb pull
     * 免 run-as）。native 在其下拼 direct-diagnostics，不写死包名。失败不阻断，
     * 诊断仍写会话内部目录。启动加载库后调用一次。
     */
    static native int configureDiagDir(String dir);
    /**
     * 外挂 Vulkan 驱动（libadrenotools）的目录：filesDir 是应用内部私有目录（驱动必须复制到
     * 这里才能 dlopen），externalFilesDir 是 adb push 用的外部私有目录（没有外部存储传空串）。
     * 只在启动加载库后调用一次；没有选择驱动时 native 不碰这两个目录。
     */
    static native int configureGpuDriver(String filesDir, String externalFilesDir);
    static native int configureFrameLogDir(String dir);
    /** 这款资源根（&lt;revision&gt;）下的出包预编库和本版合不合（同引擎开库一处判据）：
     *  {@link #LIBRARY_STALE} = 只有旧链号的库（App 更新换了链号，包要重新出，照样能玩）；其余见 libpack_vk.h S2A_LIBPACK_ROOT_*。 */
    static native int libraryState(String revisionRoot);
    static final int LIBRARY_STALE = 2;
    static native int configureLanDiscovery(Object provider);
    static native void lanSnapshot(long generation, String ownName, String[] names, String[] addresses, int[] ports);
    static native void lanUnavailable(long generation);
    static native int configureDebugEnvironment(byte[][] entries);
    /**
     * GS+遮挡查询运行时探测（#1456）：dir 为 files/capprobe 目录，badlist 为
     * known-bad.txt 的文本（assets/capprobe/known-bad.txt），appVersion 写进结果文件，
     * helperPath 为 APK 内探测助手的装载 spec（"&lt;sourceDir&gt;!/lib/arm64-v8a/
     * libs2a_capprobe.so"；native 以系统 linker64 posix_spawn 它；空串表示
     * 助手缺失，探测按不可发起处理，方向安全）。
     * 只在 :game 进程、startGame 前调用一次；native 在图形选择前读这些值并驱动 Java 探测。
     */
    static native void configureCapProbe(String dir, String badlist, String appVersion, String helperPath);
    /** CapProbe 的臂运行器：一臂一独立进程，返回一条合同 JSON 行；由 native 探测编排经 JNI 调回 Java 后回调进 native。 */
    static native String capProbeArm(String arm, int timeoutMs);
    /** 能力层结果文件指针：把本指纹的判定文件路径写进 S2A_CAPPROBE_RESULT，通用与直连都读它。 */
    static native void capProbePublish(String resultPath);

    static native long attachHostUi();
    static native void detachHostUi(long generation);
    static native byte[] takeHostUi(long generation, long[] requestId);
    static native int completeHostUi(long generation, long requestId, byte[] reply);

    /** @param moduleDir where tools/device_selftest.sh imports the rewritten self-test module */
    static native long create(String moduleDir);
    static native boolean gameRuntimeAvailable();
    static native int configureInlineSmeContext(boolean enabled);
    static native int configureDmaPreserveRead(boolean enabled);
    static native int configureReadonlyRangeCheck(boolean enabled);
    /** Vulkan 款直连的冷启动选择：VulkanDirectChoice.GENERIC / DIRECT / AUTO（#274）。冻结后改选返回 EBUSY。 */
    static native int configureVulkanDirect(int choice);
    /**
     * 镜像写跟踪生产开关（#1184，owner #1285）：缺省关，宿主创建前设一次。
     * 冷启动 --es s2arm.mirror on|off 经这里到原生；用户版设备只用启动参数，不读 debug 属性。
     */
    static native int configureMirror(boolean enabled);
    static native int configureBufferReadScratch(boolean enabled);
    /** 存储缓冲越界记录诊断（缺省关）：设 S2A_SSBO_OOB_DIAG，宿主创建前才能改。 */
    static native int configureSsboOobDiag(boolean enabled);
    /** 翻译规则/profile 冻结诊断（缺省关），只能在宿主创建前设置。 */
    static native int configureProfileFreeze(boolean enabled);
    /** 拆线程：GAL 套 ThreadedRenderer，GPU 模拟与 Vulkan 录制提交分两条线程。mode = "0"（单线程基线）| "1" | "auto"（按本游戏上局记录）；只能在宿主创建前设置。 */
    static native int configureThreadedRenderer(String mode);
    /** 玩家画质选项：true = 高画质（上屏 EASU 放大等），false = 更省电。只能在宿主创建前设置。 */
    static native int configureHighQuality(boolean on);
    /** 金手指（同 iOS 面板）：宿主创建前登记金手指宿主、设这款的金手指目录 S2A_CHEATS_DIR（绝对路径）。0 / errno；诊断包 ENOSYS。 */
    static native int configureCheats(String dir);
    /** 游戏音量（同 iOS 局中「声音」，0–100，超范围按 0 / 100 截）：当场生效，AAudio 会话下次写环就按它乘（runtime/src/game_volume.c S2A_AudioSetVolume）。 */
    static native void setGameVolume(int percent);
    /** 本局主程序构建号（十六进制；装载前、诊断包是空串）：金手指面板页脚与版本对照。 */
    static native String mainBuildId();
    /** 游戏宿主只提供 lease；不会启动诊断 presenter 或执行诊断自测。 */
    static native long createGame();
    /** 返回 0 表示启动 worker 已接收冻结输入，不代表 guest 已运行。 */
    /** assetRoot=game/modules: exact APK assets; empty: admitted revision paths relative to revisionDir. No mixed sources. */
    /** Native loader checks stable copied bytes against admission; never reopens a path here. */
    /** stamp：原生读这份时 fd 上的身份 {大小, dev, inode, 修改时间秒, 纳秒}（读前读后一样才给），没有为 null；见 GameSession.verifyNativeBytes */
    static boolean verifyGameBytes(String path, java.nio.ByteBuffer bytes, long[] stamp) { return GameSession.verifyNativeBytes(path, bytes, stamp); }
    static int gameFileAdmission(String path) { return GameSession.nativeFileAdmission(path); }

    static native int startGame(long host, android.content.res.AssetManager assets, String assetRoot,
                               String[] names, String[] images, String[] fixups, String[] gates, String[] widen,
                               String npdm, String gameDataDir, String stateDir, long programId,
                               String bootSpec, int consoleMode, int modePreference,
                               byte[] graphicsDescriptor);
    /** 锁存停止并交给普通 native 退出线程；不销毁仍可能被 guest/GPU 使用的宿主。 */
    static native void stopGame(long host, String reason, boolean normal);
    static native String describe(long host);
    /** Actual game queue-present count; -1 for the diagnostic renderer. */
    static native long gamePresentCount();
    /**
     * Registers the process's HostApi (runtime/include/s2a_hostapi.h) with the session's frozen
     * BootSpec user values; once per process (later calls keep the first values). Returns what the
     * core reads back through it.
     */
    static native String registerHost(String language, String region, String timezone, int dpiX, int dpiY, int consoleMode);
    /** Debug: asks for a session stop through the HostApi stop table from the calling thread, as the core does. */
    static native void debugRequestStop(int reason, String detail);

    /** The shell's side of HostApi stop: the runtime asks to end the session (main thread). */
    interface SessionStopListener { void onSessionStop(int reason, String detail); }
    private static SessionStopListener stopListener;
    private static int pendingReason = -1;
    private static String pendingDetail;

    /** Main thread. A request that came while no Activity listened is delivered now. */
    static void setStopListener(SessionStopListener listener) {
        stopListener = listener;
        if (listener != null && pendingReason >= 0) {
            int reason = pendingReason;
            pendingReason = -1;
            listener.onSessionStop(reason, pendingDetail);
        }
    }

    static void clearStopListener(SessionStopListener listener) {
        if (stopListener == listener) stopListener = null;
    }

    /** From the native looper callback on the main thread; at most once per process. */
    private static void onStopRequested(int reason, byte[] detail) {
        String text = new String(detail, java.nio.charset.StandardCharsets.UTF_8);
        android.util.Log.w("S2Arm", "HostApi stop requested: " + stopReason(reason) + (text.isEmpty() ? "" : " (" + text + ")"));
        if (stopListener != null) stopListener.onSessionStop(reason, text);
        else { pendingReason = reason; pendingDetail = text; }
    }

    /** S2A_HOST_STOP_* as words. */
    static String stopReason(int reason) {
        switch (reason) {
            case 0: return "exit requested";
            case 1: return "low memory";
            case 2: return "GPU device lost";
            case 3: return "unrecoverable error";
            default: return "reason " + reason;
        }
    }
    /** surfaceCreated: offers the surface to the render thread as a new window generation; never waits. */
    static native String offerSurface(long host, Surface surface);
    /** surfaceChanged / insets: a new revision of the current window (Surface.ROTATION_*, pixels, Hz); never waits. */
    static native String updateSurface(long host, int width, int height, int rotation,
                                       int left, int top, int right, int bottom, float refreshHz);
    /** Foreground state for the render thread; never waits. */
    static native void setForeground(long host, boolean foreground);
    /** Focus/lifecycle gate; the native owner thread applies stream changes. */
    static native void setAudioOutputAllowed(boolean allowed);
    /** 运行中切掌机 / 主机（接口 v2.15，会话在跑才调）：0=已应用；<0=宿主拒绝。 */
    static native int setConsoleMode(long host, int mode);
    /**
     * #48 A4：系统省电档限帧开关写进原生直连 present 路径（native/system_tuning.c）。
     * Java 轮询 GameManager.getGameMode() 后调用；任意线程，不等待。
     */
    static native void setBatteryCap(boolean enabled);
    /**
     * #48 A3：直连 present_period 最近一次登记的最终周期（纳秒，含省电档上限）；
     * 0 = 还没上过屏或无上限路径。刷新率投票的真实来源，不是测得的 FPS。任意线程。
     */
    static native long presentPeriodNs();
    /**
     * surfaceDestroyed only: returns once the render thread no longer uses the surface. Bounded:
     * if the render thread misses the deadline the process aborts instead of returning.
     */
    static native String releaseSurface(long host);
    /** Debug: the render thread waits this long before letting go of a released surface. */
    static native void setReleaseStall(long host, int ms);
    /** Debug: the render thread waits this long before its teardown (destroy). */
    static native void setStopStall(long host, int ms);
    static native void input(int buttons, int lx, int ly, int rx, int ry);
    /** Player 2 and up (slot 1..): one further controller's state, and which of those slots have a controller. */
    static native void inputPad(int slot, int buttons, int lx, int ly, int rx, int ry);
    static native void inputPads(int connectedSlots);
    /**
     * Phone six-axis / rumble settings (native/phone_feedback.c, PhoneFeedback): package for the sensor
     * manager, the two in-game menu switches, whether the device has a vibrator, and whether a physical
     * gamepad is attached (the phone motor stays quiet then, as on iOS). Main thread; repeatable.
     */
    static native void configurePhoneFeedback(String packageName, boolean gyro, boolean rumble, boolean hasVibrator,
                                              boolean gamepad);
    /** Display.getRotation() of the default display, for the phone six-axis axes. Any thread. */
    static native void setDisplayRotation(int rotation);
    /** 震动强度档位（同 iOS S2ARumbleLevel，0..5，缺省 2「标准」；超范围截到两头）：手机马达和手柄马达同一档，下一次下发起生效。 */
    static native void setRumbleLevel(int level);
    /** 换档试震（同 iOS s2a_rumble_preview）：走游戏震动同一条出口、按当前档位乘；没有能震的出口回 false。0.3 秒后调 {@link #stopRumblePreview}。 */
    static native boolean previewRumble();
    static native void stopRumblePreview();
    /** 眼下谁来震：0 都不震 / 1 手机马达 / 2 手柄马达（phone_feedback_policy.h S2A_ANDROID_RUMBLE_OUT_*，与游戏震动选出口同一份规则）。四指菜单「震动强度」那一行据此亮暗。 */
    static native int rumbleOutlet();
    /**
     * Player 1's physical controller (native/phone_feedback.c, PadFeedback): whether its motor rumbles (it has one
     * and controller rumble is on), whether it has a motor at all (the phone motor takes over when it has none),
     * its USB vendor id (picks the sensor axis convention), whether it has six-axis sensors, and whether this is a
     * different controller than last time. Main thread; repeatable.
     */
    static native void configurePadFeedback(boolean rumble, boolean hasMotor, int vendorId, boolean motion, boolean changed);
    /** One controller sensor event as Android reports it (gyro: rad/s, else accelerometer m/s²). Sensor thread. */
    static native void padSensor(boolean gyro, float x, float y, float z);
    /** Maps each rewritten module in an installed game's modules/ (load check; nothing runs). Any thread. */
    /** Native -> Java: the guest's software keyboard request (blocked guest thread). */
    static String requestText(String title, String initial, int maxChars) {
        return MainActivity.requestText(title, initial, maxChars);
    }
    /** 直连安全网：UTF-8 诊断字节进阻塞提示页（游戏线程等到玩家选「仍然启动」）。 */
    static void dguardPrompt(byte[] diag) {
        MainActivity.dguardPrompt(diag == null ? "" : new String(diag, java.nio.charset.StandardCharsets.UTF_8));
    }
    /** 停帧看门的屏上提示（native bridge.cpp stall_notice 在看门线程上调）：种类见 StallNotice，seconds 是横幅显示秒数。 */
    static void stallNotice(int kind, int seconds) { MainActivity.stallNotice(kind, seconds); }
    /** 档位梯子压回 / 恢复 60 帧的屏上提示（native bridge.cpp s2a_ios_fps_capped 在上屏线程上调；#48 P8）：reason 4 = 压回原帧率、0 = 恢复；
     *  fast = 本构建号开 60 帧会加速（s2a_caps_fps_fast），不给「改回 60 帧」。 */
    static void fpsCapped(int reason, boolean fast) { MainActivity.fpsCapped(reason, fast); }
    /** 玩家点了「改回 60 帧，本局不再自动降」：梯子下一帧放开 60 帧、本局不再压（runtime/src/qladder_host.c s2a_ql_retry60）。任意线程。 */
    static native void ladderRetry60();
    /** 直连安全网：onTrimMemory/onLowMemory 前台内存告警，记一次失败证据（未武装时空转）。 */
    static native void memoryWarning();
    static native long guestBackingBytes();
    /**
     * 后台着色器预热进度（native/nvn/nvn_warm.c s2a_warm_progress，与 iOS 同口径）。任意线程，O(1)。
     * 返回 long[7]：[0] phase（0 无清单 / 1 首帧在等 / 2 后台继续 / 3 全部完成）、[1] why（转后台原因）、[2] total 清单行数、
     * [3] done 已完成行数、[4] rate×1000（最近 2 秒每秒完成行数的千分之一，只在 phase 1/2 时有值）、[5] elapsed 毫秒、
     * [6] pending_first 首遇在编（已排队 + 正在建的首遇管线条数）。剩余秒数 = (total − done) × 1000 / rate（rate 为 0 时不给数字）。
     */
    static native long[] warmProgress();
    /** #48 P8：热状态（PowerManager.THERMAL_STATUS_*，读不到 -1）与省电模式，进共用 dm_thermal_now / dm_low_power_now。 */
    static native void setPowerState(int thermalStatus, boolean powerSave);
    /** 直连安全网：宿主版本号（BuildConfig.VERSION_NAME），起局前传一次，dguard 用它区分「另一个包」。 */
    static native void setHostBuild(String build);
    /** 存档原子提交判定（共用 direct_prompt.c）：每秒轮询，正数 = 服务层报出原因位（只报一次），负数 = 状态未知（服务层缺导出，不提示）。 */
    static native int pollSaveAtomic();
    /** 游玩时间落盘（共用 runtime/src/playtime.c）：游戏在前台时每 10 秒、onPause 与收局前各一次；没攒够 1 秒不写。 */
    static native void flushPlaytime();

    static native String checkModules(String modulesDir);
    /** Maps exactly these rewritten module images (load check; nothing runs). Any thread. */
    static native String checkModulePaths(String[] modulePaths);
    static native void destroy(long host);
    /** Per-game APK: maps the rewritten modules under assets/dir (read in place) and reports. */
    static native String checkAssetModules(android.content.res.AssetManager assets, String dir);
    /** A0 apk-asset modules: maps exactly these images (paths under assetRoot) from this APK's assets. */
    static native String checkAssetModulePaths(android.content.res.AssetManager assets, String assetRoot, String[] images);
    /** Startup-only save transport. Both arrays contain standard UTF-8 JSON, not JNI
     * modified UTF-8. The shared service serializes with Host.Boot and rejects a
     * running host. Callers must verify the selected runtime
     * via load() before calling, and inspect the shared JSON error response.
     * Diagnostic/non-service builds throw UnsupportedOperationException.
     */
    static native byte[] saveTransfer(byte[] request);
    /** 两件套导入的解开一步（runtime/src/pack_apply.c s2a_s2arm_stage）：解 .s2arm、核 s2arm.json、与 .img 配对、小文件解进 stageDir。
     *  路径按标准 UTF-8 字节传（文件名可能带补充平面字符，JNI modified UTF-8 不行）；img 为 null = 还没找到 .img。
     *  返回标准 UTF-8「码\t游戏号\t原因」，码见 TwoFileImport.Code；不带游戏运行时的诊断库返回 format_unsupported。 */
    static native byte[] stageS2arm(byte[] s2arm, byte[] img, byte[] stageDir, String hostAbi, String rewriterId);
    /** HUD read-back for a touch layout that declares behavior.hud (TouchPadView): enabled = false turns it off, and off
     *  is the state for every game that does not declare it (present path unchanged). uvRects4 = count (1..10) rects
     *  [u0, v0, u1, v1] in the game image; each is scaled to a tilePx (16..128) square every strideFrames presents. */
    static native void configureHudCapture(boolean enabled, float[] uvRects4, int count, int tilePx, int strideFrames);
    /** Latest tiles as one RGBA8 strip (count * tilePx wide, tilePx high) into a direct buffer; returns lastSeq when
     *  there is nothing newer (or capture is off), else the new sequence number. */
    static native long pollHudIcons(long lastSeq, java.nio.ByteBuffer dstRgba);
}

