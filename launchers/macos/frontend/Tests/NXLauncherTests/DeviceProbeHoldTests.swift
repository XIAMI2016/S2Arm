// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
import XCTest
@testable import NX2AppleUI

/// 出包页设备探测（#2715：设备连接判断不稳）：devicectl 偶尔一轮读不到，不能一次就把插着的手机清掉。
///   规则：读到 → 用这次的；读不到 → 上次有设备时，连续失败不到 deviceProbeGrace 次留上次的、不报；到次数才清空并报一次。期望按规则手写。
final class DeviceProbeHoldTests: XCTestCase {
    private let phone: [[String: Any]] = [["udid": "phone-1"]]
    private func udids(_ d: [[String: Any]]) -> [String] { d.compactMap { $0["udid"] as? String } }

    func testOneMissedReadKeepsThePhone() {
        var n = 0
        let r = S2ArmLauncherModel.devicesAfterProbe(previous: phone, fresh: [], error: "读取设备列表超时", failures: &n)
        XCTAssertEqual(udids(r.devices), ["phone-1"]); XCTAssertNil(r.error); XCTAssertFalse(r.report); XCTAssertEqual(n, 1)
    }

    func testClearsOnlyAfterGraceConsecutiveMisses() {
        var n = 0, devices = phone
        for i in 1...S2ArmLauncherModel.deviceProbeGrace {
            let r = S2ArmLauncherModel.devicesAfterProbe(previous: devices, fresh: [], error: "读不到设备列表", failures: &n)
            devices = r.devices
            if i < S2ArmLauncherModel.deviceProbeGrace {
                XCTAssertEqual(udids(devices), ["phone-1"], "第 \(i) 次读不到仍留着"); XCTAssertFalse(r.report)
            } else {
                XCTAssertTrue(devices.isEmpty, "连续 \(i) 次读不到才清空"); XCTAssertEqual(r.error, "读不到设备列表"); XCTAssertTrue(r.report)
            }
        }
    }

    func testGoodReadResetsTheCountAndUnplugIsImmediate() {
        var n = 0
        _ = S2ArmLauncherModel.devicesAfterProbe(previous: phone, fresh: [], error: "超时", failures: &n)
        // 读到了且设备列表为空（拔线）：立即清空，不留旧的
        let unplug = S2ArmLauncherModel.devicesAfterProbe(previous: phone, fresh: [], error: nil, failures: &n)
        XCTAssertTrue(unplug.devices.isEmpty); XCTAssertNil(unplug.error); XCTAssertEqual(n, 0)
        // 计数已清零：又一次读不到只算第 1 次
        let again = S2ArmLauncherModel.devicesAfterProbe(previous: phone, fresh: [], error: "超时", failures: &n)
        XCTAssertEqual(udids(again.devices), ["phone-1"]); XCTAssertEqual(n, 1)
    }

    func testNoPreviousDeviceReportsAtOnce() {
        // 本来就没有设备（首轮就读不到）：没有可留的，直接报原因，界面说「读不到」而不是「没插」
        var n = 0
        let r = S2ArmLauncherModel.devicesAfterProbe(previous: [], fresh: [], error: "读不到设备列表", failures: &n)
        XCTAssertTrue(r.devices.isEmpty); XCTAssertEqual(r.error, "读不到设备列表"); XCTAssertTrue(r.report)
    }
}
