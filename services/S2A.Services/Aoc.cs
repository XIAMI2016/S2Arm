using LibHac.Fs;
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using Path = System.IO.Path;

namespace S2A.Services
{
    // 追加内容（DLC）登记（维护者 10-20：维护者 要暗黑2 认出术士君临 DLC，九款通用）。
    //   出包在游戏数据目录放 aoc.tsv（表头 idx / title_id / version / files / bytes，每个 DLC 一行；files = -1 = 仅授权，没有数据）
    //   与 aoc/<idx>/（该 DLC 数据分区 RomFS 解开后的目录树，仅 files ≥ 0 的有；目录不在时可以是同内容的标准 RomFS 镜像 aoc/<idx>.std）。
    //   全部 DLC（含仅授权）向 Ryujinx ContentManager 登记为已拥有 → aoc:u Count / List 按清单回答；
    //   游戏挂载数据（fs OpenDataStorageByDataId → ContentManager.GetAocDataStorage → S2AHooks.OpenAocDataStorage）：
    //   有数据的从 aoc/<idx>/ 现建 RomFS；仅授权的报红、不给数据（不静默回成功）
    public static class Aoc
    {
        public const string ListFile = "aoc.tsv";

        // 程序号 → 数据目录（null = 没有数据，原因在 _why）
        private static readonly Dictionary<ulong, string> _dirs = new();
        // 程序号 → 没有数据的原因：清单写没有数据（files = -1，出包时没拿到 / 解不开 / 只有授权），和清单写了 N 个文件、本机目录与镜像都不在（换资源包时被清掉、没解全），是两回事
        private static readonly Dictionary<ulong, string> _why = new();

        internal readonly record struct Row(ulong Id, string Dir, string Files, string Why);

        // 清单各行 → 程序号、数据目录、文件数原文、没有数据的原因（null = 有数据）
        internal static List<Row> Rows(string gameDir, string[] lines, int ci, int ct, int cf)
        {
            List<Row> rows = new();

            for (int n = 1; n < lines.Length; n++)
            {
                string[] c = lines[n].Split('\t');

                if (c.Length <= Math.Max(ci, Math.Max(ct, cf)) || !ulong.TryParse(c[ct].Trim().Replace("0x", ""), NumberStyles.HexNumber, null, out ulong id))
                {
                    continue;
                }

                string dir = Path.Combine(gameDir, "aoc", c[ci].Trim());
                rows.Add(new Row(id, dir, c[cf].Trim(), WhyNoData(c[cf].Trim(), Directory.Exists(dir) || RomFsIndex.StdOf(dir) != null)));   // 目录或标准 RomFS 镜像 aoc/<idx>.std
            }

            return rows;
        }

        internal static string Describe(Row r) => $"{r.Id:X16}（{(r.Why == null ? $"有数据 {r.Files} 个文件" : $"仅授权：{r.Why}")}）";

        // 一行清单算哪类；null = 有数据
        internal static string WhyNoData(string filesField, bool onDisk)
        {
            if (!int.TryParse(filesField, out int files)) return $"清单的文件数读不出「{filesField}」";
            if (files < 0) return "清单写没有数据";
            return onDisk ? null : $"清单写 {files} 个文件、数据目录和镜像都不在";
        }

        public static IReadOnlyDictionary<ulong, string> Registered => _dirs;

        internal static void Reset()
        {
            _dirs.Clear();
            _why.Clear();
            Ryujinx.HLE.S2AHooks.OpenAocDataStorage = null;
        }

        // 读 aoc.tsv 并登记；返回登记个数（没有清单回 0）
        public static int Register(string gameDir)
        {
            string list = Path.Combine(gameDir, ListFile);

            if (!File.Exists(list))
            {
                return 0;
            }

            Ryujinx.HLE.S2AHooks.OpenAocDataStorage = Open;
            string[] lines = File.ReadAllLines(list);
            string[] head = lines.Length > 0 ? lines[0].Split('\t') : Array.Empty<string>();
            int ci = Array.IndexOf(head, "idx"), ct = Array.IndexOf(head, "title_id"), cf = Array.IndexOf(head, "files");

            if (ci < 0 || ct < 0 || cf < 0)
            {
                Red.Report("DLC 清单表头不对（要 idx / title_id / files）", list);
                return 0;
            }

            List<string> got = new();

            foreach (Row r in Rows(gameDir, lines, ci, ct, cf))
            {
                bool data = r.Why == null;

                if (_dirs.TryAdd(r.Id, data ? r.Dir : null))
                {
                    Host.Device.System.ContentManager.AddAocItem(r.Id, data ? r.Dir : list, "", mergedToContainer: true);
                    if (!data) _why[r.Id] = r.Why;
                    got.Add(Describe(r));
                }
            }

            Console.Error.WriteLine($"[S2A DLC] 登记 {got.Count} 个已拥有：{string.Join("、", got)}");
            return got.Count;
        }

        private static IStorage Open(ulong id)
        {
            if (!_dirs.TryGetValue(id, out string dir))
            {
                return null;
            }

            if (dir == null)
            {
                Red.Report($"游戏要挂载仅授权 DLC {id:X16} 的数据（{_why.GetValueOrDefault(id, "原因不明")}，不给游戏假数据）", "");
                return null;
            }

            // aoc/<idx>/ 目录在照旧现建；不在、只有 aoc/<idx>.std（标准 RomFS 镜像，同本体 romfs.std）就整个交给游戏
            string std = RomFsIndex.StdOf(dir);
            Console.Error.WriteLine($"[S2A DLC] 挂载 {id:X16} ← {std ?? dir}");
            IStorage data = std != null ? RomFsIndex.OpenStd(std) : Application.RomFsFromDirectory(dir);
            // 资源替换类 mod 同本体走 RomFsMods（#3093：DLC 语音 mod 原先不叠）：DLC 只认 mods/<名>/romfs.<DLC 完整号>/，不认主程序的 romfs/
            return RomFsIndex.ReadLog(RomFsMods.ApplyAtLaunch(data, RomFsMods.AocProgramIndex, id), $"DLC {id:X16}");
        }
    }
}
