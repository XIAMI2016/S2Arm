# native-test-nvn_wdfragc: build rule for this unit test
NATIVE_TEST_OWN += nvn_wdfragc
ifeq ($(S2A_UNAME),Darwin)
$(BUILD)/tests/t_nvn_wdfragc: graphics/nvn/tests/t_nvn_wdfragc.m $(NVN_MTL_DEPS) graphics/nvn/widen_glue.inc graphics/nvn/widen_fallback.inc $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_wdfragc.m $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_wdfragc
native-test-nvn_wdfragc: $(BUILD)/tests/t_nvn_wdfragc
	$(BUILD)/tests/t_nvn_wdfragc
TEST_TARGETS += native-test-nvn_wdfragc
endif
