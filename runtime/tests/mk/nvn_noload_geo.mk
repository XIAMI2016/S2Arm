# native-test-nvn_noload_geo：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_noload_geo
ifeq ($(S2A_UNAME),Darwin)
# 颜色附件免加载的前瞻遇到几何连段 / 过了计数的几何多绘制（金刚 11-07）
$(BUILD)/tests/t_nvn_noload_geo: graphics/nvn/tests/t_nvn_noload_geo.m $(NVN_MTL_DEPS) $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_noload_geo.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_noload_geo
native-test-nvn_noload_geo: $(BUILD)/tests/t_nvn_noload_geo
	$(BUILD)/tests/t_nvn_noload_geo
TEST_TARGETS += native-test-nvn_noload_geo
endif
