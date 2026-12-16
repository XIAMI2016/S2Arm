# native-test-nvn_fsk_occl：跳过的绘制（卡死阀 / 诊断）落在遮挡查询计数中时按可见报；生产 skip_safe / zskip_vis_dead 直接调，回放游标指向手写命令
NATIVE_TEST_OWN += nvn_fsk_occl
ifeq ($(S2A_UNAME),Darwin)
$(BUILD)/tests/t_nvn_fsk_occl: graphics/nvn/tests/t_nvn_fsk_occl.m $(NVN_MTL_DEPS) graphics/nvn/gfx/nvn/nvn_session.inc $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_fsk_occl.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_fsk_occl
native-test-nvn_fsk_occl: $(BUILD)/tests/t_nvn_fsk_occl
	$(BUILD)/tests/t_nvn_fsk_occl
TEST_TARGETS += native-test-nvn_fsk_occl
endif
