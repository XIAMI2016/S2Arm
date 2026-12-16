using System;

namespace Ryujinx.HLE.HOS.Applets.Browser
{
    // S2Arm 离线网页小程序（LibAppletOff 0x17，Shim Offline）的宿主接口：BrowserApplet 解析参数后经 S2AHooks.OfflineWebPage 请宿主显示游戏自带的页面
    //   （services/S2A.Services/WebPage.cs → 原生 runtime/src/web_page.c → 平台网页视图）。宿主返回 null = 这次不显示（页面不在 / 平台没有网页视图 / 无人值守局），
    //   小程序照旧答 WindowClosed（11-04 起有游戏的条款页靠它退出循环）。
    public sealed class S2AWebRequest
    {
        public string DocumentPath = "";      // TLV 0x6：HtmlDocument 内容里 html-document/ 下的相对路径，可带 ?query / #fragment
        public string CallbackUrl = "";       // TLV 0x3：页面跳到以它开头的 URL = 结束（退出原因 3，最后 URL = 那个 URL）；缺省 http://localhost/
        public uint DocumentKind = 1;         // TLV 0x7：1 = 游戏自带的 HtmlDocument；2 = 法律信息、3 = 系统数据页（宿主没有这些内容）
        public bool Session;                  // TLV 0x42：会话式（游戏与页面经交互通道互发内容消息，nn::web::OfflineWebSession）
        public bool InitiallyHidden;          // TLV 0x41 = 1：先在后台加载，游戏发「出现」系统消息（kind 0x100）后才显示
        public uint KeyRepeatDelay;           // TLV 0x1c：方向键按住后开始连发的帧数（0 = 宿主缺省）
        public uint KeyRepeatPulse;           // TLV 0x1d：连发间隔帧数（0 = 宿主缺省）
    }

    // 宿主那头的一个页面。三个方法任何线程可调，宿主自己排到界面线程
    public interface IS2AWebPage
    {
        void Show();                   // 显示开局隐藏的页面（游戏发了「出现」）
        void Send(string message);     // 游戏发给页面的内容消息（页面 window.nx.addEventListener("message") 收）
        void RequestExit();            // 游戏要求结束（ILibraryAppletAccessor.RequestExit）：宿主收起页面并以退出原因 2 回调 ended
    }
}
