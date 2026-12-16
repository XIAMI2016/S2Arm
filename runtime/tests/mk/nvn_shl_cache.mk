# native-test-nvn_shl_cache：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_shl_cache
ifeq ($(S2A_UNAME),Darwin)
# g_shl 无锁快查表（hle_nvn.c shl_cache_*）：hle_nvn.c 带 -DS2A_SHL_CACHE_TEST 另编一份（多出测试钩子），链在 libnvn.a 前面，库里那份 hle_nvn 不会被拉进来（同 nvn_bufreg_rate.mk）
$(NVN_TEST_DIR)/hle_nvn_shl_cache.o: graphics/nvn/gfx/nvn/hle_nvn.c $(NVN_TEST_LIB)
	$(CC) $(CFLAGS) -std=gnu11 $(NATIVE_INC) -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/host -DS2A_SHL_CACHE_TEST -c $< -o $@
$(BUILD)/tests/t_nvn_shl_cache: graphics/nvn/tests/t_nvn_shl_cache.c $(NVN_TEST_DIR)/hle_nvn_shl_cache.o $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) $(NATIVE_INC) -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include \
	  -o $@ $< $(NVN_TEST_DIR)/hle_nvn_shl_cache.o $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_shl_cache
native-test-nvn_shl_cache: $(BUILD)/tests/t_nvn_shl_cache
	$(BUILD)/tests/t_nvn_shl_cache
TEST_TARGETS += native-test-nvn_shl_cache
endif
