// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.util.List;

/**
 * 游戏库「游戏语言」（按款选，同 iOS）的安卓这一层；列哪些、交给宿主什么在 GameLanguages。
 * <ul>
 * <li>每款游戏的选择存在偏好 game_language（键 = 程序号，值 = 宿主枚举名；跟随系统 = 没有这个键）。</li>
 * <li>起局时库页把这款的值放进启动 intent（同 AndroidLdnSettings / CommunityPatchSettings：游戏在 :game 进程，偏好不跨进程刷新）。
 *     :game 进程建游戏库之前调 {@link #apply} 一次：选了就设 S2A_SYSTEM_LANGUAGE、记下标签，游戏库建 BootSpec 时 {@link #applyTo} 换掉语言标签；
 *     跟随系统两样都不设。调试环境通道在这之后设，照样能盖环境变量。</li>
 * <li>支持哪些语言读这款内容目录里的 ctl/control.nacp（两种包都带）。</li>
 * </ul>
 */
final class GameLanguageSettings {
    private static final String PREFS = "game_language";
    static final String EXTRA = "org.s2arm.android.GAME_LANGUAGE";
    private static boolean applied;
    private static String bootTag;   // 这个 :game 进程这一局交给宿主的语言标签；null = 跟随系统

    private GameLanguageSettings() {}

    private static SharedPreferences preferences(Context context) {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    /** 这款的选择：宿主枚举名，或 GameLanguages.SYSTEM。 */
    static String saved(Context context, String titleId) {
        return GameLanguages.normalize(titleId == null ? null : preferences(context).getString(titleId, null));
    }

    /** 存这款的选择；跟随系统删键（同 iOS removeObjectForKey）。 */
    static void save(Context context, String titleId, String value) {
        String v = GameLanguages.normalize(value);
        if (GameLanguages.SYSTEM.equals(v)) preferences(context).edit().remove(titleId).apply();
        else preferences(context).edit().putString(titleId, v).apply();
        Log.i("S2Arm", "Game language for " + titleId + ": " + v);
    }

    static void copyToLaunch(Context context, Intent intent, String titleId) {
        String value = saved(context, titleId);
        if (!GameLanguages.SYSTEM.equals(value)) intent.putExtra(EXTRA, value);
    }

    /** :game 进程建游戏库之前调一次：intent 带了这款的选择就设 S2A_SYSTEM_LANGUAGE、记下标签；没带（跟随系统）什么都不动。 */
    static synchronized void apply(Intent intent) {
        if (applied) return;
        applied = true;
        String value = intent != null ? intent.getStringExtra(EXTRA) : null;
        bootTag = GameLanguages.launch(value, (key, v) -> {
            try {
                Os.setenv(key, v, true);
            } catch (ErrnoException error) {
                throw new IllegalStateException("Cannot set " + key, error);
            }
        });
        if (bootTag != null) Log.i("S2Arm", "Game language: " + value + " (HostApi tag " + bootTag + ", " + GameLanguages.ENV + " set)");
    }

    /** 游戏库建好这一局的 BootSpec 后调：选了语言就把语言标签换成选的那种（HostApi 用户表冻结的就是它）；跟随系统不动。 */
    static synchronized void applyTo(BootSpec spec) {
        if (bootTag != null) spec.user.language = spec.language(bootTag);
    }

    /** 这款支持的语言（control.nacp）；包里没有这个文件 → 空表（不知道，全列）。 */
    static List<String> supported(Context context, String titleId) throws IOException, BootContract.BadGame {
        File gameRoot = new File(context.getFilesDir(), "games/" + titleId);
        BootContract.Game game = BootContract.open(gameRoot);
        if (!titleId.equals(game.titleId)) throw new IOException("the selected game identity changed");
        File nacp = new File(game.contentDir(gameRoot), "ctl/control.nacp");
        if (!Files.isRegularFile(nacp.toPath())) return GameLanguages.supported(null);
        return GameLanguages.supported(Files.readAllBytes(nacp.toPath()));
    }

    /** 跟随系统时交给宿主的标签：起局同一条路（BootSpecSource.user，手机第一个系统语言）。 */
    static String systemTag() {
        BootSpec spec = new BootSpec();
        BootSpecSource.user(spec);
        return spec.user.language;
    }

    static String label(Context context, String value) {
        String name = GameLanguages.name(value);
        return name != null ? name : context.getString(R.string.game_language_system);
    }

    /** 「这款不支持 X，起局用 Y」；不用显示 → null。 */
    static String note(Context context, String titleId, List<String> supported) {
        String[] f = GameLanguages.fallback(saved(context, titleId), systemTag(), supported);
        return f == null ? null : context.getString(R.string.game_language_fallback, label(context, f[0]), label(context, f[1]));
    }

    /** 选语言：跟随系统 + 这款支持的；选了别的就存，提示下次打开生效（同 iOS 设置页下拉）。changed 在存了以后调。 */
    static void show(Activity activity, String titleId, List<String> supported, Runnable changed) {
        String current = saved(activity, titleId);
        List<String> values = GameLanguages.choices(supported, current);
        String[] labels = new String[values.size()];
        for (int i = 0; i < labels.length; i++) labels[i] = label(activity, values.get(i));
        int selected = Math.max(0, values.indexOf(current));
        new AlertDialog.Builder(activity).setTitle(R.string.game_language)
            .setSingleChoiceItems(labels, selected, (dialog, which) -> {
                dialog.dismiss();
                if (which == selected) return;
                save(activity, titleId, values.get(which));
                new AlertDialog.Builder(activity).setTitle(R.string.game_language).setMessage(R.string.game_language_restart)
                    .setPositiveButton(R.string.game_language_got_it, null).show();
                changed.run();
            })
            .setNegativeButton(android.R.string.cancel, null).show();
    }
}
