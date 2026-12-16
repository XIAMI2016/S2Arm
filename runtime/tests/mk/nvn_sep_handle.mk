# native-test-nvn_sep_handle：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_sep_handle
ifeq ($(S2A_UNAME),Darwin)
# 分离贴图 / 采样器句柄两半合成（文明6 11-06）
$(BUILD)/tests/t_nvn_sep_handle: graphics/nvn/tests/t_nvn_sep_handle.m $(NVN_MTL_DEPS) graphics/nvn/gfx/nvn/nvn_refl.m graphics/nvn/gfx/nvn/nvn_refl.h $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_sep_handle.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_sep_handle
native-test-nvn_sep_handle: $(BUILD)/tests/t_nvn_sep_handle
	$(BUILD)/tests/t_nvn_sep_handle
TEST_TARGETS += native-test-nvn_sep_handle
endif
