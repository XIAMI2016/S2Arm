using System;
using System.Threading;

namespace S2A.Services.Tests
{
    public static unsafe partial class Program
    {
        // 等首拍采样回调只防挂死、不当判据（12-12：原先固定 2 秒，11-08 起每次门禁都跑、12-08 红过一次；读码生命周期无竞态，
        //   首拍要 JIT 采样循环、做一次手柄跟随与配置写入，门禁并行起 180 个服务专项进程时会慢——慢不是被测行为错）。
        //   首拍实际耗时照打，之后逼近上限可从门禁日志看出来
        private static readonly TimeSpan FirstTickGuard = TimeSpan.FromSeconds(15);   // 三处合计 45 秒，留在 services/test.sh 每进程 60 秒之内
        private static void InputLifetimeTest(bool selfOnly = false)
        {
            int calls = 0;
            var sw = new System.Diagnostics.Stopwatch();
            using var called = new ManualResetEventSlim(false);
            InputPump.TouchHook = _ => { Interlocked.Increment(ref calls); called.Set(); };
            try
            {
                if (!selfOnly)
                {
                sw.Restart();
                InputPump.Start(Host.Device);
                bool first = called.Wait(FirstTickGuard);
                Console.WriteLine($"输入泵首拍回调耗时：启动 {sw.ElapsedMilliseconds} ms");
                InputPump.Stop();
                int before = Volatile.Read(ref calls);
                called.Reset();
                sw.Restart();
                InputPump.Start(Host.Device);
                bool second = called.Wait(FirstTickGuard) && Volatile.Read(ref calls) > before;
                Console.WriteLine($"输入泵首拍回调耗时：重启 {sw.ElapsedMilliseconds} ms");
                InputPump.Stop();
                Check("输入泵停止后重启：两次均收到真实采样回调", "True / True", $"{first} / {second}");
                }

                bool rejected = false;
                called.Reset();
                InputPump.TouchHook = _ =>
                {
                    try { InputPump.Stop(); }
                    catch (InvalidOperationException) { rejected = true; }
                    called.Set();
                };
                sw.Restart();
                InputPump.Start(Host.Device);
                bool entered = called.Wait(FirstTickGuard);
                Console.WriteLine($"输入泵首拍回调耗时：自停 {sw.ElapsedMilliseconds} ms");
                InputPump.Stop();
                Check("输入泵采样回调内不能自停后释放会话", "True / True", $"{entered} / {rejected}");

                // 停泵之后迟到的声明回调（12-12）：服务线程在 Stop 摘回调前已读到委托（这里 follow 就是读到的那份），Stop 持 _followSync 复位期间
                //   它进 FollowNow 卡在这把锁上，复位完放行。不得另起采样泵、不得改已拆掉的手柄。确定性：钩子在 Stop 持锁时起服务线程，
                //   等它真的阻塞在锁上（线程状态 WaitSleepJoin）再让 Stop 往下复位；游戏只声明 Player1（不含掌机格），跟随会走到 SetPrimary
                var npads = Host.Device.Hid.Npads;
                npads.ClearSupportedPlayers(); npads.SetSupportedPlayer(Ryujinx.HLE.HOS.Services.Hid.PlayerIndex.Player1);
                InputPump.TouchHook = null;
                InputPump.Start(Host.Device);
                Action<Ryujinx.HLE.Switch> follow = Ryujinx.HLE.HOS.Services.Hid.NpadDevices.S2ASupportedChanged;
                Thread late = null; bool blocked = false;
                InputPump.TestStopLockedHook = () =>
                {
                    late = new Thread(() => follow(Host.Device)) { IsBackground = true };
                    late.Start();
                    var sw = System.Diagnostics.Stopwatch.StartNew();
                    while (!(blocked = (late.ThreadState & ThreadState.WaitSleepJoin) != 0) && sw.ElapsedMilliseconds < 10_000) Thread.Yield();
                };
                InputPump.Stop();
                InputPump.TestStopLockedHook = null;
                bool done = late != null && late.Join(10_000);
                bool zombie = InputPump.PumpRunning;
                string player = InputPump.Player.ToString();
                for (int i = 0; i < 9; i++) npads.SetSupportedPlayer((Ryujinx.HLE.HOS.Services.Hid.PlayerIndex)i);   // 还原成 Player1–8 + 掌机格都收
                Check("输入泵停止后迟到的声明回调：服务线程卡在锁上、复位后放行，不另起采样泵、主手柄不被改",
                      "True / True / False / Handheld", $"{blocked} / {done} / {zombie} / {player}");
            }
            finally
            {
                InputPump.Stop();
                InputPump.TouchHook = null;
            }
        }
    }
}
