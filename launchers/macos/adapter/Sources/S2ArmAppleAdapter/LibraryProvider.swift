import Foundation

/// 一款游戏登记的一个原件（catalog 的 packages 一项）：本体 / 更新 / DLC。
public struct GamePackage: Equatable {
    /// base / update / dlc。
    public let type: String
    public let titleId: String
    public let version: Int
    /// 版本号的显示（如 1.2.0）；没有为空。
    public let display: String
    public let size: Int64
    public let sha256: String
    /// 原件形态：空 = NSP / XCI（要密钥）；nup / dump / extract / loose 不加密，不要密钥。
    public let format: String
    /// 导入时有内容哈希对不上、跳过完整性校验照常导入了（catalog packages[].integritySkipped 非空，11-17 维护者：校验不过不再拒收）
    public let integritySkipped: Bool

    public init(type: String, titleId: String = "", version: Int = 0, display: String = "", size: Int64 = 0, sha256: String = "", format: String = "", integritySkipped: Bool = false) {
        self.type = type; self.titleId = titleId; self.version = version; self.display = display; self.size = size; self.sha256 = sha256; self.format = format
        self.integritySkipped = integritySkipped
    }

    init?(catalog p: [String: Any]) {
        guard let type = p["type"] as? String else { return nil }
        self.init(type: type, titleId: p["titleId"] as? String ?? "", version: (p["version"] as? NSNumber)?.intValue ?? 0,
                  display: p["display"] as? String ?? "", size: (p["size"] as? NSNumber)?.int64Value ?? 0, sha256: p["sha256"] as? String ?? "",
                  format: p["format"] as? String ?? "", integritySkipped: !((p["integritySkipped"] as? [Any]) ?? []).isEmpty)
    }
}

/// 游戏库里的一款（catalog 作业 result.games 的一项，只取界面要的字段）。
/// 下游深度方案（pack/downstream/schemes.json）：方案、能不能选与原因、确认页文案（中英）、玩家上次的选择（nil = 没选过；"" = 仍用原版）
public struct DownstreamOffer: Equatable {
    /// 确认页文案：points = 各平台共用，targetPoints = 某个平台专属（ios / android）；界面按玩家这次勾的平台拼
    public struct Copy: Equatable {
        public let title: String; public let body: String; public let points: [String]; public let targetPoints: [String: [String]]
        public let recommend: String; public let original: String
        /// 这一次要显示的要点：共用几条 + 勾了的平台的专属几条（按 ExportPlatform 的页面顺序，同一个平台内按登记顺序）
        public func points(for platforms: [ExportPlatform]) -> [String] {
            points + ExportPlatform.allCases.filter { platforms.contains($0) }.flatMap { targetPoints[$0.rawValue] ?? [] }
        }
    }
    public let id: String
    public let name: String
    /// 方案登记了哪些平台的专属方案（ios / android）：勾了其中任何一个才弹确认页
    public let targets: [String]
    public let eligible: Bool
    public let reason: [String: String]
    public let copy: [String: Copy]
    public let choice: String?
    public init?(catalog d: [String: Any]) {
        guard let id = d["id"] as? String, let name = d["name"] as? String else { return nil }
        self.id = id; self.name = name; self.eligible = d["eligible"] as? Bool ?? false
        self.targets = d["targets"] as? [String] ?? []
        self.reason = d["reason"] as? [String: String] ?? [:]
        var copy: [String: Copy] = [:]
        for (lang, v) in d["copy"] as? [String: [String: Any]] ?? [:] {
            copy[lang] = Copy(title: v["title"] as? String ?? "", body: v["body"] as? String ?? "", points: v["points"] as? [String] ?? [],
                              targetPoints: v["targetPoints"] as? [String: [String]] ?? [:],
                              recommend: v["recommend"] as? String ?? "", original: v["original"] as? String ?? "")
        }
        self.copy = copy; self.choice = d["choice"] as? String
    }
    /// 按界面语言挑：先按原样（zh-Hant 与 l10n 目录名一致）、再退到两字母（zh-Hans → zh）、最后退回中文
    public func text(_ language: String) -> Copy? {
        copy[language] ?? copy[String(language.prefix(2))] ?? copy["zh"]
    }
    public func why(_ language: String) -> String {
        reason[language] ?? reason[String(language.prefix(2))] ?? reason["zh"] ?? ""
    }
    /// 选了下游且条件满足（出包会走下游）
    public var chosen: Bool { eligible && !(choice ?? "").isEmpty }
}

public struct GameSummary: Identifiable, Equatable {
    /// 已下载的商店横图（1920×1080，banner.jpg；#378 游戏库顶部大图用，列表卡片照旧用 cover）；没有为 nil
    public var banner: String? = nil
    public let id: String
    public let name: String
    /// 导入版本（catalog 的 display），不宣称为当前运行版本。
    public let display: String
    /// 封面文件路径（游戏库 games/<id>/cover.jpg）；没有为 nil。
    public let cover: String?
    /// 玩家改过名字 / 封面（可以恢复默认）
    public let customName: Bool
    public let customCover: Bool
    /// 运行文件已准备好、可以启动。
    public let ready: Bool
    public let needsPreparation: Bool
    public let compatibility: String
    public let missing: [String]
    /// 登记的原件（本体 / 更新 / DLC），出包页的游戏信息用。
    public let packages: [GamePackage]
    /// iPhone 包已经出好（IPA 和资源包都在）。
    public let iphoneReady: Bool
    /// 上次装到 iPhone 的时刻（秒）和是不是免费账号签的；没装过为 nil。
    public let iphoneInstalledAt: Double?
    public let iphoneFree: Bool
    /// 上次装的那台设备（设备记录键，UDID）：「续签」装回当初那台，不换别的（pack/jobs/layout.py install_record 的 deviceKey）
    public var iphoneInstallDevice: String? = nil
    /// 上次装的那台是 iPad 还是 iPhone（install_record 的 deviceKind，#1962 游戏库「已推到 {0}」）；0.6.9 前的记录没有 → nil，BackendText.deviceKind 填「iPhone / iPad」
    public var iphoneInstallKind: String? = nil
    /// 免费签名的到期时刻（秒；pack/jobs/layout.py install_record 的 expires：签好的包里的真值，读不到时作业层按 7 天估）。
    ///   作业层只在那台手机现在用的就是启动器免费签的那份时给（换成别的工具装 / 换签名方式后不给，提醒随之消失）
    public var iphoneExpires: Double? = nil
    /// Apple TV 版已出好（catalog appleTvReady：image/tvos 的容器件 + 资源包都在）：出包页给「装到 Apple TV」
    public var appleTvReady = false
    /// 出过安卓两件套、还在（catalog androidReady，pack/jobs/android_export.py catalog_status）：游戏库卡片出「安卓（Beta）」角标；旧作业层没这字段 → false
    public var androidReady = false
    /// 安卓包和上次出包比变了的输入（catalog android.update：game / launcher / engine；空 = 不用重出）：详情区安卓「更新这款」；没出过 / 旧作业层 → []
    public var androidUpdate: [String] = []
    /// 「导出自签包」能直接导出：iPhone 包就绪且是单一 IMG 资源包（catalog iphoneExportable）；不能就先重出 iPhone 包再导出
    public var iphoneExportable = false
    /// 设备记录里装在某台手机上（catalog onPhone）：删除确认框多写一句「下次往这台手机装游戏时，手机上的这款会打不开」
    public var onPhone: Bool = false
    /// 游戏库封面左上角的金色 S（v0.4.0，pack/jobs/library.py sgrade_badge）：这款有 S 级优化（已打进补丁，或补丁库里有、下次起局 / 更新 iPhone 补上）
    public var sgrade: Bool = false
    /// S 级优化升级没做完（catalog sgradeIncomplete：上次单款升级中途退出了启动器、标记还在）：这款显示「升级未完成，点 S 级优化继续」
    public var sgradeIncomplete: Bool = false
    /// S 级优化升级正在跑（catalog sgradeUpgrading：标记在且起升级的进程还活着，比如另一个启动器窗口起的）：同样画升级中、开始按钮不可点
    public var sgradeUpgrading: Bool = false
    /// S 级优化升级队列里这款的状态（catalog sgradeState：queued / running / done / skipped / incomplete，不在队里为 nil；作业层一份队列两端共用）
    public var sgradeState: String? = nil
    /// 在升的进度 0–1（catalog sgradeProgress；不在升为 nil）
    public var sgradeProgress: Double? = nil
    /// 在这台 Mac 上的游玩时间（catalog 的 playtime）；没玩过为 nil
    public var playtime: GamePlaytime? = nil
    /// 下游深度方案（pack/jobs/downstream.py describe）：这款有下游项目的专门移植时，导出 iPhone 前问玩家一次用哪套
    public var downstream: DownstreamOffer? = nil
    /// 只换宿主（pack/jobs/host_update.py）：none / current / swap / incompatible（要重新准备才能用上新版修复）/ failed
    public let hostUpdate: String
    /// 存放位置（游戏库结构 v3）：state = ok / offline（位置没连上）/ missing（文件夹找不到）/ none（还没出过包）
    public var location: GameLocation
    /// 手机上的 S2Arm 换过新宿主、游戏库留着上一版：可以「装回上一版」（installRestore 作业）
    public let iphoneRestorable: Bool
    /// 各部分大小（catalog 的 sizes；pack/jobs/sizes.py 在出包 / 清缓存等之后量好记下）
    public let sizes: GameSizes

    public init(id: String, name: String, display: String = "", cover: String? = nil, ready: Bool = false,
                needsPreparation: Bool = false, compatibility: String = "experimental", missing: [String] = [], packages: [GamePackage] = [],
                iphoneReady: Bool = false, iphoneInstalledAt: Double? = nil, iphoneFree: Bool = false, customName: Bool = false, customCover: Bool = false, hostUpdate: String = "none", location: GameLocation = GameLocation(), iphoneRestorable: Bool = false, sizes: GameSizes = GameSizes()) {
        self.customName = customName; self.customCover = customCover; self.hostUpdate = hostUpdate; self.location = location; self.iphoneRestorable = iphoneRestorable; self.sizes = sizes
        self.iphoneReady = iphoneReady; self.iphoneInstalledAt = iphoneInstalledAt; self.iphoneFree = iphoneFree
        self.id = id; self.name = name; self.display = display; self.cover = cover; self.ready = ready
        self.needsPreparation = needsPreparation; self.compatibility = compatibility; self.missing = missing; self.packages = packages
    }

    /// 从 catalog 的一项读；没有 id / 名字的、标了 hidden 的不要。
    public init?(catalog g: [String: Any]) {
        guard let id = g["id"] as? String, !id.isEmpty, let name = g["name"] as? String, g["hidden"] as? Bool != true else { return nil }
        let cover = (g["cover"] as? String).flatMap { $0.isEmpty ? nil : $0 }
        self.init(id: id, name: name, display: g["display"] as? String ?? "", cover: cover, ready: g["ready"] as? Bool ?? false,
                  needsPreparation: g["needsPreparation"] as? Bool ?? false, compatibility: g["compatibility"] as? String ?? "experimental",
                  missing: g["missing"] as? [String] ?? [],
                  packages: (g["packages"] as? [[String: Any]] ?? []).compactMap(GamePackage.init(catalog:)),
                  iphoneReady: g["iphoneReady"] as? Bool ?? false,
                  iphoneInstalledAt: ((g["iphoneInstall"] as? [String: Any])?["at"] as? NSNumber)?.doubleValue,
                  iphoneFree: (g["iphoneInstall"] as? [String: Any])?["free"] as? Bool ?? false,
                  customName: g["customName"] as? Bool ?? false, customCover: g["customCover"] as? Bool ?? false,
                  hostUpdate: g["hostUpdate"] as? String ?? "none", location: GameLocation(catalog: g["location"] as? [String: Any] ?? [:]), iphoneRestorable: g["iphoneRestorable"] as? Bool ?? false,
                  sizes: GameSizes(catalog: g["sizes"] as? [String: Any] ?? [:]))
        self.iphoneInstallDevice = (g["iphoneInstall"] as? [String: Any])?["deviceKey"] as? String
        self.iphoneInstallKind = (g["iphoneInstall"] as? [String: Any])?["deviceKind"] as? String
        self.iphoneExpires = ((g["iphoneInstall"] as? [String: Any])?["expires"] as? NSNumber)?.doubleValue
        self.iphoneExportable = g["iphoneExportable"] as? Bool ?? false
        self.appleTvReady = g["appleTvReady"] as? Bool ?? false
        self.androidReady = g["androidReady"] as? Bool ?? false
        self.androidUpdate = (g["android"] as? [String: Any])?["update"] as? [String] ?? []
        self.onPhone = g["onPhone"] as? Bool ?? false
        self.sgrade = g["sgrade"] as? Bool ?? false
        self.sgradeIncomplete = g["sgradeIncomplete"] as? Bool ?? false
        self.sgradeUpgrading = g["sgradeUpgrading"] as? Bool ?? false
        self.sgradeState = g["sgradeState"] as? String
        self.sgradeProgress = (g["sgradeProgress"] as? NSNumber)?.doubleValue
        self.playtime = GamePlaytime(catalog: g["playtime"] as? [String: Any])
        self.banner = (g["banner"] as? String).flatMap { $0.isEmpty ? nil : $0 }
        self.downstream = (g["downstream"] as? [String: Any]).flatMap(DownstreamOffer.init(catalog:))
    }

    /// 某类原件里版本最新的那个的显示版本（base / update）；没有这类为 nil。
    public func version(_ type: String) -> String? {
        packages.filter { $0.type == type }.max { $0.version < $1.version }.map { $0.display.isEmpty ? "v\($0.version)" : $0.display }
    }

    /// DLC 个数（按程序号去重）。
    /// 这款有原件导入时跳过了完整性校验（游戏库卡片标「数据校验不过」）
    public var integritySkipped: Bool { packages.contains(where: \.integritySkipped) }
    public var dlcCount: Int { Set(packages.filter { $0.type == "dlc" }.map(\.titleId)).count }

    /// 原件总大小（同一个文件里的多项只算一次，同旧启动器 ExportGameCard）。
    public var totalBytes: Int64 {
        Dictionary(grouping: packages, by: \.sha256).values.compactMap(\.first).reduce(0) { $0 + $1.size }
    }

    /// 免费签名还剩几天（到期 = 0）；不是启动器免费签的那份（付费 / 证书 / 别的工具装的）或没装过为 nil。到期时刻用作业层给的 expires，不在这里再估
    public func iphoneDaysLeft(now: Date = Date()) -> Int? {
        guard iphoneFree, let end = iphoneExpires else { return nil }
        return max(0, Int(((end - now.timeIntervalSince1970) / 86400).rounded(.up)))
    }

    /// 出包要不要 prod.keys：只有加密原件（NSP / XCI）要，解包好的游戏和 NUP 不要。
    public var needsKeys: Bool { packages.contains { !["nup", "dump", "extract", "loose"].contains($0.format) } }

    /// 能不能直接 Play：运行文件在、且不需要重新准备（同旧启动器起局前提；不能时先 build 的 prepare）。
    public var playable: Bool { ready && !needsPreparation }

    /// 能不能准备 / 出包：不是不支持的款、文件齐（同旧启动器 Game.buildable）。
    public var buildable: Bool { compatibility != "unsupported" && missing.isEmpty }
}

/// 游戏库：交 catalog 作业，读结果。
public final class LibraryProvider {
    private let client: JobClient
    private let lock = NSLock()
    private var keys: Bool?
    private var updates: [PhoneUpdate] = []
    private var devices = 0
    private var sgradeBatchValue: SGradeBatch?
    /// 上次读游戏库时 prod.keys 齐没齐（catalog 的 keys.ready）；还没读过为 nil。
    public var keysReady: Bool? { lock.withLock { keys } }
    /// 上次读游戏库时，壳比本版旧的手机（catalog 的 phoneUpdates，只按本机设备记录判）：游戏库右上角「更新 iPhone 上的 S2Arm」
    public var phoneUpdates: [PhoneUpdate] { lock.withLock { updates } }
    /// 上次读游戏库时，这台电脑往几台手机装过游戏（catalog 的 phoneDevices）：启动器更新弹窗据此写「更新启动器和 iPhone App」
    public var phoneDevices: Int { lock.withLock { devices } }
    /// 上次读游戏库时 S 级优化升级队列的批次（catalog 顶层 sgradeBatch）；没有为 nil
    public var sgradeBatch: SGradeBatch? { lock.withLock { sgradeBatchValue } }

    public init(client: JobClient) { self.client = client }

    private func remember(_ result: [String: Any]) {
        let ready = (result["keys"] as? [String: Any])?["ready"] as? Bool
        let phones = Self.phoneUpdates(in: result)
        let count = (result["phoneDevices"] as? NSNumber)?.intValue ?? 0
        let batch = (result["sgradeBatch"] as? [String: Any]).map(SGradeBatch.init(catalog:))
        lock.withLock { keys = ready; updates = phones; devices = count; sgradeBatchValue = batch }
    }

    private static func phoneUpdates(in result: [String: Any]) -> [PhoneUpdate] {
        (result["phoneUpdates"] as? [[String: Any]] ?? []).map(PhoneUpdate.init(catalog:))
    }

    /// 仅取本次 catalog 的更新对象。顶栏重查连接时不需要重载整个游戏库界面。
    public func readPhoneUpdates() async throws -> [PhoneUpdate] {
        let outcome = try await client.perform("catalog")
        return Self.phoneUpdates(in: outcome.result)
    }

    private var snapshotFile: URL { client.environment.privateRoot.appendingPathComponent("library-snapshot.json") }

    /// 配着的游戏库文件夹现在找不到：外接盘没接上，或文件夹被挪走 / 改名 / 删了（#1412）。
    public var libraryFolderGone: Bool {
        let path = client.environment.library
        return !path.isEmpty && !FileManager.default.fileExists(atPath: path)
    }

    /// 游戏库离线时 load 回的失败码：前端保留选中的库和上次的列表（逐款置灰），文件夹回来后自动重读
    public static let libraryOfflineCode = "library_offline"
    public func libraryOfflineMessage() -> String {
        "游戏库文件夹找不到了：\((client.environment.library as NSString).abbreviatingWithTildeInPath)。接上它所在的盘或把文件夹放回原处，会自动恢复；也可以在设置里重新选择游戏库。"
    }

    /// 上一次读到的游戏列表：启动时先显示它，catalog 作业在后台跑完再替换。换了游戏库（libraryId 不符）或没读过时为 nil。
    ///   游戏库文件夹现在找不到（离线）：照样给上次的列表，但每款都标成「未连接」（同存放位置离线：卡片置灰、出包 / 开始 / 搬移都不可点），
    ///   不让旧列表冒充可用（#1412 原先的问题：旧列表照常可点、点了一直报「未连接或标识不符」）。
    ///   文件夹在、但库标记不在或库号不符（这里换成了别的库）：不给
    public func lastKnownGames() -> [GameSummary]? {
        guard !client.environment.libraryId.isEmpty, !client.environment.library.isEmpty else { return nil }
        let offline = libraryFolderGone
        if !offline {
            let marker = URL(fileURLWithPath: client.environment.library).appendingPathComponent(".s2arm-library.json")
            guard let markerData = try? Data(contentsOf: marker),
                  let markerInfo = (try? JSONSerialization.jsonObject(with: markerData)) as? [String: Any],
                  markerInfo["id"] as? String == client.environment.libraryId else { return nil }
        }
        guard let data = try? Data(contentsOf: snapshotFile),
              let saved = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
              saved["libraryId"] as? String == client.environment.libraryId,
              var result = saved["result"] as? [String: Any] else { return nil }
        if offline {
            let path = client.environment.library
            result["games"] = (result["games"] as? [[String: Any]] ?? []).map { g -> [String: Any] in
                var g = g; var l = g["location"] as? [String: Any] ?? [:]
                l["state"] = "offline"; if (l["path"] as? String ?? "").isEmpty { l["path"] = path }
                g["location"] = l; return g
            }
        }
        remember(result)
        return Self.games(in: result)
    }

    private func saveSnapshot(_ result: [String: Any]) {
        let saved: [String: Any] = ["libraryId": client.environment.libraryId,
                                    "result": ["games": result["games"] ?? [], "keys": result["keys"] ?? [:]]]
        guard JSONSerialization.isValidJSONObject(saved), let data = try? JSONSerialization.data(withJSONObject: saved) else { return }
        try? data.write(to: snapshotFile, options: .atomic)
    }

    public static let noLibraryMessage = "还没有游戏库：请先在 S2Arm 启动器里选择游戏库并导入游戏。"

    /// 读一遍游戏库。没配游戏库时不起作业，直接回失败。
    /// startup：启动器这次打开后的第一次读（剃刀 H14）：作业层只在这一次清残留、判一天一次的任务目录清理；其余刷新只读。
    @discardableResult
    public func load(startup: Bool = false, _ completion: @escaping (Result<[GameSummary], JobClientError>) -> Void) -> JobHandle? {
        guard !client.environment.library.isEmpty else {
            completion(.failure(JobClientError(Self.noLibraryMessage)))
            return nil
        }
        do {
            return try client.start(operation: "catalog", extra: startup ? ["startup": true] : [:], onFinish: { outcome in
                guard outcome.state == .completed else {
                    // 游戏库离线（盘没接 / 文件夹被挪走）：不忘掉这个库、不删上次的列表（11-28 维护者：离线置灰、不消失，回来自动恢复）
                    if outcome.state == .failed, self.libraryFolderGone {
                        completion(.failure(JobClientError(self.libraryOfflineMessage(), code: Self.libraryOfflineCode))); return
                    }
                    completion(.failure(JobClientError(outcome.message.isEmpty ? JobOutcome.interruptedMessage : outcome.message,
                                                       code: outcome.failureCode)))   // 带失败码：前端按码给动作（library_id_mismatch 问要不要改用这个库）
                    return
                }
                self.remember(outcome.result)
                self.saveSnapshot(outcome.result)
                completion(.success(Self.games(in: outcome.result)))
            })
        } catch let error as JobClientError {
            completion(.failure(error))
        } catch {
            completion(.failure(JobClientError(error.localizedDescription)))
        }
        return nil
    }

    /// 同 load，async（EngineProvider 用）：没配游戏库直接抛错，不起作业。
    public func games() async throws -> [GameSummary] {
        guard !client.environment.library.isEmpty else { throw JobClientError(Self.noLibraryMessage) }
        let result: [String: Any]
        do { result = try await client.perform("catalog").result }
        catch { if libraryFolderGone { throw JobClientError(libraryOfflineMessage(), code: Self.libraryOfflineCode) }; throw error }
        remember(result)
        return Self.games(in: result)
    }

    /// 新玩家还没有游戏库：建在 ~/S2Arm（S2ArmPaths.defaultLibrary，同旧启动器 defaultLibraryURL），玩家不用选；放密钥、添加游戏前调用。已有游戏库不动。
    public func ensureLibrary(events: EventSink = .discard) async throws {
        guard client.environment.library.isEmpty else { return }
        let folder = S2ArmPaths.defaultLibrary(privateRoot: client.environment.privateRoot)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        try await change(to: folder, events: events)
    }

    /// 换游戏库（同旧启动器 chooseLibrary → setupLibrary）：setup 作业建好 / 认出这个文件夹（作业层拦不支持的盘格式、云盘同步目录、非空的生文件夹），
    /// 成了把 library / libraryId 写回 preferences.json，本进程之后的作业都用新库。没成抛错、什么都不改。
    @discardableResult
    /// accept：玩家在换库确认里同意过的参数（v0.3.1：library_in_cloud → acceptCloud、library_folder_not_empty → acceptForeign），逐次累积
    public func change(to folder: URL, moveFrom: String? = nil, accept: Set<String> = [], events: EventSink = .discard) async throws -> String {
        var extra: [String: Any] = ["library": folder.path, "libraryId": ""]
        if let moveFrom { extra["moveFrom"] = moveFrom }
        for key in accept { extra[key] = true }
        let r = try await client.perform("setup", extra: extra, events: events).result
        let library = r["library"] as? String ?? folder.path
        let libraryId = r["libraryId"] as? String ?? ""
        try JobEnvironment.saveLibrary(privateRoot: client.environment.privateRoot, library: library, libraryId: libraryId)
        client.environment.library = library
        client.environment.libraryId = libraryId
        return library
    }

    /// catalog 结果里的游戏（没 id / 名字、标了 hidden 的不要）。
    static func games(in result: [String: Any]) -> [GameSummary] {
        (result["games"] as? [[String: Any]] ?? []).compactMap(GameSummary.init(catalog:))
    }
}


/// 一款游戏在哪个存放位置（游戏库结构 v3；catalog 的 location 字段）。
public struct GameLocation: Equatable {
    public var state = "none"
    public var path = ""
    public var folder = ""
    public var volume = ""
    public init() {}
    public init(catalog l: [String: Any]) {
        state = l["state"] as? String ?? "none"; path = l["path"] as? String ?? ""; folder = l["folder"] as? String ?? ""; volume = l["volume"] as? String ?? ""
    }
    /// 这款自己文件夹里的文件（按 catalog 给的文件夹，英文名或游戏号命名都行；不按游戏号自己拼路径）。位置没连上 / 文件夹找不到 → nil
    public func file(_ name: String) -> URL? {
        state == "ok" && !folder.isEmpty ? URL(fileURLWithPath: folder).appendingPathComponent(name) : nil
    }
}

/// 一款的各部分大小（字节，catalog 的 sizes）：Mac 镜像、iPhone 镜像、存档、缓存（出包缓存 + 着色器缓存）、原件（多款共用的按款数均摊）。
/// measured = 量过（没量过时前四项是 0，界面显示「未统计」）。
public struct GameSizes: Equatable {
    public var imageMac: Int64 = 0
    public var imageIos: Int64 = 0
    public var saves: Int64 = 0
    public var cache: Int64 = 0
    public var sources: Int64 = 0
    public var measured = false
    /// 0.6.0 四类（作业层 pack/jobs/sizes.py categories：resources / programs / playerData / cache；通用壳开关开着才带）。nil = 照旧五项显示
    public var categories: [String: Int64]?
    public static let categoryOrder = ["resources", "programs", "playerData", "cache"]
    public init() {}
    public init(imageMac: Int64, imageIos: Int64, saves: Int64, cache: Int64, sources: Int64, measured: Bool) {
        self.imageMac = imageMac; self.imageIos = imageIos; self.saves = saves; self.cache = cache; self.sources = sources; self.measured = measured
    }
    public init(catalog s: [String: Any]) {
        func n(_ k: String) -> Int64 { (s[k] as? NSNumber)?.int64Value ?? 0 }
        imageMac = n("imageMac"); imageIos = n("imageIos"); saves = n("saves"); cache = n("cache"); sources = n("sources")
        measured = s["measured"] as? Bool ?? false
        if let c = s["categories"] as? [String: Any] {
            categories = Dictionary(uniqueKeysWithValues: Self.categoryOrder.map { ($0, (c[$0] as? NSNumber)?.int64Value ?? 0) })
        }
    }
}

/// 一个存放位置（locations 作业）：出包页下拉框的一项。
public struct StorageLocation: Identifiable, Equatable {
    public let id: String
    public let path: String
    public let volume: String
    public let connected: Bool
    public let freeBytes: Int64?
    public let isDefault: Bool
    /// 这块盘会让出包多占空间的原因（#444，后端 libloc.slack_reason；只提示不拦）：cluster 大分配单元 / format 不能克隆；nil 没问题
    public let slack: LocationSlack?
    public init?(_ r: [String: Any]) {
        guard let id = r["id"] as? String, let path = r["path"] as? String else { return nil }
        self.id = id; self.path = path; volume = r["volume"] as? String ?? ""; connected = r["connected"] as? Bool ?? false
        freeBytes = (r["freeBytes"] as? NSNumber)?.int64Value; isDefault = r["default"] as? Bool ?? false
        slack = LocationSlack(r)
    }
}

/// 存放位置所在盘会让出包多占空间：原因（cluster / format）与分配单元字节数（提示里写「每个小文件至少占 N」）
public struct LocationSlack: Equatable {
    public let reason: String
    public let clusterBytes: Int64
    public init?(_ r: [String: Any]) {
        guard r["slackWarning"] as? Bool == true, let reason = r["slackReason"] as? String else { return nil }
        self.reason = reason; clusterBytes = (r["clusterBytes"] as? NSNumber)?.int64Value ?? 0
    }
}

/// 一台手机上的 S2Arm 壳比本版旧（catalog 的 phoneUpdates 一项，pack/jobs/install.py phone_updates）：
///   games = 这台手机上的各款，stale = 新壳认不得、要按新版重新出包的（[(游戏号, 名字)]）
public struct PhoneUpdate: Equatable, Sendable {
    public let device: String
    public let name: String
    public let games: [GameRef]
    public let stale: [GameRef]
    public struct GameRef: Equatable, Sendable { public let id: String; public let name: String }
    init(catalog u: [String: Any]) {
        func refs(_ k: String) -> [GameRef] {
            (u[k] as? [[String: Any]] ?? []).compactMap { g in (g["gameId"] as? String).map { GameRef(id: $0, name: g["name"] as? String ?? $0) } }
        }
        device = u["device"] as? String ?? ""; name = u["name"] as? String ?? ""; games = refs("games"); stale = refs("stale")
    }
}

/// S 级优化升级队列的批次（catalog 顶层 sgradeBatch / 作业 sgradeUpgradeStatus）：running 在跑、index 第几款（没在升时 = 已结束的款数）、count 共几款
public struct SGradeBatch: Equatable, Sendable {
    public var running: Bool
    public var index: Int
    public var count: Int
    public init(running: Bool, index: Int, count: Int) { self.running = running; self.index = index; self.count = count }
    public init(catalog d: [String: Any]) {
        running = d["running"] as? Bool ?? false
        index = (d["index"] as? NSNumber)?.intValue ?? 0
        count = (d["count"] as? NSNumber)?.intValue ?? 0
    }
}
