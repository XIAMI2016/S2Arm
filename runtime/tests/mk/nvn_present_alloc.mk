# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# native-test-nvn_present_alloc：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_present_alloc
ifeq ($(S2A_UNAME),Darwin)
# 上屏分配器等它上一次的命令缓冲在 GPU 上做完才再用（不按「已交出」的票号判）
$(BUILD)/tests/t_nvn_present_alloc: graphics/nvn/tests/t_nvn_present_alloc.m $(NVN_MTL_DEPS) $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_present_alloc.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_present_alloc
native-test-nvn_present_alloc: $(BUILD)/tests/t_nvn_present_alloc
	$(BUILD)/tests/t_nvn_present_alloc
TEST_TARGETS += native-test-nvn_present_alloc
endif
