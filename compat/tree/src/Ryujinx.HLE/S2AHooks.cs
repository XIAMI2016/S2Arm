using Ryujinx.HLE.HOS.Services;

namespace Ryujinx.HLE
{
    // S2Arm: hooks for in-thread direct dispatch (services/S2A.Services sets them; when unset, behaviour is upstream's).
    // Game requests are served synchronously on the calling game thread instead of Ryujinx's ServerBase threads,
    // and the game's handle table / events live in S2Arm's native layer (docs/接口_原生层.md §4).
    static unsafe class S2AHooks
    {
        // IpcService.MakeObject (non-domain): register the new sub-session with the S2Arm dispatcher; returns a handle
        // in the serving process's handle table that the dispatcher turns into a game handle when the reply is written.
        public static delegate*<IpcService, int> MakeSession;

        // 游戏是 Switch 2 程序（NPDM 是 Switch 2 的 ACID 布局；services Application.Register 按 NpdmCompat 设）。只给语义随机型变的命令分派用
        public static bool Switch2;

        // OpenDataStorageWithProgramIndex (fs 205) for a program index other than the caller's own: answer with the caller's own data storage
        // when the index equals this (-1 = never; upstream throws "Accessing storage from other programs is not supported").
        // services Application.Register sets 0 for a standalone program n (n >= 1) that is the only program in its package: the package
        // carries a single RomFS, and a Switch 2 Edition program 1 also reads index 0 (#1567).
        public static int DataStorageAliasIndex = -1;

        // GetDesiredLanguage when the game does not support the system language: try these in order before upstream's "first supported"
        // (the host passes the system's preferred languages, then Simplified / Traditional Chinese, then English). Null = upstream.
        public static Ryujinx.HLE.HOS.SystemState.TitleLanguage[] TitleLanguageFallback;

        // The system language was chosen explicitly (S2A_SYSTEM_LANGUAGE) rather than taken from the device: GetDesiredLanguage returns it
        // even when the game's control data declares no supported languages (otherwise American English, #401).
        public static bool ExplicitSystemLanguage;

        // Supported-language bits (TitleLanguage) read off the game's RomFS when its control data is synthesized and declares none of them truthfully
        // (services RomFsLanguages, D-7FZ6); -1 = not derived. GetDesiredLanguage then picks from these as from a real table instead of passing the host language through.
        public static int RomFsTitleLanguages = -1;

        // KReadableEvent bound to a native event (KReadableEvent.S2ANativeEvent != 0): mirror Signal / Clear to it,
        // because the game waits on the native event (WaitSynchronization never enters C#).
        public static delegate*<ulong, void> EventSignal;
        public static delegate*<ulong, void> EventClear;

        // Horizon.StartNewServices: start a Horizon (new IPC framework) service on an S2Arm thread instead of a Ryujinx kernel process
        public static delegate*<Ryujinx.Horizon.ServiceEntry, void> StartHorizonService;

        // IPC buffer descriptors carry 39-bit addresses. On macOS the game's address window tops out at 2^39 and an alias region that does not
        // fit is extended above it, so bit 39 of a buffer there is lost when the game packs the descriptor; this restores it (native
        // svc_mem.c s2a_ipc_addr39: only when the 39-bit address is not a game address and adding bit 39 gives a mapped one). Null = as decoded.
        public static delegate*<ulong, ulong> IpcAddr39;
        public static ulong FixIpcAddr(ulong a) => IpcAddr39 == null ? a : IpcAddr39(a);
        // ldr:ro LoadNro / UnloadNro (nn::ro). The NRO's code was rewritten at pack time like the exefs modules and is embedded in the app
        // (iOS cannot execute code loaded at run time); the native layer maps that image by the NRO file's SHA-256 (runtime/src/loader.c s2a_nro_map).
        // NroMap(sha256[32], nro size, bss size, out base) -> 0 ok, 1 not in the package, 2 size / bss mismatch, 3 already loaded, 4 module table full, 5 unsupported here.
        // NroUnmap(base) -> 0 ok, 1 not loaded. Null = upstream (Ryujinx kernel memory manager).
        public static delegate*<byte*, ulong, ulong, ulong*, int> NroMap;
        // Snapshot replay of LoadNro: the hash the saved run computed (set just before the replayed request, cleared once read). The request log keeps
        //   only the header of an NRO that is in the package, so hashing the replayed buffer would give a different hash
        public static byte[] SnapNroHash;   // 宿主登记（services Native.NroMap → 原生核心 s2a_nro_map，DllImport 集中声明）
        // Snapshot replay of LoadNrr (ldr:ro 2 / 10): the NRR address the saved run passed (set just before the replayed request, cleared once read).
        //   The replayed message points at a copy in the replay scratch area; the registration must keep the game's own address, which is what the
        //   game later passes to UnloadNrr (D-RQSP: nn::ro::UnregisterModuleInfo after a restore got NotLoaded 2022-1028 and the game aborted). 0 = not replaying
        public static ulong SnapNrrAddress;
        public static delegate*<ulong, int> NroUnmap;
        // NroKeep(sha256[32], nro bytes, size) -> 0 kept, 2 kept before (not prepared again yet), 1 failed: an NRO the package has no image of (NroMap 1) is kept
        // as the game unpacked it, for the next preparation to rewrite (runtime/src/loader.c s2a_nro_keep). 3 (Android) rewritten on the spot: call NroMap again.
        // Null = not kept.
        public static delegate*<byte*, byte*, ulong, int> NroKeep;
        public static bool NroHooked => NroMap != null;
        public static int NroUnmapAt(ulong mapped) => NroUnmap(mapped);

        // Upstream silently defaulted on missing data in a few places; those now report through here (S2Arm red list)
        public static System.Action<string> Red;
        // Owner to create the running application's saves with, given the NACP SaveDataOwnerId (D-6BQ7). fs only lets a program open a save whose owner is
        //   its own program ID or one listed in its npdm FS access control; a NACP owner outside that set yields a save the game itself can never open
        //   (2002-6400 at MountSaveData). The host answers from the program's own access control (services SaveOwner). Null = the NACP value as is
        public static System.Func<ulong, ulong> SaveDataOwner;
        // 联机自动模式这一局走平台局域网发现（iOS：发现 → RyuLDN 中继）：宿主在 LdnInitializing 里定、置位；置位时 ldn:u 不建双协议自动客户端（LdnAutoClient），
        //   照旧按 MultiplayerMode（LdnRyu）建中继客户端。没有平台发现（Mac）或发现起不来时为 false，走双协议自动
        public static bool LdnPlatformDiscovery;

        // 离线网页小程序（BrowserApplet，Shim Offline）：宿主显示游戏自带页面（services WebPage 设）。参数：请求、页面发给游戏的内容消息、页面结束（退出原因、最后 URL，任何线程，
        //   恰好一次）。返回 null = 宿主这次不显示，小程序照旧答 WindowClosed。Null（单测 / 没有宿主）= 照旧
        public static System.Func<Ryujinx.HLE.HOS.Applets.Browser.S2AWebRequest, System.Action<string>, System.Action<Ryujinx.HLE.HOS.Applets.Browser.WebExitReason, string>,
            Ryujinx.HLE.HOS.Applets.Browser.IS2AWebPage> OfflineWebPage;

        // Platform JPEG encoding; null preserves the existing Skia implementation on default hosts.
        public static Ryujinx.HLE.UI.ScreenshotJpegEncoder EncodeScreenshotJpeg;

        // Game committed a file system (fsp-srv IFileSystem.Commit, i.e. a save): S2Arm records a marker in the touch-pad recording
        public static delegate*<void> SaveCommitted;

        // A command under Services.Fs failed (S2AFsFail): command name, result + path(s), and whether it is red
        // (false = a probing result the game is expected to handle: path not found / already exists, save data not found)
        public static System.Action<string, string, bool> FsFailed;
        // S2Arm instant snapshot: set while the request log is being replayed. An open that succeeded when it was logged but finds no
        //   such path now (the file was deleted later, before the snapshot) gets an empty placeholder so the object numbering stays the
        //   same; each placeholder registers its removal here and the replayer runs them once the log is done.
        public static bool SnapReplaying;
        // S2Arm instant snapshot: which snapshot this run was restored from, for log lines (services SnapLog.Replay sets it)
        public static string SnapFrom = "";
        public static readonly System.Collections.Generic.List<System.Func<bool>> SnapReplayUndo = new();
        // S2Arm instant snapshot: domain object ids a replayed request must hand out (the ids it got when it was logged). Requests of
        //   several threads on one domain finish in a different order than they were logged, so allocating lowest-free on replay can
        //   number the objects differently, and the game memory holds the logged ids. Set by the replayer for one request at a time.
        [System.ThreadStatic] public static System.Collections.Generic.Queue<int> SnapForceDomainIds;
        public static int SnapForceDomainIdMiss;
        // Service-owned physical memory. Null preserves upstream allocation; a supplied
        // factory transfers a block of the requested size to Switch's lifetime.
        public static System.Func<ulong, Ryujinx.Memory.MemoryBlock> CreateServiceMemory;

        // Tick source shared with the natively running game (null = Ryujinx's own Stopwatch-based TickSource)
        public static Ryujinx.Cpu.ITickSource TickSource;

        // Host time the shared tick source did not see, in ns with an arbitrary zero (game clock frozen in background, host asleep); null = none.
        // The steady clock adds its increase, like a real Switch whose RTC-based steady clock keeps running while the system tick stops in sleep
        public static System.Func<long> TickUnseenNs;

        // Called by the app shell on resume / wake (through native s2a_clock_catchup): the steady clock catches up the unseen time
        public static void SteadyClockCatchUp()
        {
            if (TickUnseenNs != null)
            {
                HOS.Services.Time.TimeManager.Instance.S2ASteadyClockCatchUp(TickUnseenNs());
            }
        }

        // Time zone system data (010000000000080E) as a directory: zoneinfo/<name> TZif files + binaryList.txt
        public static string TimeZoneDataDir;

        // Shared font system data (0100000000000810–0814) as a directory of the original .bfttf files
        public static string SharedFontDir;

        // System data archives (e.g. 0100000000000802 Mii resources) as directories <SystemDataRoot>/<016x id>/:
        // OpenSystemDataStorage gives the RomFS image of one (fs OpenDataStorageByDataId), null when absent
        public static string SystemDataRoot;
        public static System.Func<ulong, LibHac.Fs.IStorage> OpenSystemDataStorage;

        // A system data archive was asked for (id, entry point "MountSystemData" / "OpenDataStorageByDataId", present under SystemDataRoot):
        // S2Arm logs it once per id and entry, so a run shows which system data a game needs (pack/sysdata_need.tsv is built from these lines)
        public static System.Action<ulong, string, bool> SystemDataAsked;

        // Add-on content (DLC) registered by S2A from the game data directory (aoc.tsv + aoc/<idx>/):
        // OpenAocDataStorage gives the RomFS image of a registered DLC, null when it is licence-only (S2A reports red)
        public static System.Func<ulong, LibHac.Fs.IStorage> OpenAocDataStorage;

        // A Memory<byte> viewing game memory [va, va + size) in place (S2A: game addresses are host addresses); null = copy instead
        public static System.Func<ulong, int, System.Memory<byte>?> GuestView;

        // The game is initializing ldn:u (IUserLocalCommunicationService Initialize / InitializeOld), before the multiplayer mode is read:
        // S2A switches the configuration to LAN multiplayer on demand here (hosts the relay, starts Bonjour discovery), so that
        // only games that use local wireless ever touch the network or ask for the local-network permission
        public static System.Action LdnInitializing;
        // Asked when the game initializes ldn:u: true = do not touch the network now (the host's automatic mode), Initialize succeeds with no
        // neighbours and LdnInitializing runs on the game's first Scan / OpenAccessPoint / OpenStation instead (null / false = upstream timing)
        public static System.Func<bool> LdnDeferInit;

        // TCP port of the RyuLDN server the ldn:u client connects to (S2A hosts its relay on the same port).
        // Upstream's fixed LanPlayPort; tests point it at a free port so they never meet a real relay on 30456
        public static int LdnPort = Ryujinx.Common.SharedConstants.LanPlayPort;

        // System data the game's own pack lacks but S2A can synthesize (empty-but-valid archives such as 0806 / 0823 NgWord, 0802 Mii):
        // directory of the synthesized archive, null when it cannot. Consulted only after the game's own systemdata/<id>/, so real data wins
        public static System.Func<ulong, string> SystemDataFallback;

        // S2Arm multi-user: create and persist a new S2Arm LocalPlayer when an additional controller joins and no unused S2Arm player remains.
        public static System.Func<string, Ryujinx.HLE.HOS.Services.Account.Acc.UserProfile> CreateLocalPlayer;

        // S2Arm multi-user: record that a user profile was selected/bound in PlayerSelectApplet during this session.
        public static System.Action<Ryujinx.HLE.HOS.Services.Account.Acc.UserId> UserSelected;

        // 系统小程序开着的个数（接口 v2.18，原生 runtime/src/os.c s2a_applet_open）。键盘、错误弹窗、手柄设置等小程序占着画面时游戏本来就不出新帧，
        //   停帧看门（runtime/src/ap_host.c、graphics/nvn/host_adapt.m）开着期间暂停计时、关掉后重新计（D-Z96G：输名字 53 秒被判卡住）。
        //   写者两处，各自 +1 / -1 成对：小程序会话拉起到结束（ILibraryAppletAccessor；内嵌键盘不算，它不占画面）、宿主输入框开着（S2A.Services TextInput）。
        //   AppletOpenNative 由 services Dispatcher 接到原生 s2a_applet_open_add（单测为 null，只读 AppletOpenCount）
        public static delegate*<int, void> AppletOpenNative;
        private static int _appletOpen;
        public static int AppletOpenCount => System.Threading.Volatile.Read(ref _appletOpen);

        public static void AppletOpenAdd(int delta)
        {
            System.Threading.Interlocked.Add(ref _appletOpen, delta);
            if (AppletOpenNative != null) AppletOpenNative(delta);
        }

        public static string SystemDataDir(ulong id)
        {
            if (SystemDataRoot != null)
            {
                string dir = System.IO.Path.Combine(SystemDataRoot, id.ToString("X16"));

                if (System.IO.Directory.Exists(dir))
                {
                    return dir;
                }
            }

            return SystemDataFallback?.Invoke(id);
        }
    }
}
