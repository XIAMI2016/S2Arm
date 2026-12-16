// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using System;
using System.Text;

namespace S2A.Services.Tests
{
    // 域消息发给已经关掉的对象（12-13 真机：一个线程还在用存档挂载，另一个线程把它卸了，宿主读空对象整局闪退）。
    //   期望不跑被测实现：sf::cmif 模块 10、ResultTargetNotFound 说明号 261 → (261 << 9) | 10 = 0x20A0A；应答照常带域出头（出对象 0 个）；
    //   之后同一会话的请求照常：新开的对象用回空出来的号，命令成功
    public static unsafe partial class Program
    {
        [SoloTest("--domain-target-gone", Booted = true)]
        private static void DomainTargetGone()
        {
            Host.Device.System.ServiceTable.WaitServicesReady();
            Encoding.ASCII.GetBytes("sm:\0").CopyTo(new Span<byte>(_game, 4));
            uint sm = (uint)Svc(0x1F, 0, 0, (ulong)_game).Item2[1];
            Msg init = Msg.Cmif(0, Bytes(0L)); init.SendPid = true; Call(sm, init);
            uint tu = Call(sm, Msg.Cmif(1, Name8("time:u"))).Move[0];
            Msg cv = Msg.Cmif(0); cv.Type = 5;
            int root = *(int*)Call(tu, cv).Data;

            Reply Domain(Msg m, int obj, byte kind = 1)
            {
                m.Type = 6; m.DomainObject = obj; m.DomainRequestType = kind; m.Write(_tlr);
                Svc(0x21, FakeNative.CookieOf(tu));
                return kind == 2 ? default : Reply.ParseDomain(_tlr);
            }

            const uint TargetNotFound = 0x20A0A;
            Reply a = Domain(Msg.Cmif(0), root);   // GetStandardUserSystemClock → ISystemClock
            int id = *(int*)a.Data;
            Check("取一个时钟对象", "rc 0x0，出对象 1 个", $"rc 0x{a.Result:X}，出对象 {a.DomainOutCount} 个");
            Reply live = Domain(Msg.Cmif(0), id);   // ISystemClock.GetCurrentTime
            Check("对象还在：取时间", "rc 0x0", $"rc 0x{live.Result:X}");
            Domain(Msg.Cmif(0), id, 2);   // CloseVirtualHandle
            Reply gone = Domain(Msg.Cmif(0), id);
            Check("对象关掉后再取时间：回目标不存在、不闪退", $"rc 0x{TargetNotFound:X}，出对象 0 个", $"rc 0x{gone.Result:X}，出对象 {gone.DomainOutCount} 个");
            Reply never = Domain(Msg.Cmif(0), 77);
            Check("从没建过的对象号", $"rc 0x{TargetNotFound:X}", $"rc 0x{never.Result:X}");
            Reply b = Domain(Msg.Cmif(0), root);
            int nb = *(int*)b.Data;
            Check("同一会话接着用：新对象用回原号，取时间成功", $"号 {id}，rc 0x0", $"号 {nb}，rc 0x{Domain(Msg.Cmif(0), nb).Result:X}");
        }
    }
}
