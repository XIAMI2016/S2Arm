// S2Arm（不是上游文件）：安卓出包结果页的选法（成功页、推到手机失败页）。安卓结果单独一种写法，不复用 Mac / iPhone 的：
// 手机上装一次通用 S2Arm 安卓 App，每款游戏只出两个文件 <名字>.s2arm + <名字>.img，拷进手机的「放这里导入」文件夹就能玩；
// 启动器可选经 USB 调试把两个文件推过去。不走 iOS 签名 / 描述文件那一套。文案都在共享体验表 launcher.items（export.done.android.* / export.fail.android.*）。
import Foundation
import S2ArmAppleAdapter

enum AndroidResult {
    /// 推到手机失败码（作业层：只在请求带 installSerial、且确实是推送那步失败时出；出包本身失败的照旧原码）
    static let pushFailedCode = "android_install_failed"
    /// 「打开下载页」：通用 S2Arm 安卓 App（S2Arm-Android.apk）挂在仓库发布页
    static let downloadPage = EnvironmentService.releases
    /// 作业层 facts.reason 的取值（推到手机失败）；认不出的按 other
    static let reasons = ["unauthorized", "offline", "storage", "app_missing", "stalled", "other"]

    /// 成功页副标题：推到手机了 →「已推到你的安卓手机」（打开 S2Arm 自动导入那句在正文）；没推 →「安卓包出好了」
    static func subtitle(installedSerial: String?) -> String {
        guard let serial = installedSerial, !serial.isEmpty else { return "done.android.built" }
        return "done.android.pushed"
    }

    /// 推到手机失败页按 facts.reason 给的下一步（文案键，不带 export. 前缀）；没有 reason（作业层没给 facts）也按 other
    static func reasonKey(_ reason: String?) -> String {
        "fail.android.reason." + (reasons.contains(reason ?? "") ? reason! : "other")
    }

    /// 两个文件的文件名（成功结果 / 失败 facts 的 s2arm、img 路径取末段）；缺一个就 nil（不写半句）
    static func fileNames(s2arm: String?, img: String?) -> (s2arm: String, img: String)? {
        guard let s = s2arm, !s.isEmpty, let i = img, !i.isEmpty else { return nil }
        return ((s as NSString).lastPathComponent, (i as NSString).lastPathComponent)
    }

    /// 两个文件所在的文件夹：作业层 folder；没给就取 s2arm 所在目录；都没有 nil
    static func folder(folder: String?, s2arm: String?) -> String? {
        if let f = folder, !f.isEmpty { return f }
        if let s = s2arm, !s.isEmpty { return (s as NSString).deletingLastPathComponent }
        return nil
    }
}

extension ExportSessionView {
    /// 成功页底栏 / 平台卡的主动作：iPhone「导出…」、Apple TV「装到 Apple TV」、安卓「在访达中显示」（两个文件所在文件夹）、Mac「开始游戏」
    enum PrimaryAction: Equatable { case exportIOS, installAppleTV, revealAndroidFiles, play }

    static func primaryAction(_ platform: ExportPlatform) -> PrimaryAction {
        switch platform {
        case .ios: return .exportIOS
        case .tvos: return .installAppleTV
        case .android: return .revealAndroidFiles
        case .mac, .ohos: return .play
        }
    }

    /// 成功页副标题选哪种写法（有 iPhone 先写 iPhone，再 Apple TV，再 Mac；只有安卓成了才写安卓）。安卓返回 nil：由 AndroidResult.subtitle 按推没推写
    static func subtitleID(_ succeeded: [ExportPlatform]) -> String? {
        if succeeded.contains(.ios) { return "done.ios" }
        if succeeded.contains(.tvos) { return "done.tvos" }
        if succeeded.contains(.mac) { return "done.mac" }
        return succeeded.contains(.android) ? nil : "done.mac"
    }

    /// 「复制错误摘要」按哪个作业取记录：Mac = build，安卓 = android（作业层 pack/jobs/android_export.py），其余 = ipa
    static func reportOperation(_ platform: ExportPlatform) -> String {
        switch platform {
        case .mac: return "build"
        case .android: return "android"
        default: return "ipa"
        }
    }
}
