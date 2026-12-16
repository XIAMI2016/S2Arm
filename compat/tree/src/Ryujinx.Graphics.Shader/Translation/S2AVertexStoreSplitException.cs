using System;

namespace Ryujinx.Graphics.Shader.Translation
{
    /// <summary>
    /// S2A：顶点存储拆分（TranslatorContext.S2ADropStorageStores）的等价前提不满足。调用方具名记未接，不拆、不跳过地交出原样程序。
    /// </summary>
    public sealed class S2AVertexStoreSplitException : Exception
    {
        public S2AVertexStoreSplitException(string reason) : base("S2A vertex store split: " + reason)
        {
        }
    }
}
