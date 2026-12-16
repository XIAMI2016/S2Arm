# Android 宿主目标

从同一目录中的 NSP/XCI 本体、更新和 DLC 及本机密钥开始；Switch 2 的 NUP 容器（`.nup`）或导出目录（有 `base/exefs/main.npdm`）直接作源，不要密钥（`pack/ns2_nup.py` / `pack/ns2_dump.py`，与启动器作业层同一份）：

```sh
bash pack/oneclick/oneclick.sh <源包目录> --target android --keys <prod.keys> --out <私有输出目录>
```

成功后事件 `result` 包含 `program`（`<私有输出目录>/android-delivery/program/`，改写模块，手机导入落到版本目录 `modules/`）与 `pack`（版本目录根要的派生件与 A0 三件 `index.tsv` / `manifest.json`（v2）/ `game-build-artifact.json`（`romfs` 为 `game.img`），加上只装游戏原始资源的 `game.img`；`index.tsv` 列版本目录全部文件，另有一行 `game.img<TAB>字节数<TAB>资源包号`，手机按它与 .img 头配对）。启动器作业层（`adapter.py`）再把它们打成两件套 `<游戏库>/Android/<程序号>/<名字>.s2arm + <名字>.img`，容器格式与 iOS 逐字同一份（`pack/jobs/install.py s2arm_bytes`、`pack/img.py`）：`s2arm.json` 的 `host_abi` 为 `android-arm64`、`rewriter_id` 为安卓改写约定（`android-sp-safe-v1`）、`signer` 为 null。输出包含玩家数据，不能提交或公开。支持 Apple Silicon Mac、Linux x64/arm64 与 64 位 Windows。

不再出每款一个的 APK：手机上装一次通用 S2Arm App（包名 `org.s2arm.android`，发版钥签），每款游戏只交上面两个文件，放进 App 的「放这里导入」文件夹导入。

**通用 App 与编译器身份**：构建机 / 发版时用 `android/tools/engine_template.py --out <目录>` 编一次（nativeMode=game 正式构建、不带任何游戏），产出 `universal-unsigned.apk`（只含 ZIP 数据、没签过名，原生库 16 KB 对齐；发版用发版钥 `apk_sign.py sign_file` 签成 S2Arm-android.apk）与 `identity.json`（直连编译器构建身份）。发版时设 `S2A_ANDROID_ENGINE_DIR=<目录>` 打包，两端启动器的引擎里就带 `Binaries/Android/engine/identity.json`，同时收进 `android/` 源码；出包时 `package.py --engine <目录>`（或环境 `S2A_ANDROID_ENGINE`）用它给直连描述符，不导出源码、不跑 Gradle。玩家电脑不需要 JDK / Android SDK / NDK / Gradle。Windows 由 `pack/orch/oneclick_win.py --target android` 走同一段。

出包后端按宿主自动选，两个方向都不自动回退（#1131）：macOS（Apple Silicon）一律走宿主原生构建 `android/host/build.sh`，不需要也不碰 Docker；Linux 一律走 Docker 镜像构建 `android/docker/build.sh`，找不到 docker 或 daemon 不健康直接报红；其它系统报红。宿主原生路径需要 .NET 10 SDK、JDK 17、Android SDK platform 36、build-tools 36.0.0、NDK 29.0.14206865 和 CMake 3.31.6；先跑 `bash android/host/prepare.sh` 在线备料（写回执），构建与 `bash android/host/gate-apk.sh` 离线门禁在 macOS `sandbox-exec` 断网沙盒里跑，缺组件时报红并给出安装命令。可用 `ANDROID_HOME` 指定 SDK，未设时按 local.properties、macOS 默认 `~/Library/Android/sdk`、Linux 默认 `~/Android/Sdk` 顺序解析。Darwin x86_64 的宿主路径未实机验证，出包入口明确报红而不是放行半通状态。所有宿主还需 `xxd`，用于读取游戏模块构建号。Google 的 Linux NDK 工具是 x86-64 程序，Linux arm64 的 docker 镜像里已带兼容运行库；宿主机为 Linux arm64 时无宿主路径（一律 docker）。

没有 S2Arm.app 内置字体的 Linux 用户可传 `--fonts <包含 .bfttf 的目录>`，或先安装 `pack/fonts/requirements.txt`，运行 `python3 pack/fonts/make_open_fonts.py <目录>` 生成开源替代字体后通过 `--fonts` 指定；未提供字体会明确报错。

启动器请求带 `installSerial` 时，出完两件套用 adb 推进那台手机的 `/sdcard/Android/media/org.s2arm.android/放这里导入/` 再拉起 App（`pack/jobs/android_export.py push_to_phone`）；手机上没装通用 App、未授权、断开、空间不足等按 `android_install_failed` 报，`facts.reason` 分 unauthorized / offline / storage / app_missing / other。

默认出包启用 NVN→Vulkan 后端；没有离线程序时描述符记录空文件与空 profile，由设备生成 live profile 并按需编译。描述符的翻译闭包取直连编译器的构建身份（`cli identity`，由 `android/cs/build.sh --direct-identity` 生成到 `build/android-direct/identity.json`；随包的是 `engine_template.py` 与通用 App 同一次构建写出的那份），与通用 App 里编进的编译器同源同配置；不使用手写常量，设备端编译器拒收别的闭包。

离线 Vulkan 着色器包（#1574，`shaders` 阶段）：给 `S2A_VULKAN_PROFILE=<真机导出的 profile.json>` 后，出包期用共享流水线的抽取器 / 程序表读取器 + `S2A.ShBake bake --vulkan-profile` 烘出 `vulkan/generic/<profileKey>/` 离线包，`attach_shaders.py` 挂进资源包（index 追加 `shaders/vulkan/…` 行，包 manifest 绑定挂前的安装内容根），随 `.s2arm` 的 `pack/` 交到手机。profile 是设备真实能力与翻译闭包的快照：先在目标设备上设 `S2A_SHADER_PROFILE_OUT` 跑一局导出（见 `graphics/vulkan/cache/README.md`）；`S2A_VULKAN_REFS="<参考缓存目录> …"` 可附真机跑出的 Ryujinx 参考缓存提高覆盖率，`PATH` 上有 `spirv-val` 时逐支校验 SPIR-V。未提供 profile 时明示跳过（日志打黄），包里没有这种旧式离线包——host 不能手写 profile 伪造命中；直连预编库（`shaders/direct/b-<链号>-vk/`）不受影响，由直连库阶段另出，读数看 direct_lib.log。包 manifest 的 `contentRoot` 只对给定安装 revision 有效，换包要重烘。
