package org.s2arm.android;

import android.content.ContentResolver;
import android.content.Context;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.util.Log;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Installed games in the app's internal files directory, games/<title id>/ in the A0 layout
 * (revisions/<content root>/ + current.json, implementation plan §6.5). Two ways in, one
 * transaction (GameInstall): a private or external files/import/<name>/ package directory
 * (selected by an explicit absolute-path intent), or a package folder picked with
 * the Storage Access Framework. Either way every file is copied with its size and SHA-256
 * checked, the revision is validated before it is activated, and a failure leaves the
 * previous version active. Game files are only ever read: rewritten modules are copied into
 * anonymous memory by native/module.c, never mapped executable from storage. All work runs
 * on one background thread.
 */
final class GameLibrary {
    interface Listener {
        void onStatus(String text);
        default void onGameReady(GameSession session) { }
        default void onGameAvailable(String titleId, String name) { }
        /** 游戏库界面用：名字不带版本号；art 是这款的封面（商店横图 banner.jpg 优先，其次游戏图标 icon.jpg），都没有为 null。 */
        default void onGameAvailable(String titleId, String name, File art) { onGameAvailable(titleId, name); }
        /** 装过的这款 game.img 不见了（玩家挪走 / 删了）：照常列进库（名字、封面照读），界面标「需要游戏数据」、点开说怎么放回。 */
        default void onGameImageMissing(String titleId, String name, File art) { }
        /** 装着、但这个包起不来（和当前 App 版本不配 / 包读不了）：照常列进库，界面标黄、点开用 reasonRes 那句说原因和办法。
         *  读不出游戏号 / 名字时 titleId、name 都是游戏目录名（目录名本就是游戏号）；原始原因只进日志。 */
        default void onGameUnusable(String titleId, String name, File art, int reasonRes) { }
        /** 能玩、但包里的出包预编着色器库是给别的 App 版本出的（App 更新换了链号，本版用不上）：照常能进游戏，
         *  界面标「需更新」、点开说明并给重新出包的入口。紧跟在这款的 onGameAvailable 之后报。 */
        default void onGameLibraryStale(String titleId) { }
        /** 两件套导入（「放这里导入」文件夹）每个文件的结论，码见 TwoFileImport.Code；界面按码给提示。 */
        default void onImportResult(TwoFileImport.Result result) { }
        /** 两件套配上一对、开始解开之前（工作线程上）：界面「正在导入 X（大小）…」。名字不同、按游戏号配上的一对也报。 */
        default void onImportStart(String s2armName, String imgName, long bytes) { }
    }

    private final Context context;
    private final File[] importDirs;
    private final File importDir, gamesDir;
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final Listener listener;
    private final String selectedTitle;
    private boolean selectedRequested;

    /** 电脑发起的导入 / 原地登记把这次的进度与结论回给发起方（LibraryActivity 的导入连接，android/tools/deploy_game.py 读）：
     *  每行与打进 logcat 的那行逐字相同，做完调 done()。手机会按应用限流丢日志（12-02 vivo persist.log.ratelimit=1：大导入的 App 进程
     *  一行 S2Arm 日志都没进 logcat，部署端只读 logcat 于是误判超时），结论不能只靠 logcat。两个方法都不得抛异常（连接断了由实现吞掉）。 */
    interface Report { void line(String text); void done(); }
    private Report report;   // 只在 worker 线程读写：这一单的回报口，null = 不是电脑发起的

    /** 打进 logcat，同时回给这一单的发起方（有的话） */
    private void tell(String text) {
        Log.i("S2Arm", text);
        Report r = report;
        if (r != null) r.line(text);
    }

    GameLibrary(Context context, Listener listener) { this(context, listener, null); }

    GameLibrary(Context context, Listener listener, String selectedTitle) {
        GameFingerprint.setStatProvider(AndroidFileStamp::read);
        GameFingerprint.setStatProbe(AndroidFileStamp::probe);
        GameInstall.setDirectorySync(AndroidDirectorySync::sync);
        this.selectedTitle = selectedTitle;
        this.context = context;
        this.listener = listener;
        importDirs = GameInstall.importDirectories(context.getFilesDir(), context.getExternalFilesDir(null));
        importDir = importDirs[importDirs.length - 1];   // existing adb hint (external when available)
        gamesDir = new File(context.getFilesDir(), "games");
        for (File inbox : importDirs) inbox.mkdirs();
        gamesDir.mkdirs();
        if (selectedTitle == null) worker.execute(() -> {
            int swept = GameInstall.sweep(gamesDir);   // 逐款取锁，忙的那款跳过
            if (swept > 0) Log.i("S2Arm", "Removed " + swept + " unfinished game install(s)");
        });
    }

    /** 库清单只给日志看：不当状态发给界面，不然收尾这行会盖掉刚报的失败原因 / 「已装好」。 */
    private void logLibrary() {
        Log.i("S2Arm", describe());
    }

    /** 装好 / 登记好：日志（与电脑回报口）照旧记英文技术行（工具按它认），界面只给玩家一句（同 iOS「已安装完成，祝您玩得愉快」）。 */
    private void reportInstalled(String logText, GameInstall.Result r) {
        tell(logText);
        listener.onStatus(context.getString(r.alreadyActive ? R.string.library_already_installed
            : r.inPlaceRoot != null && !r.artifactRefreshed ? R.string.library_registered_in_place
            : r.artifactRefreshed ? R.string.library_updated : R.string.library_installed, r.info.name));
    }

    /** 失败：日志照旧记原始英文串（工具按它认），界面给玩家文案（做什么没成 + 原因 + 下一步，不带原始串）。 */
    private void failure(String logText, int what, Throwable error) {
        tell(logText);
        listener.onStatus(PlayerError.text(context, what, error));
    }

    /** 删游戏的结论（在工作线程上回调）：error == null 是删掉了、bytes 是腾出的字节；GameStorage.Busy = 这款在玩 / 在导入，什么都没删。 */
    interface Removal { void done(long bytes, IOException error); }

    /** 两件套导入的 game.img 放在共享存储 getExternalMediaDirs()[0]/games/<程序号>/（TwoFileImport.install）；没有共享存储为 null */
    private File mediaGames() {
        File[] media = context.getExternalMediaDirs();
        return media == null || media.length == 0 || media[0] == null ? null : new File(media[0], "games");
    }

    /** 这款的着色器 / 程序缓存（会话状态目录下 direct-cache，GameSession.statePath 只算路径）：删游戏时一并删，可重建 */
    private File shaderCache(String titleId) {
        return new File(GameSession.statePath(context.getFilesDir(), titleId), "direct-cache");
    }

    /** 确认框要的两个数：删掉能腾出多少、留下的（存档、mod、金手指）占多少（#2915）。 */
    interface Footprint { void sizes(long freed, long kept); }

    /** 删这款能腾出多少、留下多少（确认框写）：只读，单独起一个线程算，不排在可能正忙着导入的 worker 后面。 */
    void footprint(String titleId, Footprint out) {
        new Thread(() -> {
            File cache = shaderCache(titleId);
            File[] extra = alsoDelete(titleId, false);
            out.sizes(GameInstall.footprint(gamesDir, mediaGames(), cache, extra, titleId),
                      GameInstall.keptBytes(GameSession.saveRoot(context.getFilesDir(), titleId), cache, extra[0], extra[1]));
        }, "S2Arm-footprint").start();
    }

    /** 删游戏时跟着删的（#2915，对齐 iOS / Mac「删游戏只留存档」）：这款的 mod 和金手指；勾了「同时删除存档」就是整个存档根。 */
    private File[] alsoDelete(String titleId, boolean saves) {
        if (saves) return new File[] {GameSession.saveRoot(context.getFilesDir(), titleId)};
        File state = GameSession.statePath(context.getFilesDir(), titleId);
        return new File[] {new File(state, GameMods.DIR), new File(state, GameSession.CHEATS_DIR)};
    }

    /** 删一款游戏（游戏库长按「删除游戏」）：排在 worker 上，和扫描 / 导入串行；mod 和金手指跟着删，saves 为 false 时存档不动（见 GameInstall.uninstall）。 */
    void uninstall(String titleId, boolean saves, Removal out) {
        worker.execute(() -> {
            try {
                long bytes = GameInstall.uninstall(gamesDir, mediaGames(), shaderCache(titleId), alsoDelete(titleId, saves), titleId);
                tell("Uninstalled " + titleId + ": freed " + bytes + " bytes, " + (saves ? "saves deleted" : "saves kept"));
                out.done(bytes, null);
            } catch (IOException error) {
                tell("Uninstall " + titleId + " refused: " + error.getMessage());
                out.done(0, error);
            }
        });
    }

    /** Resume without an import target only reports the library. */
    void scanImports() { scanImports(null); }

    /** Import only the explicitly selected absolute staging path, then report the library. */
    void scanImports(String stagingName) { scanImports(stagingName, null); }

    /** 同上；out 非空 = 电脑发起的直传导入：进度与结论回给它（见 Report），做完调 done() */
    void scanImports(String stagingName, Report out) {
        if (selectedTitle != null) {
            if (selectedRequested) return;
            selectedRequested = true;
            worker.execute(() -> {
                // Explicit opt-in before process start: log.tag.S2ArmBootTiming=DEBUG. Release builds cannot enable it.
                GameFingerprint.Timing timing = BuildConfig.DEBUG && Log.isLoggable("S2ArmBootTiming", Log.DEBUG)
                    ? new GameFingerprint.Timing() : null;
                try {
                    if (!selectedTitle.matches("[0-9A-F]{16}")) throw new IOException("invalid selected titleId");
                    long phase = GameFingerprint.Timing.start(timing);
                    GameInstall.recoverBeforeOpen(gamesDir, selectedTitle);
                    BootContract.Game boot = BootContract.open(new File(gamesDir, selectedTitle));
                    GameFingerprint.Timing.end(timing, "library_open", phase);
                    if (!selectedTitle.equals(boot.titleId)) throw new IOException("selected game identity differs from the private revision");
                    String[] versionLines = RunVersion.lines(boot.packedByVersion, boot.packedByBuild, BuildConfig.S2A_DISPLAY_VERSION, BuildConfig.S2A_COMMIT);
                    for (String line : versionLines)
                        Log.i("S2Arm", line);   // 出包版本 / 运行版本（12-03，同 iOS 起局日志两行；诊断卡头读它）
                    // 12-15：同两行交给原生，会话宿主日志首行后紧跟写入（logcat 有的机型整局收不到；诊断报告按它填 package.version / commit）
                    if (NativeBridge.loaded() != null) NativeBridge.configureRunVersion(versionLines[0], versionLines[1]);
                    phase = GameFingerprint.Timing.start(timing);
                    BootSpec spec = BootSpecSource.build(context, gamesDir, boot);
                    GameLanguageSettings.applyTo(spec);   // 库页给这款选了游戏语言：HostApi 冻结的语言标签换成选的那种
                    GameFingerprint.Timing.end(timing, "boot_spec", phase);
                    spec.mode = "game";
                    phase = GameFingerprint.Timing.start(timing);
                    GameSession.InstalledApk apk = installedApk();
                    GameFingerprint.Timing.end(timing, "installed_apk_identity", phase);
                    phase = GameFingerprint.Timing.start(timing);
                    SaveImport saves = new SaveImport(context.getFilesDir(), Locale.getDefault().toLanguageTag(), NativeBridge::saveTransfer);
                    GameSession session = GameSession.load(spec, context.getFilesDir(), apk,
                        (context.getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0,
                        DebugGate.open(), timing, saves::recoverIfNeeded);
                    GameFingerprint.Timing.end(timing, "session_load_total", phase);
                    if (timing != null) for (String line : timing.lines()) Log.d("S2ArmBootTiming", line);
                    Log.i("S2Arm", session.resourceValidation);
                    if (timing != null) timing.readyNanos = System.nanoTime();
                    listener.onGameReady(session);
                } catch (BootContract.BadGame | GamePack.BadPack | IOException | RuntimeException error) {
                    if (timing != null) for (String line : timing.lines()) Log.d("S2ArmBootTiming", line);
                    failure("Game admission failed: " + error.getMessage(), R.string.player_err_start,
                        inPlaceAccess(error, inPlaceGame(new File(gamesDir, selectedTitle))));
                }
            });
            return;
        }
        worker.execute(() -> {
            report = out;
            try {
                GameInstall.importDirectory(context.getFilesDir(), importDirs, stagingName,
                    source -> checkedImportSource(source, context.getPackageName(),
                        (context.getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0,
                        DebugGate.open()), progress(),
                    new GameInstall.ImportListener() {
                        @Override public void installed(File source, GameInstall.Result result) {
                            reportInstalled("Game " + outcome(result) + " from import/" + source.getName(), result);
                            // Preserve the deployment receipt after the selected target commits.
                            // A failed receipt read must not turn a committed import into a refusal.
                            try {
                                BootContract.Current now = BootContract.readCurrent(new File(gamesDir, result.titleId));
                                tell("Game import receipt: " + result.titleId + " contentRoot=" + now.contentRoot
                                    + " artifactSha256=" + now.artifactSha256
                                    + (result.resourceDelta ? " resourceDelta=1" : "") + " from import/" + source.getName());
                            } catch (BootContract.BadGame | IOException receipt) {
                                tell("Game import receipt unavailable: " + result.titleId + " from import/" + source.getName());
                            }
                        }
                        @Override public void refused(File source, Exception error) {
                            failure("Game import of requested directory refused: " + error.getMessage(), R.string.player_err_import, error);
                        }
                        @Override public void cleanupDeferred(File source, IOException error) {
                            tell("Imported staging cleanup deferred: " + error.getMessage());   // 已装好，只是暂存目录稍后再清：玩家不用管，不上屏
                        }
                    });
            } catch (IOException error) {
                failure("Game import deferred: " + error.getMessage(), R.string.player_err_import, error);
            } finally {
                try { importTwoFiles(); }
                catch (RuntimeException error) { tell("Two-file import scan failed: " + error); }
                logLibrary();
                if (out != null) out.done();
                report = null;
            }
        });
    }

    private String dropScanned;   // 只在 worker 线程读写：上次扫两件套之后导入文件夹的样子（TwoFileImport.settled）
    private final java.util.concurrent.atomic.AtomicBoolean pollQueued = new java.util.concurrent.atomic.AtomicBoolean();

    /**
     * 前台轮询（LibraryActivity 在前台时每 2 秒调）：导入文件夹拷完了（没有还在拷的）、且和上次扫完时不一样，就扫一遍两件套并报库。
     * 只列目录、读文件头，不碰原生库；worker 上已排着一次就不再排（长导入期间不堆积）。
     */
    void pollImports() {
        if (selectedTitle != null || !pollQueued.compareAndSet(false, true)) return;
        worker.execute(() -> {
            pollQueued.set(false);
            File[] media = context.getExternalMediaDirs();
            if (media == null || media.length == 0 || media[0] == null) return;
            String now = TwoFileImport.settled(media[0]);
            if (now == null || now.equals(dropScanned)) return;
            tell("Import folder changed and nothing is still copying: scanning two-file imports");
            try { importTwoFiles(); }
            catch (RuntimeException error) { tell("Two-file import scan failed: " + error); }
            logLibrary();
        });
    }

    /** 两件套导入：扫「放这里导入」（getExternalMediaDirs()[0]/放这里导入/）。在 worker 线程上；文件夹空着时不碰原生库。 */
    private void importTwoFiles() {
        File[] media = context.getExternalMediaDirs();
        if (media == null || media.length == 0 || media[0] == null) return;
        try { importTwoFilesIn(media[0]); }
        finally { dropScanned = TwoFileImport.settled(media[0]); }   // 扫完的样子（成功的已挪走、失败的留着）：没再变就不再扫
    }

    private void importTwoFilesIn(File media0) {
        File[] media = {media0};
        TwoFileImport.scan(media[0], context.getFilesDir(), this::stageNative, progress(), new TwoFileImport.Listener() {
            @Override public void result(TwoFileImport.Result result, GameInstall.Result installed) {
                // 玩家看到的那句由界面按结果码出（ImportNotice），这里只写日志
                if (installed != null) tell("Game " + outcome(installed) + " from " + TwoFileImport.DROP + "/" + result.file);
                else tell(result.toString());
                listener.onImportResult(result);
            }
            @Override public void onImportStart(String s2armName, String imgName, long bytes) { listener.onImportStart(s2armName, imgName, bytes); }
        });
    }

    private String[] stageNative(File s2arm, File img, File stage) throws IOException {
        try { loadNative(context); }
        catch (RuntimeLibrary.Rejected rejected) { throw new TwoFileImport.Retry("native library unavailable: " + rejected.getMessage(), rejected); }   // 不是文件的错：不进失败记录
        byte[] out = NativeBridge.stageS2arm(bytes(s2arm), img == null ? null : bytes(img), bytes(stage),
            TwoFileImport.HOST_ABI, BootContract.REWRITE_ABI);
        String[] r = new String(out, java.nio.charset.StandardCharsets.UTF_8).split("\t", 4);   // 码、游戏号、原因、还差字节（no_space）
        return r.length == 4 ? r : new String[] {TwoFileImport.Code.BAD_FILE, "", "native result unreadable", "0"};
    }

    private static byte[] bytes(File f) { return f.getAbsolutePath().getBytes(java.nio.charset.StandardCharsets.UTF_8); }

    /** 游戏库进程按需载入原生库（存档导入、两件套导入共用；一个进程只载一次，NativeBridge.load 自己判重）。 */
    static void loadNative(Context context) throws RuntimeLibrary.Rejected {
        android.content.pm.ApplicationInfo app = context.getApplicationInfo();
        RuntimeLibrary runtime = RuntimeLibrary.select(null, false, context.getFilesDir(), context.getCodeCacheDir(),
            android.os.Process.myPid(), NativeBridge.loaded(), () -> GameSession.apkSha256(new File(app.sourceDir)));
        NativeBridge.load(runtime, app.sourceDir, app.splitSourceDirs, app.nativeLibraryDir);
    }

    /** 这款的出包预编库是不是只有旧链号的（同引擎开库一处判据：NativeBridge.libraryState → libpack_vk.c s2a_libpack_root_state）。
     *  包里根本没有 shaders/direct/b-*-vk 库目录时原生判据只会回「没有」，这里直接答，不为列游戏把原生库载进游戏库进程。
     *  原生库载不进就不标，日志说一句；那种情况游戏本身也起不来，另有提示。 */
    private boolean staleShaderLibrary(File revision) {
        String[] libraries = new File(revision, "shaders/direct").list((dir, name) -> name.startsWith("b-") && name.endsWith("-vk"));
        if (libraries == null || libraries.length == 0) return false;
        try {
            loadNative(context);
        } catch (RuntimeLibrary.Rejected | LinkageError e) {
            Log.w("S2Arm", "shader library check skipped: " + e.getMessage());
            return false;
        }
        return NativeBridge.libraryState(revision.getAbsolutePath()) == NativeBridge.LIBRARY_STALE;
    }

    /** 用 S2Arm 打开的 .s2arm（ACTION_VIEW / ACTION_SEND）：拷进「放这里导入」再扫；缺 .img 时扫描报 missing_img。 */
    void receiveOpened(Uri uri) {
        worker.execute(() -> {
            File[] media = context.getExternalMediaDirs();
            if (media == null || media.length == 0 || media[0] == null) return;
            String name = null;
            try (Cursor c = context.getContentResolver().query(uri, new String[] {android.provider.OpenableColumns.DISPLAY_NAME}, null, null, null)) {
                if (c != null && c.moveToNext()) name = c.getString(0);
            } catch (RuntimeException unnamed) {
                Log.w("S2Arm", "Opened file has no display name", unnamed);
            }
            try (java.io.InputStream in = context.getContentResolver().openInputStream(uri)) {
                if (in == null) throw new IOException("cannot open " + uri);
                tell("Received " + TwoFileImport.receive(media[0], name, in).getName() + " into " + TwoFileImport.DROP);
            } catch (IOException | RuntimeException error) {
                failure("Opened .s2arm not received: " + error.getMessage(), R.string.player_err_import, error);
                return;
            }
            importTwoFiles();
            logLibrary();
        });
    }

    /**
     * 原地使用：root 是共享存储上的一个资源目录（含 manifest.json），或放着几款的上一级文件夹（逐个子目录找，
     * 一个失败不影响其他）。内容文件不复制，只登记元数据（GameInstall.installInPlace）。
     * origin 进日志行（deploy_game.py --in-place 按它认这次登记的结论）。
     */
    void registerInPlace(File root) { registerInPlace(root, null); }

    /** 同上；out 非空 = 电脑发起的原地登记：结论回给它（见 Report），做完调 done() */
    void registerInPlace(File root, Report out) {
        worker.execute(() -> {
            report = out;
            try { registerInPlaceNow(root); }
            finally {
                if (out != null) out.done();
                report = null;
            }
        });
    }

    private void registerInPlaceNow(File root) {
        List<File> packages = new ArrayList<>();
        try {
            if (new File(root, "manifest.json").isFile()) packages.add(root);
            else {
                File[] children = root.listFiles(File::isDirectory);
                if (children == null) throw new IOException("cannot list the folder " + root);
                java.util.Arrays.sort(children);
                for (File child : children) if (new File(child, "manifest.json").isFile()) packages.add(child);
            }
            if (packages.isEmpty())
                throw new GamePack.BadPack("no game package (a folder with manifest.json) in " + root
                    + " or its direct subfolders; pick the folder you copied the package into");
        } catch (GamePack.BadPack | IOException | RuntimeException e) {
            Throwable why = inPlaceAccess(e, true);   // 没开「所有文件访问」的真原因进日志（玩家句里只说原因和下一步）
            failure("Game in-place registration refused: " + why.getMessage(), R.string.player_err_import, why);
            logLibrary();
            return;
        }
        for (File dir : packages) {
            try {
                GameInstall.Result r = GameInstall.installInPlace(gamesDir, dir,
                    source -> checkedImportSource(source, context.getPackageName(),
                        (context.getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0,
                        DebugGate.open()), inPlaceProgress());
                reportInstalled("Game " + outcome(r) + " from in-place " + r.inPlaceRoot, r);
                try {
                    BootContract.Current now = BootContract.readCurrent(new File(gamesDir, r.titleId));
                    tell("Game import receipt: " + r.titleId + " contentRoot=" + now.contentRoot
                        + " artifactSha256=" + now.artifactSha256 + " from in-place " + r.inPlaceRoot);
                } catch (BootContract.BadGame | IOException receipt) {
                    tell("Game import receipt unavailable: " + r.titleId + " from in-place " + r.inPlaceRoot);
                }
            } catch (GamePack.BadPack | BootContract.BadGame | IOException | RuntimeException e) {
                Throwable why = inPlaceAccess(e, true);
                failure("Game in-place registration of " + dir + " refused: " + why.getMessage(), R.string.player_err_import, why);
            }
        }
        logLibrary();
    }

    /**
     * 文件夹选择器给的树文档 id → 能直接打开的路径；不是本机存储（网盘等）返回 null。
     * 规则照 mamcjr/Swap2-Native PathUtil.idToPath（MIT）："primary:相对路径" 在内部存储根下，
     * "&lt;卷 id&gt;:相对路径" 是 SD 卡 / U 盘（/storage/&lt;卷 id&gt;），"raw:" 后面直接是路径。
     */
    static String inPlacePath(String documentId, File primary) {
        if (documentId == null) return null;
        if (documentId.startsWith("raw:") || documentId.startsWith("msf:"))   // 下载 / 媒体库的 id：后面是路径才算
            return documentId.substring(4).startsWith("/") ? documentId.substring(4) : null;
        int colon = documentId.indexOf(':');
        if (colon <= 0) return null;
        String volume = documentId.substring(0, colon), rel = documentId.substring(colon + 1);
        File root = volume.equals("primary") ? primary : new File("/storage/" + volume);
        if (rel.startsWith(root.getPath() + "/")) return rel;   // 个别选择器给的是整条路径
        return rel.isEmpty() ? root.getPath() : new File(root, rel).getPath();
    }

    /** 读共享存储失败、而本 App 确实没有「所有文件访问」时，把这个真原因放进报错（不预先拦：先做，真失败再说为什么）。 */
    private static Throwable inPlaceAccess(Throwable error, boolean inPlace) {
        if (!inPlace || android.os.Environment.isExternalStorageManager()) return error;
        return new IOException("All files access is off for this app: " + error.getMessage(), error);
    }

    private static boolean inPlaceGame(File gameRoot) {
        try { return GameInstall.inPlace(new File(gameRoot, BootContract.readCurrent(gameRoot).revisionDir)); }
        catch (BootContract.BadGame | IOException | RuntimeException unreadable) { return false; }
    }

    // 原地登记的进度：核对（只读）而不是导入
    private GameInstall.Progress inPlaceProgress() {
        long[] last = {0};
        return (done, total) -> {
            if (done - last[0] > (64L << 20)) {
                last[0] = done;
                listener.onStatus(context.getString(R.string.in_place_progress, GameMods.size(done), GameMods.size(total)));
            }
        };
    }

    /** Copy a package folder chosen with ACTION_OPEN_DOCUMENT_TREE. */
    void importTree(Uri tree) {
        worker.execute(() -> {
            try {   // 不取整库锁：每个包装进去时只锁它那一款
                ContentResolver cr = context.getContentResolver();
                Map<String, String> ids = new HashMap<>();
                walk(cr, tree, ids, null);
                // 选了包所在的上一级（或放着几款游戏的文件夹）不挡：在里面找出所有游戏包逐个导入，一个失败不影响其他（不堵门）
                List<String> roots = packageRoots(ids.keySet());
                if (roots.isEmpty())
                    throw new GamePack.BadPack("no game package (a folder with manifest.json) anywhere in the picked folder;"
                        + " pick the folder you copied the package into");
                for (String root : roots) {
                    try {
                        GameInstall.Result r = GameInstall.install(gamesDir, checkedImportSource(path -> {
                            String id = ids.get(root + path);
                            return id == null ? null : cr.openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, id));
                        }, context.getPackageName(),
                            (context.getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0,
                            DebugGate.open()), progress());
                        reportInstalled("Game " + outcome(r), r);
                    } catch (GamePack.BadPack | BootContract.BadGame | IOException | RuntimeException e) {
                        failure("Game import refused" + (root.isEmpty() ? "" : " (" + root.substring(0, root.length() - 1) + ")") + ": " + e.getMessage(),
                            R.string.player_err_import, e);
                    }
                }
            } catch (GamePack.BadPack | IOException | RuntimeException e) {
                failure("Game import refused: " + e.getMessage(), R.string.player_err_import, e);
            }
            logLibrary();
        });
    }

    /** Package roots under a picked tree ("" = the tree itself, else "dir/…/"): every folder holding manifest.json,
     *  except one nested inside another package (a game's own files may carry that name). */
    static List<String> packageRoots(java.util.Collection<String> paths) {
        if (paths.contains("manifest.json")) return java.util.Collections.singletonList("");
        List<String> found = new ArrayList<>();
        for (String p : paths) if (p.endsWith("/manifest.json")) found.add(p.substring(0, p.length() - "manifest.json".length()));
        java.util.Collections.sort(found);
        List<String> roots = new ArrayList<>();
        for (String r : found) {
            boolean nested = false;
            for (String outer : roots) if (r.startsWith(outer)) { nested = true; break; }
            if (!nested) roots.add(r);
        }
        return roots;
    }

    static GameInstall.Source checkedImportSource(GameInstall.Source source, String installedPackage,
            boolean debuggable, boolean debugEntriesOpen) {
        return GameInstall.checkedImportSource(source, installedPackage, debuggable, debugEntriesOpen);
    }

    private static String outcome(GameInstall.Result r) {
        String game = r.info.name + " " + r.info.version + " [" + r.titleId + "]";
        if (r.alreadyActive) return "already installed: " + game;
        if (r.inPlaceRoot != null && !r.artifactRefreshed)
            return "registered in place: " + game + " -> " + r.contentRoot.substring(0, 19) + " (files read where they are, nothing copied)"
                + (r.previousContentRoot == null ? "" : "; previous " + r.previousContentRoot.substring(0, 19) + " kept");
        if (r.artifactRefreshed) return "build artifact updated (same files): " + game + " -> " + r.contentRoot.substring(0, 19);
        return "installed: " + game + " -> " + r.contentRoot.substring(0, 19)
            + String.format(Locale.ROOT, "; stored %.1f MiB, shared %.1f MiB with installed versions", r.storedBytes / 1048576.0, r.sharedBytes / 1048576.0)
            + (r.managedObjects ? String.format(Locale.ROOT,
                " (objects plan_ms=%d place_ms=%d verify_ms=%d publish_ms=%d collect_ms=%d unchanged_read_bytes=%d unchanged_write_bytes=%d)",
                r.planMs, r.placeMs, r.verifyMs, r.publishMs, r.collectMs, r.unchangedReadBytes, r.unchangedWriteBytes)
                : r.linked ? "" : " (hard links refused: files copied, not shared)")
            + (r.previousContentRoot == null ? "" : "; previous " + r.previousContentRoot.substring(0, 19) + " kept");
    }

    // Progress for the panel, every 64 MiB copied (shown in GB / MB, as the mod list does).
    private GameInstall.Progress progress() {
        long[] last = {0, 0};
        return (done, total) -> {
            if (done - last[0] > (64L << 20)) { last[0] = done; listener.onStatus(context.getString(R.string.import_progress, GameMods.size(done), GameMods.size(total))); }
            // 部署工具（deploy_game）按这一行判导入还在推进：进度在涨就继续等，停住才算超时（大包在机上校验 + 复制可远慢于直传）
            if (done - last[1] > (512L << 20)) { last[1] = done; tell("Game import progress: " + (done >> 20) + " / " + (total >> 20) + " MiB"); }
        };
    }

    // Every file and folder under the picked tree, by package-relative path; folders also go to dirs when given (mod import).
    static void walk(ContentResolver cr, Uri tree, Map<String, String> ids, java.util.Set<String> dirs) throws IOException {
        ArrayDeque<String[]> todo = new ArrayDeque<>();   // {path prefix, document id}
        todo.add(new String[] {"", DocumentsContract.getTreeDocumentId(tree)});
        String[] columns = {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                            DocumentsContract.Document.COLUMN_MIME_TYPE};
        while (!todo.isEmpty()) {
            String[] dir = todo.poll();
            Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, dir[1]);
            try (Cursor c = cr.query(children, columns, null, null, null)) {
                if (c == null) throw new IOException("cannot list the picked folder");
                while (c.moveToNext()) {
                    String path = dir[0].isEmpty() ? c.getString(1) : dir[0] + "/" + c.getString(1);
                    ids.put(path, c.getString(0));
                    if (DocumentsContract.Document.MIME_TYPE_DIR.equals(c.getString(2))) {
                        todo.add(new String[] {path, c.getString(0)});
                        if (dirs != null) dirs.add(path);
                    }
                }
            }
        }
    }

    /** One line per installed game, with a load check of its rewritten modules. */
    String describe() {
        File[] games = gamesDir.listFiles(f -> f.isDirectory() && !f.getName().startsWith("."));
        if (games == null || games.length == 0) return "Games: none installed (choose a package, or explicitly request a staged import in "
            + importDir.getAbsolutePath() + ")";
        StringBuilder sb = new StringBuilder("Games:");
        for (File g : games) {
            if (new File(g, "current.json").isFile()) describeA0(sb, g);
            else describeLegacy(sb, g);
        }
        return sb.toString();
    }

    /** A0 layout: metadata lives in the active revision, not at the game root. */
    private void describeA0(StringBuilder sb, File g) {
        try {
            BootContract.Game boot = BootContract.open(g);
            GamePack.Info info = GameMetadata.read(g, boot);
            String mismatch = boot.hasApkModules() ? apkIdentityMismatch(boot.apk) : null;
            String state;
            if (mismatch != null) {
                state = boot.summary() + "; refused: " + mismatch;
                File revision = boot.contentDir(g), banner = new File(revision, "banner.jpg"), icon = new File(revision, "icon.jpg");
                listener.onGameUnusable(boot.titleId, info.name, banner.isFile() ? banner : icon.isFile() ? icon : null, R.string.library_unusable_app_text);
            } else {
                state = boot.summary() + "; launch requires session admission";
                File revision = boot.contentDir(g), banner = new File(revision, "banner.jpg"), icon = new File(revision, "icon.jpg");
                listener.onGameAvailable(boot.titleId, info.name, banner.isFile() ? banner : icon.isFile() ? icon : null);
                if (staleShaderLibrary(revision)) {
                    state += "; shader library is for another app version (export again to use it)";
                    listener.onGameLibraryStale(boot.titleId);
                }
            }
            sb.append(String.format(Locale.ROOT, "\n%s %s [%s]: %d files, %.1f MiB; %s", info.name, info.version, info.titleId,
                boot.packageFiles, boot.packageBytes / 1048576.0, state));
        } catch (BootContract.ImageMissing missing) {
            try {   // 起局要的 game.img 不在了：照常列出这款（名字、封面从内容目录照读），界面说怎么放回；不再从库里悄悄消失
                GamePack.Info info = new GamePack.Info();
                GamePack.describe(info, GamePack.read(new File(missing.content, missing.control)));
                File banner = new File(missing.content, "banner.jpg"), icon = new File(missing.content, "icon.jpg");
                listener.onGameImageMissing(info.titleId, info.name, banner.isFile() ? banner : icon.isFile() ? icon : null);
                sb.append("\n").append(info.name).append(" [").append(info.titleId).append("]: game.img missing (").append(missing.getMessage()).append(")");
            } catch (GamePack.BadPack | IOException e) {
                listener.onGameUnusable(g.getName(), g.getName(), null, R.string.library_unusable_broken_text);
                sb.append("\n").append(g.getName()).append(": unreadable (").append(missing.getMessage()).append("; ").append(e.getMessage()).append(")");
            }
        } catch (BootContract.BadGame | GamePack.BadPack | IOException e) {   // 包读不了：照常列出（用目录名），不再从库里悄悄消失
            listener.onGameUnusable(g.getName(), g.getName(), null, R.string.library_unusable_broken_text);
            sb.append("\n").append(g.getName()).append(": unreadable (").append(e.getMessage()).append(")");
        }
    }

    private GameSession.InstalledApk installedApk() throws IOException {
        try {
            PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), PackageManager.GET_SIGNING_CERTIFICATES);
            ArrayList<String> signers = new ArrayList<>();
            if (info.signingInfo != null) for (Signature signer : info.signingInfo.getApkContentsSigners())
                signers.add(GamePack.sha256(signer.toByteArray()));
            String[] splits = context.getApplicationInfo().splitSourceDirs;
            return new GameSession.InstalledApk(new File(context.getApplicationInfo().sourceDir), context.getPackageName(),
                info.getLongVersionCode(), signers, splits != null && splits.length > 0);
        } catch (PackageManager.NameNotFoundException error) { throw new IOException("cannot read installed APK identity"); }
    }

    void close() { worker.shutdown(); }

    /**
     * apk-asset modules run from this APK only when the artifact names this APK: package name,
     * versionCode and signing certificate (the current signer, SHA-256 of its DER encoding).
     * 同一签名和 versionCode 仍可能对应不同构建；真正启动前还要核已安装 APK 的完整哈希。
     * 返回 null 才表示 artifact 绑定的是当前 APK。此方法在 library worker 上运行。
     */
    private String apkIdentityMismatch(BootContract.Apk apk) {
        try { BootContract.packageTitle(apk.packageName,
            (context.getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0 && DebugGate.open()); }
        catch (IllegalArgumentException closed) { return closed.getMessage(); }
        if (!context.getPackageName().equals(apk.packageName))
            return "the artifact is for " + apk.packageName + ", this app is " + context.getPackageName();
        try {
            PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), PackageManager.GET_SIGNING_CERTIFICATES);
            if (info.getLongVersionCode() != apk.versionCode)
                return "the artifact is for versionCode " + apk.versionCode + ", this app is " + info.getLongVersionCode();
            if (context.getApplicationInfo().splitSourceDirs != null
                    && context.getApplicationInfo().splitSourceDirs.length != 0)
                return "split APK assets are not part of this game artifact";
            if (!GameSession.matchesApk(new File(context.getApplicationInfo().sourceDir), apk.sha256))
                return "this installed APK does not match artifact.apk.sha256";
            if (info.signingInfo != null)
                for (Signature signer : info.signingInfo.getApkContentsSigners())
                    if (GamePack.sha256(signer.toByteArray()).equals(apk.signingCertSha256)) return null;
            return "this app's signing certificate is not the artifact's";
        } catch (PackageManager.NameNotFoundException e) {
            return "cannot read this app's package info";
        } catch (IOException e) {
            return "cannot verify this installed APK's bytes";
        }
    }

    /** Pre-A0 probe layout: package files at the game root, modules under modules/. */
    private void describeLegacy(StringBuilder sb, File g) {
        try {
            List<GamePack.Entry> entries = GamePack.readIndex(GamePack.read(new File(g, "manifest.json")), GamePack.read(new File(g, "index.tsv")));
            GamePack.Info info = new GamePack.Info();
            GamePack.describe(info, GamePack.read(new File(g, "ctl/control.nacp")));
            long bytes = 0;
            for (GamePack.Entry e : entries) bytes += e.size;
            String state = "Legacy package; A0 re-import required";
            listener.onGameUnusable(info.titleId, info.name, null, R.string.library_unusable_app_text);   // 旧格式包：同「和 App 版本不配」，重新出包
            sb.append(String.format(Locale.ROOT, "\n%s %s [%s]: %d files, %.1f MiB; %s", info.name, info.version, info.titleId,
                entries.size(), bytes / 1048576.0, state));
        } catch (GamePack.BadPack | IOException e) {
            listener.onGameUnusable(g.getName(), g.getName(), null, R.string.library_unusable_broken_text);
            sb.append("\n").append(g.getName()).append(": unreadable (").append(e.getMessage()).append(")");
        }
    }
}
