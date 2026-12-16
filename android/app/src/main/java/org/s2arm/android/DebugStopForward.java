// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import android.content.Context;
import android.content.Intent;

/** 调试收局转发单放一类：DebugGate 只管剥参数、主机单测拿最小替身真编它，转发要起 Activity，不和它放一起。 */
final class DebugStopForward {
    private DebugStopForward() {}

    /** 调试收局转发：GameActivity 不导出，adb 的 am start（含 run-as）只进得了主进程的 MainActivity，那里没有游戏。
        主进程收到 s2arm.finish / s2arm.request_stop、:game 进程在跑时，转给那局（应用起自己的未导出 Activity 是允许的），
        只带这两个控制参数：不带 title，onNewIntent 按控制 intent 处理、不当起局。只在调试门开着时转——s2arm.finish
        不在调试参数名单里，正式包里外部应用不能借导出的 MainActivity 结束玩家正在玩的游戏。 */
    static boolean forwardStop(Context context, Intent intent) {
        if (intent == null || !DebugGate.open()) return false;
        Intent forward = new Intent(context, GameActivity.class);
        boolean any = false;
        if (intent.getBooleanExtra("s2arm.finish", false)) { forward.putExtra("s2arm.finish", true); any = true; }
        if (intent.hasExtra("s2arm.request_stop")) {
            forward.putExtra("s2arm.request_stop", intent.getIntExtra("s2arm.request_stop", 3));
            any = true;
        }
        if (!any || GameActivity.runningPid(context) == 0) return false;
        android.util.Log.i("S2Arm", "debug stop forwarded to the :game process");
        context.startActivity(forward.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        return true;
    }
}
