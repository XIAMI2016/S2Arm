// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.util.Log;

/** Shares the game process and its accepted session's lifetime. All callbacks run on the main thread. */
public final class GameSessionService extends Service {
    // App 界面语言（UiLanguageSettings，同 iOS「界面语言」）：进程起来时选过的语言套到这个 context，重开 App 才生效
    @Override
    protected void attachBaseContext(android.content.Context base) {
        super.attachBaseContext(UiLanguageSettings.wrap(base));
    }


    private static final String CHANNEL = "game_session";
    private static final int NOTIFICATION = 1;
    private static boolean playing;
    private static GameSessionService active;

    static void begin(Context context) {
        if (playing) return;
        playing = true;
        try {
            context.startForegroundService(new Intent(context, GameSessionService.class));
        } catch (IllegalStateException | SecurityException error) {
            playing = false;
            Log.w("S2Arm", "Cannot start game session service", error);
        }
    }

    static void end() {
        playing = false;
        if (active != null) active.finishSession();
    }

    private void finishSession() {
        active = null;
        stopForeground(STOP_FOREGROUND_REMOVE);
        stopSelf();
    }

    private Notification notification() {
        NotificationManager manager = getSystemService(NotificationManager.class);
        NotificationChannel channel = new NotificationChannel(CHANNEL, getString(R.string.game_session_channel),
                NotificationManager.IMPORTANCE_LOW);
        channel.setShowBadge(false);
        manager.createNotificationChannel(channel);
        Intent open = new Intent(this, IconEntryActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        PendingIntent tap = PendingIntent.getActivity(this, 0, open, PendingIntent.FLAG_IMMUTABLE);
        return new Notification.Builder(this, CHANNEL)
                .setSmallIcon(R.drawable.ic_stat_s2arm)
                .setContentTitle(getApplicationInfo().loadLabel(getPackageManager()))
                .setContentText(getString(R.string.game_session_active))
                .setContentIntent(tap).setOngoing(true).setOnlyAlertOnce(true).build();
    }

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        try {
            if (Build.VERSION.SDK_INT >= 34)
                startForeground(NOTIFICATION, notification(), ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
            else   // 安卓 11–13 没有 specialUse 类型常量：用两参版本，类型取清单里声明的
                startForeground(NOTIFICATION, notification());
            active = this;
            // A fast exit can precede this callback. Fulfil the pending promotion, then retire it.
            if (!playing) finishSession();
        } catch (IllegalStateException | SecurityException error) {
            Log.w("S2Arm", "Cannot promote game session service", error);
            playing = false;
            stopSelf();
        }
        return START_NOT_STICKY;
    }

    @Override public void onDestroy() {
        if (active == this) active = null;
        super.onDestroy();
    }

    @Override public IBinder onBind(Intent intent) { return null; }
}
