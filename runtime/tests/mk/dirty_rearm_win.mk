# native-test-dirty_rearm_win：冷池自适应前瞻保护窗与三类 mp 分账宿主单测。
NATIVE_TEST_OWN += dirty_rearm_win
ifeq ($(shell uname -s),Darwin)
DIRTY_REARM_WIN_LINK = -Wl,-dead_strip -Wl,-exported_symbol,_main $(NVN_REPLAY_WEAK)
else
DIRTY_REARM_WIN_LINK = -Wl,--gc-sections
endif
.PHONY: native-test-dirty_rearm_win
native-test-dirty_rearm_win:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -O1 -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -pthread -ffunction-sections -fdata-sections -Igraphics/nvn/replay -Iruntime/include -Igraphics/nvn/backend -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -Igraphics/nvn/gfx \
	  $(DIRTY_REARM_WIN_LINK) -o $(BUILD)/tests/t_dirty_rearm_win graphics/nvn/gfx/nvn/nvn_dirty.c graphics/nvn/tests/t_dirty_rearm_win.c
	timeout 30 $(BUILD)/tests/t_dirty_rearm_win
TEST_TARGETS += native-test-dirty_rearm_win
