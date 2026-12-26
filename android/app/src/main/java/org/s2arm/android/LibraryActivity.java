package org.s2arm.android;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.File;
import java.io.IOException;
import java.util.HashSet;
import java.util.Set;

/** The library never loads the native runtime. Each explicit launch is admitted again in :game. */
public final class LibraryActivity extends Activity {
    // App 界面语言（UiLanguageSettings，同 iOS「界面语言」）：进程起来时选过的语言套到这个 context，重开 App 才生效
    @Override
    protected void attachBaseContext(android.content.Context base) {
        super.attachBaseContext(UiLanguageSettings.wrap(base));
    }


    private GameLibrary library;
    private Intent openedHandled;   // 已收过的「用 S2Arm 打开」intent（onResume 每次都会再看到它）
    // 两件套导入（「放这里导入」）在界面上：这一轮每个文件的玩家句（文件名 → 句子，回到页面 / 刷新时清空）、正在导入的那一对、
    //   用 S2Arm 打开的过场（等的是哪个文件）、导入成功后要转到的那款
    private final java.util.Map<String, String> importLines = new java.util.LinkedHashMap<>();
    private String importing;
    private LinearLayout opening;
    private TextView openingText;
    private Button openingHelp;
    private String openingFile;
    private String focusTitle;
    private TextView status;
    // #528 item 15: "the last game session ended abnormally", once, above the status line; never blocks the library.
    private LinearLayout notice;
    private TextView noticeText;
    // 提示排在封面流下面（和它同在一列），占地方而不是盖在卡片的游戏名上；「更多」面板打开时右边让出面板的宽度
    private LinearLayout.LayoutParams noticeParams;
    private int panelWidth;
    private LinearLayout more;
    private android.widget.ScrollView moreScroll;
    // 右侧面板分两节，各由一个圆钮打开（同 iOS：齿轮开 App 自己的设置，调节图标开正中这款的「游戏设置」）
    static final int PANEL_APP = 0, PANEL_GAME = 1;
    private LinearLayout appSection, gameSection;
    private int panelShown = -1;   // 开着的那一节；-1 = 面板收着
    // 面板开着时系统返回键先收面板（#2535：原先返回键直接关掉游戏库）；面板收着不登记，返回照系统缺省。
    //   清单里本页声明 enableOnBackInvokedCallback="true"：不声明时 vivo Android 16（API 36）真机上回调不被询问、返回直接关页（12-05 实测）
    //   activity 级的这个声明 API 34 起才生效（API 33 只认 application 级，回调登记了也不被调用）；安卓 11–12 更是没有这个接口：
    //   只在 34+ 建对象、登记，34 以下由 onBackPressed 收面板
    private final android.window.OnBackInvokedCallback panelBack = android.os.Build.VERSION.SDK_INT >= 34 ? this::closePanel : null;
    // 面板开着时盖在面板左边的半透明遮罩：点一下收起面板（12-05 维护者：设置抽屉打开后回不去；同时面板顶上有「✕ 关闭」）
    private android.view.View scrim;
    private boolean panelBackRegistered;
    private LibraryShelf shelf;
    private FirstRunGuide guide;   // 首次进入游戏库的引导（同 iOS S2ArmGuideView）：看过就是 null
    private CheckBox fpsOverlay;
    private final Set<String> listed = new HashSet<>();
    private final Set<String> imageMissing = new HashSet<>();   // 装过、但 game.img 不见了的款：照常列着，点开说怎么放回
    private final java.util.Map<String, Integer> unusable = new java.util.HashMap<>();   // 装着、但包起不来的款 → 原因那句（R.string）：照常列着，点开说原因和办法
    private final Set<String> libraryStale = new HashSet<>();   // 能玩、但出包预编库是给别的 App 版本出的款：状态点黄，开始时提示一句（不拦）
    private final java.util.Map<String, String> names = new java.util.HashMap<>();
    private final android.os.Handler ui = new android.os.Handler(android.os.Looper.getMainLooper());
    private final LibraryRelaunch relaunch = new LibraryRelaunch(this, ui, this::show, text -> { status.setTextColor(0xFFFF5252); show(text); });
    private static final int SAVE_DIAGNOSTICS = 4,
        PICK_MOD_ZIP = 5, PICK_MOD_DIR = 6, PICK_SAVE = 7, EXPORT_SAVE = 8,
        PICK_DRIVER_ZIP = 10, PICK_DRIVER_DIR = 11, PICK_SAVE_TREE = 12;
    private static final int REQUEST_GAME_NOTIFICATIONS = 9;
    private static final String STATE_NOTIFICATION_LAUNCH = "pendingNotificationLaunch";
    private String pendingNotificationLaunch;
    // 资源替换类 mod（GameMods）：面板打开时正中那张卡片的那一款；一次只做一件（导入 / 开关 / 删除）
    private String modsTitle;
    private boolean modsBusy;
    private TextView modsGame;
    private Button modsZip, modsFolder;
    private Button driverImport, driverClear;
    private TextView driverStatus;
    private Button readinessButton;
    private LinearLayout modsList;
    private LinearLayout stallRow;   // 停帧救场关掉的帧率补丁：有标记才显示（StallOff）
    // Bundle name waiting for the system file picker (kept across activity recreation).
    private String pendingSave;
    private static final String STATE_PENDING_SAVE = "pendingDiagnosticSave";
    private static final String STATE_SAVE_TITLE = "pendingSaveTitle";
    private String pendingSaveTitle;
    // #528 第 12 项：导出存档（SaveExport）。交给系统「保存到文件」的那份路径、是不是缓存里的临时副本（拷完要删）
    private static final String STATE_EXPORT_PATH = "pendingSaveExport", STATE_EXPORT_TEMP = "pendingSaveExportTemporary",
        STATE_EXPORT_RUNNING = "pendingSaveExportWhileRunning";
    private String pendingExportPath;
    private boolean pendingExportTemporary, pendingExportWhileRunning;
    private Button exportSaveButton, exportBackupButton;
    // #528 第 13 项：社区补丁开关（CommunityPatchSettings）。面板打开时读正中那款的表，包里有补丁才显示
    private Button patchesButton;
    private CheckBox fullscreenBox;   // 满屏（#2921）：每款都列，状态见 loadPatches
    private boolean fullscreenBlocked, fullscreenReady;
    private TextView fullscreenNote;
    private CheckBox fpsBox;   // 帧率（#3176）：有社区帧率补丁的款才列，状态见 loadPatches
    private TextView fpsNote;
    private boolean fpsReady;
    private String fpsCaps;
    private String patchesTitle;
    private CommunityPatches.Table patchesTable;
    // 游戏语言（GameLanguageSettings，同 iOS 按款选）：面板打开时读正中那款支持哪些语言；想要的这款不支持时多一行说明
    private Button languageButton;
    private TextView languageNote;
    private String languageTitle;
    private java.util.List<String> languageSupported = java.util.Collections.emptyList();
    // 游戏音量（GameVolumeSettings，同 iOS 按款 0–100）：面板对准哪款就调哪款，按钮上写当前值
    private Button volumeButton;
    private String volumeTitle;
    private Button importSaveButton;
    // A caller opts in to consuming one direct child of files/import/.
    public static final String EXTRA_IMPORT_STAGING = "org.s2arm.android.IMPORT_STAGING";
    /** 电脑直传资源包（ImportReceiver）：开本地套接字 s2arm-import.&lt;包名&gt;，只收 adb（shell uid）连进来的一次传输。 */
    public static final String EXTRA_IMPORT_RECEIVE = "org.s2arm.android.IMPORT_RECEIVE";
    static final int SHELL_UID = 2000;          // adb forward 的连接由 adbd 发起，对端是 shell 用户
    static final int RECEIVE_WAIT_MS = 120000;  // 开着等电脑连进来的最长时间

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        if (state != null) {
            pendingNotificationLaunch = state.getString(STATE_NOTIFICATION_LAUNCH);
            pendingSave = state.getString(STATE_PENDING_SAVE);
            pendingSaveTitle = state.getString(STATE_SAVE_TITLE);
            pendingExportPath = state.getString(STATE_EXPORT_PATH);
            pendingExportTemporary = state.getBoolean(STATE_EXPORT_TEMP);
            pendingExportWhileRunning = state.getBoolean(STATE_EXPORT_RUNNING);
        }
        // 与 iOS 同一个样子（shell/Sources/ShellUI/CoverFlowView.swift）：横屏封面流，点正中的卡片开始玩。
        //   右上三个圆钮各开各的：调节图标开「游戏设置」（正中这款：存档、补丁、语言、mod），手柄钮列出已连接的手柄，
        //   齿轮开「App 设置」（导入说明、画质、帧率显示、联机、诊断）；两节共用右侧一块面板。
        float density = getResources().getDisplayMetrics().density;
        android.widget.FrameLayout root = new android.widget.FrameLayout(this);
        more = new LinearLayout(this); more.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(20 * density);
        more.setPadding(pad, pad, pad, pad);
        appSection = new LinearLayout(this); appSection.setOrientation(LinearLayout.VERTICAL);
        gameSection = new LinearLayout(this); gameSection.setOrientation(LinearLayout.VERTICAL);
        Button closePanel = new Button(this);   // 看得见的关闭：面板顶上第一行
        closePanel.setText("✕  " + getString(R.string.panel_close));
        closePanel.setOnClickListener(v -> closePanel());
        more.addView(closePanel);
        more.addView(appSection); more.addView(gameSection);
        TextView appHeader = new TextView(this); appHeader.setText(R.string.settings_app_section);
        appHeader.setTextColor(0xFFFFFFFF); appHeader.setTextSize(20); appHeader.setPadding(0, 0, 0, pad / 2);
        appSection.addView(appHeader);
        TextView gameHeader = new TextView(this); gameHeader.setText(R.string.settings_game_section);
        gameHeader.setTextColor(0xFFFFFFFF); gameHeader.setTextSize(20);
        gameSection.addView(gameHeader);
        // 这一节对准的是哪一款（面板打开时正中那张卡片）
        modsGame = new TextView(this); modsGame.setTextColor(0xFFB0B0B0); modsGame.setTextSize(12); modsGame.setPadding(0, 0, 0, pad / 2);
        gameSection.addView(modsGame);
        // 面板项多了（加了 mod 一节）横屏放不下：整块可滚
        moreScroll = new android.widget.ScrollView(this); moreScroll.setVisibility(android.view.View.GONE);
        moreScroll.setBackgroundColor(0xF01A1A1C);
        moreScroll.addView(more);
        shelf = new LibraryShelf(this, new LibraryShelf.Listener() {
            @Override public void play(String titleId) { launch(titleId); }
            @Override public void openGameSettings() { togglePanel(PANEL_GAME); }
            @Override public void openControllers() { ControllerList.show(LibraryActivity.this); }
            @Override public void openSettings() { togglePanel(PANEL_APP); }
            @Override public void refreshImports() { LibraryActivity.this.refreshImports(); }
            @Override public void importHelp() { showImportHelp(); }
            @Override public void packOnPhone() { openPack(); }
            @Override public void longPress(String titleId) { gameMenu(titleId); }
        });
        // 封面流（连同浮在它底部的状态行）占满余下的高度；「上一局异常结束」提示排在它下面，没有提示时高度为 0，封面流照旧满屏。
        //   状态行照旧浮在卡片上（#1230 维护者选的做法：不为导入进度让卡片一缩一放）
        android.widget.FrameLayout stage = new android.widget.FrameLayout(this);
        stage.addView(shelf, new android.widget.FrameLayout.LayoutParams(-1, -1));
        LinearLayout column = new LinearLayout(this); column.setOrientation(LinearLayout.VERTICAL);
        column.addView(stage, new LinearLayout.LayoutParams(-1, 0, 1f));
        root.addView(column, new android.widget.FrameLayout.LayoutParams(-1, -1));
        // 停帧救场关掉的帧率补丁（StallOff）：正中那款有标记才出这一行（放在面板最上面：面板要滚动，放底下玩家看不到），「重新打开」删标记、下次起局照常开
        stallRow = new LinearLayout(this); stallRow.setOrientation(LinearLayout.VERTICAL);
        TextView stallNote = new TextView(this); stallNote.setText(R.string.stall_off_note); stallNote.setTextColor(0xFFFFFFFF);
        stallRow.addView(stallNote);
        Button stallReopen = new Button(this); stallReopen.setText(R.string.stall_reopen);
        stallReopen.setOnClickListener(v -> reopenStall());
        stallRow.addView(stallReopen);
        stallRow.setVisibility(android.view.View.GONE);
        gameSection.addView(stallRow);
        // 导入游戏：每款两个文件（.s2arm + .img）放进「放这里导入」，App 启动 / 回前台自动扫；这颗钮开说明，说明里有「刷新」。
        //   原来的「导入游戏包…」（选资源包文件夹）和「原地使用游戏文件夹…」认的是带 manifest.json 的资源包目录，两件套下玩家手里没有这种目录，去掉
        Button importButton = new Button(this); importButton.setText(R.string.import_games);
        importButton.setOnClickListener(v -> showImportHelp());
        appSection.addView(importButton);
        // 在手机上出包（Beta）：玩家选自己放原件 + prod.keys 的目录、原地读，出好的两件套进「放这里导入」由上面的导入接手（PackActivity / PackService）
        Button packButton = new Button(this); packButton.setText(R.string.odpack_entry);
        packButton.setAllCaps(false);   // 按钮缺省全大写会把「Beta」显示成「BETA」（库页卡片上那颗同样关了）
        packButton.setOnClickListener(v -> openPack());
        appSection.addView(packButton);
        TextView packNote = new TextView(this); packNote.setText(R.string.odpack_beta_note);
        packNote.setTextColor(0xFFB0B0B0); packNote.setTextSize(12);
        appSection.addView(packNote);
        android.content.SharedPreferences display = getSharedPreferences("display", MODE_PRIVATE);
        fpsOverlay = new CheckBox(this);
        fpsOverlay.setText(R.string.fps_overlay_show);
        fpsOverlay.setTextColor(0xFFFFFFFF);
        fpsOverlay.setChecked(display.getBoolean("fps", false));
        fpsOverlay.setOnCheckedChangeListener((button, checked) -> {
            if (display.getBoolean("fps", false) != checked)
                display.edit().putBoolean("fps", checked).apply();
        });
        appSection.addView(fpsOverlay);
        // 浮层分项（#3252）：帧数 / 内存 / 温度可分别关，缺省都开；存 display/fps_frames、fps_memory、fps_temperature
        appSection.addView(fpsItem(display, PerfBrief.PREF_FPS, R.string.fps_overlay_item_fps));
        appSection.addView(fpsItem(display, PerfBrief.PREF_MEMORY, R.string.fps_overlay_item_memory));
        appSection.addView(fpsItem(display, PerfBrief.PREF_TEMPERATURE, R.string.fps_overlay_item_temperature));
        // 浮层位置（#2993）：上中（缺省，原位置）/ 四角，存 display/fps_pos，游戏进程开局与回前台时读（MainActivity.placeFrameRate）
        android.widget.LinearLayout fpsPosRow = new android.widget.LinearLayout(this);
        fpsPosRow.setOrientation(android.widget.LinearLayout.HORIZONTAL);
        TextView fpsPosLabel = new TextView(this);
        fpsPosLabel.setText(R.string.fps_overlay_position); fpsPosLabel.setTextColor(0xFFFFFFFF);
        fpsPosRow.addView(fpsPosLabel);
        android.widget.Spinner fpsPos = new android.widget.Spinner(this);
        android.widget.ArrayAdapter<CharSequence> fpsPosItems = android.widget.ArrayAdapter.createFromResource(this,
            R.array.fps_overlay_positions, android.R.layout.simple_spinner_item);
        fpsPosItems.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        fpsPos.setAdapter(fpsPosItems);
        fpsPos.setSelection(PerfBrief.position(display.getInt("fps_pos", PerfBrief.POS_TOP)));
        fpsPos.setOnItemSelectedListener(new android.widget.AdapterView.OnItemSelectedListener() {
            @Override public void onItemSelected(android.widget.AdapterView<?> parent, android.view.View view, int which, long id) {
                if (display.getInt("fps_pos", PerfBrief.POS_TOP) != which) display.edit().putInt("fps_pos", which).apply();
            }
            @Override public void onNothingSelected(android.widget.AdapterView<?> parent) { }
        });
        fpsPosRow.addView(fpsPos);
        appSection.addView(fpsPosRow);
        // 画质提升（#3413，同 iOS 同名项四档）：标准（缺省）/ 2D 游戏专用 / 锐利放大（EASU）/ FSR 锐化放大。存 display/scaling_filter，
        //   游戏进程开局时读（MainActivity → NativeBridge.configureScalingFilter）；旧「高画质 / 更省电」按 ScalingFilter.index 迁过来
        android.widget.LinearLayout qualityRow = new android.widget.LinearLayout(this);
        qualityRow.setOrientation(android.widget.LinearLayout.HORIZONTAL);
        TextView qualityLabel = new TextView(this);
        qualityLabel.setText(R.string.scaling_filter); qualityLabel.setTextColor(0xFFFFFFFF);
        qualityRow.addView(qualityLabel);
        android.widget.Spinner quality = new android.widget.Spinner(this);
        android.widget.ArrayAdapter<CharSequence> qualityItems = android.widget.ArrayAdapter.createFromResource(this,
            R.array.scaling_filter_labels, android.R.layout.simple_spinner_item);
        qualityItems.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        quality.setAdapter(qualityItems);
        quality.setSelection(ScalingFilter.index(display.getString(ScalingFilter.PREF, null), display.getBoolean(ScalingFilter.LEGACY_PREF, false)));
        quality.setOnItemSelectedListener(new android.widget.AdapterView.OnItemSelectedListener() {
            @Override public void onItemSelected(android.widget.AdapterView<?> parent, android.view.View view, int which, long id) {
                String value = ScalingFilter.value(which);
                if (!value.equals(display.getString(ScalingFilter.PREF, null)))
                    display.edit().putString(ScalingFilter.PREF, value).remove(ScalingFilter.LEGACY_PREF).apply();
            }
            @Override public void onNothingSelected(android.widget.AdapterView<?> parent) { }
        });
        qualityRow.addView(quality);
        appSection.addView(qualityRow);
        android.widget.TextView qualityNote = new android.widget.TextView(this);
        qualityNote.setText(R.string.scaling_filter_note); qualityNote.setTextColor(0xFFB0B0B0); qualityNote.setTextSize(12);
        appSection.addView(qualityNote);
        // App 界面语言（UiLanguageSettings，同 iOS「界面语言」）：七项，重开 App 后生效（下面那句常驻提示，选了再弹一次）
        Button uiLanguage = new Button(this);
        uiLanguage.setText(UiLanguageSettings.item(this));
        uiLanguage.setOnClickListener(v -> UiLanguageSettings.show(this, () -> uiLanguage.setText(UiLanguageSettings.item(this))));
        appSection.addView(uiLanguage);
        android.widget.TextView uiLanguageNote = new android.widget.TextView(this);
        uiLanguageNote.setText(R.string.ui_language_restart); uiLanguageNote.setTextColor(0xFFB0B0B0); uiLanguageNote.setTextSize(12);
        appSection.addView(uiLanguageNote);
        Button ldnButton = new Button(this); ldnButton.setText(R.string.ldn_settings);
        ldnButton.setOnClickListener(v -> AndroidLdnSettings.show(this));
        appSection.addView(ldnButton);
        // #528 item 15: works without any game; the bundle goes to whatever app the player picks.
        // 故障报修（同 iOS 设置里唯一的诊断入口）：上传换短码；导出 / 保存到文件放在报修页底部当退路
        //   （有的分享面板，比如小米的，没有「存成文件」，系统文件选择器总有），两条都用这颗钮显示忙碌状态。
        Button exportButton = new Button(this); exportButton.setText(R.string.report_problem);
        exportButton.setOnClickListener(v -> ReportDialog.show(this, () -> exportDiagnostics(exportButton, false), () -> exportDiagnostics(exportButton, true)));
        appSection.addView(exportButton);
        // GPU 就绪检查：读原生写的 files/devprofile/*.json（GPU/驱动身份、Vulkan 扩展与特性、内存、子组）与
        //   files/capprobe 判定，整理成一页可复制的报告（Peanuts 的 readiness 同一思路）。
        readinessButton = new Button(this); readinessButton.setText(R.string.gpu_readiness_open);
        readinessButton.setOnClickListener(v -> showReadiness());
        appSection.addView(readinessButton);
        // 第三方 Vulkan 驱动（Turnip 等）：玩家入口。原生读 <externalFilesDir>/gpu_drivers/selected.txt，下次起局生效。
        driverImport = new Button(this); driverImport.setText(R.string.gpu_driver_import);
        driverImport.setOnClickListener(v -> new android.app.AlertDialog.Builder(this)
            .setTitle(R.string.gpu_driver_import)
            .setItems(new CharSequence[] {getString(R.string.gpu_driver_zip), getString(R.string.gpu_driver_folder)},
                (dialog, which) -> startActivityForResult(which == 0
                    ? new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                    : new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), which == 0 ? PICK_DRIVER_ZIP : PICK_DRIVER_DIR))
            .show());
        appSection.addView(driverImport);
        driverStatus = new TextView(this); driverStatus.setTextColor(0xFFB0B0B0); driverStatus.setTextSize(12);
        appSection.addView(driverStatus);
        driverClear = new Button(this); driverClear.setText(R.string.gpu_driver_clear);
        driverClear.setOnClickListener(v -> {
            GpuDriverImport.clear(this);
            showDriver();
            android.widget.Toast.makeText(this, R.string.gpu_driver_cleared, android.widget.Toast.LENGTH_LONG).show();
        });
        appSection.addView(driverClear);
        showDriver();
        // 调试入口：am start -n <pkg>/.LibraryActivity --es s2arm.debug_gpu_driver_zip <绝对路径>（门开才认）
        String cliZip = DebugGate.open() ? getIntent().getStringExtra("s2arm.debug_gpu_driver_zip") : null;
        if (cliZip != null && !cliZip.isEmpty()) {
            File picked = new File(cliZip);
            new Thread(() -> {
                GpuDriverImport.Result result = GpuDriverImport.importFile(this, picked);
                runOnUiThread(() -> {
                    showDriver();
                    android.widget.Toast.makeText(this, driverMessage(result), android.widget.Toast.LENGTH_LONG).show();
                });
            }, "s2a-gpu-driver-cli").start();
        }
        // 调试入口：am start -n <pkg>/.LibraryActivity --es s2arm.debug_gpu_readiness true（把报告打进 logcat）
        if (DebugGate.open() && getIntent().getBooleanExtra("s2arm.debug_gpu_readiness", false)) {
            GpuReadiness.Report report = GpuReadiness.build(this);
            for (String line : GpuReadiness.text(report).split("\n"))
                android.util.Log.i("S2Arm", "gpu readiness| " + line);
        }
        importSaveButton = new Button(this);
        importSaveButton.setText(R.string.import_save);
        importSaveButton.setOnClickListener(v -> pickSave());
        gameSection.addView(importSaveButton);
        // #528 第 12 项：导出当前存档 / 恢复前备份（文案同 iOS 存档页 save.export / save.exportBackup）
        exportSaveButton = new Button(this);
        exportSaveButton.setText(R.string.export_save);
        exportSaveButton.setOnClickListener(v -> exportSave(false));
        gameSection.addView(exportSaveButton);
        exportBackupButton = new Button(this);
        exportBackupButton.setText(R.string.export_save_backup);
        exportBackupButton.setOnClickListener(v -> exportSave(true));
        gameSection.addView(exportBackupButton);
        // 满屏（#2921，同 iOS 设置页画面组「满屏」：同一句文案、同一套生效值 CommunityPatches.fullscreenOn）：每款都列；
        //   开 = 有自适应满屏补丁的由补丁铺满、没有的走我方通用满屏；关 = 补丁不加载、我方满屏也不开，原比例加黑边；能力清单判满屏坏 = 显示关、拨不动。
        //   带补丁的款下面一行「社区满屏补丁接管」。拨了马上存、下次起局生效
        fullscreenBox = new CheckBox(this);
        fullscreenBox.setText(R.string.settings_toggle_fullscreen);
        fullscreenBox.setTextColor(0xFFFFFFFF);
        fullscreenBox.setVisibility(android.view.View.GONE);
        fullscreenBox.setOnCheckedChangeListener((button, checked) -> {
            CommunityPatches.Table table = patchesTable; String titleId = patchesTitle;
            if (titleId == null || !fullscreenReady) return;
            if (fullscreenBlocked) return;
            if (CommunityPatches.fullscreenOn(CommunityPatchSettings.fullscreenChosen(this, titleId), false, table, CommunityPatchSettings.saved(this, titleId)) == checked) return;   // 按读到的状态摆开关不算玩家点
            CommunityPatchSettings.setFullscreen(this, titleId, table, checked);
        });
        gameSection.addView(fullscreenBox);
        fullscreenNote = new TextView(this);
        fullscreenNote.setText(R.string.settings_fullscreen_patch_note);
        fullscreenNote.setTextColor(0xFFB0B0B0);
        fullscreenNote.setTextSize(12);
        fullscreenNote.setVisibility(android.view.View.GONE);
        gameSection.addView(fullscreenNote);
        // 帧率（#3176，同 iOS 游戏选项「帧率」）：有社区帧率补丁的款才出；拨了马上存、下次起局生效。被停帧救场关着的，拨开 = 重新打开
        fpsBox = new CheckBox(this);
        fpsBox.setText(R.string.settings_fps_title);
        fpsBox.setTextColor(0xFFFFFFFF);
        fpsBox.setVisibility(android.view.View.GONE);
        fpsBox.setOnCheckedChangeListener((button, checked) -> {
            String titleId = patchesTitle;
            if (titleId == null || !fpsReady) return;
            if (fpsOn(titleId) == checked) return;   // 按读到的状态摆开关不算玩家拨
            if (checked && StallOff.marked(getFilesDir(), titleId) && !reopenStall(titleId)) { fpsBox.setChecked(false); return; }
            CommunityPatchSettings.setFps(this, titleId, checked);
        });
        gameSection.addView(fpsBox);
        fpsNote = new TextView(this);
        fpsNote.setTextColor(0xFFB0B0B0);
        fpsNote.setTextSize(12);
        fpsNote.setVisibility(android.view.View.GONE);
        gameSection.addView(fpsNote);
        patchesButton = new Button(this);
        patchesButton.setText(R.string.cpatch_open);
        patchesButton.setVisibility(android.view.View.GONE);
        patchesButton.setOnClickListener(v -> {
            if (patchesTable != null && patchesTitle != null) CommunityPatchSettings.show(this, patchesTitle, patchesTable);
        });
        gameSection.addView(patchesButton);
        languageButton = new Button(this);
        languageButton.setText(R.string.game_language);
        languageButton.setVisibility(android.view.View.GONE);
        languageButton.setOnClickListener(v -> {
            String titleId = languageTitle;
            if (titleId != null) GameLanguageSettings.show(this, titleId, languageSupported, () -> showLanguageNote(titleId));
        });
        gameSection.addView(languageButton);
        languageNote = new TextView(this);
        languageNote.setTextColor(0xFFB0B0B0);
        languageNote.setVisibility(android.view.View.GONE);
        gameSection.addView(languageNote);
        volumeButton = new Button(this);
        volumeButton.setVisibility(android.view.View.GONE);
        volumeButton.setOnClickListener(v -> {
            String titleId = volumeTitle;
            if (titleId != null) GameVolumeSettings.showLibrary(this, titleId, () -> showVolume(titleId));
        });
        gameSection.addView(volumeButton);
        // 资源替换类 mod（口径同 pack/jobs/mods.py）：按游戏放，落到这款起局用的 state 目录 mods/（GameMods.modsDir），下次起局叠上
        TextView modsHeader = new TextView(this); modsHeader.setText(R.string.mods_title); modsHeader.setTextColor(0xFFFFFFFF);
        gameSection.addView(modsHeader);
        modsZip = new Button(this); modsZip.setText(R.string.mods_import_zip);
        modsZip.setOnClickListener(v -> startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), PICK_MOD_ZIP));
        gameSection.addView(modsZip);
        modsFolder = new Button(this); modsFolder.setText(R.string.mods_import_folder);
        modsFolder.setOnClickListener(v -> startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), PICK_MOD_DIR));
        gameSection.addView(modsFolder);
        modsList = new LinearLayout(this); modsList.setOrientation(LinearLayout.VERTICAL);
        gameSection.addView(modsList);
        TextView modsNote = new TextView(this);
        modsNote.setText(R.string.mods_note); modsNote.setTextColor(0xFFB0B0B0); modsNote.setTextSize(12);
        gameSection.addView(modsNote);
        panelWidth = Math.round(320 * density);
        scrim = new android.view.View(this);
        scrim.setBackgroundColor(0x66000000);
        scrim.setVisibility(android.view.View.GONE);
        scrim.setOnClickListener(v -> closePanel());
        root.addView(scrim, new android.widget.FrameLayout.LayoutParams(-1, -1));   // 在面板之前加：盖住面板以外的部分，面板本身照常可点
        root.addView(moreScroll, new android.widget.FrameLayout.LayoutParams(panelWidth, -1, android.view.Gravity.END));   // 在 column 之后加：面板盖在提示和状态行上面
        notice = new LinearLayout(this); notice.setOrientation(LinearLayout.VERTICAL); notice.setVisibility(android.view.View.GONE);
        notice.setPadding(pad, pad / 2, pad, pad / 2); notice.setBackgroundColor(0xE6332A12);
        noticeText = new TextView(this); noticeText.setTextColor(0xFFFFFFFF);
        notice.addView(noticeText);
        // 「故障报修…」直接打开报修页：与 App 设置里那颗钮同一条路（上传拿短码，导出 / 保存在报修页里），忙碌状态也在那颗钮上
        LinearLayout noticeActions = new LinearLayout(this);
        Button noticeReport = new Button(this); noticeReport.setText(R.string.report_problem);
        noticeReport.setOnClickListener(v -> { hideNotice(); exportButton.performClick(); });
        Button noticeDismiss = new Button(this); noticeDismiss.setText(R.string.last_session_dismiss);
        noticeDismiss.setOnClickListener(v -> hideNotice());
        noticeActions.addView(noticeReport); noticeActions.addView(noticeDismiss);
        notice.addView(noticeActions);
        noticeParams = new LinearLayout.LayoutParams(-1, -2);
        column.addView(notice, noticeParams);
        // 状态行只给玩家看得懂的：导入进度、失败原因；库清单（Games: 文件数 / 哈希…）只进日志，不上屏
        status = new TextView(this); status.setVisibility(android.view.View.GONE);
        status.setTextColor(0xFFFFFFFF); status.setPadding(pad, pad / 2, pad, pad / 2); status.setBackgroundColor(0xB3000000);
        stage.addView(status, new android.widget.FrameLayout.LayoutParams(-1, -2, android.view.Gravity.BOTTOM));
        // 用 S2Arm 打开 .s2arm 的过场：盖在游戏库正中，「正在导入 X…」→ 成功收起并转到这款 / 没成说玩家句（缺 .img 时旁边给「怎么拷进来」）。
        //   「知道了」随时能关：关了导入照常在后台做完，结论照样上状态行
        opening = new LinearLayout(this); opening.setOrientation(LinearLayout.VERTICAL); opening.setVisibility(android.view.View.GONE);
        opening.setPadding(pad, pad, pad, pad); opening.setBackgroundColor(0xF01A1A1C);
        openingText = new TextView(this); openingText.setTextColor(0xFFFFFFFF); openingText.setTextSize(16);
        opening.addView(openingText);
        LinearLayout openingActions = new LinearLayout(this);
        openingHelp = new Button(this); openingHelp.setText(R.string.import_how);
        openingHelp.setOnClickListener(v -> showImportHelp());
        Button openingClose = new Button(this); openingClose.setText(R.string.import_dismiss);
        openingClose.setOnClickListener(v -> hideOpening());
        openingActions.addView(openingHelp); openingActions.addView(openingClose);
        opening.addView(openingActions);
        root.addView(opening, new android.widget.FrameLayout.LayoutParams(Math.round(420 * density), -2, android.view.Gravity.CENTER));
        setContentView(root);
        guide = FirstRunGuide.showIfFirst(this);   // 第一次显示库页：三页引导（设置 / 金手指 / 故障报修在哪），看过不再弹
        library = new GameLibrary(getApplicationContext(), new GameLibrary.Listener() {
            @Override public void onStatus(String text) { runOnUiThread(() -> {
                if (isDestroyed()) return;   // 库清单只进日志（GameLibrary.logLibrary），这里收到的都是给玩家看的状态
                status.setText(importing == null ? text : importing + "\n" + text);   // 两件套导入中的进度（GB / MB）跟在「正在导入 X」下面
                status.setVisibility(android.view.View.VISIBLE);
            }); }
            @Override public void onGameAvailable(String titleId, String name, java.io.File art) { runOnUiThread(() -> {
                if (isDestroyed()) return;
                if (imageMissing.remove(titleId)) { shelf.addGame(titleId, name, art); shelf.setReady(titleId, true); }   // 放回 / 重导以后恢复成能玩
                if (unusable.remove(titleId) != null) { names.put(titleId, name); shelf.addGame(titleId, name, art); shelf.setReady(titleId, true); }   // 重新出包推过来以后恢复成能玩
                if (libraryStale.remove(titleId)) shelf.setReady(titleId, true);   // 重新出包以后库对上了：恢复绿点（还旧会紧跟着再报 onGameLibraryStale）
                if (!listed.add(titleId)) return;
                names.put(titleId, name);
                shelf.addGame(titleId, name, art);
                if (titleId.equals(focusTitle)) { focusTitle = null; shelf.select(titleId); }   // 刚导入的新款：上了库就转过去
            }); }
            @Override public void onGameImageMissing(String titleId, String name, java.io.File art) { runOnUiThread(() -> {
                if (isDestroyed()) return;   // 不从库里消失：照常列着、状态点变黄，点开说怎么放回
                names.put(titleId, name);
                if (listed.add(titleId) || imageMissing.add(titleId)) shelf.addGame(titleId, name, art);
                imageMissing.add(titleId);
                unusable.remove(titleId);
                shelf.setReady(titleId, false);
            }); }
            @Override public void onGameUnusable(String titleId, String name, java.io.File art, int reasonRes) { runOnUiThread(() -> {
                if (isDestroyed()) return;   // 包起不来也不从库里消失：照常列着、状态点变黄，点开说原因和办法（同 iOS 坏包留在库里）
                names.put(titleId, name);
                if (listed.add(titleId) || !unusable.containsKey(titleId)) shelf.addGame(titleId, name, art);
                unusable.put(titleId, reasonRes);
                imageMissing.remove(titleId);
                shelf.setReady(titleId, false);
            }); }
            @Override public void onGameLibraryStale(String titleId) { runOnUiThread(() -> {
                if (isDestroyed() || imageMissing.contains(titleId) || unusable.containsKey(titleId)) return;
                libraryStale.add(titleId);
                shelf.setReady(titleId, false);   // 照常能玩，只是状态点变黄：开始时提示一句、不拦
            }); }
            @Override public void onImportStart(String s2armName, String imgName, long bytes) { runOnUiThread(() -> {
                if (isDestroyed()) return;   // 真开始解开这一对时才说「正在导入 X」；结论到了（importResult）就收掉
                importing = getString(R.string.import_running, ImportFolder.gameName(s2armName), GameMods.size(bytes));
                showImports();
            }); }
            @Override public void onImportResult(TwoFileImport.Result result) {
                runOnUiThread(() -> { if (!isDestroyed()) importResult(result); });
            }
        });
    }

    /** 收起面板（返回键 / 返回手势、面板顶上的「✕ 关闭」、点面板外的遮罩，三处同一个入口）；面板收着时什么都不做 */
    private void closePanel() { if (panelShown >= 0) togglePanel(panelShown); }
    // API 30–33 走 onBackPressed；API 34+ 由上面登记的 panelBack 接（本页声明的 enableOnBackInvokedCallback 34 起生效）
    @android.annotation.SuppressLint("GestureBackNavigation")
    @Override public void onBackPressed() {
        if (android.os.Build.VERSION.SDK_INT < 34 && panelShown >= 0) closePanel();
        else super.onBackPressed();
    }

    /** 圆钮开面板的一节：再点同一个收起，点另一个换到那一节（面板不收）。游戏设置每次打开都对准正中那款重读。 */
    private void togglePanel(int section) {
        boolean open = panelShown != section;
        panelShown = open ? section : -1;
        appSection.setVisibility(section == PANEL_APP ? android.view.View.VISIBLE : android.view.View.GONE);
        gameSection.setVisibility(section == PANEL_GAME ? android.view.View.VISIBLE : android.view.View.GONE);
        moreScroll.setVisibility(open ? android.view.View.VISIBLE : android.view.View.GONE);
        scrim.setVisibility(open ? android.view.View.VISIBLE : android.view.View.GONE);
        // 面板开着时提示让出右边：三个按钮都露在面板左边，面板最下面几行也点得到
        noticeParams.setMarginEnd(open ? panelWidth : 0);
        notice.setLayoutParams(noticeParams);
        if (open && section == PANEL_GAME) openMods(shelf.selectedId());
        if (android.os.Build.VERSION.SDK_INT >= 34 && open != panelBackRegistered) {
            if (open) getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, panelBack);
            else getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(panelBack);
            panelBackRegistered = open;
        }
    }

    // ---- 两件套导入（「放这里导入」）----

    private String folderShown() {
        java.io.File[] media = getExternalMediaDirs();
        return ImportFolder.shown(media == null || media.length == 0 ? null : media[0],
            android.os.Environment.getExternalStorageDirectory(), getPackageName());
    }

    /** 「刷新」：马上再扫一遍导入文件夹（同回到前台时那一遍）。 */
    private void refreshImports() {
        status.setVisibility(android.view.View.GONE);
        importLines.clear();
        TwoFileImport.clearFailures();   // 点刷新就是要再试一次：失败记录清空再扫（腾出空间 / 退出游戏以后照常重导）
        library.scanImports();
        showImports();
    }

    private void openPack() {
        startActivity(new android.content.Intent(this, PackActivity.class));
    }

    /** 导入说明（空库「怎么拷进来」、App 设置「导入游戏…」、过场里的「怎么拷进来」同一页）：位置 + 几种拷法，附「刷新」。 */
    private void showImportHelp() {
        new android.app.AlertDialog.Builder(this)
            .setTitle(R.string.import_how_title)
            .setMessage(getString(R.string.import_how_text, folderShown()))
            .setPositiveButton(R.string.import_refresh, (dialog, which) -> refreshImports())
            .setNegativeButton(R.string.import_dismiss, null)
            .show();
    }

    /** 状态行：这一轮各文件的玩家句，下面跟着「正在导入 X（大小）…」（原生正在解开的那一对，onImportStart 设、结论到了收）。都没有就不动状态行。 */
    private void showImports() {
        StringBuilder text = new StringBuilder();
        for (String line : importLines.values()) text.append(text.length() == 0 ? "" : "\n").append(line);
        if (importing != null) text.append(text.length() == 0 ? "" : "\n").append(importing);
        if (text.length() > 0) show(text.toString());
    }

    /** 一个文件的结论：玩家句进状态行（不带码和 detail）；成功转到这款；是过场在等的那个文件就在过场上说。 */
    private void importResult(TwoFileImport.Result result) {
        String line = ImportNotice.text(this, result);
        boolean ok = TwoFileImport.Code.OK.equals(result.code);
        importLines.put(result.file, line);
        importing = null;   // 一对一对按顺序导：结论到了，正在导的那一对就结束了
        if (ok) {
            if (listed.contains(result.titleId)) shelf.select(result.titleId);   // 已在库里（换了新版本）：直接转过去
            else focusTitle = result.titleId;                                     // 新款：上了库（onGameAvailable）再转
        }
        showImports();
        if (openingFile == null || !openingFile.equalsIgnoreCase(result.file)) return;
        if (ok) { hideOpening(); return; }
        openingText.setText(line);
        openingHelp.setVisibility(ImportNotice.missingHalf(result.code) ? android.view.View.VISIBLE : android.view.View.GONE);
    }

    /** 用 S2Arm 打开：先盖上「正在导入 X…」，等这个文件的结论（落进导入文件夹的名字同 TwoFileImport.receive）。 */
    private void showOpening(String displayName) {
        openingFile = ImportFolder.openedFile(displayName);
        openingText.setText(getString(R.string.import_opening, ImportFolder.gameName(openingFile)));
        openingHelp.setVisibility(android.view.View.GONE);
        opening.setVisibility(android.view.View.VISIBLE);
    }

    private void hideOpening() {
        openingFile = null;
        opening.setVisibility(android.view.View.GONE);
    }

    /** 别的 App 给的文件名（同 GameLibrary.receiveOpened 的取法：OpenableColumns.DISPLAY_NAME，取不到为 null）。 */
    private String openedName(android.net.Uri uri) {
        try (android.database.Cursor c = getContentResolver().query(uri, new String[] {android.provider.OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToNext()) return c.getString(0);
        } catch (RuntimeException unnamed) {
            android.util.Log.w("S2Arm", "Opened file has no display name", unnamed);
        }
        return null;
    }

    // ---- 资源替换类 mod ----

    private interface ModsJob { GameMods.Result run(File home, String titleId) throws IOException, GameMods.Failure; }

    /** 面板打开：对准正中那款，列出它的 mod。 */
    private void openMods(String titleId) {
        modsTitle = titleId;
        stallRow.setVisibility(titleId != null && StallOff.marked(getFilesDir(), titleId) ? android.view.View.VISIBLE : android.view.View.GONE);
        modsList.removeAllViews();
        if (titleId == null) {
            patchesTitle = null;
            patchesTable = null;
            patchesButton.setVisibility(android.view.View.GONE);
            fullscreenBox.setVisibility(android.view.View.GONE);
            fullscreenNote.setVisibility(android.view.View.GONE);
            fpsBox.setVisibility(android.view.View.GONE);
            fpsNote.setVisibility(android.view.View.GONE);
            languageTitle = null;
            languageButton.setVisibility(android.view.View.GONE);
            languageNote.setVisibility(android.view.View.GONE);
            volumeTitle = null;
            volumeButton.setVisibility(android.view.View.GONE);
            modsGame.setText(getString(R.string.mods_no_game));
            setModsEnabled(false);
            return;
        }
        modsGame.setText(getString(R.string.mods_for_game, label(titleId)));
        loadPatches(titleId);
        loadLanguages(titleId);
        showVolume(titleId);
        setModsEnabled(!modsBusy);
        if (!modsBusy) mods(null);
    }

    /** 后台读这款包里的社区补丁表：有能开关的补丁才显示「社区补丁…」；没有表不显示，读坏了在状态行说原因。 */
    private void loadPatches(String titleId) {
        patchesTitle = titleId;
        patchesTable = null;
        fullscreenReady = false;
        fpsReady = false;
        fpsBox.setVisibility(android.view.View.GONE);
        fpsNote.setVisibility(android.view.View.GONE);
        patchesButton.setVisibility(android.view.View.GONE);
        fullscreenBox.setVisibility(android.view.View.GONE);
        fullscreenNote.setVisibility(android.view.View.GONE);
        android.content.Context app = getApplicationContext();
        new Thread(() -> {
            CommunityPatches.Table table = null;
            String caps = null;
            boolean failed = false, blocked = false;
            try {
                String text = CommunityPatchSettings.table(app, titleId);
                if (text != null) table = CommunityPatches.parse(text);
                caps = CommunityPatchSettings.caps(app, titleId);
                blocked = CommunityPatches.fullscreenBlocked(caps);
            } catch (java.io.IOException | BootContract.BadGame | RuntimeException error) {
                android.util.Log.w("S2Arm", "Community patch table unreadable for " + titleId, error);   // 原因只进日志
                failed = true;
            }
            CommunityPatches.Table loaded = table;
            String capsText = caps;
            boolean unreadable = failed, broken = blocked;
            runOnUiThread(() -> {
                if (isDestroyed() || !titleId.equals(patchesTitle)) return;
                if (unreadable) { show(getString(R.string.cpatch_load_failed)); return; }
                patchesTable = loaded;
                patchesButton.setVisibility(loaded != null && !loaded.isEmpty() ? android.view.View.VISIBLE : android.view.View.GONE);
                boolean adaptive = loaded != null && !loaded.families.isEmpty();
                fullscreenBlocked = broken;
                fullscreenBox.setChecked(CommunityPatches.fullscreenOn(CommunityPatchSettings.fullscreenChosen(this, titleId), broken, loaded, CommunityPatchSettings.saved(this, titleId)));
                fullscreenBox.setEnabled(!broken);
                fullscreenReady = true;
                fullscreenBox.setVisibility(android.view.View.VISIBLE);
                fullscreenNote.setVisibility(adaptive && !broken ? android.view.View.VISIBLE : android.view.View.GONE);
                if (!CommunityPatches.hasFps(loaded)) return;
                fpsCaps = capsText;
                fpsBox.setChecked(fpsOn(titleId));
                fpsReady = true;
                fpsNote.setText(loaded.fpsTarget > 0 ? getString(R.string.settings_fps_patch_note, loaded.fpsTarget) : getString(R.string.settings_patch_note));
                fpsBox.setVisibility(android.view.View.VISIBLE);
                fpsNote.setVisibility(android.view.View.VISIBLE);
            });
        }, "s2a-cpatch-table").start();
    }

    /** 后台读这款支持哪些游戏语言（control.nacp）：读完显示「游戏语言」；读不到当不知道（全列），原因进日志。 */
    private void loadLanguages(String titleId) {
        languageTitle = titleId;
        languageSupported = java.util.Collections.emptyList();
        languageButton.setVisibility(android.view.View.GONE);
        languageNote.setVisibility(android.view.View.GONE);
        android.content.Context app = getApplicationContext();
        new Thread(() -> {
            java.util.List<String> supported = java.util.Collections.emptyList();
            try {
                supported = GameLanguageSettings.supported(app, titleId);
            } catch (java.io.IOException | BootContract.BadGame | RuntimeException error) {
                android.util.Log.w("S2Arm", "Game languages unreadable for " + titleId + "; listing all", error);
            }
            java.util.List<String> loaded = supported;
            runOnUiThread(() -> {
                if (isDestroyed() || !titleId.equals(languageTitle)) return;
                languageSupported = loaded;
                languageButton.setVisibility(android.view.View.VISIBLE);
                showLanguageNote(titleId);
            });
        }, "s2a-game-languages").start();
    }

    /** 「声音：75%」：对准这款、读它现在的值（局内菜单在 :game 进程改的也读得到：值在文件里，每次现读）。 */
    private void showVolume(String titleId) {
        volumeTitle = titleId;
        volumeButton.setText(GameVolumeSettings.item(this, titleId));
        volumeButton.setVisibility(android.view.View.VISIBLE);
    }

    /** 想要的语言这款不支持时显示「这款不支持 X，起局用 Y」（同 iOS 设置页那一行），否则收起。 */
    private void showLanguageNote(String titleId) {
        if (!titleId.equals(languageTitle)) return;
        String note = GameLanguageSettings.note(this, titleId, languageSupported);
        languageNote.setText(note == null ? "" : note);
        languageNote.setVisibility(note == null ? android.view.View.GONE : android.view.View.VISIBLE);
    }

    /** 「帧率」开关此刻的生效值（fpsCaps = loadPatches 读到的这款能力清单）。 */
    private boolean fpsOn(String titleId) {
        return CommunityPatches.fpsOn(CommunityPatchSettings.fpsChosen(this, titleId), StallOff.marked(getFilesDir(), titleId), fpsCaps);
    }

    private void reopenStall() {
        String titleId = modsTitle;
        if (titleId == null || !reopenStall(titleId)) return;
        if (fpsReady && titleId.equals(patchesTitle)) fpsBox.setChecked(fpsOn(titleId));
    }

    /** 重新打开停帧救场关掉的帧率补丁：删这款的标记，删不掉在状态行说真原因、这一行留着（返回 false）。 */
    private boolean reopenStall(String titleId) {
        String why = StallOff.reopen(getFilesDir(), titleId);
        if (why != null) { show(getString(R.string.stall_reopen_failed, why)); return false; }
        android.util.Log.i("S2Arm", "帧率补丁重新打开：删了 " + titleId + " 的停帧救场标记，下次起局照常开");
        stallRow.setVisibility(StallOff.marked(getFilesDir(), titleId) ? android.view.View.VISIBLE : android.view.View.GONE);
        return true;
    }

    private void setModsEnabled(boolean on) { modsZip.setEnabled(on); modsFolder.setEnabled(on); }

    /** 后台做一件 mod 的事（job 为 null = 只列出），做完在状态行说结果、重列这款的 mod。 */
    private void mods(ModsJob job) {
        final String titleId = modsTitle;
        if (titleId == null || modsBusy) return;
        modsBusy = true;
        setModsEnabled(false);
        if (job != null) {   // 做的时候不留可点的行：做完按真状态重列
            show(getString(R.string.mods_working));
            modsList.removeAllViews();
        }
        final File files = getFilesDir();
        new Thread(() -> {
            String line = null;
            java.util.List<GameMods.Mod> list = null;
            try {
                File home = GameMods.modsDir(files, titleId);
                if (job != null) {
                    GameMods.Result r = job.run(home, titleId);
                    if (r != null) line = describeImport(r);
                }
                list = GameMods.listing(home);
            } catch (GameMods.Failure f) {
                line = getString(R.string.mods_failed, modsText(f.message));
            } catch (IOException | RuntimeException e) {
                android.util.Log.w("S2Arm", "Mod action failed for " + titleId, e);   // 原始串只进日志，玩家看原因 + 下一步
                line = getString(R.string.mods_failed, getString(GameMods.noSpace(e) ? R.string.mods_err_space : R.string.mods_err_io));
            }
            if (list == null) {
                try { list = GameMods.listing(GameMods.modsDir(files, titleId)); } catch (IOException | RuntimeException ignored) { }
            }
            final String done = line;
            final java.util.List<GameMods.Mod> shown = list;
            runOnUiThread(() -> {
                if (isDestroyed()) return;
                modsBusy = false;
                if (done != null) show(done);
                if (!titleId.equals(modsTitle)) return;   // 面板已换到别的款
                setModsEnabled(true);
                renderMods(titleId, shown);
            });
        }, "s2a-mods").start();
    }

    private String describeImport(GameMods.Result r) {
        StringBuilder sb = new StringBuilder(r.imported.isEmpty() ? "" : getString(R.string.mods_imported, String.join(" / ", r.imported)));
        for (GameMods.Message note : r.notes) sb.append(sb.length() == 0 ? "" : "\n").append(modsText(note));
        return sb.toString();
    }

    private String modsText(GameMods.Message m) {
        int id;
        switch (m.kind) {
            case NOT_ARCHIVE: id = R.string.mods_err_not_archive; break;
            case TOO_MANY_FILES: id = R.string.mods_err_too_many; break;
            case TOO_LARGE: id = R.string.mods_err_too_large; break;
            case NO_ROMFS: id = R.string.mods_err_no_romfs; break;
            case MISSING: id = R.string.mods_err_missing; break;
            case NAME_TAKEN: id = R.string.mods_err_name_taken; break;
            case OTHER_GAME: id = R.string.mods_note_other_game; break;
            case EXEFS_SKIPPED: id = R.string.mods_note_exefs; break;
            default: id = R.string.mods_note_empty; break;
        }
        return getString(id, m.args);
    }

    private void renderMods(String titleId, java.util.List<GameMods.Mod> list) {
        modsList.removeAllViews();
        if (list == null) return;
        if (list.isEmpty()) {
            TextView none = new TextView(this); none.setText(getString(R.string.mods_none)); none.setTextColor(0xFFB0B0B0);
            modsList.addView(none);
            return;
        }
        for (GameMods.Mod m : list) {
            LinearLayout row = new LinearLayout(this); row.setOrientation(LinearLayout.HORIZONTAL);
            CheckBox on = new CheckBox(this);
            on.setText(getString(R.string.mods_item, m.name, m.files, GameMods.size(m.bytes)));
            on.setTextColor(0xFFFFFFFF);
            on.setChecked(m.enabled);   // 先摆状态再挂回调：摆状态不算玩家点
            on.setOnCheckedChangeListener((button, checked) -> mods((home, id) -> { GameMods.setEnabled(home, m.name, checked); return null; }));
            Button remove = new Button(this); remove.setText(R.string.mods_remove);
            remove.setOnClickListener(v -> mods((home, id) -> { GameMods.remove(home, m.name); return null; }));
            row.addView(on); row.addView(remove);
            modsList.addView(row);
        }
    }

    /** zip：按流整份拷进 Work 再解（GameMods.importZip，不按 /proc/self/fd 重开，#3549）。 */
    private GameMods.Result importModZip(android.net.Uri uri, File home, String titleId) throws IOException, GameMods.Failure {
        android.content.ContentResolver cr = getContentResolver();
        String shown = displayName(cr, uri);
        try (java.io.InputStream in = cr.openInputStream(uri)) {
            if (in == null) throw new IOException("cannot open the picked file");
            return GameMods.importZip(in, home, shown, titleId);
        }
    }

    /** 文件夹（系统选择器的树）：整棵拷进 Work 再找 romfs（选的就是 romfs 时临时目录也叫 romfs）。 */
    private GameMods.Result importModTree(android.net.Uri tree, File home, String titleId) throws IOException, GameMods.Failure {
        android.content.ContentResolver cr = getContentResolver();
        String rootId = android.provider.DocumentsContract.getTreeDocumentId(tree);
        String path = GameLibrary.inPlacePath(rootId, android.os.Environment.getExternalStorageDirectory());
        String shown = path != null ? new File(path).getName()
            : displayName(cr, android.provider.DocumentsContract.buildDocumentUriUsingTree(tree, rootId));
        java.util.Map<String, String> ids = new java.util.HashMap<>();
        java.util.Set<String> dirs = new java.util.HashSet<>();
        GameLibrary.walk(cr, tree, ids, dirs);
        try (GameMods.Work work = new GameMods.Work(home)) {
            File root = new File(work.dir, shown.equalsIgnoreCase("romfs") ? "romfs" : "z");
            java.nio.file.Files.createDirectories(root.toPath());
            for (java.util.Map.Entry<String, String> e : ids.entrySet()) {
                File dst = GameMods.inside(root, e.getKey());
                if (dst == null) continue;
                if (dirs.contains(e.getKey())) { java.nio.file.Files.createDirectories(dst.toPath()); continue; }
                java.nio.file.Files.createDirectories(dst.getParentFile().toPath());
                try (java.io.InputStream in = cr.openInputStream(android.provider.DocumentsContract.buildDocumentUriUsingTree(tree, e.getValue()))) {
                    if (in == null) throw new IOException("cannot read " + e.getKey());
                    java.nio.file.Files.copy(in, dst.toPath(), java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                }
            }
            return GameMods.importRoot(home, root, shown, GameMods.baseName(path != null ? path : shown, false), titleId);
        }
    }

    private static String displayName(android.content.ContentResolver cr, android.net.Uri uri) {
        try (android.database.Cursor c = cr.query(uri, new String[] {android.provider.DocumentsContract.Document.COLUMN_DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToNext() && c.getString(0) != null) return c.getString(0);
        }
        return "mod";
    }

    private static String pickedName(android.content.ContentResolver cr, android.net.Uri uri) {
        try (android.database.Cursor c = cr.query(uri, new String[] {android.provider.OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToNext() && c.getString(0) != null) return c.getString(0);
        } catch (RuntimeException ignored) {
            // Provider without a display name: staged as .bin (not .s2asave), so the service's message is still right.
        }
        return null;
    }

    private void show(String text) { status.setText(text); status.setVisibility(android.view.View.VISIBLE); }

    /** GPU 就绪检查：设备档案 + capprobe 判定，一页文本，可复制。 */
    private void showReadiness() {
        GpuReadiness.Report report = GpuReadiness.build(this);
        if (report.empty) { show(getString(R.string.gpu_readiness_empty)); return; }
        String text = GpuReadiness.text(report);
        android.widget.TextView body = new android.widget.TextView(this);
        body.setText(text);
        body.setTextSize(12);
        body.setTypeface(android.graphics.Typeface.MONOSPACE);
        body.setTextIsSelectable(true);
        int pad = Math.round(16 * getResources().getDisplayMetrics().density);
        body.setPadding(pad, pad, pad, pad);
        android.widget.ScrollView scroll = new android.widget.ScrollView(this);
        scroll.addView(body);
        new android.app.AlertDialog.Builder(this)
            .setTitle(R.string.gpu_readiness_title)
            .setView(scroll)
            .setPositiveButton(R.string.gpu_readiness_copy, (dialog, which) -> {
                android.content.ClipboardManager clip = (android.content.ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
                clip.setPrimaryClip(android.content.ClipData.newPlainText("S2Arm GPU", text));
                android.widget.Toast.makeText(this, R.string.gpu_readiness_copied, android.widget.Toast.LENGTH_SHORT).show();
            })
            .setNegativeButton(R.string.panel_close, null)
            .show();
    }

    /** 第三方 Vulkan 驱动：状态行 + 「恢复系统驱动」只在选了驱动时出现。 */
    private void showDriver() {
        String name = GpuDriverImport.current(this);
        driverStatus.setText(name == null ? getString(R.string.gpu_driver_none) : getString(R.string.gpu_driver_current, name));
        driverClear.setVisibility(name == null ? android.view.View.GONE : android.view.View.VISIBLE);
    }

    private void importDriver(boolean zip, android.net.Uri picked) {
        driverImport.setEnabled(false);
        new Thread(() -> {
            GpuDriverImport.Result result = zip ? GpuDriverImport.importZip(this, picked) : GpuDriverImport.importTree(this, picked);
            runOnUiThread(() -> {
                driverImport.setEnabled(true);
                showDriver();
                android.widget.Toast.makeText(this, driverMessage(result), android.widget.Toast.LENGTH_LONG).show();
            });
        }, "s2a-gpu-driver-import").start();
    }

    private String driverMessage(GpuDriverImport.Result result) {
        String text = driverMessageBase(result);
        return result.warning == null ? text : text + "\n" + getString(R.string.gpu_driver_known_bad, result.warning);
    }

    private String driverMessageBase(GpuDriverImport.Result result) {
        switch (result.reason) {
            case OK: return getString(R.string.gpu_driver_ok, result.name);
            case NOT_ARCHIVE: return getString(R.string.gpu_driver_not_archive);
            case TOO_MANY_FILES: case TOO_LARGE: return getString(R.string.gpu_driver_too_big);
            case NO_META: case NO_LIBRARY: return getString(R.string.gpu_driver_bad);
            case NO_EXTERNAL: return getString(R.string.gpu_driver_no_external);
            default: return result.detail == null ? getString(R.string.gpu_driver_io)
                : getString(R.string.gpu_driver_io_detail, result.detail);
        }
    }

    // #528 item 15: the last game session died in the foreground or its shutdown never finished ("fg" / "end" in LastSession, the marker the :game process keeps).
    //   Asked once: the marker is cleared before the notice shows. Not while a game process lives (split screen can
    //   keep the game in front next to the library); "bg" or no marker never asks.
    private void checkLastSession() {
        java.io.File dir = getFilesDir();
        if (LastSession.read(dir) != LastSession.FOREGROUND || GameActivity.runningPid(this) != 0) return;
        long markedAt = LastSession.markedAt(dir);
        try { LastSession.mark(dir, LastSession.NONE); }
        catch (java.io.IOException | RuntimeException error) { android.util.Log.w("S2Arm", "Cannot clear the session mark", error); }
        android.content.Context app = getApplicationContext();
        new Thread(() -> {
            String text = LastSessionNotice.text(app, markedAt);   // a binder call for the exit reason: off the main thread
            runOnUiThread(() -> {
                if (isDestroyed()) return;
                noticeText.setText(text);
                notice.setVisibility(android.view.View.VISIBLE);
            });
        }, "s2a-last-session").start();
    }

    private void hideNotice() { notice.setVisibility(android.view.View.GONE); }

    // ── 删除游戏（12-06 维护者：长按游戏卡片 → 菜单「删除游戏」→ 确认一次；同 iOS 按住图标弹出的位置）。删包与共享存储上的 game.img，存档保留（GameInstall.uninstall）。
    //    这款在玩、或正在导入时这一项置灰并写明原因（拿不到这款的锁就是物理上删不了）；删完游戏库当场去掉这张卡片
    private void gameMenu(String titleId) {
        String name = names.getOrDefault(titleId, titleId);
        int blocked = deleteBlocked(titleId);
        String label = getString(R.string.library_delete) + (blocked == 0 ? "" : "\n" + getString(blocked));
        android.widget.ArrayAdapter<String> items = new android.widget.ArrayAdapter<String>(this, android.R.layout.simple_list_item_1, java.util.List.of(label)) {
            @Override public boolean areAllItemsEnabled() { return blocked == 0; }
            @Override public boolean isEnabled(int position) { return blocked == 0; }
            @Override public android.view.View getView(int position, android.view.View convert, android.view.ViewGroup parent) {
                android.view.View v = super.getView(position, convert, parent);
                v.setEnabled(blocked == 0);
                return v;
            }
        };
        new android.app.AlertDialog.Builder(this)
            .setTitle(name)
            .setAdapter(items, (d, w) -> { if (blocked == 0) confirmDelete(titleId, name); })
            .setNegativeButton(R.string.library_delete_cancel, null)
            .show();
    }

    /** 0 = 能删；否则是置灰的原因那句。只按这款的锁判：在游戏进程手里 = 在玩；在本进程手里 = 正在导入这一款。
     *  导入别的款不挡（删除排在 worker 上、导入完接着删，物理上做得到）。判不了不挡，真删时再按结论说 */
    private int deleteBlocked(String titleId) {
        try (GameStorage probe = GameStorage.acquire(getFilesDir(), titleId)) {
            return 0;
        } catch (GameStorage.Busy busy) {
            return busy.otherProcess ? R.string.library_delete_busy_playing : R.string.library_delete_busy_import;
        } catch (java.io.IOException unknown) {
            return 0;
        }
    }

    private void confirmDelete(String titleId, String name) {
        library.footprint(titleId, (freed, kept) -> runOnUiThread(() -> {
            if (isDestroyed()) return;
            // 「同时删除存档」（#2915，同 iOS 删除框的开关）：缺省不勾，只删包、mod、金手指
            CheckBox saves = new CheckBox(this);
            saves.setText(R.string.library_delete_saves);
            new android.app.AlertDialog.Builder(this)
                .setTitle(getString(R.string.library_delete_title, name))
                .setMessage(getString(R.string.library_delete_message, GameMods.size(freed), GameMods.size(kept)))
                .setView(saves)
                .setPositiveButton(R.string.library_delete, (d, w) -> deleteGame(titleId, name, saves.isChecked()))
                .setNegativeButton(R.string.library_delete_cancel, null)
                .show();
        }));
    }

    private void deleteGame(String titleId, String name, boolean saves) {
        library.uninstall(titleId, saves, (bytes, error) -> runOnUiThread(() -> {
            if (isDestroyed()) return;
            if (error == null) {
                listed.remove(titleId); names.remove(titleId); imageMissing.remove(titleId); unusable.remove(titleId); libraryStale.remove(titleId);
                shelf.removeGame(titleId);
                show(getString(saves ? R.string.library_deleted_with_saves : R.string.library_deleted, name, GameMods.size(bytes)));
            } else if (error instanceof GameStorage.Busy busy) {
                show(getString(busy.otherProcess ? R.string.library_delete_busy_playing : R.string.library_delete_busy_import));
            } else {
                show(getString(R.string.library_delete_failed, name));
            }
        }));
    }

    private void launch(String titleId) { launch(titleId, 0); }

    // 不堵门：点的就是正在跑的那款 → 回到它；那款还在启动、收条没写出 → 等一会儿再回到它；
    //   正在跑的是别的款 → 问玩家要不要结束它（照常收局保存）再起这一款，而不是报「launch refused」
    private void launch(String titleId, int waited) {
        if (imageMissing.contains(titleId)) {   // game.img 不见了：起不来，直接说怎么放回（同 iOS「需要游戏数据」）
            String name = names.getOrDefault(titleId, titleId);
            new android.app.AlertDialog.Builder(this)
                .setTitle(R.string.library_image_missing_title)
                .setMessage(getString(R.string.library_image_missing_text, name, folderShown()))
                .setPositiveButton(R.string.import_refresh, (d, w) -> refreshImports())
                .setNegativeButton(R.string.import_dismiss, null)
                .show();
            return;
        }
        if (pendingNotificationLaunch != null) return;   // 通知权限框还没回：等它回了再起这一局，期间的点击不重复起局
        Integer cannot = unusable.get(titleId);
        if (cannot != null) {   // 包起不来（和 App 版本不配 / 读不了）：不起局，直接说原因和办法（同 iOS 坏包的「How to fix ›」）
            new android.app.AlertDialog.Builder(this)
                .setTitle(R.string.library_unusable_title)
                .setMessage(getString(cannot, names.getOrDefault(titleId, titleId)))
                .setPositiveButton(R.string.import_dismiss, null)
                .show();
            return;
        }
        if (libraryStale.contains(titleId) && GameActivity.runningPid(this) == 0)   // 预编库是旧版的：只说事实，不拦（12-08 拍板：退回现编照样能玩，只是新场景首次会卡）
            android.widget.Toast.makeText(this, getString(R.string.library_stale_text, names.getOrDefault(titleId, titleId)), android.widget.Toast.LENGTH_LONG).show();
        Intent options = new Intent(getIntent());
        options.removeExtra(GameResume.EXTRA);
        options.removeExtra(GameActivity.SWITCH_EXTRA);
        options.putExtra(GameActivity.NAME_EXTRA, names.get(titleId));   // 游戏局的加载页显示这款的名字
        int pid = GameActivity.runningPid(this);
        if (pid != 0) {
            try {
                options.putExtra(GameResume.EXTRA,
                    GameResume.requireSame(getCacheDir(), pid, titleId, new java.io.File(getFilesDir(), "games")));
            } catch (java.io.IOException | BootContract.BadGame | RuntimeException notSame) {
                String active = GameResume.activeTitle(getCacheDir());
                if ((active == null || active.equals(titleId)) && waited < 20) {   // 还在启动：每 0.5 秒再看一次，最多 10 秒
                    show(getString(R.string.library_game_starting));
                    ui.postDelayed(() -> { if (!isDestroyed()) launch(titleId, waited + 1); }, 500);
                    return;
                }
                confirmSwitch(active, titleId);
                return;
            }
        }
        if (pid == 0 && requestGameNotifications(titleId)) return;
        try {
            startActivity(GameActivity.launch(this, options, titleId));
        } catch (RuntimeException error) {
            android.util.Log.e("S2Arm", "Game launch failed: " + error);
            status.setTextColor(0xFFFF5252);
            show(PlayerError.text(this, R.string.player_err_start, error));
        }
    }

    // 系统权限框留在库页。获准、拒绝或取消都继续玩家选的那一局。
    private boolean requestGameNotifications(String titleId) {
        if (android.os.Build.VERSION.SDK_INT < 33) return false;   // 安卓 13 起通知才要运行时授权
        String permission = android.Manifest.permission.POST_NOTIFICATIONS;
        if (checkSelfPermission(permission) == android.content.pm.PackageManager.PERMISSION_GRANTED) return false;
        android.content.SharedPreferences prefs = getSharedPreferences("game_session", MODE_PRIVATE);
        if (prefs.getBoolean("notifications_requested", false)) return false;
        prefs.edit().putBoolean("notifications_requested", true).apply();
        pendingNotificationLaunch = titleId;
        try {
            requestPermissions(new String[] {permission}, REQUEST_GAME_NOTIFICATIONS);
            return true;
        } catch (IllegalStateException | SecurityException error) {
            pendingNotificationLaunch = null;
            android.util.Log.w("S2Arm", "Cannot request game notification permission", error);
            return false;
        }
    }

    @Override public void onRequestPermissionsResult(int request, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(request, permissions, grantResults);
        if (request != REQUEST_GAME_NOTIFICATIONS) return;
        String titleId = pendingNotificationLaunch;
        pendingNotificationLaunch = null;
        if (titleId != null && !isFinishing() && !isDestroyed()) launch(titleId);
    }

    private String label(String titleId) {
        if (titleId == null) return getString(R.string.library_current_game);
        String name = names.get(titleId);
        return name != null ? name : titleId;
    }

    private void confirmSwitch(String active, String titleId) {
        new android.app.AlertDialog.Builder(this)
            .setTitle(R.string.library_switch_title)
            .setMessage(getString(R.string.library_switch_message, label(active), label(titleId)))
            .setPositiveButton(R.string.library_switch_confirm, (dialog, which) -> switchTo(active, titleId))
            .setNegativeButton(R.string.library_switch_cancel, null)
            .show();
    }

    // 让正在跑的那局正常收局（MainActivity.onNewIntent 认 SWITCH_EXTRA），等它的进程退出再起新款；20 秒还没退就如实说
    private void switchTo(String active, String titleId) {
        Intent stop = new Intent(getIntent());
        stop.removeExtra(GameResume.EXTRA);
        stop.putExtra(GameActivity.SWITCH_EXTRA, true);
        try {
            startActivity(GameActivity.launch(this, stop, titleId));
        } catch (RuntimeException error) {
            android.util.Log.e("S2Arm", "Game launch failed: " + error);
            status.setTextColor(0xFFFF5252);
            show(PlayerError.text(this, R.string.player_err_start, error));
            return;
        }
        show(getString(R.string.library_switch_waiting, label(active)));
        waitThenLaunch(titleId, 0);
    }

    private void waitThenLaunch(String titleId, int tries) {
        if (isDestroyed()) return;
        if (GameActivity.runningPid(this) == 0) { launch(titleId); return; }
        if (tries >= 40) {
            status.setTextColor(0xFFFF5252);
            show(getString(R.string.library_switch_timeout));
            return;
        }
        ui.postDelayed(() -> waitThenLaunch(titleId, tries + 1), 500);
    }

    private void exportDiagnostics(Button button, boolean saveToFile) {
        // 同游戏内报修页（MainActivity.exportDiagnostics）走 DiagnosticExportFlow；忙碌状态显示在这颗钮上
        DiagnosticExportFlow.export(this, saveToFile, SAVE_DIAGNOSTICS, new DiagnosticExportFlow.Host() {
            @Override public void busy(boolean busy) { button.setEnabled(!busy); }
            @Override public void say(String text) { show(text); }
            @Override public void pendingSave(String name) { pendingSave = name; }
        });
    }

    private CheckBox fpsItem(android.content.SharedPreferences display, String key, int label) {
        CheckBox box = new CheckBox(this);
        box.setText(label);
        box.setTextColor(0xFFFFFFFF);
        box.setChecked(display.getBoolean(key, true));
        box.setOnCheckedChangeListener((button, checked) -> {
            if (display.getBoolean(key, true) != checked) display.edit().putBoolean(key, checked).apply();
        });
        return box;
    }

    @Override protected void onResume() {
        super.onResume();
        fpsOverlay.setChecked(getSharedPreferences("display", MODE_PRIVATE).getBoolean("fps", false));
        // 回到页面先收起上一轮的状态行（启动中、切换等待、诊断已导出、导入结果…），再重新扫描。
        status.setVisibility(android.view.View.GONE);
        importLines.clear();
        relaunch.ifAsked();   // 上一局要求重新起局（LibraryRelaunch；新建或 onNewIntent 之后都走到这里；取一次就从 intent 上摘掉）
        if (shelf != null) shelf.refreshPlaytime();   // 刚玩完回来：重读游玩时间
        if (library != null) {
            boolean receive = getIntent().hasExtra(EXTRA_IMPORT_RECEIVE);
            getIntent().removeExtra(EXTRA_IMPORT_RECEIVE);
            String staging = getIntent().getStringExtra(EXTRA_IMPORT_STAGING);
            getIntent().removeExtra(EXTRA_IMPORT_STAGING); // do not repeat on later resumes
            if (receive) receiveImport(); else library.scanImports(staging);
            // 用 S2Arm 打开的 .s2arm（清单里 ACTION_VIEW / ACTION_SEND 认 .s2arm）：拷进「放这里导入」再扫；同一个 intent 只收一次
            Intent in = getIntent();
            if (in != openedHandled && (Intent.ACTION_VIEW.equals(in.getAction()) || Intent.ACTION_SEND.equals(in.getAction()))) {
                openedHandled = in;
                android.net.Uri opened = in.getData() != null ? in.getData()
                    : android.os.Build.VERSION.SDK_INT >= 33 ? in.getParcelableExtra(Intent.EXTRA_STREAM, android.net.Uri.class) : legacyStream(in);
                if (opened != null) { showOpening(openedName(opened)); library.receiveOpened(opened); }
            }
            showImports();   // 导入文件夹里有同名一对：状态行先说「正在导入 X（大小）…」
            ui.removeCallbacks(importPoll);
            ui.postDelayed(importPoll, IMPORT_POLL_MS);
        }
        checkLastSession();
    }
    @Override protected void onPause() {
        ui.removeCallbacks(importPoll);   // 只在前台看：回前台那一遍照常扫
        super.onPause();
    }

    // 在前台时看导入文件夹拷完没有（12-04：玩家拷完两个文件、App 一直在前台，原先要回前台或点刷新才导）。
    //   只列目录读文件头（TwoFileImport.settled，在 GameLibrary 的工作线程上），拷完且有变化才扫。用轮询不用 FileObserver：不依赖写入方走哪条路（adb / 文件管理器 / 电脑 USB）会不会发目录事件
    private static final long IMPORT_POLL_MS = 2000;
    private final Runnable importPoll = new Runnable() {
        @Override public void run() {
            if (isDestroyed() || library == null) return;
            library.pollImports();
            ui.postDelayed(this, IMPORT_POLL_MS);
        }
    };
    @Override protected void onSaveInstanceState(Bundle state) {
        super.onSaveInstanceState(state);
        if (pendingNotificationLaunch != null) state.putString(STATE_NOTIFICATION_LAUNCH, pendingNotificationLaunch);
        if (pendingSave != null) state.putString(STATE_PENDING_SAVE, pendingSave);
        if (pendingSaveTitle != null) state.putString(STATE_SAVE_TITLE, pendingSaveTitle);
        if (pendingExportPath != null) {
            state.putString(STATE_EXPORT_PATH, pendingExportPath);
            state.putBoolean(STATE_EXPORT_TEMP, pendingExportTemporary);
            state.putBoolean(STATE_EXPORT_RUNNING, pendingExportWhileRunning);
        }
    }

    /** Copies the exported bundle into the document the player created in the system file picker. */
    private void saveDiagnostics(android.net.Uri target, String name) { DiagnosticExportFlow.save(this, target, name, this::show); }

    @Override protected void onNewIntent(Intent intent) { super.onNewIntent(intent); setIntent(intent); }

    private void pickSave() {
        String title = shelf.selectedId();
        if (title == null) {
            show(getString(R.string.import_save_select_game));
            return;
        }
        new android.app.AlertDialog.Builder(this).setTitle(R.string.import_save)
            .setItems(new CharSequence[] {getString(R.string.import_save_pick_file), getString(R.string.import_save_pick_folder)},
                (dialog, which) -> {
                    pendingSaveTitle = title;
                    startActivityForResult(which == 0
                        ? new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                        : new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), which == 0 ? PICK_SAVE : PICK_SAVE_TREE);
                }).show();
    }

    private java.io.File saveStaging() { return new java.io.File(getCacheDir(), "save-import"); }

    // #528 第 12 项：导出当前存档 / 恢复前备份（SaveExport，口径同 iOS 存档页）。平时在本款的存储锁里调共用存档服务；
    //   这一款的游戏在跑时也能导（维护方定）：不拿锁、请求带 hostRunning=true（SaveImport.withService），导当前存档时如实说明
    //   「导出的是最近一次存盘的存档」，赶上存盘由 SaveExport 重试；本款在装 / 在清时拿不到锁（GameStorage.Busy），提示稍后再导。
    //   生成好了交系统「保存到文件」，拷完删临时副本
    private void exportSave(boolean backup) {
        String title = shelf.selectedId();
        if (title == null) {
            show(getString(R.string.export_save_select_game));
            return;
        }
        setExportEnabled(false);
        show(getString(R.string.export_save_running));
        java.nio.file.Path cache = getCacheDir().toPath(), root = getFilesDir().toPath();
        new Thread(() -> {
            SaveExport.Result done = null;
            Throwable failure = null;
            boolean[] running = {false};
            try {
                SaveExport export = new SaveExport(cache, root);
                done = saveImport().withService(title, (service, gameRunning) -> {
                    running[0] = gameRunning;
                    return backup ? export.backup(title, service) : export.current(title, service);
                });
            } catch (java.io.IOException | BootContract.BadGame | RuntimeLibrary.Rejected | RuntimeException | LinkageError error) {
                failure = error;
            }
            SaveExport.Result result = done;
            Throwable error = failure;
            boolean whileRunning = running[0] && !backup;   // 恢复前备份是恢复时留下的那份，跟游戏在不在跑无关
            runOnUiThread(() -> {
                if (isDestroyed() || isFinishing()) { SaveExport.discard(result); return; }
                setExportEnabled(true);
                if (result == null) { showExportError(error); return; }
                pendingExportPath = result.archive.toString();
                pendingExportTemporary = result.temporary;
                pendingExportWhileRunning = whileRunning;
                show(exportNote(whileRunning, getString(R.string.export_save_ready)));
                startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("application/octet-stream").putExtra(Intent.EXTRA_TITLE, result.suggestedName), EXPORT_SAVE);
            });
        }, "s2a-save-export").start();
    }

    private void setExportEnabled(boolean enabled) {
        exportSaveButton.setEnabled(enabled);
        exportBackupButton.setEnabled(enabled);
    }

    /** 游戏在跑时导的当前存档：每句提示前都说明导出的是最近一次存盘的存档（系统文件选择器会盖住「备份已生成」，拷完那句也带上）。 */
    private String exportNote(boolean whileRunning, String message) {
        return whileRunning ? getString(R.string.export_save_running_game, message) : message;
    }

    /** 拷进玩家在系统文件选择器里建的文件；拷失败删掉那个文件，不留半截（删不掉照实报）；临时副本拷完 / 失败都删。 */
    private void writeExport(SaveExport.Result export, android.net.Uri target, boolean whileRunning) {
        android.content.Context app = getApplicationContext();
        new Thread(() -> {
            String error = null;
            try (java.io.OutputStream out = app.getContentResolver().openOutputStream(target, "wt")) {
                if (out == null) throw new java.io.IOException("save_open");
                SaveExport.copyTo(export.archive, out);
            } catch (java.io.IOException | RuntimeException e) {
                error = e.getMessage() != null ? e.getMessage() : e.getClass().getSimpleName();
                android.util.Log.e("S2Arm", "Save export refused save_write: " + error);   // 错码与原始串只进日志
                try { android.provider.DocumentsContract.deleteDocument(app.getContentResolver(), target); }
                catch (java.io.IOException | RuntimeException cleanup) { android.util.Log.w("S2Arm", "Save export partial file left", cleanup); }
            } finally {
                SaveExport.discard(export);
            }
            String failure = error;
            runOnUiThread(() -> {
                if (isDestroyed()) return;
                show(failure == null ? exportNote(whileRunning, getString(R.string.export_save_done))
                    : getString(R.string.export_save_failed, getString(R.string.export_save_write_failed)));
            });
        }, "s2a-save-export-write").start();
    }

    private void showExportError(Throwable error) {
        // 服务的错经 SaveImport.withService 包成 SaveExport.Failure（SaveExport 靠错码认 save_changed），原错在 cause 里、带服务的中英原因
        if (error instanceof SaveExport.Failure wrapped && wrapped.getCause() instanceof SaveImport.Failure original) error = original;
        String code = error instanceof SaveExport.Failure failure ? failure.code
            : error instanceof SaveImport.Failure failure && failure.code.matches("save_[a-z_]+") ? failure.code
            : error instanceof GameStorage.Busy ? "save_busy"
            : error instanceof BootContract.BadGame ? "save_target"
            : error instanceof UnsupportedOperationException || error instanceof LinkageError || error instanceof RuntimeLibrary.Rejected
                ? "save_unsupported_runtime" : "save_export_failed";
        android.util.Log.e("S2Arm", "Save export refused " + code);
        String detail = switch (code) {
            case "save_none" -> getString(R.string.export_save_none);
            case "save_no_backup" -> getString(R.string.export_save_no_backup);
            case "save_export_dir" -> getString(R.string.export_save_dir_failed);
            case "save_busy" -> getString(R.string.export_save_busy);
            case "save_changed" -> getString(R.string.export_save_changed);
            // 共用存档服务的原因本身是玩家句（中英）；别的错不上屏原始串，给下一步
            default -> error instanceof SaveImport.Failure && error.getMessage() != null ? error.getMessage() : getString(R.string.export_save_other);
        };
        // 没有存档 / 没有恢复前备份 / 在装 / 重试几次仍赶上游戏存盘：是提示不是故障，只说那一句；其余照「存档导出失败。原因」报（错码只进上面那行日志）
        boolean notice = code.equals("save_none") || code.equals("save_no_backup") || code.equals("save_busy") || code.equals("save_changed");
        show(notice ? detail : getString(R.string.export_save_failed, detail));
    }

    private SaveImport saveImport() throws RuntimeLibrary.Rejected {
        GameLibrary.loadNative(this);
        return new SaveImport(getFilesDir(), java.util.Locale.getDefault().toLanguageTag(), NativeBridge::saveTransfer);
    }

    private String saveErrorCode(Throwable error) {
        if (error instanceof SaveImport.Failure failure && failure.code.matches("save_[a-z_]+")) return failure.code;
        if (error instanceof GameStorage.Busy) return "save_busy";
        if (error instanceof BootContract.BadGame) return "save_target";
        if (error instanceof UnsupportedOperationException || error instanceof LinkageError || error instanceof RuntimeLibrary.Rejected)
            return "save_unsupported_runtime";
        return "save_import_failed";
    }

    private void showSaveError(Throwable error) {
        String code = saveErrorCode(error);
        android.util.Log.e("S2Arm", "Save import refused " + code);
        String detail = error instanceof SaveImport.Failure ? error.getMessage()
            : getString(R.string.import_save_access_failed);
        show(getString(R.string.import_save_failed, detail));   // 错码只进上面那行日志
    }

    private static void discardSave(java.nio.file.Path path) {
        if (path == null) return;
        SaveArchive.deleteTree(path);
    }

    private void inspectSave(String title, android.net.Uri uri) { inspectSave(title, uri, false); }

    private void inspectSaveFolder(String title, android.net.Uri tree) { inspectSave(title, tree, true); }

    private void inspectSave(String title, android.net.Uri uri, boolean folder) {
        importSaveButton.setEnabled(false);
        show(getString(R.string.import_save_reading));
        new Thread(() -> {
            java.nio.file.Path staged = null;
            try {
                if (folder) {
                    java.util.Map<String, String> ids = new java.util.HashMap<>();
                    java.util.Set<String> dirs = new java.util.LinkedHashSet<>();
                    GameLibrary.walk(getContentResolver(), uri, ids, dirs);
                    java.util.List<String> files = new java.util.ArrayList<>();
                    for (String path : ids.keySet()) if (!dirs.contains(path)) files.add(path);
                    staged = SaveArchive.stageFolder(saveStaging().toPath(), dirs, files, rel -> {
                        String id = ids.get(rel);
                        if (id == null) throw new java.io.IOException("save_open");
                        java.io.InputStream input = getContentResolver().openInputStream(
                            android.provider.DocumentsContract.buildDocumentUriUsingTree(uri, id));
                        if (input == null) throw new java.io.IOException("save_open");
                        return input;
                    });
                } else {
                    try (java.io.InputStream input = getContentResolver().openInputStream(uri)) {
                        if (input == null) throw new java.io.IOException("save_open");
                        staged = SaveArchive.stage(saveStaging().toPath(), input, -1,
                            SaveArchive.extension(pickedName(getContentResolver(), uri)));
                    }
                }
                SaveImport.Preview preview = saveImport().inspect(title, staged);
                runOnUiThread(() -> {
                    if (isDestroyed() || isFinishing()) discardSave(preview.archive);
                    else confirmSave(preview);
                });
            } catch (java.io.IOException | BootContract.BadGame | RuntimeLibrary.Rejected | RuntimeException | LinkageError error) {
                discardSave(staged);
                runOnUiThread(() -> {
                    if (isDestroyed()) return;
                    importSaveButton.setEnabled(true);
                    showSaveError(error);
                });
            }
        }, "s2a-save-inspect").start();
    }

    private void confirmSave(SaveImport.Preview preview) {
        StringBuilder message = new StringBuilder(preview.community
            ? getString(R.string.import_save_community_summary, label(preview.title), preview.files, preview.bytes)
            : getString(R.string.import_save_summary, label(preview.title), preview.files, preview.bytes));
        for (Object warning : preview.warnings) message.append("\n\n").append(warning);
        boolean[] confirmed = {false};
        android.app.AlertDialog dialog = new android.app.AlertDialog.Builder(this)
            .setTitle(R.string.import_save_confirm_title)
            .setMessage(message)
            .setNegativeButton(R.string.library_switch_cancel, null)
            .setPositiveButton(R.string.import_save_confirm, (dismissed, which) -> {
                confirmed[0] = true;
                restoreSave(preview);
            })
            .create();
        dialog.setOnDismissListener(dismissed -> {
            if (!confirmed[0]) {
                discardSave(preview.archive);
                importSaveButton.setEnabled(true);
            }
        });
        dialog.show();
    }

    private void restoreSave(SaveImport.Preview preview) {
        new Thread(() -> {
            try {
                SaveImport.Receipt receipt = saveImport().restore(preview);
                runOnUiThread(() -> {
                    if (isDestroyed()) return;
                    show(receipt.pending
                        ? getString(R.string.import_save_pending_done, label(receipt.title), receipt.files)
                        : getString(R.string.import_save_done, receipt.files));
                });
            } catch (java.io.IOException | BootContract.BadGame | RuntimeLibrary.Rejected | RuntimeException | LinkageError error) {
                runOnUiThread(() -> { if (!isDestroyed()) showSaveError(error); });
            } finally {
                discardSave(preview.archive);
                runOnUiThread(() -> { if (!isDestroyed()) importSaveButton.setEnabled(true); });
            }
        }, "s2a-save-restore").start();
    }

    private void restoreReceivedSave(ImportReceiver.Received got, java.io.OutputStream output) throws java.io.IOException {
        SaveImport.Receipt receipt;
        try {
            receipt = saveImport().restoreUnattended(got.saveTitle, got.dir.toPath());
        } catch (java.io.IOException | BootContract.BadGame | RuntimeLibrary.Rejected | RuntimeException | LinkageError error) {
            String code = saveErrorCode(error);
            android.util.Log.e("S2Arm", "Save import refused " + code);
            ImportReceiver.reply(output, "ERR " + code);
            return;
        } finally {
            discardSave(got.dir.toPath());
        }
        String json = receipt.json();
        ImportReceiver.reply(output, "OK " + json);
        android.util.Log.i("S2Arm", "Save import receipt " + json);
    }

    // 直传：本地套接字收一次资源包进私有 files/import/<名字>，收完照常 scanImports（按 index.tsv 逐文件核）。
    //   不经共享存储（FUSE）。只认 shell uid 的对端：别的 App 连进来直接断开、接着等
    private void receiveImport() {
        final GameLibrary lib = library;
        final String name = "s2arm-import." + getPackageName();
        final java.io.File parent = new java.io.File(getFilesDir(), "import");
        new Thread(() -> {
            android.net.LocalServerSocket server;
            try { server = new android.net.LocalServerSocket(name); }
            catch (java.io.IOException e) { android.util.Log.e("S2Arm", "Game import receiver: cannot listen on " + name + ": " + e.getMessage()); return; }
            final android.net.LocalServerSocket srv = server;
            Thread timer = new Thread(() -> {
                try { Thread.sleep(RECEIVE_WAIT_MS); srv.close(); } catch (InterruptedException | java.io.IOException ignored) { }
            }, "s2a-import-wait");
            timer.setDaemon(true); timer.start();
            android.util.Log.i("S2Arm", "Game import receiver listening: " + name);
            try {
                while (true) {
                    android.net.LocalSocket s;
                    try { s = srv.accept(); } catch (java.io.IOException closed) { android.util.Log.e("S2Arm", "Game import receiver: nobody connected"); return; }
                    try (android.net.LocalSocket c = s) {
                        if (c.getPeerCredentials().getUid() != SHELL_UID) {
                            android.util.Log.e("S2Arm", "Game import receiver: refused peer uid " + c.getPeerCredentials().getUid());
                            continue;
                        }
                        timer.interrupt();
                        long t0 = System.nanoTime();
                        ImportReceiver.Received got = ImportReceiver.receiveAny(c.getInputStream(), c.getOutputStream(),
                            parent, saveStaging());
                        if (got.saveTitle != null) {
                            restoreReceivedSave(got, c.getOutputStream());
                            return;
                        }
                        // 导入 / 登记的进度与结论在同一连接上回给电脑（relayReport），做完才关：部署端不靠 logcat 判结论
                        java.util.concurrent.BlockingQueue<String> q = new java.util.concurrent.LinkedBlockingQueue<>();
                        GameLibrary.Report out = new GameLibrary.Report() {
                            @Override public void line(String text) { q.add("S " + text.replace('\n', ' ').replace('\r', ' ')); }
                            @Override public void done() { q.add("DONE"); }
                        };
                        if (got.inPlace) {   // 电脑已把资源目录 adb push 到共享存储：原地登记，不传字节
                            android.util.Log.i("S2Arm", "Game in-place request: " + got.dir);
                            runOnUiThread(() -> lib.registerInPlace(got.dir, out));
                            relayReport(q, c.getOutputStream());
                            return;
                        }
                        java.io.File dir = got.dir;
                        android.util.Log.i("S2Arm", "Game import received " + dir.getName() + " in " + (System.nanoTime() - t0) / 1000000 + " ms");
                        runOnUiThread(() -> lib.scanImports(dir.getAbsolutePath(), out));
                        relayReport(q, c.getOutputStream());
                        return;
                    } catch (java.io.IOException e) {
                        android.util.Log.e("S2Arm", "Game import of requested directory refused: receive failed: " + e.getMessage());
                        return;
                    }
                }
            } finally {
                try { srv.close(); } catch (java.io.IOException ignored) { }
            }
        }, "s2a-import-receive").start();
    }
    /** GameLibrary 回报口的行（「S 文本」）原样转给电脑，「DONE」收尾后返回；连接断了就不再写，但照样等到 DONE（导入本身照常做完） */
    static void relayReport(java.util.concurrent.BlockingQueue<String> q, java.io.OutputStream out) {
        boolean open = true;
        while (true) {
            String line;
            try { line = q.take(); } catch (InterruptedException e) { Thread.currentThread().interrupt(); return; }
            if (open) {
                try { ImportReceiver.reply(out, line); }
                catch (java.io.IOException gone) { open = false; }
            }
            if ("DONE".equals(line)) return;
        }
    }
    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if ((request == PICK_MOD_ZIP || request == PICK_MOD_DIR) && result == RESULT_OK && data != null && data.getData() != null) {
            android.net.Uri picked = data.getData();
            mods(request == PICK_MOD_ZIP ? (home, id) -> importModZip(picked, home, id) : (home, id) -> importModTree(picked, home, id));
        }
        if ((request == PICK_DRIVER_ZIP || request == PICK_DRIVER_DIR) && result == RESULT_OK && data != null && data.getData() != null)
            importDriver(request == PICK_DRIVER_ZIP, data.getData());
        if (request == SAVE_DIAGNOSTICS) {
            String name = pendingSave;
            pendingSave = null;
            if (result == RESULT_OK && data != null && data.getData() != null && name != null) saveDiagnostics(data.getData(), name);
        }
        if (request == EXPORT_SAVE) {
            String path = pendingExportPath;
            boolean temporary = pendingExportTemporary, whileRunning = pendingExportWhileRunning;
            pendingExportPath = null;
            pendingExportWhileRunning = false;
            if (path != null) {
                SaveExport.Result export = new SaveExport.Result(java.nio.file.Paths.get(path), "", -1, temporary);
                if (result == RESULT_OK && data != null && data.getData() != null) writeExport(export, data.getData(), whileRunning);
                else { SaveExport.discard(export); show(getString(R.string.export_save_cancelled)); }
            }
        }
        if (request == PICK_SAVE || request == PICK_SAVE_TREE) {
            String title = pendingSaveTitle;
            pendingSaveTitle = null;
            if (title != null && result == RESULT_OK && data != null && data.getData() != null) {
                if (request == PICK_SAVE) inspectSave(title, data.getData());
                else inspectSaveFolder(title, data.getData());
            }
        }
    }

    /** API 30–32：没有带类型的 getParcelableExtra；取到的不是 Uri 就当没有。 */
    @SuppressWarnings("deprecation")
    private static android.net.Uri legacyStream(Intent in) {
        android.os.Parcelable stream = in.getParcelableExtra(Intent.EXTRA_STREAM);
        return stream instanceof android.net.Uri ? (android.net.Uri) stream : null;
    }
    @Override protected void onDestroy() {
        if (guide != null) guide.dismiss();   // 只收窗口，不算看过
        if (library != null) library.close();
        super.onDestroy();
    }
}
