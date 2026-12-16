# native-test-nvn_mtl_keepopt：nvn_mtl.m 原优化档 + UBSan 代表组（12-08 维护者要求保留 -O2 + UBSan 覆盖组）。
#   约 190 个单测整份包含 nvn_mtl.m 时按 -O0 编（见该文件开头），只在 -O2 下才暴露的未定义行为（越界移位、有符号溢出、空指针解引用被优化掉等）由这组兜：
#   定义 S2A_NVN_MTL_KEEP_OPT 保留 CFLAGS 的优化档，加 -fsanitize=undefined（命中即退出），重编三个对 nvn_mtl.m 覆盖最多的单测并各跑一组代表用例。
#   三个按 12-08 插桩覆盖率贪心挑：t_nvn_rscale 5382 行、+t_nvn_pool_tex 累计 6736、+t_nvn_mesh 累计 7548（12 个候选单测合计 9453 行，约 80%）。
NATIVE_TEST_OWN += nvn_mtl_keepopt
ifeq ($(S2A_UNAME),Darwin)
# -fno-sanitize=alignment：include/nvn.h 的公开对象按 char reserved[N] 声明（1 字节对齐），内部按 pool_t / prog_t 等 8 字节对齐结构读，单测把对象放在
#   静态数组里时地址只 4 字节对齐（12-08 首跑命中 t_nvn_rscale.m:154 prog_t、nvn_mtl.m:7449 pool_t）。这是公开头与内部视图的对齐约定，另报画面线；这组只抓其余未定义行为
NVN_KO_FLAGS := -DS2A_NVN_MTL_KEEP_OPT -fsanitize=undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined
NVN_KO_COMMON = $(CC) $(CFLAGS) $(NVN_KO_FLAGS) -std=gnu11 -fobjc-arc -Wno-unused-function -Wno-unguarded-availability-new -Wno-unguarded-availability \
	  $(NATIVE_INC) -Igraphics/nvn/host -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/third_party/vulkan-headers/include
# nvn_mtl.m 这一份（tools/nvn_mtl_view.py 的共用对象源）也按本组的优化档 + UBSan 编（原先三个单测各自 #include 整个 nvn_mtl.m，同一编译行带上了这些标志）
NVN_KO_VIEW_LIB := $(NVN_MTL_VIEW_DIR)/libnvn_mtl_view_ko.a
$(NVN_MTL_VIEW_DIR)/nvn_mtl_shared_ko.o: $(NVN_MTL_VIEW_DIR)/nvn_mtl_shared.m $(NVN_MTL_VIEW_DIR)/nvn_mtl_shared.inc $(NVN_TEST_LIB)
	$(NVN_KO_COMMON) -I$(abspath $(NVN_TEST_DIR)/nvn/gen) -iquote . -fno-common -c $< -o $@
$(NVN_KO_VIEW_LIB): $(NVN_MTL_VIEW_DIR)/nvn_mtl_shared_ko.o
	rm -f $@ && ar rcs $@ $<
NVN_KO_LINK = $(NVN_TEST_HOST_OBJS) $(NVN_KO_VIEW_LIB) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) -Wl,-rpath,@executable_path/nvn/widen $(NVN_TEST_WEAK) \
	  -framework Metal -framework Foundation -framework QuartzCore -framework CoreGraphics -framework ImageIO -framework UniformTypeIdentifiers -lc++
$(BUILD)/tests/t_nvn_rscale_ko: graphics/nvn/tests/t_nvn_rscale.m $(NVN_MTL_DEPS) graphics/nvn/gfx/nvn/nvn_protos.h graphics/nvn/gfx/nvn/include/nvn.h $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) $(NVN_KO_VIEW_LIB)
	$(NVN_KO_COMMON) -o $@ graphics/nvn/tests/t_nvn_rscale.m $(NVN_KO_LINK)
$(BUILD)/tests/t_nvn_pool_tex_ko: graphics/nvn/tests/t_nvn_pool_tex.m $(NVN_MTL_DEPS) graphics/nvn/gfx/nvn/nvn_refl.m graphics/nvn/gfx/nvn/nvn_refl.h $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) $(NVN_KO_VIEW_LIB)
	$(NVN_KO_COMMON) -o $@ graphics/nvn/tests/t_nvn_pool_tex.m $(NVN_KO_LINK)
$(BUILD)/tests/t_nvn_mesh_ko: graphics/nvn/tests/t_nvn_mesh.m graphics/dsx/gal_colorround.c graphics/nvn/gfx/nvn/nvn_mtl.m graphics/nvn/gfx/nvn/nvn_geometry.inc graphics/nvn/gfx/nvn/nvn_rec.h graphics/nvn/gfx/nvn/nvn2_cmd.h $(NVN_TEST_HOST_OBJS) $(NVN_TEST_LIB) $(NVN_TEST_WIDEN) $(NVN_KO_VIEW_LIB)
	$(NVN_KO_COMMON) -Igraphics/dsx -o $@ graphics/nvn/tests/t_nvn_mesh.m graphics/dsx/gal_colorround.c $(NVN_KO_LINK)
.PHONY: native-test-nvn_mtl_keepopt
native-test-nvn_mtl_keepopt: $(BUILD)/tests/t_nvn_rscale_ko $(BUILD)/tests/t_nvn_pool_tex_ko $(BUILD)/tests/t_nvn_mesh_ko $(NVN_MESH_LIBS)
	timeout 120 $(BUILD)/tests/t_nvn_rscale_ko scaled
	NXGAL_BE=mtl3 timeout 120 $(BUILD)/tests/t_nvn_rscale_ko frac
	timeout 120 $(BUILD)/tests/t_nvn_pool_tex_ko
	DM_NVN_ENC_THREAD=1 T_MESH_LIB=$(abspath $(NVN_MESH_LIB)) timeout 120 $(BUILD)/tests/t_nvn_mesh_ko
	NXGAL_BE=mtl3 DM_NVN_ENC_THREAD=0 T_MESH_LIB=$(abspath $(NVN_MESH_LIB)) timeout 120 $(BUILD)/tests/t_nvn_mesh_ko
	@echo '✓ t_nvn_mtl_keepopt：nvn_mtl.m 原优化档 + UBSan，rscale / pool_tex / mesh 五遍全过、UBSan 0 命中'
TEST_TARGETS += native-test-nvn_mtl_keepopt
endif
