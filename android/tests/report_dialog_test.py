#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""故障报修（ReportDialog / DiagReport）的接线与协议对 iOS（读源码核，不跑真机、不渲染布局、不连外网）：
- 入口：游戏库「App 设置」一节里原「导出诊断包…」那一项换成「故障报修…」，点开 ReportDialog，导出 / 保存走原有的 exportDiagnostics
  （同一条路径、这颗钮的忙碌状态）；面板里不再单放「保存诊断包到文件…」（同 iOS 设置里只有一个入口）；上局异常提示只有一颗「故障报修…」，点了打开同一个报修页。
- 报修页：「上传」一开始不能点，输入框变化时按 DiagReport.noteOk 亮灭，开始前再判一次；打包（DiagnosticExport.run 带玩家那一句）
  和上传（DiagReport.send）都在后台线程里，结果回主线程；关掉页面取消正在传的那次；日志只记字数，不记玩家写的内容；异常原文只进日志、不上屏。
- 协议常量与 iOS 一致：端点（ios/diag.m post_zip）、发帖页 / 模板 / 标题 / 仓库（ios/diag_upload.h）、总时限（DIAG_UPLOAD_TOTAL_S）、
  重试间隔 2 秒、三个请求头。
- 文案：报修页用到的 report_* 在中英文两份 strings.xml 都有；与 iOS 同义的条目逐字等于 iOS（%@ → %1$s、%d → %1$d）。
- 权限：AndroidManifest 有 INTERNET。
负对照：每处各改坏一次，必须红在对应那一条。DiagReport 的行为另由 diagnostics/DiagReportTest 跑（本机假服务器），
这里再对它做变异（短码字符集放宽、必填失效、不重试、429 当成可重试、不判总时限），编译跑 DiagReportTest 必须红在对应用例。
"""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ANDROID = Path(__file__).resolve().parents[1]
REPO = ANDROID.parent
JAVA = ANDROID / 'app/src/main/java/org/s2arm/android'
RES = ANDROID / 'app/src/main/res'
FILES = {
    'library': JAVA / 'LibraryActivity.java',
    'dialog': JAVA / 'ReportDialog.java',
    'report': JAVA / 'DiagReport.java',
    'export': JAVA / 'DiagnosticExport.java',
    'manifest': ANDROID / 'app/src/main/AndroidManifest.xml',
    'en': RES / 'values/strings.xml',
    'zh': RES / 'values-zh/strings.xml',
    'ios_diag': REPO / 'ios/diag.m',
    'ios_upload': REPO / 'ios/diag_upload.h',
    'ios_en': REPO / 'ios/l10n/en.lproj/S2ArmHost.strings',
    'ios_zh': REPO / 'ios/l10n/zh-Hans.lproj/S2ArmHost.strings',
}
# 安卓键 → iOS 键（逐字相同；这几条两端说的是同一件事）
SAME_AS_IOS = {
    'report_title': 'diag.report.title',
    'report_placeholder': 'diag.report.placeholder',
    'report_upload': 'diag.upload.go',
    'report_copy': 'diag.upload.copy',
    'report_post': 'diag.upload.post',
    'report_retry': 'diag.upload.retry',
    'report_fail_title': 'diag.upload.fail.title',
    'report_fail_busy': 'diag.upload.fail.busy',
    # report_fail_rejected / report_fail_server 不在此表：安卓按玩家句规则，不露服务端错误码与 HTTP 状态码（只进日志），
    #   iOS 的 diag.upload.fail.rejected / .server 仍带「（too_large）」「（HTTP 503）」，两端有意不逐字相同
    'report_fail_timeout': 'diag.upload.fail.timeout',
    'report_cancelled': 'diag.upload.cancelled',
}


def body(text, start):
    """start 起到花括号配平为止（Java 源码；字符串、字符、注释里的括号不算）。"""
    i = text.index(start)
    k = text.index('{', i)
    depth = 0
    while k < len(text):
        c = text[k]
        if text.startswith('//', k):
            k = text.index('\n', k)
            continue
        if c in '"\'':
            k += 1
            while text[k] != c:
                k += 2 if text[k] == '\\' else 1
        elif c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return text[i:k + 1]
        k += 1
    raise AssertionError('unbalanced ' + start)


def android_strings(xml):
    out = {}
    for m in re.finditer(r'<string name="([^"]+)">(.*?)</string>', xml, re.S):
        out[m.group(1)] = m.group(2).replace("\\'", "'").replace('\\"', '"').replace('\\n', '\n')
    return out


def ios_string(strings, key):
    m = re.search(r'"' + re.escape(key) + r'"\s*=\s*"((?:[^"\\]|\\.)*)";', strings)
    if not m:
        return None
    return m.group(1).replace('\\n', '\n').replace('\\"', '"').replace('%@', '%1$s').replace('%d', '%1$d')


def problems(src):
    """所有接线检查；回没过的那几条（空 = 全过）。"""
    bad = []

    def need(ok, what):
        if not ok:
            bad.append(what)

    en_all, zh_all = android_strings(src['en']), android_strings(src['zh'])
    # 入口
    lib = src['library']
    need('Button exportButton = new Button(this); exportButton.setText(R.string.report_problem);' in lib,
         'library: the More panel entry is Report a Problem')
    need('exportButton.setOnClickListener(v -> ReportDialog.show(this, () -> exportDiagnostics(exportButton, false), '
         '() -> exportDiagnostics(exportButton, true)));' in lib,
         'library: the entry opens ReportDialog with the existing export / save paths')
    need('appSection.addView(exportButton);' in lib, 'library: Report a Problem sits in the App settings section')
    need('saveButton' not in lib and 'setText(R.string.save_diagnostics)' not in lib.split('notice = new LinearLayout', 1)[0],
         'library: no separate Save diagnostics button in the panel (the report page has it, as iOS has one entry)')
    need('noticeReport.setOnClickListener(v -> { hideNotice(); exportButton.performClick(); });' in lib
         and 'noticeActions.addView(noticeReport); noticeActions.addView(noticeDismiss);' in lib,
         'library: the last-session notice has one Report a Problem button that opens the same page')
    for lang, table, word in (('en', en_all, 'Report a Problem…'), ('zh', zh_all, '「故障报修…」')):
        for key in ('last_session_abnormal', 'last_session_abnormal_reason'):
            need(word in table.get(key, '') and '导出诊断包' not in table.get(key, '') and 'diagnostics bundle helps' not in table.get(key, ''),
                 f'strings: {lang} {key} points to Report a Problem')

    # 报修页
    d = src['dialog']
    show = body(d, 'static void show(Activity activity, Runnable export, Runnable save)')
    need(re.search(r'upload\.setText\(R\.string\.report_upload\);\s*upload\.setEnabled\(false\);', show) is not None,
         'dialog: Upload starts disabled')
    need('upload.setEnabled(running[0] == null && DiagReport.noteOk(s));' in show, 'dialog: Upload follows DiagReport.noteOk as the player types')
    start = body(show, 'start[0] = () ->')
    need('if (!DiagReport.noteOk(text) || running[0] != null) return;' in start, 'dialog: start checks the note again')
    thread = start[start.index('new Thread(() -> {'):start.index('}, "s2a-diag-report")')] if 'new Thread(() -> {' in start and '}, "s2a-diag-report")' in start else ''
    need('DiagnosticExport.run(app, text)' in thread and 'DiagReport.send(zip, client, handle)' in thread,
         'dialog: packing and upload run on the background thread')
    need('DiagReport.send(' not in start.replace(thread, '') and 'DiagnosticExport.run(' not in start.replace(thread, ''),
         'dialog: no network or packing on the main thread')
    need('activity.runOnUiThread(() -> {' in thread, 'dialog: results go back to the main thread')
    logs = re.findall(r'Log\.[iwe]\([^;]*;', d)
    need(logs and all('text.length()' in line or ('text' not in re.sub(r'"[^"]*"', '', line) and 'getText' not in line) for line in logs),
         'dialog: the log carries the note length, never its text')
    need(re.search(r'setOnDismissListener\(d -> \{ if \(running\[0\] != null\) running\[0\]\.cancel\(\); \}\)', show) is not None,
         'dialog: closing the page cancels the upload')
    need('exportButton.setOnClickListener(v -> { dialog.dismiss(); export.run(); });' in show
         and 'saveButton.setOnClickListener(v -> { dialog.dismiss(); save.run(); });' in show,
         'dialog: export / save stay on the page as the fallback')
    need('DiagReport.issueUrl(code, version)' in d and 'Intent.ACTION_VIEW' in d, 'dialog: Post on GitHub opens the prefilled issue form')
    need('ClipData.newPlainText("S2Arm", code)' in d, 'dialog: Copy code puts the code on the clipboard')
    need(re.search(r'https?://', d) is None, 'dialog: no address of its own (only DiagReport talks to the service)')
    need(re.search(r'getString\(R\.string\.\w+, (failure|o\.detail)\)', d) is None and 'R.string.report_fail_network)' in d,
         'dialog: no raw exception text on screen (log only)')
    fail = body(d, 'static String failText(Activity activity, DiagReport.Outcome o)')
    need(not re.search(r'o\.(error|status|message)', fail) and 'R.string.report_fail_rejected)' in fail and 'R.string.report_fail_server)' in fail,
         'dialog: rejected / server error show no error code, HTTP status or server text (log only)')
    for lang, table in (('en', en_all), ('zh', zh_all)):
        for key in ('report_fail_rejected', 'report_fail_server', 'report_fail_network'):
            need(key in table and '%' not in table[key], f'strings: {lang} {key} is a player sentence without a code slot')

    # 协议常量对 iOS
    r, h, m = src['report'], src['ios_upload'], src['ios_diag']
    ios_url = re.search(r'URLWithString:@"(https://[^"]+/v1/upload)"', m)
    need(ios_url is not None and f'static final String ENDPOINT = "{ios_url.group(1)}";' in r, 'report: endpoint = ios/diag.m post_zip')
    for java, define in (('ISSUE_NEW', 'S2A_DIAG_ISSUE_NEW'), ('ISSUE_TEMPLATE', 'S2A_DIAG_ISSUE_TEMPLATE'),
                         ('ISSUE_TITLE', 'S2A_DIAG_ISSUE_TITLE'), ('REPO', 'S2A_DIAG_REPO')):
        v = re.search(r'#define ' + define + r' "([^"]*)"', h)
        need(v is not None and f'static final String {java} = "{v.group(1)}";' in r, f'report: {java} = ios/diag_upload.h {define}')
    total = re.search(r'#define DIAG_UPLOAD_TOTAL_S ([0-9.]+)', m)
    need(total is not None and f'static final long TOTAL_MS = {int(float(total.group(1)) * 1000):_};' in r, 'report: total limit = DIAG_UPLOAD_TOTAL_S')
    need('2 * NSEC_PER_SEC' in m and 'static final long RETRY_WAIT_MS = 2_000;' in r, 'report: retry wait = iOS 2 s')
    for header in ('"Content-Type", "application/zip"', '"X-S2Arm-Client", client', '"User-Agent", "S2Arm/" + client'):
        need(f'c.setRequestProperty({header});' in r, f'report: header {header}')
    need('c.setRequestMethod("POST");' in r, 'report: POST')
    need('DiagnosticBundleWriter.MAX_ZIP_BYTES, note,' in src['export'], 'export: the note goes into the bundle')   # 之后是手机出包日志参数

    # 文案
    en, zh = android_strings(src['en']), android_strings(src['zh'])
    used = set(re.findall(r'R\.string\.(report_[a-z_]+)', d + lib))
    for key in sorted(used):
        need(key in en and key in zh, f'strings: {key} in both values and values-zh')
    for key, ios_key in SAME_AS_IOS.items():
        need(en.get(key) == ios_string(src['ios_en'], ios_key), f'strings: en {key} = iOS {ios_key}')
        need(zh.get(key) == ios_string(src['ios_zh'], ios_key), f'strings: zh {key} = iOS {ios_key}')

    need('<uses-permission android:name="android.permission.INTERNET" />' in src['manifest'], 'manifest: INTERNET')
    return bad


def sources():
    return {k: p.read_text(encoding='utf-8') for k, p in FILES.items()}


DIAG = ANDROID / 'tests/diagnostics'
COMPILE = ['DiagnosticBundlePolicy', 'DiagnosticRedactor', 'DiagnosticBundleWriter', 'DiagnosticExits', 'Json', 'DiagReport']


class ReportDialogTest(unittest.TestCase):
    def test_wiring(self):
        self.assertEqual(problems(sources()), [])

    def test_negative_controls(self):
        print('【负对照开始】', flush=True)   # 变异按设计红的输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(lambda: print('【负对照结束】', flush=True))
        cases = [
            ('library', 'exportButton.setText(R.string.report_problem);', 'exportButton.setText(R.string.export_diagnostics);',
             'library: the More panel entry is Report a Problem'),
            ('library', 'ReportDialog.show(this, () -> exportDiagnostics(exportButton, false), () -> exportDiagnostics(exportButton, true))',
             'exportDiagnostics(exportButton, false)', 'library: the entry opens ReportDialog with the existing export / save paths'),
            ('library', '        appSection.addView(exportButton);\n',
             '        appSection.addView(exportButton);\n        Button saveButton = new Button(this); saveButton.setText(R.string.save_diagnostics);\n'
             '        appSection.addView(saveButton);\n', 'library: no separate Save diagnostics button in the panel'),
            ('library', 'appSection.addView(exportButton);', 'gameSection.addView(exportButton);', 'library: Report a Problem sits in the App settings section'),
            ('dialog', 'case REJECTED: return activity.getString(R.string.report_fail_rejected);',
             'case REJECTED: return activity.getString(R.string.report_fail_rejected, o.error);',
             'dialog: rejected / server error show no error code'),
            ('dialog', 'default: return activity.getString(R.string.report_fail_server);',
             'default: return activity.getString(R.string.report_fail_server, o.status);', 'dialog: rejected / server error show no error code'),
            ('library', 'noticeReport.setOnClickListener(v -> { hideNotice(); exportButton.performClick(); });',
             'noticeReport.setOnClickListener(v -> { hideNotice(); exportDiagnostics(exportButton, false); });',
             'library: the last-session notice has one Report a Problem button'),
            ('zh', '上一局异常结束。点「故障报修…」上传诊断，把拿到的短码发给我们，能帮我们查原因。', '上一局异常结束。导出诊断包能帮我们查原因。',
             'strings: zh last_session_abnormal points to Report a Problem'),
            ('zh', '诊断服务器暂时出了问题。', '诊断服务器出错（HTTP %1$d）。', 'strings: zh report_fail_server is a player sentence'),
            ('dialog', 'case NETWORK: return activity.getString(R.string.report_fail_network);',
             'case NETWORK: return activity.getString(R.string.report_fail_network, o.detail);', 'dialog: no raw exception text on screen'),
            ('dialog', 'upload.setEnabled(false);   // 必填', 'upload.setEnabled(true);   // 必填', 'dialog: Upload starts disabled'),
            ('dialog', 'upload.setEnabled(running[0] == null && DiagReport.noteOk(s));', 'upload.setEnabled(running[0] == null);',
             'dialog: Upload follows DiagReport.noteOk as the player types'),
            ('dialog', 'if (!DiagReport.noteOk(text) || running[0] != null) return;', 'if (running[0] != null) return;',
             'dialog: start checks the note again'),
            ('dialog', '            new Thread(() -> {\n                Path zip = packed[0];',
             '            DiagReport.send(packed[0], client, handle);\n            new Thread(() -> {\n                Path zip = packed[0];',
             'dialog: no network or packing on the main thread'),
            ('dialog', '"故障报修：开始（玩家写了说明，" + text.length() + " 字）"', '"故障报修：开始（" + text + "）"',
             'dialog: the log carries the note length, never its text'),
            ('dialog', 'dialog.setOnDismissListener(d -> { if (running[0] != null) running[0].cancel(); });', '',
             'dialog: closing the page cancels the upload'),
            ('dialog', 'saveButton.setOnClickListener(v -> { dialog.dismiss(); save.run(); });', '',
             'dialog: export / save stay on the page as the fallback'),
            ('report', 'static final String ENDPOINT = "https://diag.s2arm.com/v1/upload";',
             'static final String ENDPOINT = "https://s2arm-diag.workers.dev/v1/upload";', 'report: endpoint = ios/diag.m post_zip'),
            ('report', 'static final long TOTAL_MS = 90_000;', 'static final long TOTAL_MS = 120_000;', 'report: total limit = DIAG_UPLOAD_TOTAL_S'),
            ('report', 'c.setRequestProperty("X-S2Arm-Client", client);', '', 'report: header "X-S2Arm-Client", client'),
            ('export', 'DiagnosticBundleWriter.MAX_ZIP_BYTES, note,', 'DiagnosticBundleWriter.MAX_ZIP_BYTES, "",',
             'export: the note goes into the bundle'),
            ('zh', '<string name="report_copy">复制短码</string>', '<string name="report_copy">复制</string>', 'strings: zh report_copy = iOS diag.upload.copy'),
            ('en', '<string name="report_fallback">', '<string name="report_fallback_x">', 'strings: report_fallback in both values and values-zh'),
            ('manifest', '<uses-permission android:name="android.permission.INTERNET" />', '', 'manifest: INTERNET'),
        ]
        for key, old, new, expected in cases:
            src = sources()
            self.assertEqual(src[key].count(old), 1, (key, old))
            src[key] = src[key].replace(old, new)
            bad = problems(src)
            self.assertTrue(any(b.startswith(expected) for b in bad), (key, old, bad))
        print(f'report wiring negative controls: {len(cases)}')

    def run_report_test(self, mutate=None):
        with tempfile.TemporaryDirectory(prefix='s2a-diag-report-') as temporary:
            base = Path(temporary)
            srcs = []
            for name in COMPILE:
                path = JAVA / f'{name}.java'
                if mutate and name == 'DiagReport':
                    text = path.read_text(encoding='utf-8')
                    for old, new in (mutate if isinstance(mutate, list) else [mutate]):   # 一条负对照可同时改几处（同一保证由几道机制共同提供时）
                        self.assertEqual(text.count(old), 1, old)
                        text = text.replace(old, new)
                    path = base / 'DiagReport.java'
                    path.write_text(text, encoding='utf-8')
                srcs.append(str(path))
            compiled = subprocess.run(['javac', '-encoding', 'UTF-8', '-d', str(base / 'classes'), *srcs, str(DIAG / 'DiagReportTest.java')],
                                      capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            return subprocess.run(['java', '-ea', '-cp', str(base / 'classes'), 'org.s2arm.android.DiagReportTest', str(base / 'r.zip')],
                                  capture_output=True, text=True, timeout=180)

    @unittest.skipIf(shutil.which('javac') is None, 'no JDK')
    def test_behaviour_negative_controls(self):
        print('【负对照开始】', flush=True)   # 变异按设计红的输出不进门禁红步摘要（tools/test_wired_lint.py 负对照标记）
        self.addCleanup(lambda: print('【负对照结束】', flush=True))
        cases = [
            ('Pattern.compile("D-[23456789ABCDEFGHJKMNPQRSTVWXYZ]{4}")', 'Pattern.compile("D-[0-9A-Z]{4}")', '短码不合格：D-7K3O'),
            ('return note != null && !note.toString().strip().isEmpty();', 'return true;', '必填：空串'),
            ('return note != null && !note.toString().strip().isEmpty();', 'return note != null && note.length() > 0;', '必填：只有空白'),
            ('if (attempt == 0 && (netError || status >= 500)) return Verdict.RETRY;', '', '5xx 后重试成功'),
            ('if (attempt == 0 && (netError || status >= 500)) return Verdict.RETRY;',
             'if (attempt == 0 && (netError || status >= 429)) return Verdict.RETRY;', '429 不重试'),
            # 总时限由两道机制一起保证（DiagReport.java 注释）：读回应的循环里查截止时刻、看门线程到点断开连接。只去掉一道，另一道常常照样截住，
            #   去不去得住取决于看门线程的断开有没有及时打断阻塞的读（12-12 门禁 d4af8c9f 变异没红、复跑红），所以两道一起去掉：滴灌读满 9 秒、回的不是 JSON
            ([('if (System.nanoTime() >= deadline) { r.timedOut = true; throw new IOException("total time limit"); }\n        }', '}'),
              ('                    r.timedOut = true;\n                    conn.disconnect();\n', '')],
             '总时限：回应滴灌'),
            ('                : r.status == 400 || r.status == 413 ? Kind.REJECTED\n', '', '413 被拒带原因'),
        ]
        for case in cases:
            mutate, expected = (case[0], case[1]) if len(case) == 2 else ((case[0], case[1]), case[2])
            result = self.run_report_test(mutate)
            self.assertNotEqual(result.returncode, 0, (mutate, result.stdout))
            self.assertIn('【红】' + expected, result.stderr, (mutate, result.stderr))
        print(f'report behaviour negative controls: {len(cases)}')


if __name__ == '__main__':
    unittest.main()
