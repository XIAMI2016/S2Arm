// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
using LibHac;
using LibHac.Fs;
using LibHac.Tools.FsSystem.RomFs;
using System;
using System.Collections.Generic;
using System.IO;
using Path = System.IO.Path;

namespace S2A.Services.Tests
{
    // DLC 的 RomFS 叠资源替换类 mod（#3093：DLC 语音 mod 不生效）：同一个 mods/ 里，romfs/ 只叠本体，romfs.<DLC 完整号>/ 只叠那个 DLC。
    //   本体经 RomFsMods.ApplyAtLaunch（同 Application.Register），DLC 经游戏挂载入口 S2AHooks.OpenAocDataStorage（同 fs OpenDataStorageByDataId）。
    //   期望值不跑被测实现：原包与 mod 的文件都是本测写下的固定字节（长度 × 一个字节），按「后叠的覆盖、各叠各的」手推
    public static unsafe partial class Program
    {
        [SoloTest("--aoc-romfs-mods", Booted = true)]
        static void AocRomFsMods()
        {
            const ulong App = 0x0100E95004038000UL, Dlc = App + 0x1000 + 1;
            string root = Path.Combine(Path.GetTempPath(), $"s2a_aoc_mods_{Environment.ProcessId}");
            string game = Path.Combine(root, "game"), mods = Path.Combine(root, "mods");
            static string Read(IStorage image, string path)
            {
                if (image == null) return "无镜像";
                var fs = new RomFsFileSystem(image);
                if (!fs.FileTable.TryOpenFile(path, out RomFileInfo info)) return "没有";
                byte[] b = new byte[info.Length];
                Result r = image.Read(fs.Header.DataOffset + info.Offset, b);
                if (r.IsFailure()) return r.ToString();
                return b.Length == 0 ? "0" : Array.TrueForAll(b, x => x == b[0]) ? $"{b.Length}×0x{b[0]:X2}" : $"{b.Length} 内容不齐";
            }
            string modsWas = Environment.GetEnvironmentVariable("S2A_MODS_DIR");
            try
            {
                if (Directory.Exists(root)) Directory.Delete(root, true);
                // 本体：Data/b.bin、voice/a.bin；DLC 1：voice/a.bin、voice/c.bin（同名文件故意两边都有，核「各叠各的」）
                RomFsModsFixture.MakeProgram(Path.Combine(root, "program"), new Dictionary<string, (int, byte)> { ["Data/b.bin"] = (1100, 0x22), ["voice/a.bin"] = (100, 0x33) }, false);
                RomFsModsFixture.Put(Path.Combine(game, "aoc", "1"), "voice/a.bin", 200, 0x44);
                RomFsModsFixture.Put(Path.Combine(game, "aoc", "1"), "voice/c.bin", 300, 0x55);
                File.WriteAllText(Path.Combine(game, "aoc.tsv"), $"idx\ttitle_id\tversion\tfiles\tbytes\n1\t{Dlc:x16}\t0\t2\t500\n");
                // 一个 mod 同时带本体与 DLC 的资源（玩家的语音 mod 常这样发：主程序一份、DLC 一份）
                RomFsModsFixture.Put(mods, "m1/romfs/Data/b.bin", 50, 0xB1);                   // 本体替换
                RomFsModsFixture.Put(mods, $"m1/romfs.{Dlc:X16}/voice/a.bin", 60, 0xD1);       // DLC 替换（长度不同）
                RomFsModsFixture.Put(mods, $"m1/romfs.{Dlc:X16}/voice/new.bin", 10, 0xD2);     // DLC 新增
                Environment.SetEnvironmentVariable("S2A_MODS_DIR", mods);

                Aoc.Reset(); Host.Device.System.ContentManager.ClearAocData();
                int nreg = Aoc.Register(game);
                IStorage dlc = Ryujinx.HLE.S2AHooks.OpenAocDataStorage?.Invoke(Dlc);
                Check("DLC 叠 mod：登记 / voice/a.bin（替换）/ voice/new.bin（新增）/ voice/c.bin（原样）/ Data/b.bin（本体的 mod 不进 DLC）",
                      "1 / 60×0xD1 / 10×0xD2 / 300×0x55 / 没有",
                      $"{nreg} / {Read(dlc, "/voice/a.bin")} / {Read(dlc, "/voice/new.bin")} / {Read(dlc, "/voice/c.bin")} / {Read(dlc, "/Data/b.bin")}");

                using IStorage main = RomFsModsFixture.Open(Path.Combine(root, "program"), false);
                using IStorage modded = RomFsMods.ApplyAtLaunch(main, 0, App);
                Check("本体叠 mod：Data/b.bin（替换）/ voice/a.bin（DLC 的 mod 不进本体）/ voice/new.bin",
                      "50×0xB1 / 100×0x33 / 没有",
                      $"{Read(modded, "/Data/b.bin")} / {Read(modded, "/voice/a.bin")} / {Read(modded, "/voice/new.bin")}");
            }
            finally
            {
                Aoc.Reset(); Host.Device.System.ContentManager.ClearAocData();
                Environment.SetEnvironmentVariable("S2A_MODS_DIR", modsWas);
                try { Directory.Delete(root, true); } catch (IOException) { } catch (UnauthorizedAccessException) { }
            }
        }
    }
}
