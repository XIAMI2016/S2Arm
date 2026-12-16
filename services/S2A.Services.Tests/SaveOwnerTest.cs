using System;
using System.Buffers.Binary;
using System.IO;
using LibHac;
using LibHac.Common;
using LibHac.Fs;
using LibHac.Fs.Fsa;
using LibHac.Fs.Shim;
using Path = System.IO.Path;

namespace S2A.Services.Tests
{
    // 存档属主（D-6BQ7 组：起局 MountSaveData 回 2002-6400）。走真起局 Application.Register + 游戏同一条路（ApplicationClient 的 fs 服务对象，fs 命令 51，程序号 0）按「本程序」开账号存档，
    //   过 LibHac 真判定（SaveDataAccessibilityChecker.CheckOpen：存档属主 = 本程序号或在 npdm 存档属主表里）。npdm 由仓库夹具 Homebrew.npdm 改：
    //   ACI 权限位 0（同玩家 0.7.2 日志「ACI 权限 0x0」，不靠 MountOthersSaveData 放行）、程序号与存档属主表按用例给。期望按判定规则手写：
    //   ① 共用属主形态：NACP 属主 0x0100BB9025FB4000、访问控制只列本程序 → 挂上，存档属主 = 本程序号
    //   ② 转换包形态：NACP 属主 0 → 挂上，属主 = 本程序号
    //   ③ 正当共用：NACP 属主在存档属主表里（读写）→ 挂上，属主照 NACP 不改
    //   ④ 旧版已按不许可的属主建好的存档：起局后挂上，属主改成本程序号，存档里的文件还在
    //   负对照（脚本外做）：去掉 Application.Register 里 SaveOwner.Set 那行，①②④ 回 2002-6400
    public static partial class Program
    {
        private const ulong ForeignOwner = 0x0100BB9025FB4000;

        // Homebrew.npdm 改成：程序号 pid（ACI 与 ACID 范围）、ACI 权限位 0、存档属主表 owners（号, 可访问性 1 读 2 写 3 读写）
        private static byte[] OwnerNpdm(ulong pid, params (ulong Id, byte Acc)[] owners)
        {
            byte[] d = File.ReadAllBytes(Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, "../../../../../compat/tree/src/Ryujinx.HLE/Homebrew.npdm")));
            int aci = (int)BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(0x70)), acid = (int)BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(0x78));
            Span<byte> a = d.AsSpan(aci);
            byte[] sac = a.Slice((int)BinaryPrimitives.ReadUInt32LittleEndian(a[0x28..]), (int)BinaryPrimitives.ReadUInt32LittleEndian(a[0x2C..])).ToArray();
            byte[] kac = a.Slice((int)BinaryPrimitives.ReadUInt32LittleEndian(a[0x30..]), (int)BinaryPrimitives.ReadUInt32LittleEndian(a[0x34..])).ToArray();
            int n = owners.Length, ids = (0x1C + 4 + n + 3) & ~3;
            byte[] fac = new byte[n == 0 ? 0x1C : ids + 8 * n];
            fac[0] = 1;   // 版本 1、权限位 0
            BinaryPrimitives.WriteUInt32LittleEndian(fac.AsSpan(0xC), 0x1C);
            BinaryPrimitives.WriteUInt32LittleEndian(fac.AsSpan(0x14), 0x1C);
            if (n > 0)
            {
                BinaryPrimitives.WriteUInt32LittleEndian(fac.AsSpan(0x18), (uint)(fac.Length - 0x1C));
                BinaryPrimitives.WriteUInt32LittleEndian(fac.AsSpan(0x1C), (uint)n);
                for (int i = 0; i < n; i++) { fac[0x20 + i] = owners[i].Acc; BinaryPrimitives.WriteUInt64LittleEndian(fac.AsSpan(ids + 8 * i), owners[i].Id); }
            }
            int sacOff = (0x40 + fac.Length + 15) & ~15, kacOff = (sacOff + sac.Length + 15) & ~15;
            byte[] na = new byte[kacOff + kac.Length];
            a[..0x40].CopyTo(na);
            fac.CopyTo(na, 0x40); sac.CopyTo(na, sacOff); kac.CopyTo(na, kacOff);
            BinaryPrimitives.WriteUInt64LittleEndian(na.AsSpan(0x10), pid);
            BinaryPrimitives.WriteUInt32LittleEndian(na.AsSpan(0x20), 0x40); BinaryPrimitives.WriteUInt32LittleEndian(na.AsSpan(0x24), (uint)fac.Length);
            BinaryPrimitives.WriteUInt32LittleEndian(na.AsSpan(0x28), (uint)sacOff); BinaryPrimitives.WriteUInt32LittleEndian(na.AsSpan(0x2C), (uint)sac.Length);
            BinaryPrimitives.WriteUInt32LittleEndian(na.AsSpan(0x30), (uint)kacOff); BinaryPrimitives.WriteUInt32LittleEndian(na.AsSpan(0x34), (uint)kac.Length);
            byte[] o = new byte[aci + na.Length];
            d.AsSpan(0, aci).CopyTo(o);
            na.CopyTo(o, aci);
            BinaryPrimitives.WriteUInt32LittleEndian(o.AsSpan(0x74), (uint)na.Length);
            BinaryPrimitives.WriteUInt64LittleEndian(o.AsSpan(acid + 0x210), pid);
            BinaryPrimitives.WriteUInt64LittleEndian(o.AsSpan(acid + 0x218), pid);
            return o;
        }

        // 起局 → 游戏客户端按本程序挂账号存档 → 「挂的结果 / 存档属主 / 别的」
        private static string SaveOwnerCase(ulong pid, ulong nacpOwner, (ulong, byte)[] owners, ulong preOwner = 0)
        {
            string root = Path.Combine(Path.GetTempPath(), $"s2a_saveowner_{Environment.ProcessId}");
            try
            {
                Directory.CreateDirectory(Path.Combine(root, "exefs")); Directory.CreateDirectory(Path.Combine(root, "ctl")); Directory.CreateDirectory(Path.Combine(root, "romfs"));
                File.WriteAllBytes(Path.Combine(root, "exefs", "main.npdm"), OwnerNpdm(pid, owners));
                byte[] nacp = new byte[0x4000]; nacp[0] = 0x53;
                BinaryPrimitives.WriteUInt64LittleEndian(nacp.AsSpan(0x3078), nacpOwner);
                BinaryPrimitives.WriteInt64LittleEndian(nacp.AsSpan(0x3080), 0x100000);   // 账号存档 1 MB / 日志 1 MB
                BinaryPrimitives.WriteInt64LittleEndian(nacp.AsSpan(0x3088), 0x100000);
                File.WriteAllBytes(Path.Combine(root, "ctl", "control.nacp"), nacp);
                Host.Device.System.ServiceTable.WaitServicesReady();
                var hc = Host.Device.System.LibHacHorizonManager.RyujinxClient;
                Host.Device.System.AccountManager.OpenUser(Ryujinx.HLE.HOS.Services.Account.Acc.AccountManager.DefaultUserId);   // 同 SaveFolderBackupTest：先开默认用户，否则用户号 0 = 调试存档（要 DebugSaveData 权限，ACI 权限 0 时 2002-6400）
                var user = Host.Device.System.AccountManager.LastOpenedUser.UserId.ToLibHac();
                string pre = "";
                if (preOwner != 0)   // 旧版建好的：属主按 NACP 那个不许可的号，里面有一个文件
                {
                    Result c = hc.Fs.CreateSaveData(new LibHac.Ncm.ApplicationId(pid), user, preOwner, 0x100000, 0x100000, SaveDataFlags.None);
                    bool wrote = c.IsSuccess() && hc.Fs.MountSaveData("s2apre"u8, new LibHac.Ncm.ApplicationId(pid), user).IsSuccess();
                    if (wrote)
                    {
                        wrote = hc.Fs.CreateFile("s2apre:/keep.bin"u8, 3).IsSuccess() && hc.Fs.Commit("s2apre"u8).IsSuccess();
                        hc.Fs.Unmount("s2apre"u8);
                    }
                    pre = wrote ? " / 旧存档留文件" : " / 旧存档没建成";
                }
                Application.Register(Host.Device, root);
                var app = Host.Device.System.LibHacHorizonManager.ApplicationClient;
                // 同游戏起局那一步：fs 命令 51（OpenSaveDataFileSystem）经 HLE IFileSystemProxy 原样转给 ApplicationClient 的 fs 服务对象，账号存档、程序号 0 = 本程序。
                //   不用 LibHac 客户端的 MountSaveData(名, 用户) 代替：那条重载不是游戏的路（12-10 探针：修复后服务端程序号 0 直开 OK，它两次都回 2002-6400）
                Result m;
                using (var fsp = app.Fs.Impl.GetFileSystemProxyServiceObject())
                {
                    SaveDataAttribute.Make(out SaveDataAttribute at, new LibHac.Ncm.ProgramId(0), SaveDataType.Account, user, 0, 0);
                    using var sfs = new LibHac.Common.SharedRef<LibHac.FsSrv.Sf.IFileSystem>();
                    m = fsp.Get.OpenSaveDataFileSystem(ref sfs.Ref, SaveDataSpaceId.User, in at);
                }
                string mount = m.IsSuccess() ? "挂上" : m.ToStringWithName();
                if (m.IsSuccess() && preOwner != 0)   // 存档里的文件还在：按应用号挂上读（开得了上面已证）
                {
                    Result r = app.Fs.MountSaveData("s2aown"u8, new LibHac.Ncm.ApplicationId(pid), user);
                    pre += r.IsSuccess() && app.Fs.GetEntryType(out _, "s2aown:/keep.bin"u8).IsSuccess() ? " / 文件还在" : " / 文件没了";
                    if (r.IsSuccess()) app.Fs.Unmount("s2aown"u8);
                }
                SaveDataFilter filter = SaveDataFilter.Make(programId: pid, saveType: SaveDataType.Account, userId: user, saveDataId: default, index: default);
                string owner = "没找到存档";
                if (hc.Fs.FindSaveDataWithFilter(out SaveDataInfo info, SaveDataSpaceId.User, in filter).IsSuccess()
                    && hc.Fs.Impl.ReadSaveDataFileSystemExtraData(out SaveDataExtraData extra, info.SpaceId, info.SaveDataId).IsSuccess())
                    owner = $"属主 0x{extra.OwnerId:X16}";
                return $"{mount} / {owner}{pre}";
            }
            finally { try { Directory.Delete(root, true); } catch { } }
        }

        [SoloTest("--save-owner-foreign", Booted = true)]
        private static void SaveOwnerForeign()
        {
            const ulong Pid = 0x0100554023408000;
            Check("存档属主 ① NACP 属主不在访问控制里（共用属主形态）", $"挂上 / 属主 0x{Pid:X16}", SaveOwnerCase(Pid, ForeignOwner, new[] { (Pid, (byte)3) }));
        }

        [SoloTest("--save-owner-zero", Booted = true)]
        private static void SaveOwnerZero()
        {
            const ulong Pid = 0x0400C3F00006E000;
            Check("存档属主 ② NACP 属主 0（转换包形态）", $"挂上 / 属主 0x{Pid:X16}", SaveOwnerCase(Pid, 0, Array.Empty<(ulong, byte)>()));
        }

        [SoloTest("--save-owner-listed", Booted = true)]
        private static void SaveOwnerListed()
        {
            const ulong Pid = 0x0100554023409000;
            Check("存档属主 ③ NACP 属主在存档属主表里（正当共用）", $"挂上 / 属主 0x{ForeignOwner:X16}", SaveOwnerCase(Pid, ForeignOwner, new[] { (Pid, (byte)3), (ForeignOwner, (byte)3) }));
        }

        [SoloTest("--save-owner-repair", Booted = true)]
        private static void SaveOwnerRepair()
        {
            const ulong Pid = 0x010034D02340E000;
            Check("存档属主 ④ 旧版按不许可属主建好的存档", $"挂上 / 属主 0x{Pid:X16} / 旧存档留文件 / 文件还在", SaveOwnerCase(Pid, ForeignOwner, new[] { (Pid, (byte)3) }, ForeignOwner));
        }
    }
}
