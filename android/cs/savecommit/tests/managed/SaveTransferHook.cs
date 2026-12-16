// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 只给 AndroidSaveCommit.Init 用到的存档诊断入口；本单测核目录事务登记，不核存档服务。
namespace S2A.Services;

public static class SaveTransfer
{
    public static System.Action<string> DiagnosticLog { get; set; } = line => System.Console.Error.WriteLine(line);
}
