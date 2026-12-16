import Foundation
import Testing
@testable import S2ArmShellHost

// #2560：手机 App 游戏库的游戏名跟界面语言（原先一律简体）。期望按规则手写：
//   清单条目带 names（zh-Hant「繁名」、zh-Hans「简名」、en「Name」）→ 繁体界面「繁名」、简体「简名」、英文「Name」；
//   日文界面没有日文标题 → 按简→繁→英「简名」；只有德文标题 → nil（卡片用 name）；繁体界面只有简体标题 → 「简名」；条目不带 names（玩家改过名）→ nil
@Test func catalogueTitleFollowsInterfaceLanguage() throws {
    let json = #"{"schema":1,"games":[{"title_id":"0100000000010000","name":"简名","names":{"zh-Hant":"繁名","zh-Hans":"简名","en":"Name"}},{"title_id":"0100000000020000","name":"我改的"}]}"#
    let file = try JSONDecoder().decode(CatalogueFile.self, from: Data(json.utf8))
    let names = file.games[0].names
    #expect(Catalogue.pickTitle(names, language: "zh-Hant") == "繁名")
    #expect(Catalogue.pickTitle(names, language: "zh-Hans") == "简名")
    #expect(Catalogue.pickTitle(names, language: "en") == "Name")
    #expect(Catalogue.pickTitle(names, language: "ja") == "简名")
    #expect(Catalogue.pickTitle(["de": "Name DE"], language: "zh-Hant") == nil)
    #expect(Catalogue.pickTitle(["zh-Hans": "简名"], language: "zh-Hant") == "简名")
    #expect(Catalogue.pickTitle(file.games[1].names, language: "zh-Hant") == nil)
}

// 0.5.x 老款按资源包自带的 control.nacp 取名：繁体界面先取 13 槽，没有再简中 14、美式英语 0
@Test func nacpTitleFollowsInterfaceLanguage() throws {
    let fm = FileManager.default
    let url = fm.temporaryDirectory.appendingPathComponent("s2a-nacp-\(UUID().uuidString)")
    defer { try? fm.removeItem(at: url) }
    var n = Data(count: 0x4000)
    for (slot, name) in [(13, "繁名"), (14, "简名"), (0, "Name")] { n.replaceSubrange(slot * 0x300 ..< slot * 0x300 + name.utf8.count, with: Data(name.utf8)) }
    try n.write(to: url)
    #expect(Catalogue.nacpTitle(url, language: "zh-Hant") == "繁名")
    #expect(Catalogue.nacpTitle(url, language: "zh-Hans") == "简名")
    #expect(Catalogue.nacpTitle(url, language: "ja") == "简名")
    #expect(Catalogue.nacpTitle(url, language: "en") == "Name")   // 原先英文界面也取 0 槽，规则合一后不变
}
