# native-test-dirty_fast_clear：nvn_dirty_protect_armed 与 resolve_log 整字快清宿主单测。
NATIVE_TEST_OWN += dirty_fast_clear
ifeq ($(shell uname -s),Darwin)
DIRTY_FAST_CLEAR_LINK = -Wl,-dead_strip -Wl,-exported_symbol,_main $(NVN_REPLAY_WEAK)
else
DIRTY_FAST_CLEAR_LINK = -Wl,--gc-sections
endif
.PHONY: native-test-dirty_fast_clear
native-test-dirty_fast_clear:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -O1 -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -pthread -ffunction-sections -fdata-sections -Igraphics/nvn/replay -Iruntime/include -Igraphics/nvn/backend -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -Igraphics/nvn/gfx \
	  $(DIRTY_FAST_CLEAR_LINK) -o $(BUILD)/tests/t_dirty_fast_clear graphics/nvn/gfx/nvn/nvn_dirty.c graphics/nvn/tests/t_dirty_fast_clear.c
	timeout 30 $(BUILD)/tests/t_dirty_fast_clear
TEST_TARGETS += native-test-dirty_fast_clear
