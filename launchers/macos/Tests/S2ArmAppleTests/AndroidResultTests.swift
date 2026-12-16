// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
import AppKit
import SwiftUI
import XCTest
import TestPixels
@testable import NX2AppleUI
@testable import S2ArmAppleAdapter

/// 安卓出包结果页（成功页、推到手机失败页）：选法单测 + 作业事件解析 + 离屏出图。期望值按作业层接口约定手写（成功结果 {s2arm, img, folder,
/// outputBytes, installedSerial}、android_install_failed 的 facts {reason, serial, s2arm, img, folder}），不跑被测实现推导。出图纯离屏、不开窗口（NSHostingView 不进窗口直接画进位图）；
/// S2A_ANDROID_SHOT=<目录> 时存 PNG 看样子，不给也照跑
@MainActor final class AndroidResultTests: XCTestCase {
    let gid = "0100A"

    // ---- 选法 ----

    func testPrimaryActionAndSubtitleBranchOnAndroid() {
        XCTAssertEqual(ExportSessionView.primaryAction(.android), .revealAndroidFiles, "安卓主按钮是「在访达中显示」两个文件所在文件夹，不是开始游戏 / 导出…")
        XCTAssertEqual(ExportSessionView.primaryAction(.mac), .play)
        XCTAssertEqual(ExportSessionView.primaryAction(.ios), .exportIOS)
        XCTAssertEqual(ExportSessionView.primaryAction(.tvos), .installAppleTV)
        XCTAssertNil(ExportSessionView.subtitleID([.android]), "只有安卓成了：副标题按安卓写（不落进 Mac「开玩」）")
        XCTAssertEqual(ExportSessionView.subtitleID([.mac]), "done.mac")
        XCTAssertEqual(ExportSessionView.subtitleID([.mac, .android]), "done.mac")
        XCTAssertEqual(ExportSessionView.subtitleID([.ios, .android]), "done.ios")
        XCTAssertEqual(ExportSessionView.reportOperation(.android), "android")
        XCTAssertEqual(ExportSessionView.reportOperation(.mac), "build")
        XCTAssertEqual(ExportSessionView.reportOperation(.ios), "ipa")
    }

    func testAndroidSubtitle() {
        XCTAssertEqual(AndroidResult.subtitle(installedSerial: "10AF4N00TA002NC"), "done.android.pushed", "推到手机了")
        XCTAssertEqual(AndroidResult.subtitle(installedSerial: nil), "done.android.built", "只出两个文件没推")
        XCTAssertEqual(AndroidResult.subtitle(installedSerial: ""), "done.android.built")
    }

    func testFilesAndFolder() {
        XCTAssertTrue(AndroidResult.fileNames(s2arm: "/lib/Android/0100A/Alpha.s2arm", img: "/lib/Android/0100A/Alpha.img")! == ("Alpha.s2arm", "Alpha.img"))
        XCTAssertNil(AndroidResult.fileNames(s2arm: "/lib/Android/0100A/Alpha.s2arm", img: nil), "缺 .img 不写半句")
        XCTAssertNil(AndroidResult.fileNames(s2arm: "", img: "/x/Alpha.img"))
        XCTAssertEqual(AndroidResult.folder(folder: "/lib/Android/0100A", s2arm: "/elsewhere/Alpha.s2arm"), "/lib/Android/0100A", "folder 优先")
        XCTAssertEqual(AndroidResult.folder(folder: nil, s2arm: "/lib/Android/0100A/Alpha.s2arm"), "/lib/Android/0100A", "没 folder 取 s2arm 所在目录")
        XCTAssertEqual(AndroidResult.folder(folder: "", s2arm: "/lib/Android/0100A/Alpha.s2arm"), "/lib/Android/0100A")
        XCTAssertNil(AndroidResult.folder(folder: nil, s2arm: nil))
    }

    func testPushFailureReasonKeys() {
        for r in ["unauthorized", "offline", "storage", "app_missing", "stalled", "other"] {
            XCTAssertEqual(AndroidResult.reasonKey(r), "fail.android.reason." + r)
        }
        for gone in ["rejected", "signature", "bogus"] {   // adb install 才有的两种已删：落 other
            XCTAssertEqual(AndroidResult.reasonKey(gone), "fail.android.reason.other", gone)
        }
        XCTAssertEqual(AndroidResult.reasonKey(nil), "fail.android.reason.other", "作业层没给 facts：按 other")
        XCTAssertEqual(AndroidResult.pushFailedCode, "android_install_failed", "码名不变")
        // 每个键在共享表里都有中英文（不是回退成键名）；旧的 rejected / signature 已从共享表删掉
        for r in AndroidResult.reasons {
            for lang in ["zh-Hans", "en"] {
                let t = BackendText.launcherText("export." + AndroidResult.reasonKey(r), language: lang)
                XCTAssertFalse(t.isEmpty || t.contains("export.fail"), "\(r)/\(lang): \(t)")
            }
        }
        XCTAssertEqual(BackendText.launcherText("export.fail.android.reason.app_missing", language: "zh-Hans"),
                       "手机上还没装通用 S2Arm App。点「打开下载页」，在手机上装一次 S2Arm-Android 安装包（.apk），装好后再点「重新推到手机」。")
        XCTAssertEqual(AndroidResult.downloadPage.absoluteString, "https://github.com/jhaizhou-ops/S2Arm/releases")
    }

    func testAppleTVRowsHiddenWhenOnlyAndroid() {
        XCTAssertFalse(ExportView.showsAppleTVRows(targets: [.android], appleTvReady: true), "只勾安卓：不出 Apple TV 设备行和 Xcode 团队行")
        XCTAssertFalse(ExportView.showsAppleTVRows(targets: [.android], appleTvReady: false))
        XCTAssertTrue(ExportView.showsAppleTVRows(targets: [.android, .tvos], appleTvReady: false), "勾了 Apple TV 照出")
        XCTAssertTrue(ExportView.showsAppleTVRows(targets: [.ios], appleTvReady: true), "出过 Apple TV 包：右上角「装到 Apple TV」用这两行，照出")
        XCTAssertTrue(ExportView.showsAppleTVRows(targets: [], appleTvReady: true))
        XCTAssertFalse(ExportView.showsAppleTVRows(targets: [.ios], appleTvReady: false))
    }

    // ---- 作业事件 → 结局（s2arm / img / folder / installedSerial / outputBytes；推到手机失败的 facts） ----

    func testExportEventsCarryAndroidFields() async throws {
        let ok = try await runAndroid(fail: false)
        XCTAssertEqual(ok.state, .completed)
        XCTAssertEqual(ok.s2arm, "/lib/Android/0100A/Alpha.s2arm")
        XCTAssertEqual(ok.img, "/lib/Android/0100A/Alpha.img")
        XCTAssertEqual(ok.folder, "/lib/Android/0100A")
        XCTAssertEqual(ok.installedSerial, "10AF4N00TA002NC")
        XCTAssertEqual(ok.appBytes, 5_368_709_120, "大小格读 outputBytes")
        let failed = try await runAndroid(fail: true)
        XCTAssertEqual(failed.code, AndroidResult.pushFailedCode)
        XCTAssertEqual(failed.installReason, "app_missing")
        XCTAssertEqual(failed.installSerial, "10AF4N00TA002NC")
        XCTAssertEqual(failed.s2arm, "/lib/Android/0100A/Alpha.s2arm", "facts.s2arm 读进结局")
        XCTAssertEqual(failed.img, "/lib/Android/0100A/Alpha.img")
        XCTAssertEqual(failed.folder, "/lib/Android/0100A")
    }

    // ---- 安卓卡开关不绑 adb 探测（12-04 走查 P1：探测失败曾把安卓卡锁成「即将推出」，可出两个文件用不到 adb） ----

    private func probe(_ devices: [String: Any]?) async throws -> S2ArmLauncherModel {
        _ = NSApplication.shared
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-android-probe-" + UUID().uuidString)
        try FileManager.default.createDirectory(at: root.appendingPathComponent("Engine/pack/jobs"), withIntermediateDirectories: true)
        try Data().write(to: root.appendingPathComponent("Engine/pack/jobs/main.py"))
        addTeardownBlock { try? FileManager.default.removeItem(at: root) }
        let model = S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(
            privateRoot: root, resources: root, library: root.appendingPathComponent("lib").path, libraryId: "fixture"), runner: AndroidRunner(fail: false, devices: devices)))
        await model.refreshAndroidPhones()
        return model
    }

    func testAndroidCardNotGatedOnAdbProbe() async throws {
        let was = ExportPlatform.androidEnabled
        defer { ExportPlatform.androidEnabled = was }
        ExportPlatform.androidEnabled = true
        let failed = try await probe(nil)
        XCTAssertTrue(failed.androidEnabled, "探测作业失败：安卓卡照常开着（出两个文件用不到 adb）")
        XCTAssertTrue(ExportPlatform.android.released, "探测作业失败：安卓仍算开放平台")
        XCTAssertTrue(failed.androidPhones.isEmpty, "探测失败：手机列表清空（那一行说没连手机、可刷新）")
        let off = try await probe(["enabled": false, "adb": NSNull(), "devices": []])
        XCTAssertFalse(off.androidEnabled, "作业层明说关（S2A_ANDROID_EXPORT=0）才关")
        XCTAssertFalse(ExportPlatform.android.released)
        let on = try await probe(["enabled": true, "adb": "/x/adb", "devices": [["serial": "10AF4N00TA002NC", "state": "device", "model": "V2454A"]]])
        XCTAssertTrue(on.androidEnabled)
        XCTAssertEqual(on.androidPhones.count, 1)
        XCTAssertEqual(on.androidPhone, "10AF4N00TA002NC", "只连着一台可用的就是它")
    }

    private func runAndroid(fail: Bool) async throws -> ExportRun.Outcome {
        _ = NSApplication.shared
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-android-" + UUID().uuidString)
        try FileManager.default.createDirectory(at: root.appendingPathComponent("Engine/pack/jobs"), withIntermediateDirectories: true)
        try Data().write(to: root.appendingPathComponent("Engine/pack/jobs/main.py"))
        addTeardownBlock { try? FileManager.default.removeItem(at: root) }
        let model = S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(
            privateRoot: root, resources: root, library: root.appendingPathComponent("lib").path, libraryId: "fixture"), runner: AndroidRunner(fail: fail)))
        model.refresh()
        for _ in 0..<300 where model.games.isEmpty { try? await Task.sleep(for: .milliseconds(10)) }
        let game = try XCTUnwrap(model.games.first)
        model.runExport(QueuedExport(game: game, platforms: [.android], target: nil, spaceOverride: false, androidSerial: "10AF4N00TA002NC"))
        for _ in 0..<300 where !(model.session.map { if case .finished = $0.phase { return true }; return false } ?? false) { try? await Task.sleep(for: .milliseconds(10)) }
        return try XCTUnwrap(model.session?.export?.outcomes[.android])
    }

    // ---- 离屏出图（安卓推了 / 没推 / 推到手机失败） ----

    func model() -> S2ArmLauncherModel {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("android-shots-\(UUID().uuidString)")
        try? FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        addTeardownBlock { try? FileManager.default.removeItem(at: root) }
        return S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(privateRoot: root, resources: root, library: root.path, libraryId: "x")))
    }

    func shot<V: View>(_ view: V, _ name: String, width: CGFloat = 900, height: CGFloat = 900) throws {
        let root = view.s2aLocalized().frame(width: width, height: height, alignment: .topLeading)
            .background(Color(red: 0.07, green: 0.07, blue: 0.08)).foregroundStyle(Color.white).environment(\.colorScheme, .dark)
        let host = NSHostingView(rootView: root)
        host.frame = NSRect(x: 0, y: 0, width: width, height: height)
        host.layoutSubtreeIfNeeded()
        let rep = try XCTUnwrap(host.bitmapImageRepForCachingDisplay(in: host.bounds)); host.cacheDisplay(in: host.bounds, to: rep)
        var ink = 0; let px = try XCTUnwrap(TestPixels(rep))
        for y in stride(from: 0, to: px.height, by: 4) { for x in stride(from: 0, to: px.width, by: 4) {
            if let c = px[x, y], c.red + c.green + c.blue > 0.9 { ink += 1 } } }
        XCTAssertGreaterThan(ink, 200, "\(name)：离屏画出来是空的")
        if let dir = ProcessInfo.processInfo.environment["S2A_ANDROID_SHOT"] {
            try rep.representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: dir).appendingPathComponent("\(name).png"))
        }
    }

    func page(_ m: S2ArmLauncherModel, _ outcome: ExportRun.Outcome, language: String) -> some View {
        var run = ExportRun(platforms: [.android])
        run.outcomes[.android] = outcome
        let session = JobSession(kind: .export, gameID: gid, name: "Alpha", phase: .finished(outcome.state), export: run)
        m.session = session
        return ExportSessionView(model: m, covers: CoverCache(), session: session, run: run, install: { _ in }, freeSpace: { _ in }, uiLanguage: language)
    }

    func testShotsPushedNotPushedFailed() throws {
        let files = (s2arm: "/lib/Android/0100A/Alpha.s2arm", img: "/lib/Android/0100A/Alpha.img", folder: "/lib/Android/0100A")
        for language in ["zh-Hans", "en"] {
            try shot(page(model(), .init(state: .completed, appBytes: 5_368_709_120, seconds: 412, s2arm: files.s2arm, img: files.img, folder: files.folder,
                                         installedSerial: "10AF4N00TA002NC"), language: language),
                     "android-pushed-\(language)")
            try shot(page(model(), .init(state: .completed, appBytes: 5_368_709_120, seconds: 388, s2arm: files.s2arm, img: files.img, folder: files.folder), language: language),
                     "android-not-pushed-\(language)", height: 1000)
            try shot(page(model(), .init(state: .failed, message: "安卓包已出好，装到手机没成功。", code: AndroidResult.pushFailedCode, seconds: 401,
                                         s2arm: files.s2arm, img: files.img, folder: files.folder, installReason: "app_missing", installSerial: "10AF4N00TA002NC"), language: language),
                     "android-push-failed-\(language)", height: 1100)
        }
    }
}

/// 出包编排作业替身：只出安卓一步。成功带 s2arm / img / folder / outputBytes / installedSerial；失败时子作业终态诊断带 android_install_failed 的 facts
private final class AndroidRunner: JobProcessRunner {
    final class Handle: JobProcessHandle { func terminate() {} }
    let fail: Bool
    let devices: [String: Any]?   // androidDevices 作业回什么：nil = 作业失败（没网下不到 adb、adb devices 报错）
    init(fail: Bool, devices: [String: Any]? = nil) { self.fail = fail; self.devices = devices }

    func start(executable: URL, arguments: [String], environment: [String: String],
               onLine: @escaping (Data) -> Void, onStderr: @escaping (Data) -> Void,
               onExit: @escaping (Int32) -> Void) throws -> JobProcessHandle {
        objc_sync_enter(self); defer { objc_sync_exit(self) }
        guard let last = arguments.last, last.hasSuffix(".json"), let data = try? Data(contentsOf: URL(fileURLWithPath: last)),
              let request = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] else {
            DispatchQueue.main.async { onLine(Data("{}".utf8)); onExit(0) }
            return Handle()
        }
        let operation = request["operation"] as? String ?? "", task = request["taskId"] as? String ?? ""
        var lines: [[String: Any]] = []
        func event(_ type: String, _ extra: [String: Any]) { lines.append(["schema": 1, "taskId": task, "operation": operation, "type": type, "state": "running"].merging(extra) { $1 }) }
        if operation == "catalog" {
            lines.append(["schema": 1, "taskId": task, "type": "result", "state": "succeeded",
                          "result": ["games": [["id": "0100A", "name": "Alpha", "ready": true, "missing": []]], "keys": [:]]])
        } else if operation == "androidDevices", let devices {
            lines.append(["schema": 1, "taskId": task, "type": "result", "state": "succeeded", "result": devices])
        } else if operation == "export" {
            let step: [String: Any] = ["gameId": "0100A", "platform": "android", "task": "\(task)-1", "index": 1, "count": 1]
            event("step", ["step": step])
            if fail {
                event("child", ["step": step, "event": ["schema": 1, "taskId": "\(task)-1", "type": "result", "state": "failed", "message": "安卓包已出好，装到手机没成功。", "result": [:],
                                                         "diagnostics": [["severity": "error", "code": "android_install_failed", "summary": "安卓包已出好，装到手机没成功。",
                                                                          "facts": ["reason": "app_missing", "serial": "10AF4N00TA002NC", "s2arm": "/lib/Android/0100A/Alpha.s2arm",
                                                                                    "img": "/lib/Android/0100A/Alpha.img", "folder": "/lib/Android/0100A"]]]]])
                event("stepEnded", ["step": step, "outcome": ["state": "failed", "message": "安卓包已出好，装到手机没成功。", "code": "android_install_failed"]])
            } else {
                event("stepEnded", ["step": step, "outcome": ["state": "completed", "message": "操作完成", "outputPath": "/lib/Android/0100A",
                                                              "s2arm": "/lib/Android/0100A/Alpha.s2arm", "img": "/lib/Android/0100A/Alpha.img",
                                                              "folder": "/lib/Android/0100A", "outputBytes": 5_368_709_120, "installedSerial": "10AF4N00TA002NC"]])
            }
            lines.append(["schema": 1, "taskId": task, "type": "result", "state": "succeeded", "message": "操作完成", "result": ["summary": ["total": 1]]])
        } else {
            lines.append(["schema": 1, "taskId": task, "type": "result", "state": "failed", "message": "Fixture failure", "result": [:]])
        }
        let ok = (lines.last?["state"] as? String) == "succeeded"
        DispatchQueue.main.async {
            for (n, l) in lines.enumerated() { var e = l; e["seq"] = n + 1; onLine(try! JSONSerialization.data(withJSONObject: e)) }
            onExit(ok ? 0 : 1)
        }
        return Handle()
    }
}
