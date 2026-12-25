# native-test-nvn_wdrevert: build rule for this unit test (runtime/build.mk collects runtime/tests/mk/*.mk)
NATIVE_TEST_OWN += nvn_wdrevert
ifeq ($(S2A_UNAME),Darwin)
# Direct widen: a mid-game revert to 16:9 shrinks taller storages back to the game size (centre region) and clears the 16:9 sampling remap flag (12-06 title 01007960049A0000 Duo cutscene 90-row bands)
$(BUILD)/tests/t_nvn_wdrevert: graphics/nvn/tests/t_nvn_wdrevert.m $(NVN_MTL_DEPS) graphics/nvn/widen_glue.inc graphics/nvn/widen_fallback.inc $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_wdrevert.m $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_wdrevert
native-test-nvn_wdrevert: $(BUILD)/tests/t_nvn_wdrevert
	$(BUILD)/tests/t_nvn_wdrevert
TEST_TARGETS += native-test-nvn_wdrevert
endif
