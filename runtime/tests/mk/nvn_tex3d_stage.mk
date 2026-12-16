# native-test-nvn_tex3d_stage：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += nvn_tex3d_stage
ifeq ($(S2A_UNAME),Darwin)
# #674 3D 桥接覆盖每个图形阶段：顶点着色器声明 3D 的槽绑 2D 贴图时也拷 3D 副本
$(BUILD)/tests/t_nvn_tex3d_stage: graphics/nvn/tests/t_nvn_tex3d_stage.m $(NVN_MTL_DEPS) $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN)
	$(CC) $(CFLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include \
	  -o $@ graphics/nvn/tests/t_nvn_tex3d_stage.m $(NVN_TEST_HOST_OBJS) $(NVN_MTL_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) \
	  -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics \
	  -framework ImageIO -framework UniformTypeIdentifiers -lc++
.PHONY: native-test-nvn_tex3d_stage
native-test-nvn_tex3d_stage: $(BUILD)/tests/t_nvn_tex3d_stage
	$(BUILD)/tests/t_nvn_tex3d_stage
TEST_TARGETS += native-test-nvn_tex3d_stage
endif
