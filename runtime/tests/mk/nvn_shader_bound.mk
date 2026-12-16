# native-test-nvn_shader_bound：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_shader_bound
ifeq ($(S2A_UNAME),Darwin)
# 提交线程解析程序时着色器加载有上限：卡住的构建不拖住这一帧（12-08 iPhone 实机冷缓存空库局第 303 帧一笔等约 30 s）
$(BUILD)/tests/t_nvn_shader_bound: graphics/nvn/tests/t_nvn_shader_bound.m $(NVN_MTL_DEPS) $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_shader_bound.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_shader_bound
native-test-nvn_shader_bound: $(BUILD)/tests/t_nvn_shader_bound
	$(BUILD)/tests/t_nvn_shader_bound
TEST_TARGETS += native-test-nvn_shader_bound
endif
