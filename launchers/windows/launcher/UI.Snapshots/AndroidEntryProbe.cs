// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 安卓入口（0.7.0 开放安卓 Beta）：全新窗口按真实按钮点，期望手写（中文界面）：
//   ① 游戏库「导出…」：没做过 iPhone 版的款 → 出包页（build，平台卡有安卓）；做过 iPhone 版的款 → 导出确认页（exportgame，同 Mac homePrimary）
//     游戏卡上只有「更新」「导出…」，没有第二个出包按钮；两页最上面都是同一排平台卡，排在这款的其它选项前面
//   ⑥ 导出确认页默认选 iPhone / iPad（签名、出法、装到哪台），没有安卓那一组；点安卓卡 → 只剩安卓那一组；点回来照旧；点 Apple TV → 出包页、只勾 Apple TV
//   ② 欢迎页「下一步」→ 出包页（build），不是只有 iPhone 设备的导出确认页
//   ③ 批量出包清单：每款有「安卓（Beta）」勾选、表头有「全选 安卓（Beta）」；全选后批次条目每款带 android；勾了安卓有选手机行和
//      「这批每一款都会推到这台手机 / 推送卡住时两个文件已出好」的说明；选了手机，编排计划顶层带 androidSerial
//   ⑤ 设置 › 存放位置有「安卓包」一行：没出过写「还没出过」，出过列出 <库>/Android 文件夹
//   ④ 批量出完：安卓结果行写「安卓（Beta）」（不再被写成 Mac）；安卓出好没推上（android_install_failed）写「已出好，没推到手机」、不画红叉，
//      两种都给「在资源管理器中显示」
// 负对照：OpenExportOrBuild 换回一律 OpenExport → ①「没做过」不通；StartOneClick 换回 OpenExport → ② 不通；BatchRow 不带 android → ③ 不通。
//   调用方核退出码 0 和末行「✓」。
using System.Reflection;
using System.Text.Json;
using Avalonia.Controls;
using Avalonia.Headless;
using Avalonia.Interactivity;
using Avalonia.Threading;
using Avalonia.VisualTree;
using S2Arm.Launcher;
using S2Arm.Launcher.Protocol;

static class AndroidEntryProbe
{
    const BindingFlags F = BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Public;

    static LibraryGame Game(string id, string name, bool iphoneReady) => new(id, name, "v1.0.0", "", false, [], iphoneReady, null, false,
        [new("base", id, 917504, "v1.0.0", 1_000_000_000L, "")]);

    public static int Run(string outDir)
    {
        Directory.CreateDirectory(outDir);
        var fresh = Game("0100AAAA00000000", "Alpha Probe Game", false);
        var ready = Game("0100BBBB00000000", "Beta Probe Game", true);
        int fails = 0, total = 0;
        void Case(string name, Action<EnvironmentWindow> body, double width = 1280)
        {
            total++;
            Exception? error = null;
            DispatcherUnhandledExceptionEventHandler trap = (_, e) => { error ??= e.Exception; e.Handled = true; };
            Dispatcher.UIThread.UnhandledException += trap;
            var w = new EnvironmentWindow { Width = width, Height = 900 };
            try
            {
                w.Show(); Dispatcher.UIThread.RunJobs();
                Set(w, "language", "zh-Hans");
                Set(w, "catalog", new LibraryCatalog([fresh, ready], true, "密钥已就绪"));
                Set(w, "connectedFolder", Path.Combine(outDir, "library")); Set(w, "libraryId", "probe-library");
                Set(w, "androidProbed", true);   // 不起 androidDevices 作业：手机列表由用例摆
                Set(w, "androidEnabled", true);
                body(w);
            }
            catch (Exception e) { error ??= e is TargetInvocationException { InnerException: { } inner } ? inner : e; }
            finally { Dispatcher.UIThread.UnhandledException -= trap; try { w.Close(); Dispatcher.UIThread.RunJobs(); } catch (Exception) { } }
            if (error is null) Console.WriteLine("通 " + name);
            else { fails++; Console.WriteLine($"不通 {name}：{error.GetType().Name}: {error.Message}"); }
        }

        foreach (var (game, want) in new[] { (fresh, "build"), (ready, "exportgame") })
            Case($"游戏库「导出…」·{(game.IphoneReady ? "做过" : "没做过")} iPhone 版 → {want}", w =>
            {
                Set(w, "selectedGame", game.Id); Set(w, "page", "library"); Render(w);
                if (Buttons(w).Any(b => Text(b) == "出包…")) throw new InvalidOperationException("游戏卡上还有「出包…」");
                Click(w, "library.hero.export");
                var page = (string)Get(w, "page")!;
                if (page != want) throw new InvalidOperationException($"进了 {page}，应进 {want}");
                if (!Ids(w).Contains("export.platform.android")) throw new InvalidOperationException("没有安卓卡");
                // 平台卡在最上面：它的上沿高于这一页别的选项（出包页 = 存放位置下面的开始按钮，导出确认页 = 签名那一组）
                double Top(string id) => Avalonia.VisualExtensions.TranslatePoint(w.GetVisualDescendants().OfType<Control>().First(c => Id(c) == id), new Avalonia.Point(0, 0), w)!.Value.Y;
                Dispatcher.UIThread.RunJobs();
                var below = want == "build" ? "export.start" : "exportgame.sign";
                if (Top("export.platform.ios") >= Top(below)) throw new InvalidOperationException($"平台卡不在 {below} 上面");
                Shot(w, "export_platform_first_" + want);
            });

        Case("欢迎页「下一步」→ 出包页", w =>
        {
            Set(w, "report", EnvironmentReport.Parse("{\"schema\":1,\"ready\":true,\"checks\":[{\"id\":\"host\",\"name\":\"Windows 64位\",\"status\":\"ok\",\"ok\":true,\"message\":\"就绪\",\"code\":null,\"action\":null}]}", 0));
            Set(w, "welcomeGameId", fresh.Id); Set(w, "page", "library"); Render(w);
            var next = T(w, "welcome.export");
            (Buttons(w).FirstOrDefault(b => Text(b) == next) ?? throw new InvalidOperationException("找不到「" + next + "」")).RaiseEvent(new RoutedEventArgs(Button.ClickEvent));
            Dispatcher.UIThread.RunJobs();
            var page = (string)Get(w, "page")!;
            if (page != "build" || (string?)Get(w, "selectedGame") != fresh.Id) throw new InvalidOperationException($"进了 {page}（{Get(w, "selectedGame")}），应进这款的出包页 build");
            Shot(w, "android_entry_welcome_next_build");
        });

        Case("批量出包·安卓（Beta）一栏、全选、选手机、计划带 androidSerial", w =>
        {
            Set(w, "androidPhones", new List<(string Serial, string State, string Model)> { ("R5CT00PROBE", "device", "Pixel Probe") });
            w.GetType().GetMethod("OpenBatch", F)!.Invoke(w, [new List<string> { fresh.Id, ready.Id }, new List<ImportOutcome.Unrecognized>()]);
            Render(w);
            var problems = new List<string>();
            foreach (var g in new[] { fresh, ready })
                if (!Ids(w).Contains("batch.android." + g.Id)) problems.Add("没有 " + g.Name + " 的安卓勾选");
            if (!Ids(w).Contains("batch.all.android")) problems.Add("表头没有「全选 安卓（Beta）」");
            if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
            Click(w, "batch.all.android");
            var entries = (System.Collections.IEnumerable)w.GetType().GetMethod("BatchDraftEntries", F)!.Invoke(w, [])!;
            var platforms = entries.Cast<BatchClient.Entry>().Select(e => string.Join("+", e.Platforms)).ToList();
            if (platforms.Count != 2 || platforms.Any(p => !p.Split('+').Contains("android"))) throw new InvalidOperationException("全选安卓后批次条目：" + string.Join(" / ", platforms));
            if (!Ids(w).Contains("batch.android.serial") || !Texts(w).Contains(T(w, "batch.android.serial"))) throw new InvalidOperationException("勾了安卓却没写「每一款都推到这台手机 / 卡住时文件已出好」");
            if (!Ids(w).Contains("export.android")) throw new InvalidOperationException("勾了安卓却没有选手机那一行");
            Shot(w, "android_entry_batch_draft");
            Set(w, "batchAndroidSerial", "R5CT00PROBE");
            var plan = (Dictionary<string, object?>)w.GetType().GetMethod("BatchExportPlan", F)!.Invoke(w, [])!;
            if (plan.GetValueOrDefault("source") as string != "batch" || plan.GetValueOrDefault("androidSerial") as string != "R5CT00PROBE")
                throw new InvalidOperationException("编排计划：" + JsonSerializer.Serialize(plan));
        });

        Case("批量出完·安卓结果行与「已出好，没推到手机」", w =>
        {
            var outcome = BatchClient.Read(JsonDocument.Parse("""
{"batch":{"schema":1,"location":null,"paused":null,"items":[
 {"gameId":"0100AAAA00000000","name":"Alpha Probe Game","platforms":["iphone","android"],"results":{"iphone":{"state":"completed","output":"/tmp/a.ipa"},"android":{"state":"completed","output":"/tmp/lib/Android/0100AAAA00000000"}}},
 {"gameId":"0100BBBB00000000","name":"Beta Probe Game","platforms":["android"],"results":{"android":{"state":"failed","message":"安卓包已出好，装到手机没成功。","code":"android_install_failed"}}}]},
 "next":null,"summary":{"total":2,"completed":2,"failed":0,"cancelled":0,"pending":0,"unsent":1,"done":true}}
""").RootElement.Clone());
            Set(w, "batchState", outcome.State ?? throw new InvalidOperationException("批次夹具读不出：" + outcome.Error));
            w.GetType().GetMethod("Navigate", F, [typeof(string)])!.Invoke(w, ["batch"]); Dispatcher.UIThread.RunJobs();
            var texts = Texts(w);
            var android = T(w, "batch.android");
            var problems = new List<string>();
            if (!texts.Any(t => t.StartsWith(android + " · " + T(w, "batch.state.completed")))) problems.Add("出好的安卓行没写「" + android + " · 完成」");
            if (texts.Any(t => t.StartsWith("Mac · "))) problems.Add("有平台被写成 Mac");
            if (!texts.Any(t => t.StartsWith(android + " · " + T(w, "batch.android.unsent")))) problems.Add("推送没成的行没写「已出好，没推到手机」");
            if (texts.Contains("✕")) problems.Add("推送没成画了红叉");
            if (!Ids(w).Contains("batch.summary.unsent")) problems.Add("汇总没单列「没推到手机」");
            if (!texts.Any(t => t.StartsWith(T(w, "batch.summary").Replace("{0}", "2").Replace("{1}", "2").Replace("{2}", "0")))) problems.Add("汇总没按「2 款出好、0 款失败」写");
            foreach (var g in new[] { fresh, ready })
                if (!Ids(w).Contains("batch.android.reveal." + g.Id)) problems.Add(g.Name + " 没有「在资源管理器中显示」");
            if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
            Shot(w, "android_entry_batch_done");
        });

        Case("设置 › 存放位置·安卓包一行", w =>
        {
            var lib = Path.Combine(outDir, "library");
            Directory.CreateDirectory(lib);
            if (Directory.Exists(Path.Combine(lib, "Android"))) Directory.Delete(Path.Combine(lib, "Android"), true);
            void Open() { w.GetType().GetMethod("Navigate", F, [typeof(string)])!.Invoke(w, ["settings"]); Dispatcher.UIThread.RunJobs(); }
            Open();
            if (!Texts(w).Contains(T(w, "settings.locations.android")) || !Texts(w).Contains(T(w, "settings.locations.android_none")))
                throw new InvalidOperationException("没出过安卓包：没有「安卓包」一行或没写「还没出过」");
            Directory.CreateDirectory(Path.Combine(lib, "Android", fresh.Id));
            Render(w);
            if (Texts(w).Contains(T(w, "settings.locations.android_none")) || !Texts(w).Any(t => t.Contains(Path.Combine(lib, "Android"))))
                throw new InvalidOperationException("出过安卓包：还写「还没出过」或没列出 Android 文件夹");
            Shot(w, "android_entry_settings_locations");
        });

        Case("导出确认页：最上面选平台，选哪个只出哪个的选项", w =>
        {
            w.GetType().GetMethod("OpenExport", F)!.Invoke(w, [ready, null, null]); Dispatcher.UIThread.RunJobs(); Render(w);
            string[] Seen() => new[] { "exportgame.sign", "exportgame.layout", "exportgame.devices", "exportgame.start", "exportgame.android" }.Where(Ids(w).Contains).ToArray();
            string[] iphone = ["exportgame.sign", "exportgame.layout", "exportgame.devices", "exportgame.start"];
            if (!Seen().SequenceEqual(iphone)) throw new InvalidOperationException("刚打开：" + string.Join("、", Seen()));
            Click(w, "export.platform.android"); Render(w);
            if (!Seen().SequenceEqual(["exportgame.android"])) throw new InvalidOperationException("选安卓：" + string.Join("、", Seen()));
            Click(w, "export.platform.ios"); Render(w);
            if (!Seen().SequenceEqual(iphone)) throw new InvalidOperationException("选回 iPhone：" + string.Join("、", Seen()));
            Click(w, "export.platform.tvos");
            if ((string)Get(w, "page")! != "build" || !(bool)Get(w, "exportTv")! || (bool)Get(w, "exportIos")! || (bool)Get(w, "exportAndroid")!)
                throw new InvalidOperationException($"选 Apple TV：页 {Get(w, "page")}，TV {Get(w, "exportTv")} / iPhone {Get(w, "exportIos")} / 安卓 {Get(w, "exportAndroid")}");
        });

        Case("导出确认页·安卓（Beta）一组：出安卓包只出安卓、带选的手机", w =>
        {
            Set(w, "androidPhones", new List<(string Serial, string State, string Model)> { ("R5CT00PROBE", "device", "Pixel Probe") });
            w.GetType().GetMethod("OpenExport", F)!.Invoke(w, [ready, null, null]); Dispatcher.UIThread.RunJobs(); Render(w);
            if ((string)Get(w, "page")! != "exportgame") throw new InvalidOperationException("没进导出确认页");
            Click(w, "export.platform.android"); Render(w);
            if (!Ids(w).Contains("exportgame.android") || !Texts(w).Contains(T(w, "exportgame.android.only_note"))) throw new InvalidOperationException("导出确认页没有安卓一组 / 说明");
            Shot(w, "exportgame_android");
            var only = (System.Collections.IDictionary)Get(w, "androidOnly")!;
            only[ready.Id] = "R5CT00PROBE";
            var plan = (Dictionary<string, object?>)w.GetType().GetMethod("PackPlan", F)!.Invoke(w, [ready, false])!;
            var items = JsonSerializer.Serialize(plan);
            if (!items.Contains("\"platforms\":[\"android\"]") || plan.GetValueOrDefault("androidSerial") as string != "R5CT00PROBE" || only.Contains(ready.Id))
                throw new InvalidOperationException("只出安卓的计划：" + items);
            Set(w, "readAndroidPhonesOverride", (Func<Task>)(() => Task.CompletedTask));   // 现读手机列表：读回的还是这一台
            Click(w, "exportgame.android.start");
            if ((string)Get(w, "page")! != "progress" || ((LibraryGame?)Get(w, "packGame"))?.Id != ready.Id) throw new InvalidOperationException($"点「出安卓包」后进了 {Get(w, "page")}，出的是 {((LibraryGame?)Get(w, "packGame"))?.Id}");
        });

        // 导出确认页「出安卓包」和详情区「更新这款」走同一个 ExportAndroidAsync：手机列表还没读出来就点，点下时现读、照样推（不留第二条路）。
        //   负对照：确认页按钮退回 StartAndroidExport(game, AndroidPhone) → 现读 0 次、只出不推
        Case("导出确认页「出安卓包」点下时现读手机列表：列表没读出来也推", w =>
        {
            Set(w, "androidPhones", new List<(string Serial, string State, string Model)>());   // 还没读出来
            w.GetType().GetMethod("OpenExport", F)!.Invoke(w, [ready, null, null]); Dispatcher.UIThread.RunJobs(); Render(w);
            Click(w, "export.platform.android"); Render(w);
            Set(w, "androidPhones", new List<(string Serial, string State, string Model)>());   // 进页那次读取也还没回来
            var reads = 0;
            Set(w, "readAndroidPhonesOverride", (Func<Task>)(() =>
            {
                reads++;
                Set(w, "androidPhones", new List<(string Serial, string State, string Model)> { ("R5CT00PROBE", "device", "Pixel Probe") });
                return Task.CompletedTask;
            }));
            Set(w, "batchRunning", true);   // 一批在出：这一单排队，排队记录里看得到推哪台
            Click(w, "exportgame.android.start");
            Dispatcher.UIThread.RunJobs();
            var only = (System.Collections.IDictionary)Get(w, "androidOnly")!;
            if (reads != 1 || !only.Contains(ready.Id) || only[ready.Id] as string != "R5CT00PROBE")
                throw new InvalidOperationException($"现读 {reads} 次，只出安卓记录 {(only.Contains(ready.Id) ? only[ready.Id] ?? "null（只出不推）" : "没有")}");
            Set(w, "batchRunning", false);
        });

        Case("总控台·安卓（Beta）手机一区：所选逐款排队、留在原页", w =>
        {
            var overview = PhoneOverview.Parse(JsonDocument.Parse(JsonSerializer.Serialize(new Dictionary<string, object?>
            {
                ["phones"] = new[] { new Dictionary<string, object?> { ["device"] = "FIXTURE-ANDROID-CONSOLE-PROBE-XXXXXXAB12", ["name"] = "Probe iPhone", ["installed"] = true, ["shellCurrent"] = true,
                    ["online"] = "usb", ["signMode"] = "appleId", ["games"] = Array.Empty<object>() } }
            })).RootElement)!;
            Set(w, "phoneOverview", overview); Set(w, "selectedGame", "s2arm.console"); Set(w, "page", "library");
            Set(w, "androidPhones", new List<(string Serial, string State, string Model)> { ("R5CT00PROBE", "device", "Pixel Probe") });
            var sel = (HashSet<string>)Get(w, "consoleSelection")!; sel.Clear(); sel.Add(fresh.Id); sel.Add(ready.Id);
            Render(w);
            if (!Ids(w).Contains("console.android.push")) throw new InvalidOperationException("总控台没有安卓一区");
            if (!Ids(w).Contains("console.android.installedUnknown") || !Texts(w).Contains(T(w, "console.android.installedUnknown")))
                throw new InvalidOperationException("作业层没给这台安卓手机装了哪些游戏，却没写「暂时看不到」");
            Shot(w, "console_android");
            // 不排空调度队列就读：第一款的出包作业（夹具没有引擎，很快失败）收尾前看排队
            (Buttons(w).First(b => Id(b) == "console.android.push")).RaiseEvent(new RoutedEventArgs(Button.ClickEvent));
            var queued = ((System.Collections.IEnumerable)Get(w, "exportQueue")!).Cast<object>().Select(q => ((LibraryGame)q.GetType().GetField("Item1")!.GetValue(q)!).Id).ToList();
            var only = (System.Collections.IDictionary)Get(w, "androidOnly")!;
            var started = ((LibraryGame?)Get(w, "packGame"))?.Id;
            if ((string)Get(w, "page")! != "library") throw new InvalidOperationException("推安卓后跳走了：" + Get(w, "page"));
            if (started != fresh.Id || !queued.Contains(ready.Id) || only[ready.Id] as string != "R5CT00PROBE")
                throw new InvalidOperationException($"排队不对：在出 {started}，队里 {string.Join(",", queued)}");
        });

        Case("设置 › 空间·已出好的安卓包一项", w =>
        {
            // spaceSurvey 的形状（pack/jobs/library.py space_survey；android 部件 test_free_space 证）
            Set(w, "survey", (JsonElement?)JsonDocument.Parse("""
{"games":[{"gameId":"0100AAAA00000000","name":"Alpha Probe Game","parts":[
 {"id":"shaders","title":"着色器与出包缓存","rebuild":"","bytes":3145728},{"id":"ipa","title":"已出好的 iPhone 包","rebuild":"","bytes":1048576},
 {"id":"android","title":"已出好的安卓包","rebuild":"","bytes":2097152}],"combos":{},"sharedBytes":0,"kept":[{"id":"saves","bytes":1024},{"id":"logs","bytes":2048}]}]}
""").RootElement.Clone());
            Set(w, "overview", StorageOverview.Parse(JsonDocument.Parse("""{"locations":[],"shared":[],"games":[]}""").RootElement));   // 存储总览不是本例要看的：空的，只让页面往下画到释放空间卡
            w.GetType().GetMethod("Navigate", F, [typeof(string)])!.Invoke(w, ["storage"]); Dispatcher.UIThread.RunJobs();
            if (!Ids(w).Contains("space.0100AAAA00000000.android") || !Texts(w).Any(t => t.StartsWith(T(w, "space.part.android") + " · ")))
                throw new InvalidOperationException("空间页没有「已出好的安卓包」一项 DEBUG " + Get(w, "page") + " " + string.Join("|", Texts(w).Take(30)));
            Shot(w, "space_android");
        });

        foreach (var lang in new[] { "zh-Hans", "en", "es", "fr", "ja", "zh-Hant" })
        {
            Case($"欢迎页大标题不拆词·{lang}", w =>
            {
                Set(w, "language", lang);
                Set(w, "report", EnvironmentReport.Parse("{\"schema\":1,\"ready\":true,\"checks\":[{\"id\":\"host\",\"name\":\"Windows 64位\",\"status\":\"ok\",\"ok\":true,\"message\":\"就绪\",\"code\":null,\"action\":null}]}", 0));
                Set(w, "catalog", null); Set(w, "page", "library"); Render(w);
                var title = T(w, "welcome.win.title");
                var block = w.GetVisualDescendants().OfType<TextBlock>().FirstOrDefault(b => b.Text == title) ?? throw new InvalidOperationException("找不到大标题");
                var breaks = block.TextLayout.TextLines.Skip(1).Select(l => l.FirstTextSourceIndex).ToList();
                foreach (var word in new[] { "安卓手机", "安卓手機", "安卓", "Android", "iPhone", "iPad" })
                    for (var at = title.IndexOf(word, StringComparison.Ordinal); at >= 0; at = title.IndexOf(word, at + 1, StringComparison.Ordinal))
                        if (breaks.Any(b => b > at && b < at + word.Length)) throw new InvalidOperationException($"「{word}」被断行拆开：{string.Join(" | ", block.TextLayout.TextLines.Select(l => title.Substring(l.FirstTextSourceIndex, Math.Min(l.Length, title.Length - l.FirstTextSourceIndex))))}");
                Shot(w, "title_" + lang);
            });
            Case($"批量出包页不混中文·{lang}", w =>
            {
                Set(w, "language", lang);
                var missing = fresh with { Missing = ["本体"] };
                Set(w, "catalog", new LibraryCatalog([missing, ready], true, "密钥已就绪"));
                w.GetType().GetMethod("OpenBatch", F)!.Invoke(w, [new List<string> { fresh.Id, ready.Id },
                    new List<ImportOutcome.Unrecognized> { new("readme.txt", "请选择 NSP、XCI 文件、解包好的游戏文件夹或包含它们的文件夹。", "input_type_unsupported") }]);
                Render(w);
                var han = new System.Text.RegularExpressions.Regex(@"\p{IsCJKUnifiedIdeographs}");
                var leaks = lang is "en" or "es" or "fr" ? Texts(w).Where(t => han.IsMatch(t)).ToList() : [];
                Shot(w, "batch_draft_" + lang);
                if (leaks.Count > 0) throw new InvalidOperationException("界面混中文：" + string.Join(" | ", leaks));
            });
        }

        // 只有安卓手机（作业 phoneOverview 回空表 / 没回）：首行「S2Arm」照出，整页给安卓：页顶这台安卓手机、自带游戏勾选、已装游戏看不到写一句
        //   负对照：ConsoleShown 退回只看 phoneOverview → 没回时首行没了；ConsolePanel 不分安卓 → 只有「连上 iPhone 开始」介绍卡
        foreach (var overview in new[] { "{\"phones\":[]}", null })
            Case($"总控台·只有安卓手机（phoneOverview {(overview is null ? "没回" : "空表")}）：首行出现、整页给安卓", w =>
            {
                Set(w, "phoneOverview", overview is null ? null : PhoneOverview.Parse(JsonDocument.Parse(overview).RootElement));
                Set(w, "androidPhones", new List<(string Serial, string State, string Model)> { ("R5CT00PROBE", "device", "Pixel Probe") });
                Set(w, "selectedGame", "s2arm.console"); Set(w, "page", "library");
                var sel = (HashSet<string>)Get(w, "consoleSelection")!; sel.Clear(); sel.Add(fresh.Id);
                Render(w);
                var ids = Ids(w);
                var problems = new List<string>();
                if (!ids.Contains("card.s2arm.console")) problems.Add("游戏库首行没有「S2Arm」");
                if (!ids.Contains("console.android.panel")) problems.Add("总控台没有整页给安卓");
                if (ids.Contains("console.intro")) problems.Add("还是「连上 iPhone 开始」介绍卡当主页");
                if (!Texts(w).Contains(T(w, "console.status.android").Replace("{0}", "Pixel Probe"))) problems.Add("首行没写连着的安卓手机");
                if (!ids.Contains("console.android.installedUnknown")) problems.Add("没写「装了哪些游戏暂时看不到」");
                foreach (var g in new[] { fresh, ready }) if (!ids.Contains("console.android.game." + g.Id)) problems.Add(g.Name + " 没有勾选行");
                if (Buttons(w).FirstOrDefault(b => Id(b) == "console.android.push") is not { IsEnabled: true } push || Text(push) != T(w, "console.android.push").Replace("{0}", "1"))
                    problems.Add("「推所选到这台安卓手机（1 款）」不对");
                if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
                Shot(w, overview is null ? "console_android_only_nooverview" : "console_android_only");
            });

        // androidDevices 带 games: true 的两种回法：旧作业层（不认开关、没有 games）→ 这台不进表、写「暂时看不到」；
        //   新作业层（每台 appInstalled / appVersion / games[{gameId, name, packedBy, matchesLibrary}]）→ 列名字、出包版本、和游戏库一不一致
        //   负对照：ParseAndroidDevices 不读 games → 新作业层也写「暂时看不到」
        foreach (var (shape, json) in new[] {
            ("旧作业层", """{"enabled":true,"devices":[{"serial":"R5CT00PROBE","state":"device","model":"Pixel Probe"}]}"""),
            ("新作业层", """{"enabled":true,"devices":[{"serial":"R5CT00PROBE","state":"device","model":"Pixel Probe","appInstalled":true,"appVersion":"0.7.2","games":[""" +
              """{"gameId":"0100bbbb00000000","name":"Beta Probe Game","packedBy":{"packed_by_version":"v0.7.2","packed_by_build":"abc1234"},"matchesLibrary":true},""" +
              """{"gameId":"0100AAAA00000000","name":"Alpha Probe Game","packedBy":{"packed_by_version":"v0.7.1","packed_by_build":"def5678"},"matchesLibrary":false}]}]}""") })
            Case($"总控台·安卓手机上装了哪些游戏（{shape}）", w =>
            {
                var (phones, installed) = EnvironmentWindow.ParseAndroidDevices(JsonDocument.Parse(json).RootElement);
                Set(w, "phoneOverview", PhoneOverview.Parse(JsonDocument.Parse("{\"phones\":[]}").RootElement));
                Set(w, "androidPhones", phones); Set(w, "androidInstalled", installed);
                Set(w, "selectedGame", "s2arm.console"); Set(w, "page", "library"); Render(w);
                var ids = Ids(w);
                if (shape == "旧作业层")
                {
                    if (installed.Count != 0 || !ids.Contains("console.android.installedUnknown")) throw new InvalidOperationException("旧作业层没回 games，却没写「暂时看不到」");
                    return;
                }
                string Row(string id) => string.Join(" | ", w.GetVisualDescendants().OfType<StackPanel>().Where(r => Id(r) == "console.android.installed." + id)
                    .SelectMany(r => r.Children.OfType<TextBlock>()).Select(t => t.Text));
                var problems = new List<string>();
                if (ids.Contains("console.android.installedUnknown")) problems.Add("回了 games 还写「暂时看不到」");
                if (!Texts(w).Contains(T(w, "console.android.installedTitle"))) problems.Add("没有「这台安卓手机上的游戏」标题");
                var beta = Row(ready.Id); var alpha = Row(fresh.Id);
                if (beta != string.Join(" | ", "Beta Probe Game", T(w, "console.android.packedBy").Replace("{0}", "v0.7.2"), T(w, "console.android.matches"))) problems.Add("一致那款：" + beta);
                if (alpha != string.Join(" | ", "Alpha Probe Game", T(w, "console.android.packedBy").Replace("{0}", "v0.7.1"), T(w, "console.android.differs"))) problems.Add("不一致那款：" + alpha);
                if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
                Shot(w, "console_android_only_installed");
            });

        // 什么时候问 androidDevices、带不带 games：本机没有 adb（不下载拿不到）→ 启动、点进总控台现查都不问（作业层会去下载 adb），总控台照旧只看 iPhone；
        //   出包页进来 / 点「刷新」不带 games，总控台带。负对照：启动不判 adb → 「没 adb 启动不问」不通；出包页也带 games → 「出包页不带」不通
        foreach (var adb in new[] { false, true })
            Case($"启动问不问安卓手机·本机{(adb ? "有" : "没有")} adb", w =>
            {
                Set(w, "androidProbed", false); Set(w, "androidAskedGames", null); Set(w, "adbPresent", (Func<bool>)(() => adb));
                Set(w, "updateHintsFor", null); Set(w, "page", "library"); Render(w);
                var task = (Task)w.GetType().GetMethod("RefreshPhoneOverviewAsync", F)!.Invoke(w, [true])!;   // 点进总控台的现查
                while (!task.IsCompleted) Dispatcher.UIThread.RunJobs();
                var asked = (bool?)Get(w, "androidAskedGames"); var probed = (bool)Get(w, "androidProbed")!;
                if (!adb && (asked is not null || probed)) throw new InvalidOperationException($"没 adb 还问了 androidDevices（games={asked}，androidProbed={probed}）");
                if (adb && asked != true) throw new InvalidOperationException($"有 adb 启动没问，或没带 games：{asked}");
            });

        Case("出包页 / 总控台刷新手机：出包页不带 games，总控台带", w =>
        {
            Set(w, "androidProbed", false); Set(w, "androidAskedGames", null); Set(w, "exportAndroid", true);
            Set(w, "selectedGame", fresh.Id); w.GetType().GetMethod("OpenBuild", F)!.Invoke(w, []); Dispatcher.UIThread.RunJobs(); Render(w);
            if ((bool?)Get(w, "androidAskedGames") != false) throw new InvalidOperationException("进出包页问手机带了 games：" + Get(w, "androidAskedGames"));
            Set(w, "androidAskedGames", null); Click(w, "export.android.refresh");
            if ((bool?)Get(w, "androidAskedGames") != false) throw new InvalidOperationException("出包页点刷新带了 games：" + Get(w, "androidAskedGames"));
            Set(w, "phoneOverview", PhoneOverview.Parse(JsonDocument.Parse("{\"phones\":[]}").RootElement));
            Set(w, "androidPhones", new List<(string Serial, string State, string Model)> { ("R5CT00PROBE", "device", "Pixel Probe") });
            Set(w, "selectedGame", "s2arm.console"); Set(w, "page", "library"); Render(w);
            Set(w, "androidAskedGames", null); Click(w, "export.android.refresh");
            if ((bool?)Get(w, "androidAskedGames") != true) throw new InvalidOperationException("总控台点刷新没带 games：" + Get(w, "androidAskedGames"));
            // 本机 adb 找法同作业层 find_adb：自己的目录、SDK、PATH；都没有 = 没有
            string home = Path.Combine(Path.GetTempPath(), "probe-home"), exe = "adb.exe", sep = Path.PathSeparator.ToString();
            Func<string, string?> Env(Dictionary<string, string> d) => k => d.GetValueOrDefault(k);
            var checks = new (bool Want, Func<string, string?> Env, Func<string, bool> Exists)[] {
                (false, Env(new() { ["PATH"] = "/a" + sep + "/b" }), _ => false),
                (true, Env(new()), f => f == Path.Combine(home, ".s2arm", "android", "platform-tools", exe)),
                (true, Env(new() { ["ANDROID_HOME"] = "/sdk" }), f => f == Path.Combine("/sdk", "platform-tools", exe)),
                (true, Env(new() { ["PATH"] = "/a" + sep + "/tools" }), f => f == Path.Combine("/tools", exe)) };
            foreach (var (want, env, exists) in checks)
                if (EnvironmentWindow.LocalAdb(env, home, exists, windows: true) != want) throw new InvalidOperationException("LocalAdb 判错：应为 " + want);
        });

        // 作业层缺件原句（library.requirement_errors）：游戏库卡片、出包页标题下、出包阻断原因三处按界面语言翻；作业层的 missing 字段不动
        //   负对照：三处去掉 .Select(B) → en / es / fr 混中文、ja / zh-Hant 出简中原句
        var reasons = new[] { "缺游戏本体：只放了更新或 DLC，把本体的 NSP / XCI 也放进来", "找不到游戏文件「Alpha.nsp」：它所在的磁盘没接上，或文件被挪走了。接上磁盘，或重新添加这款游戏" };
        foreach (var lang in new[] { "en", "es", "fr", "ja", "zh-Hant" })
            Case($"缺件原因按界面语言翻·{lang}", w =>
            {
                Set(w, "language", lang);
                var missing = fresh with { Missing = reasons };
                Set(w, "catalog", new LibraryCatalog([missing, ready], true, "密钥已就绪"));
                var han = new System.Text.RegularExpressions.Regex(@"\p{IsCJKUnifiedIdeographs}");
                List<string> Leaks() => Texts(w).Where(t => lang is "en" or "es" or "fr" ? han.IsMatch(t) : t.Contains("缺游戏本体") || t.Contains("找不到游戏文件")).ToList();
                var problems = new List<string>();
                Set(w, "selectedGame", fresh.Id); Set(w, "page", "library"); Render(w);
                var want = T(w, "library.requirements") + " · ";
                if (!Texts(w).Any(t => t.StartsWith(want))) problems.Add("游戏库卡片没写缺件");
                problems.AddRange(Leaks().Select(t => "游戏库：" + t));
                Shot(w, "library_missing_" + lang);
                w.GetType().GetMethod("OpenBuild", F)!.Invoke(w, []); Dispatcher.UIThread.RunJobs(); Render(w);
                if ((string)Get(w, "page")! != "build") problems.Add("没进出包页");
                if (Texts(w).Count(t => t.StartsWith(want)) < 2) problems.Add("出包页标题下 + 阻断原因没有两处缺件");
                problems.AddRange(Leaks().Select(t => "出包页：" + t));
                Shot(w, "build_missing_" + lang);
                if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
            });

        // 窄窗（最小宽 760）欢迎页长介绍句：设备名（安卓手机 / iPhone / iPad …）不拆到两行。实排一次 + 同字体同字号在 160–440 宽逐 4 像素扫
        //   负对照：KeepTogether 原样返回 → zh-Hans / zh-Hant / ja 扫到「安卓 | 手机」类断行
        foreach (var lang in new[] { "zh-Hans", "en", "es", "fr", "ja", "zh-Hant" })
            Case($"窄窗欢迎页介绍句不拆设备名·{lang}", w =>
            {
                Set(w, "language", lang);
                Set(w, "report", EnvironmentReport.Parse("{\"schema\":1,\"ready\":true,\"checks\":[{\"id\":\"host\",\"name\":\"Windows 64位\",\"status\":\"ok\",\"ok\":true,\"message\":\"就绪\",\"code\":null,\"action\":null}]}", 0));
                Set(w, "catalog", null); Set(w, "page", "library"); Render(w);
                var lead = EnvironmentWindow.KeepTogether(T(w, "welcome.win.lead.export"));
                var block = w.GetVisualDescendants().OfType<TextBlock>().FirstOrDefault(b => b.Text == lead) ?? throw new InvalidOperationException("找不到介绍句（没过 KeepTogether？）");
                var terms = EnvironmentWindow.DeviceTerms.Select(EnvironmentWindow.KeepTogether).Concat(["iPhone", "iPad", "Android"]).Where(lead.Contains).ToList();
                if (terms.Count == 0) throw new InvalidOperationException("介绍句里一个设备名都没有：" + lead);
                string? Split(Avalonia.Media.TextFormatting.TextLayout layout)
                {
                    var breaks = layout.TextLines.Skip(1).Select(l => l.FirstTextSourceIndex).ToList();
                    foreach (var term in terms)
                        for (var at = lead.IndexOf(term, StringComparison.Ordinal); at >= 0; at = lead.IndexOf(term, at + 1, StringComparison.Ordinal))
                            if (breaks.Any(b => b > at && b < at + term.Length)) return term.Replace("\u2060", "").Replace('\u00A0', ' ');
                    return null;
                }
                if (Split(block.TextLayout) is { } shown) throw new InvalidOperationException($"窄窗实排把「{shown}」拆开了");
                var face = new Avalonia.Media.Typeface(block.FontFamily, block.FontStyle, block.FontWeight);
                for (var width = 160.0; width <= 440; width += 4)
                {
                    var layout = new Avalonia.Media.TextFormatting.TextLayout(lead, face, block.FontSize, block.Foreground, textWrapping: Avalonia.Media.TextWrapping.Wrap, maxWidth: width, lineHeight: block.LineHeight);
                    if (Split(layout) is { } word) throw new InvalidOperationException($"宽 {width} 时「{word}」被拆开");
                }
                Shot(w, "welcome_narrow_" + lang);
            }, width: 760);

        // 0.7.2 游戏库安卓状态（catalog androidReady / android.update，同 Mac AndroidLibraryStatusTests）：
        //   ① 出过安卓包的款封面左下角「安卓（Beta）」角标（列表卡 + 选中大卡），没出过 / 旧作业层没有；角标字一行、不截断、不拆词（六语）
        //   ② 选中款安卓「更新这款」：update 有项 → 主色、可点、每项一行原因；空 → 灰「无需更新 · 安卓（Beta）」、没有原因行；没出过 / 安卓出包关着 → 没有
        //   ③ 点了：只出安卓、带唯一一台安卓手机（出包在跑时排队，看排队记录）
        // 负对照：WithAndroidBadge 不判 AndroidReady → ①「没出过没有」不通；AndroidUpdateState 恒 Hidden → ② 不通；点了不传 AndroidPhone → ③ 不通
        var packed = fresh with { Id = "0100CCCC00000000", Name = "Gamma Probe Game", AndroidReady = true, AndroidUpdate = ["game", "launcher", "engine"] };
        var packedFresh = ready with { Id = "0100DDDD00000000", Name = "Delta Probe Game", AndroidReady = true, AndroidUpdate = [] };
        bool HasBadge(EnvironmentWindow w, string id) => w.GetVisualDescendants().OfType<Control>().Where(c => Id(c) == "library.card." + id)
            .SelectMany(c => c.GetVisualDescendants().OfType<Control>()).Any(c => Id(c) == "card.android");
        foreach (var lang in new[] { "zh-Hans", "en", "es", "fr", "ja", "zh-Hant" })
            Case($"游戏库卡片安卓角标·{lang}", w =>
            {
                Set(w, "language", lang);
                Set(w, "catalog", new LibraryCatalog([packed, fresh, packedFresh, ready], true, "密钥已就绪"));
                Set(w, "selectedGame", packed.Id); Set(w, "page", "library"); Render(w);
                var problems = new List<string>();
                foreach (var g in new[] { packed, packedFresh }) if (!HasBadge(w, g.Id)) problems.Add(g.Name + " 出过安卓包却没有角标");
                foreach (var g in new[] { fresh, ready }) if (HasBadge(w, g.Id)) problems.Add(g.Name + " 没出过安卓包却有角标");
                var label = T(w, "batch.android");
                foreach (var block in w.GetVisualDescendants().OfType<Border>().Where(b => Id(b) == "card.android").Select(b => b.GetVisualDescendants().OfType<TextBlock>().Single()))
                {
                    if (block.Text != label) problems.Add("角标字不是「" + label + "」：" + block.Text);
                    var lines = block.TextLayout.TextLines;
                    if (lines.Count != 1 || lines.Any(l => l.HasCollapsed)) problems.Add($"角标字不是完整一行（{lines.Count} 行）");
                    var breaks = lines.Skip(1).Select(l => l.FirstTextSourceIndex).ToList();
                    if (breaks.Any(b => b > 0 && label[b - 1] != ' ')) problems.Add("角标字拆词：" + string.Join(" | ", lines.Select(l => label.Substring(l.FirstTextSourceIndex, Math.Min(l.Length, label.Length - l.FirstTextSourceIndex)))));
                }
                if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
                Shot(w, "library_android_badge_" + lang);
            });

        foreach (var (name, game, codes) in new[] { ("三项", packed, new[] { "game", "launcher", "engine" }), ("游戏文件", packed with { AndroidUpdate = ["game"] }, new[] { "game" }),
                                                   ("新版启动器", packed with { AndroidUpdate = ["launcher"] }, new[] { "launcher" }), ("安卓引擎", packed with { AndroidUpdate = ["engine"] }, new[] { "engine" }) })
            foreach (var lang in name == "三项" ? new[] { "zh-Hans", "en", "fr" } : new[] { "zh-Hans" })
                Case($"游戏页安卓「更新这款」·{name}·{lang}", w =>
                {
                    Set(w, "language", lang);
                    Set(w, "catalog", new LibraryCatalog([game, fresh], true, "密钥已就绪"));
                    Set(w, "selectedGame", game.Id); Set(w, "page", "library"); Render(w);
                    var button = Buttons(w).FirstOrDefault(b => Id(b) == "library.hero.androidUpdate") ?? throw new InvalidOperationException("没有安卓「更新这款」");
                    var problems = new List<string>();
                    if (!button.IsEnabled || Text(button) != T(w, "update.hint.button") + " · " + T(w, "batch.android")) problems.Add($"按钮：{Text(button)}（可点 {button.IsEnabled}）");
                    var texts = Texts(w);
                    foreach (var code in new[] { "game", "launcher", "engine" })
                        if (texts.Contains("↻ " + T(w, "android.update.reason." + code)) != codes.Contains(code)) problems.Add("原因行 " + code + (codes.Contains(code) ? " 没写" : " 多写了"));
                    if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
                    Shot(w, $"hero_android_update_{string.Join("_", codes)}_{lang}");
                });

        Case("游戏页安卓「无需更新」/ 没出过 / 安卓出包关着", w =>
        {
            Set(w, "catalog", new LibraryCatalog([packedFresh, fresh, packed], true, "密钥已就绪"));
            Set(w, "selectedGame", packedFresh.Id); Set(w, "page", "library"); Render(w);
            var button = Buttons(w).FirstOrDefault(b => Id(b) == "library.hero.androidUpdate") ?? throw new InvalidOperationException("出过安卓包、不用更新：没有灰「无需更新」");
            var problems = new List<string>();
            if (button.IsEnabled || Text(button) != T(w, "update.button.upToDate") + " · " + T(w, "batch.android")) problems.Add($"灰按钮：{Text(button)}（可点 {button.IsEnabled}）");
            if (Texts(w).Any(t => t.StartsWith("↻ "))) problems.Add("不用更新还写了原因");
            Shot(w, "hero_android_upToDate_zh-Hans");
            Set(w, "selectedGame", fresh.Id); Render(w);
            if (Ids(w).Contains("library.hero.androidUpdate")) problems.Add("没出过安卓包也出了安卓「更新这款」");
            Set(w, "androidEnabled", false); Set(w, "selectedGame", packed.Id); Render(w);
            if (Ids(w).Contains("library.hero.androidUpdate")) problems.Add("安卓出包关着也出了安卓「更新这款」");
            if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
        });

        Case("游戏页安卓「更新这款」点了：只出安卓、带唯一一台安卓手机", w =>
        {
            Set(w, "catalog", new LibraryCatalog([packed, fresh], true, "密钥已就绪"));
            Set(w, "androidPhones", new List<(string Serial, string State, string Model)> { ("R5CT00PROBE", "device", "Pixel Probe") });
            Set(w, "readAndroidPhonesOverride", (Func<Task>)(() => Task.CompletedTask));   // 现读手机列表：读回的还是这一台
            Set(w, "selectedGame", packed.Id); Set(w, "page", "library"); Render(w);
            Set(w, "batchRunning", true);   // 一批在出：这一单排队，排队记录里看得到这单出什么、推哪台
            Click(w, "library.hero.androidUpdate");
            var queued = ((System.Collections.IEnumerable)Get(w, "exportQueue")!).Cast<object>().Select(q => ((LibraryGame)q.GetType().GetField("Item1")!.GetValue(q)!).Id).ToList();
            var only = (System.Collections.IDictionary)Get(w, "androidOnly")!;
            if (!queued.Contains(packed.Id) || !only.Contains(packed.Id) || only[packed.Id] as string != "R5CT00PROBE")
                throw new InvalidOperationException($"排队 {string.Join(",", queued)}，只出安卓记录 {(only.Contains(packed.Id) ? only[packed.Id] ?? "null" : "没有")}");
            Set(w, "batchRunning", false);
        });

        // 大小按 1000 进位（同 Mac / iOS ByteCountFormatter .file）：同一份安卓两件套 4,082,515,635 字节，Mac 写 4.08 GB，这边也要 4.08 GB。期望手写
        //   负对照：FormatBytes 退回 1024 进位 → 3.8 GB / 228.88 MB
        Case("大小写法同 Mac / iOS（1000 进位）", w =>
        {
            var fmt = typeof(EnvironmentWindow).GetMethod("FormatBytes", BindingFlags.NonPublic | BindingFlags.Static)!;
            string Fmt(long b) => (string)fmt.Invoke(null, [b])!;
            var problems = new List<string>();
            foreach (var (bytes, want) in new[] { (4_082_515_635L, "4.08 GB"), (4_230_000_000L, "4.23 GB"), (240_000_000L, "240 MB"), (1_500L, "1.5 KB"), (999L, "999 B") })
            {
                var got = Fmt(bytes).Replace(',', '.');   // 只核进位，小数点随系统区域
                if (got != want) problems.Add($"{bytes} → {got}（应为 {want}）");
            }
            if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
        });

        // 刚打开启动器、手机列表还没读出来（开机那次带已装游戏的读取没回来 / 本机没 adb 开机没问）就点安卓「更新这款」：
        //   点下时现读，连着的那台照样推（12-05 实测曾只出不推）。负对照：按钮直接 StartAndroidExport(game, AndroidPhone) 不现读 → 推给谁是 null
        Case("游戏页安卓「更新这款」点下时现读手机列表：列表没读出来也推", w =>
        {
            Set(w, "catalog", new LibraryCatalog([packed, fresh], true, "密钥已就绪"));
            Set(w, "androidPhones", new List<(string Serial, string State, string Model)>());   // 还没读出来
            var reads = 0;
            Set(w, "readAndroidPhonesOverride", (Func<Task>)(() =>
            {
                reads++;
                Set(w, "androidPhones", new List<(string Serial, string State, string Model)> { ("R5CT00PROBE", "device", "Pixel Probe") });
                return Task.CompletedTask;
            }));
            Set(w, "selectedGame", packed.Id); Set(w, "page", "library"); Render(w);
            Set(w, "batchRunning", true);
            Click(w, "library.hero.androidUpdate");
            Dispatcher.UIThread.RunJobs();
            var only = (System.Collections.IDictionary)Get(w, "androidOnly")!;
            if (reads != 1 || !only.Contains(packed.Id) || only[packed.Id] as string != "R5CT00PROBE")
                throw new InvalidOperationException($"现读 {reads} 次，只出安卓记录 {(only.Contains(packed.Id) ? only[packed.Id] ?? "null（只出不推）" : "没有")}");
            Set(w, "batchRunning", false);
        });

        // 控制口 POST /android-update（同 Mac 控制口，0.7.2）：经真实入口 HandleControl。没这款 → 没有这款；无需更新 / 没出过 → 409、一单不起；
        //   该更新的款 → 200、和点按钮同一条路（只出安卓、带唯一一台手机）；GET /state 每款带 androidReady / androidUpdate
        // 负对照：去掉状态判断 → 无需更新那款也起了单；/state 不带字段 → 读不到 androidReady
        Case("控制口 /android-update 同安卓「更新这款」按钮", w =>
        {
            Set(w, "catalog", new LibraryCatalog([packed, packedFresh, fresh], true, "密钥已就绪"));
            Set(w, "androidPhones", new List<(string Serial, string State, string Model)> { ("R5CT00PROBE", "device", "Pixel Probe") });
            Set(w, "readAndroidPhonesOverride", (Func<Task>)(() => Task.CompletedTask));
            Set(w, "page", "library"); Render(w);
            Set(w, "batchRunning", true);   // 一批在出：起的单进排队记录，看得到出什么、推哪台
            var problems = new List<string>();
            int Post(string id)
            {
                var body = System.Text.Encoding.UTF8.GetBytes("{\"gameId\":\"" + id + "\"}");
                var request = ControlRequest.Parse(System.Text.Encoding.UTF8.GetBytes($"POST /android-update HTTP/1.1\r\nContent-Length: {body.Length}\r\n\r\n").Concat(body).ToArray())
                    ?? throw new InvalidOperationException("请求解析不出");
                var task = (Task<ControlReply>)(w.GetType().GetMethod("HandleControl", BindingFlags.NonPublic | BindingFlags.Instance) ?? throw new MissingMethodException("HandleControl")).Invoke(w, [request])!;
                while (!task.IsCompleted) Dispatcher.UIThread.RunJobs();
                Dispatcher.UIThread.RunJobs();
                return task.Result.Code;
            }
            var only = (System.Collections.IDictionary)Get(w, "androidOnly")!;
            if (Post(packedFresh.Id) != 409) problems.Add("无需更新那款没回 409");
            if (Post(fresh.Id) != 409) problems.Add("没出过安卓包那款没回 409");
            if (only.Count != 0) problems.Add("409 的两次也起了单：" + string.Join(",", only.Keys.Cast<object>()));
            var state = (Dictionary<string, object?>)(w.GetType().GetMethod("ControlState", BindingFlags.NonPublic | BindingFlags.Instance) ?? throw new MissingMethodException("ControlState")).Invoke(w, [])!;
            var games = (List<Dictionary<string, object?>>)state["games"]!;
            var g = games.First(x => (string?)x["id"] == packed.Id);
            if (g.GetValueOrDefault("androidReady") is not true) problems.Add("/state 没有 androidReady = true");
            if (g.GetValueOrDefault("androidUpdate") is not IEnumerable<string> codes || !codes.SequenceEqual(new[] { "game", "launcher", "engine" })) problems.Add("/state 的 androidUpdate 不对");
            if (Post(packed.Id) != 200) problems.Add("该更新那款没回 200");
            if (!only.Contains(packed.Id) || only[packed.Id] as string != "R5CT00PROBE") problems.Add("该更新那款没按按钮那条路起单（只出安卓、带 R5CT00PROBE）");
            Set(w, "batchRunning", false);
            if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
        });

        // 0.7.3 游戏页安卓那一格（同 Mac AndroidFirstPackEntryTests）：没出过安卓包、安卓出包开着 → iPhone 那排下面单独一行（android.update）出「出安卓包」、可点；
        //   出过 → 同一格换安卓「更新这款」/「无需更新」，位置不动（同一款只差安卓状态，按钮左上角坐标相同）；安卓出包关着 → 都没有。点了只出安卓、带唯一一台安卓手机。
        //   置灰原因（entry.blocked.*）：更新这款在跑 → 「出安卓包」、右键「出包」/ 金手指灰且悬停写「正在更新这款，完成后可用」，「导出…」原判据不看更新、照常可点不挂提示；
        //   存放位置没连上 → 「出安卓包」「导出…」、右键「出包」灰且写「存放位置没连上，连上后可用」；
        //   右键「移动」在没有游戏文件夹（none）时写「这款还没有自己的游戏文件夹…」；出别的款时右键「清除缓存」写「正在出别的游戏的包…」，出的就是这款写「正在出这款的包…」。
        //   最挤一排（建议更新 + 导出…）+ 安卓那一格（出安卓包 / 更新这款 · 安卓）六语 × 1280 / 760：按钮字一行不截断、都在窗口内。
        // 负对照：AndroidFirstPack 恒 false → 「没出过」不通；BlockHint 不挂 → 置灰原因几例不通；「出安卓包」放回 HeroActions → 「位置不动」不通
        Control? FirstPack(EnvironmentWindow w) => Buttons(w).FirstOrDefault(b => Id(b) == "library.hero.androidFirstPack");
        Button? AndroidSlot(EnvironmentWindow w) => Buttons(w).FirstOrDefault(b => Id(b) is "library.hero.androidFirstPack" or "library.hero.androidUpdate");
        Avalonia.Point? At(EnvironmentWindow w, Control c) => Avalonia.VisualExtensions.TranslatePoint(c, new Avalonia.Point(0, 0), w);
        Case("游戏页「出安卓包」·没出过 / 出过 / 安卓出包关着", w =>
        {
            Set(w, "catalog", new LibraryCatalog([ready, packed, fresh], true, "密钥已就绪"));
            Set(w, "selectedGame", ready.Id); Set(w, "page", "library"); Render(w);
            var problems = new List<string>();
            var button = FirstPack(w) as Button;
            if (button is null) problems.Add("没出过安卓包：没有「出安卓包」");
            else
            {
                if (!button.IsEnabled || Text(button) != T(w, "exportgame.android.start")) problems.Add($"「出安卓包」：{Text(button)}（可点 {button.IsEnabled}）");
                if (button.GetVisualParent() is not Control box || Id(box) != "android.update") problems.Add("「出安卓包」不在安卓那一格（android.update）");
            }
            if (Ids(w).Contains("library.hero.androidUpdate")) problems.Add("没出过安卓包也出了安卓「更新这款」");
            Shot(w, "hero_android_firstpack_zh-Hans");
            Set(w, "selectedGame", packed.Id); Render(w);
            if (FirstPack(w) is not null) problems.Add("出过安卓包还出「出安卓包」");
            if (!Ids(w).Contains("library.hero.androidUpdate")) problems.Add("出过安卓包：没有安卓「更新这款」");
            Set(w, "androidEnabled", false); Set(w, "selectedGame", ready.Id); Render(w);
            if (FirstPack(w) is not null) problems.Add("安卓出包关着也出了「出安卓包」");
            if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
        });

        // 同一款只差安卓状态（没出过 / 出过要更新 / 出过无需更新）：安卓那一格的按钮左上角坐标三次都一样（不跳行、不挪位）
        foreach (var width in new[] { 1280.0, 760.0 })
            Case($"游戏页安卓那一格出过包前后位置不动·{width}", w =>
            {
                var states = new[] { ("没出过", ready), ("要更新", ready with { AndroidReady = true, AndroidUpdate = ["game"] }), ("无需更新", ready with { AndroidReady = true, AndroidUpdate = [] }) };
                var spots = new List<string>();
                foreach (var (name, g) in states)
                {
                    Set(w, "catalog", new LibraryCatalog([g, fresh], true, "密钥已就绪"));
                    Set(w, "selectedGame", g.Id); Set(w, "page", "library"); Render(w);
                    var b = AndroidSlot(w) ?? throw new InvalidOperationException(name + "：没有安卓那一格的按钮");
                    var at = At(w, b) ?? throw new InvalidOperationException(name + "：算不出位置");
                    spots.Add($"{name} ({at.X:0},{at.Y:0})");
                }
                if (spots.Select(x => x[(x.IndexOf(' ') + 1)..]).Distinct().Count() != 1) throw new InvalidOperationException("位置变了：" + string.Join("；", spots));
            }, width);

        Case("游戏页「出安卓包」点了：只出安卓、带唯一一台安卓手机", w =>
        {
            Set(w, "catalog", new LibraryCatalog([ready, fresh], true, "密钥已就绪"));
            Set(w, "androidPhones", new List<(string Serial, string State, string Model)> { ("R5CT00PROBE", "device", "Pixel Probe") });
            Set(w, "readAndroidPhonesOverride", (Func<Task>)(() => Task.CompletedTask));   // 现读手机列表：读回的还是这一台
            Set(w, "selectedGame", ready.Id); Set(w, "page", "library"); Render(w);
            Set(w, "batchRunning", true);   // 一批在出：这一单排队，排队记录里看得到这单出什么、推哪台
            Click(w, "library.hero.androidFirstPack");
            Dispatcher.UIThread.RunJobs();
            var queued = ((System.Collections.IEnumerable)Get(w, "exportQueue")!).Cast<object>().Select(q => ((LibraryGame)q.GetType().GetField("Item1")!.GetValue(q)!).Id).ToList();
            var only = (System.Collections.IDictionary)Get(w, "androidOnly")!;
            if (!queued.Contains(ready.Id) || !only.Contains(ready.Id) || only[ready.Id] as string != "R5CT00PROBE")
                throw new InvalidOperationException($"排队 {string.Join(",", queued)}，只出安卓记录 {(only.Contains(ready.Id) ? only[ready.Id] ?? "null" : "没有")}");
            Set(w, "batchRunning", false);
        });

        MenuItem MenuOf(EnvironmentWindow w, string gameId, string item) =>
            (w.GetVisualDescendants().OfType<Control>().FirstOrDefault(c => Id(c) == "library.card." + gameId)?.ContextMenu ?? throw new InvalidOperationException("找不到卡片右键菜单 " + gameId))
                .Items.OfType<MenuItem>().FirstOrDefault(m => Id(m) == "library.card." + item) ?? throw new InvalidOperationException("右键菜单没有 " + item);
        string? Tip(Control c) => ToolTip.GetTip(c) as string;
        Case("置灰原因·这款在更新", w =>
        {
            Set(w, "catalog", new LibraryCatalog([ready, fresh], true, "密钥已就绪"));
            Set(w, "selectedGame", ready.Id); Set(w, "page", "library");
            w.GetType().GetMethod("BeginJob", F)!.Invoke(w, [Enum.Parse(w.GetType().GetNestedType("JobKind", BindingFlags.NonPublic)!, "Update"), ready.Id]);
            Render(w);
            var want = T(w, "entry.blocked.updating");
            var problems = new List<string>();
            if (want != "正在更新这款，完成后可用") problems.Add("文案：" + want);
            if (FirstPack(w) is not Button first) problems.Add("没有「出安卓包」");
            else if (first.IsEnabled || Tip(first) != want || !ToolTip.GetShowOnDisabled(first)) problems.Add($"「出安卓包」可点 {first.IsEnabled}、提示 {Tip(first)}");
            var export = Buttons(w).First(b => Id(b) == "library.hero.export");
            if (!export.IsEnabled || Tip(export) is not null) problems.Add($"「导出…」原判据不看更新：可点 {export.IsEnabled}、提示 {Tip(export)}");
            foreach (var item in new[] { "export", "cheats" })
            {
                var m = MenuOf(w, ready.Id, item);
                if (m.IsEnabled || Tip(m) != want || !ToolTip.GetShowOnDisabled(m)) problems.Add($"右键 {item}：可点 {m.IsEnabled}、提示 {Tip(m)}");
            }
            var other = MenuOf(w, fresh.Id, "export");
            if (!other.IsEnabled || Tip(other) is not null) problems.Add($"别的款右键出包：可点 {other.IsEnabled}、提示 {Tip(other)}");
            if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
        });

        Case("置灰原因·存放位置没连上", w =>
        {
            var away = ready with { Location = new GameLocation("offline", "", "", "PROBE-DISK", false) };
            Set(w, "catalog", new LibraryCatalog([away, fresh], true, "密钥已就绪"));
            Set(w, "selectedGame", away.Id); Set(w, "page", "library"); Render(w);
            var want = T(w, "entry.blocked.offline");
            var problems = new List<string>();
            if (want != "存放位置没连上，连上后可用") problems.Add("文案：" + want);
            if (FirstPack(w) is not Button first) problems.Add("没有「出安卓包」");
            else if (first.IsEnabled || Tip(first) != want) problems.Add($"「出安卓包」可点 {first.IsEnabled}、提示 {Tip(first)}");
            var export = Buttons(w).First(b => Id(b) == "library.hero.export");
            if (export.IsEnabled || Tip(export) != want) problems.Add($"「导出…」可点 {export.IsEnabled}、提示 {Tip(export)}");
            var m = MenuOf(w, away.Id, "export");
            if (m.IsEnabled || Tip(m) != want) problems.Add($"右键出包：可点 {m.IsEnabled}、提示 {Tip(m)}");
            if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
        });

        Case("置灰原因·右键移动（还没有游戏文件夹）/ 清除缓存（在出别的款）", w =>
        {
            // ready / fresh 没给存放位置 → LocationState 是 none（作业层「还没建」）
            Set(w, "catalog", new LibraryCatalog([ready, fresh], true, "密钥已就绪"));
            Set(w, "selectedGame", ready.Id); Set(w, "page", "library"); Render(w);
            var problems = new List<string>();
            var noFolder = T(w, "entry.blocked.noFolder");
            if (noFolder != "这款还没有自己的游戏文件夹，没有东西可移动") problems.Add("文案：" + noFolder);
            var move = MenuOf(w, ready.Id, "move");
            if (move.IsEnabled || Tip(move) != noFolder || !ToolTip.GetShowOnDisabled(move)) problems.Add($"右键移动：可点 {move.IsEnabled}、提示 {Tip(move)}");
            w.GetType().GetMethod("BeginJob", F)!.Invoke(w, [Enum.Parse(w.GetType().GetNestedType("JobKind", BindingFlags.NonPublic)!, "Pack"), fresh.Id]);
            Render(w);
            var other = T(w, "entry.blocked.packingOther");
            if (other != "正在出别的游戏的包（出包要用共用的缓存），出完后可用") problems.Add("文案：" + other);
            var clear = MenuOf(w, ready.Id, "clearCache");
            if (clear.IsEnabled || Tip(clear) != other || !ToolTip.GetShowOnDisabled(clear)) problems.Add($"右键清缓存（出别的款）：可点 {clear.IsEnabled}、提示 {Tip(clear)}");
            var self = MenuOf(w, fresh.Id, "clearCache");
            if (self.IsEnabled || Tip(self) != T(w, "entry.blocked.packing")) problems.Add($"右键清缓存（出的就是这款）：可点 {self.IsEnabled}、提示 {Tip(self)}");
            var export = MenuOf(w, ready.Id, "export");
            if (!export.IsEnabled || Tip(export) is not null) problems.Add($"出别的款时这款右键出包应照常：可点 {export.IsEnabled}、提示 {Tip(export)}");
            if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
        });

        foreach (var width in new[] { 1280.0, 760.0 })
            foreach (var lang in new[] { "zh-Hans", "zh-Hant", "en", "ja", "es", "fr" })
                foreach (var (stateName, g) in new[] { ("firstpack", ready), ("update", ready with { AndroidReady = true, AndroidUpdate = ["game"] }) })
                    Case($"游戏页最挤一排（建议更新 + 导出…）+ 安卓那一格·{stateName}·{lang}·{width}", w =>
                    {
                        Set(w, "language", lang);
                        Set(w, "catalog", new LibraryCatalog([g, fresh], true, "密钥已就绪"));
                        Set(w, "updateHintsFor", "probe-library");
                        ((Dictionary<string, string[]>)Get(w, "updateHints")!)[g.Id] = ["rewriter"];
                        Set(w, "selectedGame", g.Id); Set(w, "page", "library"); Render(w);
                        var row = new[] { "library.hero.update", "library.hero.export", stateName == "firstpack" ? "library.hero.androidFirstPack" : "library.hero.androidUpdate" }
                            .Select(id => Buttons(w).FirstOrDefault(b => Id(b) == id) ?? throw new InvalidOperationException("缺 " + id)).ToList();
                        var problems = new List<string>();
                        foreach (var b in row)
                        {
                            var right = Avalonia.VisualExtensions.TranslatePoint(b, new Avalonia.Point(b.Bounds.Width, 0), w)?.X ?? double.MaxValue;
                            if (right > w.Bounds.Width) problems.Add($"{Id(b)} 出了窗口（右边 {right:0} > {w.Bounds.Width:0}）");
                            foreach (var tb in b.GetVisualDescendants().OfType<TextBlock>())
                                if (tb.TextLayout.TextLines.Count != 1 || tb.TextLayout.TextLines.Any(l => l.HasCollapsed)) problems.Add($"{Id(b)} 字不是完整一行：{tb.Text}");
                        }
                        if (problems.Count > 0) throw new InvalidOperationException(string.Join("；", problems));
                        Shot(w, $"hero_android_{stateName}_{lang}_{width:0}");
                    }, width);

        Console.WriteLine($"{(fails == 0 ? "✓" : "✗")} 安卓入口：{total} 例，不通 {fails}");
        return fails == 0 ? 0 : 1;

        void Shot(EnvironmentWindow w, string name)
        {
            var bmp = w.CaptureRenderedFrame();
            if (bmp is not null) { using var s = File.OpenWrite(Path.Combine(outDir, name + ".png")); bmp.Save(s); }
        }
    }

    static void Render(EnvironmentWindow w) { w.GetType().GetMethod("Render", F, Type.EmptyTypes)!.Invoke(w, []); Dispatcher.UIThread.RunJobs(); }
    static string T(EnvironmentWindow w, string key) => (string)w.GetType().GetMethod("T", F, [typeof(string)])!.Invoke(w, [key])!;
    static IEnumerable<Button> Buttons(Window w) => w.GetVisualDescendants().OfType<Button>();
    static string? Id(Control c) => Avalonia.Automation.AutomationProperties.GetAutomationId(c);
    static List<string> Ids(Window w) => w.GetVisualDescendants().OfType<Control>().Select(Id).OfType<string>().ToList();
    static List<string> Texts(Window w) => w.GetVisualDescendants().OfType<TextBlock>().Select(t => t.Text ?? "").ToList();
    static string Text(Button b) => b.Content is TextBlock tb ? tb.Text ?? "" : b.Content?.ToString() ?? "";
    static void Click(EnvironmentWindow w, string id)
    {
        (Buttons(w).FirstOrDefault(b => Id(b) == id) ?? throw new InvalidOperationException("找不到按钮 " + id)).RaiseEvent(new RoutedEventArgs(Button.ClickEvent));
        Dispatcher.UIThread.RunJobs();
    }

    static void Set(object obj, string field, object? value)
    {
        var fi = obj.GetType().GetField(field, BindingFlags.NonPublic | BindingFlags.Instance);
        if (fi is not null) { fi.SetValue(obj, value); return; }
        (obj.GetType().GetProperty(field, F) ?? throw new MissingMemberException(field)).SetValue(obj, value);
    }

    static object? Get(object obj, string field)
    {
        var fi = obj.GetType().GetField(field, BindingFlags.NonPublic | BindingFlags.Instance);
        if (fi is not null) return fi.GetValue(obj);
        return (obj.GetType().GetProperty(field, F) ?? throw new MissingMemberException(field)).GetValue(obj);
    }
}
