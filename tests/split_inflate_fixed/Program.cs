// 期望值由 CPython zlib 产生（写测试时：zlib.compressobj(9, DEFLATED, 15, 9, Z_FIXED) 压 b'LSLG shader record ' * 40 + bytes(range(256))，
//   首块类型 = 1 固定霍夫曼、含大量长度 / 距离对），不跑被测实现即可得出：解出 = 原文 1016 字节
using System;
using System.Linq;
using S2A.OnPhone.Extract;

var z = Convert.FromHexString("7801f309f6715728ce484c492d52284a4dce2f4a51f019151a151aee420c8c4ccc2cac6cec1c9c5cdc3cbc7cfc028242c222a262e2129252d232b272f20a8a4aca2aaa6aea1a9a5ada3aba7afa068646c626a666e6169656d636b676f60e8e4ece2eae6eee1e9e5ede3ebe7efe018141c121a161e1119151d131b171f1098949c929a969e9199959d939b979f9058545c525a565e5159555d535b575f50d8d4dcd2dad6ded1d9d5ddd3dbd7dfd13264e9a3c65eab4e93366ce9a3d67eebcf90b162e5abc64e9b2e52b56ae5abd66edbaf51b366edabc65ebb6ed3b76eedabd67efbefd070e1e3a7ce4e8b1e3274e9e3a7de6ecb9f3172e5eba7ce5eab5eb376edeba7de7eebdfb0f1e3e7afce4e9b3e72f5ebe7afde6edbbf71f3e7efafce5ebb7ef3f7efefafde7efbfff00200c84d0");
var raw = Enumerable.Repeat("LSLG shader record "u8.ToArray(), 40).SelectMany(b => b).Concat(Enumerable.Range(0, 256).Select(i => (byte)i)).ToArray();
byte[] got;
try { got = Inflater.Decompress(Mem.Copy(z)).ToArray(); }
catch (Exception e) { Console.WriteLine($"红 固定霍夫曼块解不了：{e.GetType().Name}: {e.Message}"); return 1; }
if (!got.AsSpan().SequenceEqual(raw)) { Console.WriteLine($"红 解出 {got.Length} 字节与原文 {raw.Length} 字节不同"); return 1; }
Console.WriteLine($"通 固定霍夫曼块（含长度 / 距离对）解出 {got.Length} 字节 = 原文");
return 0;
