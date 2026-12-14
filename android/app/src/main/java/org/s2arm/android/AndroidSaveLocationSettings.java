// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Environment;
import android.provider.Settings;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;
import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.LinkOption;

/**
 * Android preferences and dialog for save location (default private storage vs external folder).
 *
 * <p>Like {@link AndroidLdnSettings}, the library writes a snapshot into the launch {@link Intent}
 * and {@code :game} applies it at most once before host creation, so changing settings while a game
 * is running never affects the live session.
 */
final class AndroidSaveLocationSettings {
    private static final String PREFS = "save_location";
    private static final String KEY_MODE = "mode";
    private static final String KEY_ROOT = "external_root";
    static final String EXTRA_SAVE_FOLDER = "org.s2arm.android.SAVE_FOLDER";

    private static boolean applied;
    private static FolderCallback activePickerCallback;

    interface FolderCallback {
        void onPicked(String path);
    }

    private AndroidSaveLocationSettings() { }

    private static SharedPreferences preferences(Context context) {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    static SaveLocationSettings load(Context context) {
        SharedPreferences prefs = preferences(context);
        return new SaveLocationSettings(
            prefs.getString(KEY_MODE, SaveLocationSettings.MODE_DEFAULT),
            prefs.getString(KEY_ROOT, "")
        );
    }

    static void copyToLaunch(Context context, Intent intent, String titleId) {
        SaveLocationSettings settings = load(context);
        String englishName = settings.isExternal() ? readEnglishName(context, titleId) : null;
        String folder = settings.resolveGameFolder(titleId, englishName);
        if (folder != null) intent.putExtra(EXTRA_SAVE_FOLDER, folder);
        else intent.removeExtra(EXTRA_SAVE_FOLDER);
    }

    /**
     * Once per {@code :game} process, before native host creation.
     * Activity resume/recreation must not rewrite {@code S2A_SAVE_FOLDER} under a live Host.
     */
    static synchronized void apply(Intent intent) {
        if (applied) return;
        String folder = intent != null ? intent.getStringExtra(EXTRA_SAVE_FOLDER) : null;
        SaveLocationSettings.apply(new SaveLocationSettings.Environment() {
            @Override public void set(String key, String value) {
                try { Os.setenv(key, value, true); }
                catch (ErrnoException error) { throw new IllegalStateException("Cannot set " + key, error); }
            }
            @Override public void unset(String key) {
                try { Os.unsetenv(key); }
                catch (ErrnoException error) { Log.w("S2Arm", "Cannot unset " + key + ": " + error.getMessage()); }
            }
        }, folder);
        applied = true;
    }

    /** Called by {@link LibraryActivity#onActivityResult} after ACTION_OPEN_DOCUMENT_TREE returns. */
    static void deliverPickedFolder(Activity activity, Uri tree) {
        FolderCallback cb = activePickerCallback;
        if (tree == null) return;
        String docId;
        try { docId = android.provider.DocumentsContract.getTreeDocumentId(tree); }
        catch (IllegalArgumentException bad) { docId = null; }
        String resolved = GameLibrary.inPlacePath(docId, Environment.getExternalStorageDirectory());
        String normalized = SaveLocationSettings.normalizeRoot(resolved);
        if (normalized.isEmpty()) {
            Toast.makeText(activity, R.string.save_location_pick_unsupported, Toast.LENGTH_LONG).show();
            return;
        }
        if (cb != null) cb.onPicked(normalized);
    }

    static void show(Activity activity, Runnable openFolderPicker) {
        SaveLocationSettings saved = load(activity);
        String[] selectedRoot = { saved.externalRoot };

        LinearLayout content = new LinearLayout(activity);
        content.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(16 * activity.getResources().getDisplayMetrics().density);
        content.setPadding(pad, pad, pad, pad);

        TextView help = new TextView(activity);
        help.setText(R.string.save_location_help);
        content.addView(help);

        if (GameActivity.runningPid(activity) != 0) {
            TextView running = new TextView(activity);
            running.setText(R.string.save_location_running_note);
            running.setPadding(0, pad / 2, 0, 0);
            content.addView(running);
        }

        RadioGroup modes = new RadioGroup(activity);
        modes.setPadding(0, pad / 2, 0, 0);
        RadioButton defaultBtn = new RadioButton(activity);
        defaultBtn.setId(View.generateViewId());
        defaultBtn.setText(R.string.save_location_default);
        RadioButton externalBtn = new RadioButton(activity);
        externalBtn.setId(View.generateViewId());
        externalBtn.setText(R.string.save_location_external);
        modes.addView(defaultBtn);
        modes.addView(externalBtn);
        modes.check(saved.isExternal() ? externalBtn.getId() : defaultBtn.getId());
        content.addView(modes);

        LinearLayout externalBox = new LinearLayout(activity);
        externalBox.setOrientation(LinearLayout.VERTICAL);
        externalBox.setPadding(0, pad / 2, 0, 0);

        TextView pathView = new TextView(activity);
        externalBox.addView(pathView);

        Button pickButton = new Button(activity);
        pickButton.setText(R.string.save_location_pick);
        externalBox.addView(pickButton);

        TextView permNote = new TextView(activity);
        permNote.setText(R.string.save_location_perm_note);
        permNote.setPadding(0, pad / 2, 0, 0);
        externalBox.addView(permNote);

        Button permButton = new Button(activity);
        permButton.setText(R.string.save_location_grant_perm);
        permButton.setOnClickListener(v -> openAllFilesPermission(activity));
        externalBox.addView(permButton);

        content.addView(externalBox);

        TextView status = new TextView(activity);
        status.setPadding(0, pad / 2, 0, 0);
        content.addView(status);

        Runnable refresh = () -> {
            boolean ext = modes.getCheckedRadioButtonId() == externalBtn.getId();
            externalBox.setVisibility(ext ? View.VISIBLE : View.GONE);
            pathView.setText(selectedRoot[0].isEmpty()
                ? activity.getString(R.string.save_location_none_picked)
                : activity.getString(R.string.save_location_current_root, selectedRoot[0]));
            boolean hasPerm = Environment.isExternalStorageManager();
            int permVis = ext && !hasPerm ? View.VISIBLE : View.GONE;
            permNote.setVisibility(permVis);
            permButton.setVisibility(permVis);
            status.setText("");
        };
        refresh.run();
        modes.setOnCheckedChangeListener((g, id) -> refresh.run());
        pickButton.setOnClickListener(v -> {
            activePickerCallback = picked -> {
                selectedRoot[0] = picked;
                refresh.run();
            };
            openFolderPicker.run();
        });

        ScrollView scroll = new ScrollView(activity);
        scroll.addView(content);
        AlertDialog dialog = new AlertDialog.Builder(activity)
            .setTitle(R.string.save_location_settings)
            .setView(scroll)
            .setPositiveButton(R.string.save_location_save, null)
            .setNegativeButton(android.R.string.cancel, null)
            .create();
        dialog.setOnDismissListener(d -> activePickerCallback = null);
        dialog.setOnShowListener(ignored -> dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> {
            boolean ext = modes.getCheckedRadioButtonId() == externalBtn.getId();
            if (ext && selectedRoot[0].isEmpty()) {
                status.setText(R.string.save_location_need_folder);
                return;
            }
            preferences(activity).edit()
                .putString(KEY_MODE, ext ? SaveLocationSettings.MODE_EXTERNAL : SaveLocationSettings.MODE_DEFAULT)
                .putString(KEY_ROOT, selectedRoot[0])
                .apply();
            Toast.makeText(activity, R.string.save_location_saved, Toast.LENGTH_LONG).show();
            dialog.dismiss();
        }));
        dialog.show();
    }

    private static void openAllFilesPermission(Activity activity) {
        try {
            Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                Uri.parse("package:" + activity.getPackageName()));
            activity.startActivity(intent);
        } catch (RuntimeException fallback) {
            try {
                activity.startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
            } catch (RuntimeException ignored) {
                Toast.makeText(activity, R.string.save_location_perm_note, Toast.LENGTH_LONG).show();
            }
        }
    }

    /** Reads the game's NACP English name (same priority as GamePack.describe); null falls back to titleId. */
    private static String readEnglishName(Context context, String titleId) {
        if (titleId == null || !titleId.matches("[0-9A-Fa-f]{16}")) return null;
        try {
            File gameRoot = new File(new File(context.getFilesDir(), "games"), titleId);
            BootContract.Game game = BootContract.open(gameRoot);
            File nacp = new File(game.contentDir(gameRoot), "ctl/control.nacp");
            if (!Files.isRegularFile(nacp.toPath(), LinkOption.NOFOLLOW_LINKS)) return null;
            GamePack.Info info = new GamePack.Info();
            GamePack.describe(info, Files.readAllBytes(nacp.toPath()));
            return info.name;
        } catch (IOException | BootContract.BadGame | GamePack.BadPack | RuntimeException ignored) {
            return null;
        }
    }
}
