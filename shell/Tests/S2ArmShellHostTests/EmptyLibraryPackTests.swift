// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
import Foundation
import Testing
#if os(macOS)
import AppKit
import SwiftUI
#endif
@testable import ShellUI

/// #3115：空游戏库对只有 iPhone 的玩家只说「用电脑装」，手机出包入口藏在设置最底下。App 带手机出包组件时，空库页要直接给出「在这台 iPhone 上出包」：
/// 期望（按需求手写）：传了出包动作 → 比不传多出一段说明和一个按钮（离屏渲染高度明显更高）；不传（tvOS / 不带组件的 App）→ 与原来一样只有电脑那句。
/// S2A_EMPTYLIB_SHOT=<目录> 时两种都存 PNG 看样子
@MainActor @Test func emptyLibraryOffersPackOnPhoneOnlyWhenAvailable() throws {
    #if os(macOS)
    _ = NSApplication.shared
    func shot(_ name: String, _ view: EmptyLibraryView) throws -> NSBitmapImageRep {
        let v = view.frame(width: 430, height: 700).background(Color(red: 0.04, green: 0.04, blue: 0.05)).environment(\.colorScheme, .dark)
        let host = NSHostingView(rootView: v); host.appearance = NSAppearance(named: .darkAqua)
        host.frame = NSRect(origin: .zero, size: NSSize(width: 430, height: 700))
        let window = NSWindow(contentRect: host.frame, styleMask: [.borderless], backing: .buffered, defer: false); window.contentView = host
        host.layoutSubtreeIfNeeded(); RunLoop.current.run(until: Date().addingTimeInterval(0.3))
        let rep = try #require(host.bitmapImageRepForCachingDisplay(in: host.bounds)); host.cacheDisplay(in: host.bounds, to: rep)
        if let dir = ProcessInfo.processInfo.environment["S2A_EMPTYLIB_SHOT"] {
            try rep.representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: dir).appendingPathComponent("ios_empty_library_\(name).png"))
        }
        return rep
    }
    // 内容高度：自上而下找最后一行不是纯背景色的像素行（视图在 700 点高里居中，多出的内容会让最下一行非背景行更靠下）
    func contentRows(_ rep: NSBitmapImageRep) -> Int {
        var rows = 0
        for y in 0..<rep.pixelsHigh {
            for x in stride(from: 0, to: rep.pixelsWide, by: 2) {
                if let c = rep.colorAt(x: x, y: y), c.brightnessComponent > 0.2 { rows += 1; break }
            }
        }
        return rows
    }
    let plain = try shot("computer_only", EmptyLibraryView())
    let offered = try shot("pack_on_phone", EmptyLibraryView(packOnPhone: {}))
    let a = contentRows(plain), b = contentRows(offered)
    #expect(b > a + 60, "带出包入口的空库要多出一段说明 + 按钮：有字的像素行 \(a) → \(b)")
    #endif
}
