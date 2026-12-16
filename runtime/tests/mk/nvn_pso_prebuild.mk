# native-test-nvn_pso_prebuild：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_pso_prebuild
ifeq ($(S2A_UNAME),Darwin)
# 出包末尾预建开局管线：身份同开局、两种深度模式都进归档、之后的起局全命中、同进程不重复起预热
$(BUILD)/tests/t_nvn_pso_prebuild: graphics/nvn/tests/t_nvn_pso_prebuild.m $(NVN_MTL_DEPS) $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_pso_prebuild.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_pso_prebuild
native-test-nvn_pso_prebuild: $(BUILD)/tests/t_nvn_pso_prebuild
	$(BUILD)/tests/t_nvn_pso_prebuild
TEST_TARGETS += native-test-nvn_pso_prebuild
endif
