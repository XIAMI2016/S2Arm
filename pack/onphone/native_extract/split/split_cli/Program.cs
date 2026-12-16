// 直连抽取控制台：shader_split.py 同参数（<RomFS 列表> <main 列表> <包目录> <映射表> <答案表> [<配对表>]），环境变量取本进程的；日志写标准错误，退出码同 Python 版（红行 1）。
using System;
using System.IO;

namespace S2A.OnPhone.Extract;

static class Program
{
    static int Main(string[] args)
    {
        var err = new StreamWriter(Console.OpenStandardError()) { AutoFlush = true };
        return ShaderSplit.Run(args, null, err, null);
    }
}
