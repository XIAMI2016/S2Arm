# native-test-nvn_helper_cbcopy：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_helper_cbcopy
ifeq ($(S2A_UNAME),Darwin)
# 自带编码器的绘制绑定时要 GPU 拷的常量缓冲先拷（0.6.11「绘制发到计算编码器」崩溃）；编码线程关 / 开由单测自己起子进程
NVN_HELPER_CB_LIB := $(BUILD)/tests/helper_cbcopy
$(NVN_HELPER_CB_LIB)/4444444444444444_b_t1.metallib: graphics/nvn/tests/t_nvn_tess_dom_t1.metal
	@mkdir -p $(dir $@)
	xcrun -sdk macosx metal $< -o $@
$(BUILD)/tests/t_nvn_helper_cbcopy: graphics/nvn/tests/t_nvn_helper_cbcopy.m $(NVN_MTL_DEPS) $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_helper_cbcopy.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_helper_cbcopy
native-test-nvn_helper_cbcopy: $(BUILD)/tests/t_nvn_helper_cbcopy $(NVN_HELPER_CB_LIB)/4444444444444444_b_t1.metallib
	T_TESS_DOM_LIB=$(abspath $(NVN_HELPER_CB_LIB)) $(BUILD)/tests/t_nvn_helper_cbcopy
TEST_TARGETS += native-test-nvn_helper_cbcopy
endif
