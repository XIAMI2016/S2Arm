# native-test-nvn_bundle_fill：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_bundle_fill
ifeq ($(S2A_UNAME),Darwin)
# 本机补随包计算管线：随包没有本机系统大版本那一份时首帧后补进本机归档、下一局首遇命中；随包有就不补
$(BUILD)/tests/t_nvn_bundle_fill: graphics/nvn/tests/t_nvn_bundle_fill.m $(NVN_MTL_DEPS) $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_bundle_fill.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_bundle_fill
native-test-nvn_bundle_fill: $(BUILD)/tests/t_nvn_bundle_fill
	$(BUILD)/tests/t_nvn_bundle_fill
TEST_TARGETS += native-test-nvn_bundle_fill
endif
