using Microsoft.IO;
using Ryujinx.Common;
using Ryujinx.Common.Logging;
using Ryujinx.Common.Memory;
using Ryujinx.HLE.HOS.Services.Am.AppletAE;
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

namespace Ryujinx.HLE.HOS.Applets.Browser
{
    internal class BrowserApplet : IApplet
    {
        public event EventHandler AppletStateChanged;

        private AppletSession _normalSession;

        private CommonArguments _commonArguments;
        private List<BrowserArgument> _arguments;
        private ShimKind _shimKind;

        // S2Arm：宿主正显示的离线网页（S2AHooks.OfflineWebPage）；_pageDone = 已推回值（只推一次）
        private readonly object _pageLock = new();
        private IS2AWebPage _page;
        private bool _pageDone;
        private AppletSession _interactiveSession;

        public ResultCode Start(AppletSession normalSession, AppletSession interactiveSession)
        {
            _normalSession = normalSession;

            _commonArguments = IApplet.ReadStruct<CommonArguments>(_normalSession.Pop());

            Logger.Stub?.PrintStub(LogClass.ServiceAm, $"WebApplet version: 0x{_commonArguments.AppletVersion:x8}");

            ReadOnlySpan<byte> webArguments = _normalSession.Pop();

            (_shimKind, _arguments) = BrowserArgument.ParseArguments(webArguments);

            Logger.Stub?.PrintStub(LogClass.ServiceAm, $"Web Arguments: {_arguments.Count}");

            foreach (BrowserArgument argument in _arguments)
            {
                Logger.Stub?.PrintStub(LogClass.ServiceAm, $"{argument.Type}: {argument.GetValue()}");
            }

            // S2Arm：离线网页由宿主真显示（#2833：有游戏的启动菜单就是离线网页，答 WindowClosed 它就每十几毫秒重开）：
            //   开起来就先不回，页面结束时按退出原因 + 最后 URL 推回值、发状态变了（S2APageEnded）。宿主不显示时往下照旧
            if (_shimKind == ShimKind.Offline && S2AHooks.OfflineWebPage != null && S2AOpenPage(interactiveSession))
            {
                return ResultCode.Success;
            }

            if ((_commonArguments.AppletVersion >= 0x80000 && _shimKind == ShimKind.Web) || (_commonArguments.AppletVersion >= 0x30000 && _shimKind == ShimKind.Share))
            {
                List<BrowserOutput> result =
                [
                    new(BrowserOutputType.ExitReason, (uint)WebExitReason.ExitButton)
                ];

                _normalSession.Push(BuildResponseNew(result));
            }
            else
            {
                WebCommonReturnValue result = new()
                {
                    ExitReason = WebExitReason.ExitButton,
                };

                // S2Arm (11-04 BioShock Remastered 首次启动卡死): the host renders no web page, so an offline page answers the way a headless
                //   browser does in the yuzu lineage (DefaultWebBrowserApplet::OpenLocalWebPage → WindowClosed, last_url "http://localhost/"):
                //   the page ran to its own end and closed. BioShock loops `ShowOfflineHtmlPage(terms of service)` until GetOfflineExitReason() == 4,
                //   so ExitButton (0, the player backing out without accepting) made it reopen the page ~26k times a second and never draw a frame.
                if (_shimKind == ShimKind.Offline)
                {
                    result.ExitReason = WebExitReason.WindowClosed;
                    ReadOnlySpan<byte> lastUrl = "http://localhost/"u8;
                    lastUrl.CopyTo(result.LastUrl.AsSpan());
                    result.LastUrlSize = (ulong)lastUrl.Length;
                }

                _normalSession.Push(BuildResponseOld(result));
            }

            AppletStateChanged?.Invoke(this, null);

            return ResultCode.Success;
        }

        // ---- S2Arm 离线网页 ----
        private static string S2AText(byte[] v)
        {
            int n = Array.IndexOf(v, (byte)0);
            return Encoding.UTF8.GetString(v, 0, n < 0 ? v.Length : n);
        }

        private static uint S2AUInt(byte[] v) => v.Length >= 4 ? BitConverter.ToUInt32(v, 0) : v.Length >= 1 ? v[0] : 0u;

        internal static S2AWebRequest S2ARequest(List<BrowserArgument> arguments)
        {
            S2AWebRequest r = new();
            foreach (BrowserArgument a in arguments)
            {
                switch ((uint)a.Type)
                {
                    case 0x3: r.CallbackUrl = S2AText(a.Value); break;
                    case 0x6: r.DocumentPath = S2AText(a.Value); break;
                    case 0x7: r.DocumentKind = S2AUInt(a.Value); break;
                    case 0x1c: r.KeyRepeatDelay = S2AUInt(a.Value); break;
                    case 0x1d: r.KeyRepeatPulse = S2AUInt(a.Value); break;
                    case 0x41: r.InitiallyHidden = S2AUInt(a.Value) == 1; break;   // WebSessionBootMode：0 AllForeground、1 AllForegroundInitiallyHidden
                    case 0x42: r.Session = a.Value.Length > 0 && a.Value[0] != 0; break;   // SessionFlag（u8 bool）
                }
            }
            if (r.CallbackUrl.Length == 0) r.CallbackUrl = "http://localhost/";
            return r;
        }

        private bool S2AOpenPage(AppletSession interactiveSession)
        {
            S2AWebRequest request = S2ARequest(_arguments);
            lock (_pageLock)
            {
                _interactiveSession = interactiveSession;
                _page = S2AHooks.OfflineWebPage(request, S2APageMessage, S2APageEnded);
                if (_page == null) return false;
            }
            Logger.Info?.Print(LogClass.ServiceAm, $"S2Arm 离线网页：宿主显示 {request.DocumentPath}（回调 {request.CallbackUrl}{(request.Session ? "，会话式" : "")}{(request.InitiallyHidden ? "，开局隐藏" : "")}）");
            if (request.Session && interactiveSession != null)
            {
                interactiveSession.DataAvailable += (_, _) => S2AInteractive();
                S2AInteractive();   // 拉起前已推进来的
            }
            return true;
        }

        // 游戏 → 小程序的交互数据（libnx WebSessionMessageHeader：u32 kind、u32 数据长、8 字节保留，后接数据）：
        //   kind 0 内容消息 → 交给页面、回 AckBrowserEngine 0x1000；kind 0x100「出现」→ 显示、回 AckSystemMessage 0x1001；kind 0x1000 = 游戏应答我们发的，丢掉
        private void S2AInteractive()
        {
            AppletSession session = _interactiveSession;
            while (session != null && session.TryPop(out byte[] data))
            {
                IS2AWebPage page;
                lock (_pageLock) { if (_pageDone) return; page = _page; }
                if (data.Length < 16) continue;
                uint kind = BitConverter.ToUInt32(data, 0), size = BitConverter.ToUInt32(data, 4);
                if (kind == 0x0)
                {
                    int n = (int)Math.Min(size, (uint)(data.Length - 16)), z = Array.IndexOf(data, (byte)0, 16, n);
                    page.Send(Encoding.UTF8.GetString(data, 16, (z < 0 ? 16 + n : z) - 16));
                    session.Push(S2AAck(0x1000, data.Length));
                }
                else if (kind == 0x100)
                {
                    page.Show();
                    session.Push(S2AAck(0x1001, data.Length));
                }
            }
        }

        // 应答 0x20 字节：kind、数据长 0xC、被应答那份数据的总长（libnx _webSessionReceiveStorageHandles 按它扣队列用量）
        internal static byte[] S2AAck(uint kind, int ackedSize)
        {
            byte[] a = new byte[0x20];
            BitConverter.GetBytes(kind).CopyTo(a, 0);
            BitConverter.GetBytes(0xCu).CopyTo(a, 4);
            BitConverter.GetBytes((uint)ackedSize).CopyTo(a, 16);
            return a;
        }

        // 页面 → 游戏的内容消息：kind 0、数据 = UTF-8 + 结尾 0（libnx webSessionTryReceiveContentMessage 按长度取、末字节置 0）
        internal static byte[] S2AContent(string message)
        {
            byte[] text = Encoding.UTF8.GetBytes(message ?? "");
            byte[] m = new byte[16 + text.Length + 1];
            BitConverter.GetBytes((uint)(text.Length + 1)).CopyTo(m, 4);
            text.CopyTo(m, 16);
            return m;
        }

        private void S2APageMessage(string message)
        {
            lock (_pageLock)
            {
                if (_pageDone || _interactiveSession == null) return;
                _interactiveSession.Push(S2AContent(message));
            }
        }

        private void S2APageEnded(WebExitReason reason, string lastUrl)
        {
            WebCommonReturnValue result = new() { ExitReason = reason };
            byte[] url = Encoding.UTF8.GetBytes(lastUrl ?? "");
            int n = Math.Min(url.Length, 0xFFF);
            url.AsSpan(0, n).CopyTo(result.LastUrl.AsSpan());
            result.LastUrlSize = (ulong)n;
            lock (_pageLock)
            {
                if (_pageDone) return;
                _pageDone = true;
                _normalSession.Push(BuildResponseOld(result));
            }
            Logger.Info?.Print(LogClass.ServiceAm, $"S2Arm 离线网页：结束（退出原因 {(uint)reason}{(n > 0 ? "，最后 URL " + lastUrl : "")}）");
            AppletStateChanged?.Invoke(this, null);
        }

        public bool S2ARequestExit()
        {
            IS2AWebPage page;
            lock (_pageLock) { if (_page == null || _pageDone) return false; page = _page; }
            page.RequestExit();
            return true;
        }

        private static byte[] BuildResponseOld(WebCommonReturnValue result)
        {
            using RecyclableMemoryStream stream = MemoryStreamManager.Shared.GetStream();
            using BinaryWriter writer = new(stream);
            writer.WriteStruct(result);

            return stream.ToArray();
        }
        private byte[] BuildResponseNew(List<BrowserOutput> outputArguments)
        {
            using RecyclableMemoryStream stream = MemoryStreamManager.Shared.GetStream();
            using BinaryWriter writer = new(stream);
            writer.WriteStruct(new WebArgHeader
            {
                Count = (ushort)outputArguments.Count,
                ShimKind = _shimKind,
            });

            foreach (BrowserOutput output in outputArguments)
            {
                output.Write(writer);
            }

            writer.Write(new byte[0x2000 - writer.BaseStream.Position]);

            return stream.ToArray();
        }
    }
}
