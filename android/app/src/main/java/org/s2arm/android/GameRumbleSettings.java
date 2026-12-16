// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.widget.Toast;

import java.io.IOException;

/**
 * 震动强度档位的安卓这一层（取值与存取在 GameRumble，倍率在原生 phone_feedback_policy.h）：起局交给原生、四指菜单一行六档。
 * <ul>
 * <li>:game 进程起宿主前调 {@link #apply} 一次：把这款存的档位交给原生（NativeBridge.setRumbleLevel）。</li>
 * <li>四指菜单「震动强度：标准」：六档单选（同 iOS 震动菜单，六档全列），选了存下来、当场生效，并按新档试震 0.3 秒（同 iOS s2a_rumble_preview）。
 *     眼下没有马达会震（原生 NativeBridge.rumbleOutlet，与游戏震动选出口同一份规则）时这一行变灰，同 iOS 关了游戏震动时档位变灰。</li>
 * </ul>
 */
final class GameRumbleSettings {
    static final long PREVIEW_MS = 300;   // 试震时长，同 iOS
    private static boolean applied;

    private GameRumbleSettings() {}

    static int saved(Context context, String titleId) {
        return GameRumble.read(context.getFilesDir(), titleId);
    }

    /** :game 进程起宿主前调一次（同 GameVolumeSettings.apply：一个进程只设一次）。 */
    static synchronized void apply(Context context, Intent intent) {
        if (applied) return;
        applied = true;
        String titleId = intent != null ? intent.getStringExtra(GameActivity.TITLE_EXTRA) : null;
        int level = saved(context, titleId);
        NativeBridge.setRumbleLevel(level);
        if (level != GameRumble.DEFAULT) Log.i("S2Arm", "Rumble strength: level " + level);
    }

    private static final int[] NAMES = {R.string.rumble_level_0, R.string.rumble_level_1, R.string.rumble_level_2,
                                        R.string.rumble_level_3, R.string.rumble_level_4, R.string.rumble_level_5};

    static String label(Context context, int level) {
        return context.getString(NAMES[GameRumble.clamp(level)]);
    }

    /** 四指菜单那一行的字：「震动强度：标准」。 */
    static String item(Context context, String titleId) {
        return context.getString(R.string.rumble_strength_item, label(context, saved(context, titleId)));
    }

    /** 六档单选：选了别的档就当场生效、存下来、试震一下；选同一档也试震（让玩家摸到现在这档），不存。 */
    static void showInGame(Activity activity, String titleId) {
        int current = saved(activity, titleId);
        String[] labels = new String[GameRumble.LEVELS];
        for (int i = 0; i < labels.length; i++) labels[i] = label(activity, i);
        new AlertDialog.Builder(activity).setTitle(R.string.rumble_strength)
            .setSingleChoiceItems(labels, current, (dialog, which) -> {
                dialog.dismiss();
                if (which != current) {
                    NativeBridge.setRumbleLevel(which);   // 当场生效；存不下来也照样生效这一局
                    save(activity, titleId, which);
                }
                preview();
            })
            .setNegativeButton(android.R.string.cancel, null).show();
    }

    /** 试震 0.3 秒：走游戏震动同一条出口、按当前档位乘；没有能震的出口就不震。 */
    static void preview() {
        if (NativeBridge.previewRumble()) new Handler(Looper.getMainLooper()).postDelayed(NativeBridge::stopRumblePreview, PREVIEW_MS);
    }

    private static boolean save(Context context, String titleId, int level) {
        try {
            GameRumble.write(context.getFilesDir(), titleId, level);
            Log.i("S2Arm", "Rumble strength for " + titleId + ": level " + GameRumble.clamp(level));
            return true;
        } catch (IOException e) {
            Log.w("S2Arm", "Rumble strength not saved for " + titleId, e);
            Toast.makeText(context, R.string.rumble_strength_save_failed, Toast.LENGTH_LONG).show();
            return false;
        }
    }
}
