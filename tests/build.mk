# 测试出包线（tests/）构建片段，顶层 Makefile 自动包含。
# 二级目录的片段在这里转包含（顶层只包含一级目录的 */build.mk）。
-include tests/visual/build.mk
.PHONY: services-build-ios-test
services-build-ios-test:
	bash tests/services_build_ios_test.sh
TEST_TARGETS += services-build-ios-test
# 解码软兜底自动探测（缺省 auto）：S2A_DAV1D（tools/av1hw.sh：VideoToolbox 建得出 AV1 会话 = 有硬解，dav1d / meson / ninja 整条不进）
#   与 S2A_VPX（tools/vp9hw.sh：建得出 VP9 会话 = 可走系统，libvpx 换全失败空垫片）两个开关的接缝单测
.PHONY: codec-autodetect-test
codec-autodetect-test:
	bash tests/codec_autodetect_test.sh
TEST_TARGETS += codec-autodetect-test
# 顶层 CFLAGS 次序（12-12）：override 的路径修正须在 */build.mk 之后，否则 Mac 片段的 -fobjc-arc / -DS2A_MAC_FRONTEND=1 被吃掉
.PHONY: mac-cflags-order-test
mac-cflags-order-test:
	bash tests/mac_cflags_order_test.sh
TEST_TARGETS += mac-cflags-order-test
.PHONY: ios-layer-test
ios-layer-test:
	bash tests/ios_layer_test.sh
TEST_TARGETS += ios-layer-test
# #723 P1：着色器取码失败负缓存（ryujinx 树内的纯逻辑类，单文件编译、不起游戏；失效三条件 / 上限淘汰 / 第二次派发不调解码器）
.PHONY: shader-fault-cache-test
shader-fault-cache-test:
	bash tests/shader_fault_cache_test.sh
TEST_TARGETS += shader-fault-cache-test
# 通用自动玩家（tests/autoplay）：S2A_CS=1 保持宿主与 App 的原有接入；IOS_AUTOPLAY=1 可仅为 iOS 构建加入测试玩家，不触发 Mac C# 库。
# 要渲染器的 s2a_ap_draws / nxgal_screenshot（gfx）与原生层的 s2a_ap_frames / shutdown / log；s2a_ap_audio_mark（声音层）弱引用，没登记时 MARK 处报红。
# iOS 运行时仍需显式设置 S2A_AUTOPLAY=1，正常点开 App 不自动按键。
ifneq ($(filter 1,$(S2A_CS) $(IOS_AUTOPLAY)),)
AP_LIBS := -framework CoreGraphics -framework ImageIO $(call S2A_WEAK_U,autoplay)   # 放行参数按 tests/autoplay/autoplay.c 的「弱链接[autoplay]」登记生成
HOST_SRCS += tests/autoplay/autoplay.c
HOST_LIBS += $(AP_LIBS)
IOS_LIBS  += $(AP_LIBS)
endif

.PHONY: android-texture-fact-lookup-test
android-texture-fact-lookup-test:
	bash tests/android_texture_fact_lookup_test.sh
TEST_TARGETS += android-texture-fact-lookup-test

.PHONY: android-fill-facts-test
android-fill-facts-test:
	python3 android/tests/nvk_shader_pool_test.py --fill-facts
TEST_TARGETS += android-fill-facts-test

.PHONY: android-libpack-shard-map-test
android-libpack-shard-map-test:
	python3 android/tests/libpack_shard_map_test.py
TEST_TARGETS += android-libpack-shard-map-test

.PHONY: android-spirv-binding-index-test
android-spirv-binding-index-test:
	python3 android/tests/nvk_shader_pool_test.py --binding-index
TEST_TARGETS += android-spirv-binding-index-test
