// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;


/**
 * 在手机上出包（Beta）的页面：玩家用系统目录选择器选自己放原件和 prod.keys 的目录（记住，下次直接用；{@link PackSource}），
 * 目录里没有 prod.keys 再单独选那个文件；「开始出包」、进度条 + 当前步骤 + 最新一行输出、「取消」；
 * 失败显示真实原因，附「导出诊断」（DiagnosticExportFlow，诊断包带出包日志）；成功说「正在导入」，回游戏库由
 * TwoFileImport 接手装库并转到这款。出包本身在 {@link PackService}（前台服务），离开本页照常跑，回来接着看。
 */
public final class PackActivity extends Activity {
    // App 界面语言（UiLanguageSettings，同 iOS「界面语言」）：进程起来时选过的语言套到这个 context，重开 App 才生效
    @Override
    protected void attachBaseContext(android.content.Context base) {
        super.attachBaseContext(UiLanguageSettings.wrap(base));
    }


    private static final int SAVE_DIAGNOSTICS = 41, ASK_NOTIFICATIONS = 42, PICK_FOLDER = 43, PICK_KEYS = 44;
    private TextView folderText, stepText, lineText, resultText;
    private ProgressBar bar;
    private ScrollView scroll;
    // 上一次把页面滚到状态区时的状态（开始出包 / 出错 / 出好）：只在这三种变化的那一刻滚一次，平时不和玩家的手动滚动抢
    private String shownPhase = "";
    private Button pick, start, cancel, export, back;
    /** 点「开始出包」时缺目录 / 缺 prod.keys，选完接着开始（重建后接上）。 */
    private boolean startAfterPick;
    private static final String START_AFTER_PICK = "startAfterPick";
    private String pendingSave;
    private static final String WAITING_ANSWER = "notifyAskWaiting", PREFS = "pack", ASKED = "notifyAsked";
    /** 通知权限只问一次、等回答再开始、重建后接上（判定在 NotifyAsk，宿主单测 android/tests/notify_ask_test.py）。 */
    private final NotifyAsk ask = new NotifyAsk(new NotifyAsk.Host() {
        @Override public boolean granted() {
            if (android.os.Build.VERSION.SDK_INT < 33) return true;   // 安卓 13 起通知才要运行时授权
            return checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) == android.content.pm.PackageManager.PERMISSION_GRANTED;
        }
        @Override public boolean deniedBefore() {
            if (android.os.Build.VERSION.SDK_INT < 33) return false;
            return shouldShowRequestPermissionRationale(android.Manifest.permission.POST_NOTIFICATIONS);
        }
        @Override public boolean asked() { return getSharedPreferences(PREFS, MODE_PRIVATE).getBoolean(ASKED, false); }
        @Override public void markAsked() { getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(ASKED, true).apply(); }
        @Override public void request() {
            if (android.os.Build.VERSION.SDK_INT < 33) return;   // granted() 在 33 以下恒真，走不到这里
            requestPermissions(new String[] {android.Manifest.permission.POST_NOTIFICATIONS}, ASK_NOTIFICATIONS);
        }
        @Override public void startPack() { PackService.start(PackActivity.this); }
    });

    @Override protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        if (saved != null) ask.restore(saved.getBoolean(WAITING_ANSWER, false));
        if (saved != null) startAfterPick = saved.getBoolean(START_AFTER_PICK, false);
        float density = getResources().getDisplayMetrics().density;
        int pad = Math.round(24 * density);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(pad, pad, pad, pad);
        col.setBackgroundColor(0xFF1A1A1C);
        TextView title = new TextView(this);
        title.setText(R.string.odpack_entry);
        title.setTextColor(0xFFFFFFFF);
        title.setTextSize(22);
        col.addView(title);
        TextView beta = new TextView(this);
        beta.setText(R.string.odpack_beta_note);
        beta.setTextColor(0xFFB0B0B0);
        beta.setTextSize(13);
        beta.setPadding(0, 0, 0, pad / 2);
        col.addView(beta);
        TextView how = new TextView(this);
        how.setText(R.string.odpack_how);
        how.setTextColor(0xFFFFFFFF);
        how.setTextSize(15);
        col.addView(how);
        Button bgSettings = new Button(this);
        bgSettings.setText(R.string.odpack_bg_settings);
        bgSettings.setOnClickListener(v -> openBackgroundSettings(this));
        col.addView(bgSettings);
        folderText = new TextView(this);
        folderText.setTextColor(0xFFFFFFFF);
        folderText.setTextSize(15);
        folderText.setPadding(0, pad / 2, 0, 0);
        col.addView(folderText);
        pick = new Button(this);
        pick.setOnClickListener(v -> pickFolder(false));
        col.addView(pick);
        start = new Button(this);
        start.setText(R.string.odpack_start);
        start.setOnClickListener(v -> startClicked());
        col.addView(start);
        stepText = new TextView(this);
        stepText.setTextColor(0xFFFFFFFF);
        stepText.setTextSize(16);
        stepText.setPadding(0, pad / 2, 0, 0);
        col.addView(stepText);
        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(100);
        col.addView(bar, new LinearLayout.LayoutParams(-1, -2));
        lineText = new TextView(this);
        lineText.setTextColor(0xFF909090);
        lineText.setTextSize(12);
        lineText.setMaxLines(2);
        col.addView(lineText);
        resultText = new TextView(this);
        resultText.setTextColor(0xFFFFFFFF);
        resultText.setTextSize(15);
        resultText.setTextIsSelectable(true);
        resultText.setPadding(0, pad / 2, 0, 0);
        col.addView(resultText);
        LinearLayout actions = new LinearLayout(this);
        cancel = new Button(this);
        cancel.setText(R.string.odpack_cancel);
        cancel.setOnClickListener(v -> PackService.cancel());
        actions.addView(cancel);
        export = new Button(this);
        export.setText(R.string.export_diagnostics);
        export.setOnClickListener(v -> ReportDialog.show(this, () -> exportDiagnostics(false), () -> exportDiagnostics(true)));
        actions.addView(export);
        back = new Button(this);
        back.setText(R.string.odpack_back);
        back.setOnClickListener(v -> finish());
        actions.addView(back);
        col.addView(actions);
        scroll = new ScrollView(this);
        scroll.addView(col);
        setContentView(scroll);
    }

    @Override protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putBoolean(WAITING_ANSWER, ask.waiting());
        out.putBoolean(START_AFTER_PICK, startAfterPick);
    }

    @Override public void onRequestPermissionsResult(int request, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(request, permissions, results);
        if (request == ASK_NOTIFICATIONS) ask.answered();   // 允许 / 禁止 / 被取消（results 为空）都开始
    }

    @Override protected void onResume() {
        super.onResume();
        PackService.watch(s -> runOnUiThread(() -> show(s)));
        show(PackService.state());
    }

    @Override protected void onPause() {
        super.onPause();
        PackService.watch(null);
    }

    private void showFolder() {
        android.net.Uri tree = PackSource.tree(this);
        folderText.setText(tree == null ? getString(R.string.odpack_folder_none) : getString(R.string.odpack_folder, PackSource.shown(tree)));
        pick.setText(tree == null ? R.string.odpack_pick_folder : R.string.odpack_change_folder);
    }

    /** 系统目录选择器：从上次选的目录开始。 */
    private void pickFolder(boolean thenStart) {
        startAfterPick = thenStart;
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        android.net.Uri tree = PackSource.tree(this);
        if (tree != null) i.putExtra(android.provider.DocumentsContract.EXTRA_INITIAL_URI, tree);
        startActivityForResult(i, PICK_FOLDER);
    }

    private void pickKeys(int note) {
        startAfterPick = true;
        resultText.setText(note);
        android.widget.Toast.makeText(this, note, android.widget.Toast.LENGTH_LONG).show();   // 选择器盖住本页时也看得见原因
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        startActivityForResult(i, PICK_KEYS);
    }

    /** 选好的密钥文件先认内容（后台线程读）：不是 prod.keys 就不记、当场让玩家重选；是就记住并继续出包。 */
    private void keysPicked(android.net.Uri uri) {
        boolean go = startAfterPick;
        startAfterPick = false;
        start.setEnabled(false);
        new Thread(() -> {
            boolean good = PackSource.isKeys(getApplicationContext(), uri);
            runOnUiThread(() -> {
                if (isDestroyed()) return;
                start.setEnabled(true);
                if (!good) { pickKeys(R.string.odpack_wrong_keys_note); return; }
                if (remember(PackSource.KEYS_DOC, uri) && go) ask.startClicked();
            });
        }, "pack-keys").start();
    }

    private boolean remember(String key, android.net.Uri uri) {
        try {
            PackSource.remember(this, key, uri);
            return true;
        } catch (SecurityException notPersistable) {
            resultText.setText(getString(R.string.odpack_failed, String.valueOf(notPersistable.getMessage())));
            return false;
        }
    }

    /**
     * 开始出包：没选目录先选；扫一遍目录（后台线程），没有原件就说；没有 prod.keys 且没单独选过就让玩家选那个文件；
     * 都齐了按通知权限的一次性询问开始（NotifyAsk：答不答都照常开始，出包页本身就显示进度）。
     */
    private void startClicked() {
        android.net.Uri tree = PackSource.tree(this);
        if (tree == null) { pickFolder(true); return; }
        start.setEnabled(false);
        resultText.setText(R.string.odpack_scanning);
        android.content.Context app = getApplicationContext();
        new Thread(() -> {
            String problem = null, space = "";
            boolean needKeys = false;
            try {
                PackSource.Scan scan = PackSource.scan(app.getContentResolver(), tree);
                if (scan.games.isEmpty()) problem = getString(R.string.odpack_no_games, PackSource.shown(tree));
                else {
                    needKeys = scan.keys == null && PackSource.keysDoc(app) == null && !scan.onlyNup();
                    space = spaceNote(app, scan.gameBytes(), scan.nupBytes());
                }
            } catch (java.io.IOException e) {
                problem = e.getMessage();
            }
            String p = problem, sp = space;
            boolean k = needKeys;
            runOnUiThread(() -> {
                if (isDestroyed()) return;
                start.setEnabled(true);
                resultText.setText(p != null ? p : sp);
                if (p == null && k) pickKeys(R.string.odpack_pick_keys_note);
                else if (p == null) ask.startClicked();
            });
        }, "pack-scan").start();
    }

    /**
     * 开工前的空间提示（#2656，只提示、不拦）：原件多大、出包期间还要多少空闲（峰值 − 原件，OnDevicePack.peakBytes）、手机现在剩多少。
     * 剩余按 App 媒体目录所在的盘量（导入目录、出包工作目录、原件都在这块内部存储上）。
     * copyBytes：.nup 出包前要整份复制进应用私有目录（PackSource.stageNup），峰值另加这么多。
     */
    static String spaceNote(android.content.Context c, long sourceBytes, long copyBytes) {
        java.io.File[] media = c.getExternalMediaDirs();
        java.io.File where = media.length > 0 && media[0] != null ? media[0] : c.getFilesDir();
        long free = new android.os.StatFs(where.getPath()).getAvailableBytes();
        return c.getString(R.string.odpack_space, android.text.format.Formatter.formatShortFileSize(c, sourceBytes),
            android.text.format.Formatter.formatShortFileSize(c, OnDevicePack.peakBytes(sourceBytes) - sourceBytes + copyBytes),
            android.text.format.Formatter.formatShortFileSize(c, free));
    }

    /**
     * 「允许后台运行」：玩家自己去放行，App 不代授。vivo / iQOO 的 fast_freezer 只放过用户「允许后台高耗电」名单里的 App，
     * 按厂商页依次试（OriginOS 电池里的后台高耗电页、旧版 i管家的高耗电页），都跳不了落到系统应用详情页。
     */
    static void openBackgroundSettings(android.app.Activity a) {
        java.util.List<Intent> tries = new java.util.ArrayList<>();
        String maker = (android.os.Build.MANUFACTURER + " " + android.os.Build.BRAND).toLowerCase(java.util.Locale.ROOT);
        if (maker.contains("vivo") || maker.contains("iqoo")) {
            tries.add(new Intent().setClassName("com.iqoo.powersaving", "com.iqoo.powersaving.BackgroundHighUsageActivity"));
            tries.add(new Intent("com.iqoo.powersaving.battery.high.power.jump").setPackage("com.iqoo.powersaving"));
            tries.add(new Intent().setClassName("com.vivo.abe", "com.vivo.applicationbehaviorengine.ui.ExcessivePowerManagerActivity"));
        }
        tries.add(new Intent(android.provider.Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
            android.net.Uri.fromParts("package", a.getPackageName(), null)));
        for (Intent i : tries) {
            try {
                a.startActivity(i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
                return;
            } catch (android.content.ActivityNotFoundException | SecurityException next) {
                // 这台没有这一页或不让外部打开：试下一个
            }
        }
    }

    private void show(PackService.State s) {
        if (isDestroyed()) return;
        showFolder();
        pick.setVisibility(s.running ? View.GONE : View.VISIBLE);
        start.setVisibility(s.running ? View.GONE : View.VISIBLE);
        cancel.setVisibility(s.running ? View.VISIBLE : View.GONE);
        // 出包期间屏幕常亮：有的系统（vivo fast_freezer）把不可见的 App 连同子进程整个冻住，前台服务与唤醒锁都不豁免，熄屏也算不可见
        if (s.running) getWindow().addFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        export.setVisibility(!s.running && s.error != null ? View.VISIBLE : View.GONE);
        bar.setVisibility(s.running ? View.VISIBLE : View.GONE);
        bar.setIndeterminate(s.percent < 0);
        if (s.percent >= 0) bar.setProgress(s.percent);
        stepText.setText(s.running ? stepText(s.step) : "");
        lineText.setText(s.running ? s.line : "");
        if (s.error != null) resultText.setText(getString(R.string.odpack_failed, s.error));
        else if (s.done != null) resultText.setText(getString(R.string.odpack_done, s.done));
        else resultText.setText("");
        // 状态区（进度、结果、取消 / 返回）在页面最底部，横屏下说明文字会把它挤出屏幕：失败原因只写进出包日志、不往下滚就看不到（12-07 断网下载失败）。
        //   一进入新状态就滚到底，让玩家不滚屏就看到进度和结果
        final String phase = s.running ? "running" : s.error != null ? "error:" + s.error : s.done != null ? "done:" + s.done : "";
        if (!phase.equals(shownPhase)) {
            shownPhase = phase;
            if (!phase.isEmpty()) scroll.post(() -> scroll.fullScroll(View.FOCUS_DOWN));
        }
    }

    private String stepText(OnDevicePack.Step step) {
        if (step == null) return getString(R.string.odpack_step_prepare);
        switch (step) {
            case DOWNLOAD: return getString(R.string.odpack_step_download);
            case PREPARE: return getString(R.string.odpack_step_prepare);
            case PACK: return getString(R.string.odpack_step_pack);
            case ASSEMBLE: return getString(R.string.odpack_step_assemble);
            default: return getString(R.string.odpack_step_deliver);
        }
    }

    private void exportDiagnostics(boolean saveToFile) {
        DiagnosticExportFlow.export(this, saveToFile, SAVE_DIAGNOSTICS, new DiagnosticExportFlow.Host() {
            @Override public void busy(boolean busy) { export.setEnabled(!busy); }
            @Override public void say(String text) { lineText.setText(text); }
            @Override public void pendingSave(String name) { pendingSave = name; }
        });
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request == PICK_KEYS && result == RESULT_OK && data != null && data.getData() != null) {
            keysPicked(data.getData());
            return;
        }
        if (request == PICK_FOLDER && result == RESULT_OK && data != null && data.getData() != null) {
            boolean go = startAfterPick;
            startAfterPick = false;
            if (!remember(PackSource.TREE, data.getData())) return;
            showFolder();
            if (go) startClicked();
            return;
        }
        if (request == PICK_FOLDER || request == PICK_KEYS) { startAfterPick = false; return; }
        if (request == SAVE_DIAGNOSTICS && result == RESULT_OK && data != null && data.getData() != null && pendingSave != null) {
            DiagnosticExportFlow.save(this, data.getData(), pendingSave, text -> lineText.setText(text));
            pendingSave = null;
        }
    }
}
