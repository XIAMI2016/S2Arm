// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import android.app.Application;
import android.content.Context;

/**
 * 两个进程（游戏库主进程、游戏局 :game）共用的 Application：只做一件事——进程起来时按玩家选的界面语言套 application context
 * （UiLanguageSettings.wrap）。游戏库、导入进度等经 getApplicationContext() 取的文案也就跟着界面语言走；
 * activity / service 各自在 attachBaseContext 里再套一次（它们的资源按自己的配置建）。
 */
public final class S2ArmApplication extends Application {
    @Override
    protected void attachBaseContext(Context base) {
        super.attachBaseContext(UiLanguageSettings.wrap(base));
    }
}
