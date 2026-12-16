# native-test-cap_bytes / frame_gap / nvn_draw_same / pin_lockfree / treg_lockfree：回放核心随 S2Harmony 同步来的五组单测的正版编跑
#   （同 nvn_tex_memo 的分法：这里只编跑正版、打「✓ t_」结论行；消毒器、负对照、多种子比对在各自的 tests/*_test.sh）。
#   编法与对应脚本的正版那一步相同：回放核心全集 NVN_REPLAY_CORE + 弱链接放行（nvn_replay.mk）。不需要 GPU / 游戏
NATIVE_TEST_OWN += cap_bytes frame_gap nvn_draw_same pin_lockfree treg_lockfree grmu_gland_unlock
REPLAY_SH_UNIT_FLAGS = -O1 -g -w -DS2A_TEST_TS_ALLOC -DS2A_TEST_SEL_MEMO -std=c11 -D_DEFAULT_SOURCE -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) -Igraphics/nvn/tests
.PHONY: native-test-cap_bytes native-test-frame_gap native-test-nvn_draw_same native-test-pin_lockfree native-test-treg_lockfree native-test-grmu_gland_unlock
native-test-cap_bytes:   # tests/cap_bytes_test.sh 正版
	@mkdir -p $(BUILD)/tests
	$(CC) $(REPLAY_SH_UNIT_FLAGS) -o $(BUILD)/tests/t_cap_bytes $(NVN_REPLAY_CORE) graphics/nvn/tests/t_cap_bytes.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_WEAK) -lm -lpthread
	$(BUILD)/tests/t_cap_bytes
native-test-frame_gap:   # tests/nvn_frame_gap_test.sh 正版（只含 rp_frame_gap.h）
	@mkdir -p $(BUILD)/tests
	$(CC) -std=gnu11 -O1 -Wall -Wextra -Werror -I$(NVN_REPLAY_DIR) -o $(BUILD)/tests/t_frame_gap graphics/nvn/tests/t_frame_gap.c
	$(BUILD)/tests/t_frame_gap
native-test-nvn_draw_same:   # tests/rp_draw_same_test.sh 的单元档（多种子三档比对在脚本里）
	@mkdir -p $(BUILD)/tests
	$(CC) $(REPLAY_SH_UNIT_FLAGS) -DS2A_TEST_TREG_SCRUB -o $(BUILD)/tests/t_nvn_draw_same $(NVN_REPLAY_CORE) graphics/nvn/tests/t_nvn_draw_same.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_WEAK) -lm -lpthread
	$(BUILD)/tests/t_nvn_draw_same unit
native-test-pin_lockfree:   # tests/pin_lockfree_test.sh 正版（不开 TREG_SCRUB：走生产里的扩容）
	@mkdir -p $(BUILD)/tests
	$(CC) $(REPLAY_SH_UNIT_FLAGS) -o $(BUILD)/tests/t_pin_lockfree $(NVN_REPLAY_CORE) graphics/nvn/tests/t_pin_lockfree.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_WEAK) -lm -lpthread
	$(BUILD)/tests/t_pin_lockfree
native-test-treg_lockfree:   # tests/treg_lockfree_test.sh 正版（同上）
	@mkdir -p $(BUILD)/tests
	$(CC) $(REPLAY_SH_UNIT_FLAGS) -DS2A_TEST_TREG_MIDREAD -o $(BUILD)/tests/t_treg_lockfree $(NVN_REPLAY_CORE) graphics/nvn/tests/t_treg_lockfree.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_WEAK) -lm -lpthread
	$(BUILD)/tests/t_treg_lockfree
native-test-grmu_gland_unlock:   # tests/grmu_gland_unlock_test.sh 正版（消毒器与负对照在脚本里）
	@mkdir -p $(BUILD)/tests
	$(CC) $(REPLAY_SH_UNIT_FLAGS) -DS2A_TEST_GRMU_UNLOCK -o $(BUILD)/tests/t_grmu_gland_unlock $(NVN_REPLAY_CORE) graphics/nvn/tests/t_grmu_gland_unlock.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_WEAK) -lm -lpthread
	$(BUILD)/tests/t_grmu_gland_unlock
TEST_TARGETS += native-test-cap_bytes native-test-frame_gap native-test-nvn_draw_same native-test-pin_lockfree native-test-treg_lockfree native-test-grmu_gland_unlock
