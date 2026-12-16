// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using Ryujinx.HLE.HOS.Applets;
using Ryujinx.HLE.HOS.Services.Am.AppletAE;
using Ryujinx.HLE.HOS.Services.Am.AppletAE.AllSystemAppletProxiesService.LibraryAppletCreator;
using System;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using System.Text;
using System.Text.Json;
using System.Threading;

namespace S2A.Services.Tests
{
    // 离线网页小程序真显示（#2833：有游戏的启动菜单是离线网页，答 WindowClosed 它就每十几毫秒重开）：compat BrowserApplet + services WebPage，
    //   平台网页视图用替身（WebPage.OpenHook 等）。期望按 libnx web.h / web.c 的布局手写：
    //   回值（离线页一律旧格式 WebCommonReturnValue）0x1010 字节 = u32 退出原因、u32 填充、0x1000 最后 URL、u64 URL 长度（不含结尾 0）；
    //   会话消息头 16 字节 = u32 kind、u32 数据长、8 字节保留；游戏发内容 kind 0 → 小程序回 0x20 字节应答 kind 0x1000、数据长 0xC、+16 处 = 被应答那份的总长；
    //   游戏发「出现」kind 0x100（数据长 0）→ 应答 kind 0x1001；页面发给游戏 = kind 0、数据长 = UTF-8 长 + 1、数据带结尾 0。
    //   ① 有页面、平台显示：Start 后没有回值；页面跳回调 URL（原因 3）后回值 = 原因 3 + 那个 URL（"http://localhost/cb?game=1" 长 26）
    //   ② 会话式、开局隐藏：内容消息双向 + 应答、「出现」才算显示、游戏 RequestExit → 宿主收起、回值原因 2、URL 空
    //   ③ 包里有离线网页但没有这一页 → 报红 +1、照旧回 WindowClosed 4 + http://localhost/（长 17）；④ 平台不显示（rc 0）→ 照旧回、不报红
    //   ⑤ 页面查找：含 .. / 绝对路径不收；html<n>/html-document 也认
    public static unsafe partial class Program
    {
        [SoloTest("--offline-web-page", Booted = true)]
        private static void OfflineWebPage()
        {
            var system = Host.Device.System;
            string root = Path.Combine(Path.GetTempPath(), $"s2a_web_{Environment.ProcessId}");
            Directory.CreateDirectory(Path.Combine(root, "html", "html-document", "menu.htdocs"));
            File.WriteAllText(Path.Combine(root, "html", "html-document", "menu.htdocs", "index.html"), "<html></html>");
            Directory.CreateDirectory(Path.Combine(root, "html3", "html-document"));
            File.WriteAllText(Path.Combine(root, "html3", "html-document", "third.html"), "<html></html>");
            Func<string> oldDir = WebPage.GameDir;
            var oldHook = Ryujinx.HLE.S2AHooks.OfflineWebPage;
            long lastId = 0; string lastJson = null; int rc = 1;
            var sent = new List<string>(); var shown = new List<long>(); var closed = new List<long>();
            try
            {
                WebPage.GameDir = () => root;
                WebPage.Register();
                WebPage.OpenHook = (id, json) => { lastId = id; lastJson = json; return rc; };
                WebPage.ShowHook = id => shown.Add(id);
                WebPage.SendHook = (id, m) => sent.Add($"#{(id == lastId ? "本页" : id.ToString())} {m}");
                WebPage.CloseHook = id => closed.Add(id);

                // ① 普通页面
                var acc = WebLaunch(system, (0x6, WebStr("menu.htdocs/index.html?page=select")), (0x3, WebStr("http://localhost/cb")), (0x7, BitConverter.GetBytes(1u)));
                AppletSession normal = WebField(acc, "_normalSession");
                string before = normal.TryPop(out _) ? "有" : "无";
                using (JsonDocument j = JsonDocument.Parse(lastJson))
                {
                    var e = j.RootElement;
                    Check("① 开页参数（页面根、文档路径、回调、隐藏）",
                        $"{Path.Combine(root, "html", "html-document")} | menu.htdocs/index.html?page=select | http://localhost/cb | False",
                        $"{e.GetProperty("dir").GetString()} | {e.GetProperty("path").GetString()} | {e.GetProperty("callback").GetString()} | {e.GetProperty("hidden").GetBoolean()}");
                }
                Check("① Start 后回值（页面还开着）/ 显示中", "无 / True", $"{before} / {WebPage.Shown}");
                WebPage.Ended(lastId, 3, "http://localhost/cb?game=1");
                Check("① 跳回调 URL 结束后的回值", "大小 0x1010、原因 3、URL http://localhost/cb?game=1、长 26 / 显示中 False", WebRet(WebWait(normal)) + $" / 显示中 {WebPage.Shown}");
                acc.Dispose();

                // ② 会话式、开局隐藏
                var s2 = WebLaunch(system, (0x6, WebStr("menu.htdocs/index.html")), (0x41, BitConverter.GetBytes(1u)), (0x42, new byte[] { 1 }));
                AppletSession n2 = WebField(s2, "_normalSession"), i2 = WebField(s2, "_interactiveSession");
                bool hidden;
                using (JsonDocument j = JsonDocument.Parse(lastJson)) hidden = j.RootElement.GetProperty("hidden").GetBoolean();
                Check("② 开局隐藏：参数 hidden / 显示中", "True / False", $"{hidden} / {WebPage.Shown}");
                i2.Push(WebMsg(0x0, "hello"));
                Check("② 游戏发内容 \"hello\"（22 字节）：页面收到 / 应答", "#本页 hello / kind 0x1000 数据长 0xC 应答长 22 共 0x20", $"{string.Join(",", sent)} / {WebAck(WebWait(i2))}");
                i2.Push(WebMsg(0x100, null));
                Check("② 游戏发「出现」（16 字节）：显示 / 应答 / 显示中", $"#{lastId} / kind 0x1001 数据长 0xC 应答长 16 共 0x20 / True", $"#{string.Join(",", shown)} / {WebAck(WebWait(i2))} / {WebPage.Shown}");
                WebPage.Message(lastId, "pong");
                byte[] pong = WebWait(i2);
                Check("② 页面发 \"pong\" 给游戏", "kind 0 数据长 5 共 21 数据 pong\\0", pong == null ? "没有" : $"kind {BitConverter.ToUInt32(pong, 0)} 数据长 {BitConverter.ToUInt32(pong, 4)} 共 {pong.Length} 数据 {Encoding.UTF8.GetString(pong, 16, pong.Length - 16).Replace("\0", "\\0")}");
                s2.RequestExit(null);
                Check("② 游戏 RequestExit：宿主收起 / 回值", $"#{lastId} / 大小 0x1010、原因 2、URL 、长 0", $"#{string.Join(",", closed)} / {WebRet(WebWait(n2))}");
                s2.Dispose();

                // ③ 包里有离线网页但没有这一页
                long red0 = Red.Total;
                var s3 = WebLaunch(system, (0x6, WebStr("nope/index.html")));
                Check("③ 页面缺：回值 / 报红增量", "大小 0x1010、原因 4、URL http://localhost/、长 17 / 1", $"{WebRet(WebWait(WebField(s3, "_normalSession")))} / {Red.Total - red0}");
                s3.Dispose();

                // ④ 平台不显示
                rc = 0; red0 = Red.Total;
                var s4 = WebLaunch(system, (0x6, WebStr("menu.htdocs/index.html")));
                Check("④ 平台不显示：回值 / 报红增量", "大小 0x1010、原因 4、URL http://localhost/、长 17 / 0", $"{WebRet(WebWait(WebField(s4, "_normalSession")))} / {Red.Total - red0}");
                s4.Dispose();

                // ⑤ 页面查找
                string F(string p) { string r = WebPage.FindRoot(root, p, out string why); return r == null ? "不收" : Path.GetRelativePath(root, r); }
                Check("⑤ 页面查找：../x、/abs、html3 里的页面、带 #fragment",
                    $"不收 | 不收 | {Path.Combine("html3", "html-document")} | {Path.Combine("html", "html-document")}",
                    $"{F("menu.htdocs/../../x.html")} | {F("/menu.htdocs/index.html")} | {F("third.html")} | {F("menu.htdocs/index.html#top")}");
            }
            finally
            {
                WebPage.OpenHook = null; WebPage.ShowHook = null; WebPage.SendHook = null; WebPage.CloseHook = null;
                WebPage.GameDir = oldDir; Ryujinx.HLE.S2AHooks.OfflineWebPage = oldHook;
                try { Directory.Delete(root, true); } catch (IOException) { }
            }
        }

        private static byte[] WebStr(string s) { byte[] b = new byte[Encoding.UTF8.GetByteCount(s) + 1]; Encoding.UTF8.GetBytes(s).CopyTo(b, 0); return b; }

        // 拉起离线网页小程序：公共参数（版本 0x80000）+ 网页参数（Shim Offline 3 + TLV）
        private static ILibraryAppletAccessor WebLaunch(Ryujinx.HLE.HOS.Horizon system, params (ushort Type, byte[] Value)[] tlvs)
        {
            var acc = new ILibraryAppletAccessor(AppletId.LibAppletOff, system);
            AppletSession normal = WebField(acc, "_normalSession");
            byte[] common = new byte[0x20];
            BitConverter.GetBytes(1u).CopyTo(common, 0); BitConverter.GetBytes(0x20u).CopyTo(common, 4); BitConverter.GetBytes(0x80000u).CopyTo(common, 8);
            normal.Push(common);
            byte[] web = new byte[0x2000];
            BitConverter.GetBytes((ushort)tlvs.Length).CopyTo(web, 0);
            BitConverter.GetBytes(3u).CopyTo(web, 4);
            int o = 8;
            foreach (var (type, value) in tlvs)
            {
                BitConverter.GetBytes(type).CopyTo(web, o); BitConverter.GetBytes((ushort)value.Length).CopyTo(web, o + 2);
                value.CopyTo(web, o + 8); o += 8 + value.Length;
            }
            normal.Push(web);
            acc.Start(null);
            return acc;
        }

        private static AppletSession WebField(ILibraryAppletAccessor acc, string name) =>
            (AppletSession)typeof(ILibraryAppletAccessor).GetField(name, BindingFlags.NonPublic | BindingFlags.Instance).GetValue(acc);

        private static byte[] WebMsg(uint kind, string text)
        {
            byte[] d = text == null ? Array.Empty<byte>() : WebStr(text);
            byte[] m = new byte[16 + d.Length];
            BitConverter.GetBytes(kind).CopyTo(m, 0); BitConverter.GetBytes((uint)d.Length).CopyTo(m, 4); d.CopyTo(m, 16);
            return m;
        }

        // 回值 / 交互数据在线程池上推回：等到 2 秒
        private static byte[] WebWait(AppletSession s)
        {
            for (int i = 0; i < 200; i++) { if (s.TryPop(out byte[] d)) return d; Thread.Sleep(10); }
            return null;
        }

        private static string WebRet(byte[] b) => b == null ? "没有回值" :
            $"大小 0x{b.Length:X}、原因 {BitConverter.ToUInt32(b, 0)}、URL {Encoding.UTF8.GetString(b, 8, 0x1000).TrimEnd('\0')}、长 {BitConverter.ToUInt64(b, 0x1008)}";

        private static string WebAck(byte[] b) => b == null ? "没有应答" :
            $"kind 0x{BitConverter.ToUInt32(b, 0):X} 数据长 0x{BitConverter.ToUInt32(b, 4):X} 应答长 {BitConverter.ToUInt32(b, 16)} 共 0x{b.Length:X}";
    }
}
