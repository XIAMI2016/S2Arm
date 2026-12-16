// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Typeface;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Set;

/**
 * 游戏库「社区补丁…」（#528 第 13 项）的安卓这一层；读表、分组、开关口径在 CommunityPatches。
 * <ul>
 * <li>每款游戏的选择存在偏好 cpatch（键 = 程序号；没有这个键 = 没选过）。</li>
 * <li>起局时库页把这款的值放进启动 intent（同 AndroidLdnSettings：游戏在 :game 进程，偏好不跨进程刷新），
 *     :game 进程起宿主前设 S2A_CPATCH_ON（runtime/src/cpatch.c 读），一个进程只设一次。没选过不设，交运行时按表缺省；
 *     调试环境通道在这之后设，照样能盖。</li>
 * <li>表和起局读的是同一份：模块所在目录的 cpatch.tsv（APK 里的模块读 App 自己的资源，否则读这款的内容目录）。包里没有就不显示入口。</li>
 * </ul>
 */
final class CommunityPatchSettings {
    private static final String PREFS = "cpatch";
    private static final String FULLSCREEN = "fullscreen";   // 游戏库「满屏」按款的明确选择（键 = 程序号，"1" / "0"；没有这个键 = 没选过）
    private static final String FPS = "fps60";   // 游戏库「帧率」按款的明确选择（#3176；键 = 程序号，"1" / "0"；没有这个键 = 没选过）
    static final String EXTRA = "org.s2arm.android.CPATCH_ON";
    static final String EXTRA_WIDESCREEN = "org.s2arm.android.WIDESCREEN";
    static final String EXTRA_FPS60 = "org.s2arm.android.FPS60";
    static final String TABLE = "cpatch.tsv";
    private static boolean applied;

    private CommunityPatchSettings() {}

    private static SharedPreferences preferences(Context context) {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    /** 这款存的值：null = 没选过；none = 全关；逗号串 = 只开这些。 */
    static String saved(Context context, String titleId) {
        return preferences(context).getString(titleId, null);
    }

    /** 存这款的选择（补丁页与游戏库「满屏」开关共用，下次起局生效）。 */
    static void save(Context context, String titleId, String value) {
        preferences(context).edit().putString(titleId, value).apply();
        Log.i("S2Arm", "Community patches for " + titleId + ": " + value);
    }

    /** 这款的「满屏」明确选择（#2921，同 iOS S2AWidescreen 按款存）：null = 没选过。 */
    static Boolean fullscreenChosen(Context context, String titleId) {
        SharedPreferences p = context.getSharedPreferences(FULLSCREEN, Context.MODE_PRIVATE);
        String v = p.getString(titleId, null);
        return v == null ? null : v.equals("1");
    }

    /** 拨了「满屏」：存明确选择；这款有铺满画面的补丁就一并带上 / 拿掉。 */
    static void setFullscreen(Context context, String titleId, CommunityPatches.Table table, boolean on) {
        context.getSharedPreferences(FULLSCREEN, Context.MODE_PRIVATE).edit().putString(titleId, on ? "1" : "0").apply();
        if (CommunityPatches.hasFill(table)) save(context, titleId, CommunityPatches.setFullscreen(table, saved(context, titleId), on));
        Log.i("S2Arm", "Full screen for " + titleId + ": " + (on ? "on" : "off"));
    }

    /** 这款的「帧率」明确选择（#3176，同 iOS S2AFps60 按款存）：null = 没选过。 */
    static Boolean fpsChosen(Context context, String titleId) {
        String v = context.getSharedPreferences(FPS, Context.MODE_PRIVATE).getString(titleId, null);
        return v == null ? null : v.equals("1");
    }

    static void setFps(Context context, String titleId, boolean on) {
        context.getSharedPreferences(FPS, Context.MODE_PRIVATE).edit().putString(titleId, on ? "1" : "0").apply();
        Log.i("S2Arm", "Frame rate patch for " + titleId + ": " + (on ? "on" : "off"));
    }

    static void copyToLaunch(Context context, Intent intent, String titleId) {
        if (titleId == null) return;
        String value = saved(context, titleId);
        Boolean chosen = fullscreenChosen(context, titleId);
        String widescreen = null;
        if (chosen != null) {   // 明确开：改不动的款不放、有补丁的由补丁铺满，都不设；表 / 清单读不到：开不设（照运行时缺省）、关照给 0
            if (!chosen) widescreen = "0";
            try {
                String text = table(context, titleId);
                CommunityPatches.Table table = text == null ? null : CommunityPatches.parse(text);
                value = CommunityPatches.launchPatches(table, value, chosen);
                if (chosen) widescreen = CommunityPatches.fullscreenLaunch(true, CommunityPatches.fullscreenBlocked(caps(context, titleId)), table);
            } catch (IOException | BootContract.BadGame | RuntimeException error) {
                Log.w("S2Arm", "Full screen state unreadable at launch for " + titleId, error);
            }
        }
        if (value != null) intent.putExtra(EXTRA, value);
        if (widescreen != null) intent.putExtra(EXTRA_WIDESCREEN, widescreen);
        // 明确选过才带：没选过由运行时照能力清单定（caps.c）。选了开之后又被停帧救场关掉的，听救场的
        //   （原生层只在 S2A_FPS60 没设时才认标记），「重新打开」删了标记就照旧开
        Boolean fps = fpsChosen(context, titleId);
        if (fps != null && !(fps && StallOff.marked(context.getFilesDir(), titleId))) intent.putExtra(EXTRA_FPS60, fps ? "1" : "0");
    }

    /** :game 进程起宿主前调一次（同 AndroidLdnSettings.apply）：intent 带了补丁选择就设 S2A_CPATCH_ON；带了满屏就设 S2A_WIDESCREEN
     *  （明确开、没补丁时再设 S2A_WIDEN_VERIFIED=1）；带了帧率就设 S2A_FPS60；没带不动。调试环境通道在这之后设，照样能盖。 */
    static synchronized void apply(Intent intent) {
        if (applied) return;
        applied = true;
        if (intent == null) return;
        String value = intent.getStringExtra(EXTRA), widescreen = intent.getStringExtra(EXTRA_WIDESCREEN), fps = intent.getStringExtra(EXTRA_FPS60);
        try {
            if (value != null) Os.setenv("S2A_CPATCH_ON", value, true);
            if (fps != null) Os.setenv("S2A_FPS60", fps, true);
            if ("0".equals(widescreen)) Os.setenv("S2A_WIDESCREEN", "0", true);
            if ("1".equals(widescreen)) { Os.setenv("S2A_WIDESCREEN", "1", true); Os.setenv("S2A_WIDEN_VERIFIED", "1", true); }
        } catch (ErrnoException error) {
            throw new IllegalStateException("Cannot set S2A_CPATCH_ON / S2A_WIDESCREEN / S2A_FPS60", error);
        }
        if (value != null) Log.i("S2Arm", "Community patches: S2A_CPATCH_ON=" + value);
        if (fps != null) Log.i("S2Arm", "Frame rate: S2A_FPS60=" + fps);
        if (widescreen != null) Log.i("S2Arm", "Full screen: S2A_WIDESCREEN=" + widescreen + ("1".equals(widescreen) ? ", S2A_WIDEN_VERIFIED=1" : ""));
    }

    /** 这款的能力清单原文（游戏数据根 s2a_caps.tsv，原生层 s2a_caps_apply 读的同一份）；没有 → null。 */
    static String caps(Context context, String titleId) throws IOException, BootContract.BadGame {
        File gameRoot = new File(context.getFilesDir(), "games/" + titleId);
        BootContract.Game game = BootContract.open(gameRoot);
        if (!titleId.equals(game.titleId)) throw new IOException("the selected game identity changed");
        File file = new File(game.contentDir(gameRoot), "s2a_caps.tsv");
        if (!Files.isRegularFile(file.toPath())) return null;   // 导入后内容目录里的文件是指向 objects/ 的链接（GameInstall）：要跟随，不跟随就当成包里没有
        return new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8);
    }

    /** 这款包里的社区补丁表原文；包里没有 → null。 */
    static String table(Context context, String titleId) throws IOException, BootContract.BadGame {
        File gameRoot = new File(context.getFilesDir(), "games/" + titleId);
        BootContract.Game game = BootContract.open(gameRoot);
        if (!titleId.equals(game.titleId)) throw new IOException("the selected game identity changed");
        String image = game.modules.get(0).image;
        String dir = image.substring(0, image.lastIndexOf('/') + 1);
        if (game.hasApkModules()) {
            try (InputStream in = context.getAssets().open(game.apk.assetRoot + "/" + dir + TABLE)) {
                return new String(Streams.readAllBytes(in), StandardCharsets.UTF_8);
            } catch (FileNotFoundException missing) {
                return null;
            }
        }
        File file = new File(game.contentDir(gameRoot), dir + TABLE);
        if (!Files.isRegularFile(file.toPath())) return null;   // 同上：跟随链接
        return new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8);
    }

    /** 补丁页：按组列开关，拨了马上存；下次起局生效（同 iOS 社区补丁页 ios/cpatch_settings.m）。 */
    static void show(Activity activity, String titleId, CommunityPatches.Table table) {
        CommunityPatches.Strings strings = key -> activity.getString(CommunityPatchStrings.id(key));
        float density = activity.getResources().getDisplayMetrics().density;
        int pad = Math.round(16 * density);
        LinearLayout content = new LinearLayout(activity);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(pad, pad / 2, pad, pad);
        TextView notice = new TextView(activity);
        notice.setText(R.string.cpatch_notice);
        notice.setTextSize(13);
        content.addView(notice);
        Set<String> on = CommunityPatches.enabled(table, saved(activity, titleId));
        for (CommunityPatches.Group group : table.groups) {
            TextView header = new TextView(activity);
            header.setText(CommunityPatches.resolve(group.title(), strings));
            header.setTypeface(Typeface.DEFAULT_BOLD);
            header.setPadding(0, pad, 0, pad / 4);
            content.addView(header);
            for (CommunityPatches.Item item : group.items) {
                Switch toggle = new Switch(activity);
                toggle.setText(CommunityPatches.resolve(item.title, strings));
                toggle.setChecked(on.contains(item.ident));
                toggle.setOnCheckedChangeListener((button, checked) -> {
                    save(activity, titleId, CommunityPatches.set(table, saved(activity, titleId), item.ident, checked));
                });
                content.addView(toggle);
                TextView detail = new TextView(activity);
                String license = !item.license.isEmpty() && !item.license.startsWith("none") ? item.license : activity.getString(R.string.cpatch_license_none);
                detail.setText(activity.getString(R.string.cpatch_item_detail, item.name,
                    activity.getString(item.verified ? R.string.cpatch_tag_verified : R.string.cpatch_tag_unverified), license, ""));
                detail.setTextSize(12);
                detail.setPadding(0, 0, 0, pad / 2);
                content.addView(detail);
            }
        }
        TextView footer = new TextView(activity);
        footer.setText(R.string.cpatch_footer);
        footer.setTextSize(12);
        footer.setPadding(0, pad / 2, 0, 0);
        content.addView(footer);
        ScrollView scroll = new ScrollView(activity);
        scroll.addView(content);
        new AlertDialog.Builder(activity).setTitle(R.string.cpatch_title).setView(scroll)
            .setPositiveButton(android.R.string.ok, null).show();
    }
}
