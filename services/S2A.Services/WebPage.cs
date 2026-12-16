using Ryujinx.HLE.HOS.Applets.Browser;
using System;
using System.Collections.Concurrent;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Threading;

namespace S2A.Services
{
    // 离线网页小程序的宿主一侧（协议层，各平台共用）：游戏 ShowOfflineHtmlPage / OfflineWebSession 打开它自带的网页（HtmlDocument 内容，出包时 nx_unpack 解到产物根 html/），
    //   compat BrowserApplet 解析参数后经 S2AHooks.OfflineWebPage 调到这里：按文档路径在游戏数据目录里找页面，交原生网页视图显示（runtime/include/s2a_web_page.h，
    //   苹果 ios/web_page.m 的 WKWebView、iOS / Mac 共用；安卓 / 鸿蒙后端未接时原生回 0）。页面结束时按退出原因 + 最后 URL 交回小程序推回值。
    //   不显示（返回 null，小程序照旧答 WindowClosed）：文档种类不是游戏自带的 HtmlDocument、页面不在、路径越界、平台没登记网页视图、无人值守局（原生判）。
    //   显示期间（隐藏加载中的不算）输入泵把手柄输入交给页面、不进游戏（InputPump，同 TextInput.Open）。
    internal static unsafe class WebPage
    {
        // 单测替身：设了就代替原生（返回值同 s2a_host_web_open；后几个收 show / send / close）
        internal static Func<long, string, int> OpenHook;
        internal static Action<long> ShowHook;
        internal static Action<long, string> SendHook;
        internal static Action<long> CloseHook;
        // 游戏数据目录：Host.Boot 设（宿主配置的游戏目录 / S2A_GAME_DATA），单测可改
        internal static Func<string> GameDir = () => null;

        private static readonly ConcurrentDictionary<long, Page> Pages = new();
        private static long _nextId;

        // 正有页面显示着：输入泵把手柄输入交给页面、游戏读到全零
        internal static bool Shown
        {
            get { foreach (Page p in Pages.Values) if (p.IsShown) return true; return false; }
        }

        internal static void Register() => Ryujinx.HLE.S2AHooks.OfflineWebPage = Open;

        // 页面在哪：<游戏数据>/html/html-document/<路径>（出包解出的布局），也认 <游戏数据>/html/<路径>、<游戏数据>/html<n>/html-document/<路径>（多份 HtmlDocument）。
        //   路径去掉 ?query / #fragment 后核文件存在；绝对路径、含 .. 的路径不收。返回页面根目录（URL 的根）与不带查询的文件相对路径；找不到回 null
        internal static string FindRoot(string game, string documentPath, out string reason)
        {
            reason = null;
            if (string.IsNullOrEmpty(game)) { reason = "没有游戏数据目录"; return null; }
            string path = documentPath ?? "";
            int q = path.IndexOfAny(new[] { '?', '#' });
            string file = q < 0 ? path : path.Substring(0, q);
            if (file.Length == 0 || file.StartsWith("/", StringComparison.Ordinal) || file.Contains('\\') || Array.IndexOf(file.Split('/'), "..") >= 0)
            {
                reason = $"文档路径不收（{path}）"; return null;
            }
            var roots = new System.Collections.Generic.List<string> { Path.Combine(game, "html", "html-document"), Path.Combine(game, "html") };
            for (int n = 0; n < 16; n++) roots.Add(Path.Combine(game, $"html{n}", "html-document"));
            foreach (string r in roots)
                if (File.Exists(Path.Combine(r, file))) return r;
            reason = Directory.Exists(Path.Combine(game, "html")) ? $"页面不在包里的离线网页中（{file}）" : "包里没有离线网页（产物根没有 html/：出包时游戏没带 HtmlDocument，或是加这项之前出的包）";
            return null;
        }

        internal static string Json(string root, S2AWebRequest r)
        {
            using MemoryStream m = new();
            using (Utf8JsonWriter w = new(m))
            {
                w.WriteStartObject();
                w.WriteString("dir", root);
                w.WriteString("path", r.DocumentPath);
                w.WriteString("callback", r.CallbackUrl);
                w.WriteBoolean("hidden", r.InitiallyHidden);
                w.WriteNumber("repeat_delay", r.KeyRepeatDelay);
                w.WriteNumber("repeat_pulse", r.KeyRepeatPulse);
                w.WriteEndObject();
            }
            return Encoding.UTF8.GetString(m.ToArray());
        }

        internal static IS2AWebPage Open(S2AWebRequest r, Action<string> message, Action<WebExitReason, string> ended)
        {
            if (r.DocumentKind != 1)
            {
                Console.Error.WriteLine($"S2A 离线网页：文档种类 {r.DocumentKind}（2 法律信息 / 3 系统数据页）宿主没有，照旧应答");
                return null;
            }
            string game = GameDir();
            string root = FindRoot(game, r.DocumentPath, out string why);
            if (root == null)
            {
                // 包里有离线网页、偏偏没有这一页才报红；整包没带（旧包 / 游戏本来没有 HtmlDocument）只记一行
                string line = $"离线网页：{why}；照旧应答 WindowClosed，游戏若反复打开这一页会卡住";
                if (!string.IsNullOrEmpty(game) && Directory.Exists(Path.Combine(game, "html"))) Red.Report(line); else Console.Error.WriteLine("S2A " + line);
                return null;
            }
            long id = Interlocked.Increment(ref _nextId);
            Page page = new(id, message, ended) { IsShown = !r.InitiallyHidden };
            Pages[id] = page;   // 先登记再发起：原生回调可能在发起返回前就到
            int rc;
            try { rc = OpenHook != null ? OpenHook(id, Json(root, r)) : NativeOpen(id, Json(root, r)); }
            catch { Pages.TryRemove(id, out _); throw; }
            if (rc != 1)
            {
                Pages.TryRemove(id, out _);
                Console.Error.WriteLine($"S2A 离线网页：平台不显示（没有网页视图或无人值守局），照旧应答：{r.DocumentPath}");
                return null;
            }
            Console.Error.WriteLine($"S2A 离线网页：显示 #{id} {r.DocumentPath}（根 {root}）");
            return page;
        }

        // 原生回调（平台界面线程）：拷出文本、转线程池交回，界面线程不碰小程序的锁
        internal static void Ended(long id, uint reason, string lastUrl)
        {
            if (!Pages.TryRemove(id, out Page p)) return;
            Console.Error.WriteLine($"S2A 离线网页：#{id} 结束，退出原因 {reason}{(string.IsNullOrEmpty(lastUrl) ? "" : "，最后 URL " + lastUrl)}");
            ThreadPool.QueueUserWorkItem(_ => p.OnEnded((WebExitReason)reason, lastUrl ?? ""));
        }

        internal static void Message(long id, string text)
        {
            if (!Pages.TryGetValue(id, out Page p)) return;
            ThreadPool.QueueUserWorkItem(_ => p.OnMessage(text ?? ""));
        }

        // 会话停 / 重启：还开着的一律收起，按游戏要求结束交回
        internal static void CloseAll()
        {
            foreach (Page p in Pages.Values) p.RequestExit();
        }

        private sealed class Page(long id, Action<string> message, Action<WebExitReason, string> ended) : IS2AWebPage
        {
            internal volatile bool IsShown;
            internal void OnMessage(string m) => message(m);
            internal void OnEnded(WebExitReason r, string url) => ended(r, url);

            public void Show()
            {
                if (!Pages.ContainsKey(id)) return;
                IsShown = true;
                if (ShowHook != null) ShowHook(id); else Native.Imports.s2a_host_web_show(id);
            }

            public void Send(string m)
            {
                if (!Pages.ContainsKey(id)) return;
                if (SendHook != null) SendHook(id, m); else NativeSend(id, m);
            }

            public void RequestExit()
            {
                if (!Pages.ContainsKey(id)) return;
                if (CloseHook != null) CloseHook(id); else Native.Imports.s2a_host_web_close(id);
                Ended(id, (uint)WebExitReason.Requested, "");
            }
        }

        private static int NativeOpen(long id, string json)
        {
            byte[] bytes = Encoding.UTF8.GetBytes(json + "\0");
            fixed (byte* p = bytes) return Native.Imports.s2a_host_web_open(id, p, &MessageCallback, &EndedCallback);
        }

        private static void NativeSend(long id, string m)
        {
            byte[] bytes = Encoding.UTF8.GetBytes(m + "\0");
            fixed (byte* p = bytes) Native.Imports.s2a_host_web_send(id, p);
        }

        // 显示中的页面要的手柄状态（输入泵每次 HID 提交调；按键位 = nn::hid::NpadButton，摇杆 ±32767）
        internal static void Pad(ulong buttons, int lx, int ly, int rx, int ry)
        {
            if (OpenHook == null) Native.Imports.s2a_host_web_pad(buttons, lx, ly, rx, ry);
        }

        [UnmanagedCallersOnly]
        private static void MessageCallback(long id, byte* utf8)
        {
            try { Message(id, utf8 == null ? "" : Marshal.PtrToStringUTF8((nint)utf8)); }
            catch (Exception e) { Console.Error.WriteLine($"S2A 离线网页消息回调异常：{e}"); }
        }

        [UnmanagedCallersOnly]
        private static void EndedCallback(long id, uint reason, byte* url)
        {
            try { Ended(id, reason, url == null ? "" : Marshal.PtrToStringUTF8((nint)url)); }
            catch (Exception e) { Console.Error.WriteLine($"S2A 离线网页结束回调异常：{e}"); }
        }
    }
}
