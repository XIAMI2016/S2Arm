# native-test-nvn_wdreaspect：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_wdreaspect
ifeq ($(S2A_UNAME),Darwin)
# 直连宽屏运行中换屏：渲染目标 / 拷贝目的按新请求精确适配、可缩（D-Z5RG #3241 / #2953 ② 转屏后 3D 花屏、转回不恢复）；竖屏 → 横屏 → 竖屏 → 16:9 逐步核存储尺寸与拷贝内容
$(BUILD)/tests/t_nvn_wdreaspect: graphics/nvn/tests/t_nvn_wdreaspect.m $(NVN_MTL_DEPS) graphics/nvn/widen_glue.inc graphics/nvn/widen_fallback.inc $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_wdreaspect.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_wdreaspect
native-test-nvn_wdreaspect: $(BUILD)/tests/t_nvn_wdreaspect
	$(BUILD)/tests/t_nvn_wdreaspect
TEST_TARGETS += native-test-nvn_wdreaspect
endif
