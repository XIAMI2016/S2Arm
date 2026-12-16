# 原生层（runtime/）构建片段：被顶层 Makefile 包含。
# Mach-O 跨对象的构造函数按链接顺序执行，不能只靠 constructor(99)。
# envfile 必须排在其他宿主源码前面；Mac 与 IOS_SRCS 共用这份顺序。
# 自动发现（10-30 列车线：每加一张随包表 / 一个弱符号就改这里的单行，近 5 天是列车冲突头号文件）：由使用方在自己的源文件里声明，这里只收集
#   随包表：读表的源文件写一行「// 随包表：<表名或通配>」→ make ios 从产物根拷进 App（存在才拷）
#   弱链接：引用方写一行「// 弱链接[<场合,…>]：<符号>」，场合 = host（Mac 宿主）/ ios（iOS 主程序）/ nvntest（NVN 单测）/ autoplay（自动玩家库与单测）/ lab（iOS 输入工作台）/ touchtest（触屏快照对拍）→ 对应链接行放行未定义
S2A_DECL_SRCS := $(sort $(wildcard runtime/src/*.c ios/*.m graphics/nvn/gfx/*/*.m graphics/nvn/gfx/*/*.c tests/autoplay/*.c))   # 不含安卓目录（11-05 架构方案 2-1 / H6：iOS 出壳读安卓源码，安卓每加一个 .c 出壳就红）   # 直连层（libnvn）弱引用的宿主符号也在这里声明
# make 解析期的扫描（随包表 / 弱链接登记）不是哪组的读：S2A_GATE_STEP=0，gate2 实读采集不记；弱链接登记行一改 gate2 整钩子全跑（12-06）
S2A_APP_TABLES := $(shell S2A_GATE_STEP=0 python3 pack/pkg_srcs.py app-tables)   # 随包表清单唯一实现在 pack/pkg_srcs.py（扫 S2A_DECL_SRCS 同一组源码的「随包表：」声明；出包包键与 Windows 编排共用）
.PHONY: print-app-tables
print-app-tables: ; @echo $(S2A_APP_TABLES)   # 出包包键（pack/ipa_key.sh）按这份清单取产物根里随包表的内容，与下面 ios 目标拷进 App 的同一份
s2a_comma := ,
# 弱链接放行参数与 tools/weak_link_decl.py 读同一份解析结果（11-05：原先这里用 sed 按子串收场合「[^]]*host[^]]*」，Python 侧按逗号拆开整词比，
#   安卓登记 android_draw_host 被 make 误收进 host，c4d0a36e4 合入后 weak_link_decl_test「两侧 host 放行参数同一份」红）
S2A_WEAK_U = $(shell S2A_GATE_STEP=0 python3 tools/weak_link_decl.py flags $(1))
ifndef S2A_UNAME   # 顶层 Makefile 已定义（只算一次）；t_present_settings / t_present_residency / t_fps_limit / tools/gate.sh 单独 make -f 本文件取 NVN_TEST_WEAK 时没有它，不补就整段 Darwin 分支落空、弱链接放行参数为空，三项上屏单测链接报未定义符号（11-15）
S2A_UNAME := $(shell uname -s)
endif
NATIVE_SRCS := runtime/src/envfile.c $(filter-out runtime/src/envfile.c,$(sort $(wildcard runtime/src/*.c runtime/src/*.S)))
APPLE_PLAT_SRCS := platform/apple/plat_apple.c
HOST_SRCS   := $(NATIVE_SRCS) $(APPLE_PLAT_SRCS) $(HOST_SRCS)
NATIVE_INC  := -Iruntime/include
# 宿主弱符号放行参数的唯一来源（11-01 合入线：原先 5 个单测 mk、gfxmode 单测替身、Mac 图形 Python 测试各抄一份，加一个弱符号要改 7 处、漏一处就红）。
#   Mac 宿主、原生单测、单测探针的链接行都用它；（原 Mac 图形 Python 测试已随通用模式切换入口删掉）。
#   登记一致性由 tools/weak_link_decl.py 核（tests/weak_link_decl_test.sh）：runtime/src 里每个 weak_import 都要有「弱链接[host]」登记
ifeq ($(S2A_UNAME),Darwin)
S2A_HOST_WEAK := $(call S2A_WEAK_U,host)   # 立即求值一次：几十条链接行都引用它，别每次都起一次 python3
# Mac 宿主热状态 / 低电量（runtime/src/host_main.c dm_thermal_now，经 objc 运行时读 NSProcessInfo，审计 P1-80）：原生层单独构建（runtime/gate.sh）不带 graphics/build.mk 的 Foundation，这里自己链
HOST_LIBS += -framework Foundation -framework Security   # Security：手机端自签（runtime/src/selfsign.c）
HOST_LIBS += -lcompression   # 即时存档压缩页内容（runtime/src/snapshot.c）；不链 C# 的构建（S2A_CS=0）没有 services/nxaot.sh 带进来的那份
endif

# 依赖（全部 HOST_SRCS、头文件、构建配置戳）由顶层 Makefile 在读完所有 build.mk 之后统一写，这里只写配方（配方延迟展开，链的是完整 HOST_SRCS）
# 先链到同目录临时文件再 rename 原子替换：原地写 build/s2arm-host 时，同树正在 exec 的局读到半个二进制被 SIGKILL（10-21 帧率能耗线九款回归暗黑3 rc=137、host.log 空）；
# rename 后在跑 / 正起的进程拿到的是旧或新的完整文件。链接失败删掉临时文件、不动原宿主
# 地址窗口护栏（macos/vaguard.c）：Mac 宿主弱链接，放在可执行文件同目录（缺了照常起，只是 macOS 27 上窗口会被 malloc 占走）
VAGUARD := $(BUILD)/libs2a_vaguard.dylib
$(VAGUARD): macos/vaguard.c
	@mkdir -p $(BUILD)
# 先链到本进程独有的临时名再 mv（12-12）：只编预检几组并行各起一个 make、同时链这个共享库，ld 撞上对方刚建的输出文件报
#   「open() failed, errno=17 (File exists)」，随机挂一组。mv 同盘原子替换，谁后到谁覆盖，内容相同；带 -g 时的 .dSYM 照 s2arm-host 一样跟着挪
	$(CC) $(CFLAGS) -dynamiclib -install_name @executable_path/libs2a_vaguard.dylib -o $@.tmp.$$$$ $< && mv -f $@.tmp.$$$$ $@ && { [ ! -d $@.tmp.$$$$.dSYM ] || { rm -rf $@.dSYM && mv $@.tmp.$$$$.dSYM $@.dSYM; }; } || { rm -rf $@.tmp.$$$$ $@.tmp.$$$$.dSYM; exit 1; }
$(BUILD)/s2arm-host: platform/plat.h platform/plat_asm.h $(VAGUARD)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(NATIVE_INC) -o $@.tmp.$$$$ $(HOST_SRCS) $(HOST_LIBS) -Wl,-weak_library,$(VAGUARD) $(S2A_HOST_WEAK) && mv -f $@.tmp.$$$$ $@ && { [ ! -d $@.tmp.$$$$.dSYM ] || { rm -rf $@.dSYM && mv $@.tmp.$$$$.dSYM $@.dSYM; }; } || { rm -rf $@.tmp.$$$$ $@.tmp.$$$$.dSYM; exit 1; }   # 弱引用：链了就取，没链为空指针

# 单测：runtime/tests/t_<名>.c 编成一个可执行文件，只链被测的 runtime/src/<名>.c，跑一遍。
# 逐个展开成显式规则（make 3.81 不对 .PHONY 目标找模式规则：写成模式规则时 `make test` 什么都不跑却报通过）
NATIVE_TEST_NAMES := $(patsubst runtime/tests/t_%.c,%,$(sort $(wildcard runtime/tests/t_*.c)))
define NATIVE_TEST_RULE
.PHONY: native-test-$(1)
native-test-$(1):
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(NATIVE_INC) -DS2A_UNIT_TEST -o $(BUILD)/tests/t_$(1) runtime/tests/t_$(1).c runtime/src/$(1).c $(S2A_HOST_WEAK)
	$(BUILD)/tests/t_$(1)
endef

ifeq ($(S2A_UNAME),Darwin)
# 和 Mac 宿主一样弱链接地址护栏；macOS 27 的 malloc 会在构造函数前占窗。
# 护栏库的安装名是 @executable_path/libs2a_vaguard.dylib：测试程序在 $(BUILD)/tests/，库得拷到它旁边，否则弱链接找不到、静默不装护栏
#   （10-24 gate-host 门禁 t_ios_prewarm 红：窗口按真实空洞选址后，没装上护栏的进程里 malloc 预留的 24 GB 让 2^39 以下最大空洞只剩 26–29 GB）
TEST_VAGUARD := $(BUILD)/tests/libs2a_vaguard.dylib
$(TEST_VAGUARD): $(VAGUARD)
	@mkdir -p $(BUILD)/tests && cp -f $(VAGUARD) $@.tmp.$$$$ && mv -f $@.tmp.$$$$ $@

endif

# 地址窗口护栏（Mac）：假 malloc 库 + vawin.c，带护栏 / 不带护栏各编一份；带护栏那份打 ✓ t_vaguard，不带的是反证（应占不到窗口）。
#   另两份按 #100 作者的场景：NORESERVE 时护栏也放行；窗口 mmap 失败时日志打的是 mmap 当时的 errno（测试库让之后的 write 改 errno）

# Apple plat.h smoke test: the test source is in runtime/tests so gate.sh counts
# it in "want", but the implementation lives under platform/apple, so it needs
# a custom link rule instead of runtime/src/<name>.c.

# t_thread variant with the real Apple plat implementation.  The wrapper file
# lives in runtime/tests so gate.sh counts it in "want"; both this target and the
# normal t_thread print "✓ t_thread", so "got" also counts it.  Excluded from
# the generic runtime/src/<name>.c rule above.

# C03③ shared input parsing is auto-discovered in NATIVE_SRCS (Mac/iOS).
# Its portable C test uses the generic rule; this adapter test deliberately exits
# before creating an AppKit window or Metal layer and never accesses devices.
ifeq ($(S2A_UNAME),Darwin)
.PHONY: native-test-input_config_apple
native-test-input_config_apple:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(NATIVE_INC) -Iios -fobjc-arc -o $(BUILD)/tests/t_input_config_apple -Iruntime/ns2pro/include runtime/tests/t_input_config_apple.m runtime/src/input_config.c runtime/src/pad.c ios/input_config.m macos/ns2_controller.c macos/joycon_imu.m macos/hid_pad.m macos/textinput_mac.m runtime/src/text_input.c macos/perf_brief.m macos/cheat_panel.m ios/cheats_parse.m $(wildcard runtime/ns2pro/*.c) runtime/ns2pro/NS2Transport.m -framework AppKit -framework CoreGraphics -framework GameController -framework CoreHaptics -framework QuartzCore -framework CoreBluetooth -framework IOKit
	$(BUILD)/tests/t_input_config_apple
TEST_TARGETS += native-test-input_config_apple
endif

# ---------- iOS 壳：make ios [IOS_BUNDLE=<包名>] ----------
# 产物 build/ios/S2Arm.app（未签名）= 与游戏无关的预编壳：主程序不含任何游戏镜像（11-04 阶段 0 全外置，维护者 定为 Mac / Windows 出 iOS 包的唯一路径）。
#   按款的东西（游戏镜像包 Frameworks/S2AImages.dylib、随行表 .fixups/.gates/.widen.tsv、main.npdm、随包表）由 pack/ship_ext.py build 从产物根组装进壳的副本
#   （纯 Python，Windows / Mac 同一份；镜像包 ios/embed.py，运行时 runtime/src/imgpack.c 映射，见 docs/接口_原生层.md「外置镜像包」）。
#   出壳（含渲染器内部辅助库、主程序 ad-hoc 签名带内存权限、壳清单）走 pack/shell_build.sh。各目录在自己的 build.mk 里往 IOS_SRCS / IOS_LIBS 追加（C# 静态库、渲染器等）。
# Apple TV（S2A_APPLE_OS=tvos，11-15）：电视上没有的 iPhone 界面整文件不编（触屏虚拟手柄与它的设置 / 金手指 / Mod 页、「文件」App 存档导入导出、
#   外接屏、手机当手柄、外接键盘改键页（含它的两层存取 keyboard_store.m）/ 分配玩家（入口在 vpad.m 齿轮菜单）、触控板 / 鼠标（指针锁定 tvOS 没有）），它们被别处调到的入口由 ios/tv_host.m 给电视版；iOS 不编 tv_host.m
TVOS_EXCLUDE := ios/vpad.m ios/vpad_settings.m ios/vpad_mods.m ios/vpad_cheats.m ios/vpad_shell.m ios/app_settings.m ios/cpatch_settings.m \
  ios/touch_config.m ios/save_transfer.m ios/extdisplay.m ios/phone_motion.m ios/keyboard_settings.m ios/keyboard_store.m ios/mouse.m ios/player_assign.m ios/web_page.m
IOS_SRCS   += $(HOST_SRCS) $(filter-out $(if $(filter tvos,$(S2A_APPLE_OS)),$(TVOS_EXCLUDE),ios/tv_host.m),$(sort $(wildcard ios/*.m)))
IOS_LIBS   += $(if $(filter tvos,$(S2A_APPLE_OS)),,-framework WebKit)   # 离线网页小程序的网页视图（ios/web_page.m；tvOS 没有 WebKit，不编、离线网页照旧应答）
# 桌面显示名（pack/ipa.sh 传「<游戏自带名> S2Arm[ 后缀]」，取名见 pack/display_name.py；注释单独成行：make 会把值后到 # 前的空格算进值）
IOS_DISPLAY ?= S2Arm
ifneq ($(origin IOS_VAMM_LAYOUT),undefined)
$(error IOS_VAMM_LAYOUT 已停用；请使用自动地址需求表重新出包)
endif
IOS_LIBS   += -framework GameController -framework UniformTypeIdentifiers
# 手机自身当掌机（ios/phone_motion.m）：陀螺仪 / 加速度当六轴、Core Haptics 当震动马达
IOS_LIBS   += $(if $(filter tvos,$(S2A_APPLE_OS)),,-framework CoreMotion) -framework CoreHaptics -framework ExternalAccessory   # tvOS 没有 CoreMotion（手机当手柄那份不编）
IOS_LIBS   +=   # ExternalAccessory：GameSir G8+ MFi 有线的马达走配件协议（ios/ea_rumble.m，#462）
# 诊断包（ios/diag.m）：MetricKit 收崩溃 / 卡顿诊断
IOS_LIBS   += -framework MetricKit $(if $(filter tvos,$(S2A_APPLE_OS)),,-framework CoreTelephony)   # CoreTelephony：上传断网时认「无线数据」授权被拒（CTCellularData）
# 静音键下照样出声（ios/app.m audio_category_apply，#789）：AVAudioSession
IOS_LIBS   += -framework AVFAudio
IOS_LIBS   += -framework BackgroundTasks   # 手机出包的后台任务（ios/onphone_pack_ui.m：BGTaskScheduler / iOS 26+ BGContinuedProcessingTask）
IOS_LIBS   += -framework Security   # 手机端自签（runtime/src/selfsign.c）
# 诊断包自己写 zip（文件放根目录、文件名带 UTF-8 标记；系统「为上传而读」会多套一层文件夹、中文名按 cp437 解成乱码）：deflate 用系统 zlib
IOS_LIBS   += -lz
IOS_BUNDLE ?= local.s2arm.app
# SDK 与目标三元组按 S2A_APPLE_OS 取（顶层 Makefile：iphoneos / appletvos）
IOS_SDK     = $(shell DEVELOPER_DIR=$(DEVELOPER_DIR) xcrun --sdk $(APPLE_SDK) --show-sdk-path)
IOS_CC      = DEVELOPER_DIR=$(DEVELOPER_DIR) xcrun --sdk $(APPLE_SDK) clang -target $(APPLE_TRIPLE) -isysroot $(IOS_SDK)
IOS_APP     = $(BUILD)/ios/S2Arm.app
# Xcode 构建会写进 Info.plist 的平台键（#2838）：这里手工拼 plist，原先没有 DT*。第三方侧载工具（PlumeImpactor / AltStore 等）按 DTPlatformName 申请
#   哪个平台的描述文件，缺了一律当 iOS 包，Apple TV 装时验签报 0xe8008015。值取本次编译用的 SDK（iphoneos / appletvos 与其版本、构建号）
APPLE_SDK_VER   = $(shell DEVELOPER_DIR=$(DEVELOPER_DIR) xcrun --sdk $(APPLE_SDK) --show-sdk-version)
APPLE_SDK_BUILD = $(shell DEVELOPER_DIR=$(DEVELOPER_DIR) xcrun --sdk $(APPLE_SDK) --show-sdk-build-version)
NS2_CODECS := $(sort $(wildcard runtime/ns2pro/*.c))
NS2_SRCS := $(NS2_CODECS) $(sort $(wildcard runtime/ns2pro/*.m))
NS2_FRAMEWORK := $(BUILD)/ios/NS2Pro.framework
# 可复现编译（10-24 #190 统一出包新旧入口对照：同一输入出两次 NS2Pro / S2Arm 不逐字节一致）：原先 clang 一步编链，.o 落在 $TMPDIR 的随机名下，
#   调试映射（N_OSO）记着随机名和 .o 时间戳，UUID 跟着变。改成：每个源编到 $(BUILD) 下固定名的 .o（-fdebug-prefix-map 去掉源码树绝对路径）→
#   链接时 ZERO_AR_DATE=1（时间戳记 0）、-oso_prefix 去掉 $(BUILD) 绝对路径 → 两个不同目录、隔开时间各编一次逐字节一致（UUID 同）。
#   对象名也不能带 $(BUILD)（构建期生成的源在 $(BUILD) 下）：链接器按对象路径排 ObjC 选择子桩（__objc_stubs），对象名一变桩序就变（实测 808 字节差）。
IOS_BUILD_ABS = $(abspath $(BUILD))
ios_objlist = $(foreach s,$(2),$(1)/$(subst /,_,$(patsubst $(BUILD)/%,%,$(s))).o)
# 宿主每个提交只编一次（10-31 出包线，出包管线深修 ②：原先每款出包都在自己的产物根里把全部宿主源文件从头编一遍，马车8 只改宿主出包 make ios 48 秒）：
#   源码树里的源文件编进共用缓存 $(IOS_OBJ_CACHE)/<编译参数摘要>/（缺省在 $(BUILD) 下，出包 pack/ipa.sh 指到引擎树的 build/ 下、各款共用），
#   clang -MD 记依赖，.o 比源文件和它 include 的头都新就不再编；写临时名再改名（两单同时编同一个源，产物逐字节相同，谁后改名都对）。
#   编完把 .o 克隆（APFS cp -c，不占空间）到本次的对象目录再链接：对象路径与原先一致，链接产物逐字节不变（上面「可复现编译」）。
#   $(BUILD) 下生成的源照旧每次在本次对象目录里编。
#   ios_objs_cached <对象目录> <额外编译参数> <源…>
IOS_OBJ_CACHE ?= $(BUILD)/ios/objcache
ios_objkey = $(shell printf '%s' '$(IOS_CC) $(CFLAGS) $(1) $(CURDIR)' | shasum -a 256 | cut -c1-16)
ios_objs_cached = c=$(IOS_OBJ_CACHE)/$(call ios_objkey,$(2)); mkdir -p $(1) $$c && for s in $(3); do n=$$(echo "$$s" | sed 's|^$(BUILD)/||' | tr / _).o; \
	  case "$$s" in $(BUILD)/*) $(IOS_CC) $(CFLAGS) -fdebug-prefix-map="$(CURDIR)"=. $(2) -c "$$s" -o "$(1)/$$n" || exit 1; continue;; esac; \
	  o=$$c/$$n; fresh=; if [ -f "$$o" ] && [ -f "$$o.d" ]; then fresh=1; for d in $$(sed -e '1s/^[^:]*://' -e 's/\\$$//' "$$o.d"); do [ -e "$$d" ] && [ ! "$$d" -nt "$$o" ] || { fresh=; break; }; done; fi; \
	  [ -n "$$fresh" ] || { t=$$o.tmp.$$$$; $(IOS_CC) $(CFLAGS) -fdebug-prefix-map="$(CURDIR)"=. $(2) -MD -MF $$t.d -c "$$s" -o $$t && mv -f $$t.d $$o.d && mv -f $$t $$o || { rm -f $$t $$t.d; exit 1; }; }; \
	  rm -f "$(1)/$$n" && cp -c "$$o" "$(1)/$$n" || exit 1; done
IOS_LD_REPRO = ZERO_AR_DATE=1
# 主程序 ObjC 桩用小桩（10-25 #190 剩余差异定因：同一批 .o 原样链 6 次出两种结果，__objc_stubs 每桩差 1 字节、__stubs 差 1 字节、UUID 跟着变）：
#   静态库（libnxgal / System.Native 等）直接引用 _objc_msgSend，链接器合成的快速 objc 桩又另建一格 GOT → GOT 里有两格 _objc_msgSend，
#   多线程合成桩时随机挑一格。小桩直接跳 __stubs 里那一个 objc_msgSend 桩、不自建 GOT（只剩一格）→ 6/6 一致；主程序小约 16 KB，每次消息发送多一次跳转。
#   -Wl,-reproducible 试过无效（6 次 1:5）
IOS_LD_DET = -Wl,-objc_stubs_small
# iOS 游戏库界面（shell：上游 ShellUI / ShellControllers + 我方 S2ArmShellHost，见该目录 UPSTREAM.md；11-07 启动器线 P2 单款启动门）：
#   S2A_SHELLUI=1 才编进主程序（多款容器的库界面，ios/app.m 弱链接取 s2a_shell_library_vc / s2a_shell_set_play_handler）；缺省 0 = 壳不带、整个 make 不读该目录。
#   xcodebuild 出 4 个目标文件 + 资源包（本地化 + 字体）；Swift 运行时按 iOS 18 下限全取系统 /usr/lib/swift，不随包；资源包拷到 App 根（SwiftPM 的 Bundle.module 在主包根找）。
#   壳编号：出壳（pack/shell_build.sh）不收外部开关，按壳输入表 pack/stage_inputs/shell.tsv 有没有「入 shell」行定 S2A_SHELLUI——
#   表本身与表里的目录都进壳编号，开关和库界面源码一变壳编号必变，同一编号不会对应两种壳
S2A_SHELLUI ?= 0
ifeq ($(S2A_SHELLUI),1)
SHELLUI_DD = $(abspath $(BUILD))/ios/shellui
ifeq ($(shell uname -m),x86_64)
# Intel Mac：xcodebuild 经 SwiftPM 解析本地包会在临时出壳镜像里调 sandbox-exec，沙箱不允许（sandbox_apply: Operation not permitted）。
# 同一份 SwiftPM 包直接用 swift build --disable-sandbox 编出静态库 + 资源包；-force_load 把五个目标的符号都链进壳（app.m 只弱引用 C 入口）。
SHELLUI_SWIFT = $(SHELLUI_DD)/swift
SHELLUI_PRODUCTS = $(SHELLUI_SWIFT)/arm64-apple-ios/release
IOS_SHELLUI_LINK = -Wl,-force_load,$(SHELLUI_PRODUCTS)/libS2ArmShellHost.a \
  -L$(shell DEVELOPER_DIR=$(DEVELOPER_DIR) xcrun --sdk $(APPLE_SDK) --find swiftc | sed 's|/bin/swiftc$$||')/lib/swift/$(APPLE_SDK) -L$(IOS_SDK)/usr/lib/swift -framework SwiftUI
.PHONY: ios-shellui
ios-shellui:
	@mkdir -p $(SHELLUI_SWIFT)
	cd shell && DEVELOPER_DIR=$(DEVELOPER_DIR) swift build --disable-sandbox -Xswiftc -DS2A_UIKIT_VERSION_UNKNOWN --triple arm64-apple-ios$(IPHONEOS_DEPLOYMENT_TARGET) --sdk $(IOS_SDK) -c release --scratch-path $(SHELLUI_SWIFT) > $(SHELLUI_DD)/swift-build.log 2>&1 || { tail -30 $(SHELLUI_DD)/swift-build.log; echo "🔴 游戏库界面（S2A_SHELLUI=1）编不过，日志 $(SHELLUI_DD)/swift-build.log"; exit 1; }
else
SHELLUI_PRODUCTS = $(SHELLUI_DD)/Build/Products/Release-$(APPLE_SDK)
IOS_SHELLUI_LINK = $(addprefix $(SHELLUI_PRODUCTS)/,S2ArmShellHost.o S2ArmShellBridge.o ShellUI.o ShellControllers.o SaveSync.o) \
  -L$(shell DEVELOPER_DIR=$(DEVELOPER_DIR) xcrun --sdk $(APPLE_SDK) --find swiftc | sed 's|/bin/swiftc$$||')/lib/swift/$(APPLE_SDK) -L$(IOS_SDK)/usr/lib/swift -framework SwiftUI
.PHONY: ios-shellui
ios-shellui:
	@mkdir -p $(SHELLUI_DD)
	cd shell && DEVELOPER_DIR=$(DEVELOPER_DIR) xcodebuild -quiet -scheme S2ArmShellHost -destination 'generic/platform=$(if $(filter tvos,$(S2A_APPLE_OS)),tvOS,iOS)' -configuration Release \
	  -derivedDataPath $(SHELLUI_DD) IPHONEOS_DEPLOYMENT_TARGET=$(IPHONEOS_DEPLOYMENT_TARGET) TVOS_DEPLOYMENT_TARGET=$(TVOS_DEPLOYMENT_TARGET) build > $(SHELLUI_DD)/xcodebuild.log 2>&1 || { tail -30 $(SHELLUI_DD)/xcodebuild.log; echo "🔴 游戏库界面（S2A_SHELLUI=1）编不过，日志 $(SHELLUI_DD)/xcodebuild.log"; exit 1; }
endif
ios: ios-shellui
endif
# 主屏小组件（中号 4×2，11-16 维护者进 0.5.0）：ios/widget/S2ArmWidget.swift + 与游戏库共用的数据格式 shell/Sources/S2ArmShellHost/WidgetFeed.swift，
#   swiftc 直接编成 PlugIns/S2ArmWidget.appex（同 Xcode 的扩展编法：-application-extension、入口 _NSExtensionMain；Swift 运行时取系统 /usr/lib/swift，不随包）。
#   包名 = 主包名 + .widget：出包 / 装机改主包名时由 pack/widget_ext.py 一并改（或整个去掉：证书模式、签不上、额度满）。只在带游戏库界面的壳里编（S2A_SHELLUI=1）
IOS_WIDGET = $(IOS_APP)/PlugIns/S2ArmWidget.appex
IOS_WIDGET_SRCS = ios/widget/S2ArmWidget.swift shell/Sources/S2ArmShellHost/WidgetFeed.swift
.PHONY: ios-widget
ios-widget:
	@mkdir -p $(IOS_WIDGET) $(BUILD)/ios/widget
	DEVELOPER_DIR=$(DEVELOPER_DIR) xcrun --sdk iphoneos swiftc -target arm64-apple-ios$(IPHONEOS_DEPLOYMENT_TARGET) -sdk $(IOS_SDK) -O -wmo -parse-as-library \
	  -application-extension -module-name S2ArmWidget -module-cache-path $(abspath $(BUILD))/ios/widget/mc $(IOS_WIDGET_SRCS) \
	  -Xlinker -e -Xlinker _NSExtensionMain -Xlinker -S -o $(IOS_WIDGET)/S2ArmWidget
	@/usr/bin/plutil -create xml1 $(IOS_WIDGET)/Info.plist && for kv in CFBundleIdentifier=$(IOS_BUNDLE).widget CFBundleExecutable=S2ArmWidget CFBundleName=S2ArmWidget \
	  CFBundleDisplayName=S2Arm CFBundlePackageType=XPC! CFBundleShortVersionString=0.1 CFBundleVersion=1 MinimumOSVersion=$(IPHONEOS_DEPLOYMENT_TARGET) CFBundleDevelopmentRegion=en; do \
	  /usr/bin/plutil -insert $${kv%%=*} -string "$${kv#*=}" $(IOS_WIDGET)/Info.plist; done; \
	  /usr/bin/plutil -insert CFBundleSupportedPlatforms -xml '<array><string>iPhoneOS</string></array>' $(IOS_WIDGET)/Info.plist; \
	  /usr/bin/plutil -insert UIDeviceFamily -xml '<array><integer>1</integer><integer>2</integer></array>' $(IOS_WIDGET)/Info.plist; \
	  /usr/bin/plutil -insert NSExtension -json '{"NSExtensionPointIdentifier":"com.apple.widgetkit-extension"}' $(IOS_WIDGET)/Info.plist
.PHONY: ios ios-ns2pro ns2pro-test native-test-ns2pro native-test-touch_compat
ios-ns2pro:
	@mkdir -p $(NS2_FRAMEWORK)
	@$(call ios_objs_cached,$(BUILD)/ios/obj_ns2pro,-fobjc-arc -fvisibility=hidden -Iruntime/ns2pro/include,$(NS2_SRCS))
	$(IOS_LD_REPRO) $(IOS_CC) -fobjc-arc -dynamiclib -Wl,-oso_prefix,$(IOS_BUILD_ABS)/ \
	  -install_name @rpath/NS2Pro.framework/NS2Pro -Wl,-exported_symbol,_ns2_module_api \
	  -o $(NS2_FRAMEWORK)/NS2Pro $(call ios_objlist,$(BUILD)/ios/obj_ns2pro,$(NS2_SRCS)) -framework CoreBluetooth -framework Foundation
	@rm -rf $(BUILD)/ios/NS2Pro.dSYM; DEVELOPER_DIR=$(DEVELOPER_DIR) xcrun dsymutil --oso-prepend-path=$(IOS_BUILD_ABS) $(NS2_FRAMEWORK)/NS2Pro -o $(BUILD)/ios/NS2Pro.dSYM   # 调试符号包（不进包）：分开编链后 clang 不再自动出，按相对对象路径补
	@rm -f $(NS2_FRAMEWORK)/Info.plist.tmp
	@/usr/bin/plutil -create xml1 $(NS2_FRAMEWORK)/Info.plist.tmp && for kv in CFBundleIdentifier=dev.s2arm.NS2Pro CFBundleExecutable=NS2Pro CFBundleName=NS2Pro CFBundlePackageType=FMWK CFBundleShortVersionString=1.0 CFBundleVersion=1 MinimumOSVersion=$(APPLE_MIN); do /usr/bin/plutil -insert $${kv%%=*} -string "$${kv#*=}" $(NS2_FRAMEWORK)/Info.plist.tmp; done
	@/usr/bin/plutil -insert CFBundleSupportedPlatforms -xml '<array><string>$(APPLE_PLATFORM)</string></array>' $(NS2_FRAMEWORK)/Info.plist.tmp
	@mv -f $(NS2_FRAMEWORK)/Info.plist.tmp $(NS2_FRAMEWORK)/Info.plist
	@cp runtime/ns2pro/LICENSE $(NS2_FRAMEWORK)/LICENSE
ns2pro-test: native-test-ns2pro
# 手机出包探针（实验，pack/onphone/stage_ios.sh 出暂存、ios/onphone_probe.m 用）：S2A_ONPHONE_STAGE=<暂存目录> 时把暂存里的 Frameworks/*（两个原生库 framework、
#   CPython 框架与标准库扩展模块 framework）与 onphone/（标准库、仓库子集）原样拷进 App，主程序加 @executable_path/Frameworks 运行路径
#   （扩展模块按安装名 @rpath/Python.framework/Python 找解释器；壳原先没有运行路径，NS2Pro 按全路径加载）。不给 = 与原来一样的壳
IOS_ONPHONE_LD := $(if $(S2A_ONPHONE_STAGE),-Xlinker -rpath -Xlinker @executable_path/Frameworks)
ios: ios-ns2pro
	@[ -z "$(IOS_MODS)" ] || { echo "🔴 make ios 只出与游戏无关的壳（11-04 全外置）：不再收 IOS_MODS；按款组装用 pack/ship_ext.py build"; exit 1; }
	@rm -rf $(IOS_APP) && mkdir -p $(IOS_APP) $(BUILD)/ios
	@mkdir -p $(IOS_APP)/Frameworks && cp -R $(NS2_FRAMEWORK) $(IOS_APP)/Frameworks/
	@[ -z "$(S2A_ONPHONE_STAGE)" ] || { cp -R $(S2A_ONPHONE_STAGE)/Frameworks/. $(IOS_APP)/Frameworks/ && cp -R $(S2A_ONPHONE_STAGE)/onphone $(IOS_APP)/onphone; } || { echo "🔴 手机出包探针暂存拷不进 App（$(S2A_ONPHONE_STAGE)）"; exit 1; }
	@cp -R ios/Settings.bundle $(IOS_APP)/Settings.bundle
	@cp -R ios/l10n/*.lproj $(IOS_APP)/   # 宿主界面字符串表（ios/s2a_l10n.h S2AL）：<语言>.lproj/S2ArmHost.strings 放主 bundle；同目录 InfoPlist.strings 是权限说明的译文（#316）
	@for l in zh-Hans zh-Hant en ja es fr; do python3 launchers/shared/experience_strings.py --lang $$l > $(BUILD)/ios/error_$$l.strings || { echo "🔴 装机 / 导入失败文案生成失败（launchers/shared/experience_strings.py --lang $$l）"; exit 1; }; cat $(BUILD)/ios/error_$$l.strings >> $(IOS_APP)/$$l.lproj/S2ArmHost.strings; done   # 失败按码说人话（app.m install_error_text）：码表单一来源 experience.v1.json，生成的键只进包、不进仓库表
	@$(call ios_objs_cached,$(BUILD)/ios/obj_app,-fobjc-arc $(NATIVE_INC) -Iruntime/src -Iruntime/ns2pro/include,$(IOS_SRCS))
	$(IOS_LD_REPRO) $(IOS_CC) -fobjc-arc $(IOS_LD_DET) -Wl,-oso_prefix,$(IOS_BUILD_ABS)/ -o $(IOS_APP)/S2Arm $(call ios_objlist,$(BUILD)/ios/obj_app,$(IOS_SRCS)) $(IOS_LIBS) \
	  -framework UIKit -framework Foundation -framework CoreGraphics $(IOS_SHELLUI_LINK) $(call S2A_WEAK_U,ios) $(IOS_ONPHONE_LD) -Wl,-S
	@rm -rf $(BUILD)/ios/S2Arm.dSYM $(IOS_APP)/S2Arm.dSYM   # 主程序链接带 -Wl,-S（不留调试映射），没有调试符号包可出；函数符号表照留，atos / 宿主 dladdr 照常符号化
	@[ "$(S2A_SHELLUI)" != 1 ] || cp -R $(SHELLUI_PRODUCTS)/S2ArmShellUI_ShellUI.bundle $(IOS_APP)/   # 游戏库界面资源包（本地化 + 字体）
	@[ "$(S2A_SHELLUI)" != 1 ] || python3 pack/feature_bundle.py docs/site $(IOS_APP)/Feature   # 新功能介绍（iPhone 两页，和电脑共用 docs/site/feature.json 与图）
# CADisableMinimumFrameDurationOnPhone（11-13）：iPhone 默认把显示链压在 60 Hz；社区帧率补丁目标高于 60 时出图链要 60–120 Hz（runtime/src/cpatch.c fps_link），
#   没这一项系统不给。实际帧率仍由出图链按请求定（缺省 60），别的款不受影响
	@/usr/bin/plutil -create xml1 $(IOS_APP)/Info.plist && for kv in CFBundleIdentifier=$(IOS_BUNDLE) CFBundleExecutable=S2Arm CFBundleName=S2Arm CFBundlePackageType=APPL \
	  CFBundleShortVersionString=0.1 CFBundleVersion=1 MinimumOSVersion=$(APPLE_MIN) UILaunchStoryboardName=; do /usr/bin/plutil -insert $${kv%%=*} -string "$${kv#*=}" $(IOS_APP)/Info.plist; done; \
	  /usr/bin/plutil -insert UIRequiredDeviceCapabilities -xml '<array><string>arm64</string></array>' $(IOS_APP)/Info.plist; \
	  /usr/bin/plutil -insert CFBundleDisplayName -string "$(IOS_DISPLAY)" $(IOS_APP)/Info.plist; \
	  /usr/bin/plutil -insert S2ACommit -string "$(or $(S2A_COMMIT),$$(git rev-parse HEAD 2> /dev/null || echo unknown))" $(IOS_APP)/Info.plist; \
	  /usr/bin/plutil -insert CFBundleSupportedPlatforms -xml '<array><string>$(APPLE_PLATFORM)</string></array>' $(IOS_APP)/Info.plist; \
	  /usr/bin/plutil -insert UIDeviceFamily -xml '$(APPLE_DEVICE_FAMILY)' $(IOS_APP)/Info.plist; \
	  v='$(APPLE_SDK_VER)'; b='$(APPLE_SDK_BUILD)'; [ -n "$$v" ] && [ -n "$$b" ] || { echo "🔴 读不出 $(APPLE_SDK) SDK 版本 / 构建号，Info.plist 写不了 DTPlatformName 等平台键（#2838）"; exit 1; }; \
	  for kv in DTPlatformName=$(APPLE_SDK) DTSDKName=$(APPLE_SDK)$$v DTPlatformVersion=$$v DTSDKBuild=$$b; do /usr/bin/plutil -insert $${kv%%=*} -string "$${kv#*=}" $(IOS_APP)/Info.plist; done; \
	  if [ $(S2A_APPLE_OS) = ios ]; then \
	  /usr/bin/plutil -insert UIFileSharingEnabled -bool YES $(IOS_APP)/Info.plist; \
	  /usr/bin/plutil -insert LSSupportsOpeningDocumentsInPlace -bool YES $(IOS_APP)/Info.plist; \
	  /usr/bin/plutil -insert UTExportedTypeDeclarations -json '[{"UTTypeIdentifier":"com.s2arm.game","UTTypeDescription":"S2Arm game package","UTTypeConformsTo":["public.data"],"UTTypeTagSpecification":{"public.filename-extension":["s2arm"]}}]' $(IOS_APP)/Info.plist; \
	  /usr/bin/plutil -insert CFBundleDocumentTypes -json '[{"CFBundleTypeName":"S2Arm game package","CFBundleTypeRole":"Viewer","LSHandlerRank":"Owner","LSItemContentTypes":["com.s2arm.game"]}]' $(IOS_APP)/Info.plist; \
	  /usr/bin/plutil -insert CADisableMinimumFrameDurationOnPhone -bool YES $(IOS_APP)/Info.plist; \
	  /usr/bin/plutil -insert UIApplicationShortcutItems -json "$$(cat ios/shortcuts.json)" $(IOS_APP)/Info.plist; \
	  fi; \
	  /usr/bin/plutil -insert CFBundleLocalizations -json '["en","en-GB","zh-Hans","zh-Hant","ja","ko","fr","fr-CA","de","it","es","es-419","pt","pt-BR","nl","ru","pl","th","sv"]' $(IOS_APP)/Info.plist; \
	  /usr/bin/plutil -insert CFBundleDevelopmentRegion -string en $(IOS_APP)/Info.plist; \
	  if [ $(S2A_APPLE_OS) = ios ]; then \
	  for k in UISupportedInterfaceOrientations UISupportedInterfaceOrientations~ipad; do /usr/bin/plutil -insert $$k -xml '<array><string>UIInterfaceOrientationLandscapeRight</string><string>UIInterfaceOrientationLandscapeLeft</string><string>UIInterfaceOrientationPortrait</string><string>UIInterfaceOrientationPortraitUpsideDown</string></array>' $(IOS_APP)/Info.plist; done; \
	  /usr/bin/plutil -insert UIRequiresFullScreen -bool YES $(IOS_APP)/Info.plist; /usr/bin/plutil -insert UIStatusBarHidden -bool YES $(IOS_APP)/Info.plist; \
	  fi   # 方向四个都声明（竖屏倒置：Duo 镜头一侧朝下握也能竖屏分屏，#1364 应用层放开全部方向，但系统按 Info.plist 取交集，原先没写倒置就转不过去）；全屏、无状态栏；以上文件共享 / 屏幕方向 / 主屏快捷项 / 高刷键只有 iPhone 有（Apple TV 不写，11-15）
	@[ $(S2A_APPLE_OS) != tvos ] || /usr/bin/plutil -insert UIUserInterfaceStyle -string Dark $(IOS_APP)/Info.plist   # 电视：深色界面（同电视系统缺省）
	@[ $(S2A_APPLE_OS) != tvos ] || { /usr/bin/plutil -insert GCSupportedGameControllers -json '[{"ProfileName":"ExtendedGamepad"},{"ProfileName":"MicroGamepad"}]' $(IOS_APP)/Info.plist && \
	  /usr/bin/plutil -insert GCSupportsControllerUserInteraction -bool YES $(IOS_APP)/Info.plist; }   # 电视：苹果要求用游戏手柄的 tvOS App 声明支持的手柄类型（#2381 PS4 手柄、#1758 D-52EA 盖世小鸡 Switch 模式：启动器界面能用、游戏内一次按键都没收到）
	@/usr/bin/plutil -insert LSSupportsGameMode -bool YES $(IOS_APP)/Info.plist   # 声明支持系统游戏模式（10-20 维护者二分：动森整机 5.88 → 3.37 W、30 帧不变，性能核 3.9 → 2.2 GHz；旧 S2A 包有此键、S2Arm 漏了）
	@/usr/bin/plutil -insert LSApplicationCategoryType -string public.app-category.games $(IOS_APP)/Info.plist   # 系统靠类别认出是游戏才进游戏模式（11-01 调研：LSSupportsGameMode 之外还要类别键）
	@/usr/bin/plutil -insert GCSupportsGameMode -bool YES $(IOS_APP)/Info.plist   # 部署目标 iOS 18.0 < 18.6：LSSupportsGameMode 18.6 起才认，18.0–18.5 靠旧键
	@/usr/bin/plutil -insert NSLocalNetworkUsageDescription -string "Local multiplayer: find other devices on the same Wi-Fi and join the same room." $(IOS_APP)/Info.plist; /usr/bin/plutil -insert NSBonjourServices -json '["_s2arm-ldn._tcp"]' $(IOS_APP)/Info.plist   # ldn_lan.m；主值英文（开发区域 en），中文在 ios/l10n/zh-Hans.lproj/InfoPlist.strings（#316，上面 cp -R 一并拷进包）
	@[ $(S2A_APPLE_OS) != ios ] || /usr/bin/plutil -insert UISupportedExternalAccessoryProtocols -json '["com.xiaoji.M2boot"]' $(IOS_APP)/Info.plist   # 配件协议白名单：没声明就开不了 EASession（ios/ea_rumble.h，#462）
	@/usr/bin/plutil -insert NSBluetoothAlwaysUsageDescription -string "Connect a Switch 2 Pro Controller when enabled in Settings." $(IOS_APP)/Info.plist
	@[ $(S2A_APPLE_OS) != ios ] || /usr/bin/plutil -insert BGTaskSchedulerPermittedIdentifiers -json '["$(IOS_BUNDLE).onphonepack.*"]' $(IOS_APP)/Info.plist   # 手机出包的「继续处理」后台任务（iOS 26+ BGContinuedProcessingTask，ios/onphone_pack_ui.m）：名字要以包名开头、通配结尾；包名被改（装机工具改包名）时注册不上，只剩 beginBackgroundTask
	@/usr/bin/plutil -insert NSMicrophoneUsageDescription -string "Lets games that use the microphone (such as humming or blowing into it) hear you." $(IOS_APP)/Info.plist   # 游戏开输入流时收音（#2151，C# AppleHardwareDeviceSessionInput）；没有这键首次收音即被系统杀掉。译文在 ios/l10n/*.lproj/InfoPlist.strings
	@/usr/bin/plutil -insert UIApplicationSceneManifest -json '{"UIApplicationSupportsMultipleScenes":false,"UISceneConfigurations":{"UIWindowSceneSessionRoleApplication":[{"UISceneConfigurationName":"Default","UISceneDelegateClassName":"S2ASceneDelegate"}]}}' $(IOS_APP)/Info.plist   # iOS 27 场景生命周期（27.1 SDK 强制 UIScene adoption，否则启动即崩）：指向 app.m 的 S2ASceneDelegate
	@[ "$(S2A_SHELLUI)" != 1 ] || /usr/bin/plutil -insert CFBundleURLTypes -json '[{"CFBundleURLName":"s2arm","CFBundleURLSchemes":["s2arm"]}]' $(IOS_APP)/Info.plist   # 主屏小组件点封面：s2arm://play/<游戏号>（app.m 场景代理交给游戏库「开始」）
	@[ "$(S2A_SHELLUI)" != 1 ] || /usr/bin/plutil -insert LSApplicationQueriesSchemes -json '["sidestore"]' $(IOS_APP)/Info.plist   # 「获取签名证书」按这台手机装没装 SideStore 选路（ios/cert_import.m canOpenURL；不声明一律答没装）
	@[ "$(S2A_SHELLUI)" != 1 ] || [ $(S2A_APPLE_OS) = tvos ] || $(MAKE) --no-print-directory ios-widget   # 主屏小组件只给 iPhone / iPad（tvOS 没有第三方主屏小组件；按 iOS 三元组编、tvOS SDK 下编不过）
	@echo "iOS App：$(IOS_APP)（$$(du -sh $(IOS_APP) | cut -f1)，包名 $(IOS_BUNDLE)，未签名）"

# NVN 查询测试共用完整生产 bootstrap / swnvn / NVN 跳板；保留签名检查，不提供测试替身。
# 只需原生宿主、直连库和真实宽屏核心，不构建服务层 / Ryujinx / 通用渲染器。
# 宿主目前一步编链，测试把同一份生产源码缓存成对象，排除提供 main 的 host_main.c。
# 工具链继续用 S2A_DEVELOPER_DIR；NativeAOT 的本机依赖搜索沿用 LIBRARY_PATH。
ifeq ($(S2A_UNAME),Darwin)
NVN_TEST_DIR := $(BUILD)/tests/nvn
# 包含了生产 nvn_mtl.m 的单测目标都依赖这一组（11-05 nvn_rec_cover 时红时绿：目标只写 nvn_mtl.m，改了它包含的 .inc / .h 时增量构建不重编，
#   红绿取决于旧对象是哪一版；列车 gate-host 复用检出，批与批之间就这样漂）
NVN_MTL_DEPS := graphics/nvn/gfx/nvn/nvn_mtl.m $(wildcard graphics/nvn/gfx/nvn/*.inc graphics/nvn/gfx/nvn/*.h graphics/nvn/*.inc graphics/nvn/host/*.h)
NVN_TEST_HOST_SRCS := $(filter-out runtime/src/host_main.c,$(NATIVE_SRCS)) $(APPLE_PLAT_SRCS) graphics/track/track.c graphics/track/glue.c
NVN_TEST_HOST_OBJS := $(addprefix $(NVN_TEST_DIR)/host/,$(addsuffix .o,$(NVN_TEST_HOST_SRCS)))
NVN_TEST_LIB := $(NVN_TEST_DIR)/nvn/mac/libnvn.a
NVN_TEST_WIDEN := $(NVN_TEST_DIR)/widen/S2Arm.Gfx.Widen.dylib
# nvn_mtl.m 只编一次、各单测共用（见下方 nvn_mtl_view 一段）
NVN_MTL_VIEW_DIR := $(NVN_TEST_DIR)/mtl
NVN_MTL_VIEW_LIB := $(NVN_MTL_VIEW_DIR)/libnvn_mtl_view.a
# 宽屏核心 dylib 的 dotnet：不经 tools/gate.sh 的 dotnet 垫片直接 make native-test-*（脚本 / 门禁外的本机跑法）时 dotnet 常不在 PATH——
#   按仓库惯例解析 ${DOTNET:-~/.dotnet/dotnet}（tools/gate.sh：各步大多按这个口径调，少数直接调 dotnet；直跑 make 就归到这里）。
#   PATH 上有 dotnet（垫片或系统装）时行为不变
DOTNET_CMD := $(or $(DOTNET),$(shell command -v dotnet 2>/dev/null),$(HOME)/.dotnet/dotnet)
# Tests that include nvn_mtl.m use the same generated AA headers as their
# production library prerequisite, including when BUILD selects another tree.
$(BUILD)/tests/t_nvn_%: CFLAGS += -I$(abspath $(NVN_TEST_DIR)/nvn/gen) -I$(NVN_MTL_VIEW_DIR) -iquote . -fno-common
# nvn_mtl.m 只编一次、各单测共用（tools/nvn_mtl_view.py 头注释）：单测 #include "nvn_mtl_view.h"（声明视图）并在链接行
#   $(NVN_TEST_LIB) 前面放 $(NVN_MTL_VIEW_LIB)（共用对象）。原先每个单测各自 #include 整个 nvn_mtl.m，改一行它一百多个单测全部冷编；
#   现在只改函数体 / 注释时视图逐字不变，单测编译命中缓存，只重编共用对象一次、各单测重链。
#   仍整份 #include 的：包含前自定义宏改 nvn_mtl.m 行为的、编译行带 -D 改它的、要 ASan 连 nvn_mtl.m 一起插桩的（各自一份编译才对）
$(NVN_MTL_VIEW_DIR)/nvn_mtl_view.stamp: tools/nvn_mtl_view.py $(NVN_MTL_DEPS)
	python3 tools/nvn_mtl_view.py graphics/nvn/gfx/nvn/nvn_mtl.m $(NVN_MTL_VIEW_DIR) && touch $@
-include $(NVN_MTL_VIEW_DIR)/nvn_mtl_view.d
$(NVN_MTL_VIEW_DIR)/nvn_mtl_view.h $(NVN_MTL_VIEW_DIR)/nvn_mtl_shared.m $(NVN_MTL_VIEW_DIR)/nvn_mtl_shared.inc: $(NVN_MTL_VIEW_DIR)/nvn_mtl_view.stamp ;
# 编译选项同单测编 nvn_mtl.m 时（各分片的编译行 + 上面 t_nvn_% 的 -I）；-fno-common：文件级 static 改成外部符号后跟别处全局符号同名时报重复，不静默合并
$(NVN_MTL_VIEW_DIR)/nvn_mtl_shared.o: $(NVN_MTL_VIEW_DIR)/nvn_mtl_shared.m $(NVN_MTL_VIEW_DIR)/nvn_mtl_shared.inc $(NVN_TEST_LIB)
	$(CC) $(CFLAGS) -I$(abspath $(NVN_TEST_DIR)/nvn/gen) -iquote . -fno-common -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include -c $< -o $@
$(NVN_MTL_VIEW_LIB): $(NVN_MTL_VIEW_DIR)/nvn_mtl_shared.o
	rm -f $@ && ar rcs $@ $<
# NVN 单测不链原生层 / 渲染器：libnvn 里弱引用的宿主符号在链接行一律放行（新单测照用这个变量，别逐行抄标志——10-25 t_nvn_a / t_nvn_event 两次漏 _s2a_autoplay_on 链接失败）
# Switch 2 视频解码接管（graphics/nvn/gfx/nvn/nvn2_codec.c，在 libnvn.a 里）用 VideoToolbox / CoreMedia / CoreVideo：系统框架，在 nvn2_codec.c 里登记「// 系统库[nvntest]：…」，NVN 单测链 libnvn.a 时由 S2A_WEAK_U 一起带上（同 graphics/build.mk HOST_LIBS）
# 链宿主目标文件（NVN_TEST_HOST_OBJS）必带的系统框架：手机端自签（runtime/src/selfsign.c）要 Security 与 CoreFoundation（宿主本体的 HOST_LIBS 经 Foundation 转出 CoreFoundation，
#   不带 Foundation 的单测也要链）；快照存档（runtime/src/snapshot.c）压缩内存块要 libcompression。没带上时这些单测全部链接失败
#   （_SecPKCS12Import / _CFArrayGetCount / _compression_encode_buffer 等未定义）。宿主对象再加系统依赖就加在这里
NVN_TEST_HOST_LIBS := -framework Security -framework CoreFoundation -lcompression
NVN_TEST_WEAK := $(call S2A_WEAK_U,nvntest) $(NVN_TEST_HOST_LIBS)   # 系统框架 / 库在用到它的源文件里登记「// 系统库[nvntest]：…」，S2A_WEAK_U 一起带出
$(NVN_TEST_DIR)/host/%.o: % runtime/src/native.h $(wildcard runtime/include/*.h) platform/plat.h platform/plat_asm.h graphics/track/s2a_track.h $(BUILD)/.host_cfg
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(NATIVE_INC) -c $< -o $@
$(NVN_TEST_LIB): $(if $(NVN_TEST_PREBUILT),,FORCE)
	$(MAKE) -C graphics/nvn mac OUT=$(abspath $(NVN_TEST_DIR)/nvn)
$(NVN_TEST_WIDEN): $(if $(NVN_TEST_PREBUILT),,FORCE)
	DOTNET="$(DOTNET_CMD)" bash graphics/widen/publish_native.sh $(abspath $(NVN_TEST_DIR)/widen-artifacts) $(abspath $(NVN_TEST_DIR)/widen)
# runtime/gate.sh 并行跑组前先建一次 NVN 组共用的前置（10-28 门禁提速）；之后各组带 NVN_TEST_PREBUILT=1，上面两个 FORCE 不再生效、不会多组同时重写同一个库
.PHONY: native-test-prereq
native-test-prereq: $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) $(NVN_MTL_VIEW_LIB)
endif

# B组复用A组真实生产对象/libnvn/Widen；只单独编译查询用例和最终可执行文件。

# E 组（延迟纹理绑定保留描述符池偏移，#315）：复用共享的生产对象 / libnvn / 宽屏核心

# 单测分片（10-26 根治同一处追加互撞：refl-nb / cps-fail / pair-guard 都要往这里加一行）：每个有自己构建规则的单测一个 runtime/tests/mk/<名>.mk，
#   分片里先 NATIVE_TEST_OWN += <名>（不走下面的通用规则）、再写规则和 TEST_TARGETS += native-test-<名>；平台限定的规则在分片里自带 ifeq。
#   放在末尾收：分片里要用上面的 TEST_VAGUARD / NVN_TEST_* / NS2_CODECS 等变量
NATIVE_TEST_OWN :=
include $(sort $(wildcard runtime/tests/mk/*.mk))
# 其余 runtime/tests/t_<名>.c 走通用规则：只链 runtime/src/<名>.c
$(foreach t,$(filter-out $(NATIVE_TEST_OWN),$(NATIVE_TEST_NAMES)),$(eval $(call NATIVE_TEST_RULE,$(t))))
TEST_TARGETS += $(addprefix native-test-,$(filter-out $(NATIVE_TEST_OWN),$(NATIVE_TEST_NAMES)))
