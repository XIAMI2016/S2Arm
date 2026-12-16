using LibHac;
using LibHac.Common;
using LibHac.Fs;
using LibHac.Fs.Shim;
using LibHac.FsSrv.Impl;
using System;
using System.Runtime.CompilerServices;
using Ryujinx.HLE;

namespace S2A.Services
{
    // 存档属主（D-6BQ7 组：几款掌机复刻作、一款第三方转换包、一款动作冒险游戏……起局 MountSaveData 回 2002-6400 PermissionDenied、游戏随即中止）。
    //   fs 开存档的判定（LibHac SaveDataAccessibilityChecker.CheckOpen）：存档附加数据里的属主号 = 本程序号，或在本程序 npdm 的 FS 访问控制「存档属主」表里
    //   （或有 MountOthersSaveData 权限）才放行。存档由 EnsureApplicationSaveData 按 NACP 的 SaveDataOwnerId 建；NACP 的属主不在这个范围里（转换包 NACP 属主 0、
    //   一款程序的 NACP 属主指着别的号而它自己的访问控制只列自身），建出来的存档游戏自己永远开不了——判定没错，错在建存档时给的属主。
    //   根修：建存档时属主取本程序访问控制许可的号（NACP 的号许可就照用；不许可依次试应用号、本程序号），判定原样不动；
    //   已按不许可的属主建好的存档（旧版建的）附加数据里的属主改成同一个号，存档内容不动。许可与否直接问 LibHac 的 AccessControl（与开存档判定同一段解析）
    internal static class SaveOwner
    {
        private static AccessControl _access;
        private static ulong _programId, _applicationId;
        private static bool _told;

        // 起局（Application.Register，建存档之前）：记下本程序的访问控制，挂上 S2AHooks.SaveDataOwner
        internal static void Set(ulong programId, ulong applicationId, ReadOnlySpan<byte> aci, ReadOnlySpan<byte> acid)
        {
            // 掩码全开：只用它的存档属主表（GetAccessibilitySaveDataOwnedBy 不碰 fs 服务端全局状态），权限位不参与这里的判断
            _access = new AccessControl(null, aci, acid, ulong.MaxValue);
            _programId = programId;
            _applicationId = applicationId;
            _told = false;
            S2AHooks.SaveDataOwner = Resolve;
        }

        internal static void Reset()
        {
            _access = null;
            _programId = _applicationId = 0;
            _told = false;
            S2AHooks.SaveDataOwner = null;
        }

        // 本程序开得了属主为 owner 的存档（同 CheckOpen 的前半：本程序号，或存档属主表里可读或可写）
        internal static bool Accessible(ulong owner)
        {
            if (owner == 0 || _access == null) return false;
            if (owner == _programId) return true;
            Accessibility a = _access.GetAccessibilitySaveDataOwnedBy(owner);
            return a.CanRead || a.CanWrite;
        }

        internal static ulong Resolve(ulong nacpOwner)
        {
            if (_access == null || Accessible(nacpOwner)) return nacpOwner;
            ulong owner = Accessible(_applicationId) ? _applicationId : _programId;
            if (!_told)
            {
                _told = true;
                Console.Error.WriteLine($"【黄】存档属主：控制数据的 SaveDataOwnerId 0x{nacpOwner:X16} 不在本程序（0x{_programId:X16}）访问控制许可的存档属主里，"
                                        + $"照它建的存档游戏自己开不了（2002-6400）；存档按属主 0x{owner:X16} 建");
            }
            return owner;
        }

        // 已有的本应用存档里属主不许可的（旧版按 NACP 属主建的）：附加数据的属主改成 Resolve 给的号。返回改了几份；读写失败报红、不抛
        internal static int Repair(HorizonClient hc, ulong applicationId, ulong nacpOwner)
        {
            if (_access == null) return 0;
            int fixedCount = 0;
            ulong owner = Resolve(nacpOwner);
            Span<SaveDataInfo> infos = stackalloc SaveDataInfo[8];
            foreach (SaveDataSpaceId space in new[] { SaveDataSpaceId.User, SaveDataSpaceId.SdUser })
            {
                SaveDataFilter filter = SaveDataFilter.Make(programId: applicationId, saveType: default, userId: default, saveDataId: default, index: default);
                using var it = new UniqueRef<SaveDataIterator>();
                if (hc.Fs.OpenSaveDataIterator(ref it.Ref, space, in filter).IsFailure()) continue;   // 这个空间没有 / 没挂（SD 卡存档空间）：没东西可修
                while (true)
                {
                    Result r = it.Get.ReadSaveDataInfo(out long n, infos);
                    if (r.IsFailure()) { Red.Report("存档属主：读存档索引失败", r.ToStringWithName()); return fixedCount; }
                    if (n == 0) break;
                    for (int i = 0; i < n; i++)
                    {
                        SaveDataInfo info = infos[i];
                        if (info.Type is not (SaveDataType.Account or SaveDataType.Device or SaveDataType.Cache)) continue;
                        r = hc.Fs.Impl.ReadSaveDataFileSystemExtraData(out SaveDataExtraData extra, info.SpaceId, info.SaveDataId);
                        if (r.IsFailure()) { Red.Report("存档属主：读存档附加数据失败", $"存档 {info.SaveDataId:X16}，{r.ToStringWithName()}"); continue; }
                        if (Accessible(extra.OwnerId)) continue;
                        ulong was = extra.OwnerId;
                        extra.OwnerId = owner;
                        SaveDataExtraData mask = default;   // 只写属主一项
                        mask.OwnerId = ulong.MaxValue;
                        r = hc.Fs.Impl.WriteSaveDataFileSystemExtraData(info.SpaceId, info.SaveDataId, in extra, in mask);
                        if (r.IsFailure()) { Red.Report("存档属主：改存档附加数据失败", $"存档 {info.SaveDataId:X16}，{r.ToStringWithName()}"); continue; }
                        fixedCount++;
                        Console.Error.WriteLine($"【黄】存档属主：存档 {info.SaveDataId:X16}（{info.Type}）属主 0x{was:X16} 本程序开不了，改成 0x{owner:X16}（内容不动）");
                    }
                }
            }
            return fixedCount;
        }
    }
}
