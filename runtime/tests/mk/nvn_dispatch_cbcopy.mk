# native-test-nvn_dispatch_cbcopy：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_dispatch_cbcopy
ifeq ($(S2A_UNAME),Darwin)
# 计算派发绑定时 GPU 拷贝的常量缓冲：Metal 4 共用编码器里派发要排在拷贝之后（#2347）；Metal 4 / 3 两路
$(BUILD)/tests/t_nvn_dispatch_cbcopy: graphics/nvn/tests/t_nvn_dispatch_cbcopy.m $(NVN_MTL_DEPS) $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_dispatch_cbcopy.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_dispatch_cbcopy
native-test-nvn_dispatch_cbcopy: $(BUILD)/tests/t_nvn_dispatch_cbcopy
	$(BUILD)/tests/t_nvn_dispatch_cbcopy
TEST_TARGETS += native-test-nvn_dispatch_cbcopy
endif
