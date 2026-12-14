using Ryujinx.HLE;
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;

namespace S2A.Services
{
    // 存档位置 SaveData（11-09 维护者定：每款游戏一个固定文件夹，里面就是原生存档格式；放进去就能用；Mac ↔ iPhone 原样拷就互通）。
    //   路径由平台给 S2A_SAVE_FOLDER（共享层不判平台）：Mac 作业层 = <存放位置>/games/<英文名>/SaveData（pack/jobs/build.py）；
    //   iOS 起局设置注入（ios/settings.m）= 本款文档根下的 SaveData（多款容器 Documents/games/<游戏号>/SaveData，单款包 Documents/SaveData）。
    //   没给 = 不启用（安卓平台自管存档、Mac 上不经作业层的开发起局）。
    //   起局（游戏开跑前，Application.Register）：存档位置的内容和 App 上次写入 / 读入时不一样 → 玩家放了新的 → 识别后整棵换掉当前存档；一样 → 不动。
    //   退出（收局，存档服务还在）：当前存档按固定结构写回 save/（账号存档，只有设备存档的游戏是设备存档）+ save_device/（两种都有时的设备存档）；
    //   这一局里存档位置被玩家动过就不写回（保住刚放进来的，下次起局读它）；起局时放进来的没认出也不写回（原样留给玩家改）。
    //   「一样不一样」= 存档位置里所有文件的相对路径、大小与内容哈希的摘要，记在数据根的 savedata-state.txt（审计 P1-163：原先用修改时间，
    //   同大小保留时间的替换看不出来、只动了修改时间又会让本局进度不写回、下次起局被文件夹里的旧内容盖掉）；
    //   认不出的原因写数据根的 savedata-problem.txt（存档管理页读它给玩家看），读入成功就删掉。
    //   识别规则同电脑端 pack/jobs/save_formats.py（JKSV / Checkpoint / Ryujinx / yuzu / NX2Apple / 裸文件），两端都走这一份
    public static class SaveFolder
    {
        public const string StateFile = "savedata-state.txt", ProblemFile = "savedata-problem.txt";
        static readonly HashSet<string> Skip = new(StringComparer.OrdinalIgnoreCase) { ".DS_Store", "Thumbs.db", "desktop.ini", "edizon_save_metadata.json" };
        static readonly HashSet<string> RyuMeta = new() { "ExtraData0", "ExtraData1" };
        static string _atLaunch;   // 起局时存档位置的摘要：退出时对不上 = 这一局里被玩家动过
        static ulong _programId;
        static bool _keep;         // 起局时放进来的没认出：这一局不写回，原样留给玩家改（不然退出时被当前存档盖掉，玩家放错的东西就没了）
        static readonly System.Collections.Concurrent.ConcurrentDictionary<string, (string atLaunch, bool keep)> _secondaryStates = new(StringComparer.Ordinal);
        static Ryujinx.HLE.HOS.Services.Account.Acc.UserId _primaryUser;

        public static string Folder()
        {
            if (Host.Configuration != null) return Host.Configuration.SaveFolder;
            string dir = Environment.GetEnvironmentVariable("S2A_SAVE_FOLDER");
            return string.IsNullOrEmpty(dir) ? null : dir;
        }
        static string DataRoot() => Ryujinx.Common.Configuration.AppDataManager.BaseDirPath;
        // 本地玩家（#623，LocalPlayer.cs）：每个玩家一个存档位置，两个记录文件也按玩家分；第一个玩家仍是原文件名（升级后接着用）
        internal static string StatePath(string suffix = null) => Path.Combine(DataRoot(), Path.GetFileNameWithoutExtension(StateFile) + (suffix ?? LocalPlayer.FileSuffix()) + ".txt");
        internal static string ProblemPath(string suffix = null) => Path.Combine(DataRoot(), Path.GetFileNameWithoutExtension(ProblemFile) + (suffix ?? LocalPlayer.FileSuffix()) + ".txt");

        // 存档管理导出的备份包（#2216：玩家会把它放进存档位置）。它不是原生存档：不算进摘要和识别（不然摘要一变就读入——旁边有上次写回的 save/ 时
        //   用那份旧档盖掉之后的进度，只有它时整棵存档换成它），写回换新目录时原样带过去（不然玩家的备份被删）。恢复走存档管理的「检查 → 确认」
        internal static bool IsBackup(string name) => name.EndsWith(".s2asave", StringComparison.OrdinalIgnoreCase);

        // ---- 摘要 ----
        internal static List<string> Files(string dir, bool backups = false)
        {
            var list = new List<string>();
            if (!Directory.Exists(dir)) return list;
            foreach (string f in Directory.EnumerateFiles(dir, "*", SearchOption.AllDirectories))
            {
                string rel = Path.GetRelativePath(dir, f);
                if (rel.Split(Path.DirectorySeparatorChar).Any(p => p.StartsWith('.') || Skip.Contains(p)) || (!backups && IsBackup(rel))) continue;
                list.Add(rel);
            }
            list.Sort(StringComparer.Ordinal);
            return list;
        }
        internal static string Digest(string dir, bool backups = false, bool core = false)
        {
            var files = Files(dir, backups);
            if (core) files.RemoveAll(f => !Core(f));
            if (files.Count == 0) return "";
            var sb = new StringBuilder();
            foreach (string rel in files)
            {
                string f = Path.Combine(dir, rel);
                byte[] h; using (var st = File.OpenRead(f)) h = SHA256.HashData(st);   // 按内容：修改时间被同步盘 / 拷贝工具改了不算换过，保留时间的替换也看得出来
                sb.Append(rel).Append('\t').Append(new FileInfo(f).Length).Append('\t').Append(Convert.ToHexString(h)).Append('\n');
            }
            return Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(sb.ToString())));
        }

        // 「玩家放没放新存档」的记录：固定结构（写回出来的 save / save_device / user）只看这三样，旁边多出来的文件不算（#2216：多放一个文件
        //   原先就算变了，用上次写回的旧档盖掉之后没写回的进度）；别的布局（裸文件 / JKSV / Checkpoint …）照旧看全部
        static bool Fixed(string folder)
        {
            var names = Directory.Exists(folder) ? Subdirs(folder).Select(Path.GetFileName).ToList() : [];
            return names.Any(n => n is "save" or "save_device") && names.All(n => n is "save" or "save_device" || n.EndsWith(".work") || n.EndsWith(".new"));
        }
        static bool Core(string rel) => rel == "user" || rel.StartsWith("save" + Path.DirectorySeparatorChar) || rel.StartsWith("save_device" + Path.DirectorySeparatorChar);
        internal static string Mark(string folder) => Digest(folder, false, Fixed(folder));

        // 0.2.5 及更早写 savedata-state.txt 用的摘要（路径 + 大小 + 修改时间，P1-163 之前）：只用来认「旧版写回后没被动过」（#755），不再写这种摘要
        internal static string LegacyDigest(string dir)
        {
            var files = Files(dir);
            if (files.Count == 0) return "";
            var sb = new StringBuilder();
            foreach (string rel in files)
            {
                var fi = new FileInfo(Path.Combine(dir, rel));
                sb.Append(rel).Append('\t').Append(fi.Length).Append('\t').Append(fi.LastWriteTimeUtc.Ticks).Append('\n');
            }
            return Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(sb.ToString())));
        }

        // ---- 识别：→ [(类型, 目录)]，类型 save / account / device；认不出 / 不是这款 → why 非空 ----
        static bool HasFiles(string d) => Files(d).Any(f => !RyuMeta.Contains(Path.GetFileName(f)));
        static List<string> Subdirs(string d) => Directory.EnumerateDirectories(d).Where(x => !Path.GetFileName(x).StartsWith('.')).OrderBy(x => x, StringComparer.Ordinal).ToList();
        static List<string> TopNames(string d) => Directory.EnumerateFileSystemEntries(d).Select(Path.GetFileName).Where(n => !n.StartsWith('.') && !Skip.Contains(n) && !RyuMeta.Contains(n) && !IsBackup(n)).ToList();
        static string Latest(string d) => Subdirs(d).OrderBy(x => Directory.GetLastWriteTimeUtc(x)).ThenBy(x => x, StringComparer.Ordinal).LastOrDefault() ?? d;
        static readonly Regex Hex16 = new("^[0-9a-fA-F]{16}$"), Hex32 = new("^[0-9a-fA-F]{32}$"), Checkpoint = new(@"^0x([0-9a-fA-F]{16})(?: .*)?$");

        // ownTop：这款游戏自己写出的存档顶层名字（当前存档已提交副本的顶层），只用来判「外面唯一一层文件夹是包装还是游戏自己的目录」
        internal static List<(string kind, string dir)> Detect(string folder, ulong programId, ICollection<string> ownTop, out string why)
        {
            why = null;
            string pid = programId.ToString("x16");
            var subs = Subdirs(folder);
            var names = subs.Select(Path.GetFileName).ToList();
            // ① 固定结构 / NX2Apple：save / save_device（旁边的 .work / .new 是未提交副本）
            if (names.Count > 0 && names.All(n => n is "save" or "save_device" || n.EndsWith(".work") || n.EndsWith(".new")) && names.Any(n => n is "save" or "save_device"))
            {
                var r = new List<(string, string)>();
                string save = Path.Combine(folder, "save"), dev = Path.Combine(folder, "save_device");
                if (Directory.Exists(save) && HasFiles(save)) r.Add(("save", save));
                if (Directory.Exists(dev) && HasFiles(dev)) r.Add(("device", dev));
                if (r.Count > 0) return r;
            }
            // ② Ryujinx 导出（…/<16 位编号>/0，同级 ExtraData0 开头 0x40 字节是存档属性：程序号 u64、用户号 16 字节、系统存档号 u64、类型 u8 在 0x20）
            var ryu = new List<(string kind, string dir)>();
            foreach (string d in Directory.EnumerateDirectories(folder, "0", SearchOption.AllDirectories))
            {
                string parent = Path.GetDirectoryName(d), meta = Path.Combine(parent, "ExtraData0");
                if (!Hex16.IsMatch(Path.GetFileName(parent)) || !File.Exists(meta) || new FileInfo(meta).Length < 0x40) continue;
                byte[] a = new byte[0x40]; using (var s = File.OpenRead(meta)) s.ReadExactly(a);
                ulong prog = BitConverter.ToUInt64(a, 0), staticId = BitConverter.ToUInt64(a, 0x18); byte type = a[0x20];
                if (prog == 0 || staticId != 0 || type is not (1 or 3)) continue;
                if (prog != programId) { why = $"这是另一款游戏的存档（程序号 {prog:x16}）"; continue; }
                ryu.Add((type == 1 ? "account" : "device", d));
            }
            if (ryu.Count > 0) { why = null; return ryu; }
            if (why != null) return null;
            // ③ yuzu：…/0000000000000000/<32 位用户号>/<程序号>/（用户号全 0 = 设备存档）
            foreach (string d in Directory.EnumerateDirectories(folder, "*", SearchOption.AllDirectories))
            {
                string user = Path.GetFileName(Path.GetDirectoryName(d)), zero = Path.GetFileName(Path.GetDirectoryName(Path.GetDirectoryName(d)) ?? "");
                if (!Hex16.IsMatch(Path.GetFileName(d)) || !Hex32.IsMatch(user) || zero != "0000000000000000") continue;
                if (!Path.GetFileName(d).Equals(pid, StringComparison.OrdinalIgnoreCase)) { why = $"这是另一款游戏的存档（程序号 {Path.GetFileName(d).ToLowerInvariant()}）"; continue; }
                return [(user.Trim('0').Length == 0 ? "device" : "account", d)];
            }
            if (why != null) return null;
            // ④ Checkpoint：0x<程序号> <游戏名>/<时间戳>/，取最新一份
            foreach (string d in Directory.EnumerateDirectories(folder, "0x*", SearchOption.AllDirectories))
            {
                var m = Checkpoint.Match(Path.GetFileName(d)); if (!m.Success) continue;
                if (!m.Groups[1].Value.Equals(pid, StringComparison.OrdinalIgnoreCase)) { why = $"这是另一款游戏的存档（程序号 {m.Groups[1].Value.ToLowerInvariant()}）"; continue; }
                return [("save", Latest(d))];
            }
            if (why != null) return null;
            // ⑤ JKSV / 裸文件：路径里没有程序号。JKSV/<游戏名>/<用户名 - 时间>/：往下走到第一层有文件的目录，同层多份取最新；
            //   裸文件：外面只套着一层文件夹（拖进来的整个文件夹），且游戏已有存档、那层名字不是它自己存档里的顶层名字 → 剥掉
            string cur = folder; bool jksv = false;   // 剥过 JKSV 这层：下面的游戏名层、单份时间戳层都是 JKSV 的包装，照剥
            for (int guard = 0; guard < 8; guard++)
            {
                var top = TopNames(cur);
                bool files = Directory.EnumerateFiles(cur).Any(f => { string n = Path.GetFileName(f); return !n.StartsWith('.') && !Skip.Contains(n) && !IsBackup(n); });
                var dirs = Subdirs(cur);
                if (files || dirs.Count == 0) break;
                if (dirs.Count == 1)
                {
                    string n = Path.GetFileName(dirs[0]);
                    if (n == "cheats") break;   // 只有金手指：下面判掉，不当包装层钻进去
                    // 游戏自己存档里的顶层名字先判（审计 P1-161：原先 16 / 32 位十六进制名字即使是游戏自己的目录也剥）；
                    //   游戏还没有存档（第一次放进来，ownTop 空）时不知道这层是不是游戏自己的，只剥 JKSV，别的名字（含十六进制名，余项）原样当存档根
                    //   （剥错会让游戏读不到、退出又写回空档）；十六进制编号层只在上面已认出的 Ryujinx / yuzu 结构里剥
                    if (ownTop.Contains(n)) break;
                    if (n == "JKSV") jksv = true;
                    if (jksv || ownTop.Count > 0) { cur = dirs[0]; continue; }
                    break;
                }
                // 多个子目录：全是 JKSV 时间戳目录（「用户名 - 2026.11.09 @ 12.00.00」）→ 取最新；否则这层就是存档根
                if (dirs.All(x => Regex.IsMatch(Path.GetFileName(x), @" - \d{4}\.\d{2}\.\d{2} @ \d{2}\.\d{2}\.\d{2}$"))) { cur = Latest(cur); continue; }
                break;
            }
            if (TopNames(cur).Count == 1 && TopNames(cur)[0] == "cheats") { why = "放进来的是金手指（cheats），不是存档"; return null; }
            if (!HasFiles(cur)) { why = "存档位置里没有能用的存档文件"; return null; }
            // save/ 没了只剩写回时带的 user（用户号）：不是存档（#2216 扫诊断：原先整棵存档换成这个 32 字节的文件）
            if (cur == folder && subs.Count == 0 && Files(folder).All(f => f == "user")) { why = "存档位置里没有能用的存档文件"; return null; }
            // 只有孤零零一个文件、游戏已有存档、这个名字不是它自己存档里的：不当存档（#2216，不然整棵存档换成它）
            if (cur == folder && subs.Count == 0 && ownTop.Count > 0 && TopNames(cur) is [var only] && !ownTop.Contains(only))
            {
                why = "存档位置里只有一个认不出的文件，不像这款游戏的存档"; return null;
            }
            return [("save", cur)];
        }

        // 写回换到一半被打断（审计 P2-267：先把现目录改名 .old、再把 .next 改名成现目录，中间断了下次起局会把空目录当「还没有存档」）：
        //   .next 是写全了的本局进度，优先放回；没有 .next 才放回 .old。不放 .old 盖 .next：那样下次起局会把旧档当玩家新放的、盖掉进度
        static void Recover(string folder)
        {
            string trim = folder.TrimEnd(Path.DirectorySeparatorChar), next = trim + ".next", old = trim + ".old";
            if (Directory.Exists(folder)) return;   // 现目录在：没断在换的那一下（残留的 .old / .next 由下次写回开头清）
            string back = Directory.Exists(next) ? next : Directory.Exists(old) ? old : null;
            if (back == null) return;
            Directory.Move(back, folder);
            if (Directory.Exists(old)) Directory.Delete(old, true);
            Console.Error.WriteLine($"S2A 存档位置：上次写回换到一半，放回{(back == next ? "写全了的本局进度" : "换之前的内容")}");
        }

        // 存档位置里的用户号（审计 P1-162：游戏把用户号记在存档里，对不上会当新玩家；原先写回丢了它、Ryujinx 导出里的也不套用）：
        //   固定结构写回的 user 文件（32 位十六进制，同 S2A_SAVE_DIR/user），否则 Ryujinx 导出账号存档 ExtraData0 偏移 0x8 的 16 字节（这款、类型 1）
        public static string FolderUser(string folder, ulong programId)   // public：存档事务（另编进 tests/save_transfer 工程）认第一个玩家要用（审计 P1-178）
        {
            if (folder == null || !Directory.Exists(folder)) return null;
            string f = Path.Combine(folder, "user");
            if (File.Exists(f)) { string hex = File.ReadAllText(f).Trim(); return Hex32.IsMatch(hex) ? hex.ToLowerInvariant() : null; }
            foreach (string meta in Directory.EnumerateFiles(folder, "ExtraData0", SearchOption.AllDirectories))
            {
                if (new FileInfo(meta).Length < 0x40) continue;
                byte[] a = new byte[0x40]; using (var s = File.OpenRead(meta)) s.ReadExactly(a);
                if (BitConverter.ToUInt64(a, 0) != programId || a[0x20] != 1 || BitConverter.ToUInt64(a, 0x18) != 0) continue;
                var id = new Ryujinx.HLE.HOS.Services.Account.Acc.UserId(a[0x8..0x18]);
                if (!id.IsNull) return id.ToString();
            }
            return null;
        }
        // 建存档之前调（Application.Register，EnsureSaveData 之前；同 Saves.SelectUser）：存档位置里有用户号就以它为当前用户。
        //   返回 true = 存档位置里记了用户号、已套上（本地玩家的第一个玩家据此决定要不要回缺省用户，LocalPlayer.cs）
        public static bool SelectUser(Switch device, ulong programId)
        {
            string folder = Folder();
            if (folder == null) return false;
            try
            {
                Recover(folder);
                string hex = FolderUser(folder, programId);
                if (hex == null) return false;
                var id = new Ryujinx.HLE.HOS.Services.Account.Acc.UserId(hex);
                var accounts = device.System.AccountManager;
                if (accounts.LastOpenedUser.UserId.ToString() != id.ToString())
                {
                    accounts.AddUser("Player", Ryujinx.Common.EmbeddedResources.Read("Ryujinx.HLE/HOS/Services/Account/Acc/DefaultUserImage.jpg"), id);
                    accounts.OpenUser(id);
                }
                Console.Error.WriteLine($"S2A 存档位置：当前用户 {accounts.LastOpenedUser.UserId}（存档里记的用户号）");
                return true;
            }
            catch (Exception e) { Red.Report("存档位置：用户号没套上，沿用当前用户", e.Message); return false; }
        }

        // ---- 起局读入 ----
        public static void ReadIn(Switch device, ulong programId)
        {
            string folder = Folder();
            if (folder == null) return;
            _programId = programId; _keep = false;
            _secondaryStates.Clear();
            _primaryUser = device.System.AccountManager.LastOpenedUser.UserId;
            ReadInFor(device, programId, folder, StatePath(), ProblemPath(), null, out _atLaunch, out _keep);
            var activeUid = device.System.AccountManager.LastOpenedUser.UserId;
            foreach (var p in LocalPlayer.AllPlayers)
            {
                if (p.UserId == activeUid || string.IsNullOrEmpty(p.FolderPath)) continue;
                ReadSecondary(device, p);
            }
        }

        internal static void ReadSecondary(Switch device, LocalPlayer.PlayerEntry player)
        {
            if (player.FolderPath == null || _programId == 0) return;
            ReadInFor(device, _programId, player.FolderPath, StatePath(player.FileSuffix), ProblemPath(player.FileSuffix),
                player.UserId, out string atLaunch, out bool keep);
            _secondaryStates[player.FolderPath] = (atLaunch, keep);
        }

        static void ReadInFor(Switch device, ulong programId, string folder, string state, string problem, Ryujinx.HLE.HOS.Services.Account.Acc.UserId? targetUserId, out string atLaunch, out bool keep)
        {
            atLaunch = null; keep = false;
            try
            {
                Recover(folder);
                Directory.CreateDirectory(folder);   // 玩家第一次就能在访达 / 「文件」App 里看到这个文件夹
                string now = Mark(folder), all = Digest(folder);
                atLaunch = all;
                string last = File.Exists(state) ? File.ReadAllText(state).Trim() : null;
                if (now == "" || now == last)   // 空的（还没写回过）/ 和上次一样：沿用当前存档
                {
                    if (all != now) Console.Error.WriteLine("【黄】S2A 存档位置：存档没变，旁边有不是存档的文件，不读入、写回时原样留着");
                    return;
                }
                // 记录是 0.2.5 及更早按修改时间算的（#755：升级后第一次起局，新摘要与旧记录必然不等，原先当成「玩家放了新存档」读入，
                //   把当前进度换成旧版最后一次正常退出时写回的那份——旧版崩溃退出不写回，那份可能更旧）：按旧算法对上 = 旧版写回后没被动过，
                //   沿用当前存档，记录改写成新摘要
                if (last != null && last == LegacyDigest(folder)) { File.WriteAllText(state, now); Console.Error.WriteLine("S2A 存档位置：旧版记录、写回后没被动过，沿用当前存档（记录改成新格式）"); return; }
                // 记录是把旁边的文件 / 备份包也算进摘要的旧版写的（#2216）：都没动过 → 沿用当前存档，记录改写成新写法
                if (last != null && (last == all || last == Digest(folder, true))) { File.WriteAllText(state, now); Console.Error.WriteLine("S2A 存档位置：记录是旧写法、存档没被动过，沿用当前存档（记录改成新格式）"); return; }
                var top = new HashSet<string>(OwnTop(device, programId, targetUserId));
                var src = Detect(folder, programId, top, out string why);
                if (src == null)
                {
                    keep = true;
                    File.WriteAllText(problem, why);
                    Red.Report("存档位置：认不出放进来的存档，沿用当前存档", $"{why}（{folder}）");
                    return;
                }
                Saves.SeedFrom(device, programId, src, targetUserId);
                File.WriteAllText(state, now);
                File.Delete(problem);
                Console.Error.WriteLine($"S2A 存档位置：读入玩家放进来的存档 {string.Join("、", src.Select(x => x.kind + " ← " + Path.GetRelativePath(folder, x.dir)))}");
            }
            catch (InvalidOperationException) { throw; }   // 拷入 / 提交失败：本次起局失败（同 S2A_SAVE_DIR）
            catch (Exception e) { Red.Report("存档位置：读入失败，沿用当前存档", e.Message); }
        }
        static IEnumerable<string> OwnTop(Switch device, ulong programId, Ryujinx.HLE.HOS.Services.Account.Acc.UserId? targetUserId = null)
        {
            string tmp = Path.Combine(Path.GetTempPath(), $"s2a_savedata_top_{Environment.ProcessId}");
            try { return Saves.Snapshot(device, programId, tmp, targetUserId) > 0 ? Subdirs(tmp).Where(d => Path.GetFileName(d) != "user").SelectMany(TopNames).ToList() : []; }
            finally { if (Directory.Exists(tmp)) Directory.Delete(tmp, true); }
        }

        // ---- 退出写回 ----
        public static void WriteBack(Switch device)
        {
            string folder = Folder();
            if (folder == null || _programId == 0 || device == null) return;
            WriteBackFor(device, folder, StatePath(), _atLaunch, _keep, _primaryUser.IsNull ? null : _primaryUser);
            var activeUid = _primaryUser;
            var appOpened = new HashSet<Ryujinx.HLE.HOS.Services.Account.Acc.UserId>(
                device.System.AccountManager.GetApplicationOpenedUsers().Select(u => u.UserId));
            foreach (var p in LocalPlayer.AllPlayers)
            {
                if (p.UserId == activeUid || string.IsNullOrEmpty(p.FolderPath)) continue;
                if (!LocalPlayer.WasPlayerUsedInSession(p.UserId) && !appOpened.Contains(p.UserId)) continue;
                if (!_secondaryStates.TryGetValue(p.FolderPath, out var st)) continue;
                WriteBackFor(device, p.FolderPath, StatePath(p.FileSuffix), st.atLaunch, st.keep, p.UserId);
            }
        }
        static void WriteBackFor(Switch device, string folder, string statePath, string atLaunch, bool keep, Ryujinx.HLE.HOS.Services.Account.Acc.UserId? targetUserId)
        {
            if (keep) { Console.Error.WriteLine("S2A 存档位置：起局时放进来的没认出，不写回（原样留着，原因见存档管理页）"); return; }
            if (atLaunch != null && Digest(folder) != atLaunch)
            {
                Console.Error.WriteLine("S2A 存档位置：这一局里被玩家动过，不写回（下次起局读它）");
                return;
            }
            string snap = folder.TrimEnd(Path.DirectorySeparatorChar) + ".snap", next = folder.TrimEnd(Path.DirectorySeparatorChar) + ".next", old = folder.TrimEnd(Path.DirectorySeparatorChar) + ".old";
            try
            {
                foreach (string d in new[] { snap, next, old }) if (Directory.Exists(d)) Directory.Delete(d, true);
                if (Saves.Snapshot(device, _programId, snap, targetUserId) == 0) return;   // 这款没有存档：不动
                Directory.CreateDirectory(next);
                string acc = Path.Combine(snap, "account"), dev = Path.Combine(snap, "device");
                if (Directory.Exists(acc)) Directory.Move(acc, Path.Combine(next, "save"));
                // 设备存档全机共用、不分玩家：只写回第一个玩家的文件夹；副玩家的文件夹只放它自己的用户存档（多一份拷贝下次起局反倒要认）
                bool secondary = targetUserId is { } t && t != _primaryUser;
                if (!secondary && Directory.Exists(dev)) Directory.Move(dev, Path.Combine(next, Directory.Exists(acc) || Directory.Exists(Path.Combine(next, "save")) ? "save_device" : "save"));
                string user = Path.Combine(snap, "user");   // 用户号跟着写回（P1-162），下次起局 / 拷到另一台先套用它
                if (File.Exists(user)) File.Move(user, Path.Combine(next, "user"));
                // 玩家放的备份包、固定结构旁边不认识的文件带过去；带不过去就抛（这次不写回，存档位置原样）。别的布局里的裸文件是刚读进去的存档，不带
                bool fixedNow = Fixed(folder);
                foreach (string rel in Files(folder, true).Where(f => IsBackup(f) || (fixedNow && !Core(f) && !f.Contains(Path.DirectorySeparatorChar))))
                {
                    string to = Path.Combine(next, rel);
                    if (File.Exists(to)) continue;   // 当前存档里本来就有同名的：写回的那份为准
                    Directory.CreateDirectory(Path.GetDirectoryName(to));
                    File.Copy(Path.Combine(folder, rel), to);
                }
                if (Directory.Exists(folder)) Directory.Move(folder, old);
                Directory.Move(next, folder);
                if (Directory.Exists(old)) Directory.Delete(old, true);
                File.WriteAllText(statePath, Mark(folder));
                Console.Error.WriteLine($"S2A 存档位置：当前存档写回 {folder}");
            }
            catch (Exception e)
            {
                Red.Report("存档位置：写回失败（当前存档不受影响）", e.Message);
                if (!Directory.Exists(folder) && Directory.Exists(old)) Directory.Move(old, folder);   // 换到一半失败：把原来的放回去
            }
            finally
            {
                foreach (string d in new[] { snap, next }) if (Directory.Exists(d)) try { Directory.Delete(d, true); } catch (IOException) { }
            }
        }
    }
}
