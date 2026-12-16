// 服务层单测标记特性（用法见 TestDiscovery.cs 文件头）；单独成文件：FileSystem.Lifecycle.Tests 等只编个别测试源的工程也要用到它们。
using System;

namespace S2A.Services.Tests
{
    [AttributeUsage(AttributeTargets.Method)]
    public sealed class SoloTestAttribute(string mode) : Attribute
    {
        public string Mode { get; } = mode;
        public bool Booted { get; init; }
    }

    [AttributeUsage(AttributeTargets.Method)]
    public sealed class SvcCaseAttribute : Attribute { }
}
