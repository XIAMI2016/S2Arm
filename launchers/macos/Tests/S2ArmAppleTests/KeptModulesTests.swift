// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
import Foundation
import AppKit
import XCTest
@testable import NX2AppleUI
import S2ArmAppleAdapter

// 手机上宿主留下的代码模块（#8be819）与壳旧了（启动器升级）：2 分钟循环（S2ArmLauncherModel.keptModulesTick）只发现、重读游戏库亮「更新 iPhone」，
//   不发起装机（11-16 维护者：「改成更稳妥的手动更新吧，启动器和移动端都是」）——手机在线、有更新、没在玩、循环跑多轮，一次都不装
@MainActor final class KeptModulesTests: XCTestCase {
    func testTickNeverInstallsOnlyRefreshes() async throws {
        _ = NSApplication.shared
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-kept-" + UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: root.appendingPathComponent("Engine/pack/jobs"), withIntermediateDirectories: true)
        try Data().write(to: root.appendingPathComponent("Engine/pack/jobs/main.py"))
        let runner = KeptRunner()
        let model = S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(
            privateRoot: root, resources: root, library: root.appendingPathComponent("lib").path, libraryId: "fixture"), runner: runner))
        runner.kept = []
        let none = await model.keptModulesTick()
        XCTAssertFalse(none, "没有要补的款：不发起")
        runner.kept = ["0100C9C00E25C000"]; runner.running = true
        let playing = await model.keptModulesTick()
        XCTAssertFalse(playing, "手机上 S2Arm 正在跑：不推（装 App 会杀掉这局）")
        XCTAssertEqual(runner.updates.count, 0)
        runner.running = false
        runner.shellUpdate = true
        for round in 0..<5 {   // 手机在线、有没补进的款也壳旧了、没在玩：跑多轮
            let started = await model.keptModulesTick()
            for _ in 0..<30 where model.busy { try? await Task.sleep(for: .milliseconds(10)) }
            XCTAssertFalse(started, "第 \(round + 1) 轮：只发现、不发起装机")
        }
        try await drainMainQueue()   // 排空之后还没发，才是真没发
        XCTAssertNotEqual(model.phoneSession?.kind, .installUpdate, "模型也没起装机")
        XCTAssertEqual(runner.updates.count, 0, "循环跑多轮也不发 installUpdate（玩家点了才装）")
        XCTAssertGreaterThan(runner.catalogs, 0, "发现有要更新的：重读游戏库，顶栏按 phoneUpdates 亮「更新 iPhone」")
    }

    // 启动器升级后手机壳旧了（shellUpdate）：开关开 / 关、在玩 / 没在玩，循环都不发起装机（手动更新，11-16）；没碰过开关缺省开（控制壳版本更新提示）
    func testShellUpdateNeverAutoInstalls() async throws {
        _ = NSApplication.shared
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-shell-" + UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: root.appendingPathComponent("Engine/pack/jobs"), withIntermediateDirectories: true)
        try Data().write(to: root.appendingPathComponent("Engine/pack/jobs/main.py"))
        let runner = KeptRunner(); runner.kept = []; runner.shellUpdate = true
        let model = S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(
            privateRoot: root, resources: root, library: root.appendingPathComponent("lib").path, libraryId: "fixture"), runner: runner))
        let key = S2ArmLauncherModel.autoUpdatePhoneOffKey, before = UserDefaults.standard.object(forKey: key)
        defer { UserDefaults.standard.set(before, forKey: key) }
        S2ArmLauncherModel.setAutoUpdatePhone(false)
        let off = await model.keptModulesTick()
        XCTAssertFalse(off, "开关关：壳旧了也不自动更新")
        S2ArmLauncherModel.setAutoUpdatePhone(true); runner.running = true
        let playing = await model.keptModulesTick()
        XCTAssertFalse(playing, "正在玩：不更新")
        runner.running = false
        for _ in 0..<3 {
            let started = await model.keptModulesTick()
            XCTAssertFalse(started, "开关开、没在玩、壳旧了：也只提示、不装")
        }
        try await drainMainQueue()
        XCTAssertNotEqual(model.phoneSession?.kind, .installUpdate, "模型也没起装机")
        XCTAssertEqual(runner.updates.count, 0)
        XCTAssertTrue(S2ArmLauncherModel.autoUpdatePhoneOn(UserDefaults(suiteName: "s2arm-fresh-" + UUID().uuidString)!), "没碰过开关：缺省开")
    }

    // 启动器打开后第一次读库失败（首次使用还没选游戏库 / 外置游戏库没挂上），之后读成功：后台循环在第一次读成功时开（11-16 Mac 整链：原先跟 startup 那一次绑死，
    //   第一次失败就整次不开，手机上留了代码模块也一直不亮「更新 iPhone」）
    func testLibraryFolderGoneStaysSelectedGreyedAndComesBack() async throws {
        // 11-28 维护者：游戏库目录不在时不清空选中的库（取代 #1412 的「忘掉、回欢迎页」）——保留选中、上次的列表逐款置灰、顶上说清找不到哪个文件夹；
        //   文件夹回来后自动重读恢复。期望按这条规则手写
        _ = NSApplication.shared
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-gone-" + UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: root.appendingPathComponent("Engine/pack/jobs"), withIntermediateDirectories: true)
        try Data().write(to: root.appendingPathComponent("Engine/pack/jobs/main.py"))
        let library = root.appendingPathComponent("lib"), moved = root.appendingPathComponent("lib-moved")
        try FileManager.default.createDirectory(at: library, withIntermediateDirectories: true)
        try Data(#"{"id":"fixture"}"#.utf8).write(to: library.appendingPathComponent(".s2arm-library.json"))
        let runner = KeptRunner()
        runner.catalog = ["games": [["id": "0100A", "name": "Alpha", "ready": true, "missing": []] as [String: Any],
                                    ["id": "0100B", "name": "Beta", "ready": true, "missing": []] as [String: Any]]]
        let model = S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(
            privateRoot: root, resources: root, library: library.path, libraryId: "fixture"), runner: runner))
        model.refresh()
        for _ in 0..<300 where !model.libraryLoaded || model.loading { try? await Task.sleep(for: .milliseconds(10)) }
        XCTAssertEqual(model.games.map(\.id), ["0100A", "0100B"])
        model.selectedID = "0100B"
        // 文件夹不在（挪走）：作业层读不了
        try FileManager.default.moveItem(at: library, to: moved)
        runner.catalogFails = true
        model.refresh()
        for _ in 0..<300 where model.loading || model.libraryError == nil { try? await Task.sleep(for: .milliseconds(10)) }
        XCTAssertTrue(model.libraryError?.contains("游戏库文件夹找不到了") == true, model.libraryError ?? "")
        XCTAssertEqual(model.provider.client.environment.library, library.path, "不清空选中的库")
        XCTAssertEqual(model.selectedID, "0100B", "选中的那款不变")
        XCTAssertEqual(model.games.map(\.id), ["0100A", "0100B"], "上次的列表不消失")
        XCTAssertEqual(Set(model.games.map(\.location.state)), ["offline"], "逐款置灰（未连接）")
        XCTAssertTrue(model.showingSnapshot); XCTAssertFalse(model.showsWelcome, "不回欢迎页")
        XCTAssertNotNil(model.staleLibraryError, "顶上横幅说原因")
        // 放回原处：不用手动刷新，自己重读恢复
        try FileManager.default.moveItem(at: moved, to: library)
        runner.catalogFails = false
        let before = runner.catalogs
        for _ in 0..<1000 where runner.catalogs == before || model.loading || model.libraryError != nil { try? await Task.sleep(for: .milliseconds(10)) }
        XCTAssertGreaterThan(runner.catalogs, before, "文件夹回来后自己重读了")
        XCTAssertNil(model.libraryError)
        XCTAssertEqual(Set(model.games.map(\.location.state)), ["none"], "恢复成可用")
        XCTAssertEqual(model.selectedID, "0100B")
    }

    func testLibraryFolderGoneGreysEvenWithoutSnapshot() async throws {
        // 11-30 0.6.12 候选复跑：挪走库文件夹后横幅在、款没置灰——上次的快照用不上（这里：库号为空，快照存下时就是空库号，lastKnownGames 给 nil）。
        //   期望（手写）：快照拿不到也逐款标「未连接」，路径填当前库、清掉款文件夹；列表、选中、选中的库都不变
        _ = NSApplication.shared
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-gone-" + UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: root.appendingPathComponent("Engine/pack/jobs"), withIntermediateDirectories: true)
        try Data().write(to: root.appendingPathComponent("Engine/pack/jobs/main.py"))
        let library = root.appendingPathComponent("lib"), moved = root.appendingPathComponent("lib-moved")
        try FileManager.default.createDirectory(at: library, withIntermediateDirectories: true)
        let runner = KeptRunner()
        runner.catalog = ["games": [["id": "0100A", "name": "Alpha", "ready": true, "missing": [],
                                     "location": ["state": "ok", "path": library.path, "folder": library.path + "/games/Alpha"]] as [String: Any],
                                    ["id": "0100B", "name": "Beta", "ready": true, "missing": []] as [String: Any]]]
        let model = S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(
            privateRoot: root, resources: root, library: library.path, libraryId: ""), runner: runner))
        model.refresh()
        for _ in 0..<300 where !model.libraryLoaded || model.loading { try? await Task.sleep(for: .milliseconds(10)) }
        XCTAssertEqual(model.games.map(\.id), ["0100A", "0100B"])
        XCTAssertNil(model.provider.library.lastKnownGames(), "前提：库号为空时快照用不上")
        model.selectedID = "0100B"
        try FileManager.default.moveItem(at: library, to: moved)
        runner.catalogFails = true
        model.refresh()
        for _ in 0..<300 where model.loading || !model.libraryOffline { try? await Task.sleep(for: .milliseconds(10)) }
        XCTAssertTrue(model.libraryOffline, "横幅在")
        XCTAssertEqual(model.games.map(\.id), ["0100A", "0100B"], "列表不消失")
        XCTAssertEqual(model.games.map(\.location.state), ["offline", "offline"], "快照拿不到也逐款置灰（未连接）")
        XCTAssertEqual(model.games.map(\.location.path), [library.path, library.path])
        XCTAssertNil(model.games[0].location.file("game.json"), "离线时不给款文件夹里的文件")
        XCTAssertEqual(model.selectedID, "0100B"); XCTAssertEqual(model.provider.client.environment.library, library.path)
    }

    func testOfflineLibraryChooseAnotherFolderLoadsTheNewOne() async throws {
        // 11-28 维护者定：离线横幅「换一个文件夹」直接走选库（同设置里「选择游戏库」）：选了新库就照常读新库，旧库的列表不再显示，也不再等旧库回来
        _ = NSApplication.shared
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-gone-" + UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: root.appendingPathComponent("Engine/pack/jobs"), withIntermediateDirectories: true)
        try Data().write(to: root.appendingPathComponent("Engine/pack/jobs/main.py"))
        let library = root.appendingPathComponent("lib"), other = root.appendingPathComponent("other")
        for d in [library, other] { try FileManager.default.createDirectory(at: d, withIntermediateDirectories: true) }
        try Data(#"{"id":"fixture"}"#.utf8).write(to: library.appendingPathComponent(".s2arm-library.json"))
        let runner = KeptRunner()
        runner.catalog = ["games": [["id": "0100A", "name": "Alpha", "ready": true, "missing": []] as [String: Any]]]
        let model = S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(
            privateRoot: root, resources: root, library: library.path, libraryId: "fixture"), runner: runner))
        model.refresh()
        for _ in 0..<300 where !model.libraryLoaded || model.loading { try? await Task.sleep(for: .milliseconds(10)) }
        try FileManager.default.removeItem(at: library)   // 旧库没了（被删）
        runner.catalogFails = true
        model.refresh()
        for _ in 0..<300 where model.loading || !model.libraryOffline { try? await Task.sleep(for: .milliseconds(10)) }
        XCTAssertTrue(model.libraryOffline, "离线：横幅上出「换一个文件夹」")
        XCTAssertEqual(model.games.map(\.location.state), ["offline"])
        // 点「换一个文件夹」选了 other（选库面板交出的就是这个文件夹）
        runner.catalogFails = false
        runner.catalog = ["games": [["id": "0200C", "name": "Gamma", "ready": true, "missing": []] as [String: Any]]]
        model.changeLibrary(to: other)
        for _ in 0..<1000 where model.provider.client.environment.library != other.path || model.loading || model.games.map(\.id) != ["0200C"] {
            try? await Task.sleep(for: .milliseconds(10))
        }
        XCTAssertEqual(model.provider.client.environment.library, other.path, "换成了新库")
        XCTAssertEqual(model.games.map(\.id), ["0200C"], "照常读新库，旧库的列表不再显示")
        XCTAssertEqual(model.games.map(\.location.state), ["none"])
        XCTAssertFalse(model.libraryOffline); XCTAssertNil(model.libraryError)
    }

    // 11-17：游戏库文件夹里是另一个游戏库（作业层 library_id_mismatch）：不当「没有游戏库」忘掉，弹换库确认，确认对象就是这个文件夹、
    //   码照传（标题按码取「这里是另一个游戏库」），上次的列表留着；玩家点「仍然继续」才重走选库
    func testOtherLibraryInPlaceAsksToUseIt() async throws {
        _ = NSApplication.shared
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-otherlib-" + UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: root.appendingPathComponent("Engine/pack/jobs"), withIntermediateDirectories: true)
        try Data().write(to: root.appendingPathComponent("Engine/pack/jobs/main.py"))
        try FileManager.default.createDirectory(at: root.appendingPathComponent("lib"), withIntermediateDirectories: true)
        let runner = KeptRunner(); runner.catalogFails = true; runner.catalogFailCode = "library_id_mismatch"; runner.catalog = ["games": [[String: Any]]()]
        let model = S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(
            privateRoot: root, resources: root, library: root.appendingPathComponent("lib").path, libraryId: "fixture"), runner: runner))
        model.refresh()
        for _ in 0..<300 where !model.libraryLoaded || model.loading { try? await Task.sleep(for: .milliseconds(10)) }
        XCTAssertEqual(model.libraryConfirm?.code, "library_id_mismatch")
        XCTAssertEqual(model.libraryConfirm?.url.standardizedFileURL.path, root.appendingPathComponent("lib").standardizedFileURL.path)
        XCTAssertEqual(model.libraryConfirm?.move, false)
        XCTAssertEqual(model.provider.client.environment.library, root.appendingPathComponent("lib").path, "没忘掉这个库")
    }

    func testStartupLoopsStartOnFirstSuccessfulLoad() async throws {
        _ = NSApplication.shared
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-loops-" + UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: root.appendingPathComponent("Engine/pack/jobs"), withIntermediateDirectories: true)
        try Data().write(to: root.appendingPathComponent("Engine/pack/jobs/main.py"))
        try FileManager.default.createDirectory(at: root.appendingPathComponent("lib"), withIntermediateDirectories: true)   // 游戏库文件夹在、第一次读失败（文件夹没了是 #1412 那条路）
        let runner = KeptRunner(); runner.catalogFails = true; runner.catalog = ["games": [[String: Any]]()]
        let model = S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(
            privateRoot: root, resources: root, library: root.appendingPathComponent("lib").path, libraryId: "fixture"), runner: runner))
        model.refresh()
        for _ in 0..<300 where !model.libraryLoaded { try? await Task.sleep(for: .milliseconds(10)) }
        XCTAssertTrue(model.libraryLoaded); XCTAssertFalse(model.startupLoopsStarted, "第一次读库失败：循环还不开")
        XCTAssertFalse(model.keptLoopStarted)
        runner.catalogFails = false
        model.refresh()
        for _ in 0..<300 where !model.startupLoopsStarted { try? await Task.sleep(for: .milliseconds(10)) }
        XCTAssertTrue(model.startupLoopsStarted, "之后第一次读成功：开")
        XCTAssertTrue(model.keptLoopStarted, "自动拉回循环开了")
        let catalogs = runner.catalogs
        model.refresh()
        for _ in 0..<300 where runner.catalogs == catalogs { try? await Task.sleep(for: .milliseconds(10)) }
        XCTAssertTrue(model.keptLoopStarted, "再读成功：不重复开（keptModulesLoop 自带只开一次）")
    }

    func testPhoneUpdateBannerShowsOnlyActiveUpdateProgress() {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("s2arm-progress-" + UUID().uuidString)
        let model = S2ArmLauncherModel(client: JobClient(environment: JobEnvironment(privateRoot: root, resources: root)))
        XCTAssertNil(model.phoneUpdatePercent)
        model.phoneSession = JobSession(kind: .install, gameID: nil, name: "推送游戏")
        XCTAssertNil(model.phoneUpdatePercent)
        model.phoneSession = JobSession(kind: .installUpdate, gameID: nil, name: "更新 S2Arm")
        XCTAssertEqual(model.phoneUpdatePercent, 0)
        model.selfSigning = true
        XCTAssertNil(model.phoneUpdatePercent)
        model.selfSigning = false
        model.shellFirstInstall = true
        XCTAssertNil(model.phoneUpdatePercent)
        model.shellFirstInstall = false
        model.phoneSession?.phase = .finished(.completed)
        XCTAssertNil(model.phoneUpdatePercent)
    }
}

private final class KeptRunner: JobProcessRunner {
    final class Handle: JobProcessHandle { func terminate() {} }
    var updates: [[String: Any]] = []
    var kept: [String] = []
    var running = false
    var shellUpdate = false
    var catalog: [String: Any] = [:]
    var catalogs = 0
    var catalogFails = false
    /// 读库失败时带的失败码（作业层 diagnostics[0].code）；nil 不带
    var catalogFailCode: String?
    func start(executable: URL, arguments: [String], environment: [String: String],
               onLine: @escaping (Data) -> Void, onStderr: @escaping (Data) -> Void,
               onExit: @escaping (Int32) -> Void) throws -> JobProcessHandle {
        objc_sync_enter(self); defer { objc_sync_exit(self) }   // 作业客户端在并发线程池里同时调 start：替身状态串行改（无锁并发追加数组会 SIGSEGV 带崩整个测试进程）
        var taskId = "", op = ""
        if let last = arguments.last, last.hasSuffix(".json"), let data = try? Data(contentsOf: URL(fileURLWithPath: last)),
           let request = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] {
            taskId = request["taskId"] as? String ?? ""; op = request["operation"] as? String ?? ""
            if op == "installUpdate" { updates.append(request) }
            if op == "catalog" { catalogs += 1 }
        }
        let result: [String: Any] = op == "phoneKeptPull" ? ["device": "00008160-FIXTURE", "new": kept.count, "kept": kept, "shellUpdate": shellUpdate, "stale": [String](), "running": running]
            : op == "catalog" ? catalog : [:]
        let failed = op == "catalog" && catalogFails
        var event: [String: Any] = ["schema": 1, "taskId": taskId, "type": "result", "state": failed ? "failed" : "succeeded", "result": result, "message": failed ? "fixture" : ""]
        if failed, op == "catalog", let code = catalogFailCode { event["diagnostics"] = [["code": code, "message": "fixture"]] }
        DispatchQueue.main.async { onLine(try! JSONSerialization.data(withJSONObject: event)); onExit(0) }
        return Handle()
    }
}
