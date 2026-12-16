package org.s2arm.android;

import android.app.Activity;
import java.io.File;
import android.content.ComponentCallbacks2;
import android.graphics.Color;
import android.hardware.input.InputManager;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

/** Android 外壳：诊断应用与已验证的单游戏 APK 共用输入和 surface 生命周期。 */
public class MainActivity extends Activity
        implements SurfaceHolder.Callback, InputManager.InputDeviceListener, NativeBridge.SessionStopListener {
    // App 界面语言（UiLanguageSettings，同 iOS「界面语言」）：进程起来时选过的语言套到这个 context，重开 App 才生效
    @Override
    protected void attachBaseContext(android.content.Context base) {
        super.attachBaseContext(UiLanguageSettings.wrap(base));
    }

    private final GamepadState gamepad = new GamepadState();   // player 1
    private final GamepadState padMotion = new GamepadState();   // scratch: one stick / trigger event, before its player is known
    private final PadSlots padSlots = new PadSlots();
    private final GamepadState[] morePads = new GamepadState[PadSlots.MAX];   // players 2.., by slot; [0] unused
    private SurfaceView surface;
    private FrameLayout root;
    private TextView status;
    private LinearLayout panel;   // diagnostic text over the surface
    // 调试面板只给诊断应用和调试构建（玩家包是正式构建）；游戏局起局时玩家看加载页（同 iOS ios/loadpage.m：游戏名 + 正在启动），失败在上面说玩家句
    private boolean debugPanel;
    private LinearLayout loadPage;   // 游戏局才有；起局成功收起
    private android.widget.ProgressBar loadSpinner;
    private TextView loadText;
    private long host;
    private boolean resumed;
    private final int[] windowInsets = new int[4];   // left, top, right, bottom: system bars and cutout
    private int surfaceWidth, surfaceHeight;
    private String capabilities = "";
    private InputManager inputManager;
    private TouchPadView touchPad;      // on-screen gamepad over the surface
    private String touchMode = "auto";  // auto: shown unless a physical gamepad is connected
    private boolean touchLog;           // debug: log every change of the published input
    private TouchLayoutStore touchLayouts;   // the player's layout for this game (P11)
    private LinearLayout touchEditBar;       // Save / Default / Cancel while dragging controls
    private InGameButtons ingameButtons;     // 游戏局：左上角齿轮 + 报修钮（同 iOS vpad.m _gear / _reportBtn）
    // 手柄长按「+」1.5 秒开同一个菜单（同 iOS controller.m menu_hold_check → diag.m s2a_diag_menu_hold）；按下照常发给游戏
    private final Runnable startHold = this::showTouchMenu;
    private static final String PREF_TOUCH_PASSTHROUGH = "touchPassthrough.";   // + layout file name: per game
    private String lastInputLog = "";
    private static final int PICK_PACKAGE = 1;
    private static final int PICK_TOUCH_LAYOUT = 2, EXPORT_TOUCH_LAYOUT = 3;
    private static final int SAVE_DIAGNOSTICS = 5;   // 4 = CheatsPanel.PICK
    private byte[] touchExport;
    private String pendingDiagnosticSave;   // 报修页「保存到文件…」：等系统文件选择器回来时存哪一份（跨重建保留）
    private GameLibrary library;   // installed game packages (import + verification)
    private HostKeyboard hostKeyboard;
    private LegacyTextInput legacyTextInput;
    private DguardNotice dguardNotice;
    private FrameRateOverlay frameRate;
    private FrameLayout.LayoutParams fpsLayout;   // 位置取偏好 display/fps_pos（#2993），边距随系统栏 / 刘海
    private TextView games;
    private boolean gameMode;
    // Accessed only on the Activity main thread. A recreated Activity shares the process observation.
    private static boolean observedBootCount;
    private GameSession gameSession;
    private PhoneFeedback phoneFeedback;   // game mode: phone six-axis + rumble (#528 item 10)
    private PadFeedback padFeedback;       // game mode: the physical controller's own rumble + six-axis (#528 item 10)
    private java.io.File cheatsDir;        // game mode: this game's cheats directory (CheatsPanel, same as the iOS cheats panel)
    private CheatsPanel cheats;
    private int faceDeviceId = Integer.MIN_VALUE;   // controller whose kind decided the auto face layout
    private boolean gameStopping;
    private GameAudioFocus gameAudioFocus;
    private boolean previousCacheExported;
    private static final String PREFS = "s2a";
    private static final String PREF_CONSOLE = "consoleMode";
    private static final String PREF_PAD_FACE = "padFace";              // auto / switch / xbox, as iOS / Mac padFace
    private static final String PREF_GAMEPAD_MAPPING = "gamepadMapping";   // before padFace: position / label
    // #528 第 10 项：四键布局按组各存一个排列字节（PadFace，同 Mac pad-order.face.json 的 mapping / nintendo）；没存过按 padFace 换算
    private static final String PREF_FACE_MAP = "padFaceMap", PREF_FACE_MAP_NINTENDO = "padFaceMapNintendo";
    private static final String GAMEPAD_MAPPING_EXTRA = "s2arm.gamemap";
    /** The resumed shell, for native-side UI requests (software keyboard) that arrive on a guest thread. */
    static volatile MainActivity current;
    private BootSpec.ConsoleMode coldConsoleMode = BootSpec.ConsoleMode.HANDHELD;
    private static final String CONSOLE_MODE_EXTRA = "s2arm.console_mode";
    // 镜像写跟踪生产开关（#1184）：冷启动 --es s2arm.mirror on|off，缺省 off；局内冻结。
    private static final String MIRROR_EXTRA = "s2arm.mirror";
    private BootSpec.Mirror coldMirror = BootSpec.Mirror.OFF;
    // 0 auto / 1 generic / 2 direct；仅冷启动 intent 可改，局内冻结。
    private int graphicsModePreference;
    // Vulkan 款直连的冷启动选择（VulkanDirectChoice：通用 / 直连 / AUTO，#274）；与上面 NVN 的 graphicsModePreference 编号不同
    private int coldVulkanChoice = VulkanDirectChoice.DEFAULT;
    private static final String VULKAN_DIRECT_EXTRA = "s2arm.experimental_vulkan_direct";
    /** Extras a running Activity handles in onNewIntent (requestOrientation / requestDebugLifecycle / updateFrameRate). */
    private static final java.util.Set<String> CONTROL_EXTRAS = new java.util.HashSet<>(java.util.Arrays.asList(
        "s2arm.finish", "s2arm.fps", "s2arm.fps_pos", "s2arm.orientation", "s2arm.panel", "s2arm.touchpad", "s2arm.touchlog", "s2arm.gamemap",
        DebugEnvironment.EXTRA, "s2arm.experimental_touch", "s2arm.release_stall_ms", "s2arm.stop_stall_ms", "s2arm.request_stop",
        GameActivity.ICON_RESUME_EXTRA));
    /** NativeBridge.load succeeded; otherwise the Activity only shows why, and nothing native runs. */
    private boolean runtimeLoaded;
    private final android.os.Handler lifecycleProbe = new android.os.Handler(android.os.Looper.getMainLooper());
    private long lastLifecyclePresent;
    private final Runnable lifecycleSample = this::sampleLifecyclePresent;
    // 游玩时间（共用 runtime/src/playtime.c）：游戏在前台时每 10 秒落一次盘（同 iOS app.m 的 10 秒心跳），闪退 / 被杀最多丢这 10 秒；
    //   onPause 与收局前另各落一次。计时本身在原生上屏出口里，这里只管什么时候写文件
    // 停帧看门的屏上提示（StallNotice 定显示哪条）：画面下方一条半透明字，不可点、不挡操作
    private final StallNotice stallState = new StallNotice();
    private TextView stallText;
    private final Runnable stallRender = this::renderStallNotice;
    // 档位梯子压回 / 恢复 60 帧的屏上提示（FpsCapNotice 定显示哪条；#48 P8）：停帧那条上方一块半透明底，压回那条带「改回 60 帧」按钮。
    //   底和字不可点、不挡操作，只有按钮接触摸
    private final FpsCapNotice fpsCapState = new FpsCapNotice();
    private LinearLayout fpsCapBar;
    private TextView fpsCapText;
    private android.widget.Button fpsCapRetry;
    private final Runnable fpsCapRender = this::renderFpsCap;
    private final Runnable playtimeTick = new Runnable() {
        @Override public void run() {
            if (!resumed || !gameMode || !runtimeLoaded || gameStopping) return;
            if (host != 0) NativeBridge.flushPlaytime();
            lifecycleProbe.postDelayed(this, 10000);
        }
    };
    // B3（debug.s2a.buffer_geometry）：交换链缓冲按渲染目标尺寸出图时，native 把
    // 缓冲尺寸报上来；这里按它把 surface 的 frame 布成同比例居中矩形，
    // 合成器的 SCALE_TO_WINDOW 拉伸才不变形（native_window 没有 SCALE_FIT）。
    // touchPad 不跟画面矩形：虚拟键要留在两侧黑边上，始终铺满整个窗口。
    // 存档不能原子提交的提示（与 iOS dprompt 每秒轮询同一判定，文案 R.string.save_atomic_notice 口径同 S2A_DPROMPT_SAVE_ATOMIC_*，跟界面语言；
    // spec 检查只认共用头里的宏，安卓的展示件是 Toast 不是提示条）
    private final android.os.Handler saveAtomicProbe = new android.os.Handler(android.os.Looper.getMainLooper());
    // 开局「正在准备图形」提示（P1，同 Peanuts 的 Preparing graphics）：复用已有的 warmProgress 进度，只在这局
    //   预热清单没编完 / 首遇还在后台编时显示，编完自动消失（局内菜单里那行是同一份数据）。
    private TextView warmNotice;
    private FrameLayout.LayoutParams warmLayout;
    private final android.os.Handler warmProbe = new android.os.Handler(android.os.Looper.getMainLooper());
    private int warmTicks;
    private long warmStartedAt;
    private boolean warmSeen;
    private final Runnable saveAtomicSample = new Runnable() {
        @Override public void run() {
            if (!gameMode || gameStopping || !runtimeLoaded) return;
            int bits = NativeBridge.pollSaveAtomic();
            // 负数 = 状态未知（服务层缺导出，native 已报红）：不当原因位、不提示，本局不再轮询
            if (bits < 0) { Log.e("S2Arm", "存档原子提交状态未知（pollSaveAtomic=" + bits + "），本局不提示"); return; }
            if (bits != 0)
                android.widget.Toast.makeText(MainActivity.this, R.string.save_atomic_notice, android.widget.Toast.LENGTH_LONG).show();
            saveAtomicProbe.postDelayed(this, 1000);
        }
    };
    private SystemPowerSampler powerSampler;   // #48 A5：应用内电池净放电读数（仅游戏局）
    private PowerStateSampler powerState;      // #48 P8：热状态 / 省电模式进共用降档接缝（仅游戏局）
    private android.window.OnBackInvokedCallback gameBackCallback;
    private final BackExitGuard backExitGuard = new BackExitGuard();
    private android.widget.Toast backExitToast;
    /** #48 A3+A4：直连刷新率投票 + 省电档限帧；只有 :game 会话（gameMode）才起轮询。 */
    private SystemTuning systemTuning;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        DebugGate.scrub(getIntent());   // 调试参数两道门（DebugGate）：门没开，后面一律读不到
        if (!(this instanceof GameActivity) && DebugStopForward.forwardStop(this, getIntent())) { finish(); return; }
        if (state != null) touchExport = state.getByteArray("touchLayoutExport");
        if (state != null) pendingDiagnosticSave = state.getString("pendingDiagnosticSave");
        gameMode = this instanceof GameActivity;
        if (gameMode) {
            if (GameActivity.libraryRoute(getIntent(), GameSession.running())) {
                startActivity(new android.content.Intent(this, LibraryActivity.class)
                    .addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK));
                finish();
                return;
            }
            observeBootForStageWatchdog();
            String titleId = getIntent().getStringExtra(GameActivity.TITLE_EXTRA);
            if (titleId == null || !titleId.matches("[0-9A-F]{16}")) {
                TextView failure = new TextView(this); failure.setTextColor(0xFFFF5252);
                failure.setText("Game admission failed: selected titleId is required"); setContentView(failure);
                return;
            }
            gameLifecycle("created");
            getWindow().setSustainedPerformanceMode(true);
            if (Build.VERSION.SDK_INT >= 31) {
                android.app.GameManager gameManager = getSystemService(android.app.GameManager.class);
                if (gameManager != null) android.util.Log.i("S2Arm", "game mode=" + gameManager.getGameMode());
            }
            GameSession.clearDirectCache = getIntent().getBooleanExtra("s2arm.clear_direct_cache", false);
            if (getIntent().getBooleanExtra(GameActivity.LIFECYCLE_TEST_EXTRA,false)
                    && (getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0) {
                try {
                    int pid = android.os.Process.myPid();
                    String stat = new String(java.nio.file.Files.readAllBytes(new File("/proc/self/stat").toPath()),
                        java.nio.charset.StandardCharsets.UTF_8);
                    long elapsed = android.os.Process.getStartElapsedRealtime();
                    ProcessBirth birth = new ProcessBirth(pid,ProcessBirth.startTicks(stat,pid),elapsed,
                        System.currentTimeMillis() - (android.os.SystemClock.elapsedRealtime() - elapsed));
                    getSystemService(android.app.ActivityManager.class).setProcessStateSummary(birth.summary());
                    java.nio.file.Files.write(new File(getCacheDir(),"game-process-" + pid + ".json").toPath(),
                        birth.json().getBytes(java.nio.charset.StandardCharsets.UTF_8));
                    gameLifecycle("process-birth " + birth.json());
                } catch (java.io.IOException | RuntimeException error) {
                    gameLifecycle("process-birth-failed " + error);
                }
            }
            if (Build.VERSION.SDK_INT >= 34) {   // activity 级 enableOnBackInvokedCallback 34 起生效，33 上登记了也不被调用
                gameBackCallback = this::onGameBack;
                getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, gameBackCallback);
            }
            // A5/#163 读数落 logcat（采集的 logcat.txt）：数值变化才写一行，插电时
            // unavailable 只在状态变化时报一次；rails 是 Android 15+ 的 CPU/GPU 轨功耗
            //（插电也可读），event 是低频原始值行（保留电流原号，供真机对账）。
            powerSampler = new SystemPowerSampler(this, lifecycleProbe,
                java.util.concurrent.Executors.newSingleThreadExecutor(r -> { Thread t = new Thread(r, "s2a-power-read"); t.setDaemon(true); return t; }),
                getMainExecutor(), new SystemPowerSampler.Sink() {
                private String lastBattery = "", lastRails = "";
                @Override public void battery(double watts) {
                    String text = Double.isNaN(watts)
                        ? "unavailable" : String.format(java.util.Locale.ROOT, "%.3f", watts);
                    if (!text.equals(lastBattery)) {
                        lastBattery = text;
                        Log.i("S2Arm", "battery-discharge-watts=" + text);
                    }
                }
                @Override public void rails(double watts) {
                    String text = Double.isNaN(watts)
                        ? "unavailable" : String.format(java.util.Locale.ROOT, "%.3f", watts);
                    if (!text.equals(lastRails)) {
                        lastRails = text;
                        Log.i("S2Arm", "power-rails-watts=" + text);
                    }
                }
                @Override public void event(String line) { Log.i("S2Arm", line); }
            });
            systemTuning = new SystemTuning(this, lifecycleProbe);
            // P8：共用层（fps.c 60 帧降档、hle_nvn.c 帧步门）读到的热状态 / 省电在这里进来；变化时落一行 logcat 供对账
            powerState = new PowerStateSampler(this, lifecycleProbe, this::reportPowerState);
        }
        if (!gameMode) {
            String packageTitle;
            try { packageTitle = BootContract.packageTitle(getPackageName(),
                (getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0 && DebugGate.open()); }
            catch (IllegalArgumentException closed) {
                Log.e("S2Arm", "Game launch refused: " + closed.getMessage());
                finish();
                return;
            }
            if (getIntent().hasExtra(GameActivity.TITLE_EXTRA) || packageTitle != null) {
                String titleId = getIntent().hasExtra(GameActivity.TITLE_EXTRA)
                    ? getIntent().getStringExtra(GameActivity.TITLE_EXTRA) : packageTitle;
                startActivity(GameActivity.launch(this, getIntent(), titleId));
                finish();
                return;
            }
        }
        String runtimeRejected = loadRuntime(getIntent());
        runtimeLoaded = runtimeRejected == null;
        if (gameMode) dumpPreviousSessionLog();
        root = new FrameLayout(this);
        surface = new SurfaceView(this);
        if (runtimeLoaded) surface.getHolder().addCallback(this);   // rejected: no surface callbacks reach native
        root.addView(surface);
        panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(24 * getResources().getDisplayMetrics().density);
        panel.setPadding(pad, pad, pad, pad);
        panel.setBackgroundColor(0xE6101820);
        TextView title = new TextView(this);
        title.setText(R.string.preview_title); title.setTextSize(24);
        title.setTextColor(Color.WHITE); panel.addView(title);
        TextView description = new TextView(this);
        description.setText(R.string.preview_description);
        description.setTextColor(Color.LTGRAY); panel.addView(description);
        status = new TextView(this); status.setTextColor(0xFF80CBC4);
        status.setTextSize(16); panel.addView(status);
        games = new TextView(this); games.setTextColor(0xFFFFD180);
        games.setTextSize(16); panel.addView(games);
        android.widget.Button importButton = new android.widget.Button(this);
        importButton.setText(R.string.import_game);
        // The player's own package folder (tools/make_pack.py); the app gets read access to that folder only.
        importButton.setOnClickListener(v -> startActivityForResult(
            new android.content.Intent(android.content.Intent.ACTION_OPEN_DOCUMENT_TREE), PICK_PACKAGE));
        panel.addView(importButton, new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        root.addView(panel, new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.WRAP_CONTENT));
        debugPanel = !gameMode || BuildConfig.DEBUG;   // `--es s2arm.panel on|off` 照旧能强开 / 收起（requestOrientation）
        if (!debugPanel) panel.setVisibility(android.view.View.GONE);
        // Views whose layout, touch or timer paths call native code (TouchPadView: onSizeChanged -> relayout ->
        // touchViewportRevoke; FrameRateOverlay: gamePresentCount) exist only when the library is loaded.
        fpsLayout = new FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
            android.view.Gravity.TOP | android.view.Gravity.CENTER_HORIZONTAL);
        if (runtimeLoaded) {
            touchPad = new TouchPadView(this, new TouchPadView.Listener() {
                @Override public void onTouchPad(boolean fromInputEvent) { publishInput(fromInputEvent); }
                @Override public void onTouchMenu() { showTouchMenu(); }
            });
            root.addView(touchPad, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
            if (gameMode) {   // 屏上的菜单入口（四指长按 / 长按「+」之外）：压在虚拟手柄上面，加载页照旧盖住它
                ingameButtons = new InGameButtons(this, this::showTouchMenu, this::showReport);
                root.addView(ingameButtons, new FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
                    android.view.Gravity.TOP | android.view.Gravity.START));
            }
            touchLayouts = new TouchLayoutStore(new File(getFilesDir(), "touch-layouts"),
                gameMode ? getIntent().getStringExtra(GameActivity.TITLE_EXTRA) : null, getAssets()::open);
            loadTouchLayout();
            frameRate = new FrameRateOverlay(this);
            root.addView(frameRate, fpsLayout);
            stallText = new TextView(this);
            stallText.setTextColor(0xFFFFFFFF); stallText.setTextSize(15); stallText.setBackgroundColor(0xCC000000);
            stallText.setGravity(android.view.Gravity.CENTER); stallText.setClickable(false); stallText.setFocusable(false);
            { int sp = Math.round(10 * getResources().getDisplayMetrics().density); stallText.setPadding(sp * 2, sp, sp * 2, sp); }
            stallText.setVisibility(android.view.View.GONE);
            FrameLayout.LayoutParams stallLayout = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
                android.view.Gravity.BOTTOM | android.view.Gravity.CENTER_HORIZONTAL);
            stallLayout.bottomMargin = Math.round(32 * getResources().getDisplayMetrics().density);
            root.addView(stallText, stallLayout);
            fpsCapBar = new LinearLayout(this);
            fpsCapBar.setOrientation(LinearLayout.VERTICAL);
            fpsCapBar.setBackgroundColor(0xCC000000);
            { int sp = Math.round(10 * getResources().getDisplayMetrics().density); fpsCapBar.setPadding(sp * 2, sp, sp * 2, sp); }
            fpsCapText = new TextView(this);
            fpsCapText.setTextColor(0xFFFFFFFF); fpsCapText.setTextSize(15); fpsCapText.setClickable(false); fpsCapText.setFocusable(false);
            fpsCapBar.addView(fpsCapText);
            fpsCapRetry = new android.widget.Button(this);
            fpsCapRetry.setText(R.string.fps_cap_retry);
            fpsCapRetry.setOnClickListener(v -> fpsCapRetryPressed());
            fpsCapBar.addView(fpsCapRetry);
            fpsCapBar.setVisibility(android.view.View.GONE);
            FrameLayout.LayoutParams fpsCapLayout = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
                android.view.Gravity.BOTTOM | android.view.Gravity.CENTER_HORIZONTAL);
            fpsCapLayout.bottomMargin = Math.round(96 * getResources().getDisplayMetrics().density);   // 停帧那条（32 dp）上方，两条同时在也不叠
            root.addView(fpsCapBar, fpsCapLayout);
            updateFrameRate(getIntent());
        }
        if (gameMode) {   // 加载页盖在虚拟手柄和浮层上面（同 iOS 加载页压过虚拟手柄）；调试面板再提到最上面，调试构建照旧看得到
            loadPage = buildLoadPage(getIntent().getStringExtra(GameActivity.NAME_EXTRA));
            root.addView(loadPage, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
            warmNotice = new TextView(this);
            warmNotice.setTextColor(0xFFFFFFFF); warmNotice.setTextSize(12);
            warmNotice.setBackgroundColor(0x99000000);
            final int warmPad = Math.round(8 * getResources().getDisplayMetrics().density);   // 不另开花括号块：app_ui_wiring_test 按 gameMode 分支里不出现右花括号来核加载页接线
            warmNotice.setPadding(warmPad * 2, warmPad, warmPad * 2, warmPad);
            warmNotice.setVisibility(android.view.View.GONE);
            warmLayout = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
                android.view.Gravity.TOP | android.view.Gravity.CENTER_HORIZONTAL);
            warmLayout.topMargin = Math.round(8 * getResources().getDisplayMetrics().density);
            root.addView(warmNotice, warmLayout);
            panel.bringToFront();
        }
        root.setOnApplyWindowInsetsListener((view, insets) -> {
            android.graphics.Insets bars = insets.getInsets(
                android.view.WindowInsets.Type.systemBars() | android.view.WindowInsets.Type.displayCutout());
            windowInsets[0] = bars.left; windowInsets[1] = bars.top; windowInsets[2] = bars.right; windowInsets[3] = bars.bottom;
            panel.setPadding(pad + windowInsets[0], pad + windowInsets[1], pad + windowInsets[2], pad);
            if (touchPad != null) touchPad.setInsets(windowInsets[0], windowInsets[1], windowInsets[2], windowInsets[3]);
            if (ingameButtons != null) ingameButtons.setInsets(windowInsets[0], windowInsets[1]);
            if (warmLayout != null) warmLayout.topMargin = windowInsets[1] + Math.round(8 * getResources().getDisplayMetrics().density);
            if (warmNotice != null) warmNotice.setLayoutParams(warmLayout);
            placeFrameRate();
            publishSurface();   // insets are part of the window state the renderer sees
            return insets;
        });
        setContentView(root);
        if (!runtimeLoaded) {
            status.setTextColor(0xFFFF5252);
            status.setText("Startup failed: " + runtimeRejected);
            showFailure(PlayerError.text(this, R.string.player_err_start, new IllegalStateException(runtimeRejected)), null);
            return;
        }
        if (gameMode) gameAudioFocus = new GameAudioFocus(this, NativeBridge::setAudioOutputAllowed);
        hostKeyboard = new HostKeyboard(this);
        legacyTextInput = new LegacyTextInput(this);
        dguardNotice = new DguardNotice(this);
        applyGameWindow();
        library = new GameLibrary(getApplicationContext(), new GameLibrary.Listener() {
            @Override public void onStatus(String text) { runOnUiThread(() -> {
                if (isDestroyed()) return;
                games.setText(text);
                if (text.startsWith(getString(R.string.player_err_start))) {   // GameLibrary 起局失败（Game admission failed；原始串已进日志）
                    games.setTextColor(0xFFFF5252);
                    showFailure(text, null);
                }
            }); }
            @Override public void onGameReady(GameSession ready) {
                runOnUiThread(() -> {
                    if (!gameMode || gameStopping || isFinishing() || isDestroyed()) return;
                    if (gameSession == null) {
                        gameSession = ready;
                        try { GameResume.publish(getCacheDir(), android.os.Process.myPid(), ready.spec); }
                        catch (java.io.IOException error) { Log.e("S2Arm", "Game startup failed", error); showFailure(PlayerError.text(MainActivity.this, R.string.player_err_start, error), "Startup failed: " + error); stopGame("session receipt failed", false); return; }
                    }
                    tryStartGame();
                });
            }
        }, gameMode ? getIntent().getStringExtra(GameActivity.TITLE_EXTRA) : null);
        graphicsModePreference = graphicsModeFromIntent(getIntent());
        requestOrientation(getIntent());
        updateTouchPad();
        inputManager = getSystemService(InputManager.class);
        inputManager.registerInputDeviceListener(this, null);
        try {
            coldConsoleMode = consoleModeFromIntent(getIntent(), true);
            coldMirror = mirrorFromIntent(getIntent(), true, gameMode);
            if (gameMode && !NativeBridge.gameRuntimeAvailable())
                throw new IllegalStateException("This APK does not include the game runtime");
            if (gameMode) {
                coldVulkanChoice = vulkanChoice(getIntent(), VulkanDirectChoice.DEFAULT);
                int directError = NativeBridge.configureVulkanDirect(coldVulkanChoice);
                if (directError != 0) throw new IllegalStateException("Graphics mode configuration failed: " + directError);
                Log.i("S2Arm", "Cold Vulkan direct choice: " + VulkanDirectChoice.name(coldVulkanChoice));
                // 镜像开关必须赶在宿主创建前设好（和图形模式同一条冷启动通道）。
                int mirrorError = NativeBridge.configureMirror(coldMirror == BootSpec.Mirror.ON);
                if (mirrorError != 0) throw new IllegalStateException("Mirror switch configuration failed: " + mirrorError);
                Log.i("S2Arm", "Mirror switch: " + coldMirror.value);
                // 缺省开（#573 / #736）：SME 核心（骁龙 8 Elite Gen 5 起）每个信号帧都带 TPIDR2 / ZA 记录，不认就接不住缺页；
                //   这个开关只留给调试时关掉
                boolean inlineSme = getIntent() == null
                    || getIntent().getBooleanExtra("s2arm.experimental_inline_sme_context", true);
                int error = NativeBridge.configureInlineSmeContext(inlineSme);
                if (error != 0) throw new IllegalStateException("Signal context experiment configuration failed: " + error);
                Log.i("S2Arm", "Inline SME signal context experiment: " + inlineSme);
                // R's DMA path preserves target reads by default. An explicit legacy
                // request may confirm it, but disabling it is unsupported.
                if (getIntent() != null && getIntent().hasExtra("s2arm.experimental_dma_preserve_read")) {
                    boolean dmaPreserveRead = getIntent().getBooleanExtra("s2arm.experimental_dma_preserve_read", false);
                    error = NativeBridge.configureDmaPreserveRead(dmaPreserveRead);
                    if (error != 0) throw new IllegalStateException("DMA preserve-read request unsupported: " + error);
                }
                Log.i("S2Arm", "DMA target preserve-read: enabled by default (unless borrowed-read diagnostic is set)");
                boolean boundedRead = getIntent() == null
                    || getIntent().getBooleanExtra("s2arm.bounded_readonly_check", true);
                error = NativeBridge.configureReadonlyRangeCheck(boundedRead);
                if (error != 0) throw new IllegalStateException("Readonly range check configuration failed: " + error);
                Log.i("S2Arm", "Bounded readonly range check: " + boundedRead);
                boolean bufferReadScratch = getIntent() != null
                    && getIntent().getBooleanExtra("s2arm.experimental_buffer_read_scratch", false);
                error = NativeBridge.configureBufferReadScratch(bufferReadScratch);
                if (error != 0) throw new IllegalStateException("Buffer read scratch configuration failed: " + error);
                Log.i("S2Arm", "Buffer read scratch experiment: " + bufferReadScratch);
                boolean ssboOobDiag = getIntent() != null
                    && getIntent().getBooleanExtra("s2arm.diag_ssbo_oob", false);
                error = NativeBridge.configureSsboOobDiag(ssboOobDiag);
                if (error != 0) throw new IllegalStateException("SSBO OOB diagnostic configuration failed: " + error);
                Log.i("S2Arm", "SSBO out-of-window record diagnostic: " + ssboOobDiag);
                boolean profileFreeze = getIntent() != null
                    && getIntent().getBooleanExtra("s2arm.diag_profile_freeze", false);
                error = NativeBridge.configureProfileFreeze(profileFreeze);
                if (error != 0) throw new IllegalStateException("Profile freeze configuration failed: " + error);
                Log.i("S2Arm", "Vulkan translation profile freeze: " + profileFreeze);
                // 拆线程缺省开；true|false（--ez 或 --es）、1|0（--es）显式开 / 关，auto（--es）按上局记录。
                // 每次都显式设 0|1|auto，不留给 native 缺省；别的值报错，不按关处理。
                boolean threadedExtra = getIntent() != null && getIntent().hasExtra(ThreadedRendererConfig.EXTRA);
                String threadedMode = ThreadedRendererConfig.resolve(threadedExtra,
                    threadedExtra ? getIntent().getExtras().get(ThreadedRendererConfig.EXTRA) : null);
                error = NativeBridge.configureThreadedRenderer(threadedMode);
                if (error != 0) throw new IllegalStateException("Threaded renderer configuration failed: " + error);
                Log.i("S2Arm", "Threaded renderer (GPU emulation / Vulkan split): " + threadedMode
                    + (threadedExtra ? " (extra)" : " (default)"));
                // 玩家画质选项（游戏库页「高画质 / 更省电」，缺省更省电）
                boolean highQuality = getSharedPreferences("display", MODE_PRIVATE).getBoolean("quality_high", false);
                error = NativeBridge.configureHighQuality(highQuality);
                if (error != 0) throw new IllegalStateException("Quality configuration failed: " + error);
                Log.i("S2Arm", "Quality: " + (highQuality ? "high" : "saver"));
                // 玩家在游戏库「社区补丁…」里的选择（库页起局时放进 intent）：选过才设 S2A_CPATCH_ON，没选过交运行时按表缺省
                CommunityPatchSettings.apply(getIntent());
                // 游戏库给这款选的游戏语言（库页起局时放进 intent）：选了才设 S2A_SYSTEM_LANGUAGE、记下语言标签，一个进程只设一次。
                // 这一局的 BootSpec 由 onResume 里游戏库的 scanImports 起头去建（GameLibrary 里 applyTo 换标签），在这之后
                GameLanguageSettings.apply(getIntent());
                // 这款的游戏音量（同 iOS 按款 0–100）：不是 100 才设 S2A_AUDIO_VOLUME（共用 runtime/src/game_volume.c），一个进程只设一次
                GameVolumeSettings.apply(this, getIntent());
                // 这款的震动强度档位（同 iOS 按款 0..5，缺省「标准」）：交给原生，手机马达和手柄马达同一档，一个进程只设一次
                GameRumbleSettings.apply(this, getIntent());
                // 金手指（同 iOS 面板，四指菜单进入）：起宿主前登记金手指宿主、设这款的金手指目录；服务层 Cheats.cs 的线程只在登记过的宿主上起
                cheatsDir = CheatsPanel.configure(getFilesDir(), getIntent().getStringExtra(GameActivity.TITLE_EXTRA));
            }
            // Last configuration before host creation; the shared services read this
            // same process environment on their normal startup path.
            if (BuildConfig.DEBUG && getIntent() != null && getIntent().hasExtra(DebugEnvironment.EXTRA)) {
                byte[][] entries = DebugEnvironment.parse(getIntent().getExtras().get(DebugEnvironment.EXTRA));
                int error = NativeBridge.configureDebugEnvironment(entries);
                if (error != 0) throw new IllegalStateException("Debug environment configuration failed: " + error);
            }
            AndroidLdnSettings.apply(this, getIntent());
            host = gameMode ? NativeBridge.createGame()
                : NativeBridge.create(new java.io.File(getFilesDir(), "selftest").getAbsolutePath());
            if (host == 0) throw new IllegalStateException("native host allocation failed");
            capabilities = NativeBridge.loaded().line() + "\n" + NativeBridge.describe(host);
            if (!gameMode) capabilities += "\n" + registerHost();
            NativeBridge.setStopListener(this);
            String game = gameMode ? null : apkGame();
            if (game != null) capabilities += "\n" + game;
            status.setText(capabilities);
            applyTouchPassthrough();
            if (gameMode) phoneFeedback = new PhoneFeedback(this, getSharedPreferences(PREFS, MODE_PRIVATE), MainActivity::gamepadConnected);
            if (gameMode) padFeedback = new PadFeedback(getSharedPreferences(PREFS, MODE_PRIVATE));
            requestDebugLifecycle(getIntent());
        } catch (LinkageError | RuntimeException e) {
            Log.e("S2Arm", "Native host startup failed", e);
            showFailure(PlayerError.text(this, R.string.player_err_start, e), "Startup failed: " + e.getMessage());
        }
    }

    /**
     * Loads libs2arm_android.so before anything native runs (NativeBridge.load is the only entry).
     * A launch that names a development runtime gets exactly that one or none: null when loaded,
     * otherwise the reason, and the APK's library is not loaded in its place.
     */
    private String loadRuntime(android.content.Intent intent) {
        android.content.pm.ApplicationInfo app = getApplicationInfo();
        String requested = requestedRuntime(intent);
        try {
            long start = System.nanoTime();
            RuntimeLibrary library = RuntimeLibrary.select(requested,
                (app.flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0, getFilesDir(), getCodeCacheDir(),
                android.os.Process.myPid(), NativeBridge.loaded(), () -> GameSession.apkSha256(new File(app.sourceDir)));
            if (!library.override()) {
                if (RuntimeLibrary.present(getFilesDir()) > 0)
                    Log.i("S2Arm", "Development runtime libraries in files/" + RuntimeLibrary.DIRECTORY
                        + " are not used: this launch has no " + RuntimeLibrary.EXTRA + " extra");
            } else if (library != NativeBridge.loaded()) {   // main thread: base APK hash + copy, cost on record
                Log.i("S2Arm", "Development runtime checks took " + (System.nanoTime() - start) / 1_000_000 + " ms");
            }
            NativeBridge.load(library, app.sourceDir, app.splitSourceDirs, app.nativeLibraryDir);
            configureRedLogDir();
            configureDiagDir();
            java.io.File externalFiles = getExternalFilesDir(null);
            // 除了外挂驱动，原生收尾也靠这里存下的 files 目录删会话标记的 end（#528 第 15 项，lifecycle_android.c）：
            //   每次装载后都要调、不能挪到起局之后，否则每次正常退局库页都会误报「上一局异常结束」（exit_order_test 守着这一行）
            int gpuDriverRc = NativeBridge.configureGpuDriver(getFilesDir().getAbsolutePath(),
                externalFiles == null ? "" : externalFiles.getAbsolutePath());
            if (gpuDriverRc != 0) Log.w("S2Arm", "自定义驱动目录不可用（errno=" + gpuDriverRc + "）");
            try {
                int frameLogRc = NativeBridge.configureFrameLogDir(getFilesDir().getAbsolutePath());
                if (frameLogRc != 0) Log.w("S2Arm", "frame-log 目录不可用（errno=" + frameLogRc + "）");
            } catch (UnsatisfiedLinkError oldRuntime) {
                Log.w("S2Arm", "运行库不支持 frame-log 文件；仅 logcat 可用");
            }
            LanDiscovery.bind(getApplicationContext());
            return null;
        } catch (RuntimeLibrary.Rejected | LinkageError error) {
            Log.e("S2Arm", "Runtime library load failed: " + error.getMessage(), error);
            return error.getMessage();
        }
    }

    /** RuntimeLibrary.requested for an intent: --es only; another type of the extra is refused, not ignored. */
    private static String requestedRuntime(android.content.Intent intent) {
        boolean has = intent != null && intent.hasExtra(RuntimeLibrary.EXTRA);
        return RuntimeLibrary.requested(has, has ? intent.getStringExtra(RuntimeLibrary.EXTRA) : null);
    }

    /**
     * 红日志目录按当前应用派生（#1357）：默认外部私有目录 getExternalFilesDir(null)，取不到或
     * 预打开失败再退 getFilesDir()。native 只拼 red.log，不写死任何包名。失败只降级到宿主
     * 日志 fd，不阻断启动。
     */
    private void configureRedLogDir() {
        java.io.File external = getExternalFilesDir(null);
        int rc = external == null ? -1 : NativeBridge.configureRedLogDir(external.getAbsolutePath());
        if (rc != 0) rc = NativeBridge.configureRedLogDir(getFilesDir().getAbsolutePath());
        if (rc != 0) Log.w("S2Arm", "red.log 落盘目录不可用（errno=" + rc + "）；致命原因仍写宿主日志");
    }

    /**
     * GS+遮挡查询运行时探测（#1456）：把结果目录、known-bad 名单文本、版本号
     * 与探测助手路径交给 native；探测本体在原生图形选择前由 native 逐臂
     * posix_spawn 该助手执行，结果文件供能力层读。名单缺失时探测仍跑（9000
     * 这类设备会由 occ 臂实测出 unsupported），但缺名单会让它真撞一次
     * DEVICE_LOST，所以要记警告。
     */
    private void configureCapProbe() {
        String badlist = "";
        try (java.io.InputStream in = getAssets().open("capprobe/known-bad.txt")) {
            byte[] buf = new byte[8192];
            int n = in.read(buf);
            badlist = n > 0 ? new String(buf, 0, n, java.nio.charset.StandardCharsets.UTF_8) : "";
        } catch (java.io.IOException e) {
            Log.w("S2Arm", "capprobe: known-bad.txt asset unavailable: " + e);
        }
        String version = "";
        try {
            version = getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (android.content.pm.PackageManager.NameNotFoundException e) {
            Log.w("S2Arm", "capprobe: app version unavailable: " + e);
        }
        NativeBridge.configureCapProbe(
            new java.io.File(getFilesDir(), "capprobe").getAbsolutePath(), badlist, version,
            capProbeHelperPath());
    }

    /**
     * 探测助手按 lib/<abi>/libs2a_capprobe.so 打进 APK（jniLibs 源目录——AGP 只打包
     * shared library，可执行件借 lib*.so 名字；STORED+16 KB 页对齐留在包内）。
     * 返回给 native 的不是落盘路径而是「APK 内 spec」：
     * {@code <sourceDir>!/lib/arm64-v8a/libs2a_capprobe.so}——native 以系统
     * linker64 为 exec 目标 posix_spawn 它（bionic Android 10 起认 apk!/ 路径，
     * 库按普通 .so 从包内映射）。exec 落在系统文件上，不受应用私有目录
     * execute_no_trans 禁令限制，也不要求全包 extractNativeLibs（#1482：
     * files/ 解包 exec 真机 exit:127；nativeLibraryDir 落盘方案改全局打包，
     * owner 否决）。包文件不存在时返回 ""，native 按 helper-unset 报
     * error 行——指纹不可得、探测跳过，方向安全。
     */
    private String capProbeHelperPath() {
        java.io.File apk = new java.io.File(getApplicationInfo().sourceDir);
        if (!apk.isFile()) {
            Log.w("S2Arm", "capprobe: apk missing at " + apk.getAbsolutePath());
            return "";
        }
        return apk.getAbsolutePath() + "!/lib/arm64-v8a/libs2a_capprobe.so";
    }

    /**
     * 直连编译诊断目录（F4.1）：外部私有目录 getExternalFilesDir(null) 下的
     * direct-diagnostics，adb pull 免 run-as——编译请求/结果封套的现场实据直接可取。
     * 取不到或注入失败只告警，诊断仍走会话内部目录。
     */
    private void configureDiagDir() {
        java.io.File external = getExternalFilesDir(null);
        int rc = external == null ? -1 : NativeBridge.configureDiagDir(external.getAbsolutePath());
        if (rc != 0) Log.w("S2Arm", "直连诊断外部目录不可用（errno=" + rc + "）；诊断仍写会话内部目录");
    }

    // HostApi (A2): the core reads language / region / time zone from the session's BootSpec values,
    // never from the system later; the display table follows the window lease. Diagnostics retain
    // handheld. Games freeze the optional cold-start mode with their BootSpec below.
    private String registerHost() {
        BootSpec spec = new BootSpec();
        BootSpecSource.user(spec);
        android.util.DisplayMetrics metrics = getResources().getDisplayMetrics();
        return NativeBridge.registerHost(spec.user.language, spec.user.region == null ? "" : spec.user.region, spec.user.timezone,
            Math.round(metrics.xdpi), Math.round(metrics.ydpi), spec.consoleMode.nativeValue);
    }

    private void observeBootForStageWatchdog() {
        if (observedBootCount || !BuildConfig.DEBUG || !DebugGate.open() ||
                debugSystemInt("debug.s2a.nvk_stage_watchdog") == 0) return;
        observedBootCount = true;
        try {
            int current = android.provider.Settings.Global.getInt(getContentResolver(),
                android.provider.Settings.Global.BOOT_COUNT, -1);
            android.content.SharedPreferences prefs = getSharedPreferences("stage_watchdog", MODE_PRIVATE);
            int previous = prefs.getInt("boot_count", -1);
            Log.i("S2Arm", "stage-watchdog boot=" + LastSession.bootRelation(previous, current) +
                " previous_observed=" + previous + " current=" + current);
            if (current >= 0 && previous != current && !prefs.edit().putInt("boot_count", current).commit())
                Log.w("S2Arm", "stage-watchdog could not persist boot count");
        } catch (RuntimeException unavailable) {
            Log.w("S2Arm", "stage-watchdog boot=unknown", unavailable);
        }
    }

    private static int debugSystemInt(String key) {
        try {
            Class<?> properties = Class.forName("android.os.SystemProperties");
            Object value = properties.getMethod("get", String.class).invoke(null, key);
            return value instanceof String ? Integer.parseInt((String) value) : 0;
        } catch (ReflectiveOperationException | NumberFormatException ignored) {
            return 0;
        }
    }

    private void tryStartGame() {
        if (!gameMode || gameStopping || host == 0 || gameSession == null) return;
        exportPreviousShaderCache();
        android.view.Display display = surface.getDisplay();
        android.util.DisplayMetrics metrics = getResources().getDisplayMetrics();
        float refresh = display == null ? 0 : display.getRefreshRate();
        // Test lever: let the guest window/framebuffer use a lower render size while the Surface stays full.
        // The backend still presents to the real Surface; this only changes what the guest is told.
        int renderW = debugSystemInt("debug.s2a.render_width");
        int renderH = debugSystemInt("debug.s2a.render_height");
        int beginW = renderW > 0 && renderH > 0 ? renderW : surfaceWidth;
        int beginH = renderW > 0 && renderH > 0 ? renderH : surfaceHeight;
        try {
            GameSession.FrozenStart frozen = gameSession.begin(resumed, surface.getHolder().getSurface().isValid(),
                beginW, beginH, metrics.densityDpi, refresh, coldConsoleMode,
                graphicsModePreference);
            if (frozen == null) return;
            String registered = NativeBridge.registerHost(frozen.language, frozen.region, frozen.timezone,
                Math.round(metrics.xdpi), Math.round(metrics.ydpi), frozen.nativeConsoleMode());
            if (!registered.startsWith("HostApi v1")) throw new IllegalStateException(registered);
            try (java.io.OutputStream out = new java.io.FileOutputStream(
                    new java.io.File(getCacheDir(), "boot-spec-" + frozen.titleId + ".json"))) {
                out.write(frozen.bootJson.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
            // Next to this session's host log and metrics (state dir): which library runs, bound by PID, for
            // metrics.py and receipts (a dev-override session is no reading).
            java.io.File marker = new java.io.File(frozen.stateDir, "runtime-library.json");
            java.io.File markerTmp = new java.io.File(frozen.stateDir, "runtime-library.json.tmp");
            try (java.io.OutputStream out = new java.io.FileOutputStream(markerTmp)) {
                out.write(("{\"pid\": " + android.os.Process.myPid() + ", \"sessionId\": \"" + frozen.sessionId
                    + "\", \"runtimeLibrary\": " + NativeBridge.loaded().json() + "}\n")
                    .getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
            if (!markerTmp.renameTo(marker)) throw new java.io.IOException("cannot write " + marker);
            for (java.util.Map.Entry<String, String> module : frozen.moduleSha256.entrySet())
                Log.i("S2Arm", "Admitted module " + module.getKey() + " sha256=" + module.getValue()
                    + " source=" + (frozen.assetRoot.isEmpty() ? "revision" : "apk-asset"));
            int count = frozen.modules.size();
            String[] names = new String[count], images = new String[count], fixups = new String[count];
            String[] gates = new String[count], widen = new String[count];
            for (int i = 0; i < count; i++) {
                BootContract.Module module = frozen.modules.get(i);
                names[i] = module.name; images[i] = module.image; fixups[i] = module.fixups;
                gates[i] = module.gates; widen[i] = module.widen;
            }
            configureCapProbe();
            prepareGuestDisk(frozen.titleId);
            // 直连安全网的宿主标识：dguard 记录按（程序号、出包指纹、宿主版本）认包，换宿主从 0 数
            NativeBridge.setHostBuild(BuildConfig.VERSION_NAME);
            int rc = NativeBridge.startGame(host, getAssets(), frozen.assetRoot,
                names, images, fixups, gates, widen, frozen.npdmPath,
                frozen.revisionDir, frozen.stateDir, frozen.programId,
                frozen.bootJson, frozen.nativeConsoleMode(), frozen.modePreference,
                frozen.graphicsDescriptor);
            if (rc != 0) throw new IllegalStateException("game launch rejected: " + rc);
            Log.i("S2Arm", "Game startup accepted: " + frozen.titleId + " session " + frozen.sessionId
                + " consoleMode " + frozen.consoleMode.value);
            // 逐驱动审计：已知坏驱动只在日志里点名，不阻断开局（同 Peanuts KnownDrivers 的口径）。
            String badDriver = GpuDriverImport.knownBadSelected(this);
            if (badDriver != null)
                Log.w("S2Arm", "[auto] known-bad driver selected: " + badDriver + " (rendering may be broken)");
            if (gameSession.bootTiming != null && gameSession.bootTiming.readyNanos != 0)
                Log.d("S2ArmBootTiming", "phase=ready_to_accepted ns="
                    + (System.nanoTime() - gameSession.bootTiming.readyNanos));
            GameSessionService.begin(this);
            gameLifecycle("started");
            saveAtomicProbe.postDelayed(saveAtomicSample, 1000);   // 存档原子提交判定（共用 direct_prompt.c）
            panel.setVisibility(android.view.View.GONE);
            if (loadPage != null) loadPage.setVisibility(android.view.View.GONE);   // 起局已受理：收起加载页，接着出游戏画面
            startWarmNotice();
        } catch (java.io.IOException | RuntimeException | LinkageError error) {
            Log.e("S2Arm", "Game startup failed", error);
            showFailure(PlayerError.text(this, R.string.player_err_start, error), "Startup failed: " + error);
            stopGame("game startup failed", false);
        }
    }

    /** 开局预热提示：由已有的 warmProgress + WarmLine 出文本；编完（行变 null）自动收起，最长 3 分钟。 */
    private void startWarmNotice() {
        if (warmNotice == null) return;
        warmTicks = 0;
        warmSeen = false;
        warmStartedAt = android.os.SystemClock.elapsedRealtime();
        warmProbe.removeCallbacksAndMessages(null);
        warmProbe.post(warmTick);
    }

    private final Runnable warmTick = new Runnable() {
        @Override public void run() {
            if (warmNotice == null || isFinishing() || isDestroyed()) return;
            long[] p = null;
            try { p = NativeBridge.warmProgress(); } catch (UnsatisfiedLinkError | RuntimeException ignored) { }
            String line = WarmLine.line(p, getString(R.string.warm_progress), getString(R.string.warm_title),
                getString(R.string.warm_eta_seconds), getString(R.string.warm_eta_minutes), getString(R.string.warm_first));
            long alive = android.os.SystemClock.elapsedRealtime() - warmStartedAt;
            if (line != null) {
                warmSeen = true;
                warmTicks++;
                warmNotice.setText(line);
                warmNotice.setVisibility(android.view.View.VISIBLE);
            }
            boolean more = line != null ? warmTicks < 180 : (!warmSeen && alive < 30_000);
            if (more) warmProbe.postDelayed(this, 1000);
            else { warmNotice.setVisibility(android.view.View.GONE); warmProbe.removeCallbacks(this); }
        }
    };

    /** 游戏局的加载页（同 iOS ios/loadpage.m 之后启动的样子）：黑底居中，游戏名 + 转圈 + 「正在启动…」；名字没带来就只有后两样。 */
    private LinearLayout buildLoadPage(String name) {
        float dp = getResources().getDisplayMetrics().density;
        LinearLayout page = new LinearLayout(this);
        page.setOrientation(LinearLayout.VERTICAL);
        page.setGravity(android.view.Gravity.CENTER);
        page.setBackgroundColor(Color.BLACK);
        page.setClickable(true);   // 加载时点不到下面的虚拟手柄
        int side = Math.round(32 * dp);
        page.setPadding(side, side, side, side);
        if (name != null && !name.isEmpty()) {
            TextView title = new TextView(this);
            title.setText(name); title.setTextColor(Color.WHITE); title.setTextSize(20);
            title.setTypeface(android.graphics.Typeface.DEFAULT_BOLD); title.setGravity(android.view.Gravity.CENTER); title.setMaxLines(2);
            page.addView(title, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        }
        loadSpinner = new android.widget.ProgressBar(this);
        LinearLayout.LayoutParams spin = new LinearLayout.LayoutParams(Math.round(32 * dp), Math.round(32 * dp));
        spin.topMargin = Math.round(22 * dp);
        page.addView(loadSpinner, spin);
        loadText = new TextView(this);
        loadText.setText(R.string.load_starting); loadText.setTextColor(0xB3FFFFFF); loadText.setTextSize(15);
        loadText.setGravity(android.view.Gravity.CENTER);
        LinearLayout.LayoutParams line = new LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        line.topMargin = Math.round(14 * dp);
        page.addView(loadText, line);
        return page;
    }

    /** 起局失败 / 停局原因：玩家在加载页上看玩家句（做什么没成 + 原因 + 下一步，转圈收起）；调试面板（诊断应用 / 调试构建）照旧显示，debug 非空时换成调试串。 */
    private void showFailure(String player, String debug) {
        if (debug != null) { status.setTextColor(0xFFFF5252); status.setText(debug); }
        if (debugPanel) panel.setVisibility(android.view.View.VISIBLE);
        if (loadPage == null) return;
        loadSpinner.setVisibility(android.view.View.GONE);
        loadText.setTextColor(0xFFFF8A80);
        loadText.setText(player);
        loadPage.setVisibility(android.view.View.VISIBLE);
    }

    private void stopGame(String why, boolean normal) { stopGame(why, normal, normal); }

    // normal 只表示“这是一次正常收局”（用户/游戏主动停止），异常清理（启动失败、
    // Activity 被销毁但没有正常结束会话）不能清 attempt 锁，否则下一局 AUTO 会误回 direct。
    // cleanEnd（#528 第 15 项）：玩家或游戏自己结束了这一局，会话标记写成 end（干净收尾、待原生确认）。
    //   原生优雅收尾走到最后一步才删它（lifecycle_android.c 的 s2a_sesmark_clear_home）；收尾中途失败或被兜底结束时 end 留着，
    //   库页照样提示。运行时报错停局（HostApi 低内存 / 显卡设备丢失 / 不可恢复错误）也是 normal，但不算干净收尾，标记留着 fg。
    //   没有原生宿主（host == 0）就没有这一局的标记，也没有原生收尾来删 end：不动标记。
    private void stopGame(String why, boolean normal, boolean cleanEnd) {
        if (!gameMode || gameStopping) return;
        gameStopping = true;
        GameSessionService.end();
        if (cleanEnd && host != 0) sessionMark(LastSession.ENDING);
        if (frameRate != null) frameRate.setResumed(false);
        saveAtomicProbe.removeCallbacks(saveAtomicSample);
        if (gameAudioFocus != null) gameAudioFocus.pause();
        try { GameResume.clear(getCacheDir()); }
        catch (java.io.IOException error) { Log.e("S2Arm", "Cannot retire active session receipt", error); }
        gameLifecycle("stop-requested");
        if (surface != null) surface.setKeepScreenOn(false);
        maybeExportShaderCache("session");
        if (gameSession != null) gameSession.stop();
        lifecycleProbe.removeCallbacks(playtimeTick);
        // 游玩时间收局前落盘：原生收尾以 _exit 结束进程；收局路径 lifecycle.c 按 dlsym(RTLD_DEFAULT) 找它，安卓单库里不靠它（见坑记录同名一节）
        if (host != 0) NativeBridge.flushPlaytime();
        // 先让原生收尾在 Surface 仍然有效时开始：Activity 一 finish，BufferQueue 就撤销，
        // GPU/present fence 的排空会和 surfaceDestroyed 抢同一份资源（真机上表现为收尾超时或崩溃）。
        // 进程最终由原生 _exit 结束；这里的延迟 finish 只是「原生没能结束进程」时的兜底。
        if (host != 0) NativeBridge.stopGame(host, why, normal);
        else if (this instanceof GameActivity) android.os.Process.killProcess(android.os.Process.myPid());
        // 原生收尾有自己的硬预算并会 _exit；这里只兜底「原生没能结束进程」的情况。
        // 提前 finish 会撤销 BufferQueue，surfaceDestroyed 的 1 秒期限随即打断正在排空的 GPU 收尾。
        new android.os.Handler(android.os.Looper.getMainLooper()).postDelayed(this::finishAndRemoveTask, 10000);
    }

    // #528 第 15 项：会话标记（LastSession，iOS sesdiag.c 的安卓侧），库页读它决定要不要提示「上一局异常结束」。
    //   只在真有一局时写（游戏进程、有原生宿主、没在收局）：回前台 fg、进后台 bg。收局中不再改：干净收尾已写 end（原生收尾走完才删），异常收尾留着 fg。
    private void markSession(boolean foreground) {
        if (!gameMode || !runtimeLoaded || host == 0 || gameStopping) return;
        sessionMark(foreground ? LastSession.FOREGROUND : LastSession.BACKGROUND);
    }
    // #3088：游戏内存后备（GuestDisk）。必须在 startGame 之前：原生侧第一次建后备时读 files/guest-disk.enabled。
    //   读一次系统退出记录（一次 binder 调用）；取不到记录或写不了文件就照旧 memfd，不挡起局。
    private void prepareGuestDisk(String titleId) {
        String[] processes = new String[0];
        long[] timestamps = new long[0];
        int[] reasons = new int[0], importance = new int[0];
        try {
            android.app.ActivityManager am = getSystemService(android.app.ActivityManager.class);
            java.util.List<android.app.ApplicationExitInfo> exits = am == null ? java.util.List.of()
                : am.getHistoricalProcessExitReasons(getPackageName(), 0, DiagnosticExits.MAX_RECORDS);
            int n = exits.size();
            processes = new String[n]; timestamps = new long[n]; reasons = new int[n]; importance = new int[n];
            for (int i = 0; i < n; i++) {
                android.app.ApplicationExitInfo e = exits.get(i);
                processes[i] = e.getProcessName(); timestamps[i] = e.getTimestamp();
                reasons[i] = e.getReason(); importance[i] = e.getImportance();
            }
        } catch (RuntimeException unavailable) {
            Log.w("S2Arm", "Exit records unavailable for the guest memory backing choice", unavailable);
        }
        try {
            boolean file = GuestDisk.prepare(getFilesDir(), titleId, System.currentTimeMillis(),
                getPackageName() + ":game", processes, timestamps, reasons, importance);
            Log.i("S2Arm", "Guest memory backing requested: " + (file
                ? "file (a previous session of this game was ended for low memory in the foreground)" : "memfd"));
        } catch (java.io.IOException | RuntimeException error) {
            Log.e("S2Arm", "Guest memory backing choice failed, memfd", error);
            //noinspection ResultOfMethodCallIgnored: absent is the wanted state too
            new java.io.File(getFilesDir(), GuestDisk.MARKER).delete();
        }
    }
    private void sessionMark(int state) {
        try { LastSession.mark(getFilesDir(), state); }
        catch (java.io.IOException | RuntimeException error) { Log.e("S2Arm", "Session mark failed", error); }
    }

    // Per-game APK (tools/game_apk.py): the game this app was built for, and a load check of the
    // rewritten modules it carries. null for the diagnostic app, which carries none.
    private String apkGame() {
        java.util.Properties game = new java.util.Properties();
        try (java.io.InputStream in = getAssets().open("game/game.properties")) {
            game.load(in);
        } catch (java.io.IOException e) {
            return null;
        }
        Log.i("S2Arm", "Game in this APK: " + game.getProperty("titleId") + " (" + getPackageName() + ")");
        return "Game in this APK: " + game.getProperty("name") + " " + game.getProperty("version") + " ["
            + game.getProperty("titleId") + "]; " + NativeBridge.checkAssetModules(getAssets(), "game/modules");
    }

    @Override protected void onResume() {
        super.onResume(); resumed = true;
        // A rejected cold-start configuration never owns a native game host.
        // Do not acquire the game storage lease for a session that cannot start.
        if (!runtimeLoaded || (gameMode && host == 0)) return;
        markSession(true);
        if (gameMode && !gameStopping && gameAudioFocus != null) gameAudioFocus.resume();
        hostKeyboard.resume();
        legacyTextInput.resume();
        dguardNotice.resume();
        frameRate.setResumed(!gameStopping);
        if (touchPad != null) touchPad.setRunning(true);
        current = this;
        applyGameWindow();
        library.scanImports();   // report the library; imports require an explicit staging target
        if (host != 0) NativeBridge.setForeground(host, true);   // the window, if any, is still the render thread's
        if (powerSampler != null) powerSampler.start();
        if (systemTuning != null) systemTuning.start();
        if (powerState != null) powerState.start();
        if (phoneFeedback != null) phoneFeedback.resume();   // settings + rotation before the game can ask for six-axis
        if (padFeedback != null) padFeedback.resume();
        tryStartGame();
        if (gameMode) { lifecycleProbe.removeCallbacks(playtimeTick); lifecycleProbe.postDelayed(playtimeTick, 10000); }
        if (gameMode && host != 0 && !gameStopping && getIntent().getBooleanExtra(GameActivity.LIFECYCLE_TEST_EXTRA, false)
                && (getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0) {
            lastLifecyclePresent = NativeBridge.gamePresentCount();
            lifecycleProbe.postDelayed(lifecycleSample, 100);
        }
    }
    // Test opt-in only: a real newly queued present is stronger than startGame's worker-accepted receipt.
    private void sampleLifecyclePresent() {
        if (!resumed || !gameMode || !runtimeLoaded || host == 0 || gameStopping) return;
        long count = NativeBridge.gamePresentCount();
        if (count > lastLifecyclePresent) {
            lastLifecyclePresent = count;
            gameLifecycle("presented " + count);
        }
        lifecycleProbe.postDelayed(lifecycleSample, 100);
    }
    @Override protected void onPause() {
        resumed = false;
        backExitGuard.reset();
        if (backExitToast != null) { backExitToast.cancel(); backExitToast = null; }
        markSession(false);
        if (gameAudioFocus != null) gameAudioFocus.pause();
        if (legacyTextInput != null) legacyTextInput.pause();
        if (dguardNotice != null) dguardNotice.pause();
        lifecycleProbe.removeCallbacks(lifecycleSample);
        lifecycleProbe.removeCallbacks(playtimeTick);
        if (runtimeLoaded) {
            clearInput();
            if (touchPad != null) touchPad.setRunning(false);
            hostKeyboard.pause();
            frameRate.setResumed(false);
            // Rendering stops; the surface stays with the render thread until surfaceDestroyed.
            if (host != 0) NativeBridge.setForeground(host, false);
            if (gameMode && host != 0) NativeBridge.flushPlaytime();   // 进后台落盘：之后失焦不再计时（同 iOS 进后台）
        }
        if (powerSampler != null) powerSampler.stop();
        if (systemTuning != null) systemTuning.stop();
        if (powerState != null) powerState.stop();
        if (phoneFeedback != null) phoneFeedback.pause();
        if (padFeedback != null) padFeedback.pause();
        super.onPause();
    }
    // #48 P8：PowerStateSampler 的出口（只在 onResume 之后跑，库被拒时 powerState 不会启动；这里再守一次）
    private void reportPowerState(int thermal, boolean save) {
        if (!runtimeLoaded) return;
        Log.i("S2Arm", "power-state thermal=" + thermal + " power-save=" + save);
        NativeBridge.setPowerState(thermal, save);
    }
    // 直连安全网（共用 dguard.c）：游戏前台跑时收到内存告警记一次失败证据（后台被杀不算崩；
    // 进后台停表在 setForeground 那侧）。RUNNING_LOW/CRITICAL = 前台可见压力，MODERATE 太常见不计。
    private void dguardMemoryWarning() {
        if (gameMode && gameSession != null && runtimeLoaded) NativeBridge.memoryWarning();
    }
    @Override public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        if (level == ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW
                || level == ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL) dguardMemoryWarning();
    }
    @Override public void onLowMemory() {
        super.onLowMemory();
        dguardMemoryWarning();   // 旧接口仍可能派到前台告警，同一条证据
    }
    @Override protected void onSaveInstanceState(Bundle state) {
        super.onSaveInstanceState(state);
        if (touchExport != null) state.putByteArray("touchLayoutExport", touchExport);
        if (pendingDiagnosticSave != null) state.putString("pendingDiagnosticSave", pendingDiagnosticSave);
    }

    @Override protected void onActivityResult(int request, int result, android.content.Intent data) {
        super.onActivityResult(request, result, data);
        if (!runtimeLoaded) return;   // 运行库被拒的冷启动没有触屏层也没有库：两种结果都不处理
        if (request == SAVE_DIAGNOSTICS) {
            String name = pendingDiagnosticSave;
            pendingDiagnosticSave = null;
            if (result == RESULT_OK && data != null && data.getData() != null && name != null)
                DiagnosticExportFlow.save(this, data.getData(), name, this::toast);
            return;
        }
        if (request == PICK_TOUCH_LAYOUT || request == EXPORT_TOUCH_LAYOUT) {
            byte[] exported = touchExport;
            touchExport = null;
            if (result != RESULT_OK || data == null || data.getData() == null) return;
            try {
                if (request == PICK_TOUCH_LAYOUT) {
                    byte[] bytes;
                    try (java.io.InputStream input = getContentResolver().openInputStream(data.getData())) {
                        bytes = TouchLayoutStore.readImport(input);
                    }
                    touchPad.setLayout(touchLayouts.importLayout(bytes));
                } else {
                    if (exported == null) exported = touchLayouts.exportBytes(touchPad.pad().layoutModel());
                    try (java.io.OutputStream output = getContentResolver().openOutputStream(data.getData(), "wt")) {
                        if (output == null) throw new java.io.IOException(getString(R.string.touch_layout_document_unavailable));
                        output.write(exported);
                    }
                }
                android.widget.Toast.makeText(this, request == PICK_TOUCH_LAYOUT
                    ? R.string.touch_layout_imported : R.string.touch_layout_exported, android.widget.Toast.LENGTH_LONG).show();
            } catch (java.io.IOException | IllegalArgumentException | SecurityException error) {
                touchTransferFailed(request == PICK_TOUCH_LAYOUT, error);
            }
            return;
        }
        if (request == CheatsPanel.PICK) {
            if (cheatsDir == null) return;
            java.util.List<android.net.Uri> picked = new java.util.ArrayList<>();
            if (result == RESULT_OK && data != null) {
                if (data.getClipData() != null)
                    for (int i = 0; i < data.getClipData().getItemCount(); i++) picked.add(data.getClipData().getItemAt(i).getUri());
                else if (data.getData() != null) picked.add(data.getData());
            }
            importCheats(picked);
            return;
        }
        if (request == PICK_PACKAGE && result == RESULT_OK && data != null && data.getData() != null)
            library.importTree(data.getData());
    }

    // ---- 金手指面板（CheatsPanel）：四指菜单进入；导入走系统文件选择器（可多选），选完回到面板 ----
    private void showCheats() {
        if (cheatsDir == null || isFinishing()) return;
        if (cheats == null) cheats = new CheatsPanel(this, cheatsDir, this::pickCheats);
        cheats.show();
    }

    private void pickCheats() {
        android.content.Intent intent = new android.content.Intent(android.content.Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(android.content.Intent.CATEGORY_OPENABLE);
        intent.putExtra(android.content.Intent.EXTRA_ALLOW_MULTIPLE, true);
        intent.setType("text/*");
        try {
            try {
                startActivityForResult(intent, CheatsPanel.PICK);
            } catch (android.content.ActivityNotFoundException noTextPicker) {
                intent.setType("*/*");
                startActivityForResult(intent, CheatsPanel.PICK);
            }
        } catch (android.content.ActivityNotFoundException error) {
            Log.e("S2Arm", "Cheats picker unavailable: " + error.getMessage());   // 原始串只进日志
            new android.app.AlertDialog.Builder(this).setTitle(R.string.cheats_import_failed)
                .setMessage(R.string.file_picker_missing).setPositiveButton(android.R.string.ok, null).show();
        }
    }

    /** 选中的文件原样拷进这款的金手指目录（后台读写），然后回到面板；有没拷成的一并说。 */
    private void importCheats(java.util.List<android.net.Uri> picked) {
        java.nio.file.Path dir = cheatsDir.toPath();
        android.content.ContentResolver resolver = getContentResolver();
        new Thread(() -> {
            java.util.List<String> bad = new java.util.ArrayList<>();
            for (android.net.Uri uri : picked) {
                String name = displayName(resolver, uri), why;
                try {
                    why = Cheats.importFile(dir, name, resolver.openInputStream(uri));
                } catch (java.io.IOException | SecurityException | IllegalArgumentException error) {
                    why = String.valueOf(error.getMessage());
                }
                if (why != null) bad.add(getString(R.string.cheats_import_bad_item, name, why));
                else Log.i("S2Arm", "Cheats: imported " + Cheats.importName(name));
            }
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed()) return;
                showCheats();
                if (!bad.isEmpty())
                    new android.app.AlertDialog.Builder(this).setTitle(R.string.cheats_import_failed)
                        .setMessage(String.join("\n", bad)).setPositiveButton(android.R.string.ok, null).show();
            });
        }, "s2a-cheats-import").start();
    }

    private static String displayName(android.content.ContentResolver resolver, android.net.Uri uri) {
        try (android.database.Cursor c = resolver.query(uri, new String[] {android.provider.OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) return c.getString(0);
        } catch (RuntimeException ignored) {
            // 取不到名字就用路径最后一段
        }
        String last = uri.getLastPathSegment();
        return last != null ? last : "cheat";
    }
    @Override protected void onNewIntent(android.content.Intent intent) {
        DebugGate.scrub(intent);
        super.onNewIntent(intent);
        if (!gameMode && DebugStopForward.forwardStop(this, intent)) return;
        if (gameMode && intent != null && intent.hasExtra(GameResume.EXTRA)
                && (gameStopping || gameSession == null || !gameSession.spec.sessionId.equals(intent.getStringExtra(GameResume.EXTRA)))) {
            android.widget.Toast.makeText(this, "Game resume refused: session is retiring or changed", android.widget.Toast.LENGTH_LONG).show();
            return;
        }
        if (!runtimeLoaded) {   // nothing native runs; only the finish request is honoured
            if (intent != null && intent.getBooleanExtra("s2arm.finish", false)) finishAndRemoveTask();
            return;
        }
        // The library is bound to the process: a launch (singleTop) asking for another one, or for none while a
        // development library runs, is refused and ends this session instead of silently keeping the old one.
        // Control intents (only CONTROL_EXTRAS) steer the running session whatever library it runs.
        android.os.Bundle extras = intent == null ? null : intent.getExtras();
        boolean launch = RuntimeLibrary.isLaunch(extras == null ? java.util.Collections.emptySet() : extras.keySet(),
            CONTROL_EXTRAS);
        String requested = requestedRuntime(intent);
        if (launch && !NativeBridge.loaded().selectedBy(requested)) {
            String why = "Runtime library mismatch: this process runs \"" + NativeBridge.loaded().line()
                + "\", the launch asks for " + (requested == null ? "the APK's library" : RuntimeLibrary.EXTRA + "=" + requested)
                + "; cold start needed";
            Log.e("S2Arm", why);
            panel.setVisibility(android.view.View.VISIBLE);
            status.setTextColor(0xFFFF5252);
            status.setText(why);
            if (gameMode) stopGame("runtime library mismatch", true);
            else finish();
            return;
        }
        if (gameMode && intent != null && intent.hasExtra(GameActivity.TITLE_EXTRA)) {
            String incoming = intent.getStringExtra(GameActivity.TITLE_EXTRA);
            if (!java.util.Objects.equals(incoming, getIntent().getStringExtra(GameActivity.TITLE_EXTRA))) {
                if (intent.getBooleanExtra(GameActivity.SWITCH_EXTRA, false)) {   // 玩家在库页确认过：正常收局（存档照常），库页等进程退出再起新款
                    Log.i("S2Arm", "player switched to " + incoming + "; stopping the running game");
                    stopGame("player switched game", true);
                    return;
                }
                status.setTextColor(0xFFFF5252);
                status.setText("Game launch refused: previous session still owns this process; exit it first");
                panel.setVisibility(android.view.View.VISIBLE);
                return;
            }
        }
        if (gameMode && intent != null && intent.hasExtra(GameActivity.ICON_RESUME_EXTRA))
            Log.i("S2Arm", "icon resume: existing session kept (control intent)");
        try {
            if (BuildConfig.DEBUG && intent != null && intent.hasExtra(DebugEnvironment.EXTRA))
                throw new IllegalStateException("Debug environment requires a fresh process");
            consoleModeFromIntent(intent, false);
            if (intent != null && intent.hasExtra("s2arm.experimental_dma_preserve_read"))
                throw new IllegalStateException("DMA preserve-read request requires a cold start");
            if (intent != null && intent.hasExtra(VULKAN_DIRECT_EXTRA)
                    && vulkanChoice(intent, coldVulkanChoice) != coldVulkanChoice)
                throw new IllegalStateException("Graphics mode is frozen; use a cold start");
            if (intent != null && intent.hasExtra(MIRROR_EXTRA))
                throw new IllegalStateException("Mirror switch is frozen; use a cold start");
        } catch (RuntimeException error) {
            Log.e("S2Arm", "Console mode change rejected", error);
            status.setText(error.getMessage());
            android.widget.Toast.makeText(this, error.getMessage(), android.widget.Toast.LENGTH_LONG).show();
        }
        requestOrientation(intent); requestDebugLifecycle(intent);
        updateFrameRate(intent);
    }

    private void updateFrameRate(android.content.Intent intent) {
        android.content.SharedPreferences prefs = getSharedPreferences("display", MODE_PRIVATE);
        if (intent != null && intent.hasExtra("s2arm.fps")) {
            String value = intent.getStringExtra("s2arm.fps");
            if ("on".equals(value) || "off".equals(value))
                prefs.edit().putBoolean("fps", "on".equals(value)).apply();
        }
        if (intent != null && intent.hasExtra("s2arm.fps_pos")) {   // 0 上中 / 1 左上 / 2 右上 / 3 左下 / 4 右下，同库页位置下拉
            String value = intent.getStringExtra("s2arm.fps_pos");
            if (value != null && value.matches("[0-4]")) prefs.edit().putInt("fps_pos", Integer.parseInt(value)).apply();
        }
        frameRate.setEnabledForGame(gameMode && prefs.getBoolean("fps", false));
        placeFrameRate();
    }

    // FPS 浮层停靠（#2993）：上中 / 四角，偏好 display/fps_pos；只让开系统栏 / 刘海所在那两边
    private void placeFrameRate() {
        if (fpsLayout == null) return;
        int pos = PerfBrief.position(getSharedPreferences("display", MODE_PRIVATE).getInt("fps_pos", PerfBrief.POS_TOP));
        fpsLayout.gravity = FrameRateOverlay.gravity(pos);
        boolean bottom = PerfBrief.atBottom(pos);
        fpsLayout.topMargin = bottom ? 0 : windowInsets[1];
        fpsLayout.bottomMargin = bottom ? windowInsets[3] : 0;
        fpsLayout.leftMargin = pos == PerfBrief.POS_TOP_START || pos == PerfBrief.POS_BOTTOM_START ? windowInsets[0] : 0;
        fpsLayout.rightMargin = pos == PerfBrief.POS_TOP_END || pos == PerfBrief.POS_BOTTOM_END ? windowInsets[2] : 0;
        if (frameRate != null) frameRate.setLayoutParams(fpsLayout);
    }

    /** 安卓只走直连（与 iOS 对齐）：不给、auto、direct 都按直连（2）起。
     * 原先 auto（0）在上一局直连没正常结束、或直连准备失败时会悄悄改走通用后端，问题被盖住；
     * 现在直连出问题就按直连的失败处理（直连安全网计数与提示），不换路。generic 不再是可选项，给了记一行错误、仍按直连。 */
    private static int graphicsModeFromIntent(android.content.Intent intent) {
        String value = intent == null ? null : intent.getStringExtra("s2arm.graphics_mode");
        if (value == null || value.isEmpty() || "auto".equals(value) || "direct".equals(value)) return 2;
        if ("generic".equals(value)) Log.e("S2Arm", "s2arm.graphics_mode=generic is no longer available on Android; using direct");
        else Log.e("S2Arm", "Unknown s2arm.graphics_mode '" + value + "'; using direct");
        return 2;
    }

    @SuppressWarnings("deprecation")
    private static int vulkanChoice(android.content.Intent intent, int fallback) {
        if (intent == null || !intent.hasExtra(VULKAN_DIRECT_EXTRA)) return fallback;
        return VulkanDirectChoice.parse(intent.getExtras().get(VULKAN_DIRECT_EXTRA));
    }

    /** 冷启动 intent：s2arm.mirror=on|off（缺省 off）。类型或取值不对直接拒绝，不按关兜底。 */
    @SuppressWarnings("deprecation")
    private static BootSpec.Mirror mirrorFromIntent(android.content.Intent intent, boolean coldStart, boolean game) {
        boolean present = intent != null && intent.hasExtra(MIRROR_EXTRA);
        Object value = present ? intent.getExtras().get(MIRROR_EXTRA) : null;
        return BootSpec.Mirror.forLaunch(coldStart, game, present, value);
    }

    // Test entry: `am start ... --es s2arm.console_mode handheld|docked` (legacy alias
    // `s2arm.console`). The choice is persisted per install and reused by later cold starts;
    // while a session runs it is also pushed to the host (interface v2.15).
    @SuppressWarnings("deprecation")
    private BootSpec.ConsoleMode consoleModeFromIntent(android.content.Intent intent, boolean coldStart) {
        boolean modern = intent != null && intent.hasExtra(CONSOLE_MODE_EXTRA);
        boolean legacy = intent != null && intent.hasExtra("s2arm.console");
        boolean present = modern || legacy;
        Object value = modern ? intent.getExtras().get(CONSOLE_MODE_EXTRA)
            : (legacy ? intent.getStringExtra("s2arm.console") : null);
        android.content.SharedPreferences prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        if (gameMode && !present) {
            String stored = prefs.getString(PREF_CONSOLE, null);
            if (stored != null) {
                for (BootSpec.ConsoleMode mode : BootSpec.ConsoleMode.values())
                    if (mode.value.equals(stored)) return mode;
            }
        }
        if (present && !coldStart) {
            // 接口 v2.15：会话在跑就把切换推给宿主（setConsoleMode → display->set_console_mode →
            //   s2a_console_mode_set → ChangeDockedModeState）；没在跑就只持久化、冷启生效——不静默。
            //   coldConsoleMode 不跟改：begin 仍拿冻结的冷启值，重进不踩「mode frozen」。
            BootSpec.ConsoleMode mode = BootSpec.ConsoleMode.forRuntime(gameMode, value);
            applyConsoleMode(mode);
            return mode;
        }
        BootSpec.ConsoleMode mode = BootSpec.ConsoleMode.forLaunch(coldStart, gameMode, present, value);
        if (gameMode && present) prefs.edit().putString(PREF_CONSOLE, mode.value).apply();
        return mode;
    }
    /** Saves the player's console mode and pushes it to a running session. Returns true when the
     *  running session took it; false means it is saved and applies on the next cold start. */
    private boolean applyConsoleMode(BootSpec.ConsoleMode mode) {
        getSharedPreferences(PREFS, MODE_PRIVATE).edit().putString(PREF_CONSOLE, mode.value).apply();
        if (host != 0 && gameSession != null && gameSession.attempted() && !gameStopping) {
            int rc = NativeBridge.setConsoleMode(host, mode.nativeValue);
            Log.i("S2Arm", rc == 0 ? "console mode switched at runtime: " + mode.value
                : "console mode " + mode.value + " saved; runtime switch refused (rc=" + rc
                    + "), takes effect on cold start");
            return rc == 0;
        }
        Log.i("S2Arm", "console mode " + mode.value
            + " saved; takes effect on cold start (no running session)");
        return false;
    }
    /** The mode the player last chose (handheld when never chosen), for the touch menu. */
    private BootSpec.ConsoleMode storedConsoleMode() {
        String stored = getSharedPreferences(PREFS, MODE_PRIVATE).getString(PREF_CONSOLE, null);
        return BootSpec.ConsoleMode.DOCKED.value.equals(stored) ? BootSpec.ConsoleMode.DOCKED : BootSpec.ConsoleMode.HANDHELD;
    }
    // Debug: `--ei s2arm.release_stall_ms <ms>` makes the render thread hold a released surface that long,
    // standing in for a stuck driver call: under 1000 ms surfaceDestroyed waits it out, over that the
    // process aborts with a tombstone (the timeout path). 0 turns it off.
    // `--ei s2arm.stop_stall_ms <ms>` does the same before the render thread's teardown (onDestroy's
    // deadline), and `--ez s2arm.finish true` finishes the activity (BACK only backgrounds it on
    // Android 12+), so the teardown path can be run on a device. `--ei s2arm.request_stop <reason>`
    // (S2A_HOST_STOP_*) asks for a session stop through the HostApi stop table from a background
    // thread, as the core does; the first request of the process is the one that counts.
    private void requestDebugLifecycle(android.content.Intent intent) {
        if (host == 0 || intent == null) return;
        if (intent.hasExtra("s2arm.experimental_touch")) {
            boolean enabled = intent.getBooleanExtra("s2arm.experimental_touch", false);
            try {
                touchPad.setGameTouchEnabled(enabled);
                updateTouchPad();
                String state = enabled
                    ? "Experimental touch armed; waiting for final game viewport"
                    : "Experimental touch disabled";
                Log.i("S2Arm", state);
                status.setText(state);
            } catch (IllegalStateException e) {
                Log.e("S2Arm", e.getMessage());
                status.setText(e.getMessage());
            }
        }
        if (intent.hasExtra("s2arm.release_stall_ms"))
            NativeBridge.setReleaseStall(host, intent.getIntExtra("s2arm.release_stall_ms", 0));
        if (intent.hasExtra("s2arm.stop_stall_ms"))
            NativeBridge.setStopStall(host, intent.getIntExtra("s2arm.stop_stall_ms", 0));
        if (intent.getBooleanExtra("s2arm.finish", false)) {
            // 终止命令只消费一次，不让重建的 Activity 或后续控制重复处理它。
            intent.removeExtra("s2arm.finish");
            if (getIntent() != null) getIntent().removeExtra("s2arm.finish");
            if (gameMode) stopGame("finish requested", true);
            else finish();
            return;
        }
        if (intent.hasExtra("s2arm.request_stop")) {
            int reason = intent.getIntExtra("s2arm.request_stop", 3);
            new Thread(() -> NativeBridge.debugRequestStop(reason, "debug intent"), "s2arm-debug-stop").start();
        }
    }

    // HostApi stop: the runtime ended the session. Tell the player why and leave; the teardown
    // (render thread, surface) is onDestroy's, as for any finish.
    @Override public void onSessionStop(int reason, String detail) {
        String why = NativeBridge.stopReason(reason) + (detail.isEmpty() ? "" : ": " + detail);
        String readable = PlayerError.stopText(this, detail);   // 认得出的原因（如 GPU 只支持 Vulkan 1.0）给玩家一句看得懂的话
        if (readable != null) showFailure(readable, null);
        status.setText(readable != null ? readable : "Session ended: " + why);
        android.widget.Toast.makeText(this, readable != null ? readable : "S2Arm session ended: " + why,
            android.widget.Toast.LENGTH_LONG).show();
        if (gameMode) stopGame(why, true, LastSession.cleanStop(reason));
        else finish();
    }
    // Debug: `am start ... --es s2arm.orientation landscape|reverse-landscape|portrait` rotates this activity only;
    // `--es s2arm.panel off|on` hides the diagnostic panel so screenshots show the surface;
    // `--es s2arm.touchpad on|off|auto` forces the on-screen gamepad, `--es s2arm.touchlog on` logs input changes.
    // `--es s2arm.gamemap auto|switch|xbox` selects and saves the physical face-button layout (padFace; older
    // position = switch, label = xbox). The four-finger menu sets the same preference.
    // Debug-only orientation lock (intent extra); normal runs never lock the orientation.
    @android.annotation.SuppressLint("SourceLockedOrientationActivity")
    private void requestOrientation(android.content.Intent intent) {
        String panelMode = intent == null ? null : intent.getStringExtra("s2arm.panel");
        if (panel != null && panelMode != null) panel.setVisibility("off".equals(panelMode) ? android.view.View.GONE : android.view.View.VISIBLE);
        String touch = intent == null ? null : intent.getStringExtra("s2arm.touchpad");
        if (touch != null) { touchMode = touch; updateTouchPad(); }
        if (intent != null && intent.hasExtra("s2arm.touchlog")) {
            touchLog = "on".equals(intent.getStringExtra("s2arm.touchlog"));
            touchPad.setTrace(touchLog);
        }
        updateGamepadMapping(intent);
        String o = intent == null ? null : intent.getStringExtra("s2arm.orientation");
        if ("landscape".equals(o)) setRequestedOrientation(android.content.pm.ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE);
        else if ("portrait".equals(o)) setRequestedOrientation(android.content.pm.ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
        else if ("reverse-landscape".equals(o)) setRequestedOrientation(android.content.pm.ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE);
    }
    /** Saved padFace; an older saved gamepadMapping (position / label) carries over. Unknown = auto, as pad.c. */
    private static int storedFace(android.content.SharedPreferences prefs) {
        String face = prefs.getString(PREF_PAD_FACE, null);
        if (face == null) face = prefs.getString(PREF_GAMEPAD_MAPPING, null);
        int parsed = GamepadState.parseFace(face);
        return parsed < 0 ? GamepadState.FACE_AUTO : parsed;
    }
    /** 两组的排列：存过就用（不合法的当没存过）；没存过按 padFace / 更早的 gamepadMapping 换算（两组同一个预设）。 */
    private static int[] storedFaceMaps(android.content.SharedPreferences prefs) {
        return PadFace.stored(prefs.getInt(PREF_FACE_MAP, -1), prefs.getInt(PREF_FACE_MAP_NINTENDO, -1), storedFace(prefs));
    }
    /** 游戏内菜单改了当前这组手柄的四键布局：只改这一组（同 Mac），两组都存下；启动 intent 里调试用的 gamemap 去掉，重建时按存的来。 */
    private void setFaceMap(boolean nintendo, int map) {
        gamepad.setFaceMap(nintendo, map);
        for (GamepadState pad : morePads) if (pad != null) pad.setFaceMap(nintendo, map);
        getSharedPreferences(PREFS, MODE_PRIVATE).edit()
            .putInt(PREF_FACE_MAP, gamepad.faceMap(false)).putInt(PREF_FACE_MAP_NINTENDO, gamepad.faceMap(true)).apply();
        android.content.Intent launchIntent = getIntent();
        if (launchIntent != null) launchIntent.removeExtra(GAMEPAD_MAPPING_EXTRA);
        publishInput();
    }
    @SuppressWarnings("deprecation")
    private void updateGamepadMapping(android.content.Intent intent) {
        android.content.SharedPreferences prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        String mode = GamepadState.faceName(storedFace(prefs));
        if (intent != null && intent.hasExtra(GAMEPAD_MAPPING_EXTRA)) {
            Object value = intent.getExtras().get(GAMEPAD_MAPPING_EXTRA);
            if (!(value instanceof String) || GamepadState.parseFace((String) value) < 0) {
                String why = "s2arm.gamemap must be auto, switch or xbox (or position / label)";
                Log.e("S2Arm", why);
                status.setText(why);
                android.widget.Toast.makeText(this, why, android.widget.Toast.LENGTH_LONG).show();
            } else {
                mode = GamepadState.faceName(GamepadState.parseFace((String) value));
                int preset = GamepadState.parseFace(mode);   // 调试 intent：两组都设成这个预设
                prefs.edit().putString(PREF_PAD_FACE, mode).putInt(PREF_FACE_MAP, PadFace.preset(preset, false))
                    .putInt(PREF_FACE_MAP_NINTENDO, PadFace.preset(preset, true)).apply();
                // Recreation must not reapply an older choice from the original launch intent.
                android.content.Intent launchIntent = getIntent();
                if (launchIntent != null) launchIntent.putExtra(GAMEPAD_MAPPING_EXTRA, mode);
            }
        }
        int[] maps = storedFaceMaps(prefs);
        gamepad.setFaceMap(false, maps[0]);
        gamepad.setFaceMap(true, maps[1]);
        for (GamepadState pad : morePads) if (pad != null) { pad.setFaceMap(false, maps[0]); pad.setFaceMap(true, maps[1]); }
        publishInput();
    }
    @Override protected void onDestroy() {
        lifecycleProbe.removeCallbacks(lifecycleSample);
        if (frameRate != null) frameRate.setResumed(false);
        if (hostKeyboard != null) hostKeyboard.pause();
        if (legacyTextInput != null) legacyTextInput.pause();
        if (dguardNotice != null) dguardNotice.pause();
        if (host != 0) touchPad.setGameTouchEnabled(false);
        NativeBridge.clearStopListener(this);
        if (inputManager != null) inputManager.unregisterInputDeviceListener(this);
        if (gameMode) stopGame("activity destroyed", false);
        else if (host != 0) NativeBridge.destroy(host);
        host = 0;
        if (library != null) library.close();
        if (Build.VERSION.SDK_INT >= 34 && gameBackCallback != null)
            getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(gameBackCallback);
        if (current == this) current = null;
        super.onDestroy();
    }
    // 返回先关最上层（12-05）：正在编辑触屏按键位置时按返回 = 取消编辑（同编辑栏「取消」），不结束游戏；
    //   对话框（金手指、触屏菜单、报修）有自己的窗口，返回先落在对话框上，不会到这里
    private void onGameBack() {
        if (touchPad != null && touchPad.editing()) { endTouchEdit(); loadTouchLayout(); return; }
        if (gameStopping) return;
        if (!backExitGuard.onBack(android.os.SystemClock.elapsedRealtime())) {
            if (backExitToast != null) backExitToast.cancel();
            backExitToast = android.widget.Toast.makeText(
                this, R.string.game_back_confirm, android.widget.Toast.LENGTH_SHORT);
            backExitToast.show();
            return;
        }
        if (backExitToast != null) { backExitToast.cancel(); backExitToast = null; }
        stopGame("back requested", true);
    }

    // API 30-33 use onBackPressed; API 34+ is registered with the predictive-back dispatcher above
    // (the activity-level enableOnBackInvokedCallback only takes effect from API 34).
    @android.annotation.SuppressLint("GestureBackNavigation")
    @Override public void onBackPressed() {
        if (Build.VERSION.SDK_INT < 34 && gameMode) onGameBack();
        else super.onBackPressed();
    }
    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (!focused) clearInput();
        else applyGameWindow();
    }

    // Only the foreground game owns immersive presentation and the screen-awake
    // request. Preserve the renderer's aspect ratio; bars can be revealed by a
    // system gesture and controls still use the actual cutout/system insets.
    @SuppressWarnings("deprecation")
    private void applyGameWindow() {
        if (!gameMode || gameStopping || surface == null) return;
        surface.setKeepScreenOn(true);
        android.view.Window window = getWindow();
        window.setDecorFitsSystemWindows(false);
        android.view.WindowInsetsController controller = window.getInsetsController();
        if (controller != null) {
            controller.setSystemBarsBehavior(
                android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            controller.hide(android.view.WindowInsets.Type.systemBars());
        }
    }
    @Override public void onInputDeviceAdded(int id) { updateTouchPad(); publishPhoneFeedback(); }
    @Override public void onInputDeviceChanged(int id) { clearInput(); updateTouchPad(); publishPhoneFeedback(); }
    @Override public void onInputDeviceRemoved(int id) {
        int slot = padSlots.find(id);
        padSlots.remove(id);
        if (slot > 0) { morePads[slot] = null; publishPadSlots(); }
        clearInput(); updateTouchPad(); publishPhoneFeedback();
    }
    private void publishPhoneFeedback() {
        if (phoneFeedback != null && resumed) phoneFeedback.publish();
        if (padFeedback != null && resumed) padFeedback.publish();
    }
    private static boolean gamepadConnected() {
        // 只认真有手柄按键（A 键）的设备：有的手机自带一个报 JOYSTICK 来源的内置传感设备
        // （压感 / 肩键一类，只有 X / Y 轴、没有手柄按键），算成「接了手柄」会把虚拟手柄永远藏掉。
        for (int id : InputDevice.getDeviceIds()) if (PadFeedback.isGamepad(InputDevice.getDevice(id))) return true;
        return false;
    }
    /** Nobody but the touch pad can drive player 1: no controller is connected, or only other players' are. */
    private boolean playerOneHasPad() {
        for (int id : InputDevice.getDeviceIds())
            if (padSlots.find(id) <= 0 && PadFeedback.isGamepad(InputDevice.getDevice(id))) return true;
        return false;
    }
    private void publishPadSlots() { if (host != 0) NativeBridge.inputPads(padSlots.occupied() & ~1); }
    /**
     * The state a controller event goes to. Devices that are not a whole gamepad (shoulder triggers, a left Joy-Con,
     * injected events) belong to player 1, as before; so does a controller beyond the last slot. A controller without
     * a slot takes one only on a deliberate input (a button, a stick pushed past half): null otherwise, nothing to do.
     */
    private GamepadState padFor(InputDevice device, boolean deliberate) {
        int slot = PadFeedback.isGamepad(device) ? padSlots.find(device.getId()) : 0;
        if (slot == PadSlots.NONE) {
            if (!deliberate) return null;
            slot = Math.max(0, padSlots.take(device.getId()));
            Log.i("S2Arm", "Controller for player " + (slot + 1) + ": " + device.getName());
            if (slot > 0) {
                GamepadState pad = new GamepadState();
                pad.setFaceMap(false, gamepad.faceMap(false));
                pad.setFaceMap(true, gamepad.faceMap(true));
                pad.setNintendo(GamepadState.nintendo(device.getVendorId(), device.getName()));
                morePads[slot] = pad;
                publishPadSlots();
                updateTouchPad();
            }
        }
        if (slot > 0) return morePads[slot];
        noteController(device);
        return gamepad;
    }
    private void publishPad(GamepadState pad) {
        if (pad == gamepad) { publishInput(true); return; }
        for (int slot = 1; slot < morePads.length; slot++)
            if (morePads[slot] == pad && host != 0)
                NativeBridge.inputPad(slot, pad.buttons(), pad.leftX(), pad.leftY(), pad.rightX(), pad.rightY());
    }
    /** A controller event: its kind decides what the auto face layout means; it becomes player 1's rumble / six-axis pad. */
    private void noteController(InputDevice device) {
        int id = device != null ? device.getId() : -1;
        if (id != faceDeviceId) {
            faceDeviceId = id;
            gamepad.setNintendo(device != null && GamepadState.nintendo(device.getVendorId(), device.getName()));
        }
        if (padFeedback != null) padFeedback.noteInput(device);
    }
    private void loadTouchLayout() {
        // The game's touch behaviour comes from its preset whether or not the player saved their own positions;
        // a broken declaration costs only the behaviour, never the pad.
        TouchBehavior behavior = null;
        try {
            behavior = touchLayouts.loadBehavior();
        } catch (java.io.IOException | IllegalArgumentException error) {
            Log.e("S2Arm", "Touch behavior ignored: " + error.getMessage());
        }
        touchPad.setBehavior(behavior);
        int opacity = behavior != null && behavior.opacityPercent != null ? behavior.opacityPercent : 100;
        touchPad.setOpacityPercent(getSharedPreferences(PREFS, MODE_PRIVATE)
            .getInt("touch_opacity_percent", opacity));
        try {
            TouchLayout saved = touchLayouts.load();
            touchPad.setLayout(saved);
            if (saved != null) Log.i("S2Arm", "Touch layout: " + (touchLayouts.file().isFile()
                ? touchLayouts.file().getName() : "preset " + saved.identifier));
        } catch (java.io.IOException | IllegalArgumentException error) {
            // A damaged file must not take the pad away: built-in layout, and say so once.
            Log.e("S2Arm", "Touch layout ignored (" + touchLayouts.file().getName() + "): " + error.getMessage());
            android.widget.Toast.makeText(this, R.string.touch_layout_load_failed,
                android.widget.Toast.LENGTH_LONG).show();
            touchPad.setLayout(null);
        }
    }

    private String passthroughKey() { return PREF_TOUCH_PASSTHROUGH + touchLayouts.file().getName(); }

    /** The player's touch passthrough choice for this game (the old adb extra still overrides for one run). */
    private void applyTouchPassthrough() {
        if (touchPad == null || touchLayouts == null || !BuildConfig.EXPERIMENTAL_TOUCH) return;
        if (!getSharedPreferences(PREFS, MODE_PRIVATE).getBoolean(passthroughKey(), false)) return;
        setTouchPassthrough(true, false);
    }

    private void setTouchPassthrough(boolean enabled, boolean remember) {
        try {
            touchPad.setGameTouchEnabled(enabled);
            if (remember) getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(passthroughKey(), enabled).apply();
            Log.i("S2Arm", "Touch passthrough " + (enabled ? "on" : "off"));
        } catch (IllegalStateException e) {
            Log.e("S2Arm", e.getMessage());
            android.widget.Toast.makeText(this, e.getMessage(), android.widget.Toast.LENGTH_LONG).show();
        }
        updateTouchPad();
    }

    /** 报修页（同游戏库「故障报修…」、iOS 齿轮右边那颗）：导出 / 保存到文件两条退路与游戏库同一份（DiagnosticExportFlow）。 */
    private void showReport() {
        if (isFinishing()) return;
        ReportDialog.show(this, () -> exportDiagnostics(false), () -> exportDiagnostics(true));
    }

    private void exportDiagnostics(boolean saveToFile) {
        DiagnosticExportFlow.export(this, saveToFile, SAVE_DIAGNOSTICS, new DiagnosticExportFlow.Host() {
            @Override public void busy(boolean busy) { }   // 游戏内没有常驻的钮可变灰：进度与结果走 toast
            @Override public void say(String text) { toast(text); }
            @Override public void pendingSave(String name) { pendingDiagnosticSave = name; }
        });
    }

    private void toast(String text) { android.widget.Toast.makeText(this, text, android.widget.Toast.LENGTH_LONG).show(); }

    /** 后台预热行（#502，同 iOS 齿轮菜单 vpad.warm）：清单没编完或首遇还在编才有，否则 null；没起游戏 / 取不到进度也是 null。 */
    private String warmLine() {
        if (!gameMode || host == 0) return null;
        long[] p;
        try { p = NativeBridge.warmProgress(); } catch (UnsatisfiedLinkError e) { return null; }
        return WarmLine.line(p, getString(R.string.warm_progress), getString(R.string.warm_title),
            getString(R.string.warm_eta_seconds), getString(R.string.warm_eta_minutes), getString(R.string.warm_first));
    }

    /** Four-finger hold, controller + held 1.5 s, or the gear: the in-game touch menu (iOS: same). No adb needed for any of it. */
    private void showTouchMenu() {
        if (touchPad == null || touchPad.editing() || isFinishing()) return;
        java.util.List<String> labels = new java.util.ArrayList<>();
        java.util.List<Runnable> actions = new java.util.ArrayList<>();   // null = 只显示、不可点（预热行）
        String warm = warmLine();   // 第一行、置灰；菜单开着时每秒刷新，编完且首遇为 0 就删掉这一行（见下面 tick）
        if (warm != null) { labels.add(warm); actions.add(null); }
        labels.add(getString(R.string.touch_menu_edit_positions)); actions.add(this::beginTouchEdit);
        TouchBehavior.PageState touchPages = touchPad.pages();
        if (touchPages != null) {   // the game's preset declares pages: auto / each page, one tap each
            String tag = java.util.Locale.getDefault().toLanguageTag();
            String name = touchPad.behavior().page(touchPages.page()).name(tag);
            labels.add(getString(touchPages.auto() ? R.string.touch_menu_page_auto : R.string.touch_menu_page_locked, name));
            actions.add(touchPad::cyclePage);
        }
        labels.add(getString(R.string.touch_appearance_opacity)); actions.add(this::showTouchOpacity);
        // 接了手柄时虚拟手柄自动收起；玩家随时能叫回来或收起（不替玩家决定，本局有效）
        boolean padShown = touchPad.controlsVisible();
        labels.add(getString(padShown ? R.string.touch_menu_hide_pad : R.string.touch_menu_show_pad));
        actions.add(() -> { touchMode = padShown ? "off" : "on"; updateTouchPad(); });
        labels.add(getString(R.string.touch_menu_import)); actions.add(() -> pickTouchLayout(true));
        labels.add(getString(R.string.touch_menu_export)); actions.add(() -> pickTouchLayout(false));
        if (touchLayouts.file().isFile()) {
            labels.add(getString(R.string.touch_menu_restore_default)); actions.add(this::resetTouchLayout);
        }
        if (host != 0 && BuildConfig.EXPERIMENTAL_TOUCH) {   // not built in: no item that can only fail
            boolean on = touchPad.gameTouchEnabled();
            labels.add(getString(on ? R.string.touch_passthrough_on : R.string.touch_passthrough_off));
            actions.add(() -> setTouchPassthrough(!on, true));
        }
        if (gameMode) {   // 运行模式：此前只有测试用的启动参数能切，玩家够不着
            boolean docked = storedConsoleMode() == BootSpec.ConsoleMode.DOCKED;
            labels.add(getString(docked ? R.string.console_mode_docked : R.string.console_mode_handheld));
            actions.add(() -> {
                boolean live = applyConsoleMode(docked ? BootSpec.ConsoleMode.HANDHELD : BootSpec.ConsoleMode.DOCKED);
                android.widget.Toast.makeText(this, live ? R.string.console_mode_switched : R.string.console_mode_saved,
                    android.widget.Toast.LENGTH_LONG).show();
            });
        }
        if (gameMode && cheatsDir != null) {   // 金手指（同 iOS 齿轮菜单「金手指」）：开着游戏逐条开关，约 1 秒生效
            labels.add(getString(R.string.cheats_title)); actions.add(this::showCheats);
        }
        if (gameMode) {   // 游戏音量（同 iOS 齿轮菜单「声音」）：一行五档，按款存、当场生效
            String titleId = getIntent() != null ? getIntent().getStringExtra(GameActivity.TITLE_EXTRA) : null;
            if (GameVolume.file(getFilesDir(), titleId) != null) {
                labels.add(GameVolumeSettings.item(this, titleId));
                actions.add(() -> GameVolumeSettings.showInGame(this, titleId));
            }
        }
        if (phoneFeedback != null) {   // 手机当掌机的六轴 / 震动（同 iOS 设置里的「手机陀螺仪」「手机震动」，缺省开，存下来下次照用）
            PhoneFeedback feedback = phoneFeedback;
            boolean gyro = feedback.gyro(), rumble = feedback.rumble();
            labels.add(getString(gyro ? R.string.phone_gyro_on : R.string.phone_gyro_off));
            actions.add(() -> feedback.setGyro(!gyro));
            if (feedback.hasVibrator()) {
                labels.add(getString(rumble ? R.string.phone_rumble_on : R.string.phone_rumble_off));
                actions.add(() -> feedback.setRumble(!rumble));
            }
        }
        if (padFeedback != null && padFeedback.hasMotor()) {   // 外接手柄自己的马达（同 iOS「游戏震动」管手柄那一路，缺省开）
            PadFeedback feedback = padFeedback;
            boolean on = feedback.rumble();
            labels.add(getString(on ? R.string.pad_rumble_on : R.string.pad_rumble_off));
            actions.add(() -> feedback.setRumble(!on));
        }
        if (gameMode) {   // 震动强度（同 iOS 震动菜单的档位，按款存、当场生效、换档试震）：眼下没有马达会震时变灰
            String titleId = getIntent() != null ? getIntent().getStringExtra(GameActivity.TITLE_EXTRA) : null;
            if (GameRumble.file(getFilesDir(), titleId) != null) {
                // 谁来震由原生判（与游戏震动选出口同一份规则，含「手柄有马达但手柄震动关着 → 手机马达不接手」），这里不另写一份
                boolean canRumble = NativeBridge.rumbleOutlet() != 0;
                labels.add(GameRumbleSettings.item(this, titleId));
                actions.add(canRumble ? () -> GameRumbleSettings.showInGame(this, titleId) : null);
            }
        }
        if (gamepadConnected()) {   // 手柄按键布局（同 iOS / Mac 设置 padFace，所有游戏共用；#528 第 10 项起按组、可自定义，同 Mac）
            int[] faceNames = {R.string.pad_face_auto, R.string.pad_face_switch, R.string.pad_face_xbox, R.string.pad_face_custom};
            labels.add(getString(R.string.pad_face_item, getString(faceNames[gamepad.face()])));
            actions.add(this::showPadFace);
        }
        android.widget.ArrayAdapter<String> adapter = new android.widget.ArrayAdapter<String>(this, android.R.layout.select_dialog_item, labels) {
            @Override public boolean areAllItemsEnabled() { return false; }
            @Override public boolean isEnabled(int i) { return actions.get(i) != null; }
            @Override public android.view.View getView(int i, android.view.View convert, android.view.ViewGroup parent) {
                android.view.View v = super.getView(i, convert, parent); v.setEnabled(isEnabled(i)); return v;
            }
        };
        android.app.AlertDialog menu = new android.app.AlertDialog.Builder(this)
            .setTitle(R.string.touch_menu_title)
            .setAdapter(adapter, (dialog, which) -> { Runnable a = actions.get(which); if (a != null) a.run(); })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
        if (warm == null) return;
        android.os.Handler tick = new android.os.Handler(android.os.Looper.getMainLooper());
        tick.postDelayed(new Runnable() {   // 只换预热那一行；菜单收起即停（下次打开再起）
            @Override public void run() {
                if (!menu.isShowing()) return;
                String now = warmLine();
                if (now == null) { labels.remove(0); actions.remove(0); adapter.notifyDataSetChanged(); return; }
                labels.set(0, now); adapter.notifyDataSetChanged(); tick.postDelayed(this, 1000);
            }
        }, 1000);
    }

    // 四键布局（同 Mac 四键布局选单）：这一组手柄的「自动」、另一种常见布局（其余手柄 Switch 布局；任天堂手柄 Xbox 布局）、自定义…
    private void showPadFace() {
        boolean nintendo = gamepad.nintendo();
        int[] presets = PadFace.presets(nintendo);
        String[] names = {getString(R.string.pad_face_auto), getString(nintendo ? R.string.pad_face_xbox : R.string.pad_face_switch),
                          getString(R.string.pad_face_custom_edit)};
        int face = gamepad.face();
        new android.app.AlertDialog.Builder(this)
            .setTitle(R.string.pad_face_title)
            .setSingleChoiceItems(names, face == presets[0] ? 0 : face == presets[1] ? 1 : 2, (dialog, which) -> {
                dialog.dismiss();
                if (which < 2) setFaceMap(nintendo, PadFace.preset(presets[which], nintendo));
                else showPadFaceEditor(nintendo);
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private static final String[] FACE_LABELS = {"A", "B", "X", "Y"};
    private static final int[] FACE_POSITIONS = {R.string.pad_face_pos_top, R.string.pad_face_pos_bottom, R.string.pad_face_pos_left, R.string.pad_face_pos_right};

    /** 自定义：四个实体键各一行「A（下）→ Switch A」，点一行选它按出哪个 Switch 键（和原来按出那个的对调，同 Mac）。 */
    private void showPadFaceEditor(boolean nintendo) {
        int map = gamepad.faceMap(nintendo);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(16 * getResources().getDisplayMetrics().density);
        content.setPadding(pad, pad / 2, pad, 0);
        android.app.AlertDialog[] shown = new android.app.AlertDialog[1];
        for (int source = 0; source < 4; source++) {
            int s = source;
            android.widget.Button row = new android.widget.Button(this);
            row.setAllCaps(false);
            row.setText(getString(R.string.pad_face_row, FACE_LABELS[s], getString(FACE_POSITIONS[PadFace.position(s, nintendo)]),
                FACE_LABELS[PadFace.target(map, s)]));
            row.setOnClickListener(v -> { if (shown[0] != null) shown[0].dismiss(); showPadFaceTarget(nintendo, s); });
            content.addView(row);
        }
        android.widget.TextView direction = new android.widget.TextView(this);
        direction.setText(R.string.pad_face_direction);
        direction.setPadding(0, pad / 2, 0, 0);
        content.addView(direction);
        android.widget.TextView shared = new android.widget.TextView(this);
        shared.setText(nintendo ? R.string.pad_face_shared_nintendo : R.string.pad_face_shared_other);
        content.addView(shared);
        shown[0] = new android.app.AlertDialog.Builder(this)
            .setTitle(R.string.pad_face_editor_title)
            .setView(content)
            .setPositiveButton(android.R.string.ok, null)
            .show();
    }

    private void showPadFaceTarget(boolean nintendo, int source) {
        int map = gamepad.faceMap(nintendo);
        String[] targets = new String[4];
        for (int t = 0; t < 4; t++) targets[t] = getString(R.string.pad_face_target, FACE_LABELS[t]);
        new android.app.AlertDialog.Builder(this)
            .setTitle(getString(R.string.pad_face_pick, FACE_LABELS[source], getString(FACE_POSITIONS[PadFace.position(source, nintendo)])))
            .setSingleChoiceItems(targets, PadFace.target(map, source), (dialog, which) -> {
                dialog.dismiss();
                setFaceMap(nintendo, PadFace.assigning(map, source, which));
                showPadFaceEditor(nintendo);
            })
            .setNegativeButton(android.R.string.cancel, (dialog, which) -> showPadFaceEditor(nintendo))
            .show();
    }

    private void showTouchOpacity() {
        int original = touchPad.opacityPercent();
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        android.widget.TextView value = new android.widget.TextView(this);
        value.setGravity(android.view.Gravity.CENTER_HORIZONTAL);
        value.setText(getString(R.string.touch_appearance_opacity_value, original));
        content.addView(value);
        android.widget.SeekBar slider = new android.widget.SeekBar(this);
        slider.setMax(100);
        slider.setProgress(original);
        slider.setContentDescription(getString(R.string.touch_appearance_opacity));
        slider.setOnSeekBarChangeListener(new android.widget.SeekBar.OnSeekBarChangeListener() {
            public void onProgressChanged(android.widget.SeekBar bar, int progress, boolean fromUser) {
                touchPad.setOpacityPercent(progress);
                value.setText(getString(R.string.touch_appearance_opacity_value, progress));
            }
            public void onStartTrackingTouch(android.widget.SeekBar bar) { }
            public void onStopTrackingTouch(android.widget.SeekBar bar) { }
        });
        content.addView(slider);
        new android.app.AlertDialog.Builder(this)
            .setTitle(R.string.touch_appearance_opacity).setView(content)
            .setPositiveButton(android.R.string.ok, (dialog, which) ->
                getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                    .putInt("touch_opacity_percent", slider.getProgress()).apply())
            .setNegativeButton(android.R.string.cancel, (dialog, which) -> touchPad.setOpacityPercent(original))
            .setOnCancelListener(dialog -> touchPad.setOpacityPercent(original))
            .show();
    }

    private void touchTransferFailed(boolean importing, Exception error) {
        Log.e("S2Arm", "Touch layout transfer failed", error);
        // 报真原因 + 下一步（中英各一份）；异常原文是内部英文，进日志
        String message = error.getMessage() != null ? error.getMessage() : "";
        int reason = error instanceof IllegalArgumentException
            ? (message.contains("64 KiB") ? R.string.touch_layout_err_size : R.string.touch_layout_err_invalid)
            : importing ? R.string.touch_layout_err_read : R.string.touch_layout_err_write;
        android.widget.Toast.makeText(this, getString(importing ? R.string.touch_layout_import_failed
            : R.string.touch_layout_export_failed, getString(reason)), android.widget.Toast.LENGTH_LONG).show();
    }

    private void pickTouchLayout(boolean importing) {
        android.content.Intent intent = new android.content.Intent(importing
            ? android.content.Intent.ACTION_OPEN_DOCUMENT : android.content.Intent.ACTION_CREATE_DOCUMENT);
        intent.addCategory(android.content.Intent.CATEGORY_OPENABLE);
        intent.setType("application/json");
        try {
            if (!importing) {
                touchExport = touchLayouts.exportBytes(touchPad.pad().layoutModel());
                intent.putExtra(android.content.Intent.EXTRA_TITLE, TouchLayoutStore.exportFilename(touchExport));
            }
            try {
                startActivityForResult(intent, importing ? PICK_TOUCH_LAYOUT : EXPORT_TOUCH_LAYOUT);
            } catch (android.content.ActivityNotFoundException missingJsonPicker) {
                intent.setType("*/*");
                startActivityForResult(intent, importing ? PICK_TOUCH_LAYOUT : EXPORT_TOUCH_LAYOUT);
            }
        } catch (java.io.IOException | IllegalArgumentException | SecurityException
                | android.content.ActivityNotFoundException error) {
            touchExport = null;
            touchTransferFailed(importing, error);
        }
    }

    private void beginTouchEdit() {
        touchPad.beginEditing();
        if (ingameButtons != null) ingameButtons.setShown(false);   // 同 iOS：编辑期间不显示齿轮 / 报修钮
        touchEditBar = new LinearLayout(this);
        touchEditBar.setOrientation(LinearLayout.VERTICAL);
        touchEditBar.setBackgroundColor(0xE6101820);
        String[] names = {getString(R.string.touch_edit_save), getString(R.string.touch_edit_default), getString(R.string.touch_edit_cancel), getString(R.string.touch_appearance_smaller), getString(R.string.touch_appearance_larger)};
        Runnable[] actions = {this::saveTouchEdit, () -> { endTouchEdit(); resetTouchLayout(); }, () -> { endTouchEdit(); loadTouchLayout(); }, () -> resizeTouchButtons(0.9), () -> resizeTouchButtons(1.0 / 0.9)};
        LinearLayout row = null;
        for (int i = 0; i < names.length; i++) {
            if (i == 0 || i == 3) {
                row = new LinearLayout(this);
                row.setOrientation(LinearLayout.HORIZONTAL);
                touchEditBar.addView(row);
            }
            android.widget.Button button = new android.widget.Button(this);
            button.setText(names[i]);
            Runnable action = actions[i];
            button.setOnClickListener(v -> action.run());
            row.addView(button);
        }
        // Second row = every button at once; a picked key swaps it for that key's own controls (same as iOS's editor).
        LinearLayout allKeys = row;
        android.widget.TextView hint = new android.widget.TextView(this);
        hint.setText(R.string.touch_key_hint);
        hint.setTextColor(0xFFB0B8C0);
        hint.setTextSize(12);
        hint.setGravity(android.view.Gravity.CENTER_HORIZONTAL);
        int width = Math.round(300 * getResources().getDisplayMetrics().density);
        touchEditBar.addView(hint, new LinearLayout.LayoutParams(width, LinearLayout.LayoutParams.WRAP_CONTENT));
        LinearLayout keyPanel = new LinearLayout(this);
        keyPanel.setOrientation(LinearLayout.VERTICAL);
        keyPanel.setVisibility(android.view.View.GONE);
        touchEditBar.addView(keyPanel, new LinearLayout.LayoutParams(width, LinearLayout.LayoutParams.WRAP_CONTENT));
        touchPad.setEditSelectListener(id -> {
            allKeys.setVisibility(id == null ? android.view.View.VISIBLE : android.view.View.GONE);
            hint.setVisibility(id == null ? android.view.View.VISIBLE : android.view.View.GONE);
            keyPanel.setVisibility(id == null ? android.view.View.GONE : android.view.View.VISIBLE);
            if (id != null) fillTouchKeyPanel(keyPanel, id);
            if (touchEditBar != null) touchEditBar.post(this::placeTouchEditBar);
        });
        touchPad.setEditDragListener(dragging -> {
            if (touchEditBar == null) return;
            touchEditBar.setAlpha(dragging ? 0.15f : 1f);
            if (!dragging) placeTouchEditBar();
        });
        // Screen centre: the one place no built-in control sits (− / + are at the top centre).
        root.addView(touchEditBar, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT, android.view.Gravity.CENTER));
        touchEditBar.post(this::placeTouchEditBar);
    }

    /** The picked key's own size, opacity and hidden switch. Every change shows at once; Save writes them with the layout. */
    private void fillTouchKeyPanel(LinearLayout panel, String id) {
        panel.removeAllViews();
        TouchPad.Control picked = touchPad.pad().control(id);
        if (picked == null) return;
        TouchLayout.KeyStyle now = TouchPad.styleOf(touchPad.pad().layoutModel(), TouchPad.keyIds(picked));
        // 选中的键已经高亮，名字只给读屏用；省下一行，默认布局里面板才放得进中间空当、不压住按键
        panel.setContentDescription(getString(R.string.touch_key_title, picked.kind == TouchPad.DPAD ? "▲▼◀▶" : picked.label));
        int smallest = (int) Math.round(TouchLayout.KeyStyle.MIN_SCALE * 100), largest = (int) Math.round(TouchLayout.KeyStyle.MAX_SCALE * 100);
        int faintest = (int) Math.round(TouchLayout.KeyStyle.MIN_OPACITY * 100);
        android.widget.SeekBar size = touchKeySlider(panel, R.string.touch_key_size, smallest, largest, now.scale);
        android.widget.SeekBar opacity = touchKeySlider(panel, R.string.touch_key_opacity, faintest, 100, now.opacity);
        LinearLayout last = new LinearLayout(this);
        android.widget.CheckBox hide = new android.widget.CheckBox(this);
        hide.setText(R.string.touch_key_hide);
        hide.setTextColor(0xFFFFFFFF);
        hide.setChecked(now.hidden);
        last.addView(hide, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
        android.widget.Button reset = new android.widget.Button(this);
        reset.setText(R.string.touch_key_reset);
        last.addView(reset);
        panel.addView(last);
        Runnable apply = () -> styleTouchKey(id, new TouchLayout.KeyStyle((size.getProgress() + smallest) / 100.0,
            (opacity.getProgress() + faintest) / 100.0, hide.isChecked()));
        size.setTag(apply);
        opacity.setTag(apply);
        hide.setOnCheckedChangeListener((button, checked) -> apply.run());
        reset.setOnClickListener(v -> { styleTouchKey(id, TouchLayout.KeyStyle.PLAIN); fillTouchKeyPanel(panel, id); });
    }

    /** One labelled slider over low..high percent; runs its tag (a Runnable) when the player moves it. */
    private android.widget.SeekBar touchKeySlider(LinearLayout panel, int label, int low, int high, double value) {
        LinearLayout row = new LinearLayout(this);
        row.setGravity(android.view.Gravity.CENTER_VERTICAL);
        float dp = getResources().getDisplayMetrics().density;
        row.setMinimumHeight(Math.round(36 * dp));   // 滑杆本身只有十几 dp 高，行高撑到手指能点准
        row.setPadding(Math.round(12 * dp), 0, Math.round(4 * dp), 0);
        android.widget.TextView text = new android.widget.TextView(this);
        text.setTextColor(0xFFFFFFFF);
        row.addView(text, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 2));
        android.widget.SeekBar slider = new android.widget.SeekBar(this);
        slider.setMax(high - low);
        slider.setProgress((int) Math.round(value * 100) - low);
        slider.setContentDescription(getString(label));
        text.setText(getString(R.string.touch_key_value, getString(label), slider.getProgress() + low));
        slider.setOnSeekBarChangeListener(new android.widget.SeekBar.OnSeekBarChangeListener() {
            public void onProgressChanged(android.widget.SeekBar bar, int progress, boolean fromUser) {
                text.setText(getString(R.string.touch_key_value, getString(label), progress + low));
                if (fromUser && bar.getTag() instanceof Runnable) ((Runnable) bar.getTag()).run();
            }
            public void onStartTrackingTouch(android.widget.SeekBar bar) { }
            public void onStopTrackingTouch(android.widget.SeekBar bar) { }
        });
        row.addView(slider, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 3));
        panel.addView(row);
        return slider;
    }

    private void styleTouchKey(String id, TouchLayout.KeyStyle style) {
        try {
            touchPad.styleEditingKey(id, style);
        } catch (IllegalArgumentException error) {
            touchEditFailed("Touch key not restyled: ", error);
        }
    }

    private void resizeTouchButtons(double factor) {
        try {
            touchPad.scaleEditingButtons(factor);
            if (touchEditBar != null) touchEditBar.post(this::placeTouchEditBar);
        } catch (IllegalArgumentException error) {
            touchEditFailed("Touch buttons not resized: ", error);
        }
    }

    private void touchEditFailed(String what, IllegalArgumentException error) {
        Log.e("S2Arm", what + error.getMessage());
        android.widget.Toast.makeText(this, getString(R.string.touch_layout_save_failed, getString(touchSaveReason(error))),
            android.widget.Toast.LENGTH_LONG).show();
    }

    /** 布局存不下的玩家句（原因 + 下一步）；TouchLayout 的「F01: …」原文是内部英文，只进日志。 */
    private static int touchSaveReason(Exception error) {
        if (error instanceof java.io.IOException) return R.string.touch_layout_err_storage;
        return String.valueOf(error.getMessage()).contains("overlap") ? R.string.touch_layout_err_overlap : R.string.touch_layout_err_place;
    }

    /** Keep the editor bar off the controls; if none is free, keep it see-through. */
    private void placeTouchEditBar() {
        if (touchEditBar == null) return;
        int w = touchEditBar.getWidth(), h = touchEditBar.getHeight(), rw = root.getWidth(), rh = root.getHeight();
        int low = windowInsets[1], high = rh - windowInsets[3] - h;
        if (w == 0 || h == 0 || high < low) return;
        float left = (rw - w) / 2f, centre = (rh - h) / 2f;
        Integer best = null;
        for (int top = low; top <= high; top += Math.max(1, Math.round(2 * getResources().getDisplayMetrics().density))) {
            boolean covers = false;
            for (TouchPad.Control c : touchPad.pad().controls())
                covers |= c.x + c.radius > left && c.x - c.radius < left + w && c.y + c.radius > top && c.y - c.radius < top + h;
            if (!covers && (best == null || Math.abs(top - centre) < Math.abs(best - centre))) best = top;
        }
        if (best == null) { touchEditBar.setAlpha(0.5f); return; }
        touchEditBar.setAlpha(1f);
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) touchEditBar.getLayoutParams();
        lp.gravity = android.view.Gravity.TOP | android.view.Gravity.CENTER_HORIZONTAL;
        lp.topMargin = best;
        touchEditBar.setLayoutParams(lp);
    }

    private void endTouchEdit() {
        if (touchEditBar != null) root.removeView(touchEditBar);
        touchEditBar = null;
        touchPad.endEditing();
        if (ingameButtons != null) ingameButtons.setShown(true);
    }

    private void saveTouchEdit() {
        try {
            TouchLayout mine = touchPad.pad().editedLayout(TouchLayoutStore.MINE, "My layout");
            touchLayouts.save(mine);
            endTouchEdit();
            touchPad.setLayout(mine);
            Log.i("S2Arm", "Touch layout saved: " + touchLayouts.file().getName());
        } catch (IllegalArgumentException | java.io.IOException error) {
            // Stay in the editor: the drags are kept so the player can fix them (e.g. sticks on top of each other).
            Log.e("S2Arm", "Touch layout not saved: " + error.getMessage());
            android.widget.Toast.makeText(this, getString(R.string.touch_layout_save_failed, getString(touchSaveReason(error))),
                android.widget.Toast.LENGTH_LONG).show();
        }
    }

    private void resetTouchLayout() {
        try {
            touchLayouts.reset();
            Log.i("S2Arm", "Touch layout restored to default");
        } catch (java.io.IOException error) {
            Log.e("S2Arm", "Touch layout reset failed: " + error.getMessage());
        }
        loadTouchLayout();   // the game's preset if it has one, else the built-in layout
    }

    private void updateTouchPad() {
        if (touchPad == null) return;
        boolean show = "on".equals(touchMode) || ("auto".equals(touchMode) && !playerOneHasPad())
            || touchPad.editing();
        touchPad.setControlsVisible(show);
        // 触屏层始终在：按键收起时它只把触摸转给游戏或丢掉、不按键，但四指长按菜单要靠它收手势——
        // 原先接了手柄就整层 GONE，菜单（编辑位置、显示虚拟手柄、运行模式）就再也叫不出来（不堵门）
        touchPad.setVisibility(android.view.View.VISIBLE);
    }
    // Window lease (implementation plan §7.3): surfaceCreated offers a new window generation,
    // surfaceChanged and insets publish revisions of it, surfaceDestroyed revokes it. Hand-over
    // only: the render thread builds the surface and swapchain; nothing here waits for the GPU.
    @Override public void surfaceCreated(SurfaceHolder holder) {
        if (systemTuning != null) systemTuning.attach(holder.getSurface());
        if (host == 0) return;
        String result = NativeBridge.offerSurface(host, holder.getSurface());
        if (gameMode) gameLifecycle("surface-offered");
        status.setText(getString(R.string.capability_status, capabilities, result));
    }
    @Override public void surfaceChanged(SurfaceHolder holder, int format, int w, int h) {
        touchPad.revokeGameViewport();
        surfaceWidth = w; surfaceHeight = h;
        publishSurface();
    }
    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        if (systemTuning != null) systemTuning.detach();   // Surface 退出清票
        touchPad.retireGameViewport();
        surfaceWidth = surfaceHeight = 0;
        // Bounded wait: the surface must be unused before this returns; a missed deadline aborts the process.
        if (host != 0) {
            String result = NativeBridge.releaseSurface(host);
            if (gameMode) gameLifecycle("surface-detached " + result);
        }
    }

    /** Public lifecycle receipt for instrumentation/support. A timeout aborts before a detached row exists. */
    private void gameLifecycle(String event) {
        if (!gameMode) return;
        File receipt = new File(getCacheDir(), "game-lifecycle-" + android.os.Process.myPid() + ".tsv");
        try (java.io.FileOutputStream out = new java.io.FileOutputStream(receipt, !"created".equals(event))) {
            out.write((android.os.SystemClock.elapsedRealtime() + "\t" + event + "\n")
                .getBytes(java.nio.charset.StandardCharsets.UTF_8));
        } catch (java.io.IOException error) { Log.e("S2Arm", "Lifecycle receipt failed", error); }
    }
    private void publishSurface() {
        if (host == 0 || surfaceWidth == 0 || !surface.getHolder().getSurface().isValid()) return;
        android.view.Display display = surface.getDisplay();
        int rotation = display != null ? display.getRotation() : 0;
        float refresh = display != null ? display.getRefreshRate() : 0f;
        String result = NativeBridge.updateSurface(host, surfaceWidth, surfaceHeight, rotation,
            windowInsets[0], windowInsets[1], windowInsets[2], windowInsets[3], refresh);
        status.setText(getString(R.string.capability_status, capabilities, result));
        tryStartGame();
    }
    private void clearInput() {
        gamepad.reset();
        for (GamepadState pad : morePads) if (pad != null) { pad.reset(); publishPad(pad); }
        if (root != null) root.removeCallbacks(startHold);   // 「+」的抬起可能送不到这里（失焦 / 进后台）：长按不再算数
        if (touchPad != null) touchPad.release();   // publishes
        else publishInput();
    }
    private static long magnitude(int x, int y) { return (long) x * x + (long) y * y; }
    // Physical controller and on-screen pad together: buttons OR'ed, each stick from whichever is deflected more.
    private void publishInput() { publishInput(false); }
    private void publishInput(boolean fromInputEvent) {
        int buttons = gamepad.buttons(), lx = gamepad.leftX(), ly = gamepad.leftY(), rx = gamepad.rightX(), ry = gamepad.rightY();
        if (touchPad != null && touchPad.getVisibility() == android.view.View.VISIBLE) {
            TouchPad t = touchPad.pad();
            buttons |= t.buttons();
            if (magnitude(t.leftX(), t.leftY()) > magnitude(lx, ly)) { lx = t.leftX(); ly = t.leftY(); }
            if (magnitude(t.rightX(), t.rightY()) > magnitude(rx, ry)) { rx = t.rightX(); ry = t.rightY(); }
        }
        if (touchLog) {
            if (fromInputEvent && touchPad != null)
                touchPad.pad().traceInput((buttons | lx | ly | rx | ry) != 0);
            String line = String.format(java.util.Locale.ROOT, "input: buttons=0x%04x L=(%d,%d) R=(%d,%d)", buttons, lx, ly, rx, ry);
            if (!line.equals(lastInputLog)) { Log.i("S2Arm", line); lastInputLog = line; }
        }
        if (host != 0) NativeBridge.input(buttons, lx, ly, rx, ry);
    }
    private static boolean controller(int source) {
        return (source & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
            || (source & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }
    // 只收手柄 / 摇杆来源的键（其余照交系统，系统返回走上面登记的 OnBackInvokedCallback / onBackPressed）：手柄的 BACK 键是一颗游戏按键，
    //   按 BackExitGuard.padBackBit 映射成 B 或吞掉，不是导航返回，lint 的 GestureBackNavigation 在这里不适用
    @android.annotation.SuppressLint("GestureBackNavigation")
    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        if (!controller(event.getSource()) || !resumed) return super.dispatchKeyEvent(event);
        int bit;
        // Android key codes are positional (bottom = BUTTON_A on every pad): stored as Switch positions, bottom = Switch B;
        // GamepadState applies padFace (auto / switch / xbox) when reading.
        switch (event.getKeyCode()) {
            case KeyEvent.KEYCODE_BUTTON_A: bit = 1; break;
            case KeyEvent.KEYCODE_BUTTON_B: bit = 0; break;
            case KeyEvent.KEYCODE_BUTTON_X: bit = 3; break;
            case KeyEvent.KEYCODE_BUTTON_Y: bit = 2; break;
            case KeyEvent.KEYCODE_BUTTON_THUMBL: bit = 4; break;
            case KeyEvent.KEYCODE_BUTTON_THUMBR: bit = 5; break;
            case KeyEvent.KEYCODE_BUTTON_L1: bit = 6; break;
            case KeyEvent.KEYCODE_BUTTON_R1: bit = 7; break;
            case KeyEvent.KEYCODE_BUTTON_L2: bit = 8; break;
            case KeyEvent.KEYCODE_BUTTON_R2: bit = 9; break;
            case KeyEvent.KEYCODE_BUTTON_START: bit = 10; break;
            case KeyEvent.KEYCODE_BUTTON_SELECT: bit = 11; break;
            case KeyEvent.KEYCODE_DPAD_LEFT: bit = 12; break;
            case KeyEvent.KEYCODE_DPAD_UP: bit = 13; break;
            case KeyEvent.KEYCODE_DPAD_RIGHT: bit = 14; break;
            case KeyEvent.KEYCODE_DPAD_DOWN: bit = 15; break;
            case KeyEvent.KEYCODE_BACK: {   // 手柄的返回键不走「再按一次退出」（BackExitGuard.padBackBit）
                InputDevice pad = event.getDevice();
                boolean[] hasB = pad != null ? pad.hasKeys(KeyEvent.KEYCODE_BUTTON_B) : new boolean[] {false};
                bit = BackExitGuard.padBackBit(hasB.length > 0 && hasB[0]);
                if (bit < 0) return true;
                break;
            }
            default: return super.dispatchKeyEvent(event);
        }
        if (event.getKeyCode() == KeyEvent.KEYCODE_BUTTON_START) watchStartHold(event);
        if (event.getAction() != KeyEvent.ACTION_MULTIPLE) {
            boolean down = event.getAction() == KeyEvent.ACTION_DOWN;
            GamepadState pad = padFor(event.getDevice(), down);
            if (pad != null) { pad.button(bit, down); publishPad(pad); }
        }
        return true;
    }
    // 长按「+」：按下（不算自动重复）起 1.5 秒计时，抬起前取消；按下本身照常发给游戏（同 iOS）
    private void watchStartHold(KeyEvent event) {
        if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0) {
            root.removeCallbacks(startHold);
            root.postDelayed(startHold, TouchPadView.MENU_HOLD_MS);
        } else if (event.getAction() == KeyEvent.ACTION_UP) {
            root.removeCallbacks(startHold);
        }
    }
    @Override public boolean onGenericMotionEvent(MotionEvent event) {
        if (!controller(event.getSource()) || !resumed || event.getAction() != MotionEvent.ACTION_MOVE)
            return super.onGenericMotionEvent(event);
        padMotion.motion(event.getAxisValue(MotionEvent.AXIS_X), event.getAxisValue(MotionEvent.AXIS_Y),
            event.getAxisValue(MotionEvent.AXIS_Z), event.getAxisValue(MotionEvent.AXIS_RZ),
            event.getAxisValue(MotionEvent.AXIS_HAT_X), event.getAxisValue(MotionEvent.AXIS_HAT_Y),
            event.getAxisValue(MotionEvent.AXIS_LTRIGGER), event.getAxisValue(MotionEvent.AXIS_RTRIGGER), 0.15f);
        GamepadState pad = padFor(event.getDevice(), padMotion.deliberate());
        if (pad != null) { pad.copyMotion(padMotion); publishPad(pad); }
        return true;
    }

    /**
     * 上一局崩在原生 abort 时，控制台镜像（logcat）看不到原因；会话日志在应用私有目录里，
     * 这里把最近一局的尾部转发到 logcat，便于无 run-as/root 的真机取证。仅游戏 APK。
     */
    private void dumpPreviousSessionLog() {
        File newest = null;
        java.util.ArrayDeque<File> pending = new java.util.ArrayDeque<>();
        pending.add(getFilesDir());
        for (int guard = 0; guard < 4096 && !pending.isEmpty(); guard++) {
            File dir = pending.poll();
            File[] children = dir.listFiles();
            if (children == null) continue;
            for (File child : children) {
                if (child.isDirectory()) { pending.add(child); continue; }
                if (!child.getName().startsWith("host-") || !child.getName().endsWith(".log")) continue;
                if (newest == null || child.lastModified() > newest.lastModified()) newest = child;
            }
        }
        if (newest == null) return;
        try (java.io.RandomAccessFile file = new java.io.RandomAccessFile(newest, "r")) {
            long length = file.length();
            long start = Math.max(0, length - (256 << 10));
            file.seek(start);
            byte[] data = new byte[(int) (length - start)];
            file.readFully(data);
            String[] lines = new String(data, java.nio.charset.StandardCharsets.UTF_8).split("\n");
            int from = Math.max(0, lines.length - 400);
            Log.i("S2Arm", "Previous session log " + newest.getName() + " (" + length + " bytes), tail:");
            for (int i = from; i < lines.length; i++) Log.i("S2Arm", "prev| " + lines[i]);
        } catch (java.io.IOException e) {
            Log.w("S2Arm", "cannot read previous session log: " + e.getMessage());
        }
    }

    // The background shader-cache writer only publishes a record after its data is flushed, and
    // stopGame() exports before NativeBridge.stopGame() closes that writer. The complete copy of
    // the previous session is therefore taken here, on the next launch, before this session can
    // write to the same cache; `--ez exportShaderCache true` arms both timings.
    private void exportPreviousShaderCache() {
        if (previousCacheExported) return;
        previousCacheExported = true;
        maybeExportShaderCache("previous");
    }

    private void maybeExportShaderCache(String tag) {
        if (!getIntent().getBooleanExtra("exportShaderCache", false) || gameSession == null) return;
        String title = gameSession.spec.game.titleId.toLowerCase(java.util.Locale.ROOT);
        File source = new File(new File(gameSession.stateDir, "games"), title + "/cache/shader");
        File external = getExternalFilesDir(null);
        if (external == null) { Log.w("S2Arm", "Shader cache export: no external files dir"); return; }
        File target = new File(external, "s2a-export/shader-" + tag + "-" + System.currentTimeMillis());
        try {
            long bytes = copyTree(source, target);
            if (bytes > 0) Log.i("S2Arm", "Shader cache exported (" + tag + "): " + target + " (" + bytes + " bytes)");
            else Log.w("S2Arm", "Shader cache export (" + tag + "): " + source + " is absent");
        } catch (java.io.IOException e) {
            Log.e("S2Arm", "Shader cache export (" + tag + ") failed: " + e);
        }
    }

    private static long copyTree(File source, File target) throws java.io.IOException {
        if (!source.isDirectory()) return 0;
        if (!target.isDirectory() && !target.mkdirs()) throw new java.io.IOException("cannot create " + target);
        File[] children = source.listFiles();
        if (children == null) return 0;
        long total = 0;
        byte[] buffer = new byte[1 << 20];
        for (File child : children) {
            File destination = new File(target, child.getName());
            if (child.isDirectory()) { total += copyTree(child, destination); continue; }
            try (java.io.FileInputStream in = new java.io.FileInputStream(child);
                 java.io.FileOutputStream out = new java.io.FileOutputStream(destination)) {
                int n;
                while ((n = in.read(buffer)) != -1) { out.write(buffer, 0, n); total += n; }
            }
        }
        return total;
    }

    /**
     * 客体的软件键盘（svc 0x21 / swkbd）：guest 线程阻塞在这里，主线程弹一个带输入框的
     * AlertDialog。取消或没有前台 Activity 时返回 null，调用方按"取消"处理，不伪造输入。
     */
    static String requestText(String title, String initial, int maxChars) {
        final MainActivity activity = current;
        if (activity == null || activity.legacyTextInput == null) return null;
        if (android.os.Looper.myLooper() == android.os.Looper.getMainLooper()) return null;
        final long started = System.nanoTime();
        Log.i("S2Arm", "Legacy keyboard request started");
        String result = activity.legacyTextInput.request(title, initial, maxChars);
        Log.i("S2Arm", "Legacy keyboard completed elapsed_ms=" + (System.nanoTime() - started) / 1_000_000 + " accepted=" + (result != null));
        return result;
    }

    /**
     * 直连安全网提示（native s2a_android_dguard_prompt 经 JNI 进这里）：游戏线程阻塞，
     * DguardNotice 弹页等到玩家选「仍然启动」。没有前台 Activity / 主线程被调时直接返回
     * ——同 iOS 提示出口拿不到窗口时记日志照走的口径（提示是提醒不是闸门）。
     */
    /** 停帧看门的屏上提示（NativeBridge.stallNotice，看门线程上来）：派回主线程按 StallNotice 显示 / 收。 */
    static void stallNotice(int kind, int seconds) {
        final MainActivity activity = current;
        if (activity == null) { Log.i("S2Arm", "stall notice " + kind + " dropped: no foreground activity"); return; }
        Log.i("S2Arm", "stall notice " + kind + " (" + seconds + " s)");
        activity.runOnUiThread(() -> { activity.stallState.on(kind, seconds, android.os.SystemClock.uptimeMillis()); activity.renderStallNotice(); });
    }
    private void renderStallNotice() {
        if (stallText == null) return;
        long now = android.os.SystemClock.uptimeMillis();
        int kind = stallState.visible(now);
        // 「约 30 秒」= 看门判停帧的窗口（ap_host.c 的 30 秒环、s2a_ap_crawl_due：30 秒里新上屏 ≤ 15 帧才救场）
        if (kind == StallNotice.PATCH_OFF) stallText.setText(getString(R.string.stall_patch_off, 30));
        else if (kind == StallNotice.WAIT) stallText.setText(R.string.stall_wait);
        stallText.setVisibility(kind == StallNotice.NONE ? android.view.View.GONE : android.view.View.VISIBLE);
        stallText.removeCallbacks(stallRender);
        long next = stallState.changeIn(now);
        if (next >= 0) stallText.postDelayed(stallRender, next + 50);
    }

    /** 档位梯子压回 / 恢复 60 帧（NativeBridge.fpsCapped，上屏线程上来）：派回主线程按 FpsCapNotice 显示 / 收。没有前台 Activity 只记日志（提示是提醒不是闸门）。 */
    static void fpsCapped(int reason, boolean fast) {
        final MainActivity activity = current;
        if (activity == null) { Log.i("S2Arm", "fps cap notice " + reason + " dropped: no foreground activity"); return; }
        Log.i("S2Arm", "fps cap notice " + reason + (fast ? " (60 FPS speeds this build up: no retry)" : ""));
        activity.runOnUiThread(() -> { if (activity.fpsCapState.on(reason, fast, android.os.SystemClock.uptimeMillis())) activity.renderFpsCap(); });
    }
    private void renderFpsCap() {
        if (fpsCapBar == null) return;
        long now = android.os.SystemClock.uptimeMillis();
        int kind = fpsCapState.visible(now);
        if (kind == FpsCapNotice.LADDER) fpsCapText.setText(R.string.fps_cap_ladder);
        else if (kind == FpsCapNotice.FAST) fpsCapText.setText(R.string.fps_cap_fast);
        else if (kind == FpsCapNotice.RESTORED) fpsCapText.setText(R.string.fps_cap_restored);
        fpsCapRetry.setVisibility(kind == FpsCapNotice.LADDER ? android.view.View.VISIBLE : android.view.View.GONE);
        fpsCapBar.setVisibility(kind == FpsCapNotice.NONE ? android.view.View.GONE : android.view.View.VISIBLE);
        fpsCapText.removeCallbacks(fpsCapRender);
        long next = fpsCapState.changeIn(now);
        if (next >= 0) fpsCapText.postDelayed(fpsCapRender, next + 50);
    }
    // 「改回 60 帧，本局不再自动降」：只有压回那条正显示时算数、只回一次（FpsCapNotice.retry），梯子下一帧放开 60 帧并本局不再压（runtime/src/qladder.c s2a_ql_retry）
    private void fpsCapRetryPressed() {
        if (!fpsCapState.retry(android.os.SystemClock.uptimeMillis())) return;
        Log.i("S2Arm", "fps cap: player chose back to 60 FPS");
        NativeBridge.ladderRetry60();
        renderFpsCap();
    }

    static void dguardPrompt(String diag) {
        final MainActivity activity = current;
        if (activity == null || activity.dguardNotice == null) { Log.i("S2Arm", "dguard prompt dropped: no foreground activity"); return; }
        if (android.os.Looper.myLooper() == android.os.Looper.getMainLooper()) return;
        activity.dguardNotice.show(diag);
    }
}
