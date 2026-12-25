# native-test-nvn_wdpreblit: build rule for this unit test (runtime/build.mk collects runtime/tests/mk/*.mk)
NATIVE_TEST_OWN += nvn_wdpreblit
ifeq ($(S2A_UNAME),Darwin)
# Direct widen: once-per-frame seed of a widened snapshot target compares canvases and reads the source at the same canvas position (12-23 Frostpunk Duo day-16 top HUD black band, internal resolution 1.5)
$(BUILD)/tests/t_nvn_wdpreblit: graphics/nvn/tests/t_nvn_wdpreblit.m $(NVN_MTL_DEPS) graphics/nvn/widen_glue.inc graphics/nvn/widen_fallback.inc $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_wdpreblit.m $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_wdpreblit
native-test-nvn_wdpreblit: $(BUILD)/tests/t_nvn_wdpreblit
	$(BUILD)/tests/t_nvn_wdpreblit
TEST_TARGETS += native-test-nvn_wdpreblit
endif
