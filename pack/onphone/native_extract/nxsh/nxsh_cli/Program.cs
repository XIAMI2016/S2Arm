// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 对拍用控制台：nxsh_cli <输出目录> <资源目录|@列表>… [--nso <主程序>]… [--miss <目录>] [--raw]；统计行打到标准输出（同 Python 版），其余行打到标准错误
using System;
using System.IO;
using S2A.OnPhone.Extract;

var err = Console.Error;
var log = new LineSplit(Console.Out, err);
int rc;
try { rc = NxshExtract.Run(args, log, null); }
catch (Exception e) { log.Flush(); err.WriteLine(e); rc = 1; }   // 未捕获异常：打栈、退出 1（同 Python 版未捕获异常的退出码）
log.Flush();
return rc;

/// 统计 / 阶段记录 / trpfs 汇总行进标准输出，其余进标准错误（Python 版的分法）
sealed class LineSplit : TextWriter
{
    readonly TextWriter o, e; readonly System.Text.StringBuilder sb = new();
    public LineSplit(TextWriter o, TextWriter e) { this.o = o; this.e = e; }
    public override System.Text.Encoding Encoding => System.Text.Encoding.UTF8;
    public override void Write(char c) { if (c == '\n') { var s = sb.ToString(); sb.Clear(); (s.StartsWith("统计 ") || s.StartsWith("阶段记录 ") || s.StartsWith("trpfs：") ? o : e).WriteLine(s); } else sb.Append(c); }
    public override void Flush() { if (sb.Length > 0) Write('\n'); o.Flush(); e.Flush(); }
}
