using LibHac.Account;
using LibHac.Fs;
using LibHac.Ncm;
using LibHac.Ns;
using LibHac.Tools.FsSystem.NcaUtils;
using Ryujinx.Common;
using Ryujinx.Common.Logging;
using Ryujinx.HLE.Exceptions;
using Ryujinx.HLE.HOS.Ipc;
using Ryujinx.HLE.HOS.Kernel.Memory;
using Ryujinx.HLE.HOS.Kernel.Threading;
using Ryujinx.HLE.HOS.Services.Am.AppletAE.Storage;
using Ryujinx.HLE.HOS.Services.Am.AppletOE.ApplicationProxyService.ApplicationProxy.Types;
using Ryujinx.HLE.HOS.Services.Sdb.Pdm.QueryService;
using Ryujinx.HLE.HOS.SystemState;
using Ryujinx.Horizon.Common;
using System;
using System.Numerics;
using System.Threading;
using AccountUid = Ryujinx.HLE.HOS.Services.Account.Acc.UserId;
using ApplicationId = LibHac.Ncm.ApplicationId;

namespace Ryujinx.HLE.HOS.Services.Am.AppletOE.ApplicationProxyService.ApplicationProxy
{
    class IApplicationFunctions : IpcService
    {
        private long _defaultSaveDataSize = 200000000;
        private long _defaultJournalSaveDataSize = 200000000;

        private readonly KEvent _gpuErrorDetectedSystemEvent;
        private readonly KEvent _friendInvitationStorageChannelEvent;
        private readonly KEvent _notificationStorageChannelEvent;
        private readonly KEvent _healthWarningDisappearedSystemEvent;
        private readonly KEvent _unknownEvent;

        private int _gpuErrorDetectedSystemEventHandle;
        private int _friendInvitationStorageChannelEventHandle;
        private int _notificationStorageChannelEventHandle;
        private int _healthWarningDisappearedSystemEventHandle;
        private int _unknownEventHandle;

        private bool _gamePlayRecordingState;

        private int _jitLoaded;

        private readonly LibHac.HorizonClient _horizon;
        private readonly ulong _pid;

        public IApplicationFunctions(Horizon system, ulong pid)
        {
            // TODO: Find where they are signaled.
            _gpuErrorDetectedSystemEvent = new KEvent(system.KernelContext);
            _friendInvitationStorageChannelEvent = new KEvent(system.KernelContext);
            _notificationStorageChannelEvent = new KEvent(system.KernelContext);
            _healthWarningDisappearedSystemEvent = new KEvent(system.KernelContext);
            _unknownEvent = new KEvent(system.KernelContext);

            _horizon = system.LibHacHorizonManager.AmClient;
            _pid = pid;
        }

        [CommandCmif(1)]
        // PopLaunchParameter(LaunchParameterKind kind) -> object<nn::am::service::IStorage>
        public ResultCode PopLaunchParameter(ServiceCtx context)
        {
            LaunchParameterKind kind = (LaunchParameterKind)context.RequestData.ReadUInt32();

            byte[] storageData;

            switch (kind)
            {
                case LaunchParameterKind.UserChannel:
                    storageData = context.Device.Configuration.UserChannelPersistence.Pop();
                    break;
                case LaunchParameterKind.PreselectedUser:
                    // Only the first 0x18 bytes of the Data seems to be actually used.
                    storageData = StorageHelper.MakeLaunchParams(context.Device.System.AccountManager.LastOpenedUser);
                    break;
                case LaunchParameterKind.Unknown:
                    throw new NotImplementedException("Unknown LaunchParameterKind.");
                default:
                    return ResultCode.ObjectInvalid;
            }

            if (storageData == null)
            {
                return ResultCode.NotAvailable;
            }

            MakeObject(context, new AppletAE.IStorage(storageData));

            return ResultCode.Success;
        }

        [CommandCmif(12)] // 4.0.0+
        // CreateApplicationAndRequestToStart(u64 title_id)
        public ResultCode CreateApplicationAndRequestToStart(ServiceCtx context)
        {
            ulong titleId = context.RequestData.ReadUInt64();

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { titleId });

            if (titleId == 0)
            {
                context.Device.UIHandler.ExecuteProgram(context.Device, ProgramSpecifyKind.RestartProgram, titleId);
            }
            else
            {
                throw new NotImplementedException();
            }

            return ResultCode.Success;
        }

        [CommandCmif(20)]
        // EnsureSaveData(nn::account::Uid) -> u64
        public ResultCode EnsureSaveData(ServiceCtx context)
        {
            Uid userId = context.RequestData.ReadStruct<AccountUid>().ToLibHacUid();
            var process = context.Device.Processes.GetProcess(_pid);

            // Mask out the low nibble of the program ID to get the application ID
            ApplicationId applicationId = new(process.Identity.ApplicationId);

            ApplicationControlProperty nacp = process.ApplicationControlProperties;
            // S2Arm（D-6BQ7）：同 ProcessLoaderHelper.EnsureSaveData，存档属主按本程序访问控制许可的来（本地副本，游戏读到的控制数据不变）
            if (S2AHooks.SaveDataOwner != null) nacp.SaveDataOwnerId = S2AHooks.SaveDataOwner(nacp.SaveDataOwnerId);

            LibHac.HorizonClient hos = context.Device.System.LibHacHorizonManager.AmClient;
            LibHac.Result result = hos.Fs.EnsureApplicationSaveData(out long requiredSize, applicationId, in nacp, in userId);

            context.ResponseData.Write(requiredSize);

            return (ResultCode)result.Value;
        }

        [CommandCmif(21)]
        // GetDesiredLanguage() -> nn::settings::LanguageCode
        public ResultCode GetDesiredLanguage(ServiceCtx context)
        {
            // This seems to be calling ns:am GetApplicationDesiredLanguage followed by ConvertApplicationLanguageToLanguageCode
            // Calls are from a IReadOnlyApplicationControlDataInterface object
            // ConvertApplicationLanguageToLanguageCode compares language code strings and returns the index
            // TODO: When above calls are implemented, switch to using ns:am

            long desiredLanguageCode = context.Device.System.State.DesiredLanguageCode;
            var process = context.Device.Processes.GetProcess(_pid);
            int supportedLanguages = (int)process.ApplicationControlProperties.SupportedLanguageFlag;

            // S2Arm: Switch 2 游戏不知道支持哪些语言（导出目录一律没有控制分区，导入时合成；或支持位为 0）→ 直接回宿主主语言（玩家显式指定的优先），不写死英语。
            //   0.2.3 起合成件只声明美式英语 / 位为 0 回美式英语（#401），所有 Switch 2 游戏在中文系统下都成了英文（#465，程序号 0400486024DEC000 原先跟系统语言显示）。
            //   只对 Switch 2（程序号 04 开头）：Switch 1 的合成件（#401 NUP 没带控制分区）保持下面的英语退路，游戏不支持宿主语言时会黑屏
            // S2Arm D-7FZ6：合成件的支持表由 RomFS 推出了（services RomFsLanguages）且玩家没显式指定游戏语言 → 当真表用，走下面的五步退路；
            //   原样交宿主主语言时，游戏不支持的语言（0400486024DEC000 + 泰语系统）首帧前读空指针崩。推不出照旧下面这条（#465）
            if (UseRomFsLanguages(supportedLanguages, process.ApplicationControlProperties.DisplayVersionString.ToString(), S2AHooks.RomFsTitleLanguages, S2AHooks.ExplicitSystemLanguage))
            {
                Logger.Info?.Print(LogClass.ServiceAm, $"[S2A 语言] 控制数据是合成的（0x{supportedLanguages:X4}），支持表按 RomFS 推出 0x{S2AHooks.RomFsTitleLanguages:X5}");
                supportedLanguages = S2AHooks.RomFsTitleLanguages;
            }
            else if (Switch2LanguagesUnknown(process.ProgramId, supportedLanguages, process.ApplicationControlProperties.DisplayVersionString.ToString()))
            {
                Logger.Info?.Print(LogClass.ServiceAm, $"[S2A 语言] 宿主主语言 {context.Device.System.State.DesiredTitleLanguage}，Switch 2 游戏支持表未知（控制数据是合成的或没声明，0x{supportedLanguages:X4}），按宿主主语言");
                context.ResponseData.Write(desiredLanguageCode);

                return ResultCode.Success;
            }

            if (NoKnownLanguages(supportedLanguages))
            {
                // 支持语言位为 0（旧版导入合成的 control.nacp 没写这一项，#401）：原样回系统语言（如 zh-Hans）时游戏判为无效语言、去读不存在的语言资源，一直黑屏。
                // 退到美式英语，与出包合成件的缺省（只声明美式英语）同一口径，已导入的旧库不用重新导入
                // 玩家显式指定了系统语言（S2A_SYSTEM_LANGUAGE，S2AHooks.ExplicitSystemLanguage）时听玩家的：支持位为 0 只说明不知道游戏支持什么，
                // 游戏本身支持该语言的（11-10 程序号 0400486024DEC000：此前系统日语下显示日语）不该被改成英语
                bool chosen = S2AHooks.ExplicitSystemLanguage;
                Logger.Warning?.Print(LogClass.ServiceAm, chosen ? "Application has zero supported languages, using the explicitly chosen system language" : "Application has zero supported languages, using AmericanEnglish");

                context.ResponseData.Write(ZeroSupportedLanguageCode(desiredLanguageCode, chosen));

                return ResultCode.Success;
            }

            // 合成件（显示版本 ? 标记，synth_nacp 写入）且玩家显式指定了游戏语言：支持表是导入时合成的占位（缺省只声明美式英语，#401），不代表游戏真实支持范围，照玩家的来。
            //   01 开头的 Switch 2 本体 + 升级包进不了上面 Switch2LanguagesUnknown 的 04 开头判定（#617：程序号 010015100B514000 的占位表 0x0001 把玩家显式指定的语言盖成英语）；
            //   没显式指定时照旧走五步退路（Switch 1 合成件游戏不支持宿主语言会黑屏，#401 不能一律放行）；真 NACP（显示版本不会是 ?）即使显式指定也不放行，支持表可信
            if (SynthTableHonorsExplicitLanguage(process.ApplicationControlProperties.DisplayVersionString.ToString(), S2AHooks.ExplicitSystemLanguage))
            {
                Logger.Info?.Print(LogClass.ServiceAm, $"[S2A 语言] 控制数据是合成件（支持表 0x{supportedLanguages:X4}），玩家显式指定了游戏语言，按宿主主语言 {context.Device.System.State.DesiredTitleLanguage}");

                context.ResponseData.Write(desiredLanguageCode);

                return ResultCode.Success;
            }

            // If desired language is not supported by application, use first supported language from TitleLanguage.
            // TODO: In the future, a GUI could enable user-specified search priority
            // S2Arm: 退路由宿主给（S2AHooks.TitleLanguageFallback = 主语言、同族变体、美式 / 英式英语、简 / 繁中，services SystemLocale.TitleFallback），都不中才取支持表第一项；
            //   一行日志写清宿主主语言、支持表、最终选择和第几步（#445：原先只在退路时打「Using X」，看不出是哪一步选到的）
            TitleLanguage hostLanguage = context.Device.System.State.DesiredTitleLanguage;
            int picked = PickDesiredLanguage(hostLanguage, supportedLanguages, S2AHooks.TitleLanguageFallback);
            if (picked != (int)hostLanguage)
            {
                SystemLanguage newLanguage = Enum.Parse<SystemLanguage>(Enum.GetName(typeof(TitleLanguage), picked));
                desiredLanguageCode = SystemStateMgr.GetLanguageCode((int)newLanguage);
            }

            Logger.Info?.Print(LogClass.ServiceAm, $"[S2A 语言] 宿主主语言 {hostLanguage}，游戏支持表 0x{supportedLanguages:X4}，选 {(TitleLanguage)picked}（{LanguageStep(hostLanguage, picked, S2AHooks.TitleLanguageFallback)}）");

            context.ResponseData.Write(desiredLanguageCode);

            return ResultCode.Success;
        }

        // S2Arm: Switch 2 游戏（程序号 04 开头）且支持哪些语言未知：支持位（0..15）全为 0，或控制数据是导入时合成的（pack/ns2_dump.py synth_nacp 把显示版本写成 "?"，真游戏不会是这个值）
        internal static bool Switch2LanguagesUnknown(ulong programId, int supportedLanguages, string displayVersion) =>
            (programId >> 56) == 0x04 && (NoKnownLanguages(supportedLanguages) || displayVersion == "?");

        // S2Arm D-7FZ6: the control data is synthesized (display version "?", pack/ns2_dump.py synth_nacp) or declares no known language, services derived a
        //   table from the RomFS (romFsLanguages > 0) and the player did not choose a language: use the derived table. Applies to every program (an 01 Switch 2 base +
        //   update synthesized at import, #617, too); a real NACP keeps its own table
        internal static bool UseRomFsLanguages(int supportedLanguages, string displayVersion, int romFsLanguages, bool explicitSystemLanguage) =>
            romFsLanguages > 0 && !explicitSystemLanguage && (displayVersion == "?" || NoKnownLanguages(supportedLanguages));

        // S2Arm: 支持位里一个已知语言（0 美式英语 … 15 巴西葡语、16 波兰语、17 泰语）都没有。原先用「最低位 > 巴西葡语」或低 16 位判，
        //   只支持波兰语 / 泰语的款被当成没有语言（审计 P2-275）
        private const int KnownLanguageMask = (1 << ((int)TitleLanguage.Thai + 1)) - 1;

        internal static bool NoKnownLanguages(int supportedLanguages) => (supportedLanguages & KnownLanguageMask) == 0;

        // S2Arm: 支持语言位为 0 时回给游戏的语言码：缺省美式英语（#401）；玩家显式指定了系统语言就回它
        internal static long ZeroSupportedLanguageCode(long systemLanguageCode, bool explicitSystemLanguage) =>
            explicitSystemLanguage ? systemLanguageCode : SystemStateMgr.GetLanguageCode((int)SystemLanguage.AmericanEnglish);

        // S2Arm: 合成件控制数据（显示版本 ? 标记，synth_nacp 写入）且玩家显式指定了游戏语言 → 占位支持表不作数，按宿主主语言回（#617）；
        //   真 NACP 显示版本不会是 ?，即使显式指定也照常走五步（支持表可信）；没显式指定照旧五步（#401：Switch 1 合成件游戏不支持宿主语言会黑屏）
        internal static bool SynthTableHonorsExplicitLanguage(string displayVersion, bool explicitSystemLanguage) =>
            displayVersion == "?" && explicitSystemLanguage;

        // S2Arm: 主语言游戏支持就用它，否则按退路选（PickFallbackLanguage）
        internal static int PickDesiredLanguage(TitleLanguage hostLanguage, int supportedLanguages, TitleLanguage[] fallback) =>
            ((1 << (int)hostLanguage) & supportedLanguages) != 0 ? (int)hostLanguage : PickFallbackLanguage(supportedLanguages, fallback);

        // S2Arm: 选到的语言走的是第几步（日志用）：① 主语言、② 同族变体、③ 英语、④ 中文、⑤ 支持表第一项
        internal static string LanguageStep(TitleLanguage hostLanguage, int picked, TitleLanguage[] fallback)
        {
            if (picked == (int)hostLanguage) return "第 1 步：宿主主语言";
            if (Array.IndexOf(fallback ?? Array.Empty<TitleLanguage>(), (TitleLanguage)picked) < 0) return "第 5 步：游戏支持表第一项";
            bool english = picked == (int)TitleLanguage.AmericanEnglish || picked == (int)TitleLanguage.BritishEnglish;
            bool hostEnglish = hostLanguage == TitleLanguage.AmericanEnglish || hostLanguage == TitleLanguage.BritishEnglish;
            bool chinese = picked == (int)TitleLanguage.SimplifiedChinese || picked == (int)TitleLanguage.TraditionalChinese;
            bool hostChinese = hostLanguage == TitleLanguage.SimplifiedChinese || hostLanguage == TitleLanguage.TraditionalChinese;
            return english && !hostEnglish ? "第 3 步：英语" : chinese && !hostChinese ? "第 4 步：中文" : "第 2 步：同族变体";
        }

        // S2Arm: the first of the host's fallback languages the game supports, else the game's first supported language (upstream)
        internal static int PickFallbackLanguage(int supportedLanguages, TitleLanguage[] fallback)
        {
            foreach (TitleLanguage t in fallback ?? Array.Empty<TitleLanguage>())
            {
                if (((1 << (int)t) & supportedLanguages) != 0)
                {
                    return (int)t;
                }
            }

            return BitOperations.TrailingZeroCount(supportedLanguages);
        }

        [CommandCmif(22)]
        // SetTerminateResult(u32)
        public ResultCode SetTerminateResult(ServiceCtx context)
        {
            LibHac.Result result = new(context.RequestData.ReadUInt32());

            Logger.Info?.Print(LogClass.ServiceAm, $"Result = 0x{result.Value:x8} ({result.ToStringWithName()}).");

            return ResultCode.Success;
        }

        [CommandCmif(23)]
        // GetDisplayVersion() -> nn::oe::DisplayVersion
        public ResultCode GetDisplayVersion(ServiceCtx context)
        {
            // If an NACP isn't found, the buffer will be all '\0' which seems to be the correct implementation.
            context.ResponseData.Write(context.Device.Processes.GetProcess(_pid).ApplicationControlProperties.DisplayVersion);

            return ResultCode.Success;
        }

        [CommandCmif(25)] // 3.0.0+
        // ExtendSaveData(u8 save_data_type, nn::account::Uid, s64 save_size, s64 journal_size) -> u64 result_code
        public ResultCode ExtendSaveData(ServiceCtx context)
        {
            SaveDataType saveDataType = (SaveDataType)context.RequestData.ReadUInt64();
            Uid userId = context.RequestData.ReadStruct<Uid>();
            long saveDataSize = context.RequestData.ReadInt64();
            long journalSize = context.RequestData.ReadInt64();

            // NOTE: Service calls nn::fs::ExtendApplicationSaveData.
            //       Since LibHac currently doesn't support this method, we can stub it for now.

            _defaultSaveDataSize = saveDataSize;
            _defaultJournalSaveDataSize = journalSize;

            // S2Arm: the save itself grows too — its file system reports space within the extended size (FileSystem/S2ASaveSpace)
            Ryujinx.HLE.FileSystem.S2ASaveSpace.Extend(context.Device.Processes.GetProcess(_pid).Identity.ApplicationId, saveDataType, userId.Id.High, userId.Id.Low, saveDataSize);

            context.ResponseData.Write((uint)ResultCode.Success);

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { saveDataType, userId, saveDataSize, journalSize });

            return ResultCode.Success;
        }

        [CommandCmif(26)] // 3.0.0+
        // GetSaveDataSize(u8 save_data_type, nn::account::Uid) -> (s64 save_size, s64 journal_size)
        public ResultCode GetSaveDataSize(ServiceCtx context)
        {
            SaveDataType saveDataType = (SaveDataType)context.RequestData.ReadUInt64();
            Uid userId = context.RequestData.ReadStruct<Uid>();

            // NOTE: Service calls nn::fs::FindSaveDataWithFilter with SaveDataType = 1 hardcoded.
            //       Then it calls nn::fs::GetSaveDataAvailableSize and nn::fs::GetSaveDataJournalSize to get the sizes.
            //       Since LibHac currently doesn't support the 2 last methods, we can hardcode the values to 200mb.

            context.ResponseData.Write(_defaultSaveDataSize);
            context.ResponseData.Write(_defaultJournalSaveDataSize);

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { saveDataType, userId });

            return ResultCode.Success;
        }

        [CommandCmif(27)] // 5.0.0+
        // CreateCacheStorage(u16 index, s64 save_size, s64 journal_size) -> (u32 storageTarget, u64 requiredSize)
        public ResultCode CreateCacheStorage(ServiceCtx context)
        {
            ushort index = (ushort)context.RequestData.ReadUInt64();
            long saveSize = context.RequestData.ReadInt64();
            long journalSize = context.RequestData.ReadInt64();
            var process = context.Device.Processes.GetProcess(_pid);

            // Mask out the low nibble of the program ID to get the application ID
            ApplicationId applicationId = new(process.Identity.ApplicationId);

            ApplicationControlProperty nacp = process.ApplicationControlProperties;
            // S2Arm（D-6BQ7）：同 ProcessLoaderHelper.EnsureSaveData，存档属主按本程序访问控制许可的来（本地副本，游戏读到的控制数据不变）
            if (S2AHooks.SaveDataOwner != null) nacp.SaveDataOwnerId = S2AHooks.SaveDataOwner(nacp.SaveDataOwnerId);

            LibHac.Result result = _horizon.Fs.CreateApplicationCacheStorage(out long requiredSize,
                out CacheStorageTargetMedia storageTarget, applicationId, in nacp, index, saveSize, journalSize);

            if (result.IsFailure())
            {
                return (ResultCode)result.Value;
            }

            context.ResponseData.Write((ulong)storageTarget);
            context.ResponseData.Write(requiredSize);

            return ResultCode.Success;
        }

        [CommandCmif(28)] // 11.0.0+
        // GetSaveDataSizeMax() -> (s64 save_size_max, s64 journal_size_max)
        public ResultCode GetSaveDataSizeMax(ServiceCtx context)
        {
            // NOTE: We are currently using a stub for GetSaveDataSize() which returns the default values.
            //       For this method we shouldn't return anything lower than that, but since we aren't interacting
            //       with fs to get the actual sizes, we return the default values here as well.
            //       This also helps in case ExtendSaveData() has been executed and the default values were modified.

            context.ResponseData.Write(_defaultSaveDataSize);
            context.ResponseData.Write(_defaultJournalSaveDataSize);

            Logger.Stub?.PrintStub(LogClass.ServiceAm);

            return ResultCode.Success;
        }

        [CommandCmif(29)] // 5.0.0+
        // GetCacheStorageMax() -> (u32 cache_storage_index_max, u64 cache_storage_data_and_journal_size_max)
        // S2Arm: the limits the game declared in its own control data (NACP), as the system answers it; command number and fields per switchbrew
        //   IApplicationFunctions. Unimplemented, a game that asks before creating its cache storage gets 2010-0221 and aborts (0100D71004694000 at nnMain)
        public ResultCode GetCacheStorageMax(ServiceCtx context)
        {
            ApplicationControlProperty nacp = context.Device.Processes.GetProcess(_pid).ApplicationControlProperties;

            context.ResponseData.Write((ulong)nacp.CacheStorageIndexMax);
            context.ResponseData.Write(nacp.CacheStorageDataAndJournalSizeMax);

            return ResultCode.Success;
        }

        [CommandCmif(30)]
        // BeginBlockingHomeButtonShortAndLongPressed()
        public ResultCode BeginBlockingHomeButtonShortAndLongPressed(ServiceCtx context)
        {
            // NOTE: This set two internal fields at offsets 0x89 and 0x8B to value 1 then it signals an internal event.

            Logger.Stub?.PrintStub(LogClass.ServiceAm);

            return ResultCode.Success;
        }

        [CommandCmif(31)]
        // EndBlockingHomeButtonShortAndLongPressed()
        public ResultCode EndBlockingHomeButtonShortAndLongPressed(ServiceCtx context)
        {
            // NOTE: This set two internal fields at offsets 0x89 and 0x8B to value 0 then it signals an internal event.

            Logger.Stub?.PrintStub(LogClass.ServiceAm);

            return ResultCode.Success;
        }

        [CommandCmif(32)] // 2.0.0+
        // BeginBlockingHomeButton(u64 nano_second)
        public ResultCode BeginBlockingHomeButton(ServiceCtx context)
        {
            ulong nanoSeconds = context.RequestData.ReadUInt64();

            // NOTE: This set two internal fields at offsets 0x89 to value 1 and 0x90 to value of "nanoSeconds" then it signals an internal event.

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { nanoSeconds });

            return ResultCode.Success;
        }

        [CommandCmif(33)] // 2.0.0+
        // EndBlockingHomeButton()
        public ResultCode EndBlockingHomeButton(ServiceCtx context)
        {
            // NOTE: This set two internal fields at offsets 0x89 and 0x90 to value 0 then it signals an internal event.

            Logger.Stub?.PrintStub(LogClass.ServiceAm);

            return ResultCode.Success;
        }

        [CommandCmif(40)]
        // NotifyRunning() -> b8
        public ResultCode NotifyRunning(ServiceCtx context)
        {
            context.ResponseData.Write(true);

            return ResultCode.Success;
        }

        [CommandCmif(50)] // 2.0.0+
        // GetPseudoDeviceId() -> nn::util::Uuid
        public ResultCode GetPseudoDeviceId(ServiceCtx context)
        {
            context.ResponseData.Write(0L);
            context.ResponseData.Write(0L);

            Logger.Stub?.PrintStub(LogClass.ServiceAm);

            return ResultCode.Success;
        }

        [CommandCmif(60)] // 2.0.0+
        // SetMediaPlaybackStateForApplication(bool enabled)
        public ResultCode SetMediaPlaybackStateForApplication(ServiceCtx context)
        {
            bool enabled = context.RequestData.ReadBoolean();

            // NOTE: Service stores the "enabled" value in a private field, when enabled is false, it stores nn::os::GetSystemTick() too.

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { enabled });

            return ResultCode.Success;
        }

        [CommandCmif(65)] // 3.0.0+
        // IsGamePlayRecordingSupported() -> u8
        public ResultCode IsGamePlayRecordingSupported(ServiceCtx context)
        {
            context.ResponseData.Write(_gamePlayRecordingState);

            return ResultCode.Success;
        }

        [CommandCmif(66)] // 3.0.0+
        // InitializeGamePlayRecording(u64, handle<copy>)
        public ResultCode InitializeGamePlayRecording(ServiceCtx context)
        {
            Logger.Stub?.PrintStub(LogClass.ServiceAm);

            return ResultCode.Success;
        }

        [CommandCmif(67)] // 3.0.0+
        // SetGamePlayRecordingState(u32)
        public ResultCode SetGamePlayRecordingState(ServiceCtx context)
        {
            _gamePlayRecordingState = context.RequestData.ReadInt32() != 0;

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { _gamePlayRecordingState });

            return ResultCode.Success;
        }

        [CommandCmif(90)] // 4.0.0+
        // EnableApplicationCrashReport(u8)
        public ResultCode EnableApplicationCrashReport(ServiceCtx context)
        {
            bool applicationCrashReportEnabled = context.RequestData.ReadBoolean();

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { applicationCrashReportEnabled });

            return ResultCode.Success;
        }

        [CommandCmif(100)] // 5.0.0+
        // InitializeApplicationCopyrightFrameBuffer(s32 width, s32 height, handle<copy, transfer_memory> transfer_memory, u64 transfer_memory_size)
        public ResultCode InitializeApplicationCopyrightFrameBuffer(ServiceCtx context)
        {
            int width = context.RequestData.ReadInt32();
            int height = context.RequestData.ReadInt32();
            ulong transferMemorySize = context.RequestData.ReadUInt64();
            int transferMemoryHandle = context.Request.HandleDesc.ToCopy[0];
            ulong transferMemoryAddress = context.Process.HandleTable.GetObject<KTransferMemory>(transferMemoryHandle).Address;

            ResultCode resultCode = ResultCode.InvalidParameters;

            if (((transferMemorySize & 0x3FFFF) == 0) && width <= 1280 && height <= 720)
            {
                resultCode = InitializeApplicationCopyrightFrameBufferImpl(transferMemoryAddress, transferMemorySize, width, height);
            }

            if (transferMemoryHandle != 0)
            {
                context.Device.System.KernelContext.Syscall.CloseHandle(transferMemoryHandle);
            }

            return resultCode;
        }

        private ResultCode InitializeApplicationCopyrightFrameBufferImpl(ulong transferMemoryAddress, ulong transferMemorySize, int width, int height)
        {
            if ((transferMemorySize & 0x3FFFF) != 0)
            {
                return ResultCode.InvalidParameters;
            }

            ResultCode resultCode;

            // if (_copyrightBuffer == null)
            {
                // TODO: Initialize buffer and object.

                Logger.Stub?.PrintStub(LogClass.ServiceAm, new { transferMemoryAddress, transferMemorySize, width, height });

                resultCode = ResultCode.Success;
            }

            return resultCode;
        }

        [CommandCmif(101)] // 5.0.0+
        // SetApplicationCopyrightImage(buffer<bytes, 0x45> frame_buffer, s32 x, s32 y, s32 width, s32 height, s32 window_origin_mode)
        public ResultCode SetApplicationCopyrightImage(ServiceCtx context)
        {
            ulong frameBufferPos = context.Request.SendBuff[0].Position;
            ulong frameBufferSize = context.Request.SendBuff[0].Size;
            int x = context.RequestData.ReadInt32();
            int y = context.RequestData.ReadInt32();
            int width = context.RequestData.ReadInt32();
            int height = context.RequestData.ReadInt32();
            uint windowOriginMode = context.RequestData.ReadUInt32();

            ResultCode resultCode = ResultCode.InvalidParameters;

            if (((y | x) >= 0) && width >= 1 && height >= 1)
            {
                ResultCode result = SetApplicationCopyrightImageImpl(x, y, width, height, frameBufferPos, frameBufferSize, windowOriginMode);

                if (result != ResultCode.Success)
                {
                    resultCode = result;
                }
                else
                {
                    resultCode = ResultCode.Success;
                }
            }

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { frameBufferPos, frameBufferSize, x, y, width, height, windowOriginMode });

            return resultCode;
        }

        private ResultCode SetApplicationCopyrightImageImpl(int x, int y, int width, int height, ulong frameBufferPos, ulong frameBufferSize, uint windowOriginMode)
        {
            /*
            if (_copyrightBuffer == null)
            {
                return ResultCode.NullCopyrightObject;
            }
            */

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { x, y, width, height, frameBufferPos, frameBufferSize, windowOriginMode });

            return ResultCode.Success;
        }

        [CommandCmif(102)] // 5.0.0+
        // SetApplicationCopyrightVisibility(bool visible)
        public ResultCode SetApplicationCopyrightVisibility(ServiceCtx context)
        {
            bool visible = context.RequestData.ReadBoolean();

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { visible });

            // NOTE: It sets an internal field and return ResultCode.Success in all case.

            return ResultCode.Success;
        }

        [CommandCmif(110)] // 5.0.0+
        // QueryApplicationPlayStatistics(buffer<bytes, 5> title_id_list) -> (buffer<bytes, 6> entries, s32 entries_count)
        public ResultCode QueryApplicationPlayStatistics(ServiceCtx context)
        {
            // TODO: Call pdm:qry cmd 13 when IPC call between services will be implemented.
            return (ResultCode)QueryPlayStatisticsManager.GetPlayStatistics(context);
        }

        [CommandCmif(111)] // 6.0.0+
        // QueryApplicationPlayStatisticsByUid(nn::account::Uid, buffer<bytes, 5> title_id_list) -> (buffer<bytes, 6> entries, s32 entries_count)
        public ResultCode QueryApplicationPlayStatisticsByUid(ServiceCtx context)
        {
            // TODO: Call pdm:qry cmd 16 when IPC call between services will be implemented.
            return (ResultCode)QueryPlayStatisticsManager.GetPlayStatistics(context, true);
        }

        [CommandCmif(120)] // 5.0.0+
        // ExecuteProgram(ProgramSpecifyKind kind, u64 value)
        public ResultCode ExecuteProgram(ServiceCtx context)
        {
            ProgramSpecifyKind kind = (ProgramSpecifyKind)context.RequestData.ReadUInt32();

            // padding
            context.RequestData.ReadUInt32();

            ulong value = context.RequestData.ReadUInt64();

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { kind, value });

            context.Device.UIHandler.ExecuteProgram(context.Device, kind, value);

            return ResultCode.Success;
        }

        [CommandCmif(121)] // 5.0.0+
        // ClearUserChannel()
        public ResultCode ClearUserChannel(ServiceCtx context)
        {
            context.Device.Configuration.UserChannelPersistence.Clear();

            return ResultCode.Success;
        }

        [CommandCmif(122)] // 5.0.0+
        // UnpopToUserChannel(object<nn::am::service::IStorage> input_storage)
        public ResultCode UnpopToUserChannel(ServiceCtx context)
        {
            AppletAE.IStorage data = GetObject<AppletAE.IStorage>(context, 0);

            context.Device.Configuration.UserChannelPersistence.Push(data.Data.ToArray());

            return ResultCode.Success;
        }

        [CommandCmif(123)] // 5.0.0+
        // GetPreviousProgramIndex() -> s32 program_index
        public ResultCode GetPreviousProgramIndex(ServiceCtx context)
        {
            int previousProgramIndex = context.Device.Configuration.UserChannelPersistence.PreviousIndex;

            context.ResponseData.Write(previousProgramIndex);

            Logger.Stub?.PrintStub(LogClass.ServiceAm, new { previousProgramIndex });

            return ResultCode.Success;
        }

        [CommandCmif(130)] // 8.0.0+
        // GetGpuErrorDetectedSystemEvent() -> handle<copy>
        public ResultCode GetGpuErrorDetectedSystemEvent(ServiceCtx context)
        {
            if (_gpuErrorDetectedSystemEventHandle == 0)
            {
                if (context.Process.HandleTable.GenerateHandle(_gpuErrorDetectedSystemEvent.ReadableEvent, out _gpuErrorDetectedSystemEventHandle) != Result.Success)
                {
                    throw new InvalidOperationException("Out of handles!");
                }
            }

            context.Response.HandleDesc = IpcHandleDesc.MakeCopy(_gpuErrorDetectedSystemEventHandle);

            // NOTE: This is used by "sdk" NSO during applet-application initialization.
            //       A separate thread is setup where event-waiting is handled.
            //       When the Event is signaled, official sw will assert.

            return ResultCode.Success;
        }

        [CommandCmif(140)] // 9.0.0+
        // GetFriendInvitationStorageChannelEvent() -> handle<copy>
        public ResultCode GetFriendInvitationStorageChannelEvent(ServiceCtx context)
        {
            if (_friendInvitationStorageChannelEventHandle == 0)
            {
                if (context.Process.HandleTable.GenerateHandle(_friendInvitationStorageChannelEvent.ReadableEvent, out _friendInvitationStorageChannelEventHandle) != Result.Success)
                {
                    throw new InvalidOperationException("Out of handles!");
                }
            }

            context.Response.HandleDesc = IpcHandleDesc.MakeCopy(_friendInvitationStorageChannelEventHandle);

            return ResultCode.Success;
        }

        [CommandCmif(141)] // 9.0.0+
        // TryPopFromFriendInvitationStorageChannel() -> object<nn::am::service::IStorage>
        public ResultCode TryPopFromFriendInvitationStorageChannel(ServiceCtx context)
        {
            // NOTE: IStorage are pushed in the channel with IApplicationAccessor PushToFriendInvitationStorageChannel
            //       If _friendInvitationStorageChannelEvent is signaled, the event is cleared.
            //       If an IStorage is available, returns it with ResultCode.Success.
            //       If not, just returns ResultCode.NotAvailable. Since we don't support friend feature for now, it's fine to do the same.

            Logger.Stub?.PrintStub(LogClass.ServiceAm);

            return ResultCode.NotAvailable;
        }

        [CommandCmif(150)] // 9.0.0+
        // GetNotificationStorageChannelEvent() -> handle<copy>
        public ResultCode GetNotificationStorageChannelEvent(ServiceCtx context)
        {
            if (_notificationStorageChannelEventHandle == 0)
            {
                if (context.Process.HandleTable.GenerateHandle(_notificationStorageChannelEvent.ReadableEvent, out _notificationStorageChannelEventHandle) != Result.Success)
                {
                    throw new InvalidOperationException("Out of handles!");
                }
            }

            context.Response.HandleDesc = IpcHandleDesc.MakeCopy(_notificationStorageChannelEventHandle);

            return ResultCode.Success;
        }

        [CommandCmif(160)] // 9.0.0+
        // GetHealthWarningDisappearedSystemEvent() -> handle<copy>
        public ResultCode GetHealthWarningDisappearedSystemEvent(ServiceCtx context)
        {
            if (_healthWarningDisappearedSystemEventHandle == 0)
            {
                if (context.Process.HandleTable.GenerateHandle(_healthWarningDisappearedSystemEvent.ReadableEvent, out _healthWarningDisappearedSystemEventHandle) != Result.Success)
                {
                    throw new InvalidOperationException("Out of handles!");
                }
            }

            context.Response.HandleDesc = IpcHandleDesc.MakeCopy(_healthWarningDisappearedSystemEventHandle);

            return ResultCode.Success;
        }
        
        [CommandCmif(320)]
        // GetScreenShotAndContinuousRecordingInitiallyEnabled() -> (b8 screenshot, b8 recording)：S2Arm（Switch 2 SDK）——截图默认允许、
        //   连续录像宿主没有（不录），回 1 / 0（命令号与两个输出来自 Eden-NS2，代码自写）
        public ResultCode GetScreenShotAndContinuousRecordingInitiallyEnabled(ServiceCtx context)
        {
            context.ResponseData.Write(true);
            context.ResponseData.Write(false);

            return ResultCode.Success;
        }

        [CommandCmif(321)]
        // 未命名（Switch 2 SDK 起局读一个初始开关，Eden-NS2 记为 VI 缓冲权限位 4 / 画面分享声音用）-> b8：宿主不做画面分享，回 0（Pokopia nninitInitializeSdkModule 问；代码自写）
        public ResultCode GetInitialScreenSharingEnabledS2(ServiceCtx context)
        {
            context.ResponseData.Write(false);

            return ResultCode.Success;
        }

        [CommandCmif(330)] // 20.0.0+
        // 未命名（Switch 2 SDK 起局后约 1 秒读一个字节，#368 一款动作游戏没有它就 ResultSfUnknownMethodId 自己 Break 退出）-> u8：
        //   回 0（按社区已知的命令格式：输出一个字节、回 0，代码自写；语义未知，0 让游戏继续）
        public ResultCode GetUnknown330(ServiceCtx context)
        {
            context.ResponseData.Write((byte)0);

            return ResultCode.Success;
        }

        [CommandCmif(210)] // 20.0.0+
        // GetUnknownEvent() -> handle<copy>
        //   S2Arm：Switch 2 进程上这是 GetOperationModeRefreshEvent，交出随模式切换触发的事件（AppletStateMgr.OperationModeRefreshEvent 注释）；
        //   Switch 1 的用途未知，仍交永不触发的事件
        public ResultCode GetUnknownEvent(ServiceCtx context)
        {
            if (_unknownEventHandle == 0)
            {
                KEvent evt = S2AHooks.Switch2 ? context.Device.System.AppletState.OperationModeRefreshEvent : _unknownEvent;

                if (context.Process.HandleTable.GenerateHandle(evt.ReadableEvent, out _unknownEventHandle) != Result.Success)
                {
                    throw new InvalidOperationException("Out of handles!");
                }
            }

            context.Response.HandleDesc = IpcHandleDesc.MakeCopy(_unknownEventHandle);

            return ResultCode.Success;
        }

        [CommandCmif(1001)] // 10.0.0+
        // PrepareForJit()
        public ResultCode PrepareForJit(ServiceCtx context)
        {
            if (Interlocked.Exchange(ref _jitLoaded, 1) == 0)
            {
                string jitPath = context.Device.System.ContentManager.GetInstalledContentPath(0x010000000000003B, StorageId.BuiltInSystem, NcaContentType.Program);
                string filePath = FileSystem.VirtualFileSystem.SwitchPathToSystemPath(jitPath);

                if (string.IsNullOrWhiteSpace(filePath))
                {
                    throw new InvalidSystemResourceException("JIT (010000000000003B) system title not found! The JIT will not work, provide the system archive to fix this error.");
                }

                context.Device.LoadNca(filePath);

                // FIXME: Most likely not how this should be done?
                while (!context.Device.System.SmRegistry.IsServiceRegistered("jit:u"))
                {
                    context.Device.System.SmRegistry.WaitForServiceRegistration();
                }
            }

            return ResultCode.Success;
        }
    }
}
