using System;
using System.Collections.Generic;

namespace S2A.Services.Tests
{
    public static partial class Program
    {
        private sealed class SnapProbe : SessionTarget { public override string Name => "probe"; public override unsafe uint Process(Dispatcher d, byte* msg, int size) => 0; }
        private sealed class DomainProbe : Ryujinx.HLE.HOS.Services.IpcService, IDisposable { internal bool Closed; public void Dispose() => Closed = true; }
        // 即时存档请求日志按活对象有界（ReqTable，维护者 11-19 判据）：固定一批活对象 + 大量「开对象 → 发几条请求 → 关对象」，
        //   条目数 / 字节只随活对象数变，不随循环次数变。期望值按活对象数手算（每个活对象：建它 1 条 + 发给它 R 条），不跑被测实现推。
        //   负对照：关掉收集（Collecting = false），同样的序列条目数随循环次数涨 → 判据确实分得开
        [SoloTest("--snap-reqtable")]
        private static int SnapReqTable()
        {
            const int Live = 5, PerLive = 3, Cycles = 10000, PerCycle = 4, Bytes = 100;
            (int count, long bytes) Run(bool collecting, int cycles, Func<int, bool> live)
            {
                var t = new ReqTable { Collecting = collecting, HasLiveHandles = live };
                int seq = 0; var root = new ReqTable.Key(1, 0); t.Add(seq++, new byte[Bytes], root);   // sm 会话的建立（根，一直活着）
                for (int i = 0; i < Live; i++)
                {   // 活对象：根上一条建它的请求 + 发给它的 PerLive 条
                    int c = seq++; t.Add(c, new byte[Bytes], root); var k = new ReqTable.Key(100 + (ulong)i, 0); t.Created(c, k);
                    for (int r = 0; r < PerLive; r++) t.Add(seq++, new byte[Bytes], k);
                }
                for (int n = 0; n < cycles; n++)
                {   // 开文件：活对象 0 上一条建域对象的请求 → 发 PerCycle 条 → 关它（关的那条也发给它）
                    var owner = new ReqTable.Key(100, 0); int c = seq++; t.Add(c, new byte[Bytes], owner); var f = new ReqTable.Key(100, 1000 + n); t.Created(c, f);
                    for (int r = 0; r < PerCycle; r++) t.Add(seq++, new byte[Bytes], f);
                    t.Add(seq++, new byte[Bytes], f); t.Close(f);
                }
                return (t.Count, t.Bytes);
            }
            int want = 1 + Live * (1 + PerLive);
            var rows = new List<(string N, string E, string A)>();
            var a = Run(true, Cycles, _ => false); var b = Run(true, 10, _ => false);
            rows.Add(("① 1 万次开关后：条目 / 字节（期望按活对象手算）", $"{want} / {want * Bytes}", $"{a.count} / {a.bytes}"));
            rows.Add(("② 循环 10 次与 1 万次条目相同（不随次数涨）", $"{b.count}", $"{a.count}"));
            var c = Run(false, Cycles, _ => false);
            rows.Add(("③ 负对照：关掉收集，条目随次数涨（> 1 万）", "是", c.count > Cycles ? "是" : $"否（{c.count}）"));
            // ④ 建过还活着的句柄的请求不能删：开关循环里每次的建对象请求都建了活句柄 → 这些建的请求留着（对象收了、建它的留着）
            int first = 1 + Live * (1 + PerLive), step = 1 + PerCycle + 1;   // 每轮 = 建 1 + 发 PerCycle + 关 1，建的那条序号 = first + 轮数 × step
            var d = Run(true, 100, s => s >= first && (s - first) % step == 0);
            rows.Add(("④ 建对象那条建了还活着的句柄：留下（100 次留 100 条 + 活对象那些）", $"{want + 100}", $"{d.count}"));
            // ⑤ 会话句柄关了：它和它的域对象一起收（父对象等子对象收完再收）
            {
                var t = new ReqTable(); var root = new ReqTable.Key(1, 0); t.Add(0, new byte[Bytes], root);
                t.Add(1, new byte[Bytes], root); var s = new ReqTable.Key(7, 0); t.Created(1, s);   // 取服务建会话 7
                t.Add(2, new byte[Bytes], s); var dom = new ReqTable.Key(7, 3); t.Created(2, dom);   // 会话 7 上建域对象 3
                t.Add(3, new byte[Bytes], dom);
                t.CloseSession(7);
                rows.Add(("⑤ 会话句柄关：会话与其域对象的请求、建会话那条全收（剩根 1 条）", "1", $"{t.Count}"));
            }
            // ⑥ 句柄依赖：会话 1 上第 1 条建了句柄（日志编号 7），会话 2 上第 3 条递了它。关会话 1 → 第 1 条被钉住，4 条都在；
            //   关会话 2 → 第 3 条删掉、解钉 → 第 1 条、会话 1、建会话 1 的第 0 条一起收，0 条；解钉调用 1 次、编号 7。负对照（不登记依赖）关会话 1 后剩 2 条
            foreach (bool dep in new[] { true, false })
            {
                var unused = new List<uint>(); var t = new ReqTable { Unuse = u => unused.Add(u) }; var root = new ReqTable.Key(0, 0);
                var s1 = new ReqTable.Key(1, 0); var s2 = new ReqTable.Key(2, 0);
                t.Add(0, new byte[Bytes], root); t.Created(0, s1); t.Add(1, new byte[Bytes], s1);
                t.Add(2, new byte[Bytes], root); t.Created(2, s2); t.Add(3, new byte[Bytes], s2);
                if (dep) t.Use(3, 7, 1);
                t.CloseSession(1); int afterS1 = t.Count;
                t.CloseSession(2); int afterS2 = t.Count;
                if (dep) rows.Add(("⑥ 句柄依赖：关会话 1 后 / 关会话 2 后条数、解钉调用", "4 / 0 / 7", $"{afterS1} / {afterS2} / {string.Join(",", unused)}"));
                else rows.Add(("⑥ 负对照：不登记依赖，关会话 1 后条数", "2", $"{afterS1}"));
            }
            // ⑦ 克隆会话共用一个域：会话 7 上建的域对象 3 从克隆出来的会话 8 关 → 建它的、发给它的、关它的全收（剩根、建会话 7、克隆会话 8 三条）；
            //   两个会话都关了才收域里剩下的对象。没登记克隆关系时收不掉建它的那条：恢复时重放它，多出一个没人关的对象（写模式文件 → 提交被拒 2002-6457）
            {
                var t = new ReqTable(); var root = new ReqTable.Key(1, 0); t.Add(0, new byte[Bytes], root);
                t.Add(1, new byte[Bytes], root); var s7 = new ReqTable.Key(7, 0); t.Created(1, s7);
                t.Add(2, new byte[Bytes], s7); t.Created(2, new ReqTable.Key(8, 0)); t.Cloned(8, 7);
                var dom = new ReqTable.Key(7, 3); t.Add(3, new byte[Bytes], new ReqTable.Key(7, 1)); t.Created(3, dom);
                var viaClone = new ReqTable.Key(8, 3); t.Add(4, new byte[Bytes], viaClone); t.Add(5, new byte[Bytes], viaClone); t.Close(viaClone, 5);
                rows.Add(("⑦ 克隆会话关掉另一会话建的域对象：剩根 + 建会话 + 克隆", "3", $"{t.Count}"));
                t.Add(6, new byte[Bytes], new ReqTable.Key(8, 1)); t.Created(6, new ReqTable.Key(8, 4));
                t.CloseSession(7); rows.Add(("⑦ 原会话先关、克隆还在：域对象 4 的建立不收", "是", t.Has(6) ? "是" : "否"));
                t.CloseSession(8); rows.Add(("⑦ 两个会话都关了：只剩根", "1", $"{t.Count}"));
            }
            // ⑧ 关闭与同号重建交错：线程甲关对象 3（处理完、还没记账）→ 线程乙建出新的对象 3 并先记账 → 甲的关闭后到。
            //   期望 旧的建立（2）和那条关闭（3）收掉，新的建立（4）留着；新对象正常关掉后全收
            {
                var t = new ReqTable(); var s7 = new ReqTable.Key(7, 0); t.Add(0, new byte[Bytes], new ReqTable.Key(1, 0)); t.Created(0, s7);
                var r = new ReqTable.Key(7, 1); var dom = new ReqTable.Key(7, 3);
                t.Add(2, new byte[Bytes], r); t.Created(2, dom);
                t.Add(4, new byte[Bytes], r); t.Created(4, dom);      // 乙先记账
                t.Add(3, new byte[Bytes], dom); t.Close(dom, 3);      // 甲的关闭后到
                rows.Add(("⑧ 迟到的关闭：旧建立 / 那条关闭 / 新建立 还在不在", "否 / 否 / 是", $"{(t.Has(2) ? "是" : "否")} / {(t.Has(3) ? "是" : "否")} / {(t.Has(4) ? "是" : "否")}"));
                t.Add(5, new byte[Bytes], dom); t.Close(dom, 5);
                rows.Add(("⑧ 新对象正常关掉：只剩建会话那条", "1", $"{t.Count}"));
            }
            // ⑨ 旧快照接回：同一个号两条建立（2 是旧版漏收的、4 才是存档时开着的）→ 只留后一条
            {
                var t = new ReqTable(); var r = new ReqTable.Key(7, 1); var dom = new ReqTable.Key(7, 3);
                t.Add(2, new byte[Bytes], r); t.Add(4, new byte[Bytes], r); t.Created(2, dom, true); t.Created(4, dom, true);
                rows.Add(("⑨ 旧快照同号两条建立：先建 / 后建 还在不在", "否 / 是", $"{(t.Has(2) ? "是" : "否")} / {(t.Has(4) ? "是" : "否")}"));
                t.Add(5, new byte[Bytes], dom); t.Close(dom, 5); rows.Add(("⑨ 关掉后全收", "0", $"{t.Count}"));
            }
            // ⑩ 恢复重放时域里原号被占（IpcService.Add）：关掉占着的、号给该得的；占着的是会话根就不动，改分别的号
            {
                var add = typeof(Ryujinx.HLE.HOS.Services.IpcService).GetMethod("Add", System.Reflection.BindingFlags.Instance | System.Reflection.BindingFlags.NonPublic);
                var root = new DomainProbe(); int rootId = root.ConvertToDomain(); var old = new DomainProbe(); var next = new DomainProbe(); var last = new DomainProbe();
                int id = (int)add.Invoke(root, new object[] { old });
                try
                {
                    Ryujinx.HLE.S2AHooks.SnapForceDomainIds = new Queue<int>(new[] { id, rootId });
                    int got = (int)add.Invoke(root, new object[] { next }), got2 = (int)add.Invoke(root, new object[] { last });
                    rows.Add(("⑩ 原号被占：后一个用回原号 / 占着的关了 / 后一个没关", "是 / 是 / 否", $"{(got == id ? "是" : "否")} / {(old.Closed ? "是" : "否")} / {(next.Closed ? "是" : "否")}"));
                    rows.Add(("⑩ 占着的是会话根：根没关 / 没抢到根的号", "是 / 是", $"{(root.Closed ? "否" : "是")} / {(got2 != rootId ? "是" : "否")}"));
                }
                finally { Ryujinx.HLE.S2AHooks.SnapForceDomainIds = null; }
            }
            // ⑮ 随机序列对照直白模型：域对象建 / 发请求（有的建出活句柄）/ 句柄关 / 对象关，关闭可以迟到（号先被重新分走、记账后到）。
            //   判据（不看被测实现）：此刻开着的每个对象，建它那条和发给它的每一条都得还在日志里——少一条，恢复时重放就找不到对象
            {
                int lost = 0, late = 0, steps = 0; string lostAt = "";
                for (int seed = 1; seed <= 200; seed++)
                {
                    var rnd = new Random(seed); var handles = new HashSet<int>(); var t = new ReqTable { HasLiveHandles = handles.Contains }; int seq = 0;
                    t.Add(seq, new byte[1], new ReqTable.Key(1, 0)); t.Created(seq++, new ReqTable.Key(7, 0));
                    var open = new Dictionary<int, List<int>>(); var lateCloses = new List<(int Id, int Seq)>(); const int Ids = 4;
                    for (int i = 0; i < 400; i++, steps++)
                    {
                        int id = 2 + rnd.Next(Ids); var k = new ReqTable.Key(7, id);
                        switch (rnd.Next(6))
                        {
                            case 0: if (!open.ContainsKey(id)) { t.Add(seq, new byte[1], new ReqTable.Key(7, 1)); t.Created(seq, k); open[id] = new List<int> { seq++ }; } break;
                            case 1: case 2: if (open.TryGetValue(id, out var l)) { if (rnd.Next(3) == 0) handles.Add(seq); t.Add(seq, new byte[1], k); l.Add(seq++); } break;
                            case 3: if (handles.Count > 0) { var hs = new List<int>(handles); handles.Remove(hs[rnd.Next(hs.Count)]); } break;
                            case 4:
                                if (!open.Remove(id)) break;
                                int cs = seq++;
                                if (rnd.Next(2) == 0)
                                {   // 迟到：号放出来马上被另一条线程分走并先记账，关闭的记账后到
                                    t.Add(seq, new byte[1], new ReqTable.Key(7, 1)); t.Created(seq, k); open[id] = new List<int> { seq++ }; lateCloses.Add((id, cs)); late++;
                                }
                                else { t.Add(cs, new byte[1], k); t.Close(k, cs); }
                                break;
                            case 5: break;
                        }
                        if (lateCloses.Count > 0 && rnd.Next(2) == 0) { var (lid, ls) = lateCloses[0]; lateCloses.RemoveAt(0); var lk = new ReqTable.Key(7, lid); t.Add(ls, new byte[1], lk); t.Close(lk, ls); }
                        foreach (var kv in open) foreach (int s in kv.Value) if (!t.Has(s)) { lost++; if (lostAt == "") lostAt = $"种子 {seed} 第 {i} 步 对象 {kv.Key} 少第 {s} 条（建它的是 {kv.Value[0]}）"; }
                    }
                }
                rows.Add(($"⑮ 随机 200 组 {steps} 步（迟到的关闭 {(late > 1000 ? "超过 1000" : late.ToString())} 次）：开着的对象缺的请求", "0", lost == 0 ? "0" : $"{lost}；{lostAt}"));
            }
            // ⑪ 会话号关了会分给别的会话：克隆 8 先关、号 8 给了无关会话 → 它的域对象 3 与会话 7 的域对象 3 是两个，7 的建立（3）和 8 的建立（6）都留着；
            //   会话 7（域的最早会话）先关、克隆 8 还在、号 7 给了无关会话 → 8 的域对象 3 的建立（3）与 7 的（6）都留着，从 8 关掉只收它自己
            foreach (bool rootFirst in new[] { false, true })
            {
                var t = new ReqTable(); var root = new ReqTable.Key(1, 0); t.Add(0, new byte[Bytes], root);
                t.Add(1, new byte[Bytes], root); t.Created(1, new ReqTable.Key(7, 0));
                t.Add(2, new byte[Bytes], new ReqTable.Key(7, 0)); t.Created(2, new ReqTable.Key(8, 0)); t.Cloned(8, 7);
                t.Add(3, new byte[Bytes], new ReqTable.Key(7, 1)); t.Created(3, new ReqTable.Key(7, 3));
                ulong gone = rootFirst ? 7ul : 8ul, left = rootFirst ? 8ul : 7ul;
                t.CloseSession(gone);
                t.Add(5, new byte[Bytes], root); t.Created(5, new ReqTable.Key(gone, 0));
                t.Add(6, new byte[Bytes], new ReqTable.Key(gone, 1)); t.Created(6, new ReqTable.Key(gone, 3));
                string w = rootFirst ? "最早会话" : "克隆会话";
                rows.Add(($"⑪ {w}先关、号给了无关会话：两个域的对象 3 都在", "是 / 是", $"{(t.Has(3) ? "是" : "否")} / {(t.Has(6) ? "是" : "否")}"));
                t.Add(7, new byte[Bytes], new ReqTable.Key(left, 3)); t.Close(new ReqTable.Key(left, 3), 7);
                rows.Add(($"⑪ {w}先关：从剩下的会话关对象 3，只收它自己的", "否 / 是", $"{(t.Has(3) ? "是" : "否")} / {(t.Has(6) ? "是" : "否")}"));
            }
            // ⑫ 恢复自旧快照（元数据没有克隆关系）：日志里会话 7 的克隆请求（序号 2，CMIF 控制命令 2）建出会话 8 → 恢复后会话 7 上建的域对象 3 从 8 关掉，建它的那条收掉。
            //   期望 收掉；负对照（不推克隆关系）留着
            foreach (bool infer in new[] { true, false })
            {
                byte[] Req(int seq, ulong cookie, ushort type, uint cmd)
                {
                    var m = new System.IO.MemoryStream(); var w = new System.IO.BinaryWriter(m);
                    w.Write(1u); w.Write(seq); w.Write(0u); w.Write(cookie); w.Write((long)cmd); w.Write("svc"); w.Write(0x20);
                    var msg = new byte[0x20]; BitConverter.TryWriteBytes(msg, (uint)type); w.Write(msg); w.Write(0); w.Flush(); return m.ToArray();
                }
                var log = new System.IO.MemoryStream(); var lw = new System.IO.BinaryWriter(log);
                lw.Write(Req(1, 1, 4, 0)); lw.Write(Req(2, 7, 5, 2)); lw.Write(Req(3, 7, 4, 8));
                lw.Write(7u); lw.Write(0); lw.Write(3);   // EntMeta 与条数；每条：序号、目标（会话、对象）、建出的、句柄依赖 0 / 0
                void M(int seq, ulong tc, int to, ulong cc, int co) { lw.Write(seq); lw.Write(tc); lw.Write(to); lw.Write(1); lw.Write(cc); lw.Write(co); lw.Write(0); lw.Write(0); }
                M(1, 1, 0, 7, 0); M(2, 7, 0, 8, 0); M(3, 7, 1, 7, 3);
                lw.Write(0); lw.Flush();   // 已关的 0 个；旧快照到此为止
                SnapLog.CloneInfer = infer; var t = SnapLog.Table; t.HasLiveHandles = _ => false; t.Unuse = _ => { }; t.Forget = _ => { };
                string man = System.IO.Directory.CreateTempSubdirectory("s2a_snapfrom").FullName;
                System.IO.File.WriteAllText(System.IO.Path.Combine(man, "manifest.tsv"), "版本\t1\n构建号\tzz\n宿主二进制\t0123456789abcdef\n");
                rows.Add(("⑭ 快照说明：不带克隆关系的旧快照、清单里有宿主指纹", "快照宿主 0123456789ab，不带克隆关系", SnapLog.SnapFrom(man, log.ToArray())));
                System.IO.Directory.Delete(man, true);
                SnapLog.RebuildTable(log.ToArray());
                bool had = t.Has(3); t.Add(9, new byte[Bytes], new ReqTable.Key(8, 3)); t.Close(new ReqTable.Key(8, 3), 9);
                rows.Add(($"⑫ 旧快照恢复后从克隆会话关域对象（{(infer ? "推克隆关系" : "负对照：不推")}）：恢复时在 / 关后还在", infer ? "是 / 否" : "是 / 是", $"{(had ? "是" : "否")} / {(t.Has(3) ? "是" : "否")}"));
            }
            SnapLog.CloneInfer = true;
            // ⑬ 恢复局：会话号按原号放（2–9），不推进分配游标 → 关掉 8，下一个新会话马上拿到 8（真 Dispatcher 分配）。元数据带克隆关系（8 → 7）。
            //   会话 8 先建域对象 3；关 8 后这个号给了无关会话，它再建域对象 3 → 原来那条（3）与新的（6）都在；元数据里关了的克隆还留着关系（旧格式存坏的）一样
            {
                var disp = (Dispatcher)System.Runtime.CompilerServices.RuntimeHelpers.GetUninitializedObject(typeof(Dispatcher));
                void Set(string f, object v) => typeof(Dispatcher).GetField(f, System.Reflection.BindingFlags.Instance | System.Reflection.BindingFlags.NonPublic).SetValue(disp, v);
                Set("_sessionLock", new object()); Set("_sessions", new SessionTarget[16]);
                disp.SnapForceCookies = new Queue<ulong>(new ulong[] { 2, 3, 4, 5, 6, 7, 8, 9 });
                for (int i = 0; i < 8; i++) disp.AddSession(new SnapProbe());
                disp.SnapForceCookies = null; ulong got1 = disp.AddSession(new SnapProbe()); disp.RemoveSession(8); ulong again = disp.AddSession(new SnapProbe());
                rows.Add(("⑬ 恢复后新会话的号：先拿空着的 1、关 8 后马上拿回 8", "1 / 8", $"{got1} / {again}"));
            }
            foreach (bool stale in new[] { false, true })
            {
                byte[] Req(int seq, ulong cookie, ushort type, uint cmd)
                {
                    var m = new System.IO.MemoryStream(); var w = new System.IO.BinaryWriter(m);
                    w.Write(1u); w.Write(seq); w.Write(0u); w.Write(cookie); w.Write((long)cmd); w.Write("svc"); w.Write(0x20);
                    var msg = new byte[0x20]; BitConverter.TryWriteBytes(msg, (uint)type); w.Write(msg); w.Write(0); w.Flush(); return m.ToArray();
                }
                var log = new System.IO.MemoryStream(); var lw = new System.IO.BinaryWriter(log);
                lw.Write(Req(1, 1, 4, 0)); lw.Write(Req(2, 7, 5, 2)); lw.Write(Req(3, 7, 4, 8));
                lw.Write(7u); lw.Write(0); lw.Write(3);
                void M(int seq, ulong tc, int to, ulong cc, int co) { lw.Write(seq); lw.Write(tc); lw.Write(to); lw.Write(1); lw.Write(cc); lw.Write(co); lw.Write(0); lw.Write(0); }
                M(1, 1, 0, 7, 0); M(2, 7, 0, 8, 0); M(3, 7, 1, 7, 3);
                lw.Write(0);
                lw.Write(1); lw.Write(8ul); lw.Write(7ul);   // 克隆关系：8 → 7
                lw.Write(1); lw.Write(7ul); lw.Write(stale ? 1 : 2); lw.Write(7ul); if (!stale) lw.Write(8ul);   // 组里还开着的会话
                lw.Flush();
                rows.Add(("⑭ 快照说明：带克隆关系的新快照、没有清单", "快照宿主 读不出，带克隆关系", SnapLog.SnapFrom("/nonexistent-s2a", log.ToArray())));
                var t = SnapLog.Table; SnapLog.RebuildTable(log.ToArray());
                t.CloseSession(8);
                t.Add(5, new byte[Bytes], new ReqTable.Key(1, 0)); t.Created(5, new ReqTable.Key(8, 0));
                t.Add(6, new byte[Bytes], new ReqTable.Key(8, 1)); t.Created(6, new ReqTable.Key(8, 3));
                rows.Add(($"⑬ 恢复局刚关的号 8 马上再用（元数据{(stale ? "残留已关的克隆" : "正常")}）：旧域对象 3 的建立 / 新的建立", "是 / 是", $"{(t.Has(3) ? "是" : "否")} / {(t.Has(6) ? "是" : "否")}"));
            }
            // ⑯ 入参递的域对象（D-V8KC：建 IStorage → 写 → PushInData 推给小程序 → 关 IStorage；恢复重放 PushInData 时入参取不到、空指针崩）。
            //   会话 7：第 1 条建小程序访问器 A=(7,5)，第 2 条建 S=(7,6)，第 3 条写 S，第 4 条发给 A、入参递 S，第 5 条关 S。
            //   期望（手算）：S 关了但第 4 条还在 → 建 S 的 2、写的 3、关的 5 都留着；负对照（不登记入参）建 S 的 2 被收。之后关 A（第 9 条）→ 只剩建会话的 0
            foreach (bool pin in new[] { true, false })
            {
                var t = new ReqTable(); var s7 = new ReqTable.Key(7, 0); var c1 = new ReqTable.Key(7, 1); var A = new ReqTable.Key(7, 5); var S = new ReqTable.Key(7, 6);
                t.Add(0, new byte[Bytes], new ReqTable.Key(1, 0)); t.Created(0, s7);
                t.Add(1, new byte[Bytes], c1); t.Created(1, A); t.Add(2, new byte[Bytes], c1); t.Created(2, S); t.Add(3, new byte[Bytes], S);
                t.Add(4, new byte[Bytes], A); if (pin) t.Ref(4, S);
                t.Add(5, new byte[Bytes], S); t.Close(S, 5);
                string kept = $"{(t.Has(2) ? "是" : "否")} / {(t.Has(3) ? "是" : "否")} / {(t.Has(5) ? "是" : "否")}";
                if (!pin) { rows.Add(("⑯ 负对照：不登记入参，关 S 后建 S 的那条", "否", t.Has(2) ? "是" : "否")); continue; }
                rows.Add(("⑯ 关 S、PushInData 还在：建 S / 写 S / 关 S 还在不在", "是 / 是 / 是", kept));
                t.Add(9, new byte[Bytes], A); t.Close(A, 9);
                rows.Add(("⑯ 再关 A（PushInData 跟着收）：S 跟着收，剩建会话 1 条", "1", $"{t.Count}"));
            }
            // ⑯ 号被重新分走：S 关了还被第 4 条递着，第 6 条又建出新的 (7,6)、第 7 条写它、第 8 条关它 → 新的那三条收掉，旧 S 的 2 / 3 / 5 照样留着；
            //   关 A 之后全收（剩 1 条）
            {
                var t = new ReqTable(); var s7 = new ReqTable.Key(7, 0); var c1 = new ReqTable.Key(7, 1); var A = new ReqTable.Key(7, 5); var S = new ReqTable.Key(7, 6);
                t.Add(0, new byte[Bytes], new ReqTable.Key(1, 0)); t.Created(0, s7);
                t.Add(1, new byte[Bytes], c1); t.Created(1, A); t.Add(2, new byte[Bytes], c1); t.Created(2, S); t.Add(3, new byte[Bytes], S);
                t.Add(4, new byte[Bytes], A); t.Ref(4, S); t.Add(5, new byte[Bytes], S); t.Close(S, 5);
                t.Add(6, new byte[Bytes], c1); t.Created(6, S); t.Add(7, new byte[Bytes], S); t.Add(8, new byte[Bytes], S); t.Close(S, 8);
                rows.Add(("⑯ 同号重建再关：旧 S 的 2/3/5 ｜ 新的 6/7/8", "是是是 ｜ 否否否",
                    $"{(t.Has(2) ? "是" : "否")}{(t.Has(3) ? "是" : "否")}{(t.Has(5) ? "是" : "否")} ｜ {(t.Has(6) ? "是" : "否")}{(t.Has(7) ? "是" : "否")}{(t.Has(8) ? "是" : "否")}"));
                t.Add(9, new byte[Bytes], A); t.Close(A, 9);
                rows.Add(("⑯ 同号重建后关 A：剩 1 条", "1", $"{t.Count}"));
            }
            // ⑯ 存档 → 恢复：元数据带上入参引用，恢复局里 S 照样被第 4 条钉着（建 S 的 2 在）；之后关 A 全收（剩 1 条）。负对照：元数据截掉入参那段（旧快照形态）→ 2 被收
            foreach (bool withRefs in new[] { true, false })
            {
                byte[] Req(int seq, ulong cookie)
                {
                    var m = new System.IO.MemoryStream(); var w = new System.IO.BinaryWriter(m);
                    w.Write(1u); w.Write(seq); w.Write(0u); w.Write(cookie); w.Write(0L); w.Write("svc"); w.Write(0x20);
                    var msg = new byte[0x20]; BitConverter.TryWriteBytes(msg, 4u); w.Write(msg); w.Write(0); w.Flush(); return m.ToArray();
                }
                var a0 = new ReqTable(); var s7 = new ReqTable.Key(7, 0); var c1 = new ReqTable.Key(7, 1); var A = new ReqTable.Key(7, 5); var S = new ReqTable.Key(7, 6);
                a0.Add(0, new byte[1], new ReqTable.Key(1, 0)); a0.Created(0, s7);
                a0.Add(1, new byte[1], c1); a0.Created(1, A); a0.Add(2, new byte[1], c1); a0.Created(2, S); a0.Add(3, new byte[1], S);
                a0.Add(4, new byte[1], A); a0.Ref(4, S); a0.Add(5, new byte[1], S); a0.Close(S, 5);
                var log = new System.IO.MemoryStream(); var lw = new System.IO.BinaryWriter(log);
                foreach (int q in new[] { 0, 1, 2, 3, 4, 5 }) lw.Write(Req(q, q == 0 ? 1ul : 7ul));
                lw.Write(7u); lw.Write(0); lw.Flush();
                var meta = new System.IO.MemoryStream(); var mw = new System.IO.BinaryWriter(meta); a0.WriteMeta(mw); mw.Flush();
                byte[] full = meta.ToArray(); int refLen = 4 + 4 + 4 + 12;   // 入参段在元数据最末：条数 1、序号、个数 1、（会话 8 字节、对象号 4 字节）
                byte[] body = withRefs ? full : full[..^refLen];
                lw.Write(body); lw.Flush();
                var t = SnapLog.Table; t.HasLiveHandles = _ => false; t.Unuse = _ => { }; t.Forget = _ => { };
                SnapLog.RebuildTable(log.ToArray());
                bool had = t.Has(2);
                if (!withRefs) { rows.Add(("⑯ 负对照：元数据没有入参段（旧快照），恢复后建 S 的那条", "否", had ? "是" : "否")); continue; }
                rows.Add(("⑯ 存档 → 恢复：恢复局里建 S 的那条还在", "是", had ? "是" : "否"));
                t.Add(9, new byte[Bytes], A); t.Close(A, 9);
                rows.Add(("⑯ 恢复局关 A：剩 1 条", "1", $"{t.Count}"));
            }
            // ⑯ 认入参：CMIF 域消息（类型 4、无描述符、原始数据 16 字）域头 类型 1 / 入参 1 个 / 数据段 0x10 / 目标对象 5，入参对象号 6 接在域头 + 数据段之后
            //   期望 [6]；负对照 入参个数写 0 → []；关域对象（域头类型 2）→ []
            foreach ((byte dt, byte cnt, string expIds, string what) in new[] { ((byte)1, (byte)1, "6", "入参 1 个"), ((byte)1, (byte)0, "", "负对照：入参 0 个"), ((byte)2, (byte)1, "", "关域对象") })
            {
                var msg = new byte[0x50]; BitConverter.TryWriteBytes(msg.AsSpan(0), 4u); BitConverter.TryWriteBytes(msg.AsSpan(4), 16u);
                msg[16] = dt; msg[17] = cnt; BitConverter.TryWriteBytes(msg.AsSpan(18), (ushort)0x10); BitConverter.TryWriteBytes(msg.AsSpan(20), 5); BitConverter.TryWriteBytes(msg.AsSpan(48), 6);
                List<int> ids = null; unsafe { fixed (byte* m = msg) SnapLog.InObjects(m, msg.Length, ref ids); }
                rows.Add(($"⑯ 认入参（{what}）", expIds, ids == null ? "" : string.Join(",", ids)));
            }
            int failures = 0;
            foreach ((string n, string e, string ac) in rows) { bool ok = e == ac; if (!ok) failures++; Console.WriteLine($"{(ok ? "✓" : "✗")} {n}：{e} → {ac}"); }
            return failures == 0 ? 0 : 1;
        }
    }
}
