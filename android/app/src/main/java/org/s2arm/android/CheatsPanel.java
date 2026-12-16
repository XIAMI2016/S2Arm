// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
package org.s2arm.android;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Typeface;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.View;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;

/**
 * 游戏内「金手指」面板（同 iOS ios/vpad_cheats.m，四指菜单进入；游戏库不加入口——维护方定游戏页只放「更新」「导出」）。
 * <ul>
 * <li>只管文件：导入 txt 到这款的金手指目录、开关写 enabled.txt、每秒读服务层写的 status.txt 显示状态、删整份文件。
 *     执行在服务层 services/S2A.Services/Cheats.cs：:game 起宿主前经 {@link #configure} 登记金手指宿主、给目录，线程才起，开关约 1 秒内生效。</li>
 * <li>目录：这款起局交给原生层的 state 目录（GameSession.stateDir，资源替换 mod 的 mods/ 也在这一层）下的 cheats/，按款分开。</li>
 * <li>解析、版本口径、列哪些文件在 Cheats（纯逻辑）。</li>
 * </ul>
 */
final class CheatsPanel {
    static final String DIR = GameSession.CHEATS_DIR;
    static final int PICK = 4;   // MainActivity 的 startActivityForResult 请求号（1–3 已用）

    /** status.txt 的状态值是与服务层约定的中文串，显示时换成当前语言（同 iOS cheat_status_text）；认不出的原样显示。 */
    static final Map<String, Integer> STATUS = new HashMap<>();
    static {
        STATUS.put("生效中", R.string.cheats_status_active);
        STATUS.put("生效中（编进游戏）", R.string.cheats_status_packed);
        STATUS.put("地址未就绪", R.string.cheats_status_address_not_ready);
        STATUS.put("执行出错", R.string.cheats_status_exec_error);
        STATUS.put("改代码，不支持", R.string.cheats_status_modifies_code);
        STATUS.put("改代码，没编进包", R.string.cheats_status_not_packed);
        STATUS.put("格式不对", R.string.cheats_status_bad_format);
        STATUS.put("版本不符", R.string.cheats_status_version_mismatch);
        STATUS.put("关", R.string.cheats_status_off);
        STATUS.put("游戏未装载", R.string.cheats_status_game_not_loaded);
        STATUS.put("指令有误", R.string.cheats_status_bad_instruction);
    }

    /** 这款的金手指目录（不建）：state 目录下的 cheats/。程序号不是 16 位大写十六进制就拒。 */
    static File dir(File privateRoot, String titleId) throws IOException {
        if (titleId == null || !titleId.matches("[0-9A-F]{16}")) throw new IOException("invalid titleId for cheats");
        return new File(GameSession.stateDir(privateRoot, titleId), DIR);
    }

    /** :game 起宿主前调一次：登记金手指宿主、设 S2A_CHEATS_DIR。失败抛 IllegalStateException（起局 try 显示 Startup failed）。 */
    static File configure(File privateRoot, String titleId) {
        File dir;
        try {
            dir = dir(privateRoot, titleId);
        } catch (IOException e) {
            throw new IllegalStateException("Cheats directory unavailable: " + e.getMessage(), e);
        }
        int error = NativeBridge.configureCheats(dir.getAbsolutePath());
        if (error != 0) throw new IllegalStateException("Cheats configuration failed: " + error);
        Log.i("S2Arm", "Cheats: host registered, S2A_CHEATS_DIR=" + dir);
        return dir;
    }

    private final Activity activity;
    private final Path dir;
    private final Runnable pick;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final List<Runnable> refreshers = new ArrayList<>();
    private List<Cheats.File> files = new ArrayList<>();
    private Set<String> on = new TreeSet<>();
    private Map<String, String> status = new HashMap<>();
    private String build = "";
    private AlertDialog dialog;
    private LinearLayout content;

    CheatsPanel(Activity activity, File dir, Runnable pick) {
        this.activity = activity;
        this.dir = dir.toPath();
        this.pick = pick;
    }

    boolean showing() { return dialog != null && dialog.isShowing(); }

    void show() {
        if (showing()) { reload(); return; }
        int pad = px(16);
        content = new LinearLayout(activity);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(pad, pad / 2, pad, pad);
        ScrollView scroll = new ScrollView(activity);
        scroll.addView(content);
        dialog = new AlertDialog.Builder(activity).setTitle(R.string.cheats_title).setView(scroll)
            .setNeutralButton(R.string.cheats_import, (d, w) -> pick.run())
            .setPositiveButton(android.R.string.ok, null).show();
        dialog.setOnDismissListener(d -> handler.removeCallbacksAndMessages(null));
        reload();
        tick();
    }

    private void tick() {
        handler.postDelayed(() -> {
            if (!showing()) return;
            Map<String, String> old = status;
            readStatus();
            if (!old.equals(status)) for (Runnable r : refreshers) r.run();
            tick();
        }, 1000);
    }

    private int px(int dp) { return Math.round(dp * activity.getResources().getDisplayMetrics().density); }

    private void readStatus() {
        try {
            status = Cheats.status(Cheats.read(dir.resolve(Cheats.STATUS)));
        } catch (IOException e) {
            Log.w("S2Arm", "Cheats: status.txt unreadable", e);
        }
    }

    /** 重读目录、开关、状态，重画（导入 / 删除后、打开时）。 */
    void reload() {
        String id = NativeBridge.mainBuildId();
        build = Cheats.gameBuild(id);   // 页脚给前 16 位；版本比对用完整的（同服务层）
        try {
            files = Cheats.load(dir, id);
            on = Cheats.enabled(Cheats.read(dir.resolve(Cheats.ENABLED)));
        } catch (IOException e) {
            Log.w("S2Arm", "Cheats: directory unreadable", e);
            files = new ArrayList<>();
        }
        readStatus();
        if (content == null) return;
        content.removeAllViews();
        refreshers.clear();
        for (Cheats.File f : files) addFile(f);
        TextView footer = new TextView(activity);
        StringBuilder text = new StringBuilder(activity.getString(R.string.cheats_footer));
        if (!build.isEmpty()) text.append("\n\n").append(activity.getString(R.string.cheats_footer_build_id, build));
        if (files.isEmpty()) text.append("\n\n").append(activity.getString(R.string.cheats_footer_empty));
        footer.setText(text);
        footer.setTextSize(12);
        footer.setPadding(0, px(12), 0, 0);
        content.addView(footer);
    }

    private String statusText(String st) {
        Integer id = STATUS.get(st);
        return id != null ? activity.getString(id) : st;
    }

    private void addFile(Cheats.File f) {
        TextView header = new TextView(activity);
        header.setTypeface(Typeface.DEFAULT_BOLD);
        header.setPadding(0, px(12), 0, px(4));
        Runnable title = () -> {
            String st = Cheats.fileStatus(f, status);
            String shown = Cheats.MISMATCH.equals(st) ? activity.getString(R.string.cheats_status_version_mismatch_file)
                : st == null ? null : statusText(st);
            header.setText(shown == null ? f.name : activity.getString(R.string.cheats_file_status, f.name, shown));
        };
        title.run();
        refreshers.add(title);
        content.addView(header);
        if (!f.bad) for (Cheats.Row row : f.rows) addRow(f, row);
        TextView delete = new TextView(activity);
        delete.setText(R.string.cheats_delete_file);
        delete.setTextColor(0xFFE53935);
        delete.setPadding(0, px(8), 0, px(8));
        delete.setOnClickListener(v -> confirmDelete(f));
        content.addView(delete);
    }

    private void addRow(Cheats.File f, Cheats.Row row) {
        int indent = px(16) * row.depth;
        if (row.header) {   // 分组标题：小号加粗、次要色，不带开关
            TextView t = new TextView(activity);
            t.setText(row.name);
            t.setTextSize(13);
            t.setTypeface(Typeface.DEFAULT_BOLD);
            t.setTextColor(0xFF9E9E9E);
            t.setPadding(indent, px(6), 0, px(2));
            content.addView(t);
            return;
        }
        String key = f.key(row.name);
        Switch sw = new Switch(activity);
        sw.setText(Cheats.UNNAMED.equals(row.name) ? activity.getString(R.string.cheats_unnamed) : row.name);
        sw.setPadding(indent, px(4), 0, 0);
        sw.setChecked(on.contains(key));
        TextView detail = new TextView(activity);
        detail.setTextSize(12);
        detail.setPadding(indent, 0, 0, px(4));
        Runnable state = () -> {
            boolean enabled = on.contains(key);
            String st = status.get(key);
            String d = enabled ? (st != null && !Cheats.OFF.equals(st) ? statusText(st) : activity.getString(R.string.cheats_status_pending)) : null;
            if (f.fixed.contains(row.name)) {
                String fixed = activity.getString(R.string.cheats_fixed_address);
                d = d == null ? fixed : activity.getString(R.string.cheats_file_status, d, fixed);
            }
            detail.setText(d == null ? "" : d);
            detail.setVisibility(d == null ? View.GONE : View.VISIBLE);
            detail.setTextColor(enabled && Cheats.live(st) ? 0xFF43A047 : 0xFF9E9E9E);
            sw.setEnabled(f.versionOk || enabled);   // 版本对不上（服务层同口径，开了也是「版本不符」）不能打开；已开着的照样能关
        };
        state.run();
        refreshers.add(state);
        sw.setOnCheckedChangeListener((button, checked) -> {
            if (checked == on.contains(key)) return;
            if (checked && Cheats.shared(f.name)) {   // 玩家分享、未验证：打开前提示一句，不拦
                new AlertDialog.Builder(activity).setTitle(R.string.cheats_shared_warn_title).setMessage(R.string.cheats_shared_warn_message)
                    .setPositiveButton(R.string.cheats_shared_warn_on, (d, w) -> toggle(key, true, sw, state))
                    .setNegativeButton(android.R.string.cancel, (d, w) -> sw.setChecked(false))
                    .setOnCancelListener(d -> sw.setChecked(false)).show();
                return;
            }
            toggle(key, checked, sw, state);
        });
        content.addView(sw);
        content.addView(detail);
    }

    private void toggle(String key, boolean checked, Switch sw, Runnable state) {
        Set<String> next = new TreeSet<>(on);
        if (checked) next.add(key); else next.remove(key);
        try {
            Cheats.write(dir.resolve(Cheats.ENABLED), Cheats.enabledText(next).getBytes(StandardCharsets.UTF_8));
            on = next;
            Log.i("S2Arm", "Cheats: " + key + (checked ? " on" : " off"));
        } catch (IOException e) {
            alert(R.string.cheats_error_toggle_not_saved, e);
            sw.setChecked(!checked);
        }
        state.run();
    }

    private void confirmDelete(Cheats.File f) {
        new AlertDialog.Builder(activity).setTitle(activity.getString(R.string.cheats_delete_title, f.name)).setMessage(R.string.cheats_delete_message)
            .setNegativeButton(android.R.string.cancel, null)
            .setPositiveButton(R.string.cheats_delete, (d, w) -> {
                try {
                    Files.delete(dir.resolve(f.name));
                } catch (IOException e) {
                    alert(R.string.cheats_error_delete_failed, e);
                    return;
                }
                Set<String> next = Cheats.without(on, f.name);
                try {
                    Cheats.write(dir.resolve(Cheats.ENABLED), Cheats.enabledText(next).getBytes(StandardCharsets.UTF_8));
                    on = next;
                } catch (IOException e) {
                    alert(R.string.cheats_error_toggle_not_saved, e);
                }
                Log.i("S2Arm", "Cheats: deleted " + f.name);
                reload();
            }).show();
    }

    /** 写不动金手指文件：标题说哪件事没成，正文给下一步；原始异常串只进日志。 */
    private void alert(int title, IOException error) {
        Log.e("S2Arm", "Cheats: file write failed: " + error.getMessage());
        new AlertDialog.Builder(activity).setTitle(title).setMessage(R.string.storage_write_retry)
            .setPositiveButton(android.R.string.ok, null).show();
    }
}
