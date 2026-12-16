# native-test-bind_dq_headroom：Step 2D10-B1 UBF_N 扩窗、C1 slab 预热预触与长帧绑定DQ 伴随行宿主单测。
NATIVE_TEST_OWN += bind_dq_headroom
.PHONY: native-test-bind_dq_headroom
native-test-bind_dq_headroom:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -DS2A_TEST_BIND_DQ_HEADROOM -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -I$(NVN_REPLAY_DIR) \
	  -o $(BUILD)/tests/t_bind_dq_headroom graphics/nvn/tests/t_bind_dq_headroom.c graphics/nvn/tests/nvn_clear_view_unused.c $(NVN_REPLAY_CORE) $(NVN_REPLAY_WEAK) -lm
	timeout 30 $(BUILD)/tests/t_bind_dq_headroom
TEST_TARGETS += native-test-bind_dq_headroom
