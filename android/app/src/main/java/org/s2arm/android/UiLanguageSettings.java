// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.res.Configuration;
import android.os.LocaleList;
import android.util.Log;
import android.widget.Toast;

import java.io.IOException;
import java.util.List;
import java.util.Locale;

/**
 * App 界面语言的安卓这一层（取值与存取在 UiLanguage）：进程起来时套语言、游戏库「App」栏的选择框。
 * <ul>
 * <li>{@link #wrap}：S2ArmApplication、每个 activity / service 的 attachBaseContext 里调。玩家选过语言就给这个 context 叠一层
 *     只含语言的覆盖配置（别的字段不动，转屏 / 换尺寸照常更新），并把进程缺省语言设成它——游戏语言「跟随系统」读
 *     LocaleList.getDefault()（BootSpecSource.user），所以跟着界面语言走，同 iOS「列表第一项就是界面语言」。</li>
 * <li>进程内只取一次（第一次 wrap 时读文件），之后在游戏库里改了也不影响这个进程：重开 App 才生效，同 iOS。</li>
 * <li>游戏库「App」栏：「界面语言：跟随系统」一行，下面一句「重开 App 后生效」；选了别的就存、弹同一句提示。</li>
 * </ul>
 */
final class UiLanguageSettings {
    private static String startValue;   // 这个进程起来时的选择（只取一次）

    private UiLanguageSettings() {}

    /** 这个进程用的语言：第一次调用时读文件，之后不变。 */
    static synchronized String processValue(Context base) {
        if (startValue == null) startValue = UiLanguage.read(base.getFilesDir());
        return startValue;
    }

    /** 选过语言就返回套了语言的 context，并设进程缺省语言；跟随系统原样返回。 */
    static Context wrap(Context base) {
        if (base == null) return null;
        Locale locale = UiLanguage.locale(processValue(base));
        if (locale == null) return base;
        LocaleList list = new LocaleList(locale);
        if (!locale.equals(Locale.getDefault())) Locale.setDefault(locale);
        if (!list.equals(LocaleList.getDefault())) LocaleList.setDefault(list);
        Configuration only = new Configuration();   // 全部字段「未定」，只设语言：叠在系统配置上，别的照系统走
        only.setLocales(list);
        return base.createConfigurationContext(only);
    }

    private static final int[] NAMES = {R.string.ui_language_system, R.string.ui_language_zh_hans, R.string.ui_language_zh_hant,
                                        R.string.ui_language_en, R.string.ui_language_ja, R.string.ui_language_es, R.string.ui_language_fr};

    static String label(Context context, String value) {
        return context.getString(NAMES[UiLanguage.VALUES.indexOf(UiLanguage.normalize(value))]);
    }

    /** 「界面语言：跟随系统」：写的是存着的选择（重开前和眼下的界面可能不同）。 */
    static String item(Context context) {
        return context.getString(R.string.ui_language_item, label(context, UiLanguage.read(context.getFilesDir())));
    }

    /** 七项单选（同 iOS 界面语言下拉）：选了别的就存、弹「重开 App 后生效」；选同一项什么都不做。changed 在存了以后调。 */
    static void show(Activity activity, Runnable changed) {
        String current = UiLanguage.read(activity.getFilesDir());
        List<String> values = UiLanguage.VALUES;
        String[] labels = new String[values.size()];
        for (int i = 0; i < labels.length; i++) labels[i] = label(activity, values.get(i));
        int selected = values.indexOf(current);
        new AlertDialog.Builder(activity).setTitle(R.string.ui_language)
            .setSingleChoiceItems(labels, selected, (dialog, which) -> {
                dialog.dismiss();
                if (which == selected) return;
                try {
                    UiLanguage.write(activity.getFilesDir(), values.get(which));
                } catch (IOException e) {
                    Log.w("S2Arm", "Interface language not saved", e);
                    Toast.makeText(activity, R.string.ui_language_save_failed, Toast.LENGTH_LONG).show();
                    return;
                }
                Log.i("S2Arm", "Interface language: " + values.get(which) + " (takes effect after reopening the app)");
                new AlertDialog.Builder(activity).setTitle(R.string.ui_language).setMessage(R.string.ui_language_restart)
                    .setPositiveButton(R.string.game_language_got_it, null).show();
                changed.run();
            })
            .setNegativeButton(android.R.string.cancel, null).show();
    }
}
